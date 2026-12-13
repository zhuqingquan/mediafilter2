/*
 * @file    test_texture_surface.cpp
 * @brief   TextureRef 引用计数 / NvBufSurface 适配 / 设备内存零拷贝测试。
 */
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "test_harness.h"

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;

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

/// 模拟 Jetson NVMM：分配一块内存，但以「设备内存」的身份暴露
class MockNvBufBackend : public INvBufSurfaceBackend
{
public:
    const char* name() const override { return "mock-nvmm"; }

    Surface::Ptr create(const NvBufSurfaceDesc& desc, std::string* error) override
    {
        const PICTURE_FORMAT format(desc.width, desc.height, desc.pixfmt);
        if (!format.isValid())
        {
            if (error != nullptr)
                *error = "invalid surface desc";
            return Surface::Ptr();
        }

        const size_t bytes = GetPictureSize(format);
        void* memory = std::malloc(bytes);
        if (memory == nullptr)
        {
            if (error != nullptr)
                *error = "malloc failed";
            return Surface::Ptr();
        }

        ++m_allocations;
        auto surface = NvBufSurface::wrap(memory, bytes, -1, [this](void* pointer) {
            std::free(pointer);
            ++m_destroys;
        });

        surface->setMapFunctions(
            [memory](void*, uint8_t** data, int* stride) {
                *data = static_cast<uint8_t*>(memory);
                *stride = 0;
                return true;
            },
            [](void*) {});

        return surface;
    }

    int allocations() const { return m_allocations; }
    int destroys() const { return m_destroys; }

private:
    int m_allocations = 0;
    int m_destroys = 0;
};

} // namespace

TEST_CASE(texture_ref_counting)
{
    int released = 0;
    uint32_t releasedId = 0;

    {
        auto texture = std::make_shared<TextureRef>(
            7, 0x0DE1, 0x8058, [&released, &releasedId](uint32_t id) {
                ++released;
                releasedId = id;
            });

        CHECK(texture->valid());
        CHECK_EQ(texture->id(), uint32_t(7));
        CHECK_EQ(texture->target(), uint32_t(0x0DE1));
        CHECK_EQ(texture->internalFormat(), uint32_t(0x8058));
        CHECK_EQ(texture->holderCount(), 1);

        {
            TextureRef::Ptr holder = texture;
            CHECK_EQ(texture->holderCount(), 2);

            uint32_t id = 0;
            CHECK(texture->lock(&id));
            CHECK_EQ(id, uint32_t(7));
            CHECK_EQ(texture->lockCount(), 1);
            texture->unlock();
            CHECK_EQ(texture->lockCount(), 0);
        }

        CHECK_EQ(texture->holderCount(), 1);
        CHECK_EQ(released, 0);
    }

    CHECK_EQ(released, 1);
    CHECK_EQ(releasedId, uint32_t(7));
}

TEST_CASE(texture_ref_owner_released)
{
    int released = 0;
    {
        auto texture = std::make_shared<TextureRef>(
            9, 0x0DE1, 0x8058, [&released](uint32_t) { ++released; });
        texture->onOwnerReleased();
        CHECK(!texture->valid());
        uint32_t id = 0;
        CHECK(!texture->lock(&id));
    }
    // 创建者已经负责销毁纹理，析构时不应再回调
    CHECK_EQ(released, 0);
}

TEST_CASE(texture_ref_concurrent_lock)
{
    auto texture = std::make_shared<TextureRef>(3, 0x0DE1, 0x8058);

    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
    {
        threads.emplace_back([&texture]() {
            for (int i = 0; i < 2000; ++i)
            {
                uint32_t id = 0;
                if (texture->lock(&id) && id == 3)
                    texture->unlock();
            }
        });
    }
    for (auto& thread : threads)
        thread.join();

    CHECK_EQ(texture->lockCount(), 0);
}

TEST_CASE(buffer_carries_texture_ref)
{
    auto pool = MediaBufferPool::create(4);
    auto buffer = pool->acquireVideo(PICTURE_FORMAT(32, 16, PIXFMT_E_I420));
    CHECK(buffer != nullptr);

    int released = 0;
    auto texture = std::make_shared<TextureRef>(
        11, 0x0DE1, 0x8058, [&released](uint32_t) { ++released; });

    buffer->setTexture(texture);
    CHECK(buffer->texture() == texture);

    auto copy = buffer->clone();
    CHECK(copy != nullptr);
    CHECK(copy->texture() == texture);  // 纹理句柄共享（GPU 零拷贝）

    buffer.reset();
    copy.reset();
    texture.reset();
    CHECK_EQ(released, 1);
}

