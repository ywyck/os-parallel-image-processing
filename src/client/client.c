/* client.c —— 命令行客户端（同学 D）
 *
 * 用法：
 *   client [-H host] [-P port] [-u user] [-w pass] <命令> [参数...]
 *
 * 命令：
 *   login                              登录并打印令牌
 *   submit <图像> <op> [high|normal]   提交作业（op: gray/invert/blur/sobel）
 *   status                             终端友好的全局状态报告
 *   state                              全局状态 JSON
 *   list [owner]                       作业列表 JSON
 *   job <id>                           作业详情 JSON
 *   watch <id> [间隔ms]                轮询直到作业结束
 *   history <id> <图块号>              单个图块的执行历史
 *   events [since]                     事件流 JSON
 *   download <id> <input|result> <输出.bmp>
 *   admin <cmd> [k=v ...]              管理操作（需管理员）
 *   ping                               连通性测试
 *   shell                              交互模式
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "proto.h"

#include "common.h"
#include "image.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    int  fd;
    char host[128];
    int  port;
    char user[64];
    char pass[64];
    char token[80];
    int  role;
} cli_t;

static void sleep_ms(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

/* =====================================================================
 *                          连接与收发
 * ===================================================================== */

static int cli_connect(cli_t *c) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)c->port);
    if (inet_pton(AF_INET, c->host, &addr.sin_addr) != 1) {
        fprintf(stderr, "无效的主机地址: %s\n", c->host);
        close(fd);
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        fprintf(stderr, "连接 %s:%d 失败: %s\n", c->host, c->port, strerror(errno));
        close(fd);
        return -1;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    c->fd = fd;
    return 0;
}

/** 发送一帧并接收一帧；成功返回 0，负载由调用方 free。 */
static int cli_roundtrip(cli_t *c, uint16_t type, const void *payload, uint32_t len,
                         pframe_t *hdr, uint8_t **out) {
    if (pframe_send(c->fd, type, payload, len) != 0) {
        fprintf(stderr, "发送失败\n");
        return -1;
    }
    if (pframe_recv(c->fd, hdr, out) != 0) {
        fprintf(stderr, "接收失败（服务端可能已关闭连接）\n");
        return -1;
    }
    return 0;
}

/** 把错误帧打印出来；返回 1 表示这是错误响应。 */
static int cli_check_error(cli_t *c, const pframe_t *hdr, const uint8_t *payload) {
    if (hdr->type != P_RSP_ERROR) return 0;
    kv_t kv[KV_MAX];
    int n = kv_parse((const char *)payload, hdr->len, kv, KV_MAX);
    fprintf(stderr, "错误 %ld: %s\n", kv_get_int(kv, n, "code", 0),
            kv_get(kv, n, "msg") ? kv_get(kv, n, "msg") : "未知错误");
    (void)c;
    return 1;
}

static int cli_login(cli_t *c) {
    if (c->token[0]) return 0; /* 已带令牌 */
    if (!c->user[0]) {
        fprintf(stderr, "需要用户名：用 -u 指定，或设置环境变量 OSLAB_USER\n");
        return -1;
    }
    buf_t b;
    buf_init(&b);
    kv_set(&b, "user", c->user);
    kv_set(&b, "pass", c->pass);
    kv_end(&b);

    pframe_t hdr;
    uint8_t *payload = NULL;
    int rc = cli_roundtrip(c, P_REQ_LOGIN, b.data, (uint32_t)b.len, &hdr, &payload);
    buf_free(&b);
    if (rc != 0) return -1;
    if (cli_check_error(c, &hdr, payload)) {
        free(payload);
        return -1;
    }
    kv_t kv[KV_MAX];
    int n = kv_parse((const char *)payload, hdr.len, kv, KV_MAX);
    const char *tk = kv_get(kv, n, "token");
    const char *role = kv_get(kv, n, "role");
    if (tk) str_copy(c->token, sizeof c->token, tk);
    c->role = (role && str_eq(role, "admin")) ? 1 : 0;
    free(payload);
    return 0;
}

/* =====================================================================
 *                          各命令
 * ===================================================================== */

