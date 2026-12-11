/* test_ipc.c —— 工作进程与 IPC 单元测试（同学 C）
 * 覆盖：进程启动与 READY、任务派发与结果回收、心跳、被 kill 后的死亡事件、
 *       故障注入崩溃、回收后重新补充进程、多进程并行、进程池关闭。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "common.h"
#include "image.h"
#include "wproto.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, ...)                                        \
    do {                                                        \
        if (cond) {                                             \
            g_pass++;                                           \
        } else {                                                \
            g_fail++;                                           \
            printf("  [FAIL] ");                                \
            printf(__VA_ARGS__);                                \
            printf("\n");                                       \
        }                                                       \
    } while (0)

static void section(const char *name) { printf("\n=== %s ===\n", name); }

static void nap(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

/* 等待指定类型的事件；返回 1 命中，0 超时 */
static int wait_event(int want_kind, int slot, worker_event_t *out, int timeout_ms) {
    uint64_t deadline = mono_ms() + (uint64_t)timeout_ms;
    for (;;) {
        if (mono_ms() >= deadline) return 0;
        worker_event_t ev;
        int rc = worker_pool_pop_event(&ev, 50);
        if (rc <= 0) continue;
        if (ev.kind == want_kind && ev.slot == slot) {
            if (out) *out = ev;
            else worker_event_free(&ev);
            return 1;
        }
        worker_event_free(&ev);
    }
}

/* 构造一个任务并发送；可选返回本地计算的期望结果 */
static int send_tile_task(int slot, const img_t *img, op_t op, int x, int y, int w, int h,
                          uint32_t attempt, uint32_t delay_ms, uint32_t fault, uint8_t **expect_out,
                          size_t *expect_len) {
    int halo = op_radius(op);
    int oc = op_out_channels(op, img->channels);
    int pw = w + 2 * halo, ph = h + 2 * halo;
    size_t in_len = (size_t)pw * ph * img->channels;

    uint8_t *pad = (uint8_t *)malloc(in_len);
    if (!pad) return -ENOMEM;
    int rc = img_extract_padded(img, x, y, w, h, halo, pad);
    if (rc) { free(pad); return rc; }

    wmsg_hdr_t hdr;
    memset(&hdr, 0, sizeof hdr);
    hdr.magic = WMSG_MAGIC;
    hdr.type = WMSG_TASK;
    hdr.job_id = 1;
    hdr.tile_idx = 0;
    hdr.attempt = attempt;
    hdr.op = (uint32_t)op;
    hdr.x = (uint32_t)x;
    hdr.y = (uint32_t)y;
    hdr.w = (uint32_t)w;
    hdr.h = (uint32_t)h;
    hdr.halo = (uint32_t)halo;
    hdr.channels = (uint32_t)img->channels;
    hdr.out_channels = (uint32_t)oc;
    hdr.pad_w = (uint32_t)pw;
    hdr.pad_h = (uint32_t)ph;
    hdr.payload_len = (uint32_t)in_len;
    hdr.payload_crc = crc32_calc(pad, in_len);
    hdr.delay_ms = delay_ms;
    hdr.fault = fault;

    rc = worker_pool_send_task(slot, &hdr, pad);
    if (!rc && expect_out && expect_len) {
        size_t out_len = (size_t)w * h * oc;
        uint8_t *out = (uint8_t *)malloc(out_len ? out_len : 1);
        if (!out) {
            free(pad);
            return -ENOMEM;
        }
        op_apply(op, pad, pw, ph, img->channels, halo, w, h, out);
        *expect_out = out;
        *expect_len = out_len;
    }
    free(pad);
    return rc;
}

