/* fs.c —— 自建 inode 文件系统实现（同学 B）
 *
 * 设计要点
 *   1. 磁盘布局：超级块 / inode 位图 / 数据块位图 / inode 表 / 数据区，全部定长块。
 *   2. 块映射：12 个直接块 + 一级间接 + 二级间接，单文件最大约 4GB。
 *   3. 分配策略：next-fit 扫描数据块位图；释放时清零块内容，避免残留数据被误读。
 *   4. 并发保护：全局互斥锁串行化所有元数据与数据操作（粗粒度但绝对正确）。
 *   5. 安全提交：临时文件 + commit_flag + 内容 CRC32 + fsync + 原子 rename；
 *      校验读取要求 commit_flag=1 且 CRC 匹配，半写入文件绝不会被当成有效结果。
 *   6. 持久化：位图写穿透；超级块记录 clean 标志，非正常卸载后重启会清理残留 .tmp。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "fs_internal.h"

#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ---------------- 全局状态 ---------------- */

static struct {
    int         fd;
    int         mounted;
    char        image[512];
    fs_super_t  sb;
    uint8_t    *ibmap;
    uint8_t    *bmap;
    uint64_t   *ino_gen;
    uint32_t    ibmap_bytes;
    uint32_t    bmap_bytes;
    uint32_t    alloc_hint;
    uint64_t    mount_gen;
    pthread_mutex_t lock;
} G = { .fd = -1, .mounted = 0, .lock = PTHREAD_MUTEX_INITIALIZER };

/* 锁顺序约定：g_atomic_lock 必须严格在 G.lock 外层获取，禁止反向加锁。 */
static pthread_mutex_t g_atomic_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_mount_seq = 0;
static uint64_t g_atomic_seq = 0;

#define LOCK()   pthread_mutex_lock(&G.lock)
#define UNLOCK() pthread_mutex_unlock(&G.lock)

#define BS FS_BLOCK_SIZE

static uint32_t now_sec(void) { return (uint32_t)time(NULL); }

/* ---------------- 位图 ---------------- */

static inline int  bm_test(const uint8_t *bm, uint32_t i) { return (bm[i >> 3] >> (i & 7u)) & 1u; }
static inline void bm_set(uint8_t *bm, uint32_t i) { bm[i >> 3] |= (uint8_t)(1u << (i & 7u)); }
static inline void bm_clear(uint8_t *bm, uint32_t i) { bm[i >> 3] &= (uint8_t)~(1u << (i & 7u)); }

/* 把内存位图整块写回磁盘（位图通常只有 1~2 块，成本可接受） */
static int bm_flush(const uint8_t *bm, uint32_t bytes, uint32_t start_blk, uint32_t nblocks) {
    uint8_t blk[FS_BLOCK_SIZE];
    for (uint32_t i = 0; i < nblocks; i++) {
        memset(blk, 0, sizeof blk);
        uint32_t off = i * BS;
        if (off < bytes) {
            uint32_t n = bytes - off;
            if (n > BS) n = BS;
            memcpy(blk, bm + off, n);
        }
        int rc = bc_write(start_blk + i, blk);
        if (rc) return rc;
    }
    return 0;
}

static uint32_t bm_count(const uint8_t *bm, uint32_t bits) {
    uint32_t c = 0;
    for (uint32_t i = 0; i < bits; i++)
        if (bm_test(bm, i)) c++;
    return c;
}

/* ---------------- inode 读写 ---------------- */

static int inode_read(uint32_t ino, fs_inode_t *out) {
    if (ino == 0 || ino >= G.sb.inode_count) return -EINVAL;
    uint64_t off = (uint64_t)G.sb.inode_table_blk * BS + (uint64_t)ino * FS_INODE_SIZE;
    uint32_t blk = (uint32_t)(off / BS);
    uint32_t within = (uint32_t)(off % BS);
    uint8_t tmp[FS_BLOCK_SIZE];
    int rc = bc_read(blk, tmp);
    if (rc) return rc;
    memcpy(out, tmp + within, sizeof *out);
    return 0;
}

static int inode_write(uint32_t ino, const fs_inode_t *in) {
    if (ino == 0 || ino >= G.sb.inode_count) return -EINVAL;
    uint64_t off = (uint64_t)G.sb.inode_table_blk * BS + (uint64_t)ino * FS_INODE_SIZE;
    uint32_t blk = (uint32_t)(off / BS);
    uint32_t within = (uint32_t)(off % BS);
    uint8_t tmp[FS_BLOCK_SIZE];
    int rc = bc_read(blk, tmp);
    if (rc) return rc;
    memcpy(tmp + within, in, sizeof *in);
    return bc_write(blk, tmp);
}

static int sync_fd(int fd);

/* ---------------- 块分配与回收 ---------------- */

static int block_alloc(uint32_t *out) {
    uint32_t start = G.sb.data_blk;
    uint32_t total = G.sb.total_blocks;
    if (total <= start) return -ENOSPC;
    uint32_t span = total - start;
    uint32_t hint = G.alloc_hint;
    if (hint < start || hint >= total) hint = start;
    for (uint32_t k = 0; k < span; k++) {
        uint32_t b = start + ((hint - start + k) % span);
        if (!bm_test(G.bmap, b)) {
            uint8_t zero[FS_BLOCK_SIZE];
            memset(zero, 0, sizeof zero);
            bc_invalidate(b);
            int rc = bc_write(b, zero); /* 先清零空闲块，失败不修改位图与 free_blocks */
            if (rc) return rc;

            bm_set(G.bmap, b);
            rc = bm_flush(G.bmap, G.bmap_bytes, G.sb.block_bitmap_blk, G.sb.block_bitmap_blocks);
            if (rc) { bm_clear(G.bmap, b); return rc; }
            G.sb.free_blocks--;
            G.alloc_hint = (b + 1 < total) ? b + 1 : start;
            *out = b;
            return 0;
        }
    }
    return -ENOSPC;
}

static int block_free(uint32_t b) {
    if (b < G.sb.data_blk || b >= G.sb.total_blocks) return -EINVAL;
    if (!bm_test(G.bmap, b)) return -EIO;
    bm_clear(G.bmap, b);
    int rc = bm_flush(G.bmap, G.bmap_bytes, G.sb.block_bitmap_blk, G.sb.block_bitmap_blocks);
    if (rc) { bm_set(G.bmap, b); return rc; }
    G.sb.free_blocks++;
    bc_invalidate(b);
    return 0; /* Reused blocks are zeroed by block_alloc before publication. */
}

/* ---------------- 块映射（bmap） ---------------- */

static int bmap_get(fs_inode_t *ino, uint32_t lblk, int alloc, uint32_t *pblk) {
    if (lblk < FS_DIRECT) {
        if (!ino->direct[lblk]) {
            if (!alloc) return -ENOENT;
            uint32_t b;
            int rc = block_alloc(&b);
            if (rc) return rc;
            ino->direct[lblk] = b;
        }
        *pblk = ino->direct[lblk];
        return 0;
    }
    uint32_t idx = lblk - FS_DIRECT;
    if (idx < FS_INDIRECT_PTRS) {
        int new_ind = 0;
        if (!ino->indirect) {
            if (!alloc) return -ENOENT;
            uint32_t b;
            int rc = block_alloc(&b);
            if (rc) return rc;
            ino->indirect = b;
            new_ind = 1;
        }
        uint32_t ptrs[FS_INDIRECT_PTRS];
        int rc = bc_read(ino->indirect, ptrs);
        if (rc) {
            if (new_ind && block_free(ino->indirect) == 0) ino->indirect = 0;
            return rc;
        }
        if (!ptrs[idx]) {
            if (!alloc) return -ENOENT;
            uint32_t b;
            rc = block_alloc(&b);
            if (rc) {
                if (new_ind && block_free(ino->indirect) == 0) ino->indirect = 0;
                return rc;
            }
            ptrs[idx] = b;
            rc = bc_write(ino->indirect, ptrs);
            if (rc) {
                /* 索引块部分写入可能导致磁盘引用状态不确定，不盲目释放 b，留待 fs_check 处理 */
                return rc;
            }
        }
        *pblk = ptrs[idx];
        return 0;
    }
    idx -= FS_INDIRECT_PTRS;
    uint32_t i1 = idx / FS_INDIRECT_PTRS;
    uint32_t i2 = idx % FS_INDIRECT_PTRS;
    if (i1 >= FS_INDIRECT_PTRS) return -EFBIG;

    int new_dind = 0;
    if (!ino->dindirect) {
        if (!alloc) return -ENOENT;
        uint32_t b;
        int rc = block_alloc(&b);
        if (rc) return rc;
        ino->dindirect = b;
        new_dind = 1;
    }
    uint32_t l1[FS_INDIRECT_PTRS];
    int rc = bc_read(ino->dindirect, l1);
    if (rc) {
        if (new_dind && block_free(ino->dindirect) == 0) ino->dindirect = 0;
        return rc;
    }
    int new_l1 = 0;
    if (!l1[i1]) {
        if (!alloc) return -ENOENT;
        uint32_t b;
        rc = block_alloc(&b);
        if (rc) {
            if (new_dind && block_free(ino->dindirect) == 0) ino->dindirect = 0;
            return rc;
        }
        l1[i1] = b;
        rc = bc_write(ino->dindirect, l1);
        if (rc) {
            /* 一级索引部分写入导致状态不确定，不盲目释放 b */
            return rc;
        }
        new_l1 = 1;
    }
    uint32_t l2[FS_INDIRECT_PTRS];
    rc = bc_read(l1[i1], l2);
    if (rc) {
        if (new_l1) {
            uint32_t child = l1[i1];
            l1[i1] = 0;
            if (!bc_write(ino->dindirect, l1) && !sync_fd(G.fd)) {
                int cleanup = block_free(child);
                if (!cleanup && new_dind && !block_free(ino->dindirect)) ino->dindirect = 0;
            }
        }
        return rc;
    }
    if (!l2[i2]) {
        if (!alloc) return -ENOENT;
        uint32_t b;
        rc = block_alloc(&b);
        if (rc) {
            /* 若 l1[i1] 本次新建且尚为空块，先尝试安全撤销其引用，仅撤销成功时才回收 */
            if (new_l1) {
                uint32_t b1 = l1[i1];
                l1[i1] = 0;
                if (bc_write(ino->dindirect, l1) == 0 && !sync_fd(G.fd)) {
                    int cleanup = block_free(b1);
                    if (!cleanup && new_dind && block_free(ino->dindirect) == 0) ino->dindirect = 0;
                }
            }
            return rc;
        }
        l2[i2] = b;
        rc = bc_write(l1[i1], l2);
        if (rc) {
            /* 二级索引部分写入导致状态不确定，不盲目释放 b，留待 fs_check 处理 */
            return rc;
        }
    }
    *pblk = l2[i2];
    return 0;
}

