/* test_fs.c —— 自建文件系统单元测试（同学 B）
 * 覆盖：格式化/挂载、目录与路径解析、小文件与大文件（间接块/二级间接块）、
 *       定位读写、块回收复用、安全提交与校验读取、空间不足、原子重命名、
 *       递归删除、持久化、非正常卸载自愈、并发写入、LRU 缓存命中率、fsck。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "common.h"
#include "fs.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int  g_pass = 0, g_fail = 0;
static char g_dir[512] = ".";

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

static void img_path(char *out, size_t n, const char *name) {
    snprintf(out, n, "%s/%s", g_dir, name);
}

static void fill(uint8_t *b, size_t n, uint32_t seed) {
    uint32_t s = seed ? seed : 1u;
    for (size_t i = 0; i < n; i++) {
        s = s * 1103515245u + 12345u;
        b[i] = (uint8_t)(s >> 16);
    }
}

static int write_pattern(const char *path, size_t len, uint32_t seed) {
    uint8_t *buf = (uint8_t *)malloc(len ? len : 1);
    if (!buf) return -ENOMEM;
    fill(buf, len, seed);
    int rc = fs_write_file(path, buf, len);
    free(buf);
    return rc;
}

static int compare_file(const char *path, size_t len, uint32_t seed) {
    void *data = NULL;
    size_t n = 0;
    int rc = fs_read_file(path, &data, &n);
    if (rc) return rc;
    uint8_t *exp = (uint8_t *)malloc(len ? len : 1);
    if (!exp) { free(data); return -ENOMEM; }
    fill(exp, len, seed);
    int ok = (n == len) && (memcmp(data, exp, len) == 0);
    free(data);
    free(exp);
    return ok ? 0 : -EIO;
}

/* ---------------- 1. 基础：格式化、挂载、目录、路径解析 ---------------- */

static void test_basic(void) {
    section("基础操作：格式化 / 挂载 / 目录 / 小文件");
    char img[600];
    img_path(img, sizeof img, "t_basic.img");
    int rc = fs_format(img, 2048, 128); /* 8MB */
    CHECK(rc == 0, "格式化失败: %s", fs_strerror(rc));

    rc = fs_mount(img);
    CHECK(rc == 0, "挂载失败: %s", fs_strerror(rc));

    fs_space_t sp;
    fs_statfs(&sp);
    CHECK(sp.block_size == FS_BLOCK_SIZE, "块大小错误");
    CHECK(sp.total_blocks == 2048, "总块数错误");
    CHECK(sp.inode_count == 128, "inode 数错误");
    CHECK(sp.free_blocks > 0 && sp.free_blocks < 2048, "空闲块数异常: %u", sp.free_blocks);

    fs_stat_t st;
    rc = fs_stat("/", &st);
    CHECK(rc == 0 && st.mode == FS_MODE_DIR, "根目录应为目录");

    CHECK(fs_mkdir("/a") == 0, "创建 /a 失败");
    CHECK(fs_mkdir("/a/b") == 0, "创建 /a/b 失败");
    CHECK(fs_mkdir("/a") == -EEXIST, "重复创建应返回 EEXIST");
    CHECK(fs_mkdir_p("/x/y/z") == 0, "mkdir -p 失败");
    CHECK(fs_stat("/x/y/z", &st) == 0 && st.mode == FS_MODE_DIR, "/x/y/z 应存在");

    CHECK(fs_create("/a/f1") == 0, "创建文件失败");
    const char *msg = "hello filesystem";
    CHECK(fs_write_file("/a/f1", msg, strlen(msg)) == 0, "写入失败");
    void *data = NULL;
    size_t n = 0;
    CHECK(fs_read_file("/a/f1", &data, &n) == 0, "读取失败");
    CHECK(n == strlen(msg) && memcmp(data, msg, n) == 0, "内容不匹配");
    free(data);

    CHECK(fs_exists("/a/b") == 1, "/a/b 应存在");
    CHECK(fs_exists("/a/nope") == 0, "/a/nope 不应存在");
    CHECK(fs_stat("/a/../a/b", &st) == 0, ".. 路径解析失败");
    CHECK(fs_stat("/a/./f1", &st) == 0, ". 路径解析失败");
    CHECK(fs_stat("relative", &st) == -EINVAL, "相对路径应被拒绝");

    CHECK(fs_unlink("/a/f1") == 0, "删除失败");
    CHECK(fs_stat("/a/f1", &st) == -ENOENT, "删除后应不存在");
    CHECK(fs_unlink("/a/f1") == -ENOENT, "重复删除应返回 ENOENT");
    CHECK(fs_rmdir("/a") == -ENOTEMPTY, "非空目录应返回 ENOTEMPTY");
    CHECK(fs_rmdir("/a/b") == 0, "删除空目录失败");

    CHECK(fs_unmount() == 0, "卸载失败");
}

