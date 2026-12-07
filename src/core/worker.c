/* worker.c —— 真实工作进程 + 进程池 + IPC（同学 C）
 *
 * 设计要点
 *   1. worker 是 fork 出来的真实进程，通过 socketpair 与服务端通信；
 *      被 kill 时服务端会立即在通道上读到 EOF，从而触发故障恢复。
 *   2. 每个 worker 由一个 reader 线程负责收消息，转换成事件放入队列，
 *      调度线程统一消费，避免"结果回收"与"状态变更"分散在多个线程。
 *   3. 子进程启动前会快照需要关闭的 fd（监听套接字、其他 worker 的通道等），
 *      避免子进程持有父进程资源导致 EOF 检测失效或端口被占用。
 *   4. worker 处理任务期间每 500ms 发送心跳，服务端据此识别"进程还在但卡死"。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "wproto.h"

#include "common.h"
#include "image.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define HEARTBEAT_MS 500u
#define MAX_PAYLOAD  (64u * 1024u * 1024u)
#define MAX_REG_FD   256

static void sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

/* =====================================================================
 *                        worker 子进程
 * ===================================================================== */

typedef struct {
    int             fd;
    pthread_mutex_t wlock; /* 保护 socket 写与当前任务信息 */
    wmsg_hdr_t      cur;
    int             busy;
    int             stop;
} wctx_t;

static int w_send(wctx_t *c, const void *buf, size_t len) {
    pthread_mutex_lock(&c->wlock);
    int rc = write_all(c->fd, buf, len);
    pthread_mutex_unlock(&c->wlock);
    return rc;
}

static void *hb_thread(void *arg) {
    wctx_t *c = (wctx_t *)arg;
    for (;;) {
        sleep_ms(HEARTBEAT_MS);
        pthread_mutex_lock(&c->wlock);
        int stop = c->stop;
        int busy = c->busy;
        wmsg_hdr_t h = c->cur;
        pthread_mutex_unlock(&c->wlock);
        if (stop) break;
        if (!busy) continue;

        h.type = WMSG_HEARTBEAT;
        h.payload_len = 0;
        h.payload_crc = 0;
        h.pid = (uint32_t)getpid();
        if (w_send(c, &h, sizeof h) != 0) break;
    }
    return NULL;
}

int worker_main(int fd, int slot) {
    (void)slot;
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, SIG_IGN); /* 由服务端统一管理生命周期 */

    wctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.fd = fd;
    pthread_mutex_init(&ctx.wlock, NULL);

    pthread_t hb;
    if (pthread_create(&hb, NULL, hb_thread, &ctx) != 0) return 10;

    wmsg_hdr_t ready;
    memset(&ready, 0, sizeof ready);
    ready.magic = WMSG_MAGIC;
    ready.type = WMSG_READY;
    ready.pid = (uint32_t)getpid();
    if (w_send(&ctx, &ready, sizeof ready) != 0) return 11;

    int rc = 0;
    for (;;) {
        wmsg_hdr_t h;
        if (read_exact(fd, &h, sizeof h) != 0) break; /* 服务端关闭通道 */
        if (h.magic != WMSG_MAGIC) { rc = 12; break; }
        if (h.type == WMSG_SHUTDOWN) break;
        if (h.type != WMSG_TASK) continue;

        uint8_t *payload = NULL;
        if (h.payload_len) {
            if (h.payload_len > MAX_PAYLOAD) { rc = 13; break; }
            payload = (uint8_t *)malloc(h.payload_len);
            if (!payload) { rc = 14; break; }
            if (read_exact(fd, payload, h.payload_len) != 0) { free(payload); rc = 15; break; }
            if (crc32_calc(payload, h.payload_len) != h.payload_crc) {
                wmsg_hdr_t r = h;
                r.type = WMSG_RESULT;
                r.status = WSTATUS_BAD_INPUT;
                r.payload_len = 0;
                r.payload_crc = 0;
                r.pid = (uint32_t)getpid();
                w_send(&ctx, &r, sizeof r);
                free(payload);
                continue;
            }
        }

        pthread_mutex_lock(&ctx.wlock);
        ctx.cur = h;
        ctx.busy = 1;
        pthread_mutex_unlock(&ctx.wlock);

        if (h.fault == WFAULT_CRASH_ON_RECV) _exit(70); /* 故障注入：立即崩溃 */

        uint64_t t0 = mono_ms();
        if (h.delay_ms) sleep_ms(h.delay_ms);
        if (h.fault == WFAULT_CRASH_MIDWAY) _exit(71); /* 故障注入：处理中途崩溃 */

        op_t op = (op_t)h.op;
        if (!op_is_valid(op)) {
            wmsg_hdr_t r = h;
            r.type = WMSG_RESULT;
            r.status = WSTATUS_BAD_OP;
            r.payload_len = 0;
            r.payload_crc = 0;
            r.pid = (uint32_t)getpid();
            w_send(&ctx, &r, sizeof r);
            free(payload);
            pthread_mutex_lock(&ctx.wlock);
            ctx.busy = 0;
            pthread_mutex_unlock(&ctx.wlock);
            continue;
        }

        int oc = op_out_channels(op, (int)h.channels);
        size_t out_len = (size_t)h.w * (size_t)h.h * (size_t)oc;
        uint8_t *out = (uint8_t *)malloc(out_len ? out_len : 1);
        if (!out) { free(payload); rc = 16; break; }

        op_apply(op, payload, (int)h.pad_w, (int)h.pad_h, (int)h.channels, (int)h.halo, (int)h.w,
                 (int)h.h, out);

        wmsg_hdr_t r = h;
        r.type = WMSG_RESULT;
        r.status = WSTATUS_OK;
        r.out_channels = (uint32_t)oc;
        r.payload_len = (uint32_t)out_len;
        r.payload_crc = crc32_calc(out, out_len);
        r.elapsed_ms = (uint32_t)(mono_ms() - t0);
        r.pid = (uint32_t)getpid();
        if (w_send(&ctx, &r, sizeof r) != 0) { free(out); free(payload); rc = 17; break; }
        if (out_len && w_send(&ctx, out, out_len) != 0) { free(out); free(payload); rc = 18; break; }

        free(out);
        free(payload);
        pthread_mutex_lock(&ctx.wlock);
        ctx.busy = 0;
        pthread_mutex_unlock(&ctx.wlock);
    }

    pthread_mutex_lock(&ctx.wlock);
    ctx.stop = 1;
    pthread_mutex_unlock(&ctx.wlock);
    pthread_join(hb, NULL);
    return rc;
}

