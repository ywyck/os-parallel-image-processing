/* state.c —— 服务端全局状态、作业提交、事件、查询与管理操作（同学 A）
 *
 * 约定
 *   - 除 srv_submit / srv_job_input / 管理操作外，本文件导出的"查询"函数
 *     内部自行加锁，调用方不得持锁调用。
 *   - 队列与尝试记录函数（q_* / srv_attempt_*）要求调用方已持锁。
 *   - srv_emit 使用独立的 ev_lock，允许在持有 lock 时调用。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "server.h"

#include "fs.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static server_t G;

server_t *srv(void) { return &G; }

/* =====================================================================
 *                          名称转换
 * ===================================================================== */

const char *srv_state_name(int state) {
    switch (state) {
        case JOB_QUEUED:     return "queued";
        case JOB_RUNNING:    return "running";
        case JOB_COMPLETING: return "completing";
        case JOB_COMPLETED:  return "completed";
        case JOB_FAILED:     return "failed";
        default:             return "unknown";
    }
}

const char *srv_tile_state_name(int state) {
    switch (state) {
        case TILE_QUEUED:     return "queued";
        case TILE_RUNNING:    return "running";
        case TILE_COMMITTING: return "committing";
        case TILE_DONE:       return "done";
        default:              return "unknown";
    }
}

const char *srv_policy_name(int policy) {
    switch (policy) {
        case POLICY_PRIORITY: return "priority";
        case POLICY_FIFO:     return "fifo";
        case POLICY_PREEMPT:  return "preempt";
        default:              return "unknown";
    }
}

const char *srv_attempt_name(int status) {
    switch (status) {
        case ATT_RUNNING:     return "running";
        case ATT_OK:          return "ok";
        case ATT_WORKER_EXIT: return "worker_exit";
        case ATT_TIMEOUT:     return "timeout";
        case ATT_STALE:       return "stale";
        case ATT_INVALID:     return "invalid";
        case ATT_PREEMPT:     return "preempt";
        case ATT_ABORTED:     return "aborted";
        default:              return "unknown";
    }
}

const char *srv_worker_state_name(int state) {
    switch (state) {
        case WS_NONE:     return "none";
        case WS_STARTING: return "starting";
        case WS_IDLE:     return "idle";
        case WS_BUSY:     return "busy";
        case WS_DEAD:     return "dead";
        default:          return "unknown";
    }
}

static void seterr(char *err, size_t n, const char *fmt, ...) {
    if (!err || !n) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, n, fmt, ap);
    va_end(ap);
}

/* =====================================================================
 *                          JSON 辅助
 * ===================================================================== */

void json_str(buf_t *b, const char *s) {
    if (!s) s = "";
    buf_append_str(b, "\"");
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
            case '"':  buf_append_str(b, "\\\""); break;
            case '\\': buf_append_str(b, "\\\\"); break;
            case '\n': buf_append_str(b, "\\n"); break;
            case '\r': buf_append_str(b, "\\r"); break;
            case '\t': buf_append_str(b, "\\t"); break;
            default:
                if (*p < 0x20) buf_printf(b, "\\u%04x", (unsigned)*p);
                else buf_append(b, p, 1);
        }
    }
    buf_append_str(b, "\"");
}

void json_kv_str(buf_t *b, const char *k, const char *v) {
    buf_printf(b, "\"%s\": ", k);
    json_str(b, v);
}

void json_kv_int(buf_t *b, const char *k, long v) { buf_printf(b, "\"%s\": %ld", k, v); }
void json_kv_u64(buf_t *b, const char *k, uint64_t v) { buf_printf(b, "\"%s\": %llu", k, (unsigned long long)v); }

/* =====================================================================
 *                          输入图像缓存
 * ===================================================================== */

#define IC_MAX 6

static struct {
    int      valid;
    uint32_t job_id;
    img_t    img;
    uint64_t last_ms;
} IC[IC_MAX];

static void input_cache_clear(void) {
    server_t *s = srv();
    pthread_mutex_lock(&s->input_lock);
    for (int i = 0; i < IC_MAX; i++) {
        if (IC[i].valid) {
            img_free(&IC[i].img);
            IC[i].valid = 0;
        }
    }
    pthread_mutex_unlock(&s->input_lock);
}

int srv_job_input(uint32_t job_id, img_t *out) {
    server_t *s = srv();
    char path[SRV_PATH_MAX];

    pthread_mutex_lock(&s->lock);
    job_t *j = srv_find_job(job_id);
    if (!j) {
        pthread_mutex_unlock(&s->lock);
        return -ENOENT;
    }
    str_copy(path, sizeof path, j->input_path);
    pthread_mutex_unlock(&s->lock);

    pthread_mutex_lock(&s->input_lock);
    for (int i = 0; i < IC_MAX; i++) {
        if (IC[i].valid && IC[i].job_id == job_id) {
            IC[i].last_ms = now_ms();
            int rc = img_clone(&IC[i].img, out);
            pthread_mutex_unlock(&s->input_lock);
            return rc;
        }
    }

    uint8_t *data = NULL;
    size_t len = 0;
    int rc = fs_read_verified(path, (void **)&data, &len);
    if (rc != 0) {
        pthread_mutex_unlock(&s->input_lock);
        LOGW("读取作业 %u 输入失败: %s", job_id, fs_strerror(rc));
        return rc;
    }
    img_t tmp;
    memset(&tmp, 0, sizeof tmp);
    rc = img_from_mem(data, len, &tmp, NULL);
    free(data);
    if (rc != 0) {
        pthread_mutex_unlock(&s->input_lock);
        return rc;
    }

    int slot = 0;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < IC_MAX; i++) {
        if (!IC[i].valid) { slot = i; break; }
        if (IC[i].last_ms < oldest) { oldest = IC[i].last_ms; slot = i; }
    }
    if (IC[slot].valid) img_free(&IC[slot].img);
    IC[slot].valid = 1;
    IC[slot].job_id = job_id;
    IC[slot].img = tmp;
    IC[slot].last_ms = now_ms();

    rc = img_clone(&tmp, out);
    pthread_mutex_unlock(&s->input_lock);
    return rc;
}

/* =====================================================================
 *                          作业对象
 * ===================================================================== */

job_t *srv_find_job(uint32_t job_id) {
    server_t *s = srv();
    for (int i = 0; i < s->job_count; i++)
        if (s->jobs[i] && s->jobs[i]->id == job_id) return s->jobs[i];
    return NULL;
}

/* Caller holds s->lock. Unknown jobs are never visible to ordinary users. */
static int job_visible_locked(uint32_t job_id, const char *user, int role) {
    if (role == ROLE_ADMIN) return 1;
    job_t *j = srv_find_job(job_id);
    return j && user && str_eq(j->owner, user);
}

int srv_job_access(uint32_t job_id, const char *user, int role) {
    server_t *s = srv();
    int rc = -ENOENT;
    pthread_mutex_lock(&s->lock);
    job_t *j = srv_find_job(job_id);
    if (j) {
        if (job_visible_locked(job_id, user, role)) rc = 0;
        else rc = -EACCES;
    }
    pthread_mutex_unlock(&s->lock);
    return rc;
}

void srv_job_free(job_t *job) {    if (!job) return;
    attempt_rec_t *a = job->attempts;
    while (a) {
        attempt_rec_t *n = a->next;
        free(a);
        a = n;
    }
    free(job->tiles);
    free(job);
}

attempt_rec_t *srv_attempt_begin(job_t *job, uint32_t tile_idx, uint32_t attempt, int slot, int pid,
                                 uint64_t dispatch_ms) {
    attempt_rec_t *r = (attempt_rec_t *)calloc(1, sizeof *r);
    if (!r) return NULL;
    r->job_id = job->id;
    r->tile_idx = tile_idx;
    r->attempt = attempt;
    r->slot = slot;
    r->pid = pid;
    r->dispatch_ms = dispatch_ms;
    r->status = ATT_RUNNING;
    r->next = job->attempts;
    job->attempts = r;
    job->attempt_count++;
    return r;
}

void srv_attempt_end(job_t *job, attempt_rec_t *rec, int status, const char *reason) {
    if (!rec) return;
    rec->end_ms = now_ms();
    rec->status = status;
    str_copy(rec->reason, sizeof rec->reason, reason ? reason : "");
    persist_attempt_log(job->id, rec);
}

/* =====================================================================
 *                          就绪队列
 * ===================================================================== */

void q_push(uint32_t job_id, uint32_t tile_idx, int priority) {
    server_t *s = srv();
    qentry_t *e = (qentry_t *)calloc(1, sizeof *e);
    if (!e) return;
    e->job_id = job_id;
    e->tile_idx = tile_idx;
    e->priority = priority;
    e->seq = ++s->qseq;
    e->prev = s->qtail;
    if (s->qtail) s->qtail->next = e; else s->qhead = e;
    s->qtail = e;
    s->qlen++;
}

static void q_unlink(qentry_t *e) {
    server_t *s = srv();
    if (e->prev) e->prev->next = e->next; else s->qhead = e->next;
    if (e->next) e->next->prev = e->prev; else s->qtail = e->prev;
    e->prev = e->next = NULL;
    s->qlen--;
}

/* Shared by dispatch and the queue snapshot: priority first, FIFO on ties. */
static int q_before(const qentry_t *a, const qentry_t *b, int policy) {
    if (policy != POLICY_FIFO && a->priority != b->priority)
        return a->priority > b->priority;
    return a->seq < b->seq;
}

static int q_order_priority(const void *a, const void *b) {
    const qentry_t *x = *(const qentry_t * const *)a, *y = *(const qentry_t * const *)b;
    return q_before(x, y, POLICY_PRIORITY) ? -1 : q_before(y, x, POLICY_PRIORITY) ? 1 : 0;
}

static int q_order_fifo(const void *a, const void *b) {
    const qentry_t *x = *(const qentry_t * const *)a, *y = *(const qentry_t * const *)b;
    return q_before(x, y, POLICY_FIFO) ? -1 : q_before(y, x, POLICY_FIFO) ? 1 : 0;
}

qentry_t *q_pop_best(void) {
    server_t *s = srv();
    if (!s->qhead) return NULL;
    qentry_t *best = s->qhead;
    for (qentry_t *e = s->qhead->next; e; e = e->next) {
        if (q_before(e, best, s->policy)) best = e;
    }
    q_unlink(best);
    return best;
}

int q_remove_job(uint32_t job_id) {
    server_t *s = srv();
    int n = 0;
    qentry_t *e = s->qhead;
    while (e) {
        qentry_t *next = e->next;
        if (e->job_id == job_id) {
            q_unlink(e);
            free(e);
            n++;
        }
        e = next;
    }
    return n;
}

