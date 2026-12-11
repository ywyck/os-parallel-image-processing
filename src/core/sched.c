/* sched.c —— 调度线程：派发、接纳、故障恢复、作业收尾（同学 A / C）
 *
 * 这是整个服务端唯一修改"作业/图块/队列/worker"状态的线程。
 * 主循环每轮做三件事：
 *   1. 取一条 worker 事件（READY / RESULT / HEARTBEAT / DEATH）并处理；
 *   2. 看门狗：心跳超时或任务超时则强制终止对应 worker；
 *   3. 派发：给空闲 worker 从就绪队列按策略取图块。
 *
 * 关键不变量
 *   - 图块结果"只计一次"：接纳时在锁内把图块置为 TILE_COMMITTING 并立刻释放
 *     worker，落盘在锁外完成；再次加锁时只有"仍处于 COMMITTING 且尝试号匹配"
 *     才允许置 DONE 并计数。过期结果（尝试号不符、worker 已换任务、作业已失败）
 *     一律丢弃并计入 stale_results。
 *   - 故障恢复闭环：worker 死亡 -> 事件 -> 锁内把在途图块重入队 -> 锁外 waitpid 回收
 *     -> fork 补充新进程 -> 下一轮重新派发。
 *   - 服务端自身崩溃后重启：由 persist_resume_all 扫描文件系统重建状态，
 *     只把"未提交"的图块重新入队，已提交的绝不重算。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "server.h"

#include "fs.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static pthread_t g_thread;
static volatile int g_stop = 0;
static int g_started = 0;

/* 故障注入表：slot -> 下一次派发附带的故障类型 */
static int g_fault[WORKER_MAX];

void sched_inject_fault(int slot, int kind) {
    if (slot < 0 || slot >= WORKER_MAX) return;
    g_fault[slot] = kind;
}

int sched_get_fault(int slot) {
    if (slot < 0 || slot >= WORKER_MAX) return 0;
    return g_fault[slot];
}

