/*
 * @file    filter_registry.h
 * @brief   节点类型注册表：把 JSON 中的 "type" 字符串映射为具体 mediafilter 对象。
 *
 *          Graph 完全在运行时根据 JSON 创建节点，因此必须有一张「类型名 -> 工厂」
 *          的表。内置类型：
 *              video.passthrough / video.flip
 *              audio.passthrough / audio.gain
 *          使用者也可以通过 addType() 注册自己的节点类型。
 */
#pragma once
#ifndef MEDIAFILTER2_GRAPH_FILTER_REGISTRY_H_
#define MEDIAFILTER2_GRAPH_FILTER_REGISTRY_H_

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "mediafilter2/filter/mediafilter.h"
#include "mediafilter2/frame/audio_data.h"
#include "mediafilter2/frame/video_data.h"
#include "mediafilter2/graph/json.h"
#include "mediafilter2/graph/media_kind.h"

namespace zMedia
{

/// 创建节点时传给工厂的参数
struct FilterCreateRequest
{
    std::string id;                              ///< 节点 id（也作为 filter 的 id）
    const json::JsonValue* params = nullptr;     ///< JSON 中的 params 对象，可能为空
    size_t inputCapacity  = 8;
    size_t outputCapacity = 8;
};

/// 工厂产出的节点实例（视频或音频二选一）
struct FilterInstance
{
    MediaKind kind = MediaKind::Unknown;
    std::shared_ptr<mediafilter<VideoData>> video;
    std::shared_ptr<mediafilter<AudioData>> audio;

    bool valid() const { return kind != MediaKind::Unknown && (video || audio); }
};

/**
 * @brief 节点工厂：根据 params 创建节点。
 * @return 成功返回 true；失败时写入 error
 */
using FilterFactory = std::function<bool(const FilterCreateRequest& request,
                                         FilterInstance& out,
                                         std::string* error)>;

class FilterRegistry
{
public:
    static FilterRegistry& instance();

    /// 注册一种节点类型，type 不能为空且不能重复
    bool addType(const std::string& type, MediaKind kind, FilterFactory factory);

    bool contains(const std::string& type) const;
    MediaKind kindOf(const std::string& type) const;

    /// 已注册的全部类型名（按字典序）
    std::vector<std::string> types() const;

    /**
     * @brief 创建节点。
     * @param type    类型名
     * @param request 创建参数
     * @param out     创建结果
     * @param error   失败原因
     */
    bool create(const std::string& type, const FilterCreateRequest& request,
                FilterInstance& out, std::string* error) const;

private:
    FilterRegistry() = default;

    struct Entry
    {
        MediaKind kind;
        FilterFactory factory;
    };

    mutable std::mutex m_mutex;
    std::map<std::string, Entry> m_entries;
};

/// 注册内置节点类型（由 FilterRegistry::instance() 自动调用一次）
void registerBuiltinFilters(FilterRegistry& registry);

} // namespace zMedia

#endif // MEDIAFILTER2_GRAPH_FILTER_REGISTRY_H_
