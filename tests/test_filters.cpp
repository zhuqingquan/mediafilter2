/*
 * @file    test_filters.cpp
 * @brief   具体滤镜节点测试：AudioGainFilter / VideoFlipFilter。
 */
#include <cstdint>
#include <memory>
#include <vector>

#include "test_harness.h"

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;

// ------------------------------------------------------------------ 音频增益

namespace
{

AudioData::SPtr makeS16Frame(const std::vector<int16_t>& samples, int channels = 1)
{
    auto pcm = std::make_shared<PcmData>(channels, 48000, PCM_FMT_S16);
    if (pcm->malloc_samplecount(static_cast<uint32_t>(samples.size() / channels)) == 0)
        return nullptr;
    pcm->appendData(reinterpret_cast<const uint8_t*>(samples.data()),
                    samples.size() * sizeof(int16_t));
    return std::make_shared<AudioData>(pcm);
}

} // namespace

TEST_CASE(audio_gain_halves_s16)
{
    auto frame = makeS16Frame({1000, -2000, 32767, -32768});
    CHECK(frame != nullptr);
    CHECK_EQ(frame->getRawData()->sampleCountPerChannel(), uint32_t(4));

    AudioGainFilter filter(0.5f);
    CHECK_EQ(filter.push(frame), int(MF_SUCCESS));
    CHECK_EQ(filter.process(1), size_t(1));

    AudioData::SPtr output;
    CHECK(filter.pull(output));
    CHECK_EQ(output.get(), frame.get());

    const auto* samples = reinterpret_cast<const int16_t*>(output->getRawData()->data());
    CHECK_EQ(samples[0], int16_t(500));
    CHECK_EQ(samples[1], int16_t(-1000));
    CHECK_EQ(samples[2], int16_t(16383));
    CHECK_EQ(samples[3], int16_t(-16384));
    CHECK_EQ(filter.gain(), 0.5f);
}

TEST_CASE(audio_gain_mute)
{
    auto frame = makeS16Frame({1000, -2000, 3000, 4000});
    AudioGainFilter filter(0.0f);

    CHECK_EQ(filter.push(frame), int(MF_SUCCESS));
    CHECK_EQ(filter.process(1), size_t(1));

    AudioData::SPtr output;
    CHECK(filter.pull(output));
    CHECK(output->getRawData()->isSilence());
}

TEST_CASE(audio_gain_sixteen_bit_clipping)
{
    // 增益 2 倍时，超过 int16 范围的数据应被饱和截断
    auto frame = makeS16Frame({20000, -20000, 100, -100});
    AudioGainFilter filter(2.0f);

    CHECK_EQ(filter.push(frame), int(MF_SUCCESS));
    CHECK_EQ(filter.process(1), size_t(1));

    AudioData::SPtr output;
    CHECK(filter.pull(output));
    const auto* samples = reinterpret_cast<const int16_t*>(output->getRawData()->data());
    CHECK_EQ(samples[0], int16_t(32767));
    CHECK_EQ(samples[1], int16_t(-32768));
    CHECK_EQ(samples[2], int16_t(200));
    CHECK_EQ(samples[3], int16_t(-200));
}

TEST_CASE(audio_gain_u8_uses_128_center)
{
    auto pcm = std::make_shared<PcmData>(1, 8000, PCM_FMT_U8);
    CHECK_EQ(pcm->malloc_samplecount(3), size_t(3));

    const uint8_t input[3] = {128, 0, 255};
    pcm->appendData(input, sizeof(input));

    auto frame = std::make_shared<AudioData>(pcm);
    AudioGainFilter filter(0.5f);
    CHECK_EQ(filter.push(frame), int(MF_SUCCESS));
    CHECK_EQ(filter.process(1), size_t(1));

    AudioData::SPtr output;
    CHECK(filter.pull(output));
    const uint8_t* samples = output->getRawData()->data();
    CHECK_EQ(int(samples[0]), 128);
    CHECK_EQ(int(samples[1]), 64);
    CHECK_EQ(int(samples[2]), 191);
}

