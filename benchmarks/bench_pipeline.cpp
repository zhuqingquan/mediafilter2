/*
 * @file    bench_pipeline.cpp
 * @brief   mediafilter2 基线性能测试。
 *
 *          输出四组数字：
 *            1. 1080p 帧深拷贝成本（cloneVideoFrame）
 *            2. 朴素 flip 在各分辨率下的耗时（对照 memcpy）
 *            3. Graph 三节点直通的单帧端到端延迟分位数
 *            4. Graph 三节点直通吞吐 & 1->2 扇出吞吐
 *
 *          建议用 Release 构建运行：
 *              cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release
 *              cmake --build build-rel
 *              ./build-rel/mediafilter2_bench
 *
 *          注意：这是「当前实现」的基线，用于发现瓶颈方向，不是最终 SLO。
 */
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;
using Clock = std::chrono::steady_clock;

namespace
{

VideoData::SPtr makeFrame(int width, int height, int64_t pts)
{
    auto picture = std::make_shared<PictureRaw>();
    const PICTURE_FORMAT format(width, height, PIXFMT_E_I420);
    if (!picture->allocData(format))
        return nullptr;

    std::memset(picture->data(), 0x40, picture->size());
    picture->setTimestamp(pts);
    return std::make_shared<VideoData>(picture);
}

double elapsedMs(const Clock::time_point& start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void benchClone()
{
    const int width = 1920;
    const int height = 1080;
    auto source = makeFrame(width, height, 0);

    const int count = 100;
    const auto start = Clock::now();
    for (int i = 0; i < count; ++i)
    {
        auto copy = cloneVideoFrame(source);
        if (!copy)
            return;
    }

    const double ms = elapsedMs(start);
    const double bytes = static_cast<double>(width) * height * 3 / 2;
    std::printf("[copy] 1080p cloneVideoFrame: %.3f ms/frame (%.1f GB/s)\n",
                ms / count, bytes * count / (ms / 1000.0) / 1e9);
}

void benchFlip()
{
    struct Size
    {
        int width;
        int height;
    };
    const Size sizes[] = {{1280, 720}, {1920, 1080}, {3840, 2160}};
    const int count = 30;

    for (const Size& size : sizes)
    {
        VideoFlipFilter flip(VideoFlipFilter::Axis::Horizontal);
        const auto start = Clock::now();
        for (int i = 0; i < count; ++i)
        {
            auto frame = makeFrame(size.width, size.height, i);
            flip.push(frame);
            flip.process(1);
            VideoData::SPtr output;
            flip.pull(output);
        }
        const double ms = elapsedMs(start) / count;

        // 同尺寸 memcpy 参考
        auto source = makeFrame(size.width, size.height, 0);
        auto destination = std::make_shared<PictureRaw>();
        destination->allocData(source->getRawData()->format());
        const auto copyStart = Clock::now();
        for (int i = 0; i < count; ++i)
        {
            std::memcpy(destination->data(), source->getRawData()->data(),
                        source->getRawData()->size());
        }
        const double copyMs = elapsedMs(copyStart) / count;

        std::printf("[flip] %dx%d: %.2f ms/frame (%.0f fps single-thread), memcpy %.3f ms\n",
                    size.width, size.height, ms, 1000.0 / ms, copyMs);
    }
}

void benchGraphLatency()
{
    const char* config = R"({
        "nodes": [
            { "id": "a", "type": "video.passthrough", "inputCapacity": 64, "outputCapacity": 64 },
            { "id": "b", "type": "video.passthrough", "inputCapacity": 64, "outputCapacity": 64 },
            { "id": "c", "type": "video.passthrough", "inputCapacity": 64, "outputCapacity": 64 }
        ],
        "edges": [ { "from": "a", "to": "b" }, { "from": "b", "to": "c" } ]
    })";

    mediafilter_graph graph;
    std::string error;
    if (!graph.loadFromJson(config, &error))
    {
        std::printf("[graph] load failed: %s\n", error.c_str());
        return;
    }
    if (!graph.start())
        return;

