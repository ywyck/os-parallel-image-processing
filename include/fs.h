/* fs.h —— 自建 inode 文件系统（同学 B 负责）
 *
 * 磁盘镜像布局（块大小 4096）：
 *   [0]                      超级块
 *   [inode_bitmap_blk ..]   inode 位图
 *   [block_bitmap_blk ..]   数据块位图
 *   [inode_table_blk ..]    inode 表（每 inode 128 字节）
 *   [data_blk ..]           数据区（目录块、文件数据块、间接块）
 *
 * 错误码约定：成功返回 0 或非负值，失败返回负的 errno（如 -ENOENT、-ENOSPC）。
 */
#ifndef OSLAB_FS_H
#define OSLAB_FS_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define FS_BLOCK_SIZE      4096u
#define FS_MAGIC           0x4D46534Fu /* "OSFM" */
#define FS_VERSION         1u
#define FS_ROOT_INO        1u
#define FS_INODE_SIZE      128u
#define FS_DIRENT_SIZE     32u
#define FS_NAME_MAX        27u
#define FS_DIRECT          12u
#define FS_INDIRECT_PTRS   (FS_BLOCK_SIZE / 4u) /* 1024 */

#define FS_MODE_FREE 0u
#define FS_MODE_FILE 1u
#define FS_MODE_DIR  2u

/* 打开标志 */
#define FS_O_RDONLY 0x01u
#define FS_O_WRONLY 0x02u
#define FS_O_RDWR   0x03u
#define FS_O_CREAT  0x10u
#define FS_O_TRUNC  0x20u
#define FS_O_APPEND 0x40u
/** 关闭时写入 commit_flag + 内容校验和，用于"安全提交"。 */
#define FS_O_COMMIT 0x80u

/* ---------------- 生命周期 ---------------- */

/** 格式化一个新镜像（会覆盖同名文件）。 */
int fs_format(const char *image, uint32_t total_blocks, uint32_t inode_count);

/** 挂载镜像；镜像必须已存在。 */
int fs_mount(const char *image);
/* Inspection mounts skip recovery and preserve disk evidence; unmount only closes. */
int fs_mount_readonly(const char *image);
int fs_mount_check(const char *image);
/* Locked filesystem-level export, not an application-level snapshot.
 * Returns negative errno; parent-directory sync failure may occur after publication. */
int fs_export_image(const char *destination);

/** 卸载：同步数据、标记干净关闭。 */
int fs_unmount(void);

int fs_is_mounted(void);

/** 把内存中的元数据与缓存刷回镜像文件。 */
int fs_sync(void);

/** 镜像文件路径（未挂载返回 NULL）。 */
const char *fs_image_path(void);

/* ---------------- 元数据查询 ---------------- */

typedef struct {
    uint32_t ino;
    uint16_t mode;
    uint16_t nlink;
    uint32_t size;
    uint32_t blocks;
    uint32_t atime;
    uint32_t mtime;
    uint32_t ctime;
    uint32_t commit_flag;
    uint32_t checksum;
} fs_stat_t;

typedef struct {
    uint32_t block_size;
    uint32_t total_blocks;
    uint32_t free_blocks;
    uint32_t inode_count;
    uint32_t free_inodes;
} fs_space_t;

/* Read-only in-memory observation. Each call is independently consistent under
 * G.lock, not a disk consistency check or an application transaction snapshot.
 * All APIs return 0 on success, -EINVAL for bad arguments, -ENODEV when unmounted;
 * output buffers are unchanged on failure. No internal pointers are returned. */
typedef struct {
    uint32_t start_block, block_count;
} fs_layout_region_t;

typedef struct {
    uint64_t mount_generation;
    uint32_t magic, version, block_size, total_blocks;
    uint32_t inode_size, inode_count, root_ino, free_blocks, free_inodes;
    fs_layout_region_t superblock, inode_bitmap, block_bitmap, inode_table, data;
} fs_layout_snapshot_t;

#define FS_INSPECT_MAX_ITEMS 4096u
typedef struct {
    uint64_t mount_generation;
    uint32_t start, count, allocated_count, free_count;
} fs_range_snapshot_t;

#define FS_INSPECT_MAX_BUCKETS 512u
#define FS_INSPECT_MAX_SCAN 1048576u
typedef struct { uint32_t start, count, allocated_count, free_count; } fs_bitmap_bucket_t;
typedef struct {
    uint64_t mount_generation;
    uint32_t start, count, allocated_count, free_count, bucket_count;
} fs_bucket_snapshot_t;
/* One locked snapshot; capacity counts bucket slots. count=0 is rejected.
 * -ENODEV when unmounted, -EINVAL for invalid bounds; failure leaves outputs intact. */
