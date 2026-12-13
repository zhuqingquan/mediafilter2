/*
 * @file    demo_app.cpp
 * @brief   mediafilter2 使用示例。
 *
 *          演示「节点没有线程，由外部驱动」的完整用法：
 *            1. 构造节点并串成链；
 *            2. 外部把帧 push() 进链；
 *            3. 外部调用 pump() 驱动处理；
 *            4. 外部 pull() 取走结果。
 *
 *          本示例不依赖任何第三方库，直接构造 YUV420/RGB 图像与 PCM 正弦波。
 */
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;

namespace
{

/// 构造一帧 4:2:0 的渐变图像
VideoData::SPtr makeVideoFrame(int width, int height, int index)
{
    auto picture = std::make_shared<PictureRaw>();
    PICTURE_FORMAT format(width, height, PIXFMT_E_I420);
    if (!picture->allocData(format))
        return nullptr;

    PictureRaw::PlaneInfo yPlane;
    PictureRaw::PlaneInfo uPlane;
    PictureRaw::PlaneInfo vPlane;
    picture->planeInfo(0, yPlane);
    picture->planeInfo(1, uPlane);
    picture->planeInfo(2, vPlane);

    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
            yPlane.data[y * yPlane.stride + x] = static_cast<uint8_t>((x * 255) / (width - 1));
    }
    for (int y = 0; y < uPlane.height; ++y)
    {
        for (int x = 0; x < uPlane.width; ++x)
        {
            uPlane.data[y * uPlane.stride + x] = 96;
            vPlane.data[y * vPlane.stride + x] = 160;
        }
    }

    picture->setTimestamp(index * 40000);  // 25fps
    return std::make_shared<VideoData>(picture);
}

/// 构造一帧 16bit 立体声正弦波
AudioData::SPtr makeAudioFrame(int sampleRate, int samplesPerChannel, int index)
{
    auto pcm = std::make_shared<PcmData>(2, sampleRate, PCM_FMT_S16);
    if (pcm->malloc_samplecount(static_cast<uint32_t>(samplesPerChannel)) == 0)
        return nullptr;

    std::vector<int16_t> interleaved(static_cast<size_t>(samplesPerChannel) * 2);
    const double frequency = 440.0;
    for (int i = 0; i < samplesPerChannel; ++i)
    {
        const double t = static_cast<double>(i) / sampleRate;
        const auto sample = static_cast<int16_t>(std::sin(2.0 * M_PI * frequency * t) * 12000.0);
        interleaved[static_cast<size_t>(i) * 2 + 0] = sample;
        interleaved[static_cast<size_t>(i) * 2 + 1] = static_cast<int16_t>(-sample);
    }

    pcm->appendData(reinterpret_cast<const uint8_t*>(interleaved.data()),
                    interleaved.size() * sizeof(int16_t));
    pcm->setTimestamp(static_cast<uint64_t>(index) * 20);  // 20ms
    return std::make_shared<AudioData>(pcm);
}

void demoVideo()
{
    std::printf("\n=== 视频链：VideoFlipFilter(水平镜像) -> PassthroughFilter ===\n");

    auto flip  = std::make_shared<VideoFlipFilter>(VideoFlipFilter::Axis::Horizontal);
    auto tail  = std::make_shared<PassthroughFilter<VideoData>>("video_tail");

    mediafilter_chain<VideoData> chain;
    chain.addFilter(flip);
    chain.addFilter(tail);

    const int frameCount = 3;
    for (int i = 0; i < frameCount; ++i)
    {
        auto frame = makeVideoFrame(64, 48, i);
        if (!frame)
        {
            std::printf("makeVideoFrame failed\n");
            return;
        }
        const int ret = chain.push(frame);
        if (ret != MF_SUCCESS)
            std::printf("push failed: %s\n", filterResultString(ret));
    }

    // 外部线程/循环驱动：帧会被逐级处理到链尾
    const size_t handled = chain.pump();
    std::printf("pump() 处理帧数: %zu\n", handled);

    std::vector<VideoData::SPtr> outputs;
    chain.pull(outputs);
    std::printf("取到输出帧数: %zu (期望 %d)\n", outputs.size(), frameCount);

    if (!outputs.empty())
    {
        const PictureRaw::SPtr& picture = outputs.front()->getRawData();
        std::printf("首帧: %dx%d %s, pts=%lld, 首行前 8 个 Y 值: ",
                    picture->format().w, picture->format().h,
                    "I420", static_cast<long long>(picture->timestamp()));
        for (int x = 0; x < 8; ++x)
            std::printf("%3d ", picture->planeData(0)[x]);
        std::printf("\n");
    }

    for (const auto& filter : chain.filters())
    {
        const auto stats = filter->stats();
        std::printf("节点 %-10s: in=%llu out=%llu processed=%llu\n", filter->id().c_str(),
                    static_cast<unsigned long long>(stats.inputFrames),
                    static_cast<unsigned long long>(stats.outputFrames),
                    static_cast<unsigned long long>(stats.processedFrames));
    }
}

void demoAudio()
{
    std::printf("\n=== 音频链：AudioGainFilter(0.5) -> PassthroughFilter ===\n");

    auto gain = std::make_shared<AudioGainFilter>(0.5f);
    auto tail = std::make_shared<PassthroughFilter<AudioData>>("audio_tail");

    mediafilter_chain<AudioData> chain;
    chain.addFilter(gain);
    chain.addFilter(tail);

    auto frame = makeAudioFrame(48000, 960, 0);  // 20ms
    chain.push(frame);
    chain.pump();

    std::vector<AudioData::SPtr> outputs;
    chain.pull(outputs);
    std::printf("取到输出帧数: %zu\n", outputs.size());

    if (!outputs.empty())
    {
        const PcmData::SPtr& pcm = outputs.front()->getRawData();
        std::printf("PCM: %d ch, %d Hz, %d samples/ch, %d ms, 前 4 个采样: ",
                    pcm->channels(), pcm->sampleRate(), pcm->sampleCountPerChannel(),
                    pcm->timeCount());
        const auto* samples = reinterpret_cast<const int16_t*>(pcm->data());
        for (int i = 0; i < 4; ++i)
            std::printf("%6d ", samples[i]);
        std::printf("\n");
    }

    const auto stats = gain->stats();
    std::printf("增益节点: in=%llu out=%llu dropped=%llu\n",
                static_cast<unsigned long long>(stats.inputFrames),
                static_cast<unsigned long long>(stats.outputFrames),
                static_cast<unsigned long long>(stats.failedFrames));
}

} // namespace

int main()
{
    std::printf("mediafilter2 demo —— 节点无内部线程，全部由外部 push/process/pull 驱动\n");

    demoVideo();
    demoAudio();

    std::printf("\n完成。\n");
    return 0;
}