void q_clear(void) {
    server_t *s = srv();
    qentry_t *e = s->qhead;
    while (e) {
        qentry_t *n = e->next;
        free(e);
        e = n;
    }
    s->qhead = s->qtail = NULL;
    s->qlen = 0;
}

int q_count_priority(int priority) {
    server_t *s = srv();
    int n = 0;
    for (qentry_t *e = s->qhead; e; e = e->next)
        if (e->priority == priority) n++;
    return n;
}

/* =====================================================================
 *                          事件
 * ===================================================================== */

void srv_emit(const char *type, uint32_t job_id, uint32_t tile_idx, uint32_t attempt, int slot,
              int pid, const char *fmt, ...) {
    server_t *s = srv();
    if (!s->events) return;

    event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.ts_ms = now_ms();
    str_copy(ev.type, sizeof ev.type, type ? type : "EVENT");
    ev.job_id = job_id;
    ev.tile_idx = tile_idx;
    ev.attempt = attempt;
    ev.slot = slot;
    ev.pid = pid;
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(ev.detail, sizeof ev.detail, fmt, ap);
        va_end(ap);
    }

    pthread_mutex_lock(&s->ev_lock);
    ev.seq = ++s->event_total;
    s->events[s->event_head] = ev;
    s->event_head = (s->event_head + 1) % s->event_cap;
    if (s->event_count < s->event_cap) s->event_count++;
    pthread_mutex_unlock(&s->ev_lock);

    if (fs_is_mounted()) persist_event_log(&ev);
}

/* =====================================================================
 *                          生命周期
 * ===================================================================== */

int srv_init(const server_config_t *cfg) {
    server_t *s = srv();
    memset(s, 0, sizeof *s);
    pthread_mutex_init(&s->lock, NULL);
    pthread_mutex_init(&s->ev_lock, NULL);
    pthread_mutex_init(&s->log_lock, NULL);
    pthread_mutex_init(&s->input_lock, NULL);

    s->cfg = *cfg;
    if (s->cfg.workers < 1) s->cfg.workers = 1;
    if (s->cfg.workers > WORKER_MAX) s->cfg.workers = WORKER_MAX;
    if (s->cfg.tile_size < 8) s->cfg.tile_size = 64;
    if (s->cfg.max_retries < 1) s->cfg.max_retries = SRV_MAX_RETRIES;
    if (s->cfg.heartbeat_timeout_ms < 200) s->cfg.heartbeat_timeout_ms = 2000;
    if (s->cfg.task_timeout_ms < 1000) s->cfg.task_timeout_ms = 60000;
    s->policy = cfg->policy;
    s->demo_delay_ms = cfg->demo_delay_ms;
    s->next_job_id = 1;
    s->event_cap = SRV_EVENT_CAP;
    s->events = (event_t *)calloc((size_t)s->event_cap, sizeof(event_t));
    if (!s->events) return -ENOMEM;

    if (!fs_is_mounted()) {
        if (access(s->cfg.image_path, F_OK) != 0) {
            if (!s->cfg.auto_init) {
                LOGE("镜像不存在且未开启自动格式化: %s", s->cfg.image_path);
                return -ENOENT;
            }
            uint32_t blocks = (uint32_t)((uint64_t)s->cfg.image_mb * 1024u * 1024u / FS_BLOCK_SIZE);
            if (blocks < 64) blocks = 64;
            int rc = fs_format(s->cfg.image_path, blocks, s->cfg.image_inodes);
            if (rc != 0) {
                LOGE("格式化镜像失败: %s", fs_strerror(rc));
                return rc;
            }
            LOGI("已自动格式化新镜像 %s（%u 块, %u inode）", s->cfg.image_path, blocks,
                 s->cfg.image_inodes);
        }
        int rc = fs_mount(s->cfg.image_path);
        if (rc != 0) {
            LOGE("挂载镜像失败: %s（可用 tools/fsck --repair 修复）", fs_strerror(rc));
            return rc;
        }
    }

    fs_mkdir_p(SRV_DIR_META);
    fs_mkdir_p(SRV_DIR_LOGS);
    fs_mkdir_p(SRV_DIR_JOBS);
    fs_cache_configure((uint32_t)(s->cfg.cache_blocks > 0 ? s->cfg.cache_blocks : 0));
    auth_init_users();

    uint32_t nid = 0;
    if (persist_load_next_job_id(&nid) == 0 && nid > 0) s->next_job_id = nid;

    int resumed = persist_resume_all();

    s->start_ms = now_ms();
    s->running = 1;
    LOGI("服务端初始化完成: image=%s workers=%d tile=%d policy=%s 恢复作业=%d next_id=%u",
         s->cfg.image_path, s->cfg.workers, s->cfg.tile_size, srv_policy_name(s->policy), resumed,
         s->next_job_id);
    return 0;
}

int srv_start(void) {
    server_t *s = srv();
    worker_pool_init();

    pthread_mutex_lock(&s->lock);
    s->worker_count = s->cfg.workers;
    for (int i = 0; i < s->worker_count; i++) {
        srv_worker_t *w = &s->workers[i];
        memset(w, 0, sizeof *w);
        w->slot = i;
        w->state = WS_STARTING;
        w->started_ms = now_ms();
    }
    pthread_mutex_unlock(&s->lock);

    for (int i = 0; i < s->worker_count; i++) sched_spawn_worker(i, 0);

    if (sched_start() != 0) return -1;

    if (s->cfg.tcp_port > 0) {
        if (tcp_server_start(s->cfg.bind_addr, s->cfg.tcp_port) != 0)
            LOGW("TCP 服务启动失败（端口 %d）", s->cfg.tcp_port);
    }
    if (s->cfg.http_port > 0) {
        if (http_server_start(s->cfg.bind_addr, s->cfg.http_port, s->cfg.web_root) != 0)
            LOGW("HTTP 服务启动失败（端口 %d）", s->cfg.http_port);
    }
    srv_emit("SERVER_START", 0, 0, 0, -1, 0, "workers=%d tile=%d policy=%s", s->cfg.workers,
             s->cfg.tile_size, srv_policy_name(s->policy));
    return 0;
}

void srv_shutdown(void) {
    server_t *s = srv();
    if (!s->running) return;

    pthread_mutex_lock(&s->lock);
    s->shutting_down = 1;
    s->paused = 1;
    pthread_mutex_unlock(&s->lock);

    tcp_server_stop();
    http_server_stop();
    sched_stop();
    worker_pool_shutdown();

    srv_emit("SERVER_STOP", 0, 0, 0, -1, 0, "graceful shutdown");
    fs_sync();
    fs_unmount();

    pthread_mutex_lock(&s->lock);
    for (int i = 0; i < s->job_count; i++) {
        srv_job_free(s->jobs[i]);
        s->jobs[i] = NULL;
    }
    s->job_count = 0;
    q_clear();
    pthread_mutex_unlock(&s->lock);

    input_cache_clear();
    free(s->events);
    s->events = NULL;
    s->running = 0;
}

void srv_reset_jobs(void) {
    server_t *s = srv();
    pthread_mutex_lock(&s->lock);
    for (int i = 0; i < s->job_count; i++) {
        srv_job_free(s->jobs[i]);
        s->jobs[i] = NULL;
    }
    s->job_count = 0;
    s->next_job_id = 1;
    q_clear();
    s->qseq = 0;
    memset(&s->metrics, 0, sizeof s->metrics);
    memset(s->workers, 0, sizeof s->workers);
    s->worker_count = 0;
    pthread_mutex_unlock(&s->lock);
    input_cache_clear();
}

/* =====================================================================
 *                          作业提交
 * ===================================================================== */

int srv_submit(const char *owner, const uint8_t *img_data, size_t img_len, op_t op, int priority,
               uint32_t *job_id_out, char *err, size_t err_len) {
    server_t *s = srv();
    seterr(err, err_len, "");

    if (!op_is_valid(op)) {
        seterr(err, err_len, "未知处理操作");
        return -EINVAL;
    }
    if (priority != 0) priority = 1;

    img_t img;
    memset(&img, 0, sizeof img);
    int rc = img_from_mem(img_data, img_len, &img, NULL);
    if (rc != 0) {
        seterr(err, err_len, rc == -E2BIG ? "PNG/JPEG 解码后超过 16 Mi 像素"
                                        : "无法解析图像（支持 PNG/JPEG/PPM/PGM/24 位 BMP）");
        return rc;
    }
    if (img.w <= 0 || img.h <= 0 || img.channels <= 0) {
        img_free(&img);
        seterr(err, err_len, "图像尺寸非法");
        return -EINVAL;
    }

    int tile_size = s->cfg.tile_size;
    tile_t *plan = NULL;
    int n = 0;
    rc = img_plan_tiles(img.w, img.h, tile_size, &plan, &n);
    if (rc != 0 || n <= 0) {
        img_free(&img);
        seterr(err, err_len, "切块失败");
        return rc ? rc : -EINVAL;
    }
    if (n > SRV_MAX_TILES) {
        img_free_tiles(plan);
        img_free(&img);
        seterr(err, err_len, "图块数 %d 超过上限 %d，请增大块边长", n, SRV_MAX_TILES);
        return -E2BIG;
    }

    /* 构造作业对象（尚未挂入全局表，其他线程看不到）。 */
    job_t *job = (job_t *)calloc(1, sizeof *job);
    if (!job) {
        img_free_tiles(plan);
        img_free(&img);
        seterr(err, err_len, "内存不足");
        return -ENOMEM;
    }
    uint64_t tnow = now_ms();
    str_copy(job->owner, sizeof job->owner, owner && *owner ? owner : "anonymous");
    job->op = op;
    job->priority = priority;
    job->w = img.w;
    job->h = img.h;
    job->channels = img.channels;
    job->tile_size = tile_size;
    job->total = n;
    job->grid_x = (img.w + tile_size - 1) / tile_size;
    job->grid_y = (img.h + tile_size - 1) / tile_size;
    job->state = JOB_QUEUED;
    job->submit_ms = tnow;

    job->tiles = (srv_tile_t *)calloc((size_t)n, sizeof(srv_tile_t));
    if (!job->tiles) {
        free(job);
        img_free_tiles(plan);
        img_free(&img);
        seterr(err, err_len, "内存不足");
        return -ENOMEM;
    }
    for (int i = 0; i < n; i++) {
        srv_tile_t *t = &job->tiles[i];
        t->idx = (uint32_t)i;
        t->x = plan[i].x;
        t->y = plan[i].y;
        t->w = plan[i].w;
        t->h = plan[i].h;
        t->state = TILE_QUEUED;
        t->slot = -1;
        t->pid = -1;
        t->enqueue_ms = tnow;
    }
    img_free_tiles(plan);
    img_free(&img);

    /* 在持久化前登记整笔提交，让备份和恢复避开未发布的作业目录。 */
    pthread_mutex_lock(&s->lock);
    if (s->backing_up || s->restoring || s->shutting_down) {
        pthread_mutex_unlock(&s->lock);
        seterr(err, err_len, "服务端正在备份、恢复或关闭，请稍后重试");
        srv_job_free(job);
        return -EBUSY;
    }
    if (s->job_count + s->submissions_inflight >= SRV_MAX_JOBS) {
        pthread_mutex_unlock(&s->lock);
        seterr(err, err_len, "作业数量已达上限 %d", SRV_MAX_JOBS);
        srv_job_free(job);
        return -ENOSPC;
    }
    uint32_t id = s->next_job_id++;
    s->submissions_inflight++;
    pthread_mutex_unlock(&s->lock);

    job->id = id;
    snprintf(job->input_path, sizeof job->input_path, "%s/%u/input.img", SRV_DIR_JOBS, id);
    snprintf(job->result_path, sizeof job->result_path, "%s/%u/result.img", SRV_DIR_JOBS, id);
    persist_next_job_id(id + 1);
    rc = persist_job_create(job, img_data, img_len);
    pthread_mutex_lock(&s->lock);
    s->submissions_inflight--;
    if (rc != 0) {
        pthread_mutex_unlock(&s->lock);
        seterr(err, err_len, "持久化作业失败: %s", fs_strerror(rc));
        srv_job_free(job);
        return rc;
    }

    /* 锁内挂表并入队。 */
    s->jobs[s->job_count++] = job;
    s->metrics.jobs_submitted++;
    sched_enqueue_job(job);
    pthread_mutex_unlock(&s->lock);

    srv_emit("JOB_SUBMIT", id, 0, 0, -1, 0, "owner=%s op=%s prio=%d %dx%d tiles=%d grid=%dx%d",
             job->owner, op_name(op), priority, job->w, job->h, job->total, job->grid_x,
             job->grid_y);

    if (priority) sched_notify_high_priority();
    if (job_id_out) *job_id_out = id;
    return 0;
}

