/*
 * @file    screen_capture_filter.cpp
 * @brief   X11 屏幕采集源：XComposite（EGLImage 零拷贝）优先，失败回退 XShm。
 *
 *          线程模型：节点内部无线程。Graph Executor 为
 *          needsDedicatedWorker()==true 的源启动 worker，按 sourceFps() 调用
 *          produce()；每次 produce() 在 worker 线程上 makeCurrent 并阻塞采集一帧。
 */
#include "mediafilter2/filters/screen_capture_filter.h"

#if defined(MEDIAFILTER2_WITH_X11) && defined(MEDIAFILTER2_WITH_CUDA)

#include <X11/Xlib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <string>
#include <utility>

#include "capture_backend.h"
#include "mediafilter2/buffer/media_buffer.h"
#include "mediafilter2/frame/video_data.h"

namespace zMedia
{
namespace
{

std::once_flag g_xInitOnce;
int g_xInitResult = 0;

uint64_t steadyNowUs()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

} // namespace

struct ScreenCaptureFilter::Impl
{
    std::string requestedBackend;
    std::unique_ptr<CaptureBackend> backend;
    std::string backendName;
    std::string fallbackReason;
    std::string error;

    Display* display = nullptr;
    Window root = 0;
    int screenIndex = 0;

    int width = 0;
    int height = 0;
    int screenX = 0;
    int screenY = 0;
    int fps = 30;
    int64_t maxFrames = 0;
    size_t bufferCount = 4;

    std::atomic<bool> started{false};
    bool current = false;          ///< 采集 worker 是否已 makeCurrent
    std::atomic<int64_t> frameIndex{0};

    std::atomic<uint64_t> captured{0};
    std::atomic<uint64_t> dropped{0};

    std::chrono::steady_clock::time_point startTime;

    int64_t elapsedMicros() const
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now() - startTime)
            .count();
    }
};

ScreenCaptureFilter::ScreenCaptureFilter(std::string id, int width, int height, int screenX,
                                         int screenY, int fps, int64_t maxFrames,
                                         size_t bufferCount, size_t inputCapacity,
                                         size_t outputCapacity, std::string backend)
    : base_type(std::move(id), inputCapacity, outputCapacity)
    , m_impl(new Impl())
{
    m_impl->width = width;
    m_impl->height = height;
    m_impl->screenX = screenX;
    m_impl->screenY = screenY;
    m_impl->fps = fps > 0 ? fps : 30;
    m_impl->maxFrames = maxFrames > 0 ? maxFrames : 0;
    m_impl->bufferCount = bufferCount >= 2 ? bufferCount : 2;
    m_impl->requestedBackend = backend.empty() ? "auto" : backend;
}

ScreenCaptureFilter::~ScreenCaptureFilter()
{
    onStop();
}

void ScreenCaptureFilter::onStart()
{
    Impl& impl = *m_impl;

    onStop();

    impl.error.clear();
    impl.fallbackReason.clear();
    impl.backendName.clear();
    impl.captured.store(0);
    impl.dropped.store(0);
    impl.frameIndex.store(0, std::memory_order_relaxed);
    impl.current = false;

    std::call_once(g_xInitOnce, []() { g_xInitResult = XInitThreads(); });
    if (g_xInitResult == 0)
    {
        impl.error = "XInitThreads failed";
        return;
    }

    impl.display = XOpenDisplay(nullptr);
    if (impl.display == nullptr)
    {
        impl.error = "cannot open X display (DISPLAY not set?)";
        return;
    }

    impl.screenIndex = DefaultScreen(impl.display);
    impl.root = RootWindow(impl.display, impl.screenIndex);
    const int screenWidth = DisplayWidth(impl.display, impl.screenIndex);
    const int screenHeight = DisplayHeight(impl.display, impl.screenIndex);

    int width = impl.width > 0 ? impl.width : screenWidth;
    int height = impl.height > 0 ? impl.height : screenHeight;
    width = std::min(width, screenWidth - std::max(0, impl.screenX));
    height = std::min(height, screenHeight - std::max(0, impl.screenY));
    width &= ~3;
    height &= ~1;

    if (width <= 0 || height <= 0)
    {
        impl.error = "invalid capture region";
        onStop();
        return;
    }
    impl.width = width;
    impl.height = height;

    auto closeDisplay = [&impl]() {
        if (impl.display != nullptr)
        {
            XCloseDisplay(impl.display);
            impl.display = nullptr;
        }
    };

    // 在启动线程上验证 context 可以 makeCurrent，再释放给采集 worker。
    auto probeContext = [](CaptureBackend* backend, std::string* error) -> bool {
        if (!backend)
        {
            *error = "no backend";
            return false;
        }
        if (!backend->makeCurrent())
        {
            *error = "makeCurrent failed";
            return false;
        }
        backend->releaseCurrent();
        return true;
    };

    const std::string requested = impl.requestedBackend;

    if (requested != "xshm")
    {
        std::string compositeError;
        auto composite = createXCompositeCaptureBackend(impl.bufferCount);
        if (composite
            && composite->start(impl.display, impl.root, impl.screenX, impl.screenY, width,
                                height, impl.fps, &compositeError))
        {
            std::string contextError;
            if (probeContext(composite.get(), &contextError))
            {
                impl.backend = std::move(composite);
                impl.backendName = impl.backend->name();
            }
            else
            {
                composite->stop();
                impl.fallbackReason = "xcomposite makeCurrent failed: " + contextError;
                if (requested == "xcomposite")
                {
                    impl.error = "xcomposite: " + contextError;
                    closeDisplay();
                    return;
                }
            }
        }
        else
        {
            if (requested == "xcomposite")
            {
                impl.error = "xcomposite: " + compositeError;
                closeDisplay();
                return;
            }
            impl.fallbackReason = "xcomposite unavailable: " + compositeError;
        }
    }

    if (!impl.backend)
    {
        std::string shmError;
        auto shm = createXShmCaptureBackend(impl.bufferCount);
        if (!shm
            || !shm->start(impl.display, impl.root, impl.screenX, impl.screenY, width, height,
                           impl.fps, &shmError))
        {
            impl.error = "xshm: " + shmError;
            closeDisplay();
            return;
        }

        std::string contextError;
        if (!probeContext(shm.get(), &contextError))
        {
            impl.error = "xshm: " + contextError;
            shm->stop();
            closeDisplay();
            return;
        }

        impl.backend = std::move(shm);
        impl.backendName = impl.backend->name();
    }

    impl.startTime = std::chrono::steady_clock::now();
    impl.started.store(true, std::memory_order_release);
}

