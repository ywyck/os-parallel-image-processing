#!/usr/bin/env bash
# Run from repository root after building mkfs, fsck and bench_cache.
set -euo pipefail
mkdir -p build/test_tmp
work=$(mktemp -d build/test_tmp/fs-tools.XXXXXX)
trap 'rm -rf -- "$work"' EXIT
expect_failure() {
    if "$@"; then echo "Unexpected success: $*" >&2; exit 1; fi
}
build/bin/mkfs "$work/clean.img" 1 32
cp "$work/clean.img" "$work/before.img"
build/bin/fsck "$work/clean.img"
cmp "$work/before.img" "$work/clean.img"
expect_failure build/bin/fsck "$work/missing.img"
expect_failure build/bin/fsck "$work/clean.img" --unknown
# Only private fixtures: orphan block is repairable; invalid magic is not.
python3 - "$work" <<'PY'
import pathlib, struct, sys
p = pathlib.Path(sys.argv[1])
b = bytearray((p/'clean.img').read_bytes())
fields = list(struct.unpack_from('<20I', b))
block = fields[3] - 1
b[fields[7]*4096 + block//8] |= 1 << (block%8)
(p/'orphan.img').write_bytes(b)
b[0:4] = b'BAD!'
(p/'invalid.img').write_bytes(b)
PY
expect_failure build/bin/fsck "$work/orphan.img"
build/bin/fsck "$work/orphan.img" --repair
build/bin/fsck "$work/orphan.img"
expect_failure build/bin/fsck "$work/invalid.img" --repair
# Existing prefix must survive the benchmark unchanged.
cp "$work/clean.img" "$work/bench-prefix.img"
build/bin/bench_cache "$work/bench-prefix.img" --csv "$work/cache.csv" --trials 3 > "$work/bench.log"
cmp "$work/clean.img" "$work/bench-prefix.img"
python3 - "$work/cache.csv" <<'PY'
import csv, sys
rows = list(csv.DictReader(open(sys.argv[1], newline='')))
assert len(rows) == 90
previous = {}
for r in rows:
    reads, hits, misses, writes = (int(r[k]) for k in ('reads','hits','misses','writes'))
    assert reads == hits + misses and writes == 0 and int(r['errors']) == 0
    assert int(r['backend_reads']) == misses
    assert int(r['metadata_reads']) + int(r['data_reads']) == reads
    assert int(r['metadata_hits']) + int(r['data_hits']) == hits
    assert abs(float(r['hit_rate']) - (hits/reads if reads else 0)) < 1e-8
    assert float(r['elapsed_us']) >= 0
    key = r['scenario'], r['capacity_blocks']
    assert key not in previous or previous[key] == (hits, misses)
    previous[key] = hits, misses
for scenario in {r['scenario'] for r in rows}:
    counts = [previous[(scenario,str(c))][0] for c in (0,8,16,32,64,128,256,512,1024,2048)]
    assert counts == sorted(counts) and counts[0] == 0
PY
# Test-only interposition: actual backend read failure must make the tool fail.
cat > "$work/readfail.c" <<'C'
#define _GNU_SOURCE
#include <sys/types.h>
#include <errno.h>
#include <unistd.h>
ssize_t pread(int fd, void *buf, size_t n, off_t off) {
    (void)fd; (void)buf; (void)n; (void)off; errno = EIO; return -1;
}
C
"${CC:-cc}" -shared -fPIC "$work/readfail.c" -o "$work/readfail.so"
expect_failure env LD_PRELOAD="$PWD/$work/readfail.so" build/bin/bench_cache "$work/fail-prefix"
# Keep actual experiment output available for CI artifacts.
cp "$work/cache.csv" build/test_tmp/cache.csv
cp "$work/bench.log" build/test_tmp/cache-bench.log
echo "Filesystem tool checks passed"