/* =====================================================================
 *                          查询：JSON
 * ===================================================================== */

static void job_counts(job_t *j, int *queued, int *running, int *done, long *retries) {
    int q = 0, r = 0, d = 0;
    long rt = 0;
    for (int i = 0; i < j->total; i++) {
        switch (j->tiles[i].state) {
            case TILE_QUEUED:  q++; break;
            case TILE_RUNNING:
            case TILE_COMMITTING: r++; break;
            case TILE_DONE:    d++; break;
        }
        rt += (long)j->tiles[i].retries;
    }
    if (queued) *queued = q;
    if (running) *running = r;
    if (done) *done = d;
    if (retries) *retries = rt;
}

static void job_summary_json(buf_t *out, job_t *j) {
    int queued, running, done;
    long retries;
    job_counts(j, &queued, &running, &done, &retries);
    uint64_t now = now_ms();
    buf_printf(out, "\n    {\"id\": %u, \"owner\": ", j->id);
    json_str(out, j->owner);
    buf_printf(out, ", \"op\": \"%s\", \"op_desc\": ", op_name(j->op));
    json_str(out, op_desc(j->op));
    buf_printf(out,
               ", \"priority\": %d, \"state\": \"%s\", \"w\": %d, \"h\": %d, \"channels\": %d"
               ", \"tile_size\": %d, \"grid_x\": %d, \"grid_y\": %d, \"total\": %d"
               ", \"committed\": %d, \"queued\": %d, \"running\": %d, \"done\": %d"
               ", \"retries\": %ld, \"resumed\": %d"
               ", \"submit_ms\": %llu, \"first_dispatch_ms\": %llu, \"done_ms\": %llu"
               ", \"turnaround_ms\": %llu, \"fail_reason\": ",
               j->priority, srv_state_name(j->state), j->w, j->h, j->channels, j->tile_size,
               j->grid_x, j->grid_y, j->total, j->committed, queued, running, done, retries,
               j->resumed, (unsigned long long)j->submit_ms,
               (unsigned long long)j->first_dispatch_ms, (unsigned long long)j->done_ms,
               (unsigned long long)(j->done_ms ? (j->done_ms - j->submit_ms) : (now - j->submit_ms)));
    json_str(out, j->fail_reason);
    buf_append_str(out, "}");
}

static void metrics_json_locked(buf_t *out) {
    server_t *s = srv();
    metrics_t *m = &s->metrics;
    buf_printf(out,
               "  \"metrics\": {\n"
               "    \"jobs_submitted\": %llu, \"jobs_completed\": %llu, \"jobs_failed\": %llu"
               ", \"jobs_resumed\": %llu\n"
               "    , \"tiles_dispatched\": %llu, \"tiles_committed\": %llu, \"tiles_failed\": %llu"
               ", \"tiles_retried\": %llu, \"stale_results\": %llu\n"
               "    , \"worker_deaths\": %llu, \"worker_respawns\": %llu, \"preemptions\": %llu"
               ", \"policy_switches\": %llu\n"
               "    , \"avg_wait_high_ms\": %llu, \"avg_wait_normal_ms\": %llu"
               ", \"avg_turnaround_ms\": %llu\n"
               "  }",
               (unsigned long long)m->jobs_submitted, (unsigned long long)m->jobs_completed,
               (unsigned long long)m->jobs_failed, (unsigned long long)m->jobs_resumed,
               (unsigned long long)m->tiles_dispatched, (unsigned long long)m->tiles_committed,
               (unsigned long long)m->tiles_failed, (unsigned long long)m->tiles_retried,
               (unsigned long long)m->stale_results, (unsigned long long)m->worker_deaths,
               (unsigned long long)m->worker_respawns, (unsigned long long)m->preemptions,
               (unsigned long long)m->policy_switches,
               (unsigned long long)(m->cnt_wait_high ? m->sum_wait_high_ms / m->cnt_wait_high : 0),
               (unsigned long long)(m->cnt_wait_normal ? m->sum_wait_normal_ms / m->cnt_wait_normal : 0),
               (unsigned long long)(m->jobs_completed ? m->sum_turnaround_ms / m->jobs_completed : 0));
}

void srv_metrics_json(buf_t *out) {
    server_t *s = srv();
    pthread_mutex_lock(&s->lock);
    buf_append_str(out, "{\n");
    metrics_json_locked(out);
    buf_append_str(out, "\n}\n");
    pthread_mutex_unlock(&s->lock);
}

/* Caller holds s->lock. Never publish another user's queue entries. */
static void queue_json_locked(const char *user, int role, buf_t *out) {
    server_t *s = srv();
    qentry_t **entries = s->qlen ? malloc((size_t)s->qlen * sizeof *entries) : NULL;
    int count = 0, visible = 0;
    if (entries) {
        for (qentry_t *e = s->qhead; e; e = e->next) {
            job_t *j = srv_find_job(e->job_id);
            if (!j || e->tile_idx >= (uint32_t)j->total || j->state == JOB_FAILED ||
                j->state == JOB_COMPLETED || j->tiles[e->tile_idx].state != TILE_QUEUED ||
                j->tiles[e->tile_idx].committed) continue;
            entries[count++] = e;
        }
        qsort(entries, (size_t)count, sizeof *entries,
              s->policy == POLICY_FIFO ? q_order_fifo : q_order_priority);
    }
    int hidden_next = count && !job_visible_locked(entries[0]->job_id, user, role);
    buf_printf(out, "  \"queue\": {\"len\": %d, \"high\": %d, \"normal\": %d, "
                    "\"available\": %s, \"next_hidden\": %s, \"items\": [",
               s->qlen, q_count_priority(1), q_count_priority(0),
               s->qlen && !entries ? "false" : "true", hidden_next ? "true" : "false");
    for (int i = 0; i < count; i++) {
        qentry_t *e = entries[i];
        if (!job_visible_locked(e->job_id, user, role)) continue;
        job_t *j = srv_find_job(e->job_id);
        if (visible++) buf_append_str(out, ",");
        buf_printf(out, "{\"job_id\": %u, \"tile_idx\": %u, \"priority\": %d, "
                        "\"enqueue_seq\": %llu, \"enqueue_ms\": %llu, \"next\": %s}",
                   e->job_id, e->tile_idx, e->priority, (unsigned long long)e->seq,
                   (unsigned long long)j->tiles[e->tile_idx].enqueue_ms, i == 0 ? "true" : "false");
    }
    buf_printf(out, "], \"visible_len\": %d},\n", visible);
    free(entries);
}