/* =====================================================================
 *                          服务端进程池
 * ===================================================================== */

typedef struct wp_gen {
    int             slot;
    pid_t           pid;
    int             fd; /* 服务端一端；由 reader 线程在退出时关闭 */
    pthread_t       reader;
    int             reader_started;
    struct wp_gen  *next;
} wp_gen_t;

typedef struct qnode {
    worker_event_t ev;
    struct qnode  *next;
} qnode_t;

static struct {
    int             inited;
    pthread_mutex_t lock; /* 保护 gens 与 fd 注册表 */
    wp_gen_t       *gens;
    int             reg_fds[MAX_REG_FD];
    int             nreg;

    pthread_mutex_t qlock;
    pthread_cond_t  qcond;
    qnode_t        *qhead;
    qnode_t        *qtail;
    int             qshutdown;
} P;

int worker_pool_init(void) {
    if (P.inited) return 0;
    memset(&P, 0, sizeof P);
    pthread_mutex_init(&P.lock, NULL);
    pthread_mutex_init(&P.qlock, NULL);
    pthread_cond_init(&P.qcond, NULL);
    P.inited = 1;
    return 0;
}

void worker_pool_register_fd(int fd) {
    if (fd < 0) return;
    pthread_mutex_lock(&P.lock);
    for (int i = 0; i < P.nreg; i++)
        if (P.reg_fds[i] == fd) { pthread_mutex_unlock(&P.lock); return; }
    if (P.nreg < MAX_REG_FD) P.reg_fds[P.nreg++] = fd;
    pthread_mutex_unlock(&P.lock);
}

void worker_pool_unregister_fd(int fd) {
    pthread_mutex_lock(&P.lock);
    for (int i = 0; i < P.nreg; i++) {
        if (P.reg_fds[i] == fd) {
            P.reg_fds[i] = P.reg_fds[--P.nreg];
            break;
        }
    }
    pthread_mutex_unlock(&P.lock);
}

static int push_event(int kind, int slot, const wmsg_hdr_t *hdr, uint8_t *payload, int exit_status) {
    qnode_t *n = (qnode_t *)calloc(1, sizeof *n);
    if (!n) {
        free(payload);
        return -ENOMEM;
    }
    n->ev.kind = kind;
    n->ev.slot = slot;
    if (hdr) n->ev.hdr = *hdr;
    n->ev.payload = payload;
    n->ev.exit_status = exit_status;

    pthread_mutex_lock(&P.qlock);
    if (P.qtail) P.qtail->next = n; else P.qhead = n;
    P.qtail = n;
    pthread_cond_signal(&P.qcond);
    pthread_mutex_unlock(&P.qlock);
    return 0;
}

