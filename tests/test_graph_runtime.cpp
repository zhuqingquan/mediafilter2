/*
 * @file    test_graph_runtime.cpp
 * @brief   Graph 运行时测试：启动驱动线程、push/pull、扇出、多输入、生命周期。
 */
#include <chrono>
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

const char* kAvRuntimeGraph = R"({
    "name": "runtime",
    "nodes": [
        { "id": "vin",  "type": "video.passthrough", "inputCapacity": 4, "outputCapacity": 4 },
        { "id": "flip", "type": "video.flip", "params": { "axis": "horizontal" } },
        { "id": "vout", "type": "video.passthrough" },
        { "id": "ain",  "type": "audio.gain", "params": { "gain": 0.5 } },
        { "id": "aout", "type": "audio.passthrough" }
    ],
    "edges": [
        { "from": "vin",  "to": "flip" },
        { "from": "flip", "to": "vout" },
        { "from": "ain",  "to": "aout" }
    ]
})";

const char* kFanoutGraph = R"({
    "name": "fanout",
    "nodes": [
        { "id": "vin",    "type": "video.passthrough" },
        { "id": "mirror", "type": "video.flip", "params": { "axis": "horizontal" } },
        { "id": "plain",  "type": "video.passthrough" }
    ],
    "edges": [
        { "from": "vin", "to": "mirror" },
        { "from": "vin", "to": "plain" }
    ]
})";

const char* kMultiInputGraph = R"({
    "name": "multi_input",
    "nodes": [
        { "id": "a",    "type": "video.passthrough" },
        { "id": "b",    "type": "video.passthrough" },
        { "id": "sink", "type": "video.passthrough" }
    ],
    "edges": [
        { "from": "a", "to": "sink" },
        { "from": "b", "to": "sink" }
    ]
})";

VideoData::SPtr makeGradientFrame(int64_t pts)
{
    auto picture = std::make_shared<PictureRaw>();
    PICTURE_FORMAT format(16, 8, PIXFMT_E_I420);
    if (!picture->allocData(format))
        return nullptr;

    PictureRaw::PlaneInfo yPlane;
    if (!picture->planeInfo(0, yPlane))
        return nullptr;

    for (int y = 0; y < yPlane.height; ++y)
    {
        for (int x = 0; x < yPlane.width; ++x)
            yPlane.data[y * yPlane.stride + x] = static_cast<uint8_t>(x * 16);
    }

    picture->setTimestamp(pts);
    return std::make_shared<VideoData>(picture);
}

