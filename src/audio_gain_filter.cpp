/*
 * @file    audio_gain_filter.cpp
 * @brief   AudioGainFilter 的实现。
 */
#include "mediafilter2/filters/audio_gain_filter.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <utility>

namespace zMedia
{
namespace
{

/// 有符号/浮点采样：直接乘以增益，整型做饱和截断
template <typename SampleT>
void applyGainLinear(void* data, size_t bytes, double gain)
{
    auto* samples = static_cast<SampleT*>(data);
    const size_t count = bytes / sizeof(SampleT);

    if constexpr (std::is_floating_point<SampleT>::value)
    {
        for (size_t i = 0; i < count; ++i)
            samples[i] = static_cast<SampleT>(static_cast<double>(samples[i]) * gain);
    }
    else
    {
        const double low  = static_cast<double>(std::numeric_limits<SampleT>::min());
        const double high = static_cast<double>(std::numeric_limits<SampleT>::max());
        for (size_t i = 0; i < count; ++i)
        {
            const double value = static_cast<double>(samples[i]) * gain;
            samples[i] = static_cast<SampleT>(std::clamp(value, low, high));
        }
    }
}

/// 无符号 8bit 音频以 128 为静音中点
void applyGainU8(void* data, size_t bytes, double gain)
{
    auto* samples = static_cast<uint8_t*>(data);
    for (size_t i = 0; i < bytes; ++i)
    {
        const double value = (static_cast<double>(samples[i]) - 128.0) * gain + 128.0;
        samples[i] = static_cast<uint8_t>(std::clamp(value, 0.0, 255.0));
    }
}

} // namespace

AudioGainFilter::AudioGainFilter(float gain, std::string id,
                                 size_t inputCapacity, size_t outputCapacity)
    : base_type(std::move(id), inputCapacity, outputCapacity)
    , m_gain(gain < 0.0f ? 0.0f : gain)
{
}

bool AudioGainFilter::applyGain(PcmData& pcm, float gain)
{
    if (pcm.empty())
        return true;

    void* data = pcm.data();
    const size_t bytes = pcm.size();
    const double g = static_cast<double>(gain);

    switch (pcm.format().pcmfmt)
    {
    case PCM_FMT_U8:
    case PCM_FMT_U8P:
        applyGainU8(data, bytes, g);
        return true;
    case PCM_FMT_S16:
    case PCM_FMT_S16P:
        applyGainLinear<int16_t>(data, bytes, g);
        return true;
    case PCM_FMT_S32:
    case PCM_FMT_S32P:
        applyGainLinear<int32_t>(data, bytes, g);
        return true;
    case PCM_FMT_FLT:
    case PCM_FMT_FLTP:
        applyGainLinear<float>(data, bytes, g);
        return true;
    case PCM_FMT_DBL:
    case PCM_FMT_DBLP:
        applyGainLinear<double>(data, bytes, g);
        return true;
    case PCM_FMT_S64:
    case PCM_FMT_S64P:
        applyGainLinear<int64_t>(data, bytes, g);
        return true;
    default:
        return false;
    }
}

int AudioGainFilter::onProcess(frame_ptr in, output_sink& out)
{
    if (!in->getRawData())
        return out.emit(std::move(in));  // 纯码流帧，原样透传

    if (m_gain != 1.0f && !applyGain(*in->getRawData(), m_gain))
        return MF_ERR_UNSUPPORTED;

    return out.emit(std::move(in));
}

} // namespace zMedia
