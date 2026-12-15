# Lock-free 改造复盘

> 日期：2026-12-15
> 目标：回顾 mediafilter2 的 lock-free 改造过程，记录尝试、测试、失败点、
> 最终架构以及选择依据。

## 1. 起点与目标

最初目标是让音频/视频处理链在数据面尽量少锁，同时支持：

- JSON 图与动态建图；
- Host/Device 零拷贝 buffer；
- 采集 + NVENC + 显示/编码；
- Executor 线程所有权；
- 吞吐/实时/播放三种 runtime 模式；
- 源的背压与 EOS；
- 边级策略、fanout、多输入；
- 可观测性（drop/backpressure/latency）。

改造过程中逐步演化出两套数据面：

1. **node-owned 队列**：节点自己持有输入/输出队列；
2. **Graph-owned EdgeQueue**：Graph 持有每条边/外部端口队列，节点只提供
   `processFrame/produceFrame`。

最终选择是：**Graph-owned 作为 serial/inline/per-stage 主路径；
node-owned 只保留 mutex legacy，主要用于 pool 与旧 API。**

## 2. 尝试过的方案与结果

| 尝试 | 目的 | 结果 | 最终处理 |
| --- | --- | --- | --- |
| SPSC ring | 单生产者/单消费者热路径去锁 | 1P1C uint64 约 330 vs 13 Mops/s；shared_ptr 约 28.6 vs 9.6 Mops/s | **保留**，Graph 边队列使用 |
| LatestSlot | 直播 drop-oldest | 1P1C 约 82.8 vs 43.9 Mops/s；单线程 11.1 vs 11.7ns | **保留**，Graph drop-oldest 使用 |
| MPMC ring | 多生产者/fan-in | 仅 4P1C 略优（10.5 vs 9.4）；4P4C 为 mutex 10.9 vs mpmc 6.7 | **仅保留原语**，不进默认路径 |
| node multiple backends | 让节点也能选 SPSC/Latest/MPMC | 配置矩阵复杂，需同时维护两套数据面 | **移除** |
| Auto backend | 自动选 SPSC/Mutex/MPMC | 4+ 上游阈值来自微基准，不等价于真实 Graph | **移除** |
| per-node backend | 混合节点策略 | backend 组合多；真正需要的是 policy/capacity | **移除 backend，保留 policy/capacity** |
| processFrame/produceFrame | 节点直连，绕过内部队列 | push/process/pull 约 26.4ns vs 5.9ns | **保留**，Graph-owned 基础 |
| Graph-owned first version | Graph 持有边队列 | 初版简单链 0.83–0.94×，但边界语义正确 | **保留并优化** |
| batch + 末尾 move | 降低 Graph 每帧开销 | 简单链约 1.4–1.5×，后到 3.1–3.4×（对比 node-mutex） | **保留** |
| plain/timed 双队列 | 关闭 stats 时去掉时间戳包装 | 仅约 3–5% 差异，多一套正确性路径 | **移除 plain** |
| edgeStats 延迟统计 | 排障/丢帧观测 | 每帧 clock/直方图有成本 | **保留为 opt-in** |
| external 端口统计 | 观测 push/pull 边界 | 与内部边统一 | **保留** |
| BufferPool MPMC 指针环 | 池 release 去锁 | 单线程 42.9 vs 79.4ns；并发约 +17%，但 allocations 2000–2500 | **回退 mutex 池** |
| TLS class cache + short retry | 降低池分配抖动 | 仍有 transient 误判，复杂度高 | **随 BufferPool 回退移除** |

## 3. 发现并修复的正确性问题

lock-free 化不只是队列替换，真正的成本在语义正确性。过程中定位过：

1. **fanout 共享可变帧**：多个分支共享同一个 `MediaBuffer`，下游原地修改会破坏
   其他分支。默认改为除最后一条分支外 clone；只读分支可通过
   `queue.shareFanout=true` 显式共享。
2. **per-stage deadlock/高延迟**：输出队列满时 `stageReady()` 返回 false，
   导致 `transferNode()` 不运行；后来允许输出非空时仍执行 transfer。
3. **per-stage lost wakeup**：stage 完成/队列变化后没有可靠唤醒；增加
   wake generation/dirty 标志。
4. **source pacing**：最初用 `produce` 结束时间计算下一帧 deadline，阻塞采集
   （screen ~15ms）被叠加到帧间隔，只有约 37fps；改为 produce 开始时间后恢复
   约 58fps。
