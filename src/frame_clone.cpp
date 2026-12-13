/*
 * @file    frame_clone.cpp
 * @brief   帧深拷贝实现。
 */
#include "mediafilter2/frame/frame_clone.h"

#include <cstring>

namespace zMedia
{

VideoData::SPtr cloneVideoFrame(const VideoData::SPtr& source)
{
    if (!source)
        return nullptr;

    auto result = std::make_shared<VideoData>();

    if (const auto& codec = source->getCodecData())
    {
        auto copy = std::make_shared<PictureCodec>(codec->getFrameType(), codec->getSubtype());
        if (codec->size() > 0 && copy->allocData(codec->data(), codec->size()) == 0)
            return nullptr;
        copy->setPts(codec->getPts());
        copy->setDts(codec->getDts());
        result->setCodecData(copy);
    }

    if (const auto& raw = source->getRawData())
    {
        auto picture = std::make_shared<PictureRaw>();

        if (raw->hasMediaBuffer())
        {
            // 帧池/设备内存：Host buffer 深拷贝，Device surface 共享（零拷贝）
            BufferPtr bufferCopy = raw->mediaBuffer()->clone();
            if (!bufferCopy || !picture->attachBuffer(bufferCopy))
                return nullptr;
        }
        else
        {
            if (!picture->allocData(raw->format()))
                return nullptr;
            std::memcpy(picture->data(), raw->data(), raw->size());
            picture->setTimestamp(raw->timestamp());
        }

        picture->setMetaData(raw->getMetaData());
        result->setRawData(picture);
    }

    result->setMetaData(source->getMetaData());
    return result;
}

AudioData::SPtr cloneAudioFrame(const AudioData::SPtr& source)
{
    if (!source)
        return nullptr;

    auto result = std::make_shared<AudioData>();

    if (const auto& codec = source->getCodecData())
    {
        auto copy = std::make_shared<AudioCodec>(codec->getFourCC(), codec->getSubtype());
        copy->setTimestamp(codec->getTimestamp());
        if (codec->size() > 0 && copy->allocData(codec->data(), codec->size()) == 0)
            return nullptr;
        int headerLength = 0;
        const uint8_t* header = codec->getHeader(&headerLength);
        if (header != nullptr && headerLength > 0)
            copy->setHeader(header, headerLength);
        result->setCodecData(copy);
    }

    if (const auto& raw = source->getRawData())
    {
        auto pcm = std::make_shared<PcmData>(raw->channels(), raw->sampleRate(), raw->format().pcmfmt);

        if (raw->mediaBuffer())
        {
            BufferPtr bufferCopy = raw->mediaBuffer()->clone();
            if (!bufferCopy || !pcm->attachBuffer(bufferCopy))
                return nullptr;
        }
        else if (raw->size() > 0)
        {
            if (pcm->malloc_samplecount(raw->sampleCountPerChannel()) == 0)
                return nullptr;
            if (pcm->appendData(raw->data(), raw->size()) != raw->size())
                return nullptr;
        }

        pcm->setTimestamp(raw->timestamp());
        pcm->setMetaData(raw->getMetaData());
        result->setRawData(pcm);
    }

    result->setMetaData(source->getMetaData());
    return result;
}

} // namespace zMedia
