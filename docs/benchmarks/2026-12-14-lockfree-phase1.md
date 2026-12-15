# Benchmark：无锁队列 Phase 1（2026-12-14）

## 1. 环境

| 项 | 值 |
| --- | --- |
| CPU | AMD Ryzen 5 5600X（6C/12T，最高约 4.65GHz） |
| GPU | NVIDIA GeForce RTX 3090，driver 595.99.02 |
| OS | Linux 7.0.0-43-generic x86_64 |
| 编译器 | Release，CMake/Ninja，C++17 |
| 显示 | X11 `:1`，2560×1440，XComposite |
| 构建 | `build-rel` |

未做 CPU 绑核；以下数字是同一台机器上的对比基线，不是最终 SLO。

## 2. 基线（提交 `0b7a3c7`，mutex 队列）

```bash
/tmp/mf2-baseline/build-rel/mediafilter2_bench
/tmp/mf2-baseline/build-rel/mediafilter2_buffer_bench
DISPLAY=:1 ./build-rel/mediafilter2_screen_nvenc_bench 2560 1440 60 600
```

### pipeline

```text
[copy] 1080p cloneVideoFrame: 0.114 ms/frame (27.2 GB/s)
[flip] 1280x720: 1.12 ms/frame (889 fps single-thread), memcpy 0.056 ms
[flip] 1920x1080: 2.59 ms/frame (386 fps single-thread), memcpy 0.149 ms
[flip] 3840x2160: 11.08 ms/frame (90 fps single-thread), memcpy 0.792 ms
[graph] 1080p 3-node single-frame latency: avg=11.6 us p50=11.2 p99=23.2 max=49.5 us
[graph] 3-node passthrough: 557894 frames/s (1.79 us/frame)
[graph] 1080p 1->2 fanout: 375.9 source-frames/s, 2.66 ms/source-frame
```

### buffer

```text
[alloc] PictureRaw::allocData 1080p: 85.4 ns/frame
[alloc] pool acquire/release 1080p: 79.4 ns/frame (allocations=1)
[frame] cloneVideoFrame 1080p: 0.077 ms/frame
[frame] BufferPtr share 1080p: 4.1 ns/frame
[frame] COW copy 1080p: 0.071 ms/frame
[fanout] 4 branches deep copy 1080p: 0.323 ms/frame
[fanout] 4 branches refcount share 1080p: 61.1 ns/frame
[async] publish+take: 21.1 ns/pair (47.4 M ops/s)
[cuda] 4K 3-stage zero-copy pass: 12.1 ns/frame
[cuda] 4K host memcpy: 0.489 ms/frame
[cuda] 4K D2D memcpy: 0.009 ms/frame
```

### screen capture + NVENC

```text
2560x1440@60, 600 frames, backend=xcomposite
frames=600 elapsed=10.72s fps=56.0 bitrate=2.63 Mbps
captured=600 dropped=0 xerrors=0
encode avg=4.08 ms/frame, CPU=43.8%
latency(us): p50=16208 p90=18759 p99=20469 max=130761
```

## 3. Phase 1：SPSC RingBuffer 微基准

```bash
./build-rel/mediafilter2_lockfree_bench
```

1P1C，capacity=1024，5,000,000 次，3 次取中位数：

| 后端 | uint64 | shared_ptr |
| --- | --- | --- |
| mutex + deque | 13.4 Mops/s | 9.6 Mops/s |
| SPSC RingBuffer | **330.8 Mops/s** | **28.6 Mops/s** |
| 提升 | **24.7×** | **3.0×** |

4P4C（4 生产者/4 消费者，uint64）追加对比：

| 后端 | Mops/s |
| --- | ---: |
| mutex+deque | 10.0 |
| mpmc_ring | 6.6 |

MPMC 在 4P4C 高竞争下反而慢于 mutex；它的价值是 lock-free/多生产者语义，
不是无条件吞吐优势。完整矩阵：

