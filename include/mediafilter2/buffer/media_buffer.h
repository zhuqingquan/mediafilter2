/*
 * @file    media_buffer.h
 * @brief   引用计数的媒体缓冲（帧池 + 零拷贝 + COW 的核心对象）。
 *
 * 设计要点
 * ---------------------------------------------------------------------------
 * - **引用计数**：BufferPtr（侵入式）共享同一块 MediaBuffer，跨节点传递只做
 *   引用计数增减，不发生内存拷贝；
 * - **帧池**：MediaBufferPool 按格式/尺寸复用 buffer，稳态 0 次 malloc；
 * - **零拷贝**：Video/Audio 数据在 Host 内存时直接共享；在 Device 内存
 *   （NvBufSurface / CUDA / dmabuf）时通过 Surface 共享原生句柄，CPU 不参与；
 * - **COW**：makeWritable() 在唯一引用时原地使用，在共享时复制一份（仅 Host）；
 *   Device 内存不可 CPU 复制，共享时返回 nullptr，由调用者申请新 surface；
 * - **纹理**：MediaBuffer 可挂 TextureRef（GPU 纹理引用计数），
 *   texture() 与 surface() 互斥/互补，由节点决定走哪条零拷贝路径。
 *
 * 典型用法
 * ---------------------------------------------------------------------------
 *      auto pool = MediaBufferPool::create();
 *      auto frame = pool->acquireVideo(PICTURE_FORMAT(1920, 1080, PIXFMT_E_NV12));
 *      // 写入数据后，交给下游：
 *      downstream->onFrame(frame);          // 只增加引用计数
 *      // 下游需要修改时：
 *      auto writable = frame->makeWritable();  // 唯一引用 -> 原 buffer
 */
#pragma once
#ifndef MEDIAFILTER2_BUFFER_MEDIA_BUFFER_H_
#define MEDIAFILTER2_BUFFER_MEDIA_BUFFER_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include "mediafilter2/avcommon/audio_format.h"
#include "mediafilter2/avcommon/video_format.h"
#include "mediafilter2/buffer/surface.h"
#include "mediafilter2/buffer/texture_ref.h"

namespace zMedia
{

class MediaBuffer;
class MediaBufferPool;

/**
 * @brief 侵入式引用计数指针，语义类似 shared_ptr 但没有额外控制块分配。
 */
class BufferPtr
{
public:
    BufferPtr() = default;
    BufferPtr(std::nullptr_t) {}

    /// addRef == true 时接管一个新引用；false 时「收养」调用者已有的引用
    explicit BufferPtr(MediaBuffer* buffer, bool addRef = true);

    BufferPtr(const BufferPtr& other);
    BufferPtr(BufferPtr&& other) noexcept;
    BufferPtr& operator=(const BufferPtr& other);
    BufferPtr& operator=(BufferPtr&& other) noexcept;
    ~BufferPtr();

    void reset();

    MediaBuffer* get() const noexcept { return m_buffer; }
    MediaBuffer* operator->() const noexcept { return m_buffer; }
    MediaBuffer& operator*() const noexcept { return *m_buffer; }
    explicit operator bool() const noexcept { return m_buffer != nullptr; }

    bool operator==(const BufferPtr& other) const noexcept { return m_buffer == other.m_buffer; }
    bool operator!=(const BufferPtr& other) const noexcept { return m_buffer != other.m_buffer; }
    bool operator==(std::nullptr_t) const noexcept { return m_buffer == nullptr; }
    bool operator!=(std::nullptr_t) const noexcept { return m_buffer != nullptr; }

    void swap(BufferPtr& other) noexcept { std::swap(m_buffer, other.m_buffer); }

private:
    MediaBuffer* m_buffer = nullptr;
};

class MediaBuffer
{
public:
    enum class Type
    {
        Unknown = 0,
        Video,
        Audio,
    };

    enum BufferFlag : uint32_t
    {
        FlagKeyframe      = 1u << 0,
        FlagEos           = 1u << 1,
        FlagDiscontinuity = 1u << 2,
    };

