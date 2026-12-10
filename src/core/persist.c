/* persist.c —— 作业元数据、图块结果与日志的持久化（同学 A / C）
 *
 * 磁盘布局（位于自建文件系统内）
 *   /meta/users                     账号表（user:pass:role）
 *   /meta/next_job_id               作业编号水位
 *   /logs/events.log                调度事件流水（追加）
 *   /jobs/<id>/params               作业参数（原子提交）
 *   /jobs/<id>/input.img            上传的原始图像字节（原子提交）
 *   /jobs/<id>/blocks/t<idx>.blk    已提交图块：28 字节头 + 像素（原子提交）
 *   /jobs/<id>/attempts.log         图块尝试记录（追加）
 *   /jobs/<id>/result.img           拼接后的结果图（原子提交）
 *   /jobs/<id>/done                 完成标记（原子提交）
 *
 * 所有"结果类"文件都用 fs_write_atomic 写入，因此磁盘上要么是完整且校验通过的
 * 内容，要么不存在——这是"重启续跑"能安全重建状态的基础。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "server.h"

#include "fs.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BLK_MAGIC 0x4B4C4254u /* "TBLK" */

typedef struct {
    uint32_t magic;
    uint32_t w, h, channels;
    uint32_t attempt;
    uint32_t pid;
    uint32_t crc;
} blk_hdr_t;

/* =====================================================================
 *                          小工具
 * ===================================================================== */

void persist_job_dir(uint32_t id, char *out, size_t n) {
    snprintf(out, n, "%s/%u", SRV_DIR_JOBS, id);
}

void persist_tile_path(uint32_t id, uint32_t idx, char *out, size_t n) {
    snprintf(out, n, "%s/%u/blocks/t%u.blk", SRV_DIR_JOBS, id, idx);
}

/** 从 "key=value\n" 文本中取某个键的值。 */
static int param_get(const char *text, const char *key, char *out, size_t n) {
    size_t klen = strlen(key);
    const char *p = text;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (len > klen && p[klen] == '=' && strncmp(p, key, klen) == 0) {
            size_t vlen = len - klen - 1;
            if (vlen >= n) vlen = n - 1;
            memcpy(out, p + klen + 1, vlen);
            out[vlen] = 0;
            return 0;
        }
        if (!eol) break;
        p = eol + 1;
    }
    return -1;
}

static long param_long(const char *text, const char *key, long def) {
    char v[64];
    if (param_get(text, key, v, sizeof v) != 0) return def;
    return strtol(v, NULL, 10);
}

static unsigned long long param_u64(const char *text, const char *key, unsigned long long def) {
    char v[64];
    if (param_get(text, key, v, sizeof v) != 0) return def;
    return strtoull(v, NULL, 10);
}

/* =====================================================================
 *                          编号水位
 * ===================================================================== */

int persist_next_job_id(uint32_t id) {
    char text[32];
    int n = snprintf(text, sizeof text, "%u\n", id);
    return fs_write_atomic(SRV_FILE_NEXTID, text, (size_t)n);
}

int persist_load_next_job_id(uint32_t *id) {
    uint8_t *data = NULL;
    size_t len = 0;
    int rc = fs_read_verified(SRV_FILE_NEXTID, (void **)&data, &len);
    if (rc != 0) return rc;
    char text[64];
    size_t n = len < sizeof text - 1 ? len : sizeof text - 1;
    memcpy(text, data, n);
    text[n] = 0;
    free(data);
    *id = (uint32_t)strtoul(text, NULL, 10);
    return 0;
}

/* =====================================================================
 *                          日志
 * ===================================================================== */

int persist_event_log(const event_t *ev) {
    server_t *s = srv();
    char line[512];
    int n = snprintf(line, sizeof line, "%llu\t%llu\t%s\t%u\t%u\t%u\t%d\t%d\t%s\n",
                     (unsigned long long)ev->seq, (unsigned long long)ev->ts_ms, ev->type,
                     ev->job_id, ev->tile_idx, ev->attempt, ev->slot, ev->pid, ev->detail);
    if (n <= 0) return -EINVAL;
    pthread_mutex_lock(&s->log_lock);
    int rc = fs_append_file(SRV_FILE_EVENTS, line, (size_t)n);
    pthread_mutex_unlock(&s->log_lock);
    return rc;
}

