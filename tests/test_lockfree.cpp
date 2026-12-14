/*
 * @file    test_lockfree.cpp
 * @brief   C++17 SPSC RingBuffer 单元/压力测试。
 */
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#include "test_harness.h"

#include "mediafilter2/lockfree/edge_queue.h"
#include "mediafilter2/lockfree/latest_slot.h"
#include "mediafilter2/lockfree/mpmc_ring.h"
#include "mediafilter2/lockfree/spsc_ring.h"

using namespace zMedia;

TEST_CASE(spsc_ring_fifo_and_capacity)
{
    spsc_ring<int> ring(3);
    CHECK_EQ(ring.capacity(), size_t(4));  // 向上取整到 2 的幂

    CHECK(ring.empty());
    CHECK(ring.try_push(1));
    CHECK(ring.try_push(2));
    CHECK(ring.try_push(3));
    CHECK(ring.try_push(4));
    CHECK(ring.full());
    CHECK(!ring.try_push(5));
    CHECK_EQ(ring.size(), size_t(4));

    int value = 0;
    CHECK(ring.try_pop(value));
    CHECK_EQ(value, 1);
    CHECK(ring.try_pop(value));
    CHECK_EQ(value, 2);
    CHECK(ring.try_pop(value));
    CHECK_EQ(value, 3);
    CHECK(ring.try_pop(value));
    CHECK_EQ(value, 4);
    CHECK(!ring.try_pop(value));
    CHECK(ring.empty());
}

TEST_CASE(spsc_ring_wrap_and_move_only)
{
    spsc_ring<std::unique_ptr<int>> ring(2);
    CHECK(ring.try_push(std::make_unique<int>(1)));
    CHECK(ring.try_push(std::make_unique<int>(2)));

    std::unique_ptr<int> value;
    CHECK(ring.try_pop(value));
    CHECK(value != nullptr && *value == 1);
    CHECK(ring.try_push(std::make_unique<int>(3)));

    CHECK(ring.try_pop(value));
    CHECK(value != nullptr && *value == 2);
    CHECK(ring.try_pop(value));
    CHECK(value != nullptr && *value == 3);
    CHECK(ring.empty());
}

TEST_CASE(spsc_ring_front_pop)
{
    spsc_ring<int> ring(4);
    CHECK(ring.front() == nullptr);
    CHECK(ring.try_push(11));
    CHECK(ring.try_push(12));

    int* front = ring.front();
    CHECK(front != nullptr);
    if (front)
        CHECK_EQ(*front, 11);
    ring.pop();

    int value = 0;
    CHECK(ring.try_pop(value));
    CHECK_EQ(value, 12);
}

TEST_CASE(edge_queue_block_and_drop_newest)
{
    edge_queue<int> blocking(2, QueuePolicy::Block);
    CHECK(blocking.try_push(1));
    CHECK(blocking.try_push(2));
    CHECK(!blocking.try_push(3));
    CHECK_EQ(blocking.dropped(), uint64_t(0));

    edge_queue<int> dropping(2, QueuePolicy::DropNewest);
    CHECK(dropping.try_push(1));
    CHECK(dropping.try_push(2));
    CHECK(!dropping.try_push(3));
    CHECK_EQ(dropping.dropped(), uint64_t(1));

    int value = 0;
    CHECK(dropping.try_pop(value));
    CHECK_EQ(value, 1);
    CHECK(dropping.try_pop(value));
    CHECK_EQ(value, 2);
    CHECK(!dropping.try_pop(value));
}

TEST_CASE(latest_slot_keeps_newest)
{
    latest_slot<int> slot;
    int value = 0;
    CHECK(!slot.take(value));

    for (int i = 1; i <= 5; ++i)
        slot.publish(i);

    CHECK(slot.hasNew());
    CHECK(slot.take(value));
    CHECK_EQ(value, 5);
    CHECK(!slot.take(value));
    CHECK_EQ(slot.published(), uint64_t(5));
    CHECK_EQ(slot.taken(), uint64_t(1));
    CHECK_EQ(slot.dropped(), uint64_t(4));

    CHECK(!slot.publish(6));  // 5 已消费，没有覆盖
    CHECK(slot.publish(7));   // 覆盖尚未消费的 6
    CHECK(slot.take(value));
    CHECK_EQ(value, 7);
    CHECK_EQ(slot.dropped(), uint64_t(5));
}

TEST_CASE(latest_slot_move_only)
{
    latest_slot<std::unique_ptr<int>> slot;
    slot.publish(std::make_unique<int>(1));
    slot.publish(std::make_unique<int>(2));

    std::unique_ptr<int> value;
    CHECK(slot.take(value));
    CHECK(value != nullptr && *value == 2);
    CHECK(!slot.take(value));
}