/* ---------------- 2. 大文件：直接块 / 一级间接 / 二级间接 ---------------- */

static void test_large_file(void) {
    section("大文件：直接块 + 一级间接 + 二级间接");
    char img[600];
    img_path(img, sizeof img, "t_large.img");
    int rc = fs_format(img, 16384, 256); /* 64MB */
    CHECK(rc == 0, "格式化失败: %s", fs_strerror(rc));
    rc = fs_mount(img);
    CHECK(rc == 0, "挂载失败: %s", fs_strerror(rc));

    /* 5MB = 1280 块，超过 12 + 1024 = 1036 块，必然用到二级间接块 */
    size_t len = 5u * 1024 * 1024;
    rc = write_pattern("/big.bin", len, 12345);
    CHECK(rc == 0, "写入 5MB 失败: %s", fs_strerror(rc));

    size_t sz = 0;
    CHECK(fs_file_size("/big.bin", &sz) == 0 && sz == len, "文件大小错误: %zu", sz);
    CHECK(compare_file("/big.bin", len, 12345) == 0, "5MB 内容校验失败");

    fs_stat_t st;
    fs_stat("/big.bin", &st);
    CHECK(st.blocks >= 1280, "占用块数异常: %u", st.blocks);

    /* 覆盖写入更小的内容，验证截断与块回收 */
    rc = write_pattern("/big.bin", 100 * 1024, 777);
    CHECK(rc == 0, "覆盖写入失败");
    CHECK(compare_file("/big.bin", 100 * 1024, 777) == 0, "覆盖后内容错误");
    fs_stat("/big.bin", &st);
    CHECK(st.blocks < 200, "截断后块未回收: %u", st.blocks);

    CHECK(fs_unmount() == 0, "卸载失败");
}

/* ---------------- 3. 定位读写 ---------------- */

static void test_seek(void) {
    section("定位读写：seek / 部分块写入 / 追加");
    char img[600];
    img_path(img, sizeof img, "t_seek.img");
    CHECK(fs_format(img, 2048, 64) == 0, "格式化失败");
    CHECK(fs_mount(img) == 0, "挂载失败");

    fs_file_t *f = fs_open("/s.bin", FS_O_RDWR | FS_O_CREAT);
    CHECK(f != NULL, "打开失败");
    uint8_t buf[10000];
    fill(buf, sizeof buf, 99);
    CHECK(fs_write(f, buf, sizeof buf) == (ssize_t)sizeof buf, "写入失败");
    CHECK(fs_seek(f, 5000, SEEK_SET) == 0, "seek 失败");
    CHECK(fs_tell(f) == 5000, "tell 错误");
    uint8_t patch[16];
    fill(patch, sizeof patch, 4242);
    CHECK(fs_write(f, patch, sizeof patch) == (ssize_t)sizeof patch, "定位写入失败");
    CHECK(fs_close(f) == 0, "关闭失败");

    void *data = NULL;
    size_t n = 0;
    CHECK(fs_read_file("/s.bin", &data, &n) == 0, "读取失败");
    CHECK(n == 10000, "长度异常: %zu", n);
    if (data) {
        CHECK(memcmp((uint8_t *)data + 5000, patch, 16) == 0, "定位写入内容不匹配");
        CHECK(memcmp((uint8_t *)data, buf, 5000) == 0, "前段内容被破坏");
        free(data);
    }

    /* 追加 */
    CHECK(fs_append_file("/s.bin", "TAIL", 4) == 0, "追加失败");
    size_t sz = 0;
    CHECK(fs_file_size("/s.bin", &sz) == 0 && sz == 10004, "追加后大小错误: %zu", sz);
    CHECK(fs_unmount() == 0, "卸载失败");
}

/* ---------------- 4. 块回收与复用 ---------------- */

