/*
 * @file    xshm_capture.cpp
 * @brief   XShm 采集后端（XShmGetImage -> H2D -> CudaSurface）。
 */
#include "capture_backend.h"

#if defined(MEDIAFILTER2_WITH_X11) && defined(MEDIAFILTER2_WITH_CUDA)

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <sys/shm.h>

#include <cuda_runtime_api.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

#include "mediafilter2/buffer/cuda_surface.h"

namespace zMedia
{
namespace
{

MediaBuffer::Desc videoDesc(const PICTURE_FORMAT& format)
{
    MediaBuffer::Desc desc;
    desc.type = MediaBuffer::Type::Video;
    desc.video = format;
    desc.payloadSize = GetPictureSize(format);
    return desc;
}

class XShmCaptureBackend : public CaptureBackend
{
public:
    struct Slot
    {
        CudaSurface::Ptr surface;
        std::atomic<bool> inUse{false};
    };

    struct SlotLease
    {
        std::shared_ptr<Slot> slot;
        ~SlotLease() { slot->inUse.store(false, std::memory_order_release); }
    };

    explicit XShmCaptureBackend(size_t buffers) : m_bufferCount(buffers >= 2 ? buffers : 2) {}

    ~XShmCaptureBackend() override { stop(); }

    bool start(Display* display, Window root, int x, int y, int width, int height, int /*fps*/,
               std::string* error) override
    {
        stop();

        m_display = display;
        m_root = root;
        m_x = x;
        m_y = y;
        m_width = width;
        m_height = height;
        m_shm.shmid = -1;
        m_shm.shmaddr = nullptr;
        m_shm.readOnly = False;

        if (!XShmQueryExtension(m_display))
        {
            if (error != nullptr)
                *error = "XShm extension unavailable";
            return false;
        }

        m_image = XShmCreateImage(m_display, DefaultVisual(m_display, DefaultScreen(m_display)),
                                  24, ZPixmap, nullptr, &m_shm, width, height);
        if (m_image == nullptr)
        {
            if (error != nullptr)
                *error = "XShmCreateImage failed";
            stop();
            return false;
        }

        m_shm.shmid = shmget(IPC_PRIVATE,
                             static_cast<size_t>(m_image->bytes_per_line) * m_image->height,
                             IPC_CREAT | 0777);
        if (m_shm.shmid < 0)
        {
            if (error != nullptr)
                *error = "shmget failed";
            stop();
            return false;
        }

        m_shm.shmaddr = static_cast<char*>(shmat(m_shm.shmid, nullptr, 0));
        if (m_shm.shmaddr == reinterpret_cast<char*>(-1))
        {
            if (error != nullptr)
                *error = "shmat failed";
            stop();
            return false;
        }
        m_shm.readOnly = False;
        m_image->data = m_shm.shmaddr;

        if (!XShmAttach(m_display, &m_shm))
        {
            if (error != nullptr)
                *error = "XShmAttach failed";
            stop();
            return false;
        }
        m_shmAttached = true;

        cudaFree(nullptr);
        if (cudaStreamCreateWithFlags(&m_stream, cudaStreamNonBlocking) != cudaSuccess)
        {
            if (error != nullptr)
                *error = "cudaStreamCreate failed";
            stop();
            return false;
        }

        const size_t shmBytes = static_cast<size_t>(m_image->bytes_per_line) * m_image->height;
        if (cudaHostRegister(m_image->data, shmBytes, cudaHostRegisterPortable) == cudaSuccess)
            m_hostPinned = true;

        m_slots.reserve(m_bufferCount);
        for (size_t i = 0; i < m_bufferCount; ++i)
        {
            std::string surfaceError;
            auto surface = CudaSurface::create(width, height, PIXFMT_E_BGRX, &surfaceError);
            if (!surface)
            {
                if (error != nullptr)
                    *error = "CudaSurface::create failed: " + surfaceError;
                stop();
                return false;
            }
            auto slot = std::make_shared<Slot>();
            slot->surface = std::move(surface);
            m_slots.push_back(std::move(slot));
        }

        if (error != nullptr)
            error->clear();
        return true;
    }

