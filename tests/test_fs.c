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
#include "../src/fs/fs_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif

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
        fs_write_file("/.a0000000000009876.tmp", "USER", 4);
        /* Simulate a crash after publication but before removing the temporary alias. */
        fs_stat_t st;
        if (fs_stat("/keep.bin", &st)) _exit(4);
        int fd = open(img, O_RDWR);
        fs_super_t sb; fs_inode_t root;
        if (fd < 0 || pread(fd, &sb, sizeof sb, 0) != sizeof sb) _exit(5);
        off_t roff = (off_t)sb.inode_table_blk * FS_BLOCK_SIZE + FS_ROOT_INO * FS_INODE_SIZE;
        if (pread(fd, &root, sizeof root, roff) != sizeof root) _exit(6);
        fs_dirent_t alias = { .ino = st.ino, .name = ".a0000000000001234.tmp" };
        if (pwrite(fd, &alias, sizeof alias, (off_t)root.direct[0] * FS_BLOCK_SIZE + root.size) != sizeof alias) _exit(7);
        root.size += sizeof alias;
        if (pwrite(fd, &root, sizeof root, roff) != sizeof root) _exit(8);
        close(fd);
        _exit(0); /* 不调用 fs_unmount */
    }
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "子进程异常退出");

    CHECK(fs_mount(img) == 0, "崩溃后重新挂载失败");
    CHECK(fs_exists("/.a0000000000001234.tmp") == 0, "已发布文件的残留临时别名应被清理");
    CHECK(fs_exists("/junk.tmp") == 1, "普通用户 .tmp 必须保留");
    CHECK(fs_exists("/.a0000000000009876.tmp") == 1, "名称归属不明时必须保留");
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
        CHECK(fs_cache_configure(caps[k]) == 0, "cache configure");
        CHECK(fs_cache_clear() == 0, "cold cache start");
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

/* ---------------- 14. 底层可靠性回归测试 ---------------- */

#ifdef __linux__
static int g_pread_fail_after = -1;
static off_t g_pread_fail_offset = -1;
ssize_t pread(int fd, void *buf, size_t count, off_t offset) {
    if (offset == g_pread_fail_offset) {
        g_pread_fail_offset = -1; errno = EIO; return -1;
    }
    if (g_pread_fail_after == 0) {
        g_pread_fail_after = -1;
        errno = EIO; return -1;
    }
    if (g_pread_fail_after > 0) --g_pread_fail_after;
    return syscall(SYS_pread64, fd, buf, count, offset);
}
static int g_pwrite_partial_fail = 0;
static int g_pwrite_fail_after = -1;
ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset) {
    if (g_pwrite_partial_fail) {
        g_pwrite_partial_fail = 0;
        g_pwrite_fail_after = 0;
        return syscall(SYS_pwrite64, fd, buf, count / 2, offset);
    }
    if (g_pwrite_fail_after == 0) {
        g_pwrite_fail_after = -1;
        errno = EIO; return -1;
    }
    if (g_pwrite_fail_after > 0) --g_pwrite_fail_after;
    return syscall(SYS_pwrite64, fd, buf, count, offset);
}

static int g_cleanup_write_failure = 0;
static int g_fsync_fail_after = -1;
static int g_fsync_fail_errno = EIO;
static int g_fsync_eintr_count = 0;

int fsync(int fd) {
    if (g_fsync_eintr_count > 0) {
        g_fsync_eintr_count--;
        errno = EINTR;
        return -1;
    }
    if (g_fsync_fail_after == 0) {
        if (g_cleanup_write_failure) { g_pwrite_fail_after = 1; g_cleanup_write_failure = 0; }
        errno = g_fsync_fail_errno;
        return -1;
    }
    if (g_fsync_fail_after > 0) g_fsync_fail_after--;
    return (int)syscall(SYS_fsync, fd);
}
#endif

