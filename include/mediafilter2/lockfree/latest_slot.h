/*
 * @file    latest_slot.h
 * @brief   单生产者/单消费者、无锁的“最新值信箱”（三缓冲）。
 *
 *          语义：
 *            - producer 发布最新帧；未消费的旧帧被覆盖并计入 dropped；
 *            - consumer 取走当前最新帧；可能跳过中间帧；
 *            - 适合直播/预览的 drop-oldest，不保证 FIFO/帧数守恒。
 *
 *          三个槽位的所有权通过一个 atomic state（write/ready/read + new）
 *          交换，生产者/消费者不会同时访问同一个槽位。
 *
 *          参考：经典 triple buffer；不依赖 shared_ptr 控制块/堆分配。
 */
#pragma once
#ifndef MEDIAFILTER2_LOCKFREE_LATEST_SLOT_H_
#define MEDIAFILTER2_LOCKFREE_LATEST_SLOT_H_

#include <atomic>
#include <cstdint>
#include <optional>
#include <utility>

namespace zMedia
{

template <typename T>
class latest_slot
{
    static_assert(std::is_nothrow_move_constructible<T>::value,
                  "latest_slot requires nothrow move constructible T");
    static_assert(std::is_nothrow_move_assignable<T>::value,
                  "latest_slot requires nothrow move assignable T");

public:
    latest_slot()
        : state_(makeState(0, 1, 2, false))
    {
    }

    latest_slot(const latest_slot&) = delete;
    latest_slot& operator=(const latest_slot&) = delete;

    /// 生产者：发布一帧；返回是否覆盖了尚未消费的旧帧。
    bool publish(T value)
    {
        const uint32_t initial = state_.load(std::memory_order_acquire);
        const uint32_t writeIndex = initial & kIndexMask;
        m_slots[writeIndex].reset();
        m_slots[writeIndex].emplace(std::move(value));

        uint32_t old = initial;
        for (;;)
        {
            const uint32_t next = (old & kReadMask)
                                  | ((old & kWriteMask) << 2)
                                  | ((old >> 2) & kIndexMask)
                                  | kNewFlag;

            if (state_.compare_exchange_weak(old, next, std::memory_order_acq_rel,
                                             std::memory_order_acquire))
            {
                // old ready 变成新的 producer write；旧值被丢弃。
                const uint32_t newWrite = (old >> 2) & kIndexMask;
                m_slots[newWrite].reset();

                const bool dropped = (old & kNewFlag) != 0;
                if (dropped)
                    m_dropped.fetch_add(1, std::memory_order_relaxed);
                m_published.fetch_add(1, std::memory_order_relaxed);
                return dropped;
            }
        }
    }

    /// 消费者：取走最新帧；没有新帧返回 false。
    bool take(T& out)
    {
        uint32_t old = state_.load(std::memory_order_acquire);
        for (;;)
        {
            if ((old & kNewFlag) == 0)
                return false;

            const uint32_t readIndex = (old >> 4) & kIndexMask;
            const uint32_t readyIndex = (old >> 2) & kIndexMask;
            const uint32_t next = (old & kWriteMask)
                                  | (readIndex << 2)
                                  | (readyIndex << 4);

            if (state_.compare_exchange_weak(old, next, std::memory_order_acq_rel,
                                             std::memory_order_acquire))
            {
                out = std::move(*m_slots[readyIndex]);
                m_slots[readyIndex].reset();
                m_taken.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }
    }

    bool hasNew() const
    {
        return (state_.load(std::memory_order_acquire) & kNewFlag) != 0;
    }

    uint64_t dropped() const { return m_dropped.load(std::memory_order_relaxed); }
    uint64_t published() const { return m_published.load(std::memory_order_relaxed); }
    uint64_t taken() const { return m_taken.load(std::memory_order_relaxed); }

private:
    static constexpr uint32_t kIndexMask = 0x3;
    static constexpr uint32_t kWriteMask = 0x3;
    static constexpr uint32_t kReadMask = 0x3 << 4;
    static constexpr uint32_t kNewFlag = 1u << 6;

    static constexpr uint32_t makeState(uint32_t write, uint32_t ready, uint32_t read,
                                        bool isNew)
    {
        return (write & kIndexMask) | ((ready & kIndexMask) << 2)
               | ((read & kIndexMask) << 4) | (isNew ? kNewFlag : 0);
    }

private:
    std::atomic<uint32_t> state_;
    std::optional<T> m_slots[3];
    std::atomic<uint64_t> m_dropped{0};
    std::atomic<uint64_t> m_published{0};
    std::atomic<uint64_t> m_taken{0};
};

} // namespace zMedia

#endif // MEDIAFILTER2_LOCKFREE_LATEST_SLOT_H_
