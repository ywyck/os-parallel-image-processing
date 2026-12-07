/* proto.h —— 客户端 ↔ 服务端 TCP 协议（同学 A）
 *
 * 帧格式（定长 12 字节头 + 负载）：
 *   magic  u32  0x4F535043 ("OSPC")
 *   type   u16  消息类型
 *   flags  u16  预留
 *   len    u32  负载字节数
 *
 * 负载约定：
 *   控制类消息：UTF-8 文本，每行 "key=value\n"，以空行结束；
 *   若还有二进制数据（图像上传/下载），紧跟在 "\n\n" 之后。
 */
#ifndef OSLAB_PROTO_H
#define OSLAB_PROTO_H

#include <stddef.h>
#include <stdint.h>

#include "common.h"

#define PFRAME_MAGIC 0x4F535043u /* "OSPC" */
#define PFRAME_MAX_PAYLOAD (128u * 1024u * 1024u)

typedef struct {
    uint32_t magic;
    uint16_t type;
    uint16_t flags;
    uint32_t len;
} pframe_t;

typedef enum {
    P_REQ_LOGIN = 1,
    P_RSP_LOGIN = 2,
    P_REQ_SUBMIT = 3,
    P_RSP_SUBMIT = 4,
    P_REQ_JOB = 5,
    P_RSP_JOB = 6,
    P_REQ_LIST_JOBS = 7,
    P_RSP_LIST_JOBS = 8,
    P_REQ_TILE_HISTORY = 9,
    P_RSP_TILE_HISTORY = 10,
    P_REQ_DOWNLOAD = 11,
    P_RSP_DOWNLOAD = 12,
    P_REQ_STATE = 13,
    P_RSP_STATE = 14,
    P_REQ_EVENTS = 15,
    P_RSP_EVENTS = 16,
    P_REQ_ADMIN = 20,
    P_RSP_ADMIN = 21,
    P_REQ_SUMMARY = 34,
    P_RSP_SUMMARY = 35,
    P_REQ_LOGOUT = 30,
    P_REQ_PING = 31,
    P_RSP_PONG = 32,
    P_RSP_ERROR = 99
} pmsg_type_t;

/* 管理员子命令（放在 P_REQ_ADMIN 的 cmd 字段） */
#define ADMIN_KILL_WORKER "kill_worker"
#define ADMIN_SET_POLICY  "set_policy"
#define ADMIN_SET_DELAY   "set_delay"
#define ADMIN_PAUSE       "pause"
#define ADMIN_RESUME      "resume"
#define ADMIN_BACKUP      "backup"
#define ADMIN_RESTORE     "restore"
#define ADMIN_CACHE       "cache"
#define ADMIN_INJECT      "inject"

/* ---------------- 帧收发 ---------------- */

/** 发送一帧；payload 可为 NULL（len=0）。 */
int pframe_send(int fd, uint16_t type, const void *payload, uint32_t len);

/** 接收一帧；成功返回 0，payload 由调用方 free。对端关闭返回 -1。 */
int pframe_recv(int fd, pframe_t *hdr, uint8_t **payload);

/* ---------------- key=value 文本负载 ---------------- */

#define KV_MAX 64

typedef struct {
    char key[32];
    char val[256];
} kv_t;

/** 解析 "key=value\n..." 文本；返回条目数，-1 表示格式错误。 */
int kv_parse(const char *text, size_t len, kv_t *out, int max);

const char *kv_get(const kv_t *kv, int n, const char *key);
long        kv_get_int(const kv_t *kv, int n, const char *key, long def);

/** 把 "\n\n" 之前的文本部分解析成 kv，返回二进制部分起始偏移；无二进制返回 -1。 */
long kv_parse_with_binary(const uint8_t *payload, size_t len, kv_t *out, int max,
                          const uint8_t **bin, size_t *bin_len);

void kv_set(buf_t *b, const char *key, const char *val);
void kv_set_int(buf_t *b, const char *key, long val);
void kv_set_u64(buf_t *b, const char *key, uint64_t val);
void kv_end(buf_t *b); /* 追加空行，结束文本部分 */

/** 构造错误响应负载。 */
void kv_error(buf_t *b, int code, const char *msg);

#endif /* OSLAB_PROTO_H */
