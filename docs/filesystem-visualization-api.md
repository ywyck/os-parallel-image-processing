# Filesystem Visualization API — schema 1

本协议供 D 模块 P1 总览使用，不包含目录树、缓存监控或在线 FSCK。

## 请求与鉴权

所有接口仅 GET，使用现有登录接口 `/api/login?user=...&pass=...` 获取管理员 token，发送 `Authorization: Bearer <token>`。本路由不接受 query token，避免敏感信息进入 URL。无 token 或无效 token 返回401，普通用户403，管理员非 GET 返回405。

| URL | 必需参数 | 可选参数 |
|---|---|---|
| `/api/fs/overview` | 无 | generation |
| `/api/fs/blocks` | mode、start、count；aggregate 另需 buckets | generation |
| `/api/fs/inodes` | 同上 | generation |

mode 只能是 aggregate 或 detail；start/count/buckets 使用不带符号的十进制 uint32，generation 使用十进制 uint64。禁止空值、重复、未知参数、负数、小数、空白、百分号编码和 `+` 编码；数字参数不需要 URL 编码。detail 不接受 buckets。参数没有默认值，count=0 被拒绝。

detail：最多4096项。aggregate：最多扫描1048576项，buckets 为1～512，实际数量可少于请求值。bucket_width=ceil(count/buckets)，最后一桶允许较短。输出必须完整覆盖[start,start+count)，超限不截断。请求 target 总长度须小于512字节，过长请求返回400。

## 字段与一致性

schema_version 为数字1；mount_generation 为十进制字符串，避免 JS 精度丢失；其余编号、计数、大小均为非负 JSON 数字（当前格式容量不超过2^53）。容量单位为字节，data_utilization 是0～1小数。regions 顺序为 superblock、inode_bitmap、block_bitmap、inode_table、data，起始块号为绝对磁盘编号。

overview 所有字段来自同一次内存布局快照。disk_bytes 是整盘容量，data_bytes 是数据区容量，used_data_blocks=data_blocks-free_blocks。allocated_inodes 包含保留槽0及根目录，不等于普通文件数；目录与索引也占数据区块。发现非法计数关系返回500，不进行下溢或静默修正。

位图 states 为0/1，含保留区域的真实分配状态，不表示文件所有权。每桶和响应总计均满足 allocated_count+free_count=count。聚合在同一个 G.lock 内读取真实位图；释放锁后才序列化 JSON，不持有 Server 状态锁。布局查询不是磁盘 FSCK，也不是应用事务快照。

generation 若与该次实际查询快照不匹配返回409；它只标识当前 Server 进程内的挂载代际，不是文件修改版本，不保证进程间唯一或独立请求间一致。重启或代际变化时清除旧数据并重载。无副作用表示不修改自建缓存、顺序、统计、位图或磁盘；仍有锁等待、CPU、内存复制和网络开销。

## 错误

沿用现有 JSON error 格式，例如 `{"error":"查询范围无效"}`（以现有服务实际附加字段为准）。400：参数/范围错误；401：未认证；403：非管理员；404：未知路由；405：方法错误；409：代际不同；503：明确检测到未挂载；500：内部故障或非法计数。错误时不得把 Mock 作为监控回退数据。

## 前端建议

总览每1～2秒、聚合每2秒或手动刷新；detail 仅在用户选中区间时查询，页面可见时低频刷新。对每个接口保持最多一个在途轮询，请求完成后再安排下次，页面隐藏时暂停。大于扫描上限的镜像分页；网格使用桶的 allocated_count/count，点击桶按其 start/count 放大，超过4096项则继续细分，不推测块所有者。

## 完整示例（仅 Mock，不是真实监控结果）

四份 Mock 表示64 MiB、1024 inode 的刚格式化 V1 镜像：元数据块0～34，根目录数据块35，inode 0/1已分配。Mock 文件不增加与真实接口不一致的标记字段，本节与文件目录明确标记其示例性质。

### GET /api/fs/overview

Mock: [mock/fs-overview.json](mock/fs-overview.json)

