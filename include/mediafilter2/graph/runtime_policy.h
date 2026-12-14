/*
 * @file    runtime_policy.h
 * @brief   业务运行时策略：吞吐/实时/倍速 + 队列/批处理/时钟。
 *
 *          与 graph_executor::Profile 正交：
 *            - Executor profile 决定“谁在哪个线程跑”；
 *            - RuntimePolicy 决定“什么时候跑、跑多快、队列满了怎么办”。
 */
#pragma once
#ifndef MEDIAFILTER2_GRAPH_RUNTIME_POLICY_H_
#define MEDIAFILTER2_GRAPH_RUNTIME_POLICY_H_

#include <cstddef>
#include <cstdint>
#include <string>

#include "mediafilter2/filter/filter_result.h"

namespace zMedia
{

enum class PipelineMode
{
    Throughput = 0,  ///< 无墙钟，尽快跑完；适合转码
    Realtime,        ///< 按墙钟实时节拍；适合采集/直播
    Playback,        ///< 媒体时钟 × rate；适合倍速播放
};

enum class QueueOwner
{
    Node = 0,  ///< 队列在 mediafilter 节点内部（兼容路径）
    Graph,     ///< 队列是 Graph 的边队列（EdgeQueue 路径）
};

enum class PipelineState
{
    Stopped = 0,
    Running,
    Eos,
    Error,
};

enum class PipelineClockKind
{
    Realtime = 0,  ///< steady_clock 墙钟
    Media,         ///< 媒体时钟（P0 先与 Realtime 同源，预留音频主时钟）
};

struct RuntimePolicy
{
    PipelineMode mode = PipelineMode::Realtime;
    PipelineClockKind clock = PipelineClockKind::Realtime;

    /// 仅 Playback 生效；1.0 = 原速，2.0 = 2 倍速
    double rate = 1.0;

    /// 源落后超过该预算时重置 deadline（0 = 不重置）
    int64_t latencyBudgetMs = 0;

    /// 每个节点每次 process 的最大帧数；0 表示使用 8
    size_t defaultBatch = 8;

    /// 全局队列容量覆盖；0 表示保留节点 JSON 配置
    size_t queueCapacity = 0;

    /// 全局队列策略；节点可用 JSON 覆盖（后续扩展）
    QueuePolicy queuePolicy = QueuePolicy::Block;

    /// 队列后端：mutex（兼容）或 spsc（单生产者/单消费者）
    QueueBackend queueBackend = QueueBackend::Mutex;

    /// 队列所有权：Node（当前兼容）或 Graph（EdgeQueue）
    QueueOwner queueOwner = QueueOwner::Node;

    /// fanout 是否共享同一帧。默认 false：除最后一个分支外 clone，
    /// 避免原地修改的 filter 互相污染；只读分支可显式开启零拷贝。
    bool shareFanout = false;

    /// 是否采集边级排队延迟（每帧额外 steady_clock + 直方图原子操作）；
    /// 默认关闭，只保留 pushed/popped/dropped/backpressure 计数。
    bool edgeStats = false;

    bool valid(std::string* error = nullptr) const;
};

const char* pipelineModeName(PipelineMode mode);
const char* pipelineStateName(PipelineState state);
const char* pipelineClockName(PipelineClockKind clock);
const char* queuePolicyName(QueuePolicy policy);

} // namespace zMedia

#endif // MEDIAFILTER2_GRAPH_RUNTIME_POLICY_H_
