/*
 * @file    texture_ref.h
 * @brief   GPU 纹理的引用计数容器。
 *
 *          GL 纹理的创建/销毁对线程和上下文有要求，因此本类只做三件事：
 *            1. 持有纹理 ID / target / internalFormat；
 *            2. 用引用计数决定「最后一个使用者」何时可以通知释放；
 *            3. 提供 lock()/unlock() 让多线程访问同一纹理时串行化。
 *
 *          典型用法（创建者线程）：
 *              auto tex = std::make_shared<TextureRef>(id, GL_TEXTURE_2D, GL_RGBA8,
 *                                                       [](uint32_t id) { glDeleteTextures(1, &id); });
 *              buffer->setTexture(tex);       // 下游节点共享同一个 TextureRef
 *              ...
 *              tex->onOwnerReleased();        // 创建者主动销毁纹理后调用
 *
 *          注意：ReleaseFn 在最后一个 shared_ptr 析构时执行，执行线程不确定；
 *          如果 glDeleteTextures 必须在特定上下文/线程执行，应由创建者显式
 *          onOwnerReleased() 并清理回调，而不是依赖析构。
 */
#pragma once
#ifndef MEDIAFILTER2_BUFFER_TEXTURE_REF_H_
#define MEDIAFILTER2_BUFFER_TEXTURE_REF_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>

namespace zMedia
{

class TextureRef : public std::enable_shared_from_this<TextureRef>
{
public:
    using Ptr = std::shared_ptr<TextureRef>;
    using ReleaseFn = std::function<void(uint32_t textureId)>;

    TextureRef(uint32_t textureId, uint32_t target, uint32_t internalFormat,
               ReleaseFn onRelease = ReleaseFn());
    ~TextureRef();

    TextureRef(const TextureRef&) = delete;
    TextureRef& operator=(const TextureRef&) = delete;

    uint32_t id() const;
    uint32_t target() const;
    uint32_t internalFormat() const;

    bool valid() const;
    int holderCount() const;

    /// 创建者销毁底层纹理后调用：此后 lock() 失败，release 回调被清除
    void onOwnerReleased();

    /// 加锁并取出纹理 ID，失败（纹理已释放）返回 false
    bool lock(uint32_t* textureId = nullptr);

    /// 解锁
    void unlock();

    int lockCount() const;

    void setReleaseCallback(ReleaseFn onRelease);

private:
    mutable std::mutex m_mutex;
    uint32_t m_textureId;
    uint32_t m_target;
    uint32_t m_internalFormat;
    int m_lockCount = 0;
    ReleaseFn m_onRelease;
};

} // namespace zMedia

#endif // MEDIAFILTER2_BUFFER_TEXTURE_REF_H_