```json
{
  "schema_version": 1,
  "mount_generation": "1",
  "magic": 1296454479,
  "version": 1,
  "block_size": 4096,
  "total_blocks": 16384,
  "inode_size": 128,
  "inode_count": 1024,
  "root_ino": 1,
  "free_blocks": 16348,
  "free_inodes": 1022,
  "allocated_inodes": 2,
  "disk_bytes": 67108864,
  "data_blocks": 16349,
  "used_data_blocks": 1,
  "data_bytes": 66965504,
  "used_data_bytes": 4096,
  "free_data_bytes": 66961408,
  "data_utilization": 6.116582053948254e-05,
  "regions": [
    {
      "type": "superblock",
      "start_block": 0,
      "block_count": 1,
      "byte_size": 4096
    },
    {
      "type": "inode_bitmap",
      "start_block": 1,
      "block_count": 1,
      "byte_size": 4096
    },
    {
      "type": "block_bitmap",
      "start_block": 2,
      "block_count": 1,
      "byte_size": 4096
    },
    {
      "type": "inode_table",
      "start_block": 3,
      "block_count": 32,
      "byte_size": 131072
    },
    {
      "type": "data",
      "start_block": 35,
      "block_count": 16349,
      "byte_size": 66965504
    }
  ]
}
```

### GET /api/fs/blocks?mode=aggregate&start=0&count=16384&buckets=4

Mock: [mock/fs-blocks-aggregate.json](mock/fs-blocks-aggregate.json)

```json
{
  "schema_version": 1,
  "mount_generation": "1",
  "kind": "block",
  "mode": "aggregate",
  "start": 0,
  "count": 16384,
  "allocated_count": 36,
  "free_count": 16348,
  "buckets": [
    {
      "start": 0,
      "count": 4096,
      "allocated_count": 36,
      "free_count": 4060
    },
    {
      "start": 4096,
      "count": 4096,
      "allocated_count": 0,
      "free_count": 4096
    },
    {
      "start": 8192,
      "count": 4096,
      "allocated_count": 0,
      "free_count": 4096
    },
    {
      "start": 12288,
      "count": 4096,
      "allocated_count": 0,
      "free_count": 4096
    }
  ]
}
```

### GET /api/fs/blocks?mode=detail&start=32&count=8

Mock: [mock/fs-blocks-detail.json](mock/fs-blocks-detail.json)

```json
{
  "schema_version": 1,
  "mount_generation": "1",
  "kind": "block",
  "mode": "detail",
  "start": 32,
  "count": 8,
  "allocated_count": 4,
  "free_count": 4,
  "states": [
    1,
    1,
    1,
    1,
    0,
    0,
    0,
    0
  ]
}
```

### GET /api/fs/inodes?mode=detail&start=0&count=8

Mock: [mock/fs-inodes.json](mock/fs-inodes.json)

```json
{
  "schema_version": 1,
  "mount_generation": "1",
  "kind": "inode",
  "mode": "detail",
  "start": 0,
  "count": 8,
  "allocated_count": 2,
  "free_count": 6,
  "states": [
    1,
    1,
    0,
    0,
    0,
    0,
    0,
    0
  ]
}
```


## P2 / V3 — Directory, inode and block mapping (Schema 1)

P1 above is unchanged. All five new endpoints are administrator-only GETs and return
`schema_version: 1`, decimal-string `mount_generation` and `inode_generation`,
canonical `path`, and numeric `inode`. Numeric inode/block/slot values are JSON numbers;
unallocated block pointers are `null`, never invented physical addresses.

### Requests and errors

| Endpoint | Required parameters | Optional parameters |
| --- | --- | --- |
| `/api/fs/directory` | `path` | `start=0`, `limit=128` (1..256), `generation` |
| `/api/fs/inode` | `path` | `include_counts=0` (0 or 1), `generation` |
| `/api/fs/index` | `path`, `level`, `start`, `count` (1..256) | `child` (required only for double_child), `generation`, paired `inode` + `inode_generation` |
| `/api/fs/mapping` | `path`, either `offset` or `logical_start` + `count` (1..256) | `generation`, paired `inode` + `inode_generation` |
| `/api/fs/job-storage` | `job` | `tile`, `generation` |

Every numeric parameter is unsigned decimal ASCII, with no signs, whitespace, encoding,
fractions or hex; generation/offset/logical_start accept uint64, remaining numbers uint32.
Unknown/duplicate keys, empty values, trailing separators and overflow are rejected.
Only `path` is percent-decoded exactly once; encode literal plus as `%2B`, space as `%20`,
and non-ASCII UTF-8 bytes using percent encoding. Invalid escapes, NUL, controls,
invalid UTF-8, dot/dot-dot segments, repeated separators and trailing slash (except `/`)
are rejected. Names are at most 27 UTF-8 bytes, paths at most 511 bytes and 32 components.
The existing HTTP request-target limit is 511 bytes **including route and encoded query**;
encoded targets exceeding it fail rather than being truncated. C API paths have no URL decoding.