static int read_host_file(const char *path, void **out, size_t *out_len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -errno;
    struct stat st;
    if (fstat(fd, &st) != 0) { int rc = -errno; close(fd); return rc; }
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(sz ? sz : 1);
    if (!buf) { close(fd); return -ENOMEM; }
    size_t done = 0;
    while (done < sz) {
        ssize_t n = read(fd, buf + done, sz - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { free(buf); close(fd); return -EIO; }
        done += (size_t)n;
    }
    close(fd);
    *out = buf;
    *out_len = sz;
    return 0;
}

static int write_super_with_crc(const char *img, const fs_super_t *sb_in) {
    fs_super_t sb = *sb_in;
    sb.checksum = crc32_calc(&sb, offsetof(fs_super_t, checksum));
    int fd = open(img, O_RDWR);
    if (fd < 0) return -errno;
    ssize_t w = pwrite(fd, &sb, sizeof sb, 0);
    int err = (w != (ssize_t)sizeof sb) ? -EIO : 0;
    close(fd);
    return err;
}

static void test_mount_truncated(void) {
    section("可靠性：截断或尺寸不匹配的镜像拒绝挂载");
    char img[600];
    img_path(img, sizeof img, "t_trunc.img");

    CHECK(fs_format(img, 128, 16) == 0, "格式化失败");
    CHECK(truncate(img, 100) == 0, "截断超级块失败");
    CHECK(fs_mount(img) < 0, "超级块截断应拒绝挂载");
    CHECK(fs_is_mounted() == 0, "失败后不应处于挂载状态");

    CHECK(fs_format(img, 128, 16) == 0, "重新格式化失败");
    CHECK(truncate(img, (off_t)(127u * FS_BLOCK_SIZE)) == 0, "截断尾部块失败");
    CHECK(fs_mount(img) == -EINVAL, "缺少块时应拒绝挂载");
    CHECK(fs_is_mounted() == 0, "失败后不应处于挂载状态");

    CHECK(fs_format(img, 128, 16) == 0, "重新格式化失败");
    CHECK(truncate(img, (off_t)(129u * FS_BLOCK_SIZE)) == 0, "扩展镜像失败");
    CHECK(fs_mount(img) == -EINVAL, "尺寸超出声明容量应拒绝挂载");
    CHECK(fs_is_mounted() == 0, "失败后不应处于挂载状态");
}

static void test_mount_bad_layout(void) {
    section("可靠性：CRC 正确但布局非法的超级块拒绝挂载");
    char img[600];
    img_path(img, sizeof img, "t_bad_sb.img");
    CHECK(fs_format(img, 128, 16) == 0, "格式化失败");

    fs_super_t orig;
    int fd = open(img, O_RDONLY);
    CHECK(fd >= 0 && pread(fd, &orig, sizeof orig, 0) == (ssize_t)sizeof orig, "读取原始超级块失败");
    if (fd >= 0) close(fd);

    /* 1. 区域重叠 */
    fs_super_t bad = orig;
    bad.block_bitmap_blk = bad.inode_bitmap_blk;
    CHECK(write_super_with_crc(img, &bad) == 0, "写入重叠超级块失败");
    CHECK(fs_mount(img) == -EINVAL && !fs_is_mounted(), "区域重叠应拒绝挂载");

    /* 2. 数据区越界 */
    bad = orig;
    bad.data_blk = bad.total_blocks;
    CHECK(write_super_with_crc(img, &bad) == 0, "写入越界超级块失败");
    CHECK(fs_mount(img) == -EINVAL && !fs_is_mounted(), "data_blk 越界应拒绝挂载");

    /* 3. inode 表容量不足 */
    bad = orig;
    bad.inode_table_blocks = 0;
    CHECK(write_super_with_crc(img, &bad) == 0, "写入空 inode 表超级块失败");
    CHECK(fs_mount(img) == -EINVAL && !fs_is_mounted(), "inode 表容量不足应拒绝挂载");

    /* 4. inode 数量与位图/表容量不匹配 */
    bad = orig;
    bad.inode_count = 64000;
    CHECK(write_super_with_crc(img, &bad) == 0, "写入过大 inode_count 失败");
    CHECK(fs_mount(img) == -EINVAL && !fs_is_mounted(), "位图容量不匹配应拒绝挂载");

    /* 5. 非法根 inode 编号 */
    bad = orig;
    bad.root_ino = 0;
    CHECK(write_super_with_crc(img, &bad) == 0, "写入 root_ino=0 失败");
    CHECK(fs_mount(img) == -EINVAL && !fs_is_mounted(), "root_ino=0 应拒绝挂载");
    bad.root_ino = 2;
    CHECK(write_super_with_crc(img, &bad) == 0, "写入 root_ino=2 失败");
    CHECK(fs_mount(img) == -EINVAL && !fs_is_mounted(), "root_ino=2 应拒绝挂载");

    /* 确认拒绝挂载期间未修改镜像上的超级块 */
    fs_super_t after;
    fd = open(img, O_RDONLY);
    CHECK(fd >= 0 && pread(fd, &after, sizeof after, 0) == (ssize_t)sizeof after, "回读超级块失败");
    if (fd >= 0) close(fd);
    CHECK(after.mount_count == orig.mount_count && after.clean == orig.clean,
          "非法镜像挂载失败后不应修改镜像");
}

static void test_format_validation_and_preserve(void) {
    section("可靠性：格式化参数预检查、溢出防护与保护已有镜像");
    char img[600];
    img_path(img, sizeof img, "t_preserve.img");

    CHECK(fs_format(NULL, 128, 16) == -EINVAL, "NULL 路径应返回 EINVAL");
    CHECK(fs_format(img, 63, 16) == -EINVAL, "总块数过小应返回 EINVAL");
    CHECK(fs_format(img, 128, 7) == -EINVAL, "inode 数过小应返回 EINVAL");
    CHECK(fs_format(img, 64, 2048) == -EINVAL, "元数据超出总块数应返回 EINVAL");
    CHECK(fs_format(img, 1000, 0x02000000u) == -EINVAL, "32 位乘法溢出参数应返回 EINVAL");
    CHECK(fs_format(img, 64, UINT32_MAX) == -EINVAL, "极端 inode_count 应返回 EINVAL");

    /* 创建有效镜像并写入数据，后续非法格式化不得覆盖 */
    CHECK(fs_format(img, 128, 16) == 0, "建立基线镜像失败");
    CHECK(fs_mount(img) == 0, "挂载基线镜像失败");
    const char *keep = "PRESERVED-CONTENT";
    CHECK(fs_write_atomic("/keep.txt", keep, strlen(keep)) == 0, "写入基线文件失败");
    CHECK(fs_unmount() == 0, "卸载基线镜像失败");

    void *raw_before = NULL;
    size_t sz_before = 0;
    CHECK(read_host_file(img, &raw_before, &sz_before) == 0, "读取镜像快照失败");
    uint32_t crc_before = crc32_calc(raw_before, sz_before);
    free(raw_before);

    CHECK(fs_format(img, 63, 16) == -EINVAL, "非法 total_blocks 应被拒绝");
    CHECK(fs_format(img, 128, 7) == -EINVAL, "非法 inode_count 应被拒绝");
    CHECK(fs_format(img, 64, 4096) == -EINVAL, "容量不足布局应被拒绝");
    CHECK(fs_format(img, 1000, 0x02000000u) == -EINVAL, "溢出 inode_count 应被拒绝");

    void *raw_after = NULL;
    size_t sz_after = 0;
    CHECK(read_host_file(img, &raw_after, &sz_after) == 0, "读取格式化后镜像失败");
    uint32_t crc_after = crc32_calc(raw_after, sz_after);
    free(raw_after);

    CHECK(sz_after == sz_before && crc_after == crc_before,
          "非法参数格式化不得截断或修改已有镜像");

    CHECK(fs_mount(img) == 0, "重新挂载原镜像失败");
    void *d = NULL;
    size_t n = 0;
    CHECK(fs_read_verified("/keep.txt", &d, &n) == 0 &&
          n == strlen(keep) && memcmp(d, keep, n) == 0,
          "原镜像文件内容应保持完整");
    free(d);
    CHECK(fs_unmount() == 0, "卸载失败");
}

static void test_premature_eof_read(void) {
    section("可靠性：底层提前 EOF 不得报告读取成功");
    char img[600];
    img_path(img, sizeof img, "t_eof.img");
    CHECK(fs_format(img, 128, 16) == 0, "格式化失败");
    CHECK(fs_mount(img) == 0, "挂载失败");
    CHECK(write_pattern("/eof.bin", 8192, 77) == 0, "写入测试文件失败");
    CHECK(fs_unmount() == 0, "卸载失败");

    /* 重新挂载以保证数据块不在缓存中 */
    CHECK(fs_mount(img) == 0, "重挂载失败");
    /* 128 块/16 inode: blk0=sb, blk1=ib, blk2=bb, blk3=it, blk4=root, blk5..=eof.bin */
    CHECK(truncate(img, (off_t)(5u * FS_BLOCK_SIZE + 512u)) == 0, "模拟中途截断失败");

    void *d = NULL;
    size_t n = 0;
    CHECK(fs_read_file("/eof.bin", &d, &n) == -EIO && d == NULL,
          "缓存未命中遇到提前 EOF 应返回 -EIO");

    CHECK(fs_cache_configure(0) == 0, "关闭缓存失败");
    CHECK(fs_read_file("/eof.bin", &d, &n) == -EIO && d == NULL,
          "无缓存遇到提前 EOF 应返回 -EIO");

    CHECK(fs_unmount() == 0, "卸载失败");
}

static void test_fsync_failure(void) {
    section("可靠性：模拟 fsync 失败与 EINTR 重试");
#ifdef __linux__
    char img[600], img2[600];
    img_path(img, sizeof img, "t_fsync.img");
    img_path(img2, sizeof img2, "t_fsync_fail.img");

    /* 1. EINTR 重试应正常成功 */
    g_fsync_eintr_count = 2;
    CHECK(fs_format(img, 128, 16) == 0 && g_fsync_eintr_count == 0,
          "fsync 遇 EINTR 应重试并成功");

    /* 2. fs_format 同步失败不得返回成功 */
    g_fsync_fail_errno = EIO;
    g_fsync_fail_after = 0;
    CHECK(fs_format(img2, 128, 16) == -EIO, "fs_format 同步失败应返回 -EIO");
    g_fsync_fail_after = -1;

    /* 3. fs_mount 同步失败应拒绝挂载并清理 */
    g_fsync_fail_after = 0;
    CHECK(fs_mount(img) == -EIO && !fs_is_mounted(), "fs_mount 同步失败应返回 -EIO 且未挂载");
    g_fsync_fail_after = -1;

    /* 4. fs_sync 同步失败应传播错误 */
    CHECK(fs_mount(img) == 0, "挂载失败");
    CHECK(fs_write_atomic("/good.bin", "GOOD", 4) == 0, "写入基线文件失败");
    g_fsync_fail_after = 0;
    CHECK(fs_sync() == -EIO, "fs_sync 同步失败应返回 -EIO");
    g_fsync_fail_after = -1;

    /* 5. fs_close / fs_write_atomic 同步失败不得发布残缺结果 */
    g_fsync_fail_after = 0;
    CHECK(fs_write_atomic("/good.bin", "BAD", 3) == -EIO, "fs_write_atomic 同步失败应返回 -EIO");
    g_fsync_fail_after = -1;
    CHECK(fs_exists("/good.bin.tmp") == 0, "失败后应清理临时文件");
    void *d = NULL;
    size_t n = 0;
    CHECK(fs_read_verified("/good.bin", &d, &n) == 0 && n == 4 && memcmp(d, "GOOD", 4) == 0,
          "提交同步失败不得覆盖原有效结果");
    free(d);

    /* 6. fs_unmount 在 clean=1 同步失败时应报错且尽力保持 clean=0 */
    g_fsync_fail_after = 1; /* 第一次 sync(元数据+clean=0)成功，第二次 sync(clean=1)失败 */
    CHECK(fs_unmount() == -EIO && !fs_is_mounted(), "fs_unmount 同步失败应返回 -EIO");
    g_fsync_fail_after = -1;

    fs_super_t sb;
    int fd = open(img, O_RDONLY);
    CHECK(fd >= 0 && pread(fd, &sb, sizeof sb, 0) == (ssize_t)sizeof sb, "读取超级块失败");
    if (fd >= 0) close(fd);
    CHECK(sb.clean == 0, "clean=1 同步失败后应尽力回退 clean=0");

    CHECK(fs_mount(img) == 0, "重挂载失败");
    CHECK(fs_unmount() == 0, "正常卸载失败");
#else
    printf("  [SKIP] 非 Linux 环境，跳过 fsync 符号拦截测试\n");
#endif
}

static void test_commit_incomplete_read(void) {
    section("可靠性：提交期间读取不完整不得接纳残缺结果");
    char img[600];
    img_path(img, sizeof img, "t_commit_eof.img");
    CHECK(fs_format(img, 128, 16) == 0, "格式化失败");
    CHECK(fs_mount(img) == 0, "挂载失败");

    fs_file_t *f = fs_open("/part.bin", FS_O_WRONLY | FS_O_CREAT | FS_O_COMMIT);
    CHECK(f != NULL, "打开提交文件失败");
    if (f) {
        uint8_t buf[4096];
        fill(buf, sizeof buf, 888);
        CHECK(fs_write(f, buf, sizeof buf) == (ssize_t)sizeof buf, "写入失败");
        CHECK(fs_cache_configure(0) == 0, "关闭缓存失败");
        CHECK(truncate(img, (off_t)(5u * FS_BLOCK_SIZE + 256u)) == 0, "截断数据块失败");

        errno = 0;
        CHECK(fs_close(f) == -1 && errno == EIO, "提交读取失败时 fs_close 应返回 -1/EIO");
    }

    fs_stat_t st;
    CHECK(fs_stat("/part.bin", &st) == 0 && st.commit_flag == 0,
          "读取失败后不得设置 commit_flag=1");
    void *d = NULL;
    size_t n = 0;
    CHECK(fs_read_verified("/part.bin", &d, &n) == -EIO && d == NULL,
          "残缺提交结果不得被 fs_read_verified 接纳");

    CHECK(fs_unmount() == 0, "卸载失败");
}

static void *n2_writer(void *arg) {
    const char *value = arg;
    for (int i = 0; i < 20; ++i) {
        if (fs_write_atomic("/same", value, 4)) return (void *)1;
        void *data = NULL; size_t len = 0;
        int rc = fs_read_verified("/same", &data, &len);
        int ok = !rc && len == 4 && (!memcmp(data, "AAAA", 4) || !memcmp(data, "BBBB", 4));
        free(data);
        if (!ok) return (void *)1;
    }
    return NULL;
}

static void test_n2_handles_commit(void) {
    section("N2: concurrent commit, empty files, handles and seek");
    char img[600]; img_path(img, sizeof img, "t_n2.img");
    CHECK(fs_format(img, 128, 32) == 0, "format");
    CHECK(fs_mount(img) == 0, "mount");
    CHECK(fs_write_atomic("/same", "AAAA", 4) == 0, "initial commit");
    pthread_t threads[2];
    int a = pthread_create(&threads[0], NULL, n2_writer, "AAAA");
    int b = pthread_create(&threads[1], NULL, n2_writer, "BBBB");
    CHECK(!a && !b, "create threads");
    void *result;
    if (!a) { pthread_join(threads[0], &result); CHECK(!result, "writer A"); }
    if (!b) { pthread_join(threads[1], &result); CHECK(!result, "writer B"); }
    CHECK(fs_write_atomic("/same", NULL, 0) == 0, "empty replacement");
    void *data = NULL; size_t len = 99;
    CHECK(fs_read_verified("/same", &data, &len) == 0 && len == 0, "empty CRC"); free(data);
    fs_file_t *f = fs_open("/same", FS_O_RDONLY);
    CHECK(f != NULL, "read open");
    if (f) {
        CHECK(fs_write(f, "x", 1) == -1 && errno == EBADF, "readonly write");
        CHECK(fs_seek(f, 0, 12345) == -1, "bad whence");
        CHECK(fs_seek(f, INT64_MAX, SEEK_CUR) == -1, "seek overflow");
        CHECK(fs_seek(f, -1, SEEK_SET) == -1, "negative seek");
        CHECK(fs_unlink("/same") == 0, "unlink open");
        CHECK(fs_write_file("/new", "x", 1) == 0, "reuse inode");
        CHECK(fs_read(f, &len, 1) == -1 && errno == EBADF, "stale read");
        CHECK(fs_close(f) == -1 && errno == EBADF, "stale close");
    }
    CHECK(fs_open("/new", FS_O_RDONLY | FS_O_TRUNC) == NULL, "readonly truncate");
    CHECK(fs_open("/new", 0) == NULL, "invalid mode");
    f = fs_open("/new", FS_O_WRONLY);
    CHECK(f != NULL, "write open");
    if (f) {
        CHECK(fs_read(f, &len, 1) == -1 && errno == EBADF, "writeonly read");
        CHECK(fs_unmount() == 0 && fs_mount(img) == 0, "remount");
        CHECK(fs_write(f, "y", 1) == -1 && errno == EBADF, "stale mount");
        CHECK(fs_close(f) == -1, "stale mount close");
    }
#ifdef __linux__
    /* Existing-target replacement: commit sync, old-inode detach sync, final sync.
     * Fail the third sync, after old resources have actually been reclaimed. */
    g_fsync_fail_after = 2;
    CHECK(fs_write_atomic("/new", "next", 4) == -EIO, "final sync failure");
    g_fsync_fail_after = -1;
    data = NULL; len = 0;
    CHECK(fs_read_verified("/new", &data, &len) == 0 && len == 4 && !memcmp(data, "next", 4), "published file retained"); free(data);
#endif
    CHECK(fs_write_atomic("/old", "old", 3) == 0, "old target");
    char *huge = calloc(1, 128 * FS_BLOCK_SIZE);
    CHECK(huge != NULL, "allocate ENOSPC input");
    if (huge) {
        CHECK(fs_write_atomic("/old", huge, 128 * FS_BLOCK_SIZE) == -ENOSPC, "ENOSPC propagation");
        free(huge);
        data = NULL; len = 0;
        CHECK(fs_read_verified("/old", &data, &len) == 0 && len == 3 && !memcmp(data, "old", 3), "ENOSPC preserves target"); free(data);
    }
#ifdef __linux__
    fs_space_t before, after;
    CHECK(fs_statfs(&before) == 0, "space before");
    g_pwrite_fail_after = 1; /* inode bitmap succeeds, initialization fails */
    CHECK(fs_create("/badinode") == -EIO, "inode initialization failure");
    g_pwrite_fail_after = -1;
    CHECK(fs_statfs(&after) == 0 && before.free_inodes == after.free_inodes, "inode rollback");
    f = fs_open("/blockfail", FS_O_CREAT | FS_O_WRONLY);
    CHECK(f != NULL, "block failure open");
    if (f) {
        CHECK(fs_statfs(&before) == 0, "block space before");
        g_pwrite_fail_after = 0;
        CHECK(fs_write(f, "x", 1) <= 0 && errno == EIO, "block clear failure");
        g_pwrite_fail_after = -1;
        CHECK(fs_statfs(&after) == 0 && before.free_blocks == after.free_blocks, "block rollback");
        CHECK(fs_close(f) == 0, "block failure close");
    }
#endif
    /* This 128-block/32-inode fixture fits its complete diagnostic report here. */
    char report[65536] = {0};
    int consistency = fs_check(0, report, sizeof report);
    CHECK(consistency == 0, "N2 consistency (rc=%d):\n%s", consistency, report);
    CHECK(fs_unmount() == 0, "unmount");
}

/* Keep the former injection point covered separately: a failed detach barrier
 * must not free blocks whose on-disk references are not durably removed. */
static void test_replacement_reclaim_sync_failure(void) {
#ifdef __linux__
    char img[600], report[65536] = {0};
    img_path(img, sizeof img, "t_reclaim_sync.img");
    CHECK(fs_format(img, 128, 32) == 0, "reclaim sync format");
    CHECK(fs_mount(img) == 0, "reclaim sync mount");
    CHECK(fs_write_atomic("/target", "old", 3) == 0, "reclaim sync old target");
    fs_space_t before, after;
    fs_stat_t old, published;
    CHECK(fs_statfs(&before) == 0 && fs_stat("/target", &old) == 0,
          "reclaim sync initial resources");
    g_fsync_fail_after = 1; /* Commit succeeds; old-inode detach sync fails persistently. */
    CHECK(fs_write_atomic("/target", "new", 3) == -EIO,
          "reclaim barrier failure must propagate");
    g_fsync_fail_after = -1;
    void *data = NULL; size_t len = 0;
    CHECK(fs_read_verified("/target", &data, &len) == 0 && len == 3 &&
          !memcmp(data, "new", 3), "reclaim failure preserves published content");
    free(data);
    CHECK(fs_stat("/target", &published) == 0 && published.ino != old.ino,
          "published file uses new inode");
    CHECK(fs_statfs(&after) == 0 && after.free_blocks + 1 == before.free_blocks &&
          after.free_inodes + 1 == before.free_inodes,
          "failed barrier retains old block and inode allocations");
    int errors = fs_check(0, report, sizeof report);
    CHECK(errors > 0 && strstr(report, "orphan inode retained") &&
          strstr(report, "orphan block"),
          "FSCK must diagnose retained resources (rc=%d):\n%s", errors, report);
    CHECK(fs_statfs(&after) == 0 && after.free_blocks + 1 == before.free_blocks &&
          after.free_inodes + 1 == before.free_inodes,
          "readonly FSCK must not reclaim uncertain resources");
    CHECK(fs_unmount() == 0, "reclaim sync unmount");
#endif
}

static void test_hotfix_boundaries(void) {
    char img[600]; img_path(img, sizeof img, "t_hotfix.img");
    CHECK(fs_format(img, 128, 32) == 0 && fs_mount(img) == 0, "hotfix mount");
    fs_file_t *f = fs_open("/range", FS_O_CREAT | FS_O_WRONLY);
    CHECK(f != NULL, "range open");
    if (f) {
        fs_space_t before, after;
        CHECK(fs_statfs(&before) == 0, "range space");
        CHECK(fs_seek(f, UINT32_MAX, SEEK_SET) == 0, "last offset");
        CHECK(fs_write(f, "x", 1) == -1 && errno == EFBIG, "size limit");
        CHECK(fs_seek(f, 1, SEEK_SET) == 0, "range seek");
        CHECK(fs_write(f, "x", SIZE_MAX) == -1 && errno == EFBIG, "length overflow");
        CHECK(fs_statfs(&after) == 0 && after.free_blocks == before.free_blocks, "no range allocation");
        CHECK(fs_close(f) == 0, "range close");
    }
    char component[30] = "/";
    memset(component + 1, 'a', 28); component[29] = 0;
    CHECK(fs_mkdir_p(component) == -ENAMETOOLONG, "long component");
    component[28] = 0;
    CHECK(fs_write_atomic(component, "ok", 2) == 0, "legal name boundary");
    component[28] = 'a';
    CHECK(fs_write_atomic(component, "bad", 3) == -ENAMETOOLONG, "no truncated overwrite");
    component[28] = 0;
    void *data = NULL; size_t len = 0;
    CHECK(fs_read_verified(component, &data, &len) == 0 && len == 2 && !memcmp(data, "ok", 2), "boundary preserved"); free(data);
    char path[600]; memset(path, '/', sizeof path - 2); path[598] = 'x'; path[599] = 0;
    CHECK(fs_mkdir_p(path) == -ENAMETOOLONG, "path capacity");
    CHECK(fs_write_atomic(path, "x", 1) == -ENAMETOOLONG, "temporary path capacity");
    CHECK(fs_unmount() == 0, "boundary unmount");
}

static void test_hotfix_io(void) {
#ifdef __linux__
    /* Single failures before new data references exist must restore allocation counts. */
    const uint32_t offsets[] = { FS_DIRECT, FS_DIRECT + FS_INDIRECT_PTRS,
                               FS_DIRECT + FS_INDIRECT_PTRS };
    const int failures[] = {2, 2, 5};
    for (int i = 0; i < 3; ++i) {
        char img[600]; img_path(img, sizeof img, "t_hotfix_io.img");
        CHECK(fs_format(img, 128, 32) == 0 && fs_mount(img) == 0, "IO mount");
        fs_file_t *f = fs_open("/index", FS_O_CREAT | FS_O_WRONLY);
        CHECK(f != NULL, "index open");
        if (f) {
            fs_space_t before, after;
            CHECK(fs_statfs(&before) == 0, "index space before");
            CHECK(fs_seek(f, (int64_t)offsets[i] * FS_BLOCK_SIZE, SEEK_SET) == 0, "index seek");
            g_pwrite_fail_after = failures[i];
            CHECK(fs_write(f, "x", 1) <= 0 && errno == EIO, "index allocation failure");
            g_pwrite_fail_after = -1;
            CHECK(fs_statfs(&after) == 0 && before.free_blocks == after.free_blocks && before.free_inodes == after.free_inodes, "index rollback counts");
            CHECK(fs_close(f) == 0, "index close");
        }
        char report[1024];
        CHECK(fs_check(0, report, sizeof report) == 0, "index consistency");
        CHECK(fs_write_file("/reclaim", "x", 1) == 0, "reclaim setup");
        g_pwrite_fail_after = 0;
        f = fs_open("/reclaim", FS_O_WRONLY | FS_O_TRUNC);
        CHECK(f == NULL && errno == EIO, "detach failure propagated");
        g_pwrite_fail_after = -1;
        if (f) fs_close(f);
        void *data = NULL; size_t len = 0;
        CHECK(fs_read_file("/reclaim", &data, &len) == 0 && len == 1, "detach failure keeps data"); free(data);
        CHECK(fs_unmount() == 0, "IO unmount");
    }
    for (int fault = 0; fault < 2; ++fault) {
        char img[600]; img_path(img, sizeof img, "t_index_io.img");
        CHECK(fs_format(img, 128, 32) == 0 && fs_mount(img) == 0, "index IO mount");
        fs_file_t *f = fs_open("/index", FS_O_CREAT | FS_O_WRONLY);
        CHECK(f != NULL, "index IO open");
        if (f) {
            CHECK(fs_cache_configure(0) == 0, "disable cache for index read");
            CHECK(fs_seek(f, (int64_t)FS_DIRECT * FS_BLOCK_SIZE, SEEK_SET) == 0, "index IO seek");
            fs_space_t before, after;
            CHECK(fs_statfs(&before) == 0, "index IO before");
            if (!fault) g_pread_fail_after = 1; /* inode read, then new index read */
            else g_pwrite_fail_after = 4; /* index publication */
            CHECK(fs_write(f, "x", 1) <= 0 && errno == EIO, "index IO error propagated");
            g_pread_fail_after = g_pwrite_fail_after = -1;
            CHECK(fs_statfs(&after) == 0 && after.free_inodes == before.free_inodes, "index IO inode count");
            if (!fault) CHECK(after.free_blocks == before.free_blocks, "index read rollback");
            else CHECK(after.free_blocks <= before.free_blocks, "uncertain reference retained");
            CHECK(fs_close(f) == 0, "index IO close");
        }
        CHECK(fs_unmount() == 0, "index IO unmount");
    }
    char img[600]; img_path(img, sizeof img, "t_cleanup_io.img");
    CHECK(fs_format(img, 128, 32) == 0 && fs_mount(img) == 0, "cleanup mount");
    CHECK(fs_write_atomic("/old", "old", 3) == 0, "cleanup old target");
    g_fsync_fail_after = 0;
    g_cleanup_write_failure = 1;
    CHECK(fs_write_atomic("/old", "new", 3) == -EIO, "original commit error");
    g_fsync_fail_after = g_pwrite_fail_after = -1;
    g_cleanup_write_failure = 0;
    void *data = NULL; size_t len = 0;
    CHECK(fs_read_verified("/old", &data, &len) == 0 && len == 3 && !memcmp(data, "old", 3), "cleanup keeps old target"); free(data);
    CHECK(fs_unmount() == 0, "cleanup unmount");
#endif
}

static void test_n3_inspect_export(void) {
    char img[600], backup[600], report[4096];
    img_path(img, sizeof img, "t_n3.img"); img_path(backup, sizeof backup, "t_n3_backup.img");
    CHECK(fs_format(img, 128, 32) == 0 && fs_mount(img) == 0, "N3 mount");
    CHECK(fs_write_atomic("/input", "image", 5) == 0, "N3 input");
    CHECK(fs_write_atomic("/params", "params", 6) == 0, "N3 parameters");
    CHECK(fs_write_atomic("/same", "AAAA", 4) == 0, "N3 result");
    CHECK(fs_export_image(img) == -EINVAL, "export self rejected");
    CHECK(fs_export_image(backup) == 0, "export image");
#ifdef __linux__
    void *old = NULL, *after = NULL; size_t oldlen = 0, afterlen = 0;
    CHECK(read_host_file(backup, &old, &oldlen) == 0, "old backup");
    g_pwrite_fail_after = 3; /* source bitmap/super writes, then target copy */
    CHECK(fs_export_image(backup) == -EIO, "export failure");
    g_pwrite_fail_after = -1;
    CHECK(read_host_file(backup, &after, &afterlen) == 0 && oldlen == afterlen && !memcmp(old, after, oldlen), "old backup preserved");
    free(old); free(after);
#endif
    pthread_t writer; int started = pthread_create(&writer, NULL, n2_writer, "BBBB");
    CHECK(started == 0, "export writer");
    CHECK(fs_export_image(backup) == 0, "concurrent export");
    if (!started) { void *result; pthread_join(writer, &result); CHECK(!result, "export writer result"); }
    CHECK(fs_unmount() == 0, "N3 unmount");
    void *before = NULL, *after_ro = NULL; size_t n = 0, m = 0;
    CHECK(read_host_file(backup, &before, &n) == 0, "snapshot dirty backup");
    CHECK(fs_mount_readonly(backup) == 0, "readonly mount");
    CHECK(fs_check(0, report, sizeof report) == 0, "readonly consistency: %s", report);
    CHECK(fs_write_file("/bad", "x", 1) == -EROFS, "readonly write");
    CHECK(fs_check(1, report, sizeof report) == -EROFS, "readonly repair");
    void *data = NULL; size_t len = 0;
    CHECK(fs_read_verified("/same", &data, &len) == 0 && len == 4 && (!memcmp(data, "AAAA", 4) || !memcmp(data, "BBBB", 4)), "export coherent version"); free(data);
    CHECK(fs_read_verified("/input", &data, &len) == 0 && len == 5 && !memcmp(data, "image", 5), "export input CRC"); free(data);
    CHECK(fs_read_verified("/params", &data, &len) == 0 && len == 6 && !memcmp(data, "params", 6), "export parameters CRC"); free(data);
#ifdef __linux__
    g_pread_fail_after = 0;
    CHECK(fs_check(0, report, sizeof report) == -EIO, "FSCK read failure");
    g_pread_fail_after = -1;
#endif
    CHECK(fs_unmount() == 0, "readonly unmount");
    CHECK(read_host_file(backup, &after_ro, &m) == 0 && n == m && !memcmp(before, after_ro, n), "readonly byte preservation");
    free(before); free(after_ro);
    /* Correct CRC but wrong counters, plus an unreferenced allocated block. */
    int fd = open(img, O_RDWR); fs_super_t sb;
    CHECK(fd >= 0, "corruption open");
    if (fd >= 0) {
        CHECK(pread(fd, &sb, sizeof sb, 0) == sizeof sb, "read super");
        uint8_t map[FS_BLOCK_SIZE];
        CHECK(pread(fd, map, sizeof map, (off_t)sb.block_bitmap_blk * FS_BLOCK_SIZE) == sizeof map, "read bitmap");
        map[(sb.total_blocks - 1) / 8] |= 1u << ((sb.total_blocks - 1) % 8);
        CHECK(pwrite(fd, map, sizeof map, (off_t)sb.block_bitmap_blk * FS_BLOCK_SIZE) == sizeof map, "orphan block fixture");
        fs_inode_t root;
        off_t rloc = (off_t)sb.inode_table_blk * FS_BLOCK_SIZE + FS_ROOT_INO * FS_INODE_SIZE;
        CHECK(pread(fd, &root, sizeof root, rloc) == sizeof root, "repair root fixture");
        fs_dirent_t dangling = { .ino = sb.inode_count, .name = "dangling" };
        CHECK(pwrite(fd, &dangling, sizeof dangling, (off_t)root.direct[0] * FS_BLOCK_SIZE + root.size) == sizeof dangling, "dangling fixture");
        root.size += sizeof dangling;
        CHECK(pwrite(fd, &root, sizeof root, rloc) == sizeof root, "dangling size");
        sb.free_blocks = 0; sb.checksum = crc32_calc(&sb, offsetof(fs_super_t, checksum));
        CHECK(pwrite(fd, &sb, sizeof sb, 0) == sizeof sb, "counter fixture"); close(fd);
    }
    CHECK(fs_mount_check(img) == 0, "repair inspection mount");
    CHECK(fs_check(0, report, sizeof report) > 0, "detect orphan and count");
#ifdef __linux__
    g_pwrite_fail_after = 0;
    CHECK(fs_check(1, report, sizeof report) == -EIO, "repair write failure");
    g_pwrite_fail_after = -1;
    g_fsync_fail_after = 0;
    CHECK(fs_check(1, report, sizeof report) == -EIO, "repair sync failure");
    g_fsync_fail_after = -1;
#endif
    CHECK(fs_check(1, report, sizeof report) == 0, "repair and rescan: %s", report);
    CHECK(fs_check(1, report, sizeof report) == 0, "repair idempotence");
    CHECK(fs_unmount() == 0, "repair unmount");
}

static void test_n3_corruption(void) {
    for (int kind = 0; kind < 8; ++kind) {
        char img[600], report[4096]; img_path(img, sizeof img, "t_n3_corrupt.img");
        CHECK(fs_format(img, 128, 32) == 0 && fs_mount(img) == 0, "corrupt setup");
        CHECK(fs_write_file("/file", "payload", 7) == 0, "corrupt file");
        fs_stat_t st; CHECK(fs_stat("/file", &st) == 0, "corrupt stat");
        CHECK(fs_unmount() == 0, "corrupt setup unmount");
        int fd = open(img, O_RDWR); fs_super_t sb; fs_inode_t node, root;
        CHECK(fd >= 0, "fixture open");
        if (fd < 0) continue;
        CHECK(pread(fd, &sb, sizeof sb, 0) == sizeof sb, "fixture super");
        off_t loc = (off_t)sb.inode_table_blk * FS_BLOCK_SIZE + st.ino * FS_INODE_SIZE;
        off_t rloc = (off_t)sb.inode_table_blk * FS_BLOCK_SIZE + FS_ROOT_INO * FS_INODE_SIZE;
        CHECK(pread(fd, &node, sizeof node, loc) == sizeof node && pread(fd, &root, sizeof root, rloc) == sizeof root, "fixture inodes");
        if (kind == 0) node.direct[0] = sb.total_blocks;
        if (kind == 1) node.indirect = 1;
        if (kind == 2) node.dindirect = sb.total_blocks;
        if (kind == 3) node.indirect = root.direct[0]; /* index aliases directory data */
        if (kind == 4) {
            uint8_t map[FS_BLOCK_SIZE];
            CHECK(pread(fd, map, sizeof map, (off_t)sb.block_bitmap_blk * FS_BLOCK_SIZE) == sizeof map, "fixture bitmap");
            map[node.direct[0] / 8] &= ~(1u << (node.direct[0] % 8));
            CHECK(pwrite(fd, map, sizeof map, (off_t)sb.block_bitmap_blk * FS_BLOCK_SIZE) == sizeof map, "unallocated reference");
        }
        if (kind >= 5) {
            fs_dirent_t de = {0};
            if (kind == 6) { de.ino = sb.inode_count; strcpy(de.name, "dangling"); }
            if (kind == 7) { de.ino = FS_ROOT_INO; strcpy(de.name, "cycle"); }
            CHECK(pwrite(fd, &de, sizeof de, (off_t)root.direct[0] * FS_BLOCK_SIZE + 2 * FS_DIRENT_SIZE) == sizeof de, "directory corruption");
        }
        CHECK(pwrite(fd, &node, sizeof node, loc) == sizeof node, "inode corruption"); close(fd);
        CHECK(fs_mount_readonly(img) == 0, "corrupt readonly mount");
        CHECK(fs_check(0, report, sizeof report) > 0, "detect corruption %d: %s", kind, report);
        CHECK(fs_unmount() == 0, "corrupt readonly unmount");
    }
#ifdef __linux__
    char img[600], report[4096]; img_path(img, sizeof img, "t_n3_scan_io.img");
    CHECK(fs_format(img, 128, 32) == 0 && fs_mount(img) == 0, "scan failure setup");
    fs_file_t *f = fs_open("/indirect", FS_O_CREAT | FS_O_WRONLY);
    CHECK(f != NULL, "scan indirect open");
    if (f) {
        CHECK(fs_seek(f, FS_DIRECT * FS_BLOCK_SIZE, SEEK_SET) == 0 && fs_write(f, "x", 1) == 1, "scan indirect write");
        CHECK(fs_close(f) == 0, "scan indirect close");
    }
    CHECK(fs_unmount() == 0 && fs_mount_check(img) == 0, "scan check mount");
    void *before = NULL, *after = NULL; size_t n = 0, m = 0;
    CHECK(read_host_file(img, &before, &n) == 0, "scan snapshot");
    /* super, two bitmaps, inode table, then indirect index (cached inode table). */
    g_pread_fail_after = 4;
    CHECK(fs_check(1, report, sizeof report) == -EIO, "index read failure aborts repair");
    g_pread_fail_after = -1;
    CHECK(read_host_file(img, &after, &m) == 0 && n == m && !memcmp(before, after, n), "incomplete scan never frees data");
    free(before); free(after);
    CHECK(fs_check(0, report, sizeof report) == 0, "sparse file remains consistent");
    CHECK(fs_unmount() == 0, "scan check unmount");
#endif
}

static void test_cache_exact(void) {
    char img[600]; img_path(img, sizeof img, "t_cache_raw.img");
    CHECK(!fs_is_mounted(), "raw cache requires unmounted FS");
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0, "raw image open"); if (fd < 0) return;
    CHECK(ftruncate(fd, (off_t)2050 * FS_BLOCK_SIZE) == 0, "raw image size");
    uint8_t buf[FS_BLOCK_SIZE], expected[FS_BLOCK_SIZE];
    for (unsigned i = 1; i <= 5; ++i) {
        fill(buf, sizeof buf, i);
        CHECK(pwrite(fd, buf, sizeof buf, (off_t)i * FS_BLOCK_SIZE) == sizeof buf, "raw seed");
    }
    bc_set_fd(fd); CHECK(bc_init(3) == 0, "raw init");
    const uint32_t seq[] = {1,2,3,1,4,2,1,5};
    const uint32_t order[][3] = {{1,0,0},{2,1,0},{3,2,1},{1,3,2},{4,1,3},{2,4,1},{1,2,4},{5,1,2}};
    for (unsigned i = 0; i < 8; ++i) {
        fill(expected, sizeof expected, seq[i]);
        CHECK(bc_read_kind(seq[i], buf, BC_DATA) == 0 && !memcmp(buf, expected, sizeof buf), "LRU content step %u", i);
        uint32_t actual[3]; size_t count = i < 2 ? i + 1 : 3;
        CHECK(bc_order(actual, 3) == count && !memcmp(actual, order[i], count * sizeof(uint32_t)), "LRU order step %u", i);
    }
    fs_cache_stats_t st; bc_get_stats(&st);
    CHECK(st.accesses == 8 && st.hits == 2 && st.misses == 6 && st.evictions == 3 && st.backend_reads == 6, "exact 25 percent LRU");
    CHECK(st.class_reads[BC_DATA] == 8 && st.class_hits[BC_DATA] == 2, "data classification");
    bc_reset_stats(); CHECK(bc_read(5, buf) == 0, "reset preserves warm cache");
    bc_get_stats(&st); CHECK(st.hits == 1 && st.backend_reads == 0, "warm reset count");
    CHECK(bc_resize(1) == 0, "shrink"); uint32_t blocks[4];
    CHECK(bc_order(blocks, 4) == 1 && blocks[0] == 5, "shrink keeps MRU");
    CHECK(bc_read(1, buf) == 0 && bc_order(blocks, 4) == 1 && blocks[0] == 1, "capacity one eviction");
    CHECK(bc_resize(4) == 0, "grow");
    CHECK(bc_read(1025, buf) == 0 && bc_read(2049, buf) == 0, "hash collision insertion");
    bc_invalidate(1025);
    CHECK(bc_read(1, buf) == 0 && bc_read(2049, buf) == 0, "collision deletion preserves neighbours");
    memset(expected, 0x7a, sizeof expected);
    CHECK(bc_write(1, expected) == 0 && bc_read(1, buf) == 0 && !memcmp(buf, expected, sizeof buf), "write through content");
#ifdef __linux__
    g_pwrite_fail_after = 0;
    CHECK(bc_write(1, buf) == -EIO, "failed write");
    CHECK(bc_order(blocks, 4) == 1 && blocks[0] == 2049, "failed write invalidation");
    CHECK(bc_read(1, buf) == 0, "reload write failure");
    memset(expected, 0x31, sizeof expected); g_pwrite_partial_fail = 1;
    CHECK(bc_write(1, expected) == -EIO, "partial write failure");
    CHECK(bc_read(1, buf) == 0 && !memcmp(buf, expected, sizeof buf / 2) && buf[sizeof buf - 1] == 0x7a, "partial write reloads backend");
    bc_invalidate(2); g_pread_fail_after = 0;
    CHECK(bc_read(2, buf) == -EIO, "backend read error");
    bc_get_stats(&st); CHECK(st.write_errors == 2 && st.read_errors == 1 && st.backend_writes == st.writes, "error statistics");
#endif
    bc_get_stats(&st); uint64_t evictions = st.evictions;
    bc_invalidate_all(); bc_get_stats(&st);
    CHECK(st.used == 0 && st.capacity == 4 && st.evictions == evictions, "clear not eviction");
    CHECK(bc_resize(0) == 0 && bc_read(1, buf) == 0 && bc_read(1, buf) == 0, "disabled cache");
    bc_get_stats(&st); CHECK(st.used == 0, "disabled no entries");
    CHECK(bc_resize(1) == 0 && bc_read(1, buf) == 0, "reenable cache");
    bc_get_stats(&st);
    CHECK(st.accesses == st.hits + st.misses + st.writes && st.class_reads[0] + st.class_reads[1] + st.class_reads[2] == st.hits + st.misses, "stats reconciliation");
    bc_shutdown(); bc_set_fd(-1); CHECK(close(fd) == 0, "raw close");
}

