/*
 * @file    capture_backend.h
 * @brief   屏幕采集后端内部接口（XShm / XComposite 可切换）。
 */
#pragma once
#ifndef MEDIAFILTER2_SRC_CAPTURE_BACKEND_H_
#define MEDIAFILTER2_SRC_CAPTURE_BACKEND_H_

#include <X11/Xlib.h>

#include <cstdint>
#include <memory>
#include <string>

#include "mediafilter2/buffer/media_buffer.h"

namespace zMedia
{

class CaptureBackend
{
public:
    virtual ~CaptureBackend() = default;

    virtual bool start(Display* display, Window root, int x, int y, int width, int height, int fps,
                       std::string* error) = 0;
    virtual void stop() = 0;

    /// source worker 启动时调用：绑定 GL context / CUDA context（XShm 只初始化 CUDA）
    virtual bool makeCurrent() = 0;

    /// source worker 退出前调用：解除所有 CUDA-GL 映射（必须在 worker/GL context 下）
    virtual void unmapAll() {}

    /// source worker 退出前调用：释放 GL context current，避免跨线程持有
    virtual void releaseCurrent() {}

    /// 采集一帧；没有可用 buffer 时返回空（调用者计为丢帧）
    virtual BufferPtr acquire(int64_t pts, int64_t duration, std::string* error) = 0;

    virtual const char* name() const = 0;
    virtual uint64_t xErrors() const { return 0; }
};

std::unique_ptr<CaptureBackend> createXShmCaptureBackend(size_t buffers);
std::unique_ptr<CaptureBackend> createXCompositeCaptureBackend(size_t buffers);

} // namespace zMedia

#endif // MEDIAFILTER2_SRC_CAPTURE_BACKEND_H_
