/* server.h —— 服务端核心状态模型与对外接口（同学 A / C / D 共用）
 *
 * 线程模型
 *   - 调度线程：唯一修改作业/图块/队列/worker 状态的线程（除"提交作业"入口外）
 *   - 连接线程：TCP 客户端每连接一线程；HTTP 每连接一线程
 *   - worker reader 线程：只负责把 IPC 消息转成事件放入队列
 *   所有共享状态由 server_t.lock 保护；需要落盘的操作在锁外执行，
 *   用 TILE_COMMITTING / JOB_COMPLETING 中间态保证"只计一次"。
 */
#ifndef OSLAB_SERVER_H
#define OSLAB_SERVER_H

#include <pthread.h>
#include <stdint.h>

#include "common.h"
#include "image.h"
#include "wproto.h"

#define SRV_MAX_JOBS        128
#define SRV_MAX_TILES       8192
#define SRV_EVENT_CAP       4096
#define SRV_NAME_MAX        32
#define SRV_PATH_MAX        160
#define SRV_MAX_RETRIES     5

/* ---------------- 状态枚举 ---------------- */

typedef enum {
    TILE_QUEUED = 0,
    TILE_RUNNING = 1,
    TILE_COMMITTING = 2, /* 已接纳结果，正在落盘（锁外执行） */
    TILE_DONE = 3
} tile_state_t;

typedef enum {
    JOB_QUEUED = 0,
    JOB_RUNNING = 1,
    JOB_COMPLETING = 2, /* 全部图块已提交，正在拼图 */
    JOB_COMPLETED = 3,
    JOB_FAILED = 4
} job_state_t;

typedef enum {
    ATT_RUNNING = 0,
    ATT_OK = 1,           /* 成功提交 */
    ATT_WORKER_EXIT = 2,  /* worker 退出导致失败 */
    ATT_TIMEOUT = 3,      /* 心跳或任务超时 */
    ATT_STALE = 4,        /* 过期结果被丢弃 */
    ATT_INVALID = 5,      /* 结果校验失败 */
    ATT_PREEMPT = 6,      /* 被抢占 */
    ATT_ABORTED = 7       /* 服务端关闭 */
} attempt_status_t;

typedef enum { WS_NONE = 0, WS_STARTING = 1, WS_IDLE = 2, WS_BUSY = 3, WS_DEAD = 4 } worker_state_e;

typedef enum {
    POLICY_PRIORITY = 0, /* 必做：两级优先级 + 同级 FIFO + 非抢占 */
    POLICY_FIFO = 1,     /* 拓展：忽略优先级的全局 FIFO */
    POLICY_PREEMPT = 2   /* 拓展：高优先级到达时抢占低优先级图块 */
} policy_t;

/* ---------------- 数据结构 ---------------- */

typedef struct attempt_rec {
    uint32_t job_id;
    uint32_t tile_idx;
    uint32_t attempt;
    int      slot;
    int      pid;
    uint64_t dispatch_ms;
    uint64_t end_ms;
    int      status;
    char     reason[64];
    struct attempt_rec *next;
} attempt_rec_t;

/* 服务端侧图块状态（注意与 image.h 的 tile_t 区分，后者只描述几何） */
typedef struct {
    uint32_t     idx;
    int          x, y, w, h;
    tile_state_t state;
    uint32_t     attempt; /* 当前尝试号，从 1 开始 */
    int          slot;    /* 当前持有它的 worker，-1 表示无 */
    int          pid;
    uint64_t     enqueue_ms;
    uint64_t     dispatch_ms;
    uint64_t     end_ms;
    int          committed; /* 是否已提交（去重关键字段） */
    uint32_t     crc;       /* 已提交像素的 CRC32 */
    uint32_t     retries;   /* 失败次数 */
} srv_tile_t;

typedef struct {
    uint32_t     id;
    char         owner[SRV_NAME_MAX];
    op_t         op;
    int          priority; /* 0 普通, 1 高 */
    int          w, h, channels;
    int          tile_size;
    int          grid_x, grid_y;
    int          total;
    int          committed;
    job_state_t  state;
    uint64_t     submit_ms;
    uint64_t     first_dispatch_ms;
    uint64_t     done_ms;
    int          resumed; /* 由重启恢复而来 */
    char         input_path[SRV_PATH_MAX];
    char         result_path[SRV_PATH_MAX];
    char         fail_reason[64];
    srv_tile_t  *tiles;
    attempt_rec_t *attempts; /* 最新在前 */
    int          attempt_count;
} job_t;

