/*
 * @file    test_chain.cpp
 * @brief   mediafilter_chain 的单元测试：串联、顺序、背压、空闲判定。
 */
#include <cstdint>
#include <memory>
#include <vector>

#include "test_harness.h"
#include "test_support.h"

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;

TEST_CASE(chain_empty)
{
    mediafilter_chain<VideoData> chain;
    CHECK(chain.empty());
    CHECK(chain.idle());
    CHECK_EQ(chain.push(testsupport::makeVideoFrame()), int(MF_ERR_EMPTY));
    CHECK_EQ(chain.pump(), size_t(0));

    VideoData::SPtr output;
    CHECK(!chain.pull(output));

    std::vector<VideoData::SPtr> outputs;
    CHECK_EQ(chain.drain(outputs), size_t(0));
}

TEST_CASE(chain_forwards_frames_in_order)
{
    auto first  = std::make_shared<PassthroughFilter<VideoData>>("first");
    auto second = std::make_shared<PassthroughFilter<VideoData>>("second");
    auto last   = std::make_shared<PassthroughFilter<VideoData>>("last");

    mediafilter_chain<VideoData> chain;
    CHECK(chain.addFilter(first));
    CHECK(chain.addFilter(second));
    CHECK(chain.addFilter(last));
    CHECK_EQ(chain.size(), size_t(3));

    // 同一个节点不能重复加入
    CHECK(!chain.addFilter(first));

    std::vector<VideoData::SPtr> outputs;
    const int frameCount = 100;

    for (int i = 0; i < frameCount; ++i)
    {
        // 链的输入队列有限，满了就驱动一次并取走输出
        while (chain.push(testsupport::makeVideoFrame(i)) == MF_ERR_BUSY)
        {
            chain.pump();
            chain.pull(outputs);
        }
    }

    chain.drain(outputs);

    CHECK_EQ(outputs.size(), size_t(frameCount));
    for (size_t i = 0; i < outputs.size(); ++i)
        CHECK_EQ(outputs[i]->getRawData()->timestamp(), int64_t(i));

    CHECK(chain.idle());
}

TEST_CASE(chain_remove_filter)
{
    auto first = std::make_shared<PassthroughFilter<VideoData>>("first");
    auto last  = std::make_shared<PassthroughFilter<VideoData>>("last");

    mediafilter_chain<VideoData> chain;
    CHECK(chain.addFilter(first));
    CHECK(chain.addFilter(last));
    CHECK(chain.removeFilter(first));
    CHECK_EQ(chain.size(), size_t(1));
    CHECK(!chain.removeFilter(first));

    std::vector<VideoData::SPtr> outputs;
    CHECK_EQ(chain.push(testsupport::makeVideoFrame(5)), int(MF_SUCCESS));
    chain.drain(outputs);
    CHECK_EQ(outputs.size(), size_t(1));
    CHECK_EQ(outputs[0]->getRawData()->timestamp(), int64_t(5));
}

TEST_CASE(chain_push_returns_busy_when_input_full)
{
    auto node = std::make_shared<PassthroughFilter<VideoData>>("node", 2, 2);

    mediafilter_chain<VideoData> chain;
    CHECK(chain.addFilter(node));

    CHECK_EQ(chain.push(testsupport::makeVideoFrame()), int(MF_SUCCESS));
    CHECK_EQ(chain.push(testsupport::makeVideoFrame()), int(MF_SUCCESS));
    CHECK_EQ(chain.push(testsupport::makeVideoFrame()), int(MF_ERR_BUSY));
    CHECK_EQ(chain.backlog(), size_t(2));

    std::vector<VideoData::SPtr> outputs;
    chain.drain(outputs);
    CHECK_EQ(outputs.size(), size_t(2));
    CHECK(chain.idle());
}

TEST_CASE(chain_flush)
{
    auto node = std::make_shared<PassthroughFilter<VideoData>>("node", 4, 4);

    mediafilter_chain<VideoData> chain;
    CHECK(chain.addFilter(node));

    CHECK_EQ(chain.push(testsupport::makeVideoFrame()), int(MF_SUCCESS));
    CHECK_EQ(chain.push(testsupport::makeVideoFrame()), int(MF_SUCCESS));
    CHECK_EQ(chain.flush(), size_t(2));
    CHECK(chain.idle());
    CHECK_EQ(chain.backlog(), size_t(0));
}
