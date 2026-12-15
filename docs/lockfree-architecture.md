# 无锁数据面架构设计（Lock-free Data Plane）

> 目标：在保持现有 Graph/Executor/RuntimePolicy 分层的前提下，把**帧数据路径**
> 从 mutex + condition_variable 改为有界无锁队列/无锁 RingBuffer。
>
> 本文先给结论和适用性判断，再给数据结构、拓扑改造、迁移步骤和验收标准。
> 架构复杂度/过度设计复审见
> [lockfree-design-review.md](lockfree-design-review.md)。
> 本文不主张“整个进程零锁”——OS、CUDA/NVENC、X11/EGL、FFmpeg 内部仍有锁，
> 也不应为了形式上的无锁牺牲正确性和可维护性。

## 1. 结论

### 1.1 应该做什么

- **每个 Graph 边一条 SPSC RingBuffer**，生产者/消费者各一个线程；
- 吞吐模式：有界 FIFO，满时阻塞/背压；
- 直播模式：`drop-oldest` 不能安全地在 SPSC FIFO 上实现，改用
  **LatestSlot / 三缓冲**（保留最新帧、丢弃旧帧）；
- 多上游 fan-in / 外部多线程 push：使用 **MPMC（Vyukov 序列槽）**，
  只放在确实需要的端口；
- Buffer pool 改为**固定槽位 + 索引空闲环**，避免指针 ABA；
- Clock、stats、EOS 状态改为原子/seqlock，控制面仍允许锁（clock 已落地）；
- 节点不再持有输入/输出队列，队列所有权上移到 Graph 的 Edge/Port。

### 1.2 不应该做什么

- 不要试图把 X11/EGL/CUDA/NVENC/FFmpeg/OS 全部无锁化；
- 不要把 `std::deque + mutex` 直接换成全局 MPMC 队列：会引入 CAS 竞争、
  动态分配和不确定性；
- 不要把 `drop-oldest` 塞进 SPSC FIFO：生产者不能安全地推进消费者拥有的
  head 指针；
- 不要直接依赖 DPDK/Folly/moodycamel 作为核心运行时依赖；
- 不要在 hot path 使用 `std::function`、`std::shared_ptr` 控制块分配、
  `new/malloc`、`condition_variable`。

## 2. 术语与目标

| 术语 | 本文含义 |
| --- | --- |
| wait-free | 每个操作有有限步上界；SPSC 快路径属于此类 |
| lock-free | 至少一个线程能前进；MPMC 使用 CAS，可能重试 |
| 无锁数据面 | 帧入队/出队/丢弃路径不获取 mutex，不使用每帧 cv |
| 控制面 | load/start/stop、拓扑变更、注册表、错误上报；允许 mutex |
| RingBuffer | 固定容量、预分配槽位的环形队列 |
| EdgeQueue | Graph 一条边上的 RingBuffer + 策略 + 统计 + EOS |
| LatestSlot | 只保留最新值的无锁槽位，用于直播丢旧帧 |

“无锁”不代表“零原子操作”。SPSC 使用 acquire/release 原子索引；MPMC 使用
CAS；等待/休眠使用 futex/eventfd，而不是每帧 mutex。

## 3. 当前锁热点盘点

| 位置 | 锁 | 路径 | 处理 |
| --- | --- | --- | --- |
| `mediafilter` 输入/输出队列 | mutex + deque | 每帧 push/process/pull | **移除**，改为 EdgeQueue |
| `MediaBufferPool` | mutex | 每帧 acquire/release | **改索引空闲环/线程缓存** |
| `AsyncFrameBuffer` | mutex + cv | 最新帧覆盖/等待 | **改 LatestSlot + eventfd** |
| `media_clock` | mutex | 每次源 produce | **改 seqlock/原子** |
| Graph `m_stateMutex` | mutex | EOS 检查 | 改原子状态；控制面保留 |
| Graph `m_mutex/m_cv` | mutex + cv | 唤醒/停止 | 改 eventfd；控制面保留 |
| Executor pool work | mutex + cv | 任务调度 | 改 MPSC work ring；per-stage 可避开 |
| `filter_registry` | mutex | 建图/查找 | 控制面，保留 |
| `capture_exclusion` | mutex | 建窗口/截屏查询 | 控制面，保留或读多写少优化 |
| `texture_ref` | mutex | GL 纹理生命周期 | 控制面/低频，保留 |
| NVENC error | mutex | 错误路径 | 保留 |
| CUDA/X11/EGL/FFmpeg | 内部锁 | 调用期间 | 无法移除；不要持我们的锁调用 |