| Status | Meaning |
| --- | --- |
| 400 | Invalid parameters/path/range, non-directory component, or observation scan budget exceeded |
| 401 / 403 | Unauthenticated / non-administrator |
| 404 | Path/job absent or tile not yet committed |
| 405 | Method other than GET |
| 409 | Expected mount generation or paired inode identity differs |
| 503 | Unmounted filesystem; job locator also unavailable during restoration/shutdown |
| 500 | Actual metadata I/O failure, corrupt structure, or Server committed state inconsistent with disk |

Error bodies retain the existing `{ "error": "..." }` protocol. HTTP `generation=0`
is a supplied expected value and produces 409 against a mounted image. C identity zero
fields mean unspecified; its inode number and inode generation must both be zero or both nonzero.

### Response fields

**Directory:** `start`, `next_start`, `total_slots`, `has_more`, `entries`.
Each entry has `slot`, `name`, `inode`, string `inode_generation`, and `type` (`file` or
`directory`). Pagination scans physical slots, including empty and dot slots; those
slots are omitted from entries, not renumbered. Advance to next_start even when entries
is empty if has_more is true. start == total_slots returns an empty final page.
Directory lengths, active names, target inode allocation/mode and accessed pointers are validated;
corrupt active entries are errors rather than silently skipped.

**Inode:** `type`, `mode` (1=file, 2=directory), `nlink`, `size_bytes`, `block_size`,
`logical_blocks`, Unix-second `atime`, `mtime`, `ctime`, `commit_flag`, stored CRC32
`checksum`, `direct_count=12`, `indirect_entries=1024`, `direct` (always 12 items),
`indirect`, `dindirect`, `allocated_data_blocks`, `allocated_index_blocks`,
`allocated_total_blocks`. The last three are null unless include_counts=1; total is
sum of data and index blocks. logical_blocks is ceil(size_bytes/block_size), not allocation.
Default queries do not traverse the whole index tree. A commit flag is not a new CRC check.

**Index:** `level` (`single`, `double_root`, `double_child`), `child` (null except
0..1023 for double_child), `index_block`, `start`, `count`, `total_entries=1024`, `entries`.
Each entry contains actual `entry`, nullable `target_block`, `target_kind` (`index` for
double_root, otherwise `data`). start + count must not exceed 1024. An absent index
structure returns index_block=null, entries=[] while preserving requested start/count.
The server derives all index blocks from the inode; clients cannot request arbitrary disk blocks.

**Mapping:** `mappings`, each with `logical_block`, `file_offset` (block start in bytes),
`offset_in_block` (requested offset modulo block_size, otherwise 0), `addressing`
(`direct`, `single_indirect`, `double_indirect`), nullable `physical_block`, `allocated`,
`index_path` (actual `{index_block, entry}` steps). Empty files have no valid mapping;
offset must be less than size and logical ranges must fit ceil(size/block_size).
Holes return allocated=false and only the index layers actually read. Boundaries are
49151/49152 and 4243455/4243456 for the last/first bytes across addressing levels.

**Job storage:** `job`, nullable `tile`, `type`, nullable `committed`.
No tile resolves `/jobs/<job>` with type=directory, committed=null; a tile resolves
`/jobs/<job>/blocks/t<tile>.blk` with type=file, committed=true. This checks real Server
job membership, tile bounds/committed state, and real inode type/commit flag, without
reading image content or verifying CRC. The path helpers are shared with persist.c.

### Consistency, budgets and frontend sequence

Each C observation holds only G.lock for path resolution and snapshot copying, then
releases it before serialization. Job lookup retains the existing Server lock -> G.lock
order for its bounded lookup so restore cannot associate old job state with a new image;
no job pointer escapes that lock. It does not acquire g_atomic_lock or reverse lock order.
All physical metadata reads use bc_inspect_read: cache hits copy without promotion;
misses use reliable backend reads without inserting cache entries or altering statistics.
This still incurs CPU, lock waits, backend I/O and host page-cache costs.

Per query path/directory traversal has a 65,536 slot and 1,026 index-read budget (repeated
reads count). Optional counts get a separate 1,026 index-block and 1,050,638 pointer
budget, covering the fixed direct/single/double tree. Budget exhaustion is -E2BIG / HTTP
400, never partial success or a fabricated 404. Validation covers visited allocated
references, not global ownership, duplicate-block detection or complete FSCK.
No file data content is read. Snapshot structures are caller-owned with no internal pointers;
outputs remain unchanged on error; the APIs return negative errno.

Frontend: resolve job-storage when navigated via job/tile, then request inode, use its
mount_generation and paired inode/inode_generation for index/mapping requests, and
page directories using next_start. Reload on 409; handle 404/503 separately. Counts are
on demand. Highlight only loaded actual index/data blocks, explicitly as partial mappings.
Inode generation is a lifetime identity, **not a content version**; ordinary writes can
change size, timestamps or mappings without changing it. Independent requests are not
one transactional file snapshot, and no cross-request or application-commit consistency
is promised.

