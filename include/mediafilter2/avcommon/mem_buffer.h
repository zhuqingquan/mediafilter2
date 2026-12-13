/*
 * @file    mem_buffer.h
 * @brief   一段主机内存 buffer。
 *
 *          参考 media_filter 中 MemBuf 的设计：
 *          - data()    整段内存首地址；
 *          - payload() 有效数据首地址，payload() = data() + payloadOffset()；
 *          - payloadSize() 有效数据长度。
 *
 *          与参考实现的差异：
 *          1. 明确区分「对象申请的内存」与「外部 attach 的内存」，
 *             attach 进来的内存永远不会被 MemBuf 释放（m_owned == false）。
 *          2. 支持移动构造/移动赋值，禁止拷贝（避免隐式的大块内存拷贝）。
 *          3. 修正了参考实现中 setPayloadOffset() 的边界处理。
 */
#pragma once
#ifndef MEDIAFILTER2_AVCOMMON_MEM_BUFFER_H_
#define MEDIAFILTER2_AVCOMMON_MEM_BUFFER_H_

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <type_traits>

#include "mediafilter2/avcommon/memory_allocator.h"

namespace zMedia
{

/// 向上对齐到 alignment 的整数倍，alignment 必须是 2 的幂
template <typename T>
constexpr T AlignTo(T value, T alignment)
{
    static_assert(std::is_integral<T>::value, "AlignTo requires an integral type");
    return static_cast<T>((value + alignment - 1) & ~(alignment - 1));
}

inline int Align4Bytes(int value)  { return AlignTo(value, 4); }
inline int Align16Bytes(int value) { return AlignTo(value, 16); }
inline int Align32Bytes(int value) { return AlignTo(value, 32); }

class MemBuf
{
public:
    using SPtr = std::shared_ptr<MemBuf>;

    MemBuf() = default;
    explicit MemBuf(size_t length, const MemoryAllocator& allocator = MemoryAllocator())
    {
        malloc(length, allocator);
    }
    ~MemBuf() { free(); }

    MemBuf(const MemBuf&) = delete;
    MemBuf& operator=(const MemBuf&) = delete;

    MemBuf(MemBuf&& other) noexcept { moveFrom(other); }
    MemBuf& operator=(MemBuf&& other) noexcept
    {
        if (this != &other)
        {
            free();
            moveFrom(other);
        }
        return *this;
    }

    /**
     * @brief 申请 length 字节内存（内部会做 32 字节对齐）。
     *        如果当前对象已持有内存则返回 0。
     * @return 申请到的逻辑长度；0 表示失败。
     */
    size_t malloc(size_t length, const MemoryAllocator& allocator = MemoryAllocator())
    {
        if (length == 0 || m_data != nullptr || m_length != 0)
            return 0;

        const MemoryAllocator& alloc = allocator.valid() ? allocator : MemoryAllocator::stdAllocator();
        const size_t capacity = AlignTo<size_t>(length, 32);
        auto* p = static_cast<uint8_t*>(alloc.mallocFunction()(capacity));
        if (p == nullptr)
            return 0;

        m_data       = p;
        m_length     = length;
        m_capacity   = capacity;
        m_owned      = true;
        m_allocator  = alloc;
        m_payloadOffset = 0;
        m_payloadSize   = 0;
        return m_length;
    }

    /**
     * @brief 绑定一段外部内存，MemBuf 不负责释放这段内存。
     *        如果当前对象已持有内存则返回 false。
     */
    bool attachData(uint8_t* data, size_t length)
    {
        if (data == nullptr || length == 0 || m_data != nullptr || m_length != 0)
            return false;

        m_data          = data;
        m_length        = length;
        m_capacity      = length;
        m_owned         = false;
        m_allocator     = MemoryAllocator();
        m_payloadOffset = 0;
        m_payloadSize   = length;
        return true;
    }

    /// 释放（或解绑）内存，返回释放前的逻辑长度
    size_t free()
    {
        if (m_data == nullptr)
            return 0;

        const size_t length = m_length;
        if (m_owned)
        {
            free_func ff = m_allocator.freeFunction();
            if (ff != nullptr)
                ff(m_data);
        }

        m_data          = nullptr;
        m_length        = 0;
        m_capacity      = 0;
        m_payloadOffset = 0;
        m_payloadSize   = 0;
        m_owned         = false;
        m_allocator     = MemoryAllocator();
        return length;
    }

    uint8_t*       data() noexcept { return m_data; }
    const uint8_t* data() const noexcept { return m_data; }

    /// 逻辑长度（malloc/attach 时传入的长度）
    size_t length() const noexcept { return m_length; }
    /// 实际可用的内存长度（可能因对齐大于 length()）
    size_t capacity() const noexcept { return m_capacity; }

    uint8_t*       payload() noexcept { return m_data ? m_data + m_payloadOffset : nullptr; }
    const uint8_t* payload() const noexcept { return m_data ? m_data + m_payloadOffset : nullptr; }

    size_t payloadOffset() const noexcept { return m_payloadOffset; }
    bool setPayloadOffset(size_t offset)
    {
        if (offset > m_length)
            return false;
        m_payloadOffset = offset;
        if (m_payloadOffset + m_payloadSize > m_length)
            m_payloadSize = m_length - m_payloadOffset;
        return true;
    }

    size_t payloadSize() const noexcept { return m_payloadSize; }
    bool setPayloadSize(size_t size)
    {
        if (m_payloadOffset + size > m_length)
            return false;
        m_payloadSize = size;
        return true;
    }

    const MemoryAllocator& memAllocator() const noexcept { return m_allocator; }
    bool empty() const noexcept { return m_data == nullptr; }

private:
    void moveFrom(MemBuf& other) noexcept
    {
        m_data          = other.m_data;
        m_length        = other.m_length;
        m_capacity      = other.m_capacity;
        m_payloadOffset = other.m_payloadOffset;
        m_payloadSize   = other.m_payloadSize;
        m_owned         = other.m_owned;
        m_allocator     = other.m_allocator;

        other.m_data          = nullptr;
        other.m_length        = 0;
        other.m_capacity      = 0;
        other.m_payloadOffset = 0;
        other.m_payloadSize   = 0;
        other.m_owned         = false;
        other.m_allocator     = MemoryAllocator();
    }

private:
    uint8_t*      m_data          = nullptr;
    size_t        m_length        = 0;  // 逻辑长度
    size_t        m_capacity      = 0;  // 实际分配长度
    size_t        m_payloadOffset = 0;
    size_t        m_payloadSize   = 0;
    bool          m_owned         = false;
    MemoryAllocator m_allocator;
};

} // namespace zMedia

#endif // MEDIAFILTER2_AVCOMMON_MEM_BUFFER_H_
