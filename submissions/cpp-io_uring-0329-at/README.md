# C++23, io_uring + SQLite B-tree 读取（重写版）

单线程 HTTP/1.1 服务：一个 io_uring 事件循环线程完成 HTTP 解析、JSON 读写、HS256 校验、SQLite B-tree 读取和批量写入；一个 nice 19 的后台线程做 PASSIVE checkpoint 与页缓存回收。SQLite 使用固定版本、未修改的 3.54.1 amalgamation，直接 `#include` 进 `src/shim.c`，静态链接。

| | |
|---|---|
| 语言 | C++23，g++ 13（Ubuntu 24.04 `build-essential`） |
| 构建 | `build.sh` 直接调用 gcc/g++：`-O3 -march=native -flto=auto`，默认两遍 PGO（`PGO=0` 可关，失败自动回退普通优化构建） |
| 依赖 | liburing 头文件（只用内联 SQE 构造辅助，运行时不链接 liburing）、SQLite 3.54.1 amalgamation（仓库 `vendor/`，sha256 固定） |
| Nginx 还是直连 | **直连**：监听 `HOST:PORT`（基准机上 `0.0.0.0:80`） |
| 要求 | Linux 6.1+（`DEFER_TASKRUN`、multishot receive、provided-buffer ring、direct descriptor）；支持 `IOU_PBUF_RING_MMAP` 时走内核映射，否则回退用户态 pbuf ring |

## 本次重写

上一个合并版本（#526，295,000）与本版最大的差距不在语言，而是**每个请求的固定开销**和 **2 GB 内存墙**：榜单当前第一（ficshscript-iouring-32bitx64bit #621，320,000）把 CPU/请求压到 23 µs、峰值内存 811 MB。本次按同一目标重写运行时与数据层，结构如下。

| 文件 | 职责 |
|---|---|
| `main.cpp` | 事件循环、连接状态机、accept/读恢复、ready/held 队列、响应 arena、phase 1/2/3、checkpoint 调度、housekeeping |
| `src/arch.hpp` | 常量、配置、32 字节 `Conn`、24 字节 `ReadyReq`、44 字节 `HeldWrite`、24 字节 `StagedResp`、时间戳格式化 |
| `src/uring.hpp` | 原生 io_uring 封装：setup/mmap、注册 ring fd、稀疏 direct 文件表、pbuf ring、split-phase submit/enter |
| `src/shim.h` `src/shim.c` | SQLite 访问层：`tdsc-wal`/`tdsc-ck` VFS、pcache2 + 50 MiB THP 页缓存 slab、101 个 B-tree 游标与位置提示、读事务延续、写阶段、checkpoint 线程 |
| `src/db.hpp` `src/db.cpp` | feed/单帖的 B-tree 快速路径（精确长度计算后一次写出 JSON）、SQL 回退、写入 |
| `src/out.hpp` | JSON 输出（AVX-512BW 64B / AVX2 32B 转义掩码）、整数格式化 |
| `src/http.hpp` `src/http.cpp` | 单遍 HTTP/1.1 解析：请求行、Authorization、Content-Length、Connection、拒绝 Transfer-Encoding |
| `src/json.*` `src/jwt.*` `src/buf.hpp` | 请求体 JSON 校验/反转义；HS256 校验（运行时 `dlopen` libcrypto 的 `SHA256_Transform`，无则标量回退） |
| `tools/train.cpp` | PGO 训练客户端：64 条 keep-alive 连接的混合负载（46% feed、46% 单帖、7% like、1% 发帖，含 >512 B 的大请求） |

### 数据层：游标池 + 位置提示 + 读写分相

