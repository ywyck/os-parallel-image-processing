/* test_image.c —— 图像模块单元测试（同学 C）
 * 覆盖：内存管理、三种格式编解码往返、切块方案正确性、halo 邻域提取、
 *       四种操作在"分块并行"与"整图串行"下的逐像素一致性（含负对照）。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "common.h"
#include "image.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include <png.h>

static int g_pass = 0, g_fail = 0;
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

/* 生成带明显区域差异的测试图 */
static int make_image(int w, int h, int channels, uint32_t seed, img_t *out) {
    int rc = img_alloc(w, h, channels, out);
    if (rc) return rc;
    uint32_t s = seed ? seed : 1u;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            s = s * 1103515245u + 12345u;
            int noise = (int)((s >> 24) % 32) - 16;
            int r = (x * 255) / (w > 1 ? w - 1 : 1) + noise;
            int g = (y * 255) / (h > 1 ? h - 1 : 1) + noise;
            int b = ((x + y) * 255) / ((w + h) > 2 ? (w + h - 2) : 1) + noise;
            if (((x / 16) + (y / 16)) & 1) { r += 40; g += 20; }
            uint8_t *p = out->px + ((size_t)y * w + x) * channels;
            if (channels == 3) {
                p[0] = (uint8_t)(r < 0 ? 0 : (r > 255 ? 255 : r));
                p[1] = (uint8_t)(g < 0 ? 0 : (g > 255 ? 255 : g));
                p[2] = (uint8_t)(b < 0 ? 0 : (b > 255 ? 255 : b));
            } else {
                int v = (r + g + b) / 3;
                p[0] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
            }
        }
    }
    return 0;
}

/* 完整的"分块 + halo + 并行处理 + 拼接"流程 */
static int parallel_process(const img_t *src, op_t op, int tile_size, img_t *out) {
    tile_t *tiles = NULL;
    int n = 0;
    int rc = img_plan_tiles(src->w, src->h, tile_size, &tiles, &n);
    if (rc) return rc;

    int oc = op_out_channels(op, src->channels);
    int halo = op_radius(op);
    rc = img_alloc(src->w, src->h, oc, out);
    if (rc) { img_free_tiles(tiles); return rc; }

    for (int i = 0; i < n; i++) {
        const tile_t *t = &tiles[i];
        int pw = t->w + 2 * halo;
        int ph = t->h + 2 * halo;
        uint8_t *pad = (uint8_t *)malloc((size_t)pw * ph * src->channels);
        uint8_t *res = (uint8_t *)malloc((size_t)t->w * t->h * oc);
        if (!pad || !res) { free(pad); free(res); img_free_tiles(tiles); img_free(out); return -ENOMEM; }

        rc = img_extract_padded(src, t->x, t->y, t->w, t->h, halo, pad);
        if (!rc) op_apply(op, pad, pw, ph, src->channels, halo, t->w, t->h, res);
        if (!rc) rc = img_blit(out, t, res);
        free(pad);
        free(res);
        if (rc) { img_free_tiles(tiles); img_free(out); return rc; }
    }
    img_free_tiles(tiles);
    return 0;
}

/* ---------------- 1. 内存管理与元信息 ---------------- */

static void test_basic(void) {
    section("内存管理与操作元信息");
    img_t a;
    CHECK(img_alloc(64, 48, 3, &a) == 0, "分配失败");
    CHECK(a.w == 64 && a.h == 48 && a.channels == 3, "字段错误");
    CHECK(a.px != NULL, "像素缓冲为空");
    img_free(&a);
    CHECK(a.px == NULL, "释放后应置空");

    CHECK(img_alloc(0, 10, 3, &a) == -EINVAL, "非法尺寸应被拒绝");
    CHECK(img_alloc(10, 10, 2, &a) == -EINVAL, "非法通道数应被拒绝");

    CHECK(op_from_name("gray") == OP_GRAY, "gray 解析失败");
    CHECK(op_from_name("invert") == OP_INVERT, "invert 解析失败");
    CHECK(op_from_name("blur") == OP_BLUR, "blur 解析失败");
    CHECK(op_from_name("sobel") == OP_SOBEL, "sobel 解析失败");
    CHECK(op_from_name("nope") == OP_NONE, "未知操作应返回 NONE");
    CHECK(op_radius(OP_GRAY) == 0 && op_radius(OP_INVERT) == 0, "点操作半径应为 0");
    CHECK(op_radius(OP_BLUR) == 1 && op_radius(OP_SOBEL) == 1, "邻域操作半径应为 1");
    CHECK(op_out_channels(OP_GRAY, 3) == 1, "灰度输出应为 1 通道");
    CHECK(op_out_channels(OP_SOBEL, 3) == 1, "边缘输出应为 1 通道");
    CHECK(op_out_channels(OP_INVERT, 3) == 3, "反色应保持通道数");
    CHECK(op_out_channels(OP_BLUR, 1) == 1, "模糊应保持通道数");
    CHECK(str_eq(op_name(OP_BLUR), "blur"), "名称错误");
}

