/*
 * @file    pcm_data.cpp
 * @brief   PcmData 的实现。
 */
#include "mediafilter2/frame/pcm_data.h"

#include <algorithm>
#include <cstring>

namespace zMedia
{

PcmData::PcmData(int channels, int samplerate, E_PCMFMT pcmfmt)
    : m_format(channels, samplerate, pcmfmt)
{
}

PcmData::~PcmData()
{
    free();
}

bool PcmData::attachBuffer(const BufferPtr& buffer)
{
    if (!buffer || buffer->type() != MediaBuffer::Type::Audio || !buffer->isValid())
        return false;

    m_buffer = buffer;
    m_buf.free();
    m_format = buffer->audioFormat();
    m_timestamp = static_cast<uint64_t>(buffer->pts());
    return true;
}

size_t PcmData::malloc_timecount(int timecountMs, const MemoryAllocator& allocator)
{
    if (m_buffer || !m_format.isValid() || timecountMs <= 0)
        return 0;

    const uint64_t samplesPerChannel =
        static_cast<uint64_t>(m_format.samplerate) * static_cast<uint64_t>(timecountMs) / 1000;
    if (samplesPerChannel == 0)
        return 0;

    return malloc_samplecount(static_cast<uint32_t>(samplesPerChannel), allocator);
}

size_t PcmData::malloc_samplecount(uint32_t sampleCountPerChannel,
                                   const MemoryAllocator& allocator)
{
    if (m_buffer || !m_format.isValid() || sampleCountPerChannel == 0)
        return 0;

    const size_t bytes = static_cast<size_t>(sampleCountPerChannel)
                       * static_cast<size_t>(m_format.bytesPerFrame());

    const size_t allocated = m_buf.malloc(bytes, allocator);
    if (allocated == 0)
        return 0;

    m_buf.setPayloadSize(0);
    return allocated;
}

size_t PcmData::free()
{
    const size_t released = m_buf.free();
    m_buffer.reset();
    return released;
}

size_t PcmData::appendData(const uint8_t* data, size_t bytesCount)
{
    if (m_buffer || data == nullptr || bytesCount == 0 || !m_format.isValid())
        return 0;

    const size_t frameBytes = static_cast<size_t>(m_format.bytesPerFrame());
    if (frameBytes == 0)
        return 0;

    const size_t aligned = bytesCount - (bytesCount % frameBytes);
    const size_t writeBytes = std::min(aligned, freeSize());
    if (writeBytes == 0)
        return 0;

    uint8_t* dst = m_buf.data() + m_buf.payloadOffset() + m_buf.payloadSize();
    std::memcpy(dst, data, writeBytes);
    m_buf.setPayloadSize(m_buf.payloadSize() + writeBytes);
    return writeBytes;
}

bool PcmData::isSilence() const
{
    const size_t bytes = size();
    if (bytes == 0)
        return true;

    const uint8_t* src = payload();
    for (size_t i = 0; i < bytes; ++i)
    {
        if (src[i] != 0)
            return false;
    }
    return true;
}

uint32_t PcmData::sampleCount() const
{
    const int bytesPerSample = m_format.bytesPerSample();
    if (bytesPerSample <= 0)
        return 0;
    return static_cast<uint32_t>(size() / static_cast<size_t>(bytesPerSample));
}

uint32_t PcmData::sampleCountPerChannel() const
{
    if (m_format.channel <= 0)
        return 0;
    return sampleCount() / static_cast<uint32_t>(m_format.channel);
}

int PcmData::timeCount() const
{
    if (m_format.samplerate <= 0)
        return 0;
    const uint64_t samples = sampleCountPerChannel();
    return static_cast<int>(samples * 1000 / static_cast<uint64_t>(m_format.samplerate));
}

} // namespace zMedia