- **不缓存任何行数据。** 每个请求都通过 SQLite 的 `sqlite3Btree*` 游标 API 与 `PayloadFetch` 从 SQLite 页面读取当前内容。游标位置提示只保存“该游标当前停在第几行”（`post_hint[slot] / user_hint[slot]`），不保存 payload 指针或行内容；任何游标关闭/移动/写入都会清零提示。
- **32 槽游标池按 `id & 31` 取模。** `/feed` 的 20 篇最新帖子 id 连续，占 20 个不同槽位；连续两次 `/feed` 之间 hi 只变化 0~1，因此 `post_hint`、`user_hint` 几乎 100% 命中：一次 feed 只需 0~1 次 `TableMoveto` 下降，其余直接 `PayloadFetch`（仍调用 `PayloadSize` 填充 cell cache）。`/posts/:id` 使用同槽位的 post/user/likes 三套游标，重复命中同样跳下降。剩余少见的稀疏/时间倒退/缺作者情况无缝回退到参考 SQL。
- **读事务跨 pass 延续。** 纯读 pass 不 `COMMIT`，游标和快照保留；写 pass 开始时按 LIFO 顺序 O(1) 关闭全部打开的游标（避免 INSERT 触发 `saveAllCursors` 分配），同一事务内完成批量 INSERT 后 `COMMIT`。checkpoint 完全拷完 WAL 时可主动结束读事务，下次写自然回绕并复用 WAL 文件。
- **Feed 快速路径：** `posts` 表尾 `BtreeLast` 取 `hi`，校验 id 连续后倒序读 20 行；`likes_post_id_idx` 一次 seek+顺序扫描得到 20 个计数（新帖通常 0 赞，只碰 1 个 cell）；逐帖按 `pid & 31` 取作者游标。整个 20 行取数在一次 C 调用（`dbx_feed_fetch`）内完成，提示命中的行只做一次 `PayloadFetch`（游标 cell 信息仍有效；解码校验记录总长，异常则回退 SQL）。启动时用参考 SQL 校验“索引顺序 == rowid 倒序”且最新 `created_at` 长度 24；插入新帖时若时钟倒退则永久退回 SQL 路径。
- ** JSON 写出单趟化：** feed/单帖不再先做 `escaped_size` 扫描再复制，而是按最坏转义上界（6×原文长度）预留 arena、单趟 `copy + 转义掩码` 直接写出（AVX-512BW 64 B / AVX2 32 B / 8 B word 快路径，遇到首个需转义字节切标量），写完后把 arena 的 `pos` 回缩到实际响应末尾；整数用两位查表格式化（6 位以内直接展开）。本地微基准（最终 PGO 目标文件）：`feed` 准备+写出约 3.0 µs（种子库尾部 20 帖约 80 条点赞；稳态基准里最新 20 帖几乎 0 赞时只做一次 `IndexMoveto` 下降）、触热的单帖准备+写出约 0.23 µs、HTTP 解析约 0.066 µs、JWT 校验约 1.6 µs（Haswell，无 SHA-NI；基准机 SHA-NI 路径更快）。
- **写入走预编译 SQL：** `INSERT INTO posts (user_id, body, created_at) VALUES (?,?,?)` 与 `INSERT INTO likes (user_id, post_id, created_at) VALUES (?,?,?) ON CONFLICT DO NOTHING`；时间戳自己按 UTC 毫秒格式化，不再让 SQLite 每行求值 `strftime()`；`sqlite3_changes()` 区分首次/重复点赞。

### SQLite 配置与内存墙

- `journal_mode=WAL`、`synchronous=NORMAL`、`unix-excl` VFS（WAL 索引在进程堆内，无 `-shm` 与 fcntl 锁）、`mmap_size=0`、`wal_autocheckpoint=0`、`journal_size_limit=-1`（回绕时复用已有 WAL 文件）。
- **50 MiB THP 页缓存 slab**：`SQLITE_CONFIG_PAGECACHE` + 2 MiB 对齐 `MADV_HUGEPAGE`/`MADV_COLLAPSE`，slot 4416 B（比 `page_size + PCACHE_HDRSZ` 大且与 64 B 行对齐互质），配合 `PRAGMA cache_size=11856`；`SQLITE_CONFIG_PCACHE2` 包装 `pcache1` 的 `xTruncate`，跳过“曾经持有最大页号导致每次 COMMIT 全表扫哈希”的开销（来自 #245 的思路，本实现独立重写计数逻辑）。
- **`tdsc-wal` VFS**（仅主连接）：顺序 WAL 帧写入在 128 KiB 缓冲合并为一次 `pwrite`；24 B 帧头与后续 4 KiB 页不拆开；commit 帧的页到达时立即刷出，保证 COMMIT 返回前帧已进入内核。
- **`tdsc-ck` VFS**（仅 checkpoint 连接）：PASSIVE checkpoint 写主库时合并成 124 KiB 升序写，按 1 MiB 切片做三级流水：`SYNC_FILE_RANGE_WRITE` → `SYNC_FILE_RANGE_WAIT_BEFORE` → `POSIX_FADV_DONTNEED`；偏移跨度 >2 MiB 自动切段。
- **WAL 增量驱逐**：checkpoint 每次把已回填的帧区间按 4 KiB 向下对齐后 `WAIT_BEFORE + DONTNEED`，每 2 MiB 以 `SYNC_FILE_RANGE_WRITE` 异步回写；checkpoint 完成或每 2 s 对 `feed.db` 做 `DONTNEED` 清掉只读页。这样 OS 页缓存的 DB/WAL 常驻被压到几十 MB 级，2 GB 机器上把空间让给 320k 连接的 socket 内存（本地 2048 连接 40 s 混合压测进程 VmHWM 约 68 MB，WAL 约 170 MB）。
- **checkpoint 状态机**：nice 19 线程，每 8000 帧（约 32 MiB）一次 PASSIVE；软件 WAL 上限取 `min(8 GiB, 磁盘可用/2)`，硬上限 1.25×；仅在接近软/硬上限且未回填尾段较小时短暂挂写（最长 1.5 s，期间已完成响应仍可发布，读继续），拷完后结束读事务并在下次写回绕 WAL。