    const int count = 1000;
    std::vector<double> latencies;
    latencies.reserve(count);
    for (int i = 0; i < count; ++i)
    {
        auto frame = makeFrame(1920, 1080, i);
        const auto start = Clock::now();

        int result = MF_ERR_BUSY;
        while (result == MF_ERR_BUSY)
        {
            result = graph.pushVideo("a", frame);
            if (result == MF_ERR_BUSY)
                std::this_thread::yield();
        }

        VideoData::SPtr output;
        while (!graph.pullVideo("c", output))
            std::this_thread::yield();

        latencies.push_back(
            std::chrono::duration<double, std::micro>(Clock::now() - start).count());
    }

    std::sort(latencies.begin(), latencies.end());
    auto percentile = [&latencies](double p) {
        return latencies[std::min(latencies.size() - 1, static_cast<size_t>(p * latencies.size()))];
    };
    double sum = 0.0;
    for (double value : latencies)
        sum += value;

    std::printf("[graph] 1080p 3-node single-frame latency: avg=%.1f us p50=%.1f p99=%.1f max=%.1f us\n",
                sum / latencies.size(), percentile(0.50), percentile(0.99), latencies.back());

    graph.stop();
}

void benchGraphThroughput()
{
    const char* config = R"({
        "nodes": [
            { "id": "a", "type": "video.passthrough", "inputCapacity": 256, "outputCapacity": 256 },
            { "id": "b", "type": "video.passthrough", "inputCapacity": 256, "outputCapacity": 256 },
            { "id": "c", "type": "video.passthrough", "inputCapacity": 256, "outputCapacity": 256 }
        ],
        "edges": [ { "from": "a", "to": "b" }, { "from": "b", "to": "c" } ]
    })";

    mediafilter_graph graph;
    std::string error;
    if (!graph.loadFromJson(config, &error) || !graph.start())
        return;

    auto frame = makeFrame(1920, 1080, 0);
    const int count = 20000;
    int pushed = 0;
    int pulled = 0;

    const auto start = Clock::now();
    while (pulled < count)
    {
        if (pushed < count)
        {
            if (graph.pushVideo("a", frame) == MF_SUCCESS)
                ++pushed;
        }
        VideoData::SPtr output;
        while (graph.pullVideo("c", output))
            ++pulled;
        std::this_thread::yield();
    }
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();

    std::printf("[graph] 3-node passthrough: %.0f frames/s (%.2f us/frame)\n",
                count / seconds, seconds * 1e6 / count);

    graph.stop();
}

void benchFanout()
{
    const char* config = R"({
        "nodes": [
            { "id": "src",   "type": "video.passthrough", "inputCapacity": 64, "outputCapacity": 64 },
            { "id": "flip",  "type": "video.flip" },
            { "id": "plain", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "src", "to": "flip" }, { "from": "src", "to": "plain" } ]
    })";

    mediafilter_graph graph;
    std::string error;
    if (!graph.loadFromJson(config, &error) || !graph.start())
        return;

    const int count = 300;
    const auto start = Clock::now();
    for (int i = 0; i < count; ++i)
    {
        auto frame = makeFrame(1920, 1080, i);

        int result = MF_ERR_BUSY;
        while (result == MF_ERR_BUSY)
        {
            result = graph.pushVideo("src", frame);
            if (result == MF_ERR_BUSY)
                std::this_thread::yield();
        }

        int got = 0;
        while (got < 2)
        {
            VideoData::SPtr output;
            if (graph.pullVideo("flip", output))
                ++got;
            if (graph.pullVideo("plain", output))
                ++got;
            std::this_thread::yield();
        }
    }
    const double ms = elapsedMs(start);

    std::printf("[graph] 1080p 1->2 fanout: %.1f source-frames/s, %.2f ms/source-frame\n",
                count / (ms / 1000.0), ms / count);

    graph.stop();
}

} // namespace

int main()
{
    std::printf("mediafilter2 baseline benchmark (Release build recommended)\n\n");

    benchClone();
    benchFlip();
    benchGraphLatency();
    benchGraphThroughput();
    benchFanout();

    return 0;
}