/* ---------------- 2. 编解码往返 ---------------- */

static void test_codec(void) {
    section("编解码：PPM / PGM / BMP 往返");
    img_t src, back;
    CHECK(make_image(97, 53, 3, 7, &src) == 0, "生成测试图失败");

    img_fmt_t fmts[3] = { IMG_FMT_PPM, IMG_FMT_BMP, IMG_FMT_PGM };
    for (int i = 0; i < 3; i++) {
        uint8_t *buf = NULL;
        size_t len = 0;
        int rc = img_to_mem(&src, fmts[i], &buf, &len);
        CHECK(rc == 0 && buf && len > 0, "%s 编码失败", img_fmt_name(fmts[i]));

        img_fmt_t detected = img_detect(buf, len);
        CHECK(detected == fmts[i], "%s 格式识别失败", img_fmt_name(fmts[i]));

        img_t tmp;
        rc = img_from_mem(buf, len, &tmp, NULL);
        CHECK(rc == 0, "%s 解码失败", img_fmt_name(fmts[i]));

        if (fmts[i] == IMG_FMT_PGM) {
            /* PGM 会丢失颜色，只比较尺寸 */
            CHECK(tmp.w == src.w && tmp.h == src.h && tmp.channels == 1, "PGM 尺寸错误");
        } else {
            img_cmp_t r;
            img_compare(&src, &tmp, &r);
            CHECK(r.identical, "%s 往返后内容不一致（差异像素 %ld）", img_fmt_name(fmts[i]),
                  r.diff_pixels);
        }
        img_free(&tmp);
        free(buf);
    }

    /* 灰度图 */
    img_t gray;
    CHECK(make_image(40, 30, 1, 3, &gray) == 0, "生成灰度图失败");
    uint8_t *buf = NULL;
    size_t len = 0;
    CHECK(img_to_mem(&gray, IMG_FMT_PGM, &buf, &len) == 0, "PGM 编码失败");
    CHECK(img_from_mem(buf, len, &back, NULL) == 0, "PGM 解码失败");
    img_cmp_t r;
    img_compare(&gray, &back, &r);
    CHECK(r.identical, "灰度图往返不一致");
    free(buf);
    img_free(&back);

    /* BMP 写灰度图（转成 24 位）应可解码 */
    CHECK(img_to_mem(&gray, IMG_FMT_BMP, &buf, &len) == 0, "灰度转 BMP 失败");
    CHECK(img_from_mem(buf, len, &back, NULL) == 0, "BMP 解码失败");
    CHECK(back.channels == 3 && back.w == 40 && back.h == 30, "灰度 BMP 尺寸错误");
    free(buf);
    img_free(&back);

    /* 文件读写往返 */
    char path[600];
    snprintf(path, sizeof path, "%s/roundtrip.ppm", g_dir);
    CHECK(img_save(path, &src, IMG_FMT_PPM) == 0, "保存文件失败");
    CHECK(img_load(path, &back) == 0, "读取文件失败");
    img_compare(&src, &back, &r);
    CHECK(r.identical, "文件往返不一致");
    img_free(&back);

    img_free(&src);
    img_free(&gray);
}

/* ---------------- 3. 切块方案 ---------------- */

