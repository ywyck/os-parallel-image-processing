/* backup.c —— 镜像备份/校验工具（同学 D，选做扩展：整盘备份与恢复）
 *
 * 用法：
 *   backup info   <镜像>            挂载并打印空间与一致性报告
 *   backup verify <镜像>            只做一致性检查（不修复）
 *   backup repair <镜像>            一致性检查并修复
 *   backup copy   <源镜像> <目标>   离线整盘备份（逐块复制 + 校验魔数）
 *
 * 在线备份/恢复请用服务端管理命令（admin backup / admin restore），
 * 它会先暂停调度、刷盘，再复制镜像文件。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "fs.h"

#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int do_info(const char *image) {
    int rc = fs_mount(image);
    if (rc != 0) {
        fprintf(stderr, "挂载失败: %s\n", fs_strerror(rc));
        return 1;
    }
    fs_space_t sp;
    fs_statfs(&sp);
    printf("镜像          : %s\n", image);
    printf("块大小        : %u 字节\n", sp.block_size);
    printf("数据块        : %u 总 / %u 空闲\n", sp.total_blocks, sp.free_blocks);
    printf("inode         : %u 总 / %u 空闲\n", sp.inode_count, sp.free_inodes);
    printf("容量          : %.2f MB\n",
           (double)sp.total_blocks * sp.block_size / (1024.0 * 1024.0));

    char report[4096];
    rc = fs_check(0, report, sizeof report);
    printf("\n一致性检查: %s\n%s\n", rc == 0 ? "通过" : "发现问题", report);
    fs_unmount();
    return rc == 0 ? 0 : 1;
}

static int do_check(const char *image, int repair) {
    int rc = fs_mount(image);
    if (rc != 0) {
        fprintf(stderr, "挂载失败: %s\n", fs_strerror(rc));
        return 1;
    }
    char report[8192];
    rc = fs_check(repair, report, sizeof report);
    printf("%s\n", report);
    if (repair) fs_sync();
    fs_unmount();
    return rc == 0 ? 0 : 1;
}

static int do_copy(const char *src, const char *dst) {
    int in = open(src, O_RDONLY);
    if (in < 0) {
        fprintf(stderr, "无法打开 %s: %s\n", src, strerror(errno));
        return 1;
    }
    struct stat st;
    if (fstat(in, &st) != 0 || st.st_size < (off_t)FS_BLOCK_SIZE) {
        fprintf(stderr, "%s 不是有效的镜像文件\n", src);
        close(in);
        return 1;
    }
    uint32_t magic = 0;
    if (read(in, &magic, sizeof magic) != (ssize_t)sizeof magic || magic != FS_MAGIC) {
        fprintf(stderr, "%s 的超级块魔数不符（0x%08X）\n", src, magic);
        close(in);
        return 1;
    }
    lseek(in, 0, SEEK_SET);

    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        fprintf(stderr, "无法创建 %s: %s\n", dst, strerror(errno));
        close(in);
        return 1;
    }
    uint8_t *buf = (uint8_t *)malloc(1 << 20);
    if (!buf) {
        close(in);
        close(out);
        return 1;
    }
    uint64_t total = 0;
    uint32_t crc = crc32_init();
    int rc = 0;
    for (;;) {
        ssize_t n = read(in, buf, 1 << 20);
        if (n < 0) {
            if (errno == EINTR) continue;
            rc = 1;
            break;
        }
        if (n == 0) break;
        if (write_all(out, buf, (size_t)n) != 0) {
            rc = 1;
            break;
        }
        crc = crc32_update(crc, buf, (size_t)n);
        total += (uint64_t)n;
    }
    free(buf);
    if (fsync(out) != 0) rc = 1;
    close(in);
    close(out);
    if (rc != 0) {
        fprintf(stderr, "备份失败\n");
        return 1;
    }
    printf("备份完成: %s -> %s\n", src, dst);
    printf("大小 %llu 字节  CRC32 %08X\n", (unsigned long long)total, crc);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 3) {
        fprintf(stderr,
                "用法:\n"
                "  %s info   <镜像>\n"
                "  %s verify <镜像>\n"
                "  %s repair <镜像>\n"
                "  %s copy   <源镜像> <目标>\n",
                argv[0], argv[0], argv[0], argv[0]);
        return 2;
    }
    const char *cmd = argv[1];
    if (str_eq(cmd, "info") && argc >= 3) return do_info(argv[2]);
    if (str_eq(cmd, "verify") && argc >= 3) return do_check(argv[2], 0);
    if (str_eq(cmd, "repair") && argc >= 3) return do_check(argv[2], 1);
    if (str_eq(cmd, "copy") && argc >= 4) return do_copy(argv[2], argv[3]);
    fprintf(stderr, "未知命令或参数不足: %s\n", cmd);
    return 2;
}