int persist_attempt_log(uint32_t job_id, const attempt_rec_t *rec) {
    server_t *s = srv();
    char path[SRV_PATH_MAX];
    snprintf(path, sizeof path, "%s/%u/attempts.log", SRV_DIR_JOBS, job_id);
    char line[512];
    int n = snprintf(line, sizeof line, "%llu\t%u\t%u\t%u\t%d\t%d\t%llu\t%llu\t%s\t%s\n",
                     (unsigned long long)now_ms(), rec->job_id, rec->tile_idx, rec->attempt,
                     rec->slot, rec->pid, (unsigned long long)rec->dispatch_ms,
                     (unsigned long long)rec->end_ms, srv_attempt_name(rec->status), rec->reason);
    if (n <= 0) return -EINVAL;
    pthread_mutex_lock(&s->log_lock);
    int rc = fs_append_file(path, line, (size_t)n);
    pthread_mutex_unlock(&s->log_lock);
    return rc;
}

/* =====================================================================
 *                          作业创建
 * ===================================================================== */

int persist_job_create(job_t *job, const uint8_t *img_data, size_t img_len) {
    char dir[SRV_PATH_MAX], blocks[256], params[256], log[256];

    persist_job_dir(job->id, dir, sizeof dir);
    int rc = fs_mkdir_p(dir);
    if (rc != 0) return rc;
    snprintf(blocks, sizeof blocks, "%s/blocks", dir);
    rc = fs_mkdir_p(blocks);
    if (rc != 0) return rc;

    rc = fs_write_atomic(job->input_path, img_data, img_len);
    if (rc != 0) return rc;

    buf_t b;
    buf_init(&b);
    buf_printf(&b, "id=%u\n", job->id);
    buf_printf(&b, "owner=%s\n", job->owner);
    buf_printf(&b, "op=%s\n", op_name(job->op));
    buf_printf(&b, "priority=%d\n", job->priority);
    buf_printf(&b, "w=%d\n", job->w);
    buf_printf(&b, "h=%d\n", job->h);
    buf_printf(&b, "channels=%d\n", job->channels);
    buf_printf(&b, "tile_size=%d\n", job->tile_size);
    buf_printf(&b, "grid_x=%d\n", job->grid_x);
    buf_printf(&b, "grid_y=%d\n", job->grid_y);
    buf_printf(&b, "total=%d\n", job->total);
    buf_printf(&b, "submit_ms=%llu\n", (unsigned long long)job->submit_ms);

    snprintf(params, sizeof params, "%s/params", dir);
    rc = fs_write_atomic(params, b.data, b.len);
    buf_free(&b);
    if (rc != 0) return rc;

    snprintf(log, sizeof log, "%s/attempts.log", dir);
    if (!fs_exists(log)) fs_create(log);
    return 0;
}

/* =====================================================================
 *                          图块提交与读取
 * ===================================================================== */

int persist_tile_commit(uint32_t job_id, uint32_t tile_idx, uint32_t attempt, int pid,
                        const srv_tile_t *t, const uint8_t *px, size_t len, uint32_t crc) {
    char path[256];
    persist_tile_path(job_id, tile_idx, path, sizeof path);

    size_t total = sizeof(blk_hdr_t) + len;
    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) return -ENOMEM;

    blk_hdr_t h;
    memset(&h, 0, sizeof h);
    h.magic = BLK_MAGIC;
    h.w = (uint32_t)t->w;
    h.h = (uint32_t)t->h;
    h.channels = (t->w > 0 && t->h > 0) ? (uint32_t)(len / ((size_t)t->w * (size_t)t->h)) : 0;
    h.attempt = attempt;
    h.pid = (uint32_t)pid;
    h.crc = crc;
    memcpy(buf, &h, sizeof h);
    if (len) memcpy(buf + sizeof h, px, len);

    int rc = fs_write_atomic(path, buf, total);
    free(buf);
    return rc;
}