static void sleep_ms(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

/* =====================================================================
 *                          worker 启动 / 补充
 * ===================================================================== */

#define RESPAWN_RETRY_MS  1000
#define START_TIMEOUT_MS  5000
#define SPAWN_ATTEMPTS    5

/* 0 表示无需重试；否则是下次允许重试的单调时钟时刻 */
static uint64_t g_respawn_at[WORKER_MAX];
static int      g_respawn_fail[WORKER_MAX];

int sched_spawn_worker(int slot, int is_respawn) {
    server_t *s = srv();
    if (slot < 0 || slot >= WORKER_MAX) return -EINVAL;

    int rc = -EAGAIN;
    for (int attempt = 0; attempt < SPAWN_ATTEMPTS; attempt++) {
        rc = worker_pool_spawn(slot);
        if (rc == 0) break;
        /* 多线程进程里 fork 可能短暂失败（例如 EAGAIN），退避后重试 */
        sleep_ms(30 * (attempt + 1));
    }

    if (rc != 0) {
        pthread_mutex_lock(&s->lock);
        if (slot < s->worker_count) s->workers[slot].state = WS_DEAD;
        pthread_mutex_unlock(&s->lock);
        /* 指数退避：1s、2s、4s……最大 30s，避免失败时刷屏 */
        int n = g_respawn_fail[slot]++;
        uint64_t delay = (uint64_t)RESPAWN_RETRY_MS << (n > 5 ? 5 : n);
        if (delay > 30000) delay = 30000;
        g_respawn_at[slot] = mono_ms() + delay;
        LOGW("启动 worker %d 失败(%s)，%llu ms 后自动重试（已失败 %d 次）", slot, strerror(-rc),
             (unsigned long long)delay, n + 1);
        srv_emit("WORKER_SPAWN_FAIL", 0, 0, 0, slot, -1, "%s", strerror(-rc));
        return rc;
    }

    int newpid = -1, respawns = 0;
    pthread_mutex_lock(&s->lock);
    if (slot < s->worker_count) {
        srv_worker_t *w = &s->workers[slot];
        w->state = WS_STARTING;
        w->pid = worker_pool_pid(slot);
        w->started_ms = now_ms();
        w->last_seen_ms = mono_ms();
        w->tasks_done = 0;
        w->job_id = w->tile_idx = w->attempt = 0;
        w->preempt_flag = 0;
        w->timeout_flag = 0;
        if (is_respawn) {
            w->respawns++;
            s->metrics.worker_respawns++;
        }
        newpid = w->pid;
        respawns = w->respawns;
    }
    pthread_mutex_unlock(&s->lock);
    g_respawn_at[slot] = 0;
    g_respawn_fail[slot] = 0;

    if (is_respawn)
        srv_emit("WORKER_RESPAWN", 0, 0, 0, slot, newpid, "respawns=%d", respawns);
    return 0;
}

/** 巡检：重试之前失败的补充，并处理"fork 成功但迟迟没有 READY"的 worker。 */
void sched_housekeep(void) {
    server_t *s = srv();
    uint64_t mono = mono_ms();

    for (int slot = 0; slot < WORKER_MAX; slot++) {
        if (g_respawn_at[slot] && mono >= g_respawn_at[slot]) {
            g_respawn_at[slot] = 0;
            sched_spawn_worker(slot, 1);
        }
    }

    int victim = -1, pid = -1;
    pthread_mutex_lock(&s->lock);
    uint64_t wall = now_ms();
    for (int i = 0; i < s->worker_count; i++) {
        srv_worker_t *w = &s->workers[i];
        if (w->state != WS_STARTING) continue;
        if (w->started_ms && wall - w->started_ms > START_TIMEOUT_MS) {
            victim = i;
            pid = w->pid;
            w->timeout_flag = 1;
            break;
        }
    }
    pthread_mutex_unlock(&s->lock);

    if (victim >= 0) {
        srv_emit("WORKER_START_TIMEOUT", 0, 0, 0, victim, pid, "启动超过 %d ms 未就绪，强制终止",
                 START_TIMEOUT_MS);
        worker_pool_kill(victim, SIGKILL);
    }
}

/* =====================================================================
 *                          内部工具
 * ===================================================================== */

static attempt_rec_t *find_attempt(job_t *job, uint32_t tile_idx, uint32_t attempt) {
    for (attempt_rec_t *a = job->attempts; a; a = a->next)
        if (a->tile_idx == tile_idx && a->attempt == attempt) return a;
    return NULL;
}

static void fail_job_locked(job_t *job, const char *fmt, ...) {
    server_t *s = srv();
    char reason[64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(reason, sizeof reason, fmt, ap);
    va_end(ap);

    q_remove_job(job->id);
    job->state = JOB_FAILED;
    str_copy(job->fail_reason, sizeof job->fail_reason, reason);
    job->done_ms = now_ms();
    s->metrics.jobs_failed++;
    srv_emit("JOB_FAILED", job->id, 0, 0, -1, 0, "%s", reason);
}

/** 把图块放回就绪队列；超过重试上限则整个作业失败。调用方必须持锁。 */
static void requeue_tile_locked(job_t *job, srv_tile_t *t, const char *reason) {
    server_t *s = srv();
    t->retries++;
    s->metrics.tiles_retried++;
    if ((int)t->retries > s->cfg.max_retries) {
        fail_job_locked(job, "图块 %u 重试 %u 次仍失败: %s", t->idx, t->retries, reason);
        return;
    }
    t->state = TILE_QUEUED;
    t->slot = -1;
    t->pid = -1;
    t->enqueue_ms = now_ms();
    q_push(job->id, t->idx, job->priority);
    srv_emit("TILE_REQUEUE", job->id, t->idx, t->attempt, -1, -1, "retries=%u %s", t->retries,
             reason);
}

/* =====================================================================
 *                          作业收尾（拼图）
 * ===================================================================== */

static void finalize_job(uint32_t job_id) {
    server_t *s = srv();
    job_t *view = NULL;

    pthread_mutex_lock(&s->lock);
    job_t *job = srv_find_job(job_id);
    if (!job || job->state != JOB_COMPLETING) {
        pthread_mutex_unlock(&s->lock);
        return;
    }
    view = (job_t *)malloc(sizeof *view);
    if (view) *view = *job; /* 浅拷贝：只需要几何与参数，tiles 数组指向同一块内存 */
    pthread_mutex_unlock(&s->lock);

    if (!view) return;

    img_t result;
    memset(&result, 0, sizeof result);
    int rc = persist_assemble(view, &result);
    uint32_t crc = 0;
    if (rc == 0) {
        crc = crc32_calc(result.px, (size_t)result.w * (size_t)result.h * (size_t)result.channels);
        rc = persist_job_result(view, &result);
    }
    img_free(&result);
    free(view);

    pthread_mutex_lock(&s->lock);
    job = srv_find_job(job_id);
    if (job && job->state == JOB_COMPLETING) {
        if (rc == 0) {
            job->state = JOB_COMPLETED;
            job->done_ms = now_ms();
            s->metrics.jobs_completed++;
            s->metrics.sum_turnaround_ms += (job->done_ms - job->submit_ms);
            persist_job_done_marker(job, crc);
            srv_emit("JOB_DONE", job_id, 0, 0, -1, 0, "tiles=%d turnaround=%llums", job->total,
                     (unsigned long long)(job->done_ms - job->submit_ms));
        } else {
            job->state = JOB_FAILED;
            job->done_ms = now_ms();
            str_copy(job->fail_reason, sizeof job->fail_reason, fs_strerror(rc));
            s->metrics.jobs_failed++;
            srv_emit("JOB_FAILED", job_id, 0, 0, -1, 0, "拼图失败: %s", fs_strerror(rc));
        }
    }
    pthread_mutex_unlock(&s->lock);
}

/* =====================================================================
 *                          事件处理
 * ===================================================================== */

static void handle_ready(worker_event_t *ev) {
    server_t *s = srv();
    int pid = (int)ev->hdr.pid;
    pthread_mutex_lock(&s->lock);
    if (ev->slot >= 0 && ev->slot < s->worker_count) {
        srv_worker_t *w = &s->workers[ev->slot];
        if (w->state == WS_STARTING || w->state == WS_NONE) w->state = WS_IDLE;
        if (pid > 0) w->pid = pid;
        w->last_seen_ms = mono_ms();
    }
    pthread_mutex_unlock(&s->lock);
    srv_emit("WORKER_READY", 0, 0, 0, ev->slot, pid, "worker 就绪");
}

static void handle_heartbeat(worker_event_t *ev) {
    server_t *s = srv();
    pthread_mutex_lock(&s->lock);
    if (ev->slot >= 0 && ev->slot < s->worker_count) s->workers[ev->slot].last_seen_ms = mono_ms();
    pthread_mutex_unlock(&s->lock);
}

static void handle_result(worker_event_t *ev) {
    server_t *s = srv();
    int slot = ev->slot;
    wmsg_hdr_t *h = &ev->hdr;
    uint32_t job_id = h->job_id, tile_idx = h->tile_idx, attempt = h->attempt;
    int pid = (int)h->pid;
    uint8_t *px = ev->payload;
    size_t plen = h->payload_len;

    srv_tile_t tile_copy;
    memset(&tile_copy, 0, sizeof tile_copy);
    int out_ch = 0;

    /* ---------- 1) 锁内校验与接纳 ---------- */
    pthread_mutex_lock(&s->lock);
    if (slot < 0 || slot >= s->worker_count) {
        pthread_mutex_unlock(&s->lock);
        return;
    }
    srv_worker_t *w = &s->workers[slot];
    w->last_seen_ms = mono_ms();

    job_t *job = srv_find_job(job_id);
    if (!job || (int)tile_idx >= job->total) {
        s->metrics.stale_results++;
        pthread_mutex_unlock(&s->lock);
        srv_emit("RESULT_STALE", job_id, tile_idx, attempt, slot, pid, "作业或图块不存在");
        return;
    }
    srv_tile_t *t = &job->tiles[tile_idx];
    if (job->state == JOB_FAILED || job->state == JOB_COMPLETED) {
        s->metrics.stale_results++;
        if (w->state == WS_BUSY && w->attempt == attempt) {
            w->state = WS_IDLE;
            w->job_id = w->tile_idx = w->attempt = 0;
        }
        pthread_mutex_unlock(&s->lock);
        srv_emit("RESULT_STALE", job_id, tile_idx, attempt, slot, pid, "作业已结束（%s）",
                 srv_state_name(job->state));
        return;
    }
    if (w->state != WS_BUSY || w->job_id != job_id || w->tile_idx != tile_idx ||
        w->attempt != attempt || t->attempt != attempt || t->state != TILE_RUNNING ||
        t->committed) {
        s->metrics.stale_results++;
        pthread_mutex_unlock(&s->lock);
        srv_emit("RESULT_STALE", job_id, tile_idx, attempt, slot, pid,
                 "过期结果：worker=%s/%u 图块=%s/%u committed=%d",
                 srv_worker_state_name(w->state), w->attempt, srv_tile_state_name(t->state),
                 t->attempt, t->committed);
        return;
    }

    /* 立刻释放 worker，让它可以马上接下一个图块（落盘在锁外做） */
    w->state = WS_IDLE;
    w->tasks_done++;
    w->job_id = w->tile_idx = w->attempt = 0;

    out_ch = op_out_channels(job->op, job->channels);
    size_t expect = (size_t)t->w * (size_t)t->h * (size_t)out_ch;
    const char *why = NULL;
    if (h->status != WSTATUS_OK) why = "worker 返回错误状态";
    else if (plen != expect) why = "结果长度不符";
    else if ((uint32_t)out_ch != h->out_channels) why = "结果通道数不符";
    else if (!px) why = "结果负载为空";
    else if (crc32_calc(px, plen) != h->payload_crc) why = "结果校验和不符";

    if (why) {
        s->metrics.tiles_failed++;
        srv_attempt_end(job, find_attempt(job, tile_idx, attempt), ATT_INVALID, why);
        srv_emit("TILE_INVALID", job_id, tile_idx, attempt, slot, pid,
                 "%s (status=%u len=%zu expect=%zu)", why, h->status, plen, expect);
        requeue_tile_locked(job, t, why);
        pthread_mutex_unlock(&s->lock);
        return;
    }

    t->state = TILE_COMMITTING;
    tile_copy = *t;
    pthread_mutex_unlock(&s->lock);

    /* ---------- 2) 锁外落盘 ---------- */
    uint32_t crc = h->payload_crc;
    int rc = persist_tile_commit(job_id, tile_idx, attempt, pid, &tile_copy, px, plen, crc);

    /* ---------- 3) 锁内结算 ---------- */
    pthread_mutex_lock(&s->lock);
    job = srv_find_job(job_id);
    int need_assemble = 0;
    if (job && (int)tile_idx < job->total) {
        t = &job->tiles[tile_idx];
        if (t->state == TILE_COMMITTING && t->attempt == attempt && !t->committed) {
            if (rc == 0) {
                t->state = TILE_DONE;
                t->committed = 1;
                t->crc = crc;
                t->end_ms = now_ms();
                t->slot = slot;
                t->pid = pid;
                job->committed++;
                s->metrics.tiles_committed++;
                srv_attempt_end(job, find_attempt(job, tile_idx, attempt), ATT_OK, "");
                srv_emit("TILE_DONE", job_id, tile_idx, attempt, slot, pid, "进度 %d/%d",
                         job->committed, job->total);
                if (job->committed == job->total && job->state != JOB_COMPLETING &&
                    job->state != JOB_COMPLETED && job->state != JOB_FAILED) {
                    job->state = JOB_COMPLETING;
                    need_assemble = 1;
                }
            } else {
                s->metrics.tiles_failed++;
                srv_attempt_end(job, find_attempt(job, tile_idx, attempt), ATT_INVALID, "落盘失败");
                srv_emit("TILE_COMMIT_FAIL", job_id, tile_idx, attempt, slot, pid, "%s",
                         fs_strerror(rc));
                requeue_tile_locked(job, t, "落盘失败");
            }
        } else {
            s->metrics.stale_results++;
            srv_emit("RESULT_STALE", job_id, tile_idx, attempt, slot, pid, "落盘期间状态已变化");
        }
    }
    pthread_mutex_unlock(&s->lock);

    if (need_assemble) finalize_job(job_id);
}

static void handle_death(worker_event_t *ev) {
    server_t *s = srv();
    int slot = ev->slot;
    if (slot < 0 || slot >= WORKER_MAX) return;

    int was_busy = 0, preempt = 0, timeout = 0, pid = -1;
    uint32_t job_id = 0, tile_idx = 0, attempt = 0;

    pthread_mutex_lock(&s->lock);
    if (slot >= s->worker_count) {
        pthread_mutex_unlock(&s->lock);
        return;
    }
    srv_worker_t *w = &s->workers[slot];
    if (w->state == WS_DEAD || w->state == WS_NONE) {
        pthread_mutex_unlock(&s->lock);
        return;
    }
    was_busy = (w->state == WS_BUSY);
    preempt = w->preempt_flag;
    timeout = w->timeout_flag;
    job_id = w->job_id;
    tile_idx = w->tile_idx;
    attempt = w->attempt;
    pid = w->pid;
    w->state = WS_DEAD;
    w->preempt_flag = 0;
    w->timeout_flag = 0;
    s->metrics.worker_deaths++;

    if (was_busy) {
        job_t *job = srv_find_job(job_id);
        if (job && (int)tile_idx < job->total) {
            srv_tile_t *t = &job->tiles[tile_idx];
            if (!t->committed && t->state == TILE_RUNNING && t->attempt == attempt) {
                int st = preempt ? ATT_PREEMPT : (timeout ? ATT_TIMEOUT : ATT_WORKER_EXIT);
                const char *why = preempt ? "被高优先级作业抢占"
                                          : (timeout ? "心跳或任务超时" : "worker 进程退出");
                srv_attempt_end(job, find_attempt(job, tile_idx, attempt), st, why);
                srv_emit("WORKER_DEATH", job_id, tile_idx, attempt, slot, pid,
                         "在途图块重入队（%s）", why);
                requeue_tile_locked(job, t, why);
            }
        }
    }
    pthread_mutex_unlock(&s->lock);

    /* ---------- 锁外回收 + 补充新进程 ---------- */
    int status = -1;
    worker_pool_reap(slot, &status);
    srv_emit("WORKER_REAP", 0, 0, 0, slot, pid, "exit_status=%d", status);

    sched_spawn_worker(slot, 1);
}

/* =====================================================================
 *                          看门狗
 * ===================================================================== */

static void watchdog(void) {
    server_t *s = srv();
    uint64_t mono = mono_ms();
    uint64_t wall = now_ms();
    int victim = -1, pid = -1;
    const char *why = NULL;

    pthread_mutex_lock(&s->lock);
    for (int i = 0; i < s->worker_count; i++) {
        srv_worker_t *w = &s->workers[i];
        if (w->state != WS_BUSY) continue;
        int hb = (w->last_seen_ms && mono - w->last_seen_ms > (uint64_t)s->cfg.heartbeat_timeout_ms);
        int tt = (w->dispatch_ms && wall - w->dispatch_ms > (uint64_t)s->cfg.task_timeout_ms);
        if (hb || tt) {
            victim = i;
            pid = w->pid;
            why = hb ? "心跳超时" : "任务超时";
            w->timeout_flag = 1;
            break;
        }
    }
    pthread_mutex_unlock(&s->lock);

    if (victim >= 0) {
        srv_emit("WORKER_TIMEOUT", 0, 0, 0, victim, pid, "%s，强制终止", why);
        worker_pool_kill(victim, SIGKILL);
    }
}

/* =====================================================================
 *                          派发
 * ===================================================================== */

typedef struct {
    uint32_t job_id, tile_idx, attempt;
    int      slot, pid;
    int      x, y, w, h;
    int      op, channels, halo;
    int      delay_ms;
} dispatch_t;

static int send_task(const dispatch_t *d) {
    img_t img;
    memset(&img, 0, sizeof img);
    int rc = srv_job_input(d->job_id, &img);
    if (rc != 0) return rc;

    int pad_w = d->w + 2 * d->halo;
    int pad_h = d->h + 2 * d->halo;
    size_t plen = (size_t)pad_w * (size_t)pad_h * (size_t)d->channels;
    uint8_t *pad = (uint8_t *)malloc(plen ? plen : 1);
    if (!pad) {
        img_free(&img);
        return -ENOMEM;
    }
    rc = img_extract_padded(&img, d->x, d->y, d->w, d->h, d->halo, pad);
    img_free(&img);
    if (rc != 0) {
        free(pad);
        return rc;
    }

    wmsg_hdr_t h;
    memset(&h, 0, sizeof h);
    h.magic = WMSG_MAGIC;
    h.type = WMSG_TASK;
    h.job_id = d->job_id;
    h.tile_idx = d->tile_idx;
    h.attempt = d->attempt;
    h.op = (uint32_t)d->op;
    h.x = (uint32_t)d->x;
    h.y = (uint32_t)d->y;
    h.w = (uint32_t)d->w;
    h.h = (uint32_t)d->h;
    h.halo = (uint32_t)d->halo;
    h.channels = (uint32_t)d->channels;
    h.out_channels = (uint32_t)op_out_channels((op_t)d->op, d->channels);
    h.pad_w = (uint32_t)pad_w;
    h.pad_h = (uint32_t)pad_h;
    h.payload_len = (uint32_t)plen;
    h.payload_crc = crc32_calc(pad, plen);
    h.delay_ms = (uint32_t)d->delay_ms;
    h.fault = (uint32_t)sched_get_fault(d->slot);

    rc = worker_pool_send_task(d->slot, &h, pad);
    free(pad);
    return rc;
}

static void dispatch(void) {
    server_t *s = srv();
    dispatch_t todo[WORKER_MAX];
    int ntodo = 0;

    pthread_mutex_lock(&s->lock);
    if (s->paused || s->shutting_down || s->restoring || s->backing_up) {
        pthread_mutex_unlock(&s->lock);
        return;
    }
    for (int slot = 0; slot < s->worker_count && ntodo < WORKER_MAX; slot++) {
        srv_worker_t *w = &s->workers[slot];
        while (w->state == WS_IDLE) {
            qentry_t *e = q_pop_best();
            if (!e) break;
            job_t *job = srv_find_job(e->job_id);
            if (!job || (int)e->tile_idx >= job->total || job->state == JOB_FAILED ||
                job->state == JOB_COMPLETED) {
                free(e);
                continue;
            }
            srv_tile_t *t = &job->tiles[e->tile_idx];
            if (t->state != TILE_QUEUED || t->committed) {
                free(e);
                continue;
            }
            free(e);

            uint64_t tnow = now_ms();
            t->attempt++;
            t->state = TILE_RUNNING;
            t->slot = slot;
            t->pid = w->pid;
            t->dispatch_ms = tnow;
            w->state = WS_BUSY;
            w->job_id = job->id;
            w->tile_idx = t->idx;
            w->attempt = t->attempt;
            w->dispatch_ms = tnow;
            w->last_seen_ms = mono_ms();
            if (job->state == JOB_QUEUED) job->state = JOB_RUNNING;
            if (!job->first_dispatch_ms) job->first_dispatch_ms = tnow;

            s->metrics.tiles_dispatched++;
            uint64_t wait = tnow >= t->enqueue_ms ? tnow - t->enqueue_ms : 0;
            if (job->priority) {
                s->metrics.sum_wait_high_ms += wait;
                s->metrics.cnt_wait_high++;
            } else {
                s->metrics.sum_wait_normal_ms += wait;
                s->metrics.cnt_wait_normal++;
            }
            srv_attempt_begin(job, t->idx, t->attempt, slot, w->pid, tnow);

            dispatch_t *d = &todo[ntodo++];
            d->job_id = job->id;
            d->tile_idx = t->idx;
            d->attempt = t->attempt;
            d->slot = slot;
            d->pid = w->pid;
            d->x = t->x;
            d->y = t->y;
            d->w = t->w;
            d->h = t->h;
            d->op = (int)job->op;
            d->channels = job->channels;
            d->halo = op_radius(job->op);
            d->delay_ms = s->demo_delay_ms;

            srv_emit("TILE_DISPATCH", job->id, t->idx, t->attempt, slot, w->pid,
                     "op=%s %dx%d wait=%llums", op_name(job->op), t->w, t->h,
                     (unsigned long long)wait);
            break;
        }
    }
    pthread_mutex_unlock(&s->lock);

    for (int i = 0; i < ntodo; i++) {
        dispatch_t *d = &todo[i];
        int rc = send_task(d);
        if (rc == 0) continue;

        pthread_mutex_lock(&s->lock);
        job_t *job = srv_find_job(d->job_id);
        srv_worker_t *w = &s->workers[d->slot];
        if (job && (int)d->tile_idx < job->total) {
            srv_tile_t *t = &job->tiles[d->tile_idx];
            if (t->state == TILE_RUNNING && t->attempt == d->attempt && !t->committed) {
                s->metrics.tiles_failed++;
                srv_attempt_end(job, find_attempt(job, d->tile_idx, d->attempt), ATT_WORKER_EXIT,
                                "派发失败");
                requeue_tile_locked(job, t, "派发失败");
            }
        }
        if (w->state == WS_BUSY && w->attempt == d->attempt) {
            w->state = WS_IDLE;
            w->job_id = w->tile_idx = w->attempt = 0;
        }
        pthread_mutex_unlock(&s->lock);
        srv_emit("DISPATCH_FAIL", d->job_id, d->tile_idx, d->attempt, d->slot, d->pid, "%s",
                 rc < 0 ? strerror(-rc) : "未知错误");
    }
}

/* =====================================================================
 *                          抢占
 * ===================================================================== */

void sched_notify_high_priority(void) {
    server_t *s = srv();

    int victim = -1, pid = -1;
    pthread_mutex_lock(&s->lock);
    if (s->policy != POLICY_PREEMPT ||
        s->paused || s->backing_up || s->restoring || s->shutting_down ||
        q_count_priority(1) <= 0) {
        pthread_mutex_unlock(&s->lock);
        return;
    }
    /* 有空闲 worker 时无需抢占，等派发即可 */
    for (int i = 0; i < s->worker_count; i++)
        if (s->workers[i].state == WS_IDLE) {
            pthread_mutex_unlock(&s->lock);
            return;
        }
    uint64_t newest = 0;
    for (int i = 0; i < s->worker_count; i++) {
        srv_worker_t *w = &s->workers[i];
        if (w->state != WS_BUSY || w->preempt_flag) continue;
        job_t *job = srv_find_job(w->job_id);
        if (!job || job->priority != 0) continue;
        if (victim < 0 || w->dispatch_ms > newest) {
            victim = i;
            newest = w->dispatch_ms;
            pid = w->pid;
        }
    }
    if (victim >= 0) {
        s->workers[victim].preempt_flag = 1;
        s->metrics.preemptions++;
    }
    pthread_mutex_unlock(&s->lock);

    if (victim >= 0) {
        srv_emit("PREEMPT", 0, 0, 0, victim, pid, "高优先级作业到达，抢占低优先级图块");
        worker_pool_kill(victim, SIGKILL);
    }
}

/* =====================================================================
 *                          入队
 * ===================================================================== */

void sched_enqueue_job(job_t *job) {
    uint64_t tnow = now_ms();
    for (int i = 0; i < job->total; i++) {
        srv_tile_t *t = &job->tiles[i];
        if (t->committed || t->state != TILE_QUEUED) continue;
        t->enqueue_ms = tnow;
        q_push(job->id, (uint32_t)i, job->priority);
    }
}

/* =====================================================================
 *                          线程主体
 * ===================================================================== */

static void abort_inflight(void) {
    server_t *s = srv();
    int n = 0;
    pthread_mutex_lock(&s->lock);
    for (int i = 0; i < s->worker_count; i++) {
        srv_worker_t *w = &s->workers[i];
        if (w->state != WS_BUSY) {
            w->state = WS_NONE;
            continue;
        }
        job_t *job = srv_find_job(w->job_id);
        if (job && (int)w->tile_idx < job->total) {
            srv_tile_t *t = &job->tiles[w->tile_idx];
            if (t->state == TILE_RUNNING && t->attempt == w->attempt && !t->committed) {
                srv_attempt_end(job, find_attempt(job, w->tile_idx, w->attempt), ATT_ABORTED,
                                "服务端关闭");
                t->state = TILE_QUEUED;
                t->slot = -1;
                t->pid = -1;
                n++;
            }
        }
        w->state = WS_NONE;
    }
    pthread_mutex_unlock(&s->lock);
    srv_emit("SCHED_STOP", 0, 0, 0, -1, 0, "调度线程停止，%d 个在途图块留待重启续跑", n);
}

static void *sched_main(void *arg) {
    (void)arg;
    server_t *s = srv();
    while (!g_stop) {
        worker_event_t ev;
        int rc = worker_pool_pop_event(&ev, 100);
        if (rc == 1) {
            switch (ev.kind) {
                case WE_READY:     handle_ready(&ev); break;
                case WE_RESULT:    handle_result(&ev); break;
                case WE_HEARTBEAT: handle_heartbeat(&ev); break;
                case WE_DEATH:     handle_death(&ev); break;
                default: break;
            }
            worker_event_free(&ev);
        } else if (rc < 0) {
            sleep_ms(50);
        }
        if (g_stop) break;
        watchdog();
        sched_housekeep();
        dispatch();
        (void)s;
    }
    return NULL;
}

int sched_start(void) {
    if (g_started) return 0;
    g_stop = 0;
    if (pthread_create(&g_thread, NULL, sched_main, NULL) != 0) return -1;
    g_started = 1;
    LOGI("调度线程已启动");
    return 0;
}

void sched_stop(void) {
    if (!g_started) return;
    g_stop = 1;
    pthread_join(g_thread, NULL);
    g_started = 0;
    abort_inflight();
}