void srv_state_json(const char *user, int role, buf_t *out) {
    server_t *s = srv();
    uint64_t now = now_ms();
    uint64_t mono = mono_ms();

    pthread_mutex_lock(&s->ev_lock);
    uint64_t evseq = s->event_total;
    pthread_mutex_unlock(&s->ev_lock);

    pthread_mutex_lock(&s->lock);
    buf_append_str(out, "{\n");
    buf_printf(out, "  \"now_ms\": %llu,\n", (unsigned long long)now);
    buf_printf(out, "  \"start_ms\": %llu,\n", (unsigned long long)s->start_ms);
    buf_printf(out, "  \"uptime_ms\": %llu,\n", (unsigned long long)(now - s->start_ms));
    buf_printf(out, "  \"policy\": \"%s\",\n", srv_policy_name(s->policy));
    buf_printf(out, "  \"paused\": %s,\n", s->paused ? "true" : "false");
    buf_printf(out, "  \"demo_delay_ms\": %d,\n", s->demo_delay_ms);
    buf_printf(out, "  \"tile_size\": %d,\n", s->cfg.tile_size);
    buf_printf(out, "  \"max_retries\": %d,\n", s->cfg.max_retries);
    buf_printf(out, "  \"task_timeout_ms\": %d,\n", s->cfg.task_timeout_ms);
    buf_printf(out, "  \"heartbeat_timeout_ms\": %d,\n", s->cfg.heartbeat_timeout_ms);
    queue_json_locked(user, role, out);

    buf_append_str(out, "  \"workers\": [");
    for (int i = 0; i < s->worker_count; i++) {
        srv_worker_t *w = &s->workers[i];
        int visible = job_visible_locked(w->job_id, user, role);
        if (i) buf_append_str(out, ",");
        buf_printf(out,
                   "\n    {\"slot\": %d, \"pid\": %d, \"state\": \"%s\", \"job_id\": %u"
                   ", \"tile_idx\": %u, \"attempt\": %u, \"tasks_done\": %d, \"respawns\": %d"
                   ", \"started_ms\": %llu, \"busy_ms\": %llu, \"since_seen_ms\": %llu}",
                   w->slot, w->pid, srv_worker_state_name(w->state), visible ? w->job_id : 0,
                   visible ? w->tile_idx : 0, visible ? w->attempt : 0, w->tasks_done, w->respawns,
                   (unsigned long long)w->started_ms,
                   (unsigned long long)(w->state == WS_BUSY ? (now - w->dispatch_ms) : 0),
                   (unsigned long long)(w->last_seen_ms ? (mono - w->last_seen_ms) : 0));
    }
    buf_append_str(out, "\n  ],\n");

    buf_append_str(out, "  \"jobs\": [");
    int first_job = 1;
    for (int i = 0; i < s->job_count; i++) {
        if (!job_visible_locked(s->jobs[i]->id, user, role)) continue;
        if (!first_job) buf_append_str(out, ",");
        first_job = 0;
        job_summary_json(out, s->jobs[i]);
    }
    buf_append_str(out, "\n  ],\n");

    metrics_json_locked(out);
    buf_append_str(out, ",\n");

    fs_cache_stats_t cs;
    memset(&cs, 0, sizeof cs);
    fs_cache_get_stats(&cs);
    double hr = (cs.hits+cs.misses) ? (double)cs.hits / (double)(cs.hits+cs.misses) : 0.0;
    buf_printf(out,
               "  \"cache\": {\"capacity\": %u, \"used\": %u, \"accesses\": %llu, \"hits\": %llu"
               ", \"misses\": %llu, \"evictions\": %llu, \"writes\": %llu, \"hit_rate\": %.4f},\n",
               cs.capacity, cs.used, (unsigned long long)cs.accesses, (unsigned long long)cs.hits,
               (unsigned long long)cs.misses, (unsigned long long)cs.evictions,
               (unsigned long long)cs.writes, hr);

    fs_space_t sp;
    memset(&sp, 0, sizeof sp);
    fs_statfs(&sp);
    buf_printf(out,
               "  \"fs\": {\"block_size\": %u, \"total_blocks\": %u, \"free_blocks\": %u"
               ", \"inode_count\": %u, \"free_inodes\": %u},\n",
               sp.block_size, sp.total_blocks, sp.free_blocks, sp.inode_count, sp.free_inodes);

    buf_printf(out, "  \"event_seq\": %llu\n", (unsigned long long)evseq);
    buf_append_str(out, "}\n");
    pthread_mutex_unlock(&s->lock);
}

void srv_list_jobs_json(const char *owner_or_null, buf_t *out) {
    server_t *s = srv();
    pthread_mutex_lock(&s->lock);
    buf_append_str(out, "{\n  \"jobs\": [");
    int first = 1;
    for (int i = 0; i < s->job_count; i++) {
        job_t *j = s->jobs[i];
        if (owner_or_null && *owner_or_null && !str_eq(j->owner, owner_or_null)) continue;
        if (!first) buf_append_str(out, ",");
        first = 0;
        job_summary_json(out, j);
    }
    buf_append_str(out, "\n  ]\n}\n");
    pthread_mutex_unlock(&s->lock);
}

void srv_job_json(uint32_t job_id, buf_t *out) {
    server_t *s = srv();
    pthread_mutex_lock(&s->lock);
    job_t *j = srv_find_job(job_id);
    if (!j) {
        pthread_mutex_unlock(&s->lock);
        buf_append_str(out, "{\n  \"error\": \"not found\"\n}\n");
        return;
    }
    buf_append_str(out, "{\n  \"job\":");
    job_summary_json(out, j);
    buf_printf(out, ",\n  \"attempt_count\": %d,\n  \"tiles\": [", j->attempt_count);
    for (int i = 0; i < j->total; i++) {
        srv_tile_t *t = &j->tiles[i];
        if (i) buf_append_str(out, ",");
        buf_printf(out,
                   "\n    {\"idx\": %u, \"x\": %d, \"y\": %d, \"w\": %d, \"h\": %d"
                   ", \"state\": \"%s\", \"attempt\": %u, \"slot\": %d, \"pid\": %d"
                   ", \"committed\": %d, \"crc\": %u, \"retries\": %u"
                   ", \"enqueue_ms\": %llu, \"dispatch_ms\": %llu, \"end_ms\": %llu"
                   ", \"wait_ms\": %llu, \"run_ms\": %llu}",
                   t->idx, t->x, t->y, t->w, t->h, srv_tile_state_name(t->state), t->attempt,
                   t->slot, t->pid, t->committed, t->crc, t->retries,
                   (unsigned long long)t->enqueue_ms, (unsigned long long)t->dispatch_ms,
                   (unsigned long long)t->end_ms,
                   (unsigned long long)(t->dispatch_ms ? t->dispatch_ms - t->enqueue_ms : 0),
                   (unsigned long long)((t->dispatch_ms && t->end_ms) ? t->end_ms - t->dispatch_ms : 0));
    }
    buf_append_str(out, "\n  ]\n}\n");
    pthread_mutex_unlock(&s->lock);
}

void srv_tile_history_json(uint32_t job_id, uint32_t tile_idx, buf_t *out) {
    server_t *s = srv();
    pthread_mutex_lock(&s->lock);
    job_t *j = srv_find_job(job_id);
    if (!j || (int)tile_idx >= j->total) {
        pthread_mutex_unlock(&s->lock);
        buf_append_str(out, "{\n  \"error\": \"not found\"\n}\n");
        return;
    }
    srv_tile_t *t = &j->tiles[tile_idx];
    buf_printf(out, "{\n  \"job_id\": %u, \"tile_idx\": %u, \"x\": %d, \"y\": %d, \"w\": %d"
                    ", \"h\": %d, \"state\": \"%s\", \"committed\": %d, \"crc\": %u"
                    ", \"retries\": %u, \"attempts\": [",
               job_id, tile_idx, t->x, t->y, t->w, t->h, srv_tile_state_name(t->state),
               t->committed, t->crc, t->retries);
    int first = 1;
    for (attempt_rec_t *a = j->attempts; a; a = a->next) {
        if (a->tile_idx != tile_idx) continue;
        if (!first) buf_append_str(out, ",");
        first = 0;
        buf_printf(out,
                   "\n    {\"attempt\": %u, \"slot\": %d, \"pid\": %d, \"status\": \"%s\""
                   ", \"dispatch_ms\": %llu, \"end_ms\": %llu, \"elapsed_ms\": %llu, \"reason\": ",
                   a->attempt, a->slot, a->pid, srv_attempt_name(a->status),
                   (unsigned long long)a->dispatch_ms, (unsigned long long)a->end_ms,
                   (unsigned long long)(a->end_ms ? a->end_ms - a->dispatch_ms : 0));
        json_str(out, a->reason);
        buf_append_str(out, "}");
    }
    buf_append_str(out, "\n  ]\n}\n");
    pthread_mutex_unlock(&s->lock);
}

typedef struct {
    job_t *job;
    attempt_rec_t *attempt;
    uint64_t rank;
} timeline_entry_t;

static int timeline_before(const timeline_entry_t *a, const timeline_entry_t *b) {
    if (a->rank != b->rank) return a->rank < b->rank;
    if (a->attempt->dispatch_ms != b->attempt->dispatch_ms)
        return a->attempt->dispatch_ms < b->attempt->dispatch_ms;
    if (a->job->id != b->job->id) return a->job->id < b->job->id;
    if (a->attempt->tile_idx != b->attempt->tile_idx)
        return a->attempt->tile_idx < b->attempt->tile_idx;
    return a->attempt->attempt < b->attempt->attempt;
}

static int timeline_dispatch_order(const void *pa, const void *pb) {
    const timeline_entry_t *a = pa, *b = pb;
    uint64_t ta = a->attempt->dispatch_ms, tb = b->attempt->dispatch_ms;
    if (ta != tb) return ta < tb ? -1 : 1;
    return timeline_before(a, b) ? -1 : timeline_before(b, a) ? 1 : 0;
}