/* ---------------- inode 数据读写 ---------------- */

/* 读取：越过文件末尾的部分被截断；空洞块读作全零。返回读取字节数或负错误码。 */
static ssize_t inode_read_data(fs_inode_t *ino, uint32_t off, void *buf, size_t len) {
    if (off >= ino->size) return 0;
    if (len > ino->size - off) len = ino->size - off;
    uint8_t *out = (uint8_t *)buf;
    size_t done = 0;
    uint8_t blk[FS_BLOCK_SIZE];
    while (done < len) {
        uint32_t lblk = (off + done) / BS;
        uint32_t within = (off + done) % BS;
        size_t chunk = BS - within;
        if (chunk > len - done) chunk = len - done;
        uint32_t pblk;
        int rc = bmap_get(ino, lblk, 0, &pblk);
        if (rc == -ENOENT) {
            memset(out + done, 0, chunk);
        } else if (rc) {
            return rc;
        } else {
            rc = bc_read(pblk, blk);
            if (rc) return rc;
            memcpy(out + done, blk + within, chunk);
        }
        done += chunk;
    }
    return (ssize_t)done;
}

static int write_range(uint64_t off, size_t len) {
    uint64_t limit = ((uint64_t)FS_DIRECT + FS_INDIRECT_PTRS +
                      (uint64_t)FS_INDIRECT_PTRS * FS_INDIRECT_PTRS) * BS;
    if (limit > UINT32_MAX) limit = UINT32_MAX;
    return off > limit || len > limit - off ? -EFBIG : 0;
}

/* 写入：按需分配块并更新 size。出错时返回已写入字节数并通过 err 返回错误码。 */
static ssize_t inode_write_data(fs_inode_t *ino, uint32_t off, const void *buf, size_t len, int *err) {
    const uint8_t *in = (const uint8_t *)buf;
    size_t done = 0;
    uint8_t blk[FS_BLOCK_SIZE];
    if (err) *err = 0;
    if (write_range(off, len)) { if (err) *err = -EFBIG; return 0; }
    while (done < len) {
        uint64_t cur_off = (uint64_t)off + done;
        if (cur_off >= UINT32_MAX) {
            if (err) *err = -EFBIG;
            return (ssize_t)done;
        }
        uint32_t lblk = (uint32_t)(cur_off / BS);
        uint32_t within = (uint32_t)(cur_off % BS);
        size_t chunk = BS - within;
        if (chunk > len - done) chunk = len - done;
        if (chunk > (size_t)(UINT32_MAX - (uint32_t)cur_off)) {
            chunk = (size_t)(UINT32_MAX - (uint32_t)cur_off);
        }
        uint32_t pblk;
        int rc = bmap_get(ino, lblk, 1, &pblk);
        if (rc) {
            if (err) *err = rc;
            return (ssize_t)done;
        }
        if (chunk < BS) { /* 部分块写入：先读回原内容 */
            rc = bc_read(pblk, blk);
            if (rc) { if (err) *err = rc; return (ssize_t)done; }
        }
        memcpy(blk + within, in + done, chunk);
        rc = bc_write(pblk, blk);
        if (rc) { if (err) *err = rc; return (ssize_t)done; }
        done += chunk;
        if ((uint64_t)off + done > ino->size) ino->size = off + (uint32_t)done;
    }
    return (ssize_t)done;
}

/* Only reclaim a detached tree. On I/O failure leave allocated orphans for FSCK. */
static int free_index_tree(uint32_t blk, unsigned depth) {
    uint32_t ptrs[FS_INDIRECT_PTRS];
    int rc = bc_read(blk, ptrs);
    if (rc) return rc;
    for (uint32_t i = 0; i < FS_INDIRECT_PTRS; ++i) {
        if (!ptrs[i]) continue;
        rc = depth == 1 ? block_free(ptrs[i]) : free_index_tree(ptrs[i], depth - 1);
        if (rc) return rc;
    }
    return block_free(blk);
}

static int inode_free_from(fs_inode_t *ino, uint32_t keep) {
    if (keep) return -EINVAL; /* Current callers only discard the entire tree. */
    int rc;
    for (uint32_t i = 0; i < FS_DIRECT; ++i) {
        if (ino->direct[i] && (rc = block_free(ino->direct[i]))) return rc;
    }
    if (ino->indirect && (rc = free_index_tree(ino->indirect, 1))) return rc;
    if (ino->dindirect && (rc = free_index_tree(ino->dindirect, 2))) return rc;
    return 0;
}

static int inode_truncate(uint32_t number, fs_inode_t *ino) {
    fs_inode_t old = *ino, empty = *ino;
    memset(empty.direct, 0, sizeof empty.direct);
    empty.indirect = empty.dindirect = empty.size = 0;
    empty.commit_flag = empty.checksum = 0;
    int rc = inode_write(number, &empty);
    if (rc) return rc; /* Partial detach: never free possibly referenced blocks. */
    *ino = empty;
    rc = sync_fd(G.fd);
    if (rc) return rc;
    return inode_free_from(&old, 0);
}

/* 统计 inode 实际占用的数据块数（含间接块） */
static uint32_t inode_count_blocks(fs_inode_t *ino) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < FS_DIRECT; i++)
        if (ino->direct[i]) n++;
    if (ino->indirect) {
        n++;
        uint32_t ptrs[FS_INDIRECT_PTRS];
        if (bc_read(ino->indirect, ptrs) == 0)
            for (uint32_t i = 0; i < FS_INDIRECT_PTRS; i++)
                if (ptrs[i]) n++;
    }
    if (ino->dindirect) {
        n++;
        uint32_t l1[FS_INDIRECT_PTRS];
        if (bc_read(ino->dindirect, l1) == 0) {
            for (uint32_t i = 0; i < FS_INDIRECT_PTRS; i++) {
                if (!l1[i]) continue;
                n++;
                uint32_t l2[FS_INDIRECT_PTRS];
                if (bc_read(l1[i], l2) == 0)
                    for (uint32_t j = 0; j < FS_INDIRECT_PTRS; j++)
                        if (l2[j]) n++;
            }
        }
    }
    return n;
}

/* ---------------- inode 分配与回收 ---------------- */

static int inode_alloc(uint16_t mode, uint32_t *out) {
    for (uint32_t i = 1; i < G.sb.inode_count; i++) {
        if (!bm_test(G.ibmap, i)) {
            bm_set(G.ibmap, i);
            int rc = bm_flush(G.ibmap, G.ibmap_bytes, G.sb.inode_bitmap_blk, G.sb.inode_bitmap_blocks);
            if (rc) { bm_clear(G.ibmap, i); return rc; }
            G.sb.free_inodes--;
            fs_inode_t node;
            memset(&node, 0, sizeof node);
            node.mode = mode;
            node.nlink = (mode == FS_MODE_DIR) ? 2 : 1;
            node.atime = node.mtime = node.ctime = now_sec();
            rc = inode_write(i, &node);
            if (rc) {
                bm_clear(G.ibmap, i);
                (void)bm_flush(G.ibmap, G.ibmap_bytes, G.sb.inode_bitmap_blk, G.sb.inode_bitmap_blocks);
                G.sb.free_inodes++;
                return rc;
            }
            if (G.ino_gen) G.ino_gen[i]++;
            *out = i;
            return 0;
        }
    }
    return -ENOSPC;
}

static int inode_free(uint32_t ino) {
    if (G.ino_gen && ino < G.sb.inode_count) G.ino_gen[ino]++;
    fs_inode_t node;
    int rc = inode_read(ino, &node);
    if (rc) return rc;
    rc = inode_truncate(ino, &node);
    if (rc) return rc;
    memset(&node, 0, sizeof node);
    rc = inode_write(ino, &node);
    if (rc) return rc;
    bm_clear(G.ibmap, ino);
    rc = bm_flush(G.ibmap, G.ibmap_bytes, G.sb.inode_bitmap_blk, G.sb.inode_bitmap_blocks);
    if (rc) { bm_set(G.ibmap, ino); return rc; }
    G.sb.free_inodes++;
    return 0;
}

/* ---------------- 目录操作 ---------------- */

static int valid_name(const char *name) {
    size_t n = strlen(name);
    if (n == 0 || n > FS_NAME_MAX) return 0;
    if (strchr(name, '/')) return 0;
    return 1;
}

/* 一个数据块能容纳的目录项数（4096 / 32 = 128） */
#define DIRENTS_PER_BLK (FS_BLOCK_SIZE / FS_DIRENT_SIZE)

/**
 * 一次读入目录的一个数据块，返回读到的目录项个数（负值表示错误）。
 * 目录扫描按块批量读取，避免"每个目录项一次块访问"带来的大量缓存查找与
 * 重复的块映射计算——这是路径解析的热点，优化后每次 open 的块访问数下降一个量级。
 */
static int dir_read_block(fs_inode_t *dir, uint32_t blk, fs_dirent_t *out) {
    ssize_t got = inode_read_data(dir, blk * FS_BLOCK_SIZE, out, FS_BLOCK_SIZE);
    if (got < 0) return (int)got;
    return (int)((size_t)got / FS_DIRENT_SIZE);
}

static int dir_find(fs_inode_t *dir, const char *name, uint32_t *out_ino, uint32_t *out_idx) {
    uint32_t n = dir->size / FS_DIRENT_SIZE;
    if (n == 0) return -ENOENT;
    uint32_t nblk = (n + DIRENTS_PER_BLK - 1) / DIRENTS_PER_BLK;
    fs_dirent_t buf[DIRENTS_PER_BLK];

    for (uint32_t b = 0; b < nblk; b++) {
        int cnt = dir_read_block(dir, b, buf);
        if (cnt < 0) return cnt;
        for (int k = 0; k < cnt; k++) {
            uint32_t idx = b * DIRENTS_PER_BLK + (uint32_t)k;
            if (idx >= n) break;
            if (buf[k].ino && strncmp(buf[k].name, name, FS_NAME_MAX + 1) == 0) {
                if (out_ino) *out_ino = buf[k].ino;
                if (out_idx) *out_idx = idx;
                return 0;
            }
        }
    }
    return -ENOENT;
}

