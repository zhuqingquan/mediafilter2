/*
 * @file    test_buffer.cpp
 * @brief   MediaBuffer / BufferPtr / MediaBufferPool 单元测试。
 */
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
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

MediaBuffer::Desc audioDesc(const PCM_FORMAT& format, size_t bytes)
{
    MediaBuffer::Desc desc;
    desc.type = MediaBuffer::Type::Audio;
    desc.audio = format;
    desc.payloadSize = bytes;
    return desc;
}

} // namespace

TEST_CASE(buffer_refcount_share_release)
{
    auto buffer = MediaBuffer::create(videoDesc(PICTURE_FORMAT(16, 16, PIXFMT_E_I420)));
    CHECK(buffer != nullptr);
    CHECK_EQ(buffer->refCount(), 1);
    CHECK(buffer->isWritable());

    {
        BufferPtr second = buffer;
        CHECK_EQ(buffer->refCount(), 2);
        CHECK(!buffer->isWritable());

        BufferPtr third = buffer->share();
        CHECK_EQ(buffer->refCount(), 3);
    }

    CHECK_EQ(buffer->refCount(), 1);
    CHECK(buffer->isWritable());
}

TEST_CASE(buffer_video_planes)
{
    PICTURE_FORMAT format(16, 8, PIXFMT_E_I420);
    auto buffer = MediaBuffer::create(videoDesc(format));
    CHECK(buffer != nullptr);
    CHECK(buffer->isValid());
    CHECK(buffer->isHost());
    CHECK_EQ(buffer->size(), GetPictureSize(format));
    CHECK_EQ(buffer->planeCount(), 3);

    CHECK_EQ(buffer->plane(0).stride, format.y_stride);
    CHECK_EQ(buffer->plane(0).width, 16);
    CHECK_EQ(buffer->plane(0).height, 8);
    CHECK_EQ(buffer->plane(1).width, 8);
    CHECK_EQ(buffer->plane(2).height, 4);

    std::memset(buffer->data(), 0x5A, buffer->size());
    CHECK_EQ(int(buffer->plane(0).data[0]), 0x5A);
    CHECK_EQ(int(buffer->plane(2).data[0]), 0x5A);

    const MediaBuffer::Plane& invalid = buffer->plane(9);
    CHECK(invalid.data == nullptr);
}

TEST_CASE(buffer_nv12_planes)
{
    PICTURE_FORMAT format(32, 16, PIXFMT_E_NV12);
    auto buffer = MediaBuffer::create(videoDesc(format));
    CHECK(buffer != nullptr);
    CHECK_EQ(buffer->planeCount(), 2);
    CHECK_EQ(buffer->plane(1).width, 16);   // UV 对数量
    CHECK_EQ(buffer->plane(1).stride, format.u_stride);
    CHECK_EQ(buffer->plane(1).data, buffer->data() + static_cast<ptrdiff_t>(format.y_stride) * 16);
}

TEST_CASE(buffer_audio_plane)
{
    PCM_FORMAT format(2, 48000, PCM_FMT_S16);
    auto buffer = MediaBuffer::create(audioDesc(format, 480 * 2 * 2));
    CHECK(buffer != nullptr);
    CHECK(buffer->isHost());
    CHECK_EQ(buffer->planeCount(), 1);
    CHECK_EQ(buffer->size(), size_t(1920));
    CHECK_EQ(buffer->audioFormat().channel, 2);
    CHECK_EQ(buffer->plane(0).stride, 4);
}

TEST_CASE(buffer_pool_reuse)
{
    auto pool = MediaBufferPool::create(4);
    auto desc = videoDesc(PICTURE_FORMAT(32, 16, PIXFMT_E_I420));

    BufferPtr first = pool->acquire(desc);
    CHECK(first != nullptr);
    void* address = first->data();
    first.reset();

    CHECK_EQ(pool->freeCount(), size_t(1));

    BufferPtr second = pool->acquire(desc);
    CHECK_EQ(second->data(), address);

    const auto stats = pool->stats();
    CHECK_EQ(stats.acquisitions, uint64_t(2));
    CHECK_EQ(stats.allocations, uint64_t(1));
    CHECK_EQ(stats.reuses, uint64_t(1));
    CHECK_EQ(stats.inUse, uint64_t(1));

    second.reset();
    CHECK_EQ(pool->stats().inUse, uint64_t(0));
    CHECK_EQ(pool->freeCount(), size_t(1));
}

