/* imgtool.c —— 图像工具：生成测试图、查看信息、格式转换、比对、查看切块方案
 *
 * 用法:
 *   imgtool gen <out.ppm> <宽> <高> [种子]     生成测试图
 *   imgtool info <in>                          查看图像信息
 *   imgtool convert <in> <out>                 按扩展名转换格式
 *   imgtool cmp <a> <b>                        逐像素比对（相同返回 0）
 *   imgtool tiles <in> <块边长>                打印切块方案
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "common.h"
#include "image.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int cmd_gen(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "用法: imgtool gen <out> <宽> <高> [种子]\n");
        return 2;
    }
    const char *out = argv[2];
    int w = atoi(argv[3]);
    int h = atoi(argv[4]);
    unsigned seed = (argc > 5) ? (unsigned)atoi(argv[5]) : 1u;
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) {
        fprintf(stderr, "尺寸非法\n");
        return 2;
    }

    img_t img;
    int rc = img_alloc(w, h, 3, &img);
    if (rc) { fprintf(stderr, "内存不足\n"); return 1; }

    /* 渐变底色 + 棋盘格 + 几个色块 + 确定性噪声，保证不同区域有明显差异 */
    uint32_t s = seed ? seed : 1u;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int r = (x * 255) / (w > 1 ? w - 1 : 1);
            int g = (y * 255) / (h > 1 ? h - 1 : 1);
            int b = ((x + y) * 255) / ((w + h) > 2 ? (w + h - 2) : 1);
            if (((x / 32) + (y / 32)) & 1) {
                r = (r + 60) & 255;
                g = (g + 30) & 255;
            }
            s = s * 1103515245u + 12345u;
            int noise = (int)((s >> 24) % 24) - 12;
            uint8_t *p = img.px + ((size_t)y * w + x) * 3;
            p[0] = (uint8_t)((r + noise) < 0 ? 0 : ((r + noise) > 255 ? 255 : (r + noise)));
            p[1] = (uint8_t)((g + noise) < 0 ? 0 : ((g + noise) > 255 ? 255 : (g + noise)));
            p[2] = (uint8_t)((b + noise) < 0 ? 0 : ((b + noise) > 255 ? 255 : (b + noise)));
        }
    }
    /* 三个纯色矩形，便于肉眼确认拼接顺序 */
    const struct { int x, y, w, h; uint8_t c[3]; } boxes[] = {
        { w / 8, h / 8, w / 6, h / 6, { 255, 0, 0 } },
        { w / 2, h / 3, w / 5, h / 5, { 0, 255, 0 } },
        { w / 3, h / 2, w / 4, h / 6, { 0, 0, 255 } },
    };
    for (size_t k = 0; k < sizeof boxes / sizeof boxes[0]; k++) {
        for (int y = boxes[k].y; y < boxes[k].y + boxes[k].h && y < h; y++) {
            for (int x = boxes[k].x; x < boxes[k].x + boxes[k].w && x < w; x++) {
                uint8_t *p = img.px + ((size_t)y * w + x) * 3;
                p[0] = boxes[k].c[0];
                p[1] = boxes[k].c[1];
                p[2] = boxes[k].c[2];
            }
        }
    }

    img_fmt_t fmt = str_ends_with(out, ".bmp") ? IMG_FMT_BMP
                   : (str_ends_with(out, ".pgm") ? IMG_FMT_PGM : IMG_FMT_PPM);
    rc = img_save(out, &img, fmt);
    img_free(&img);
    if (rc) { fprintf(stderr, "保存失败: %d\n", rc); return 1; }
    printf("已生成 %s (%dx%d, %s)\n", out, w, h, img_fmt_name(fmt));
    return 0;
}

