/*
 * @file    frame_metadata.h
 * @brief   挂在一帧数据上的自定义元信息（key-value）。
 *
 *          参考 media_filter 中 FrameMetaData / FrameMetaDataValid。
 *          任何 PictureRaw / PcmData / VideoData / AudioData 都可以携带一份
 *          FrameMetaData，用于在整条 Filter 链上传递业务信息
 *          （例如：帧序号、采集时间、是否关键帧、ROI 等）。
 */
#pragma once
#ifndef MEDIAFILTER2_AVCOMMON_FRAME_METADATA_H_
#define MEDIAFILTER2_AVCOMMON_FRAME_METADATA_H_

#include <map>
#include <memory>
#include <string>

namespace zMedia
{

class FrameMetaData
{
public:
    using SPtr = std::shared_ptr<FrameMetaData>;

    /// 设置一项元数据，key 已存在时覆盖旧值
    void set(const std::string& key, const std::string& value) { m_datas[key] = value; }

    /// 批量设置元数据
    void set(const std::map<std::string, std::string>& metadata)
    {
        for (const auto& item : metadata)
            m_datas[item.first] = item.second;
    }

    /// 将另一份元数据合并到当前对象（同 key 覆盖）
    void set(const FrameMetaData& meta)
    {
        for (const auto& item : meta.m_datas)
            m_datas[item.first] = item.second;
    }

    void set(const FrameMetaData::SPtr& meta)
    {
        if (meta)
            set(*meta);
    }

    /// 读一项元数据，不存在时返回空串
    const std::string& get(const std::string& key) const
    {
        auto iter = m_datas.find(key);
        if (iter == m_datas.end())
            return emptyValue();
        return iter->second;
    }

    const std::map<std::string, std::string>& all() const { return m_datas; }
    bool empty() const { return m_datas.empty(); }
    void clear() { m_datas.clear(); }

    std::string toString() const
    {
        std::string result = "[";
        for (const auto& item : m_datas)
            result += item.first + ":" + item.second + ",";
        result += "]";
        return result;
    }

private:
    static const std::string& emptyValue()
    {
        static const std::string kEmpty;
        return kEmpty;
    }

    std::map<std::string, std::string> m_datas;
};

/**
 * @brief 便捷基类：让数据对象「按需」持有一份 FrameMetaData。
 */
class FrameMetaDataValid
{
public:
    FrameMetaData::SPtr getMetaData() const { return m_metaData; }

    FrameMetaData::SPtr getOrCreateMetaData()
    {
        if (!m_metaData)
            m_metaData = std::make_shared<FrameMetaData>();
        return m_metaData;
    }

    void setMetaData(const FrameMetaData::SPtr& meta)
    {
        if (!meta)
            return;
        getOrCreateMetaData()->set(*meta);
    }

    void setMetaData(const std::string& key, const std::string& value)
    {
        getOrCreateMetaData()->set(key, value);
    }

    const std::string& getMetaData(const std::string& key) const
    {
        static const std::string kEmpty;
        return m_metaData ? m_metaData->get(key) : kEmpty;
    }

    bool hasMetaData() const { return m_metaData != nullptr && !m_metaData->empty(); }

protected:
    FrameMetaData::SPtr m_metaData;
};

} // namespace zMedia

#endif // MEDIAFILTER2_AVCOMMON_FRAME_METADATA_H_