static void test_tiles(void) {
    section("切块方案：覆盖完整、无重叠、边缘块尺寸不满");
    struct { int w, h, ts; } cases[] = {
        { 512, 384, 128 }, { 1000, 700, 256 }, { 37, 29, 8 }, { 1, 1, 16 },
        { 300, 1, 64 },    { 1, 300, 64 },    { 256, 256, 256 }, { 255, 255, 256 },
    };
    for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        int w = cases[k].w, h = cases[k].h, ts = cases[k].ts;
        tile_t *tiles = NULL;
        int n = 0;
        int rc = img_plan_tiles(w, h, ts, &tiles, &n);
        CHECK(rc == 0, "%dx%d/%d 切块失败", w, h, ts);
        if (rc) continue;

        int gx = (w + ts - 1) / ts, gy = (h + ts - 1) / ts;
        CHECK(n == gx * gy, "%dx%d/%d 块数应为 %d，实际 %d", w, h, ts, gx * gy, n);

        long area = 0;
        int ok_bounds = 1, ok_size = 1;
        for (int i = 0; i < n; i++) {
            const tile_t *t = &tiles[i];
            area += (long)t->w * t->h;
            if (t->x < 0 || t->y < 0 || t->x + t->w > w || t->y + t->h > h) ok_bounds = 0;
            if (t->w <= 0 || t->h <= 0 || t->w > ts || t->h > ts) ok_size = 0;
        }
        CHECK(area == (long)w * h, "%dx%d/%d 面积和应等于 %ld，实际 %ld", w, h, ts, (long)w * h, area);
        CHECK(ok_bounds, "%dx%d/%d 存在越界块", w, h, ts);
        CHECK(ok_size, "%dx%d/%d 存在非法尺寸块", w, h, ts);

        /* 边缘块应小于 ts */
        int has_edge = (w % ts) != 0 || (h % ts) != 0;
        if (has_edge) {
            int found = 0;
            for (int i = 0; i < n; i++)
                if (tiles[i].w < ts || tiles[i].h < ts) found = 1;
            CHECK(found, "%dx%d/%d 应存在不满的边缘块", w, h, ts);
        }
        img_free_tiles(tiles);
    }
}

/* ---------------- 4. halo 邻域提取 ---------------- */

static void test_extract(void) {
    section("halo 邻域提取：中心对齐、边界钳制");
    img_t img;
    CHECK(make_image(20, 15, 3, 11, &img) == 0, "生成图像失败");

    /* 中心区域：halo 内的像素必须等于原图对应位置 */
    uint8_t pad[64 * 64 * 3];
    CHECK(img_extract_padded(&img, 8, 6, 4, 3, 1, pad) == 0, "提取失败");
    int ok = 1;
    for (int py = 0; py < 3 + 2; py++) {
        for (int px = 0; px < 4 + 2; px++) {
            int sx = 8 - 1 + px, sy = 6 - 1 + py;
            const uint8_t *a = pad + ((size_t)py * (4 + 2) + px) * 3;
            const uint8_t *b = img.px + ((size_t)sy * img.w + sx) * 3;
            if (memcmp(a, b, 3) != 0) ok = 0;
        }
    }
    CHECK(ok, "中心区域 halo 像素与原图不一致");

    /* 左上角：halo 越界部分应钳制到边界像素 */
    CHECK(img_extract_padded(&img, 0, 0, 4, 4, 1, pad) == 0, "提取失败");
    ok = 1;
    for (int py = 0; py < 6; py++) {
        for (int px = 0; px < 6; px++) {
            int sx = px - 1, sy = py - 1;
            if (sx < 0) sx = 0;
            if (sy < 0) sy = 0;
            const uint8_t *a = pad + ((size_t)py * 6 + px) * 3;
            const uint8_t *b = img.px + ((size_t)sy * img.w + sx) * 3;
            if (memcmp(a, b, 3) != 0) ok = 0;
        }
    }
    CHECK(ok, "边界 halo 钳制不正确");

    /* 越界提取应被拒绝 */
    CHECK(img_extract_padded(&img, 18, 0, 4, 4, 1, pad) == -EINVAL, "越界提取应被拒绝");

    img_free(&img);
}

/* ---------------- 5. 分块并行 vs 整图串行 ---------------- */

