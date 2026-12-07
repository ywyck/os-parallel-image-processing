/* fs_cache.c —— LRU 块缓存（选做扩展：同学 B）
 *
 * 策略：写穿透（write-through）。每次写都立即落盘，再更新缓存；
 * 释放块时主动失效缓存条目。因此缓存中的数据永远与磁盘一致，
 * 不存在"脏块丢失"的一致性风险，代价是写操作无法批量合并。
 *
 * 统计口径：
 *   accesses = 读次数 + 写次数
 *   hits     = 读命中次数（写不计入命中，避免命中率虚高）
 *   misses   = 读未命中次数
 *   命中率   = hits / (hits + misses)
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "fs_internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct bc_entry {
    uint32_t          blk;
    struct bc_entry  *hnext; /* 哈希链 */
    struct bc_entry  *prev;  /* LRU 链表，head 为最近使用 */
    struct bc_entry  *next;
    uint8_t           data[FS_BLOCK_SIZE];
} bc_entry_t;

#define BC_BUCKETS 1024u

static struct {
    int         fd;
    uint32_t    capacity;
    uint32_t    used;
    bc_entry_t *buckets[BC_BUCKETS];
    bc_entry_t *head;
    bc_entry_t *tail;
    uint64_t    accesses;
    uint64_t    hits;
    uint64_t    misses;
    uint64_t    evictions;
    uint64_t    writes;
} C;

static uint32_t bc_hash(uint32_t blk) { return (blk * 2654435761u) % BC_BUCKETS; }

void bc_set_fd(int fd) { C.fd = fd; }