void srv_timeline_json(const char *user, int role, uint32_t job_id,
                       uint64_t window_ms, int limit, buf_t *out) {
    server_t *s = srv();
    int auto_window = (window_ms == 0);
    if (!auto_window && window_ms < 1000) window_ms = 1000;
    if (window_ms > 300000) window_ms = 300000;
    if (limit < 1) limit = 1;
    if (limit > 1000) limit = 1000;
    timeline_entry_t heap[1000];
    int used = 0;
    uint64_t total = 0;
    pthread_mutex_lock(&s->lock);
    uint64_t now = now_ms();
    uint64_t since = now > window_ms ? now - window_ms : 0;
    for (int i = 0; i < s->job_count; i++) {
        job_t *j = s->jobs[i];
        if ((job_id && j->id != job_id) || (role != ROLE_ADMIN && !str_eq(j->owner, user))) continue;
        for (attempt_rec_t *a = j->attempts; a; a = a->next) {
            if (a->dispatch_ms > now || (!auto_window && a->end_ms && a->end_ms < since)) continue;
            total++;
            /* 小顶堆保留最近结束的记录；运行中的记录始终优先保留。 */
            timeline_entry_t entry = {j, a, a->end_ms ? a->end_ms : UINT64_MAX};
            int k;
            if (used < limit) {
                k = used++;
                heap[k] = entry;
                while (k > 0) {
                    int parent = (k - 1) / 2;
                    if (!timeline_before(&heap[k], &heap[parent])) break;
                    timeline_entry_t tmp = heap[k]; heap[k] = heap[parent]; heap[parent] = tmp;
                    k = parent;
                }
                continue;
            }
            if (!timeline_before(&heap[0], &entry)) continue;
            heap[0] = entry;
            k = 0;
            for (;;) {
                int child = k * 2 + 1;
                if (child >= used) break;
                if (child + 1 < used && timeline_before(&heap[child + 1], &heap[child])) child++;
                if (!timeline_before(&heap[child], &heap[k])) break;
                timeline_entry_t tmp = heap[k]; heap[k] = heap[child]; heap[child] = tmp;
                k = child;
            }
        }
    }
    qsort(heap, (size_t)used, sizeof heap[0], timeline_dispatch_order);
    uint64_t range_end = now;
    if (auto_window && used > 0) {
        since = heap[0].attempt->dispatch_ms;
        range_end = since;
        for (int i = 0; i < used; i++) {
            uint64_t end = heap[i].attempt->end_ms ? heap[i].attempt->end_ms : now;
            if (end > range_end) range_end = end;
        }
        uint64_t pad = (range_end - since) / 20;
        if (pad < 500) pad = 500;
        since = since > pad ? since - pad : 0;
        range_end += pad;
    } else if (auto_window) since = now > 60000 ? now - 60000 : 0;
    buf_printf(out, "{\"now_ms\": %llu, \"since_ms\": %llu, \"start_ms\": %llu, "
                    "\"range_end_ms\": %llu, \"window_ms\": %llu, \"total\": %llu, \"truncated\": %s, \"attempts\": [",
               (unsigned long long)now, (unsigned long long)since,
               (unsigned long long)s->start_ms, (unsigned long long)range_end, (unsigned long long)window_ms,
               (unsigned long long)total, total > (uint64_t)used ? "true" : "false");
    for (int i = 0; i < used; i++) {
        attempt_rec_t *a = heap[i].attempt;
        if (i) buf_append_str(out, ",");
        buf_printf(out, "{\"job_id\": %u, \"tile_idx\": %u, \"attempt\": %u, \"slot\": %d, "
                        "\"pid\": %d, \"priority\": %d, \"dispatch_ms\": %llu, \"end_ms\": %llu, "
                        "\"status\": ",
                   heap[i].job->id, a->tile_idx, a->attempt, a->slot, a->pid, heap[i].job->priority,
                   (unsigned long long)a->dispatch_ms, (unsigned long long)a->end_ms);
        json_str(out, srv_attempt_name(a->status));
        buf_append_str(out, ", \"reason\": "); json_str(out, a->reason); buf_append_str(out, "}");
    }
    buf_append_str(out, "], \"workers\": [");
    int first = 1;
    for (int i = 0; i < s->worker_count; i++) {
        srv_worker_t *w = &s->workers[i];
        job_t *j = srv_find_job(w->job_id);
        if (job_id && (!j || j->id != job_id)) continue;
        if (role != ROLE_ADMIN && (!j || !str_eq(j->owner, user))) continue;
        if (!first) buf_append_str(out, ",");
        first = 0;
        buf_printf(out, "{\"slot\": %d, \"pid\": %d, \"state\": \"%s\"}",
                   w->slot, w->pid, srv_worker_state_name(w->state));
    }
    buf_append_str(out, "]}\n");
    pthread_mutex_unlock(&s->lock);
}

void srv_events_json(const char *user, int role, uint64_t since_seq, buf_t *out) {
    server_t *s = srv();
    buf_append_str(out, "{\n  \"events\": [");
    /* Same lock order as emitters: job state before the event ring. */
    pthread_mutex_lock(&s->lock);
    pthread_mutex_lock(&s->ev_lock);
    int n = s->event_count;
    int start = (s->event_head - n + s->event_cap) % s->event_cap;
    int first = 1;
    uint64_t last = since_seq;
    for (int i = 0; i < n; i++) {
        event_t *ev = &s->events[(start + i) % s->event_cap];
        if (ev->seq <= since_seq) continue;
        /* Advance over hidden events too, so polling does not rescan them.
         * Global events may contain usernames or paths; only admins see them. */
        if (ev->seq > last) last = ev->seq;
        if (!job_visible_locked(ev->job_id, user, role)) continue;
        if (!first) buf_append_str(out, ",");
        first = 0;
        buf_printf(out, "\n    {\"seq\": %llu, \"ts_ms\": %llu, \"type\": ",
                   (unsigned long long)ev->seq, (unsigned long long)ev->ts_ms);
        json_str(out, ev->type);
        buf_printf(out, ", \"job_id\": %u, \"tile_idx\": %u, \"attempt\": %u, \"slot\": %d"
                        ", \"pid\": %d, \"detail\": ",
                   ev->job_id, ev->tile_idx, ev->attempt, ev->slot, ev->pid);
        json_str(out, ev->detail);
        buf_append_str(out, "}");
    }
    uint64_t total = s->event_total;
    pthread_mutex_unlock(&s->ev_lock);
    pthread_mutex_unlock(&s->lock);
    buf_printf(out, "\n  ],\n  \"last_seq\": %llu,\n  \"total\": %llu\n}\n",
               (unsigned long long)last, (unsigned long long)total);
}

/* =====================================================================
 *                          终端文本报告
 * ===================================================================== */

static void pad_str(buf_t *out, const char *s, int width) {
    int len = (int)strlen(s);
    buf_append_str(out, s);
    for (int i = len; i < width; i++) buf_append_str(out, " ");
}

static void pad_int(buf_t *out, long v, int width) {
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%ld", v);
    pad_str(out, tmp, width);
}

void srv_summary_text(buf_t *out, const char *user, int role) {
    server_t *s = srv();
    uint64_t now = now_ms();
    uint64_t mono = mono_ms();
    char tbuf[64];

    pthread_mutex_lock(&s->lock);

    buf_append_str(out, "============ 并行图像处理系统 · 运行状态 ============\n");
    fmt_time_ms_full(now, tbuf, sizeof tbuf);
    buf_printf(out, "时间: %s    运行时长: %llu ms\n", tbuf, (unsigned long long)(now - s->start_ms));
    buf_printf(out, "策略: %-9s 暂停: %-3s 演示延时: %d ms  图块边长: %d  最大重试: %d\n",
               srv_policy_name(s->policy), s->paused ? "是" : "否", s->demo_delay_ms,
               s->cfg.tile_size, s->cfg.max_retries);

    buf_append_str(out, "\n[工作进程]\n");
    buf_append_str(out, "slot  pid     状态      作业  图块  尝试  已完成  重启  忙碌(ms)  失联(ms)\n");
    for (int i = 0; i < s->worker_count; i++) {
        srv_worker_t *w = &s->workers[i];
        pad_int(out, w->slot, 4);
        buf_append_str(out, "  ");
        pad_int(out, w->pid, 7);
        buf_append_str(out, " ");
        pad_str(out, srv_worker_state_name(w->state), 9);
        buf_append_str(out, " ");
        pad_int(out, w->state == WS_BUSY ? (long)w->job_id : 0, 5);
        buf_append_str(out, " ");
        pad_int(out, w->state == WS_BUSY ? (long)w->tile_idx : 0, 5);
        buf_append_str(out, " ");
        pad_int(out, w->state == WS_BUSY ? (long)w->attempt : 0, 5);
        buf_append_str(out, " ");
        pad_int(out, w->tasks_done, 7);
        buf_append_str(out, " ");
        pad_int(out, w->respawns, 5);
        buf_append_str(out, " ");
        pad_int(out, w->state == WS_BUSY ? (long)(now - w->dispatch_ms) : 0, 9);
        buf_append_str(out, " ");
        pad_int(out, w->last_seen_ms ? (long)(mono - w->last_seen_ms) : 0, 8);
        buf_append_str(out, "\n");
    }

    buf_printf(out, "\n[就绪队列] 长度=%d  高优先级=%d  普通=%d\n", s->qlen, q_count_priority(1),
               q_count_priority(0));

    buf_append_str(out, "\n[作业]\n");
    buf_append_str(out,
                   "ID   属主        操作    优先级  状态       尺寸      图块  已提交  排队  运行  重试\n");
    int shown = 0;
    for (int i = 0; i < s->job_count; i++) {
        job_t *j = s->jobs[i];
        if (role != ROLE_ADMIN && user && !str_eq(j->owner, user)) continue;
        shown++;
        int queued, running, done;
        long retries;
        job_counts(j, &queued, &running, &done, &retries);
        char sz[32];
        snprintf(sz, sizeof sz, "%dx%dx%d", j->w, j->h, j->channels);
        pad_int(out, (long)j->id, 4);
        buf_append_str(out, " ");
        pad_str(out, j->owner, 11);
        buf_append_str(out, " ");
        pad_str(out, op_name(j->op), 7);
        buf_append_str(out, " ");
        pad_str(out, j->priority ? "高" : "普通", 7);
        buf_append_str(out, " ");
        pad_str(out, srv_state_name(j->state), 10);
        buf_append_str(out, " ");
        pad_str(out, sz, 9);
        buf_append_str(out, " ");
        pad_int(out, j->total, 5);
        buf_append_str(out, " ");
        pad_int(out, j->committed, 7);
        buf_append_str(out, " ");
        pad_int(out, queued, 5);
        buf_append_str(out, " ");
        pad_int(out, running, 5);
        buf_append_str(out, " ");
        pad_int(out, retries, 5);
        if (j->resumed) buf_append_str(out, "  [续跑]");
        if (j->fail_reason[0]) buf_printf(out, "  失败: %s", j->fail_reason);
        buf_append_str(out, "\n");
    }
    if (shown == 0) buf_append_str(out, "（暂无作业）\n");
    if (role != ROLE_ADMIN)
        buf_printf(out, "（当前为普通用户 %s，仅显示自己的作业；管理员可查看全部）\n",
                   user ? user : "");

    metrics_t *m = &s->metrics;
    buf_append_str(out, "\n[指标]\n");
    buf_printf(out,
               "作业: 提交=%llu 完成=%llu 失败=%llu 续跑=%llu\n"
               "图块: 派发=%llu 提交=%llu 失败=%llu 重试=%llu 过期结果=%llu\n"
               "进程: 死亡=%llu 补充=%llu 抢占=%llu 策略切换=%llu\n"
               "等待: 高优先级平均=%llums 普通平均=%llums 作业平均周转=%llums\n",
               (unsigned long long)m->jobs_submitted, (unsigned long long)m->jobs_completed,
               (unsigned long long)m->jobs_failed, (unsigned long long)m->jobs_resumed,
               (unsigned long long)m->tiles_dispatched, (unsigned long long)m->tiles_committed,
               (unsigned long long)m->tiles_failed, (unsigned long long)m->tiles_retried,
               (unsigned long long)m->stale_results, (unsigned long long)m->worker_deaths,
               (unsigned long long)m->worker_respawns, (unsigned long long)m->preemptions,
               (unsigned long long)m->policy_switches,
               (unsigned long long)(m->cnt_wait_high ? m->sum_wait_high_ms / m->cnt_wait_high : 0),
               (unsigned long long)(m->cnt_wait_normal ? m->sum_wait_normal_ms / m->cnt_wait_normal : 0),
               (unsigned long long)(m->jobs_completed ? m->sum_turnaround_ms / m->jobs_completed : 0));

    fs_cache_stats_t cs;
    memset(&cs, 0, sizeof cs);
    fs_cache_get_stats(&cs);
    fs_space_t sp;
    memset(&sp, 0, sizeof sp);
    fs_statfs(&sp);
    buf_printf(out, "\n[自建文件系统] 数据块 %u/%u 空闲  inode %u/%u 空闲  块大小 %u\n",
               sp.free_blocks, sp.total_blocks, sp.free_inodes, sp.inode_count, sp.block_size);
    buf_printf(out, "[LRU 块缓存] 容量=%u 已用=%u 命中=%llu 未命中=%llu 淘汰=%llu 命中率=%.1f%%\n",
               cs.capacity, cs.used, (unsigned long long)cs.hits, (unsigned long long)cs.misses,
               (unsigned long long)cs.evictions,
               (cs.hits+cs.misses) ? 100.0 * (double)cs.hits / (double)(cs.hits+cs.misses) : 0.0);

    pthread_mutex_unlock(&s->lock);
}