static void test_cache_image_switch(void) {
    char images[2][600];
    img_path(images[0], sizeof images[0], "t_cache_switch_a.img");
    img_path(images[1], sizeof images[1], "t_cache_switch_b.img");
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(fs_format(images[i], 64, 16) == 0 && fs_mount(images[i]) == 0, "cache switch prepare");
        CHECK(fs_write_file("/value", i ? "BBBB" : "AAAA", 4) == 0, "cache switch write");
        CHECK(fs_unmount() == 0, "cache switch initial unmount");
    }
    for (unsigned i = 0; i < 4; ++i) {
        unsigned which = i % 2;
        CHECK(fs_mount(images[which]) == 0, "cache switch mount");
        void *data = NULL; size_t len = 0;
        CHECK(fs_read_file("/value", &data, &len) == 0 && len == 4 && !memcmp(data, which ? "BBBB" : "AAAA", 4), "no stale blocks across images");
        free(data);
        CHECK(fs_unmount() == 0, "cache switch unmount");
    }
}

static void test_inspect_cache(void) {
    char img[600]; img_path(img, sizeof img, "t_inspect_raw.img");
    CHECK(!fs_is_mounted(), "inspect raw requires unmounted FS");
    int fd = open(img, O_CREAT | O_TRUNC | O_RDWR, 0600);
    CHECK(fd >= 0, "inspect raw open"); if (fd < 0) return;
    uint8_t a[FS_BLOCK_SIZE], b[FS_BLOCK_SIZE], got[FS_BLOCK_SIZE];
    fill(a, sizeof a, 51); fill(b, sizeof b, 52);
    CHECK(pwrite(fd, a, sizeof a, 0) == sizeof a && pwrite(fd, b, sizeof b, FS_BLOCK_SIZE) == sizeof b, "inspect raw seed");
    bc_set_fd(fd); CHECK(bc_init(2) == 0 && bc_read(0, got) == 0, "inspect cache warmup");
    fs_cache_stats_t before = {0}, after = {0};
    uint32_t order_before[2] = {0}, order_after[2] = {0};
    size_t used = bc_order(order_before, 2);
    bc_get_stats(&before);
#ifdef __linux__
    g_pread_fail_after = 0; /* A hit must not enter the backend. */
#endif
    CHECK(bc_inspect_read(0, got) == 0 && !memcmp(got, a, sizeof got), "inspect cached content");
#ifdef __linux__
    CHECK(g_pread_fail_after == 0, "inspect hit avoids backend"); g_pread_fail_after = -1;
#endif
    CHECK(bc_inspect_read(1, got) == 0 && !memcmp(got, b, sizeof got), "inspect uncached content");
    CHECK(bc_inspect_read(2, got) == -EIO, "inspect EOF propagated");
#ifdef __linux__
    g_pread_fail_after = 0;
    CHECK(bc_inspect_read(1, got) == -EIO, "inspect backend error propagated");
    g_pread_fail_after = -1;
#endif
    bc_get_stats(&after);
    CHECK(!memcmp(&before, &after, sizeof before), "inspect success/failure preserve all stats");
    CHECK(bc_order(order_after, 2) == used && !memcmp(order_before, order_after, used * sizeof(uint32_t)), "inspect preserves LRU and does not insert");
    CHECK(bc_read(1, got) == 0, "inspect second cache entry");
    bc_get_stats(&before); used = bc_order(order_before, 2);
    CHECK(bc_inspect_read(0, got) == 0, "inspect LRU hit");
    bc_get_stats(&after);
    CHECK(!memcmp(&before, &after, sizeof before) && bc_order(order_after, 2) == used && !memcmp(order_before, order_after, used * sizeof(uint32_t)), "inspect does not promote LRU");
    CHECK(bc_resize(0) == 0, "inspect disabled cache"); bc_get_stats(&before);
    CHECK(bc_inspect_read(1, got) == 0 && !memcmp(got, b, sizeof got), "inspect without cache");
    bc_get_stats(&after);
    CHECK(!memcmp(&before, &after, sizeof before) && bc_order(NULL, 0) == 0, "disabled inspect unchanged");
    bc_shutdown(); bc_set_fd(-1); CHECK(close(fd) == 0, "inspect raw close");
}

