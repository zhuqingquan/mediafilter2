/*
 * @file    test_graph_source.cpp
 * @brief   源节点测试：图内线程驱动 source 产帧，无需外部 push。
 */
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "test_harness.h"
#include "test_support.h"

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;

namespace
{

size_t pullVideoUntil(mediafilter_graph& graph, const std::string& port,
                      std::vector<VideoData::SPtr>& out, size_t expected, int timeoutMs = 10000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (out.size() < expected && std::chrono::steady_clock::now() < deadline)
    {
        graph.pullVideo(port, out, expected - out.size());
        if (out.size() >= expected)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return out.size();
}

size_t pullAudioUntil(mediafilter_graph& graph, const std::string& port,
                      std::vector<AudioData::SPtr>& out, size_t expected, int timeoutMs = 10000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (out.size() < expected && std::chrono::steady_clock::now() < deadline)
    {
        graph.pullAudio(port, out, expected - out.size());
        if (out.size() >= expected)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return out.size();
}

const mediafilter_graph::NodeStatistics* findStats(
    const std::vector<mediafilter_graph::NodeStatistics>& stats, const std::string& id)
{
    for (const auto& item : stats)
    {
        if (item.id == id)
            return &item;
    }
    return nullptr;
}

} // namespace

TEST_CASE(graph_video_source_drives_pipeline_without_push)
{
    mediafilter_graph graph;
    std::string error;

    const char* config = R"({
        "name": "video_source_pipeline",
        "nodes": [
            { "id": "src",  "type": "video.source",
              "params": { "width": 32, "height": 16, "fps": 100, "frames": 20 },
              "outputCapacity": 4 },
            { "id": "flip", "type": "video.flip", "params": { "axis": "horizontal" } },
            { "id": "out",  "type": "video.passthrough" }
        ],
        "edges": [
            { "from": "src",  "to": "flip" },
            { "from": "flip", "to": "out" }
        ]
    })";

    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.hasSources(MediaKind::Video));
    CHECK(!graph.hasSources(MediaKind::Audio));
    CHECK(graph.inputPorts(MediaKind::Video).empty());  // 源节点不算输入端口
    CHECK_EQ(graph.outputPorts(MediaKind::Video).size(), size_t(1));

    CHECK(graph.start());

    // 没有任何外部 push，仅靠图内线程驱动 source 产帧
    std::vector<VideoData::SPtr> outputs;
    CHECK_EQ(pullVideoUntil(graph, "out", outputs, 20), size_t(20));

    bool timestampsOk = true;
    for (size_t i = 0; i < outputs.size(); ++i)
    {
        if (outputs[i]->getRawData()->timestamp() != static_cast<int64_t>(i) * 10000)
        {
            timestampsOk = false;
            break;
        }
        if (outputs[i]->getRawData()->format().w != 32
            || outputs[i]->getRawData()->format().h != 16)
        {
            timestampsOk = false;
            break;
        }
    }
    CHECK(timestampsOk);

    // 图案是移动竖条，第一帧竖条在左侧（x=0..4），水平镜像后应出现在右侧
    CHECK_EQ(int(outputs[0]->getRawData()->planeData(0)[31]), 235);
    CHECK_EQ(int(outputs[0]->getRawData()->planeData(0)[0]), 192);

    const auto stats = graph.statistics();
    const auto* sourceStats = findStats(stats, "src");
    CHECK(sourceStats != nullptr);
    if (sourceStats != nullptr)
    {
        CHECK(sourceStats->produceCalls > 0);
        CHECK_EQ(sourceStats->outputFrames, uint64_t(20));
    }

    const auto* flipStats = findStats(stats, "flip");
    CHECK(flipStats != nullptr);
    if (flipStats != nullptr)
        CHECK_EQ(flipStats->processedFrames, uint64_t(20));

    // source 达到 frames 上限后应停止产帧
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    VideoData::SPtr extra;
    CHECK(!graph.pullVideo("out", extra));

    // 源节点不是输入端口，外部 push 应被拒绝
    CHECK_EQ(graph.pushVideo("src", outputs[0]), int(MF_ERR_INVALID_ARG));

    graph.stop();
}

