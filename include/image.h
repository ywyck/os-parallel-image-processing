/* image.h —— 图像编解码、切块拼接与处理算法（同学 C）
 *
 * 关键约定：op_apply 的输入是"带 halo 的区域"，输出只包含中心区域。
 * 越界坐标一律钳制到输入区域边界，因此：
 *   分块并行（halo 由原图钳制填充）与整图串行（halo=0）结果逐像素一致。
 */
#ifndef OSLAB_IMAGE_H
#define OSLAB_IMAGE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int      w, h;
    int      channels; /* 1 = 灰度, 3 = RGB */
    uint8_t *px;       /* 行优先，w*h*channels 字节 */
} img_t;

typedef enum {
    IMG_FMT_UNKNOWN = 0,
    IMG_FMT_PPM, /* P6 真彩色 */
    IMG_FMT_PGM, /* P5 灰度 */
    IMG_FMT_BMP, /* 24 位未压缩 */
    IMG_FMT_PNG, /* 仅输入 */
    IMG_FMT_JPEG /* 仅输入 */
} img_fmt_t;

/* ---------------- 内存管理 ---------------- */

int  img_alloc(int w, int h, int channels, img_t *out);
void img_free(img_t *img);
int  img_clone(const img_t *src, img_t *dst);

/* ---------------- 编解码 ---------------- */

img_fmt_t   img_detect(const void *data, size_t len);
const char *img_fmt_name(img_fmt_t fmt);

int img_load(const char *path, img_t *out);
int img_save(const char *path, const img_t *img, img_fmt_t fmt);
int img_from_mem(const void *data, size_t len, img_t *out, img_fmt_t *fmt_out);
int img_to_mem(const img_t *img, img_fmt_t fmt, uint8_t **out, size_t *len);

/* ---------------- 处理操作 ---------------- */

typedef enum {
    OP_NONE = 0,
    OP_GRAY = 1,   /* 灰度化（点操作） */
    OP_INVERT = 2, /* 反色（点操作） */
    OP_BLUR = 3,   /* 3x3 均值模糊（邻域操作） */
    OP_SOBEL = 4   /* Sobel 边缘检测（邻域操作） */
} op_t;

const char *op_name(op_t op);
const char *op_desc(op_t op);
op_t        op_from_name(const char *name);
int         op_is_valid(op_t op);
/** 邻域半径：点操作为 0，3x3 卷积为 1。 */
int op_radius(op_t op);
/** 输出通道数：灰度/边缘输出 1 通道，反色/模糊保持原通道数。 */
int op_out_channels(op_t op, int in_channels);

/**
 * 对带 halo 的输入区域做处理，只输出中心区域。
 *   in      : (out_w + 2*halo) x (out_h + 2*halo)，in_channels 通道
 *   out     : out_w x out_h，op_out_channels() 通道
 * 越界坐标钳制到输入区域边界。
 */
void op_apply(op_t op, const uint8_t *in, int in_w, int in_h, int in_channels, int halo,
              int out_w, int out_h, uint8_t *out);

/** 整图串行处理（串行参考实现）。 */
int img_process(const img_t *src, op_t op, img_t *dst);

/* ---------------- 切块与拼接 ---------------- */

typedef struct {
    int idx;
    int x, y, w, h;
} tile_t;

/** 按 tile_size 划分图块；边缘块尺寸不满。 */
int  img_plan_tiles(int w, int h, int tile_size, tile_t **tiles, int *count);
void img_free_tiles(tile_t *tiles);

/** 从原图提取 (x,y,w,h) 及其 halo 邻域，边界钳制。out 需 w*h*channels*(带 halo) 字节。 */
int img_extract_padded(const img_t *img, int x, int y, int w, int h, int halo, uint8_t *out);

/** 把图块像素写入目标图（目标图通道数必须与 px 一致）。 */
int img_blit(img_t *dst, const tile_t *t, const uint8_t *px);

/* ---------------- 比对 ---------------- */

typedef struct {
    int  identical;
    long diff_pixels;
    int  max_diff;
} img_cmp_t;

int img_compare(const img_t *a, const img_t *b, img_cmp_t *out);

#endif /* OSLAB_IMAGE_H */
