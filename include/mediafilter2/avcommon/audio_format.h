/*
 * @file    audio_format.h
 * @brief   音频 PCM 格式描述。
 *
 *          参考 media_filter 中 audiodefine.h 的 E_PCMFMT / PCM_FORMAT 定义。
 */
#pragma once
#ifndef MEDIAFILTER2_AVCOMMON_AUDIO_FORMAT_H_
#define MEDIAFILTER2_AVCOMMON_AUDIO_FORMAT_H_

#include <cstdint>

namespace zMedia
{

/// PCM 采样格式。与 FFmpeg 的 AVSampleFormat 保持一致，P 后缀表示 planar（分平面存放）
enum E_PCMFMT
{
    PCM_FMT_NONE = -1,
    PCM_FMT_U8,     ///< unsigned 8 bits
    PCM_FMT_S16,    ///< signed 16 bits
    PCM_FMT_S32,    ///< signed 32 bits
    PCM_FMT_FLT,    ///< float
    PCM_FMT_DBL,    ///< double
    PCM_FMT_U8P,    ///< unsigned 8 bits, planar
    PCM_FMT_S16P,   ///< signed 16 bits, planar
    PCM_FMT_S32P,   ///< signed 32 bits, planar
    PCM_FMT_FLTP,   ///< float, planar
    PCM_FMT_DBLP,   ///< double, planar
    PCM_FMT_S64,    ///< signed 64 bits
    PCM_FMT_S64P,   ///< signed 64 bits, planar
    PCM_FMT_NB
};

/// 每个采样的 bit 数
inline int PCMBitsPerSample(E_PCMFMT fmt)
{
    switch (fmt)
    {
    case PCM_FMT_U8:
    case PCM_FMT_U8P:
        return 8;
    case PCM_FMT_S16:
    case PCM_FMT_S16P:
        return 16;
    case PCM_FMT_S32:
    case PCM_FMT_S32P:
        return 32;
    case PCM_FMT_FLT:
    case PCM_FMT_FLTP:
        return 32;
    case PCM_FMT_DBL:
    case PCM_FMT_DBLP:
        return 64;
    case PCM_FMT_S64:
    case PCM_FMT_S64P:
        return 64;
    default:
        return 0;
    }
}

/// 是否为 planar 存放
inline bool PCMIsPlanar(E_PCMFMT fmt)
{
    switch (fmt)
    {
    case PCM_FMT_U8P:
    case PCM_FMT_S16P:
    case PCM_FMT_S32P:
    case PCM_FMT_FLTP:
    case PCM_FMT_DBLP:
    case PCM_FMT_S64P:
        return true;
    default:
        return false;
    }
}

/// 每个采样占用的字节数
inline int PCMBytesPerSample(E_PCMFMT fmt)
{
    return PCMBitsPerSample(fmt) / 8;
}

/// 一帧 PCM 数据的格式描述
struct PCM_FORMAT
{
    PCM_FORMAT() = default;

    PCM_FORMAT(int channels, int samplerate, E_PCMFMT fmt)
        : channel(channels), samplerate(samplerate), pcmfmt(fmt)
    {
        bitsPerSample = PCMBitsPerSample(fmt);
        isPlanar      = PCMIsPlanar(fmt);
    }

    bool isValid() const
    {
        return channel > 0 && samplerate > 0 && pcmfmt != PCM_FMT_NONE
            && bitsPerSample > 0;
    }

    int bytesPerSample() const { return bitsPerSample / 8; }
    int bytesPerFrame() const { return bytesPerSample() * channel; }

    int channel      = 0;
    int samplerate   = 0;
    int bitsPerSample = 0;
    bool isPlanar    = false;
    bool isLE        = true;
    E_PCMFMT pcmfmt  = PCM_FMT_NONE;
};

} // namespace zMedia

#endif // MEDIAFILTER2_AVCOMMON_AUDIO_FORMAT_H_