bool pushVideoUntil(mediafilter_graph& graph, const std::string& port,
                    const VideoData::SPtr& frame, int timeoutMs = 5000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        const int result = graph.pushVideo(port, frame);
        if (result == MF_SUCCESS)
            return true;
        if (result != MF_ERR_BUSY)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

bool pushAudioUntil(mediafilter_graph& graph, const std::string& port,
                    const AudioData::SPtr& frame, int timeoutMs = 5000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        const int result = graph.pushAudio(port, frame);
        if (result == MF_SUCCESS)
            return true;
        if (result != MF_ERR_BUSY)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

bool pushVideoWhileDraining(mediafilter_graph& graph,
                            const std::string& inputPort,
                            const std::string& outputPort,
                            const VideoData::SPtr& frame,
                            std::vector<VideoData::SPtr>& drain,
                            int timeoutMs = 5000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        const int result = graph.pushVideo(inputPort, frame);
        if (result == MF_SUCCESS)
            return true;
        if (result != MF_ERR_BUSY)
            return false;
        // 图有容量上限，边推边取，避免整体流水线被背压卡死
        graph.pullVideo(outputPort, drain);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

bool pushAudioWhileDraining(mediafilter_graph& graph,
                            const std::string& inputPort,
                            const std::string& outputPort,
                            const AudioData::SPtr& frame,
                            std::vector<AudioData::SPtr>& drain,
                            int timeoutMs = 5000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        const int result = graph.pushAudio(inputPort, frame);
        if (result == MF_SUCCESS)
            return true;
        if (result != MF_ERR_BUSY)
            return false;
        graph.pullAudio(outputPort, drain);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

size_t pullVideoUntil(mediafilter_graph& graph, const std::string& port,
                      std::vector<VideoData::SPtr>& out, size_t expected, int timeoutMs = 5000)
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
                      std::vector<AudioData::SPtr>& out, size_t expected, int timeoutMs = 5000)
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

bool waitIdle(mediafilter_graph& graph, int timeoutMs = 5000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (graph.idle())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return graph.idle();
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

TEST_CASE(graph_runtime_video_and_audio)
{
    mediafilter_graph graph;
    std::string error;

    CHECK(graph.loadFromJson(kAvRuntimeGraph, &error));
    CHECK(graph.start());
    CHECK(graph.isRunning());

    const int videoFrames = 100;
    const int audioFrames = 30;

    std::vector<VideoData::SPtr> videoOut;
    std::vector<AudioData::SPtr> audioOut;

    bool pushedAll = true;
    for (int i = 0; i < videoFrames; ++i)
    {
        if (!pushVideoWhileDraining(graph, "vin", "vout", makeGradientFrame(i), videoOut))
        {
            pushedAll = false;
            break;
        }
    }
    CHECK(pushedAll);

    pushedAll = true;
    for (int i = 0; i < audioFrames; ++i)
    {
        if (!pushAudioWhileDraining(graph, "ain", "aout", testsupport::makeAudioFrame(i), audioOut))
        {
            pushedAll = false;
            break;
        }
    }
    CHECK(pushedAll);

    CHECK_EQ(pullVideoUntil(graph, "vout", videoOut, static_cast<size_t>(videoFrames)),
             static_cast<size_t>(videoFrames));

    bool ordered = true;
    for (size_t i = 0; i < videoOut.size(); ++i)
    {
        if (videoOut[i]->getRawData()->timestamp() != static_cast<int64_t>(i))
        {
            ordered = false;
            break;
        }
    }
    CHECK(ordered);

    CHECK_EQ(pullAudioUntil(graph, "aout", audioOut, static_cast<size_t>(audioFrames)),
             static_cast<size_t>(audioFrames));

    ordered = true;
    for (size_t i = 0; i < audioOut.size(); ++i)
    {
        if (audioOut[i]->getRawData()->timestamp() != static_cast<uint64_t>(i))
        {
            ordered = false;
            break;
        }
    }
    CHECK(ordered);

    CHECK(waitIdle(graph));
    CHECK_EQ(graph.backlog(), size_t(0));

    const auto stats = graph.statistics();
    CHECK_EQ(stats.size(), size_t(5));

    const auto* flipStats = findStats(stats, "flip");
    CHECK(flipStats != nullptr);
    if (flipStats != nullptr)
    {
        CHECK_EQ(flipStats->processedFrames, static_cast<uint64_t>(videoFrames));
        CHECK_EQ(flipStats->outputFrames, static_cast<uint64_t>(videoFrames));
    }

    const auto* gainStats = findStats(stats, "ain");
    CHECK(gainStats != nullptr);
    if (gainStats != nullptr)
    {
        CHECK_EQ(gainStats->processedFrames, static_cast<uint64_t>(audioFrames));
    }

    // 推送到非输入端口 / 错误类型应被拒绝
    CHECK_EQ(graph.pushVideo("flip", makeGradientFrame(0)), int(MF_ERR_INVALID_ARG));
    CHECK_EQ(graph.pushAudio("vin", testsupport::makeAudioFrame(0)), int(MF_ERR_INVALID_ARG));

    // 从非输出端口拉取应被拒绝
    VideoData::SPtr unexpected;
    CHECK(!graph.pullVideo("flip", unexpected));

    graph.stop();
    CHECK(!graph.isRunning());
}

TEST_CASE(graph_runtime_fanout_copies_frames)
{
    mediafilter_graph graph;
    std::string error;

    CHECK(graph.loadFromJson(kFanoutGraph, &error));
    CHECK(graph.start());

    const int frameCount = 5;
    for (int i = 0; i < frameCount; ++i)
        CHECK(pushVideoUntil(graph, "vin", makeGradientFrame(i)));

    std::vector<VideoData::SPtr> mirrored;
    std::vector<VideoData::SPtr> plain;
    CHECK_EQ(pullVideoUntil(graph, "mirror", mirrored, static_cast<size_t>(frameCount)),
             static_cast<size_t>(frameCount));
    CHECK_EQ(pullVideoUntil(graph, "plain", plain, static_cast<size_t>(frameCount)),
             static_cast<size_t>(frameCount));

    CHECK_EQ(mirrored.size(), plain.size());

    // 两个分支必须是独立对象
    CHECK(mirrored[0].get() != plain[0].get());
    CHECK(mirrored[0]->getRawData().get() != plain[0]->getRawData().get());

    // 镜像分支首像素来自原图最右侧（15 * 16 = 240），透传分支保持最左侧 0
    const uint8_t mirroredFirst = mirrored[0]->getRawData()->planeData(0)[0];
    const uint8_t plainFirst = plain[0]->getRawData()->planeData(0)[0];
    CHECK_EQ(int(mirroredFirst), 240);
    CHECK_EQ(int(plainFirst), 0);

    // 时间戳在拷贝后保持不变
    CHECK_EQ(mirrored[3]->getRawData()->timestamp(), int64_t(3));
    CHECK_EQ(plain[3]->getRawData()->timestamp(), int64_t(3));

    graph.stop();
}

TEST_CASE(graph_runtime_multi_input)
{
    mediafilter_graph graph;
    std::string error;

    CHECK(graph.loadFromJson(kMultiInputGraph, &error));
    CHECK(graph.start());

    for (int i = 0; i < 3; ++i)
        CHECK(pushVideoUntil(graph, "a", makeGradientFrame(i)));
    for (int i = 100; i < 102; ++i)
        CHECK(pushVideoUntil(graph, "b", makeGradientFrame(i)));

    std::vector<VideoData::SPtr> out;
    CHECK_EQ(pullVideoUntil(graph, "sink", out, 5), size_t(5));

    int fromA = 0;
    int fromB = 0;
    for (const auto& frame : out)
    {
        const int64_t pts = frame->getRawData()->timestamp();
        if (pts < 100)
            ++fromA;
        else
            ++fromB;
    }
    CHECK_EQ(fromA, 3);
    CHECK_EQ(fromB, 2);

    graph.stop();
}

TEST_CASE(graph_lifecycle)
{
    mediafilter_graph graph;
    std::string error;

    CHECK(!graph.start());  // 未加载

    CHECK(graph.loadFromJson(kAvRuntimeGraph, &error));
    CHECK(graph.start());
    CHECK(!graph.start());  // 重复启动

    error.clear();
    CHECK(!graph.loadFromJson(kAvRuntimeGraph, &error));  // 运行中不能重新加载
    CHECK(!error.empty());

    graph.stop();
    CHECK(!graph.isRunning());

    CHECK(graph.start());  // 可重新启动
    CHECK(graph.isRunning());
    graph.stop();

    graph.clear();
    CHECK(!graph.isLoaded());
    CHECK_EQ(graph.nodeCount(), size_t(0));
    CHECK(!graph.start());
}

TEST_CASE(graph_audio_only_has_no_video_thread)
{
    mediafilter_graph graph;
    std::string error;

    const char* config = R"({
        "nodes": [
            { "id": "ain",  "type": "audio.gain", "params": { "gain": 0.25 } },
            { "id": "aout", "type": "audio.passthrough" }
        ],
        "edges": [ { "from": "ain", "to": "aout" } ]
    })";

    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.start());
    CHECK(graph.isRunning());
    CHECK(graph.inputPorts(MediaKind::Video).empty());
    CHECK(graph.outputPorts(MediaKind::Video).empty());

    CHECK(pushAudioUntil(graph, "ain", testsupport::makeAudioFrame(1)));

    std::vector<AudioData::SPtr> out;
    CHECK_EQ(pullAudioUntil(graph, "aout", out, 1), size_t(1));
    CHECK_EQ(out[0]->getRawData()->sampleCountPerChannel(), uint32_t(480));

    graph.stop();
}

TEST_CASE(frame_clone_is_deep_copy)
{
    auto original = makeGradientFrame(11);
    CHECK(original != nullptr);

    auto copy = cloneVideoFrame(original);
    CHECK(copy != nullptr);
    CHECK(copy.get() != original.get());
    CHECK(copy->getRawData().get() != original->getRawData().get());

    // 修改原帧不影响副本
    original->getRawData()->data()[0] = 200;
    CHECK_EQ(int(copy->getRawData()->data()[0]), 0);
    CHECK_EQ(copy->getRawData()->timestamp(), int64_t(11));

    auto audio = testsupport::makeAudioFrame(7);
    auto audioCopy = cloneAudioFrame(audio);
    CHECK(audioCopy != nullptr);
    CHECK(audioCopy->getRawData().get() != audio->getRawData().get());
    CHECK_EQ(audioCopy->getRawData()->sampleCountPerChannel(), uint32_t(480));

    audio->getRawData()->data()[0] = 0x7F;
    CHECK(audioCopy->getRawData()->data()[0] != 0x7F);
}
