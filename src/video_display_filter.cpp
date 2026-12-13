/*
 * @file    video_display_filter.cpp
 * @brief   X11 窗口显示节点实现。
 */
#include "mediafilter2/filters/video_display_filter.h"

#if defined(MEDIAFILTER2_WITH_X11) && defined(MEDIAFILTER2_WITH_CUDA)

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <sys/shm.h>

#include <cuda.h>
#include <cuda_runtime_api.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "mediafilter2/buffer/cuda_surface.h"
#include "mediafilter2/buffer/gl_texture_surface.h"
#include "mediafilter2/buffer/media_buffer.h"
#include "mediafilter2/capture/capture_exclusion.h"

namespace zMedia
{
namespace
{

std::once_flag g_displayXInit;
int g_displayXResult = 0;

} // namespace

struct VideoDisplayFilter::Impl
{
    Impl() { shm.shmid = -1; }

    std::string title;
    std::string xDisplay;
    std::string error;

    Display* display = nullptr;
    Window window = 0;
    GC gc = 0;
    XImage* image = nullptr;
    Visual* visual = nullptr;
    int depth = 0;
    Atom wmDelete = 0;

    int width = 0;
    int height = 0;
    int pitch = 0;
    int windowWidth = 0;   ///< 0 = 跟随帧尺寸
    int windowHeight = 0;
    std::vector<uint8_t> host;
    std::vector<uint8_t> scaledSource;

    bool shmAvailable = false;
    bool shmAttached = false;
    bool bigRequests = false;
    XShmSegmentInfo shm{};

    std::atomic<bool> ready{false};
    std::atomic<bool> closed{false};
    std::atomic<uint64_t> displayed{0};
    bool cudaReady = false;

    void destroyWindow()
    {
        if (shmAttached && display != nullptr)
        {
            XShmDetach(display, &shm);
            shmAttached = false;
        }
        if (image != nullptr)
        {
            image->data = nullptr;  // host vector 或 shm 段，不交给 XDestroyImage
            XDestroyImage(image);
            image = nullptr;
        }
        if (shm.shmaddr != nullptr && shm.shmaddr != reinterpret_cast<char*>(-1))
        {
            shmdt(shm.shmaddr);
            shm.shmaddr = nullptr;
        }
        if (shm.shmid >= 0)
        {
            shmctl(shm.shmid, IPC_RMID, nullptr);
            shm.shmid = -1;
        }
        if (window != 0 && display != nullptr)
        {
            capture_exclusion::remove(static_cast<uint64_t>(window));
            XDestroyWindow(display, window);
            window = 0;
        }
        if (gc != 0 && display != nullptr)
        {
            XFreeGC(display, gc);
            gc = 0;
        }
        width = 0;
        height = 0;
        pitch = 0;
    }

