/*
 * @file    picture_raw.h
 * @brief   一帧原始图像（解码后 / 编码前）。
 *
 *          参考 media_filter 中 PictureRaw 的设计：PICTURE_FORMAT + MemBuf。
 *          与参考实现的差异：
 *          1. 去掉了 OpenGL TextureHolder 与 Overlay/AlphaMask（如需可后续扩展）；
 *          2. 增加 plane 抽象（planeCount / planeInfo），便于滤镜按平面处理；
 *          3. 增加 4:2:0 / 4:2:2 各平面的便捷访问接口。
 */
#pragma once
#ifndef MEDIAFILTER2_FRAME_PICTURE_RAW_H_
#define MEDIAFILTER2_FRAME_PICTURE_RAW_H_

#include <cstddef>
#include <cstdint>
#include <memory>

#include "mediafilter2/avcommon/frame_metadata.h"
#include "mediafilter2/avcommon/mem_buffer.h"
#include "mediafilter2/avcommon/video_format.h"
#include "mediafilter2/buffer/media_buffer.h"

namespace zMedia
{

/// E_PIXFMT 与 FOURCC 互转
int32_t PixfmtToFOURCC(E_PIXFMT pixfmt);
E_PIXFMT FOURCCToPixfmt(int32_t fourcc);

class PictureRaw : public FrameMetaDataValid
{
public:
    using SPtr = std::shared_ptr<PictureRaw>;

    /// 某一平面的内存信息
    struct PlaneInfo
    {
        uint8_t* data   = nullptr;
        int      stride = 0;   ///< 行字节数
        int      width  = 0;   ///< 该平面的逻辑宽（以像素/元素为单位）
        int      height = 0;   ///< 该平面的逻辑高
    };

    PictureRaw() = default;
    ~PictureRaw() = default;

    PictureRaw(const PictureRaw&) = delete;
    PictureRaw& operator=(const PictureRaw&) = delete;

    const PICTURE_FORMAT& format() const noexcept
    {
        return m_buffer ? m_buffer->videoFormat() : m_format;
    }

    bool isValid() const
    {
        if (m_buffer)
            return m_buffer->isValid();
        return m_format.isValid() && m_buf.data() != nullptr;
    }

    /**
     * @brief 按 fmt 申请图像内存。
     * @return 成功返回 true。申请失败时对象状态不变。
     */
    bool allocData(const PICTURE_FORMAT& fmt,
                   const MemoryAllocator& allocator = MemoryAllocator());

    /**
     * @brief 绑定外部图像内存，PictureRaw 不负责释放该内存。
     */
    bool attachData(uint8_t* data, size_t length, const PICTURE_FORMAT& fmt);

    /// 释放图像数据并复位格式
    void freeData();

    /**
     * @brief 绑定一个 MediaBuffer（帧池/零拷贝/设备内存）。
     *        绑定后 format()/data()/planeInfo()/texture() 都转发到该 buffer。
     */
    bool attachBuffer(const BufferPtr& buffer);

    /// 当前绑定的 MediaBuffer（未绑定返回空）
    const BufferPtr& mediaBuffer() const noexcept { return m_buffer; }
    bool hasMediaBuffer() const noexcept { return m_buffer != nullptr; }

    /// 绑定的 GPU 纹理（来自 MediaBuffer），没有则返回 nullptr
    TextureRef::Ptr texture() const;

    /// 旧接口：仅在未绑定 MediaBuffer 时有效
    const MemBuf& buffer() const noexcept { return m_buf; }

    const uint8_t* data() const noexcept;
    uint8_t*       data() noexcept;

    /// 一帧图像占用的字节数
    size_t size() const;

    bool empty() const { return !isValid(); }

    // ---- 平面访问 ----

    int planeCount() const { return format().planeCount(); }

    /// 获取第 index 个平面的信息，失败返回 false
    bool planeInfo(int index, PlaneInfo& info) const;

    /// 获取第 index 个平面的首地址，失败返回 nullptr
    const uint8_t* planeData(int index) const;


    /// 以下接口在格式不匹配时返回 nullptr，语义与参考实现一致
    const uint8_t* rgb() const;
    const uint8_t* yuv() const;
    const uint8_t* y() const;
    const uint8_t* u() const;
    const uint8_t* v() const;
    const uint8_t* uv() const;

    void setTimestamp(int64_t pts) noexcept
    {
        m_timestamp = pts;
        if (m_buffer)
            m_buffer->setPts(pts);
    }

    int64_t timestamp() const noexcept
    {
        return m_buffer ? m_buffer->pts() : m_timestamp;
    }

private:
    PICTURE_FORMAT m_format;
    MemBuf         m_buf;
    BufferPtr      m_buffer;      ///< 帧池/零拷贝 buffer（优先于 m_buf）
    int64_t        m_timestamp = 0;
};

} // namespace zMedia

#endif // MEDIAFILTER2_FRAME_PICTURE_RAW_H_
