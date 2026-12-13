/*
 * @file    bench_buffer.cpp
 * @brief   内存/缓冲/零拷贝基线 benchmark。
 *
 *          对比：
 *            1. 传统 allocData（每帧 malloc）  vs 帧池 acquire
 *            2. cloneVideoFrame（深拷贝）     vs BufferPtr 引用共享
 *            3. 4 路扇出：4 次深拷贝          vs 4 次引用计数
 *            4. COW：唯一引用原地             vs 共享引用复制
 *            5. 异步双缓冲 publish/take 吞吐
 *            6. CUDA device memory 零拷贝（如果启用）
 *
 *          Release 构建运行：
 *              cmake -S . -B build-rel -DCMAKE_BUILD_TYPE=Release
 *              cmake --build build-rel
 *              ./build-rel/mediafilter2_buffer_bench
 */
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "mediafilter2/mediafilter2.h"

#if defined(MEDIAFILTER2_WITH_CUDA)
#include <cuda_runtime_api.h>
#endif

using namespace zMedia;
using Clock = std::chrono::steady_clock;

namespace
{

#if defined(MEDIAFILTER2_WITH_CUDA)
MediaBuffer::Desc videoDesc(const PICTURE_FORMAT& format)
{
    MediaBuffer::Desc desc;
    desc.type = MediaBuffer::Type::Video;
    desc.video = format;
    desc.payloadSize = GetPictureSize(format);
    return desc;
}
#endif

VideoData::SPtr makeFrame(int width, int height, int64_t pts)
{
    auto picture = std::make_shared<PictureRaw>();
    const PICTURE_FORMAT format(width, height, PIXFMT_E_I420);
    if (!picture->allocData(format))
        return nullptr;
    std::memset(picture->data(), 0x40, picture->size());
    picture->setTimestamp(pts);
    return std::make_shared<VideoData>(picture);
}

double elapsedMs(const Clock::time_point& start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void benchAllocation()
{
    const PICTURE_FORMAT format(1920, 1080, PIXFMT_E_I420);
    const int count = 1000;

    {
        const auto start = Clock::now();
        for (int i = 0; i < count; ++i)
        {
            PictureRaw picture;
            picture.allocData(format);
        }
        const double ms = elapsedMs(start);
        std::printf("[alloc] PictureRaw::allocData 1080p: %.1f ns/frame\n", ms * 1e6 / count);
    }

    {
        auto pool = MediaBufferPool::create(8);
        const auto start = Clock::now();
        for (int i = 0; i < count; ++i)
        {
            BufferPtr buffer = pool->acquireVideo(format);
            if (!buffer)
                return;
        }
        const double ms = elapsedMs(start);
        std::printf("[alloc] pool acquire/release 1080p: %.1f ns/frame (allocations=%llu)\n",
                    ms * 1e6 / count,
                    static_cast<unsigned long long>(pool->stats().allocations));
    }
}

void benchShareVsClone()
{
    const int count = 500;
    auto frame = makeFrame(1920, 1080, 0);
    auto pool = MediaBufferPool::create(4);
    const PICTURE_FORMAT format(1920, 1080, PIXFMT_E_I420);
    BufferPtr buffer = pool->acquireVideo(format);
    std::memset(buffer->data(), 0x40, buffer->size());

    {
        const auto start = Clock::now();
        for (int i = 0; i < count; ++i)
        {
            auto copy = cloneVideoFrame(frame);
            if (!copy)
                return;
        }
        const double ms = elapsedMs(start);
        std::printf("[frame] cloneVideoFrame 1080p: %.3f ms/frame\n", ms / count);
    }

    {
        const auto start = Clock::now();
        for (int i = 0; i < count; ++i)
        {
            BufferPtr shared = buffer;
            const volatile int refs = shared->refCount();
            (void)refs;
        }
        const double ms = elapsedMs(start);
        std::printf("[frame] BufferPtr share 1080p: %.1f ns/frame\n", ms * 1e6 / count);
    }

    {
        BufferPtr shared = buffer;
        const auto start = Clock::now();
        for (int i = 0; i < count; ++i)
        {
            BufferPtr writable = buffer->makeWritable();  // 共享 -> 复制
            if (!writable)
                return;
            writable->data()[0] = static_cast<uint8_t>(i);
            buffer->data()[0] = 0x40;
        }
        const double ms = elapsedMs(start);
        std::printf("[frame] COW copy 1080p: %.3f ms/frame\n", ms / count);
    }
}

void benchFanout()
{
    const int count = 300;
    auto pool = MediaBufferPool::create(4);
    const PICTURE_FORMAT format(1920, 1080, PIXFMT_E_I420);
    BufferPtr buffer = pool->acquireVideo(format);
    std::memset(buffer->data(), 0x40, buffer->size());

    {
        const auto start = Clock::now();
        for (int i = 0; i < count; ++i)
        {
            std::vector<BufferPtr> branches;
            for (int b = 0; b < 4; ++b)
                branches.push_back(buffer->clone());
        }
        const double ms = elapsedMs(start);
        std::printf("[fanout] 4 branches deep copy 1080p: %.3f ms/frame\n", ms / count);
    }

    {
        const auto start = Clock::now();
        for (int i = 0; i < count; ++i)
        {
            std::vector<BufferPtr> branches;
            for (int b = 0; b < 4; ++b)
                branches.push_back(buffer);
        }
        const double ms = elapsedMs(start);
        std::printf("[fanout] 4 branches refcount share 1080p: %.1f ns/frame\n", ms * 1e6 / count);
    }
}

void benchAsyncBuffer()
{
    auto pool = MediaBufferPool::create(8);
    const PICTURE_FORMAT format(64, 64, PIXFMT_E_I420);
    const int count = 200000;

    LatestFrameBuffer buffer(2);
    BufferPtr frame = pool->acquireVideo(format);
    frame->setPts(1);

    const auto start = Clock::now();
    for (int i = 0; i < count; ++i)
    {
        buffer.publish(frame);
        BufferPtr taken = buffer.take();
        if (!taken)
            return;
    }
    const double ms = elapsedMs(start);
    std::printf("[async] publish+take: %.1f ns/pair (%.1f M ops/s)\n",
                ms * 1e6 / count, count / (ms / 1000.0) / 1e6);
}

#if defined(MEDIAFILTER2_WITH_CUDA)
void benchCudaZeroCopy()
{
    const int width = 3840;
    const int height = 2160;
    const PICTURE_FORMAT format(width, height, PIXFMT_E_NV12);
    const int count = 200;

    std::string error;
    auto surface = CudaSurface::create(width, height, PIXFMT_E_NV12, &error);
    if (!surface)
    {
        std::printf("[cuda] unavailable: %s\n", error.c_str());
        return;
    }

    Surface::Ptr surfacePtr = surface;
    auto buffer = MediaBuffer::create(videoDesc(format), surfacePtr);
    if (!buffer)
        return;

    // 3 个 GPU 阶段：只传 BufferPtr
    {
        const auto start = Clock::now();
        for (int i = 0; i < count; ++i)
        {
            BufferPtr decode = buffer;
            BufferPtr infer = decode;
            BufferPtr encode = infer;
            if (encode->surface()->nativeHandle() == nullptr)
                return;
        }
        const double ms = elapsedMs(start);
        std::printf("[cuda] 4K 3-stage zero-copy pass: %.1f ns/frame\n", ms * 1e6 / count);
    }

    // 对照：同尺寸 host memcpy
    {
        const size_t bytes = GetPictureSize(format);
        std::vector<uint8_t> source(bytes, 0x40);
        std::vector<uint8_t> destination(bytes, 0);
        const auto start = Clock::now();
        for (int i = 0; i < count; ++i)
            std::memcpy(destination.data(), source.data(), bytes);
        const double ms = elapsedMs(start);
        std::printf("[cuda] 4K host memcpy: %.3f ms/frame\n", ms / count);
    }

    // 对照：显式 D2D 拷贝（模拟没有零拷贝时的设备内拷贝）
    {
        void* other = nullptr;
        if (cudaMalloc(&other, GetPictureSize(format)) == cudaSuccess)
        {
            const auto start = Clock::now();
            for (int i = 0; i < count; ++i)
                cudaMemcpy(other, surface->nativeHandle(), GetPictureSize(format),
                           cudaMemcpyDeviceToDevice);
            const double ms = elapsedMs(start);
            std::printf("[cuda] 4K D2D memcpy: %.3f ms/frame\n", ms / count);
            cudaFree(other);
        }
    }
}
#endif

} // namespace

int main()
{
    std::printf("mediafilter2 buffer/zero-copy benchmark (Release build recommended)\n\n");

    benchAllocation();
    benchShareVsClone();
    benchFanout();
    benchAsyncBuffer();

#if defined(MEDIAFILTER2_WITH_CUDA)
    benchCudaZeroCopy();
#endif

    return 0;
}