void worker_event_free(worker_event_t *ev) {
    if (!ev) return;
    free(ev->payload);
    ev->payload = NULL;
}

int worker_pool_pop_event(worker_event_t *ev, int timeout_ms) {
    if (!P.inited) return -1;
    pthread_mutex_lock(&P.qlock);
    for (;;) {
        if (P.qhead) {
            qnode_t *n = P.qhead;
            P.qhead = n->next;
            if (!P.qhead) P.qtail = NULL;
            pthread_mutex_unlock(&P.qlock);
            *ev = n->ev;
            free(n);
            return 1;
        }
        if (P.qshutdown) {
            pthread_mutex_unlock(&P.qlock);
            return -1;
        }
        if (timeout_ms == 0) {
            pthread_mutex_unlock(&P.qlock);
            return 0;
        }
        if (timeout_ms < 0) {
            pthread_cond_wait(&P.qcond, &P.qlock);
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += timeout_ms / 1000;
            ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            int rc = pthread_cond_timedwait(&P.qcond, &P.qlock, &ts);
            if (rc == ETIMEDOUT && !P.qhead) {
                pthread_mutex_unlock(&P.qlock);
                return 0;
            }
        }
    }
}

static void *reader_thread(void *arg) {
    wp_gen_t *g = (wp_gen_t *)arg;
    for (;;) {
        wmsg_hdr_t h;
        if (read_exact(g->fd, &h, sizeof h) != 0) break; /* EOF：worker 已退出 */
        if (h.magic != WMSG_MAGIC) break;

        uint8_t *payload = NULL;
        if (h.payload_len) {
            if (h.payload_len > MAX_PAYLOAD) break;
            payload = (uint8_t *)malloc(h.payload_len);
            if (!payload) break;
            if (read_exact(g->fd, payload, h.payload_len) != 0) {
                free(payload);
                break;
            }
        }

        int kind;
        switch (h.type) {
            case WMSG_READY:     kind = WE_READY; break;
            case WMSG_RESULT:    kind = WE_RESULT; break;
            case WMSG_HEARTBEAT: kind = WE_HEARTBEAT; break;
            default:
                free(payload);
                continue;
        }
        if (kind != WE_RESULT) {
            free(payload);
            payload = NULL;
        }
        if (push_event(kind, g->slot, &h, payload, 0) != 0) break;
    }
    /* 关闭服务端一端，并通知调度线程该 worker 已死亡 */
    if (g->fd >= 0) {
        close(g->fd);
        g->fd = -1;
    }
    push_event(WE_DEATH, g->slot, NULL, NULL, 0);
    return NULL;
}

int worker_pool_spawn(int slot) {
    if (!P.inited) worker_pool_init();
    if (slot < 0 || slot >= WORKER_MAX) return -EINVAL;

    pthread_mutex_lock(&P.lock);
    for (wp_gen_t *g = P.gens; g; g = g->next) {
        if (g->slot == slot) {
            pthread_mutex_unlock(&P.lock);
            return -EBUSY; /* 需先 reap */
        }
    }
    pthread_mutex_unlock(&P.lock);

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -errno;

    /* fork 前快照：子进程需要关闭的 fd（监听套接字、其他 worker 的服务端通道） */
    int close_list[MAX_REG_FD + WORKER_MAX];
    int nclose = 0;
    pthread_mutex_lock(&P.lock);
    for (int i = 0; i < P.nreg; i++) close_list[nclose++] = P.reg_fds[i];
    for (wp_gen_t *g = P.gens; g; g = g->next)
        if (g->fd >= 0 && nclose < (int)(sizeof close_list / sizeof close_list[0]))
            close_list[nclose++] = g->fd;
    pthread_mutex_unlock(&P.lock);

    pid_t pid = fork();
    if (pid < 0) {
        int e = -errno;
        close(sv[0]);
        close(sv[1]);
        return e;
    }
    if (pid == 0) {
        /* ---------------- 子进程 ---------------- */
        close(sv[0]);
        for (int i = 0; i < nclose; i++)
            if (close_list[i] >= 0 && close_list[i] != sv[1]) close(close_list[i]);
        int rc = worker_main(sv[1], slot);
        _exit(rc); /* 不刷新父进程继承的 stdio 缓冲，不执行 atexit */
    }

    /* ---------------- 父进程 ---------------- */
    close(sv[1]);

    wp_gen_t *g = (wp_gen_t *)calloc(1, sizeof *g);
    if (!g) {
        close(sv[0]);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return -ENOMEM;
    }
    g->slot = slot;
    g->pid = pid;
    g->fd = sv[0];

    pthread_mutex_lock(&P.lock);
    g->next = P.gens;
    P.gens = g;
    pthread_mutex_unlock(&P.lock);

    if (pthread_create(&g->reader, NULL, reader_thread, g) != 0) {
        pthread_mutex_lock(&P.lock);
        wp_gen_t **pp = &P.gens;
        while (*pp) {
            if (*pp == g) { *pp = g->next; break; }
            pp = &(*pp)->next;
        }
        pthread_mutex_unlock(&P.lock);
        close(g->fd);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        free(g);
        return -EAGAIN;
    }
    g->reader_started = 1;
    return 0;
}

