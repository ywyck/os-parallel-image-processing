/* tcp.c —— 客户端 ↔ 服务端 TCP 服务（同学 A / D）
 *
 * 每连接一线程。协议见 proto.h：定长 12 字节帧头 + 负载。
 * 查询类响应直接返回 JSON 文本（帧长度已界定，无需再包一层 key=value）。
 * 下载类响应为 "key=value 文本 + \n\n + 二进制"。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "proto.h"
#include "server.h"

#include "fs.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_listen = -1;
static pthread_t g_accept;
static volatile int g_stop = 0;
static int g_started = 0;

typedef struct {
    int  fd;
    char peer[64];
} conn_t;

static void send_error(int fd, int code, const char *msg) {
    buf_t b;
    buf_init(&b);
    kv_error(&b, code, msg);
    pframe_send(fd, P_RSP_ERROR, b.data, (uint32_t)b.len);
    buf_free(&b);
}

static void send_kv(int fd, uint16_t type, buf_t *b) {
    kv_end(b);
    pframe_send(fd, type, b->data, (uint32_t)b->len);
}

static void send_json(int fd, uint16_t type, buf_t *b) {
    pframe_send(fd, type, b->data, (uint32_t)b->len);
}

/* =====================================================================
 *                          请求处理
 * ===================================================================== */

static void handle_login(int fd, const uint8_t *payload, size_t len, char *token, size_t token_len,
                         char *user, size_t user_len, int *role, int *authed) {
    kv_t kv[KV_MAX];
    int n = kv_parse((const char *)payload, len, kv, KV_MAX);
    const char *u = kv_get(kv, n, "user");
    const char *p = kv_get(kv, n, "pass");
    if (!u || !p) {
        send_error(fd, 400, "缺少 user 或 pass");
        return;
    }
    int r = ROLE_USER;
    if (auth_login(u, p, &r) != 0) {
        send_error(fd, 403, "用户名或密码错误");
        return;
    }
    char tk[64];
    if (auth_session_create(u, r, tk, sizeof tk) != 0) {
        send_error(fd, 500, "创建会话失败");
        return;
    }
    str_copy(token, token_len, tk);
    str_copy(user, user_len, u);
    *role = r;
    *authed = 1;

    buf_t b;
    buf_init(&b);
    kv_set_int(&b, "ok", 1);
    kv_set(&b, "token", tk);
    kv_set(&b, "user", u);
    kv_set(&b, "role", r == ROLE_ADMIN ? "admin" : "user");
    send_kv(fd, P_RSP_LOGIN, &b);
    buf_free(&b);
    srv_emit("LOGIN", 0, 0, 0, -1, 0, "user=%s role=%s", u, r == ROLE_ADMIN ? "admin" : "user");
}

static void handle_submit(int fd, const uint8_t *payload, size_t len, const char *user) {
    kv_t kv[KV_MAX];
    const uint8_t *bin = NULL;
    size_t bin_len = 0;
    int n = kv_parse_with_binary(payload, len, kv, KV_MAX, &bin, &bin_len);
    const char *opname = kv_get(kv, n, "op");
    if (!opname) {
        send_error(fd, 400, "缺少 op");
        return;
    }
    op_t op = op_from_name(opname);
    if (!op_is_valid(op)) {
        send_error(fd, 400, "未知操作（可选 gray/invert/blur/sobel）");
        return;
    }
    if (!bin || bin_len == 0) {
        send_error(fd, 400, "缺少图像数据");
        return;
    }
    int priority = (int)kv_get_int(kv, n, "priority", 0);

    uint32_t job_id = 0;
    char err[256];
    int rc = srv_submit(user, bin, bin_len, op, priority, &job_id, err, sizeof err);
    if (rc != 0) {
        send_error(fd, -rc, err[0] ? err : "提交失败");
        return;
    }

    buf_t b;
    buf_init(&b);
    kv_set_int(&b, "ok", 1);
    kv_set_int(&b, "job_id", (long)job_id);
    kv_set(&b, "op", op_name(op));
    kv_set_int(&b, "priority", priority);
    /* 取出作业概要回给客户端 */
    buf_t jb;
    buf_init(&jb);
    srv_job_json(job_id, &jb);
    kv_set(&b, "note", "用 status 命令查看进度");
    send_kv(fd, P_RSP_SUBMIT, &b);
    buf_free(&b);
    buf_free(&jb);
}

