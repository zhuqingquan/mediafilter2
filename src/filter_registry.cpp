/*
 * @file    filter_registry.cpp
 * @brief   节点类型注册表实现 + 内置节点类型注册。
 */
#include "mediafilter2/graph/filter_registry.h"

#include <algorithm>
#include <utility>

#include "mediafilter2/filter/passthrough_filter.h"
#include "mediafilter2/filters/audio_gain_filter.h"
#include "mediafilter2/filters/async_video_source_filter.h"
#include "mediafilter2/filters/nvenc_filter.h"
#include "mediafilter2/filters/screen_capture_filter.h"
#include "mediafilter2/filters/video_display_filter.h"
#include "mediafilter2/filters/audio_source_filter.h"
#include "mediafilter2/filters/video_flip_filter.h"
#include "mediafilter2/filters/video_source_filter.h"

namespace zMedia
{
namespace
{

std::string nodeError(const FilterCreateRequest& request, const std::string& message)
{
    return "节点 " + request.id + ": " + message;
}

/// 读取字符串参数，参数不存在时使用默认值
bool readStringParam(const FilterCreateRequest& request, const char* key,
                     const std::string& defaultValue, std::string& out, std::string* error)
{
    out = defaultValue;
    if (request.params == nullptr)
        return true;

    const json::JsonValue* value = request.params->find(key);
    if (value == nullptr)
        return true;

    if (!value->isString())
    {
        if (error != nullptr)
            *error = nodeError(request, std::string("参数 ") + key + " 必须是字符串");
        return false;
    }
    out = value->asString();
    return true;
}

/// 读取数值参数，参数不存在时使用默认值
bool readDoubleParam(const FilterCreateRequest& request, const char* key,
                     double defaultValue, double& out, std::string* error)
{
    out = defaultValue;
    if (request.params == nullptr)
        return true;

    const json::JsonValue* value = request.params->find(key);
    if (value == nullptr)
        return true;

    if (!value->isNumber())
    {
        if (error != nullptr)
            *error = nodeError(request, std::string("参数 ") + key + " 必须是数字");
        return false;
    }
    out = value->asDouble();
    return true;
}

/// 读取整数参数，参数不存在时使用默认值
bool readIntParam(const FilterCreateRequest& request, const char* key,
                  int64_t defaultValue, int64_t& out, std::string* error)
{
    out = defaultValue;
    if (request.params == nullptr)
        return true;

    const json::JsonValue* value = request.params->find(key);
    if (value == nullptr)
        return true;

    if (!value->isInt())
    {
        if (error != nullptr)
            *error = nodeError(request, std::string("参数 ") + key + " 必须是整数");
        return false;
    }
    out = value->asInt();
    return true;
}

bool createVideoPassthrough(const FilterCreateRequest& request, FilterInstance& out, std::string*)
{
    out.kind = MediaKind::Video;
    out.video = std::make_shared<PassthroughFilter<VideoData>>(
        request.id, request.inputCapacity, request.outputCapacity);
    return true;
}

bool createAudioPassthrough(const FilterCreateRequest& request, FilterInstance& out, std::string*)
{
    out.kind = MediaKind::Audio;
    out.audio = std::make_shared<PassthroughFilter<AudioData>>(
        request.id, request.inputCapacity, request.outputCapacity);
    return true;
}

bool createVideoFlip(const FilterCreateRequest& request, FilterInstance& out, std::string* error)
{
    std::string axisName;
    if (!readStringParam(request, "axis", "horizontal", axisName, error))
        return false;

    VideoFlipFilter::Axis axis = VideoFlipFilter::Axis::Horizontal;
    if (axisName == "horizontal")
        axis = VideoFlipFilter::Axis::Horizontal;
    else if (axisName == "vertical")
        axis = VideoFlipFilter::Axis::Vertical;
    else if (axisName == "both")
        axis = VideoFlipFilter::Axis::Both;
    else
    {
        if (error != nullptr)
            *error = nodeError(request, "不支持的 axis: " + axisName
                + "（可选 horizontal / vertical / both）");
        return false;
    }

    out.kind = MediaKind::Video;
    out.video = std::make_shared<VideoFlipFilter>(
        axis, request.id, request.inputCapacity, request.outputCapacity);
    return true;
}

bool createAudioGain(const FilterCreateRequest& request, FilterInstance& out, std::string* error)
{
    double gain = 1.0;
    if (!readDoubleParam(request, "gain", 1.0, gain, error))
        return false;

    if (gain < 0.0)
    {
        if (error != nullptr)
            *error = nodeError(request, "gain 不能为负数");
        return false;
    }

    out.kind = MediaKind::Audio;
    out.audio = std::make_shared<AudioGainFilter>(
        static_cast<float>(gain), request.id, request.inputCapacity, request.outputCapacity);
    return true;
}

bool createVideoSource(const FilterCreateRequest& request, FilterInstance& out, std::string* error)
{
    int64_t width = 320;
    int64_t height = 240;
    int64_t fps = 30;
    int64_t frames = 0;

    if (!readIntParam(request, "width", 320, width, error)
        || !readIntParam(request, "height", 240, height, error)
        || !readIntParam(request, "fps", 30, fps, error)
        || !readIntParam(request, "frames", 0, frames, error))
    {
        return false;
    }

    if (width <= 0 || height <= 0)
    {
        if (error != nullptr)
            *error = nodeError(request, "width/height 必须为正整数");
        return false;
    }
    if (fps <= 0)
    {
        if (error != nullptr)
            *error = nodeError(request, "fps 必须为正整数");
        return false;
    }
    if (frames < 0)
    {
        if (error != nullptr)
            *error = nodeError(request, "frames 不能为负数（0 表示不限制）");
        return false;
    }

    out.kind = MediaKind::Video;
    out.video = std::make_shared<VideoSourceFilter>(
        request.id, static_cast<int>(width), static_cast<int>(height), static_cast<int>(fps),
        frames, request.inputCapacity, request.outputCapacity);
    return true;
}

bool createAsyncVideoSource(const FilterCreateRequest& request, FilterInstance& out,
                            std::string* error)
{
    int64_t width = 320;
    int64_t height = 240;
    int64_t fps = 30;
    int64_t frames = 0;
    int64_t poolSize = 8;
    int64_t bufferCapacity = 2;

    if (!readIntParam(request, "width", 320, width, error)
        || !readIntParam(request, "height", 240, height, error)
        || !readIntParam(request, "fps", 30, fps, error)
        || !readIntParam(request, "frames", 0, frames, error)
        || !readIntParam(request, "poolSize", 8, poolSize, error)
        || !readIntParam(request, "bufferCapacity", 2, bufferCapacity, error))
    {
        return false;
    }

    if (width <= 0 || height <= 0 || fps <= 0 || poolSize <= 0 || bufferCapacity <= 0)
    {
        if (error != nullptr)
            *error = nodeError(request, "width/height/fps/poolSize/bufferCapacity 必须为正整数");
        return false;
    }
    if (frames < 0)
    {
        if (error != nullptr)
            *error = nodeError(request, "frames 不能为负数（0 表示不限制）");
        return false;
    }

    out.kind = MediaKind::Video;
    out.video = std::make_shared<AsyncVideoSourceFilter>(
        request.id, static_cast<int>(width), static_cast<int>(height), static_cast<int>(fps),
        frames, static_cast<size_t>(poolSize), static_cast<size_t>(bufferCapacity),
        request.inputCapacity, request.outputCapacity);
    return true;
}

#if defined(MEDIAFILTER2_WITH_CUDA)
bool createNvenc(const FilterCreateRequest& request, FilterInstance& out, std::string* error)
{
    int64_t fps = 30;
    int64_t bitrateKbps = 0;
    int64_t gop = 60;
    int64_t width = 0;
    int64_t height = 0;

    if (!readIntParam(request, "fps", 30, fps, error)
        || !readIntParam(request, "bitrateKbps", 0, bitrateKbps, error)
        || !readIntParam(request, "gop", 60, gop, error)
        || !readIntParam(request, "width", 0, width, error)
        || !readIntParam(request, "height", 0, height, error))
    {
        return false;
    }

    if (fps <= 0 || bitrateKbps < 0 || gop <= 0 || width < 0 || height < 0)
    {
        if (error != nullptr)
            *error = nodeError(request, "fps/gop 必须为正，bitrateKbps 不能为负");
        return false;
    }
    if ((width > 0) != (height > 0))
    {
        if (error != nullptr)
            *error = nodeError(request, "width/height 必须同时指定或同时为 0");
        return false;
    }
    if (width > 0 && ((width & 1) != 0 || (height & 1) != 0))
    {
        if (error != nullptr)
            *error = nodeError(request, "width/height 必须为偶数");
        return false;
    }

    std::string nvencError;
    if (!NvencEncoder::isAvailable(&nvencError))
    {
        if (error != nullptr)
            *error = nodeError(request, "NVENC 不可用: " + nvencError);
        return false;
    }

    out.kind = MediaKind::Video;
    out.video = std::make_shared<NvencFilter>(
        request.id, static_cast<int>(fps), static_cast<int>(bitrateKbps),
        static_cast<int>(gop), static_cast<int>(width), static_cast<int>(height),
        request.inputCapacity, request.outputCapacity);
    return true;
}
#endif

#if defined(MEDIAFILTER2_WITH_X11) && defined(MEDIAFILTER2_WITH_CUDA)
bool createVideoDisplay(const FilterCreateRequest& request, FilterInstance& out,
                        std::string* error)
{
    std::string title = "mediafilter2 preview";
    std::string displayName;
    int64_t width = 0;
    int64_t height = 0;
    if (!readStringParam(request, "title", "mediafilter2 preview", title, error)
        || !readStringParam(request, "display", "", displayName, error)
        || !readIntParam(request, "width", 0, width, error)
        || !readIntParam(request, "height", 0, height, error))
    {
        return false;
    }
    if (width < 0 || height < 0 || (width > 0) != (height > 0))
    {
        if (error != nullptr)
            *error = nodeError(request, "display 的 width/height 必须同时指定且非负");
        return false;
    }

    out.kind = MediaKind::Video;
    out.video = std::make_shared<VideoDisplayFilter>(
        request.id, title, request.inputCapacity, request.outputCapacity, displayName,
        static_cast<int>(width), static_cast<int>(height));
    return true;
}

bool createScreenCapture(const FilterCreateRequest& request, FilterInstance& out,
                         std::string* error)
{
    int64_t width = 0;
    int64_t height = 0;
    int64_t screenX = 0;
    int64_t screenY = 0;
    int64_t fps = 30;
    int64_t frames = 0;
    int64_t buffers = 4;
    std::string backend = "auto";

    if (!readIntParam(request, "width", 0, width, error)
        || !readIntParam(request, "height", 0, height, error)
        || !readIntParam(request, "x", 0, screenX, error)
        || !readIntParam(request, "y", 0, screenY, error)
        || !readIntParam(request, "fps", 30, fps, error)
        || !readIntParam(request, "frames", 0, frames, error)
        || !readIntParam(request, "buffers", 4, buffers, error)
        || !readStringParam(request, "backend", "auto", backend, error))
    {
        return false;
    }
    if (backend != "auto" && backend != "xcomposite" && backend != "xshm")
    {
        if (error != nullptr)
            *error = nodeError(request, "backend 必须是 auto/xcomposite/xshm");
        return false;
    }

    if (width < 0 || height < 0 || fps <= 0 || frames < 0 || buffers < 2)
    {
        if (error != nullptr)
            *error = nodeError(request, "非法采集参数（fps>0, frames>=0, buffers>=2）");
        return false;
    }
    if ((width > 0) != (height > 0))
    {
        if (error != nullptr)
            *error = nodeError(request, "width/height 必须同时指定或同时为 0（0=全屏）");
        return false;
    }
    if (screenX < 0 || screenY < 0)
    {
        if (error != nullptr)
            *error = nodeError(request, "x/y 不能为负数");
        return false;
    }

    out.kind = MediaKind::Video;
    out.video = std::make_shared<ScreenCaptureFilter>(
        request.id, static_cast<int>(width), static_cast<int>(height),
        static_cast<int>(screenX), static_cast<int>(screenY), static_cast<int>(fps), frames,
        static_cast<size_t>(buffers), request.inputCapacity, request.outputCapacity, backend);
    return true;
}
#endif

bool createAudioSource(const FilterCreateRequest& request, FilterInstance& out, std::string* error)
{
    int64_t samplerate = 48000;
    int64_t channels = 2;
    int64_t samplesPerFrame = 960;
    int64_t frames = 0;
    double frequency = 440.0;

    if (!readIntParam(request, "samplerate", 48000, samplerate, error)
        || !readIntParam(request, "channels", 2, channels, error)
        || !readIntParam(request, "samplesPerFrame", 960, samplesPerFrame, error)
        || !readIntParam(request, "frames", 0, frames, error)
        || !readDoubleParam(request, "frequency", 440.0, frequency, error))
    {
        return false;
    }

    if (samplerate <= 0 || channels <= 0 || samplesPerFrame <= 0)
    {
        if (error != nullptr)
            *error = nodeError(request, "samplerate/channels/samplesPerFrame 必须为正整数");
        return false;
    }
    if (frames < 0)
    {
        if (error != nullptr)
            *error = nodeError(request, "frames 不能为负数（0 表示不限制）");
        return false;
    }
    if (frequency < 0.0)
    {
        if (error != nullptr)
            *error = nodeError(request, "frequency 不能为负数");
        return false;
    }

    out.kind = MediaKind::Audio;
    out.audio = std::make_shared<AudioSourceFilter>(
        request.id, static_cast<int>(samplerate), static_cast<int>(channels),
        static_cast<int>(samplesPerFrame), frames, frequency,
        request.inputCapacity, request.outputCapacity);
    return true;
}

} // namespace

FilterRegistry& FilterRegistry::instance()
{
    static FilterRegistry registry;
    // 静态局部变量的初始化是线程安全的，且 lambda 引用静态变量无需捕获
    static const bool initialized = []() {
        registerBuiltinFilters(registry);
        return true;
    }();
    (void)initialized;
    return registry;
}

bool FilterRegistry::addType(const std::string& type, MediaKind kind, FilterFactory factory)
{
    if (type.empty() || kind == MediaKind::Unknown || !factory)
        return false;

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_entries.find(type) != m_entries.end())
        return false;