int worker_pool_pid(int slot) {
    int pid = -1;
    pthread_mutex_lock(&P.lock);
    for (wp_gen_t *g = P.gens; g; g = g->next)
        if (g->slot == slot) { pid = (int)g->pid; break; }
    pthread_mutex_unlock(&P.lock);
    return pid;
}

int worker_pool_alive(void) {
    int n = 0;
    pthread_mutex_lock(&P.lock);
    for (wp_gen_t *g = P.gens; g; g = g->next) n++;
    pthread_mutex_unlock(&P.lock);
    return n;
}

int worker_pool_kill(int slot, int sig) {
    int pid = worker_pool_pid(slot);
    if (pid <= 0) return -ESRCH;
    if (kill((pid_t)pid, sig) != 0) return -errno;
    return 0;
}

int worker_pool_reap(int slot, int *exit_status) {
    if (!P.inited) return -EINVAL;
    pthread_mutex_lock(&P.lock);
    wp_gen_t **pp = &P.gens;
    wp_gen_t *g = NULL;
    while (*pp) {
        if ((*pp)->slot == slot) {
            g = *pp;
            *pp = g->next;
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&P.lock);
    if (!g) return -ENOENT;

    int st = 0;
    if (g->pid > 0) {
        int waited = 0;
        for (int i = 0; i < 200; i++) { /* 最多等待 2 秒 */
            pid_t r = waitpid(g->pid, &st, WNOHANG);
            if (r == g->pid) { waited = 1; break; }
            if (r < 0 && errno == ECHILD) break;
            sleep_ms(10);
        }
        if (!waited) {
            kill(g->pid, SIGKILL);
            waitpid(g->pid, &st, 0);
        }
    }
    /* reader 线程会在 worker 退出、通道 EOF 后自行结束并关闭 fd */
    if (g->reader_started) pthread_join(g->reader, NULL);
    if (exit_status) *exit_status = st;
    free(g);
    return 0;
}

static int gen_fd(int slot) {
    int fd = -1;
    pthread_mutex_lock(&P.lock);
    for (wp_gen_t *g = P.gens; g; g = g->next)
        if (g->slot == slot) { fd = g->fd; break; }
    pthread_mutex_unlock(&P.lock);
    return fd;
}

int worker_pool_send_task(int slot, const wmsg_hdr_t *hdr, const uint8_t *payload) {
    int fd = gen_fd(slot);
    if (fd < 0) return -ESRCH;
    if (write_all(fd, hdr, sizeof *hdr) != 0) return -EPIPE;
    if (hdr->payload_len && payload) {
        if (write_all(fd, payload, hdr->payload_len) != 0) return -EPIPE;
    }
    return 0;
}

void worker_pool_shutdown(void) {
    if (!P.inited) return;

    int slots[WORKER_MAX];
    int n = 0;
    pthread_mutex_lock(&P.lock);
    for (wp_gen_t *g = P.gens; g && n < WORKER_MAX; g = g->next) slots[n++] = g->slot;
    pthread_mutex_unlock(&P.lock);

    /* 1. 礼貌通知 */
    for (int i = 0; i < n; i++) {
        int fd = gen_fd(slots[i]);
        if (fd >= 0) {
            wmsg_hdr_t h;
            memset(&h, 0, sizeof h);
            h.magic = WMSG_MAGIC;
            h.type = WMSG_SHUTDOWN;
            write_all(fd, &h, sizeof h);
        }
    }
    sleep_ms(300);

    /* 2. 强制结束并回收 */
    for (int i = 0; i < n; i++) {
        worker_pool_kill(slots[i], SIGKILL);
        worker_pool_reap(slots[i], NULL);
    }

    /* 3. 清空队列并唤醒所有等待者 */
    pthread_mutex_lock(&P.qlock);
    while (P.qhead) {
        qnode_t *node = P.qhead;
        P.qhead = node->next;
        worker_event_free(&node->ev);
        free(node);
    }
    P.qtail = NULL;
    P.qshutdown = 1;
    pthread_cond_broadcast(&P.qcond);
    pthread_mutex_unlock(&P.qlock);
}
