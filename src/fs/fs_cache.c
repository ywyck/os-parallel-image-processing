/* fs_cache.c —— LRU 块缓存（选做扩展：同学 B）
 *
 * 写穿透仅写入内核，持久化仍需要 fsync；失败写入使对应缓存失效。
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
    uint64_t backend_reads, backend_writes, read_errors, write_errors;
    uint64_t class_reads[3], class_hits[3], class_misses[3];
} C;

static uint64_t stats_generation; /* Accessed under the existing FS lock. */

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
        if (n == 0) return -EIO;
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

/* Internal observation only: no custom-cache mutation or accounting.
 * A miss still incurs backend I/O and may affect the host page cache. */
int bc_inspect_read(uint32_t blk, void *buf) {
    if (!buf) return -EINVAL;
    bc_entry_t *e = bc_lookup(blk);
    if (e) { memcpy(buf, e->data, FS_BLOCK_SIZE); return 0; }
    return raw_pread(blk, buf);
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
    ++stats_generation;
    bc_shutdown();
    memset(C.buckets, 0, sizeof C.buckets);
    C.head = C.tail = NULL;
    C.capacity = capacity;
    C.used = 0;
    C.accesses = C.hits = C.misses = C.evictions = C.writes = 0;
    C.backend_reads = C.backend_writes = C.read_errors = C.write_errors = 0;
    memset(C.class_reads, 0, sizeof C.class_reads);
    memset(C.class_hits, 0, sizeof C.class_hits);
    memset(C.class_misses, 0, sizeof C.class_misses);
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

static int backend_read(uint32_t blk, void *buf) {
    C.backend_reads++;
    int rc = raw_pread(blk, buf);
    if (rc) C.read_errors++;
    return rc;
}

int bc_read(uint32_t blk, void *buf) { return bc_read_kind(blk, buf, BC_OTHER); }

int bc_read_kind(uint32_t blk, void *buf, unsigned kind) {
    if (kind > BC_DATA) kind = BC_OTHER;
    C.class_reads[kind]++;
    C.accesses++;
    if (C.capacity == 0) {
        C.misses++; C.class_misses[kind]++;
        return backend_read(blk, buf);
    }
    bc_entry_t *e = bc_lookup(blk);
    if (e) {
        C.hits++; C.class_hits[kind]++;
        if (C.head != e) {
            bc_unlink_lru(e);
            bc_push_front(e);
        }
        memcpy(buf, e->data, FS_BLOCK_SIZE);
        return 0;
    }
    C.misses++; C.class_misses[kind]++;
    int rc = backend_read(blk, buf);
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
    C.backend_writes++;
    int rc = raw_pwrite(blk, buf); /* 写穿透：先写入内核 */
    if (rc) { C.write_errors++; bc_invalidate(blk); return rc; }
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
    st->backend_reads = C.backend_reads; st->backend_writes = C.backend_writes;
    st->read_errors = C.read_errors; st->write_errors = C.write_errors;
    memcpy(st->class_reads, C.class_reads, sizeof C.class_reads);
    memcpy(st->class_hits, C.class_hits, sizeof C.class_hits);
    memcpy(st->class_misses, C.class_misses, sizeof C.class_misses);
}

void bc_reset_stats(void) {
    ++stats_generation;
    C.accesses = C.hits = C.misses = C.evictions = C.writes = 0;
    C.backend_reads = C.backend_writes = C.read_errors = C.write_errors = 0;
    memset(C.class_reads, 0, sizeof C.class_reads);
    memset(C.class_hits, 0, sizeof C.class_hits);
    memset(C.class_misses, 0, sizeof C.class_misses);
}

size_t bc_order(uint32_t *blocks, size_t capacity) {
    size_t n = 0;
    for (bc_entry_t *e = C.head; e; e = e->next) {
        if (blocks && n < capacity) blocks[n] = e->blk;
        ++n;
    }
    return n;
}

void bc_inspect_cache(uint32_t head_limit, uint32_t tail_limit, fs_cache_snapshot_t *out) {
    bc_get_stats(&out->stats);
    out->stats_generation=stats_generation;
    out->total=C.used;
    out->head_count=C.used<head_limit?C.used:head_limit;
    uint32_t remaining=C.used-out->head_count;
    out->tail_count=remaining<tail_limit?remaining:tail_limit;
    out->omitted=remaining-out->tail_count;
    bc_entry_t *e=C.head;
    for(uint32_t i=0;i<out->head_count;++i,e=e->next)out->head[i]=e->blk;
    e=C.tail;
    for(uint32_t i=out->tail_count;i>0;--i,e=e->prev)out->tail[i-1]=e->blk;
}
