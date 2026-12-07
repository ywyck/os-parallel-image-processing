/* main.c —— 服务端入口（同学 A）
 *
 * 用法示例：
 *   ./build/bin/server --image oslab.img --workers 4 --tile 64 \
 *                      --tcp 9000 --http 8080 --web web
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "server.h"

#include "fs.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_quit = 0;

static void on_signal(int sig) {
    (void)sig;
    g_quit = 1;
}

static void usage(const char *prog) {
    printf(
        "并行图像处理系统 —— 服务端\n"
        "\n"
        "用法: %s [选项]\n"
        "\n"
        "  --image PATH        文件系统镜像路径（默认 oslab.img）\n"
        "  --web DIR           静态页面目录（默认 web）\n"
        "  --bind ADDR         监听地址（默认 0.0.0.0）\n"
        "  --tcp PORT          客户端协议端口（默认 9000，0 表示关闭）\n"
        "  --http PORT         可视化 Web 端口（默认 8080，0 表示关闭）\n"
        "  --workers N         工作进程数（默认 4，上限 %d）\n"
        "  --tile N            图块边长（默认 64）\n"
        "  --delay MS          每个图块的演示延时（默认 0）\n"
        "  --policy P          priority | fifo | preempt（默认 priority）\n"
        "  --retries N         单个图块最大重试次数（默认 %d）\n"
        "  --task-timeout MS   单个图块任务超时（默认 60000）\n"
        "  --hb-timeout MS     worker 心跳超时（默认 2000）\n"
        "  --cache BLOCKS      LRU 块缓存容量，0 关闭（默认 256）\n"
        "  --size MB           自动格式化时的镜像大小（默认 64）\n"
        "  --inodes N          自动格式化时的 inode 数（默认 1024）\n"
        "  --no-auto-init      镜像不存在时不自动格式化\n"
        "  --log FILE          日志文件\n"
        "  --verbose           输出调试日志\n"
        "  -h, --help          显示本帮助\n",
        prog, WORKER_MAX, SRV_MAX_RETRIES);
}

static int need_arg(int i, int argc, const char *name) {
    if (i + 1 >= argc) {
        fprintf(stderr, "选项 %s 缺少参数\n", name);
        return 0;
    }
    return 1;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);

    server_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    str_copy(cfg.image_path, sizeof cfg.image_path, "oslab.img");
    str_copy(cfg.web_root, sizeof cfg.web_root, "web");
    str_copy(cfg.bind_addr, sizeof cfg.bind_addr, "0.0.0.0");
    cfg.tcp_port = 9000;
    cfg.http_port = 8080;
    cfg.workers = 4;
    cfg.tile_size = 64;
    cfg.demo_delay_ms = 0;
    cfg.policy = POLICY_PRIORITY;
    cfg.task_timeout_ms = 60000;
    cfg.heartbeat_timeout_ms = 2000;
    cfg.max_retries = SRV_MAX_RETRIES;
    cfg.cache_blocks = 256;
    cfg.auto_init = 1;
    cfg.image_mb = 64;
    cfg.image_inodes = 1024;

    const char *logfile = NULL;
    int verbose = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (str_eq(a, "-h") || str_eq(a, "--help")) {
            usage(argv[0]);
            return 0;
        } else if (str_eq(a, "--image")) {
            if (!need_arg(i, argc, a)) return 2;
            str_copy(cfg.image_path, sizeof cfg.image_path, argv[++i]);
        } else if (str_eq(a, "--web")) {
            if (!need_arg(i, argc, a)) return 2;
            str_copy(cfg.web_root, sizeof cfg.web_root, argv[++i]);
        } else if (str_eq(a, "--bind")) {
            if (!need_arg(i, argc, a)) return 2;
            str_copy(cfg.bind_addr, sizeof cfg.bind_addr, argv[++i]);
        } else if (str_eq(a, "--tcp")) {
            if (!need_arg(i, argc, a)) return 2;
            cfg.tcp_port = atoi(argv[++i]);
        } else if (str_eq(a, "--http")) {
            if (!need_arg(i, argc, a)) return 2;
            cfg.http_port = atoi(argv[++i]);
        } else if (str_eq(a, "--workers")) {
            if (!need_arg(i, argc, a)) return 2;
            cfg.workers = atoi(argv[++i]);
        } else if (str_eq(a, "--tile")) {
            if (!need_arg(i, argc, a)) return 2;
            cfg.tile_size = atoi(argv[++i]);
        } else if (str_eq(a, "--delay")) {
            if (!need_arg(i, argc, a)) return 2;
            cfg.demo_delay_ms = atoi(argv[++i]);
        } else if (str_eq(a, "--policy")) {
            if (!need_arg(i, argc, a)) return 2;
            const char *p = argv[++i];
            if (str_eq(p, "priority")) cfg.policy = POLICY_PRIORITY;
            else if (str_eq(p, "fifo")) cfg.policy = POLICY_FIFO;
            else if (str_eq(p, "preempt")) cfg.policy = POLICY_PREEMPT;
            else {
                fprintf(stderr, "未知策略: %s\n", p);
                return 2;
            }
        } else if (str_eq(a, "--retries")) {
            if (!need_arg(i, argc, a)) return 2;
            cfg.max_retries = atoi(argv[++i]);
        } else if (str_eq(a, "--task-timeout")) {
            if (!need_arg(i, argc, a)) return 2;
            cfg.task_timeout_ms = atoi(argv[++i]);
        } else if (str_eq(a, "--hb-timeout")) {
            if (!need_arg(i, argc, a)) return 2;
            cfg.heartbeat_timeout_ms = atoi(argv[++i]);
        } else if (str_eq(a, "--cache")) {
            if (!need_arg(i, argc, a)) return 2;
            cfg.cache_blocks = atoi(argv[++i]);
        } else if (str_eq(a, "--size")) {
            if (!need_arg(i, argc, a)) return 2;
            cfg.image_mb = (uint32_t)atoi(argv[++i]);
        } else if (str_eq(a, "--inodes")) {
            if (!need_arg(i, argc, a)) return 2;
            cfg.image_inodes = (uint32_t)atoi(argv[++i]);
        } else if (str_eq(a, "--no-auto-init")) {
            cfg.auto_init = 0;
        } else if (str_eq(a, "--log")) {
            if (!need_arg(i, argc, a)) return 2;
            logfile = argv[++i];
        } else if (str_eq(a, "--verbose")) {
            verbose = 1;
        } else {
            fprintf(stderr, "未知选项: %s\n", a);
            usage(argv[0]);
            return 2;
        }
    }

    log_set_level(verbose ? LOG_DEBUG : LOG_INFO);
    if (logfile) log_set_file(logfile);

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    int rc = srv_init(&cfg);
    if (rc != 0) {
        fprintf(stderr, "服务端初始化失败: %s\n", strerror(-rc));
        return 1;
    }
    rc = srv_start();
    if (rc != 0) {
        fprintf(stderr, "服务端启动失败\n");
        srv_shutdown();
        return 1;
    }

    printf("=====================================================\n");
    printf(" 并行图像处理系统 · 服务端已启动\n");
    printf("-----------------------------------------------------\n");
    printf(" 镜像      : %s\n", cfg.image_path);
    printf(" worker    : %d 个进程\n", cfg.workers);
    printf(" 图块边长  : %d 像素\n", cfg.tile_size);
    printf(" 调度策略  : %s\n", srv_policy_name(cfg.policy));
    printf(" 演示延时  : %d ms/图块\n", cfg.demo_delay_ms);
    printf(" TCP 协议  : %s:%d\n", cfg.bind_addr, cfg.tcp_port);
    printf(" Web 界面  : http://%s:%d/\n", str_eq(cfg.bind_addr, "0.0.0.0") ? "127.0.0.1" : cfg.bind_addr,
           cfg.http_port);
    printf(" 默认账号  : admin/admin123（管理员） user/user123（普通用户）\n");
    printf("-----------------------------------------------------\n");
    printf(" 按 Ctrl+C 优雅关闭（未完成图块会在下次启动时续跑）\n");
    printf("=====================================================\n");

    while (!g_quit) {
        struct timespec ts = {0, 200 * 1000 * 1000L};
        nanosleep(&ts, NULL);
    }

    printf("\n正在关闭服务端...\n");
    srv_shutdown();
    printf("已安全退出。\n");
    return 0;
}
