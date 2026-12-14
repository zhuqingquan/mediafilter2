/*
 * @file    bench_graph_queues.cpp
 * @brief   Graph 单链路的 mutex queue vs SPSC RingBuffer 对比。
 *
 *          同一份 3 节点 passthrough 拓扑、同一帧对象，仅切换
 *          runtime.queue.backend。生产者/消费者各一个线程，避免把逐帧
 *          外部 handshake 的轮询延迟算成吞吐。
 *
 *          Release:
 *              ./build-rel/mediafilter2_graph_queue_bench [count]
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;
using Clock = std::chrono::steady_clock;

namespace
{

VideoData::SPtr makeFrame()
{
    auto picture = std::make_shared<PictureRaw>();
    if (!picture->allocData(PICTURE_FORMAT(1920, 1080, PIXFMT_E_I420)))
        return nullptr;
    std::memset(picture->data(), 0x40, picture->size());
    return std::make_shared<VideoData>(picture);
}

const char* configTemplate = R"({
    "executor": { "profile": "%s" },
    "runtime": {
        "mode": "throughput",
        "queue": { "capacity": 256, "policy": "block", "backend": "%s" }
    },
    "nodes": [
        { "id": "a", "type": "video.passthrough" },
        { "id": "b", "type": "video.passthrough" },
        { "id": "c", "type": "video.passthrough" }
    ],
    "edges": [ { "from": "a", "to": "b" }, { "from": "b", "to": "c" } ]
})";

struct Result
{
    double fps = 0.0;
    double usPerFrame = 0.0;
    size_t pulled = 0;
};

Result run(const char* profile, const char* backend, int count)
{
    char config[2048];
    std::snprintf(config, sizeof(config), configTemplate, profile, backend);

    mediafilter_graph graph;
    std::string error;
    if (!graph.loadFromJson(config, &error))
    {
        std::printf("load %s/%s failed: %s\n", profile, backend, error.c_str());
        return {};
    }
    if (!graph.start())
    {
        std::printf("start %s/%s failed\n", profile, backend);
        return {};
    }

    auto frame = makeFrame();
    std::atomic<bool> start{false};
    std::atomic<uint64_t> pushed{0};

    std::thread producer([&]() {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();
        for (int i = 0; i < count; ++i)
        {
            while (graph.pushVideo("a", frame) == MF_ERR_BUSY)
                std::this_thread::yield();
            pushed.fetch_add(1, std::memory_order_relaxed);
        }
    });

    const auto begin = Clock::now();
    start.store(true, std::memory_order_release);

    size_t pulled = 0;
    while (pulled < static_cast<size_t>(count))
    {
        std::vector<VideoData::SPtr> batch;
        graph.pullVideo("c", batch, 32);
        pulled += batch.size();
        if (batch.empty())
            std::this_thread::yield();
    }

    producer.join();
    const double seconds = std::chrono::duration<double>(Clock::now() - begin).count();
    graph.stop();

    Result result;
    result.fps = count / seconds;
    result.usPerFrame = seconds * 1e6 / count;
    result.pulled = pulled;
    return result;
}

} // namespace

int main(int argc, char** argv)
{
    const int count = argc > 1 ? std::atoi(argv[1]) : 500000;
    const char* onlyProfile = argc > 2 ? argv[2] : nullptr;
    const int repetitions = 3;

    std::printf("mediafilter2 graph queue benchmark\n");
    std::printf("3-node passthrough, 1080p handle, count=%d, median of %d\n",
                count, repetitions);

    for (const char* profile : {"serial", "per-stage"})
    {
        if (onlyProfile != nullptr && std::strcmp(profile, onlyProfile) != 0)
            continue;
        std::vector<Result> mutexResults;
        std::vector<Result> spscResults;

        for (int i = 0; i < repetitions; ++i)
        {
            std::printf("running %s/mutex #%d\n", profile, i + 1);
            std::fflush(stdout);
            mutexResults.push_back(run(profile, "mutex", count));
            std::printf("running %s/spsc #%d\n", profile, i + 1);
            std::fflush(stdout);
            spscResults.push_back(run(profile, "spsc", count));
        }

        auto median = [](std::vector<Result>& values) {
            std::sort(values.begin(), values.end(),
                      [](const Result& a, const Result& b) {
                          return a.usPerFrame < b.usPerFrame;
                      });
            return values[values.size() / 2];
        };

        const Result mutex = median(mutexResults);
        const Result spsc = median(spscResults);

        std::printf("\n[%s]\n", profile);
        std::printf("%-8s %12s %12s %12s\n", "backend", "frames/s", "us/frame", "pulled");
        std::printf("%-8s %12.0f %12.3f %12zu\n", "mutex", mutex.fps,
                    mutex.usPerFrame, mutex.pulled);
        std::printf("%-8s %12.0f %12.3f %12zu\n", "spsc", spsc.fps,
                    spsc.usPerFrame, spsc.pulled);
        if (mutex.usPerFrame > 0.0)
            std::printf("speedup: %.2fx\n", mutex.usPerFrame / spsc.usPerFrame);
    }

    return 0;
}