static void handle_download(int fd, const uint8_t *payload, size_t len, const char *user, int role) {
    kv_t kv[KV_MAX];
    int n = kv_parse((const char *)payload, len, kv, KV_MAX);
    uint32_t job_id = (uint32_t)kv_get_int(kv, n, "job_id", 0);
    int which = (int)kv_get_int(kv, n, "which", 1);
    if (!job_id) {
        send_error(fd, 400, "缺少 job_id");
        return;
    }
    int rc = srv_job_access(job_id, user, role);
    if (rc != 0) {
        send_error(fd, -rc, rc == -EACCES ? "无权访问他人作业" : "作业不存在");
        return;
    }
    uint8_t *data = NULL;
    size_t dlen = 0;
    rc = srv_image_bmp(job_id, which, &data, &dlen);
    if (rc != 0) {
        send_error(fd, -rc, which == 1 ? "结果图尚未生成" : "读取输入图失败");
        return;
    }

    buf_t b;
    buf_init(&b);
    kv_set_int(&b, "ok", 1);
    kv_set_int(&b, "job_id", (long)job_id);
    kv_set(&b, "which", which == 1 ? "result" : "input");
    kv_set_int(&b, "bytes", (long)dlen);
    kv_end(&b);
    buf_append(&b, data, dlen);
    pframe_send(fd, P_RSP_DOWNLOAD, b.data, (uint32_t)b.len);
    buf_free(&b);
    free(data);
}

static void handle_admin(int fd, const uint8_t *payload, size_t len, const char *user, int role) {
    kv_t kv[KV_MAX];
    int n = kv_parse((const char *)payload, len, kv, KV_MAX);
    const char *cmd = kv_get(kv, n, "cmd");
    if (!cmd) {
        send_error(fd, 400, "缺少 cmd");
        return;
    }
    if (role != ROLE_ADMIN) {
        send_error(fd, 403, "需要管理员权限");
        return;
    }

    int rc = 0;
    char err[256] = "";
    buf_t b;
    buf_init(&b);

    if (str_eq(cmd, ADMIN_KILL_WORKER)) {
        int slot = (int)kv_get_int(kv, n, "slot", -1);
        rc = srv_kill_worker(slot);
        if (rc != 0) snprintf(err, sizeof err, "终止 worker %d 失败: %s", slot, strerror(-rc));
    } else if (str_eq(cmd, ADMIN_SET_POLICY)) {
        const char *name = kv_get(kv, n, "policy");
        rc = name ? srv_set_policy(name) : -EINVAL;
        if (rc != 0) snprintf(err, sizeof err, "策略必须是 priority / fifo / preempt");
    } else if (str_eq(cmd, ADMIN_SET_DELAY)) {
        rc = srv_set_delay((int)kv_get_int(kv, n, "ms", 0));
    } else if (str_eq(cmd, ADMIN_PAUSE)) {
        rc = srv_pause();
    } else if (str_eq(cmd, ADMIN_RESUME)) {
        rc = srv_resume();
    } else if (str_eq(cmd, ADMIN_BACKUP)) {
        const char *path = kv_get(kv, n, "path");
        if (!path) rc = -EINVAL;
        else rc = srv_backup(path, err, sizeof err);
    } else if (str_eq(cmd, ADMIN_RESTORE)) {
        const char *path = kv_get(kv, n, "path");
        if (!path) rc = -EINVAL;
        else rc = srv_restore(path, err, sizeof err);
    } else if (str_eq(cmd, ADMIN_CACHE)) {
        rc = srv_set_cache((uint32_t)kv_get_int(kv, n, "blocks", 0));
        if (rc != 0) snprintf(err, sizeof err, "设置缓存失败: %s", strerror(-rc));
    } else if (str_eq(cmd, ADMIN_INJECT)) {
        int slot = (int)kv_get_int(kv, n, "slot", -1);
        int kind = (int)kv_get_int(kv, n, "kind", 0);
        if (slot < 0 || slot >= WORKER_MAX) rc = -EINVAL;
        else {
            sched_inject_fault(slot, kind);
            snprintf(err, sizeof err, "已为 worker %d 注入故障类型 %d（下次派发生效）", slot, kind);
        }
    } else {
        rc = -EINVAL;
        snprintf(err, sizeof err, "未知管理命令: %s", cmd);
    }

    if (rc != 0) {
        send_error(fd, -rc, err[0] ? err : "操作失败");
    } else {
        kv_set_int(&b, "ok", 1);
        kv_set(&b, "cmd", cmd);
        if (err[0]) kv_set(&b, "msg", err);
        send_kv(fd, P_RSP_ADMIN, &b);
    }
    buf_free(&b);
    (void)user;
}