typedef struct {
    int      slot;
    int      pid;
    int      state;
    uint32_t job_id;
    uint32_t tile_idx;
    uint32_t attempt;
    uint64_t dispatch_ms;
    uint64_t last_seen_ms; /* 单调时钟 */
    int      tasks_done;
    int      respawns;
    uint64_t started_ms;
    int      preempt_flag; /* 该 worker 因抢占被杀，等待死亡事件 */
    int      timeout_flag; /* 该 worker 因超时被杀 */
} srv_worker_t;

typedef struct {
    uint64_t seq; /* 全局递增序号，用于增量拉取 */
    uint64_t ts_ms;
    char     type[32];
    uint32_t job_id;
    uint32_t tile_idx;
    uint32_t attempt;
    int      slot;
    int      pid;
    char     detail[192];
} event_t;

typedef struct qentry {
    uint32_t       job_id;
    uint32_t       tile_idx;
    int            priority;
    uint64_t       seq;
    struct qentry *prev;
    struct qentry *next;
} qentry_t;

typedef struct {
    uint64_t jobs_submitted;
    uint64_t jobs_completed;
    uint64_t jobs_resumed;
    uint64_t jobs_failed;
    uint64_t tiles_dispatched;
    uint64_t tiles_committed;
    uint64_t tiles_failed;
    uint64_t tiles_retried;
    uint64_t stale_results;
    uint64_t worker_deaths;
    uint64_t worker_respawns;
    uint64_t sum_wait_high_ms;
    uint64_t cnt_wait_high;
    uint64_t sum_wait_normal_ms;
    uint64_t cnt_wait_normal;
    uint64_t sum_turnaround_ms;
    uint64_t policy_switches;
    uint64_t preemptions;
} metrics_t;

typedef struct {
    char image_path[512];
    char web_root[512];
    char bind_addr[64];
    int  tcp_port;
    int  http_port;
    int  workers;
    int  tile_size;
    int  demo_delay_ms;
    int  policy;
    int  task_timeout_ms;
    int  heartbeat_timeout_ms;
    int  max_retries;
    int  cache_blocks;
    int  auto_init; /* 镜像不存在时自动格式化 */
    uint32_t image_mb;
    uint32_t image_inodes;
} server_config_t;

typedef struct {
    pthread_mutex_t lock;       /* 保护作业/图块/队列/worker/指标 */
    pthread_mutex_t ev_lock;    /* 保护事件环形缓冲（独立于 lock，允许持锁时调用 srv_emit） */
    pthread_mutex_t log_lock;   /* 串行化对文件系统的追加写（事件日志、尝试日志） */
    pthread_mutex_t input_lock; /* 输入图像缓存 */

    server_config_t cfg;

    job_t *jobs[SRV_MAX_JOBS];
    int    job_count;
    uint32_t next_job_id;

    srv_worker_t workers[WORKER_MAX];
    int            worker_count;

    qentry_t *qhead;
    qentry_t *qtail;
    int       qlen;
    uint64_t  qseq;

    event_t *events;
    int      event_cap;
    int      event_count;
    int      event_head; /* 下一个写入位置 */
    uint64_t event_total;

    metrics_t metrics;

    int policy;
    int paused;
    int demo_delay_ms;
    int running;
    int shutting_down;
    int restoring;
    int backing_up;
    int submissions_inflight;
    uint64_t start_ms;
} server_t;

/** 全局服务端状态（进程内单例）。 */
server_t *srv(void);

/* ---------------- 生命周期 ---------------- */

int  srv_init(const server_config_t *cfg);
int  srv_start(void);      /* 启动调度线程、worker 池、TCP/HTTP 服务 */
void srv_shutdown(void);   /* 优雅关闭：停调度、关 worker、同步并卸载文件系统 */
void srv_reset_jobs(void); /* 清空内存中的作业/队列/worker 状态（恢复镜像时使用） */