static void *inspect_business(void *unused) {
    (void)unused;
    for (unsigned i = 0; i < 40; ++i) {
        if (fs_write_file("/inspect_work", "work", 4) || fs_unlink("/inspect_work")) return (void *)1;
    }
    return NULL;
}

static void test_inspect_snapshots(void) {
    char img[600]; img_path(img, sizeof img, "t_inspect.img");
    fs_layout_snapshot_t layout, changed;
    fs_range_snapshot_t blocks, inodes;
    uint8_t states[FS_INSPECT_MAX_ITEMS], inode_states[64], baseline[256];
    CHECK(fs_inspect_layout(&layout) == -ENODEV, "unmounted layout");
    CHECK(fs_inspect_block_range(0, 1, states, sizeof states, &blocks) == -ENODEV &&
          fs_inspect_inode_range(0, 1, states, sizeof states, &inodes) == -ENODEV, "unmounted ranges");
    CHECK(fs_format(img, 256, 64) == 0 && fs_mount(img) == 0, "inspect mount");
    CHECK(fs_inspect_layout(&layout) == 0, "inspect layout");
    fs_space_t space; CHECK(fs_statfs(&space) == 0, "inspect statfs");
    CHECK(layout.magic == FS_MAGIC && layout.version == FS_VERSION && layout.block_size == FS_BLOCK_SIZE && layout.inode_size == FS_INODE_SIZE && layout.total_blocks == 256 && layout.inode_count == 64 && layout.root_ino == FS_ROOT_INO && layout.mount_generation != 0, "layout constants and actual capacity");
    CHECK(layout.free_blocks == space.free_blocks && layout.free_inodes == space.free_inodes, "layout live counts");
    int fd = open(img, O_RDONLY); fs_super_t sb;
    CHECK(fd >= 0, "inspect actual layout open");
    if (fd >= 0) {
        CHECK(pread(fd, &sb, sizeof sb, 0) == sizeof sb, "inspect actual superblock"); close(fd);
        CHECK(layout.superblock.start_block == 0 && layout.superblock.block_count == 1 &&
              layout.inode_bitmap.start_block == sb.inode_bitmap_blk && layout.inode_bitmap.block_count == sb.inode_bitmap_blocks &&
              layout.block_bitmap.start_block == sb.block_bitmap_blk && layout.block_bitmap.block_count == sb.block_bitmap_blocks &&
              layout.inode_table.start_block == sb.inode_table_blk && layout.inode_table.block_count == sb.inode_table_blocks &&
              layout.data.start_block == sb.data_blk && layout.data.block_count == sb.total_blocks - sb.data_blk, "five regions match disk");
    }
    fs_layout_region_t regions[] = {layout.superblock, layout.inode_bitmap, layout.block_bitmap, layout.inode_table, layout.data};
    uint64_t end = 0; int valid = 1;
    for (unsigned i = 0; i < 5; ++i) { if (regions[i].start_block != end || !regions[i].block_count) valid = 0; end += regions[i].block_count; }
    CHECK(valid && end == layout.total_blocks, "layout boundaries");
    fs_cache_stats_t before = {0}, after = {0};
    uint32_t qbefore[64], qafter[64];
    CHECK(fs_cache_get_stats(&before) == 0, "inspect initial stats"); size_t qn = bc_order(qbefore, 64);
    CHECK(fs_inspect_layout(&changed) == 0 && fs_inspect_block_range(0, 256, states, sizeof states, &blocks) == 0 && fs_inspect_inode_range(0, 64, inode_states, sizeof inode_states, &inodes) == 0, "initial range snapshots");
    memcpy(baseline, states, sizeof baseline);
    CHECK(blocks.count == 256 && blocks.allocated_count + blocks.free_count == 256 && blocks.free_count == layout.free_blocks && blocks.mount_generation == layout.mount_generation && inodes.free_count == layout.free_inodes && inodes.allocated_count == 2 && inode_states[0] == 1 && inode_states[FS_ROOT_INO] == 1, "real reserved states and counts");
    valid = 1; for (uint32_t i = 0; i <= layout.data.start_block; ++i) if (states[i] != 1) valid = 0;
    CHECK(valid, "metadata and root data block allocated");
    CHECK(fs_inspect_block_range(255, 1, states, sizeof states, &blocks) == 0 && states[0] == 0 && fs_inspect_inode_range(63, 1, states, sizeof states, &inodes) == 0 && states[0] == 0, "last valid entries");
    CHECK(fs_inspect_layout(NULL) == -EINVAL, "null layout");
    CHECK(fs_inspect_inode_range(64, 1, states, sizeof states, &inodes) == -EINVAL &&
          fs_inspect_inode_range(63, 2, states, sizeof states, &inodes) == -EINVAL &&
          fs_inspect_block_range(255, 2, states, sizeof states, &blocks) == -EINVAL, "exact end overflow");
    fs_range_snapshot_t sentinel = { .mount_generation = 99, .start = 7, .count = 8, .allocated_count = 3, .free_count = 5 };
    blocks = sentinel; states[0] = 0x5a;
    CHECK(fs_inspect_block_range(UINT32_MAX, 2, states, sizeof states, &blocks) == -EINVAL &&
          states[0] == 0x5a && blocks.mount_generation == 99 && blocks.start == 7 && blocks.count == 8 &&
          blocks.allocated_count == 3 && blocks.free_count == 5, "invalid query leaves outputs unchanged");
    const uint32_t starts[] = {256, UINT32_MAX, 255, 0, 0};
    const uint32_t counts[] = {1, 2, UINT32_MAX, 0, FS_INSPECT_MAX_ITEMS + 1};
    for (unsigned i = 0; i < 5; ++i) {
        CHECK(fs_inspect_block_range(starts[i], counts[i], states, sizeof states, &blocks) == -EINVAL && fs_inspect_inode_range(starts[i], counts[i], states, sizeof states, &inodes) == -EINVAL, "invalid range case %u", i);
    }
    CHECK(fs_inspect_block_range(0, 1, NULL, 1, &blocks) == -EINVAL && fs_inspect_inode_range(0, 1, NULL, 1, &inodes) == -EINVAL, "null state buffers");
    CHECK(fs_inspect_block_range(0, 2, states, 1, &blocks) == -EINVAL && fs_inspect_inode_range(0, 2, states, 1, &inodes) == -EINVAL, "short buffers");
    CHECK(fs_inspect_block_range(0, 1, states, 1, NULL) == -EINVAL && fs_inspect_inode_range(0, 1, states, 1, NULL) == -EINVAL, "null range results");
    CHECK(fs_cache_get_stats(&after) == 0 && !memcmp(&before, &after, sizeof before) && bc_order(qafter, 64) == qn && !memcmp(qbefore, qafter, qn * sizeof(uint32_t)), "all snapshot queries preserve cache and stats");
    CHECK(fs_write_file("/inspect_file", "test", 4) == 0, "inspect allocate file");
    fs_stat_t file; CHECK(fs_stat("/inspect_file", &file) == 0, "inspect file inode");
    CHECK(fs_inspect_layout(&changed) == 0 && changed.free_blocks + 1 == layout.free_blocks && changed.free_inodes + 1 == layout.free_inodes, "allocation live counts");
    CHECK(fs_inspect_block_range(0, 256, states, sizeof states, &blocks) == 0 && blocks.free_count == changed.free_blocks && fs_inspect_inode_range(file.ino, 1, inode_states, sizeof inode_states, &inodes) == 0 && inode_states[0] == 1, "allocation bitmap states");
    unsigned newly_allocated = 0; for (unsigned i = 0; i < 256; ++i) newly_allocated += states[i] && !baseline[i];
    CHECK(newly_allocated == 1, "one actual block allocated");
    CHECK(fs_unlink("/inspect_file") == 0, "inspect delete file");
    CHECK(fs_inspect_block_range(0, 256, states, sizeof states, &blocks) == 0 && !memcmp(states, baseline, sizeof baseline) && fs_inspect_inode_range(file.ino, 1, inode_states, sizeof inode_states, &inodes) == 0 && inode_states[0] == 0, "deletion bitmap restored");
    CHECK(fs_inspect_layout(&changed) == 0 && changed.free_blocks == layout.free_blocks && changed.free_inodes == layout.free_inodes, "deletion counts restored");
    pthread_t worker; int started = pthread_create(&worker, NULL, inspect_business, NULL);
    CHECK(started == 0, "inspect concurrent worker");
    int bad = 0;
    for (unsigned i = 0; i < 100; ++i) {
        if (fs_inspect_layout(&changed) || changed.free_blocks > changed.data.block_count || changed.free_inodes > changed.inode_count || changed.mount_generation != layout.mount_generation) bad++;
        if (fs_inspect_block_range(0, 256, states, sizeof states, &blocks)) bad++;
        else { unsigned used = 0; for (unsigned j = 0; j < 256; ++j) { used += states[j]; if (states[j] > 1) bad++; } if (used != blocks.allocated_count || used + blocks.free_count != 256) bad++; }
        if (fs_inspect_inode_range(0, 64, inode_states, sizeof inode_states, &inodes) || inodes.allocated_count + inodes.free_count != 64) bad++;
    }
    if (!started) { void *result; pthread_join(worker, &result); CHECK(!result, "inspect worker result"); }
    CHECK(bad == 0, "concurrent snapshot internal consistency");
    char report[4096]; CHECK(fs_check(0, report, sizeof report) == 0, "inspect final consistency: %s", report);
    CHECK(fs_unmount() == 0 && fs_inspect_layout(&changed) == -ENODEV, "inspect after unmount");
    CHECK(fs_format(img, 8192, 128) == 0 && fs_mount(img) == 0, "inspect different layout remount");
    CHECK(fs_inspect_layout(&changed) == 0 && changed.mount_generation != layout.mount_generation && changed.total_blocks == 8192 && changed.inode_count == 128, "new generation and actual layout");
    CHECK(fs_inspect_block_range(0, FS_INSPECT_MAX_ITEMS, states, sizeof states, &blocks) == 0 && blocks.count == FS_INSPECT_MAX_ITEMS, "maximum allowed query");
    CHECK(fs_unmount() == 0, "inspect final unmount");
}