/* 在目录中新增一项；优先复用空槽，否则追加。调用方负责写回 dir inode。 */
static int dir_add(fs_inode_t *dir, const char *name, uint32_t child) {
    uint32_t n = dir->size / FS_DIRENT_SIZE;
    fs_dirent_t de;
    uint32_t target = n;

    /* 按块扫描空槽，同样避免逐项访问 */
    if (n > 0) {
        uint32_t nblk = (n + DIRENTS_PER_BLK - 1) / DIRENTS_PER_BLK;
        fs_dirent_t buf[DIRENTS_PER_BLK];
        int found = 0;
        for (uint32_t b = 0; b < nblk && !found; b++) {
            int cnt = dir_read_block(dir, b, buf);
            if (cnt < 0) return cnt;
            for (int k = 0; k < cnt; k++) {
                uint32_t idx = b * DIRENTS_PER_BLK + (uint32_t)k;
                if (idx >= n) break;
                if (buf[k].ino == 0) { target = idx; found = 1; break; }
            }
        }
    }

    memset(&de, 0, sizeof de);
    de.ino = child;
    str_copy(de.name, sizeof de.name, name);
    int err = 0;
    ssize_t w = inode_write_data(dir, target * FS_DIRENT_SIZE, &de, sizeof de, &err);
    if (w < 0 || (size_t)w != sizeof de) return err ? err : -EIO;
    return 0;
}

static int dir_set_entry(fs_inode_t *dir, uint32_t idx, const char *name, uint32_t child) {
    fs_dirent_t de;
    memset(&de, 0, sizeof de);
    de.ino = child;
    str_copy(de.name, sizeof de.name, name);
    int err = 0;
    ssize_t w = inode_write_data(dir, idx * FS_DIRENT_SIZE, &de, sizeof de, &err);
    if (w < 0 || (size_t)w != sizeof de) return err ? err : -EIO;
    return 0;
}

static int dir_remove_at(fs_inode_t *dir, uint32_t idx) {
    fs_dirent_t de;
    memset(&de, 0, sizeof de);
    int err = 0;
    ssize_t w = inode_write_data(dir, idx * FS_DIRENT_SIZE, &de, sizeof de, &err);
    if (w < 0 || (size_t)w != sizeof de) return err ? err : -EIO;
    return 0;
}

/* ---------------- 路径解析 ---------------- */

#define MAX_DEPTH 32

static int split_path(const char *path, char comps[][FS_NAME_MAX + 1], int *ncomp) {
    if (!path || path[0] != '/') return -EINVAL; /* 仅支持绝对路径 */
    if (strlen(path) >= 512) return -ENAMETOOLONG;
    int n = 0;
    const char *p = path;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char tmp[FS_NAME_MAX + 1];
        size_t k = 0;
        while (p[k] && p[k] != '/') {
            if (k >= FS_NAME_MAX) return -ENAMETOOLONG;
            tmp[k] = p[k];
            k++;
        }
        tmp[k] = '\0';
        p += k;
        if (strcmp(tmp, ".") == 0) continue;
        if (n >= MAX_DEPTH) return -ENAMETOOLONG;
        str_copy(comps[n], FS_NAME_MAX + 1, tmp);
        n++;
    }
    *ncomp = n;
    return 0;
}

static int resolve_path(const char *path, uint32_t *out_ino) {
    char comps[MAX_DEPTH][FS_NAME_MAX + 1];
    int n = 0;
    int rc = split_path(path, comps, &n);
    if (rc) return rc;
    uint32_t cur = G.sb.root_ino;
    for (int i = 0; i < n; i++) {
        fs_inode_t dir;
        rc = inode_read(cur, &dir);
        if (rc) return rc;
        if (dir.mode != FS_MODE_DIR) return -ENOTDIR;
        uint32_t next = 0;
        rc = dir_find(&dir, comps[i], &next, NULL);
        if (rc) return rc;
        fs_inode_t child;
        rc = inode_read(next, &child);
        if (rc) return rc;
        if (child.mode == FS_MODE_FREE) return -EIO; /* 悬空目录项 */
        cur = next;
    }
    *out_ino = cur;
    return 0;
}

static int resolve_parent(const char *path, uint32_t *parent_out, char *name_out) {
    char comps[MAX_DEPTH][FS_NAME_MAX + 1];
    int n = 0;
    int rc = split_path(path, comps, &n);
    if (rc) return rc;
    if (n == 0) return -EINVAL; /* 根目录没有父目录 */
    if (strcmp(comps[n - 1], "..") == 0) return -EINVAL;
    if (!valid_name(comps[n - 1])) return -EINVAL;

    uint32_t cur = G.sb.root_ino;
    for (int i = 0; i < n - 1; i++) {
        fs_inode_t dir;
        rc = inode_read(cur, &dir);
        if (rc) return rc;
        if (dir.mode != FS_MODE_DIR) return -ENOTDIR;
        uint32_t next = 0;
        rc = dir_find(&dir, comps[i], &next, NULL);
        if (rc) return rc;
        cur = next;
    }
    fs_inode_t pdir;
    rc = inode_read(cur, &pdir);
    if (rc) return rc;
    if (pdir.mode != FS_MODE_DIR) return -ENOTDIR;
    *parent_out = cur;
    str_copy(name_out, FS_NAME_MAX + 1, comps[n - 1]);
    return 0;
}

/* ---------------- 超级块 ---------------- */

static uint32_t sb_checksum(const fs_super_t *sb) {
    return crc32_calc(sb, offsetof(fs_super_t, checksum));
}

static int sb_write(void) {
    G.sb.checksum = sb_checksum(&G.sb);
    return bc_write(0, &G.sb);
}

static int sync_fd(int fd) {
    while (fsync(fd) != 0) {
        int err = errno;
        if (err != EINTR) return err ? -err : -EIO;
    }
    return 0;
}

/* All V1 regions are contiguous; widen before arithmetic. */
static int layout(uint32_t blocks, uint32_t inodes, fs_super_t *s) {
    uint64_t ib = ((uint64_t)inodes + 8 * BS - 1) / (8 * BS);
    uint64_t bb = ((uint64_t)blocks + 8 * BS - 1) / (8 * BS);
    uint64_t it = ((uint64_t)inodes * FS_INODE_SIZE + BS - 1) / BS;
    uint64_t data = 1 + ib + bb + it;
    uint64_t bytes = (uint64_t)blocks * BS;
    if (blocks < 64 || inodes < 8 || data + 8 > blocks ||
        (off_t)bytes < 0 || (uint64_t)(off_t)bytes != bytes) return -EINVAL;
    s->inode_bitmap_blk = 1;
    s->inode_bitmap_blocks = (uint32_t)ib;
    s->block_bitmap_blk = (uint32_t)(1 + ib);
    s->block_bitmap_blocks = (uint32_t)bb;
    s->inode_table_blk = (uint32_t)(1 + ib + bb);
    s->inode_table_blocks = (uint32_t)it;
    s->data_blk = (uint32_t)data;
    return 0;
}

/* ---------------- 格式化 ---------------- */

int fs_format(const char *image, uint32_t total_blocks, uint32_t inode_count) {
    if (G.mounted) return -EBUSY;
    if (!image || total_blocks < 64 || inode_count < 8) return -EINVAL;

    fs_super_t expected = {0};
    if (layout(total_blocks, inode_count, &expected)) return -EINVAL;
    uint32_t ibm_blocks = expected.inode_bitmap_blocks;
    uint32_t bm_blocks = expected.block_bitmap_blocks;
    uint32_t it_blocks = expected.inode_table_blocks;
    uint32_t ibm_blk = expected.inode_bitmap_blk;
    uint32_t bm_blk = expected.block_bitmap_blk;
    uint32_t it_blk = expected.inode_table_blk;
    uint32_t data_blk = expected.data_blk;
    uint32_t ibmap_bytes = (uint32_t)(((uint64_t)inode_count + 7) / 8);
    uint32_t bmap_bytes = (uint32_t)(((uint64_t)total_blocks + 7) / 8);
    uint8_t *ibmap = (uint8_t *)calloc(1, ibmap_bytes);
    uint8_t *bmap = (uint8_t *)calloc(1, bmap_bytes);
    if (!ibmap || !bmap) {
        free(ibmap); free(bmap);
        return -ENOMEM;
    }
    int fd = open(image, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        int rc = -errno;
        free(ibmap); free(bmap);
        return rc;
    }
    if (ftruncate(fd, (off_t)((uint64_t)total_blocks * BS)) != 0) {
        int rc = -errno;
        free(ibmap); free(bmap);
        close(fd);
        return rc;
    }

    LOCK();
    memset(&G.sb, 0, sizeof G.sb);
    G.sb.magic = FS_MAGIC;
    G.sb.version = FS_VERSION;
    G.sb.block_size = BS;
    G.sb.total_blocks = total_blocks;
    G.sb.inode_count = inode_count;
    G.sb.inode_bitmap_blk = ibm_blk;
    G.sb.inode_bitmap_blocks = ibm_blocks;
    G.sb.block_bitmap_blk = bm_blk;
    G.sb.block_bitmap_blocks = bm_blocks;
    G.sb.inode_table_blk = it_blk;
    G.sb.inode_table_blocks = it_blocks;
    G.sb.data_blk = data_blk;
    G.sb.root_ino = FS_ROOT_INO;
    G.sb.clean = 1;
    G.sb.mount_count = 0;
    G.sb.last_mount_time = now_sec();
    G.sb.last_write_time = G.sb.last_mount_time;

    G.ibmap_bytes = ibmap_bytes;
    G.bmap_bytes = bmap_bytes;
    G.ibmap = ibmap;
    G.bmap = bmap;

    G.fd = fd;
    bc_set_fd(fd);
    bc_init(0);

    int rc = 0;
    /* 元数据区全部标记为已占用 */
    for (uint32_t b = 0; b < data_blk; b++) bm_set(G.bmap, b);
    bm_set(G.ibmap, 0); /* 0 号 inode 保留 */

    rc = bm_flush(G.ibmap, G.ibmap_bytes, ibm_blk, ibm_blocks);
    if (!rc) rc = bm_flush(G.bmap, G.bmap_bytes, bm_blk, bm_blocks);
    if (rc) goto out;

    /* 清零 inode 表 */
    {
        uint8_t zero[FS_BLOCK_SIZE];
        memset(zero, 0, sizeof zero);
        for (uint32_t i = 0; i < it_blocks; i++) {
            rc = bc_write(it_blk + i, zero);
            if (rc) goto out;
        }
    }

    /* 分配根目录 inode 与首个数据块 */
    G.sb.free_blocks = total_blocks - data_blk;
    G.sb.free_inodes = inode_count - 1;
    {
        uint32_t root = 0;
        rc = inode_alloc(FS_MODE_DIR, &root);
        if (rc) goto out;
        G.sb.root_ino = root;

        uint32_t blk = 0;
        rc = block_alloc(&blk);
        if (rc) goto out;

        fs_inode_t node;
        rc = inode_read(root, &node);
        if (rc) goto out;
        node.direct[0] = blk;
        node.size = 0;
        rc = dir_add(&node, ".", root);
        if (!rc) rc = dir_add(&node, "..", root);
        if (!rc) rc = inode_write(root, &node);
        if (rc) goto out;
    }

    G.sb.free_blocks = total_blocks - data_blk - 1;
    G.sb.free_inodes = inode_count - 2;
    rc = sb_write();
    if (!rc) rc = sync_fd(fd);

out:
    bc_shutdown();
    free(G.ibmap); free(G.bmap);
    G.ibmap = G.bmap = NULL;
    G.fd = -1;
    UNLOCK();
    if (close(fd) != 0 && !rc) rc = -errno;
    return rc;
}

