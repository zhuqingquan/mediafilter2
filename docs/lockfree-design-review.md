# Lock-free 实现复审：架构复杂度与过度设计判断

> 日期：2026-12-15
> 范围：PR 中引入的 SPSC/MPMC/LatestSlot、Graph-owned EdgeQueue、
> per-node queue backend、edgeStats、BufferPool MPMC 空闲环、Clock seqlock。
>
> **实施状态（2026-12-15）**：已按本复审收敛——Graph-owned 成为
> serial/inline/per-stage 默认路径；移除 `queue.backend/Auto`、per-node backend、
> 节点侧 SPSC/Latest/MPMC 后端、plain/timed 双队列；抽出 `GraphEdgeQueue<T>`；
> BufferPool 回退 mutex；测试 142/132。下文保留原始审查证据与判断。

## 1. 结论

**部分属于过度设计，但不是说 lock-free 方向错了。**

- **合理、应保留**：SPSC per-edge、LatestSlot 的 drop-oldest 语义、
  processFrame/emit 直连、Graph-owned 数据面、Clock seqlock；
- **复杂度偏高、需要收敛**：Node-owned 与 Graph-owned 两套调度/队列路径并存、
  Auto backend 的入度阈值、per-node backend 覆盖、plain/timed 双队列、
  edgeStats 分支渗透到热路径、BufferPool 的 MPMC 指针环；
- **目前的问题不是“无锁技术太复杂”，而是“同时支持了太多可选组合”。**

一句话：**我们现在不是缺少 lock-free 能力，而是缺少一条明确的主路径。**

## 2. 代码复杂度证据

当前规模：

```text
mediafilter_graph.cpp        2828 行
mediafilter.h                1021 行
executor.cpp                  626 行
lockfree headers              619 行
buffer_pool.cpp               234 行
tests                         149 cases（审查时；收敛后 142）

QueueBackend:: 引用             71 处
if (m_graphOwner) 分支          15 处
m_runtime.edgeStats 引用        32 处
*Plain 快路径字段/引用          67 处
```

这些数字本身不是罪证，但组合起来说明：

- 一个配置要经过：
  `owner × profile × backend × policy × per-node override × edgeStats × plain/timed × audio/video × source/external`；
- 同一个行为（入队、出队、丢弃、EOS、统计、fanout、poll/wake）在
  node 路径和 Graph 路径各实现一次；
- 很多分支是为“兼容/实验/优化”保留，而不是业务必须。

## 3. 每一项的收益/复杂度判断

| 项 | 实测/业务收益 | 复杂度 | 判断 |
| --- | --- | --- | --- |
| SPSC RingBuffer | Graph 2.3×；简单链 1.4–1.5× | 中 | **保留** |
| LatestSlot | 直播 drop-oldest 语义；1P1C 82.8 vs 43.9 Mops/s | 中 | **保留** |
| processFrame/emit | 节点直连，26.4ns → 5.9ns | 低 | **保留** |
| Graph-owned EdgeQueue | 边级策略、fanout 隔离、source/audio 支持 | 中高 | **收敛为主路径** |
| Clock seqlock | 源每帧读取无锁 | 低 | **保留** |
| MPMC | 仅 4P1C 略优于 mutex（10.5 vs 9.4）；其余更慢 | 中高 | **仅显式 fan-in** |
| Auto backend 阈值 | 内容纳 4+ 上游 MPMC 的启发式 | 中 | **建议移除** |
| per-node backend 覆盖 | 混合策略需求（encoder block/display latest） | 中高 | **保留 policy/capacity；backend 覆盖可收敛** |
| plain/timed 双队列 | 简单链约 1.4–1.5×；timed 约 1.38–1.45× | 高 | **建议只保留一种** |
| edgeStats（内部+external） | 排障/丢帧可观测 | 高（分支多） | **保留为可选观测层，但不进核心条件分支** |
| BufferPool MPMC 指针环 | 并发 4M ops 约 4.0 vs 3.4 Mops/s（+17%） | 高 | **需重新评估，当前收益不足以支撑复杂度** |
| MPMC Auto 4+ | 微基准只有 4P1C 占优 | 低中 | **删除自动阈值** |

## 4. 过度设计的具体表现

### 4.1 两套数据面并存

`queue.owner=node` 和 `queue.owner=graph`：

- node 路径保留内部队列、transfer、window；
- graph 路径使用 EdgeQueue、processFrame/emit、stageStep；
- 两套路径都要支持 video/audio、source、external、fanout、multi-input、EOS、
  latest、stats、per-node override；
- bug 也会双份出现：per-stage transfer、lost wakeup、source pacing 都在两条路径
  分别修过。

这不是 lock-free 必需的；是**迁移期同时维护新旧实现的成本**。

### 4.2 backend 配置矩阵

`auto/mutex/spsc/latest/mpmc` × `node/graph` × `block/drop-oldest/drop-newest`：

