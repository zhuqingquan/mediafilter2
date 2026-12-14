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
| per-stage 修复 | ✅ | 输出满时仍 transfer；wake generation 消除 lost wakeup |

## 2. Benchmark 摘要

- SPSC vs mutex 1P1C：uint64 **330.8 vs 13.4 Mops/s**；shared_ptr **28.6 vs 9.6 Mops/s**；
- 3 节点 Graph：serial **4.88M vs 2.10M frames/s（2.33×）**；per-stage **3.49M vs 1.62M（2.15×）**；
- 节点直连：push/process/pull **26.4 ns** vs processFrame **5.9 ns（4.51×）**；
- Graph-owned 简单链：**0.94×**（没有性能优势，结构收益为主）；
- Graph-owned 1→2 fanout：node-spsc 约 **2.8k source-frames/s**（异常低，待查），Graph-owned **3.67M**；
- MPMC 4P4C：mutex **10.0 Mops/s** vs mpmc **6.6 Mops/s**（高竞争下 MPMC 不占优）；
- Graph-owned screen source：serial **36.5 fps**，per-stage **37 fps**；node per-stage
  约 **58 fps**。per-stage 功能已通，但仍有约 1.6× 差距；补了直接写边队列后的
  wake，但差距未消失，需要继续定位；
  下一步优先做 Graph-owned per-stage 性能分析。

## 3. 进行中

| 项 | 目标 |
| --- | --- |
| Graph-owned audio | 音频 EdgeQueue/A-V 边界 |
| 边级策略 | fanout 分支独立 block/latest/drop |
| 边级统计 | dropped/backpressure/latency |
| Graph-owned per-stage 性能 | source 链 36fps vs node 58fps，需要定位 |

## 4. 待优化

| 项 | 问题 | 优先级 |
| --- | --- | --- |
| Graph-owned per-stage 性能 | screen 链 Graph-owned 36fps vs node 58fps（功能已通） | P0 |
| Graph-owned audio | 音频边队列、A/V 边界 | P0 |
| BufferPool | 全局 mutex、ABA、每帧 acquire/release | P1 |
| LatestSlot benchmark | 直播 drop 率/延迟未量化 | P1 |
| node-spsc fanout 异常 | 共享输出队列 + fanout 吞吐异常低 | P1 |
| MPMC 默认策略 | 高竞争下慢于 mutex，不能全局默认 | P1 |
| 边级 EOS/drain | Graph-owned 停止/转码收尾 | P0 |
| processFrame 批量 | 每帧函数调用/统计开销 | P2 |
| 无锁外部库 | CUDA/NVENC/X11/FFmpeg 内部锁不可消除 | 不做 |

## 5. 当前限制

- Graph-owned 第一版：`serial/inline`、video、source、external push/pull、fanout、multi-input、EOS；
- 默认 `queue.owner=node`，Graph-owned 为 opt-in；
- MPMC/Latest/SPSC 都是显式后端；
- 外部 producer/consumer 需单线程（SPSC/Latest）；
- 控制面仍允许 mutex；目标是数据面无锁，不是全进程零锁。

## 6. 相关文档

- [lockfree-architecture.md](lockfree-architecture.md)
- [runtime-policy.md](runtime-policy.md)
- [benchmarks/2026-12-14-lockfree-phase1.md](benchmarks/2026-12-14-lockfree-phase1.md)
