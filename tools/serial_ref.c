/* serial_ref.c —— 串行参考程序（同学 C）
 *
 * 对整张图一次性完成处理，不切块、不并行。
 * 用途：与并行分块结果逐像素比对，证明"分块 + halo 邻域读取"没有引入误差。
 *
 * 用法: serial_ref <输入图> <操作> <输出图>
 *   操作: gray | invert | blur | sobel
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "common.h"
#include "image.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "用法: %s <输入图> <操作> <输出图>\n", argv[0]);
        fprintf(stderr, "操作: gray | invert | blur | sobel\n");
        return 2;
    }
    const char *in_path = argv[1];
    op_t op = op_from_name(argv[2]);
    const char *out_path = argv[3];
    if (!op_is_valid(op)) {
        fprintf(stderr, "未知操作: %s\n", argv[2]);
        return 2;
    }

    img_t src, dst;
    int rc = img_load(in_path, &src);
    if (rc) { fprintf(stderr, "读取输入失败: %d\n", rc); return 1; }

    rc = img_process(&src, op, &dst);
    if (rc) { img_free(&src); fprintf(stderr, "处理失败: %d\n", rc); return 1; }

    img_fmt_t fmt = str_ends_with(out_path, ".bmp") ? IMG_FMT_BMP
                   : (str_ends_with(out_path, ".pgm") ? IMG_FMT_PGM : IMG_FMT_PPM);
    rc = img_save(out_path, &dst, fmt);
    if (rc) {
        fprintf(stderr, "保存失败: %d\n", rc);
        img_free(&src);
        img_free(&dst);
        return 1;
    }

    printf("串行参考: %s  %dx%d  操作=%s(%s)  输出通道=%d  -> %s\n", in_path, src.w, src.h,
           op_name(op), op_desc(op), dst.channels, out_path);
    img_free(&src);
    img_free(&dst);
    return 0;
}