static void test_block_reuse(void) {
    section("块回收与复用");
    char img[600];
    img_path(img, sizeof img, "t_reuse.img");
    CHECK(fs_format(img, 2048, 64) == 0, "格式化失败");
    CHECK(fs_mount(img) == 0, "挂载失败");

    fs_space_t before, after_write, after_del;
    fs_statfs(&before);

    CHECK(write_pattern("/r1.bin", 512 * 1024, 1) == 0, "写文件失败");
    fs_statfs(&after_write);
    CHECK(after_write.free_blocks < before.free_blocks, "写入后空闲块应减少");

    CHECK(fs_unlink("/r1.bin") == 0, "删除失败");
    fs_statfs(&after_del);
    CHECK(after_del.free_blocks == before.free_blocks, "删除后空闲块应恢复: %u vs %u",
          after_del.free_blocks, before.free_blocks);

    /* 反复写入删除，验证不会泄漏块 */
    for (int i = 0; i < 20; i++) {
        char p[64];
        snprintf(p, sizeof p, "/loop%d.bin", i);
        CHECK(write_pattern(p, 128 * 1024, (uint32_t)(i + 1)) == 0, "循环写入失败");
        CHECK(fs_unlink(p) == 0, "循环删除失败");
    }
    fs_space_t after_loop;
    fs_statfs(&after_loop);
    CHECK(after_loop.free_blocks == before.free_blocks, "循环后出现块泄漏: %u vs %u",
          after_loop.free_blocks, before.free_blocks);

    CHECK(fs_unmount() == 0, "卸载失败");
}

/* ---------------- 5. 安全提交与校验读取 ---------------- */

static void test_atomic_commit(void) {
    section("安全提交：临时文件 + commit_flag + CRC + rename");
    char img[600];
    img_path(img, sizeof img, "t_commit.img");
    CHECK(fs_format(img, 2048, 64) == 0, "格式化失败");
    CHECK(fs_mount(img) == 0, "挂载失败");

    const char *payload = "committed-result-payload";
    CHECK(fs_write_atomic("/result.bin", payload, strlen(payload)) == 0, "原子写入失败");

    /* 不应留下临时文件 */
    CHECK(fs_exists("/result.bin.tmp") == 0, "残留临时文件");

    void *data = NULL;
    size_t n = 0;
    CHECK(fs_read_verified("/result.bin", &data, &n) == 0, "校验读取失败");
    CHECK(n == strlen(payload) && memcmp(data, payload, n) == 0, "内容不匹配");
    free(data);

    fs_stat_t st;
    fs_stat("/result.bin", &st);
    CHECK(st.commit_flag == 1, "commit_flag 应为 1");
    CHECK(st.checksum == crc32_calc(payload, strlen(payload)), "校验和记录错误");

    /* 未提交的文件（普通写入）必须被校验读取拒绝 */
    CHECK(fs_write_file("/half.bin", "partial", 7) == 0, "普通写入失败");
    CHECK(fs_read_verified("/half.bin", &data, &n) == -EIO, "未提交文件应被拒绝");
    CHECK(fs_read_file("/half.bin", &data, &n) == 0, "原始读取应成功");
    free(data);

    /* 原子写入覆盖已有文件 */
    const char *payload2 = "second-version";
    CHECK(fs_write_atomic("/result.bin", payload2, strlen(payload2)) == 0, "覆盖原子写入失败");
    CHECK(fs_read_verified("/result.bin", &data, &n) == 0, "覆盖后校验读取失败");
    CHECK(n == strlen(payload2) && memcmp(data, payload2, n) == 0, "覆盖后内容错误");
    free(data);

    /* 校验和被破坏时必须拒绝 */
    fs_file_t *f = fs_open("/result.bin", FS_O_WRONLY);
    CHECK(f != NULL, "打开失败");
    if (f) {
        uint8_t bad = 0x5A;
        CHECK(fs_write(f, &bad, 1) == 1, "破坏写入失败");
        fs_close(f);
    }
    CHECK(fs_read_verified("/result.bin", &data, &n) == -EIO, "内容被破坏后应校验失败");

    CHECK(fs_unmount() == 0, "卸载失败");
}

/* ---------------- 6. 空间不足 ---------------- */

