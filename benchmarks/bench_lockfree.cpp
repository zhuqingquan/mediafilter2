/*
 * @file    bench_lockfree.cpp
 * @brief   Phase 1：SPSC RingBuffer vs mutex+deque 的 1P1C 微基准。
 *
 *          使用同一生产者/消费者模型，对比：
 *            1. uint64_t 元素的入队/出队吞吐；
 *            2. shared_ptr<VideoData> 句柄（近似 BufferPtr/帧句柄）的吞吐。
 *
 *          Release 构建：
 *              cmake --build build-rel
 *              ./build-rel/mediafilter2_lockfree_bench
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "mediafilter2/lockfree/mpmc_ring.h"
#include "mediafilter2/lockfree/spsc_ring.h"

using Clock = std::chrono::steady_clock;

namespace
{

template <typename T>
class mutex_queue
{
public:
    explicit mutex_queue(size_t capacity) : capacity_(capacity) {}

    bool try_push(T value)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.size() >= capacity_)
            return false;
        queue_.push_back(std::move(value));
        return true;
    }

    bool try_pop(T& value)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.empty())
            return false;
        value = std::move(queue_.front());
        queue_.pop_front();
        return true;
    }

private:
    size_t capacity_;
    std::deque<T> queue_;
    std::mutex mutex_;
};

template <typename Queue, typename T>
double runQueue(Queue& queue, uint64_t count, T payload, uint64_t& checksum)
{
    std::atomic<bool> start{false};
    std::atomic<bool> failed{false};

    std::thread producer([&]() {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();
        for (uint64_t i = 0; i < count; ++i)
        {
            T value = payload;
            while (!queue.try_push(std::move(value)))
                std::this_thread::yield();
        }
    });

    std::thread consumer([&]() {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();
        uint64_t local = 0;
        for (uint64_t i = 0; i < count; ++i)
        {
            T value;
            while (!queue.try_pop(value))
                std::this_thread::yield();
            if constexpr (std::is_integral<T>::value)
                local += static_cast<uint64_t>(value);
            else if (value)
                local += *value;
        }
        checksum = local;
        (void)failed;
    });

    const auto begin = Clock::now();
    start.store(true, std::memory_order_release);
    producer.join();
    consumer.join();
    return std::chrono::duration<double>(Clock::now() - begin).count();
}

template <typename Queue>
double runMultiQueue(Queue& queue, int producers, int consumers, uint64_t perProducer)
{
    const uint64_t total = static_cast<uint64_t>(producers) * perProducer;
    std::atomic<bool> start{false};
    std::atomic<uint64_t> consumed{0};
    std::vector<std::thread> threads;

    for (int p = 0; p < producers; ++p)
    {
        threads.emplace_back([&, p]() {
            while (!start.load(std::memory_order_acquire))
                std::this_thread::yield();
            const uint64_t base = static_cast<uint64_t>(p) * perProducer;
            for (uint64_t i = 0; i < perProducer; ++i)
            {
                while (!queue.try_push(base + i))
                    std::this_thread::yield();
            }
        });
    }

    for (int c = 0; c < consumers; ++c)
    {
        threads.emplace_back([&]() {
            while (!start.load(std::memory_order_acquire))
                std::this_thread::yield();
            for (;;)
            {
                if (consumed.load(std::memory_order_relaxed) >= total)
                    break;
                uint64_t value = 0;
                if (!queue.try_pop(value))
                {
                    std::this_thread::yield();
                    continue;
                }
                consumed.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    const auto begin = Clock::now();
    start.store(true, std::memory_order_release);
    for (std::thread& thread : threads)
        thread.join();
    return std::chrono::duration<double>(Clock::now() - begin).count();
}

template <typename Queue>
void benchMultiQueue(const char* name, int producers, int consumers,
                     uint64_t perProducer, int repetitions)
{
    std::vector<double> results;
    for (int r = 0; r < repetitions; ++r)
    {
        Queue queue(4096);
        const uint64_t total = static_cast<uint64_t>(producers) * perProducer;
        const double seconds = runMultiQueue(queue, producers, consumers, perProducer);
        results.push_back(total / seconds / 1e6);
    }
    std::sort(results.begin(), results.end());
    std::printf("[mpmc] %-22s %dP%dC uint64: %8.1f Mops/s (median of %d)\n", name,
                producers, consumers, results[results.size() / 2], repetitions);
}

template <typename Queue>
void benchIntegral(const char* name, uint64_t count, int repetitions)
{
    std::vector<double> results;
    results.reserve(static_cast<size_t>(repetitions));

    for (int r = 0; r < repetitions; ++r)
    {
        Queue queue(1024);
        uint64_t checksum = 0;
        const double seconds = runQueue(queue, count, uint64_t(1), checksum);
        results.push_back(count / seconds / 1e6);
    }

    std::sort(results.begin(), results.end());
    const double median = results[results.size() / 2];
    std::printf("[queue] %-22s uint64: %8.1f Mops/s (median of %d)\n", name, median,
                repetitions);
}

template <typename Queue>
void benchSharedPtr(const char* name, uint64_t count, int repetitions)
{
    std::vector<double> results;
    results.reserve(static_cast<size_t>(repetitions));

    for (int r = 0; r < repetitions; ++r)
    {
        Queue queue(1024);
        auto payload = std::make_shared<uint64_t>(1);
        uint64_t checksum = 0;
        const double seconds = runQueue(queue, count, payload, checksum);
        results.push_back(count / seconds / 1e6);
    }

    std::sort(results.begin(), results.end());
    const double median = results[results.size() / 2];
    std::printf("[queue] %-22s shared_ptr: %8.1f Mops/s (median of %d)\n", name, median,
                repetitions);
}

} // namespace

int main()
{
    const uint64_t count = 5000000;
    const int repetitions = 3;

    std::printf("mediafilter2 lock-free queue benchmark\n");
    std::printf("1 producer / 1 consumer, capacity=1024, count=%llu, median of %d\n\n",
                static_cast<unsigned long long>(count), repetitions);

    benchIntegral<mutex_queue<uint64_t>>("mutex+deque", count, repetitions);
    benchIntegral<zMedia::spsc_ring<uint64_t>>("spsc_ring", count, repetitions);

    std::printf("\n");
    benchSharedPtr<mutex_queue<std::shared_ptr<uint64_t>>>("mutex+deque", count, repetitions);
    benchSharedPtr<zMedia::spsc_ring<std::shared_ptr<uint64_t>>>(
        "spsc_ring", count, repetitions);

    std::printf("\n");
    for (int producers : {1, 2, 4})
    {
        for (int consumers : {1, 2, 4})
        {
            if (producers == 1 && consumers == 1)
                continue;
            benchMultiQueue<mutex_queue<uint64_t>>("mutex+deque", producers, consumers,
                                                    500000, repetitions);
            benchMultiQueue<zMedia::mpmc_ring<uint64_t>>("mpmc_ring", producers, consumers,
                                                         500000, repetitions);
        }
    }

    return 0;
}
