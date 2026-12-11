/* Exercise startup recovery against real committed files in the inode FS. */
#include "server.h"
#include "fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define REQUIRE(expr) do {                                                     \
    if (!(expr)) {                                                             \
        fprintf(stderr, "recovery test failed at line %d: %s\n", __LINE__, #expr); \
        goto cleanup;                                                          \
    }                                                                          \
} while (0)

static int seed_job(uint32_t id, size_t tile_channels) {
    const uint8_t input[] = "P5\n1 1\n255\n\x2a";
    const uint8_t pixels[] = {42, 42, 42};
    job_t job = {.id = id, .op = OP_GRAY, .w = 1, .h = 1, .channels = 1,
                 .tile_size = 8, .total = 1, .grid_x = 1, .grid_y = 1};
    snprintf(job.input_path, sizeof job.input_path, "/jobs/%u/input.img", id);
    int rc = persist_job_create(&job, input, sizeof input - 1);
    if (rc != 0) return rc;

    srv_tile_t tile = {.w = 1, .h = 1};
    rc = persist_tile_commit(id, 0, 1, 0, &tile, pixels, tile_channels,
                             crc32_calc(pixels, tile_channels));
    if (rc != 0) return rc;
    return persist_job_done_marker(&job, crc32_calc(pixels, 1));
}

int main(int argc, char **argv) {
    int result = 1;
    server_config_t cfg = {0};
    const char *dir = argc > 1 ? argv[1] : "/tmp";
    int n = snprintf(cfg.image_path, sizeof cfg.image_path, "%s/recovery-XXXXXX", dir);
    if (n < 0 || (size_t)n >= sizeof cfg.image_path) return 1;
    int fd = mkstemp(cfg.image_path);
    if (fd < 0) {
        perror("mkstemp");
        return 1;
    }
    close(fd);

    REQUIRE(fs_format(cfg.image_path, 512, 128) == 0);
    REQUIRE(fs_mount(cfg.image_path) == 0);
    REQUIRE(seed_job(1, 3) == 0);  /* Valid checksums, wrong channel count. */
    REQUIRE(seed_job(2, 1) == 0);  /* Done marker present, result missing. */
    REQUIRE(seed_job(3, 1) == 0);  /* Reassembly cannot publish over a directory. */
    REQUIRE(fs_mkdir_p("/jobs/3/result.img") == 0);
    fs_unmount();

    REQUIRE(srv_init(&cfg) == 0);
    job_t *retry = srv_find_job(1);
    REQUIRE(retry && retry->state == JOB_RUNNING && retry->committed == 0);
    REQUIRE(srv()->qlen == 1 && srv()->qhead->job_id == 1 && srv()->qhead->tile_idx == 0);

    job_t *rebuilt = srv_find_job(2);
    REQUIRE(rebuilt && rebuilt->state == JOB_COMPLETED && rebuilt->committed == 1);
    void *data = NULL;
    size_t len = 0;
    REQUIRE(fs_read_verified(rebuilt->result_path, &data, &len) == 0);
    const char expected[] = "P5\n1 1\n255\n\x2a";
    int matches = len == sizeof expected - 1 && memcmp(data, expected, len) == 0;
    free(data);
    REQUIRE(matches);

    job_t *failed = srv_find_job(3);
    REQUIRE(failed && failed->state == JOB_FAILED && failed->fail_reason[0]);
    puts("Recovery regression tests passed (3 cases)");
    result = 0;

cleanup:
    if (srv()->running) srv_shutdown();
    else if (fs_is_mounted()) fs_unmount();
    unlink(cfg.image_path);
    return result;
}
