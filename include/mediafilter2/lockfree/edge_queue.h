/*
 * @file    edge_queue.h
 * @brief   Graph 边队列原语：SPSC RingBuffer + QueuePolicy + 丢帧统计。
 *
 *          目前只支持 block / drop-newest：
 *            - block: 满返回 false，由上游背压；
 *            - drop-newest: 满时丢弃新帧，返回 false 并计数。
 *
 *          drop-oldest 不能用纯 SPSC FIFO 表达（生产者不能安全推进消费者
 *          head），直播场景应使用 LatestSlot；该分支明确返回 false，避免
 *          语义静默错误。
 */
#pragma once
#ifndef MEDIAFILTER2_LOCKFREE_EDGE_QUEUE_H_
#define MEDIAFILTER2_LOCKFREE_EDGE_QUEUE_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "mediafilter2/filter/filter_result.h"
#include "mediafilter2/lockfree/spsc_ring.h"

namespace zMedia
{

template <typename T>
class edge_queue
{
public:
    edge_queue(size_t capacity, QueuePolicy policy)
        : ring_(capacity)
        , policy_(policy)
    {
    }

    edge_queue(const edge_queue&) = delete;
    edge_queue& operator=(const edge_queue&) = delete;

    QueuePolicy policy() const noexcept { return policy_; }
    size_t capacity() const noexcept { return ring_.capacity(); }
    size_t size() const noexcept { return ring_.size(); }
    bool empty() const noexcept { return ring_.empty(); }
    bool full() const noexcept { return ring_.full(); }
    uint64_t dropped() const noexcept
    {
        return dropped_.load(std::memory_order_relaxed);
    }

    /// 生产者：入队。DropNewest 时满帧被计数丢弃；DropOldest 不支持。
    bool try_push(T value)
    {
        if (ring_.try_push(std::move(value)))
            return true;

        if (policy_ == QueuePolicy::DropNewest)
            dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    /// 消费者：出队。
    bool try_pop(T& value) { return ring_.try_pop(value); }

private:
    spsc_ring<T> ring_;
    QueuePolicy policy_ = QueuePolicy::Block;
    std::atomic<uint64_t> dropped_{0};
};

} // namespace zMedia

#endif // MEDIAFILTER2_LOCKFREE_EDGE_QUEUE_H_
