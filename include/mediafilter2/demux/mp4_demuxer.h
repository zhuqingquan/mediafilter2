/*
 * @file    mp4_demuxer.h
 * @brief   不依赖第三方音视频库的 MP4/MOV（ISO BMFF）demuxer。
 *
 *          MP4 与非分片 QuickTime MOV 共享 ISO BMFF 的 moov/trak/stbl 结构；
 *          当前实现读取 non-fragmented 文件：
 *            - 解析 moov/trak/stbl 中的 sample table；
 *            - 按 DTS 顺序输出交织后的音视频 packet；
 *            - sample 数据直接指向只读 mmap，不在读取时复制；
 *            - H.264/H.265 的 avcC/hvcC 与 AAC 的 ASC 会被解析出来，
 *              供拆流层生成 Annex-B / ADTS 裸流；
 *            - 支持 QuickTime audio sample entry version 0/1（v1 常见于 MOV）。
 *
 *          类型 DemuxTrackInfo/DemuxPacket 也供 AVI demuxer 使用；本头文件保留
 *          Mp4TrackInfo/Mp4Packet 兼容别名。
 */
#pragma once
#ifndef MEDIAFILTER2_DEMUX_MP4_DEMUXER_H_
#define MEDIAFILTER2_DEMUX_MP4_DEMUXER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "mediafilter2/demux/demux_types.h"

namespace zMedia
{

using Mp4TrackInfo = DemuxTrackInfo;
using Mp4Packet = DemuxPacket;
using Mp4ReadStatus = DemuxReadStatus;

/// 兼容旧 API 的 codec 辅助函数；新代码建议使用 demuxCodecName/Extension。
inline const char* mp4CodecName(uint32_t fourcc) { return demuxCodecName(fourcc); }
inline const char* mp4CodecExtension(uint32_t fourcc) { return demuxCodecExtension(fourcc); }

/**
 * @brief 非分片 MP4/MOV 的只读 demuxer。
 *
 * 打开时一次性解析 moov 与 sample table，并校验 chunk 范围。
 * 之后按 DTS 升序输出 packet；时间相同的轨道按文件中的 trak 顺序稳定排序。
 * sample 内容不复制，直接指向 mmap；因此 close()/析构前不要修改输入文件。
 */
class Mp4Demuxer
{
public:
    using Statistics = DemuxStatistics;

    Mp4Demuxer();
    ~Mp4Demuxer();

    Mp4Demuxer(Mp4Demuxer&&) noexcept;
    Mp4Demuxer& operator=(Mp4Demuxer&&) noexcept;
    Mp4Demuxer(const Mp4Demuxer&) = delete;
    Mp4Demuxer& operator=(const Mp4Demuxer&) = delete;

    /// 打开并解析文件；失败时保持关闭状态并写入 error
    bool open(const std::string& path, std::string* error = nullptr);

    /// 释放映射并回到关闭状态；可重复调用
    void close();

    bool isOpen() const;
    const std::string& path() const;
    uint64_t fileSize() const;

    /// 当前文件中的音视频轨道（按 moov 中的 trak 顺序）
    const std::vector<DemuxTrackInfo>& tracks() const;

    /**
     * @brief 读取下一个 packet（按 DTS 交织输出，直到全部轨道结束）。
     * @return Ok / Eof / Error。Eof 时 error 为空。
     */
    DemuxReadStatus readNextPacket(DemuxPacket& packet, std::string* error = nullptr);

    /// 回到文件开头重新读取，并清零 Statistics；文件映射与解析结果保留
    void rewind();

    Statistics statistics() const;
    void resetStatistics();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace zMedia

#endif // MEDIAFILTER2_DEMUX_MP4_DEMUXER_H_