static int cmd_ping(cli_t *c) {
    buf_t b;
    buf_init(&b);
    kv_set_u64(&b, "ts", now_ms());
    kv_end(&b);
    pframe_t hdr;
    uint8_t *pl = NULL;
    int rc = cli_roundtrip(c, P_REQ_PING, b.data, (uint32_t)b.len, &hdr, &pl);
    buf_free(&b);
    if (rc != 0) return 1;
    if (cli_check_error(c, &hdr, pl)) {
        free(pl);
        return 1;
    }
    kv_t kv[KV_MAX];
    int n = kv_parse((const char *)pl, hdr.len, kv, KV_MAX);
    printf("pong: 服务端时间戳 %s\n", kv_get(kv, n, "ts") ? kv_get(kv, n, "ts") : "?");
    free(pl);
    return 0;
}

static int cmd_simple(cli_t *c, uint16_t type, const char *kvtext, int print_raw) {
    pframe_t hdr;
    uint8_t *pl = NULL;
    int rc = cli_roundtrip(c, type, kvtext, kvtext ? (uint32_t)strlen(kvtext) : 0, &hdr, &pl);
    if (rc != 0) return 1;
    if (cli_check_error(c, &hdr, pl)) {
        free(pl);
        return 1;
    }
    if (pl) {
        fwrite(pl, 1, hdr.len, stdout);
        if (hdr.len && pl[hdr.len - 1] != '\n') fputc('\n', stdout);
    }
    free(pl);
    (void)print_raw;
    return 0;
}

static int cmd_submit(cli_t *c, const char *imgpath, const char *opname, const char *prio) {
    FILE *f = fopen(imgpath, "rb");
    if (!f) {
        fprintf(stderr, "无法打开图像 %s: %s\n", imgpath, strerror(errno));
        return 1;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 64L * 1024 * 1024) {
        fprintf(stderr, "图像大小非法: %ld\n", sz);
        fclose(f);
        return 1;
    }
    uint8_t *data = (uint8_t *)malloc((size_t)sz);
    if (!data) {
        fclose(f);
        return 1;
    }
    size_t got = fread(data, 1, (size_t)sz, f);
    fclose(f);

    img_t probe;
    int decode_rc = img_from_mem(data, got, &probe, NULL);
    if (decode_rc != 0) {
        const char *message = decode_rc == -E2BIG ? "PNG/JPEG 解码后超过 16 Mi 像素"
            : "无法解析图像（支持 PNG/JPEG/PPM/PGM/24 位 BMP）";
        fprintf(stderr, "%s: %s\n", imgpath, message);
        free(data);
        return 1;
    }
    printf("图像: %s  %dx%d  %d 通道  %zu 字节\n", imgpath, probe.w, probe.h, probe.channels, got);
    img_free(&probe);

    buf_t b;
    buf_init(&b);
    kv_set(&b, "op", opname);
    kv_set_int(&b, "priority", (prio && (str_eq(prio, "high") || str_eq(prio, "1"))) ? 1 : 0);
    kv_end(&b);
    buf_append(&b, data, got);
    free(data);

    pframe_t hdr;
    uint8_t *pl = NULL;
    int rc = cli_roundtrip(c, P_REQ_SUBMIT, b.data, (uint32_t)b.len, &hdr, &pl);
    buf_free(&b);
    if (rc != 0) return 1;
    if (cli_check_error(c, &hdr, pl)) {
        free(pl);
        return 1;
    }
    kv_t kv[KV_MAX];
    int n = kv_parse((const char *)pl, hdr.len, kv, KV_MAX);
    printf("提交成功: 作业号 %s  操作 %s  优先级 %s\n", kv_get(kv, n, "job_id") ? kv_get(kv, n, "job_id") : "?",
           opname, (prio && str_eq(prio, "high")) ? "高" : "普通");
    printf("提示: client watch %s 观察进度\n", kv_get(kv, n, "job_id") ? kv_get(kv, n, "job_id") : "1");
    free(pl);
    return 0;
}

static int cmd_download(cli_t *c, const char *job, const char *which, const char *outpath) {
    buf_t b;
    buf_init(&b);
    kv_set_int(&b, "job_id", atol(job));
    kv_set_int(&b, "which", str_eq(which, "input") ? 0 : 1);
    kv_end(&b);

    pframe_t hdr;
    uint8_t *pl = NULL;
    int rc = cli_roundtrip(c, P_REQ_DOWNLOAD, b.data, (uint32_t)b.len, &hdr, &pl);
    buf_free(&b);
    if (rc != 0) return 1;
    if (cli_check_error(c, &hdr, pl)) {
        free(pl);
        return 1;
    }
    kv_t kv[KV_MAX];
    const uint8_t *bin = NULL;
    size_t bin_len = 0;
    kv_parse_with_binary(pl, hdr.len, kv, KV_MAX, &bin, &bin_len);
    if (!bin || !bin_len) {
        fprintf(stderr, "响应中没有图像数据\n");
        free(pl);
        return 1;
    }
    FILE *f = fopen(outpath, "wb");
    if (!f) {
        fprintf(stderr, "无法写入 %s: %s\n", outpath, strerror(errno));
        free(pl);
        return 1;
    }
    fwrite(bin, 1, bin_len, f);
    fclose(f);
    printf("已保存 %zu 字节到 %s\n", bin_len, outpath);
    free(pl);
    return 0;
}