int fs_inspect_block_buckets(uint32_t start, uint32_t count, uint32_t requested_buckets,
    fs_bitmap_bucket_t *buckets, size_t capacity, fs_bucket_snapshot_t *out);
int fs_inspect_inode_buckets(uint32_t start, uint32_t count, uint32_t requested_buckets,
    fs_bitmap_bucket_t *buckets, size_t capacity, fs_bucket_snapshot_t *out);

int fs_inspect_layout(fs_layout_snapshot_t *out);
/* states[i] is 0 (free) or 1 (allocated) at absolute number start+i.
 * count must be 1..4096; capacity is bytes and must be >= count.
 * Reserved blocks/inode slots retain their real bitmap states. No ownership
 * is inferred. Invalid/overflowing ranges are rejected without truncation.
 * states and out must be valid, non-overlapping caller-owned buffers. */
int fs_inspect_block_range(uint32_t start, uint32_t count, uint8_t *states,
                           size_t capacity, fs_range_snapshot_t *out);
int fs_inspect_inode_range(uint32_t start, uint32_t count, uint8_t *states,
                           size_t capacity, fs_range_snapshot_t *out);

/* P2 observation: canonical absolute UTF-8 paths, max 511 bytes/32 components.
 * All calls hold G.lock for resolution and snapshot; no cache/statistics mutation.
 * ENODEV unmounted, ENOENT missing, ESTALE identity mismatch, E2BIG budget,
 * EIO damaged metadata. Outputs unchanged on failure. No content CRC verification. */
#define FS_INSPECT_PAGE 256u
#define FS_INSPECT_DIR_BUDGET 65536u
#define FS_INSPECT_INDEX_BUDGET 1026u
#define FS_INSPECT_POINTER_BUDGET 1050638u
/* Zero expected fields mean no check; inode and inode_generation must be paired. */
typedef struct { uint64_t mount_generation, inode_generation; uint32_t inode; } fs_inspect_identity_t;
typedef struct {
    uint64_t mount_generation, inode_generation;
    uint32_t inode, mode, nlink, size_bytes, logical_blocks, atime, mtime, ctime;
    uint32_t commit_flag, checksum, direct[FS_DIRECT], indirect, dindirect;
    int counts_valid;
    uint32_t allocated_data_blocks, allocated_index_blocks, allocated_total_blocks;
} fs_inode_snapshot_t;
typedef struct { uint32_t slot, inode, mode; uint64_t inode_generation; char name[FS_NAME_MAX+1]; } fs_directory_entry_t;
typedef struct {
    fs_inode_snapshot_t object;
    uint32_t start, next_start, total_slots, entry_count;
    int has_more;
    fs_directory_entry_t entries[FS_INSPECT_PAGE];
} fs_directory_snapshot_t;
enum { FS_INDEX_SINGLE, FS_INDEX_DOUBLE_ROOT, FS_INDEX_DOUBLE_CHILD };
typedef struct {
    fs_inode_snapshot_t object;
    uint32_t level, child, index_block, start, count;
    uint32_t targets[FS_INSPECT_PAGE];
} fs_index_snapshot_t;
typedef struct {
    uint32_t logical_block, offset_in_block, physical_block, addressing, path_count;
    uint64_t file_offset;
    struct { uint32_t index_block, entry; } index_path[2];
} fs_mapping_entry_t;
typedef struct { fs_inode_snapshot_t object; uint32_t count; fs_mapping_entry_t entries[FS_INSPECT_PAGE]; } fs_mapping_snapshot_t;
int fs_inspect_inode(const char *path, int include_counts, const fs_inspect_identity_t *expected, fs_inode_snapshot_t *out);
int fs_inspect_directory(const char *path, uint32_t start, uint32_t limit, const fs_inspect_identity_t *expected, fs_directory_snapshot_t *out);
int fs_inspect_index(const char *path, uint32_t level, uint32_t child, uint32_t start, uint32_t count, const fs_inspect_identity_t *expected, fs_index_snapshot_t *out);
/* by_offset=1: offset is a byte position, count must be 1; otherwise offset is logical_start. */
int fs_inspect_mapping(const char *path, int by_offset, uint64_t offset, uint32_t count, const fs_inspect_identity_t *expected, fs_mapping_snapshot_t *out);

