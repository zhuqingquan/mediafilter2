/*
 * @file    avi_demuxer.h
 * @brief   不依赖第三方音视频库的 AVI（RIFF）demuxer。
 *
 *          当前支持：
 *            - 标准 AVI（RIFF 'AVI '）与 OpenDML（追加 RIFF 'AVIX'）的 movi 扫描；
 *            - strl/strh/strf 解析，按文件中的 chunk 顺序输出音视频 packet；
 *            - 视频：H.264（Annex-B 或带 avcC 的长度前缀）、H.265（Annex-B 或 hvcC）、
 *              MPEG-4 Visual（raw VOP，输出 .m4v）、MJPEG（输出 .mjpeg）；
 *            - 音频：AAC（raw access unit + ASC，输出 ADTS）、MP3（raw，输出 .mp3）、
 *              PCM（WAVE_FORMAT_PCM，输出 .wav）。
 *
 *          不支持 idx1 时，视频关键帧按码流特征（IDR/IRAP/I-VOP）最佳努力识别；
 *          有 idx1 时使用 AVIIF_KEYFRAME 位。AVI 的压缩音频时长为基于
 *          码流/平均码率的估算，不保证与播放器显示完全一致。
 */
#pragma once
#ifndef MEDIAFILTER2_DEMUX_AVI_DEMUXER_H_
#define MEDIAFILTER2_DEMUX_AVI_DEMUXER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "mediafilter2/demux/demux_types.h"

namespace zMedia
{

/// AVI 文件只读 demuxer；读取顺序保持 movi 中的 chunk 顺序。
class AviDemuxer
{
public:
    using Statistics = DemuxStatistics;

    AviDemuxer();
    ~AviDemuxer();

    AviDemuxer(AviDemuxer&&) noexcept;
    AviDemuxer& operator=(AviDemuxer&&) noexcept;
    AviDemuxer(const AviDemuxer&) = delete;
    AviDemuxer& operator=(const AviDemuxer&) = delete;

    bool open(const std::string& path, std::string* error = nullptr);
    void close();

    bool isOpen() const;
    const std::string& path() const;
    uint64_t fileSize() const;

    /// 音视频轨道（按 AVI stream 顺序；trackId = stream index + 1）
    const std::vector<DemuxTrackInfo>& tracks() const;

    /// 按文件内 chunk 顺序读取下一个 packet
    DemuxReadStatus readNextPacket(DemuxPacket& packet, std::string* error = nullptr);

    void rewind();

    Statistics statistics() const;
    void resetStatistics();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace zMedia

#endif // MEDIAFILTER2_DEMUX_AVI_DEMUXER_H_
