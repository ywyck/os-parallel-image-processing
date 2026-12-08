/* fsck.c —— 文件系统一致性检查工具
 * 用法: fsck <镜像路径> [--repair]
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3 || (argc == 3 && strcmp(argv[2], "--repair"))) {
        fprintf(stderr, "用法: %s <镜像路径> [--repair]\n", argv[0]);
        return 2;
    }
    const char *image = argv[1];
    int repair = (argc > 2 && strcmp(argv[2], "--repair") == 0);

    int rc = repair ? fs_mount_check(image) : fs_mount_readonly(image);
    if (rc) {
        fprintf(stderr, "挂载失败: %s\n", fs_strerror(rc));
        return 1;
    }

    fs_space_t sp;
    fs_statfs(&sp);
    printf("镜像: %s\n", image);
    printf("  块大小 %u, 总块 %u, 空闲块 %u\n", sp.block_size, sp.total_blocks, sp.free_blocks);
    printf("  inode 总数 %u, 空闲 %u\n", sp.inode_count, sp.free_inodes);
    printf("模式: %s\n\n", repair ? "检查并修复" : "仅检查");

    char report[65536];
    report[0] = '\0';
    int errors = fs_check(repair, report, sizeof report);
    printf("%s", report);

    int unmount_error = fs_unmount();
    if (errors < 0 || unmount_error) {
        fprintf(stderr, "检查执行失败: %s\n", fs_strerror(errors < 0 ? errors : unmount_error));
        return 1;
    }
    if (errors > 0) {
        printf("\n结果: 发现 %d 个错误%s\n", errors, repair ? "（已尝试修复）" : "（可加 --repair 修复）");
        return 1;
    }
    printf("\n结果: 一致性检查通过\n");
    return 0;
}
