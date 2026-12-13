/*
 * @file    test_support.h
 * @brief   测试用的帧构造辅助函数。
 */
#pragma once
#ifndef MEDIAFILTER2_TEST_SUPPORT_H_
#define MEDIAFILTER2_TEST_SUPPORT_H_

#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "mediafilter2/mediafilter2.h"

namespace testsupport
{

inline zMedia::VideoData::SPtr makeVideoFrame(int64_t pts = 0, int width = 16, int height = 16)
{
    auto picture = std::make_shared<zMedia::PictureRaw>();
    zMedia::PICTURE_FORMAT format(width, height, zMedia::PIXFMT_E_I420);
    if (!picture->allocData(format))
        return nullptr;

    std::memset(picture->data(), 0x40, picture->size());
    picture->setTimestamp(pts);
    return std::make_shared<zMedia::VideoData>(picture);
}

inline zMedia::AudioData::SPtr makeAudioFrame(int64_t pts = 0)
{
    auto pcm = std::make_shared<zMedia::PcmData>(2, 48000, zMedia::PCM_FMT_S16);
    if (pcm->malloc_samplecount(480) == 0)
        return nullptr;

    std::vector<int16_t> samples(480 * 2, 1000);
    pcm->appendData(reinterpret_cast<const uint8_t*>(samples.data()),
                    samples.size() * sizeof(int16_t));
    pcm->setTimestamp(static_cast<uint64_t>(pts));
    return std::make_shared<zMedia::AudioData>(pcm);
}

} // namespace testsupport

#endif // MEDIAFILTER2_TEST_SUPPORT_H_