/* =====================================================================
 *                          查询：二进制
 * ===================================================================== */

int srv_tile_pixels(uint32_t job_id, uint32_t tile_idx, int *w, int *h, int *channels,
                    uint8_t **px) {
    server_t *s = srv();
    pthread_mutex_lock(&s->lock);
    job_t *j = srv_find_job(job_id);
    int ok = (j && (int)tile_idx < j->total && j->tiles[tile_idx].committed);
    pthread_mutex_unlock(&s->lock);
    if (!ok) return -ENOENT;
    return persist_read_tile(job_id, tile_idx, w, h, channels, px, NULL, NULL, NULL);
}

int srv_image_bmp(uint32_t job_id, int which, uint8_t **data, size_t *len) {
    server_t *s = srv();
    img_t img;
    memset(&img, 0, sizeof img);
    int rc;

    if (which == 0) {
        rc = srv_job_input(job_id, &img);
        if (rc != 0) return rc;
    } else {
        char path[SRV_PATH_MAX];
        pthread_mutex_lock(&s->lock);
        job_t *j = srv_find_job(job_id);
        if (!j) {
            pthread_mutex_unlock(&s->lock);
            return -ENOENT;
        }
        str_copy(path, sizeof path, j->result_path);
        int done = (j->state == JOB_COMPLETED);
        pthread_mutex_unlock(&s->lock);
        if (!done) return -ENOENT;

        uint8_t *raw = NULL;
        size_t rlen = 0;
        rc = fs_read_verified(path, (void **)&raw, &rlen);
        if (rc != 0) return rc;
        rc = img_from_mem(raw, rlen, &img, NULL);
        free(raw);
        if (rc != 0) return rc;
    }

    rc = img_to_mem(&img, IMG_FMT_BMP, data, len);
    img_free(&img);
    return rc;
}

/* =====================================================================
 *                          管理操作
 * ===================================================================== */

int srv_kill_worker(int slot) {
    server_t *s = srv();
    pthread_mutex_lock(&s->lock);
    if (slot < 0 || slot >= s->worker_count) {
        pthread_mutex_unlock(&s->lock);
        return -EINVAL;
    }
    int st = s->workers[slot].state;
    int pid = s->workers[slot].pid;
    pthread_mutex_unlock(&s->lock);
    if (st == WS_NONE || st == WS_DEAD) return -ESRCH;

    int rc = worker_pool_kill(slot, SIGKILL);
    if (rc == 0) srv_emit("ADMIN_KILL", 0, 0, 0, slot, pid, "管理员终止 worker");
    return rc;
}

int srv_set_policy(const char *name) {
    server_t *s = srv();
    int p;
    if (str_eq(name, "priority")) p = POLICY_PRIORITY;
    else if (str_eq(name, "fifo")) p = POLICY_FIFO;
    else if (str_eq(name, "preempt")) p = POLICY_PREEMPT;
    else return -EINVAL;

    pthread_mutex_lock(&s->lock);
    int old = s->policy;
    s->policy = p;
    s->metrics.policy_switches++;
    pthread_mutex_unlock(&s->lock);
    srv_emit("POLICY", 0, 0, 0, -1, 0, "%s -> %s", srv_policy_name(old), srv_policy_name(p));
    if (p == POLICY_PREEMPT) sched_notify_high_priority();
    return 0;
}

int srv_set_delay(int ms) {
    server_t *s = srv();
    if (ms < 0) ms = 0;
    if (ms > 20000) ms = 20000;
    pthread_mutex_lock(&s->lock);
    s->demo_delay_ms = ms;
    pthread_mutex_unlock(&s->lock);
    srv_emit("DELAY", 0, 0, 0, -1, 0, "demo_delay_ms=%d", ms);
    return 0;
}

int srv_pause(void) {
    server_t *s = srv();
    pthread_mutex_lock(&s->lock);
    s->paused = 1;
    pthread_mutex_unlock(&s->lock);
    srv_emit("PAUSE", 0, 0, 0, -1, 0, "调度已暂停");
    return 0;
}

int srv_resume(void) {
    server_t *s = srv();
    pthread_mutex_lock(&s->lock);
    int was_paused = s->paused;
    s->paused = 0;
    pthread_mutex_unlock(&s->lock);
    srv_emit("RESUME", 0, 0, 0, -1, 0, "调度已恢复");
    if (was_paused) sched_notify_high_priority();
    return 0;
}

int srv_set_cache(uint32_t blocks) {
    int rc = fs_cache_configure(blocks);
    if (rc == 0) srv_emit("CACHE", 0, 0, 0, -1, 0, "cache_blocks=%u", blocks);
    return rc;
}

/* ---------------- 备份与恢复 ---------------- */

/* dst is a mkstemp template in the live image's directory. */
static int stage_restore_image(const char *src, char *dst, char *err, size_t err_len) {
    int in = open(src, O_RDONLY);
    if (in < 0) {
        seterr(err, err_len, "无法打开源文件 %s: %s", src, strerror(errno));
        return -errno;
    }
    int out = mkstemp(dst);
    if (out < 0) {
        int e = -errno;
        seterr(err, err_len, "无法创建目标文件 %s: %s", dst, strerror(errno));
        close(in);
        return e;
    }
    uint8_t buf[65536];
    int rc = 0;
    for (;;) {
        ssize_t n = read(in, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) continue;
            rc = -errno;
            seterr(err, err_len, "读取失败: %s", strerror(errno));
            break;
        }
        if (n == 0) break;
        if (write_all(out, buf, (size_t)n) != 0) {
            rc = -EIO;
            seterr(err, err_len, "写入失败: %s", strerror(errno));
            break;
        }
    }
    if (rc == 0 && fsync(out) != 0) {
        rc = -errno;
        seterr(err, err_len, "fsync 失败: %s", strerror(errno));
    }
    close(in);
    if (close(out) != 0 && rc == 0) {
        rc = -errno;
        seterr(err, err_len, "关闭失败: %s", strerror(errno));
    }
    if (rc != 0) unlink(dst);
    return rc;
}

/** 粗校验：文件至少有一个块大，且首 4 字节是文件系统魔数。 */
static int check_fs_image(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -errno;
    uint32_t magic = 0;
    ssize_t n = read(fd, &magic, sizeof magic);
    struct stat st;
    int ok = (n == (ssize_t)sizeof magic) && magic == FS_MAGIC && fstat(fd, &st) == 0 &&
             st.st_size >= (off_t)FS_BLOCK_SIZE;
    close(fd);
    return ok ? 0 : -EINVAL;
}

int srv_fs_check_json(int repair, buf_t *out) {
    server_t *s=srv();
    char before[65536]="", after[65536]="", backup[768]="";
    pthread_mutex_lock(&s->lock);
    if (s->backing_up || s->restoring || s->shutting_down || s->submissions_inflight) {
        pthread_mutex_unlock(&s->lock); return -EBUSY;
    }
    for (int i=0;i<s->job_count;i++) {
        if (s->jobs[i]->state!=JOB_COMPLETED && s->jobs[i]->state!=JOB_FAILED) {
            pthread_mutex_unlock(&s->lock); return -EBUSY;
        }
        for (int t=0;t<s->jobs[i]->total;t++) if (s->jobs[i]->tiles[t].state==TILE_COMMITTING) {
            pthread_mutex_unlock(&s->lock); return -EBUSY;
        }
    }
    for (int i=0;i<s->worker_count;i++) if (s->workers[i].state==WS_BUSY) {
        pthread_mutex_unlock(&s->lock); return -EBUSY;
    }
    /* Preserve server -> FS lock order and prevent submission/restore throughout.
       No incomplete atomic tile/job writes can exist after the idle check. */
    int initial=fs_check(0,before,sizeof before), remaining=initial, rc=0;
    if (initial<0) rc=initial;
    if (!rc && repair) {
        const char *image=fs_image_path();
        if (!image || snprintf(backup,sizeof backup,"%s.pre-repair-%llu.img",image,
                              (unsigned long long)now_ms()) >= (int)sizeof backup) rc=-EINVAL;
        else rc=fs_export_image(backup);
        if (!rc) {
            remaining=fs_check(1,after,sizeof after);
            if (remaining<0) rc=remaining;
            else rc=fs_sync();
        }
    }
    if (!rc) {
        buf_printf(out,"{\"schema_version\":1,\"checked_ms\":%llu,\"repair\":%s,\"before_errors\":%d,\"remaining_errors\":%d,\"clean\":%s,\"before_report\":",
                   (unsigned long long)now_ms(),repair?"true":"false",initial,remaining,remaining==0?"true":"false");
        json_str(out,before); buf_append_str(out,",\"after_report\":");
        json_str(out,repair?after:before); buf_append_str(out,",\"backup_path\":");
        json_str(out,backup); buf_append_str(out,"}");
    }
    pthread_mutex_unlock(&s->lock);
    if (rc) LOGE("FSCK failed rc=%d backup=%s",rc,backup);
    return rc;
}

int srv_backup(const char *path, char *err, size_t err_len) {
    server_t *s = srv();
    pthread_mutex_lock(&s->lock);
    if (s->backing_up || s->restoring || s->shutting_down || s->submissions_inflight) {
        pthread_mutex_unlock(&s->lock);
        seterr(err, err_len, "服务端有提交或维护操作正在进行，请稍后重试");
        return -EBUSY;
    }
    s->backing_up = 1;
    pthread_mutex_unlock(&s->lock);

    /* 导出全程持有文件系统锁，图块提交只能在镜像复制前后发生。 */
    int rc = fs_export_image(path);

    pthread_mutex_lock(&s->lock);
    s->backing_up = 0;
    pthread_mutex_unlock(&s->lock);

    if (rc == 0) srv_emit("BACKUP", 0, 0, 0, -1, 0, "path=%s", path);
    else seterr(err, err_len, "备份失败: %s", fs_strerror(rc));
    sched_notify_high_priority();
    return rc;
}

