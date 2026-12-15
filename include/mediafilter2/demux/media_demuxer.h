/*
 * @file    media_demuxer.h
 * @brief   按文件内容自动识别 MP4 / MOV / AVI 的通用 demuxer。
 *
 *          - RIFF 'AVI ' → AviDemuxer；
 *          - 其他 ISO BMFF → Mp4Demuxer（MP4 与非分片 QuickTime MOV 共享解析器）；
 *          - format() 依据 ftyp major brand 与扩展名区分 MP4/MOV。
 *
 *          packet 顺序：
 *            - MP4/MOV：按 DTS 交织排序；
 *            - AVI    ：保持 movi 文件顺序。
 *          两者都保证同一轨道的 packet 顺序与时间戳单调。
 */
#pragma once
#ifndef MEDIAFILTER2_DEMUX_MEDIA_DEMUXER_H_
#define MEDIAFILTER2_DEMUX_MEDIA_DEMUXER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "mediafilter2/demux/demux_types.h"

namespace zMedia
{

class MediaDemuxer
{
public:
    using Statistics = DemuxStatistics;

    MediaDemuxer();
    ~MediaDemuxer();

    MediaDemuxer(MediaDemuxer&&) noexcept;
    MediaDemuxer& operator=(MediaDemuxer&&) noexcept;
    MediaDemuxer(const MediaDemuxer&) = delete;
    MediaDemuxer& operator=(const MediaDemuxer&) = delete;

    bool open(const std::string& path, std::string* error = nullptr);
    void close();

    bool isOpen() const;
    const std::string& path() const;
    uint64_t fileSize() const;

    /// 已识别的容器（Mp4 / Mov / Avi）
    DemuxFormat format() const;

    const std::vector<DemuxTrackInfo>& tracks() const;

    DemuxReadStatus readNextPacket(DemuxPacket& packet, std::string* error = nullptr);
    void rewind();

    Statistics statistics() const;
    void resetStatistics();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace zMedia

#endif // MEDIAFILTER2_DEMUX_MEDIA_DEMUXER_H_