/* ---------------- 挂载 / 卸载 ---------------- */

/* 非正常关闭后的自愈：删除所有残留的 .tmp 临时文件 */
static int cleanup_tmp(uint32_t dir_ino, int *removed) {
    fs_inode_t dir;
    int rc = inode_read(dir_ino, &dir);
    if (rc) return rc;
    if (dir.mode != FS_MODE_DIR) return 0;

    uint32_t n = dir.size / FS_DIRENT_SIZE;
    char (*names)[FS_NAME_MAX + 1] = (char (*)[FS_NAME_MAX + 1])calloc(n ? n : 1, FS_NAME_MAX + 1);
    if (!names) return -ENOMEM;
    int count = 0;
    fs_dirent_t de;
    for (uint32_t i = 0; i < n; i++) {
        ssize_t got = inode_read_data(&dir, i * FS_DIRENT_SIZE, &de, sizeof de);
        if (got < 0 || (size_t)got != sizeof de) break;
        if (!de.ino) continue;
        if (str_eq(de.name, ".") || str_eq(de.name, "..")) continue;
        if (str_ends_with(de.name, ".tmp")) {
            str_copy(names[count], FS_NAME_MAX + 1, de.name);
            count++;
        }
    }
    for (int i = 0; i < count; i++) {
        uint32_t child = 0;
        if (dir_find(&dir, names[i], &child, NULL) == 0) {
            fs_inode_t cnode;
            if (inode_read(child, &cnode) == 0 && cnode.mode == FS_MODE_FILE) {
                uint32_t idx = 0;
                if (dir_find(&dir, names[i], NULL, &idx) == 0) {
                    dir_remove_at(&dir, idx);
                    inode_free(child);
                    if (removed) (*removed)++;
                }
            }
        }
    }
    if (count > 0) {
        dir.mtime = now_sec();
        inode_write(dir_ino, &dir);
    }
    /* 递归子目录 */
    rc = inode_read(dir_ino, &dir);
    if (!rc) {
        n = dir.size / FS_DIRENT_SIZE;
        for (uint32_t i = 0; i < n; i++) {
            ssize_t got = inode_read_data(&dir, i * FS_DIRENT_SIZE, &de, sizeof de);
            if (got < 0 || (size_t)got != sizeof de) break;
            if (!de.ino) continue;
            if (str_eq(de.name, ".") || str_eq(de.name, "..")) continue;
            fs_inode_t cnode;
            if (inode_read(de.ino, &cnode) == 0 && cnode.mode == FS_MODE_DIR)
                cleanup_tmp(de.ino, removed);
        }
    }
    free(names);
    return 0;
}