### io_uring 与连接模型

- **所有 ring 启用** `SINGLE_ISSUER | DEFER_TASKRUN | COOP_TASKRUN | TASKRUN_FLAG | SUBMIT_ALL`（支持 `NO_SQARRAY`/注册 ring fd 时一并启用）；SQ=2048，r0 CQ=32768，其余 CQ=16384。
- **split-phase**：pass 开始用 `IORING_ENTER_EXT_ARG` 零超时 + `min_complete=cq_ready+256` 一次性 flush 各 ring 的 deferred task_work（绕过每 enter 20 个 task work 的上限）；pass 结束先对 r1..rN 做不带 GETEVENTS 的 `submit_only` 发出 TX 突发，再对 r0 一次 `submit+flush` 或带超时的批量等待（活跃时 `min_complete=WAIT_MIN/active_rings`、超时 2 ms；安静时 1 个完成/1 ms）。
- **direct descriptor**：每 ring 稀疏注册 `min(RLIMIT_NOFILE, 65535)` 个槽位；预创建 6 个 ring（默认 389k 可用容量），accept 在 ring 的 `open + 640` 接近满时无取消切换：单发 direct accept 在途 512（8 个 `SO_REUSEPORT` listener 各 64），停发后由在途完成落入 128 槽余量；新 ring 以同样规则接管。
- **接收**：multishot receive 写入内核映射（`IOU_PBUF_RING_MMAP`）或用户态 2048 × 512 B pbuf ring；空闲连接不占缓冲。`ENOBUFS` 后连接进入每 ring 的恢复 FIFO，由 Phase 1 的恢复读轮次用单发 `MSG_DONTWAIT` 读（最多 8 轮、总预算 16384、每 ring 每轮 ≤ min(1024, 3/4 bufs)）排空后重新 arm multishot。请求跨 512 B 缓冲区时进入每连接的 `part` 缓冲（512 个 1 KiB slab 块 + malloc 扩展，上限 32 KiB）。
- **发送**：每个连接同一时刻只有一个 SEND 在途，`MSG_NOSIGNAL|MSG_WAITALL`；部分完成按剩余长度/推进指针重挂。响应缓冲来自 1 MiB refcounted arena，头部按最终正文长度回填到正文前方的 128 B 预留区，无 memmove。
- **连接状态机**：空闲连接不主动关闭；`Connection: close`/HTTP/1.0 在响应发完后关闭；对端 EOF 先记录，已有排队/挂写请求仍会按序回答，之后关闭（关闭 = `SHUTDOWN` hardlink `CLOSE`，仅在没有在途 SEND 时发起）。

### 调度与写合并

见 `SCHEDULING.md`。要点：Phase 1 只读（重排 ready 队列、旋转公平收割各 ring、恢复读、post-reap `slo_salvage`），Phase 2 按 12 ms 窗口/96 条批量/最老等待触发预校验 held 写入，Phase 3 统一 `COMMIT` 后发布写响应；读响应在 Phase 1 直接发送（读到的是本 pass 写之前的已提交快照），写响应必须等 `COMMIT` 成功，失败则整批 500 并关闭。

### 构建与 PGO

`build.sh`：
1. `-O3 -march=native -flto=auto -fno-plt -fno-semantic-interposition -falign-functions/loops=32 -mprefer-vector-width=256`（本机有 mold 则用它链接）；
2. 默认 `PGO=1`：先编 `-fprofile-generate`，在临时库上起服务（训练时 `ulimit -n 2048`，使 2000 条训练连接跨过 ring0 阈值、覆盖多 ring 的 accept 切换/收发/task_work 路径），用 `tools/train.cpp`（2000 条连接、6 s 混合负载，含跨 512 B 缓冲区的 POST）采集剖面，`SIGTERM` 退出后以 `-fprofile-use -fprofile-correction -fprofile-partial-training` 重编；任何一步失败或没有 `seed/feed.db` 时回退普通优化构建。`PGO=0 bash build.sh` 可跳过。
3. `install.sh` 只装 `build-essential liburing-dev ca-certificates curl unzip`。

### 可调环境变量（默认值为基准配置；均为进程内配置）