static void test_parallel_equals_serial(void) {
    section("分块并行结果与整图串行结果逐像素一致");
    struct { int w, h, ch; } imgs[] = {
        { 64, 48, 3 },  { 1000, 700, 3 }, { 37, 29, 3 },  { 1, 1, 3 },
        { 300, 1, 3 },  { 1, 300, 3 },    { 255, 257, 3 }, { 128, 128, 1 },
        { 513, 97, 1 },
    };
    int tile_sizes[] = { 1, 3, 8, 16, 64, 128, 256 };
    op_t ops[] = { OP_GRAY, OP_INVERT, OP_BLUR, OP_SOBEL };

    int combos = 0, bad = 0;
    for (size_t i = 0; i < sizeof imgs / sizeof imgs[0]; i++) {
        img_t src;
        if (make_image(imgs[i].w, imgs[i].h, imgs[i].ch, (uint32_t)(i + 1), &src) != 0) {
            CHECK(0, "生成 %dx%d 失败", imgs[i].w, imgs[i].h);
            continue;
        }
        printf("  图像 %4dx%-4d ch=%d ...\n", imgs[i].w, imgs[i].h, imgs[i].ch);
        fflush(stdout);
        for (size_t k = 0; k < sizeof ops / sizeof ops[0]; k++) {
            img_t serial;
            int rc = img_process(&src, ops[k], &serial);
            CHECK(rc == 0, "串行处理失败");
            if (rc) continue;

            for (size_t t = 0; t < sizeof tile_sizes / sizeof tile_sizes[0]; t++) {
                /* 大图跳过极小块边长，避免测试耗时过长 */
                if ((long)imgs[i].w * imgs[i].h > 100000 && tile_sizes[t] < 16) continue;
                img_t par;
                if (getenv("IMG_TRACE")) {
                    printf("    op=%s tile=%d\n", op_name(ops[k]), tile_sizes[t]);
                    fflush(stdout);
                }
                rc = parallel_process(&src, ops[k], tile_sizes[t], &par);
                combos++;
                if (rc) {
                    bad++;
                    printf("  [FAIL] %dx%d op=%s tile=%d 并行流程失败 rc=%d\n", imgs[i].w, imgs[i].h,
                           op_name(ops[k]), tile_sizes[t], rc);
                    continue;
                }
                img_cmp_t r;
                img_compare(&serial, &par, &r);
                if (!r.identical) {
                    bad++;
                    printf("  [FAIL] %dx%d op=%s tile=%d 结果不一致：%ld 像素不同，最大差 %d\n",
                           imgs[i].w, imgs[i].h, op_name(ops[k]), tile_sizes[t], r.diff_pixels,
                           r.max_diff);
                }
                img_free(&par);
            }
            img_free(&serial);
        }
        img_free(&src);
    }
    printf("  共验证 %d 组（图像尺寸 x 操作 x 块边长）\n", combos);
    CHECK(bad == 0, "%d 组结果不一致", bad);
}

/* ---------------- 6. 负对照：不做 halo 必然出错 ---------------- */

static void test_negative_control(void) {
    section("负对照：邻域操作若不读取 halo 必然与串行结果不同");
    img_t src;
    CHECK(make_image(200, 150, 3, 99, &src) == 0, "生成图像失败");

    img_t serial;
    CHECK(img_process(&src, OP_BLUR, &serial) == 0, "串行处理失败");

    /* 故意用 halo=0 做分块模糊 */
    tile_t *tiles = NULL;
    int n = 0;
    CHECK(img_plan_tiles(src.w, src.h, 32, &tiles, &n) == 0, "切块失败");
    img_t wrong;
    CHECK(img_alloc(src.w, src.h, 3, &wrong) == 0, "分配失败");
    for (int i = 0; i < n; i++) {
        const tile_t *t = &tiles[i];
        uint8_t *pad = (uint8_t *)malloc((size_t)t->w * t->h * 3);
        uint8_t *res = (uint8_t *)malloc((size_t)t->w * t->h * 3);
        img_extract_padded(&src, t->x, t->y, t->w, t->h, 0, pad);
        op_apply(OP_BLUR, pad, t->w, t->h, 3, 0, t->w, t->h, res);
        img_blit(&wrong, t, res);
        free(pad);
        free(res);
    }
    img_free_tiles(tiles);

    img_cmp_t r;
    img_compare(&serial, &wrong, &r);
    CHECK(!r.identical, "不带 halo 的模糊不应与串行结果一致（否则测试无意义）");
    printf("  不带 halo 时差异像素: %ld，最大差 %d（说明 halo 是必要的）\n", r.diff_pixels, r.max_diff);

    img_free(&src);
    img_free(&serial);
    img_free(&wrong);
}

/* ---------------- 7. 比对工具 ---------------- */

static void test_compare(void) {
    section("图像比对");
    img_t a, b;
    CHECK(make_image(32, 32, 3, 5, &a) == 0, "生成失败");
    CHECK(img_clone(&a, &b) == 0, "克隆失败");
    img_cmp_t r;
    img_compare(&a, &b, &r);
    CHECK(r.identical && r.diff_pixels == 0 && r.max_diff == 0, "相同图像应完全一致");

    b.px[100] = (uint8_t)(b.px[100] + 10);
    img_compare(&a, &b, &r);
    CHECK(!r.identical && r.diff_pixels == 1 && r.max_diff == 10, "单像素差异统计错误");

    img_t c;
    CHECK(make_image(16, 16, 3, 5, &c) == 0, "生成失败");
    img_compare(&a, &c, &r);
    CHECK(!r.identical && r.diff_pixels == -1, "尺寸不同应报告不一致");

    img_free(&a);
    img_free(&b);
    img_free(&c);
}