    m_entries.emplace(type, Entry{kind, std::move(factory)});
    return true;
}

bool FilterRegistry::contains(const std::string& type) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_entries.find(type) != m_entries.end();
}

MediaKind FilterRegistry::kindOf(const std::string& type) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto iter = m_entries.find(type);
    return iter == m_entries.end() ? MediaKind::Unknown : iter->second.kind;
}

std::vector<std::string> FilterRegistry::types() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<std::string> result;
    result.reserve(m_entries.size());
    for (const auto& item : m_entries)
        result.push_back(item.first);
    return result;
}

bool FilterRegistry::create(const std::string& type, const FilterCreateRequest& request,
                            FilterInstance& out, std::string* error) const
{
    Entry entry;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto iter = m_entries.find(type);
        if (iter == m_entries.end())
        {
            if (error != nullptr)
            {
                std::string known;
                for (const auto& item : m_entries)
                    known += (known.empty() ? "" : ", ") + item.first;
                *error = "未知的节点类型: " + type + "（已注册: " + known + "）";
            }
            return false;
        }
        entry = iter->second;
    }

    FilterInstance instance;
    std::string createError;
    if (!entry.factory(request, instance, &createError))
    {
        if (error != nullptr)
            *error = createError.empty() ? ("节点 " + request.id + " 创建失败") : createError;
        return false;
    }

    if (instance.kind != entry.kind || !instance.valid())
    {
        if (error != nullptr)
            *error = "节点 " + request.id + " 的工厂返回值与注册的类型不一致";
        return false;
    }

    out = std::move(instance);
    return true;
}

void registerBuiltinFilters(FilterRegistry& registry)
{
    registry.addType("video.passthrough", MediaKind::Video, createVideoPassthrough);
    registry.addType("audio.passthrough", MediaKind::Audio, createAudioPassthrough);
    registry.addType("video.flip", MediaKind::Video, createVideoFlip);
    registry.addType("audio.gain", MediaKind::Audio, createAudioGain);
    registry.addType("video.source", MediaKind::Video, createVideoSource);
    registry.addType("video.async_source", MediaKind::Video, createAsyncVideoSource);
#if defined(MEDIAFILTER2_WITH_CUDA)
    registry.addType("video.nvenc", MediaKind::Video, createNvenc);
#endif
#if defined(MEDIAFILTER2_WITH_X11) && defined(MEDIAFILTER2_WITH_CUDA)
    registry.addType("video.screen", MediaKind::Video, createScreenCapture);
    registry.addType("video.display", MediaKind::Video, createVideoDisplay);
#endif
    registry.addType("audio.source", MediaKind::Audio, createAudioSource);
}

} // namespace zMedia
