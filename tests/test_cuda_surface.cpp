/*
 * @file    test_cuda_surface.cpp
 * @brief   CUDA device memory 后端测试（仅当 CMake 找到 CUDA 时编译）。
 */
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "test_harness.h"

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;

#if defined(MEDIAFILTER2_WITH_CUDA)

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

} // namespace

TEST_CASE(cuda_surface_roundtrip)
{
    std::string error;
    auto surface = CudaSurface::create(64, 48, PIXFMT_E_NV12, &error);
    CHECK(surface != nullptr);
    CHECK(error.empty());
    CHECK(surface->nativeHandle() != nullptr);
    CHECK(surface->byteSize() > 0);

    std::vector<uint8_t> host(surface->byteSize());
    for (size_t i = 0; i < host.size(); ++i)
        host[i] = static_cast<uint8_t>(i % 251);

    CHECK(surface->copyFromHost(host.data(), host.size()));

    std::vector<uint8_t> readback(host.size(), 0);
    CHECK(surface->copyToHost(readback.data(), readback.size()));
    CHECK(std::memcmp(host.data(), readback.data(), host.size()) == 0);

    CHECK(surface->fill(0x5A));
    CHECK(surface->copyToHost(readback.data(), readback.size()));
    CHECK_EQ(int(readback.front()), 0x5A);
    CHECK_EQ(int(readback.back()), 0x5A);
}

TEST_CASE(cuda_surface_zero_copy_pipeline)
{
    std::string error;
    auto cuda = CudaSurface::create(320, 180, PIXFMT_E_NV12, &error);
    CHECK(cuda != nullptr);
    CHECK(error.empty());

    Surface::Ptr surface = cuda;
    const PICTURE_FORMAT format(320, 180, PIXFMT_E_NV12);
    auto buffer = MediaBuffer::create(videoDesc(format), surface);
    CHECK(buffer != nullptr);
    CHECK(buffer->isDevice());
    CHECK(!buffer->isHost());
    CHECK_EQ(buffer->data(), nullptr);
    CHECK_EQ(buffer->size(), surface->byteSize());

    // 模拟 解码 -> 推理 -> 编码：只传引用，CPU 不参与
    BufferPtr decodeOutput = buffer;
    BufferPtr inferenceInput = decodeOutput;
    BufferPtr encodeInput = inferenceInput;

    CHECK_EQ(buffer->refCount(), 4);
    CHECK_EQ(decodeOutput->surface()->nativeHandle(), surface->nativeHandle());
    CHECK_EQ(encodeInput->surface().get(), decodeOutput->surface().get());

    // GPU 侧处理：直接在设备内存上写，不经过 host
    CHECK(cuda->fill(0x33));

    std::vector<uint8_t> readback(buffer->size(), 0);
    CHECK(cuda->copyToHost(readback.data(), readback.size()));
    CHECK_EQ(int(readback.front()), 0x33);
    CHECK_EQ(int(readback.back()), 0x33);

    // 设备内存不能 COW
    CHECK(buffer->makeWritable() == nullptr);

    decodeOutput.reset();
    inferenceInput.reset();
    encodeInput.reset();
    CHECK_EQ(buffer->refCount(), 1);
}

#endif // MEDIAFILTER2_WITH_CUDA
