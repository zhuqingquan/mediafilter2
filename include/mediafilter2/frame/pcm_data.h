/*
 * @file    pcm_data.h
 * @brief   一帧 PCM 音频数据。
 *
 *          参考 media_filter 中 PcmData 的设计（MemBuf + 采样格式 + 时间戳）。
 *          与参考实现的差异：
 *          1. 使用 PCM_FORMAT（E_PCMFMT + channels + samplerate）描述格式，
 *             支持 planar / 浮点等格式，而不再局限 AudioSampelTypeSize；
 *          2. 时间长度由有效数据量推导，不需要单独缓存。
 */
#pragma once
#ifndef MEDIAFILTER2_FRAME_PCM_DATA_H_
#define MEDIAFILTER2_FRAME_PCM_DATA_H_

#include <cstddef>
#include <cstdint>
#include <memory>

#include "mediafilter2/avcommon/audio_format.h"
#include "mediafilter2/avcommon/frame_metadata.h"
#include "mediafilter2/avcommon/mem_buffer.h"
#include "mediafilter2/buffer/media_buffer.h"

namespace zMedia
{

class PcmData : public FrameMetaDataValid
{
public:
    using SPtr = std::shared_ptr<PcmData>;

    PcmData(int channels, int samplerate, E_PCMFMT pcmfmt);
    ~PcmData();

    PcmData(const PcmData&) = delete;
    PcmData& operator=(const PcmData&) = delete;

    const PCM_FORMAT& format() const noexcept
    {
        return m_buffer ? m_buffer->audioFormat() : m_format;
    }

    /// 绑定 MediaBuffer（音频帧池/零拷贝）
    bool attachBuffer(const BufferPtr& buffer);

    const BufferPtr& mediaBuffer() const noexcept { return m_buffer; }

    int channels() const noexcept { return m_format.channel; }
    int sampleRate() const noexcept { return m_format.samplerate; }
    int bytesPerSample() const noexcept { return m_format.bytesPerSample(); }
    int bytesPerFrame() const noexcept { return m_format.bytesPerFrame(); }

    /**
     * @brief 按可播放时长申请内存。
     * @param timecountMs 时长，毫秒
     * @return 申请到的字节数；0 表示失败
     */
    size_t malloc_timecount(int timecountMs, const MemoryAllocator& allocator = MemoryAllocator());

    /**
     * @brief 按每个声道的采样点数申请内存。
     * @return 申请到的字节数；0 表示失败
     */
    size_t malloc_samplecount(uint32_t sampleCountPerChannel,
                              const MemoryAllocator& allocator = MemoryAllocator());

    /// 释放内存
    size_t free();

    /// 追加 PCM 数据，返回实际拷贝的字节数
    size_t appendData(const uint8_t* data, size_t bytesCount);

    /// 整帧数据是否全为静音（全 0）
    bool isSilence() const;

    const MemBuf& buffer() const noexcept { return m_buf; }

    const uint8_t* data() const noexcept { return m_buffer ? m_buffer->data() : m_buf.data(); }
    uint8_t*       data() noexcept { return m_buffer ? m_buffer->data() : m_buf.data(); }
    const uint8_t* payload() const noexcept { return m_buffer ? m_buffer->data() : m_buf.payload(); }
    uint8_t*       payload() noexcept { return m_buffer ? m_buffer->data() : m_buf.payload(); }

    size_t capacity() const noexcept { return m_buffer ? m_buffer->size() : m_buf.length(); }
    size_t size() const noexcept { return m_buffer ? m_buffer->size() : m_buf.payloadSize(); }
    size_t freeSize() const noexcept
    {
        if (m_buffer)
            return 0;
        const size_t used = m_buf.payloadOffset() + size();
        return used < capacity() ? capacity() - used : 0;
    }
    bool empty() const noexcept { return size() == 0; }
    bool full() const noexcept { return m_buffer ? true : size() >= capacity(); }

    void clear() noexcept
    {
        if (m_buffer)
            return;
        m_buf.setPayloadOffset(0);
        m_buf.setPayloadSize(0);
    }

    bool setPayloadOffset(size_t offset)
    {
        return m_buffer ? false : m_buf.setPayloadOffset(offset);
    }
    bool setPayloadSize(size_t size)
    {
        return m_buffer ? false : m_buf.setPayloadSize(size);
    }

    /// 有效数据的总采样点数（所有声道）
    uint32_t sampleCount() const;
    /// 每个声道的采样点数
    uint32_t sampleCountPerChannel() const;
    /// 有效数据对应的时长，毫秒
    int timeCount() const;

    void setTimestamp(uint64_t ts) noexcept
    {
        m_timestamp = ts;
        if (m_buffer)
            m_buffer->setPts(static_cast<int64_t>(ts));
    }

    uint64_t timestamp() const noexcept
    {
        return m_buffer ? static_cast<uint64_t>(m_buffer->pts()) : m_timestamp;
    }

private:
    PCM_FORMAT m_format;
    MemBuf     m_buf;
    BufferPtr  m_buffer;
    uint64_t   m_timestamp = 0;
};

} // namespace zMedia

#endif // MEDIAFILTER2_FRAME_PCM_DATA_H_