int fs_mount(const char *image) {
    if (G.mounted) return -EBUSY;
    if (!image) return -EINVAL;
    int fd = open(image, O_RDWR);
    if (fd < 0) return -errno;

    struct stat st;
    if (fstat(fd, &st) != 0) { int rc = -errno; close(fd); return rc; }
    if (!S_ISREG(st.st_mode)) { close(fd); return -EINVAL; }
    fs_super_t sb;
    size_t done = 0;
    while (done < sizeof sb) {
        ssize_t n = pread(fd, (char *)&sb + done, sizeof sb - done, (off_t)done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { int rc = n < 0 ? -errno : -EIO; close(fd); return rc; }
        done += (size_t)n;
    }
    if (sb.magic != FS_MAGIC || sb.version != FS_VERSION || sb.block_size != BS) { close(fd); return -EINVAL; }
    if (sb.checksum != sb_checksum(&sb)) { close(fd); return -EIO; }
    fs_super_t expected = {0};
    if (layout(sb.total_blocks, sb.inode_count, &expected) ||
        st.st_size < 0 || (uint64_t)st.st_size != (uint64_t)sb.total_blocks * BS ||
        sb.root_ino != FS_ROOT_INO ||
        sb.inode_bitmap_blk != expected.inode_bitmap_blk ||
        sb.inode_bitmap_blocks != expected.inode_bitmap_blocks ||
        sb.block_bitmap_blk != expected.block_bitmap_blk ||
        sb.block_bitmap_blocks != expected.block_bitmap_blocks ||
        sb.inode_table_blk != expected.inode_table_blk ||
        sb.inode_table_blocks != expected.inode_table_blocks ||
        sb.data_blk != expected.data_blk) { close(fd); return -EINVAL; }

    uint32_t ibmap_bytes = (uint32_t)(((uint64_t)sb.inode_count + 7) / 8);
    uint32_t bmap_bytes = (uint32_t)(((uint64_t)sb.total_blocks + 7) / 8);
    uint8_t *ibmap = (uint8_t *)malloc(ibmap_bytes);
    uint8_t *bmap = (uint8_t *)malloc(bmap_bytes);
    uint64_t *ino_gen = (uint64_t *)calloc(sb.inode_count, sizeof(uint64_t));
    if (!ibmap || !bmap || !ino_gen) { free(ibmap); free(bmap); free(ino_gen); close(fd); return -ENOMEM; }
    for (uint32_t i = 0; i < sb.inode_count; i++) ino_gen[i] = 1;

    LOCK();
    G.fd = fd;
    bc_set_fd(fd);
    bc_init(64); /* 默认缓存 64 块 = 256KB */
    G.sb = sb;
    G.ibmap = ibmap;
    G.bmap = bmap;
    G.ino_gen = ino_gen;
    G.ibmap_bytes = ibmap_bytes;
    G.bmap_bytes = bmap_bytes;
    G.alloc_hint = sb.data_blk;
    G.mount_gen = ++g_mount_seq;

    int rc = 0;
    /* 读入位图（可能跨多块） */
    {
        uint8_t blk[FS_BLOCK_SIZE];
        for (uint32_t i = 0; i < sb.inode_bitmap_blocks; i++) {
            rc = bc_read(sb.inode_bitmap_blk + i, blk);
            if (rc) break;
            uint32_t off = i * BS;
            if (off < ibmap_bytes) {
                uint32_t k = ibmap_bytes - off;
                if (k > BS) k = BS;
                memcpy(ibmap + off, blk, k);
            }
        }
        for (uint32_t i = 0; !rc && i < sb.block_bitmap_blocks; i++) {
            rc = bc_read(sb.block_bitmap_blk + i, blk);
            if (rc) break;
            uint32_t off = i * BS;
            if (off < bmap_bytes) {
                uint32_t k = bmap_bytes - off;
                if (k > BS) k = BS;
                memcpy(bmap + off, blk, k);
            }
        }
    }
    if (rc) {
        bc_shutdown();
        free(G.ibmap); free(G.bmap); free(G.ino_gen);
        G.ibmap = G.bmap = NULL;
        G.ino_gen = NULL;
        G.mount_gen = 0;
        G.fd = -1;
        UNLOCK();
        close(fd);
        return rc;
    }

    /* 位图是权威来源，重算空闲计数 */
    G.sb.free_blocks = sb.total_blocks - bm_count(G.bmap, sb.total_blocks);
    G.sb.free_inodes = sb.inode_count - bm_count(G.ibmap, sb.inode_count);

    int dirty = !sb.clean;
    if (dirty) {
        int removed = 0;
        cleanup_tmp(G.sb.root_ino, &removed);
        LOGW("文件系统非正常卸载，已清理 %d 个残留临时文件", removed);
    }

    G.sb.clean = 0;
    G.sb.mount_count++;
    G.sb.last_mount_time = now_sec();
    str_copy(G.image, sizeof G.image, image);
    rc = sb_write();
    if (!rc) rc = sync_fd(fd);
    if (rc) {
        bc_shutdown();
        free(G.ibmap); free(G.bmap); free(G.ino_gen);
        G.ibmap = G.bmap = NULL;
        G.ino_gen = NULL;
        G.mount_gen = 0;
        G.fd = -1;
        UNLOCK();
        close(fd);
        return rc;
    }
    G.mounted = 1;
    UNLOCK();
    return 0;
}

int fs_unmount(void) {
    if (!G.mounted) return -EINVAL;
    LOCK();
    int rc = bm_flush(G.ibmap, G.ibmap_bytes, G.sb.inode_bitmap_blk, G.sb.inode_bitmap_blocks);
    if (!rc) rc = bm_flush(G.bmap, G.bmap_bytes, G.sb.block_bitmap_blk, G.sb.block_bitmap_blocks);
    G.sb.clean = 0;
    G.sb.last_write_time = now_sec();
    if (!rc) rc = sb_write();
    if (!rc) rc = sync_fd(G.fd);
    if (!rc) {
        G.sb.clean = 1;
        rc = sb_write();
        if (!rc) rc = sync_fd(G.fd);
    }
    if (rc) {
        /* Best effort only: no guarantee under arbitrary crashes or I/O failures. */
        G.sb.clean = 0;
        if (!sb_write()) (void)sync_fd(G.fd);
    }
    bc_shutdown();
    free(G.ibmap); free(G.bmap); free(G.ino_gen);
    G.ibmap = G.bmap = NULL;
    G.ino_gen = NULL;
    G.mount_gen = 0;
    if (close(G.fd) != 0 && !rc) rc = -errno;
    G.fd = -1;
    G.mounted = 0;
    UNLOCK();
    return rc;
}

int fs_sync(void) {
    if (!G.mounted) return -EINVAL;
    LOCK();
    int rc = bm_flush(G.ibmap, G.ibmap_bytes, G.sb.inode_bitmap_blk, G.sb.inode_bitmap_blocks);
    if (!rc) rc = bm_flush(G.bmap, G.bmap_bytes, G.sb.block_bitmap_blk, G.sb.block_bitmap_blocks);
    G.sb.last_write_time = now_sec();
    if (!rc) rc = sb_write();
    if (!rc) rc = sync_fd(G.fd);
    UNLOCK();
    return rc;
}

int fs_is_mounted(void) { return G.mounted; }

const char *fs_image_path(void) { return G.mounted ? G.image : NULL; }

/* ---------------- 元数据查询 ---------------- */

int fs_stat(const char *path, fs_stat_t *st) {
    if (!G.mounted) return -EINVAL;
    if (!path || !st) return -EINVAL;
    LOCK();
    uint32_t ino = 0;
    int rc = resolve_path(path, &ino);
    if (rc) { UNLOCK(); return rc; }
    fs_inode_t node;
    rc = inode_read(ino, &node);
    if (rc) { UNLOCK(); return rc; }
    if (node.mode == FS_MODE_FREE) { UNLOCK(); return -ENOENT; }
    st->ino = ino;
    st->mode = node.mode;
    st->nlink = node.nlink;
    st->size = node.size;
    st->blocks = inode_count_blocks(&node);
    st->atime = node.atime;
    st->mtime = node.mtime;
    st->ctime = node.ctime;
    st->commit_flag = node.commit_flag;
    st->checksum = node.checksum;
    UNLOCK();
    return 0;
}

int fs_statfs(fs_space_t *sp) {
    if (!G.mounted) return -EINVAL;
    if (!sp) return -EINVAL;
    LOCK();
    sp->block_size = BS;
    sp->total_blocks = G.sb.total_blocks;
    sp->free_blocks = G.sb.free_blocks;
    sp->inode_count = G.sb.inode_count;
    sp->free_inodes = G.sb.free_inodes;
    UNLOCK();
    return 0;
}

int fs_exists(const char *path) {
    fs_stat_t st;
    return fs_stat(path, &st) == 0;
}

int fs_file_size(const char *path, size_t *size) {
    fs_stat_t st;
    int rc = fs_stat(path, &st);
    if (rc) return rc;
    if (size) *size = st.size;
    return 0;
}

int fs_readdir(const char *path, fs_dir_cb cb, void *arg) {
    if (!G.mounted) return -EINVAL;
    if (!path || !cb) return -EINVAL;
    LOCK();
    uint32_t ino = 0;
    int rc = resolve_path(path, &ino);
    if (rc) { UNLOCK(); return rc; }
    fs_inode_t dir;
    rc = inode_read(ino, &dir);
    if (rc) { UNLOCK(); return rc; }
    if (dir.mode != FS_MODE_DIR) { UNLOCK(); return -ENOTDIR; }

    uint32_t n = dir.size / FS_DIRENT_SIZE;
    uint32_t nblk = (n + DIRENTS_PER_BLK - 1) / DIRENTS_PER_BLK;
    fs_dirent_t buf[DIRENTS_PER_BLK];
    int stop = 0;
    for (uint32_t b = 0; b < nblk && !stop; b++) {
        int cnt = dir_read_block(&dir, b, buf);
        if (cnt < 0) { rc = cnt; break; }
        for (int k = 0; k < cnt; k++) {
            uint32_t idx = b * DIRENTS_PER_BLK + (uint32_t)k;
            if (idx >= n) break;
            fs_dirent_t *de = &buf[k];
            if (!de->ino) continue;
            if (str_eq(de->name, ".") || str_eq(de->name, "..")) continue;
            fs_inode_t child;
            if (inode_read(de->ino, &child) != 0 || child.mode == FS_MODE_FREE) continue;
            int cbrc = cb(de->name, de->ino, child.mode, arg);
            if (cbrc) { rc = cbrc; stop = 1; break; }
        }
    }
    UNLOCK();
    return rc;
}

/* ---------------- 目录与文件管理 ---------------- */

int fs_mkdir(const char *path) {
    if (!G.mounted) return -EINVAL;
    LOCK();
    uint32_t parent = 0;
    char name[FS_NAME_MAX + 1];
    int rc = resolve_parent(path, &parent, name);
    if (rc) { UNLOCK(); return rc; }
    fs_inode_t dir;
    rc = inode_read(parent, &dir);
    if (rc) { UNLOCK(); return rc; }
    if (dir_find(&dir, name, NULL, NULL) == 0) { UNLOCK(); return -EEXIST; }

    uint32_t ino = 0;
    rc = inode_alloc(FS_MODE_DIR, &ino);
    if (rc) { UNLOCK(); return rc; }
    fs_inode_t nd = {0};
    int nd_written = 0;
    rc = inode_read(ino, &nd);
    if (!rc) rc = dir_add(&nd, ".", ino);
    if (!rc) rc = dir_add(&nd, "..", parent);
    if (!rc) {
        rc = inode_write(ino, &nd);
        if (!rc) nd_written = 1;
    }
    if (!rc) rc = dir_add(&dir, name, ino);
    if (!rc) {
        dir.nlink++;
        dir.mtime = now_sec();
        rc = inode_write(parent, &dir);
    }
    if (rc) {
        if (!nd_written) {
            /* Parent publication may be uncertain: preserve resources for FSCK. */
            UNLOCK(); return rc;
        }
        /* Failed publication may have installed a reference; retain inode for FSCK. */
        UNLOCK();
        return rc;
    }
    UNLOCK();
    return 0;
}

int fs_mkdir_p(const char *path) {
    if (!G.mounted) return -EINVAL;
    char comps[MAX_DEPTH][FS_NAME_MAX + 1];
    int n = 0;
    int rc = split_path(path, comps, &n);
    if (rc) return rc;
    char cur[512];
    size_t cur_len = 0;
    cur[0] = '\0';
    for (int i = 0; i < n; i++) {
        size_t clen = strlen(comps[i]);
        if (cur_len + 1 + clen >= sizeof cur) return -ENAMETOOLONG;
        cur[cur_len++] = '/';
        memcpy(cur + cur_len, comps[i], clen);
        cur_len += clen;
        cur[cur_len] = '\0';
        fs_stat_t st;
        rc = fs_stat(cur, &st);
        if (rc == 0) {
            if (st.mode != FS_MODE_DIR) return -ENOTDIR;
            continue;
        }
        rc = fs_mkdir(cur);
        if (rc && rc != -EEXIST) return rc;
    }
    return 0;
}

int fs_create(const char *path) {
    if (!G.mounted) return -EINVAL;
    LOCK();
    uint32_t parent = 0;
    char name[FS_NAME_MAX + 1];
    int rc = resolve_parent(path, &parent, name);
    if (rc) { UNLOCK(); return rc; }
    fs_inode_t dir;
    rc = inode_read(parent, &dir);
    if (rc) { UNLOCK(); return rc; }
    if (dir_find(&dir, name, NULL, NULL) == 0) { UNLOCK(); return -EEXIST; }
    uint32_t ino = 0;
    rc = inode_alloc(FS_MODE_FILE, &ino);
    if (rc) { UNLOCK(); return rc; }
    rc = dir_add(&dir, name, ino);
    if (!rc) {
        dir.mtime = now_sec();
        rc = inode_write(parent, &dir);
    }
    if (rc) {
        /* Failed publication may have installed a reference; retain inode for FSCK. */
        UNLOCK();
        return rc;
    }
    UNLOCK();
    return 0;
}

int fs_unlink(const char *path) {
    if (!G.mounted) return -EINVAL;
    LOCK();
    uint32_t parent = 0;
    char name[FS_NAME_MAX + 1];
    int rc = resolve_parent(path, &parent, name);
    if (rc) { UNLOCK(); return rc; }
    fs_inode_t dir;
    rc = inode_read(parent, &dir);
    if (rc) { UNLOCK(); return rc; }
    uint32_t ino = 0, idx = 0;
    rc = dir_find(&dir, name, &ino, &idx);
    if (rc) { UNLOCK(); return -ENOENT; }
    fs_inode_t node;
    rc = inode_read(ino, &node);
    if (rc) { UNLOCK(); return rc; }
    if (node.mode == FS_MODE_DIR) { UNLOCK(); return -EISDIR; }

    rc = dir_remove_at(&dir, idx);
    if (!rc) {
        dir.mtime = now_sec();
        rc = inode_write(parent, &dir);
    }
    if (!rc) {
        if (node.nlink > 1) {
            node.nlink--;
            rc = inode_write(ino, &node);
        } else {
            rc = inode_free(ino);
        }
    }
    UNLOCK();
    return rc;
}

int fs_rmdir(const char *path) {
    if (!G.mounted) return -EINVAL;
    LOCK();
    uint32_t parent = 0;
    char name[FS_NAME_MAX + 1];
    int rc = resolve_parent(path, &parent, name);
    if (rc) { UNLOCK(); return rc; }
    fs_inode_t dir;
    rc = inode_read(parent, &dir);
    if (rc) { UNLOCK(); return rc; }
    uint32_t ino = 0, idx = 0;
    rc = dir_find(&dir, name, &ino, &idx);
    if (rc) { UNLOCK(); return -ENOENT; }
    fs_inode_t node;
    rc = inode_read(ino, &node);
    if (rc) { UNLOCK(); return rc; }
    if (node.mode != FS_MODE_DIR) { UNLOCK(); return -ENOTDIR; }

    /* 目录必须为空（除 . 与 ..） */
    uint32_t n = node.size / FS_DIRENT_SIZE;
    fs_dirent_t de;
    for (uint32_t i = 0; i < n; i++) {
        ssize_t got = inode_read_data(&node, i * FS_DIRENT_SIZE, &de, sizeof de);
        if (got < 0 || (size_t)got != sizeof de) break;
        if (!de.ino) continue;
        if (str_eq(de.name, ".") || str_eq(de.name, "..")) continue;
        UNLOCK();
        return -ENOTEMPTY;
    }

    rc = dir_remove_at(&dir, idx);
    if (!rc) {
        if (dir.nlink > 2) dir.nlink--;
        dir.mtime = now_sec();
        rc = inode_write(parent, &dir);
    }
    if (!rc) rc = inode_free(ino);
    UNLOCK();
    return rc;
}

static int remove_tree_ino(uint32_t ino) {
    fs_inode_t node;
    int rc = inode_read(ino, &node);
    if (rc) return rc;
    if (node.mode != FS_MODE_DIR) return inode_free(ino);

    uint32_t n = node.size / FS_DIRENT_SIZE;
    for (uint32_t i = 0; i < n; i++) {
        fs_inode_t cur;
        if (inode_read(ino, &cur) != 0) break;
        fs_dirent_t de;
        ssize_t got = inode_read_data(&cur, i * FS_DIRENT_SIZE, &de, sizeof de);
        if (got < 0 || (size_t)got != sizeof de) break;
        if (!de.ino) continue;
        if (str_eq(de.name, ".") || str_eq(de.name, "..")) continue;
        rc = remove_tree_ino(de.ino);
        if (rc) return rc;
    }
    return inode_free(ino);
}

int fs_remove_tree(const char *path) {
    if (!G.mounted) return -EINVAL;
    LOCK();
    uint32_t ino = 0;
    int rc = resolve_path(path, &ino);
    if (rc) { UNLOCK(); return rc; }
    if (ino == G.sb.root_ino) { UNLOCK(); return -EINVAL; }

    uint32_t parent = 0;
    char name[FS_NAME_MAX + 1];
    rc = resolve_parent(path, &parent, name);
    if (rc) { UNLOCK(); return rc; }
    fs_inode_t dir;
    rc = inode_read(parent, &dir);
    if (rc) { UNLOCK(); return rc; }
    uint32_t target = 0, idx = 0;
    rc = dir_find(&dir, name, &target, &idx);
    if (rc) { UNLOCK(); return rc; }

    fs_inode_t tnode;
    int was_dir = 0;
    if (inode_read(target, &tnode) == 0 && tnode.mode == FS_MODE_DIR) was_dir = 1;

    rc = remove_tree_ino(target);
    if (!rc) rc = dir_remove_at(&dir, idx);
    if (!rc) {
        if (was_dir && dir.nlink > 2) dir.nlink--;
        dir.mtime = now_sec();
        rc = inode_write(parent, &dir);
    }
    UNLOCK();
    return rc;
}

static int rename_locked(const char *from, const char *to, int *published_out) {
    if (published_out) *published_out = 0;
    if (!G.mounted) return -EINVAL;

    uint32_t fp = 0, tp = 0;
    char fname[FS_NAME_MAX + 1], tname[FS_NAME_MAX + 1];
    int rc = resolve_parent(from, &fp, fname);
    if (rc) return rc;
    rc = resolve_parent(to, &tp, tname);
    if (rc) return rc;

    fs_inode_t fdir_store, tdir_store;
    fs_inode_t *fdir = &fdir_store;
    fs_inode_t *tdir = &tdir_store;
    rc = inode_read(fp, fdir);
    if (rc) return rc;
    if (fp == tp) {
        tdir = fdir; /* 同一父目录：必须共用同一份内存副本，否则新增项会丢失 */
    } else {
        rc = inode_read(tp, tdir);
        if (rc) return rc;
    }

    uint32_t fino = 0, fidx = 0;
    rc = dir_find(fdir, fname, &fino, &fidx);
    if (rc) return -ENOENT;
    fs_inode_t fnode;
    rc = inode_read(fino, &fnode);
    if (rc) return rc;
    if (fnode.mode == FS_MODE_FREE) return -EIO;

    /* 禁止将目录移动到自身子目录下 */
    if (fnode.mode == FS_MODE_DIR && fp != tp) {
        uint32_t walk = tp;
        while (walk != G.sb.root_ino) {
            if (walk == fino) return -EINVAL;
            fs_inode_t wnode;
            if (inode_read(walk, &wnode) != 0) break;
            uint32_t up = 0;
            if (dir_find(&wnode, "..", &up, NULL) != 0 || up == walk) break;
            walk = up;
        }
    }

    uint32_t tino = 0, tidx = 0;
    int has_target = (dir_find(tdir, tname, &tino, &tidx) == 0);
    fs_inode_t tnode;
    memset(&tnode, 0, sizeof tnode);
    if (has_target) {
        if (tino == fino) {
            if (published_out) *published_out = 1;
            return 0;
        }
        rc = inode_read(tino, &tnode);
        if (rc) return rc;
        if (fnode.mode == FS_MODE_DIR && tnode.mode != FS_MODE_DIR) return -ENOTDIR;
        if (fnode.mode != FS_MODE_DIR && tnode.mode == FS_MODE_DIR) return -EISDIR;
        if (tnode.mode == FS_MODE_DIR) {
            /* 目标目录必须为空 */
            uint32_t n = tnode.size / FS_DIRENT_SIZE;
            fs_dirent_t de;
            for (uint32_t i = 0; i < n; i++) {
                ssize_t got = inode_read_data(&tnode, i * FS_DIRENT_SIZE, &de, sizeof de);
                if (got < 0 || (size_t)got != sizeof de) return got < 0 ? (int)got : -EIO;
                if (!de.ino) continue;
                if (str_eq(de.name, ".") || str_eq(de.name, "..")) continue;
                return -ENOTEMPTY;
            }
        }
        /* 先原地切换目标目录项指向 fino，成功后再移除源项并回收旧 inode */
        if (published_out) *published_out = 1; /* includes uncertain partial publication */
        rc = dir_set_entry(tdir, tidx, tname, fino);
        if (rc) return rc;
    } else {
        if (published_out) *published_out = 1;
        rc = dir_add(tdir, tname, fino);
        if (rc) return rc;
    }
    if (published_out) *published_out = 1;

    rc = dir_remove_at(fdir, fidx);
    if (rc) return rc;

    if (fnode.mode == FS_MODE_DIR) {
        if (fp != tp) {
            /* 目录跨父移动：修正 ".." 指向 */
            uint32_t didx = 0;
            if (dir_find(&fnode, "..", NULL, &didx) == 0) {
                rc = dir_set_entry(&fnode, didx, "..", tp);
                if (!rc) rc = inode_write(fino, &fnode);
                if (rc) return rc;
            }
            if (fdir->nlink > 2) fdir->nlink--;
            if (!has_target) tdir->nlink++;
        } else if (has_target) {
            if (tdir->nlink > 2) tdir->nlink--;
        }
    }

    fdir->mtime = tdir->mtime = now_sec();
    rc = inode_write(fp, fdir);
    if (!rc && fp != tp) rc = inode_write(tp, tdir);
    if (rc) return rc;

    if (has_target) {
        if (tnode.mode != FS_MODE_DIR && tnode.nlink > 1) {
            tnode.nlink--;
            rc = inode_write(tino, &tnode);
        } else {
            rc = inode_free(tino);
        }
        if (rc) return rc;
    }

    rc = bm_flush(G.ibmap, G.ibmap_bytes, G.sb.inode_bitmap_blk, G.sb.inode_bitmap_blocks);
    if (!rc) rc = bm_flush(G.bmap, G.bmap_bytes, G.sb.block_bitmap_blk, G.sb.block_bitmap_blocks);
    G.sb.last_write_time = now_sec();
    if (!rc) rc = sb_write();
    if (!rc) rc = sync_fd(G.fd);
    return rc;
}

int fs_rename(const char *from, const char *to) {
    if (!G.mounted) return -EINVAL;
    LOCK();
    int rc = rename_locked(from, to, NULL);
    UNLOCK();
    return rc;
}

/* ---------------- 文件句柄 ---------------- */

struct fs_file {
    uint32_t ino;
    int      flags;
    uint64_t pos;
    int      dirty;
    uint64_t mount_gen, ino_gen;
};

static int handle_valid(const fs_file_t *f) {
    return f && G.mounted && G.ino_gen && f->mount_gen == G.mount_gen &&
        f->ino < G.sb.inode_count && f->ino_gen == G.ino_gen[f->ino];
}

static fs_file_t *fs_open_locked(const char *path, int flags) {
    int mode = flags & FS_O_RDWR;
    if (!path || !mode || (flags & ~(FS_O_RDWR | FS_O_CREAT | FS_O_TRUNC | FS_O_APPEND | FS_O_COMMIT)) ||
        (mode == FS_O_RDONLY && (flags & (FS_O_CREAT | FS_O_TRUNC | FS_O_APPEND | FS_O_COMMIT)))) {
        errno = EINVAL; return NULL;
    }
    if (!G.mounted) { errno = EINVAL; return NULL; }

    fs_file_t *f = calloc(1, sizeof *f);
    if (!f) { errno = ENOMEM; return NULL; }
    uint32_t ino = 0;
    int rc = resolve_path(path, &ino);
    if (rc == -ENOENT && (flags & FS_O_CREAT)) {
        uint32_t parent = 0;
        char name[FS_NAME_MAX + 1];
        rc = resolve_parent(path, &parent, name);
        if (!rc) {
            fs_inode_t dir;
            rc = inode_read(parent, &dir);
            if (!rc) {
                if (dir_find(&dir, name, NULL, NULL) == 0) {
                    rc = -EEXIST;
                } else {
                    rc = inode_alloc(FS_MODE_FILE, &ino);
                    if (!rc) rc = dir_add(&dir, name, ino);
                    if (!rc) {
                        dir.mtime = now_sec();
                        rc = inode_write(parent, &dir);
                    }
                    /* Failed directory writes can have published ino: retain for FSCK. */
                }
            }
        }
    }
    if (rc) {  errno = -rc; free(f); return NULL; }

    fs_inode_t node;
    rc = inode_read(ino, &node);
    if (rc) {  errno = -rc; free(f); return NULL; }
    if (node.mode != FS_MODE_FILE) {  errno = EISDIR; free(f); return NULL; }
    if ((flags & FS_O_TRUNC) && node.size > 0) {
        rc = inode_truncate(ino, &node);
        if (rc) { errno = -rc; free(f); return NULL; }
        node.commit_flag = 0;
        node.checksum = 0;
        node.mtime = now_sec();
        rc = inode_write(ino, &node);
        if (rc) {  errno = -rc; free(f); return NULL; }
    }

    f->mount_gen = G.mount_gen;
    f->ino_gen = G.ino_gen[ino];
    f->dirty = !!(flags & FS_O_COMMIT);
    f->ino = ino;
    f->flags = flags;
    f->pos = (flags & FS_O_APPEND) ? node.size : 0;

    return f;
}

fs_file_t *fs_open(const char *path, int flags) { LOCK(); fs_file_t *f = fs_open_locked(path, flags); UNLOCK(); return f; }

ssize_t fs_read(fs_file_t *f, void *buf, size_t len) {
    if (!f || (f->flags & FS_O_RDWR) == FS_O_WRONLY) { errno = EBADF; return -1; }
    if (!G.mounted) { errno = EINVAL; return -1; }
    LOCK();
    if (!handle_valid(f)) { UNLOCK(); errno = EBADF; return -1; }
    fs_inode_t node;
    int rc = inode_read(f->ino, &node);
    if (rc) { UNLOCK(); errno = -rc; return -1; }
    ssize_t n = inode_read_data(&node, (uint32_t)f->pos, buf, len);
    if (n < 0) { UNLOCK(); errno = (int)-n; return -1; }
    f->pos += (uint64_t)n;
    UNLOCK();
    return n;
}

static ssize_t fs_write_locked(fs_file_t *f, const void *buf, size_t len) {
    if (!f || (f->flags & FS_O_RDWR) == FS_O_RDONLY) { errno = EBADF; return -1; }
    if (!G.mounted) { errno = EINVAL; return -1; }

    if (!handle_valid(f)) {  errno = EBADF; return -1; }
    fs_inode_t node;
    int rc = inode_read(f->ino, &node);
    if (rc) {  errno = -rc; return -1; }
    if (f->flags & FS_O_APPEND) f->pos = node.size;

    if (write_range(f->pos, len)) { errno = EFBIG; return -1; }
    int err = 0;
    ssize_t n = inode_write_data(&node, (uint32_t)f->pos, buf, len, &err);
    if (n > 0 || err) {
        /* 即使写入失败也要落盘 inode：bmap 可能已分配间接块，
         * 不写回会产生"位图已占用但无 inode 引用"的孤儿块。 */
        if (n > 0) {
            f->pos += (uint64_t)n;
            node.mtime = now_sec();
            node.commit_flag = 0; /* 内容已变，提交状态作废 */
            node.checksum = 0;
            f->dirty = 1;
        }
        rc = inode_write(f->ino, &node);
        if (rc) {  errno = -rc; return -1; }
    }

    if (err) errno = -err;
    return n;
}

ssize_t fs_write(fs_file_t *f, const void *buf, size_t len) { LOCK(); ssize_t n = fs_write_locked(f, buf, len); UNLOCK(); return n; }

int fs_seek(fs_file_t *f, int64_t off, int whence) {
    if (!f) { errno = EBADF; return -1; }
    LOCK();
    if (!handle_valid(f)) { UNLOCK(); errno = EBADF; return -1; }
    int64_t base = 0;
    if (whence == SEEK_CUR) base = (int64_t)f->pos;
    else if (whence == SEEK_END) {
        fs_inode_t node;
        int rc = inode_read(f->ino, &node);
        if (rc) { UNLOCK(); errno = -rc; return -1; }
        base = node.size;
    }
    if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) {
        UNLOCK(); errno = EINVAL; return -1;
    }
    if (off < -base || off > (int64_t)UINT32_MAX - base) {
        UNLOCK(); errno = EINVAL; return -1;
    }
    int64_t np = base + off;
    if (np < 0) { UNLOCK(); errno = EINVAL; return -1; }
    f->pos = (uint64_t)np;
    UNLOCK();
    return 0;
}