    bool ensureWindow(int w, int h)
    {
        if (display == nullptr || w <= 0 || h <= 0)
            return false;

        if (window != 0 && width == w && height == h && image != nullptr)
            return true;

        destroyWindow();

        width = w;
        height = h;
        pitch = w * 4;

        window = XCreateSimpleWindow(display, DefaultRootWindow(display), 0, 0,
                                     static_cast<unsigned>(w), static_cast<unsigned>(h),
                                     2, BlackPixel(display, DefaultScreen(display)),
                                     WhitePixel(display, DefaultScreen(display)));
        if (window == 0)
        {
            error = "XCreateSimpleWindow failed";
            return false;
        }

        XStoreName(display, window, title.c_str());
        XSelectInput(display, window, ExposureMask | StructureNotifyMask | KeyPressMask);
        XSetWMProtocols(display, window, &wmDelete, 1);

        gc = XCreateGC(display, window, 0, nullptr);
        if (gc == 0)
        {
            error = "XCreateGC failed";
            return false;
        }

        if (shmAvailable)
        {
            shm.shmid = -1;
            shm.shmaddr = nullptr;
            shm.readOnly = False;
            image = XShmCreateImage(display, visual, static_cast<unsigned>(depth), ZPixmap,
                                    nullptr, &shm, static_cast<unsigned>(w),
                                    static_cast<unsigned>(h));
            if (image != nullptr)
            {
                shm.shmid = shmget(IPC_PRIVATE, static_cast<size_t>(image->bytes_per_line)
                                                  * static_cast<size_t>(h),
                                   IPC_CREAT | 0777);
                if (shm.shmid >= 0)
                {
                    shm.shmaddr = static_cast<char*>(shmat(shm.shmid, nullptr, 0));
                    if (shm.shmaddr != reinterpret_cast<char*>(-1))
                    {
                        shm.readOnly = False;
                        image->data = shm.shmaddr;
                        if (XShmAttach(display, &shm))
                        {
                            shmAttached = true;
                            bigRequests = true;  // shm 不依赖 BigRequests
                        }
                    }
                }
            }
            if (!shmAttached)
            {
                if (image != nullptr)
                {
                    image->data = nullptr;
                    XDestroyImage(image);
                    image = nullptr;
                }
                if (shm.shmaddr != nullptr && shm.shmaddr != reinterpret_cast<char*>(-1))
                {
                    shmdt(shm.shmaddr);
                    shm.shmaddr = nullptr;
                }
                if (shm.shmid >= 0)
                {
                    shmctl(shm.shmid, IPC_RMID, nullptr);
                    shm.shmid = -1;
                }
            }
        }

        if (image == nullptr)
        {
            host.assign(static_cast<size_t>(pitch) * h, 0);
            image = XCreateImage(display, visual, static_cast<unsigned>(depth), ZPixmap, 0,
                                 reinterpret_cast<char*>(host.data()),
                                 static_cast<unsigned>(w), static_cast<unsigned>(h), 32, 0);
            if (image == nullptr)
            {
                error = "XCreateImage failed";
                return false;
            }
            image->byte_order = LSBFirst;
            pitch = image->bytes_per_line;
        }
        else
        {
            pitch = image->bytes_per_line;
        }

        capture_exclusion::add(static_cast<uint64_t>(window));
        XMapWindow(display, window);
        XFlush(display);
        return true;
    }

    void scaleToWindow(const uint8_t* source, int sourcePitch, int sourceWidth,
                       int sourceHeight)
    {
        uint8_t* destination = reinterpret_cast<uint8_t*>(image->data);
        for (int y = 0; y < height; ++y)
        {
            const int sourceY = (height > 0) ? (y * sourceHeight / height) : 0;
            const uint32_t* sourceRow =
                reinterpret_cast<const uint32_t*>(source + static_cast<size_t>(sourceY) * sourcePitch);
            uint32_t* destinationRow =
                reinterpret_cast<uint32_t*>(destination + static_cast<size_t>(y) * pitch);
            for (int x = 0; x < width; ++x)
            {
                const int sourceX = (width > 0) ? (x * sourceWidth / width) : 0;
                destinationRow[x] = sourceRow[sourceX];
            }
        }
    }

    void pumpEvents()
    {
        if (display == nullptr)
            return;
        while (XPending(display) > 0)
        {
            XEvent event;
            XNextEvent(display, &event);
            if (event.type == ClientMessage
                && static_cast<Atom>(event.xclient.data.l[0]) == wmDelete)
            {
                closed.store(true, std::memory_order_release);
            }
            else if (event.type == DestroyNotify)
            {
                closed.store(true, std::memory_order_release);
            }
        }
    }

