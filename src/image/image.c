/* image.c —— 图像编解码、切块拼接与处理算法实现（同学 C） */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "image.h"

#include "common.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include <png.h>

/* ---------------- 小工具 ---------------- */

static inline int clampi(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* 整数平方根（避免浮点在不同平台上的舍入差异，保证分块与串行结果一致） */
static int isqrt(int n) {
    if (n <= 0) return 0;
    int x = n;
    int y = (x + 1) / 2;
    while (y < x) {
        x = y;
        y = (x + n / x) / 2;
    }
    return x;
}

static inline uint8_t gray_of(const uint8_t *p, int channels) {
    if (channels == 1) return p[0];
    /* 整数近似：0.299R + 0.587G + 0.114B */
    return (uint8_t)((p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8);
}

static uint32_t le32(const uint8_t *d) {
    return (uint32_t)d[0] | ((uint32_t)d[1] << 8) | ((uint32_t)d[2] << 16) | ((uint32_t)d[3] << 24);
}
static uint16_t le16(const uint8_t *d) { return (uint16_t)(d[0] | (d[1] << 8)); }
static void put_le32(uint8_t *d, uint32_t v) {
    d[0] = (uint8_t)(v & 0xFF);
    d[1] = (uint8_t)((v >> 8) & 0xFF);
    d[2] = (uint8_t)((v >> 16) & 0xFF);
    d[3] = (uint8_t)((v >> 24) & 0xFF);
}
static void put_le16(uint8_t *d, uint16_t v) {
    d[0] = (uint8_t)(v & 0xFF);
    d[1] = (uint8_t)((v >> 8) & 0xFF);
}

/* ---------------- 内存管理 ---------------- */

int img_alloc(int w, int h, int channels, img_t *out) {
    if (!out || w <= 0 || h <= 0 || (channels != 1 && channels != 3)) return -EINVAL;
    size_t n = (size_t)w * (size_t)h * (size_t)channels;
    uint8_t *px = (uint8_t *)calloc(1, n);
    if (!px) return -ENOMEM;
    out->w = w;
    out->h = h;
    out->channels = channels;
    out->px = px;
    return 0;
}

void img_free(img_t *img) {
    if (!img) return;
    free(img->px);
    img->px = NULL;
    img->w = img->h = img->channels = 0;
}

int img_clone(const img_t *src, img_t *dst) {
    if (!src || !dst) return -EINVAL;
    int rc = img_alloc(src->w, src->h, src->channels, dst);
    if (rc) return rc;
    memcpy(dst->px, src->px, (size_t)src->w * src->h * src->channels);
    return 0;
}

/* ---------------- 格式识别 ---------------- */

img_fmt_t img_detect(const void *data, size_t len) {
    const uint8_t *d = (const uint8_t *)data;
    if (!d) return IMG_FMT_UNKNOWN;
    if (len >= 8 && png_sig_cmp(d, 0, 8) == 0) return IMG_FMT_PNG;
    if (len >= 2 && d[0] == 0xff && d[1] == 0xd8) return IMG_FMT_JPEG;
    if (len >= 2 && d[0] == 'P' && (d[1] == '6' || d[1] == '5')) return (d[1] == '6') ? IMG_FMT_PPM : IMG_FMT_PGM;
    if (len >= 2 && d[0] == 'B' && d[1] == 'M') return IMG_FMT_BMP;
    return IMG_FMT_UNKNOWN;
}

const char *img_fmt_name(img_fmt_t fmt) {
    switch (fmt) {
        case IMG_FMT_PPM: return "PPM(P6)";
        case IMG_FMT_PGM: return "PGM(P5)";
        case IMG_FMT_BMP: return "BMP24";
        case IMG_FMT_PNG: return "PNG";
        case IMG_FMT_JPEG: return "JPEG";
        default:          return "未知";
    }
}

/* ---------------- PNM 解码 / 编码 ---------------- */

static int pnm_read_int(const uint8_t *d, size_t len, size_t *off, int *out) {
    while (*off < len) {
        if (d[*off] == '#') {
            while (*off < len && d[*off] != '\n') (*off)++;
        } else if (isspace(d[*off])) {
            (*off)++;
        } else {
            break;
        }
    }
    if (*off >= len) return -EINVAL;
    int v = 0, digits = 0;
    while (*off < len && isdigit(d[*off])) {
        v = v * 10 + (d[*off] - '0');
        (*off)++;
        digits++;
        if (v > (1 << 24)) return -EINVAL;
    }
    if (!digits) return -EINVAL;
    *out = v;
    return 0;
}

static int pnm_decode(const uint8_t *d, size_t len, img_t *out) {
    if (len < 2 || d[0] != 'P') return -EINVAL;
    int channels = (d[1] == '6') ? 3 : 1;
    if (d[1] != '6' && d[1] != '5') return -EINVAL;
    size_t off = 2;
    int w = 0, h = 0, maxv = 0;
    if (pnm_read_int(d, len, &off, &w)) return -EINVAL;
    if (pnm_read_int(d, len, &off, &h)) return -EINVAL;
    if (pnm_read_int(d, len, &off, &maxv)) return -EINVAL;
    if (w <= 0 || h <= 0 || maxv <= 0 || maxv > 65535) return -EINVAL;
    if (off >= len) return -EINVAL;
    off++; /* 头部与数据之间恰好一个空白字符 */

    size_t need = (size_t)w * (size_t)h * (size_t)channels;
    size_t bpp = (maxv > 255) ? 2 : 1;
    if (len - off < need * bpp) return -EINVAL;

    int rc = img_alloc(w, h, channels, out);
    if (rc) return rc;
    const uint8_t *p = d + off;
    if (bpp == 1 && maxv == 255) {
        memcpy(out->px, p, need);
    } else {
        for (size_t i = 0; i < need; i++) {
            int v = (bpp == 2) ? ((p[i * 2] << 8) | p[i * 2 + 1]) : p[i];
            out->px[i] = (uint8_t)((v * 255) / maxv);
        }
    }
    return 0;
}

static int pnm_encode(const img_t *img, int channels, uint8_t **out, size_t *len) {
    size_t pixels = (size_t)img->w * (size_t)img->h;
    size_t n = pixels * (size_t)channels;
    char header[64];
    int hlen = snprintf(header, sizeof header, "P%c\n%d %d\n255\n", channels == 3 ? '6' : '5', img->w,
                        img->h);
    if (hlen < 0) return -EINVAL;
    uint8_t *buf = (uint8_t *)malloc((size_t)hlen + n);
    if (!buf) return -ENOMEM;
    memcpy(buf, header, (size_t)hlen);

    uint8_t *dst = buf + hlen;
    if (img->channels == channels) {
        memcpy(dst, img->px, n);
    } else if (channels == 3) {
        /* 灰度 -> RGB：复制到三个通道 */
        for (size_t i = 0; i < pixels; i++) {
            uint8_t g = img->px[i * img->channels];
            dst[i * 3] = dst[i * 3 + 1] = dst[i * 3 + 2] = g;
        }
    } else {
        /* RGB -> 灰度：按整数权重取亮度 */
        for (size_t i = 0; i < pixels; i++) {
            const uint8_t *p = img->px + i * img->channels;
            dst[i] = (uint8_t)((p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8);
        }
    }
    *out = buf;
    *len = (size_t)hlen + n;
    return 0;
}

/* ---------------- BMP24 解码 / 编码 ---------------- */

static int bmp_decode(const uint8_t *d, size_t len, img_t *out) {
    if (len < 54 || d[0] != 'B' || d[1] != 'M') return -EINVAL;
    uint32_t data_off = le32(d + 10);
    uint32_t dib_size = le32(d + 14);
    if (dib_size < 40) return -ENOTSUP;
    int32_t width = (int32_t)le32(d + 18);
    int32_t height = (int32_t)le32(d + 22);
    uint16_t bpp = le16(d + 28);
    uint32_t comp = le32(d + 30);
    if (bpp != 24 || comp != 0) return -ENOTSUP;
    int flip = 1;
    if (height < 0) { height = -height; flip = 0; }
    if (width <= 0 || height <= 0 || width > 32768 || height > 32768) return -EINVAL;

    size_t row_bytes = ((size_t)width * 3 + 3) / 4 * 4;
    if ((size_t)data_off + row_bytes * (size_t)height > len) return -EINVAL;

    int rc = img_alloc(width, height, 3, out);
    if (rc) return rc;
    const uint8_t *base = d + data_off;
    for (int y = 0; y < height; y++) {
        int src_row = flip ? (height - 1 - y) : y;
        const uint8_t *row = base + (size_t)src_row * row_bytes;
        uint8_t *dst = out->px + (size_t)y * width * 3;
        for (int x = 0; x < width; x++) {
            dst[x * 3 + 0] = row[x * 3 + 2]; /* R */
            dst[x * 3 + 1] = row[x * 3 + 1]; /* G */
            dst[x * 3 + 2] = row[x * 3 + 0]; /* B */
        }
    }
    return 0;
}

static int bmp_encode(const img_t *img, uint8_t **out, size_t *len) {
    size_t row_bytes = ((size_t)img->w * 3 + 3) / 4 * 4;
    size_t data_size = row_bytes * (size_t)img->h;
    size_t total = 54 + data_size;
    uint8_t *buf = (uint8_t *)calloc(1, total);
    if (!buf) return -ENOMEM;

    buf[0] = 'B';
    buf[1] = 'M';
    put_le32(buf + 2, (uint32_t)total);
    put_le32(buf + 10, 54);
    put_le32(buf + 14, 40);
    put_le32(buf + 18, (uint32_t)img->w);
    put_le32(buf + 22, (uint32_t)img->h); /* 正数：自下而上 */
    put_le16(buf + 26, 1);
    put_le16(buf + 28, 24);
    put_le32(buf + 30, 0);
    put_le32(buf + 34, (uint32_t)data_size);
    put_le32(buf + 38, 2835);
    put_le32(buf + 42, 2835);

    uint8_t *data = buf + 54;
    for (int y = 0; y < img->h; y++) {
        int src_row = img->h - 1 - y;
        const uint8_t *src = img->px + (size_t)src_row * img->w * img->channels;
        uint8_t *dst = data + (size_t)y * row_bytes;
        for (int x = 0; x < img->w; x++) {
            uint8_t r, g, b;
            if (img->channels == 3) {
                r = src[x * 3 + 0];
                g = src[x * 3 + 1];
                b = src[x * 3 + 2];
            } else {
                r = g = b = src[x];
            }
            dst[x * 3 + 0] = b;
            dst[x * 3 + 1] = g;
            dst[x * 3 + 2] = r;
        }
    }
    *out = buf;
    *len = total;
    return 0;
}

/* ---------------- PNG / JPEG 输入 ---------------- */

#define MAX_COMPRESSED_IMAGE_PIXELS (16u * 1024u * 1024u)

static int compressed_image_size(uint32_t w, uint32_t h) {
    if (!w || !h) return -EINVAL;
    if (w > MAX_COMPRESSED_IMAGE_PIXELS / h) return -E2BIG;
    return 0;
}

static int png_decode(const void *data, size_t len, img_t *out) {
    png_image png = { .version = PNG_IMAGE_VERSION };
    img_t decoded = {0};
    int rc = -EINVAL;
    if (!png_image_begin_read_from_memory(&png, data, len)) goto done;
    rc = compressed_image_size(png.width, png.height);
    if (rc) goto done;
    rc = img_alloc((int)png.width, (int)png.height, 3, &decoded);
    if (rc) goto done;
    png.format = PNG_FORMAT_RGB;
    png_color white = {255, 255, 255};
    if (!png_image_finish_read(&png, &white, decoded.px, 0, NULL)) {
        img_free(&decoded);
        rc = -EINVAL;
    }
done:
    png_image_free(&png);
    if (!rc) *out = decoded;
    return rc;
}

typedef struct {
    struct jpeg_error_mgr base;
    jmp_buf jump;
} jpeg_error_t;

typedef struct {
    struct jpeg_decompress_struct decoder;
    jpeg_error_t error;
    img_t decoded;
} jpeg_input_t;

static void jpeg_fail(j_common_ptr decoder) {
    jpeg_error_t *error = (jpeg_error_t *)decoder->err;
    longjmp(error->jump, 1);
}

static void jpeg_message(j_common_ptr decoder, int level) {
    /* libjpeg can otherwise substitute pixels for truncated input. */
    if (level < 0) jpeg_fail(decoder);
}

static int jpeg_decode(const void *data, size_t len, img_t *out) {
    if (len > ULONG_MAX) return -E2BIG;
    /* Keep mutable decoder state valid after longjmp. */
    jpeg_input_t *input = calloc(1, sizeof *input);
    if (!input) return -ENOMEM;
    struct jpeg_decompress_struct *decoder = &input->decoder;
    decoder->err = jpeg_std_error(&input->error.base);
    decoder->err->error_exit = jpeg_fail;
    decoder->err->emit_message = jpeg_message;
    int rc;
    if (setjmp(input->error.jump)) {
        rc = -EINVAL;
        goto done;
    }
    jpeg_create_decompress(decoder);
    jpeg_mem_src(decoder, data, (unsigned long)len);
    jpeg_read_header(decoder, TRUE);
    rc = compressed_image_size(decoder->image_width, decoder->image_height);
    if (rc) goto done;
    decoder->out_color_space = JCS_RGB;
    jpeg_start_decompress(decoder);
    rc = img_alloc((int)decoder->output_width, (int)decoder->output_height, 3, &input->decoded);
    if (rc) goto done;
    size_t stride = (size_t)decoder->output_width * 3;
    while (decoder->output_scanline < decoder->output_height) {
        JSAMPROW row = input->decoded.px + (size_t)decoder->output_scanline * stride;
        if (jpeg_read_scanlines(decoder, &row, 1) != 1) {
            rc = -EINVAL;
            goto done;
        }
    }
    jpeg_finish_decompress(decoder);
done:
    jpeg_destroy_decompress(decoder);
    if (!rc) *out = input->decoded;
    else img_free(&input->decoded);
    free(input);
    return rc;
}

/* ---------------- 统一编解码接口 ---------------- */

int img_from_mem(const void *data, size_t len, img_t *out, img_fmt_t *fmt_out) {
    if (!data || !out) return -EINVAL;
    img_fmt_t fmt = img_detect(data, len);
    if (fmt_out) *fmt_out = fmt;
    switch (fmt) {
        case IMG_FMT_PPM:
        case IMG_FMT_PGM: return pnm_decode((const uint8_t *)data, len, out);
        case IMG_FMT_BMP: return bmp_decode((const uint8_t *)data, len, out);
        case IMG_FMT_PNG: return png_decode(data, len, out);
        case IMG_FMT_JPEG: return jpeg_decode(data, len, out);
        default:          return -ENOTSUP;
    }
}

int img_to_mem(const img_t *img, img_fmt_t fmt, uint8_t **out, size_t *len) {
    if (!img || !out || !len) return -EINVAL;
    switch (fmt) {
        case IMG_FMT_PPM: return pnm_encode(img, 3, out, len);
        case IMG_FMT_PGM: return pnm_encode(img, 1, out, len);
        case IMG_FMT_BMP: return bmp_encode(img, out, len);
        default:          return -ENOTSUP;
    }
}

int img_load(const char *path, img_t *out) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -errno;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return -EIO; }
    long size = ftell(fp);
    if (size <= 0) { fclose(fp); return -EINVAL; }
    rewind(fp);
    uint8_t *buf = (uint8_t *)malloc((size_t)size);
    if (!buf) { fclose(fp); return -ENOMEM; }
    size_t got = fread(buf, 1, (size_t)size, fp);
    fclose(fp);
    if (got != (size_t)size) { free(buf); return -EIO; }
    int rc = img_from_mem(buf, got, out, NULL);
    free(buf);
    return rc;
}

int img_save(const char *path, const img_t *img, img_fmt_t fmt) {
    uint8_t *buf = NULL;
    size_t len = 0;
    int rc = img_to_mem(img, fmt, &buf, &len);
    if (rc) return rc;
    FILE *fp = fopen(path, "wb");
    if (!fp) { free(buf); return -errno; }
    size_t w = fwrite(buf, 1, len, fp);
    fclose(fp);
    free(buf);
    return (w == len) ? 0 : -EIO;
}

/* ---------------- 处理操作元信息 ---------------- */

const char *op_name(op_t op) {
    switch (op) {
        case OP_GRAY:   return "gray";
        case OP_INVERT: return "invert";
        case OP_BLUR:   return "blur";
        case OP_SOBEL:  return "sobel";
        default:        return "none";
    }
}

const char *op_desc(op_t op) {
    switch (op) {
        case OP_GRAY:   return "灰度化";
        case OP_INVERT: return "反色";
        case OP_BLUR:   return "3x3 均值模糊";
        case OP_SOBEL:  return "Sobel 边缘检测";
        default:        return "无操作";
    }
}

op_t op_from_name(const char *name) {
    if (!name) return OP_NONE;
    if (str_eq(name, "gray") || str_eq(name, "grey") || str_eq(name, "灰度")) return OP_GRAY;
    if (str_eq(name, "invert") || str_eq(name, "反色")) return OP_INVERT;
    if (str_eq(name, "blur") || str_eq(name, "模糊")) return OP_BLUR;
    if (str_eq(name, "sobel") || str_eq(name, "edge") || str_eq(name, "边缘")) return OP_SOBEL;
    return OP_NONE;
}

int op_is_valid(op_t op) { return op == OP_GRAY || op == OP_INVERT || op == OP_BLUR || op == OP_SOBEL; }

int op_radius(op_t op) {
    switch (op) {
        case OP_BLUR:
        case OP_SOBEL: return 1;
        default:       return 0;
    }
}

int op_out_channels(op_t op, int in_channels) {
    switch (op) {
        case OP_GRAY:
        case OP_SOBEL: return 1;
        default:       return in_channels;
    }
}

/* ---------------- 核心处理 ---------------- */

static const int SOBEL_X[3][3] = { { -1, 0, 1 }, { -2, 0, 2 }, { -1, 0, 1 } };
static const int SOBEL_Y[3][3] = { { -1, -2, -1 }, { 0, 0, 0 }, { 1, 2, 1 } };

void op_apply(op_t op, const uint8_t *in, int in_w, int in_h, int in_channels, int halo, int out_w,
              int out_h, uint8_t *out) {
    int oc = op_out_channels(op, in_channels);
    for (int oy = 0; oy < out_h; oy++) {
        int iy = oy + halo;
        for (int ox = 0; ox < out_w; ox++) {
            int ix = ox + halo;
            const uint8_t *p = in + ((size_t)iy * in_w + ix) * in_channels;
            uint8_t *o = out + ((size_t)oy * out_w + ox) * oc;
            switch (op) {
                case OP_GRAY:
                    o[0] = gray_of(p, in_channels);
                    break;
                case OP_INVERT:
                    for (int c = 0; c < in_channels; c++) o[c] = (uint8_t)(255 - p[c]);
                    break;
                case OP_BLUR: {
                    for (int c = 0; c < in_channels; c++) {
                        int sum = 0;
                        for (int dy = -1; dy <= 1; dy++) {
                            int yy = clampi(iy + dy, 0, in_h - 1);
                            for (int dx = -1; dx <= 1; dx++) {
                                int xx = clampi(ix + dx, 0, in_w - 1);
                                sum += in[((size_t)yy * in_w + xx) * in_channels + c];
                            }
                        }
                        o[c] = (uint8_t)(sum / 9);
                    }
                    break;
                }
                case OP_SOBEL: {
                    int gx = 0, gy = 0;
                    for (int dy = -1; dy <= 1; dy++) {
                        int yy = clampi(iy + dy, 0, in_h - 1);
                        for (int dx = -1; dx <= 1; dx++) {
                            int xx = clampi(ix + dx, 0, in_w - 1);
                            int g = gray_of(in + ((size_t)yy * in_w + xx) * in_channels, in_channels);
                            gx += g * SOBEL_X[dy + 1][dx + 1];
                            gy += g * SOBEL_Y[dy + 1][dx + 1];
                        }
                    }
                    int mag = isqrt(gx * gx + gy * gy);
                    o[0] = (uint8_t)(mag > 255 ? 255 : mag);
                    break;
                }
                default:
                    break;
            }
        }
    }
}

int img_process(const img_t *src, op_t op, img_t *dst) {
    if (!src || !dst || !op_is_valid(op)) return -EINVAL;
    int oc = op_out_channels(op, src->channels);
    img_t out;
    int rc = img_alloc(src->w, src->h, oc, &out);
    if (rc) return rc;
    op_apply(op, src->px, src->w, src->h, src->channels, 0, src->w, src->h, out.px);
    *dst = out;
    return 0;
}

/* ---------------- 切块与拼接 ---------------- */

int img_plan_tiles(int w, int h, int tile_size, tile_t **tiles, int *count) {
    if (!tiles || !count || w <= 0 || h <= 0 || tile_size <= 0) return -EINVAL;
    int gx = (w + tile_size - 1) / tile_size;
    int gy = (h + tile_size - 1) / tile_size;
    int n = gx * gy;
    tile_t *t = (tile_t *)calloc((size_t)n, sizeof(tile_t));
    if (!t) return -ENOMEM;
    int idx = 0;
    for (int ty = 0; ty < gy; ty++) {
        for (int tx = 0; tx < gx; tx++) {
            t[idx].idx = idx;
            t[idx].x = tx * tile_size;
            t[idx].y = ty * tile_size;
            t[idx].w = (t[idx].x + tile_size <= w) ? tile_size : (w - t[idx].x);
            t[idx].h = (t[idx].y + tile_size <= h) ? tile_size : (h - t[idx].y);
            idx++;
        }
    }
    *tiles = t;
    *count = n;
    return 0;
}

void img_free_tiles(tile_t *tiles) { free(tiles); }

int img_extract_padded(const img_t *img, int x, int y, int w, int h, int halo, uint8_t *out) {
    if (!img || !out) return -EINVAL;
    if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > img->w || y + h > img->h) return -EINVAL;
    int pw = w + 2 * halo;
    int ph = h + 2 * halo;
    for (int py = 0; py < ph; py++) {
        int sy = clampi(y - halo + py, 0, img->h - 1);
        for (int px = 0; px < pw; px++) {
            int sx = clampi(x - halo + px, 0, img->w - 1);
            memcpy(out + ((size_t)py * pw + px) * img->channels,
                   img->px + ((size_t)sy * img->w + sx) * img->channels, (size_t)img->channels);
        }
    }
    return 0;
}

