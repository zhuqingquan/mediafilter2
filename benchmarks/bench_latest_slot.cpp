/*
 * @file    bench_latest_slot.cpp
 * @brief   LatestSlot vs mutex latest value，以及 Graph-owned latest 分支。
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "mediafilter2/lockfree/latest_slot.h"
#include "mediafilter2/mediafilter2.h"

using namespace zMedia;
using Clock = std::chrono::steady_clock;

namespace
{

template <typename T>
class mutex_latest
{
public:
    bool publish(T value)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool dropped = has_;
        value_ = std::move(value);
        has_ = true;
        return dropped;
    }

    bool take(T& out)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!has_)
            return false;
        out = std::move(value_);
        has_ = false;
        return true;
    }

private:
    std::mutex mutex_;
    T value_{};
    bool has_ = false;
};

template <typename Latest>
double singleThreadPair(uint64_t count)
{
    Latest latest;
    uint64_t value = 0;
    const auto begin = Clock::now();
    for (uint64_t i = 0; i < count; ++i)
    {
        latest.publish(i);
        latest.take(value);
    }
    return std::chrono::duration<double, std::nano>(Clock::now() - begin).count() / count;
}

template <typename Latest>
void oneProducerOneConsumer(const char* name, uint64_t count)
{
    Latest latest;
    std::atomic<bool> start{false};
    std::atomic<bool> done{false};
    std::atomic<uint64_t> taken{0};
    std::atomic<uint64_t> published{0};

    std::thread producer([&]() {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();
        for (uint64_t i = 0; i < count; ++i)
        {
            latest.publish(i);
            published.fetch_add(1, std::memory_order_relaxed);
        }
        done.store(true, std::memory_order_release);
    });

    std::thread consumer([&]() {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();
        for (;;)
        {
            uint64_t value = 0;
            if (latest.take(value))
            {
                taken.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (done.load(std::memory_order_acquire))
                break;
            std::this_thread::yield();
        }
    });

    const auto begin = Clock::now();
    start.store(true, std::memory_order_release);
    producer.join();
    consumer.join();
    const double seconds = std::chrono::duration<double>(Clock::now() - begin).count();
    std::printf("%-12s %.2f Mops/s (published=%llu taken=%llu dropped=%llu)\n", name,
                count / seconds / 1e6,
                static_cast<unsigned long long>(published.load()),
                static_cast<unsigned long long>(taken.load()),
                static_cast<unsigned long long>(published.load() - taken.load()));
}

VideoData::SPtr makeFrame()
{
    auto picture = std::make_shared<PictureRaw>();
    if (!picture->allocData(PICTURE_FORMAT(1920, 1080, PIXFMT_E_I420)))
        return nullptr;
    std::memset(picture->data(), 0x40, picture->size());
    return std::make_shared<VideoData>(picture);
}

void graphLatestRuntime(uint64_t count)
{
    const char* config = R"({
        "executor": { "profile": "serial" },
        "runtime": { "mode": "throughput",
                     "queue": { "capacity": 4096, "policy": "block",
                                "owner": "graph", "edgeStats": true } },
        "nodes": [
            { "id": "a", "type": "video.passthrough" },
            { "id": "b", "type": "video.passthrough",
              "queue": { "policy": "drop-oldest", "capacity": 2 } }
        ],
        "edges": [ { "from": "a", "to": "b" } ]
    })";

    mediafilter_graph graph;
    std::string error;
    if (!graph.loadFromJson(config, &error) || !graph.start())
    {
        std::printf("graph latest start failed: %s\n", error.c_str());
        return;
    }

    auto frame = makeFrame();
    const auto begin = Clock::now();
    for (uint64_t i = 0; i < count; ++i)
    {
        while (graph.pushVideo("a", frame) == MF_ERR_BUSY)
            std::this_thread::yield();
    }
    const double seconds = std::chrono::duration<double>(Clock::now() - begin).count();
    graph.stop();

    const auto edges = graph.edgeStatistics();
    std::printf("\nGraph-owned latest branch: count=%llu elapsed=%.3fs (%.0f pushes/s)\n",
                static_cast<unsigned long long>(count), seconds, count / seconds);
    for (const auto& edge : edges)
    {
        std::printf("edge %s -> %s: pushed=%llu popped=%llu dropped=%llu\n",
                    edge.from.c_str(), edge.to.c_str(),
                    static_cast<unsigned long long>(edge.pushed),
                    static_cast<unsigned long long>(edge.popped),
                    static_cast<unsigned long long>(edge.dropped));
    }
}

} // namespace

int main(int argc, char** argv)
{
    const uint64_t count = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 5000000;
    const uint64_t graphCount =
        argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 200000;

    std::printf("LatestSlot benchmark (uint64, count=%llu)\n",
                static_cast<unsigned long long>(count));
    std::printf("single-thread publish+take: latest_slot=%.1f ns  mutex=%.1f ns\n",
                singleThreadPair<latest_slot<uint64_t>>(count),
                singleThreadPair<mutex_latest<uint64_t>>(count));

    std::printf("\n1 producer / 1 consumer:\n");
    oneProducerOneConsumer<latest_slot<uint64_t>>("latest_slot", count);
    oneProducerOneConsumer<mutex_latest<uint64_t>>("mutex", count);

    graphLatestRuntime(graphCount);
    return 0;
}
