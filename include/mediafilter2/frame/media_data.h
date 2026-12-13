/*
 * @file    media_data.h
 * @brief   音视频数据帧模板：把「编码数据」与「原始数据」组合在一起。
 *
 *          参考 media_filter 中 mediadata_tpl 的设计：
 *          mediadata_tpl<CodecData, RawData> 同时持有码流帧与原始帧，
 *          这样同一种数据对象既可以表示未解码的码流帧，也可以表示解码后的原始帧。
 *
 *          - VideoData = mediadata_tpl<PictureCodec, PictureRaw>
 *          - AudioData = mediadata_tpl<AudioCodec,   PcmData>
 *
 *          注意：模板参数需要提供 SPtr 类型。
 */
#pragma once
#ifndef MEDIAFILTER2_FRAME_MEDIA_DATA_H_
#define MEDIAFILTER2_FRAME_MEDIA_DATA_H_

#include <map>
#include <memory>

#include "mediafilter2/avcommon/frame_metadata.h"

namespace zMedia
{

template <class CodecData, class RawData>
class mediadata_tpl : public FrameMetaDataValid
{
public:
    using SelfType  = mediadata_tpl<CodecData, RawData>;
    using SPtr      = std::shared_ptr<SelfType>;
    using CodecSPtr = typename CodecData::SPtr;
    using RawSPtr   = typename RawData::SPtr;

    mediadata_tpl() = default;
    ~mediadata_tpl() = default;

    mediadata_tpl(const mediadata_tpl&) = delete;
    mediadata_tpl& operator=(const mediadata_tpl&) = delete;

    explicit mediadata_tpl(const CodecSPtr& codecData) : m_codecData(codecData) {}
    explicit mediadata_tpl(const RawSPtr& rawData) : m_rawData(rawData) {}

    mediadata_tpl(const CodecSPtr& codecData, const RawSPtr& rawData)
        : m_codecData(codecData), m_rawData(rawData) {}

    const CodecSPtr& getCodecData() const noexcept { return m_codecData; }
    void setCodecData(const CodecSPtr& codecData) { m_codecData = codecData; }

    const RawSPtr& getRawData() const noexcept { return m_rawData; }
    void setRawData(const RawSPtr& rawData) { m_rawData = rawData; }

    bool hasCodecData() const noexcept { return m_codecData != nullptr; }
    bool hasRawData() const noexcept { return m_rawData != nullptr; }

    /**
     * @brief 关联一项附加数据。
     *        同一 type 重复设置会覆盖旧值。
     */
    bool setExtraData(int type, void* extraData)
    {
        m_extraDatas[type] = extraData;
        return true;
    }

    void* getExtraData(int type) const
    {
        auto iter = m_extraDatas.find(type);
        return iter == m_extraDatas.end() ? nullptr : iter->second;
    }

    bool removeExtraData(int type) { return m_extraDatas.erase(type) > 0; }

private:
    CodecSPtr m_codecData;
    RawSPtr   m_rawData;
    std::map<int, void*> m_extraDatas;
};

} // namespace zMedia

#endif // MEDIAFILTER2_FRAME_MEDIA_DATA_H_
