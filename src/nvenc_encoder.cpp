/*
 * @file    nvenc_encoder.cpp
 * @brief   NVENC H.264 编码器实现（动态加载 + CUDA 设备指针输入）。
 */
#include "mediafilter2/codec/nvenc_encoder.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <unordered_map>

#if defined(MEDIAFILTER2_WITH_CUDA)
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <dlfcn.h>

#include "nvEncodeAPI.h"
#endif

namespace zMedia
{
namespace
{

#if defined(MEDIAFILTER2_WITH_CUDA)

double nowMs()
{
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

uint32_t align4(uint32_t value)
{
    return (value + 3u) & ~3u;
}

#endif // MEDIAFILTER2_WITH_CUDA

} // namespace

struct NvencEncoder::Impl
{
    Config config;

#if defined(MEDIAFILTER2_WITH_CUDA)
    struct RegInfo
    {
        NV_ENC_REGISTERED_PTR handle = nullptr;
        uint32_t pitch = 0;
        NvencBufferFormat format = NvencBufferFormat::Nv12;
        int resourceType = -1;
    };

    void* library = nullptr;
    NV_ENCODE_API_FUNCTION_LIST fn{};
    void* encoder = nullptr;
    CUcontext cudaContext = nullptr;
    bool ownsContext = false;
    NV_ENC_OUTPUT_PTR bitstream = nullptr;
    cudaStream_t stream = nullptr;

    void* h2dBuffer = nullptr;
    size_t h2dSize = 0;
    uint32_t h2dPitch = 0;

    std::unordered_map<void*, RegInfo> registrations;

    bool opened = false;

    uint64_t frames = 0;
    uint64_t bytes = 0;
    uint64_t keyframes = 0;
    double lastEncodeMs = 0.0;
    double totalEncodeMs = 0.0;

    std::string lastError;

    const char* statusName(NVENCSTATUS status) const
    {
        switch (status)
        {
        case NV_ENC_SUCCESS: return "NV_ENC_SUCCESS";
        case NV_ENC_ERR_NO_ENCODE_DEVICE: return "NV_ENC_ERR_NO_ENCODE_DEVICE";
        case NV_ENC_ERR_UNSUPPORTED_DEVICE: return "NV_ENC_ERR_UNSUPPORTED_DEVICE";
        case NV_ENC_ERR_INVALID_ENCODERDEVICE: return "NV_ENC_ERR_INVALID_ENCODERDEVICE";
        case NV_ENC_ERR_INVALID_DEVICE: return "NV_ENC_ERR_INVALID_DEVICE";
        case NV_ENC_ERR_DEVICE_NOT_EXIST: return "NV_ENC_ERR_DEVICE_NOT_EXIST";
        case NV_ENC_ERR_INVALID_PTR: return "NV_ENC_ERR_INVALID_PTR";
        case NV_ENC_ERR_INVALID_EVENT: return "NV_ENC_ERR_INVALID_EVENT";
        case NV_ENC_ERR_INVALID_PARAM: return "NV_ENC_ERR_INVALID_PARAM";
        case NV_ENC_ERR_INVALID_CALL: return "NV_ENC_ERR_INVALID_CALL";
        case NV_ENC_ERR_OUT_OF_MEMORY: return "NV_ENC_ERR_OUT_OF_MEMORY";
        case NV_ENC_ERR_ENCODER_NOT_INITIALIZED: return "NV_ENC_ERR_ENCODER_NOT_INITIALIZED";
        case NV_ENC_ERR_UNSUPPORTED_PARAM: return "NV_ENC_ERR_UNSUPPORTED_PARAM";
        case NV_ENC_ERR_GENERIC: return "NV_ENC_ERR_GENERIC";
        default: return "NV_ENC_ERR_UNKNOWN";
        }
    }

