/* Deterministic LRU experiment. Timed workload includes content verification.
 * Cold custom cache does not mean cold Linux Page Cache; fs_read includes inode IO.
 * Usage: bench_cache [image-prefix] [--csv path] [--trials N>=3]
 * The image is always a private mkstemp file beside the supplied prefix.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "fs.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define NFILES 64
#define BPF 8
static void pattern(unsigned file, unsigned block, uint8_t *buf) {
    uint32_t x = 0x9e3779b9u ^ (file * 0x85ebca6bu) ^ (block * 0xc2b2ae35u);
    for (unsigned i = 0; i < FS_BLOCK_SIZE; ++i) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5; buf[i] = (uint8_t)(x >> 24);
    }
}
static int prepare(const char *image) {
    int rc = fs_format(image, 4096, 512);
    if (!rc) rc = fs_mount(image);
    if (!rc) rc = fs_mkdir_p("/bench");
    uint8_t buf[BPF * FS_BLOCK_SIZE];
    for (unsigned i = 0; !rc && i < NFILES; ++i) {
        for (unsigned b = 0; b < BPF; ++b) pattern(i, b, buf + b * FS_BLOCK_SIZE);
        char path[64]; snprintf(path, sizeof path, "/bench/f%03u.bin", i);
        rc = fs_write_atomic(path, buf, sizeof buf);
    }
    return rc ? rc : fs_sync();
}
static double rate(uint64_t hits, uint64_t reads) { return reads ? (double)hits / reads : 0; }
static int trial(unsigned scenario, uint32_t capacity, fs_cache_stats_t *st, double *us) {
    fs_file_t *files[NFILES] = {0};
    unsigned nf = scenario == 2 ? 8 : NFILES, passes = scenario == 2 ? 4 : 2;
    int rc = 0;
    for (unsigned i = 0; i < nf; ++i) {
        char path[64]; snprintf(path, sizeof path, "/bench/f%03u.bin", i);
        files[i] = fs_open(path, FS_O_RDONLY);
        if (!files[i]) { rc = -errno; goto done; }
    }
    rc = fs_cache_configure(capacity);
    if (!rc) rc = fs_cache_clear();
    if (rc) goto done;
    fs_cache_reset_stats();
    struct timespec begin, end;
    if (clock_gettime(CLOCK_MONOTONIC, &begin)) { rc = -errno; goto done; }
    for (unsigned pass = 0; !rc && pass < passes; ++pass) {
        for (unsigned j = 0; !rc && j < nf * BPF; ++j) {
            unsigned i = scenario == 1 ? j % nf : j / BPF;
            unsigned b = scenario == 1 ? j / nf : j % BPF;
            uint8_t got[FS_BLOCK_SIZE], expected[FS_BLOCK_SIZE];
            if (fs_seek(files[i], (int64_t)b * FS_BLOCK_SIZE, SEEK_SET)) { rc = -errno; break; }
            ssize_t n = fs_read(files[i], got, sizeof got);
            if (n != sizeof got) { rc = n < 0 ? -errno : -EIO; break; }
            pattern(i, b, expected);
            if (memcmp(got, expected, sizeof got)) rc = -EIO;
        }
    }
    if (clock_gettime(CLOCK_MONOTONIC, &end) && !rc) rc = -errno;
    if (rc) goto done;
    *us = (end.tv_sec - begin.tv_sec) * 1000000.0 + (end.tv_nsec - begin.tv_nsec) / 1000.0;
    rc = fs_cache_get_stats(st);
    if (!rc && (st->accesses != st->hits + st->misses + st->writes || st->used > capacity ||
        (!capacity && st->hits) || st->read_errors || st->write_errors ||
        st->backend_reads != st->misses || st->writes ||
        st->class_reads[0] + st->class_reads[1] + st->class_reads[2] != st->hits + st->misses ||
        st->class_hits[0] + st->class_hits[1] + st->class_hits[2] != st->hits)) rc = -EIO;
done:
    for (unsigned i = 0; i < nf; ++i)
        if (files[i] && fs_close(files[i]) && !rc) rc = -errno;
    return rc;
}
int main(int argc, char **argv) {
    const char *prefix = "build/bench_cache.img", *csvpath = NULL;
    unsigned trials = 3; int positional = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--csv") && i + 1 < argc) csvpath = argv[++i];
        else if (!strcmp(argv[i], "--trials") && i + 1 < argc) {
            char *end; errno = 0; unsigned long n = strtoul(argv[++i], &end, 10);
            if (errno || *end || n < 3 || n > 1000) return 2;
            trials = (unsigned)n;
        } else if (argv[i][0] != '-' && !positional++) prefix = argv[i];
        else return 2;
    }
    FILE *csv = NULL;
    if (csvpath) { csv = fopen(csvpath, "wx"); if (!csv) { perror("CSV (must not exist)"); return 1; } }
    char *image = malloc(strlen(prefix) + 8);
    if (!image) { if (csv) fclose(csv); return 1; }
    sprintf(image, "%s.XXXXXX", prefix);
    int fd = mkstemp(image), rc = 0;
    if (fd < 0) { rc = -errno; goto done; }
    if (close(fd)) { rc = -errno; goto done; }
    rc = prepare(image); if (rc) goto done;
    if (csv) fprintf(csv, "scenario,policy,capacity_blocks,capacity_bytes,trial,reads,writes,hits,misses,hit_rate,evictions,backend_reads,backend_writes,metadata_reads,metadata_hits,metadata_hit_rate,data_reads,data_hits,data_hit_rate,elapsed_us,errors\n");
    const uint32_t caps[] = {0,8,16,32,64,128,256,512,1024,2048};
    const char *names[] = {"Sequential", "Interleaved", "Hotspot"};
    puts("Cold custom cache; host Page Cache uncontrolled. Timing includes content validation and inode reads.");
    for (unsigned scenario = 0; scenario < 3 && !rc; ++scenario) {
        uint64_t previous_hits = 0;
        for (unsigned c = 0; c < sizeof caps / sizeof caps[0] && !rc; ++c) {
            fs_cache_stats_t first = {0}; double sum = 0;
            for (unsigned t = 0; t < trials; ++t) {
                fs_cache_stats_t st = {0}; double us = 0;
                rc = trial(scenario, caps[c], &st, &us); if (rc) break;
                if (t && (st.hits != first.hits || st.misses != first.misses)) { rc = -EIO; break; }
                if (!t) first = st;
                sum += us;
                printf("%-11s cap=%4u trial=%u hits=%llu misses=%llu rate=%.6f time=%.3fus\n", names[scenario], caps[c], t+1, (unsigned long long)st.hits, (unsigned long long)st.misses, rate(st.hits, st.hits+st.misses), us);
                if (csv) fprintf(csv, "%s,LRU,%u,%llu,%u,%llu,%llu,%llu,%llu,%.9f,%llu,%llu,%llu,%llu,%llu,%.9f,%llu,%llu,%.9f,%.3f,0\n",
                    names[scenario], caps[c], (unsigned long long)caps[c]*FS_BLOCK_SIZE, t+1,
                    (unsigned long long)(st.hits+st.misses), (unsigned long long)st.writes,
                    (unsigned long long)st.hits, (unsigned long long)st.misses, rate(st.hits,st.hits+st.misses),
                    (unsigned long long)st.evictions, (unsigned long long)st.backend_reads, (unsigned long long)st.backend_writes,
                    (unsigned long long)st.class_reads[1], (unsigned long long)st.class_hits[1], rate(st.class_hits[1],st.class_reads[1]),
                    (unsigned long long)st.class_reads[2], (unsigned long long)st.class_hits[2], rate(st.class_hits[2],st.class_reads[2]), us);
            }
            if (!rc && first.hits < previous_hits) rc = -EIO;
            previous_hits = first.hits;
            if (!rc) printf("%-11s cap=%4u mean=%.3fus\n", names[scenario], caps[c], sum/trials);
        }
    }
done:
    if (fs_is_mounted()) { int r = fs_unmount(); if (!rc) rc = r; }
    if (csv && fclose(csv) && !rc) rc = -EIO;
    if (fd >= 0) unlink(image);
    free(image);
    if (rc) fprintf(stderr, "Experiment failed: %s\n", fs_strerror(rc));
    return rc ? 1 : 0;
}