static int make_image(int w, int h, int channels, img_t *out) {
    int rc = img_alloc(w, h, channels, out);
    if (rc) return rc;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t *p = out->px + ((size_t)y * w + x) * channels;
            for (int c = 0; c < channels; c++) p[c] = (uint8_t)((x * 3 + y * 5 + c * 11) & 0xFF);
        }
    return 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("工作进程与 IPC 单元测试\n");

    img_t img;
    if (make_image(64, 48, 3, &img) != 0) {
        printf("生成测试图失败\n");
        return 1;
    }

    worker_pool_init();

    /* ---------------- 1. 启动与 READY ---------------- */
    section("进程启动与 READY 握手");
    int rc = worker_pool_spawn(0);
    CHECK(rc == 0, "spawn 失败: %d", rc);
    CHECK(worker_pool_alive() == 1, "存活进程数应为 1");
    CHECK(worker_pool_pid(0) > 0, "应能取得 PID");
    CHECK(wait_event(WE_READY, 0, NULL, 3000), "未收到 READY 事件");
    CHECK(worker_pool_spawn(0) == -EBUSY, "重复 spawn 应返回 EBUSY");

    /* ---------------- 2. 任务派发与结果回收 ---------------- */
    section("任务派发与结果回收");
    uint8_t *expect = NULL;
    size_t expect_len = 0;
    rc = send_tile_task(0, &img, OP_BLUR, 0, 0, 32, 24, 1, 0, WFAULT_NONE, &expect, &expect_len);
    CHECK(rc == 0, "发送任务失败: %d", rc);

    worker_event_t ev;
    memset(&ev, 0, sizeof ev);
    CHECK(wait_event(WE_RESULT, 0, &ev, 5000), "未收到结果");
    if (ev.kind == WE_RESULT) {
        CHECK(ev.hdr.status == WSTATUS_OK, "结果状态异常: %u", ev.hdr.status);
        CHECK(ev.hdr.attempt == 1, "尝试号应回传");
        CHECK(ev.hdr.job_id == 1 && ev.hdr.tile_idx == 0, "作业/图块号应回传");
        CHECK(ev.hdr.payload_len == expect_len, "负载长度不符: %u vs %zu", ev.hdr.payload_len,
              expect_len);
        CHECK(ev.hdr.payload_crc == crc32_calc(ev.payload, ev.hdr.payload_len), "负载校验和不符");
        CHECK(expect && memcmp(ev.payload, expect, expect_len) == 0, "处理结果与本地计算不一致");
        CHECK(ev.hdr.pid == (uint32_t)worker_pool_pid(0), "PID 应为 worker 的 PID");
        worker_event_free(&ev);
    }
    free(expect);

    /* 灰度操作（输出 1 通道） */
    expect = NULL;
    expect_len = 0;
    rc = send_tile_task(0, &img, OP_GRAY, 32, 24, 32, 24, 2, 0, WFAULT_NONE, &expect, &expect_len);
    CHECK(rc == 0, "发送任务失败");
    memset(&ev, 0, sizeof ev);
    CHECK(wait_event(WE_RESULT, 0, &ev, 5000), "未收到结果");
    if (ev.kind == WE_RESULT) {
        CHECK(ev.hdr.out_channels == 1, "灰度输出通道应为 1");
        CHECK(expect && memcmp(ev.payload, expect, expect_len) == 0, "灰度结果不一致");
        worker_event_free(&ev);
    }
    free(expect);

    /* ---------------- 3. 心跳 ---------------- */
    section("处理期间心跳");
    rc = send_tile_task(0, &img, OP_INVERT, 0, 0, 16, 16, 3, 1500, WFAULT_NONE, NULL, NULL);
    CHECK(rc == 0, "发送任务失败");
    int hb = 0, got_result = 0;
    uint64_t deadline = mono_ms() + 4000;
    while (mono_ms() < deadline && !got_result) {
        worker_event_t e;
        if (worker_pool_pop_event(&e, 100) <= 0) continue;
        if (e.kind == WE_HEARTBEAT) hb++;
        if (e.kind == WE_RESULT) got_result = 1;
        worker_event_free(&e);
    }
    CHECK(got_result, "延时任务未返回结果");
    CHECK(hb >= 1, "处理 1.5 秒应至少收到 1 次心跳，实际 %d", hb);
    printf("  收到心跳 %d 次\n", hb);

    /* ---------------- 4. 外部 kill 正在忙碌的 worker ---------------- */
    section("外部 kill 忙碌 worker：死亡事件与回收");
    rc = send_tile_task(0, &img, OP_BLUR, 0, 0, 32, 32, 4, 3000, WFAULT_NONE, NULL, NULL);
    CHECK(rc == 0, "发送任务失败");
    nap(200); /* 让 worker 进入处理状态 */

    int pid = worker_pool_pid(0);
    CHECK(pid > 0, "应能取得 PID");
    CHECK(kill((pid_t)pid, SIGKILL) == 0, "kill 失败");
    CHECK(wait_event(WE_DEATH, 0, NULL, 3000), "未收到死亡事件");

    int exit_status = 0;
    rc = worker_pool_reap(0, &exit_status);
    CHECK(rc == 0, "reap 失败: %d", rc);
    CHECK(worker_pool_alive() == 0, "回收后存活数应为 0");
    CHECK(worker_pool_pid(0) == -1, "回收后 PID 应为 -1");
    printf("  worker %d 已回收，退出状态 %d\n", pid, exit_status);

    /* ---------------- 5. 补充新 worker 并继续工作 ---------------- */
    section("补充进程后继续处理");
    rc = worker_pool_spawn(0);
    CHECK(rc == 0, "重新 spawn 失败: %d", rc);
    CHECK(wait_event(WE_READY, 0, NULL, 3000), "新 worker 未 READY");

    expect = NULL;
    expect_len = 0;
    rc = send_tile_task(0, &img, OP_SOBEL, 16, 16, 32, 32, 5, 0, WFAULT_NONE, &expect, &expect_len);
    CHECK(rc == 0, "发送任务失败");
    memset(&ev, 0, sizeof ev);
    CHECK(wait_event(WE_RESULT, 0, &ev, 5000), "补充进程后未收到结果");
    if (ev.kind == WE_RESULT) {
        CHECK(expect && memcmp(ev.payload, expect, expect_len) == 0, "补充进程后结果不一致");
        worker_event_free(&ev);
    }
    free(expect);

    /* ---------------- 6. 故障注入 ---------------- */
    section("故障注入：worker 处理中途崩溃");
    rc = send_tile_task(0, &img, OP_BLUR, 0, 0, 16, 16, 6, 100, WFAULT_CRASH_MIDWAY, NULL, NULL);
    CHECK(rc == 0, "发送任务失败");
    CHECK(wait_event(WE_DEATH, 0, NULL, 3000), "崩溃后未收到死亡事件");
    CHECK(worker_pool_reap(0, NULL) == 0, "reap 失败");

    rc = worker_pool_spawn(0);
    CHECK(rc == 0, "再次 spawn 失败");
    CHECK(wait_event(WE_READY, 0, NULL, 3000), "新 worker 未 READY");

    rc = send_tile_task(0, &img, OP_INVERT, 0, 0, 8, 8, 7, 0, WFAULT_CRASH_ON_RECV, NULL, NULL);
    CHECK(rc == 0, "发送任务失败");
    CHECK(wait_event(WE_DEATH, 0, NULL, 3000), "立即崩溃后未收到死亡事件");
    CHECK(worker_pool_reap(0, NULL) == 0, "reap 失败");

    /* ---------------- 7. 多进程并行 ---------------- */
    section("四个 worker 同时工作");
    for (int s = 0; s < 4; s++) {
        rc = worker_pool_spawn(s);
        CHECK(rc == 0, "spawn slot %d 失败: %d", s, rc);
    }
    CHECK(worker_pool_alive() == 4, "应有 4 个存活进程");
    /* READY events share one queue and can arrive in any slot order.
     * Collect all slots together instead of discarding another slot's READY. */
    unsigned ready_mask = 0;
    deadline = mono_ms() + 3000;
    while (mono_ms() < deadline && ready_mask != 0x0fu) {
        worker_event_t e;
        int got = worker_pool_pop_event(&e, 50);
        if (got < 0) break;
        if (got == 0) continue;
        if (e.kind == WE_READY && e.slot >= 0 && e.slot < 4)
            ready_mask |= 1u << (unsigned)e.slot;
        worker_event_free(&e);
    }
    for (int s = 0; s < 4; s++) CHECK(ready_mask & (1u << s), "slot %d 未 READY", s);

    for (int s = 0; s < 4; s++) {
        rc = send_tile_task(s, &img, OP_BLUR, s * 8, 0, 16, 16, (uint32_t)(10 + s), 0, WFAULT_NONE,
                            NULL, NULL);
        CHECK(rc == 0, "slot %d 发送任务失败", s);
    }
    int results = 0;
    deadline = mono_ms() + 5000;
    while (mono_ms() < deadline && results < 4) {
        worker_event_t e;
        if (worker_pool_pop_event(&e, 100) <= 0) continue;
        if (e.kind == WE_RESULT) results++;
        worker_event_free(&e);
    }
    CHECK(results == 4, "应收到 4 个结果，实际 %d", results);

    /* ---------------- 8. 关闭 ---------------- */
    section("进程池关闭");
    worker_pool_shutdown();
    CHECK(worker_pool_alive() == 0, "关闭后应无存活进程");
    worker_event_t dummy;
    CHECK(worker_pool_pop_event(&dummy, 100) <= 0, "关闭后队列应为空");

    img_free(&img);

    printf("\n================ 汇总 ================\n");
    printf("通过 %d 项，失败 %d 项\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
