/*
 * @file    bench_pool_concurrent.cpp
 * @brief   BufferPool 多线程 acquire/release 并发基准。
 *
 *          用法：./mediafilter2_pool_bench [threads] [iterationsPerThread]
 */
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;
using Clock = std::chrono::steady_clock;

int main(int argc, char** argv)
{
    const int threadCount = argc > 1 ? std::max(1, std::atoi(argv[1])) : 8;
    const uint64_t iterations =
        argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 500000;
    const uint64_t total = static_cast<uint64_t>(threadCount) * iterations;

    auto pool = MediaBufferPool::create(16);
    const PICTURE_FORMAT format(1920, 1080, PIXFMT_E_I420);

    std::atomic<bool> start{false};
    std::atomic<uint64_t> failures{0};
    std::vector<std::thread> threads;
    threads.reserve(static_cast<size_t>(threadCount));

    for (int t = 0; t < threadCount; ++t)
    {
        threads.emplace_back([&, t]() {
            while (!start.load(std::memory_order_acquire))
                std::this_thread::yield();

            for (uint64_t i = 0; i < iterations; ++i)
            {
                BufferPtr buffer = pool->acquireVideo(format);
                if (!buffer)
                {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                // 防止编译器消除 acquire/release
                buffer->data()[0] = static_cast<uint8_t>(t + static_cast<int>(i));
            }
        });
    }

    const auto begin = Clock::now();
    start.store(true, std::memory_order_release);
    for (std::thread& thread : threads)
        thread.join();
    const double seconds =
        std::chrono::duration<double>(Clock::now() - begin).count();

    const auto stats = pool->stats();
    std::printf("BufferPool concurrent: threads=%d iterations/thread=%llu total=%llu\n",
                threadCount, static_cast<unsigned long long>(iterations),
                static_cast<unsigned long long>(total));
    std::printf("elapsed=%.3fs throughput=%.2f Mops/s failures=%llu\n", seconds,
                total / seconds / 1e6,
                static_cast<unsigned long long>(failures.load()));
    std::printf("acquisitions=%llu allocations=%llu reuses=%llu inUse=%llu peak=%llu\n",
                static_cast<unsigned long long>(stats.acquisitions),
                static_cast<unsigned long long>(stats.allocations),
                static_cast<unsigned long long>(stats.reuses),
                static_cast<unsigned long long>(stats.inUse),
                static_cast<unsigned long long>(stats.peakInUse));
    return failures.load() == 0 ? 0 : 2;
}