| 变量 | 默认 | 作用 |
|---|---:|---|
| `ANSWERS` | 192 | 每 pass 执行预算 |
| `WAIT_US` / `WAIT_MIN` / `MR_WAIT` | 2000 / 128 / 128 | r0 批量等待超时、最小完成数、多 ring 唤醒阈值 |
| `WWIN` / `WWIN_BATCH` | 12 / 96 | 写合并窗口（ms）与批量阈值 |
| `PRE_RINGS` / `MAX_RINGS` | 6 / 12 | 预创建/最大 ring 数 |
| `BUFS` / `BUFSZ` | 2048 / 512 | 每 ring pbuf 数量与大小 |
| `RCVBUF` / `SNDBUF` / `QUICKACK` / `DEFER_ACC` | 16384 / 0 / 0 / 1 | listener 套接字选项 |
| `READY_FIFO` | 0 | 1 = ready 队列严格 FIFO（默认 LIFO + slo_salvage） |
| `CKPASS` / `WALKICK_MB` / `DBDROP_MS` | 8000 / 2 / 2000 | checkpoint 触发帧数、WAL 异步回写步长、DB 页缓存清扫周期 |
| `HOLDRIDE` / `CKNICE` / `HOLDMAX` | 1500 / 19 / 0 | 挂写上限 ms、checkpoint 线程 nice、软 WAL 上限（帧，0=自动） |
| `WAL_COALESCE` / `CK_VFS` / `NO_CKPT` | 1 / 1 / 0 | 关闭对应 VFS 或后台 checkpoint（测试用） |
| `STATS` | 0 | 1 = 每秒 stderr 状态行 |

## 验证与本地测量

- 官方 42 项测试：`bash test/test.sh http://127.0.0.1:PORT` **42/42**（golden `/feed` 与单帖逐字节、写后可见性、JWT/JSON/错误优先级等）。
- `tests/edge_test.py`（额外边界，均通过）：>512 B 请求分片、500/501 字符与 Unicode、转义/trim 正文、4 个请求流水线同一连接（顺序与写入后可见性）、auth 先于 id 的 401/400/404、HTTP/1.0/Connection: close、半关闭、200 次 keep-alive、删除最新帖与时间倒退时的 SQL 回退、DB integrity_check。
- 连接数/容量路径：本地 `RLIMIT_NOFILE=2048/1024` 下分别 5000/2500 连接全部 200（触发多 ring accept 切换）；k6 20,000 VU 全部建立并服务；`HOLDMAX=1500` 压测下 checkpoint 挂写/回绕反复触发且数据库完整。
- 本地容器是 8 vCPU 的 i7-4700MQ（无 AVX-512，WSL2，k6 与服务器争抢 CPU），**不是评分机**：40 s 2048 VU 混合压测峰值 RSS 约 68 MB、WAL 171 MB；25 s 2048 VU + `HOLDMAX=1500` 挂写/回绕压测 12,583 req/s、26.35 µs/req、0 HTTP 错误、integrity_check ok。本机交替 A/B 中新版 CPU/请求方向更低，但主机负载漂移大、样本少，不能换算官方分数；本版未在官方 1 vCPU / 2 GB 机器上跑过 5 分钟保持，是否能超过 320,000 需由榜单实测决定。

## 来源说明（算法与优化设计参考）

代码为本仓库内独立编写的 C++ 实现，参考并致谢榜单公开实现的设计：

- **rust-iouring-kensac #264**：B-tree 游标读、启动 SQL 校验、`WAIT_MIN/WAIT_US` 批量等待、每槽位游标池、多 ring + SO_REUSEPORT listener、direct descriptor、checkpoint 线程与挂写上限。
- **fsharp-uring-delneg #437/#516/#569**：多 ring `DEFER_TASKRUN` 布局、`pcache2` 临时 key 处理、WAL 写合并 VFS、读事务延续、`ENOBUFS` 有界恢复、`WWIN` 写窗口、预校验 held 写队列、`IOU_PBUF_RING_MMAP`、`MADV_COLLAPSE` THP、`TCP_DEFER_ACCEPT`、`fadvise(DONTNEED)` 与代码 pin。
- **c-iouring-pavlyhalim #245**：batching 页缓存截断优化与发送 `MSG_WAITALL`。
- **c-iouring-jowinjestine #486**：后台 checkpoint 的页缓存驱逐与 PGO 构建思路。
- **ficshscript-iouring-32bitx64bit #621**：游标位置提示、读/写分相 pass、512 B 内核映射 pbuf、流式 checkpoint VFS 与 WAL 增量驱逐、`slo_salvage` 调度阈值、`SWAIT/WWIN` 参数族；本实现按 C++ 与自有模块结构重写，并根据本地测试调整了实现细节（例如游标 payload 访问使用 `PayloadSize` + `PayloadFetch`、pcache 截断用最大键计数、AVX-512BW 转义路径等）。
- **cpp-io_uring-0329-at #526（本项目上一版）**：自研的 WAL 写合并/检查点状态机基础与 issue 经验。

MIT license（随仓库）。
