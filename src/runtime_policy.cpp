/*
 * @file    runtime_policy.cpp
 * @brief   RuntimePolicy 校验与名称。
 */
#include "mediafilter2/graph/runtime_policy.h"

#include <cmath>

namespace zMedia
{

bool RuntimePolicy::valid(std::string* error) const
{
    auto fail = [error](const char* message) {
        if (error != nullptr)
            *error = message;
        return false;
    };

    if (!(rate > 0.0) || !std::isfinite(rate) || rate > 16.0)
        return fail("runtime.rate 必须在 (0, 16]");
    if (latencyBudgetMs < 0)
        return fail("runtime.latencyBudgetMs 不能为负");
    if (defaultBatch > 1024)
        return fail("runtime.batch 过大（最大 1024）");
    if (queueCapacity > 65536)
        return fail("runtime.queue.capacity 过大");

    return true;
}

const char* pipelineModeName(PipelineMode mode)
{
    switch (mode)
    {
    case PipelineMode::Throughput: return "throughput";
    case PipelineMode::Realtime: return "realtime";
    case PipelineMode::Playback: return "playback";
    }
    return "unknown";
}

const char* pipelineStateName(PipelineState state)
{
    switch (state)
    {
    case PipelineState::Stopped: return "stopped";
    case PipelineState::Running: return "running";
    case PipelineState::Eos: return "eos";
    case PipelineState::Error: return "error";
    }
    return "unknown";
}

const char* pipelineClockName(PipelineClockKind clock)
{
    switch (clock)
    {
    case PipelineClockKind::Realtime: return "realtime";
    case PipelineClockKind::Media: return "media";
    }
    return "unknown";
}

const char* queuePolicyName(QueuePolicy policy)
{
    switch (policy)
    {
    case QueuePolicy::Block: return "block";
    case QueuePolicy::DropOldest: return "drop-oldest";
    case QueuePolicy::DropNewest: return "drop-newest";
    }
    return "unknown";
}

} // namespace zMedia
