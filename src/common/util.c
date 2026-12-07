/* util.c —— 公共基础设施实现 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "common.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---------------- 时间 ---------------- */

uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000ull);
}

uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000ull);
}

static void fmt_common(uint64_t ms, char *out, size_t n, int with_date) {
    time_t sec = (time_t)(ms / 1000ull);
    unsigned msec = (unsigned)(ms % 1000ull);
    struct tm tmv;
    localtime_r(&sec, &tmv);
    if (with_date)
        snprintf(out, n, "%02d-%02d %02d:%02d:%02d.%03u", tmv.tm_mon + 1, tmv.tm_mday,
                 tmv.tm_hour, tmv.tm_min, tmv.tm_sec, msec);
    else
        snprintf(out, n, "%02d:%02d:%02d.%03u", tmv.tm_hour, tmv.tm_min, tmv.tm_sec, msec);
}

void fmt_time_ms(uint64_t ms, char *out, size_t n) { fmt_common(ms, out, n, 0); }

void fmt_time_ms_full(uint64_t ms, char *out, size_t n) { fmt_common(ms, out, n, 1); }

/* ---------------- CRC32 ---------------- */

static uint32_t g_crc_table[256];
static int      g_crc_ready = 0;
static pthread_once_t g_crc_once = PTHREAD_ONCE_INIT;

static void crc_init_table(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        g_crc_table[i] = c;
    }
    g_crc_ready = 1;
}

uint32_t crc32_init(void) {
    pthread_once(&g_crc_once, crc_init_table);
    return 0xFFFFFFFFu;
}

uint32_t crc32_update(uint32_t crc, const void *data, size_t len) {
    if (!g_crc_ready) crc32_init();
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) crc = g_crc_table[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    return crc;
}

uint32_t crc32_calc(const void *data, size_t len) {
    return crc32_update(crc32_init(), data, len) ^ 0xFFFFFFFFu;
}

/* ---------------- 动态缓冲区 ---------------- */

void buf_init(buf_t *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

void buf_reset(buf_t *b) { b->len = 0; }

int buf_reserve(buf_t *b, size_t need) {
    if (b->cap - b->len >= need) return 0;
    size_t want = b->len + need;
    size_t cap = b->cap ? b->cap : 128;
    while (cap < want) cap *= 2;
    uint8_t *p = (uint8_t *)realloc(b->data, cap);
    if (!p) return -ENOMEM;
    b->data = p;
    b->cap = cap;
    return 0;
}

int buf_append(buf_t *b, const void *data, size_t len) {
    if (len == 0) return 0;
    int rc = buf_reserve(b, len);
    if (rc) return rc;
    memcpy(b->data + b->len, data, len);
    b->len += len;
    return 0;
}

int buf_append_str(buf_t *b, const char *s) { return buf_append(b, s, strlen(s)); }

int buf_printf(buf_t *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char tmp[1024];
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return -EINVAL;
    if ((size_t)n < sizeof tmp) return buf_append(b, tmp, (size_t)n);

    /* 需要更大缓冲 */
    char *big = (char *)malloc((size_t)n + 1);
    if (!big) return -ENOMEM;
    va_start(ap, fmt);
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    va_end(ap);
    int rc = buf_append(b, big, (size_t)n);
    free(big);
    return rc;
}

void buf_free(buf_t *b) {
    free(b->data);
    buf_init(b);
}

/* ---------------- 日志 ---------------- */

static loglevel_t     g_level = LOG_INFO;
static FILE          *g_logfile = NULL;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

static const char *level_name(loglevel_t lv) {
    switch (lv) {
        case LOG_DEBUG: return "DEBUG";
        case LOG_INFO:  return "INFO ";
        case LOG_WARN:  return "WARN ";
        default:        return "ERROR";
    }
}

void log_set_level(loglevel_t lv) { g_level = lv; }

void log_set_file(const char *path) {
    pthread_mutex_lock(&g_log_lock);
    if (g_logfile) fclose(g_logfile);
    g_logfile = path ? fopen(path, "a") : NULL;
    pthread_mutex_unlock(&g_log_lock);
}

void log_close(void) {
    pthread_mutex_lock(&g_log_lock);
    if (g_logfile) { fclose(g_logfile); g_logfile = NULL; }
    pthread_mutex_unlock(&g_log_lock);
}

void log_msg(loglevel_t lv, const char *fmt, ...) {
    if (lv < g_level) return;
    char ts[32];
    fmt_time_ms_full(now_ms(), ts, sizeof ts);

    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);

    pthread_mutex_lock(&g_log_lock);
    fprintf(stderr, "[%s] %s %s\n", ts, level_name(lv), msg);
    fflush(stderr);
    if (g_logfile) {
        fprintf(g_logfile, "[%s] %s %s\n", ts, level_name(lv), msg);
        fflush(g_logfile);
    }
    pthread_mutex_unlock(&g_log_lock);
}

/* ---------------- 字符串 ---------------- */

int str_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    return strcmp(a, b) == 0;
}

void str_copy(char *dst, size_t n, const char *src) {
    if (n == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t len = strlen(src);
    if (len >= n) len = n - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

char *str_trim(char *s) {
    if (!s) return s;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
    return s;
}

int str_starts_with(const char *s, const char *prefix) {
    if (!s || !prefix) return 0;
    size_t n = strlen(prefix);
    return strncmp(s, prefix, n) == 0;
}

int str_ends_with(const char *s, const char *suffix) {
    if (!s || !suffix) return 0;
    size_t ls = strlen(s), lx = strlen(suffix);
    if (lx > ls) return 0;
    return strcmp(s + ls - lx, suffix) == 0;
}

/* ---------------- 可靠 IO ---------------- */

int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

int read_exact(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = read(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1; /* 对端关闭 */
        done += (size_t)n;
    }
    return 0;
}

ssize_t read_full(int fd, void *buf, size_t cap) {
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < cap) {
        ssize_t n = read(fd, p + done, cap - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) break;
        done += (size_t)n;
    }
    return (ssize_t)done;
}

long find_double_nl(const char *data, size_t len) {
    for (size_t i = 0; i + 1 < len; i++)
        if (data[i] == '\n' && data[i + 1] == '\n') return (long)i;
    return -1;
}