### Public C APIs and owned snapshots

```c
int fs_inspect_inode(const char *path, int include_counts,
    const fs_inspect_identity_t *expected, fs_inode_snapshot_t *out);
int fs_inspect_directory(const char *path, uint32_t start, uint32_t limit,
    const fs_inspect_identity_t *expected, fs_directory_snapshot_t *out);
int fs_inspect_index(const char *path, uint32_t level, uint32_t child,
    uint32_t start, uint32_t count, const fs_inspect_identity_t *expected,
    fs_index_snapshot_t *out);
int fs_inspect_mapping(const char *path, int by_offset, uint64_t offset,
    uint32_t count, const fs_inspect_identity_t *expected, fs_mapping_snapshot_t *out);
```

Definitions are in include/fs.h: identity has uint64 mount/inode generations and uint32
inode; inode snapshot contains the scalar inode fields above, fixed direct pointers and
counts_valid; other snapshots embed `object` plus pagination/index/mapping data in fixed
256-entry arrays. C zero block pointers correspond to JSON null. Mapping addressing
0/1/2 means direct/single/double, with up to two index_path entries. by_offset=1 requires
count=1; by_offset=0 interprets offset as logical_start. Directory entry_count is returned
items whereas next_start-start is scanned slots. Index targets are zero when unallocated.

### P2 mock fixture

Seven fs-directory/inode/index-single/index-double-root/index-double-child/mapping/
job-storage JSON files in docs/mock describe a separate illustrative populated image,
not the P1 freshly formatted example. `/jobs/12/blocks` inode8 contains t7.blk inode108.
Its sparse file has direct[11]=110, single root112 with entries0=113 and1023=114,
double root120 entry0=121 and child121 entry0=122. Other pointers are zero, so 4 data
and 3 index blocks are allocated. Index mocks show only entries0..1; mapping shows
logical1036 via120 ->121 ->122. Stored checksum0 is illustrative metadata, not a claim
that this document computed or verified the data CRC. There is no live monitoring claim.


## P3 / V4 — Real cache observability (Schema 1)

P1/P2 responses remain compatible. P2 inode and directory now also accept paired
`inode` + `inode_generation`: missing half is 400, mismatch is 409; omission remains
valid. This checks lifetime identity, not a content version.

### API and fields

Administrator GET `/api/fs/cache` accepts only `head_limit=16`, `tail_limit=16`
(each 0..128) and optional uint64 decimal `generation`. Strict unencoded decimal
parsing rejects duplicates, unknown keys, empty values, negative/fractional/overflowing
numbers and trailing separators. Explicit generation=0 is compared, not ignored.
Errors: 400 invalid parameters, 401 unauthenticated, 403 forbidden, 405 wrong method,
409 generation mismatch, 503 unmounted, 500 internal failure; existing error JSON applies.

Response fields:

| Fields | Type and meaning |
| --- | --- |
| schema_version | number, 1 |
| mount_generation, stats_generation | decimal uint64 strings |
| snapshot_ms | monotonic milliseconds, not Unix time |
| policy, write_policy, write_allocate | LRU, write_through, true |
| enabled, block_size, capacity, used | boolean capacity>0; byte/block/block units |
| occupancy_rate | used/capacity; null if disabled |
| accesses, reads, hits, misses, writes, evictions | decimal uint64 strings |
| backend_reads, backend_writes, read_errors, write_errors | decimal uint64 strings |
| hit_rate | hits/(hits+misses); null if no reads |
| classes | metadata/data/other, each reads/hits/misses strings and nullable hit_rate |
| queue | order=MRU_to_LRU, total, head/tail arrays of physical blocks, omitted |

reads=hits+misses; accesses=reads+writes. Class reads/hits/misses each sum to their
respective global counter. Queue head+tail+omitted=used, with no overlapping positions;
both windows run MRU to LRU. A short queue gives priority to the head window. Blocks
have no inferred type, owner or access timestamp. Backend counts are block requests,
not physical disk I/O. Evictions include pressure/shrink removals, not clear/invalidation.
Write allocation is the normal successful-write strategy, not guaranteed when disabled
or allocation fails. All snapshots copy under G.lock; serialization happens afterward.
At most 128 nodes are traversed from each end, never the entire queue.

```c
typedef struct {
    uint64_t mount_generation, stats_generation, snapshot_ms;
    fs_cache_stats_t stats;
    uint32_t total, head_count, tail_count, omitted;
    uint32_t head[128], tail[128];
} fs_cache_snapshot_t;
int fs_inspect_cache(uint32_t head_limit, uint32_t tail_limit,
                     fs_cache_snapshot_t *out);
```