static void test_enospc(void) {
    section("空间不足处理");
    char img[600];
    img_path(img, sizeof img, "t_small.img");
    /* 128 块 = 512KB，数据区约 124 块 */
    CHECK(fs_format(img, 128, 16) == 0, "格式化失败");
    CHECK(fs_mount(img) == 0, "挂载失败");

    uint8_t *big = (uint8_t *)malloc(1024 * 1024);
    CHECK(big != NULL, "内存不足");
    fill(big, 1024 * 1024, 31337);

    int rc = fs_write_file("/toobig.bin", big, 1024 * 1024);
    CHECK(rc == -ENOSPC, "应返回 ENOSPC，实际 %s", fs_strerror(rc));

    /* 原子写入在空间不足时必须清理临时文件 */
    rc = fs_write_atomic("/atomic_big.bin", big, 1024 * 1024);
    CHECK(rc == -ENOSPC, "原子写入应返回 ENOSPC，实际 %s", fs_strerror(rc));
    CHECK(fs_exists("/atomic_big.bin") == 0, "不应留下目标文件");
    CHECK(fs_exists("/atomic_big.bin.tmp") == 0, "不应留下临时文件");

    /* 清理后系统仍应一致 */
    if (fs_exists("/toobig.bin")) fs_unlink("/toobig.bin");
    char report[8192];
    int errs = fs_check(0, report, sizeof report);
    CHECK(errs == 0, "空间不足后一致性检查失败:\n%s", report);

    /* 小文件仍可正常写入 */
    CHECK(fs_write_atomic("/small.bin", "ok", 2) == 0, "小文件写入失败");
    void *d = NULL;
    size_t n = 0;
    CHECK(fs_read_verified("/small.bin", &d, &n) == 0, "小文件校验读取失败");
    free(d);

    free(big);
    CHECK(fs_unmount() == 0, "卸载失败");
}

/* ---------------- 7. 重命名 ---------------- */

static void test_rename(void) {
    section("原子重命名");
    char img[600];
    img_path(img, sizeof img, "t_rename.img");
    CHECK(fs_format(img, 2048, 64) == 0, "格式化失败");
    CHECK(fs_mount(img) == 0, "挂载失败");

    CHECK(fs_write_file("/a.txt", "AAA", 3) == 0, "写入失败");
    CHECK(fs_rename("/a.txt", "/b.txt") == 0, "重命名失败");
    CHECK(fs_exists("/a.txt") == 0, "旧名字应消失");
    CHECK(fs_exists("/b.txt") == 1, "新名字应存在");

    CHECK(fs_write_file("/c.txt", "CCC", 3) == 0, "写入失败");
    CHECK(fs_rename("/b.txt", "/c.txt") == 0, "覆盖重命名失败");
    void *d = NULL;
    size_t n = 0;
    CHECK(fs_read_file("/c.txt", &d, &n) == 0 && n == 3 && memcmp(d, "AAA", 3) == 0,
          "覆盖后内容应为源文件");
    free(d);

    /* 目录跨父移动，验证 .. 修正 */
    CHECK(fs_mkdir_p("/d1/d2") == 0, "建目录失败");
    CHECK(fs_mkdir("/d3") == 0, "建目录失败");
    CHECK(fs_rename("/d1/d2", "/d3/d2") == 0, "目录移动失败");
    CHECK(fs_stat("/d3/d2", &(fs_stat_t){0}) == 0, "移动后目录应存在");
    CHECK(fs_stat("/d1/d2", &(fs_stat_t){0}) == -ENOENT, "旧路径应消失");
    CHECK(fs_stat("/d3/d2/..", &(fs_stat_t){0}) == 0, ".. 应指向新父目录");

    CHECK(fs_unmount() == 0, "卸载失败");
}

/* ---------------- 8. 递归删除 ---------------- */