int persist_read_tile(uint32_t job_id, uint32_t tile_idx, int *w, int *h, int *channels,
                      uint8_t **px, uint32_t *crc, uint32_t *attempt, int *pid) {
    char path[256];
    persist_tile_path(job_id, tile_idx, path, sizeof path);

    uint8_t *data = NULL;
    size_t len = 0;
    int rc = fs_read_verified(path, (void **)&data, &len);
    if (rc != 0) return rc;
    if (len < sizeof(blk_hdr_t)) {
        free(data);
        return -EIO;
    }
    blk_hdr_t hd;
    memcpy(&hd, data, sizeof hd);
    if (hd.magic != BLK_MAGIC) {
        free(data);
        return -EIO;
    }
    size_t plen = len - sizeof hd;
    if (plen != (size_t)hd.w * (size_t)hd.h * (size_t)hd.channels) {
        free(data);
        return -EIO;
    }
    if (crc32_calc(data + sizeof hd, plen) != hd.crc) {
        free(data);
        return -EIO;
    }

    uint8_t *out = (uint8_t *)malloc(plen ? plen : 1);
    if (!out) {
        free(data);
        return -ENOMEM;
    }
    if (plen) memcpy(out, data + sizeof hd, plen);
    free(data);

    if (w) *w = (int)hd.w;
    if (h) *h = (int)hd.h;
    if (channels) *channels = (int)hd.channels;
    if (crc) *crc = hd.crc;
    if (attempt) *attempt = hd.attempt;
    if (pid) *pid = (int)hd.pid;
    if (px) *px = out;
    else free(out);
    return 0;
}

/* =====================================================================
 *                          结果拼装与落盘
 * ===================================================================== */

int persist_assemble(job_t *job, img_t *out) {
    int oc = op_out_channels(job->op, job->channels);
    int rc = img_alloc(job->w, job->h, oc, out);
    if (rc != 0) return rc;

    for (int i = 0; i < job->total; i++) {
        int w = 0, h = 0, ch = 0;
        uint8_t *px = NULL;
        rc = persist_read_tile(job->id, (uint32_t)i, &w, &h, &ch, &px, NULL, NULL, NULL);
        if (rc != 0) {
            LOGE("作业 %u 拼图失败：图块 %d 读取错误 %s", job->id, i, fs_strerror(rc));
            img_free(out);
            return rc;
        }
        if (ch != oc || w != job->tiles[i].w || h != job->tiles[i].h) {
            LOGE("作业 %u 图块 %d 尺寸/通道不符（%dx%dx%d，期望 %dx%dx%d）", job->id, i, w, h, ch,
                 job->tiles[i].w, job->tiles[i].h, oc);
            free(px);
            img_free(out);
            return -EIO;
        }
        tile_t geo;
        geo.idx = i;
        geo.x = job->tiles[i].x;
        geo.y = job->tiles[i].y;
        geo.w = w;
        geo.h = h;
        rc = img_blit(out, &geo, px);
        free(px);
        if (rc != 0) {
            img_free(out);
            return rc;
        }
    }
    return 0;
}

int persist_job_result(job_t *job, const img_t *result) {
    img_fmt_t fmt = (result->channels == 1) ? IMG_FMT_PGM : IMG_FMT_PPM;
    uint8_t *data = NULL;
    size_t len = 0;
    int rc = img_to_mem(result, fmt, &data, &len);
    if (rc != 0) return rc;
    rc = fs_write_atomic(job->result_path, data, len);
    free(data);
    return rc;
}

int persist_job_done_marker(job_t *job, uint32_t crc) {
    char path[SRV_PATH_MAX];
    snprintf(path, sizeof path, "%s/%u/done", SRV_DIR_JOBS, job->id);
    char text[128];
    int n = snprintf(text, sizeof text, "done_ms=%llu\ntiles=%d\ncrc=%u\n",
                     (unsigned long long)job->done_ms, job->total, crc);
    return fs_write_atomic(path, text, (size_t)n);
}

/* =====================================================================
 *                          重启续跑
 * ===================================================================== */

typedef struct {
    uint32_t ids[SRV_MAX_JOBS];
    int      n;
} idlist_t;

