# Lock-free 优化状态（持续更新）

> 维护规则：每完成一项迁移/benchmark，更新本表；区分「已优化」「进行中」「待优化」。
> 最后更新：2026-12-14

## 1. 已完成

| 项 | 状态 | 说明 |
| --- | --- | --- |
| SPSC RingBuffer | ✅ | `spsc_ring`，C++17 wait-free，cache-line 分离 |
| EdgeQueue 原语 | ✅ | SPSC + block/drop-newest + dropped 统计 |
| LatestSlot | ✅ | 三缓冲最新值，直播 drop-oldest 语义 |
| MPMC RingBuffer | ✅ | Vyukov sequence cell，多生产者/消费者 |
| 节点队列后端 | ✅ | mutex / spsc / latest / mpmc，可 per-node 覆盖 |
| processFrame/produceFrame | ✅ | 节点直连，绕过内部队列 |
| Clock seqlock | ✅ | nowUs 无 mutex，整数定点 rate |
| Graph-owned EdgeQueue 第一版 | ✅ | serial/inline/per-stage、video、source、external push/pull、fanout、multi-input、EOS |
| Graph-owned source/EOS | ✅ | video.source 与 screen source 可直接产帧到边队列；源结束+边排空后 EOS |
| Graph-owned per-stage | ✅ | screen 链 58fps，与 node per-stage 持平 |
| Graph-owned 边级策略 | ✅ | 下游节点 block/latest/drop-newest 独立生效 |
| Graph-owned plain 快路径 | ✅ | edgeStats=false 使用 VideoPtr/AudioPtr 队列，无时间戳包装 |
| fanout 隔离 | ✅ | 默认 clone 分支；`queue.shareFanout` 只读零拷贝 opt-in |
| Graph-owned audio | ✅ | audio source/gain/passthrough 边队列、A/V 源、EOS |
| 边级统计 | ✅ | `edgeStats=true` 时记录内部/外部边计数与延迟；默认关闭零开销 |
| BufferPool 空闲环 | ✅ | 每类 MPMC 指针环，release 无池锁，统计原子化 |
| per-stage 修复 | ✅ | 输出满时仍 transfer；wake generation 消除 lost wakeup |

## 2. Benchmark 摘要

- SPSC vs mutex 1P1C：uint64 **330.8 vs 13.4 Mops/s**；shared_ptr **28.6 vs 9.6 Mops/s**；
- 3 节点 Graph：serial **4.88M vs 2.10M frames/s（2.33×）**；per-stage **3.49M vs 1.62M（2.15×）**；
- 节点直连：push/process/pull **26.4 ns** vs processFrame **5.9 ns（4.51×）**；
- Graph-owned 简单链：**约 1.4–1.5×**（批次 + 末尾分支 move + edgeStats 关闭 + plain 队列）；
- MPMC 基准矩阵：仅 4P1C 略优（10.5 vs 9.4 Mops/s）；2P/4P2C/4P4C mutex 更快；
- BufferPool acquire/release：**79.4ns → 42.9ns**（单线程 bench）；
- BufferPool 8 线程并发 4M ops：旧池约 **3.43 Mops/s**，新池约 **4.02 Mops/s**；新池 MPMC 空闲环在并发下仍有少量误判分配；
- LatestSlot：单线程 publish+take **11.1ns vs mutex 11.7ns**；1P1C **82.8 vs 43.9 Mops/s**；
- Graph-owned latest 分支：20 万次 push，a->b 边 dropped **171k**，latest 输出 dropped **24k**；
- Graph-owned 1→2 fanout：node-spsc 约 **2.5k–2.8k source-frames/s**（fanout 深拷贝 **0.077ms/帧** 是主要成本，不是队列锁），Graph-owned + `shareFanout` **5.1M–5.2M**；
- MPMC 4P4C：mutex **10.0 Mops/s** vs mpmc **6.6 Mops/s**（高竞争下 MPMC 不占优）；
- Graph-owned screen source：修复 source pacing（用 produce 开始时间而非结束时间）后，
  per-stage screen **57.8–58.2 fps**，与 node per-stage **58.1 fps** 持平。

## 3. 进行中

| 项 | 目标 |
| --- | --- |


## 4. 待优化

| 项 | 问题 | 优先级 |
| --- | --- | --- |
| LatestSlot benchmark | 直播 drop 率/延迟未量化 | P1 |

| processFrame 批量 | 每帧函数调用/统计开销 | P2 |
| 无锁外部库 | CUDA/NVENC/X11/FFmpeg 内部锁不可消除 | 不做 |

## 5. 当前限制

- Graph-owned 第一版：`serial/inline/per-stage`、video/audio、source、external push/pull、fanout、multi-input、EOS；
- 默认 `queue.backend=auto`：单输入 SPSC（drop-oldest 用 latest），多输入 Mutex；MPMC 仅显式；
- 默认 `queue.owner=node`，Graph-owned 为 opt-in；
- MPMC/Latest/SPSC 都是显式后端；
- 外部 producer/consumer 需单线程（SPSC/Latest）；
- 控制面仍允许 mutex；目标是数据面无锁，不是全进程零锁。

## 6. 相关文档

- [lockfree-architecture.md](lockfree-architecture.md)
- [runtime-policy.md](runtime-policy.md)
- [benchmarks/2026-12-14-lockfree-phase1.md](benchmarks/2026-12-14-lockfree-phase1.md)
- [lockfree-design-review.md](lockfree-design-review.md)