/* ---------------- 事件 ---------------- */

void srv_emit(const char *type, uint32_t job_id, uint32_t tile_idx, uint32_t attempt, int slot,
              int pid, const char *fmt, ...);

/* ---------------- 作业 ---------------- */

/**
 * 提交作业：解析图像、分配编号、切块、持久化、图块入队。
 * 成功返回 0 并通过 job_id_out 返回作业号；失败返回负 errno，err 写入原因。
 */
int srv_submit(const char *owner, const uint8_t *img_data, size_t img_len, op_t op, int priority,
               uint32_t *job_id_out, char *err, size_t err_len);

job_t *srv_find_job(uint32_t job_id); /* 需在持锁下调用 */
/** 访问控制：管理员放行；普通用户只能访问自己的作业。0 允许，-ENOENT 不存在，-EACCES 拒绝。 */
int srv_job_access(uint32_t job_id, const char *user, int role);
const char *srv_state_name(int state);
const char *srv_tile_state_name(int state);
const char *srv_policy_name(int policy);
const char *srv_attempt_name(int status);
const char *srv_worker_state_name(int state);
void srv_job_free(job_t *job);

/** 读取某作业的输入图像（带小缓存），调用方用 img_free 释放。 */
int srv_job_input(uint32_t job_id, img_t *out);

/* ---------------- 尝试记录与就绪队列（需在持锁下调用） ---------------- */

attempt_rec_t *srv_attempt_begin(job_t *job, uint32_t tile_idx, uint32_t attempt, int slot, int pid,
                                 uint64_t dispatch_ms);
void srv_attempt_end(job_t *job, attempt_rec_t *rec, int status, const char *reason);

void      q_push(uint32_t job_id, uint32_t tile_idx, int priority);
qentry_t *q_pop_best(void); /* 按当前策略取下一个图块；空队列返回 NULL */
int       q_remove_job(uint32_t job_id);
void      q_clear(void);
int       q_count_priority(int priority);

/* ---------------- 查询（生成 JSON / 二进制） ---------------- */

enum { P2_PATH, P2_START, P2_LIMIT, P2_GEN, P2_COUNTS, P2_LEVEL, P2_CHILD, P2_COUNT, P2_INODE, P2_IGEN, P2_OFFSET, P2_LOGICAL, P2_JOB, P2_TILE, P2_FIELDS };
typedef struct { uint32_t seen; uint64_t values[P2_FIELDS]; char path[512]; char level[20]; } fs_p2_request_t;
int srv_fs_cache_json(buf_t *out,uint32_t head,uint32_t tail,int expected,uint64_t generation);
int srv_fs_check_json(int repair, buf_t *out);
int srv_fs_p2_json(buf_t *out, int kind, const fs_p2_request_t *request);
void persist_job_dir(uint32_t id, char *out, size_t n);
void persist_tile_path(uint32_t id, uint32_t idx, char *out, size_t n);

/* Filesystem adapters take no server-state lock; negative errno on failure. */
int srv_fs_overview_json(buf_t *out, int has_generation, uint64_t generation);
int srv_fs_bitmap_json(buf_t *out, int inodes, int aggregate, uint32_t start,
    uint32_t count, uint32_t buckets, int has_generation, uint64_t generation);
void srv_state_json(const char *user, int role, buf_t *out);
void srv_job_json(uint32_t job_id, buf_t *out);
void srv_list_jobs_json(const char *owner_or_null, buf_t *out);
void srv_tile_history_json(uint32_t job_id, uint32_t tile_idx, buf_t *out);
void srv_events_json(const char *user, int role, uint64_t since_seq, buf_t *out);
void srv_metrics_json(buf_t *out);
/* 按用户权限输出最近时间窗内的 attempt 快照；limit 限制响应大小。 */
void srv_timeline_json(const char *user, int role, uint32_t job_id,
                       uint64_t window_ms, int limit, buf_t *out);
/** 生成便于在终端阅读的纯文本状态报告。 */
void srv_summary_text(buf_t *out, const char *user, int role);

