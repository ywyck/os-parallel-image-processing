/* fs_internal.h —— 文件系统内部结构（仅 fs.c / fs_cache.c 使用） */
#ifndef OSLAB_FS_INTERNAL_H
#define OSLAB_FS_INTERNAL_H

#include "fs.h"
#include <stdint.h>

/* 超级块：占用 0 号块 */
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t block_size;
    uint32_t total_blocks;
    uint32_t inode_count;
    uint32_t inode_bitmap_blk;
    uint32_t inode_bitmap_blocks;
    uint32_t block_bitmap_blk;
    uint32_t block_bitmap_blocks;
    uint32_t inode_table_blk;
    uint32_t inode_table_blocks;
    uint32_t data_blk;
    uint32_t root_ino;
    uint32_t free_blocks;
    uint32_t free_inodes;
    uint32_t mount_count;
    uint32_t clean;
    uint32_t last_mount_time;
    uint32_t last_write_time;
    uint32_t checksum;
    uint8_t  pad[FS_BLOCK_SIZE - 20 * 4];
} fs_super_t;

/* inode：128 字节 */
typedef struct {
    uint16_t mode;
    uint16_t nlink;
    uint32_t size;
    uint32_t direct[FS_DIRECT];
    uint32_t indirect;
    uint32_t dindirect;
    uint32_t atime;
    uint32_t mtime;
    uint32_t ctime;
    uint32_t commit_flag; /* 0 = 写入中/未提交；1 = 已提交且内容校验和有效 */
    uint32_t checksum;    /* 提交时内容的 CRC32 */
    uint32_t reserved[11];
} fs_inode_t;

/* 目录项：32 字节 */
typedef struct {
    uint32_t ino; /* 0 表示空槽 */
    char     name[FS_NAME_MAX + 1];
} fs_dirent_t;

/* 编译期尺寸校验 */
typedef char fs_assert_inode_size[(sizeof(fs_inode_t) == FS_INODE_SIZE) ? 1 : -1];
typedef char fs_assert_dirent_size[(sizeof(fs_dirent_t) == FS_DIRENT_SIZE) ? 1 : -1];
typedef char fs_assert_super_size[(sizeof(fs_super_t) == FS_BLOCK_SIZE) ? 1 : -1];

/* ---------------- LRU 块缓存（调用方必须已持有 FS 全局锁） ---------------- */

void bc_set_fd(int fd);
int  bc_init(uint32_t capacity);
void bc_shutdown(void);
enum { BC_OTHER, BC_METADATA, BC_DATA };
int bc_read_kind(uint32_t blk, void *buf, unsigned kind);
/* Read-only internal diagnostic; returns total cached entries, copies MRU first. */
size_t bc_order(uint32_t *blocks, size_t capacity);
/* Internal observation only; caller holds G.lock. No cache/statistics changes.
 * A miss performs backend IO; this is not a public raw-block API. */
int bc_inspect_read(uint32_t blk, void *buf);
int  bc_read(uint32_t blk, void *buf);
int  bc_write(uint32_t blk, const void *buf);
void bc_invalidate(uint32_t blk);
void bc_invalidate_all(void);
int  bc_resize(uint32_t capacity);
void bc_get_stats(fs_cache_stats_t *st);
void bc_reset_stats(void);
void bc_inspect_cache(uint32_t head_limit, uint32_t tail_limit, fs_cache_snapshot_t *out);

#endif /* OSLAB_FS_INTERNAL_H */
