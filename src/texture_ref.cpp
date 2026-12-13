/*
 * @file    texture_ref.cpp
 * @brief   TextureRef 实现。
 */
#include "mediafilter2/buffer/texture_ref.h"

#include <utility>

namespace zMedia
{

TextureRef::TextureRef(uint32_t textureId, uint32_t target, uint32_t internalFormat,
                       ReleaseFn onRelease)
    : m_textureId(textureId)
    , m_target(target)
    , m_internalFormat(internalFormat)
    , m_onRelease(std::move(onRelease))
{
}

TextureRef::~TextureRef()
{
    ReleaseFn callback;
    uint32_t textureId = 0;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        textureId = m_textureId;
        callback = std::move(m_onRelease);
        m_onRelease = nullptr;
        m_textureId = 0;
    }

    if (callback && textureId != 0)
        callback(textureId);
}

uint32_t TextureRef::id() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_textureId;
}

uint32_t TextureRef::target() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_target;
}

uint32_t TextureRef::internalFormat() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_internalFormat;
}

bool TextureRef::valid() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_textureId != 0;
}

int TextureRef::holderCount() const
{
    auto self = weak_from_this().lock();
    return self ? static_cast<int>(self.use_count()) - 1 : 0;
}

void TextureRef::onOwnerReleased()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_textureId = 0;
    m_onRelease = nullptr;
    m_lockCount = 0;
}

bool TextureRef::lock(uint32_t* textureId)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_textureId == 0)
        return false;

    ++m_lockCount;
    if (textureId != nullptr)
        *textureId = m_textureId;
    return true;
}

void TextureRef::unlock()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_lockCount > 0)
        --m_lockCount;
}

int TextureRef::lockCount() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_lockCount;
}

void TextureRef::setReleaseCallback(ReleaseFn onRelease)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_onRelease = std::move(onRelease);
}

} // namespace zMedia