static void test_remove_tree(void) {
    section("递归删除与块回收");
    char img[600];
    img_path(img, sizeof img, "t_tree.img");
    CHECK(fs_format(img, 2048, 64) == 0, "格式化失败");
    CHECK(fs_mount(img) == 0, "挂载失败");

    fs_space_t before, after;
    fs_statfs(&before);

    CHECK(fs_mkdir_p("/jobs/1/blocks") == 0, "建目录失败");
    CHECK(fs_mkdir_p("/jobs/2/blocks") == 0, "建目录失败");
    for (int j = 1; j <= 2; j++) {
        for (int t = 0; t < 12; t++) {
            char p[128];
            snprintf(p, sizeof p, "/jobs/%d/blocks/t%d.blk", j, t);
            CHECK(write_pattern(p, 16 * 1024, (uint32_t)(j * 100 + t)) == 0, "写入图块失败");
        }
    }
    fs_statfs(&after);
    CHECK(after.free_blocks < before.free_blocks, "写入后空闲块应减少");

    CHECK(fs_remove_tree("/jobs") == 0, "递归删除失败");
    CHECK(fs_exists("/jobs") == 0, "/jobs 应被删除");
    fs_statfs(&after);
    CHECK(after.free_blocks == before.free_blocks, "递归删除后应完全回收: %u vs %u",
          after.free_blocks, before.free_blocks);

    char report[8192];
    int errs = fs_check(0, report, sizeof report);
    CHECK(errs == 0, "一致性检查失败:\n%s", report);

    CHECK(fs_unmount() == 0, "卸载失败");
}

/* ---------------- 9. 持久化：正常卸载后重启 ---------------- */

static void test_persistence(void) {
    section("持久化：正常关闭后重新挂载");
    char img[600];
    img_path(img, sizeof img, "t_persist.img");
    CHECK(fs_format(img, 4096, 128) == 0, "格式化失败");

    CHECK(fs_mount(img) == 0, "首次挂载失败");
    CHECK(fs_mkdir_p("/jobs/7/blocks") == 0, "建目录失败");
    CHECK(write_pattern("/jobs/7/input.img", 300 * 1024, 555) == 0, "写原图失败");
    CHECK(fs_write_atomic("/jobs/7/blocks/t0.blk", "TILE0", 5) == 0, "写图块失败");
    CHECK(fs_write_atomic("/jobs/7/result.img", "FINAL", 5) == 0, "写结果失败");
    CHECK(fs_append_file("/jobs/7/attempts.log", "attempt 1 ok\n", 14) == 0, "写日志失败");
    CHECK(fs_unmount() == 0, "卸载失败");

    CHECK(fs_mount(img) == 0, "二次挂载失败");
    CHECK(compare_file("/jobs/7/input.img", 300 * 1024, 555) == 0, "原图内容不一致");
    void *d = NULL;
    size_t n = 0;
    CHECK(fs_read_verified("/jobs/7/blocks/t0.blk", &d, &n) == 0, "图块校验读取失败");
    free(d);
    CHECK(fs_read_verified("/jobs/7/result.img", &d, &n) == 0, "结果校验读取失败");
    CHECK(n == 5 && memcmp(d, "FINAL", 5) == 0, "结果内容错误");
    free(d);
    CHECK(fs_read_file("/jobs/7/attempts.log", &d, &n) == 0 && n == 14, "日志内容错误");
    free(d);

    /* 重新挂载后仍可继续写入 */
    CHECK(fs_write_atomic("/jobs/7/blocks/t1.blk", "TILE1", 5) == 0, "续写失败");
    char report[8192];
    int errs = fs_check(0, report, sizeof report);
    CHECK(errs == 0, "一致性检查失败:\n%s", report);
    CHECK(fs_unmount() == 0, "卸载失败");
}

/* ---------------- 10. 非正常卸载自愈 ---------------- */

static void test_dirty_mount(void) {
    section("异常路径：进程崩溃后重启自愈");
    char img[600];
    img_path(img, sizeof img, "t_dirty.img");
    CHECK(fs_format(img, 2048, 64) == 0, "格式化失败");

    pid_t pid = fork();
    if (pid == 0) {
        /* 子进程：挂载后写入，然后直接退出（模拟服务端崩溃） */
        if (fs_mount(img) != 0) _exit(3);
        fs_write_atomic("/keep.bin", "KEEP", 4);
        fs_write_file("/junk.tmp", "HALF-WRITTEN", 12);
        _exit(0); /* 不调用 fs_unmount */
    }
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "子进程异常退出");

    CHECK(fs_mount(img) == 0, "崩溃后重新挂载失败");
    CHECK(fs_exists("/junk.tmp") == 0, "残留 .tmp 应被自动清理");
    void *d = NULL;
    size_t n = 0;
    CHECK(fs_read_verified("/keep.bin", &d, &n) == 0, "已提交文件应仍可校验读取");
    CHECK(n == 4 && memcmp(d, "KEEP", 4) == 0, "已提交文件内容错误");
    free(d);

    char report[8192];
    int errs = fs_check(0, report, sizeof report);
    CHECK(errs == 0, "自愈后一致性检查失败:\n%s", report);
    CHECK(fs_unmount() == 0, "卸载失败");
}