static int cmd_admin(cli_t *c, int argc, char **argv) {
    if (argc < 1) {
        fprintf(stderr, "用法: admin <cmd> [k=v ...]\n");
        return 1;
    }
    buf_t b;
    buf_init(&b);
    kv_set(&b, "cmd", argv[0]);
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (!eq) {
            fprintf(stderr, "参数必须形如 k=v: %s\n", argv[i]);
            buf_free(&b);
            return 1;
        }
        *eq = 0;
        kv_set(&b, argv[i], eq + 1);
        *eq = '=';
    }
    kv_end(&b);

    pframe_t hdr;
    uint8_t *pl = NULL;
    int rc = cli_roundtrip(c, P_REQ_ADMIN, b.data, (uint32_t)b.len, &hdr, &pl);
    buf_free(&b);
    if (rc != 0) return 1;
    if (cli_check_error(c, &hdr, pl)) {
        free(pl);
        return 1;
    }
    kv_t kv[KV_MAX];
    int n = kv_parse((const char *)pl, hdr.len, kv, KV_MAX);
    printf("ok: %s\n", kv_get(kv, n, "msg") ? kv_get(kv, n, "msg") : "操作完成");
    free(pl);
    return 0;
}

/** 从作业详情 JSON 里粗略提取状态字段（避免引入完整 JSON 解析器）。 */
static int extract_job_state(const char *json, char *out, size_t n) {
    const char *p = strstr(json, "\"state\": \"");
    if (!p) return -1;
    p += 10;
    const char *e = strchr(p, '"');
    if (!e) return -1;
    size_t len = (size_t)(e - p);
    if (len >= n) len = n - 1;
    memcpy(out, p, len);
    out[len] = 0;
    return 0;
}

static int extract_int(const char *json, const char *key, long def) {
    const char *p = strstr(json, key);
    if (!p) return (int)def;
    p += strlen(key);
    while (*p == ' ' || *p == ':') p++;
    return (int)strtol(p, NULL, 10);
}

static int cmd_watch(cli_t *c, const char *job, int interval_ms) {
    char req[64];
    snprintf(req, sizeof req, "job_id=%s\n\n", job);
    for (;;) {
        pframe_t hdr;
        uint8_t *pl = NULL;
        if (cli_roundtrip(c, P_REQ_JOB, req, (uint32_t)strlen(req), &hdr, &pl) != 0) return 1;
        if (cli_check_error(c, &hdr, pl)) {
            free(pl);
            return 1;
        }
        char *json = (char *)malloc(hdr.len + 1);
        if (!json) {
            free(pl);
            return 1;
        }
        memcpy(json, pl, hdr.len);
        json[hdr.len] = 0;
        free(pl);

        char st[32] = "?";
        extract_job_state(json, st, sizeof st);
        int total = extract_int(json, "\"total\"", 0);
        int committed = extract_int(json, "\"committed\"", 0);
        printf("[%s] 作业 %s 状态=%-10s 进度 %d/%d\n", "", job, st, committed, total);
        fflush(stdout);
        free(json);

        if (str_eq(st, "completed") || str_eq(st, "failed")) {
            printf("作业已结束: %s\n", st);
            return str_eq(st, "completed") ? 0 : 2;
        }
        sleep_ms(interval_ms > 0 ? interval_ms : 300);
    }
}

