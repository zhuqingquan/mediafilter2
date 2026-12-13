/*
 * @file    audio_source_filter.cpp
 * @brief   AudioSourceFilter 实现：生成 16bit PCM 正弦波。
 */
#include "mediafilter2/filters/audio_source_filter.h"

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

namespace zMedia
{

AudioSourceFilter::AudioSourceFilter(std::string id, int samplerate, int channels,
                                     int samplesPerFrame, int64_t maxFrames, double frequency,
                                     size_t inputCapacity, size_t outputCapacity)
    : base_type(std::move(id), inputCapacity, outputCapacity)
    , m_samplerate(samplerate > 0 ? samplerate : 48000)
    , m_channels(channels > 0 ? channels : 2)
    , m_samplesPerFrame(samplesPerFrame > 0 ? samplesPerFrame : 960)
    , m_maxFrames(maxFrames > 0 ? maxFrames : 0)
    , m_frequency(frequency >= 0.0 ? frequency : 440.0)
{
}

int AudioSourceFilter::onProduce(output_sink& out)
{
    if (m_maxFrames > 0 && m_frameIndex >= m_maxFrames)
        return MF_ERR_EMPTY;

    auto pcm = std::make_shared<PcmData>(m_channels, m_samplerate, PCM_FMT_S16);
    if (pcm->malloc_samplecount(static_cast<uint32_t>(m_samplesPerFrame)) == 0)
        return MF_ERR_UNKNOWN;

    std::vector<int16_t> samples(static_cast<size_t>(m_samplesPerFrame) * m_channels);
    const int64_t baseSample = m_frameIndex * m_samplesPerFrame;

    for (int i = 0; i < m_samplesPerFrame; ++i)
    {
        const double t = static_cast<double>(baseSample + i) / m_samplerate;
        const auto value = static_cast<int16_t>(std::sin(2.0 * M_PI * m_frequency * t) * 12000.0);
        for (int ch = 0; ch < m_channels; ++ch)
            samples[static_cast<size_t>(i) * m_channels + ch] = value;
    }

    if (pcm->appendData(reinterpret_cast<const uint8_t*>(samples.data()),
                        samples.size() * sizeof(int16_t)) != samples.size() * sizeof(int16_t))
    {
        return MF_ERR_UNKNOWN;
    }

    pcm->setTimestamp(static_cast<uint64_t>(baseSample) * 1000 / m_samplerate);
    ++m_frameIndex;

    auto frame = std::make_shared<AudioData>(pcm);
    return out.emit(std::move(frame));
}

} // namespace zMedia
