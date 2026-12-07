/* common.h —— 全项目公共基础设施
 * 时间、CRC32、动态缓冲区、日志、字符串与可靠 IO 工具。
 */
#ifndef OSLAB_COMMON_H
#define OSLAB_COMMON_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

/* ---------------- 时间 ---------------- */

/** 墙钟毫秒时间戳（用于事件日志、持久化记录，跨重启可比）。 */
uint64_t now_ms(void);

/** 单调时钟毫秒（用于超时、看门狗，不受系统时间调整影响）。 */
uint64_t mono_ms(void);

/** 把毫秒时间戳格式化为 "HH:MM:SS.mmm"。 */
void fmt_time_ms(uint64_t ms, char *out, size_t n);

/** 把毫秒时间戳格式化为 "MM-DD HH:MM:SS.mmm"（日志用）。 */
void fmt_time_ms_full(uint64_t ms, char *out, size_t n);

/* ---------------- CRC32 ---------------- */

uint32_t crc32_init(void);
uint32_t crc32_update(uint32_t crc, const void *data, size_t len);
uint32_t crc32_calc(const void *data, size_t len);

/* ---------------- 动态缓冲区 ---------------- */

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} buf_t;

void buf_init(buf_t *b);
void buf_reset(buf_t *b); /* 清空内容但保留已分配容量 */
int  buf_reserve(buf_t *b, size_t need);
int  buf_append(buf_t *b, const void *data, size_t len);
int  buf_append_str(buf_t *b, const char *s);
int  buf_printf(buf_t *b, const char *fmt, ...);
void buf_free(buf_t *b);

/* ---------------- 日志 ---------------- */

typedef enum { LOG_DEBUG = 0, LOG_INFO = 1, LOG_WARN = 2, LOG_ERROR = 3 } loglevel_t;

void log_set_level(loglevel_t lv);
void log_set_file(const char *path);
void log_close(void);
void log_msg(loglevel_t lv, const char *fmt, ...);

#define LOGD(...) log_msg(LOG_DEBUG, __VA_ARGS__)
#define LOGI(...) log_msg(LOG_INFO, __VA_ARGS__)
#define LOGW(...) log_msg(LOG_WARN, __VA_ARGS__)
#define LOGE(...) log_msg(LOG_ERROR, __VA_ARGS__)

/* ---------------- 字符串工具 ---------------- */

int  str_eq(const char *a, const char *b);
void str_copy(char *dst, size_t n, const char *src);
char *str_trim(char *s);
int  str_starts_with(const char *s, const char *prefix);
int  str_ends_with(const char *s, const char *suffix);

/* ---------------- 可靠 IO ---------------- */

/** 写满 len 字节，失败返回 -1。 */
int write_all(int fd, const void *buf, size_t len);

/** 读满 len 字节；对方提前关闭返回 -1。 */
int read_exact(int fd, void *buf, size_t len);

/** 读到 EOF 或缓冲满，返回实际字节数，-1 表示错误。 */
ssize_t read_full(int fd, void *buf, size_t cap);

/** 在字符串中查找 "\n\n" 分隔符（协议用），返回偏移，未找到返回 -1。 */
long find_double_nl(const char *data, size_t len);

#endif /* OSLAB_COMMON_H */