static void test_inspect_buckets(void) {
    char img[600]; img_path(img,sizeof img,"t_buckets.img");
    CHECK(fs_format(img,8192,128)==0 && fs_mount(img)==0,"bucket mount");
    fs_bitmap_bucket_t items[512]; fs_bucket_snapshot_t snap;
    uint8_t states[4096]; fs_range_snapshot_t detail;
    fs_cache_stats_t before={0},after={0}; uint32_t q1[64],q2[64];
    fs_cache_get_stats(&before); size_t qn=bc_order(q1,64);
    for (int ino=0;ino<2;++ino) {
        uint32_t count=ino?128:4096;
        CHECK((ino?fs_inspect_inode_range(0,count,states,sizeof states,&detail):fs_inspect_block_range(0,count,states,sizeof states,&detail))==0,"bucket detail reference");
        CHECK((ino?fs_inspect_inode_buckets(0,count,7,items,512,&snap):fs_inspect_block_buckets(0,count,7,items,512,&snap))==0,"bucket query");
        uint32_t next=0,allocated=0; int good=1;
        for(uint32_t i=0;i<snap.bucket_count;++i) {
            unsigned n=0; for(uint32_t j=0;j<items[i].count;++j)n+=states[items[i].start+j];
            if(items[i].start!=next || items[i].allocated_count!=n || n+items[i].free_count!=items[i].count)good=0;
            next+=items[i].count; allocated+=n;
        }
        CHECK(good && next==count && allocated==detail.allocated_count && snap.allocated_count==allocated,"bucket exact coverage and counts");
    }
    CHECK(fs_inspect_block_buckets(1,10,3,items,512,&snap)==0 && snap.bucket_count==3 && items[2].count==2,"short last bucket nonzero start");
    CHECK(fs_inspect_block_buckets(8191,1,1,items,512,&snap)==0 && snap.free_count==1,"last block free");
    CHECK(fs_inspect_inode_buckets(0,2,1,items,512,&snap)==0 && snap.allocated_count==2,"reserved inodes allocated");
    CHECK(fs_inspect_block_buckets(0,8192,512,items,512,&snap)==0 && snap.bucket_count==512,"large aggregation");
    fs_bucket_snapshot_t saved=snap; fs_bitmap_bucket_t first=items[0];
    CHECK(fs_inspect_block_buckets(UINT32_MAX,2,1,items,512,&snap)==-EINVAL && snap.count==saved.count && items[0].count==first.count,"overflow leaves output unchanged");
    CHECK(fs_inspect_block_buckets(0,1048577,1,items,512,&snap)==-EINVAL && fs_inspect_block_buckets(0,1,513,items,512,&snap)==-EINVAL && fs_inspect_block_buckets(0,2,2,items,1,&snap)==-EINVAL,"bucket bounds");
    CHECK(fs_inspect_inode_buckets(127,2,1,items,512,&snap)==-EINVAL && fs_inspect_inode_buckets(0,0,1,items,512,&snap)==-EINVAL && fs_inspect_inode_buckets(0,1,0,items,512,&snap)==-EINVAL,"inode bucket bounds");
    CHECK(fs_inspect_block_buckets(0,1,1,NULL,512,&snap)==-EINVAL && fs_inspect_inode_buckets(0,1,1,items,512,NULL)==-EINVAL,"null bucket outputs");
    fs_cache_get_stats(&after);
    CHECK(!memcmp(&before,&after,sizeof before) && bc_order(q2,64)==qn && !memcmp(q1,q2,qn*sizeof(uint32_t)),"buckets preserve cache");
    CHECK(fs_inspect_block_buckets(0,8192,1,items,512,&snap)==0,"bucket allocation baseline"); uint32_t used=snap.allocated_count;
    CHECK(fs_write_file("/bucket","x",1)==0 && fs_inspect_block_buckets(0,8192,1,items,512,&snap)==0 && snap.allocated_count==used+1,"bucket allocation change");
    CHECK(fs_unlink("/bucket")==0 && fs_inspect_block_buckets(0,8192,1,items,512,&snap)==0 && snap.allocated_count==used,"bucket allocation restored");
    pthread_t worker; int started=pthread_create(&worker,NULL,inspect_business,NULL); CHECK(!started,"bucket concurrent worker");
    int bad=0;
    for(unsigned i=0;i<100;++i) {
        if(fs_inspect_block_buckets(0,8192,128,items,512,&snap)) {bad++;continue;}
        uint32_t n=0,a=0;
        for(uint32_t j=0;j<snap.bucket_count;++j){if(items[j].start!=n || items[j].allocated_count+items[j].free_count!=items[j].count)bad++;n+=items[j].count;a+=items[j].allocated_count;}
        if(n!=8192 || a!=snap.allocated_count || a+snap.free_count!=8192)bad++;
        if(fs_inspect_inode_buckets(0,128,17,items,512,&snap) || snap.allocated_count+snap.free_count!=128)bad++;
    }
    if(!started){void *result;pthread_join(worker,&result);CHECK(!result,"bucket worker result");}
    CHECK(!bad,"concurrent bucket consistency");
    char report[4096]; CHECK(fs_check(0,report,sizeof report)==0,"bucket fsck: %s",report);
    CHECK(fs_unmount()==0,"bucket unmount");
}