static void handle_conn(int fd) {
    char token[64] = "";
    char user[SRV_NAME_MAX] = "";
    int role = ROLE_USER;
    int authed = 0;

    for (;;) {
        pframe_t hdr;
        uint8_t *payload = NULL;
        if (pframe_recv(fd, &hdr, &payload) != 0) break;

        switch (hdr.type) {
            case P_REQ_PING: {
                buf_t b;
                buf_init(&b);
                kv_set_u64(&b, "ts", now_ms());
                send_kv(fd, P_RSP_PONG, &b);
                buf_free(&b);
                break;
            }
            case P_REQ_LOGIN:
                handle_login(fd, payload, hdr.len, token, sizeof token, user, sizeof user, &role,
                             &authed);
                break;
            case P_REQ_LOGOUT:
                if (authed) auth_session_destroy(token);
                authed = 0;
                goto done;
            default:
                if (!authed) {
                    send_error(fd, 401, "请先登录");
                    break;
                }
                switch (hdr.type) {
                    case P_REQ_SUBMIT:
                        handle_submit(fd, payload, hdr.len, user);
                        break;
                    case P_REQ_JOB: {
                        kv_t kv[KV_MAX];
                        int n = kv_parse((const char *)payload, hdr.len, kv, KV_MAX);
                        uint32_t id = (uint32_t)kv_get_int(kv, n, "job_id", 0);
                        int rc = srv_job_access(id, user, role);
                        if (rc != 0) {
                            send_error(fd, -rc, rc == -EACCES ? "无权访问他人作业" : "作业不存在");
                            break;
                        }
                        buf_t b;
                        buf_init(&b);
                        srv_job_json(id, &b);
                        send_json(fd, P_RSP_JOB, &b);
                        buf_free(&b);
                        break;
                    }
                    case P_REQ_LIST_JOBS: {
                        kv_t kv[KV_MAX];
                        int n = kv_parse((const char *)payload, hdr.len, kv, KV_MAX);
                        const char *owner = kv_get(kv, n, "owner");
                        if (role != ROLE_ADMIN) owner = user; /* 普通用户只能看自己的 */
                        buf_t b;
                        buf_init(&b);
                        srv_list_jobs_json(owner, &b);
                        send_json(fd, P_RSP_LIST_JOBS, &b);
                        buf_free(&b);
                        break;
                    }
                    case P_REQ_TILE_HISTORY: {
                        kv_t kv[KV_MAX];
                        int n = kv_parse((const char *)payload, hdr.len, kv, KV_MAX);
                        uint32_t id = (uint32_t)kv_get_int(kv, n, "job_id", 0);
                        uint32_t ti = (uint32_t)kv_get_int(kv, n, "tile_idx", 0);
                        int rc = srv_job_access(id, user, role);
                        if (rc != 0) {
                            send_error(fd, -rc, rc == -EACCES ? "无权访问他人作业" : "作业不存在");
                            break;
                        }
                        buf_t b;
                        buf_init(&b);
                        srv_tile_history_json(id, ti, &b);
                        send_json(fd, P_RSP_TILE_HISTORY, &b);
                        buf_free(&b);
                        break;
                    }
                    case P_REQ_STATE: {
                        buf_t b;
                        buf_init(&b);
                        srv_state_json(user, role, &b);
                        send_json(fd, P_RSP_STATE, &b);
                        buf_free(&b);
                        break;
                    }
                    case P_REQ_SUMMARY: {
                        buf_t b;
                        buf_init(&b);
                        srv_summary_text(&b, user, role);
                        send_json(fd, P_RSP_SUMMARY, &b);
                        buf_free(&b);
                        break;
                    }
                    case P_REQ_EVENTS: {
                        kv_t kv[KV_MAX];
                        int n = kv_parse((const char *)payload, hdr.len, kv, KV_MAX);
                        uint64_t since = (uint64_t)kv_get_int(kv, n, "since", 0);
                        buf_t b;
                        buf_init(&b);
                        srv_events_json(user, role, since, &b);
                        send_json(fd, P_RSP_EVENTS, &b);
                        buf_free(&b);
                        break;
                    }
                    case P_REQ_DOWNLOAD:
                        handle_download(fd, payload, hdr.len, user, role);
                        break;
                    case P_REQ_ADMIN:
                        handle_admin(fd, payload, hdr.len, user, role);
                        break;
                    default:
                        send_error(fd, 400, "未知请求类型");
                        break;
                }
                break;
        }
        free(payload);
    }

done:
    if (authed) auth_session_destroy(token);
}

