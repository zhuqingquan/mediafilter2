/*
 * @file    picture_raw.cpp
 * @brief   PictureRaw 的实现：内存申请、平面计算、像素格式与 FOURCC 互转。
 */
#include "mediafilter2/frame/picture_raw.h"

#include <cstring>

#include "mediafilter2/avcommon/fourcc.h"

namespace zMedia
{

int32_t PixfmtToFOURCC(E_PIXFMT pixfmt)
{
    switch (pixfmt)
    {
    case PIXFMT_E_YUY2:  return static_cast<int32_t>(FOURCC_YUY2);
    case PIXFMT_E_UYVY:  return static_cast<int32_t>(FOURCC_UYVY);
    case PIXFMT_E_RGB24: return static_cast<int32_t>(FOURCC_RGB24);
    case PIXFMT_E_RGB32: return static_cast<int32_t>(FOURCC_RGB32);
    case PIXFMT_E_RGBA:  return static_cast<int32_t>(FOURCC_RGBA);
    case PIXFMT_E_BGRA:  return static_cast<int32_t>(FOURCC_BGRA);
    case PIXFMT_E_YV12:  return static_cast<int32_t>(FOURCC_YV12);
    case PIXFMT_E_I420:  return static_cast<int32_t>(FOURCC_I420);
    case PIXFMT_E_NV12:  return static_cast<int32_t>(FOURCC_NV12);
    default:             return static_cast<int32_t>(FOURCC_Unknown);
    }
}

E_PIXFMT FOURCCToPixfmt(int32_t fourcc)
{
    switch (static_cast<uint32_t>(fourcc))
    {
    case FOURCC_YUY2:
    case FOURCC_YUYV: return PIXFMT_E_YUY2;
    case FOURCC_UYVY: return PIXFMT_E_UYVY;
    case FOURCC_RGB24: return PIXFMT_E_RGB24;
    case FOURCC_RGB32: return PIXFMT_E_RGB32;
    case FOURCC_RGBA:  return PIXFMT_E_RGBA;
    case FOURCC_BGRA:  return PIXFMT_E_BGRA;
    case FOURCC_YV12:  return PIXFMT_E_YV12;
    case FOURCC_I420:
    case FOURCC_IYUV:  return PIXFMT_E_I420;
    case FOURCC_NV12:  return PIXFMT_E_NV12;
    default:           return PIXFMT_E_NONE;
    }
}

bool PictureRaw::allocData(const PICTURE_FORMAT& fmt, const MemoryAllocator& allocator)
{
    if (!fmt.isValid() || !m_buf.empty() || m_buffer)
        return false;

    const size_t pictureSize = GetPictureSize(fmt);
    if (pictureSize == 0)
        return false;

    const size_t allocated = m_buf.malloc(pictureSize, allocator);
    if (allocated == 0)
        return false;

    m_buf.setPayloadSize(pictureSize);
    m_format = fmt;
    return true;
}

bool PictureRaw::attachData(uint8_t* data, size_t length, const PICTURE_FORMAT& fmt)
{
    if (data == nullptr || !fmt.isValid())
        return false;

    const size_t pictureSize = GetPictureSize(fmt);
    if (length < pictureSize)
        return false;

    if (!m_buf.attachData(data, length))
        return false;

    m_buf.setPayloadSize(pictureSize);
    m_format = fmt;
    return true;
}

void PictureRaw::freeData()
{
    m_buffer.reset();
    m_buf.free();
    m_format = PICTURE_FORMAT();
    m_timestamp = 0;
}

bool PictureRaw::attachBuffer(const BufferPtr& buffer)
{
    if (!buffer || buffer->type() != MediaBuffer::Type::Video || !buffer->isValid())
        return false;

    m_buffer = buffer;
    m_buf.free();
    m_format = buffer->videoFormat();
    m_timestamp = buffer->pts();
    return true;
}

TextureRef::Ptr PictureRaw::texture() const
{
    return m_buffer ? m_buffer->texture() : TextureRef::Ptr();
}

const uint8_t* PictureRaw::data() const noexcept
{
    return m_buffer ? m_buffer->data() : m_buf.data();
}

uint8_t* PictureRaw::data() noexcept
{
    return m_buffer ? m_buffer->data() : m_buf.data();
}

size_t PictureRaw::size() const
{
    if (m_buffer)
        return m_buffer->size();
    return m_format.isValid() ? GetPictureSize(m_format) : 0;
}

bool PictureRaw::planeInfo(int index, PlaneInfo& info) const
{
    if (m_buffer)
    {
        if (!m_buffer->isHost() || index < 0 || index >= m_buffer->planeCount())
            return false;
        const MediaBuffer::Plane& plane = m_buffer->plane(index);
        info = PlaneInfo{plane.data, plane.stride, plane.width, plane.height};
        return plane.data != nullptr;
    }

    if (!m_format.isValid() || m_buf.data() == nullptr)
        return false;

    const int w  = m_format.w;
    const int h  = m_format.h;
    const int cw = ChromaWidth(w);
    const int ch = ChromaHeight(h);

    const size_t ySize      = static_cast<size_t>(m_format.y_stride) * static_cast<size_t>(h);
    const size_t chromaSize = static_cast<size_t>(m_format.u_stride) * static_cast<size_t>(ch);

    // planeInfo 为 const 接口，但返回的平面信息需要给滤镜做原地修改，
    // 这里与参考库保持一致：const 方法返回可写指针。
    uint8_t* base = const_cast<uint8_t*>(m_buf.data());

    switch (m_format.ePixfmt)
    {
    case PIXFMT_E_I420:  // yyyy uu vv
        switch (index)
        {
        case 0: info = {base, m_format.y_stride, w, h}; return true;
        case 1: info = {base + ySize, m_format.u_stride, cw, ch}; return true;
        case 2: info = {base + ySize + chromaSize, m_format.v_stride, cw, ch}; return true;
        default: return false;
        }

    case PIXFMT_E_YV12:  // yyyy vv uu
        switch (index)
        {
        case 0: info = {base, m_format.y_stride, w, h}; return true;
        case 1: info = {base + ySize, m_format.v_stride, cw, ch}; return true;
        case 2: info = {base + ySize + chromaSize, m_format.u_stride, cw, ch}; return true;
        default: return false;
        }

    case PIXFMT_E_NV12:  // yyyy uvuv
        switch (index)
        {
        case 0: info = {base, m_format.y_stride, w, h}; return true;
        case 1: info = {base + ySize, m_format.u_stride, cw, ch}; return true;
        default: return false;
        }

    default:  // packed 格式只有一个平面
        if (index != 0)
            return false;
        info = {base, m_format.y_stride, w, h};
        return true;
    }
}

const uint8_t* PictureRaw::planeData(int index) const
{
    PlaneInfo info;
    return planeInfo(index, info) ? info.data : nullptr;
}

const uint8_t* PictureRaw::rgb() const
{
    const PICTURE_FORMAT& fmt = format();
    if (!fmt.isValid())
        return nullptr;
    switch (fmt.ePixfmt)
    {
    case PIXFMT_E_RGB565:
    case PIXFMT_E_RGB24:
    case PIXFMT_E_RGB32:
    case PIXFMT_E_RGBA:
    case PIXFMT_E_BGRA:
    case PIXFMT_E_BGRX:
    case PIXFMT_E_R8:
        return m_buf.data();
    default:
        return nullptr;
    }
}

const uint8_t* PictureRaw::yuv() const
{
    const PICTURE_FORMAT& fmt = format();
    if (!fmt.isValid())
        return nullptr;
    switch (fmt.ePixfmt)
    {
    case PIXFMT_E_YV12:
    case PIXFMT_E_I420:
    case PIXFMT_E_NV12:
    case PIXFMT_E_YUY2:
    case PIXFMT_E_UYVY:
        return data();
    default:
        return nullptr;
    }
}

const uint8_t* PictureRaw::y() const
{
    const PICTURE_FORMAT& fmt = format();
    if (!fmt.isValid())
        return nullptr;
    switch (fmt.ePixfmt)
    {
    case PIXFMT_E_YV12:
    case PIXFMT_E_I420:
    case PIXFMT_E_NV12:
        return data();
    default:
        return nullptr;
    }
}

const uint8_t* PictureRaw::u() const
{
    switch (format().ePixfmt)
    {
    case PIXFMT_E_I420: return planeData(1);
    case PIXFMT_E_YV12: return planeData(2);
    default:            return nullptr;
    }
}

const uint8_t* PictureRaw::v() const
{
    switch (format().ePixfmt)
    {
    case PIXFMT_E_I420: return planeData(2);
    case PIXFMT_E_YV12: return planeData(1);
    default:            return nullptr;
    }
}

const uint8_t* PictureRaw::uv() const
{
    if (format().ePixfmt != PIXFMT_E_NV12)
        return nullptr;
    return planeData(1);
}

} // namespace zMedia