static int raw_pread(uint32_t blk, void *buf) {
    if (C.fd < 0) return -EBADF;
    off_t off = (off_t)blk * FS_BLOCK_SIZE;
    size_t done = 0;
    while (done < FS_BLOCK_SIZE) {
        ssize_t n = pread(C.fd, (uint8_t *)buf + done, FS_BLOCK_SIZE - done, off + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (n == 0) { /* 镜像比预期短：按零填充 */
            memset((uint8_t *)buf + done, 0, FS_BLOCK_SIZE - done);
            return 0;
        }
        done += (size_t)n;
    }
    return 0;
}

static int raw_pwrite(uint32_t blk, const void *buf) {
    if (C.fd < 0) return -EBADF;
    off_t off = (off_t)blk * FS_BLOCK_SIZE;
    size_t done = 0;
    while (done < FS_BLOCK_SIZE) {
        ssize_t n = pwrite(C.fd, (const uint8_t *)buf + done, FS_BLOCK_SIZE - done, off + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (n == 0) return -EIO;
        done += (size_t)n;
    }
    return 0;
}

static bc_entry_t *bc_lookup(uint32_t blk) {
    bc_entry_t *e = C.buckets[bc_hash(blk)];
    while (e) {
        if (e->blk == blk) return e;
        e = e->hnext;
    }
    return NULL;
}

static void bc_unlink_lru(bc_entry_t *e) {
    if (e->prev) e->prev->next = e->next; else C.head = e->next;
    if (e->next) e->next->prev = e->prev; else C.tail = e->prev;
    e->prev = e->next = NULL;
}

static void bc_push_front(bc_entry_t *e) {
    e->prev = NULL;
    e->next = C.head;
    if (C.head) C.head->prev = e;
    C.head = e;
    if (!C.tail) C.tail = e;
}

static void bc_hash_insert(bc_entry_t *e) {
    uint32_t h = bc_hash(e->blk);
    e->hnext = C.buckets[h];
    C.buckets[h] = e;
}

static void bc_hash_remove(bc_entry_t *e) {
    uint32_t h = bc_hash(e->blk);
    bc_entry_t **pp = &C.buckets[h];
    while (*pp) {
        if (*pp == e) { *pp = e->hnext; e->hnext = NULL; return; }
        pp = &(*pp)->hnext;
    }
}

static void bc_drop_entry(bc_entry_t *e) {
    bc_unlink_lru(e);
    bc_hash_remove(e);
    free(e);
    C.used--;
}

int bc_init(uint32_t capacity) {
    bc_shutdown();
    memset(C.buckets, 0, sizeof C.buckets);
    C.head = C.tail = NULL;
    C.capacity = capacity;
    C.used = 0;
    C.accesses = C.hits = C.misses = C.evictions = C.writes = 0;
    return 0;
}

void bc_shutdown(void) {
    bc_entry_t *e = C.head;
    while (e) {
        bc_entry_t *next = e->next;
        free(e);
        e = next;
    }
    memset(C.buckets, 0, sizeof C.buckets);
    C.head = C.tail = NULL;
    C.capacity = 0;
    C.used = 0;
}

int bc_resize(uint32_t capacity) {
    while (C.used > capacity && C.tail) {
        bc_drop_entry(C.tail);
        C.evictions++;
    }
    C.capacity = capacity;
    return 0;
}

int bc_read(uint32_t blk, void *buf) {
    C.accesses++;
    if (C.capacity == 0) {
        C.misses++;
        return raw_pread(blk, buf);
    }
    bc_entry_t *e = bc_lookup(blk);
    if (e) {
        C.hits++;
        if (C.head != e) {
            bc_unlink_lru(e);
            bc_push_front(e);
        }
        memcpy(buf, e->data, FS_BLOCK_SIZE);
        return 0;
    }
    C.misses++;
    int rc = raw_pread(blk, buf);
    if (rc) return rc;

    if (C.used >= C.capacity && C.tail) {
        bc_drop_entry(C.tail);
        C.evictions++;
    }
    e = (bc_entry_t *)malloc(sizeof(bc_entry_t));
    if (!e) return 0; /* 缓存分配失败不影响正确性 */
    e->blk = blk;
    e->hnext = NULL;
    memcpy(e->data, buf, FS_BLOCK_SIZE);
    bc_hash_insert(e);
    bc_push_front(e);
    C.used++;
    return 0;
}

int bc_write(uint32_t blk, const void *buf) {
    C.accesses++;
    C.writes++;
    int rc = raw_pwrite(blk, buf); /* 写穿透：先落盘 */
    if (rc) return rc;
    if (C.capacity == 0) return 0;

    bc_entry_t *e = bc_lookup(blk);
    if (e) {
        memcpy(e->data, buf, FS_BLOCK_SIZE);
        if (C.head != e) {
            bc_unlink_lru(e);
            bc_push_front(e);
        }
        return 0;
    }
    if (C.used >= C.capacity && C.tail) {
        bc_drop_entry(C.tail);
        C.evictions++;
    }
    e = (bc_entry_t *)malloc(sizeof(bc_entry_t));
    if (!e) return 0;
    e->blk = blk;
    e->hnext = NULL;
    memcpy(e->data, buf, FS_BLOCK_SIZE);
    bc_hash_insert(e);
    bc_push_front(e);
    C.used++;
    return 0;
}

void bc_invalidate(uint32_t blk) {
    bc_entry_t *e = bc_lookup(blk);
    if (e) bc_drop_entry(e);
}

void bc_invalidate_all(void) {
    bc_entry_t *e = C.head;
    while (e) {
        bc_entry_t *next = e->next;
        free(e);
        e = next;
    }
    memset(C.buckets, 0, sizeof C.buckets);
    C.head = C.tail = NULL;
    C.used = 0;
}

void bc_get_stats(fs_cache_stats_t *st) {
    st->capacity = C.capacity;
    st->used = C.used;
    st->accesses = C.accesses;
    st->hits = C.hits;
    st->misses = C.misses;
    st->evictions = C.evictions;
    st->writes = C.writes;
}

void bc_reset_stats(void) {
    C.accesses = C.hits = C.misses = C.evictions = C.writes = 0;
}
