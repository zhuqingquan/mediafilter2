/*
 * @file    test_async_source.cpp
 * @brief   异步源（内部采集线程 + 双缓冲 + 帧池）测试。
 */
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "test_harness.h"

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;

TEST_CASE(async_source_direct_produce)
{
    AsyncVideoSourceFilter source("async_src", 64, 48, 200, 40, 8, 2);
    source.startNode();
    CHECK(source.captureRunning());

    std::vector<VideoData::SPtr> frames;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);

    while (frames.size() < 40 && std::chrono::steady_clock::now() < deadline)
    {
        if (source.produce() == MF_SUCCESS)
        {
            VideoData::SPtr output;
            while (source.pull(output))
                frames.push_back(output);
        }
        else
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    CHECK_EQ(frames.size(), size_t(40));

    bool valid = true;
    int64_t lastPts = -1;
    for (const auto& frame : frames)
    {
        const auto& picture = frame->getRawData();
        if (!picture || picture->format().w != 64 || picture->format().h != 48
            || picture->data() == nullptr || picture->timestamp() < lastPts)
        {
            valid = false;
            break;
        }
        lastPts = picture->timestamp();
    }
    CHECK(valid);

    CHECK(source.publishedFrames() >= 40);

    source.stopNode();
    CHECK(!source.captureRunning());
}

TEST_CASE(async_source_graph)
{
    const char* config = R"({
        "name": "async_source_graph",
        "nodes": [
            { "id": "src", "type": "video.async_source",
              "params": { "width": 64, "height": 48, "fps": 200, "frames": 30,
                          "poolSize": 8, "bufferCapacity": 2 } },
            { "id": "flip", "type": "video.flip", "params": { "axis": "horizontal" } },
            { "id": "out", "type": "video.passthrough" }
        ],
        "edges": [
            { "from": "src",  "to": "flip" },
            { "from": "flip", "to": "out" }
        ]
    })";

    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.hasSources(MediaKind::Video));
    CHECK(graph.inputPorts(MediaKind::Video).empty());

    auto source = std::dynamic_pointer_cast<AsyncVideoSourceFilter>(graph.videoFilter("src"));
    CHECK(source != nullptr);

    CHECK(graph.start());
    CHECK(source->captureRunning());

    std::vector<VideoData::SPtr> outputs;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (outputs.size() < 30 && std::chrono::steady_clock::now() < deadline)
    {
        graph.pullVideo("out", outputs);
        if (outputs.size() < 30)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    CHECK_EQ(outputs.size(), size_t(30));
    for (const auto& frame : outputs)
    {
        CHECK(frame->getRawData() != nullptr);
        CHECK_EQ(frame->getRawData()->format().w, 64);
    }

    graph.stop();
    CHECK(!source->captureRunning());
    CHECK(!graph.isRunning());

    // 采集线程已停止，不应再有新帧
    const uint64_t published = source->publishedFrames();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ(source->publishedFrames(), published);
}

TEST_CASE(async_source_pool_recycles)
{
    AsyncVideoSourceFilter source("async_pool", 64, 48, 200, 20, 4, 2);
    source.startNode();

    std::vector<VideoData::SPtr> frames;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (frames.size() < 20 && std::chrono::steady_clock::now() < deadline)
    {
        if (source.produce() == MF_SUCCESS)
        {
            VideoData::SPtr output;
            while (source.pull(output))
                frames.push_back(output);
        }
        else
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    source.stopNode();

    CHECK_EQ(frames.size(), size_t(20));

    // 释放所有帧后，帧池应回收大部分 buffer（允许输出队列里残留少量）
    frames.clear();
    CHECK(source.poolFreeCount() >= 1);
    CHECK(source.poolFreeCount() <= 8);
}