int64_t fs_tell(fs_file_t *f) { return f ? (int64_t)f->pos : -1; }

static int fs_close_locked(fs_file_t *f) {
    if (!f) { errno = EBADF; return -1; }
    if (!G.mounted) { free(f); errno = EINVAL; return -1; }

    if (!handle_valid(f)) {  free(f); errno = EBADF; return -1; }
    int rc = 0;
    if ((f->flags & FS_O_COMMIT) && f->dirty) {
        /* 安全提交：读取完整内容计算校验和，写入 commit_flag */
        fs_inode_t node;
        rc = inode_read(f->ino, &node);
        if (!rc) {
            uint8_t *content = (uint8_t *)malloc(node.size ? node.size : 1);
            if (!content) {
                rc = -ENOMEM;
            } else {
                uint32_t crc = crc32_init();
                uint32_t off = 0;
                while (off < node.size) {
                    ssize_t got = inode_read_data(&node, off, content + off, node.size - off);
                    if (got <= 0) { rc = got < 0 ? (int)got : -EIO; break; }
                    off += (uint32_t)got;
                }
                if (!rc && off != node.size) rc = -EIO;
                if (!rc) crc = crc32_update(crc, content, off);
                free(content);
                if (!rc) {
                    node.checksum = crc ^ 0xFFFFFFFFu;
                    node.commit_flag = 1;
                    node.mtime = now_sec();
                    rc = inode_write(f->ino, &node);
                    if (!rc) rc = sync_fd(G.fd);
                    if (rc) {
                        node.commit_flag = 0;
                        node.checksum = 0;
                        if (!inode_write(f->ino, &node)) (void)sync_fd(G.fd);
                    }
                }
            }
        }
    }

    free(f);
    if (rc) { errno = -rc; return -1; }
    return 0;
}

