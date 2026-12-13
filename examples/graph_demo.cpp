/*
 * @file    graph_demo.cpp
 * @brief   运行时 Graph 示例。
 *
 *          1. 从 JSON（内置字符串或命令行传入的文件）动态创建处理图；
 *          2. graph.start() 启动图内部的视频/音频驱动线程；
 *          3. 外部只需要把帧 push 进输入端口、从输出端口 pull 结果；
 *          4. 处理过程完全由 Graph 的线程按拓扑序驱动。
 *
 *          用法：
 *              ./mediafilter2_graph_demo [graph.json]
 */
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;

namespace
{

const char* kDefaultConfig = R"({
    "name": "av_graph_demo",
    "nodes": [
        { "id": "vin",  "type": "video.passthrough", "inputCapacity": 8, "outputCapacity": 8 },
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

VideoData::SPtr makeVideoFrame(int64_t pts)
{
    auto picture = std::make_shared<PictureRaw>();
    PICTURE_FORMAT format(64, 48, PIXFMT_E_I420);
    if (!picture->allocData(format))
        return nullptr;

    PictureRaw::PlaneInfo yPlane;
    PictureRaw::PlaneInfo uPlane;
    PictureRaw::PlaneInfo vPlane;
    picture->planeInfo(0, yPlane);
    picture->planeInfo(1, uPlane);
    picture->planeInfo(2, vPlane);

    for (int y = 0; y < yPlane.height; ++y)
    {
        for (int x = 0; x < yPlane.width; ++x)
            yPlane.data[y * yPlane.stride + x] = static_cast<uint8_t>((x * 255) / (yPlane.width - 1));
    }
    for (int y = 0; y < uPlane.height; ++y)
    {
        for (int x = 0; x < uPlane.width; ++x)
        {
            uPlane.data[y * uPlane.stride + x] = 96;
            vPlane.data[y * vPlane.stride + x] = 160;
        }
    }

    picture->setTimestamp(pts);
    return std::make_shared<VideoData>(picture);
}

AudioData::SPtr makeAudioFrame(int64_t pts)
{
    constexpr int kSampleRate = 48000;
    constexpr int kSamples = 960;  // 20ms

    auto pcm = std::make_shared<PcmData>(2, kSampleRate, PCM_FMT_S16);
    if (pcm->malloc_samplecount(kSamples) == 0)
        return nullptr;

    std::vector<int16_t> interleaved(static_cast<size_t>(kSamples) * 2);
    for (int i = 0; i < kSamples; ++i)
    {
        const double t = static_cast<double>(i) / kSampleRate;
        const auto sample = static_cast<int16_t>(std::sin(2.0 * M_PI * 440.0 * t) * 12000.0);
        interleaved[static_cast<size_t>(i) * 2 + 0] = sample;
        interleaved[static_cast<size_t>(i) * 2 + 1] = static_cast<int16_t>(-sample);
    }

    pcm->appendData(reinterpret_cast<const uint8_t*>(interleaved.data()),
                    interleaved.size() * sizeof(int16_t));
    pcm->setTimestamp(static_cast<uint64_t>(pts));
    return std::make_shared<AudioData>(pcm);
}

template <typename PushFn>
bool pushWithRetry(PushFn push, int timeoutMs = 3000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        const int result = push();
        if (result == MF_SUCCESS)
            return true;
        if (result != MF_ERR_BUSY)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

} // namespace

int main(int argc, char** argv)
{
    mediafilter_graph graph;
    std::string error;

    const bool loaded = (argc > 1)
        ? graph.loadFromFile(argv[1], &error)
        : graph.loadFromJson(kDefaultConfig, &error);

    if (!loaded)
    {
        std::printf("加载 Graph 配置失败: %s\n", error.c_str());
        return 1;
    }

    std::printf("== 运行时 Graph ==\n%s\n", graph.describe().c_str());

    if (!graph.start())
    {
        std::printf("启动 Graph 失败\n");
        return 1;
    }
    std::printf("Graph 已启动，Executor 线程驱动中...\n\n");

    // 输入端口为空说明该类数据由源节点自产（如屏幕采集/麦克风采集）
    const auto videoInputs = graph.inputPorts(MediaKind::Video);
    const auto audioInputs = graph.inputPorts(MediaKind::Audio);
    const auto videoOutputs = graph.outputPorts(MediaKind::Video);
    const auto audioOutputs = graph.outputPorts(MediaKind::Audio);

    const std::string videoInPort  = videoInputs.empty()  ? std::string() : videoInputs.front();
    const std::string audioInPort  = audioInputs.empty()  ? std::string() : audioInputs.front();
    const std::string videoOutPort = videoOutputs.empty() ? std::string() : videoOutputs.front();
    const std::string audioOutPort = audioOutputs.empty() ? std::string() : audioOutputs.front();

    const int videoFrames = 10;
    const int audioFrames = 5;

    if (!videoInPort.empty())
    {
        for (int i = 0; i < videoFrames; ++i)
        {
            if (!pushWithRetry([&]() { return graph.pushVideo(videoInPort, makeVideoFrame(i)); }))
            {
                std::printf("推送视频帧失败\n");
                graph.stop();
                return 1;
            }
        }
    }
    else if (!videoOutPort.empty())
    {
        std::printf("视频由源节点自行产生，无需外部 push\n");
    }

    if (!audioInPort.empty())
    {
        for (int i = 0; i < audioFrames; ++i)
        {
            if (!pushWithRetry([&]() { return graph.pushAudio(audioInPort, makeAudioFrame(i)); }))
            {
                std::printf("推送音频帧失败\n");
                graph.stop();
                return 1;
            }
        }
    }
    else if (!audioOutPort.empty())
    {
        std::printf("音频由源节点自行产生，无需外部 push\n");
    }

    // 从输出端口取结果
    std::vector<VideoData::SPtr> videoOut;
    std::vector<AudioData::SPtr> audioOut;

    const size_t expectedVideo = videoInPort.empty() ? 0 : static_cast<size_t>(videoFrames);
    const size_t expectedAudio = audioInPort.empty() ? 0 : static_cast<size_t>(audioFrames);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    auto lastProgress = std::chrono::steady_clock::now();
    size_t lastVideoCount = 0;
    size_t lastAudioCount = 0;

    while (std::chrono::steady_clock::now() < deadline)
    {
        if (!videoOutPort.empty())
            graph.pullVideo(videoOutPort, videoOut);
        if (!audioOutPort.empty())
            graph.pullAudio(audioOutPort, audioOut);

        const auto now = std::chrono::steady_clock::now();
        if (videoOut.size() != lastVideoCount || audioOut.size() != lastAudioCount)
        {
            lastVideoCount = videoOut.size();
            lastAudioCount = audioOut.size();
            lastProgress = now;
        }

        const bool reached = videoOut.size() >= expectedVideo && audioOut.size() >= expectedAudio;
        const bool hasExpected = expectedVideo > 0 || expectedAudio > 0;
        if (hasExpected && reached)
            break;
        if (now - lastProgress > std::chrono::milliseconds(500))
            break;

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::printf("输出: 视频 %zu 帧，音频 %zu 帧\n", videoOut.size(), audioOut.size());

    if (!videoOut.empty())
    {
        const auto& picture = videoOut.front()->getRawData();
        std::printf("视频首帧: %dx%d, pts=%lld, 首行前 6 个 Y 值: ",
                    picture->format().w, picture->format().h,
                    static_cast<long long>(picture->timestamp()));
        for (int x = 0; x < 6; ++x)
            std::printf("%3d ", picture->planeData(0)[x]);
        std::printf("\n");
    }

    if (!audioOut.empty())
    {
        const auto& pcm = audioOut.front()->getRawData();
        const auto* samples = reinterpret_cast<const int16_t*>(pcm->data());
        std::printf("音频首帧: %d ch, %d Hz, %d ms, 前 4 个采样: %d %d %d %d\n",
                    pcm->channels(), pcm->sampleRate(), pcm->timeCount(),
                    samples[0], samples[1], samples[2], samples[3]);
    }

    std::printf("\n节点统计:\n");
    for (const auto& stats : graph.statistics())
    {
        std::printf("  %-6s [%-5s] in=%llu processed=%llu out=%llu produce=%llu failed=%llu\n",
                    stats.id.c_str(), mediaKindName(stats.kind),
                    static_cast<unsigned long long>(stats.inputFrames),
                    static_cast<unsigned long long>(stats.processedFrames),
                    static_cast<unsigned long long>(stats.outputFrames),
                    static_cast<unsigned long long>(stats.produceCalls),
                    static_cast<unsigned long long>(stats.failedFrames));
    }

    graph.stop();
    std::printf("\nGraph 已停止。\n");
    return 0;
}