TEST_CASE(audio_gain_float_samples)
{
    auto pcm = std::make_shared<PcmData>(1, 48000, PCM_FMT_FLT);
    CHECK_EQ(pcm->malloc_samplecount(3), size_t(12));

    const float input[3] = {1.0f, -1.0f, 0.25f};
    pcm->appendData(reinterpret_cast<const uint8_t*>(input), sizeof(input));

    auto frame = std::make_shared<AudioData>(pcm);
    AudioGainFilter filter(2.0f);
    filter.push(frame);
    filter.process(1);

    AudioData::SPtr output;
    CHECK(filter.pull(output));
    const auto* samples = reinterpret_cast<const float*>(output->getRawData()->data());
    CHECK_NEAR(samples[0], 2.0, 1e-6);
    CHECK_NEAR(samples[1], -2.0, 1e-6);
    CHECK_NEAR(samples[2], 0.5, 1e-6);
}

TEST_CASE(audio_gain_passes_through_codec_only_frame)
{
    auto codec = std::make_shared<AudioCodec>(FOURCC_AAC, size_t(64));
    auto frame = std::make_shared<AudioData>(codec);

    AudioGainFilter filter(0.5f);
    CHECK_EQ(filter.push(frame), int(MF_SUCCESS));
    CHECK_EQ(filter.process(1), size_t(1));

    AudioData::SPtr output;
    CHECK(filter.pull(output));
    CHECK_EQ(output.get(), frame.get());
    CHECK(output->hasCodecData());
    CHECK(!output->hasRawData());
}

// ------------------------------------------------------------------ 视频翻转

namespace
{

VideoData::SPtr wrapPicture(const std::shared_ptr<PictureRaw>& picture)
{
    return std::make_shared<VideoData>(picture);
}

} // namespace

TEST_CASE(video_flip_rgb24_horizontal)
{
    auto picture = std::make_shared<PictureRaw>();
    PICTURE_FORMAT format(3, 2, PIXFMT_E_RGB24);
    CHECK(picture->allocData(format));

    // 用 R 通道标记像素：第 y 行第 x 列的值为 y*3 + x + 1
    for (int y = 0; y < 2; ++y)
    {
        for (int x = 0; x < 3; ++x)
        {
            uint8_t* pixel = picture->data() + static_cast<size_t>(y) * format.y_stride
                           + static_cast<size_t>(x) * 3;
            pixel[0] = static_cast<uint8_t>(y * 3 + x + 1);
            pixel[1] = 0;
            pixel[2] = 0;
        }
    }

    auto frame = wrapPicture(picture);
    VideoFlipFilter filter(VideoFlipFilter::Axis::Horizontal);
    CHECK_EQ(filter.push(frame), int(MF_SUCCESS));
    CHECK_EQ(filter.process(1), size_t(1));

    VideoData::SPtr output;
    CHECK(filter.pull(output));

    const auto& outFormat = output->getRawData()->format();
    const uint8_t* data = output->getRawData()->data();
    CHECK_EQ(int(data[0 * outFormat.y_stride + 0]), 3);   // 原来第 3 个像素
    CHECK_EQ(int(data[0 * outFormat.y_stride + 3]), 2);
    CHECK_EQ(int(data[0 * outFormat.y_stride + 6]), 1);
    CHECK_EQ(int(data[1 * outFormat.y_stride + 0]), 6);
}

TEST_CASE(video_flip_i420_vertical)
{
    auto picture = std::make_shared<PictureRaw>();
    PICTURE_FORMAT format(4, 4, PIXFMT_E_I420);
    CHECK(picture->allocData(format));

    PictureRaw::PlaneInfo yPlane;
    CHECK(picture->planeInfo(0, yPlane));
    for (int y = 0; y < 4; ++y)
    {
        for (int x = 0; x < 4; ++x)
            yPlane.data[y * yPlane.stride + x] = static_cast<uint8_t>(y * 4 + x);
    }

    auto frame = wrapPicture(picture);
    VideoFlipFilter filter(VideoFlipFilter::Axis::Vertical);
    CHECK_EQ(filter.push(frame), int(MF_SUCCESS));
    CHECK_EQ(filter.process(1), size_t(1));

    VideoData::SPtr output;
    CHECK(filter.pull(output));

    PictureRaw::PlaneInfo outY;
    CHECK(output->getRawData()->planeInfo(0, outY));
    CHECK_EQ(int(outY.data[0 * outY.stride + 0]), 12);
    CHECK_EQ(int(outY.data[0 * outY.stride + 3]), 15);
    CHECK_EQ(int(outY.data[3 * outY.stride + 0]), 0);
    CHECK_EQ(int(outY.data[3 * outY.stride + 3]), 3);
}

