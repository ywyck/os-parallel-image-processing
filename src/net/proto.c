/* proto.c —— TCP 帧收发与 key=value 文本负载工具 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "proto.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int pframe_send(int fd, uint16_t type, const void *payload, uint32_t len) {
    pframe_t h;
    h.magic = PFRAME_MAGIC;
    h.type = type;
    h.flags = 0;
    h.len = len;
    if (write_all(fd, &h, sizeof h) != 0) return -1;
    if (len && payload) {
        if (write_all(fd, payload, len) != 0) return -1;
    }
    return 0;
}

int pframe_recv(int fd, pframe_t *hdr, uint8_t **payload) {
    if (read_exact(fd, hdr, sizeof *hdr) != 0) return -1;
    if (hdr->magic != PFRAME_MAGIC) return -1;
    if (hdr->len > PFRAME_MAX_PAYLOAD) return -1;
    uint8_t *buf = NULL;
    if (hdr->len) {
        buf = (uint8_t *)malloc(hdr->len);
        if (!buf) return -1;
        if (read_exact(fd, buf, hdr->len) != 0) {
            free(buf);
            return -1;
        }
    }
    *payload = buf;
    return 0;
}

int kv_parse(const char *text, size_t len, kv_t *out, int max) {
    int n = 0;
    size_t i = 0;
    while (i < len && n < max) {
        size_t line_end = i;
        while (line_end < len && text[line_end] != '\n') line_end++;
        if (line_end == i) { /* 空行：文本部分结束 */
            break;
        }
        size_t line_len = line_end - i;
        char line[320];
        if (line_len >= sizeof line) line_len = sizeof line - 1;
        memcpy(line, text + i, line_len);
        line[line_len] = '\0';

        char *eq = strchr(line, '=');
        if (eq) {
            *eq = '\0';
            str_copy(out[n].key, sizeof out[n].key, line);
            str_copy(out[n].val, sizeof out[n].val, eq + 1);
            n++;
        }
        i = line_end + 1;
    }
    return n;
}

const char *kv_get(const kv_t *kv, int n, const char *key) {
    for (int i = 0; i < n; i++)
        if (str_eq(kv[i].key, key)) return kv[i].val;
    return NULL;
}

long kv_get_int(const kv_t *kv, int n, const char *key, long def) {
    const char *v = kv_get(kv, n, key);
    if (!v || !*v) return def;
    return strtol(v, NULL, 10);
}

long kv_parse_with_binary(const uint8_t *payload, size_t len, kv_t *out, int max,
                          const uint8_t **bin, size_t *bin_len) {
    long sep = find_double_nl((const char *)payload, len);
    size_t text_len = (sep >= 0) ? (size_t)sep : len;
    int n = kv_parse((const char *)payload, text_len, out, max);
    if (bin && bin_len) {
        if (sep >= 0) {
            *bin = payload + sep + 2;
            *bin_len = len - (size_t)sep - 2;
        } else {
            *bin = NULL;
            *bin_len = 0;
        }
    }
    return n;
}

void kv_set(buf_t *b, const char *key, const char *val) {
    buf_printf(b, "%s=%s\n", key, val ? val : "");
}

void kv_set_int(buf_t *b, const char *key, long val) { buf_printf(b, "%s=%ld\n", key, val); }

void kv_set_u64(buf_t *b, const char *key, uint64_t val) {
    buf_printf(b, "%s=%llu\n", key, (unsigned long long)val);
}

void kv_end(buf_t *b) { buf_append(b, "\n", 1); }

void kv_error(buf_t *b, int code, const char *msg) {
    buf_reset(b);
    kv_set_int(b, "code", code);
    kv_set(b, "msg", msg ? msg : "error");
    kv_end(b);
}
