/*
 * @file    spsc_ring.h
 * @brief   有界、单生产者/单消费者、wait-free 的 C++17 RingBuffer。
 *
 *          设计参考：
 *            - Erik Rigtorp, rigtorp/SPSCQueue (MIT), wait-free SPSC
 *            - folly::ProducerConsumerQueue, cache-line split indexes
 *            - Dmitry Vyukov 的 bounded queue 语义
 *
 *          约束：
 *            - 同一时刻最多一个 producer 线程、一个 consumer 线程；
 *            - 生产者只调用 try_push/emplace，消费者只调用 try_pop/front；
 *            - 容量固定，构建后不扩容；元素类型必须 nothrow 析构，
 *              且 push/pop 依赖 nothrow move。
 *            - 队列本身不睡眠、不加锁；满/空返回 false，由调用者决定
 *              block/drop；直播 drop-oldest 请使用 LatestSlot，不要在这里
 *              让生产者推进消费者 head。
 */
#pragma once
#ifndef MEDIAFILTER2_LOCKFREE_SPSC_RING_H_
#define MEDIAFILTER2_LOCKFREE_SPSC_RING_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace zMedia
{

// 固定 64 字节：跨 TU/编译器保持 ABI 稳定，也避免 -Winterference-size。
// 目标平台 x86_64 的 cache line 为 64 字节；若移植到 128 字节平台再显式调整。
constexpr size_t kCacheLineSize = 64;

template <typename T>
class spsc_ring
{
    static_assert(std::is_nothrow_destructible<T>::value,
                  "spsc_ring requires nothrow destructible T");
    static_assert(std::is_nothrow_move_constructible<T>::value,
                  "spsc_ring requires nothrow move constructible T");
    static_assert(std::is_nothrow_move_assignable<T>::value,
                  "spsc_ring requires nothrow move assignable T");

public:
    using value_type = T;

    explicit spsc_ring(size_t requestedCapacity)
    {
        size_t capacity = 1;
        while (capacity < requestedCapacity)
            capacity <<= 1;
        capacity_ = capacity;
        mask_ = capacity_ - 1;
        slots_.reset(new Slot[capacity_]);
    }

    ~spsc_ring()
    {
        destroyRemaining();
    }

    spsc_ring(const spsc_ring&) = delete;
    spsc_ring& operator=(const spsc_ring&) = delete;
    spsc_ring(spsc_ring&&) = delete;
    spsc_ring& operator=(spsc_ring&&) = delete;

    size_t capacity() const noexcept { return capacity_; }

    /// 近似大小；并发时只用于统计/降级判断，不用于正确性。
    size_t size() const noexcept
    {
        const uint64_t head = head_.load(std::memory_order_acquire);
        const uint64_t tail = tail_.load(std::memory_order_acquire);
        return static_cast<size_t>(tail - head);
    }

    bool empty() const noexcept { return size() == 0; }
    bool full() const noexcept { return size() >= capacity_; }

    /// 生产者：满返回 false，不覆盖旧元素。
    bool try_push(const T& value)
    {
        return tryPush(value);
    }

    bool try_push(T&& value)
    {
        return tryPush(std::move(value));
    }

    template <typename... Args>
    bool try_emplace(Args&&... args)
    {
        const uint64_t tail = tail_.load(std::memory_order_relaxed);
        if (!hasSpace(tail))
            return false;

        new (slotAt(tail)) T(std::forward<Args>(args)...);
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    /// 消费者：空返回 false。front() 在 pop() 前保持有效。
    bool try_pop(T& out)
    {
        const uint64_t head = head_.load(std::memory_order_relaxed);
        if (!hasElement(head))
            return false;

        T* slot = slotAt(head);
        out = std::move(*slot);
        slot->~T();
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    /// 消费者：查看队首但不移除；空返回 nullptr。
    T* front()
    {
        const uint64_t head = head_.load(std::memory_order_relaxed);
        if (!hasElement(head))
            return nullptr;
        return slotAt(head);
    }

    /// 清空队列；只能在 producer/consumer 都停止时调用。
    void clear() noexcept
    {
        const uint64_t head = head_.load(std::memory_order_relaxed);
        const uint64_t tail = tail_.load(std::memory_order_relaxed);
        for (uint64_t index = head; index != tail; ++index)
            slotAt(index)->~T();
        head_.store(0, std::memory_order_relaxed);
        tail_.store(0, std::memory_order_relaxed);
        cachedHead_ = 0;
        cachedTail_ = 0;
    }

    /// 消费者：移除已通过 front() 查看的队首。
    void pop()
    {
        const uint64_t head = head_.load(std::memory_order_relaxed);
        if (!hasElement(head))
            return;

        slotAt(head)->~T();
        head_.store(head + 1, std::memory_order_release);
    }

private:
    struct Slot
    {
        alignas(T) unsigned char storage[sizeof(T)];
    };

    T* slotAt(uint64_t index) noexcept
    {
        return reinterpret_cast<T*>(&slots_[index & mask_].storage);
    }

    bool hasSpace(uint64_t tail)
    {
        uint64_t head = cachedHead_;
        if (tail - head >= capacity_)
        {
            head = head_.load(std::memory_order_acquire);
            cachedHead_ = head;
            if (tail - head >= capacity_)
                return false;
        }
        return true;
    }

    bool hasElement(uint64_t head)
    {
        uint64_t tail = cachedTail_;
        if (head == tail)
        {
            tail = tail_.load(std::memory_order_acquire);
            cachedTail_ = tail;
            if (head == tail)
                return false;
        }
        return true;
    }

    template <typename U>
    bool tryPush(U&& value)
    {
        const uint64_t tail = tail_.load(std::memory_order_relaxed);
        if (!hasSpace(tail))
            return false;

        new (slotAt(tail)) T(std::forward<U>(value));
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    void destroyRemaining() noexcept
    {
        const uint64_t head = head_.load(std::memory_order_relaxed);
        const uint64_t tail = tail_.load(std::memory_order_relaxed);
        for (uint64_t index = head; index != tail; ++index)
            slotAt(index)->~T();
    }

private:
    alignas(kCacheLineSize) std::atomic<uint64_t> head_{0};
    alignas(kCacheLineSize) std::atomic<uint64_t> tail_{0};

    // producer-owned / consumer-owned caches
    alignas(kCacheLineSize) uint64_t cachedHead_{0};
    alignas(kCacheLineSize) uint64_t cachedTail_{0};

    size_t capacity_{0};
    size_t mask_{0};
    std::unique_ptr<Slot[]> slots_;
};

static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "spsc_ring requires lock-free 64-bit atomics");

} // namespace zMedia

#endif // MEDIAFILTER2_LOCKFREE_SPSC_RING_H_