static int cmd_shell(cli_t *c) {
    char line[1024];
    printf("输入命令（help 查看帮助，quit 退出）:\n");
    for (;;) {
        printf("oslab> ");
        fflush(stdout);
        if (!fgets(line, sizeof line, stdin)) break;
        char *p = str_trim(line);
        if (!*p) continue;
        if (str_eq(p, "quit") || str_eq(p, "exit")) break;
        if (str_eq(p, "help")) {
            printf("status | state | list | job <id> | history <id> <tile> | events [since]\n"
                   "submit <img> <op> [high] | download <id> <input|result> <out>\n"
                   "admin <cmd> [k=v] | watch <id> [ms] | ping | quit\n");
            continue;
        }
        char *argv[16];
        int argc = 0;
        char *save = NULL;
        for (char *t = strtok_r(p, " \t", &save); t && argc < 16; t = strtok_r(NULL, " \t", &save))
            argv[argc++] = t;
        if (!argc) continue;

        if (str_eq(argv[0], "status")) cmd_simple(c, P_REQ_SUMMARY, NULL, 0);
        else if (str_eq(argv[0], "state")) cmd_simple(c, P_REQ_STATE, NULL, 0);
        else if (str_eq(argv[0], "list")) {
            char req[128] = "";
            if (argc > 1) snprintf(req, sizeof req, "owner=%s\n\n", argv[1]);
            cmd_simple(c, P_REQ_LIST_JOBS, req[0] ? req : NULL, 0);
        } else if (str_eq(argv[0], "job") && argc > 1) {
            char req[64];
            snprintf(req, sizeof req, "job_id=%s\n\n", argv[1]);
            cmd_simple(c, P_REQ_JOB, req, 0);
        } else if (str_eq(argv[0], "history") && argc > 2) {
            char req[96];
            snprintf(req, sizeof req, "job_id=%s\ntile_idx=%s\n\n", argv[1], argv[2]);
            cmd_simple(c, P_REQ_TILE_HISTORY, req, 0);
        } else if (str_eq(argv[0], "events")) {
            char req[64];
            snprintf(req, sizeof req, "since=%s\n\n", argc > 1 ? argv[1] : "0");
            cmd_simple(c, P_REQ_EVENTS, req, 0);
        } else if (str_eq(argv[0], "submit") && argc > 2) {
            cmd_submit(c, argv[1], argv[2], argc > 3 ? argv[3] : "normal");
        } else if (str_eq(argv[0], "download") && argc > 3) {
            cmd_download(c, argv[1], argv[2], argv[3]);
        } else if (str_eq(argv[0], "admin") && argc > 1) {
            cmd_admin(c, argc - 1, argv + 1);
        } else if (str_eq(argv[0], "watch") && argc > 1) {
            cmd_watch(c, argv[1], argc > 2 ? atoi(argv[2]) : 300);
        } else if (str_eq(argv[0], "ping")) {
            cmd_ping(c);
        } else {
            printf("未知命令或参数不足: %s（help 查看帮助）\n", argv[0]);
        }
    }
    return 0;
}

/* =====================================================================
 *                          入口
 * ===================================================================== */

