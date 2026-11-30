# C++23，无框架：io_uring + SQLite B-tree 读取

一个单线程的 HTTP 服务：五个接口，JSON 进 JSON 出。io_uring 事件循环、HTTP/1.1 解析、JSON 读写、HS256 校验和 SQLite B-tree 读取都在同一个线程里完成；SQLite 使用固定版本、未修改的 amalgamation，静态链接。

| | |
|---|---|
| 语言 | C++23，g++ 13（Ubuntu 24.04 `build-essential`） |
| 构建 | xmake（由 `install.sh` 安装），release 模式 + LTO；有 mold 时用 mold 链接 |
| 依赖 | liburing 2.5（Ubuntu 24.04 `liburing-dev`）、SQLite 3.54.1 amalgamation（sha256 固定，`build.sh` 下载，本地编译） |
| Nginx 还是直连 | **直连**：自己监听 `HOST:PORT`（基准机上为 `0.0.0.0:80`） |
| 要求 | Linux 6.1+（io_uring 的 `DEFER_TASKRUN`、multishot receive、provided-buffer ring）。没有 epoll 回退，因此在 io_uring 被禁止的环境（例如 Docker 默认 seccomp 配置）无法启动。Ubuntu 6.8.0-136+ 内核会拒绝保留字全为 0 的 buffer-ring 注册（[Launchpad #2162843](https://bugs.launchpad.net/ubuntu/+source/linux/+bug/2162843)，一个写反的检查），所以注册被拒时会带 `resv[0]=1` 重试一次 |

## 当前基线与待评测改动

`343346c` 已在官方五分钟保持通过 **295,000 用户**：28,011 req/s，p95 21.1 ms、p99 178.9 ms，0 错误，74% CPU、峰值内存 1,135 MB，42/42 符合性检查。310,000 的两分钟探测通过，但五分钟保持 p99 3.68 s；320,000 两分钟 p99 7.10 s。当前未提交候选以此为基线，优化页内点赞段搜索、游标生命周期、held 恢复等待和 checkpoint 边界推进；尚无新的官方容量结果。

当前默认：256 answers/pass、ready LIFO + 老化、held 独立恢复、每 pass 提交（`COMMIT_WINDOW_MS=0`）、4,096 帧 checkpoint gate、32 MiB 逻辑软水位、250 ms 挂写期限。后文局部微基准和旧版本对照均不代表当前候选的整体收益。

## 架构

按职责分层，热路径上全部是编译期可内联的类型，没有虚函数：

| 层 | 文件 | 职责 |
|---|---|---|
| io | `src/io/ring.hpp` | `Ring`：io_uring 的 RAII 封装（setup、稀疏文件表注册、SQE、提交、等待）；`BufRing`：provided-buffer ring 的注册、发放与发布 |
| net | `src/net/connection.hpp` | `Connection`：一个槽位的读写状态机；`SlotTable`：固定槽表 + 代际 |
| runtime | `main.cpp` 的 `Worker` / `Server` | 每个 ring 一个 `Worker`；`Server` 负责 poll、drain、批处理、事务与发送 |
| db | `src/db.hpp`、`src/shim.c` | `Db` 是事务和读取计划的入口；`dbx_*` 是 SQLite 的 C 访问层 |
| http | `src/http.hpp` | 无状态的请求分帧 |
| json | `src/json.hpp` | 校验式读取、转义、整数格式化、输出游标 |
| jwt | `src/jwt.hpp` | SHA-256/HS256、base64url、claims 校验 |
| runtime | `src/runtime/scheduler.hpp`、`src/runtime/transaction.hpp` | 请求所有权、预算、响应发布批次 |
| app | `src/app.hpp` | 路由与五个处理器 |

**连接状态机。** 传输的 `ReadState`/`WriteState` 与请求所有权 `RequestState {Idle, Ready, Held}` 分离。一个连接只能属于全局 ready 或 held 队列之一；队列引用携带 ring、slot、generation。ready 新请求在默认的 LIFO 模式下可以先执行，只有 8 s 老化把旧请求提到队首、拿到一半预算；`READY_FIFO=1` 的 FIFO 模式下新字节只追加到队尾，不绕过已排队工作。`response_epoch` 只负责当前响应批次去重，不承担请求队列所有权。EOF 单独记录为 `peer_eof`，半关闭后继续回答已完整接收的排队请求。

**批处理。** 一个 pass 先处理已到达的 checkpoint 边界，创建普通执行预算（默认 256，`ANSWERS=` 可覆盖），确定本轮写准入，再用独立额度恢复 held、处理 ready、收割所有 ring 的完成；随后最多四轮恢复单发读，末尾提交本轮写事务、发布响应、推进 checkpoint。`runtime::Scheduler` 独占预算与 ready/held 队列，`Worker` 只拥有传输资源。每次调度最多执行一个完整请求；流水线剩余字节重新排队，避免单个连接吃掉整轮。执行预算耗尽仍收割 CQ 和归还缓冲。256 是 89861f2 官方 290,000 保持的取值：单请求约 27 µs，256 个约 6.9 ms 一个 pass、COMMIT 约 98 次/秒；2,048 会把 pass 拉长到约 55 ms，积压时排队放大 p99。

**同一 pass 收读（read rounds）。** 单发读执行「提交 → 非阻塞收割」最多四轮，全轮共享独立的 16,384 次读预算，每 ring 的在途读仍受接收缓冲数约束。读预算不再等于应用答案预算：有积压时继续恢复接收并归还内核缓冲，未执行字节暂存到连接的 `part`，请求执行由 Scheduler 决定。可立即执行的完整请求直接借用本次内核缓冲，只对分段、排队和挂写请求保存字节。

**backlog 的顺序。** ready 默认按 **LIFO + 老化**：新请求先执行，排队超过 8 s 的请求开始拿到一半预算（从队尾取最老的），超过 16 s 优先。整队 FIFO 会让延迟回复的 VU 多等一个 pass（迟到的响应还会附带一个裸 ACK，delneg #326 量到约 +20% CPU/请求），230k 时的 p99 3.08 s 就是这种形状；`READY_FIFO=1` 可显式切回严格 FIFO 做对照。held 仍是全局 FIFO，使用独立恢复额度（`HELD_RECOVERY=1`，最多访问 4,096 个引用，且在请求之间检查整段恢复是否已用满 1 ms；实际执行消耗恢复额度，不扣普通答案预算），以免挂写期间 held 集合增长快于释放速度。恢复出的连接只执行一个请求，流水线剩余字节重新进入 ready。`HELD_RECOVERY=0` 回到共享预算。详见 `SCHEDULING.md`。队列弹出本身不扣预算，只有实际执行一个请求才扣；陈旧 generation 不消耗答案。

**ring 模型。** ring **按需增长**：起步 1 个，最新一个的表**半满**时加下一个（一次补齐多个，ramp 不落后），上限 **16**。ring 数量按目标连接数推导：`ceil(400,000 / 每 ring 槽位)`。每 ring 的槽位上限是 262,144，但**实际取 `min(硬 RLIMIT_NOFILE, 262,144)`**——基准机 `LimitNOFILE=65535` 时就是 7 个 ring × 65,535 = **458,745 连接**，`NOFILE=1M` 时 2 个 ring × 262,144 = 524,288。表尺寸不按 `RLIMIT_NOFILE` 一次预分配：旧版按 RLIMIT 预分配 6 × 1 M 项曾让常驻内存多出 288 MB，在 2 GB 的机器上就是 300k 连接装不装得下的区别。每 pass 的 `io_uring_enter` 是 1 次/ring；非 0 号 ring 不设 `DEFER_TASKRUN`、只提交不取事件，所以环数增加几乎不加系统调用（3 ring 存活时实测 `enter[wait=1040 sqe=0 ring=66]`）。

**listen。** 端口上固定 **8 个共享的 `SO_REUSEPORT` listener**（与 ring 数无关），每个有自己的 accept 队列（`somaxconn` 4,096），ramp 期合计约 32k 个待建连接；每个 ring 对每个 listener 保持 **64** 个单发 accept 在途（每 ring 固定 512，**不按 ring 数稀释**——ring 数正是随连接数增长的，300k 时约 10 个，按总数除下去每 listener 会从 51 掉到 32，再多就撞上 `per<16` 的下限而停投）`full()` 的阈值也随之放宽到 `open + 512`，ring 顶端的 1,536 个槽位不再被提前判掉（310k/320k 正卡在这个边界）。ring 满时只停止投递 accept，不关闭共享 listener；**等 open 回落到「两个 margin」以下再恢复**（`open + 2*kAcceptDepth < slots`，kensac #264 的恢复条件）——早先只有停、没有恢复，一次短暂的表满就会永久拒绝新连接（270k/280k 的 connection refused）。

**数据层。** `dbx_*` 直接走 SQLite 的 B-tree 游标：feed **从 `posts` 表尾倒着走 20 行**（`sqlite3BtreeLast` 定位最后一个 cell，再 `sqlite3BtreePrevious` 连续 20 次）：一次记录解码就拿到 `id`（rowid）、`user_id`、`body`、`created_at`，不必先扫 `posts_created_at_id_idx` 解 20 条 `(created_at, id)`、再按 id 回表 20 次。这条路径依赖一个启动时校验的不变量——`ORDER BY created_at DESC, id DESC` 与 `id DESC` 完全同序（seed 库 500,000 行实测 0 处不一致）：校验时比对索引前 20 个 id 与表尾 20 个 rowid，且新帖的 `created_at` 一旦严格小于已见过的最大值（时钟倒退）就永久退回索引路径。索引回退路径在 20 个 id 的跨度小于 512 时用一次 seek 加顺序扫描（阈值与 rust-iouring-kensac #264 对齐）。整改前曾在本机仅用 `/feed` 对照两条帖子读取路径（2,000 VUs，两轮交替，`NO_TABLE=1` 强制走索引）。按索引路径、表尾路径的顺序，第一轮 CPU 时间为 50.56、47.90 µs，第二轮为 54.03、47.32 µs。checkpoint 在独立的低优先级线程上用自己的连接做 PASSIVE checkpoint，事件循环不等 fsync。

**JWT 的 SHA-256 压缩调用 libcrypto。** `SHA256_Transform` 是 libcrypto 导出的符号，且只读写 `ctx->h`——而 `h` 是 `SHA256_CTX` 的第一个成员，所以把自己的 8 字状态直接传进去即可，增量哈希和 HMAC 的结构一行都不用改，OpenSSL 的 CPU 派发会自己挑 AVX2/AVX-512/SHA-NI 路径（fsharp-uring-delneg #437 同样是走 OpenSSL 的 SHA-256）。用 `dlopen("libcrypto.so.3")` 在第一次 `Sha256::create()` 时解析，所以**编译期不需要 libssl-dev、二进制也不链接 libcrypto**；解析不到就退回本文件的标量实现，行为一致。本地实测 JWT 验证 2.03 → 1.55 µs。

**C++23 编译期计算。** 响应头由 `consteval` 在编译期拼成 `std::array`（状态行 + Content-Type + Content-Length 占位），运行时一次拷贝；JSON 转义表、base64url 表、两位数字表和 serial-type 长度表都是 `constexpr`；record 里的整数用 `std::byteswap` + 位运算解码，输入用 `std::string_view`/`std::span` 表达。

**PGO。** `build.sh` 默认跑两遍：先用 `-fprofile-generate` 编一版，起一个临时实例（端口 3987、临时库）跑完整的 42 项检查加 300 次 `/feed` 训练，再用 `-fprofile-use` 重编——分支布局和内联决策据此优化，和 c-iouring-public 的 `PGO=0` 开关是同一套做法。训练只在 shell + curl 上完成（CI 没有 k6），任何一步失败就退回普通 `-O3` 构建；`PGO=0 ./build.sh` 可跳过。

**微架构与构建。** 编译用 `-O3 -march=native -fno-plt -fno-semantic-interposition -flto`，另加 `-falign-functions=32 -falign-loops=32`、`-fipa-pta`、`-flto-partition=one`；io_uring 的 ring 启用 `COOP_TASKRUN`/`TASKRUN_FLAG`，连接表和接收缓冲用 `MADV_HUGEPAGE` + `MADV_POPULATE_READ` 预触；有 mold 时用 `-fuse-ld=mold` 并行链接。

**来源说明。** ready 的 LIFO + 8 s 老化和 held 的独立恢复额度取自 fsharp-uring-delneg (#437) 的调度形状；`READY_FIFO=1` 可切到 kensac (#264)/jowin (#486) 的最老优先。256 answers/pass 来自本实现自己的 89861f2（官方 290,000）；kensac 的 2,048 会把 pass 拉长到约 55 ms，本实现不采用。io_uring 的 multishot receive 与 ring 模型参考了 rust-iouring-kensac (#264) 的实现思路；**direct-descriptor 表大小跟随硬 `RLIMIT_NOFILE`（上限 262,144）也是 #264 的做法**——固定大表在 `NOFILE` 较小的 CI runner 上会被 `io_uring_register_files_sparse` 以 `EMFILE` 拒绝，这一点是照着他们改的。**8 个共享 `SO_REUSEPORT` listener 同样来自 #264**（`LISTENERS = 8`，与 ring 数无关）。**drain 中途 publish 接收缓冲、以及「发读 → 收读」在同一 pass 内按轮完成**改写自 c-iouring-jowinjestine (#486/#404) 的中途 `ring_buf_publish`/`reap_all` 与 rust-iouring-kensac (#264) 的 `read_rounds`；后者的 270k → 310k 就是这一步。**两段式检查点**（大块不挂写、尾段用普通优先级线程）见于 #264 与 #404/#486；**取消挂写**取自 fsharp-uring-delneg #437 的同机对照（同 CPU、25 MB/s 限速下，挂写 p95/p99 154-163/590-875 ms、每次 186 次 hold 超时，不挂写 16/215 ms）；**近界小尾段 hold 参考 #437，当前常规闸门为 4,096 帧**，本实现曾在基准机诊断出写尾（likes p99 4.9 s）后试过 20 ms 写窗口（量级取自 fsharp-uring-delneg #437 的 `WWIN`），但 8392fe2 的官方结果（250,000）把它和 2,048 + FIFO 一起回退了。`MSG_WAITALL` 发送取自 #486/#245。数据层只用 B-tree 游标 API（`sqlite3BtreeFirst/Next/TableMoveto/IndexMoveto/Payload*`）；like 计数的页级 cell 扫描与 #264 的 `td_count_likes` 同形（读游标持有的页，不自己获取/释放页面），此前那版批量作者 seek（每层共享页、页内插值二分）改写自 c-iouring-pavlyhalim (#245) 的 `src/btree.h`，因为走的是 SQLite 内部页函数、落在「B-tree cursor reads are fine」这条裁定之外，已移除。Feed 逐条用 `TableMoveto` 查 `users`。**feed 从 `posts` 表尾倒着走 20 行是本实现自己的做法**：它把「索引取 id + 按 id 回表」的两次记录解码压成一次，代价是要信赖「索引顺序 == rowid 倒序」这个不变量，所以启动时校验 20 行、并且时钟一倒退就退回索引路径（`NO_TABLE=1` 可强制走旧路径）。`sqlite3BtreeLast/Previous` 同样只是游标 API，不触碰页内部函数。WAL 写合并 VFS（`src/shim.c` 的 `wf_*`/`wv_*`）与 page-cache 的 `SQLITE_CONFIG_PCACHE2` shim（`wc_*`）同样改写自 #245 的 `src/db.h`（同一段代码，改了命名），`WAL_COALESCE=0` 可关掉 VFS 做 A/B（仅供测试，规则里没这条）。record 的变长整数与列头解码沿用 #245 的写法。除此之外的事件循环、状态机、批处理、事务与 checkpoint 策略、HTTP/JSON/SHA-256 协议层是本实现独立编写的。

## 重新设计：传输、调度与提交分离

本次参考竞品实现的机制与部分调度参数：kensac 的收割/读恢复阶段、delneg 的短执行批与 LIFO+老化、oh-meh 的连接内 FIFO 输出与提交发布、rkkautsar 的多 ring 传输分工。执行预算沿用 89861f2（290,000）的 256，写事务每 pass 提交一次。保持单事件循环与 SQLite 的低开销访问层，重写请求所有权和事务生命周期；不再靠多个布尔量与分散队列共同描述同一个请求。

- **Transport / Worker：** ring、fixed files、provided buffers、accept/read/send completion；不持有应用 dirty/held 队列。
- **Scheduler：** 全局 Ready/Held、普通与 held 恢复预算、generation 校验、一请求 quantum。
- **ResponseBatch：** epoch 去重、pass 末提交屏障、staged 到 out/wire 的单向发布。
- **SQLite / checkpoint：** 保留数据读取与单所有者后台检查点，pass 末保证没有未提交写；pass 开始和末尾均可响应 checkpoint 的只读事务边界请求。

## 架构、算法、微架构审查（历史修复，当前保留）

- **架构：** 对照 rust-iouring-kensac 的事务可见性、fsharp-uring-delneg 的有界队列、c-iouring-jowinjestine 的先处理旧请求再收割新 CQE，修复共享写事务的跨连接响应屏障与 ready 额度饥饿。ready 默认 LIFO + 老化，answers 默认 256。
- **算法与内存边界：** feed 的 UTF-8 暂存由 16 KiB 改为 64 KiB，覆盖 20 条 × 500 Unicode 码点 × 4 字节，再加时间戳和作者名。
- **微架构：** 现有 feed 仍先复制 body/时间戳到临时区，再转义写出；`app.cpp::finish` 对非四位长度响应会搬移 body。delneg/oh-meh 的 body-first 头部前置、jowin 的页上直写可减少这些字节流量，但涉及页指针寿命及流水线响应布局，尚未移植。SEND_ZC 多一个通知 CQE；本轮同机开关 A/B 支持普通 send 作为默认（数据见文末），不同内核/NIC 下仍需复测。
- **验证：** 从真实事件循环/提交函数提取的定向用例在旧版失败、新版通过；另有用例覆盖 20 条满长度 ASCII/CJK/emoji。官方 42 项是基础验收，不能替代这些队列和输入边界测试，也不能代替评测机五分钟保持。

## 读取走 SQLite 的 B-tree，而不是 SQL 引擎

`GET /feed` 和 `GET /posts/:id` 在 pass 的 SQLite 事务内，读 B-tree 游标（`src/shim.c` `#include` 未修改的 amalgamation）。C++ 侧解码 record 字节并直接写 JSON：没有字节码引擎，没有 `sqlite3_column_*` 调用，也没有经过 SQLite value 的拷贝。

- **Feed：** 默认从 `posts` 表尾倒着读 20 行；启动校验失败、时间回退或 `NO_TABLE=1` 时退回 `(created_at DESC, id DESC)` 索引加回表。每个请求按 `user_id` 逐条 seek `users` 并在写 JSON 时转义名字。`dbx_likes_many` 沿 `likes_post_id_idx` 扫描 SQLite 游标持有的页来计数，遇到页级快路径无法处理的格式时逐帖用 `dbx_likes` 计数。
- **单帖：** 每个 `GET /posts/:id` 请求读取对应帖子，seek `users` 获取作者，并调用 `dbx_likes`。点赞计数优先复用 `dbx_likes_many` 的单 ID 页扫描：直接解码当前 SQLite 游标持有的叶页，仅在跨页/内部页时推进游标，避免每条点赞都调用 `PayloadSize/PayloadFetch/BtreeNext`。不支持的记录格式或 unsigned 计数溢出返回回退状态，重新 seek 后走原逐条游标路径；SQLite 错误直接传播。稀疏多 ID 分支调用单帖时，单 ID 不再进入稀疏分支，因此没有递归环。
- **Rule 5 整改。** 评测拒绝了 `3165165` 的应用层作者全表缓存与点赞直方图，两者及其初始化、写入时维护路径均已移除。每个请求在被服务时从 SQLite 读取所需的行与计数。数据层复用预编译语句、游标、KeyInfo 和启动时从 `sqlite_schema` 读取的四个根页号。`unix-excl` VFS 阻止其他进程打开文件。
- **写入走 SQL：** post 显式绑定 `created_at` 并用 `sqlite3_last_insert_rowid` 取 id，like 用 `INSERT … ON CONFLICT DO NOTHING`；`sqlite3_changes` 区分新 like 和重复 like。like 处理器检查 post 是否存在仍是一次 `posts` B-tree seek。

## 持久化与批处理

- WAL + `synchronous=NORMAL`，通过 `unix-excl` VFS 打开；WAL 索引在进程内共享，没有 `-shm` 文件。WAL 文件上再套一层写合并 shim：帧头和页连续写时先攒进缓冲，commit 帧的页到达时一次 `pwrite` 落地（写序不变，commit 帧在 COMMIT 返回前已在内核里）。本地 A/B 里它没量出差别（本实现已按 pass 组提交，每请求 WAL 写只有 ~0.2 次，合并的理论收益约 0.6%），保留是因为它已被 #245 在基准机上量到 0.24 → 0.095 pwrite/请求。
- **事务不跨 pass 保留脏状态。** 本轮写准入打开时，同轮写合并到一个 SQLite 事务，pass 末立即 COMMIT；同轮读可能看见这些写，因此该轮全部 staged 响应统一等提交结果。纯读事务可跨 pass 复用快照，checkpoint 请求边界时主动结束。没有作者、点赞或响应数据的跨请求缓存。
- **写挂起来自提交窗口与近界收尾。** 常规 checkpoint 不挂写；接近逻辑 WAL 软阈值且实时未回填尾段不超过 2,000 帧时，可暂停一个有期限的 TAIL（见下）。把 `COMMIT_WINDOW_MS` 设成正数时，距上次提交不足该窗口的写请求才把字节留在连接、引用进入 Scheduler 全局 held FIFO；默认 0 时每个 pass 都打开写准入，不存在这种等待。窗口到达后按独立恢复额度处理；held 恢复最多 4,096 次执行，在请求之间检查整段恢复的 1 ms 时间片；默认独立恢复不扣普通答案预算，流水线后续请求重新进入 ready 后才使用普通预算。单次 SQLite 调用不能被此时间片中断。挂起时长**不是**窗口值的硬上限：窗口只决定何时允许执行，队列排空还受恢复额度和可运行请求数影响。近界收尾另外受 `CK_HOLD_MS` 限制；这是准入暂停期限，不是请求排队时延上界。
- **写准入窗口。** `COMMIT_WINDOW_MS` 默认 0；设为正数时：距上次写批次不足窗口时，新的写请求进入 held，读仍可执行并在本 pass 发布。窗口到达后允许本 pass 执行写，末尾立即提交并更新时间。0 表示每 pass 可写。这取代了旧版「先执行写、跨多个 pass 累积 dirty/pend_commit 再提交」，从结构上消除读响应随脏事务跨轮等待；窗口只作用于请求准入，不延迟已经执行的写的提交。局部吞吐与尾延迟取舍需要实测，旧版 20 ms 实验数据不能直接作为此设计的收益。
- **检查点与事务边界。** BULK_DONE 消费前结束当前读快照；写/读响应仍经过同一 COMMIT 成功屏障。工作线程报告 full 只针对其快照：累计 WAL 写入进度未变化才清零调度估计。BULK 错误不进入 TAIL；部分完成、错误与超时周期保留帧估计并退避 400 ms。此退避本身不挂写，也不构成持续磁盘故障时的硬 WAL 上限。
- **稀疏 feed 点赞计数。** 连续 ID 保持一趟 likes 索引页扫描；最大最小 ID 差超过请求条数的十倍时，改为逐 ID seek 并精确计数，限制扫描无关帖子点赞的成本。所有计数仍在当前请求的 SQLite 事务内完成，没有跨请求缓存。隔离源代码、相同编译选项、逐桶核对：20 ID 跨度 304 时范围约 11.0–11.5 µs；跨度 9,500 时约 275–297 µs，逐 ID 路径约 4–6 µs。连续 20 ID 原路径约 0.8–1.2 µs，因此保留；这些数字是局部微基准，不等于整体吞吐收益。
- Auto-checkpoint 关掉。检查点是**两段式**的（`src/shim.c` 的 `CK_*` 状态机，结构照 c-iouring-jowinjestine #404/#486 与 rust-iouring-kensac #264）：
  1. **BULK**：WAL 到 **4,096 帧（16 MiB）**时后台线程做 `PASSIVE`（写照常执行）；每阶段最多 8 轮，落后不超过 64 帧、没有进展或出错均可结束，因此 `BULK_DONE` 不保证只剩 64 帧。默认值从 16,384 降到 4,096，依据是本机同负载 A/B（2,048 VU、120 秒 mixed）：4,096 帧时 13,133 req/s、p95 275 / p99 347 ms，16,384 帧时 11,854 req/s、p95 294 / p99 392 ms；写风暴下 WAL 文件高水位 39 MiB 对 517 MiB。单次运行有 ±15 % 抖动，因此这条只作为「更短、更频繁的 backfill」在内存上的收益证据，不是吞吐承诺。
  2. **TAIL**：BULK 未报告当时快照已拷完时，交给继承事件循环优先级的线程继续 `PASSIVE`。通常写照常执行；接近软阈值且尾段小才暂停写入，拷完后由下一次写自然重启 WAL，不强制 TRUNCATE/RESTART。
  **固定优先级分派，而非在线提权。** 原实现尝试同一线程从 nice 19 改到 10，但普通容器缺少 `CAP_SYS_NICE` 且 `RLIMIT_NICE=0`，实测返回 `EACCES`，旧代码没有检查返回值。现在从主线程分别创建固定 nice 19 的 bulk、固定 nice 10 的 urgent、继承主线程优先级的 tail；仅在派发新 BULK 阶段时，影子 WAL 帧数达到 32,768 才选择 urgent，不中途切换正在运行的阶段。每个线程启动时报告实际 nice 值与失败原因。三者共用的 `SQLITE_OPEN_NOMUTEX` checkpoint 连接由 mutex/pending/running 保证单一所有者，包含 C 层发布 DONE 到函数真正返回之间的间隙。近界协议借鉴 fsharp-uring-delneg #437，适配每 pass 一次提交与统一请求预算：
  - 启动取 **32 MiB 与数据库所在磁盘可用空间一半的较小值**作为逻辑 WAL 软阈值；`CK_LIMIT_MB=1..4096` 可显式覆盖。这是待调的保护水位，**不是测得的性能拐点，也不是硬磁盘上限**。当前库固定 4 KiB 页，按 4,120 B/WAL 帧换算。旧 512 MiB 默认在本地持续写风暴中曾出现 517 MiB WAL 文件。不同官方版本的总内存还包含 socket、活跃缓冲和分配器保留，不能把峰值差额直接归因于 WAL。
  - BULK 完成后先结束主连接事务；仅当最新 WAL 帧号达到阈值、结果有效、最新帧号减已回填帧数不超过 **2,000** 时，暂停新写并派发 TAIL。用实时帧号减回填数，避免 checkpoint 的旧快照低估尾段。大尾段继续后台搬运，不通过挂写等待整块复制。
  - 暂停期间每 pass 都结束读事务，防止旧读锁持续钉住尾段。TAIL full 且累计提交进度未变后，还须主连接处于 autocommit 才释放 gate；后续事务才有机会获取 READ_LOCK(0) 并回绕。后台 checkpoint 连接的单一所有者协议保持不变。
  - `CK_HOLD_MS` 默认 **250 ms**（0 禁用，1..1000 可调），与 89861f2 / kensac #264 的挂写上限一致。超时立即允许后续 pass 写入，不取消或并发重入仍在运行的 checkpoint；失败、超时与成功均有 **400 ms** hold 冷却，避免连续暂停。磁盘故障或持续大尾段时 WAL 仍可越过软阈值。事件循环永不执行 checkpoint I/O。
  - `CK_GATE` 默认 **4,096**；accept depth 512/ring、256 answers/pass、每 pass 提交；`COMMIT_WINDOW_MS`、`CK_GATE`、`CK_HOLD_MS` 均可用环境变量对照。恢复 Held 用独立额度（见上），ready 默认 LIFO + 老化（`READY_FIFO=1` 切 FIFO）。暂停期结束不代表队列立即排空。
  - STATS 的 `logical_frames` 是 SQLite WAL hook 报告的最近提交帧号，`limit_frames` 是软阈值，`hold_calls`/`hold_timeouts` 是近界暂停次数/超时次数；`rewinds` 记录观测到的帧号下降（相同大小回绕可能漏计）。`resets` 只是调度估计归零次数，**不是回绕次数**。`wal_mb` 是保留的文件高水位，回绕通常不会缩小它，不能单独用文件大小判断是否回绕。

- 事件循环的等待是有条件的：只要还有待发的读、待写的响应或上一 pass 收到的完成，就 `min_complete=0` 直接 `enter`，**不睡那 1 ms**；只有在完全没事干时才等（1 ms）。这一条是 220k 时 29% CPU 空转的来源。
- 空闲连接清扫按时间切片（每 50 ms 扫一个 ring 的 1/32），不在 pass 里整表扫 6 M 个槽位——一次整扫在 1 vCPU 上是 25–70 ms，正好是 p99 悬崖。
- **page cache 外面套一层 `SQLITE_CONFIG_PCACHE2` shim**（来自 #245）：`pcache1` 记住"曾经持有过的最大页号"且从不调低，而 B-tree split 会把一页临时改名到 lock-byte 页号再改回来，于是此后**每次 COMMIT** 的 `xTruncate` 都以为文件尾之外可能有页、把整个 hash 表扫一遍（#245 量到 ~350 µs、~30 次/秒）。shim 记录进入缓存的最大 key（停在 lock-byte 页号的页单独计数），确定不可能有越界页时直接跳过扫描。本地饱和 `/feed`：50.0 → **44.5 µs/请求（−11 %）**。
- **页缓存 64 MB**（`cache_size=-65536`）：feed 的工作集只是 `users` 表加最新的 `posts` 页，但 `GET /posts/:id` 是在 500,000 篇里随机命中，16 MB 装不下这个量级。从 16 MB 抬到 64 MB 是与「每 pass 64 个答案 + listener 关掉 `TCP_QUICKACK`」一起作为 280,000 那次保持的改动合进去的，没有单独 A/B 过；64 MB 在 2 GB 的机器上仍然给内核 socket 内存留了位置（每连接约 3.4 KB 内核缓冲，300k 连接约 1 GB）。
- No `mmap`: reads go through SQLite's 64 MiB page cache.

## 连接

每个 k6 用户持有一个 keep-alive 连接，所以高分意味着在 `LimitNOFILE=65535` 下数十万个 socket。

- 接受的 socket 是 io_uring **直接描述符**：它们位于 ring 的文件表，不占进程 fd 表。表大小跟随硬 `RLIMIT_NOFILE`（上限 262,144），所以同一个二进制在 `NOFILE=65535` 的 CI runner 上会注册 65,535 项并正常起来，在基准机上拿满 262,144。
- **listener 上关掉 `TCP_QUICKACK`**（接受连接继承）：连接建立后的第一个请求由响应顺带确认，而不是内核先补一个单独的 bare ACK，ramp 期每个连接少一个包（fsharp-uring-delneg #437）。
- **listener 上设 `SO_RCVBUF=16384`**，accept 出来的连接继承（`ss -tin` 实测服务器侧 `rcv_space:16384`，客户端侧仍是默认值）。默认的自动调优会一路涨到上百 KB，2 GB 的机器在 300k 连接时正是被这一项顶到内存墙上（c-iouring-jowinjestine #486 对同一件事的处理：平时 16 KiB；**PSI 高压时降到 8 KiB**——每 2 秒读一次 `/sys/fs/cgroup/memory.pressure` （full avg10 ≥ 2 % 或 some avg10 ≥ 10 %）与 cgroup 用量（>85 % 上限），连续两次高压才降、连续四次低压才恢复，且只影响**未来 accept** 的连接，绝不节流或关闭已有连接（c-iouring-jowinjestine #486 的迟滞规则）。请求只有一两百字节，16 KiB 放得下几十个；`RCVBUF=` 可覆盖。
- 端口上是 **8 个共享的 `SO_REUSEPORT` listener**（固定 8 个，与 ring 数无关），每个有独立的 accept 队列；ring 按需增长（1 → 最多 16），每个 ring 对每个 listener 保持 `depth/8` 个单发 accept 在途。ring 满时停止投递 accept，其他 ring 继续从全部 8 个 listener 接收。
- Each connection has one **multishot receive**; buffers come from a provided-buffer ring (2048 × 2 KB per ring), so an idle connection holds no receive memory.
- **接收缓冲在 drain 中途就交还内核**：每处理 256 个完成就把 CQ 头推进一次、把 buffer ring 的尾指针发布一次（原来整批 2,048 个处理完才发布一次，而 buffer ring 正好 2,048 项——一个 drain 就能把接收缓冲用光，剩下的 multishot receive 全部以 `ENOBUFS` 结束、被塞进 pending 队列等下一个 pass 的单发读）。c-iouring-jowinjestine #486 的中途 publish 是同一个动机，他们量到 2.15M → 119k 次 ENOBUFS、最长的一次循环轮次 1.9 s → 0.65 s。
- 突发之后 multishot receive 仍然可能耗尽 buffer 并以 ENOBUFS 结束；这样的连接进入 ring 内的 FIFO 队列，每个 pass 给它们发单发读（`MSG_DONTWAIT`，且每个 ring 不超过 buffer 数），并在同一个 pass 内收回来（见上）。填满 buffer 的读重新入队，短读或 EAGAIN 则重新装好 multishot receive。
- **默认普通发送**（`MSG_NOSIGNAL|MSG_WAITALL`），保留 `ZC=1` 显式启用 ≥4 KiB 响应的 `IORING_OP_SEND_ZC`。5.5 KiB 的 feed 在本地 Linux loopback 上，页固定/通知 CQE 的成本高于省掉拷贝的收益：128 VU 三轮纯 feed CPU 中位数 37.95 → 32.20 µs/请求，2048 VU 三轮 50.13 → 39.17 µs/请求；纯 feed 六对 CPU 均下降，但 p99 方向不一致。2048 VU 混合负载 p99 三对都下降，中位数 1075.97 → 783.98 ms，总 CPU 中位数 53.33 → 49.74 µs/请求（CPU 有一对反向）。因此改普通 send 默认，保留实机复测入口；loopback/2048 VU 不代表 30 万连接、不同内核/NIC/RTT 下的结果。显式启用 ZC 时仍遵守通知 CQE 缓冲寿命、部分发送、无 `MORE` 和不支持内核的回退处理。
- 每连接最多一个发送在途。响应分为 `staged`（本轮未发布）、`out`（已提交待发送）、`wire`（内核正在引用）：COMMIT 失败只把 staged 改成 500，不能擦掉此前成功提交的 out/wire。`runtime::ResponseBatch` 用单一引用列表和 epoch 去重，统一完成发布。输出缓冲来自池，发送及零拷贝通知完成后归还。
- 关闭是 `SHUTDOWN` 硬链接到 fixed-file `CLOSE`；每个 `user_data` 里的 generation 号会丢弃复用槽位的完成。
- **`part` 缓冲保持 `std::vector`（不用 pmr 池）**：试过 `std::pmr::vector` + `unsynchronized_pool_resource`，碎片确实少了，但池会持有空闲块不归还（`release()` 又不能用，ready 队列空不代表没有存活的 `part`），270k 连接时实测内存 1,214 MB，比 `std::vector` + `malloc_trim` 的 1,097 MB 还高 117 MB，因此回退。
- **一个 malloc arena**（`mallopt(M_ARENA_MAX, 1)`）：事件循环和 checkpoint 线程轮流跑，各自一个 arena 就是两份高水位，而 glibc 在 free 之后不会把 arena 缩回去（c-iouring-raoz 的做法）。
- **backlog 清空后把空闲堆还给内核**：backlog 清空时每 10 秒调用一次 `malloc_trim(0)`；**backlog 一直不断时也每 30 秒调用一次**（原来只要还有积压就永远不 trim，而 270k 的保持期恰恰一直是那种状态，堆只涨不还）。glibc 释放的内存默认留在进程 arena 里，RSS 只增不减——backlog 期间为 `part`/响应缓冲分配的块，在 backlog 清空后仍算在 RSS 上（c-iouring-jowinjestine #404 把这一条记成「backlog 碰过的每个连接都永久留着一块」，他们观测到 200k 个 deferred 请求约 100 MB）。本地 20k 连接、标准负载：p99 196 → 2.78 ms，max 655 → 39 ms。

## 请求路径

- **HTTP：** 对 head 的行做一次遍历，找到请求行、`Authorization` 和 `Content-Length`。跨多次 receive 的请求按连接保存，直到完整；超过 16 KB 的 head、超过 1 MB 的 body、chunked body 和格式错误的请求行返回 400 并关闭连接。
- **JWT：** HMAC key 的内外填充块在启动时哈希一次；每个请求只哈希 `header.payload` 加外块，常量时间比较。每个请求都检查签名、`alg`（仅 HS256）和 `exp`（必需）。
- **JSON：** 校验式读取器检查整个请求 body，只为转义字符串分配；重复键以最后一个为准。输出字符串用 SIMD 扫描（AVX2 32 字节 / SSE2 16 字节），无转义则整段拷贝；整数按实际长度拷贝。
- `body` 用 JavaScript `trim()` 的空白集裁剪，并按码点计数。

## 文件

| | |
|---|---|
| `main.cpp` | `Worker`/`Server`：poll、drain、批处理、事务与发送 |
| `src/io/ring.hpp` | `Ring`/`BufRing` 的 RAII 封装 |
| `src/net/connection.hpp` | `Connection` 读写状态机、`SlotTable` |
| `src/app.cpp` | 路由、处理器、响应 |
| `src/db.cpp` | record 解码、feed 和 post 计划、写入 |
| `src/http.cpp`、`src/json.cpp`、`src/jwt.cpp` | 请求分帧、JSON、SHA-256/HS256 |
| `src/buf.hpp` | `ByteBuf` 和输出缓冲池 |
| `src/shim.c` | amalgamation 加 B-tree 游标访问层 |
| `build.sh` | 下载并校验 SQLite，然后运行 `xmake`（release、LTO） |
| `xmake.lua` | 一个 target：`src/shim.c` 用 C11，其余用 C++23，都 `-O3 -march=native` |

SQLite 选项（全部在 `xmake.lua` 中）：`THREADSAFE=2`、`DEFAULT_MEMSTATUS=0`、
`DEFAULT_WAL_SYNCHRONOUS=1`、`DQS=0`、`LIKE_DOESNT_MATCH_BLOBS`、`MAX_EXPR_DEPTH=0`、
`USE_ALLOCA`、`OMIT_DEPRECATED`、`OMIT_PROGRESS_CALLBACK`、`OMIT_SHARED_CACHE`、
`OMIT_LOAD_EXTENSION`、`OMIT_AUTOINIT`、`OMIT_UTF16`、`OMIT_TRACE`、`OMIT_COMPLETE`、
`OMIT_GET_TABLE`、`OMIT_TCL_VARIABLE`、`HAVE_FDATASYNC`、`HAVE_USLEEP`。


**实际连接容量。** descriptor 注册若降级缩小表，最大 ring 数立即按实际可用槽位（扣除 accept 安全余量）重算，仍受 16 ring 上限约束；每次建环打印实际表大小、已建总容量、可用容量和 ring 上限。旧实现可能仍按请求表大小只允许两个 ring，实际退到 131,072 槽后总容量只有约 26 万。尚无评测机降级日志，不能断言这是本次 32 万拒连的原因。eventfd multishot 的隔离测试未复现未读计数导致丢唤醒或自激，未据此改动 handler。

## 无缓存版本的瓶颈复核

正式评测 `65709b8`：210,000 用户保持五分钟，20,560 req/s、p95 27.8 ms、p99 79.9 ms、61% CPU、848 MB、零错误；220,000 探针 p99 1.34 s，240,000 为 5.65 s，320,000 出现 43.4% 拒连。此结果不能与含已删除缓存的旧 head 混用，也不能据 CPU 61% 单独判断算力或 I/O 的因果。

同机 CPU0 服务、CPU2–7 k6、2,048 VU、新 seed、10k 预热、固定 217,000 请求，256/2048 answers 三对交替共 1,302,000 请求零错误。旧版本中 2048 的 p99 中位数 392.8 ms，256 为 436.4 ms，但配对方向和 CPU 变化不一致；该 A/B 不足以选出可靠赢家；其后的正式数据给出了方向：89861f2 用 256 保持 290,000，8392fe2 同时改成 2,048 + FIFO 后只到 250,000（260k 探针 p99 2.73 s）。当前默认回到 256。CK_GATE=1024 的频繁检查点对照同样没有证明性能收益（候选三轮 p99 更差且出现 hold timeout）；检查点变更依据可复现的旧状态缺陷，不能宣称已改善正式尾延迟。需要新评测同时观察 queue/checkpoint 和真实 ring 容量日志。

参考设计：kensac 的密集范围读取、FIFO 答案预算与 jowin 的失败周期退避说明了“有界扫描、避免无进展重试”的方向；本实现按每 pass 一次提交的事务边界、SQLite 快照和单所有者线程结构适配。未恢复任何 Rule 5 禁止的表副本。

## 本地验证与数字

以下负载数据来自 Rule 5 整改前的本地实验。Ubuntu 24.04 容器使用 g++ 13.3、liburing 2.5、内核 6.18 和 8 vCPU，k6 和服务器共用机器，测试使用 seed 数据库。历史数据对应当时配置；整改后的正式结果和当前局部对照见“无缓存版本的瓶颈复核”。

- `test/test.sh`：**42/42**。
- 跨两次写入的请求、一次写入的两个流水线请求、body 分两段到达的 POST：全部正确回答。
- `bench/load.js` 在 **8,000 VUs**（30 s 爬坡，45 s 保持）：**0.00 % 失败请求**，p95 3.17 ms，p99 3.92 ms。
- 10 万条 keep-alive 长连接、每 3 秒一次 `GET /feed`（约 30k req/s）：**0 错误、0 断连**。
- 单核无思考时间循环 `GET /feed`（1,024 连接）：约 35k req/s；`perf` 显示约一半 CPU 在内核 TCP/io_uring 路径。
- **混合负载 A/B**（`bench/load.js` 的请求比例、去掉 think time，8,000 VUs × 40 s，服务器钉在 0 号核、k6 用 1–7 号核；两次交替测，数字是同一次机器状态下的对照）：改动前 6.8k req/s、p95 1.78 s、COMMIT 占循环 38–58 %、单次 COMMIT 最大 20–74 ms；改动后 **9.0k req/s、p95 1.47 s、COMMIT 占 4–8 %、最大 1–11 ms**，`enobufs=0`（接收缓冲不再耗尽）、`gated=0`（仅表示统计的轮首没有观察到 held，不能证明从未挂写）。这台容器的磁盘和宿主机是共享的，绝对值不可与基准机比较，只能同机对照。
- `STATS=1` 会每秒打印一次分项：`pass/s`、`enobufs`、`gated`、wait/drain/read/commit 各自占比与 **COMMIT 最大值/超 5 ms 次数**，以及 `commits/s`、`walframes/s`（影子帧计数）。`gated=a/b` 是轮首观察到 held 的 pass 数/总 pass 数，不是 hold 次数、超时率或时间占比。


### 回归检查

运行 `python3 tests/run.py`（需先 `bash build.sh` 下载 SQLite；使用仓库根目录的 seed）。测试在临时目录复制数据库，不改 seed：

- 从真实源码抽取 CkState、worker 与 dispatcher 后，用 stub 强制 DONE 提前发布，验证 nice 19/10/继承值、100 次重复 kick 不重复派发、最大同时执行数 1、正常退出。此测试验证调度与所有权，不验证 SSD 吞吐。

## 运行

```bash
sudo bash install.sh
bash build.sh
SQLITE_PATH=/path/to/feed.db JWT_SECRET=twelve-dollar-challenge HOST=0.0.0.0 PORT=80 bash start.sh
```

A/B 用的环境变量（都有默认值，不设就是上面的行为）：`ANSWERS=` 每 pass 答案上限（默认 256）、
`READY_FIFO=1` 切到严格 FIFO（默认 LIFO + 8 s 老化）、`COMMIT_WINDOW_MS=` 写准入窗口毫秒（默认 0，
即每 pass 提交；20 是 8392fe2 的旧行为）、`ZC=1` 启用零拷贝发送（默认普通 send）、`RCVBUF=` 接收缓冲上限、
`TCP_MEM_GOVERNOR=0` 关掉 PSI 治理、`WAL_COALESCE=0` 关掉 WAL 写合并 VFS、`NO_TABLE=1` 让 feed 走回索引路径、`STATS=1` 打分项统计。

## 30万以上 p99 的诊断与本地发送对照

ready 队列默认 LIFO + 8 s 老化、256 answers/pass，写事务每 pass 提交；常规 checkpoint 不挂写，近界小尾段才允许受控 hold。343346c 恢复这些调度与写准入参数后官方保持达到 295,000；8392fe2 的 FIFO + 2,048 + 20 ms 窗口组合为 250,000。多项同时变化，不能将差值归因于其中单项；当前算法候选仍需官方保持验证。

`STATS=1` 每秒输出调度与存储诊断行（默认不输出）：

- `queue: ready=N oldest_ms=T held=H pending_commit=P`：用户态 ready 引用数、队尾引用年龄、挂写引用数、采样时待发布批次引用数（采样在 commit/release 后，通常为 0，不能据此判断提交前峰值）；引用可能含尚未清理的过期 generation，年龄不是端到端请求延迟。
- `checkpoint: state=S frames=F held=H force=C force_max_ms=M tail_incomplete=I hold_timeouts=T`：状态 0/1/2/3/4 = IDLE/BULK/BULK_DONE/TAIL/TAIL_DONE；frames 是可清零的调度估计，不是磁盘 WAL 大小。force 次数/最大耗时自启动累计，tail_incomplete 包含部分拷回和出错，hold_timeouts 只在超时实际打开闸门时增加。字段独立读取，不是原子一致的全状态快照。

- `checkpoint_io:`：BULK/TAIL 的累计调用数、错误数、最长执行时间与最大剩余帧数；各最大值不一定来自同一次调用。后台 PASSIVE 没有执行期限，250 ms 只约束写准入暂停。
- `memory:`：cgroup 用量/上限、socket 内存、PSI 与接收缓冲治理采样；不是进程 RSS 或分配器统计。无限制或不可用的上限不能当成 0 字节配额。

force 目前仅请求后台 BULK，不在事件循环同步执行 checkpoint。错误、部分完成或无效计数保留帧估计并退避；该机制不提供持续慢盘下的硬 WAL 上限。主统计行的 `wait` 区间还包含早期边界推进、held 恢复和队列检查，不能直接解释为磁盘等待。ready 年龄也不是请求端到端时延。

发送对照使用同一默认 release 二进制，仅切 `ZC=0/1`；服务器固定 CPU0、k6 CPU2–7，128/2048 VU 各 feed/mixed 各三轮交替，每轮新 seed、预热 10,000 次，正式 feed 200k/300k 请求、mixed 217k/325.5k 请求。24 轮请求与状态检查零失败。它验证内核发送成本与本地积压方向，不能代替评测机 300k/310k+ 五分钟保持。

## 重构后的三方实测（本地，不是榜单评分）

同机 CPU0 服务、CPU2–7 k6，2048 VU；每轮全新 seed、10k 迭代预热，feed 150k 请求、mixed 217k 请求。重构前 c752e4d、新架构、Rust kensac 6d6ec94 各三轮交替，共 3,303,000 个测量请求，HTTP 失败率为 0，响应检查全部通过。三者使用各自默认 release（C++ 默认 PGO）。表中为三轮中位数：

|负载/指标|重构前|新架构|Rust 榜首|
|---|---:|---:|---:|
|feed CPU µs/请求|32.07|30.20|47.67|
|feed p99 ms|302.49|254.77|335.21|
|mixed CPU µs/请求|37.33|39.68|45.30|
|mixed p99 ms|417.94|434.88|455.41|
|mixed 进程峰值 RSS KiB|50,440|44,764|73,024|

新架构相对 Rust 的 CPU 在两种负载三轮均更低；相对重构前 CPU/p99 逐轮方向不一致，mixed 中位数反而略差，不能宣称整体性能胜利。本机 k6/loopback 与主机负载漂移限制结论，进程 RSS 不含内核 socket/cgroup 内存。不能据此换算 31 万连接五分钟保持分数。重构的确定性收益是请求唯一所有权、单一预算、pass 内脏事务边界和三阶段响应缓冲的清晰隔离；性能取舍保留实际数字供复测。


### 1 vCPU / 2 GB：响应容量与空闲保留

连接结构实测为 64 B；30 万个已初始化连接的结构本身约 18.3 MiB，不能把内核 socket、provided buffers、槽位预分配和响应容量混为一谈。本轮不修改 ring 的 eager ramp 策略、不更改队列/提交屏障、不引入跨请求数据缓存。

- feed 预留从 `6 * text_len` 改为 SIMD 扫描得到的实际转义字节数，仍保留每个整数 20 B 与 JSON 字面量的安全上界。UTF-8 非控制字节不需六倍展开；扫描复用与写出相同的控制字符/引号/反斜杠 SIMD 掩码。时间戳仍按 raw 写出，将它计入 escaped_size 只是保守多留，不会不足。代价是每个 feed 多读一次文本；是否减少 CPU 需看实际对照。
- 空闲响应池同时限制 4096 项、单项 64 KiB 与总容量 **16 MiB**。take 扣 capacity，give 在限额内归还、否则释放；保留 256 个预热和空池时继续分配的行为。16 MiB 是此轮候选预算，不是最优值。它约束的是空闲 payload，不能约束在途响应/输入积压/allocator RSS；释放也不保证立即归还物理页。
- 原先 `reserve(8192)` 的几何增长实际 cap=9713 B。原池能保留的增长阶梯最大项为 49688 B，4096 项约 194.1 MiB。本轮字节预算避免峰值后继续持有这一量级的空闲块，代价是超预算的下一次突发需要重新分配。
- 新回归覆盖所有 256 种字节、随机长度/SIMD 尾部的转义长度与实际输出一致，以及池预算、超额释放、预热、连续借还计数和数量限制。


独立分配微基准（相同真实 Cur、20 行，每行 timestamp 24 B / author 10 B）：200 ASCII body 的实际 HTTP 6104 B，cap **33083→9713 B**；300 ASCII 为 49688→9713；500 ASCII 为 74596→14633；500 个四字节 Unicode 字符为 252065→49688。输出字节一致。4096 个同时借出的 200 ASCII feed，活跃 cap 合计 **135507968→39784448 B（−70.64%）**，预热后 realloc 调用 **7936→3840**；全部归还后 idle **135507968→16774351 B**。这些是 capacity/调用次数，不是 RSS 或真实复制字节。独立 RLIMIT_AS=128 MiB 子进程旧版在3584+个响应后 OOM，新版完成4096；不是整台2GB主机压测。cgroup只读，未把地址空间限制当成物理内存限制。

HTTP 对照：9fe8bd3 vs 本候选，两边默认 PGO；服务固定 CPU0，k6 CPU2–7，2048 VU，每轮新 seed、10k预热，feed150k / mixed217k 请求，各三对交替。第三对 feed 与误启动的回归编译短暂重叠，废弃后整对重跑。最终2202000请求、0 HTTP错误/检查失败。中位数旧→新：

| 负载 | CPU µs/req | p99 ms | 峰值进程 RSS KiB |
|---|---:|---:|---:|
| feed | 44.80 → 54.07 | 436.96 → 494.07 | 34900 → 32688 |
| mixed | 43.73 → 42.81 | 441.00 → 464.44 | 45104 → 43080 |

feed 前两对 CPU/p99 回退，重跑第三对相反；mixed CPU三对更低，但p99两对更高。不能宣称吞吐或p99改善。无分配 JSON 微基准（相同O3/march=native、CLOCK_THREAD_CPUTIME_ID）显示额外扫描常见ASCII feed前两对约增加0.4–0.5µs；长Unicode文本也有开销，第三对主机漂移明显。本轮选择保留这项**响应容量与峰值后空闲保留的取舍**，不能以容量缩减推算正式31万得分。进程RSS不含内核socket/cgroup内存；本机没有可写cgroup，未伪称完成1vCPU/2GB整机压力验证。


## 343346c 基线后的算法优化候选

保留 256 answers/pass、LIFO+老化、每 pass 提交、250 ms hold、4,096 帧 checkpoint gate 和 32 MiB 软水位。此候选尚无官方容量结果，不能据此承诺 310,000。

- **页内连续点赞段搜索。** `likes_post_id_idx` 按 `post_id` 升序，同值连续。叶页从游标当前位置开始，用指数搜索定位同值段边界，再二分精确定位末端，按位置差累加；内部页仍逐个 separator 计数，跨页仍由 SQLite 推进游标。长度 k 的连续段从逐条 O(k) 解码变为 O(log k)，短段可能有额外比较；下一段首值复用本次边界探测结果。格式不支持时保持回退，SQLite 错误直接传播，计数溢出保持检查。没有跨请求数据缓存。
- **逆序关闭游标。** SQLite 将新游标插到链表头，按创建顺序的逆序关闭，避免线性寻找前驱。旧版固定 36 个游标时，本层前驱遍历可从 630 次降至 0 次；当前只关闭实际打开的游标；存在其他交错游标时仍可能有额外遍历。事务、查询和提交语义不变。
- **恢复后的等待。** held 恢复产生本轮响应时，等待分支使用零超时内核入口，避免在 COMMIT 前再等 50 µs/1 ms。判断基于本轮尚未 release 的响应批，下一空轮不会因此持续忙转。没有增加提交次数或提前发送未提交的响应。

验证使用独立 SQL `count(*)` 对照，覆盖空段、1/2/3/7/8/9/511/4097 条连续点赞、跨页、稀疏 ID、写入和事务重开；完整 tests/run.py、PGO 两阶段构建、最终二进制 42/42 符合性检查与真实 socket 回归均通过。数学复杂度只说明局部工作减少，不保证整体分数提升。

### 持续负载与编译期计算的追加优化

- **提前释放旧读快照。** pass 开始时若 checkpoint 已请求边界，先执行已有 commit/flush 协议并 kick，再恢复 held/读取；末尾检查仍保留。避免 DONE 在上一轮边界检查之后到达时，再用一整轮请求延长旧快照寿命。不增加脏事务的提交次数，不将后台 PASSIVE 移到主线程。worker 退出与 DONE 发布间的所有权屏障仍保留，因此提前握手是机会性推进，不是实时期限。
- **作者游标按需打开。** 每事务只先建 4 个基础游标，批量作者查询才逐步建立所需游标，并保留至事务结束。无 feed 的事务从 36 个降至 4 个；含 20 条 feed 的事务最多需 24 个，少建/关 12 个。若请求显式需要更多，仍支持 32 个作者游标。按 SQLite 的链表遍历实现估算，36 游标建立的本层前驱检查为 630 次，24 个约 276 次，4 个约 6 次；实际时间还取决于 SQLite 内部条件。游标仍由 SQLite 读取，没有应用数据缓存。
- **空 held 快速路径。** 空队列不进入计时恢复循环，避免默认每写准入轮的两次时钟查询；非空队列保持 4,096 次/1 ms 的原切片。
- **constexpr 转义长度表。** 原 256 字节布尔表改为编译期生成 0/1/5 额外字节表；SIMD 掩码后的长度计数和标量尾部直接查表，替代多字符比较。保留已有 AVX2/SSE2 转义扫描，不增加 CPU 指令集要求。此项针对 JSON 容量计算，不解决 fsync 或挂写等待。

估算口径：28,011 req/s × 0.17/2.17 ≈ 2,194 次写/s，250 ms 挂写约积累 549 个写请求（仅均匀到达近似，不含突发和调度反馈）。因此先缩短旧快照到 checkpoint 握手间隔、减少事务固定成本，再考虑 SIMD 微优化。队列等待会在利用率接近 1 时非线性增加，但这些局部成本减少无法直接换算为官方用户分数。

## 历史验证：单帖点赞按页批量计数

针对无缓存单帖路径的具体开销，复用 Rust kensac `td_count_likes` 与本实现 feed 已有的页内计数方式。每请求仍从 SQLite 读取并计算，不构建直方图、表副本或跨请求缓存。按页计数不额外分配与点赞数成比例的数组，不延长页面生命周期；已有 16 MiB 空闲响应池预算与精确 JSON 容量保留。它减少执行开销，但不能据此声称解决整机 2 GB 内存压力。

隔离 O3/LTO、相同宏/编译选项，固定 CPU，四轮 ABBA，每个计数桶/事务模式/版本八个样本，每样本 20,000 次计数，SQL 独立核对。每 256 次读重新提交/开启事务的 CPU 中位数如下（ns/count）：

|点赞数|旧逐项|新页扫描|耗时变化|
|---:|---:|---:|---:|
|0|125.66|131.26|+4.5%（约6 ns）|
|4|198.97|154.02|−22.6%|
|64|1265.96|563.90|−55.5%|
|512|8793.00|3853.34|−56.2%|
|4096|68843.80|29572.26|−57.0%|

连续热事务也呈同方向：4 赞约降低21%，64赞约50%，512/4096赞约60%；0赞增加约15 ns。结果是计数函数局部成本，不包含HTTP/JWT/网络。高赞加速不能当作官方负载长保持退化的证明：官方用户从当时最新20帖中取样并不断新增帖子，点赞数未必随运行时间持续上升。

正确性核对覆盖0/4/64/512/4096赞、整数serial宽度、空/缺失ID、dense/sparse批量、插入及重复插入后立即读、提交重开事务、扫描中途回退与饱和计数回退。常规回归用独立SQL真值对照单帖与批量结果，避免两条共享页扫描路径互相证明。

此前尝试的BULK额外预同步在已完成五分钟测试中没有实际调用，未作为有效优化保留；实验补丁/日志在提交目录外保存。剩余长矩阵按用户要求中止。本轮未调整checkpoint阈值或TCP参数，不用参数变更掩盖读路径结果。


短程 HTTP 对照使用备份 bed6d01、新页扫描默认 PGO、原版 Rust kensac 6d6ec94：服务器 CPU0、k6 CPU2–7、128 VU，每版本每负载两轮反序，新 seed、3,000 次预热。随机单帖每轮 50,000 请求；混合每轮 65,100 请求；12 轮共 690,600 请求全部通过检查、无 HTTP 错误。两轮中位如下：

|负载/指标|bed6d01 备份|页扫描新版|Rust kensac|
|---|---:|---:|---:|
|随机单帖 CPU µs/request|32.00|28.00|31.10|
|随机单帖 p99 ms|38.30|34.95|36.55|
|混合 CPU µs/request|25.58|23.27|30.65|
|混合 p99 ms|39.53|34.15|53.82|

新版相对备份随机单帖 CPU 两轮降低16.0%/8.9%，混合两轮降低8.2%/9.7%；短程结果支持保留该改动，但进程CPU的系统态变化也包含宿主机噪声，不能全部归因于计数函数。随机单帖峰值RSS两版均约97 MiB，混合约40 MiB，无明确内存收益；Rust约122/66 MiB。此对照没有复现官方28万连接五分钟退化，不代表达成31万或解决整机内存墙。局部计数微基准才是本轮算法收益的直接证据。

### 历史近界 hold 验证（旧参数，本地，非官方容量结果）

PGO 构建、tests/run.py 全套与 42/42 HTTP conformance 通过。2048 VU、180 秒 mixed 稳定性运行显式设 CK_LIMIT_MB=16 / CK_HOLD_MS=150，以低水位主动覆盖新路径：1,652,757 请求，0 HTTP 错误，全部响应检查通过；9 次 hold 与 9 次 hook 观测帧号下降，0 hold 超时、0 tail incomplete。采样最大逻辑帧号 16,494，文件高水位 65.8 MiB；常规 bulk 闸门仍为 16,384，所以 16 MiB 软水位不会在 bulk 闸门之前触发拷贝。该运行与独立探针/回归有并发，不用于吞吐或尾延迟收益比较。

512 MiB / 150 ms 是保护性候选，不是本机或官方机器已测出的拐点；本机内存、存储、连接数与 1 vCPU / 2 GB 官方环境不同。故障注入只验证期限和回绕机制，不能据此认定性能最优。

同设置禁用 hold 的单轮对照：1,635,184 请求、0 错误、全部检查通过，5 次 hook 观测回绕，文件高水位 205.9 MiB；启用时为 9 次和 65.8 MiB。这支持近界暂停能够促进回绕的机制解释，但两轮后台探针/编译干扰不同，不能把 p99 503.29→480.98 ms 或吞吐差当作已验证收益，也不能从这两轮确定最佳软水位。

极端隔离探针连续读写时，bulk 回来后的实时尾段可超过 2,000 帧，此时不启动 hold；人为制造可暂停窗口并注入 180 ms TAIL 延迟后，50/150/250 ms 暂停均能按期限恢复，但该饱和场景没有观测到回绕；无延迟的 150 ms 案例也超时。该结果验证放行路径，并说明该策略无法在任意饱和/慢盘条件下保证回绕。它没有给出可信的性能拐点，故不以故障注入数据调整默认值。
