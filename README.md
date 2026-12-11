# 并行图像处理系统 — 操作系统课程设计

> 4 人一组，在 Linux 下用 C（C11 + pthread）实现一个 **Client-Server 架构的并行图像处理系统**。
> 图像处理只是业务外壳，真正的考核点是操作系统四大机制：**多进程并发与 IPC、作业调度、自建 inode 文件系统、进程故障检测与恢复**。

本仓库现在包含**完整的 C 语言正式实现**（可直接编译运行），以及课程任务解读、技术设计文档和一个 Python 概念验证原型。

---

## 一、现在能做什么

| 能力 | 说明 |
|---|---|
| 多进程并行 | 服务端 fork 出 N 个真实工作进程，通过 `socketpair` 收发任务与结果 |
| 两级优先级调度 | 图块级就绪队列；高优先级先派发、同级 FIFO、**非抢占**（另实现 FIFO / 抢占式两种对比策略） |
| 自建 inode 文件系统 | 超级块 / inode 位图 / 数据块位图 / inode 表 / 数据区；12 直接块 + 一级 + 二级间接；原子提交；fsck；LRU 块缓存 |
| 故障检测与恢复 | 心跳 + 通道 EOF 双重检测 → 回收 → 图块重入队 → 补充进程 → 重新派发；结果**只计一次** |
| 服务端崩溃续跑 | 重启后扫描文件系统重建作业状态，**只重算未提交的图块** |
| 客户端 | 命令行客户端（提交 / 查询 / 下载 / 管理 / 交互 shell），支持老师从自己终端连接 |
| 可视化 | Web 控制台三视图：图块画布、队列与进程、单图块执行历史 |
| 扩展项 | LRU 块缓存命中率实验、整盘备份与恢复、调度策略对比 |

---

## 二、快速开始

### 1. 构建

Linux（目标平台）：

```bash
sudo apt-get install -y build-essential libpng-dev libjpeg-dev  # Ubuntu/Debian
make            # 生成 build/bin/ 下全部可执行文件
make unit       # 单元测试（文件系统 / 图像 / 进程通信）
make e2e        # 端到端测试（30 项断言）
```

Windows 上没有 Linux 环境时，可用便携版 Cygwin 验证（见 `scripts/cygbuild.sh`）：

```bash
bash scripts/cygbuild.sh          # 构建
bash scripts/cygbuild.sh unit     # 构建并跑单元测试
bash scripts/cygbuild.sh e2e      # 构建并跑端到端测试
```

### 2. 启动服务端

```bash
./build/bin/server --image oslab.img --workers 4 --tile 64 \
                   --tcp 9000 --http 8080 --web web
```

- `--image` 镜像不存在时会自动格式化（`--no-auto-init` 可关闭）
- `--delay 200` 给每个图块加演示延时，方便肉眼观察调度过程
- `--policy priority|fifo|preempt` 选择调度策略

启动后浏览器打开 `http://127.0.0.1:8080/`，默认账号：

| 账号 | 密码 | 角色 |
|---|---|---|
| `admin` | `admin123` | 管理员（可看全部作业、执行管理命令） |
| `user` | `user123` | 普通用户（只能看自己的作业） |
| `alice` / `bob` | `alice123` / `bob123` | 普通用户 |

> 老师从自己终端连接时，把 `--bind` 设为 `0.0.0.0`（默认），并确保防火墙/端口转发放行 9000 与 8080。

### 3. 用客户端提交作业

```bash
# 生成一张测试图
./build/bin/imgtool gen /tmp/in.ppm 800 600 7

# 提交（blur 操作，高优先级）
./build/bin/client -u alice -w alice123 submit /tmp/in.ppm blur high

# 观察进度直到结束
./build/bin/client -u alice -w alice123 watch 1

# 终端友好的全局状态报告
./build/bin/client -u admin -w admin123 status

# 下载结果图
./build/bin/client -u alice -w alice123 download 1 result /tmp/out.bmp

# 与串行参考程序逐像素比对（应当完全一致）
./build/bin/serial_ref /tmp/in.ppm blur /tmp/ref.ppm
./build/bin/imgtool cmp /tmp/out.bmp /tmp/ref.ppm
```

交互模式：`./build/bin/client -u admin -w admin123 shell`，输入 `help` 查看全部命令。

### 4. 演示故障恢复

```bash
# 打开演示延时，让作业跑得慢一点
./build/bin/client -u admin -w admin123 admin set_delay ms=300
./build/bin/client -u admin -w admin123 submit /tmp/in.ppm sobel normal

# 运行中杀掉两个 worker
./build/bin/client -u admin -w admin123 admin kill_worker slot=1
./build/bin/client -u admin -w admin123 admin kill_worker slot=2

# 观察：作业仍然完成，指标里"死亡/补充/重试"都会增长
./build/bin/client -u admin -w admin123 status
```

完整演示流程见 `docs/演示脚本.md`。

---

## 三、目录结构