static void finish_restore(int previous_pause) {
    server_t *s = srv();
    pthread_mutex_lock(&s->lock);
    s->restoring = 0;
    s->paused = previous_pause;
    pthread_mutex_unlock(&s->lock);
}

static int validate_restore_image(const char *path) {
    int rc = fs_mount_readonly(path);
    if (rc != 0) return rc;
    char report[512];
    int errors = fs_check(0, report, sizeof report);
    rc = fs_unmount();
    if (errors < 0) return errors;
    return errors > 0 ? -EINVAL : rc;
}

int srv_restore(const char *path, char *err, size_t err_len) {
    server_t *s = srv();
    int rc = check_fs_image(path);
    if (rc != 0) {
        seterr(err, err_len, "%s 不是有效的文件系统镜像", path);
        return rc;
    }

    pthread_mutex_lock(&s->lock);
    if (s->backing_up || s->restoring || s->shutting_down || s->submissions_inflight) {
        pthread_mutex_unlock(&s->lock);
        seterr(err, err_len, "服务端有提交或维护操作正在进行，请稍后重试");
        return -EBUSY;
    }
    char img_copy[512];
    const char *img = fs_image_path();
    if (!img) {
        pthread_mutex_unlock(&s->lock);
        seterr(err, err_len, "文件系统未挂载");
        return -EINVAL;
    }
    char *resolved = realpath(img, NULL);
    if (!resolved || strlen(resolved) >= sizeof img_copy) {
        int error = resolved ? ENAMETOOLONG : errno;
        free(resolved);
        pthread_mutex_unlock(&s->lock);
        seterr(err, err_len, "无法定位当前镜像: %s", strerror(error));
        return -error;
    }
    str_copy(img_copy, sizeof img_copy, resolved);
    free(resolved);
    struct stat source, target;
    if (stat(path, &source) == 0 && stat(img_copy, &target) == 0 &&
        source.st_dev == target.st_dev && source.st_ino == target.st_ino) {
        pthread_mutex_unlock(&s->lock);
        seterr(err, err_len, "请使用独立的备份镜像恢复");
        return -EINVAL;
    }
    for (int i = 0; i < s->job_count; i++) {
        job_state_t st = s->jobs[i]->state;
        if (st == JOB_RUNNING || st == JOB_COMPLETING) {
            pthread_mutex_unlock(&s->lock);
            seterr(err, err_len, "仍有作业在运行，请等待完成或先暂停并等待在途图块结束");
            return -EBUSY;
        }
    }
    int prev = s->paused;
    s->paused = 1;
    s->restoring = 1;
    pthread_mutex_unlock(&s->lock);

    srv_emit("RESTORE_BEGIN", 0, 0, 0, -1, 0, "path=%s", path);

    char staged[sizeof img_copy + 24];
    snprintf(staged, sizeof staged, "%s.restore-XXXXXX", img_copy);
    rc = stage_restore_image(path, staged, err, err_len);
    if (rc != 0) {
        finish_restore(prev);
        return rc;
    }

    sched_stop();
    worker_pool_shutdown();

    int restore_rc = fs_unmount();
    if (restore_rc == 0) restore_rc = validate_restore_image(staged);
    if (restore_rc == 0 && rename(staged, img_copy) != 0) restore_rc = -errno;
    if (restore_rc != 0) {
        unlink(staged);
        seterr(err, err_len, "恢复失败，保留原镜像: %s", fs_strerror(restore_rc));
    }

    /* If validation or publication failed, img_copy still refers to the original. */
    rc = fs_mount(img_copy);
    if (rc != 0) {
        seterr(err, err_len, "重新挂载镜像失败: %s", fs_strerror(rc));
        finish_restore(prev);
        return rc;
    }

    srv_reset_jobs();
    fs_mkdir_p(SRV_DIR_META);
    fs_mkdir_p(SRV_DIR_LOGS);
    fs_mkdir_p(SRV_DIR_JOBS);
    auth_init_users();
    uint32_t nid = 0;
    if (persist_load_next_job_id(&nid) == 0 && nid > 0) s->next_job_id = nid;
    int resumed = persist_resume_all();

    /* 重新拉起 worker 与调度线程 */
    pthread_mutex_lock(&s->lock);
    s->worker_count = s->cfg.workers;
    for (int i = 0; i < s->worker_count; i++) {
        memset(&s->workers[i], 0, sizeof s->workers[i]);
        s->workers[i].slot = i;
        s->workers[i].state = WS_STARTING;
        s->workers[i].started_ms = now_ms();
    }
    pthread_mutex_unlock(&s->lock);
    for (int i = 0; i < s->worker_count; i++) sched_spawn_worker(i, 0);
    sched_start();

    finish_restore(prev);
    if (restore_rc == 0)
        srv_emit("RESTORE_DONE", 0, 0, 0, -1, 0, "恢复作业=%d", resumed);
    return restore_rc;
}

/* Filesystem visualization adapters: serialize only after snapshot lock release. */
int srv_fs_overview_json(buf_t *out, int has_generation, uint64_t generation) {
    fs_layout_snapshot_t x;
    int rc = fs_inspect_layout(&x);
    if (rc) return rc;
    if (has_generation && generation != x.mount_generation) return -ESTALE;
    if (x.free_blocks > x.data.block_count || x.free_inodes > x.inode_count) return -EIO;
    uint32_t used = x.data.block_count - x.free_blocks;
    rc = buf_printf(out, "{\"schema_version\":1,\"mount_generation\":\"%llu\",\"magic\":%u,\"version\":%u,\"block_size\":%u,\"total_blocks\":%u,\"inode_size\":%u,\"inode_count\":%u,\"root_ino\":%u,\"free_blocks\":%u,\"free_inodes\":%u,\"allocated_inodes\":%u,\"disk_bytes\":%llu,\"data_blocks\":%u,\"used_data_blocks\":%u,\"data_bytes\":%llu,\"used_data_bytes\":%llu,\"free_data_bytes\":%llu,\"data_utilization\":%.12f,\"regions\":[",
        (unsigned long long)x.mount_generation, x.magic, x.version, x.block_size, x.total_blocks, x.inode_size, x.inode_count, x.root_ino, x.free_blocks, x.free_inodes, x.inode_count-x.free_inodes,
        (unsigned long long)x.total_blocks*x.block_size, x.data.block_count, used,
        (unsigned long long)x.data.block_count*x.block_size, (unsigned long long)used*x.block_size,
        (unsigned long long)x.free_blocks*x.block_size, x.data.block_count ? (double)used/x.data.block_count : 0);
    fs_layout_region_t regions[] = {x.superblock,x.inode_bitmap,x.block_bitmap,x.inode_table,x.data};
    const char *names[] = {"superblock","inode_bitmap","block_bitmap","inode_table","data"};
    for (unsigned i=0; !rc && i<5; ++i) rc = buf_printf(out, "%s{\"type\":\"%s\",\"start_block\":%u,\"block_count\":%u,\"byte_size\":%llu}", i ? "," : "", names[i], regions[i].start_block, regions[i].block_count, (unsigned long long)regions[i].block_count*x.block_size);
    if (!rc) rc = buf_append_str(out, "]}");
    return rc;
}

int srv_fs_bitmap_json(buf_t *out, int inodes, int aggregate, uint32_t start,
    uint32_t count, uint32_t buckets, int has_generation, uint64_t generation) {
    fs_bitmap_bucket_t items[FS_INSPECT_MAX_BUCKETS];
    uint8_t states[FS_INSPECT_MAX_ITEMS];
    fs_bucket_snapshot_t a; fs_range_snapshot_t d;
    int rc;
    if (aggregate) rc = inodes ? fs_inspect_inode_buckets(start,count,buckets,items,FS_INSPECT_MAX_BUCKETS,&a) : fs_inspect_block_buckets(start,count,buckets,items,FS_INSPECT_MAX_BUCKETS,&a);
    else rc = inodes ? fs_inspect_inode_range(start,count,states,sizeof states,&d) : fs_inspect_block_range(start,count,states,sizeof states,&d);
    if (rc) return rc;
    uint64_t gen = aggregate ? a.mount_generation : d.mount_generation;
    if (has_generation && generation != gen) return -ESTALE;
    rc = buf_printf(out, "{\"schema_version\":1,\"mount_generation\":\"%llu\",\"kind\":\"%s\",\"mode\":\"%s\",\"start\":%u,\"count\":%u,\"allocated_count\":%u,\"free_count\":%u,\"%s\":[", (unsigned long long)gen, inodes ? "inode" : "block", aggregate ? "aggregate" : "detail", start,count,aggregate ? a.allocated_count : d.allocated_count,aggregate ? a.free_count : d.free_count,aggregate ? "buckets" : "states");
    for (uint32_t i=0; !rc && i<(aggregate ? a.bucket_count : count); ++i) {
        if (aggregate) rc = buf_printf(out,"%s{\"start\":%u,\"count\":%u,\"allocated_count\":%u,\"free_count\":%u}",i ? "," : "",items[i].start,items[i].count,items[i].allocated_count,items[i].free_count);
        else rc = buf_printf(out,"%s%u",i ? "," : "",states[i]);
    }
    if (!rc) rc = buf_append_str(out,"]}");
    return rc;
}

/* P2 uses bounded snapshots. Job lookup follows Server lock -> FS lock, matching
 * restoration exclusion; no job pointer survives unlock and no JSON is built there. */
static int p2_json_string(buf_t *out, const char *s) {
    int rc=buf_append_str(out,"\"");
    for (const unsigned char *p=(const unsigned char *)s; !rc && *p; ++p) {
        if (*p=='"' || *p=='\\') rc=buf_printf(out,"\\%c",*p);
        else if (*p<32) rc=buf_printf(out,"\\u%04x",(unsigned)*p);
        else rc=buf_append(out,p,1);
    }
    return rc ? rc : buf_append_str(out,"\"");
}