/* =====================================================================
 *                          监听与接受
 * ===================================================================== */

static void *conn_thread(void *arg) {
    conn_t *c = (conn_t *)arg;
    handle_conn(c->fd);
    close(c->fd);
    free(c);
    return NULL;
}

static void *accept_thread(void *arg) {
    (void)arg;
    while (!g_stop) {
        struct sockaddr_in addr;
        socklen_t alen = sizeof addr;
        int fd = accept(g_listen, (struct sockaddr *)&addr, &alen);
        if (fd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

        conn_t *c = (conn_t *)calloc(1, sizeof *c);
        if (!c) {
            close(fd);
            continue;
        }
        c->fd = fd;
        snprintf(c->peer, sizeof c->peer, "%s:%d", inet_ntoa(addr.sin_addr), ntohs(addr.sin_port));

        pthread_t th;
        if (pthread_create(&th, NULL, conn_thread, c) != 0) {
            close(fd);
            free(c);
            continue;
        }
        pthread_detach(th);
    }
    return NULL;
}

int tcp_server_start(const char *bind_addr, int port) {
    if (g_started) return 0;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = (bind_addr && *bind_addr && !str_eq(bind_addr, "0.0.0.0"))
                               ? inet_addr(bind_addr)
                               : INADDR_ANY;
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        int e = -errno;
        close(fd);
        return e;
    }
    if (listen(fd, 64) != 0) {
        int e = -errno;
        close(fd);
        return e;
    }

    g_listen = fd;
    g_stop = 0;
    worker_pool_register_fd(fd); /* fork 出的 worker 必须关闭监听套接字 */
    if (pthread_create(&g_accept, NULL, accept_thread, NULL) != 0) {
        worker_pool_unregister_fd(fd);
        close(fd);
        g_listen = -1;
        return -1;
    }
    g_started = 1;
    LOGI("TCP 服务已启动 %s:%d", bind_addr ? bind_addr : "0.0.0.0", port);
    return 0;
}

void tcp_server_stop(void) {
    if (!g_started) return;
    g_stop = 1;
    if (g_listen >= 0) {
        shutdown(g_listen, SHUT_RDWR);
        close(g_listen);
        worker_pool_unregister_fd(g_listen);
        g_listen = -1;
    }
    pthread_join(g_accept, NULL);
    g_started = 0;
}