static int collect_job_cb(const char *name, uint32_t ino, uint16_t mode, void *arg) {
    (void)ino;
    idlist_t *l = (idlist_t *)arg;
    if (mode != FS_MODE_DIR) return 0;
    if (l->n >= SRV_MAX_JOBS) return 0;
    char *end = NULL;
    unsigned long v = strtoul(name, &end, 10);
    if (!end || *end != 0 || v == 0) return 0;
    l->ids[l->n++] = (uint32_t)v;
    return 0;
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

/** 读 params 并重建 job_t（几何信息由切块函数重算，保证与提交时一致）。 */
static job_t *rebuild_job(uint32_t id) {
    char dir[SRV_PATH_MAX], params[256];
    persist_job_dir(id, dir, sizeof dir);
    snprintf(params, sizeof params, "%s/params", dir);

    uint8_t *data = NULL;
    size_t len = 0;
    if (fs_read_verified(params, (void **)&data, &len) != 0) {
        LOGW("作业 %u 的 params 缺失或未提交，跳过恢复", id);
        return NULL;
    }
    char *text = (char *)malloc(len + 1);
    if (!text) {
        free(data);
        return NULL;
    }
    memcpy(text, data, len);
    text[len] = 0;
    free(data);

    char v[64];
    if (param_get(text, "op", v, sizeof v) != 0) {
        free(text);
        return NULL;
    }
    op_t op = op_from_name(v);
    if (!op_is_valid(op)) {
        LOGW("作业 %u 的操作 %s 无法识别，跳过恢复", id, v);
        free(text);
        return NULL;
    }

    job_t *job = (job_t *)calloc(1, sizeof *job);
    if (!job) {
        free(text);
        return NULL;
    }
    job->id = id;
    job->op = op;
    if (param_get(text, "owner", v, sizeof v) == 0) str_copy(job->owner, sizeof job->owner, v);
    job->priority = (int)param_long(text, "priority", 0);
    job->w = (int)param_long(text, "w", 0);
    job->h = (int)param_long(text, "h", 0);
    job->channels = (int)param_long(text, "channels", 0);
    job->tile_size = (int)param_long(text, "tile_size", 64);
    job->submit_ms = param_u64(text, "submit_ms", 0);
    job->resumed = 1;
    snprintf(job->input_path, sizeof job->input_path, "%s/%u/input.img", SRV_DIR_JOBS, id);
    snprintf(job->result_path, sizeof job->result_path, "%s/%u/result.img", SRV_DIR_JOBS, id);
    free(text);

    if (job->w <= 0 || job->h <= 0 || job->channels <= 0 || job->tile_size <= 0) {
        LOGW("作业 %u 参数非法，跳过恢复", id);
        srv_job_free(job);
        return NULL;
    }

    tile_t *plan = NULL;
    int n = 0;
    if (img_plan_tiles(job->w, job->h, job->tile_size, &plan, &n) != 0 || n <= 0) {
        srv_job_free(job);
        return NULL;
    }
    job->total = n;
    job->grid_x = (job->w + job->tile_size - 1) / job->tile_size;
    job->grid_y = (job->h + job->tile_size - 1) / job->tile_size;
    job->tiles = (srv_tile_t *)calloc((size_t)n, sizeof(srv_tile_t));
    if (!job->tiles) {
        img_free_tiles(plan);
        srv_job_free(job);
        return NULL;
    }
    uint64_t tnow = now_ms();
    for (int i = 0; i < n; i++) {
        job->tiles[i].idx = (uint32_t)i;
        job->tiles[i].x = plan[i].x;
        job->tiles[i].y = plan[i].y;
        job->tiles[i].w = plan[i].w;
        job->tiles[i].h = plan[i].h;
        job->tiles[i].state = TILE_QUEUED;
        job->tiles[i].slot = -1;
        job->tiles[i].pid = -1;
        job->tiles[i].enqueue_ms = tnow;
    }
    img_free_tiles(plan);
    return job;
}

int persist_resume_all(void) {
    server_t *s = srv();
    idlist_t list;
    list.n = 0;
    if (fs_readdir(SRV_DIR_JOBS, collect_job_cb, &list) != 0) return 0;
    if (list.n == 0) return 0;
    qsort(list.ids, (size_t)list.n, sizeof(uint32_t), cmp_u32);

    int resumed = 0;
    for (int k = 0; k < list.n; k++) {
        uint32_t id = list.ids[k];
        job_t *job = rebuild_job(id);
        if (!job) continue;

        /* 1) 完成标记和可读取的结果图必须同时存在。 */
        char dir[SRV_PATH_MAX], donep[256];
        persist_job_dir(id, dir, sizeof dir);
        snprintf(donep, sizeof donep, "%s/done", dir);
        int completed = 0;
        uint64_t done_ms = 0;
        uint8_t *ddata = NULL;
        size_t dlen = 0;
        if (fs_read_verified(donep, (void **)&ddata, &dlen) == 0) {
            char *t = (char *)malloc(dlen + 1);
            if (t) {
                memcpy(t, ddata, dlen);
                t[dlen] = 0;
                done_ms = param_u64(t, "done_ms", 0);
                free(t);
                completed = 1;
            }
        }
        free(ddata);
        if (completed) {
            void *result_data = NULL;
            size_t result_len = 0;
            completed = fs_read_verified(job->result_path, &result_data, &result_len) == 0 &&
                        result_len > 0;
            free(result_data);
        }

        /* 2) 逐块核对 */
        int committed = 0;
        int out_channels = op_out_channels(job->op, job->channels);
        for (int i = 0; i < job->total; i++) {
            int w = 0, h = 0, ch = 0;
            uint8_t *px = NULL;
            uint32_t crc = 0, att = 0;
            int pid = -1;
            int rc = persist_read_tile(id, (uint32_t)i, &w, &h, &ch, &px, &crc, &att, &pid);
            if (rc != 0) continue;
            free(px);
            if (w != job->tiles[i].w || h != job->tiles[i].h || ch != out_channels) continue;
            srv_tile_t *t = &job->tiles[i];
            t->state = TILE_DONE;
            t->committed = 1;
            t->crc = crc;
            t->attempt = att;
            t->pid = pid;
            t->dispatch_ms = 0;
            t->end_ms = done_ms;
            committed++;
        }
        job->committed = committed;

        /* 3) 判定状态 */
        if (completed && committed == job->total) {
            job->state = JOB_COMPLETED;
            job->done_ms = done_ms ? done_ms : now_ms();
        } else if (committed == job->total) {
            /* 图块齐全但结果图还没写完：崩溃恰好发生在拼图阶段 —— 立刻补齐 */
            img_t result;
            memset(&result, 0, sizeof result);
            int rc = persist_assemble(job, &result);
            if (rc == 0) {
                rc = persist_job_result(job, &result);
                if (rc == 0) {
                    job->state = JOB_COMPLETED;
                    job->done_ms = now_ms();
                    persist_job_done_marker(job, crc32_calc(result.px,
                                                           (size_t)result.w * result.h *
                                                               result.channels));
                    LOGI("作业 %u 图块齐全但缺少结果图，已补齐", id);
                }
            }
            img_free(&result);
            if (rc != 0) {
                job->state = JOB_FAILED;
                job->done_ms = now_ms();
                str_copy(job->fail_reason, sizeof job->fail_reason, fs_strerror(rc));
                LOGE("作业 %u 恢复结果图失败：%s", id, job->fail_reason);
            }
        } else {
            job->state = JOB_RUNNING;
        }

        /* 4) 挂入全局表并把缺失图块入队 */
        pthread_mutex_lock(&s->lock);
        if (s->job_count < SRV_MAX_JOBS) {
            s->jobs[s->job_count++] = job;
            s->metrics.jobs_resumed++;
            if (job->state == JOB_RUNNING) sched_enqueue_job(job);
            pthread_mutex_unlock(&s->lock);
            resumed++;
            LOGI("恢复作业 %u：%d/%d 图块已提交，状态=%s", id, committed, job->total,
                 srv_state_name(job->state));
            srv_emit("JOB_RESUME", id, 0, 0, -1, 0, "committed=%d/%d state=%s", committed,
                     job->total, srv_state_name(job->state));
        } else {
            pthread_mutex_unlock(&s->lock);
            srv_job_free(job);
            LOGW("作业表已满，放弃恢复作业 %u", id);
        }
    }
    return resumed;
}