int srv_fs_p2_json(buf_t *out,int kind,const fs_p2_request_t *q) {
    fs_inspect_identity_t expected={.mount_generation=q->values[P2_GEN],.inode=q->values[P2_INODE],.inode_generation=q->values[P2_IGEN]};
    fs_inode_snapshot_t n; fs_directory_snapshot_t dir;
    fs_index_snapshot_t index; fs_mapping_snapshot_t map;
    const char *path=q->path;char jobpath[512];int rc=0;
    if(kind==0){rc=fs_inspect_directory(path,(uint32_t)q->values[P2_START],(uint32_t)q->values[P2_LIMIT],&expected,&dir);if(!rc)n=dir.object;}
    else if(kind==1)rc=fs_inspect_inode(path,(int)q->values[P2_COUNTS],&expected,&n);
    else if(kind==2){uint32_t level=!strcmp(q->level,"single")?FS_INDEX_SINGLE:!strcmp(q->level,"double_root")?FS_INDEX_DOUBLE_ROOT:FS_INDEX_DOUBLE_CHILD;rc=fs_inspect_index(path,level,(uint32_t)q->values[P2_CHILD],(uint32_t)q->values[P2_START],(uint32_t)q->values[P2_COUNT],&expected,&index);if(!rc)n=index.object;}
    else if(kind==3){int offset=!!(q->seen&(1u<<P2_OFFSET));rc=fs_inspect_mapping(path,offset,q->values[offset?P2_OFFSET:P2_LOGICAL],offset?1:(uint32_t)q->values[P2_COUNT],&expected,&map);if(!rc)n=map.object;}
    else {
        server_t *s=srv();pthread_mutex_lock(&s->lock);
        job_t *j=srv_find_job((uint32_t)q->values[P2_JOB]);
        int tile=!!(q->seen&(1u<<P2_TILE));uint64_t idx=q->values[P2_TILE];
        if(s->restoring || s->shutting_down)rc=-ENODEV;
        else if(!j)rc=-ENOENT;
        else if(tile && (j->total<0 || idx>=(uint64_t)j->total))rc=-EINVAL;
        else if(tile && !j->tiles[idx].committed)rc=-ENOENT;
        else {
            if(tile)persist_tile_path(j->id,(uint32_t)idx,jobpath,sizeof jobpath);else persist_job_dir(j->id,jobpath,sizeof jobpath);
            rc=fs_inspect_inode(jobpath,0,&expected,&n);
            if(rc==-ENOENT || rc==-ENOTDIR)rc=-EIO;
            if(!rc && (n.mode!=(tile?FS_MODE_FILE:FS_MODE_DIR) || (tile && n.commit_flag!=1)))rc=-EIO;
        }
        pthread_mutex_unlock(&s->lock);path=jobpath;
    }
    if(rc)return rc;
    if((q->seen&(1u<<P2_GEN)) && q->values[P2_GEN]!=n.mount_generation)return -ESTALE;
    if((q->seen&(1u<<P2_INODE)) && (q->values[P2_INODE]!=n.inode || q->values[P2_IGEN]!=n.inode_generation))return -ESTALE;
    rc=buf_reserve(out,131072);if(rc)return rc;
#define P2_PRINT(...) do { rc=buf_printf(out,__VA_ARGS__); if(rc)return rc; } while(0)
#define P2_PTR(value) do { if(value) {P2_PRINT("%u",(uint32_t)(value));} else {P2_PRINT("null");} } while(0)
    P2_PRINT("{\"schema_version\":1,\"mount_generation\":\"%llu\",\"inode_generation\":\"%llu\",\"path\":",(unsigned long long)n.mount_generation,(unsigned long long)n.inode_generation);
    rc=p2_json_string(out,path);if(rc)return rc;P2_PRINT(",\"inode\":%u",n.inode);
    if(kind==0){
        P2_PRINT(",\"start\":%u,\"next_start\":%u,\"total_slots\":%u,\"has_more\":%s,\"entries\":[",dir.start,dir.next_start,dir.total_slots,dir.has_more?"true":"false");
        for(uint32_t i=0;i<dir.entry_count;++i){fs_directory_entry_t *e=&dir.entries[i];P2_PRINT("%s{\"slot\":%u,\"name\":",i?",":"",e->slot);rc=p2_json_string(out,e->name);if(rc)return rc;P2_PRINT(",\"inode\":%u,\"inode_generation\":\"%llu\",\"type\":\"%s\"}",e->inode,(unsigned long long)e->inode_generation,e->mode==FS_MODE_FILE?"file":"directory");}P2_PRINT("]");
    } else if(kind==1){
        P2_PRINT(",\"type\":\"%s\",\"mode\":%u,\"nlink\":%u,\"size_bytes\":%u,\"block_size\":%u,\"logical_blocks\":%u,\"atime\":%u,\"mtime\":%u,\"ctime\":%u,\"commit_flag\":%u,\"checksum\":%u,\"direct_count\":%u,\"indirect_entries\":%u,\"direct\":[",n.mode==FS_MODE_FILE?"file":"directory",n.mode,n.nlink,n.size_bytes,FS_BLOCK_SIZE,n.logical_blocks,n.atime,n.mtime,n.ctime,n.commit_flag,n.checksum,FS_DIRECT,FS_INDIRECT_PTRS);
        for(unsigned i=0;i<FS_DIRECT;++i){if(i)P2_PRINT(",");P2_PTR(n.direct[i]);}P2_PRINT("],\"indirect\":");P2_PTR(n.indirect);P2_PRINT(",\"dindirect\":");P2_PTR(n.dindirect);
        if(n.counts_valid)P2_PRINT(",\"allocated_data_blocks\":%u,\"allocated_index_blocks\":%u,\"allocated_total_blocks\":%u",n.allocated_data_blocks,n.allocated_index_blocks,n.allocated_total_blocks);
        else P2_PRINT(",\"allocated_data_blocks\":null,\"allocated_index_blocks\":null,\"allocated_total_blocks\":null");
    } else if(kind==2){
        P2_PRINT(",\"level\":\"%s\",\"child\":",q->level);if(index.level==FS_INDEX_DOUBLE_CHILD)P2_PRINT("%u",index.child);else P2_PRINT("null");
        P2_PRINT(",\"index_block\":");P2_PTR(index.index_block);P2_PRINT(",\"start\":%u,\"count\":%u,\"total_entries\":%u,\"entries\":[",index.start,index.count,FS_INDIRECT_PTRS);
        for(uint32_t i=0;index.index_block && i<index.count;++i){P2_PRINT("%s{\"entry\":%u,\"target_block\":",i?",":"",index.start+i);P2_PTR(index.targets[i]);P2_PRINT(",\"target_kind\":\"%s\"}",index.level==FS_INDEX_DOUBLE_ROOT?"index":"data");}P2_PRINT("]");
    } else if(kind==3){
        const char *names[]={"direct","single_indirect","double_indirect"};P2_PRINT(",\"mappings\":[");
        for(uint32_t i=0;i<map.count;++i){fs_mapping_entry_t *m=&map.entries[i];P2_PRINT("%s{\"logical_block\":%u,\"file_offset\":%llu,\"offset_in_block\":%u,\"addressing\":\"%s\",\"physical_block\":",i?",":"",m->logical_block,(unsigned long long)m->file_offset,m->offset_in_block,names[m->addressing]);P2_PTR(m->physical_block);P2_PRINT(",\"allocated\":%s,\"index_path\":[",m->physical_block?"true":"false");for(unsigned j=0;j<m->path_count;++j)P2_PRINT("%s{\"index_block\":%u,\"entry\":%u}",j?",":"",m->index_path[j].index_block,m->index_path[j].entry);P2_PRINT("]}");}P2_PRINT("]");
    } else {P2_PRINT(",\"job\":%u,\"tile\":",(uint32_t)q->values[P2_JOB]);if(q->seen&(1u<<P2_TILE))P2_PRINT("%u",(uint32_t)q->values[P2_TILE]);else P2_PRINT("null");P2_PRINT(",\"type\":\"%s\",\"committed\":%s",n.mode==FS_MODE_FILE?"file":"directory",q->seen&(1u<<P2_TILE)?"true":"null");}
    P2_PRINT("}");
#undef P2_PTR
#undef P2_PRINT
    return 0;
}


int srv_fs_cache_json(buf_t *out,uint32_t head,uint32_t tail,int expected,uint64_t generation) {
    fs_cache_snapshot_t n;
    int rc=fs_inspect_cache(head,tail,&n);
    if(rc)return rc;
    if(expected && generation!=n.mount_generation)return -ESTALE;
    fs_cache_stats_t *s=&n.stats;
#define CP(...) do {rc=buf_printf(out,__VA_ARGS__);if(rc)return rc;} while(0)
#define COUNT(key,value) CP(",\"" key "\":\"%llu\"",(unsigned long long)(value))
    CP("{\"schema_version\":1,\"mount_generation\":\"%llu\",\"stats_generation\":\"%llu\",\"snapshot_ms\":%llu,\"policy\":\"LRU\",\"write_policy\":\"write_through\",\"write_allocate\":true,\"enabled\":%s,\"block_size\":%u,\"capacity\":%u,\"used\":%u,\"occupancy_rate\":",(unsigned long long)n.mount_generation,(unsigned long long)n.stats_generation,(unsigned long long)n.snapshot_ms,s->capacity?"true":"false",FS_BLOCK_SIZE,s->capacity,s->used);
    if(s->capacity)CP("%.12f",(double)s->used/s->capacity);else CP("null");
    COUNT("accesses",s->accesses);COUNT("reads",s->hits+s->misses);COUNT("hits",s->hits);COUNT("misses",s->misses);COUNT("writes",s->writes);
    COUNT("evictions",s->evictions);COUNT("backend_reads",s->backend_reads);COUNT("backend_writes",s->backend_writes);COUNT("read_errors",s->read_errors);COUNT("write_errors",s->write_errors);
    CP(",\"hit_rate\":");if(s->hits+s->misses)CP("%.12f",(double)s->hits/(s->hits+s->misses));else CP("null");
    CP(",\"classes\":{");const char *names[]={"other","metadata","data"};
    for(unsigned i=0;i<3;++i){CP("%s\"%s\":{\"reads\":\"%llu\"",i?",":"",names[i],(unsigned long long)s->class_reads[i]);COUNT("hits",s->class_hits[i]);COUNT("misses",s->class_misses[i]);CP(",\"hit_rate\":");if(s->class_reads[i])CP("%.12f",(double)s->class_hits[i]/s->class_reads[i]);else CP("null");CP("}");}
    CP("},\"queue\":{\"order\":\"MRU_to_LRU\",\"total\":%u,\"omitted\":%u,\"head\":[",n.total,n.omitted);
    for(uint32_t i=0;i<n.head_count;++i)CP("%s%u",i?",":"",n.head[i]);
    CP("],\"tail\":[");for(uint32_t i=0;i<n.tail_count;++i)CP("%s%u",i?",":"",n.tail[i]);CP("]}}");
#undef COUNT
#undef CP
    return 0;
}