```text
mutex: 1P2C 14.6, 1P4C 8.6, 2P1C 14.8, 2P2C 11.0, 2P4C 8.5,
       4P1C 9.4, 4P2C 11.2, 4P4C 10.9 Mops/s
mpmc:  1P2C 9.1,  1P4C 6.3, 2P1C 13.4, 2P2C 7.5,  2P4C 6.3,
       4P1C 10.5, 4P2C 8.3,  4P4C 6.7 Mops/s
```

`queue.backend/auto` 已移除；MPMC 原语保留，但不再进入默认运行时。

## 4. Graph 队列对比（历史；node SPSC 后端已移除）

```bash
# 当前对比：./build-rel/mediafilter2_graph_owned_bench 10000
```

3 节点 passthrough，1080p 帧句柄，独立生产者/消费者线程，容量 256，
3 次取中位数：

| profile | 后端 | frames/s | µs/frame | 提升 |
| --- | --- | ---: | ---: | ---: |
| serial | mutex | 2,097,581 | 0.477 | — |
| serial | SPSC | **4,881,683** | **0.205** | **2.33×** |
| per-stage | mutex | 1,620,423 | 0.617 | — |
| per-stage | SPSC | **3,485,048** | **0.287** | **2.15×** |

配置：

```json
{
  "executor": { "profile": "serial" },
  "runtime": {
    "mode": "throughput",
    "queue": { "capacity": 256, "policy": "block", "backend": "spsc" }
  }
}
```

## 4.1 节点直连 API

```bash
./build-rel/mediafilter2_direct_bench
```

单节点 1080p 帧句柄，1,000,000 次：

```text
push/process/pull: 26.4 ns/frame
processFrame:       5.9 ns/frame
speedup: 4.51x
```

这说明节点内部队列本身有约 20ns/帧的开销；Graph-owned 路径应尽量
使用 processFrame/emit，而不是把帧再放回节点队列。

## 4.2 Graph-owned EdgeQueue 第一版

```bash
./build-rel/mediafilter2_graph_owned_bench 10000
```

简单 3 节点链：

```text
node-mutex   2,080,060 frames/s  (0.481 us/frame)
graph-owned  6,537,200 frames/s  (0.153 us/frame)
speedup:     3.14x
```

Graph-owned 第一版曾为 0.94×；收敛后 node 路径只保留 mutex，Graph-owned
在 batch/末尾 move/edgeStats 默认关闭后明显反超。

1→2 fanout（同一 harness）：

```text
node-mutex      ~2.2k source-frames/s
graph-owned     ~5.4M source-frames/s (shareFanout=true)
```

node 路径的瓶颈是 fanout 深拷贝（约 0.077ms/帧），不是 mutex 本身；
Graph-owned 只读分支可用 shareFanout 零拷贝。

## 4.3 Graph-owned per-stage screen 回归

```bash
DISPLAY=:1 ./build-rel/mediafilter2_screen_nvenc_bench 2560 1440 60 300 xcomposite per-stage node
DISPLAY=:1 ./build-rel/mediafilter2_screen_nvenc_bench 2560 1440 60 300 xcomposite per-stage graph
```

结果：

```text
node per-stage:   55.4 fps
graph per-stage:  55.0 fps
serial graph:     54.9 fps
```

screen+display 演示（60 帧）：

```text
graph-owned per-stage: 57.8–58.2 fps
node per-stage:         58.1 fps
```

修复点：Graph-owned source 之前用 produce **结束时间**调用
`markSourceProduced`，screen 阻塞采集 ~15ms 又被加 16.6ms 帧间隔，导致约
37fps；改为 produce 开始时间后恢复 58fps。

## 4.4 BufferPool 空闲环

```bash
./build-rel/mediafilter2_buffer_bench
./build-rel/mediafilter2_pool_bench 8 500000
```

```text
[alloc] pool acquire/release 1080p: 79.4 ns/frame (mutex 池，当前)
[alloc] 8 threads x 500000: 约 3.4 Mops/s, allocations=8
```

