/*
 * @file    nvenc_filter.h
 * @brief   NVENC 编码节点：输入原始帧（设备/主机），输出 H.264 码流帧。
 *
 *          - 设备帧（BGRX/BGRA 或 NV12）直接以 CUDA device pointer 送 NVENC，
 *            不经过 CPU；
 *          - 主机 NV12 会拷贝到编码器内部设备 buffer 后编码（兼容测试/软采集）；
 *          - 输出帧只带 PictureCodec（Annex-B），供 muxer/推流节点使用。
 */
#pragma once
#ifndef MEDIAFILTER2_FILTERS_NVENC_FILTER_H_
#define MEDIAFILTER2_FILTERS_NVENC_FILTER_H_

#if defined(MEDIAFILTER2_WITH_CUDA)

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include "mediafilter2/codec/nvenc_encoder.h"
#include "mediafilter2/filter/mediafilter.h"
#include "mediafilter2/frame/video_data.h"

namespace zMedia
{

class NvencFilter : public mediafilter<VideoData>
{
public:
    using base_type = mediafilter<VideoData>;
    using frame_ptr = VideoData::SPtr;

    explicit NvencFilter(std::string id = "nvenc",
                         int fps = 30,
                         int bitrateKbps = 0,
                         int gopLength = 60,
                         int width = 0,
                         int height = 0,
                         size_t inputCapacity = 4,
                         size_t outputCapacity = 8);

    ~NvencFilter() override;

    bool encoderReady() const { return m_encoder.isOpen(); }
    std::string lastError() const;

    NvencEncoder::Stats stats() const { return m_encoder.stats(); }

    /// 通过 GL texture / CUDA array 零拷贝路径编码的帧数
    uint64_t cudaArrayFrames() const { return m_cudaArrayFrames.load(std::memory_order_relaxed); }

    /// 请求下一帧编码为 IDR（例如 PLI/关键帧请求）
    bool requestKeyframe();

protected:
    int onProcess(frame_ptr in, output_sink& out) override;
    void onStop() override;

private:
    bool ensureOpen(const PICTURE_FORMAT& format);
    void setError(const std::string& error);

private:
    NvencEncoder m_encoder;
    int m_fps;
    int m_bitrateKbps;
    int m_gopLength;
    int m_width;
    int m_height;
    int64_t m_frameIndex = 0;
    std::atomic<bool> m_keyframeRequested{false};
    std::atomic<uint64_t> m_cudaArrayFrames{0};
    mutable std::mutex m_errorMutex;
    std::string m_error;
};

} // namespace zMedia

#endif // MEDIAFILTER2_WITH_CUDA

#endif // MEDIAFILTER2_FILTERS_NVENC_FILTER_H_
