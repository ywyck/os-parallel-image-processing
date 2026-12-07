/* wproto.h —— 服务端 ↔ 工作进程 的 IPC 消息格式（同学 C）
 *
 * 传输通道：fork 后建立的 socketpair（AF_UNIX, SOCK_STREAM）。
 * 每条消息 = 固定头 wmsg_hdr_t + 可选负载（像素数据）。
 *
 * 负载语义：
 *   WMSG_TASK   负载 = 带 halo 的输入区域像素（pad_w * pad_h * channels）
 *   WMSG_RESULT 负载 = 处理后的图块像素（w * h * out_channels）
 */
#ifndef OSLAB_WPROTO_H
#define OSLAB_WPROTO_H

#include <stdint.h>

#define WMSG_MAGIC 0x4B534B57u /* "WKSK" */

typedef enum {
    WMSG_TASK = 1,      /* 服务端 -> worker：派发图块 */
    WMSG_RESULT = 2,    /* worker -> 服务端：回传结果 */
    WMSG_HEARTBEAT = 3, /* worker -> 服务端：处理中保活 */
    WMSG_SHUTDOWN = 4,  /* 服务端 -> worker：正常退出 */
    WMSG_READY = 5      /* worker -> 服务端：启动完成 */
} wmsg_type_t;

/* 故障注入（用于自动化测试，代替手工 kill） */
typedef enum {
    WFAULT_NONE = 0,
    WFAULT_CRASH_ON_RECV = 1, /* 收到任务后立即崩溃 */
    WFAULT_CRASH_MIDWAY = 2   /* 处理中途崩溃 */
} wfault_t;

/* 结果状态码 */
#define WSTATUS_OK 0u
#define WSTATUS_BAD_INPUT 100u  /* 负载长度或校验和不符 */
#define WSTATUS_BAD_OP 101u     /* 未知操作 */
#define WSTATUS_INTERNAL 102u   /* 内存不足等 */

typedef struct {
    uint32_t magic;
    uint32_t type;
    uint32_t job_id;
    uint32_t tile_idx;
    uint32_t attempt;
    uint32_t op;
    uint32_t x, y, w, h;   /* 图块在原图中的位置与实际尺寸 */
    uint32_t halo;         /* 邻域半径 */
    uint32_t channels;     /* 输入通道数 */
    uint32_t out_channels; /* 输出通道数 */
    uint32_t pad_w, pad_h; /* 带 halo 的输入区域尺寸 */
    uint32_t payload_len;
    uint32_t payload_crc;
    uint32_t delay_ms; /* 演示延时（可关闭） */
    uint32_t fault;    /* 故障注入 */
    uint32_t status;   /* 结果状态 */
    uint32_t elapsed_ms;
    uint32_t pid;
    uint32_t reserved;
} wmsg_hdr_t;

/* ---------------- 进程池接口 ---------------- */

#define WORKER_MAX 32

/* 事件类型：reader 线程把 worker 的消息转成事件交给调度线程 */
typedef enum {
    WE_READY = 1,
    WE_RESULT = 2,
    WE_HEARTBEAT = 3,
    WE_DEATH = 4 /* 通道 EOF 或读取错误：worker 已退出 */
} worker_event_kind_t;

typedef struct {
    int        kind;
    int        slot;
    wmsg_hdr_t hdr;
    uint8_t   *payload;    /* 仅 WE_RESULT 非空，接收方负责 free */
    int        exit_status; /* WE_DEATH：waitpid 得到的原始状态（可能为 -1 表示未知） */
} worker_event_t;

/** 初始化进程池（不启动 worker）。 */
int worker_pool_init(void);

/** 启动一个 worker 进程并绑定到 slot。 */
int worker_pool_spawn(int slot);

/** 向 worker 发送任务（头 + 负载）。 */
int worker_pool_send_task(int slot, const wmsg_hdr_t *hdr, const uint8_t *payload);

/** 终止指定 worker（管理员操作 / 超时处理）。 */
int worker_pool_kill(int slot, int sig);

/** 回收已退出的 worker：waitpid + 关闭通道 + 等待 reader 线程结束。 */
int worker_pool_reap(int slot, int *exit_status);

/** 取出事件；timeout_ms < 0 阻塞等待，0 立即返回。返回 1 取出成功，0 超时，-1 错误。 */
int worker_pool_pop_event(worker_event_t *ev, int timeout_ms);

void worker_event_free(worker_event_t *ev);

/** 当前存活的 worker 数量。 */
int worker_pool_alive(void);

/** 取指定 slot 的 PID（未存活返回 -1）。 */
int worker_pool_pid(int slot);

/** 登记/注销需要在子进程中关闭的 fd（监听套接字、客户端连接、镜像文件等）。 */
void worker_pool_register_fd(int fd);
void worker_pool_unregister_fd(int fd);

/** 关闭全部 worker（先发 SHUTDOWN，超时后 SIGKILL）。 */
void worker_pool_shutdown(void);

/** worker 进程主循环（仅在 fork 出的子进程中调用）。 */
int worker_main(int fd, int slot);

#endif /* OSLAB_WPROTO_H */
