/*
 * @file    codec_data.h
 * @brief   编码后的音视频数据帧（码流帧）。
 *
 *          参考 media_filter 中 CodecMediaData.h 的 PictureCodec / AudioCodec：
 *          FOURCC + 帧类型 + 时间戳 + 码流内存。
 */
#pragma once
#ifndef MEDIAFILTER2_FRAME_CODEC_DATA_H_
#define MEDIAFILTER2_FRAME_CODEC_DATA_H_

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

#include "mediafilter2/avcommon/fourcc.h"
#include "mediafilter2/avcommon/mem_buffer.h"

namespace zMedia
{

/// 编码后的视频帧
class PictureCodec
{
public:
    using SPtr = std::shared_ptr<PictureCodec>;

    PictureCodec() = default;

    PictureCodec(uint32_t fourcc, uint32_t subtype)
        : m_frameType(fourcc), m_subtype(subtype) {}

    PictureCodec(uint32_t fourcc, uint32_t subtype, size_t length,
                 const MemoryAllocator& allocator = MemoryAllocator())
        : m_frameType(fourcc), m_subtype(subtype)
    {
        allocData(length, allocator);
    }

    /// 申请 length 字节并拷贝 src 的内容
    PictureCodec(uint32_t fourcc, uint32_t subtype, const uint8_t* src, size_t length,
                 const MemoryAllocator& allocator = MemoryAllocator())
        : m_frameType(fourcc), m_subtype(subtype)
    {
        allocData(src, length, allocator);
    }

    ~PictureCodec() = default;

    PictureCodec(const PictureCodec&) = delete;
    PictureCodec& operator=(const PictureCodec&) = delete;

    void setFrameType(uint32_t fourcc) { m_frameType = fourcc; }
    uint32_t getFrameType() const { return m_frameType; }

    void setSubtype(uint32_t subtype) { m_subtype = subtype; }
    uint32_t getSubtype() const { return m_subtype; }

    void setPts(int64_t pts) { m_pts = pts; }
    int64_t getPts() const { return m_pts; }

    void setDts(int64_t dts) { m_dts = dts; }
    int64_t getDts() const { return m_dts; }

    size_t allocData(size_t length, const MemoryAllocator& allocator = MemoryAllocator())
    {
        const size_t ret = m_buf.malloc(length, allocator);
        if (ret > 0)
            m_buf.setPayloadSize(length);
        return ret;
    }

    size_t allocData(const uint8_t* src, size_t length,
                     const MemoryAllocator& allocator = MemoryAllocator())
    {
        if (src == nullptr || length == 0)
            return 0;
        const size_t ret = allocData(length, allocator);
        if (ret < length)
            return ret;
        std::memcpy(m_buf.data(), src, length);
        return ret;
    }

    bool attachData(uint8_t* data, size_t length)
    {
        return m_buf.attachData(data, length);
    }

    size_t free() { return m_buf.free(); }

    uint8_t*       data() noexcept { return m_buf.data(); }
    const uint8_t* data() const noexcept { return m_buf.data(); }
    const MemBuf&  buffer() const noexcept { return m_buf; }
    size_t size() const noexcept { return m_buf.payloadSize(); }

    void clear()
    {
        m_buf.setPayloadOffset(0);
        m_buf.setPayloadSize(0);
    }

private:
    uint32_t m_frameType = FOURCC_Unknown;
    uint32_t m_subtype   = 0;
    MemBuf   m_buf;
    int64_t  m_pts = 0;
    int64_t  m_dts = 0;
};

/// 编码后的音频帧
class AudioCodec
{
public:
    using SPtr = std::shared_ptr<AudioCodec>;

    AudioCodec() = default;

    explicit AudioCodec(uint32_t fourcc) : m_fourcc(fourcc) {}

    AudioCodec(uint32_t fourcc, size_t length,
               const MemoryAllocator& allocator = MemoryAllocator())
        : m_fourcc(fourcc)
    {
        allocData(length, allocator);
    }

    AudioCodec(uint32_t fourcc, const uint8_t* src, size_t length,
               const MemoryAllocator& allocator = MemoryAllocator())
        : m_fourcc(fourcc)
    {
        allocData(src, length, allocator);
    }

    ~AudioCodec() = default;

    AudioCodec(const AudioCodec&) = delete;
    AudioCodec& operator=(const AudioCodec&) = delete;

    void setTimestamp(uint64_t ts) { m_timestamp = ts; }
    uint64_t getTimestamp() const { return m_timestamp; }

    void setFourCC(uint32_t fourcc) { m_fourcc = fourcc; }
    uint32_t getFourCC() const { return m_fourcc; }
    // 兼容参考库中的拼写
    void setFORCC(uint32_t fourcc) { m_fourcc = fourcc; }
    uint32_t getFORCC() const { return m_fourcc; }

    void setSubtype(uint32_t subtype) { m_subtype = subtype; }
    uint32_t getSubtype() const { return m_subtype; }

    size_t allocData(size_t length, const MemoryAllocator& allocator = MemoryAllocator())
    {
        const size_t ret = m_buf.malloc(length, allocator);
        if (ret > 0)
            m_buf.setPayloadSize(length);
        return ret;
    }

    size_t allocData(const uint8_t* src, size_t length,
                     const MemoryAllocator& allocator = MemoryAllocator())
    {
        if (src == nullptr || length == 0)
            return 0;
        const size_t ret = allocData(length, allocator);
        if (ret < length)
            return ret;
        std::memcpy(m_buf.data(), src, length);
        return ret;
    }

    bool attachData(uint8_t* data, size_t length)
    {
        return m_buf.attachData(data, length);
    }

    size_t free() { return m_buf.free(); }

    uint8_t*       data() noexcept { return m_buf.data(); }
    const uint8_t* data() const noexcept { return m_buf.data(); }
    const MemBuf&  buffer() const noexcept { return m_buf; }
    size_t size() const noexcept { return m_buf.payloadSize(); }

    /// 编解码器需要的 header（如 AAC 的 ADTS）
    const uint8_t* getHeader(int* length = nullptr) const
    {
        if (length != nullptr)
            *length = m_headerLen;
        return m_headerLen > 0 ? m_header : nullptr;
    }

    bool setHeader(const uint8_t* header, int length)
    {
        if (header == nullptr || length <= 0 || length > static_cast<int>(sizeof(m_header)))
            return false;
        std::memcpy(m_header, header, static_cast<size_t>(length));
        m_headerLen = length;
        return true;
    }

private:
    uint32_t m_fourcc    = FOURCC_Unknown;
    uint32_t m_subtype   = 0;
    uint64_t m_timestamp = 0;
    MemBuf   m_buf;

    uint8_t m_header[128] = {0};  ///< 编码数据的 header
    int     m_headerLen    = 0;   ///< header 的有效长度
};

} // namespace zMedia

#endif // MEDIAFILTER2_FRAME_CODEC_DATA_H_
