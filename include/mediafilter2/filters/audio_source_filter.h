/*
 * @file    audio_source_filter.h
 * @brief   音频源节点：自己产生 PCM 帧的节点（麦克风采集/信号发生器的形态）。
 *
 *          与 VideoSourceFilter 一样：没有上游，由 Graph 的驱动线程周期性调用
 *          produce() 拉取数据。本文件提供正弦波测试源；真实的麦克风采集节点
 *          继承 mediafilter<AudioData> 并重载 isSource()/onProduce() 即可。
 */
#pragma once
#ifndef MEDIAFILTER2_FILTERS_AUDIO_SOURCE_FILTER_H_
#define MEDIAFILTER2_FILTERS_AUDIO_SOURCE_FILTER_H_

#include <algorithm>
#include <cstdint>
#include <string>

#include "mediafilter2/filter/mediafilter.h"
#include "mediafilter2/frame/audio_data.h"

namespace zMedia
{

class AudioSourceFilter : public mediafilter<AudioData>
{
public:
    using base_type = mediafilter<AudioData>;
    using frame_ptr = AudioData::SPtr;

    /**
     * @param samplerate       采样率
     * @param channels         声道数
     * @param samplesPerFrame  每帧每个声道的采样点数
     * @param maxFrames        最多产多少帧，0 表示不限制
     * @param frequency        正弦波频率（Hz）
     */
    explicit AudioSourceFilter(std::string id = "audio_source",
                               int samplerate = 48000,
                               int channels = 2,
                               int samplesPerFrame = 960,
                               int64_t maxFrames = 0,
                               double frequency = 440.0,
                               size_t inputCapacity = 1,
                               size_t outputCapacity = 4);

    bool isSource() const override { return true; }
    bool sourceEnded() const override { return finished(); }
    int sourceFps() const override
    {
        if (m_samplesPerFrame <= 0)
            return 30;
        return std::max(1, m_samplerate / m_samplesPerFrame);
    }

    int sampleRate() const noexcept { return m_samplerate; }
    int channels() const noexcept { return m_channels; }
    int samplesPerFrame() const noexcept { return m_samplesPerFrame; }
    int64_t frameIndex() const noexcept { return m_frameIndex; }
    int64_t maxFrames() const noexcept { return m_maxFrames; }
    bool finished() const noexcept { return m_maxFrames > 0 && m_frameIndex >= m_maxFrames; }

protected:
    int onProduce(output_sink& out) override;

private:
    int m_samplerate;
    int m_channels;
    int m_samplesPerFrame;
    int64_t m_maxFrames;
    double m_frequency;
    int64_t m_frameIndex = 0;
};

} // namespace zMedia

#endif // MEDIAFILTER2_FILTERS_AUDIO_SOURCE_FILTER_H_