static int cmd_info(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "用法: imgtool info <in>\n"); return 2; }
    img_t img;
    int rc = img_load(argv[2], &img);
    if (rc) { fprintf(stderr, "读取失败: %d\n", rc); return 1; }
    printf("文件: %s\n", argv[2]);
    printf("  尺寸    : %d x %d\n", img.w, img.h);
    printf("  通道    : %d (%s)\n", img.channels, img.channels == 3 ? "RGB" : "灰度");
    printf("  像素字节: %zu\n", (size_t)img.w * img.h * img.channels);
    img_free(&img);
    return 0;
}

static int cmd_convert(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "用法: imgtool convert <in> <out>\n"); return 2; }
    img_t img;
    int rc = img_load(argv[2], &img);
    if (rc) { fprintf(stderr, "读取失败: %d\n", rc); return 1; }
    img_fmt_t fmt = str_ends_with(argv[3], ".bmp") ? IMG_FMT_BMP
                   : (str_ends_with(argv[3], ".pgm") ? IMG_FMT_PGM : IMG_FMT_PPM);
    rc = img_save(argv[3], &img, fmt);
    img_free(&img);
    if (rc) { fprintf(stderr, "保存失败: %d\n", rc); return 1; }
    printf("已转换 -> %s (%s)\n", argv[3], img_fmt_name(fmt));
    return 0;
}

static int cmd_cmp(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "用法: imgtool cmp <a> <b>\n"); return 2; }
    img_t a, b;
    int rc = img_load(argv[2], &a);
    if (rc) { fprintf(stderr, "读取 %s 失败: %d\n", argv[2], rc); return 1; }
    rc = img_load(argv[3], &b);
    if (rc) { img_free(&a); fprintf(stderr, "读取 %s 失败: %d\n", argv[3], rc); return 1; }

    img_cmp_t r;
    img_compare(&a, &b, &r);
    if (a.w != b.w || a.h != b.h || a.channels != b.channels) {
        printf("不一致: 尺寸或通道不同 (%dx%dx%d vs %dx%dx%d)\n", a.w, a.h, a.channels, b.w, b.h,
               b.channels);
    } else if (r.identical) {
        printf("完全一致: %dx%d, %d 通道\n", a.w, a.h, a.channels);
    } else {
        printf("不一致: %ld 个像素不同, 最大差值 %d\n", r.diff_pixels, r.max_diff);
    }
    img_free(&a);
    img_free(&b);
    return r.identical ? 0 : 1;
}

static int cmd_tiles(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "用法: imgtool tiles <in> <块边长>\n"); return 2; }
    img_t img;
    int rc = img_load(argv[2], &img);
    if (rc) { fprintf(stderr, "读取失败: %d\n", rc); return 1; }
    int ts = atoi(argv[3]);
    tile_t *tiles = NULL;
    int n = 0;
    rc = img_plan_tiles(img.w, img.h, ts, &tiles, &n);
    if (rc) { img_free(&img); fprintf(stderr, "切块失败: %d\n", rc); return 1; }
    printf("图像 %dx%d, 块边长 %d -> 共 %d 块\n", img.w, img.h, ts, n);
    for (int i = 0; i < n; i++)
        printf("  #%02d  x=%4d y=%4d w=%4d h=%4d\n", tiles[i].idx, tiles[i].x, tiles[i].y, tiles[i].w,
               tiles[i].h);
    img_free_tiles(tiles);
    img_free(&img);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
                "用法: imgtool <命令> ...\n"
                "  gen <out> <宽> <高> [种子]\n"
                "  info <in>\n"
                "  convert <in> <out>\n"
                "  cmp <a> <b>\n"
                "  tiles <in> <块边长>\n");
        return 2;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "gen") == 0) return cmd_gen(argc, argv);
    if (strcmp(cmd, "info") == 0) return cmd_info(argc, argv);
    if (strcmp(cmd, "convert") == 0) return cmd_convert(argc, argv);
    if (strcmp(cmd, "cmp") == 0) return cmd_cmp(argc, argv);
    if (strcmp(cmd, "tiles") == 0) return cmd_tiles(argc, argv);
    fprintf(stderr, "未知命令: %s\n", cmd);
    return 2;
}
