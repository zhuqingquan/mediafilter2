/*
 * @file    audio_data.h
 * @brief   音频数据帧：编码数据 + PCM 数据。
 */
#pragma once
#ifndef MEDIAFILTER2_FRAME_AUDIO_DATA_H_
#define MEDIAFILTER2_FRAME_AUDIO_DATA_H_

#include "mediafilter2/frame/codec_data.h"
#include "mediafilter2/frame/media_data.h"
#include "mediafilter2/frame/pcm_data.h"

namespace zMedia
{

using AudioData = mediadata_tpl<AudioCodec, PcmData>;

} // namespace zMedia

#endif // MEDIAFILTER2_FRAME_AUDIO_DATA_H_
