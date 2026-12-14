/*
 * @file    bench_direct.cpp
 * @brief   push/process/pull 节点队列 vs processFrame 直连。
 *
 *          为 Graph-owned EdgeQueue 的 processFrame/emit 路径提供基线。
 */
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;
using Clock = std::chrono::steady_clock;

namespace
{

VideoData::SPtr makeFrame()
{
    auto picture = std::make_shared<PictureRaw>();
    if (!picture->allocData(PICTURE_FORMAT(1920, 1080, PIXFMT_E_I420)))
        return nullptr;
    std::memset(picture->data(), 0x40, picture->size());
    return std::make_shared<VideoData>(picture);
}

} // namespace

int main()
{
    constexpr int kCount = 1000000;
    auto frame = makeFrame();
    if (!frame)
        return 1;

    mediafilter<VideoData> filter("direct-bench");
    std::vector<VideoData::SPtr> output;
    output.reserve(4);

    const auto queueStart = Clock::now();
    for (int i = 0; i < kCount; ++i)
    {
        while (filter.push(frame) == MF_ERR_BUSY)
        {
        }
        while (filter.process(1) == 0)
        {
        }
        VideoData::SPtr result;
        filter.pull(result);
    }
    const double queueNs = std::chrono::duration<double, std::nano>(
                               Clock::now() - queueStart)
                               .count()
                           / kCount;

    const auto directStart = Clock::now();
    for (int i = 0; i < kCount; ++i)
    {
        output.clear();
        filter.processFrame(frame, output);
    }
    const double directNs = std::chrono::duration<double, std::nano>(
                                Clock::now() - directStart)
                                .count()
                            / kCount;

    std::printf("direct node path (1080p handle, %d iterations)\n", kCount);
    std::printf("push/process/pull: %8.1f ns/frame\n", queueNs);
    std::printf("processFrame:      %8.1f ns/frame\n", directNs);
    std::printf("speedup: %.2fx\n", queueNs / directNs);
    return 0;
}
