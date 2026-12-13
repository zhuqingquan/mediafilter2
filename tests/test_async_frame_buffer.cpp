/*
 * @file    test_async_frame_buffer.cpp
 * @brief   异步源双缓冲（LatestFrameBuffer）测试。
 */
#include <atomic>
#include <chrono>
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

} // namespace

TEST_CASE(latest_frame_buffer_basic)
{
    auto pool = MediaBufferPool::create(4);
    auto desc = videoDesc(PICTURE_FORMAT(16, 16, PIXFMT_E_I420));
    LatestFrameBuffer buffer(2);

    CHECK_EQ(buffer.size(), size_t(0));

    BufferPtr first = pool->acquire(desc);
    first->setPts(1);
    buffer.publish(first);

    BufferPtr second = pool->acquire(desc);
    second->setPts(2);
    buffer.publish(second);

    CHECK_EQ(buffer.size(), size_t(2));
    BufferPtr latest = buffer.latest();
    CHECK(latest != nullptr);
    CHECK_EQ(latest->pts(), int64_t(2));

    BufferPtr taken = buffer.take();
    CHECK_EQ(taken->pts(), int64_t(1));
    taken = buffer.take();
    CHECK_EQ(taken->pts(), int64_t(2));
    CHECK(buffer.take() == nullptr);

    const auto stats = buffer.stats();
    CHECK_EQ(stats.published, uint64_t(2));
    CHECK_EQ(stats.taken, uint64_t(2));
    CHECK_EQ(stats.dropped, uint64_t(0));
}

TEST_CASE(latest_frame_buffer_drops_oldest)
{
    auto pool = MediaBufferPool::create(4);
    auto desc = videoDesc(PICTURE_FORMAT(16, 16, PIXFMT_E_I420));
    LatestFrameBuffer buffer(2);

    for (int i = 1; i <= 3; ++i)
    {
        BufferPtr frame = pool->acquire(desc);
        frame->setPts(i);
        buffer.publish(frame);
    }

    CHECK_EQ(buffer.size(), size_t(2));
    CHECK_EQ(buffer.stats().dropped, uint64_t(1));
    CHECK_EQ(buffer.latest()->pts(), int64_t(3));

    CHECK_EQ(buffer.take()->pts(), int64_t(2));
    CHECK_EQ(buffer.take()->pts(), int64_t(3));
}

TEST_CASE(latest_frame_buffer_rejects_empty)
{
    LatestFrameBuffer buffer(2);
    buffer.publish(BufferPtr());
    CHECK_EQ(buffer.size(), size_t(0));
    CHECK_EQ(buffer.stats().published, uint64_t(0));
}

TEST_CASE(latest_frame_buffer_wait)
{
    auto pool = MediaBufferPool::create(4);
    auto desc = videoDesc(PICTURE_FORMAT(16, 16, PIXFMT_E_I420));
    LatestFrameBuffer buffer(2);

    std::thread producer([&buffer, &pool, &desc]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        BufferPtr frame = pool->acquire(desc);
        frame->setPts(99);
        buffer.publish(frame);
    });

    CHECK(buffer.waitForFrame(2000));
    CHECK_EQ(buffer.latest()->pts(), int64_t(99));

    producer.join();
}

TEST_CASE(latest_frame_buffer_concurrent_no_tear)
{
    auto pool = MediaBufferPool::create(8);
    auto desc = videoDesc(PICTURE_FORMAT(64, 64, PIXFMT_E_I420));
    LatestFrameBuffer buffer(2);

    const int total = 2000;
    std::atomic<bool> done{false};

    std::thread producer([&]() {
        for (int i = 0; i < total; ++i)
        {
            BufferPtr frame = pool->acquire(desc);
            if (!frame)
                break;
            const auto value = static_cast<uint8_t>(i % 251);
            std::memset(frame->data(), value, frame->size());
            frame->setPts(i);
            buffer.publish(frame);
        }
        done.store(true);
    });

    int taken = 0;
    bool torn = false;
    int64_t lastPts = -1;
    bool ordered = true;

    while (!done.load() || buffer.size() > 0)
    {
        BufferPtr frame = buffer.take();
        if (!frame)
        {
            std::this_thread::yield();
            continue;
        }

        const auto expected = static_cast<uint8_t>(frame->pts() % 251);
        const uint8_t* data = frame->data();
        for (size_t i = 0; i < frame->size(); ++i)
        {
            if (data[i] != expected)
            {
                torn = true;
                break;
            }
        }
        if (torn)
            break;

        if (frame->pts() <= lastPts)
            ordered = false;
        lastPts = frame->pts();
        ++taken;
    }

    producer.join();

    CHECK(!torn);
    CHECK(ordered);
    CHECK(taken > 0);

    const auto stats = buffer.stats();
    CHECK_EQ(stats.published, uint64_t(total));
    CHECK_EQ(static_cast<uint64_t>(taken) + stats.dropped, stats.published);
    CHECK_EQ(buffer.size(), size_t(0));
}
