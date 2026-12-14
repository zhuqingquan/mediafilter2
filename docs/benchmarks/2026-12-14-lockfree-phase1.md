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

因此 `auto` 仅对 4+ 上游选择 MPMC，其余多上游仍是 mutex。

## 4. Graph 队列对比

```bash
./build-rel/mediafilter2_graph_queue_bench 200000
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
node-spsc    5,176,010 frames/s  (0.193 us/frame)
graph-owned  4,843,621 frames/s  (0.206 us/frame)
speedup: 0.94x
```

Graph-owned 第一版在简单单链上没有性能优势，原因是每节点多了 per-edge
space/pop/push 检查；它的目标是边级隔离和 fanout。

1→2 fanout（同一 harness）：

```text
node-spsc      2,784 source-frames/s
graph-owned    3,673,068 source-frames/s
```

node-spsc fanout 在本 benchmark 中出现异常低吞吐（约 0.36ms/帧），
说明现有节点共享输出队列 + fanout 路径存在调度/背压问题，需要单独排查；
Graph-owned 每边独立队列的表现明显更符合预期。该数字不能直接当作
通用加速比，但验证了边级队列的价值。

## 4.3 Graph-owned per-stage screen 回归

```bash
DISPLAY=:1 ./build-rel/mediafilter2_screen_nvenc_bench 2560 1440 60 300     xcomposite per-stage node spsc
DISPLAY=:1 ./build-rel/mediafilter2_screen_nvenc_bench 2560 1440 60 300     xcomposite per-stage graph mutex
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
[alloc] pool acquire/release 1080p: 79.4 ns/frame (基线)
[alloc] pool acquire/release 1080p: 42.9 ns/frame (每类 MPMC 指针空闲环)

8 threads x 500000:
旧池: 2.79–3.74 Mops/s, allocations=8
新池: 4.02–4.09 Mops/s, allocations=2000–2500 (MPMC 空闲环瞬时空)
```

并发下 MPMC 指针环仍有少量 transient 误判分配，吞吐约提升 17%；后续可加
thread-local cache 或更强的 in-flight 判断，进一步减少分配抖动。

Graph-owned 简单链（batch + 末尾分支 move + edgeStats 默认关闭）：

```text
node-spsc    4.9–5.3M frames/s
graph-owned  6.9–7.9M frames/s
speedup:      1.43–1.49x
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
- 默认 mutex 路径无明显回退；SPSC 必须显式开启；
- 当前 SPSC 只用于 **serial/inline/per-stage 且节点 in-degree <= 1** 的节点队列；
- 仍不是完整 EdgeQueue：fan-in 自动退回 mutex，drop-oldest 不支持，
  外部 producer/consumer 必须各自单线程；
- 下一步：Graph-owned EdgeQueue、LatestSlot、buffer pool 索引环、MPMC fan-in。

## 9. 复现

```bash
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-rel
./build-rel/mediafilter2_lockfree_bench
./build-rel/mediafilter2_graph_queue_bench 200000
./build-rel/mediafilter2_bench
DISPLAY=:1 ./build-rel/mediafilter2_screen_nvenc_bench 2560 1440 60 600
```