TEST_CASE(graph_audio_source_drives_pipeline_without_push)
{
    mediafilter_graph graph;
    std::string error;

    const char* config = R"({
        "name": "audio_source_pipeline",
        "nodes": [
            { "id": "asrc", "type": "audio.source",
              "params": { "samplerate": 48000, "channels": 2, "samplesPerFrame": 480,
                          "frames": 10, "frequency": 440 },
              "outputCapacity": 4 },
            { "id": "gain", "type": "audio.gain", "params": { "gain": 0.5 } },
            { "id": "aout", "type": "audio.passthrough" }
        ],
        "edges": [
            { "from": "asrc", "to": "gain" },
            { "from": "gain", "to": "aout" }
        ]
    })";

    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.hasSources(MediaKind::Audio));
    CHECK(graph.inputPorts(MediaKind::Audio).empty());
    CHECK(graph.start());

    std::vector<AudioData::SPtr> outputs;
    CHECK_EQ(pullAudioUntil(graph, "aout", outputs, 10), size_t(10));

    bool audioOk = true;
    for (size_t i = 0; i < outputs.size(); ++i)
    {
        const auto& pcm = outputs[i]->getRawData();
        if (pcm->sampleRate() != 48000 || pcm->channels() != 2
            || pcm->sampleCountPerChannel() != 480
            || pcm->timestamp() != static_cast<uint64_t>(i) * 10)
        {
            audioOk = false;
            break;
        }
    }
    CHECK(audioOk);

    // 增益 0.5 应已生效：第二个采样约为 345（原始正弦约 690）
    const auto* samples = reinterpret_cast<const int16_t*>(outputs[0]->getRawData()->data());
    CHECK(std::abs(static_cast<int>(samples[2]) - 345) <= 3);

    const auto stats = graph.statistics();
    const auto* sourceStats = findStats(stats, "asrc");
    CHECK(sourceStats != nullptr);
    if (sourceStats != nullptr)
        CHECK_EQ(sourceStats->outputFrames, uint64_t(10));

    graph.stop();
}

TEST_CASE(graph_source_respects_output_backpressure)
{
    mediafilter_graph graph;
    std::string error;

    const char* config = R"({
        "nodes": [
            { "id": "src", "type": "video.source",
              "params": { "width": 16, "height": 16, "fps": 1000, "frames": 100 },
              "outputCapacity": 2 }
        ]
    })";

    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.start());

    // 没有消费者：源节点的输出达到上限后应停止产帧
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(graph.backlog() <= 2);

    auto stats = graph.statistics();
    const auto* sourceStats = findStats(stats, "src");
    CHECK(sourceStats != nullptr);
    if (sourceStats != nullptr)
        CHECK_EQ(sourceStats->outputFrames, uint64_t(2));

    // 消费 2 帧后，源节点应再产出 2 帧
    std::vector<VideoData::SPtr> out;
    CHECK_EQ(graph.pullVideo("src", out), size_t(2));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    stats = graph.statistics();
    sourceStats = findStats(stats, "src");
    CHECK(sourceStats != nullptr);
    if (sourceStats != nullptr)
        CHECK_EQ(sourceStats->outputFrames, uint64_t(4));

    CHECK(graph.backlog() <= 2);

    graph.stop();
}

TEST_CASE(graph_source_cannot_have_upstream)
{
    mediafilter_graph graph;
    std::string error;

    const char* config = R"({
        "nodes": [
            { "id": "a",   "type": "video.passthrough" },
            { "id": "src", "type": "video.source" }
        ],
        "edges": [ { "from": "a", "to": "src" } ]
    })";

    CHECK(!graph.loadFromJson(config, &error));
    CHECK(error.find("源节点") != std::string::npos);
}

TEST_CASE(graph_mixed_source_and_external_input)
{
    mediafilter_graph graph;
    std::string error;

    // src 自产帧，ext 由外部 push，两路汇入同一个节点
    const char* config = R"({
        "nodes": [
            { "id": "src",  "type": "video.source",
              "params": { "width": 16, "height": 16, "fps": 200, "frames": 5 } },
            { "id": "ext",  "type": "video.passthrough" },
            { "id": "sink", "type": "video.passthrough" }
        ],
        "edges": [
            { "from": "src", "to": "sink" },
            { "from": "ext", "to": "sink" }
        ]
    })";

    CHECK(graph.loadFromJson(config, &error));

    // 只有 ext 是输入端口
    const auto inputs = graph.inputPorts(MediaKind::Video);
    CHECK_EQ(inputs.size(), size_t(1));
    CHECK_EQ(inputs[0], std::string("ext"));

    CHECK(graph.start());

    for (int i = 0; i < 3; ++i)
    {
        int result = MF_ERR_BUSY;
        for (int retry = 0; retry < 2000 && result == MF_ERR_BUSY; ++retry)
        {
            result = graph.pushVideo("ext", testsupport::makeVideoFrame(1000000 + i));
            if (result == MF_ERR_BUSY)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK_EQ(result, int(MF_SUCCESS));
    }

    std::vector<VideoData::SPtr> outputs;
    CHECK_EQ(pullVideoUntil(graph, "sink", outputs, 8), size_t(8));

    int fromSource = 0;
    int fromExternal = 0;
    for (const auto& frame : outputs)
    {
        const int64_t pts = frame->getRawData()->timestamp();
        if (pts >= 1000000)
            ++fromExternal;
        else
            ++fromSource;
    }
    CHECK_EQ(fromSource, 5);
    CHECK_EQ(fromExternal, 3);

    graph.stop();
}