int fs_close(fs_file_t *f) { LOCK(); int rc = fs_close_locked(f); UNLOCK(); return rc; }

/* ---------------- 便捷接口 ---------------- */

int fs_write_file(const char *path, const void *data, size_t len) {
    fs_file_t *f = fs_open(path, FS_O_WRONLY | FS_O_CREAT | FS_O_TRUNC);
    if (!f) return -errno;
    size_t done = 0;
    while (done < len) {
        ssize_t n = fs_write(f, (const uint8_t *)data + done, len - done);
        if (n <= 0) {
            int rc = -errno;
            fs_close(f);
            return rc ? rc : -EIO;
        }
        done += (size_t)n;
    }
    if (fs_close(f) != 0) return -errno;
    return 0;
}

int fs_write_atomic(const char *path, const void *data, size_t len) {
    if (!path || (!data && len)) return -EINVAL;
    pthread_mutex_lock(&g_atomic_lock);
    LOCK();
    uint32_t parent;
    char name[FS_NAME_MAX + 1], tmp[512];
    int rc = G.mounted ? resolve_parent(path, &parent, name) : -EINVAL;
    fs_inode_t dir;
    if (!rc) rc = inode_read(parent, &dir);
    if (!rc) {
        const char *slash = strrchr(path, '/');
        size_t prefix = slash ? (size_t)(slash - path + 1) : 0;
        if (prefix + 26 >= sizeof tmp) rc = -ENAMETOOLONG;
        else {
            memcpy(tmp, path, prefix);
            do {
                snprintf(tmp + prefix, sizeof tmp - prefix, ".a%016llx.tmp",
                         (unsigned long long)++g_atomic_seq);
                rc = dir_find(&dir, tmp + prefix, NULL, NULL);
            } while (rc == 0);
            if (rc == -ENOENT) rc = 0;
        }
    }
    fs_file_t *f = NULL;
    uint32_t temp_ino = 0;
    if (!rc) {
        f = fs_open_locked(tmp, FS_O_WRONLY | FS_O_CREAT | FS_O_COMMIT);
        if (!f) rc = -errno;
        else temp_ino = f->ino;
    }
    size_t done = 0;
    while (!rc && done < len) {
        ssize_t n = fs_write_locked(f, (const char *)data + done, len - done);
        if (n <= 0) rc = errno ? -errno : -EIO;
        else done += (size_t)n;
    }
    if (f && fs_close_locked(f) && !rc) rc = -errno;
    int published = 0;
    if (!rc) rc = rename_locked(tmp, path, &published);
    if (rc && temp_ino && !published) {
        uint32_t idx, found;
        if (!inode_read(parent, &dir) &&
            !dir_find(&dir, strrchr(tmp, '/') ? strrchr(tmp, '/') + 1 : tmp, &found, &idx) &&
            found == temp_ino && !dir_remove_at(&dir, idx)) {
            int cleanup = inode_write(parent, &dir);
            if (!cleanup) cleanup = sync_fd(G.fd);
            if (!cleanup) cleanup = inode_free(temp_ino);
            if (cleanup) LOGW("temporary cleanup failed: %d; FSCK required", cleanup);
        }
    }
    UNLOCK();
    pthread_mutex_unlock(&g_atomic_lock);
    return rc;
}

static int read_file_locked(const char *path, void **data, size_t *len, int verified) {
    uint32_t ino;
    int rc = G.mounted ? resolve_path(path, &ino) : -EINVAL;
    fs_inode_t node;
    if (!rc) rc = inode_read(ino, &node);
    if (rc) return rc;
    if (node.mode != FS_MODE_FILE) return -EISDIR;
    if (verified && node.commit_flag != 1) return -EIO;
    void *buf = malloc(node.size ? node.size : 1);
    if (!buf) return -ENOMEM;
    ssize_t n = inode_read_data(&node, 0, buf, node.size);
    if (n < 0 || (size_t)n != node.size) rc = n < 0 ? (int)n : -EIO;
    else if (verified && crc32_calc(buf, node.size) != node.checksum) rc = -EIO;
    if (rc) { free(buf); return rc; }
    *data = buf;
    *len = node.size;
    return 0;
}

int fs_read_file(const char *path, void **data, size_t *len) {
    if (data) *data = NULL;
    if (len) *len = 0;
    if (!path || !data || !len) return -EINVAL;
    LOCK();
    int rc = read_file_locked(path, data, len, 0);
    UNLOCK();
    return rc;
}

int fs_read_verified(const char *path, void **data, size_t *len) {
    if (data) *data = NULL;
    if (len) *len = 0;
    if (!path || !data || !len) return -EINVAL;
    LOCK();
    int rc = read_file_locked(path, data, len, 1);
    UNLOCK();
    return rc;
}

int fs_append_file(const char *path, const void *data, size_t len) {
    fs_file_t *f = fs_open(path, FS_O_WRONLY | FS_O_CREAT | FS_O_APPEND);
    if (!f) return -errno;
    size_t done = 0;
    while (done < len) {
        ssize_t n = fs_write(f, (const uint8_t *)data + done, len - done);
        if (n <= 0) {
            int rc = -errno;
            fs_close(f);
            return rc ? rc : -EIO;
        }
        done += (size_t)n;
    }
    if (fs_close(f) != 0) return -errno;
    return 0;
}

/* ---------------- LRU 缓存配置 ---------------- */

int fs_cache_configure(uint32_t capacity_blocks) {
    if (!G.mounted) return -EINVAL;
    LOCK();
    bc_resize(capacity_blocks);
    UNLOCK();
    return 0;
}

int fs_cache_get_stats(fs_cache_stats_t *st) {
    if (!st) return -EINVAL;
    if (!G.mounted) return -EINVAL;
    LOCK();
    bc_get_stats(st);
    UNLOCK();
    return 0;
}

void fs_cache_reset_stats(void) {
    if (!G.mounted) return;
    LOCK();
    bc_reset_stats();
    UNLOCK();
}

/* ---------------- 一致性检查 ---------------- */

typedef struct {
    buf_t   rep;
    uint8_t *ref_bm;     /* 被引用的数据块 */
    uint32_t ref_count;
    uint32_t errors;
    uint32_t warnings;
} chk_ctx_t;

static void chk_add(chk_ctx_t *c, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char tmp[512];
    vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    buf_append_str(&c->rep, tmp);
    buf_append_str(&c->rep, "\n");
}