/** 取某图块已提交像素（RGB 或灰度），成功返回 0；未提交返回 -ENOENT。 */
int srv_tile_pixels(uint32_t job_id, uint32_t tile_idx, int *w, int *h, int *channels,
                    uint8_t **px);

/** 取原图或结果图的 BMP 编码；which: 0 输入, 1 结果。 */
int srv_image_bmp(uint32_t job_id, int which, uint8_t **data, size_t *len);

/* ---------------- 管理操作（需要管理员权限，由调用方校验） ---------------- */

int srv_kill_worker(int slot);
int srv_set_policy(const char *name);
int srv_set_delay(int ms);
int srv_pause(void);
int srv_resume(void);
int srv_backup(const char *path, char *err, size_t err_len);
int srv_restore(const char *path, char *err, size_t err_len);
int srv_set_cache(uint32_t blocks);

/* ---------------- 调度（内部） ---------------- */

int  sched_start(void);
void sched_stop(void);
/** 把某作业的未完成图块入队（提交与恢复时使用）。 */
void sched_enqueue_job(job_t *job);
/** 高优先级作业到达通知（抢占式策略使用）。 */
void sched_notify_high_priority(void);
/** 故障注入：让指定 slot 的下一次派发带上故障标志（自动化测试用）。 */
void sched_inject_fault(int slot, int kind);
int  sched_get_fault(int slot);
/** 启动（或补充）一个 worker 进程；内部带重试与延迟补齐。is_respawn 用于指标统计。 */
int  sched_spawn_worker(int slot, int is_respawn);
/** 周期性重试失败的补充、检测启动超时的 worker。 */
void sched_housekeep(void);

/* ---------------- 持久化（内部） ---------------- */

int persist_job_create(job_t *job, const uint8_t *img_data, size_t img_len);
int persist_tile_commit(uint32_t job_id, uint32_t tile_idx, uint32_t attempt, int pid,
                        const srv_tile_t *t, const uint8_t *px, size_t len, uint32_t crc);
int persist_job_result(job_t *job, const img_t *result);
int persist_job_done_marker(job_t *job, uint32_t crc);
int persist_attempt_log(uint32_t job_id, const attempt_rec_t *rec);
int persist_next_job_id(uint32_t id);
int persist_event_log(const event_t *ev);
int persist_load_next_job_id(uint32_t *id);
/** 启动时扫描文件系统，重建作业状态并把缺失图块重新入队。 */
int persist_resume_all(void);
/** 读取某作业已提交的图块（校验后返回像素）。 */
int persist_read_tile(uint32_t job_id, uint32_t tile_idx, int *w, int *h, int *channels,
                      uint8_t **px, uint32_t *crc, uint32_t *attempt, int *pid);
/** 从各图块文件拼出结果图。 */
int persist_assemble(job_t *job, img_t *out);

/* 路径约定 */
#define SRV_DIR_META   "/meta"
#define SRV_DIR_LOGS   "/logs"
#define SRV_DIR_JOBS   "/jobs"
#define SRV_FILE_USERS "/meta/users"
#define SRV_FILE_NEXTID "/meta/next_job_id"
#define SRV_FILE_EVENTS "/logs/events.log"

/* ---------------- 鉴权（内部） ---------------- */

int  auth_login(const char *user, const char *pass, int *role_out);
/** 首次启动时写入默认账号表（已存在则不动）。 */
int  auth_init_users(void);
int  auth_session_create(const char *user, int role, char *token_out, size_t n);
int  auth_session_lookup(const char *token, char *user_out, size_t n, int *role_out);
void auth_session_destroy(const char *token);
void auth_session_clear(void);

#define ROLE_USER  0
#define ROLE_ADMIN 1

/* ---------------- JSON 辅助 ---------------- */

void json_str(buf_t *b, const char *s);
void json_kv_str(buf_t *b, const char *k, const char *v);
void json_kv_int(buf_t *b, const char *k, long v);
void json_kv_u64(buf_t *b, const char *k, uint64_t v);

/* ---------------- 网络服务 ---------------- */

int  tcp_server_start(const char *bind_addr, int port);
void tcp_server_stop(void);
int  http_server_start(const char *bind_addr, int port, const char *web_root);
void http_server_stop(void);

#endif /* OSLAB_SERVER_H */