```
include/            公共头文件
  common.h            时间 / CRC32 / 动态缓冲 / 日志 / 可靠 IO
  fs.h                自建文件系统接口
  image.h             图像编解码、切块、处理算法
  wproto.h            服务端 ↔ 工作进程 的 IPC 消息
  proto.h             客户端 ↔ 服务端 的 TCP 协议
  server.h            服务端状态模型与全部接口
src/
  common/util.c       基础设施实现
  fs/fs.c             自建 inode 文件系统
  fs/fs_cache.c       LRU 块缓存
  image/image.c       PNG/JPEG 输入解码、PPM/PGM/BMP 编解码及图像处理
  core/worker.c       工作进程、进程池、IPC、心跳、故障注入
  core/state.c        服务端全局状态、作业提交、事件、JSON/文本报告、管理操作
  core/sched.c        调度线程：派发、接纳、去重、故障恢复、看门狗、抢占
  core/persist.c      作业元数据与图块结果的持久化、重启续跑
  core/auth.c         账号表与内存会话
  net/proto.c         TCP 帧与 key=value 负载
  net/tcp.c           客户端协议服务
  net/http.c          可视化 HTTP JSON API + 静态文件
  server/main.c       服务端入口
  client/client.c     命令行客户端
tools/
  mkfs.c fsck.c       格式化与一致性检查
  imgtool.c           生成测试图 / 查看信息 / 格式转换 / 比对 / 切块方案
  serial_ref.c        串行参考实现（用于校验并行结果）
  backup.c            镜像信息 / 校验 / 修复 / 离线整盘备份
  bench_cache.c       LRU 块缓存命中率实验
tests/
  test_fs.c           278 项断言
  test_image.c        141 项断言（含 240 组并行/串行一致性 + 负对照）
  test_ipc.c          57 项断言
  run_e2e.sh          端到端 30 项断言
web/                  可视化前端（index.html / app.js / style.css，无外部依赖）
docs/                 任务解读、技术设计文档、构建与运行说明、协议与磁盘布局、需求对照表、演示脚本
demo/                 Python 概念验证原型（早期用于理解设计，保留供参考）
scripts/cygbuild.sh   Windows 下用 Cygwin 编译验证的包装脚本
```

---

## 四、测试与验证结果

| 测试 | 结果 |
|---|---|
| `test_fs` 文件系统单元测试 | 806 项通过 |
| `test_image` 图像模块单元测试 | 141 项通过（含 240 组"分块并行 = 整图串行"逐像素一致性 + 不带 halo 的负对照） |
| `test_ipc` 进程池与 IPC 单元测试 | 57 项通过 |
| `test_recovery` 恢复判定测试 | 3 个场景通过 |
| `run_e2e.sh` 端到端测试 | 58 项通过 |
| `bench_cache` LRU 缓存实验 | 见 `docs/性能实验分析.md` |
| `bench_schedule` 调度策略比较 | 见 `docs/性能实验分析.md` |

单元断言合计 1007 项、端到端 58 项，全部通过，零失败。

端到端测试覆盖：提交并校验结果一致、高优先级插队、运行中杀 worker 后恢复、**服务端崩溃后只重算缺失图块**、权限校验、抢占式调度、整盘备份与恢复、HTTP 接口冒烟、前端回归防护。

完整的测试计划、用例说明、实测数据与故障注入步骤见 `docs/测试计划与用例说明.md`、`docs/测试报告.md`、`docs/故障注入测试手册.md`。

---

## 五、文档导览

| 文档 | 内容 |
|---|---|
| `docs/构建与运行说明.md` | 依赖、构建、启动参数、客户端命令、常见问题 |
| `docs/需求对照表.md` | 任务书要求 → 实现位置 → 验证方式 的逐条对照；扩展项实验数据 |
| `docs/协议与磁盘布局.md` | 文件系统磁盘布局、图块文件格式、IPC 消息、TCP 协议、HTTP API |
| `docs/演示脚本.md` | 答辩现场可照着执行的演示流程 |
| `docs/测试计划与用例说明.md` | 测试分层、各模块用例设计意图、执行命令 |
| `docs/测试报告.md` | 全部实测结果、正确性验证、已知限制 |
| `docs/故障注入测试手册.md` | 六类故障的注入方法、预期现象、内部机制 |
| `docs/性能实验分析.md` | 缓存命中率与调度策略数据的完整解读 |
| `docs/design/并行图像处理系统-技术设计文档-v1.1.md` | 详细技术设计文档（设计阶段的产物） |
| `docs/任务解读与口述要点.md` | 任务书解读与老师口述补充 |
| `docs/原型调试记录.md` | 原型阶段踩过的坑 |

---

## 六、重要提醒

- 最终提交必须是 **Linux + C/C++ + 自建文件系统**；`demo/` 下的 Python 原型仅用于理解设计思路。
- 服务端需绑定 `0.0.0.0`，老师会从自己的终端连接；NAT 虚拟机要配端口转发或改桥接。
- 报告与答辩 PPT 要求 **英文撰写**。
- 纸质报告按模板，12 月 25 日前交到 B1c-501，**不要用订书钉**。
- 组队申请邮件正文需包含每位成员的**姓名、学号、邮箱**。

---

## 七、状态

- [x] 任务书逐页研读与要点整合
- [x] 老师口述补充要点对照与文档修订（v1.1）
- [x] 详细技术设计文档（MD + HTML）
- [x] 可运行的概念验证原型 + 端到端测试
- [x] **C 语言正式实现**：文件系统 / 图像 / 进程池 / 服务端与调度 / 客户端 / 可视化
- [x] 单元测试 + 端到端测试 + 缓存基准实验
- [x] 构建与运行说明、协议与磁盘布局、需求对照表、演示脚本
- [ ] 英文报告与答辩 PPT