int img_blit(img_t *dst, const tile_t *t, const uint8_t *px) {
    if (!dst || !t || !px) return -EINVAL;
    if (t->x < 0 || t->y < 0 || t->w <= 0 || t->h <= 0) return -EINVAL;
    if (t->x + t->w > dst->w || t->y + t->h > dst->h) return -EINVAL;
    for (int row = 0; row < t->h; row++) {
        memcpy(dst->px + ((size_t)(t->y + row) * dst->w + t->x) * dst->channels,
               px + ((size_t)row * t->w) * dst->channels, (size_t)t->w * dst->channels);
    }
    return 0;
}

/* ---------------- 比对 ---------------- */

int img_compare(const img_t *a, const img_t *b, img_cmp_t *out) {
    if (!a || !b || !out) return -EINVAL;
    memset(out, 0, sizeof *out);
    if (a->w != b->w || a->h != b->h || a->channels != b->channels) {
        out->identical = 0;
        out->diff_pixels = -1;
        out->max_diff = 255;
        return 0;
    }
    size_t n = (size_t)a->w * (size_t)a->h;
    long diff = 0;
    int maxd = 0;
    for (size_t i = 0; i < n; i++) {
        int d = 0;
        for (int c = 0; c < a->channels; c++) {
            int v = (int)a->px[i * a->channels + c] - (int)b->px[i * a->channels + c];
            if (v < 0) v = -v;
            if (v > d) d = v;
        }
        if (d) {
            diff++;
            if (d > maxd) maxd = d;
        }
    }
    out->diff_pixels = diff;
    out->max_diff = maxd;
    out->identical = (diff == 0);
    return 0;
}
