/*
 * @file    test_mediafilter.cpp
 * @brief   mediafilter<T> 模板的单元测试：
 *          push/process/pull 语义、背压、统计、flush、扇出、并发使用。
 */
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#include "test_harness.h"
#include "test_support.h"

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;

namespace
{

/// 1 -> 2 的扇出节点：第一帧共享引用输出，第二帧转移所有权输出
class DuplicateFilter : public mediafilter<VideoData>
{
public:
    using base_type = mediafilter<VideoData>;

    DuplicateFilter() : base_type("duplicate", 4, 8) {}

protected:
    int onProcess(frame_ptr in, output_sink& out) override
    {
        out.emit(in);  // 共享同一帧
        return out.emit(std::move(in));
    }
};

/// 统计并丢弃所有输入的节点（1 -> 0）
class DropFilter : public mediafilter<VideoData>
{
public:
    DropFilter() : mediafilter<VideoData>("drop", 4, 4) {}

protected:
    int onProcess(frame_ptr, output_sink&) override { return MF_SUCCESS; }
};

} // namespace

TEST_CASE(mediafilter_push_process_pull)
{
    PassthroughFilter<VideoData> filter("passthrough");

    auto input = testsupport::makeVideoFrame(123);
    CHECK(input != nullptr);

    CHECK_EQ(filter.push(input), int(MF_SUCCESS));
    CHECK_EQ(filter.inputCount(), size_t(1));
    CHECK(filter.outputCount() == 0);
    CHECK_EQ(filter.process(1), size_t(1));
    CHECK_EQ(filter.inputCount(), size_t(0));
    CHECK_EQ(filter.outputCount(), size_t(1));

    VideoData::SPtr output;
    CHECK(filter.pull(output));
    CHECK_EQ(output.get(), input.get());
    CHECK_EQ(output->getRawData()->timestamp(), int64_t(123));
    CHECK(!filter.pull(output));

    const auto stats = filter.stats();
    CHECK_EQ(stats.inputFrames, uint64_t(1));
    CHECK_EQ(stats.processedFrames, uint64_t(1));
    CHECK_EQ(stats.outputFrames, uint64_t(1));
    CHECK_EQ(stats.rejectedFrames, uint64_t(0));
    CHECK_EQ(stats.failedFrames, uint64_t(0));
}

TEST_CASE(mediafilter_rejects_null_frame)
{
    PassthroughFilter<VideoData> filter;
    VideoData::SPtr empty;
    CHECK_EQ(filter.push(empty), int(MF_ERR_INVALID_ARG));
    CHECK_EQ(filter.inputCount(), size_t(0));
}

TEST_CASE(mediafilter_input_backpressure)
{
    PassthroughFilter<VideoData> filter("limited", 2, 4);

    CHECK_EQ(filter.push(testsupport::makeVideoFrame()), int(MF_SUCCESS));
    CHECK_EQ(filter.push(testsupport::makeVideoFrame()), int(MF_SUCCESS));
    CHECK_EQ(filter.push(testsupport::makeVideoFrame()), int(MF_ERR_BUSY));

    CHECK(filter.inputFull());
    CHECK_EQ(filter.inputCapacity(), size_t(2));
    CHECK_EQ(filter.stats().rejectedFrames, uint64_t(1));
    CHECK_EQ(filter.stats().inputFrames, uint64_t(2));
}

TEST_CASE(mediafilter_output_soft_capacity)
{
    PassthroughFilter<VideoData> filter("soft", 8, 2);

    for (int i = 0; i < 5; ++i)
        CHECK_EQ(filter.push(testsupport::makeVideoFrame(i)), int(MF_SUCCESS));

    // 输出队列达到软上限后，process 暂停从输入队列取数据
    CHECK_EQ(filter.process(10), size_t(2));
    CHECK_EQ(filter.outputCount(), size_t(2));
    CHECK_EQ(filter.inputCount(), size_t(3));
    CHECK(filter.outputFull());

    VideoData::SPtr output;
    CHECK(filter.pull(output));
    CHECK_EQ(filter.process(10), size_t(1));
    CHECK_EQ(filter.outputCount(), size_t(2));

    const auto stats = filter.stats();
    CHECK_EQ(stats.processedFrames, uint64_t(3));
    CHECK_EQ(stats.outputFrames, uint64_t(3));
}