static void test_compressed_inputs(void) {
    section("PNG / JPEG 解码为统一 RGB 像素");
    enum { W = 70, H = 67 };
    char png_path[1024], jpeg_path[1024];
    snprintf(png_path, sizeof png_path, "%s/input.png", g_dir);
    snprintf(jpeg_path, sizeof jpeg_path, "%s/input.jpg", g_dir);
    uint8_t rgba[W * H * 4];
    for (int i = 0; i < W * H; i++) {
        rgba[4 * i] = (uint8_t)i;
        rgba[4 * i + 1] = 40;
        rgba[4 * i + 2] = 80;
        rgba[4 * i + 3] = (i % 2) ? 0 : 255;
    }
    png_image png = {.version = PNG_IMAGE_VERSION, .width = W, .height = H,
                     .format = PNG_FORMAT_RGBA};
    CHECK(png_image_write_to_file(&png, png_path, 0, rgba, 0, NULL), "生成透明 PNG 失败");
    img_t decoded = {0};
    CHECK(img_load(png_path, &decoded) == 0, "无法读取透明 PNG");
    CHECK(decoded.w == W && decoded.h == H && decoded.channels == 3, "PNG 输出几何错误");
    CHECK(decoded.px && memcmp(decoded.px, (uint8_t[]){0, 40, 80, 255, 255, 255}, 6) == 0,
          "PNG 颜色或透明背景错误");
    img_free(&decoded);

    FILE *jpeg = fopen(jpeg_path, "wb");
    CHECK(jpeg, "无法创建 JPEG 测试文件");
    if (!jpeg) return;
    struct jpeg_compress_struct encoder;
    struct jpeg_error_mgr error;
    encoder.err = jpeg_std_error(&error);
    jpeg_create_compress(&encoder);
    jpeg_stdio_dest(&encoder, jpeg);
    encoder.image_width = W;
    encoder.image_height = H;
    encoder.input_components = 3;
    encoder.in_color_space = JCS_RGB;
    jpeg_set_defaults(&encoder);
    jpeg_simple_progression(&encoder);
    jpeg_start_compress(&encoder, TRUE);
    uint8_t rgb[W * 3];
    for (int x = 0; x < W; x++) memcpy(rgb + x * 3, (uint8_t[]){20, 80, 140}, 3);
    while (encoder.next_scanline < encoder.image_height) {
        JSAMPROW row = rgb;
        jpeg_write_scanlines(&encoder, &row, 1);
    }
    jpeg_finish_compress(&encoder);
    jpeg_destroy_compress(&encoder);
    fclose(jpeg);

    CHECK(img_load(jpeg_path, &decoded) == 0, "无法读取渐进 JPEG");
    CHECK(decoded.w == W && decoded.h == H && decoded.channels == 3, "JPEG 输出几何错误");
    CHECK(decoded.px && abs(decoded.px[0] - 20) <= 3 && abs(decoded.px[1] - 80) <= 3 &&
          abs(decoded.px[2] - 140) <= 3, "JPEG 颜色错误");
    img_free(&decoded);
    const uint8_t short_png[] = {137, 'P', 'N', 'G', 13, 10, 26, 10};
    const uint8_t short_jpeg[] = {0xff, 0xd8, 0xff};
    img_fmt_t fmt;
    CHECK(img_from_mem(short_png, sizeof short_png, &decoded, &fmt) != 0 &&
          fmt == IMG_FMT_PNG && !decoded.px, "应拒绝截断 PNG");
    CHECK(img_from_mem(short_jpeg, sizeof short_jpeg, &decoded, &fmt) != 0 &&
          fmt == IMG_FMT_JPEG && !decoded.px, "应拒绝截断 JPEG");
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1) str_copy(g_dir, sizeof g_dir, argv[1]);
    printf("图像模块单元测试，工作目录: %s\n", g_dir);

    test_basic();
    test_codec();
    test_compressed_inputs();
    test_tiles();
    test_extract();
    test_parallel_equals_serial();
    test_negative_control();
    test_compare();

    printf("\n================ 汇总 ================\n");
    printf("通过 %d 项，失败 %d 项\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