/* ---------------- 11. 并发写入 ---------------- */

#define CONC_THREADS 8
#define CONC_FILES   20

typedef struct {
    int id;
    int failures;
} conc_arg_t;

static void *conc_worker(void *p) {
    conc_arg_t *arg = (conc_arg_t *)p;
    for (int i = 0; i < CONC_FILES; i++) {
        char path[64];
        snprintf(path, sizeof path, "/conc/t%d_%d.bin", arg->id, i);
        uint8_t buf[4096];
        fill(buf, sizeof buf, (uint32_t)(arg->id * 1000 + i));
        if (fs_write_atomic(path, buf, sizeof buf) != 0) arg->failures++;
    }
    return NULL;
}

static void test_concurrency(void) {
    section("并发写入保护：多线程同时安全提交");
    char img[600];
    img_path(img, sizeof img, "t_conc.img");
    CHECK(fs_format(img, 4096, 512) == 0, "格式化失败");
    CHECK(fs_mount(img) == 0, "挂载失败");
    CHECK(fs_mkdir("/conc") == 0, "建目录失败");

    pthread_t th[CONC_THREADS];
    conc_arg_t args[CONC_THREADS];
    for (int i = 0; i < CONC_THREADS; i++) {
        args[i].id = i;
        args[i].failures = 0;
        pthread_create(&th[i], NULL, conc_worker, &args[i]);
    }
    int total_fail = 0;
    for (int i = 0; i < CONC_THREADS; i++) {
        pthread_join(th[i], NULL);
        total_fail += args[i].failures;
    }
    CHECK(total_fail == 0, "并发写入出现 %d 次失败", total_fail);

    int bad = 0;
    for (int t = 0; t < CONC_THREADS; t++) {
        for (int i = 0; i < CONC_FILES; i++) {
            char path[64];
            snprintf(path, sizeof path, "/conc/t%d_%d.bin", t, i);
            void *d = NULL;
            size_t n = 0;
            if (fs_read_verified(path, &d, &n) != 0) { bad++; continue; }
            uint8_t exp[4096];
            fill(exp, sizeof exp, (uint32_t)(t * 1000 + i));
            if (n != sizeof exp || memcmp(d, exp, n) != 0) bad++;
            free(d);
        }
    }
    CHECK(bad == 0, "%d 个文件内容校验失败", bad);

    char report[16384];
    int errs = fs_check(0, report, sizeof report);
    CHECK(errs == 0, "并发后一致性检查失败:\n%s", report);
    CHECK(fs_unmount() == 0, "卸载失败");
}

/* ---------------- 12. LRU 块缓存命中率 ---------------- */