int fs_stat(const char *path, fs_stat_t *st);
int fs_statfs(fs_space_t *sp);
int fs_exists(const char *path);
int fs_file_size(const char *path, size_t *size);

typedef int (*fs_dir_cb)(const char *name, uint32_t ino, uint16_t mode, void *arg);
/** 遍历目录（不含 "." 与 ".."）。 */
int fs_readdir(const char *path, fs_dir_cb cb, void *arg);

/* ---------------- 目录与文件管理 ---------------- */

int fs_mkdir(const char *path);
int fs_mkdir_p(const char *path);
int fs_create(const char *path);
int fs_unlink(const char *path);
int fs_rmdir(const char *path);
/** 递归删除目录或文件。 */
int fs_remove_tree(const char *path);
/** 原子重命名；目标存在则替换。 */
int fs_rename(const char *from, const char *to);

/* ---------------- 文件句柄 API ---------------- */

typedef struct fs_file fs_file_t;

fs_file_t *fs_open(const char *path, int flags);
ssize_t    fs_read(fs_file_t *f, void *buf, size_t len);
ssize_t    fs_write(fs_file_t *f, const void *buf, size_t len);
int        fs_seek(fs_file_t *f, int64_t off, int whence);
int64_t    fs_tell(fs_file_t *f);
int        fs_close(fs_file_t *f);

/* ---------------- 便捷接口 ---------------- */

/** 覆盖写入（不提交，commit_flag=0）。 */
int fs_write_file(const char *path, const void *data, size_t len);

/**
 * 安全提交：写临时文件 -> 写入 commit_flag 与内容校验和 -> fsync -> 原子 rename。
 * 任何中途失败都会清理临时文件，绝不会留下"半写入却被当成有效结果"的文件。
 */
int fs_write_atomic(const char *path, const void *data, size_t len);

/** 原始读取（不校验提交状态）。 */
int fs_read_file(const char *path, void **data, size_t *len);

/** 校验读取：要求 commit_flag=1 且内容校验和匹配，否则返回 -EIO。 */
int fs_read_verified(const char *path, void **data, size_t *len);

/** 追加写入（用于日志类文件）。 */
int fs_append_file(const char *path, const void *data, size_t len);

/* ---------------- LRU 块缓存（选做扩展） ---------------- */

typedef struct {
    uint32_t capacity;  /* 容量（块） */
    uint32_t used;      /* 当前缓存块数 */
    uint64_t accesses;  /* 访问总次数（读 + 写） */
    uint64_t hits;
    uint64_t misses;
    uint64_t evictions; /* Capacity-pressure and resize removals; excludes invalidation. */
    uint64_t writes;    /* Write requests, including failures. */
    uint64_t backend_reads, backend_writes; /* Block requests, not physical disk IO. */
    uint64_t read_errors, write_errors;
    /* Index 0=other, 1=metadata, 2=file data. Reads include failed requests. */
    uint64_t class_reads[3], class_hits[3], class_misses[3];
} fs_cache_stats_t;

/* Atomic, caller-owned observation; limits 0..128, negative errno on failure.
 * snapshot_ms is monotonic; outputs unchanged on failure. No cache mutation. */
typedef struct {
    uint64_t mount_generation, stats_generation, snapshot_ms;
    fs_cache_stats_t stats;
    uint32_t total, head_count, tail_count, omitted;
    uint32_t head[128], tail[128]; /* Both windows in global MRU -> LRU order. */
} fs_cache_snapshot_t;
int fs_inspect_cache(uint32_t head_limit, uint32_t tail_limit, fs_cache_snapshot_t *out);

/** 配置缓存容量（块数）；0 表示关闭缓存。 */
int  fs_cache_configure(uint32_t capacity_blocks);
int  fs_cache_get_stats(fs_cache_stats_t *st);
void fs_cache_reset_stats(void);
/* Clear entries only; preserve capacity/statistics, no eviction counted. */
int fs_cache_clear(void);

/* ---------------- 一致性检查 ---------------- */

/**
 * 检查镜像一致性：超级块、位图计数、inode 块引用、目录项有效性、孤儿块。
 * repair != 0 时修复可修复项（重算空闲计数、回收孤儿块、清理悬空目录项）。
 */
/* Returns negative errno on execution failure, otherwise remaining error count.
 * Repair rescans; ambiguous ownership and orphan inodes are retained. */
int fs_check(int repair, char *report, size_t report_len);

/** 把错误码转成可读字符串。 */
const char *fs_strerror(int err);

#endif /* OSLAB_FS_H */
