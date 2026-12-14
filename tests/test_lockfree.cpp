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