TEST_CASE(nvbuf_surface_wrap_and_destroy)
{
    int destroyed = 0;
    void* native = reinterpret_cast<void*>(0x1234);

    {
        auto surface = NvBufSurface::wrap(
            native, 4096, 7, [&destroyed](void* pointer) {
                CHECK_EQ(pointer, reinterpret_cast<void*>(0x1234));
                ++destroyed;
            });

        CHECK(surface != nullptr);
        CHECK_EQ(surface->nativeHandle(), native);
        CHECK_EQ(surface->nativeFd(), 7);
        CHECK_EQ(surface->byteSize(), size_t(4096));
        CHECK_EQ(std::string(surface->backendName()), std::string("nvbufsurface"));

        auto buffer = MediaBuffer::create(
            videoDesc(PICTURE_FORMAT(16, 8, PIXFMT_E_NV12)), surface);
        CHECK(buffer != nullptr);
        CHECK(buffer->isDevice());
        CHECK(!buffer->isHost());
        CHECK_EQ(buffer->data(), nullptr);
        CHECK_EQ(buffer->planeCount(), 0);
        CHECK_EQ(buffer->size(), size_t(4096));
        CHECK_EQ(buffer->surface()->nativeHandle(), native);

        // 设备内存不能 COW
        BufferPtr shared = buffer;
        CHECK(buffer->makeWritable() == nullptr);
    }

    CHECK_EQ(destroyed, 1);
}

TEST_CASE(nvbuf_surface_zero_copy_stages)
{
    MockNvBufBackend backend;
    NvBufSurfaceDesc desc;
    desc.width = 64;
    desc.height = 64;
    desc.pixfmt = PIXFMT_E_NV12;

    std::string error;
    Surface::Ptr surface = backend.create(desc, &error);
    CHECK(surface != nullptr);
    CHECK(error.empty());
    CHECK_EQ(backend.allocations(), 1);

    auto nvSurface = std::dynamic_pointer_cast<NvBufSurface>(surface);
    CHECK(nvSurface != nullptr);

    uint8_t* mapped = nullptr;
    int stride = 0;
    CHECK(surface->mapHost(&mapped, &stride));
    CHECK_EQ(mapped, static_cast<uint8_t*>(surface->nativeHandle()));
    std::memset(mapped, 0x33, surface->byteSize());

    auto buffer = MediaBuffer::create(
        videoDesc(PICTURE_FORMAT(desc.width, desc.height, desc.pixfmt)), surface);
    CHECK(buffer != nullptr);
    CHECK(buffer->isDevice());

    // 模拟 解码 -> 推理 -> 编码 三个节点：只传 BufferPtr，不拷贝数据
    BufferPtr decodeOutput = buffer;
    BufferPtr inferenceInput = decodeOutput;
    BufferPtr encodeInput = inferenceInput;

    CHECK_EQ(buffer->refCount(), 4);
    CHECK_EQ(backend.allocations(), 1);
    CHECK_EQ(encodeInput->surface()->nativeHandle(), surface->nativeHandle());
    CHECK_EQ(encodeInput->size(), buffer->size());
    CHECK_EQ(encodeInput->data(), nullptr);

    // 三个节点看到的是同一块内存
    CHECK_EQ(decodeOutput->surface().get(), encodeInput->surface().get());

    decodeOutput.reset();
    inferenceInput.reset();
    encodeInput.reset();
    buffer.reset();
    nvSurface.reset();
    surface.reset();

    CHECK_EQ(backend.destroys(), 1);
}

TEST_CASE(clone_frame_with_device_buffer_shares_surface)
{
    MockNvBufBackend backend;
    NvBufSurfaceDesc desc;
    desc.width = 32;
    desc.height = 32;
    desc.pixfmt = PIXFMT_E_NV12;

    std::string error;
    Surface::Ptr surface = backend.create(desc, &error);
    CHECK(surface != nullptr);

    auto buffer = MediaBuffer::create(
        videoDesc(PICTURE_FORMAT(desc.width, desc.height, desc.pixfmt)), surface);
    auto picture = std::make_shared<PictureRaw>();
    CHECK(picture->attachBuffer(buffer));
    auto video = std::make_shared<VideoData>(picture);

    auto copy = cloneVideoFrame(video);
    CHECK(copy != nullptr);
    CHECK(copy->getRawData()->hasMediaBuffer());
    // 设备内存不能做 CPU 拷贝，clone 共享同一个 surface
    CHECK_EQ(copy->getRawData()->mediaBuffer()->surface().get(), buffer->surface().get());
    CHECK_EQ(backend.allocations(), 1);
}

TEST_CASE(nvbuf_surface_map_functions)
{
    int syncCount = 0;
    int unmapCount = 0;
    uint8_t memory[128] = {0};

    auto surface = NvBufSurface::wrap(memory, sizeof(memory), -1, {});
    CHECK(surface != nullptr);

    surface->setMapFunctions(
        [](void* native, uint8_t** data, int* stride) {
            *data = static_cast<uint8_t*>(native);
            *stride = 16;
            return true;
        },
        [&unmapCount](void*) { ++unmapCount; },
        [&syncCount](void*) { ++syncCount; });

    uint8_t* data = nullptr;
    int stride = 0;
    CHECK(surface->mapHost(&data, &stride));
    CHECK_EQ(data, memory);
    CHECK_EQ(stride, 16);
    CHECK_EQ(syncCount, 1);

    surface->unmapHost();
    CHECK_EQ(unmapCount, 1);
}

TEST_CASE(surface_desc_backend_contract)
{
    MockNvBufBackend backend;
    NvBufSurfaceDesc invalid;
    invalid.width = 0;
    invalid.height = 0;
    invalid.pixfmt = PIXFMT_E_NONE;

    std::string error;
    CHECK(backend.create(invalid, &error) == nullptr);
    CHECK(!error.empty());
}