TEST_CASE(video_flip_nv12_horizontal)
{
    auto picture = std::make_shared<PictureRaw>();
    PICTURE_FORMAT format(8, 2, PIXFMT_E_NV12);
    CHECK(picture->allocData(format));

    PictureRaw::PlaneInfo yPlane;
    PictureRaw::PlaneInfo uvPlane;
    CHECK(picture->planeInfo(0, yPlane));
    CHECK(picture->planeInfo(1, uvPlane));

    for (int x = 0; x < 8; ++x)
        yPlane.data[x] = static_cast<uint8_t>(x);

    // NV12 一行 UV 有 4 个字节对（宽 8 像素），后面是 stride 对齐的 padding
    for (int i = 0; i < 8; ++i)
        uvPlane.data[i] = static_cast<uint8_t>(100 + i);
    uvPlane.data[8] = 0xEE;
    uvPlane.data[9] = 0xEE;

    auto frame = wrapPicture(picture);
    VideoFlipFilter filter(VideoFlipFilter::Axis::Horizontal);
    CHECK_EQ(filter.push(frame), int(MF_SUCCESS));
    CHECK_EQ(filter.process(1), size_t(1));

    VideoData::SPtr output;
    CHECK(filter.pull(output));

    PictureRaw::PlaneInfo outY;
    PictureRaw::PlaneInfo outUV;
    CHECK(output->getRawData()->planeInfo(0, outY));
    CHECK(output->getRawData()->planeInfo(1, outUV));

    // Y 平面左右镜像
    CHECK_EQ(int(outY.data[0]), 7);
    CHECK_EQ(int(outY.data[7]), 0);

    // UV 以 2 字节为一对整体镜像
    CHECK_EQ(int(outUV.data[0]), 106);
    CHECK_EQ(int(outUV.data[1]), 107);
    CHECK_EQ(int(outUV.data[6]), 100);
    CHECK_EQ(int(outUV.data[7]), 101);
    // padding 不应被翻转逻辑碰到
    CHECK_EQ(int(outUV.data[8]), 0xEE);
}

TEST_CASE(video_flip_yuy2_horizontal)
{
    auto picture = std::make_shared<PictureRaw>();
    PICTURE_FORMAT format(4, 1, PIXFMT_E_YUY2);  // 4 个像素 -> 2 组 (Y U Y V)
    CHECK(picture->allocData(format));

    uint8_t* data = picture->data();
    for (uint8_t i = 0; i < 8; ++i)
        data[i] = i;

    auto frame = wrapPicture(picture);
    VideoFlipFilter filter(VideoFlipFilter::Axis::Horizontal);
    filter.push(frame);
    filter.process(1);

    VideoData::SPtr output;
    CHECK(filter.pull(output));
    const uint8_t* out = output->getRawData()->data();

    CHECK_EQ(int(out[0]), 4);
    CHECK_EQ(int(out[1]), 5);
    CHECK_EQ(int(out[4]), 0);
    CHECK_EQ(int(out[5]), 1);
}

TEST_CASE(video_flip_passes_through_codec_only_frame)
{
    auto codec = std::make_shared<PictureCodec>(FOURCC_H264, Frame_IDR, size_t(32));
    auto frame = std::make_shared<VideoData>(codec);

    VideoFlipFilter filter;
    filter.push(frame);
    filter.process(1);

    VideoData::SPtr output;
    CHECK(filter.pull(output));
    CHECK_EQ(output.get(), frame.get());
    CHECK(output->hasCodecData());
    CHECK(!output->hasRawData());
}

TEST_CASE(video_flip_rejects_invalid_picture)
{
    // 只构造了格式、没有分配内存的 PictureRaw 视为非法，滤镜应报错丢弃
    auto picture = std::make_shared<PictureRaw>();
    auto frame = wrapPicture(picture);

    VideoFlipFilter filter;
    CHECK_EQ(filter.push(frame), int(MF_SUCCESS));
    CHECK_EQ(filter.process(1), size_t(1));
    CHECK_EQ(filter.outputCount(), size_t(0));
    CHECK_EQ(filter.stats().failedFrames, uint64_t(1));
}
