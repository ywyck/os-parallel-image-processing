/* bench_cache.c —— LRU 块缓存命中率实验（同学 B，选做扩展）
 *
 * 用法：
 *   bench_cache [镜像路径=build/bench_cache.img]
 *
 * 实验设计
 *   在镜像上写入 64 个 32KB 文件（每个 8 个数据块，工作集 512 块），
 *   预先打开全部句柄（把路径解析等元数据访问排除在统计之外），
 *   然后在不同的缓存容量下做纯数据块读取，共三组对照：
 *     A 顺序全量：按文件编号依次读完每个文件的 8 个块，读 2 轮；
 *     B 交错全量：先读所有文件的第 0 块，再读第 1 块……读 2 轮（破坏局部性）；
 *     C 热点子集：只反复读前 8 个文件（64 块），读 4 轮。
 *   命中率上限 = (轮数-1)/轮数（第一轮必然全是冷数据）。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "fs.h"

#include "common.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NFILES    64
#define HOTFILES  8
#define FSIZE     (32 * 1024)
#define BPF       ((int)(FSIZE / FS_BLOCK_SIZE))     /* 每个文件的数据块数 = 8 */
#define NBLOCKS   (NFILES * BPF)                     /* 全量工作集 = 512 块 */
#define HOTBLOCKS (HOTFILES * BPF)                   /* 热点工作集 = 64 块 */

static int prepare(const char *image) {
    unlink(image);
    int rc = fs_format(image, 4096, 512);
    if (rc != 0) {
        fprintf(stderr, "格式化失败: %s\n", fs_strerror(rc));
        return rc;
    }
    rc = fs_mount(image);
    if (rc != 0) {
        fprintf(stderr, "挂载失败: %s\n", fs_strerror(rc));
        return rc;
    }
    fs_mkdir_p("/bench");

    uint8_t *buf = (uint8_t *)malloc(FSIZE);
    if (!buf) return -ENOMEM;
    for (int i = 0; i < NFILES; i++) {
        for (int j = 0; j < FSIZE; j++) buf[j] = (uint8_t)((i * 31 + j) & 0xFF);
        char path[64];
        snprintf(path, sizeof path, "/bench/f%03d.bin", i);
        int rc2 = fs_write_atomic(path, buf, FSIZE);
        if (rc2 != 0) {
            fprintf(stderr, "写入 %s 失败: %s\n", path, fs_strerror(rc2));
            free(buf);
            return rc2;
        }
    }
    free(buf);
    fs_sync();
    return 0;
}

/** 顺序：一次把一个文件的所有块读完。 */
static int read_sequential(fs_file_t **files, int nfiles, int passes) {
    uint8_t buf[FS_BLOCK_SIZE];
    int bad = 0;
    for (int pass = 0; pass < passes; pass++) {
        for (int i = 0; i < nfiles; i++) {
            fs_seek(files[i], 0, SEEK_SET);
            for (int b = 0; b < BPF; b++) {
                ssize_t got = fs_read(files[i], buf, sizeof buf);
                if (got != (ssize_t)FS_BLOCK_SIZE) bad++;
            }
        }
    }
    return bad;
}

/** 交错：按块号轮转遍历所有文件，破坏空间局部性。 */
static int read_interleaved(fs_file_t **files, int nfiles, int passes) {
    uint8_t buf[FS_BLOCK_SIZE];
    int bad = 0;
    for (int pass = 0; pass < passes; pass++) {
        for (int b = 0; b < BPF; b++) {
            for (int i = 0; i < nfiles; i++) {
                fs_seek(files[i], (int64_t)b * FS_BLOCK_SIZE, SEEK_SET);
                ssize_t got = fs_read(files[i], buf, sizeof buf);
                if (got != (ssize_t)FS_BLOCK_SIZE) bad++;
            }
        }
    }
    return bad;
}