- `auto` 还有“单输入 SPSC、2–3 输入 mutex、4+ 输入 MPMC”的隐藏规则；
- 4+ 阈值来自一个 4P1C 微基准，未必代表真实 Graph 负载；
- 用户很难从配置推断最终队列类型；
- 测试需要覆盖组合，维护成本高。

**结论：Auto 不是业务语义，是性能启发式；不应放在核心架构里。**

### 4.3 plain/timed 双队列

为让 `edgeStats` 关闭时少 8 字节时间戳，维护了两套队列字段和两套 push/pop/
count/EOS 分支，代码增加约 300 行。实测简单链只带来约 1.4–1.5× 的同一量级
差异，并且大量 `*Plain` 分支提高了维护风险。

**结论：不应该用两套数据结构和两套正确性路径换 3–5% 的尾差。**

### 4.4 BufferPool MPMC 指针环

并发 benchmark：

```text
旧池（mutex）: ~3.4 Mops/s, allocations=8
新池（MPMC + TLS）: ~4.0 Mops/s, allocations=2000–2500
```

收益约 17%，但新池出现 transient 误判分配，需要额外重试逻辑和 TLS cache。
对于目前“帧池单次 40ns 级、不是主瓶颈”的场景，**复杂度/稳定性风险 > 收益**。
除非后续证明池锁是主要瓶颈，否则建议回退到简单 mutex 池，或整体重做为固定
槽位+索引环，而不是保留半成品。

### 4.5 edgeStats 分支

边级统计是排障能力，但当前：

- `edgeStats` 判断分布在 push/pop/space/count/backlog/EOS 多处；
- internal/external、video/audio 各一套；
- 关掉时也要经过条件分支；
- 打开时每帧 `steady_clock` + histogram 原子操作。

更合理的形态是：**统计作为 EdgeQueue 的可选 decorator/旁路**，
而不是让 Graph 的每条数据路径都感知 stats。

## 5. 建议的收敛目标

### 5.1 只保留一条主数据面

长期主路径：

```text
Graph
  └── EdgeQueue<T>（每条边）
        ├── SPSC FIFO（block/drop-newest）
        └── LatestSlot（drop-oldest）
  └── node.processFrame/emit
  └── 可选 MPMC 仅用于“外部多生产者”适配
```

- node-owned 队列只保留 mutex 兼容层，用于 standalone/旧 API；
- `pool` 暂留 node 路径，完成后再迁移；
- 不再给 edge 同时维护 node queue backend 的所有组合。

### 5.2 收敛 backend

建议：

- 删除 `QueueBackend::Auto` 的入度阈值；
- 主路径固定 **SPSC + Latest**；
- MPMC 只显式用于 multi-producer（Graph 外部输入/多生产适配）；
- per-node 只保留 `policy` / `capacity`，去掉 backend 覆盖；
- 迁移完成后删除 node 侧 `spsc/latest/mpmc` 后端。

### 5.3 收敛数据结构

- 去掉 plain/timed 两套队列，统一一种 `EdgeItem<T>`；
- 统计通过可选 decorator/采样层实现；
- 从 mediafilter_graph.cpp 抽出 `EdgeQueue<T,Policy>` 模板/类，
  用模板消除 video/audio 重复；
- 保留 SPSC/LatestSlot/MPMC 三个小而独立原语。

### 5.4 BufferPool 决策

二选一，不做中间态：

1. **回退 mutex 池**：代码简单、无 transient 分配，当前业务足够；
2. **彻底固定槽位 + 索引环**：需要重新设计 buffer 生命周期、池析构和
   in-use 槽位管理，并有明确 benchmark 证明池锁是瓶颈。

当前“MPMC 指针环 + TLS cache + 短重试”的形态应视为实验性，不应作为默认。

## 6. 迁移顺序（建议）

1. 冻结新 backend/新 branch；
2. 把 Graph-owned 设为 serial/inline/per-stage 主路径，node 路径仅兼容；
3. 删除 Auto 自动选择与 per-node backend，保留 per-node policy/capacity；
4. 删除 plain/timed 双队列，统一 EdgeItem；
5. 抽 `EdgeQueue<T>`，压缩 video/audio 重复；
6. 把 edgeStats 做旁路；
7. BufferPool 二选一；
8. 清理组合测试，保留语义/并发/回归测试。

## 7. 最终判断

- **Lock-free 数据面：值得保留。** SPSC/Clock/Latest/processFrame 直接带来
 吞吐或语义收益。
- **当前实现方式：偏过度设计。** 主要问题是把“迁移期兼容、实验后端、
  自动启发式、观测分支、两套队列表示”都放进了核心运行时。
- **建议：先收敛主路径，再谈继续优化。** 继续加特性会进一步放大维护成本，
  应优先删减和统一，而不是再加一个 lock-free 组件。