static void test_format_cursor_isolation(void) {
    char a[600], b[600]; img_path(a,sizeof a,"t_cursor_a.img"); img_path(b,sizeof b,"t_cursor_b.img");
    CHECK(fs_format(a,256,64)==0 && fs_mount(a)==0,"cursor A setup");
    CHECK(write_pattern("/advance",16*FS_BLOCK_SIZE,813)==0,"advance cursor through real allocation");
    fs_stat_t st; CHECK(fs_stat("/advance",&st)==0,"cursor file stat");
    int fd=open(a,O_RDONLY); fs_super_t sb={0}; fs_inode_t node={0};
    CHECK(fd>=0,"cursor A open");
    uint32_t last=0;
    if(fd>=0) {
        CHECK(pread(fd,&sb,sizeof sb,0)==sizeof sb,"cursor A super");
        CHECK(pread(fd,&node,sizeof node,(off_t)sb.inode_table_blk*FS_BLOCK_SIZE+(off_t)st.ino*FS_INODE_SIZE)==sizeof node,"cursor A inode");
        uint32_t ptrs[FS_INDIRECT_PTRS]={0};
        CHECK(pread(fd,ptrs,sizeof ptrs,(off_t)node.indirect*FS_BLOCK_SIZE)==sizeof ptrs,"cursor A index");
        last=ptrs[3]; close(fd);
    }
    CHECK(last>sb.data_blk && last+1<256,"old cursor remains inside same-size B data region");
    CHECK(fs_unmount()==0 && fs_format(b,256,64)==0,"format B after advancing A");
    fd=open(b,O_RDONLY); fs_inode_t root={0};
    CHECK(fd>=0,"cursor B open");
    if(fd>=0) {
        CHECK(pread(fd,&sb,sizeof sb,0)==sizeof sb,"cursor B super");
        CHECK(pread(fd,&root,sizeof root,(off_t)sb.inode_table_blk*FS_BLOCK_SIZE+FS_ROOT_INO*FS_INODE_SIZE)==sizeof root,"cursor B root");close(fd);
    }
    CHECK(root.direct[0]==sb.data_blk,"new root must start at new data region");
    CHECK(fs_mount(b)==0,"cursor B mount");
    uint8_t states[256]; fs_range_snapshot_t range; fs_layout_snapshot_t layout;
    CHECK(fs_inspect_block_range(0,256,states,sizeof states,&range)==0 && fs_inspect_layout(&layout)==0,"cursor B snapshots");
    int valid=1; for(uint32_t i=0;i<256;++i) if(states[i]!=(i<=sb.data_blk))valid=0;
    CHECK(valid && range.allocated_count==sb.data_blk+1 && layout.free_blocks==256-sb.data_blk-1 && layout.free_inodes==62 && sb.free_blocks==layout.free_blocks && sb.free_inodes==layout.free_inodes,"B bitmap and counters agree with root pointer");
    char report[4096]; CHECK(fs_check(0,report,sizeof report)==0,"cursor B fsck: %s",report);
    CHECK(fs_unmount()==0,"cursor B unmount");
}

