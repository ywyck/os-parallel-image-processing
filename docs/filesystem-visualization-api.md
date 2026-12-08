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
