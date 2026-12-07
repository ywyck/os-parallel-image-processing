/* mkfs.c —— 创建自建文件系统的磁盘镜像
 * 用法: mkfs <镜像路径> [容量MB=64] [inode数=1024]
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "用法: %s <镜像路径> [容量MB=64] [inode数=1024]\n", argv[0]);
        return 2;
    }
    const char *image = argv[1];
    uint32_t mb = (argc > 2) ? (uint32_t)atoi(argv[2]) : 64u;
    uint32_t inodes = (argc > 3) ? (uint32_t)atoi(argv[3]) : 1024u;
    if (mb == 0) mb = 64;
    if (inodes < 8) inodes = 8;

    uint32_t total_blocks = mb * 1024u * 1024u / FS_BLOCK_SIZE;
    int rc = fs_format(image, total_blocks, inodes);
    if (rc) {
        fprintf(stderr, "格式化失败: %s\n", fs_strerror(rc));
        return 1;
    }
    printf("已创建镜像 %s\n", image);
    printf("  容量      : %u MB (%u 块, 块大小 %u 字节)\n", mb, total_blocks, FS_BLOCK_SIZE);
    printf("  inode 数  : %u\n", inodes);
    return 0;
}
