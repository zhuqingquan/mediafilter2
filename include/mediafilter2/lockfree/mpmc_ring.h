/*
 * @file    mpmc_ring.h
 * @brief   C++17 bounded MPMC RingBuffer（Vyukov sequence cell）。
 *
 *          用于：
 *            - 多上游 fan-in 节点输入队列；
 *            - 外部多线程 push/pull；
 *            - 需要严格多生产者/多消费者语义的边队列。
 *
 *          特点：
 *            - lock-free（非 wait-free），固定容量；
 *            - 每槽 sequence 同时承担“是否轮到该槽”和 ABA 防护；
 *            - 不分配、不睡眠；满/空返回 false。
 *
 *          算法参考 Dmitry Vyukov 的 bounded MPMC queue。
 */
#pragma once
#ifndef MEDIAFILTER2_LOCKFREE_MPMC_RING_H_
#define MEDIAFILTER2_LOCKFREE_MPMC_RING_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace zMedia
{

template <typename T>
class mpmc_ring
{
    static_assert(std::is_nothrow_destructible<T>::value,
                  "mpmc_ring requires nothrow destructible T");
    static_assert(std::is_nothrow_move_constructible<T>::value,
                  "mpmc_ring requires nothrow move constructible T");
    static_assert(std::is_nothrow_move_assignable<T>::value,
                  "mpmc_ring requires nothrow move assignable T");

public:
    explicit mpmc_ring(size_t requestedCapacity)
    {
        size_t capacity = 1;
        while (capacity < requestedCapacity)
            capacity <<= 1;
        capacity_ = capacity;
        mask_ = capacity_ - 1;
        cells_.reset(new Cell[capacity_]);
        for (size_t i = 0; i < capacity_; ++i)
            cells_[i].sequence.store(i, std::memory_order_relaxed);
    }

    ~mpmc_ring()
    {
        clear();
    }

    mpmc_ring(const mpmc_ring&) = delete;
    mpmc_ring& operator=(const mpmc_ring&) = delete;

    size_t capacity() const noexcept { return capacity_; }

    /// 近似值，用于统计/背压判断；并发下可能变化。
    size_t size() const noexcept
    {
        const uint64_t head = dequeuePos_.load(std::memory_order_acquire);
        const uint64_t tail = enqueuePos_.load(std::memory_order_acquire);
        return static_cast<size_t>(tail - head);
    }

    bool empty() const noexcept { return size() == 0; }
    bool full() const noexcept { return size() >= capacity_; }

    /// 任意生产者：满返回 false。
    bool try_push(T value)
    {
        uint64_t pos = enqueuePos_.load(std::memory_order_relaxed);
        Cell* cell = nullptr;
        for (;;)
        {
            cell = &cells_[pos & mask_];
            const uint64_t seq = cell->sequence.load(std::memory_order_acquire);
            const int64_t dif = static_cast<int64_t>(seq) - static_cast<int64_t>(pos);

            if (dif == 0)
            {
                if (enqueuePos_.compare_exchange_weak(
                        pos, pos + 1, std::memory_order_relaxed,
                        std::memory_order_relaxed))
                {
                    break;
                }
            }
            else if (dif < 0)
            {
                return false;
            }
            else
            {
                pos = enqueuePos_.load(std::memory_order_relaxed);
            }
        }

        new (&cell->storage) T(std::move(value));
        cell->sequence.store(pos + 1, std::memory_order_release);
        return true;
    }

    /// 任意消费者：空返回 false。
    bool try_pop(T& out)
    {
        uint64_t pos = dequeuePos_.load(std::memory_order_relaxed);
        Cell* cell = nullptr;
        for (;;)
        {
            cell = &cells_[pos & mask_];
            const uint64_t seq = cell->sequence.load(std::memory_order_acquire);
            const int64_t dif = static_cast<int64_t>(seq)
                                - static_cast<int64_t>(pos + 1);

            if (dif == 0)
            {
                if (dequeuePos_.compare_exchange_weak(
                        pos, pos + 1, std::memory_order_relaxed,
                        std::memory_order_relaxed))
                {
                    break;
                }
            }
            else if (dif < 0)
            {
                return false;
            }
            else
            {
                pos = dequeuePos_.load(std::memory_order_relaxed);
            }
        }

        T* item = reinterpret_cast<T*>(&cell->storage);
        out = std::move(*item);
        item->~T();
        cell->sequence.store(pos + capacity_, std::memory_order_release);
        return true;
    }

    /// 清空；只能在所有 producer/consumer 停止后调用。
    void clear() noexcept
    {
        const uint64_t head = dequeuePos_.load(std::memory_order_relaxed);
        const uint64_t tail = enqueuePos_.load(std::memory_order_relaxed);
        for (uint64_t pos = head; pos != tail; ++pos)
        {
            Cell& cell = cells_[pos & mask_];
            reinterpret_cast<T*>(&cell.storage)->~T();
            cell.sequence.store(pos + capacity_, std::memory_order_relaxed);
        }
        dequeuePos_.store(0, std::memory_order_relaxed);
        enqueuePos_.store(0, std::memory_order_relaxed);
        for (size_t i = 0; i < capacity_; ++i)
            cells_[i].sequence.store(i, std::memory_order_relaxed);
    }

private:
    struct Cell
    {
        std::atomic<uint64_t> sequence{0};
        alignas(T) unsigned char storage[sizeof(T)];
    };

private:
    alignas(64) std::atomic<uint64_t> enqueuePos_{0};
    alignas(64) std::atomic<uint64_t> dequeuePos_{0};
    size_t capacity_{0};
    size_t mask_{0};
    std::unique_ptr<Cell[]> cells_;
};

} // namespace zMedia

#endif // MEDIAFILTER2_LOCKFREE_MPMC_RING_H_
