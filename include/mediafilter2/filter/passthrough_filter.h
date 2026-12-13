/*
 * @file    passthrough_filter.h
 * @brief   透传节点：原样输出输入帧。
 *
 *          这是实现一个 mediafilter 的最小例子，也常用于：
 *          - 测试/压测；
 *          - 在链上临时占位；
 *          - 作为「基准节点」验证上下游的连通性。
 */
#pragma once
#ifndef MEDIAFILTER2_FILTER_PASSTHROUGH_FILTER_H_
#define MEDIAFILTER2_FILTER_PASSTHROUGH_FILTER_H_

#include <string>
#include <utility>

#include "mediafilter2/filter/mediafilter.h"

namespace zMedia
{

template <typename T>
class PassthroughFilter : public mediafilter<T>
{
public:
    using base_type = mediafilter<T>;
    using frame_ptr = typename T::SPtr;

    explicit PassthroughFilter(std::string id = "passthrough",
                               size_t inputCapacity  = base_type::kDefaultInputCapacity,
                               size_t outputCapacity = base_type::kDefaultOutputCapacity)
        : base_type(std::move(id), inputCapacity, outputCapacity)
    {
    }

protected:
    int onProcess(frame_ptr in, typename base_type::output_sink& out) override
    {
        return out.emit(std::move(in));
    }
};

} // namespace zMedia

#endif // MEDIAFILTER2_FILTER_PASSTHROUGH_FILTER_H_