void ScreenCaptureFilter::onStop()
{
    Impl& impl = *m_impl;

    impl.started.store(false, std::memory_order_release);

    if (impl.backend)
    {
        impl.backend->stop();
        impl.backend.reset();
    }

    if (impl.display != nullptr)
    {
        XCloseDisplay(impl.display);
        impl.display = nullptr;
    }

    impl.current = false;
    impl.backendName.clear();
}

void ScreenCaptureFilter::onFlush()
{
}

int ScreenCaptureFilter::onProduce(output_sink& out)
{
    Impl& impl = *m_impl;

    if (!impl.started.load(std::memory_order_acquire))
        return MF_ERR_EMPTY;

    if (impl.maxFrames > 0
        && impl.frameIndex.load(std::memory_order_relaxed) >= impl.maxFrames)
        return MF_ERR_EMPTY;

    if (!impl.current)
    {
        if (!impl.backend || !impl.backend->makeCurrent())
        {
            impl.error = "capture backend makeCurrent failed";
            return MF_ERR_UNKNOWN;
        }
        impl.current = true;
    }

    const uint64_t captureUs = steadyNowUs();
    std::string error;
    BufferPtr buffer = impl.backend->acquire(impl.elapsedMicros(),
                                             1000000 / std::max(1, impl.fps), &error);
    if (!buffer)
    {
        impl.dropped.fetch_add(1, std::memory_order_relaxed);
        return MF_ERR_EMPTY;
    }

    buffer->setCaptureUs(captureUs);

    auto picture = std::make_shared<PictureRaw>();
    if (!picture->attachBuffer(buffer))
        return MF_ERR_UNKNOWN;

    auto frame = std::make_shared<VideoData>(picture);
    frame->setMetaData("capture_backend", impl.backendName);
    frame->setMetaData("capture_us", std::to_string(captureUs));

    const int result = out.emit(std::move(frame));
    if (result == MF_SUCCESS)
    {
        impl.frameIndex.fetch_add(1, std::memory_order_relaxed);
        impl.captured.fetch_add(1, std::memory_order_relaxed);
    }
    return result;
}

bool ScreenCaptureFilter::sourceEnded() const
{
    return m_impl->maxFrames > 0
           && m_impl->frameIndex.load(std::memory_order_relaxed) >= m_impl->maxFrames;
}

bool ScreenCaptureFilter::ready() const
{
    return m_impl->backend != nullptr && m_impl->started.load(std::memory_order_acquire);
}

std::string ScreenCaptureFilter::lastError() const
{
    return m_impl->error;
}

std::string ScreenCaptureFilter::fallbackReason() const
{
    return m_impl->fallbackReason;
}

const char* ScreenCaptureFilter::backendName() const
{
    return m_impl->backendName.empty() ? "none" : m_impl->backendName.c_str();
}

int ScreenCaptureFilter::width() const
{
    return m_impl->width;
}

int ScreenCaptureFilter::height() const
{
    return m_impl->height;
}

int ScreenCaptureFilter::fps() const
{
    return m_impl->fps;
}

uint64_t ScreenCaptureFilter::capturedFrames() const
{
    return m_impl->captured.load(std::memory_order_relaxed);
}

uint64_t ScreenCaptureFilter::droppedFrames() const
{
    return m_impl->dropped.load(std::memory_order_relaxed);
}

uint64_t ScreenCaptureFilter::xErrors() const
{
    return m_impl->backend ? m_impl->backend->xErrors() : 0;
}

} // namespace zMedia

#endif // MEDIAFILTER2_WITH_X11 && MEDIAFILTER2_WITH_CUDA