Caller owns output; invalid arguments return -EINVAL, unmounted returns -ENODEV,
with output unchanged. No cache data/order/counters/capacity or disk writes occur.
CPU, locking and serialization still cost work. Existing lock order remains unchanged.
Initialization/reset increments stats_generation; clear/resize does not. Generations
are in memory, not globally unique across processes. Existing /api/state keeps numeric
hit_rate and zero for no samples; its denominator and CLI denominator are now reads.
The new endpoint uses null for no samples.

### Polling and trends

Poll about once per second while visible, stop when hidden or on another page, and
never overlap requests. Compute deltas with BigInt only when both generations match,
B.snapshot_ms>A.snapshot_ms and counters have not decreased. Interval hit rate is
(delta_hits)/(delta_hits+delta_misses), null for zero interval reads. Evictions,
backend and class deltas use the same rules. Convert safely only for ratios; do not use
cumulative hit rate as interval hit rate. Reset the baseline on restart/generation
changes/counter rollback. Disappearance from a queue window does not prove eviction.
Show omitted count, and never substitute Mock data for failed live requests.

Existing capacity control remains `/api/admin?cmd=cache&blocks=<count>` with administrator
authentication; capacity 0 disables the custom cache. Read the new snapshot afterward;
shrink can increase evictions. The existing route uses permissive qget_int parsing,
including conversion to uint32; this pre-existing parameter-safety issue is reported,
not changed here. No new resize/reset/clear endpoint is introduced.

### Offline N4 benchmark

`tools/bench_cache.c` uses Sequential (64 files, 8 blocks each, two file-major passes),
Interleaved (64 files, block-major interleaving, two passes), and Hotspot (8 files,
four passes). Capacities are 0,8,16,32,64,128,256,512,1024,2048 blocks of 4096 bytes.
Each trial clears the custom cache and resets counters; default 3 trials (accepted
range 3..1000). Linux page cache is uncontrolled. Timing includes content validation
and inode reads. No workload or benchmark accounting was changed.

CSV columns are scenario,policy,capacity_blocks,capacity_bytes,trial,reads,writes,hits,
misses,hit_rate,evictions,backend_reads,backend_writes,metadata_reads,metadata_hits,
metadata_hit_rate,data_reads,data_hits,data_hit_rate,elapsed_us,errors. Existing tool
checks generate and retain `build/test_tmp/cache.csv` using --trials 3. D can plot
capacity versus read hit rate/backend requests from that real generated file, grouping
by workload and trial; this is a reproducible offline experiment, not live telemetry.
No CSV results were fabricated or experiments rerun for this change; fewer backend
requests do not imply measured physical I/O or elapsed-time improvements.

Three illustrative fixtures: fs-cache.json (read/write samples), fs-cache-disabled.json
(capacity zero), fs-cache-no-reads.json (enabled, no read samples). They are not live data.


## P4 — Check and repair (Schema 1)

Administrator-only `POST /api/fs/check?action=check|repair`, Bearer header only.
Only that exact query is accepted (400 otherwise); GET/HEAD return 405.
401/403 retain the existing authentication behavior. Both actions return 409 while
any job is unfinished, worker is busy, tile is committing, submission is in flight,
or backup/restore/shutdown is active. The server lock is held throughout and the
existing server → FS lock order is preserved; new submissions cannot enter midway.

The check calls the real `fs_check(0)`. It does not modify disk data, but invalidates
and repopulates read cache entries, so it is not a non-invasive cache observation.
Repair requires the checkbox in the page. The server first checks, exports a synced
image beside the current disk as `<image>.pre-repair-<timestamp>.img`, then calls
`fs_check(1)` and synchronizes. Export failure prevents repair. Copies remain available
for the existing administrator restore command; they are not deleted automatically.
The checker preserves structural errors it cannot safely repair, and reports remaining
errors rather than claiming every detected issue was repaired. This checks metadata
consistency, not all image pixel CRCs.

Response: `schema_version:1`, Unix `checked_ms`, boolean `repair` and `clean`, numeric
`before_errors` / `remaining_errors`, text `before_report` / `after_report`, and
`backup_path` (empty for check). A completed scan with remaining errors is HTTP 200
with `clean:false`; execution/backup/sync failures are HTTP 500 and logged, not a
fabricated clean report. A failed repair may already have changed metadata; retain its
backup and inspect the log. Each request runs a fresh scan; reports are not persisted
by this endpoint. The page only displays results for its current account/session.