    struct Plane
    {
        uint8_t* data   = nullptr;
        size_t   size   = 0;
        int      stride = 0;
        int      width  = 0;
        int      height = 0;
    };

    struct Desc
    {
        Type           type        = Type::Unknown;
        PICTURE_FORMAT video;
        PCM_FORMAT     audio;
        size_t         payloadSize = 0;  ///< 音频有效字节数；视频由 video 推导

        bool isVideo() const { return type == Type::Video; }
        bool isAudio() const { return type == Type::Audio; }
        bool valid() const;
        size_t byteSize() const;

        bool operator<(const Desc& other) const;
        bool operator==(const Desc& other) const;
        bool operator!=(const Desc& other) const { return !(*this == other); }
    };

    MediaBuffer() = delete;
    ~MediaBuffer();

    MediaBuffer(const MediaBuffer&) = delete;
    MediaBuffer& operator=(const MediaBuffer&) = delete;

    // ---- 引用计数 ----

    void addRef() const noexcept;
    void release() const;

    int refCount() const noexcept
    {
        return m_refCount.load(std::memory_order_acquire);
    }

    /// 当前是否只有本对象一个引用（可以原地修改）
    bool isWritable() const noexcept { return refCount() == 1; }

    /// 引用计数归零时回调（用于把设备 buffer/surface 归还给自定义池）
    using ReleaseCallback = std::function<void()>;
    void setReleaseCallback(ReleaseCallback callback);

    /// 采集开始时间（steady_clock epoch 微秒），用于端到端延迟统计
    void setCaptureUs(uint64_t captureUs) noexcept { m_captureUs = captureUs; }
    uint64_t captureUs() const noexcept { return m_captureUs; }

    /**
     * @brief 共享生命周期 token（设备 buffer 的 slot 归还等）。
     *
     *        clone() 会复制该 token，因此扇出后的所有 buffer 都持有同一份
     *        owner；最后一个 clone 释放时才触发 token 析构（归还采集 slot）。
     *        不能再用 setReleaseCallback 代替：回调不会被 clone 复制。
     */
    void setOwnerToken(std::shared_ptr<void> owner) { m_ownerToken = std::move(owner); }
    const std::shared_ptr<void>& ownerToken() const noexcept { return m_ownerToken; }

    /// 再增加一个引用（共享），返回新的 BufferPtr
    BufferPtr share();

    /// 深拷贝（Host）或共享 surface/texture（Device）
    BufferPtr clone() const;

    /**
     * @brief COW：唯一引用时返回自身，共享的 Host buffer 复制一份；
     *        共享的 Device buffer 无法在 CPU 侧复制，返回 nullptr。
     */
    BufferPtr makeWritable();

    // ---- 类型 / 格式 ----

    Type type() const noexcept { return m_desc.type; }
    const Desc& desc() const noexcept { return m_desc; }
    const PICTURE_FORMAT& videoFormat() const noexcept { return m_desc.video; }
    const PCM_FORMAT& audioFormat() const noexcept { return m_desc.audio; }

    MemoryDomain domain() const noexcept;
    bool isHost() const noexcept { return domain() == MemoryDomain::Host; }
    bool isDevice() const noexcept { return domain() == MemoryDomain::Device; }
    bool isValid() const noexcept;

    size_t size() const noexcept;

    // ---- 数据访问 ----

    uint8_t* data() noexcept;
    const uint8_t* data() const noexcept;

    int planeCount() const noexcept
    {
        return static_cast<int>(m_planes.size());
    }
    const Plane& plane(int index) const;

    /// 映射到 CPU 地址（Device 需后端支持），只映射不拷贝
    bool mapHost(uint8_t** data, int* stride);
    void unmapHost();

    // ---- 零拷贝句柄 ----

    const Surface::Ptr& surface() const noexcept { return m_surface; }
    void setSurface(const Surface::Ptr& surface);

    const TextureRef::Ptr& texture() const noexcept { return m_texture; }
    void setTexture(const TextureRef::Ptr& texture);

    // ---- 帧元信息 ----