    void stop() override
    {
        if (m_image != nullptr && m_hostPinned)
        {
            cudaHostUnregister(m_image->data);
            m_hostPinned = false;
        }

        if (m_stream != nullptr)
        {
            cudaStreamDestroy(m_stream);
            m_stream = nullptr;
        }

        if (m_shmAttached && m_display != nullptr)
        {
            XShmDetach(m_display, &m_shm);
            m_shmAttached = false;
        }

        if (m_shm.shmaddr != nullptr && m_shm.shmaddr != (void*)-1)
        {
            shmdt(m_shm.shmaddr);
            m_shm.shmaddr = nullptr;
        }

        if (m_shm.shmid >= 0)
        {
            shmctl(m_shm.shmid, IPC_RMID, nullptr);
            m_shm.shmid = -1;
        }

        if (m_image != nullptr)
        {
            m_image->data = nullptr;
            XDestroyImage(m_image);
            m_image = nullptr;
        }

        m_slots.clear();
        m_display = nullptr;
        m_root = 0;
    }

    bool makeCurrent() override
    {
        cudaFree(nullptr);
        return true;
    }

    void releaseCurrent() override {}

    BufferPtr acquire(int64_t pts, int64_t duration, std::string* /*error*/) override
    {
        std::shared_ptr<Slot> slot;
        for (auto& candidate : m_slots)
        {
            bool expected = false;
            if (candidate->inUse.compare_exchange_strong(expected, true,
                                                         std::memory_order_acq_rel))
            {
                slot = candidate;
                break;
            }
        }
        if (!slot)
            return BufferPtr();

        if (!XShmGetImage(m_display, m_root, m_image, m_x, m_y, AllPlanes))
        {
            m_xErrors.fetch_add(1, std::memory_order_relaxed);
            slot->inUse.store(false, std::memory_order_release);
            return BufferPtr();
        }

        const uint32_t pitch = static_cast<uint32_t>(m_width) * 4;
        cudaError_t status = cudaMemcpy2DAsync(
            slot->surface->nativeHandle(), pitch, m_image->data,
            static_cast<size_t>(m_image->bytes_per_line), static_cast<size_t>(m_width) * 4,
            static_cast<size_t>(m_height), cudaMemcpyHostToDevice, m_stream);
        if (status == cudaSuccess)
            status = cudaStreamSynchronize(m_stream);

        if (status != cudaSuccess)
        {
            m_xErrors.fetch_add(1, std::memory_order_relaxed);
            slot->inUse.store(false, std::memory_order_release);
            return BufferPtr();
        }

        const PICTURE_FORMAT format(m_width, m_height, PIXFMT_E_BGRX);
        BufferPtr buffer = MediaBuffer::create(videoDesc(format), slot->surface);
        if (!buffer)
        {
            slot->inUse.store(false, std::memory_order_release);
            return BufferPtr();
        }

        buffer->setPts(pts);
        buffer->setDuration(duration);

        // clone() 会复制 owner token：即使图扇出成多个分支，也要等所有分支
        // 都释放后才归还 slot。releaseCallback 不会被 clone 复制，不能用。
        auto lease = std::make_shared<SlotLease>();
        lease->slot = slot;
        buffer->setOwnerToken(lease);
        return buffer;
    }

    const char* name() const override { return "xshm"; }
    uint64_t xErrors() const override { return m_xErrors.load(std::memory_order_relaxed); }

private:
    Display* m_display = nullptr;
    Window m_root = 0;
    int m_x = 0;
    int m_y = 0;
    int m_width = 0;
    int m_height = 0;

    XImage* m_image = nullptr;
    XShmSegmentInfo m_shm{};
    bool m_shmAttached = false;

    cudaStream_t m_stream = nullptr;
    bool m_hostPinned = false;

    size_t m_bufferCount;
    std::vector<std::shared_ptr<Slot>> m_slots;
    std::atomic<uint64_t> m_xErrors{0};
};

} // namespace

std::unique_ptr<CaptureBackend> createXShmCaptureBackend(size_t buffers)
{
    return std::unique_ptr<CaptureBackend>(new XShmCaptureBackend(buffers));
}

} // namespace zMedia

#endif // MEDIAFILTER2_WITH_X11 && MEDIAFILTER2_WITH_CUDA