typedef struct { const char *image; pthread_barrier_t barrier; int failed; } inspect_lifecycle_t;
static void *inspect_lifecycle_worker(void *arg) {
    inspect_lifecycle_t *ctx=arg;
    for(unsigned i=0;i<20;++i) {
        pthread_barrier_wait(&ctx->barrier);
        if(fs_mount(ctx->image)) ctx->failed=1;
        else if(fs_unmount()) ctx->failed=1;
        pthread_barrier_wait(&ctx->barrier);
    }
    return NULL;
}
static void test_inspect_lifecycle(void) {
    char image[600];img_path(image,sizeof image,"t_inspect_lifecycle.img");
    CHECK(fs_format(image,128,32)==0,"lifecycle fixture");
    inspect_lifecycle_t ctx={.image=image};
    int rc=pthread_barrier_init(&ctx.barrier,NULL,2);
    CHECK(rc==0,"lifecycle barrier"); if(rc)return;
    pthread_t worker;rc=pthread_create(&worker,NULL,inspect_lifecycle_worker,&ctx);
    CHECK(rc==0,"lifecycle thread");if(rc){pthread_barrier_destroy(&ctx.barrier);return;}
    int bad=0;
    for(unsigned round=0;round<20;++round) {
        pthread_barrier_wait(&ctx.barrier);
        for(unsigned j=0;j<40;++j) {
            fs_layout_snapshot_t l; fs_range_snapshot_t r; fs_bucket_snapshot_t b;
            fs_bitmap_bucket_t buckets[4]; uint8_t states[16];
            rc=fs_inspect_layout(&l);
            if(rc ? rc!=-ENODEV : (!l.mount_generation || l.total_blocks!=128 || l.inode_count!=32 || l.free_blocks>l.data.block_count || l.free_inodes>32))bad++;
            for(int ino=0;ino<2;++ino) {
                rc=ino?fs_inspect_inode_range(0,16,states,sizeof states,&r):fs_inspect_block_range(0,16,states,sizeof states,&r);
                if(rc) {if(rc!=-ENODEV)bad++;}
                else {unsigned used=0;for(unsigned k=0;k<16;++k){used+=states[k];if(states[k]>1)bad++;}if(!r.mount_generation || r.count!=16 || used!=r.allocated_count || used+r.free_count!=16)bad++;}
                rc=ino?fs_inspect_inode_buckets(0,16,4,buckets,4,&b):fs_inspect_block_buckets(0,16,4,buckets,4,&b);
                if(rc){if(rc!=-ENODEV)bad++;}
                else {unsigned used=0;for(unsigned k=0;k<4;++k){used+=buckets[k].allocated_count;if(buckets[k].start!=k*4 || buckets[k].count!=4 || buckets[k].allocated_count+buckets[k].free_count!=4)bad++;}if(!b.mount_generation || b.bucket_count!=4 || used!=b.allocated_count || used+b.free_count!=16)bad++;}
            }
        }
        pthread_barrier_wait(&ctx.barrier);
        fs_layout_snapshot_t l; if(fs_inspect_layout(&l)!=-ENODEV)bad++;
    }
    pthread_join(worker,NULL);pthread_barrier_destroy(&ctx.barrier);
    CHECK(!ctx.failed && !bad,"lifecycle snapshots return coherent success or ENODEV");
    CHECK(fs_mount(image)==0,"lifecycle final mount");char report[4096];
    CHECK(fs_check(0,report,sizeof report)==0,"lifecycle fsck: %s",report);
    CHECK(fs_unmount()==0,"lifecycle final unmount");
}

/* ---------------- main ---------------- */


/* V3: real sparse pointers, observational invariants and lifetime checks. */
static void test_inspect_metadata(void) {
    section("V3 metadata observation");
    char img[600], report[2048]; img_path(img,sizeof img,"t_p2.img");
    CHECK(fs_format(img,2048,128)==0 && fs_mount(img)==0,"P2 mount");
    CHECK(fs_mkdir_p("/p/q")==0 && fs_write_file("/p/q/empty",NULL,0)==0,"P2 directories/empty");
    CHECK(fs_write_file("/p/q/gone","x",1)==0 && fs_unlink("/p/q/gone")==0,"P2 empty slot");
    fs_file_t *f=fs_open("/p/q/data",FS_O_CREAT|FS_O_WRONLY);
    CHECK(f!=NULL,"P2 sparse open");
    uint32_t logical[]={FS_DIRECT-1,FS_DIRECT,FS_DIRECT+FS_INDIRECT_PTRS-1,FS_DIRECT+FS_INDIRECT_PTRS};
    if(f){for(unsigned i=0;i<4;++i)CHECK(fs_seek(f,(int64_t)logical[i]*FS_BLOCK_SIZE,SEEK_SET)==0 && fs_write(f,"x",1)==1,"P2 sparse write %u",i);CHECK(fs_close(f)==0,"P2 close");}
    CHECK(fs_sync()==0 && fs_cache_configure(64)==0,"P2 sync");
    fs_inode_snapshot_t n={0}, empty={0};fs_directory_snapshot_t d;fs_mapping_snapshot_t m;fs_index_snapshot_t x;
    fs_cache_stats_t a={0},b={0};uint32_t qa[64],qb[64];
    void *disk_a=NULL,*disk_b=NULL;size_t size_a=0,size_b=0;
    CHECK(read_host_file(img,&disk_a,&size_a)==0,"P2 disk snapshot");
    fs_cache_get_stats(&a);size_t used=bc_order(qa,64);
    CHECK(fs_inspect_inode("/p/q/data",1,NULL,&n)==0 && n.logical_blocks==logical[3]+1 && n.allocated_data_blocks==4 && n.allocated_index_blocks==3 && n.allocated_total_blocks==7,"P2 sparse counts");
    CHECK(fs_inspect_inode("/p/q/empty",0,NULL,&empty)==0 && !empty.size_bytes && !empty.counts_valid,"P2 empty inode");
    CHECK(fs_inspect_directory("/",0,1,NULL,&d)==0 && d.entry_count==0 && d.next_start==1 && d.has_more,"P2 physical dot slot page");
    CHECK(fs_inspect_directory("/p/q",0,256,NULL,&d)==0 && d.entry_count==2 && !d.has_more,"P2 nested directory types");
    CHECK(fs_inspect_directory("/p/q",d.total_slots,1,NULL,&d)==0 && d.entry_count==0 && !d.has_more,"P2 terminal page");
    CHECK(fs_inspect_mapping("/p/q/data",0,0,1,NULL,&m)==0 && !m.entries[0].physical_block && !m.entries[0].path_count,"P2 sparse direct hole");
    CHECK(fs_inspect_mapping("/p/q/data",0,FS_DIRECT+1,1,NULL,&m)==0 && !m.entries[0].physical_block && m.entries[0].path_count==1,"P2 sparse index hole");
    CHECK(fs_inspect_index("/p/q/empty",FS_INDEX_SINGLE,0,0,1,NULL,&x)==0 && !x.index_block,"P2 absent index");
    int fd=open(img,O_RDWR);fs_super_t sb={0};fs_inode_t raw={0};
    CHECK(fd>=0,"P2 host image open");
    off_t loc=0;
    if(fd>=0){
        CHECK(pread(fd,&sb,sizeof sb,0)==sizeof sb,"P2 raw superblock");loc=(off_t)sb.inode_table_blk*FS_BLOCK_SIZE+(off_t)n.inode*FS_INODE_SIZE;
        CHECK(pread(fd,&raw,sizeof raw,loc)==sizeof raw && !memcmp(raw.direct,n.direct,sizeof raw.direct) && raw.indirect==n.indirect && raw.dindirect==n.dindirect && raw.atime==n.atime && raw.mtime==n.mtime,"P2 actual inode pointers/times");
        uint32_t single[FS_INDIRECT_PTRS]={0},root[FS_INDIRECT_PTRS]={0},child[FS_INDIRECT_PTRS]={0};
        CHECK(pread(fd,single,sizeof single,(off_t)raw.indirect*FS_BLOCK_SIZE)==sizeof single && pread(fd,root,sizeof root,(off_t)raw.dindirect*FS_BLOCK_SIZE)==sizeof root && pread(fd,child,sizeof child,(off_t)root[0]*FS_BLOCK_SIZE)==sizeof child,"P2 actual index blocks");
        uint32_t expected[]={raw.direct[FS_DIRECT-1],single[0],single[FS_INDIRECT_PTRS-1],child[0]};
        uint64_t offsets[]={49151,49152,4243455,4243456};
        for(unsigned i=0;i<4;++i){CHECK(fs_inspect_mapping("/p/q/data",1,offsets[i],1,NULL,&m)==0 && m.entries[0].logical_block==logical[i] && m.entries[0].physical_block==expected[i] && m.entries[0].offset_in_block==offsets[i]%FS_BLOCK_SIZE,"P2 addressing boundary %u",i);}
        CHECK(fs_inspect_index("/p/q/data",FS_INDEX_SINGLE,0,0,1,NULL,&x)==0 && x.index_block==raw.indirect && x.targets[0]==single[0],"P2 single expansion");
        CHECK(fs_inspect_index("/p/q/data",FS_INDEX_DOUBLE_ROOT,0,0,1,NULL,&x)==0 && x.targets[0]==root[0],"P2 double root expansion");
        CHECK(fs_inspect_index("/p/q/data",FS_INDEX_DOUBLE_CHILD,0,0,1,NULL,&x)==0 && x.index_block==root[0] && x.targets[0]==child[0],"P2 double child expansion");
    }
    CHECK(fs_inspect_mapping("/p/q/empty",1,0,1,NULL,&m)==-EINVAL && fs_inspect_mapping("/p/q/data",1,n.size_bytes,1,NULL,&m)==-EINVAL && fs_inspect_mapping("/p/q/data",0,UINT64_MAX,1,NULL,&m)==-EINVAL,"P2 EOF and overflow");
    CHECK(fs_inspect_mapping("/p/q/data",0,0,257,NULL,&m)==-EINVAL && fs_inspect_index("/p/q/data",FS_INDEX_SINGLE,0,1023,2,NULL,&x)==-EINVAL,"P2 bounded query");
    CHECK(fs_inspect_inode("/absent",0,NULL,&empty)==-ENOENT && fs_inspect_directory("/p/q/data",0,1,NULL,&d)==-ENOTDIR,"P2 missing/non-directory");
    CHECK(fs_inspect_inode("/p/../q",0,NULL,&empty)==-EINVAL && fs_inspect_inode("//p",0,NULL,&empty)==-EINVAL && fs_inspect_inode("/p/.",0,NULL,&empty)==-EINVAL,"P2 canonical paths");
    char longpath[600];memset(longpath,'a',sizeof longpath);longpath[0]='/';longpath[sizeof longpath-1]=0;
    CHECK(fs_inspect_inode(longpath,0,NULL,&empty)<0,"P2 long path");longpath[FS_NAME_MAX+2]=0;
    CHECK(fs_inspect_inode(longpath,0,NULL,&empty)<0,"P2 long name");
    fs_cache_get_stats(&b);
    CHECK(!memcmp(&a,&b,sizeof a) && bc_order(qb,64)==used && !memcmp(qa,qb,used*sizeof *qa),"P2 all queries preserve cache statistics/LRU/capacity");
    CHECK(read_host_file(img,&disk_b,&size_b)==0 && size_a==size_b && !memcmp(disk_a,disk_b,size_a),"P2 disk metadata unchanged");free(disk_a);free(disk_b);
    CHECK(fs_cache_configure(0)==0,"P2 uncached faults");
#ifdef __linux__
    fs_inode_snapshot_t sentinel;memset(&sentinel,0xa5,sizeof sentinel);empty=sentinel;
    g_pread_fail_after=0;
    CHECK(fs_inspect_inode("/p/q/data",1,NULL,&empty)==-EIO && !memcmp(&sentinel,&empty,sizeof empty),"P2 IO failure leaves output unchanged");g_pread_fail_after=-1;
#endif
    CHECK(fs_inspect_inode("/p/q/data",0,NULL,&empty)==0,"P2 default snapshot before index fault");
#ifdef __linux__
    fs_cache_get_stats(&a);
    g_pread_fail_offset=(off_t)n.indirect*FS_BLOCK_SIZE;
    empty=sentinel;
    CHECK(fs_inspect_inode("/p/q/data",1,NULL,&empty)==-EIO && g_pread_fail_offset==-1 && !memcmp(&sentinel,&empty,sizeof empty),"P2 index IO never partial counts");
    g_pread_fail_offset=(off_t)n.dindirect*FS_BLOCK_SIZE;
    CHECK(fs_inspect_mapping("/p/q/data",0,logical[3],1,NULL,&m)==-EIO && g_pread_fail_offset==-1,"P2 double root IO error");
    g_pread_fail_offset=-1;fs_cache_get_stats(&b);
    CHECK(!memcmp(&a,&b,sizeof a) && bc_order(NULL,0)==0,"P2 failed index reads preserve cache");
#endif
    if(fd>=0){
        uint32_t saved=0,invalid=sb.total_blocks;
        off_t indexloc=(off_t)n.indirect*FS_BLOCK_SIZE;
        CHECK(pread(fd,&saved,sizeof saved,indexloc)==sizeof saved && pwrite(fd,&invalid,sizeof invalid,indexloc)==sizeof invalid,"P2 corrupt index fixture");
        CHECK(fs_inspect_index("/p/q/data",FS_INDEX_SINGLE,0,0,1,NULL,&x)==-EIO && fs_inspect_inode("/p/q/data",1,NULL,&empty)==-EIO,"P2 damaged index rejected");
        CHECK(pwrite(fd,&saved,sizeof saved,indexloc)==sizeof saved,"P2 restore index");
        fs_inode_snapshot_t parent={0};fs_inode_t parentraw={0};
        CHECK(fs_inspect_inode("/p/q",0,NULL,&parent)==0,"P2 parent fixture");
        off_t parentloc=(off_t)sb.inode_table_blk*FS_BLOCK_SIZE+(off_t)parent.inode*FS_INODE_SIZE;
        CHECK(pread(fd,&parentraw,sizeof parentraw,parentloc)==sizeof parentraw,"P2 parent raw");
        fs_dirent_t original={0},damaged={0};off_t entryloc=(off_t)parent.direct[0]*FS_BLOCK_SIZE+2*FS_DIRENT_SIZE;
        CHECK(pread(fd,&original,sizeof original,entryloc)==sizeof original,"P2 entry fixture");
        damaged=original;memset(damaged.name,'x',sizeof damaged.name);
        CHECK(pwrite(fd,&damaged,sizeof damaged,entryloc)==sizeof damaged && fs_inspect_directory("/p/q",0,256,NULL,&d)==-EIO,"P2 unterminated entry rejected");
        damaged=original;damaged.ino=sb.inode_count;
        CHECK(pwrite(fd,&damaged,sizeof damaged,entryloc)==sizeof damaged && fs_inspect_directory("/p/q",0,256,NULL,&d)==-EIO,"P2 dangling entry rejected");
        CHECK(pwrite(fd,&original,sizeof original,entryloc)==sizeof original,"P2 restore entry");
        fs_inode_t malformed=parentraw;malformed.size++;
        CHECK(pwrite(fd,&malformed,sizeof malformed,parentloc)==sizeof malformed && fs_inspect_directory("/p/q",0,1,NULL,&d)==-EIO,"P2 directory alignment");
        CHECK(pwrite(fd,&parentraw,sizeof parentraw,parentloc)==sizeof parentraw,"P2 restore parent");
        fs_inode_t broken=raw;broken.direct[0]=sb.total_blocks;
        CHECK(pwrite(fd,&broken,sizeof broken,loc)==sizeof broken && fs_inspect_inode("/p/q/data",0,NULL,&empty)==-EIO,"P2 invalid pointer");
        broken.direct[0]=sb.total_blocks-1;
        CHECK(pwrite(fd,&broken,sizeof broken,loc)==sizeof broken && fs_inspect_inode("/p/q/data",0,NULL,&empty)==-EIO,"P2 unallocated pointer");
        CHECK(pwrite(fd,&raw,sizeof raw,loc)==sizeof raw,"P2 restore test inode");close(fd);
    }
    CHECK(fs_write_file("/p/q/\xE6\xB5\x8B\xE8\xAF\x95",NULL,0)==0 && fs_inspect_inode("/p/q/\xE6\xB5\x8B\xE8\xAF\x95",0,NULL,&empty)==0,"P2 UTF8 name");
    CHECK(fs_inspect_inode("/p/\xff",0,NULL,&empty)==-EINVAL,"P2 invalid UTF8");
    CHECK(fs_write_file("/p/q/slot",NULL,0)==0 && fs_unlink("/p/q/slot")==0 && fs_inspect_directory("/p/q",0,256,NULL,&d)==0 && d.entry_count==3,"P2 genuine empty slot omitted");
    fs_inspect_identity_t identity={n.mount_generation,n.inode_generation,n.inode};
    CHECK(fs_unlink("/p/q/data")==0 && fs_write_file("/p/q/data","z",1)==0 && fs_inspect_inode("/p/q/data",0,&identity,&empty)==-ESTALE,"P2 reused inode identity");
    CHECK(fs_inspect_mapping("/p/q/data",0,logical[3],1,NULL,&m)==-EINVAL,"P2 old mapping rejected after replacement");
    pthread_t worker;int created=pthread_create(&worker,NULL,inspect_business,NULL);CHECK(!created,"P2 concurrency start");
    if(!created){int valid=1;for(unsigned i=0;i<80;++i){int rc=fs_inspect_inode("/inspect_work",0,NULL,&empty);if(rc!=0 && rc!=-ENOENT)valid=0;if(!rc && (empty.mode!=FS_MODE_FILE || empty.size_bytes>4))valid=0;if(fs_inspect_directory("/",0,256,NULL,&d))valid=0;}void *result=NULL;pthread_join(worker,&result);CHECK(valid && !result,"P2 concurrent metadata queries");}
    CHECK(fs_check(0,report,sizeof report)==0,"P2 consistency: %s",report);
    CHECK(fs_unmount()==0 && fs_inspect_inode("/",0,NULL,&empty)==-ENODEV,"P2 unmounted");
    CHECK(fs_mount(img)==0 && fs_inspect_inode("/",0,NULL,&empty)==0 && empty.mount_generation!=n.mount_generation && fs_inspect_inode("/p/q/data",0,&identity,&empty)==-ESTALE,"P2 remount generation");
    CHECK(fs_cache_configure(64)==0 && fs_unmount()==0,"P2 cleanup");
}


