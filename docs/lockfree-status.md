# Lock-free 优化状态（持续更新）

> 维护规则：每完成一项收敛/迁移/benchmark，更新本表。
> 最后更新：2026-12-15（复杂度收敛后）

## 1. 当前架构

```text
Graph-owned EdgeQueue（serial / inline / per-stage，默认）
  ├── SPSC ring（block / drop-newest）
  └── LatestSlot（drop-oldest）
  └── 可选 TimedItem 统计（queue.edgeStats=true）

node-owned 路径（queue.owner=node，pool 默认）
  └── mutex + deque（legacy 兼容）
```

- Graph-owned 已成为 serial/inline/per-stage 的**默认主路径**；
- node 路径只保留 mutex 后端，用于 pool 与兼容旧 API；
- `queue.backend` / Auto / per-node backend 已移除；
- plain/timed 双队列已移除，统一 TimedItem；
- BufferPool 回退为 mutex 池；
- MPMC ring 作为独立原语保留，但不再进入默认运行时路径。

## 2. 已完成

| 项 | 状态 | 说明 |
| --- | --- | --- |
| SPSC RingBuffer | ✅ | Graph 边队列；C++17 wait-free |
| LatestSlot | ✅ | Graph drop-oldest 边语义 |
| MPMC RingBuffer | ✅ | 原语保留；benchmark/测试；不走默认路径 |
| Graph-owned EdgeQueue | ✅ | 默认主路径；serial/inline/per-stage |
| GraphEdgeQueue<T> 抽象 | ✅ | ring/latest、hasSpace/size/hasNew/push/pop 统一 |
| processFrame/produceFrame | ✅ | 节点直连，绕过节点内部队列 |
| Clock seqlock | ✅ | nowUs 无 mutex，整数定点 rate |
| Graph-owned source/EOS | ✅ | source、external push/pull、fanout、multi-input、EOS |
| Graph-owned audio | ✅ | audio source/gain/passthrough、A/V 源、EOS |
| fanout 隔离 | ✅ | 默认 clone；`queue.shareFanout` 只读零拷贝 opt-in |
| edgeStats | ✅ | 内部/外部边统计与延迟；默认关闭 |
| per-node policy/capacity | ✅ | encoder block、display latest |
| per-stage 修复 | ✅ | 输出满时仍 transfer；wake generation 消除 lost wakeup |
| BufferPool | ✅ | 回退简单 mutex 池；移除 MPMC 指针环/TLS/短重试 |
| 复杂度收敛 | ✅ | 移除 Auto、node 多后端、per-node backend、plain/timed 双轨 |

## 3. Benchmark 摘要

- Graph-owned 简单链：Graph **6.5–7.8M frames/s** vs node-mutex **2.1–2.3M**（**3.1–3.4×**）；
- Graph-owned 1→2 fanout：Graph + `shareFanout` **5.4M source-frames/s**，
  node-mutex约 **2.2k**（主要成本是深拷贝）；
- Graph per-stage screen：**58fps** 量级，与 node per-stage 持平；
- LatestSlot 1P1C：**82.8 vs 43.9 Mops/s**；单线程 **11.1 vs 11.7ns**；
- 节点直连：push/process/pull **26.4ns** vs processFrame **5.9ns**；
- BufferPool 单线程 acquire/release：**79.4ns**（mutex，已回退）；
- BufferPool 8 线程 4M ops：**约 3.4 Mops/s，allocations=8**；
- MPMC 4P4C：mutex **10.0 Mops/s** vs mpmc **6.6 Mops/s**；
  仅 4P1C 略优，因此不进入默认路径。

## 4. 当前限制

- `queue.owner=graph` 支持 serial/inline/per-stage；`pool` 使用 node mutex 路径；
- node 路径只有 mutex 后端；
- Graph 外部 producer/consumer 需单线程（SPSC/Latest）；
- MPMC 原语保留但运行时无默认消费者；
- 控制面仍使用 mutex；目标是数据面无锁，不是全进程零锁。

## 5. 相关文档

- [lockfree-architecture.md](lockfree-architecture.md)
- [lockfree-design-review.md](lockfree-design-review.md)
- [lockfree-retrospective.md](lockfree-retrospective.md)
- [runtime-policy.md](runtime-policy.md)
- [benchmarks/2026-12-14-lockfree-phase1.md](benchmarks/2026-12-14-lockfree-phase1.md)