    std::string errorText(NVENCSTATUS status)
    {
        std::string text = statusName(status);
        if (fn.nvEncGetLastErrorString != nullptr && encoder != nullptr)
        {
            const char* detail = fn.nvEncGetLastErrorString(encoder);
            if (detail != nullptr && detail[0] != '\0')
                text += std::string(": ") + detail;
        }
        return text;
    }
#endif
};

NvencEncoder::NvencEncoder() : m_impl(new Impl())
{
}

NvencEncoder::~NvencEncoder()
{
    close();
}

bool NvencEncoder::isAvailable(std::string* error)
{
#if defined(MEDIAFILTER2_WITH_CUDA)
    int deviceCount = 0;
    const cudaError_t cudaStatus = cudaGetDeviceCount(&deviceCount);
    if (cudaStatus != cudaSuccess || deviceCount == 0)
    {
        if (error != nullptr)
            *error = std::string("no CUDA device: ") + cudaGetErrorString(cudaStatus);
        return false;
    }

    void* library = dlopen("libnvidia-encode.so.1", RTLD_NOW | RTLD_LOCAL);
    if (library == nullptr)
        library = dlopen("libnvidia-encode.so", RTLD_NOW | RTLD_LOCAL);
    if (library == nullptr)
    {
        if (error != nullptr)
            *error = "libnvidia-encode.so not found";
        return false;
    }

    void* symbol = dlsym(library, "NvEncodeAPICreateInstance");
    dlclose(library);
    if (symbol == nullptr)
    {
        if (error != nullptr)
            *error = "NvEncodeAPICreateInstance not found";
        return false;
    }
    if (error != nullptr)
        error->clear();
    return true;
#else
    if (error != nullptr)
        *error = "CUDA backend disabled at build time";
    return false;
#endif
}

bool NvencEncoder::open(const Config& config, std::string* error)
{
#if defined(MEDIAFILTER2_WITH_CUDA)
    close();

    Impl& impl = *m_impl;
    impl.config = config;

    if (config.width <= 0 || config.height <= 0 || config.fps <= 0)
    {
        if (error != nullptr)
            *error = "invalid encoder config (width/height/fps)";
        return false;
    }
    if ((config.width & 1) != 0 || (config.height & 1) != 0)
    {
        if (error != nullptr)
            *error = "NVENC requires even width/height";
        return false;
    }

    impl.library = dlopen("libnvidia-encode.so.1", RTLD_NOW | RTLD_LOCAL);
    if (impl.library == nullptr)
        impl.library = dlopen("libnvidia-encode.so", RTLD_NOW | RTLD_LOCAL);
    if (impl.library == nullptr)
    {
        if (error != nullptr)
            *error = "dlopen(libnvidia-encode) failed";
        return false;
    }

    using CreateInstanceFn = NVENCSTATUS (*)(NV_ENCODE_API_FUNCTION_LIST*);
    using GetMaxVersionFn = NVENCSTATUS (*)(uint32_t*);
    auto createInstance = reinterpret_cast<CreateInstanceFn>(
        dlsym(impl.library, "NvEncodeAPICreateInstance"));
    auto getMaxVersion = reinterpret_cast<GetMaxVersionFn>(
        dlsym(impl.library, "NvEncodeAPIGetMaxSupportedVersion"));
    if (createInstance == nullptr || getMaxVersion == nullptr)
    {
        if (error != nullptr)
            *error = "NVENC entry points not found";
        close();
        return false;
    }

    impl.fn = NV_ENCODE_API_FUNCTION_LIST{};
    impl.fn.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (createInstance(&impl.fn) != NV_ENC_SUCCESS)
    {
        if (error != nullptr)
            *error = "NvEncodeAPICreateInstance failed";
        close();
        return false;
    }

    // CUDA context：优先使用 runtime 的 primary context
    cudaFree(nullptr);
    CUcontext context = nullptr;
    if (cuCtxGetCurrent(&context) != CUDA_SUCCESS || context == nullptr)
    {
        CUdevice device = 0;
        if (cuDeviceGet(&device, 0) != CUDA_SUCCESS
            || cuCtxCreate(&context, nullptr, 0, device) != CUDA_SUCCESS)
        {
            if (error != nullptr)
                *error = "cannot create CUDA context";
            close();
            return false;
        }
        impl.ownsContext = true;
    }
    impl.cudaContext = context;

    uint32_t maxVersion = 0;
    getMaxVersion(&maxVersion);
    const uint32_t driverApi = ((maxVersion >> 4) & 0xFFu) | ((maxVersion & 0xFu) << 24);
    uint32_t apiVersion = NVENCAPI_VERSION;
    if (driverApi < apiVersion)
        apiVersion = driverApi;

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sessionParams{};
    sessionParams.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    sessionParams.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    sessionParams.device = context;
    sessionParams.apiVersion = apiVersion;
    NVENCSTATUS status = impl.fn.nvEncOpenEncodeSessionEx(&sessionParams, &impl.encoder);
    if (status != NV_ENC_SUCCESS)
    {
        if (error != nullptr)
            *error = impl.errorText(status);
        close();
        return false;
    }

    NV_ENC_PRESET_CONFIG presetConfig{};
    presetConfig.version = NV_ENC_PRESET_CONFIG_VER;
    presetConfig.presetCfg.version = NV_ENC_CONFIG_VER;
    status = impl.fn.nvEncGetEncodePresetConfigEx(
        impl.encoder, NV_ENC_CODEC_H264_GUID, NV_ENC_PRESET_P3_GUID,
        NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &presetConfig);
    if (status != NV_ENC_SUCCESS)
    {
        status = impl.fn.nvEncGetEncodePresetConfig(
            impl.encoder, NV_ENC_CODEC_H264_GUID, NV_ENC_PRESET_P3_GUID, &presetConfig);
    }
    if (status != NV_ENC_SUCCESS)
    {
        if (error != nullptr)
            *error = impl.errorText(status);
        close();
        return false;
    }

    NV_ENC_CONFIG encodeConfig = presetConfig.presetCfg;
    encodeConfig.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
    encodeConfig.gopLength = static_cast<uint32_t>(std::max(1, config.gopLength));
    encodeConfig.frameIntervalP = 1;

    int bitrateKbps = config.bitrateKbps;
    if (bitrateKbps <= 0)
    {
        const double bitsPerPixel = 0.05;
        bitrateKbps = static_cast<int>(
            std::max(500.0, static_cast<double>(config.width) * config.height
                                * config.fps * bitsPerPixel / 1000.0));
    }
    const uint32_t bitrate = static_cast<uint32_t>(bitrateKbps) * 1000u;

    encodeConfig.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    encodeConfig.rcParams.averageBitRate = bitrate;
    encodeConfig.rcParams.maxBitRate = bitrate;
    encodeConfig.rcParams.vbvBufferSize = std::max(1u, bitrate / static_cast<uint32_t>(config.fps));
    encodeConfig.rcParams.vbvInitialDelay = encodeConfig.rcParams.vbvBufferSize;

    encodeConfig.encodeCodecConfig.h264Config.idrPeriod =
        static_cast<uint32_t>(std::max(1, config.gopLength));
    encodeConfig.encodeCodecConfig.h264Config.repeatSPSPPS = 1;
    encodeConfig.encodeCodecConfig.h264Config.useBFramesAsRef = NV_ENC_BFRAME_REF_MODE_DISABLED;

    NV_ENC_CONFIG_H264_VUI_PARAMETERS& vui =
        encodeConfig.encodeCodecConfig.h264Config.h264VUIParameters;
    vui.videoSignalTypePresentFlag = 1;
    vui.videoFullRangeFlag = 0;
    vui.colourDescriptionPresentFlag = 1;
    vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
    vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
    vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
    vui.timingInfoPresentFlag = 1;
    vui.numUnitInTicks = 1;
    vui.timeScale = static_cast<uint32_t>(std::max(1, config.fps));

    NV_ENC_INITIALIZE_PARAMS initParams{};
    initParams.version = NV_ENC_INITIALIZE_PARAMS_VER;
    initParams.encodeGUID = NV_ENC_CODEC_H264_GUID;
    initParams.presetGUID = NV_ENC_PRESET_P3_GUID;
    initParams.encodeWidth = static_cast<uint32_t>(config.width);
    initParams.encodeHeight = static_cast<uint32_t>(config.height);
    initParams.darWidth = static_cast<uint32_t>(config.width);
    initParams.darHeight = static_cast<uint32_t>(config.height);
    initParams.frameRateNum = static_cast<uint32_t>(config.fps);
    initParams.frameRateDen = 1;
    initParams.enableEncodeAsync = 0;
    initParams.enablePTD = 1;
    initParams.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    initParams.encodeConfig = &encodeConfig;

    status = impl.fn.nvEncInitializeEncoder(impl.encoder, &initParams);
    if (status != NV_ENC_SUCCESS)
    {
        if (error != nullptr)
            *error = impl.errorText(status);
        close();
        return false;
    }

    NV_ENC_CREATE_BITSTREAM_BUFFER bitstreamParams{};
    bitstreamParams.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    status = impl.fn.nvEncCreateBitstreamBuffer(impl.encoder, &bitstreamParams);
    if (status != NV_ENC_SUCCESS)
    {
        if (error != nullptr)
            *error = impl.errorText(status);
        close();
        return false;
    }
    impl.bitstream = bitstreamParams.bitstreamBuffer;

    if (cudaStreamCreateWithFlags(&impl.stream, cudaStreamNonBlocking) != cudaSuccess)
    {
        if (error != nullptr)
            *error = "cudaStreamCreate failed";
        close();
        return false;
    }

    impl.opened = true;
    impl.lastError.clear();
    if (error != nullptr)
        error->clear();
    return true;
#else
    (void)config;
    if (error != nullptr)
        *error = "CUDA backend disabled at build time";
    return false;
#endif
}

void NvencEncoder::close()
{
#if defined(MEDIAFILTER2_WITH_CUDA)
    Impl& impl = *m_impl;

    if (impl.encoder != nullptr && impl.fn.nvEncUnregisterResource != nullptr)
    {
        for (auto& entry : impl.registrations)
        {
            if (entry.second.handle != nullptr)
                impl.fn.nvEncUnregisterResource(impl.encoder, entry.second.handle);
        }
    }
    impl.registrations.clear();

    if (impl.encoder != nullptr && impl.bitstream != nullptr
        && impl.fn.nvEncDestroyBitstreamBuffer != nullptr)
    {
        impl.fn.nvEncDestroyBitstreamBuffer(impl.encoder, impl.bitstream);
    }
    impl.bitstream = nullptr;

    if (impl.encoder != nullptr && impl.fn.nvEncDestroyEncoder != nullptr)
        impl.fn.nvEncDestroyEncoder(impl.encoder);
    impl.encoder = nullptr;

    if (impl.h2dBuffer != nullptr)
    {
        cudaFree(impl.h2dBuffer);
        impl.h2dBuffer = nullptr;
        impl.h2dSize = 0;
    }
    if (impl.stream != nullptr)
    {
        cudaStreamDestroy(impl.stream);
        impl.stream = nullptr;
    }
    if (impl.ownsContext && impl.cudaContext != nullptr)
    {
        cuCtxDestroy(impl.cudaContext);
    }
    impl.cudaContext = nullptr;
    impl.ownsContext = false;

    if (impl.library != nullptr)
    {
        dlclose(impl.library);
        impl.library = nullptr;
    }

    impl.opened = false;
#endif
}

bool NvencEncoder::isOpen() const
{
#if defined(MEDIAFILTER2_WITH_CUDA)
    return m_impl->opened;
#else
    return false;
#endif
}

bool NvencEncoder::encodeDeviceBuffer(void* devicePtr, uint32_t pitch, int width, int height,
                                      NvencBufferFormat format, int64_t pts, bool forceKeyframe,
                                      std::vector<uint8_t>& bitstream, std::string* error)
{
#if defined(MEDIAFILTER2_WITH_CUDA)
    return encodeResource(devicePtr, static_cast<int>(NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR),
                          pitch, width, height, format, pts, forceKeyframe, bitstream, error);
#else
    (void)devicePtr; (void)pitch; (void)width; (void)height; (void)format; (void)pts;
    (void)forceKeyframe; (void)bitstream;
    if (error != nullptr)
        *error = "CUDA backend disabled at build time";
    return false;
#endif
}

bool NvencEncoder::encodeCudaArray(void* cudaArray, uint32_t pitch, int width, int height,
                                   NvencBufferFormat format, int64_t pts, bool forceKeyframe,
                                   std::vector<uint8_t>& bitstream, std::string* error)
{
#if defined(MEDIAFILTER2_WITH_CUDA)
    return encodeResource(cudaArray, static_cast<int>(NV_ENC_INPUT_RESOURCE_TYPE_CUDAARRAY),
                          pitch, width, height, format, pts, forceKeyframe, bitstream, error);
#else
    (void)cudaArray; (void)pitch; (void)width; (void)height; (void)format; (void)pts;
    (void)forceKeyframe; (void)bitstream;
    if (error != nullptr)
        *error = "CUDA backend disabled at build time";
    return false;
#endif
}

bool NvencEncoder::encodeResource(void* resource, int resourceType, uint32_t pitch, int width,
                                  int height, NvencBufferFormat format, int64_t pts,
                                  bool forceKeyframe, std::vector<uint8_t>& bitstream,
                                  std::string* error)
{
#if defined(MEDIAFILTER2_WITH_CUDA)
    Impl& impl = *m_impl;
    if (!impl.opened || impl.encoder == nullptr)
    {
        if (error != nullptr)
            *error = "encoder not open";
        return false;
    }
    if (resource == nullptr || width != impl.config.width || height != impl.config.height)
    {
        if (error != nullptr)
            *error = "encoder input mismatch (open size vs frame size)";
        return false;
    }

    auto& info = impl.registrations[resource];
    if (info.handle == nullptr || info.pitch != pitch || info.format != format
        || info.resourceType != resourceType)
    {
        if (info.handle != nullptr)
            impl.fn.nvEncUnregisterResource(impl.encoder, info.handle);

        NV_ENC_REGISTER_RESOURCE registerParams{};
        registerParams.version = NV_ENC_REGISTER_RESOURCE_VER;
        registerParams.resourceType = static_cast<NV_ENC_INPUT_RESOURCE_TYPE>(resourceType);
        registerParams.width = static_cast<uint32_t>(width);
        registerParams.height = static_cast<uint32_t>(height);
        registerParams.pitch = pitch;
        registerParams.resourceToRegister = resource;
        registerParams.bufferFormat = (format == NvencBufferFormat::Nv12)
                                          ? NV_ENC_BUFFER_FORMAT_NV12
                                          : NV_ENC_BUFFER_FORMAT_ARGB;
        registerParams.bufferUsage = NV_ENC_INPUT_IMAGE;

        const NVENCSTATUS status = impl.fn.nvEncRegisterResource(impl.encoder, &registerParams);
        if (status != NV_ENC_SUCCESS)
        {
            if (error != nullptr)
                *error = impl.errorText(status);
            impl.registrations.erase(resource);
            return false;
        }

        info.handle = registerParams.registeredResource;
        info.pitch = pitch;
        info.format = format;
        info.resourceType = resourceType;
    }

    NV_ENC_MAP_INPUT_RESOURCE mapParams{};
    mapParams.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    mapParams.registeredResource = info.handle;
    NVENCSTATUS status = impl.fn.nvEncMapInputResource(impl.encoder, &mapParams);
    if (status != NV_ENC_SUCCESS)
    {
        if (error != nullptr)
            *error = impl.errorText(status);
        return false;
    }

    NV_ENC_PIC_PARAMS picParams{};
    picParams.version = NV_ENC_PIC_PARAMS_VER;
    picParams.inputWidth = static_cast<uint32_t>(width);
    picParams.inputHeight = static_cast<uint32_t>(height);
    picParams.inputPitch = pitch;
    picParams.inputBuffer = mapParams.mappedResource;
    picParams.bufferFmt = mapParams.mappedBufferFmt;
    picParams.outputBitstream = impl.bitstream;
    picParams.inputTimeStamp = static_cast<uint64_t>(pts);
    picParams.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    picParams.encodePicFlags = forceKeyframe ? NV_ENC_PIC_FLAG_FORCEIDR : 0;

    const double startMs = nowMs();
    status = impl.fn.nvEncEncodePicture(impl.encoder, &picParams);

    bool ok = false;
    if (status != NV_ENC_SUCCESS)
    {
        if (error != nullptr)
            *error = impl.errorText(status);
    }
    else
    {
        NV_ENC_LOCK_BITSTREAM lockParams{};
        lockParams.version = NV_ENC_LOCK_BITSTREAM_VER;
        lockParams.outputBitstream = impl.bitstream;
        lockParams.doNotWait = 0;
        status = impl.fn.nvEncLockBitstream(impl.encoder, &lockParams);
        if (status != NV_ENC_SUCCESS)
        {
            if (error != nullptr)
                *error = impl.errorText(status);
        }
        else
        {
            const auto* data = static_cast<const uint8_t*>(lockParams.bitstreamBufferPtr);
            const size_t size = lockParams.bitstreamSizeInBytes;
            bitstream.assign(data, data + size);

            impl.fn.nvEncUnlockBitstream(impl.encoder, impl.bitstream);

            // 统一成 4 字节 Annex-B 起始码
            const bool hasStartCode = bitstream.size() >= 4
                                      && ((bitstream[0] == 0 && bitstream[1] == 0
                                           && bitstream[2] == 1)
                                          || (bitstream[0] == 0 && bitstream[1] == 0
                                              && bitstream[2] == 0 && bitstream[3] == 1));
            if (!hasStartCode)
                bitstream.insert(bitstream.begin(), {0, 0, 0, 1});

            ok = true;
        }
    }

    impl.fn.nvEncUnmapInputResource(impl.encoder, mapParams.mappedResource);

    if (ok)
    {
        const double elapsed = nowMs() - startMs;
        impl.lastEncodeMs = elapsed;
        impl.totalEncodeMs += elapsed;
        impl.frames += 1;
        impl.bytes += bitstream.size();
        if (forceKeyframe)
            impl.keyframes += 1;
        if (error != nullptr)
            error->clear();
    }
    return ok;
#else
    (void)resource; (void)resourceType; (void)pitch; (void)width; (void)height;
    (void)format; (void)pts; (void)forceKeyframe; (void)bitstream;
    if (error != nullptr)
        *error = "CUDA backend disabled at build time";
    return false;
#endif
}

bool NvencEncoder::encodeHostNv12(const uint8_t* data, int pitch, int width, int height,
                                  int64_t pts, bool forceKeyframe, std::vector<uint8_t>& bitstream,
                                  std::string* error)
{
#if defined(MEDIAFILTER2_WITH_CUDA)
    Impl& impl = *m_impl;
    if (!impl.opened)
    {
        if (error != nullptr)
            *error = "encoder not open";
        return false;
    }
    if (data == nullptr || pitch < width || width <= 0 || height <= 0 || (height & 1) != 0)
    {
        if (error != nullptr)
            *error = "invalid host NV12 frame";
        return false;
    }

    const uint32_t dstPitch = align4(static_cast<uint32_t>(width));
    const size_t needed = static_cast<size_t>(dstPitch) * height * 3 / 2;
    if (impl.h2dBuffer == nullptr || impl.h2dSize < needed || impl.h2dPitch != dstPitch)
    {
        if (impl.h2dBuffer != nullptr)
        {
            cudaFree(impl.h2dBuffer);
            impl.h2dBuffer = nullptr;
        }
        if (cudaMalloc(&impl.h2dBuffer, needed) != cudaSuccess)
        {
            if (error != nullptr)
                *error = "cudaMalloc for NV12 upload failed";
            return false;
        }
        impl.h2dSize = needed;
        impl.h2dPitch = dstPitch;
    }

    const uint8_t* chroma = data + static_cast<size_t>(pitch) * height;
    cudaMemcpy2DAsync(impl.h2dBuffer, dstPitch, data, static_cast<size_t>(pitch),
                      static_cast<size_t>(width), static_cast<size_t>(height),
                      cudaMemcpyHostToDevice, impl.stream);
    cudaMemcpy2DAsync(static_cast<uint8_t*>(impl.h2dBuffer) + static_cast<size_t>(dstPitch) * height,
                      dstPitch, chroma, static_cast<size_t>(pitch),
                      static_cast<size_t>(width), static_cast<size_t>(height / 2),
                      cudaMemcpyHostToDevice, impl.stream);
    if (cudaStreamSynchronize(impl.stream) != cudaSuccess)
    {
        if (error != nullptr)
            *error = "cudaMemcpy (NV12 upload) failed";
        return false;
    }

    return encodeDeviceBuffer(impl.h2dBuffer, dstPitch, width, height, NvencBufferFormat::Nv12,
                              pts, forceKeyframe, bitstream, error);
#else
    (void)data; (void)pitch; (void)width; (void)height; (void)pts; (void)forceKeyframe;
    (void)bitstream;
    if (error != nullptr)
        *error = "CUDA backend disabled at build time";
    return false;
#endif
}

const NvencEncoder::Config& NvencEncoder::config() const
{
    return m_impl->config;
}

NvencEncoder::Stats NvencEncoder::stats() const
{
    Stats stats;
#if defined(MEDIAFILTER2_WITH_CUDA)
    stats.frames = m_impl->frames;
    stats.bytes = m_impl->bytes;
    stats.lastEncodeMs = m_impl->lastEncodeMs;
    stats.totalEncodeMs = m_impl->totalEncodeMs;
    stats.keyframes = m_impl->keyframes;
#endif
    return stats;
}

int NvencEncoder::width() const
{
    return m_impl->config.width;
}

int NvencEncoder::height() const
{
    return m_impl->config.height;
}

} // namespace zMedia