static void test_cache_snapshot(void) {
    char img[600];img_path(img,sizeof img,"t_p3.img");
    fs_cache_snapshot_t a,b;uint8_t block[FS_BLOCK_SIZE];uint32_t order[16];
    CHECK(fs_inspect_cache(1,1,&a)==-ENODEV,"P3 unmounted");
    CHECK(fs_format(img,128,32)==0 && fs_mount(img)==0,"P3 mount");
    CHECK(fs_cache_configure(8)==0 && fs_cache_clear()==0,"P3 prepare");
    fs_cache_reset_stats();
    CHECK(fs_inspect_cache(16,16,&a)==0 && !a.total && a.stats_generation,"P3 empty");
    for(unsigned i=0;i<8;++i){
        CHECK(bc_read_kind(i,block,i%3)==0,"P3 seed real cache");
        CHECK(fs_inspect_cache(3,3,&b)==0 && b.total==i+1,"P3 partial/full occupancy");
    }
    CHECK(bc_read_kind(0,block,BC_METADATA)==0 && bc_write(0,block)==0,"P3 read hit and write");
    size_t total=bc_order(order,16);fs_cache_stats_t before={0},after={0};bc_get_stats(&before);
    void *disk_before=NULL,*disk_after=NULL;size_t bytes_before=0,bytes_after=0;
    CHECK(read_host_file(img,&disk_before,&bytes_before)==0,"P3 disk before");
    unsigned limits[][2]={{0,0},{0,3},{3,0},{3,3},{128,128}};
    for(unsigned k=0;k<5;++k){
        CHECK(fs_inspect_cache(limits[k][0],limits[k][1],&b)==0,"P3 snapshot");
        CHECK(b.total==total && b.head_count+b.tail_count+b.omitted==total && !memcmp(b.head,order,b.head_count*sizeof *order) && !memcmp(b.tail,order+total-b.tail_count,b.tail_count*sizeof *order),"P3 exact head/tail order");
    }
    CHECK(read_host_file(img,&disk_after,&bytes_after)==0 && bytes_before==bytes_after && !memcmp(disk_before,disk_after,bytes_before),"P3 disk unchanged");
    free(disk_before);free(disk_after);
    bc_get_stats(&after);uint32_t order2[16];
    CHECK(!memcmp(&before,&after,sizeof before) && bc_order(order2,16)==total && !memcmp(order,order2,total*sizeof *order),"P3 no cache effects");
    CHECK(b.stats.hits==1 && b.stats.misses==8 && b.stats.writes==1 && b.stats.accesses==10,"P3 writes excluded from reads");
    CHECK(fs_inspect_cache(129,0,&b)==-EINVAL && fs_inspect_cache(0,0,NULL)==-EINVAL,"P3 invalid");
    uint64_t generation=b.stats_generation;
    CHECK(fs_cache_configure(2)==0 && fs_inspect_cache(128,128,&b)==0 && b.total==2 && b.stats.evictions==6 && b.stats_generation==generation,"P3 shrink");
    CHECK(fs_cache_clear()==0 && fs_inspect_cache(1,1,&b)==0 && !b.total && b.stats_generation==generation,"P3 clear generation");
    fs_cache_reset_stats();CHECK(fs_inspect_cache(1,1,&b)==0 && b.stats_generation!=generation && !b.stats.accesses,"P3 reset generation");
    CHECK(fs_cache_configure(0)==0 && bc_read(0,block)==0 && fs_inspect_cache(128,128,&b)==0 && !b.total && !b.stats.capacity && b.stats.misses==1,"P3 disabled");
#ifdef __linux__
    g_pread_fail_after=0;
    CHECK(bc_read(0,block)==-EIO && fs_inspect_cache(0,0,&b)==0 && b.stats.read_errors==1 && b.stats.backend_reads==2,"P3 backend error accounting");
    g_pread_fail_after=-1;
#endif
    CHECK(fs_cache_configure(8)==0,"P3 concurrent configure");
    pthread_t worker;int rc=pthread_create(&worker,NULL,inspect_business,NULL);CHECK(!rc,"P3 worker");
    if(!rc){int valid=1;for(unsigned i=0;i<100;++i){if(fs_inspect_cache(128,128,&b) || !b.stats_generation || b.stats.class_reads[0]+b.stats.class_reads[1]+b.stats.class_reads[2]!=b.stats.hits+b.stats.misses || b.total!=b.stats.used || b.total>b.stats.capacity || b.head_count+b.tail_count+b.omitted!=b.total || b.stats.accesses!=b.stats.hits+b.stats.misses+b.stats.writes)valid=0;}void *result=NULL;pthread_join(worker,&result);CHECK(valid && !result,"P3 concurrent invariants");}
    CHECK(fs_unmount()==0 && fs_mount(img)==0 && fs_inspect_cache(1,1,&b)==0 && b.mount_generation!=a.mount_generation,"P3 remount");
    CHECK(fs_unmount()==0,"P3 cleanup");
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0); /* 行缓冲：异常退出也能看到进度 */
    setvbuf(stderr, NULL, _IOLBF, 0);
    if (argc > 1) str_copy(g_dir, sizeof g_dir, argv[1]);
    printf("文件系统单元测试，工作目录: %s\n", g_dir);

    test_format_cursor_isolation();
    test_cache_snapshot();
    test_inspect_metadata();
    test_inspect_lifecycle();
    test_inspect_buckets();
    test_inspect_cache();
    test_inspect_snapshots();
    test_cache_exact();
    test_cache_image_switch();
    test_n3_corruption();
    test_n3_inspect_export();
    test_hotfix_boundaries();
    test_hotfix_io();
    test_n2_handles_commit();
    test_replacement_reclaim_sync_failure();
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
    test_mount_truncated();
    test_mount_bad_layout();
    test_format_validation_and_preserve();
    test_premature_eof_read();
    test_fsync_failure();
    test_commit_incomplete_read();

    printf("\n================ 汇总 ================\n");
    printf("通过 %d 项，失败 %d 项\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
