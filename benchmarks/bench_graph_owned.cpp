/*
 * @file    bench_graph_owned.cpp
 * @brief   Graph-owned EdgeQueue vs 节点队列 SPSC。
 *
 *          3 节点 passthrough，外部单生产者/单消费者，serial。
 *          Graph-owned 路径每条边一个 SPSC，节点 processFrame/emit 直连。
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
    "executor": { "profile": "serial" },
    "runtime": {
        "mode": "throughput",
        "queue": %s
    },
    "nodes": [
        { "id": "a", "type": "video.passthrough", "inputCapacity": 256, "outputCapacity": 256 },
        { "id": "b", "type": "video.passthrough", "inputCapacity": 256, "outputCapacity": 256 },
        { "id": "c", "type": "video.passthrough", "inputCapacity": 256, "outputCapacity": 256 }
    ],
    "edges": [ { "from": "a", "to": "b" }, { "from": "b", "to": "c" } ]
})";

struct Result
{
    double fps = 0.0;
    double usPerFrame = 0.0;
};

Result run(const char* queueConfig, int count)
{
    char config[2048];
    std::snprintf(config, sizeof(config), configTemplate, queueConfig);

    mediafilter_graph graph;
    std::string error;
    if (!graph.loadFromJson(config, &error) || !graph.start())
    {
        std::printf("start failed: %s\n", error.c_str());
        return {};
    }

    auto frame = makeFrame();
    std::atomic<bool> start{false};
    std::thread producer([&]() {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();
        for (int i = 0; i < count; ++i)
        {
            while (graph.pushVideo("a", frame) == MF_ERR_BUSY)
                std::this_thread::yield();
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
    return result;
}

const char* fanoutTemplate = R"({
    "executor": { "profile": "serial" },
    "runtime": { "mode": "throughput", "queue": %s },
    "nodes": [
        { "id": "a", "type": "video.passthrough", "inputCapacity": 256, "outputCapacity": 256 },
        { "id": "b", "type": "video.passthrough", "inputCapacity": 256, "outputCapacity": 256 },
        { "id": "c", "type": "video.passthrough", "inputCapacity": 256, "outputCapacity": 256 }
    ],
    "edges": [ { "from": "a", "to": "b" }, { "from": "a", "to": "c" } ]
})";

Result runFanout(const char* queueConfig, int count)
{
    char config[2048];
    std::snprintf(config, sizeof(config), fanoutTemplate, queueConfig);

    mediafilter_graph graph;
    std::string error;
    if (!graph.loadFromJson(config, &error) || !graph.start())
        return {};

    auto frame = makeFrame();
    std::atomic<bool> start{false};
    std::thread producer([&]() {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();
        for (int i = 0; i < count; ++i)
        {
            while (graph.pushVideo("a", frame) == MF_ERR_BUSY)
                std::this_thread::yield();
        }
    });

    const auto begin = Clock::now();
    start.store(true, std::memory_order_release);
    size_t bCount = 0;
    size_t cCount = 0;
    while (bCount < static_cast<size_t>(count) || cCount < static_cast<size_t>(count))
    {
        std::vector<VideoData::SPtr> batch;
        graph.pullVideo("b", batch, 32);
        bCount += batch.size();
        batch.clear();
        graph.pullVideo("c", batch, 32);
        cCount += batch.size();
    }
    producer.join();
    const double seconds = std::chrono::duration<double>(Clock::now() - begin).count();
    graph.stop();
    return {count / seconds, seconds * 1e6 / count};
}

Result median(std::vector<Result> values)
{
    std::sort(values.begin(), values.end(),
              [](const Result& a, const Result& b) { return a.usPerFrame < b.usPerFrame; });
    return values[values.size() / 2];
}

} // namespace

int main(int argc, char** argv)
{
    const int count = argc > 1 ? std::atoi(argv[1]) : 500000;
    const int repetitions = 3;

    std::vector<Result> nodeQueue;
    std::vector<Result> graphQueue;
    for (int i = 0; i < repetitions; ++i)
    {
        std::printf("running node-spsc #%d\n", i + 1);
        std::fflush(stdout);
        nodeQueue.push_back(run(R"({ "capacity": 256, "policy": "block", "backend": "spsc" })", count));
        std::printf("running graph-owned #%d\n", i + 1);
        std::fflush(stdout);
        graphQueue.push_back(run(R"({ "capacity": 256, "policy": "block", "owner": "graph" })", count));
    }

    const Result node = median(nodeQueue);
    const Result owned = median(graphQueue);

    std::printf("\n3-node passthrough, serial, count=%d\n", count);
    std::printf("%-12s %12s %12s\n", "queue", "frames/s", "us/frame");
    std::printf("%-12s %12.0f %12.3f\n", "node-spsc", node.fps, node.usPerFrame);
    std::printf("%-12s %12.0f %12.3f\n", "graph-owned", owned.fps, owned.usPerFrame);
    if (owned.usPerFrame > 0.0)
        std::printf("speedup: %.2fx\n", node.usPerFrame / owned.usPerFrame);

    std::vector<Result> nodeFanout;
    std::vector<Result> ownedFanout;
    for (int i = 0; i < repetitions; ++i)
    {
        nodeFanout.push_back(runFanout(
            R"({ "capacity": 256, "policy": "block", "backend": "spsc" })", count));
        ownedFanout.push_back(runFanout(
            R"({ "capacity": 256, "policy": "block", "owner": "graph", "shareFanout": true })",
            count));
    }
    const Result nodeFan = median(nodeFanout);
    const Result ownedFan = median(ownedFanout);
    std::printf("\n1->2 fanout, serial, count=%d source frames\n", count);
    std::printf("%-12s %12s %12s\n", "queue", "frames/s", "us/frame");
    std::printf("%-12s %12.0f %12.3f\n", "node-spsc", nodeFan.fps, nodeFan.usPerFrame);
    std::printf("%-12s %12.0f %12.3f\n", "graph-owned", ownedFan.fps, ownedFan.usPerFrame);
    if (ownedFan.usPerFrame > 0.0)
        std::printf("speedup: %.2fx\n", nodeFan.usPerFrame / ownedFan.usPerFrame);
    return 0;
}