TEST_CASE(mediafilter_process_returns_zero_when_empty)
{
    PassthroughFilter<VideoData> filter;
    CHECK_EQ(filter.process(10), size_t(0));
    CHECK_EQ(filter.processOnce(), int(MF_ERR_EMPTY));
    CHECK(filter.idle());
}

TEST_CASE(mediafilter_flush)
{
    PassthroughFilter<VideoData> filter("flush", 8, 8);

    CHECK_EQ(filter.push(testsupport::makeVideoFrame()), int(MF_SUCCESS));
    CHECK_EQ(filter.process(1), size_t(1));
    CHECK_EQ(filter.push(testsupport::makeVideoFrame()), int(MF_SUCCESS));

    CHECK_EQ(filter.flush(), size_t(2));
    CHECK_EQ(filter.inputCount(), size_t(0));
    CHECK_EQ(filter.outputCount(), size_t(0));
    CHECK(filter.idle());
    CHECK_EQ(filter.stats().droppedFrames, uint64_t(2));
}

TEST_CASE(mediafilter_fanout_one_to_two)
{
    DuplicateFilter filter;

    auto input = testsupport::makeVideoFrame(7);
    CHECK_EQ(filter.push(input), int(MF_SUCCESS));
    CHECK_EQ(filter.process(1), size_t(1));

    std::vector<VideoData::SPtr> outputs;
    CHECK_EQ(filter.pullAll(outputs), size_t(2));
    CHECK_EQ(outputs.size(), size_t(2));
    CHECK_EQ(outputs[0].get(), input.get());
    CHECK_EQ(outputs[1].get(), input.get());
    CHECK_EQ(filter.stats().outputFrames, uint64_t(2));
}

TEST_CASE(mediafilter_filter_can_drop_frames)
{
    DropFilter filter;

    for (int i = 0; i < 3; ++i)
        CHECK_EQ(filter.push(testsupport::makeVideoFrame(i)), int(MF_SUCCESS));

    CHECK_EQ(filter.process(10), size_t(3));
    CHECK_EQ(filter.outputCount(), size_t(0));
    CHECK_EQ(filter.stats().processedFrames, uint64_t(3));
    CHECK_EQ(filter.stats().outputFrames, uint64_t(0));
    CHECK_EQ(filter.stats().failedFrames, uint64_t(0));
}

TEST_CASE(mediafilter_concurrent_producer_and_consumer)
{
    constexpr int kFrames = 2000;

    PassthroughFilter<VideoData> filter("concurrent", 16, 16);
    std::atomic<int> produced{0};
    std::atomic<int> consumed{0};

    std::thread producer([&filter, &produced]() {
        while (produced.load() < kFrames)
        {
            if (filter.push(testsupport::makeVideoFrame(produced.load())) == MF_SUCCESS)
                ++produced;
            else
                std::this_thread::yield();
        }
    });

    std::thread consumer([&filter, &consumed]() {
        while (consumed.load() < kFrames)
        {
            filter.process(4);

            VideoData::SPtr output;
            while (filter.pull(output))
                ++consumed;
            std::this_thread::yield();
        }
    });

    producer.join();
    consumer.join();

    CHECK_EQ(consumed.load(), kFrames);
    CHECK_EQ(produced.load(), kFrames);

    const auto stats = filter.stats();
    CHECK_EQ(stats.inputFrames, uint64_t(kFrames));
    CHECK_EQ(stats.outputFrames, uint64_t(kFrames));
    CHECK_EQ(stats.processedFrames, uint64_t(kFrames));
    CHECK_EQ(filter.inputCount(), size_t(0));
    CHECK_EQ(filter.outputCount(), size_t(0));
    CHECK(filter.idle());
}