TEST_CASE(buffer_pool_trim)
{
    auto pool = MediaBufferPool::create(8);
    auto desc = videoDesc(PICTURE_FORMAT(16, 16, PIXFMT_E_I420));

    std::vector<BufferPtr> frames;
    for (int i = 0; i < 3; ++i)
        frames.push_back(pool->acquire(desc));
    for (auto& frame : frames)
        frame.reset();

    CHECK_EQ(pool->freeCount(), size_t(3));
    pool->trim(1);
    CHECK_EQ(pool->freeCount(), size_t(1));
    pool->trim();
    CHECK_EQ(pool->freeCount(), size_t(0));
}

TEST_CASE(buffer_pool_isolates_formats)
{
    auto pool = MediaBufferPool::create(4);
    auto small = pool->acquireVideo(PICTURE_FORMAT(16, 16, PIXFMT_E_I420));
    auto large = pool->acquireVideo(PICTURE_FORMAT(32, 32, PIXFMT_E_I420));

    CHECK(small != nullptr);
    CHECK(large != nullptr);
    CHECK(small->data() != large->data());
    CHECK_EQ(pool->stats().allocations, uint64_t(2));
}

TEST_CASE(buffer_cow)
{
    auto pool = MediaBufferPool::create(4);
    auto desc = videoDesc(PICTURE_FORMAT(64, 32, PIXFMT_E_I420));

    BufferPtr original = pool->acquire(desc);
    std::memset(original->data(), 0x11, original->size());

    BufferPtr shared = original;
    CHECK_EQ(original->refCount(), 2);
    CHECK(!original->isWritable());

    BufferPtr writable = original->makeWritable();
    CHECK(writable != original);
    CHECK(writable->data() != original->data());
    CHECK_EQ(int(writable->data()[0]), 0x11);  // 内容已复制

    // 修改副本不影响原 buffer
    writable->data()[0] = 0x22;
    CHECK_EQ(int(original->data()[0]), 0x11);

    // 唯一引用时 makeWritable 原地返回
    BufferPtr unique = pool->acquire(desc);
    CHECK(unique->isWritable());
    BufferPtr same = unique->makeWritable();
    CHECK_EQ(same.get(), unique.get());
}

TEST_CASE(buffer_pool_concurrent)
{
    auto pool = MediaBufferPool::create(16);
    auto desc = videoDesc(PICTURE_FORMAT(64, 32, PIXFMT_E_I420));

    const int threadCount = 4;
    const int iterations = 2000;
    std::atomic<int> failures{0};

    std::vector<std::thread> threads;
    for (int t = 0; t < threadCount; ++t)
    {
        threads.emplace_back([&pool, &desc, &failures]() {
            for (int i = 0; i < iterations; ++i)
            {
                BufferPtr buffer = pool->acquire(desc);
                if (!buffer || buffer->data() == nullptr)
                {
                    ++failures;
                    continue;
                }
                buffer->data()[0] = static_cast<uint8_t>(i);
                if (buffer->data()[0] != static_cast<uint8_t>(i))
                    ++failures;
            }
        });
    }

    for (auto& thread : threads)
        thread.join();

    CHECK_EQ(failures.load(), 0);
    CHECK_EQ(pool->stats().inUse, uint64_t(0));
    CHECK_EQ(pool->stats().acquisitions, uint64_t(threadCount * iterations));
}

TEST_CASE(buffer_capture_us_lifetime)
{
    auto pool = MediaBufferPool::create(4);
    PICTURE_FORMAT format(16, 16, PIXFMT_E_I420);
    BufferPtr buffer = pool->acquireVideo(format);
    CHECK(buffer != nullptr);

    buffer->setCaptureUs(123456);
    CHECK_EQ(buffer->captureUs(), uint64_t(123456));

    BufferPtr copy = buffer->clone();
    CHECK(copy != nullptr);
    CHECK_EQ(copy->captureUs(), uint64_t(123456));

    copy.reset();
    buffer.reset();

    // 回收后重新 acquire：captureUs 必须清零，不能带上一帧时间戳
    BufferPtr reused = pool->acquireVideo(format);
    CHECK(reused != nullptr);
    CHECK_EQ(reused->captureUs(), uint64_t(0));
}