5. **source 与 driver 并发 produce**：Graph-owned 默认化后，serial driver
   对专有 source 又调用了一次 `produceFrame`，导致 `MF_ERR_BUSY` 和大量丢帧；
   修正为 driver 跳过 dedicated source，inline 才在 inline 线程驱动。
6. **multi-input 测试死锁**：测试一次 push 两帧、只 pull 一帧，填满 block 队列；
   修正为按输入交错推进。
7. **BufferPool ring maxFree/trim**：临时 MPMC 版本曾违反 maxFree 上限，
   重写 trim 后修复；最终池方案回退，避免继续维护。
8. **graph-owned 外部端口**：`edgeStatistics()` 补齐 `<external> -> node` 与
   `node -> <external>` 的 push/pop/drop/backpressure/latency。

## 4. 最终架构

```text
serial / inline / per-stage（默认）
  Graph-owned
    GraphEdgeQueue<T>
      ├── SPSC ring        block / drop-newest
      ├── LatestSlot       drop-oldest
      └── TimedItem        可选 edgeStats
    Graph 调用 processFrame / produceFrame
    source 由 Executor worker 驱动
    external push/pull 单生产者/单消费者

pool / queue.owner=node（legacy）
  Node-owned
    mutex + deque
    只保留 queue.policy / capacity

MPMC ring
  保留为独立原语/测试/benchmark，不进入默认运行时。
```

关键边界：

- **数据面无锁**限于 Graph-owned 的边队列；
- **控制面**仍使用 mutex（建图、启停、配置、池）；
- CUDA/NVENC/X11/FFmpeg 等外部库内部锁不在本项目的 lock-free 承诺范围内；
- `edgeStats` 是可选的观测路径，默认关闭；
- node 路径保留 mutex 是 **兼容/pool** 的选择，不是未完成的主路径。

## 5. 为什么最终不选“更多 lock-free”

### 5.1 吞吐收益不匹配复杂度

- MPMC 在多数配置输给 mutex；只有在 4P1C 微基准略优。把它放进 Auto 需要
  解释“4+ 上游”的隐藏规则，且真实负载未必复现。
- plain/timed 双队列只带来 3–5% 量级差异，却增加约 300 行和两套 EOS/count/
  stats 正确性路径。
- BufferPool MPMC + TLS 单线程从 79.4ns 降到 42.9ns，但并发只提升约 17%，
  且 allocations 从 8 涨到 2000–2500；对帧池不是当前主瓶颈。

### 5.2 两套数据面会持续复制 bug

node-owned 与 Graph-owned 各自实现入队、出队、丢弃、fanout、EOS、source、
wake、stats。每加一个策略就要双份实现，修一个 lost wakeup 也要检查两条路径。
最终把 Graph-owned 设为主路径，node 只保留 mutex 兼容层。

### 5.3 正确性边界优先于队列速度

fanout 默认 clone、LatestSlot drop-oldest 语义、source pacing、EOS/drain、
外部端口背压等，都是业务正确性问题。单纯为了“无锁”继续堆 backend，会放大
这些边界问题的测试和维护成本。

## 6. 最终测试与 benchmark

- CUDA+X11：**142/142**
- 关闭 CUDA：**132/132**
- ctest：100%

最终性能（收敛后）：

```text
Graph-owned 简单链:   6.5–7.8M frames/s
node-mutex:           2.1–2.3M frames/s
speedup:              3.1–3.4x

Graph-owned 1→2 fanout: ~5.6M source-frames/s（shareFanout）
node-mutex:             ~2k–7k source-frames/s（fanout 深拷贝主导）

LatestSlot 1P1C:        82.8 vs 43.9 Mops/s
BufferPool 单线程:       79.4ns / acquire+release
BufferPool 8 线程:       约 3.4 Mops/s，allocations=8
MPMC 4P4C:              mutex 10.9 vs mpmc 6.7 Mops/s
```

## 7. 如果未来再次引入 lock-free 池/MPMC

只有在满足明确条件时才值得重新打开：

1. **MPMC**：出现真正的外部多生产者 fan-in，或需要无锁 + 多消费者语义，
   且 benchmark 证明 mutex 是瓶颈；
2. **BufferPool**：profiling 证明池锁是主要瓶颈，且能完成固定槽位 + 索引环
   的完整生命周期设计，而不是保留 pointer ring + TLS + 重试的半成品；
3. **node 侧多 backend**：只有当 node path 必须独立支持低延迟且 Graph-owned
   无法覆盖时，才重新引入，并避免再次形成配置矩阵。

在此之前，保持当前两条原则：

- **Graph-owned 是主路径，node 是兼容层；**
- **SPSC + LatestSlot 足够，复杂特性以实测收益为准。**