static void run_case(const char *label, uint32_t capacity, int interleaved, int nfiles, int passes) {
    /* 先缩到 0 清空缓存，再设到目标容量：保证每组都从冷缓存开始，结果才可比 */
    fs_cache_configure(0);
    fs_cache_configure(capacity);

    /* 预先打开全部句柄：路径解析的元数据访问不计入统计 */
    fs_file_t *files[NFILES];
    int opened = 0;
    for (int i = 0; i < NFILES; i++) {
        char path[64];
        snprintf(path, sizeof path, "/bench/f%03d.bin", i);
        files[i] = fs_open(path, FS_O_RDONLY);
        if (files[i]) opened++;
    }

    fs_cache_reset_stats();
    uint64_t t0 = mono_ms();
    int bad = interleaved ? read_interleaved(files, nfiles, passes)
                          : read_sequential(files, nfiles, passes);
    uint64_t t1 = mono_ms();

    fs_cache_stats_t st;
    fs_cache_get_stats(&st);
    double rate = st.accesses ? 100.0 * (double)st.hits / (double)st.accesses : 0.0;
    /* 理论上限：每个数据块只在第一次被访问时未命中（元数据块很快全部命中） */
    uint64_t cold = (uint64_t)nfiles * BPF;
    double cap = st.accesses ? 100.0 * (double)(st.accesses - cold) / (double)st.accesses : 0.0;
    printf("%-8s 容量=%-5u 访问=%-6llu 命中=%-6llu 未命中=%-6llu 淘汰=%-6llu 命中率=%6.2f%%  上限=%5.1f%%  耗时=%llums  坏读=%d\n",
           label, capacity, (unsigned long long)st.accesses, (unsigned long long)st.hits,
           (unsigned long long)st.misses, (unsigned long long)st.evictions, rate, cap,
           (unsigned long long)(t1 - t0), bad);

    for (int i = 0; i < NFILES; i++)
        if (files[i]) fs_close(files[i]);
    (void)opened;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *image = (argc > 1) ? argv[1] : "build/bench_cache.img";

    printf("=== LRU 块缓存命中率实验 ===\n");
    printf("镜像: %s\n", image);
    printf("文件: %d 个 x %d 字节（每个 %d 块）  全量工作集 %d 块  热点工作集 %d 块\n", NFILES,
           FSIZE, BPF, NBLOCKS, HOTBLOCKS);
    printf("说明: 每次 4KB 读取会额外访问一次 inode 表块，因此\"访问\"约为读取次数的 2 倍。\n\n");

    if (prepare(image) != 0) return 1;

    const uint32_t caps[] = {0, 8, 64, 256, 1024, 2048};

    printf("-- A 顺序全量（%d 个文件 x %d 轮）--\n", NFILES, 2);
    for (size_t i = 0; i < sizeof caps / sizeof caps[0]; i++)
        run_case("顺序全量", caps[i], 0, NFILES, 2);

    printf("\n-- B 交错全量（%d 个文件 x %d 轮，破坏局部性）--\n", NFILES, 2);
    for (size_t i = 0; i < sizeof caps / sizeof caps[0]; i++)
        run_case("交错全量", caps[i], 1, NFILES, 2);

    printf("\n-- C 热点子集（前 %d 个文件 x %d 轮）--\n", HOTFILES, 4);
    for (size_t i = 0; i < sizeof caps / sizeof caps[0]; i++)
        run_case("热点子集", caps[i], 0, HOTFILES, 4);

    printf("\n结论:\n"
           "  1. 容量为 0（关闭缓存）时命中率恒为 0%%，每次访问都要读盘。\n"
           "  2. 每组都从冷缓存开始，因此未命中数至少等于数据块数（%d 块 / 热点 %d 块），\n"
           "     这就是表中的\"上限\"列。\n"
           "  3. A/B 两组要等容量超过整个工作集（%d 块 + 约 40 块元数据）命中率才逼近上限；\n"
           "     在容量不足时，交错访问（B）比顺序访问（A）更差，因为它的重用距离更长。\n"
           "  4. C 组说明：只要工作集足够小（%d 块），几百块的缓存就能拿到接近上限的命中率——\n"
           "     这正是块缓存对\"热点数据\"有效的根本原因。\n",
           NBLOCKS, HOTBLOCKS, NBLOCKS, HOTBLOCKS);

    fs_unmount();
    return 0;
}