static void test_cache(void) {
    section("LRU 块缓存：同一访问序列下不同容量的命中率");
    char img[600];
    img_path(img, sizeof img, "t_cache.img");
    CHECK(fs_format(img, 4096, 64) == 0, "格式化失败");
    CHECK(fs_mount(img) == 0, "挂载失败");

    /* 热集 40 块被反复访问，冷集 200 块只访问一次 */
    size_t hot_len = 40 * FS_BLOCK_SIZE;
    size_t cold_len = 200 * FS_BLOCK_SIZE;
    CHECK(write_pattern("/hot.bin", hot_len, 2024) == 0, "写热集文件失败");
    CHECK(write_pattern("/cold.bin", cold_len, 2025) == 0, "写冷集文件失败");

    double rates[3];
    uint32_t caps[3] = { 8, 48, 160 };
    for (int k = 0; k < 3; k++) {
        fs_cache_configure(caps[k]);
        fs_cache_reset_stats();
        for (int i = 0; i < 10; i++) {
            void *d = NULL;
            size_t n = 0;
            CHECK(fs_read_file("/hot.bin", &d, &n) == 0, "读取热集失败");
            free(d);
        }
        {
            void *d = NULL;
            size_t n = 0;
            CHECK(fs_read_file("/cold.bin", &d, &n) == 0, "读取冷集失败");
            free(d);
        }
        {
            void *d = NULL;
            size_t n = 0;
            CHECK(fs_read_file("/hot.bin", &d, &n) == 0, "再次读取热集失败");
            free(d);
        }

        fs_cache_stats_t cs;
        fs_cache_get_stats(&cs);
        uint64_t reads = cs.hits + cs.misses;
        rates[k] = reads ? (double)cs.hits / (double)reads : 0.0;
        printf("  容量 %4u 块: 读 %llu 次, 命中 %llu, 未命中 %llu, 淘汰 %llu, 命中率 %.1f%%\n",
               caps[k], (unsigned long long)reads, (unsigned long long)cs.hits,
               (unsigned long long)cs.misses, (unsigned long long)cs.evictions, rates[k] * 100.0);
        CHECK(cs.accesses > 0, "访问计数为 0");
        CHECK(cs.used <= caps[k], "缓存占用超过容量");
    }
    CHECK(rates[1] > rates[0], "热集能放进缓存后命中率应明显上升 (%.3f -> %.3f)", rates[0], rates[1]);
    CHECK(rates[2] >= rates[1], "容量继续增大命中率不应下降 (%.3f -> %.3f)", rates[1], rates[2]);
    CHECK(rates[1] > 0.5, "热集完全命中时命中率应超过 50%%，实际 %.1f%%", rates[1] * 100.0);

    CHECK(fs_unmount() == 0, "卸载失败");
}

/* ---------------- 13. 目录遍历 ---------------- */

typedef struct {
    int  count;
    char names[64][FS_NAME_MAX + 1];
} dir_list_t;

static int list_cb(const char *name, uint32_t ino, uint16_t mode, void *arg) {
    (void)ino;
    (void)mode;
    dir_list_t *l = (dir_list_t *)arg;
    if (l->count < 64) str_copy(l->names[l->count], FS_NAME_MAX + 1, name);
    l->count++;
    return 0;
}

static void test_readdir(void) {
    section("目录遍历");
    char img[600];
    img_path(img, sizeof img, "t_readdir.img");
    CHECK(fs_format(img, 2048, 64) == 0, "格式化失败");
    CHECK(fs_mount(img) == 0, "挂载失败");

    CHECK(fs_mkdir("/d") == 0, "建目录失败");
    for (int i = 0; i < 5; i++) {
        char p[64];
        snprintf(p, sizeof p, "/d/file%d", i);
        CHECK(fs_write_file(p, "x", 1) == 0, "写文件失败");
    }
    CHECK(fs_mkdir("/d/sub") == 0, "建子目录失败");

    dir_list_t l;
    memset(&l, 0, sizeof l);
    CHECK(fs_readdir("/d", list_cb, &l) == 0, "遍历失败");
    CHECK(l.count == 6, "应列出 6 项，实际 %d", l.count);
    int found_sub = 0;
    for (int i = 0; i < l.count && i < 64; i++)
        if (str_eq(l.names[i], "sub")) found_sub = 1;
    CHECK(found_sub, "应包含子目录 sub");

    /* 删除若干项后仍应正确遍历（空槽复用） */
    CHECK(fs_unlink("/d/file0") == 0, "删除失败");
    CHECK(fs_unlink("/d/file2") == 0, "删除失败");
    memset(&l, 0, sizeof l);
    CHECK(fs_readdir("/d", list_cb, &l) == 0, "遍历失败");
    CHECK(l.count == 4, "删除后应剩 4 项，实际 %d", l.count);

    CHECK(fs_unmount() == 0, "卸载失败");
}

/* ---------------- main ---------------- */

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0); /* 行缓冲：异常退出也能看到进度 */
    setvbuf(stderr, NULL, _IOLBF, 0);
    if (argc > 1) str_copy(g_dir, sizeof g_dir, argv[1]);
    printf("文件系统单元测试，工作目录: %s\n", g_dir);

    test_basic();
    test_large_file();
    test_seek();
    test_block_reuse();
    test_atomic_commit();
    test_enospc();
    test_rename();
    test_remove_tree();
    test_persistence();
    test_dirty_mount();
    test_concurrency();
    test_cache();
    test_readdir();

    printf("\n================ 汇总 ================\n");
    printf("通过 %d 项，失败 %d 项\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
