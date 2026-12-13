/*
 * @file    audio_gain_filter.h
 * @brief   音频增益节点：对 PCM 数据做线性音量调节。
 *
 *          这是「一个处理节点 = 一个 mediafilter<AudioData>」的完整示例：
 *          构造函数只配置参数，真正的处理发生在 onProcess() 中，
 *          节点本身不创建线程，由外部 push/process/pull 驱动。
 */
#pragma once
#ifndef MEDIAFILTER2_FILTERS_AUDIO_GAIN_FILTER_H_
#define MEDIAFILTER2_FILTERS_AUDIO_GAIN_FILTER_H_

#include <string>

#include "mediafilter2/filter/mediafilter.h"
#include "mediafilter2/frame/audio_data.h"

namespace zMedia
{

class AudioGainFilter : public mediafilter<AudioData>
{
public:
    using base_type = mediafilter<AudioData>;
    using frame_ptr = AudioData::SPtr;

    /**
     * @param gain 增益系数，1.0 表示不改变音量，0.5 表示衰减一半，0 表示静音
     */
    explicit AudioGainFilter(float gain = 1.0f,
                             std::string id = "audio_gain",
                             size_t inputCapacity  = base_type::kDefaultInputCapacity,
                             size_t outputCapacity = base_type::kDefaultOutputCapacity);

    void setGain(float gain) noexcept { m_gain = gain < 0.0f ? 0.0f : gain; }
    float gain() const noexcept { return m_gain; }

protected:
    int onProcess(frame_ptr in, output_sink& out) override;

private:
    /// 对 pcm 中的采样按 m_gain 做原地缩放
    static bool applyGain(PcmData& pcm, float gain);

    float m_gain;
};

} // namespace zMedia

#endif // MEDIAFILTER2_FILTERS_AUDIO_GAIN_FILTER_H_