复审后已回退到 mutex 池；MPMC 指针环曾达到约 4.0 Mops/s（+17%），
但并发下 allocations 约 2000–2500，需要 TLS cache/重试，复杂度收益不匹配。
回退后并发 allocations 稳定为 8。

Graph-owned 简单链（batch + 末尾分支 move + edgeStats 默认关闭）：

```text
node-mutex   2.08M frames/s
graph-owned  6.5M frames/s
speedup:     3.1x
```

## 4.5 LatestSlot 运行时 benchmark

```bash
./build-rel/mediafilter2_latest_bench 5000000 200000
```

```text
single-thread publish+take: latest_slot=11.1 ns  mutex=11.7 ns
1P1C: latest_slot 82.77 Mops/s (taken=95617, dropped=4904383)
      mutex       43.92 Mops/s (taken=146570, dropped=4853430)
Graph-owned latest branch: 200000 pushes, 6.9M pushes/s
  a -> b: pushed=195912 popped=24489 dropped=171423
  <external> -> a: pushed=200000 popped=195912
  b -> <external>: pushed=24489 dropped=24488
```

LatestSlot 单线程与 mutex 接近；1P1C 下覆盖语义更快，但 drop 量取决于消费速度；
Graph latest 分支能明确观测边级 dropped。

## 5. 迁移后默认 mutex 基线

```bash
./build-rel/mediafilter2_bench
```

3 次运行范围：

```text
[graph] 1080p 3-node single-frame latency: avg 10.1–12.6 us, p50 9.8–11.3 us, p99 19.0–22.9 us
[graph] 3-node passthrough: 509k–653k frames/s
[graph] 1080p 1->2 fanout: 373–402 source-frames/s
```

与基线相比在噪声范围内；默认 `mutex` 路径没有回退。
SPSC 是显式 opt-in，不会改变已有配置行为。

## 6. 采集 + 编码 + 显示（SPSC）

使用 `examples/configs/screen_nvenc_display.json` +：

```json
"runtime": {
  "mode": "realtime",
  "queue": { "capacity": 4, "policy": "block", "backend": "spsc" }
}
```

```bash
DISPLAY=:1 ./build-rel/mediafilter2_screen_display_demo /tmp/screen_spsc.json /tmp/out.h264 180
```

结果：

```text
backend=xcomposite profile=per-stage executorThreads=3 sourceWorkers=0
displayed=180 encoded=180 elapsed=3.08s (58.5 fps)
```

## 7. 本轮同时修复的问题

per-stage 在背压/高负载下暴露了两个既有问题：

1. `stageReady()` 在输出队列满时返回 false，导致 `stageStep()` 永远不调用
   `transferNode()`；输出帧无法搬给下游，流水线停住。
   - 修复：输出非空时也允许 `stageStep()` 执行 transfer。
2. 条件变量唤醒存在 lost wakeup，worker 在检查与 wait 之间错过 notify，
   退化为 500µs/1ms 轮询。
   - 修复：executor 增加 wake generation，wait 时检查代数变化。

修复前用逐帧外部 handshake 测 per-stage 只有约 1k fps；修复后独立生产者/消费者
的并发吞吐恢复到 1.6M–3.5M frames/s，SPSC 提升才可测量。

## 8. 结论与限制

- SPSC 原语在 1P1C 下相对 mutex 有数量级提升；Graph 中实际收益约 2.1–2.3×；
- 收敛后 node 路径只保留 mutex；serial/inline/per-stage 默认走 Graph-owned EdgeQueue；
- Graph-owned 边队列按 policy 使用 SPSC（block/drop-newest）或 LatestSlot（drop-oldest）；
- `queue.backend/Auto`、per-node backend 已移除。

## 9. 复现

```bash
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-rel
./build-rel/mediafilter2_lockfree_bench
./build-rel/mediafilter2_bench
DISPLAY=:1 ./build-rel/mediafilter2_screen_nvenc_bench 2560 1440 60 600
```