static void usage(const char *prog) {
    printf(
        "并行图像处理系统 —— 客户端\n"
        "\n"
        "用法: %s [-H host] [-P port] [-u user] [-w pass] <命令> [参数...]\n"
        "\n"
        "选项:\n"
        "  -H host   服务端地址（默认 127.0.0.1，或环境变量 OSLAB_HOST）\n"
        "  -P port   服务端端口（默认 9000，或环境变量 OSLAB_PORT）\n"
        "  -u user   用户名（默认取环境变量 OSLAB_USER）\n"
        "  -w pass   密码（默认取环境变量 OSLAB_PASS）\n"
        "\n"
        "命令:\n"
        "  login                              登录并打印令牌\n"
        "  submit <图像> <op> [high|normal]   提交作业（op: gray/invert/blur/sobel）\n"
        "  status                             终端友好的全局状态报告\n"
        "  state                              全局状态 JSON\n"
        "  list [owner]                       作业列表 JSON\n"
        "  job <id>                           作业详情 JSON\n"
        "  watch <id> [间隔ms]                轮询直到作业结束\n"
        "  history <id> <图块号>              单个图块的执行历史\n"
        "  events [since]                     事件流 JSON\n"
        "  download <id> <input|result> <输出.bmp>\n"
        "  admin <cmd> [k=v ...]              管理操作（需管理员）\n"
        "  ping                               连通性测试\n"
        "  shell                              交互模式\n",
        prog);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);

    cli_t c;
    memset(&c, 0, sizeof c);
    c.fd = -1;
    str_copy(c.host, sizeof c.host, getenv("OSLAB_HOST") ? getenv("OSLAB_HOST") : "127.0.0.1");
    c.port = getenv("OSLAB_PORT") ? atoi(getenv("OSLAB_PORT")) : 9000;
    str_copy(c.user, sizeof c.user, getenv("OSLAB_USER") ? getenv("OSLAB_USER") : "");
    str_copy(c.pass, sizeof c.pass, getenv("OSLAB_PASS") ? getenv("OSLAB_PASS") : "");

    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-') break;
        if (str_eq(argv[i], "-h") || str_eq(argv[i], "--help")) {
            usage(argv[0]);
            return 0;
        } else if (str_eq(argv[i], "-H") && i + 1 < argc) {
            str_copy(c.host, sizeof c.host, argv[++i]);
        } else if (str_eq(argv[i], "-P") && i + 1 < argc) {
            c.port = atoi(argv[++i]);
        } else if (str_eq(argv[i], "-u") && i + 1 < argc) {
            str_copy(c.user, sizeof c.user, argv[++i]);
        } else if (str_eq(argv[i], "-w") && i + 1 < argc) {
            str_copy(c.pass, sizeof c.pass, argv[++i]);
        } else {
            fprintf(stderr, "未知选项: %s\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }
    if (i >= argc) {
        usage(argv[0]);
        return 2;
    }

    const char *cmd = argv[i];
    int rest_argc = argc - i - 1;
    char **rest = argv + i + 1;

    if (cli_connect(&c) != 0) return 1;
    if (cli_login(&c) != 0) {
        close(c.fd);
        return 1;
    }

    int rc = 0;
    if (str_eq(cmd, "login")) {
        printf("登录成功: user=%s role=%s\n", c.user, c.role ? "admin" : "user");
        printf("token=%s\n", c.token);
    } else if (str_eq(cmd, "ping")) {
        rc = cmd_ping(&c);
    } else if (str_eq(cmd, "submit")) {
        if (rest_argc < 2) {
            fprintf(stderr, "用法: submit <图像> <op> [high|normal]\n");
            rc = 2;
        } else {
            rc = cmd_submit(&c, rest[0], rest[1], rest_argc > 2 ? rest[2] : "normal");
        }
    } else if (str_eq(cmd, "status")) {
        rc = cmd_simple(&c, P_REQ_SUMMARY, NULL, 0);
    } else if (str_eq(cmd, "state")) {
        rc = cmd_simple(&c, P_REQ_STATE, NULL, 0);
    } else if (str_eq(cmd, "list")) {
        char req[128] = "";
        if (rest_argc > 0) snprintf(req, sizeof req, "owner=%s\n\n", rest[0]);
        rc = cmd_simple(&c, P_REQ_LIST_JOBS, req[0] ? req : NULL, 0);
    } else if (str_eq(cmd, "job")) {
        if (rest_argc < 1) {
            fprintf(stderr, "用法: job <id>\n");
            rc = 2;
        } else {
            char req[64];
            snprintf(req, sizeof req, "job_id=%s\n\n", rest[0]);
            rc = cmd_simple(&c, P_REQ_JOB, req, 0);
        }
    } else if (str_eq(cmd, "history")) {
        if (rest_argc < 2) {
            fprintf(stderr, "用法: history <id> <图块号>\n");
            rc = 2;
        } else {
            char req[96];
            snprintf(req, sizeof req, "job_id=%s\ntile_idx=%s\n\n", rest[0], rest[1]);
            rc = cmd_simple(&c, P_REQ_TILE_HISTORY, req, 0);
        }
    } else if (str_eq(cmd, "events")) {
        char req[64];
        snprintf(req, sizeof req, "since=%s\n\n", rest_argc > 0 ? rest[0] : "0");
        rc = cmd_simple(&c, P_REQ_EVENTS, req, 0);
    } else if (str_eq(cmd, "download")) {
        if (rest_argc < 3) {
            fprintf(stderr, "用法: download <id> <input|result> <输出.bmp>\n");
            rc = 2;
        } else {
            rc = cmd_download(&c, rest[0], rest[1], rest[2]);
        }
    } else if (str_eq(cmd, "admin")) {
        rc = cmd_admin(&c, rest_argc, rest);
    } else if (str_eq(cmd, "watch")) {
        if (rest_argc < 1) {
            fprintf(stderr, "用法: watch <id> [间隔ms]\n");
            rc = 2;
        } else {
            rc = cmd_watch(&c, rest[0], rest_argc > 1 ? atoi(rest[1]) : 300);
        }
    } else if (str_eq(cmd, "shell")) {
        rc = cmd_shell(&c);
    } else {
        fprintf(stderr, "未知命令: %s\n", cmd);
        usage(argv[0]);
        rc = 2;
    }

    close(c.fd);
    return rc;
}