结论：**节点队列、buffer pool、latest frame、clock** 是热路径；其余主要是
控制面或低频路径。

## 4. 业界实现调研

| 实现 | 类型 | 优点 | 局限 | 适用判断 |
| --- | --- | --- | --- | --- |
| [rigtorp/SPSCQueue](https://github.com/rigtorp/SPSCQueue) | SPSC 有界 | 单头文件、MIT、wait-free、cache-line 优化、benchmark 领先 | 当前 HEAD 要求 C++20；需固定/移植；无 drop-oldest | **最适合 Edge/audio SPSC**；C++17 需移植或固定旧版 |
| [Folly ProducerConsumerQueue](https://github.com/facebook/folly/blob/main/folly/ProducerConsumerQueue.h) | SPSC 有界 | Facebook 生产验证、wait-free、cache-line、power-of-two | 依赖 Folly；无 drop/批量策略 | 借鉴实现，不作为依赖 |
| [Folly MPMCQueue](https://github.com/facebook/folly/blob/main/folly/MPMCQueue.h) | MPMC 有界 | 生产验证、lock-free、bounded | 依赖 Folly；复杂 | fan-in 可借鉴，不直接依赖 |
| [Vyukov bounded MPMC](https://www.1024cores.net/home/lock-free-algorithms/queues/bounded-mpmc-queue) | MPMC 有界 | 序列槽算法、无 ABA、实现小、工业界广泛引用 | lock-free 非 wait-free；需严谨内存序/测试 | **多上游/external push 首选算法** |
| [moodycamel::ConcurrentQueue](https://github.com/cameron314/concurrentqueue) | MPMC 通用 | 成熟、benchmark 强、bulk、无固定容量 | 动态 block/分配、非固定有界、非 RT 确定性 | 控制面可用；**不适合帧 hot path** |
| [DPDK rte_ring](https://doc.dpdk.org/guides/prog_guide/ring_lib.html) | MP/MC 有界 | 极高吞吐、bulk、生产级 | 依赖 EAL/hugepage/驱动生态；过重 | 借鉴 cached head/tail/bulk，不引入 |
| [Boost.Lockfree](https://www.boost.org/doc/libs/latest/doc/html/lockfree.html) | SPSC/MPMC | 标准库风格、成熟 | 依赖 Boost；无 drop/bulk 策略 | 不引入，作为对照 |
| Linux kfifo | SPSC（内核） | 内核长期验证、简洁 | GPL/内核环境 | 仅参考 |
| LMAX Disruptor | 事件序列 | 批处理、sequence barrier | Java 生态/概念，不是 C++ 队列 | 仅参考 batching |

> 说明：rigtorp README 宣称在特定 benchmark 中领先（219.3 Mops/s、
> 86–91ns 往返）；这些数字依赖硬件/负载，不能直接当作本项目指标。
>
> Folly/DPDK/moodycamel 都是成熟实现，但“成熟”不等于“适合作为媒体库的
> 核心依赖”。本项目更适合实现**小而可审计的 C++17 原语**，算法参考成熟实现。

## 5. 关键不适用点：drop-oldest 与 SPSC

当前 `QueuePolicy::DropOldest` 在 mutex 队列里由生产者 pop_front 实现。但在
严格的 SPSC 中：

- head 由消费者拥有；
- 生产者修改 head 会与消费者竞争，破坏 SPSC 不变量；
- 即使“看起来能跑”，也会产生 ABA/丢帧错乱。

因此不能把当前语义直接套到 SPSC FIFO。

推荐映射：

| 策略 | 队列类型 | 语义 |
| --- | --- | --- |
| `block` | SPSC FIFO | 满则 BUSY/等待，不丢帧 |
| `drop-newest` | SPSC FIFO | 生产者发现满，丢弃新帧 |
| `drop-oldest` | **LatestSlot** | 只保留最新帧；旧帧被覆盖 |
| 多上游 `drop-oldest` | MPMC + 消费者丢弃/覆盖 | 需要 CAS 或 latest 语义 |

也就是说：

- **转码**：SPSC FIFO + `block`；
- **直播**：LatestSlot（或消费者侧快速丢弃）+ `drop-oldest`；
- **多输入**：per-edge SPSC + merge，或 MPMC。

## 6. 目标架构

### 6.1 队列所有权上移

当前：

```
Node
  ├── input deque + mutex
  ├── process()
  └── output deque + mutex
```

目标：

```
Graph
  ├── EdgeQueue[]  (每条边一个)
  ├── Executor 调度 Node
  └── Node (无输入/输出队列)
        processFrame(in, emitter)
```

- 每条边：一个生产者线程、一个消费者线程；
- fanout：一个输出端口有 N 条出边，每条 SPSC；
- multi-input：一个输入端口有 N 条入边，每条 SPSC，节点 merge；
- Graph 负责队列生命周期、容量、策略、EOS；
- Node 只做媒体处理，不再 `push/process/pull` 自旋。

保留旧的 `push/process/pull` 作为 standalone/兼容路径，但 Graph 内部走
`processFrame`/`emit`，避免节点队列锁。

### 6.2 SPSC EdgeQueue

```text
producer thread                    consumer thread
     │                                   │
     ▼                                   ▼
  tail (atomic)  ── slots[] ──  head (atomic)
```

- 固定容量、power-of-two（可选，便于 mask）；
- head/tail 64/128 字节 cache-line 对齐；
- 生产者缓存 head，消费者缓存 tail，减少跨核读取；
- 单帧 `try_push`/`try_pop`，批处理 `push_bulk`/`pop_bulk`；
- 队列元素为 `BufferPtr`/`FrameHandle`，队列持有一个引用；
- 不使用 `std::shared_ptr` 控制块；`BufferPtr` 是侵入式引用计数；
- 队列存储在 Graph build 时预分配，禁止运行中扩容；
- 先确认目标平台的 `std::atomic<uint64_t>`/`is_lock_free()`，再宣称 lock-free。

SPSC 伪代码：

```cpp
bool try_push(T&& value)
{
    const uint64_t tail = tail_.load(std::memory_order_relaxed);
    uint64_t head = cachedHead_;
    if (tail - head == capacity_)
    {
        head = head_.load(std::memory_order_acquire);
        cachedHead_ = head;
        if (tail - head == capacity_)
            return false;
    }

    new (&slots_[tail & mask_]) T(std::move(value));
    tail_.store(tail + 1, std::memory_order_release);
    return true;
}

bool try_pop(T& out)
{
    const uint64_t head = head_.load(std::memory_order_relaxed);
    uint64_t tail = cachedTail_;
    if (head == tail)
    {
        tail = tail_.load(std::memory_order_acquire);
        cachedTail_ = tail;
        if (head == tail)
            return false;
    }

    T* slot = &slots_[head & mask_];
    out = std::move(*slot);
    slot->~T();
    head_.store(head + 1, std::memory_order_release);
    return true;
}
```

关键点：

- `relaxed` 读自己的索引，`acquire` 读对方索引，`release` 发布自己的写；
- 满/空判断使用单调递增计数，避免“留一个空槽”的容量损失；
- 64 位计数实际不会回绕；如需严格处理，定义回绕语义；
- 槽位用未初始化存储 + placement new，元素必须 nothrow 析构；
- 不要在队列操作中分配、加锁、抛异常。

### 6.3 MPMC（仅 fan-in / external push）

Vyukov bounded MPMC 使用每槽 sequence：

```text
enqueue:
  for (;;)
    pos = enqueue_pos.load(relaxed)
    cell = slots[pos & mask]
    seq = cell.seq.load(acquire)
    dif = seq - pos
    if dif == 0:
      if CAS(enqueue_pos, pos, pos + 1): break   // 抢到槽位
    else if dif < 0:
      return false                               // 满
    // dif > 0: 该槽尚未轮到，重新读 enqueue_pos

  construct(cell.data, value)
  cell.seq.store(pos + 1, release)

dequeue:
  for (;;)
    pos = dequeue_pos.load(relaxed)
    cell = slots[pos & mask]
    seq = cell.seq.load(acquire)
    dif = seq - (pos + 1)
    if dif == 0:
      if CAS(dequeue_pos, pos, pos + 1): break   // 抢到槽位
    else if dif < 0:
      return false                               // 空

  move_from(cell.data)
  destroy(cell.data)
  cell.seq.store(pos + capacity, release)
```

- 严格实现请以 Vyukov 原文/成熟代码为准；
- `sequence` 同时承担“是否轮到该槽”和 ABA 防护；
- 这是 lock-free，不是 wait-free：CAS 失败需要重试。

特点：

- lock-free，非 wait-free；
- sequence 避免 ABA；
- 适合多上游合并/外部多线程 push；
- 不应作为每条边的默认队列（CAS 竞争、cache line 抖动）；
- 容量固定，槽位可 cache-line 对齐（大元素会浪费内存，需 profile）；
- 每个 cell 的 sequence 与 data 的布局要防止伪共享；大 `BufferPtr` 槽位
  通常不需要单独 cache-line，优先保证 head/tail 分离。

### 6.4 LatestSlot（直播丢旧帧）

`LatestSlot` 不是 FIFO，而是“最新值信箱”：

- 3 个槽位（三缓冲）或 2 个槽位 + 原子状态；
- 生产者写一个非 latest 槽，随后原子发布；
- 消费者原子取走 latest，得到最新帧；
- 旧帧直接 release；
- 无锁、无 CAS 重试，天然实现 `drop-oldest`；
- 适合直播预览、编码前“只要最新帧”、UI 显示。

概念模型：

```text
producer:
  slot = back.exchange(EMPTY)     // 拿一个可写槽
  write(slot.frame)
  latest.store(slot, release)     // 发布最新

consumer:
  slot = latest.exchange(EMPTY)   // 取走最新，原槽变空
  if slot != EMPTY: use(slot.frame)
  // 被覆盖的旧 slot 在这里 release
```

- 槽位里放 `BufferPtr`，用引用计数管理生命周期；
- 生产者覆盖旧 latest 时 release 旧引用；
- 消费者取走后独占该槽，使用完归还；
- 三槽可避免生产/消费临界区互相覆盖；两槽需更严格的所有权协议。

注意：LatestSlot 会改变“帧数守恒”；需要统计 `dropped`，并确保 PTS 单调。

### 6.5 Buffer pool

当前 pool 是 mutex + 容器。建议：

- 固定槽位数组：`BufferSlot[]`，每个槽有原子引用计数；
- 空闲索引用 **MPMC 索引环**，元素是 `uint32_t index`；
- 分配：pop index；归还：push index；
- 索引用尽/空时走冷路径扩容（控制面锁）；
- 线程本地 cache 可选，减少 CAS；
- 不用 Treiber 指针栈，避免 ABA；
- `MediaBuffer` 的引用计数保持原子；队列持有一个引用；
- 设备 buffer 的 `ownerToken` 继续保证 slot 生命周期。

### 6.6 Clock / Stats / EOS

- `media_clock::nowUs`：seqlock 或整数定点 rate + 原子 base，避免每次源 produce
  加锁；不要假设 `std::atomic<double>` 一定 lock-free（先检查
  `is_lock_free()`，或用 Q16 定点 rate）；
- 统计：`std::atomic<uint64_t>`；延迟直方图每线程本地，控制面合并；
- EOS：Ring 中传递带 `FlagEos` 的帧，Graph 状态用原子；
- 控制面 start/stop/load 仍用 mutex；它们不在每帧路径。

### 6.7 等待/唤醒

无锁队列本身不睡眠。满/空时：

- throughput：生产者自旋/让出，队列满即背压；
- realtime：直接丢帧，不等待；
- 低 CPU 场景：`eventfd`/`futex` 等待，由生产者/消费者在入队/出队后唤醒；
- 禁止每帧 `condition_variable`（会重新引入 mutex）。

C++17 没有 `std::atomic::wait`，Linux 下用 `eventfd` 或 `futex` 封装
`waitable_event`；Windows 后续用 `WaitOnAddress`。

## 7. 数据流与拓扑

### 7.1 单路链

```
Source ──SPSC──> Node A ──SPSC──> Node B ──SPSC──> Sink
```

每个箭头是一条边，天然 1P1C。

### 7.2 Fanout

```
                 ┌──SPSC──> Encoder
Source ──frame───┤
                 └──SPSC──> Display
```

- 源线程是两条边的唯一生产者；
- 每条边独立队列/策略；
- 一条边慢不应阻塞另一条（直播用 LatestSlot/丢弃）；
- 设备帧 fanout 用 `BufferPtr` 共享 + ownerToken。

### 7.3 Multi-input

```
Source A ──SPSC──┐
                 ├──> Merge/Node
Source B ──SPSC──┘
```

- 每个上游一条 SPSC，节点按 PTS/优先级 merge；
- 如果要求全局严格顺序，使用单 merger 线程或 MPMC；
- 不建议把多上游直接塞进一个共享 deque。

### 7.4 线程角色迁移

SPSC 要求同一时刻只有一个生产者/消费者，不要求永远是同一个线程。`pool`
profile 中同一 stage 可能由不同 worker 线程执行：

- 角色从 A 线程交给 B 线程时，必须存在 happens-before；
- 典型做法是 executor 的“node busy”原子/CAS 或调度队列本身提供发布；
- 如果无法保证，使用 MPMC，或固定 `per-stage` 的节点线程。

`per-stage` 是最适合 SPSC 的 profile；`pool` 需要额外证明角色交接安全。

## 8. 迁移步骤

### Phase 0：基线

- 当前 mutex 队列的吞吐/p99 基准；
- 锁竞争 profile（perf lock/TSan）；
- 明确每个队列的生产者/消费者数量；
- 定义“热路径无锁”验收，而不是全进程零锁。

### Phase 1：原语（已完成第一版）

已实现：

- `include/mediafilter2/lockfree/spsc_ring.h`：C++17 有界 SPSC；
- `include/mediafilter2/lockfree/edge_queue.h`：SPSC + block/drop-newest；
- `include/mediafilter2/lockfree/latest_slot.h`：三缓冲最新值信箱（drop-oldest 语义）；
- `tests/test_lockfree.cpp`：FIFO/容量/wrap/move-only/EdgeQueue/LatestSlot/1P1C 压力；
- `benchmarks/bench_lockfree.cpp`：对 mutex+deque 的 1P1C 微基准。

### Phase 2：Graph EdgeQueue（进行中）

新增：

```
include/mediafilter2/lockfree/spsc_ring.h
include/mediafilter2/lockfree/mpmc_ring.h
include/mediafilter2/lockfree/latest_slot.h
include/mediafilter2/lockfree/edge_queue.h
```

- 单头文件、C++17、无第三方依赖；
- 单元测试 + TSan/ASan；
- 与 mutex deque 做 microbenchmark；
- 先不接 Graph。

### Phase 2：Graph EdgeQueue（进行中）

`processFrame/emit` 直连 API 已完成；Graph-owned EdgeQueue 第一版已接管
`serial/inline/per-stage + video + source/外部 push/pull + fanout + EOS` 的调度。

当前完成的是**节点队列 SPSC/Latest 后端**，不是最终 Graph-owned EdgeQueue：

- `runtime.queue.backend=spsc` 可让节点输入/输出队列使用 SPSC；
- `runtime.queue.backend=latest` 使用 LatestSlot 实现 drop-oldest；
- `runtime.queue.backend=mpmc` 使用 Vyukov MPMC，支持多上游 fan-in；
- 节点级 `queue.backend/policy/capacity` 可覆盖全局策略（如 encoder block、
  display latest）；
- SPSC/Latest 仅 serial/inline/per-stage 且 in-degree<=1；多上游自动退回 mutex，
  或显式使用 mpmc；
- 外部 push/pull 必须单生产者/单消费者（SPSC/Latest）；
- SPSC 不支持 drop-oldest，直播用 latest。

Graph-owned 路径已扩展到 audio（source/gain/passthrough、A/V 源、EOS）、
边级策略/统计与 fanout clone/shareFanout；per-stage screen 已修复 source
pacing，当前 58fps 与 node 路径持平。Graph-owned 简单链优化到约 1.4–1.5×（batch、末尾分支 move、统计默认关闭、
edgeStats=false 的 plain 队列快路径）；
LatestSlot 已补齐运行时 benchmark；默认 backend=auto（单输入 SPSC/Latest，
2–3 上游 mutex，>=4 上游 mpmc）。

### Phase 3：节点去队列锁

- 节点处理不再从内部 deque 取帧；
- Graph 从 EdgeQueue 取帧，调用 `processFrame`；
- 输出 emitter 写入下游 EdgeQueue；
- fanout/multi-input 改造；
- 删除 hot path mutex/cv。

### Phase 4：pool/latest/clock

- Buffer pool 索引环/线程缓存；
- AsyncFrameBuffer → LatestSlot；
- clock seqlock/atomics；
- EOS 原子状态；
- Executor work queue → MPSC + eventfd（可选）。

### Phase 5：MPMC/音频

- 多上游/external push 使用 MPMC；
- 音频 RT 使用 SPSC + eventfd；
- 保留控制面锁；
- 全链路压力/延迟验收。

## 9. 风险与对策

| 风险 | 对策 |
| --- | --- |
| SPSC 被多生产者/多消费者误用 | 类型/调试断言记录 owner thread；fanout 每条边独立 |
| drop-oldest 语义错误 | 直播统一 LatestSlot；SPSC 只做 block/drop-newest |
| ABA | SPSC 无；MPMC 用 sequence；pool 用索引 |
| 内存序错误 | acquire/release 模板；TSan/GenMC/压力测试 |
| 伪共享 | head/tail/slot 分 cache line；容量 power-of-two |
| 队列满导致死锁 | 策略显式；block 有超时/停止检查 |
| 无界内存 | 所有队列固定容量；池固定槽位 |
| RT 线程分配/锁 | 预分配；禁止 malloc/function/shared_ptr 控制块 |
| 外部库内部锁 | 不持我们的锁调用；专用线程；不承诺全进程无锁 |
| 维护复杂度 | 原语小、测试重、分阶段、可回退（feature flag） |
| C++17/20 差异 | 不直接 vendor HEAD；固定/移植 rigtorp 或自实现 |

## 10. 验收标准

- 热路径（push/pop/process/emit/drop）不再获取 mutex/cv；
- SPSC 1P1C 压力测试无丢失/重复/乱序；
- MPMC 多生产者/消费者无 ABA/丢失；
- 队列满/空/停止/销毁无死锁、无泄漏；
- `perf lock`/TSan 无数据竞争；
- 4K 采集/编码/显示 p99 不劣于当前，吞吐有提升；
- 每帧无 malloc（buffer pool 命中）；
- 直播 `drop-oldest` 行为可观测（丢帧计数/PTS 单调）；
- EOS 下 drain 完整，停止可重复；
- 允许控制面持有锁，但控制面锁不进入帧路径。

## 11. 最终建议

1. **采用“数据面无锁、控制面有锁”的边界**，不追求全进程无锁。
2. **每条边 SPSC**，fanout 每边一条；multi-input 每上游一条。
3. **直播 drop-oldest 用 LatestSlot**；SPSC FIFO 只承担 block/drop-newest。
4. **MPMC 只用于 fan-in/external push**，采用 Vyukov 序列槽算法。
5. **自研 C++17 小原语**，参考 rigtorp/Folly/DPDK/Vyukov；不引入
   DPDK/Folly/moodycamel 作为核心依赖。
6. **先 EdgeQueue + per-stage**，再 pool/latest/clock，最后 MPMC/音频。
7. 每个阶段有 benchmark/TSan/压力测试和 feature flag，避免一次性大爆炸重构。

## 12. 已有对比结果

Phase 1/2 的实测数据、限制和复现命令见
[benchmarks/2026-12-14-lockfree-phase1.md](benchmarks/2026-12-14-lockfree-phase1.md)。

摘要：

- SPSC vs mutex+deque 1P1C：uint64 **330.8 vs 13.4 Mops/s**，shared_ptr
  **28.6 vs 9.6 Mops/s**；
- 3 节点 Graph：serial **4.88M vs 2.10M frames/s（2.33×）**，
  per-stage **3.49M vs 1.62M frames/s（2.15×）**；
- 默认 mutex 路径在噪声范围内，无回退；
- 当前完成节点队列 SPSC 后端与 LatestSlot 运行时接入；Graph-owned
  EdgeQueue/MPMC 仍是后续阶段。

## 13. 参考

- [rigtorp/SPSCQueue](https://github.com/rigtorp/SPSCQueue)
- [Folly ProducerConsumerQueue](https://github.com/facebook/folly/blob/main/folly/ProducerConsumerQueue.h)
- [Folly MPMCQueue](https://github.com/facebook/folly/blob/main/folly/MPMCQueue.h)
- [Vyukov bounded MPMC queue](https://www.1024cores.net/home/lock-free-algorithms/queues/bounded-mpmc-queue)
- [moodycamel::ConcurrentQueue](https://github.com/cameron314/concurrentqueue)
- [DPDK Ring Library](https://doc.dpdk.org/guides/prog_guide/ring_lib.html)
- [Boost.Lockfree](https://www.boost.org/doc/libs/latest/doc/html/lockfree.html)
- [Linux kfifo](https://github.com/torvalds/linux/blob/master/include/linux/kfifo.h)
- [LMAX Disruptor](https://github.com/LMAX-Exchange/disruptor)
