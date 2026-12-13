/*
 * @file    nvenc_encoder.h
 * @brief   NVENC 硬件编码器封装（H.264，CUDA 设备内存输入）。
 *
 *          设计要点：
 *            - NVENC 运行时通过 dlopen("libnvidia-encode.so.1") 加载，构建不依赖
 *              NVIDIA Video Codec SDK；
 *            - 输入优先使用 CUDA 设备指针（NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR），
 *              编码器内部完成 RGB→YUV，不需要 CPU 转换或 D2H；
 *            - 支持 ARGB（屏幕采集）与 NV12（解码/推理输出）两种输入格式；
 *            - 输出 Annex-B H.264 码流（含起始码）。
 *
 *          线程模型：open/encode/close 必须在同一线程调用（内部持有 NVENC
 *          与 CUDA context 状态），本库中由 Graph 的编码节点单线程驱动。
 */
#pragma once
#ifndef MEDIAFILTER2_CODEC_NVENC_ENCODER_H_
#define MEDIAFILTER2_CODEC_NVENC_ENCODER_H_

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace zMedia
{

enum class NvencBufferFormat
{
    Nv12 = 0,
    Argb,
};

class NvencEncoder
{
public:
    struct Config
    {
        int width = 0;
        int height = 0;
        int fps = 30;
        int bitrateKbps = 0;  ///< 0 表示按分辨率/fps 自动估算
        int gopLength = 60;   ///< IDR 间隔（帧）
        bool lowLatency = true;
    };

    struct Stats
    {
        uint64_t frames = 0;
        uint64_t bytes = 0;
        double lastEncodeMs = 0.0;
        double totalEncodeMs = 0.0;
        uint64_t keyframes = 0;
    };

    NvencEncoder();
    ~NvencEncoder();

    NvencEncoder(const NvencEncoder&) = delete;
    NvencEncoder& operator=(const NvencEncoder&) = delete;

    /// 检查当前机器是否有可用的 NVENC（库 + CUDA 设备）
    static bool isAvailable(std::string* error = nullptr);

    bool open(const Config& config, std::string* error = nullptr);
    void close();
    bool isOpen() const;

    /**
     * @brief 编码一帧设备内存数据（CUDA device pointer）。
     * @param devicePtr CUDA 设备指针
     * @param pitch     行字节数（NV12 为 width 对齐到 4；ARGB 为 width*4）
     * @param pts       时间戳（任意单位，原样传给码流）
     * @param forceKeyframe 是否强制 IDR
     * @param bitstream 输出 Annex-B 码流（追加/覆盖）
     */
    bool encodeDeviceBuffer(void* devicePtr, uint32_t pitch, int width, int height,
                            NvencBufferFormat format, int64_t pts, bool forceKeyframe,
                            std::vector<uint8_t>& bitstream, std::string* error = nullptr);

    /// 编码一帧 CUDA array（GL/EGL 零拷贝路径，NVENC CUDAARRAY 输入）
    bool encodeCudaArray(void* cudaArray, uint32_t pitch, int width, int height,
                         NvencBufferFormat format, int64_t pts, bool forceKeyframe,
                         std::vector<uint8_t>& bitstream, std::string* error = nullptr);

    /// 编码主机 NV12：拷贝到内部设备 buffer 后走设备路径
    bool encodeHostNv12(const uint8_t* data, int pitch, int width, int height, int64_t pts,
                        bool forceKeyframe, std::vector<uint8_t>& bitstream,
                        std::string* error = nullptr);

    const Config& config() const;
    Stats stats() const;

    int width() const;
    int height() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;

    bool encodeResource(void* resource, int resourceType, uint32_t pitch, int width, int height,
                        NvencBufferFormat format, int64_t pts, bool forceKeyframe,
                        std::vector<uint8_t>& bitstream, std::string* error);
};

} // namespace zMedia

#endif // MEDIAFILTER2_CODEC_NVENC_ENCODER_H_