TEST_CASE(buffer_owner_token_follows_clone)
{
    auto pool = MediaBufferPool::create(4);
    PICTURE_FORMAT format(16, 16, PIXFMT_E_I420);
    BufferPtr buffer = pool->acquireVideo(format);
    CHECK(buffer != nullptr);

    auto token = std::make_shared<int>(7);
    std::weak_ptr<int> weakToken = token;
    buffer->setOwnerToken(token);
    token.reset();

    BufferPtr copy = buffer->clone();
    CHECK(copy != nullptr);
    CHECK(copy->ownerToken() == buffer->ownerToken());

    buffer.reset();
    CHECK(!weakToken.expired());  // clone 仍持有

    copy.reset();
    CHECK(weakToken.expired());   // 最后一个 buffer 释放后 token 析构

    BufferPtr reused = pool->acquireVideo(format);
    CHECK(reused != nullptr);
    CHECK(reused->ownerToken() == nullptr);
}

TEST_CASE(picture_raw_wraps_buffer)
{
    auto pool = MediaBufferPool::create(4);
    PICTURE_FORMAT format(16, 8, PIXFMT_E_I420);
    BufferPtr buffer = pool->acquireVideo(format);

    PictureRaw picture;
    CHECK(picture.attachBuffer(buffer));
    CHECK(picture.hasMediaBuffer());
    CHECK_EQ(picture.format().w, 16);
    CHECK_EQ(picture.size(), buffer->size());
    CHECK_EQ(picture.data(), buffer->data());

    PictureRaw::PlaneInfo info;
    CHECK(picture.planeInfo(0, info));
    CHECK_EQ(info.stride, format.y_stride);
    CHECK_EQ(info.width, 16);

    picture.setTimestamp(42);
    CHECK_EQ(buffer->pts(), int64_t(42));
    CHECK_EQ(picture.timestamp(), int64_t(42));

    picture.freeData();
    CHECK(!picture.hasMediaBuffer());
}

TEST_CASE(clone_frame_with_host_buffer_deep_copies)
{
    auto pool = MediaBufferPool::create(4);
    PICTURE_FORMAT format(32, 16, PIXFMT_E_I420);
    BufferPtr buffer = pool->acquireVideo(format);
    std::memset(buffer->data(), 0x11, buffer->size());

    auto picture = std::make_shared<PictureRaw>();
    CHECK(picture->attachBuffer(buffer));
    auto video = std::make_shared<VideoData>(picture);

    auto copy = cloneVideoFrame(video);
    CHECK(copy != nullptr);
    CHECK(copy->getRawData()->hasMediaBuffer());
    CHECK(copy->getRawData()->mediaBuffer().get() != buffer.get());
    CHECK_EQ(int(copy->getRawData()->data()[0]), 0x11);

    buffer->data()[0] = 0x22;
    CHECK_EQ(int(copy->getRawData()->data()[0]), 0x11);
}

TEST_CASE(pcm_data_wraps_buffer)
{
    auto pool = MediaBufferPool::create(4);
    PCM_FORMAT format(2, 48000, PCM_FMT_S16);
    BufferPtr buffer = pool->acquireAudio(format, 480 * 2 * 2);

    PcmData pcm(2, 48000, PCM_FMT_S16);
    CHECK(pcm.attachBuffer(buffer));
    CHECK_EQ(pcm.data(), buffer->data());
    CHECK_EQ(pcm.size(), buffer->size());
    CHECK_EQ(pcm.capacity(), buffer->size());
    CHECK_EQ(pcm.sampleCountPerChannel(), uint32_t(480));
    CHECK_EQ(pcm.timeCount(), 10);
    CHECK_EQ(pcm.channels(), 2);

    CHECK_EQ(pcm.appendData(buffer->data(), 16), size_t(0));  // buffer 模式不支持追加
    CHECK_EQ(pcm.malloc_samplecount(100), size_t(0));
}