    int64_t pts() const noexcept { return m_pts; }
    void setPts(int64_t pts) noexcept { m_pts = pts; }

    int64_t dts() const noexcept { return m_dts; }
    void setDts(int64_t dts) noexcept { m_dts = dts; }

    int64_t duration() const noexcept { return m_duration; }
    void setDuration(int64_t duration) noexcept { m_duration = duration; }

    uint32_t flags() const noexcept { return m_flags; }
    void setFlags(uint32_t flags) noexcept { m_flags = flags; }
    void addFlag(uint32_t flag) noexcept { m_flags |= flag; }
    void clearFlag(uint32_t flag) noexcept { m_flags &= ~flag; }
    bool hasFlag(uint32_t flag) const noexcept { return (m_flags & flag) != 0; }

    bool isKeyframe() const noexcept { return hasFlag(FlagKeyframe); }
    void setKeyframe(bool value) noexcept
    {
        if (value) addFlag(FlagKeyframe);
        else clearFlag(FlagKeyframe);
    }

    // ---- 创建 ----

    /// 创建 Host buffer（无池，直接分配）
    static BufferPtr create(const Desc& desc);

    /// 创建 Device buffer（包裹外部 surface）
    static BufferPtr create(const Desc& desc, const Surface::Ptr& surface);

private:
    friend class MediaBufferPool;

    explicit MediaBuffer(const Desc& desc, const Surface::Ptr& surface = nullptr);

    bool allocateHost();
    void buildPlanes();
    void releaseResources();
    void resetForReuse();

    void attachPool(const std::weak_ptr<MediaBufferPool>& pool)
    {
        m_pool = pool;
    }

    void attachPoolClass(void* bufferClass) { m_poolClass = bufferClass; }

private:
    mutable std::atomic<int> m_refCount{0};

    Desc m_desc;
    MemoryDomain m_domain = MemoryDomain::Host;

    uint8_t* m_data = nullptr;
    size_t   m_bytes = 0;
    bool     m_ownsData = false;

    std::vector<Plane> m_planes;

    Surface::Ptr m_surface;      ///< Device 内存句柄
    TextureRef::Ptr m_texture;   ///< GPU 纹理句柄

    int64_t  m_pts = 0;
    int64_t  m_dts = 0;
    uint64_t m_captureUs = 0;
    std::shared_ptr<void> m_ownerToken;
    int64_t  m_duration = 0;
    uint32_t m_flags = 0;

    std::weak_ptr<MediaBufferPool> m_pool;
    void* m_poolClass = nullptr;
    mutable ReleaseCallback m_releaseCallback;
};

// ---------------------------------------------------------------------------
// BufferPtr 内联实现
// ---------------------------------------------------------------------------

inline BufferPtr::BufferPtr(MediaBuffer* buffer, bool addRef)
    : m_buffer(buffer)
{
    if (m_buffer != nullptr && addRef)
        m_buffer->addRef();
}

inline BufferPtr::BufferPtr(const BufferPtr& other) : m_buffer(other.m_buffer)
{
    if (m_buffer != nullptr)
        m_buffer->addRef();
}

inline BufferPtr::BufferPtr(BufferPtr&& other) noexcept : m_buffer(other.m_buffer)
{
    other.m_buffer = nullptr;
}

inline BufferPtr& BufferPtr::operator=(const BufferPtr& other)
{
    if (this != &other)
    {
        BufferPtr temp(other);
        swap(temp);
    }
    return *this;
}

inline BufferPtr& BufferPtr::operator=(BufferPtr&& other) noexcept
{
    if (this != &other)
    {
        BufferPtr temp(std::move(other));
        swap(temp);
    }
    return *this;
}

inline BufferPtr::~BufferPtr()
{
    reset();
}

inline void BufferPtr::reset()
{
    MediaBuffer* buffer = m_buffer;
    m_buffer = nullptr;
    if (buffer != nullptr)
        buffer->release();
}

} // namespace zMedia

#endif // MEDIAFILTER2_BUFFER_MEDIA_BUFFER_H_