static int walk_blocks(chk_ctx_t *c, uint32_t ino, fs_inode_t *node) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < FS_DIRECT; i++) {
        uint32_t b = node->direct[i];
        if (!b) continue;
        if (b < G.sb.data_blk || b >= G.sb.total_blocks) {
            chk_add(c, "[错误] inode %u 直接块 %u 指向非法块 %u", ino, i, b);
            c->errors++;
            continue;
        }
        if (!bm_test(G.bmap, b)) {
            chk_add(c, "[错误] inode %u 引用了未分配块 %u", ino, b);
            c->errors++;
        }
        if (bm_test(c->ref_bm, b)) {
            chk_add(c, "[错误] 块 %u 被重复引用（inode %u）", b, ino);
            c->errors++;
        }
        bm_set(c->ref_bm, b);
        count++;
    }
    if (node->indirect) {
        uint32_t b = node->indirect;
        if (b < G.sb.data_blk || b >= G.sb.total_blocks || !bm_test(G.bmap, b)) {
            chk_add(c, "[错误] inode %u 一级间接块非法 %u", ino, b);
            c->errors++;
        } else {
            if (!bm_test(c->ref_bm, b)) { bm_set(c->ref_bm, b); count++; }
            uint32_t ptrs[FS_INDIRECT_PTRS];
            if (bc_read(b, ptrs) == 0) {
                for (uint32_t i = 0; i < FS_INDIRECT_PTRS; i++) {
                    uint32_t pb = ptrs[i];
                    if (!pb) continue;
                    if (pb < G.sb.data_blk || pb >= G.sb.total_blocks || !bm_test(G.bmap, pb)) {
                        chk_add(c, "[错误] inode %u 间接块项 %u 非法 %u", ino, i, pb);
                        c->errors++;
                        continue;
                    }
                    if (bm_test(c->ref_bm, pb)) {
                        chk_add(c, "[错误] 块 %u 被重复引用（inode %u）", pb, ino);
                        c->errors++;
                    }
                    bm_set(c->ref_bm, pb);
                    count++;
                }
            }
        }
    }
    if (node->dindirect) {
        uint32_t b = node->dindirect;
        if (b < G.sb.data_blk || b >= G.sb.total_blocks || !bm_test(G.bmap, b)) {
            chk_add(c, "[错误] inode %u 二级间接块非法 %u", ino, b);
            c->errors++;
        } else {
            if (!bm_test(c->ref_bm, b)) { bm_set(c->ref_bm, b); count++; }
            uint32_t l1[FS_INDIRECT_PTRS];
            if (bc_read(b, l1) == 0) {
                for (uint32_t i = 0; i < FS_INDIRECT_PTRS; i++) {
                    if (!l1[i]) continue;
                    if (l1[i] < G.sb.data_blk || l1[i] >= G.sb.total_blocks || !bm_test(G.bmap, l1[i])) {
                        chk_add(c, "[错误] inode %u 二级间接项 %u 非法 %u", ino, i, l1[i]);
                        c->errors++;
                        continue;
                    }
                    if (!bm_test(c->ref_bm, l1[i])) { bm_set(c->ref_bm, l1[i]); count++; }
                    uint32_t l2[FS_INDIRECT_PTRS];
                    if (bc_read(l1[i], l2) != 0) continue;
                    for (uint32_t j = 0; j < FS_INDIRECT_PTRS; j++) {
                        uint32_t pb = l2[j];
                        if (!pb) continue;
                        if (pb < G.sb.data_blk || pb >= G.sb.total_blocks || !bm_test(G.bmap, pb)) {
                            chk_add(c, "[错误] inode %u 二级数据块 %u 非法 %u", ino, j, pb);
                            c->errors++;
                            continue;
                        }
                        if (bm_test(c->ref_bm, pb)) {
                            chk_add(c, "[错误] 块 %u 被重复引用（inode %u）", pb, ino);
                            c->errors++;
                        }
                        bm_set(c->ref_bm, pb);
                        count++;
                    }
                }
            }
        }
    }
    uint32_t expect = (node->size + BS - 1) / BS;
    if (node->mode == FS_MODE_FILE && count < expect) {
        chk_add(c, "[警告] inode %u 大小 %u 需要 %u 块，实际引用 %u 块", ino, node->size, expect, count);
        c->warnings++;
    }
    return 0;
}

int fs_check(int repair, char *report, size_t report_len) {
    if (!G.mounted) return -EINVAL;
    LOCK();
    chk_ctx_t c;
    memset(&c, 0, sizeof c);
    buf_init(&c.rep);
    c.ref_bm = (uint8_t *)calloc(1, G.bmap_bytes);
    if (!c.ref_bm) { UNLOCK(); return -ENOMEM; }

    /* 1. 超级块：重新从磁盘读取，校验落盘内容（内存副本可能已被更新但尚未写回） */
    {
        fs_super_t disk;
        if (bc_read(0, &disk) != 0) {
            chk_add(&c, "[错误] 超级块读取失败");
            c.errors++;
        } else {
            if (disk.magic != FS_MAGIC || disk.version != FS_VERSION || disk.block_size != BS) {
                chk_add(&c, "[错误] 超级块魔数或版本非法");
                c.errors++;
            }
            if (disk.checksum != sb_checksum(&disk)) {
                chk_add(&c, "[错误] 超级块校验和不匹配");
                c.errors++;
            }
            if (disk.total_blocks != G.sb.total_blocks || disk.data_blk != G.sb.data_blk ||
                disk.inode_count != G.sb.inode_count) {
                chk_add(&c, "[错误] 磁盘超级块布局与内存不一致");
                c.errors++;
            }
        }
    }

    /* 2. 位图计数 */
    uint32_t used_blocks = bm_count(G.bmap, G.sb.total_blocks);
    uint32_t used_inodes = bm_count(G.ibmap, G.sb.inode_count);
    if (G.sb.free_blocks != G.sb.total_blocks - used_blocks) {
        chk_add(&c, "[错误] 空闲块计数不一致：记录 %u，实际 %u", G.sb.free_blocks,
                G.sb.total_blocks - used_blocks);
        c.errors++;
        if (repair) G.sb.free_blocks = G.sb.total_blocks - used_blocks;
    }
    if (G.sb.free_inodes != G.sb.inode_count - used_inodes) {
        chk_add(&c, "[错误] 空闲 inode 计数不一致：记录 %u，实际 %u", G.sb.free_inodes,
                G.sb.inode_count - used_inodes);
        c.errors++;
        if (repair) G.sb.free_inodes = G.sb.inode_count - used_inodes;
    }

    /* 3. inode 与块引用 */
    for (uint32_t ino = 1; ino < G.sb.inode_count; ino++) {
        if (!bm_test(G.ibmap, ino)) continue;
        fs_inode_t node;
        if (inode_read(ino, &node) != 0) {
            chk_add(&c, "[错误] inode %u 读取失败", ino);
            c.errors++;
            continue;
        }
        if (node.mode == FS_MODE_FREE) {
            chk_add(&c, "[错误] inode %u 位图标记已用但内容为空", ino);
            c.errors++;
            if (repair) { bm_clear(G.ibmap, ino); }
            continue;
        }
        walk_blocks(&c, ino, &node);

        /* 4. 目录项检查 */
        if (node.mode == FS_MODE_DIR) {
            uint32_t n = node.size / FS_DIRENT_SIZE;
            int has_dot = 0, has_dotdot = 0;
            for (uint32_t i = 0; i < n; i++) {
                fs_dirent_t de;
                ssize_t got = inode_read_data(&node, i * FS_DIRENT_SIZE, &de, sizeof de);
                if (got < 0 || (size_t)got != sizeof de) break;
                if (!de.ino) continue;
                if (str_eq(de.name, ".")) { has_dot = 1; continue; }
                if (str_eq(de.name, "..")) { has_dotdot = 1; continue; }
                if (de.ino >= G.sb.inode_count || !bm_test(G.ibmap, de.ino)) {
                    chk_add(&c, "[错误] 目录 inode %u 的项 %s 指向未分配 inode %u", ino, de.name, de.ino);
                    c.errors++;
                    if (repair) {
                        fs_dirent_t zero;
                        memset(&zero, 0, sizeof zero);
                        int err = 0;
                        inode_write_data(&node, i * FS_DIRENT_SIZE, &zero, sizeof zero, &err);
                    }
                    continue;
                }
                fs_inode_t child;
                if (inode_read(de.ino, &child) != 0 || child.mode == FS_MODE_FREE) {
                    chk_add(&c, "[错误] 目录 inode %u 的项 %s 指向空 inode %u", ino, de.name, de.ino);
                    c.errors++;
                }
            }
            if (!has_dot || !has_dotdot) {
                chk_add(&c, "[警告] 目录 inode %u 缺少 . 或 .. 项", ino);
                c.warnings++;
            }
            if (repair) inode_write(ino, &node);
        }
    }

    /* 5. 孤儿块（标记已用但无人引用） */
    uint32_t orphans = 0;
    for (uint32_t b = G.sb.data_blk; b < G.sb.total_blocks; b++) {
        if (bm_test(G.bmap, b) && !bm_test(c.ref_bm, b)) orphans++;
    }
    if (orphans) {
        chk_add(&c, "[警告] 发现 %u 个孤儿块（已分配但无 inode 引用）", orphans);
        c.warnings++;
        if (repair) {
            for (uint32_t b = G.sb.data_blk; b < G.sb.total_blocks; b++)
                if (bm_test(G.bmap, b) && !bm_test(c.ref_bm, b)) block_free(b);
            chk_add(&c, "[修复] 已回收 %u 个孤儿块", orphans);
        }
    }

    if (repair) {
        bm_flush(G.ibmap, G.ibmap_bytes, G.sb.inode_bitmap_blk, G.sb.inode_bitmap_blocks);
        bm_flush(G.bmap, G.bmap_bytes, G.sb.block_bitmap_blk, G.sb.block_bitmap_blocks);
        sb_write();
        fsync(G.fd);
    }

    chk_add(&c, "检查完成：错误 %u，警告 %u", c.errors, c.warnings);
    if (report && report_len) {
        size_t n = c.rep.len < report_len - 1 ? c.rep.len : report_len - 1;
        memcpy(report, c.rep.data ? (const char *)c.rep.data : "", n);
        report[n] = '\0';
    }
    int errs = (int)c.errors;
    buf_free(&c.rep);
    free(c.ref_bm);
    UNLOCK();
    return errs;
}

const char *fs_strerror(int err) {
    if (err >= 0) return "成功";
    return strerror(-err);
}