    bool copyToHost(const VideoData::SPtr& frame)
    {
        const auto raw = frame ? frame->getRawData() : nullptr;
        if (!raw)
            return false;

        const PICTURE_FORMAT& format = raw->format();
        if (format.ePixfmt != PIXFMT_E_BGRX && format.ePixfmt != PIXFMT_E_BGRA)
        {
            error = "display only supports BGRX/BGRA";
            return false;
        }
        const int targetWidth = windowWidth > 0 ? windowWidth : format.w;
        const int targetHeight = windowHeight > 0 ? windowHeight : format.h;
        if (!ensureWindow(targetWidth, targetHeight))
            return false;

        const bool scale = targetWidth != format.w || targetHeight != format.h;
        const int srcPitch = format.y_stride > 0 ? format.y_stride : format.w * 4;
        if (scale)
        {
            scaledSource.resize(static_cast<size_t>(format.w) * format.h * 4);
        }
        const BufferPtr buffer = raw->mediaBuffer();

        if (buffer && buffer->isDevice() && buffer->surface())
        {
            Surface::Ptr surface = buffer->surface();
            if (!cudaReady)
            {
                cudaFree(nullptr);
                cudaReady = true;
            }

            if (auto gl = std::dynamic_pointer_cast<GlTextureSurface>(surface))
            {
                if (gl->cudaArray() == nullptr)
                {
                    error = "GL texture has no CUDA array";
                    return false;
                }

                CUDA_MEMCPY2D copy{};
                copy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
                copy.srcArray = static_cast<CUarray>(gl->cudaArray());
                copy.srcPitch = static_cast<size_t>(format.w) * 4;
                copy.dstMemoryType = CU_MEMORYTYPE_HOST;
                copy.dstHost = scale ? static_cast<void*>(scaledSource.data())
                                     : static_cast<void*>(image->data);
                copy.dstPitch = static_cast<size_t>(scale ? format.w * 4 : pitch);
                copy.WidthInBytes = static_cast<size_t>(format.w) * 4;
                copy.Height = static_cast<size_t>(format.h);
                if (cuMemcpy2D(&copy) != CUDA_SUCCESS)
                {
                    error = "cuMemcpy2D(array->host) failed";
                    return false;
                }
                if (scale)
                    scaleToWindow(scaledSource.data(), format.w * 4, format.w, format.h);
                return true;
            }

            void* device = surface->nativeHandle();
            if (device == nullptr)
            {
                error = "device surface has no native handle";
                return false;
            }
            void* destination = scale ? static_cast<void*>(scaledSource.data())
                                      : static_cast<void*>(image->data);
            const int destinationPitch = scale ? format.w * 4 : pitch;
            if (cudaMemcpy2D(destination, destinationPitch, device, srcPitch,
                             static_cast<size_t>(format.w) * 4,
                             static_cast<size_t>(format.h),
                             cudaMemcpyDeviceToHost) != cudaSuccess)
            {
                error = "cudaMemcpy2D(device->host) failed";
                return false;
            }
            if (scale)
                scaleToWindow(scaledSource.data(), format.w * 4, format.w, format.h);
            return true;
        }

        const uint8_t* src = raw->data();
        if (src == nullptr)
        {
            error = "frame has no CPU data";
            return false;
        }

        if (scale)
        {
            scaleToWindow(src, srcPitch, format.w, format.h);
            return true;
        }

        for (int y = 0; y < format.h; ++y)
        {
            std::memcpy(image->data + static_cast<size_t>(y) * pitch,
                        src + static_cast<size_t>(y) * srcPitch,
                        static_cast<size_t>(format.w) * 4);
        }
        return true;
    }
};

VideoDisplayFilter::VideoDisplayFilter(std::string id, std::string title,
                                       size_t inputCapacity, size_t outputCapacity,
                                       std::string xDisplay, int windowWidth,
                                       int windowHeight)
    : base_type(std::move(id), inputCapacity, outputCapacity)
    , m_impl(new Impl())
{
    m_impl->title = std::move(title);
    m_impl->xDisplay = std::move(xDisplay);
    m_impl->windowWidth = windowWidth > 0 ? windowWidth : 0;
    m_impl->windowHeight = windowHeight > 0 ? windowHeight : 0;
}

VideoDisplayFilter::~VideoDisplayFilter()
{
    onStop();
}

void VideoDisplayFilter::onStart()
{
    Impl& impl = *m_impl;

    onStop();

    std::call_once(g_displayXInit, []() { g_displayXResult = XInitThreads(); });
    if (g_displayXResult == 0)
    {
        impl.error = "XInitThreads failed";
        return;
    }

    impl.display = XOpenDisplay(impl.xDisplay.empty() ? nullptr : impl.xDisplay.c_str());
    if (impl.display == nullptr)
    {
        impl.error = "cannot open X display";
        return;
    }

    impl.visual = DefaultVisual(impl.display, DefaultScreen(impl.display));
    impl.depth = DefaultDepth(impl.display, DefaultScreen(impl.display));
    impl.wmDelete = XInternAtom(impl.display, "WM_DELETE_WINDOW", False);
    impl.shmAvailable = XShmQueryExtension(impl.display) != 0;
    impl.bigRequests = XExtendedMaxRequestSize(impl.display) > 0
                       || XMaxRequestSize(impl.display) > 65535;
    impl.closed.store(false, std::memory_order_release);
    impl.displayed.store(0, std::memory_order_relaxed);
    impl.ready.store(true, std::memory_order_release);
}

void VideoDisplayFilter::onStop()
{
    Impl& impl = *m_impl;

    impl.ready.store(false, std::memory_order_release);
    impl.destroyWindow();
    if (impl.display != nullptr)
    {
        XCloseDisplay(impl.display);
        impl.display = nullptr;
    }
    impl.cudaReady = false;
}

void VideoDisplayFilter::onFlush()
{
}

int VideoDisplayFilter::onProcess(frame_ptr in, output_sink& /*out*/)
{
    Impl& impl = *m_impl;

    if (!impl.ready.load(std::memory_order_acquire))
        return MF_ERR_EMPTY;

    impl.pumpEvents();
    if (impl.closed.load(std::memory_order_acquire))
        return MF_SUCCESS;

    if (!in || !impl.copyToHost(in))
        return MF_ERR_UNKNOWN;

    if (impl.display != nullptr && impl.window != 0 && impl.image != nullptr)
    {
        if (impl.shmAttached)
        {
            XShmPutImage(impl.display, impl.window, impl.gc, impl.image, 0, 0, 0, 0,
                         static_cast<unsigned>(impl.width),
                         static_cast<unsigned>(impl.height), False);
            // 下一帧会覆盖共享内存，必须等 server 消费完
            XSync(impl.display, False);
        }
        else if (impl.bigRequests)
        {
            XPutImage(impl.display, impl.window, impl.gc, impl.image, 0, 0, 0, 0,
                      static_cast<unsigned>(impl.width), static_cast<unsigned>(impl.height));
        }
        else
        {
            // 无 BIG-REQUESTS 时按 16 行分块，避免整帧请求超过 X 协议上限
            const int rows = 16;
            for (int y = 0; y < impl.height; y += rows)
            {
                const int h = std::min(rows, impl.height - y);
                XPutImage(impl.display, impl.window, impl.gc, impl.image, 0, y, 0, y,
                          static_cast<unsigned>(impl.width), static_cast<unsigned>(h));
            }
        }
        XFlush(impl.display);
        impl.displayed.fetch_add(1, std::memory_order_relaxed);
    }

    return MF_SUCCESS;
}

bool VideoDisplayFilter::ready() const
{
    return m_impl->ready.load(std::memory_order_acquire);
}

bool VideoDisplayFilter::windowClosed() const
{
    return m_impl->closed.load(std::memory_order_acquire);
}

uint64_t VideoDisplayFilter::displayedFrames() const
{
    return m_impl->displayed.load(std::memory_order_relaxed);
}

std::string VideoDisplayFilter::lastError() const
{
    return m_impl->error;
}

} // namespace zMedia

#endif // MEDIAFILTER2_WITH_X11 && MEDIAFILTER2_WITH_CUDA