TEST_CASE(latest_slot_single_producer_single_consumer_stress)
{
    constexpr uint64_t kCount = 100000;
    latest_slot<uint64_t> slot;
    std::atomic<bool> start{false};
    std::atomic<bool> done{false};
    std::atomic<bool> badOrder{false};

    std::thread producer([&]() {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();
        for (uint64_t i = 0; i < kCount; ++i)
            slot.publish(i);
        done.store(true, std::memory_order_release);
    });

    std::thread consumer([&]() {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();

        uint64_t last = 0;
        bool hasLast = false;
        for (;;)
        {
            uint64_t value = 0;
            if (slot.take(value))
            {
                if (hasLast && value < last)
                    badOrder.store(true, std::memory_order_relaxed);
                last = value;
                hasLast = true;
                continue;
            }

            if (done.load(std::memory_order_acquire) && !slot.hasNew())
                break;
            std::this_thread::yield();
        }
    });

    start.store(true, std::memory_order_release);
    producer.join();
    consumer.join();

    CHECK(!badOrder.load());
    CHECK_EQ(slot.published(), kCount);
    CHECK_EQ(slot.taken() + slot.dropped(), kCount);
}

TEST_CASE(mpmc_ring_fifo_and_full)
{
    mpmc_ring<int> ring(4);
    CHECK(ring.empty());
    for (int i = 0; i < 4; ++i)
        CHECK(ring.try_push(i));
    CHECK(ring.full());
    CHECK(!ring.try_push(99));

    int value = 0;
    for (int i = 0; i < 4; ++i)
    {
        CHECK(ring.try_pop(value));
        CHECK_EQ(value, i);
    }
    CHECK(!ring.try_pop(value));

    for (int i = 0; i < 100; ++i)
    {
        CHECK(ring.try_push(i));
        CHECK(ring.try_pop(value));
        CHECK_EQ(value, i);
    }
}

TEST_CASE(mpmc_ring_multi_producer_consumer_stress)
{
    constexpr uint64_t kProducers = 4;
    constexpr uint64_t kConsumers = 4;
    constexpr uint64_t kPerProducer = 50000;
    constexpr uint64_t kTotal = kProducers * kPerProducer;
    mpmc_ring<uint64_t> ring(4096);

    std::atomic<bool> start{false};
    std::atomic<uint64_t> produced{0};
    std::atomic<uint64_t> consumed{0};
    std::atomic<uint64_t> sum{0};
    std::atomic<uint64_t> seen{0};

    std::vector<std::thread> threads;
    for (uint64_t p = 0; p < kProducers; ++p)
    {
        threads.emplace_back([&, p]() {
            while (!start.load(std::memory_order_acquire))
                std::this_thread::yield();
            for (uint64_t i = 0; i < kPerProducer; ++i)
            {
                while (!ring.try_push(p * kPerProducer + i))
                    std::this_thread::yield();
                produced.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (uint64_t c = 0; c < kConsumers; ++c)
    {
        threads.emplace_back([&]() {
            while (!start.load(std::memory_order_acquire))
                std::this_thread::yield();
            for (;;)
            {
                if (consumed.load(std::memory_order_relaxed) >= kTotal)
                    break;
                uint64_t value = 0;
                if (!ring.try_pop(value))
                {
                    std::this_thread::yield();
                    continue;
                }
                sum.fetch_add(value, std::memory_order_relaxed);
                consumed.fetch_add(1, std::memory_order_relaxed);
                seen.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    start.store(true, std::memory_order_release);
    for (std::thread& thread : threads)
        thread.join();

    CHECK_EQ(produced.load(), kTotal);
    CHECK_EQ(consumed.load(), kTotal);
    CHECK_EQ(seen.load(), kTotal);
    CHECK_EQ(sum.load(), (kTotal - 1) * kTotal / 2);
}

TEST_CASE(spsc_ring_single_producer_single_consumer_stress)
{
    constexpr uint64_t kCount = 1000000;
    spsc_ring<uint64_t> ring(1024);

    std::atomic<bool> start{false};
    std::atomic<uint64_t> produced{0};
    std::atomic<uint64_t> consumed{0};
    std::atomic<uint64_t> sum{0};
    std::atomic<bool> badOrder{false};

    std::thread producer([&]() {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();
        for (uint64_t i = 0; i < kCount; ++i)
        {
            while (!ring.try_push(i))
                std::this_thread::yield();
            produced.fetch_add(1, std::memory_order_relaxed);
        }
    });

    std::thread consumer([&]() {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();
        uint64_t expected = 0;
        while (expected < kCount)
        {
            uint64_t value = 0;
            if (!ring.try_pop(value))
            {
                std::this_thread::yield();
                continue;
            }
            if (value != expected)
                badOrder.store(true, std::memory_order_relaxed);
            ++expected;
            sum.fetch_add(value, std::memory_order_relaxed);
            consumed.fetch_add(1, std::memory_order_relaxed);
        }
    });

    start.store(true, std::memory_order_release);
    producer.join();
    consumer.join();

    CHECK_EQ(produced.load(), kCount);
    CHECK_EQ(consumed.load(), kCount);
    CHECK(!badOrder.load());
    CHECK_EQ(sum.load(), kCount * (kCount - 1) / 2);
    CHECK(ring.empty());
}
