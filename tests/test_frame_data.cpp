/*
 * @file    test_frame_data.cpp
 * @brief   基础数据结构单元测试：MemBuf / 格式描述 / PictureRaw / PcmData / 元数据。
 */
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "test_harness.h"

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;

TEST_CASE(mem_buffer_malloc_and_payload)
{
    MemBuf buffer;
    CHECK(buffer.empty());

    CHECK_EQ(buffer.malloc(100), size_t(100));
    CHECK(!buffer.empty());
    CHECK_EQ(buffer.length(), size_t(100));
    CHECK(buffer.capacity() >= 100);
    CHECK_EQ(buffer.payloadSize(), size_t(0));

    // 已持有内存时不允许再次申请
    CHECK_EQ(buffer.malloc(10), size_t(0));

    CHECK(buffer.setPayloadOffset(4));
    CHECK(buffer.setPayloadSize(10));
    CHECK_EQ(buffer.payload(), buffer.data() + 4);
    CHECK_EQ(buffer.payloadSize(), size_t(10));

    CHECK(!buffer.setPayloadSize(1000));  // 越界
    CHECK_EQ(buffer.payloadSize(), size_t(10));

    CHECK_EQ(buffer.free(), size_t(100));
    CHECK(buffer.empty());
}

TEST_CASE(mem_buffer_attach_is_not_owned)
{
    std::vector<uint8_t> storage(64, 0xAB);
    MemBuf buffer;
    CHECK(buffer.attachData(storage.data(), storage.size()));
    CHECK_EQ(buffer.data(), storage.data());
    CHECK_EQ(buffer.length(), storage.size());
    CHECK_EQ(buffer.payloadSize(), storage.size());

    buffer.free();  // 仅解绑，不释放外部内存
    CHECK(buffer.empty());
    CHECK_EQ(storage[0], uint8_t(0xAB));
}

TEST_CASE(mem_buffer_move)
{
    MemBuf source;
    CHECK_EQ(source.malloc(32), size_t(32));
    uint8_t* raw = source.data();
    CHECK(raw != nullptr);

    MemBuf target(std::move(source));
    CHECK(source.empty());
    CHECK_EQ(target.data(), raw);
    CHECK_EQ(target.length(), size_t(32));
}

TEST_CASE(picture_format_strides_and_size)
{
    PICTURE_FORMAT i420(64, 48, PIXFMT_E_I420);
    CHECK(i420.isValid());
    CHECK_EQ(i420.y_stride, 64);
    CHECK_EQ(i420.u_stride, 32);
    CHECK_EQ(i420.v_stride, 32);
    CHECK_EQ(i420.planeCount(), 3);
    CHECK_EQ(GetPictureSize(i420), size_t(64 * 48 + 32 * 24 + 32 * 24));

    // 宽不是 16 的倍数时做 16 字节对齐
    PICTURE_FORMAT odd(20, 10, PIXFMT_E_I420);
    CHECK_EQ(odd.y_stride, 32);
    CHECK_EQ(odd.u_stride, 16);

    PICTURE_FORMAT nv12(64, 48, PIXFMT_E_NV12);
    CHECK_EQ(nv12.planeCount(), 2);
    CHECK_EQ(nv12.u_stride, 64);  // UV 交错，一行 UV 占 64 字节
    CHECK_EQ(GetPictureSize(nv12), size_t(64 * 48 + 64 * 24));

    PICTURE_FORMAT rgb24(3, 2, PIXFMT_E_RGB24);
    CHECK(rgb24.isValid());
    CHECK_EQ(rgb24.y_stride, 16);
    CHECK(rgb24.hasPadding());
    CHECK_EQ(rgb24.planeCount(), 1);

    PICTURE_FORMAT invalid(0, 0, PIXFMT_E_I420);
    CHECK(!invalid.isValid());
    CHECK_EQ(GetPictureSize(invalid), size_t(0));
}

TEST_CASE(picture_raw_planes)
{
    PICTURE_FORMAT format(16, 8, PIXFMT_E_I420);

    PictureRaw picture;
    CHECK(!picture.isValid());
    CHECK(picture.allocData(format));
    CHECK(picture.isValid());
    CHECK_EQ(picture.planeCount(), 3);
    CHECK_EQ(picture.size(), GetPictureSize(format));

    PictureRaw::PlaneInfo info;
    CHECK(picture.planeInfo(0, info));
    CHECK_EQ(info.stride, 16);
    CHECK_EQ(info.width, 16);
    CHECK_EQ(info.height, 8);

    CHECK(picture.planeInfo(1, info));
    CHECK_EQ(info.width, 8);
    CHECK_EQ(info.height, 4);
    CHECK_EQ(info.stride, 16);  // chroma 宽 8 按 16 字节对齐

    CHECK(picture.planeInfo(2, info));
    CHECK_EQ(info.width, 8);

    CHECK(!picture.planeInfo(3, info));

    CHECK_EQ(picture.u(), picture.planeData(1));
    CHECK_EQ(picture.v(), picture.planeData(2));
    CHECK_EQ(picture.y(), picture.planeData(0));
    CHECK(picture.uv() == nullptr);
    CHECK(picture.rgb() == nullptr);

    std::memset(picture.data(), 7, picture.size());
    CHECK_EQ(int(picture.y()[0]), 7);
    CHECK_EQ(int(picture.u()[0]), 7);

    picture.setTimestamp(12345);
    CHECK_EQ(picture.timestamp(), int64_t(12345));

    picture.freeData();
    CHECK(!picture.isValid());
}

TEST_CASE(picture_raw_nv12_planes)
{
    PICTURE_FORMAT format(16, 8, PIXFMT_E_NV12);
    PictureRaw picture;
    CHECK(picture.allocData(format));
    CHECK_EQ(picture.planeCount(), 2);

    PictureRaw::PlaneInfo info;
    CHECK(picture.planeInfo(1, info));
    CHECK_EQ(info.width, 8);    // 8 个 UV 对
    CHECK_EQ(info.height, 4);
    CHECK_EQ(info.stride, 16);  // 一行 16 字节
    CHECK_EQ(picture.uv(), picture.planeData(1));
    CHECK(picture.u() == nullptr);
}

TEST_CASE(pcm_data_samples)
{
    PcmData pcm(2, 48000, PCM_FMT_S16);
    CHECK(pcm.format().isValid());
    CHECK_EQ(pcm.bytesPerSample(), 2);
    CHECK_EQ(pcm.bytesPerFrame(), 4);

    CHECK_EQ(pcm.malloc_samplecount(480), size_t(480 * 2 * 2));
    CHECK_EQ(pcm.capacity(), size_t(480 * 2 * 2));
    CHECK(pcm.empty());
    CHECK_EQ(pcm.freeSize(), pcm.capacity());

    std::vector<int16_t> samples(480 * 2, 1000);
    const size_t written = pcm.appendData(
        reinterpret_cast<const uint8_t*>(samples.data()), samples.size() * sizeof(int16_t));
    CHECK_EQ(written, samples.size() * sizeof(int16_t));

    CHECK_EQ(pcm.size(), size_t(480 * 4));
    CHECK_EQ(pcm.sampleCount(), uint32_t(960));
    CHECK_EQ(pcm.sampleCountPerChannel(), uint32_t(480));
    CHECK_EQ(pcm.timeCount(), 10);
    CHECK(!pcm.isSilence());
    CHECK(pcm.full());

    pcm.clear();
    CHECK(pcm.empty());
    CHECK(pcm.isSilence());
}

TEST_CASE(pcm_data_malloc_timecount)
{
    PcmData pcm(1, 16000, PCM_FMT_S16);
    CHECK_EQ(pcm.malloc_timecount(20), size_t(16000 * 20 / 1000 * 2));
    CHECK_EQ(pcm.capacity(), size_t(640));

    PcmData invalid(0, 0, PCM_FMT_NONE);
    CHECK_EQ(invalid.malloc_timecount(20), size_t(0));
}

TEST_CASE(frame_metadata_basic)
{
    FrameMetaData meta;
    CHECK(meta.empty());
    meta.set("sequence", "42");
    meta.set("camera", "front");
    CHECK_EQ(meta.get("sequence"), std::string("42"));
    CHECK_EQ(meta.get("missing"), std::string(""));
    CHECK_EQ(meta.all().size(), size_t(2));
    CHECK(!meta.empty());

    FrameMetaData other;
    other.set("sequence", "43");
    other.set("scene", "indoor");
    meta.set(other);
    CHECK_EQ(meta.get("sequence"), std::string("43"));
    CHECK_EQ(meta.get("scene"), std::string("indoor"));
    CHECK_EQ(meta.all().size(), size_t(3));
}

TEST_CASE(frame_metadata_holder)
{
    PictureRaw picture;
    CHECK(!picture.hasMetaData());
    picture.setMetaData("nal_type", "5");
    CHECK(picture.hasMetaData());
    CHECK_EQ(picture.getMetaData("nal_type"), std::string("5"));
    CHECK_EQ(picture.getMetaData("missing"), std::string(""));

    auto meta = std::make_shared<FrameMetaData>();
    meta->set("hdr", "1");
    picture.setMetaData(meta);
    CHECK_EQ(picture.getMetaData("hdr"), std::string("1"));
    CHECK_EQ(picture.getMetaData("nal_type"), std::string("5"));
}

TEST_CASE(video_data_wraps_codec_and_raw)
{
    auto picture = std::make_shared<PictureRaw>();
    CHECK(picture->allocData(PICTURE_FORMAT(16, 16, PIXFMT_E_I420)));

    auto video = std::make_shared<VideoData>(picture);
    CHECK(video->hasRawData());
    CHECK(!video->hasCodecData());
    CHECK_EQ(video->getRawData().get(), picture.get());

    auto codec = std::make_shared<PictureCodec>(FOURCC_H264, Frame_IDR, size_t(32));
    video->setCodecData(codec);
    CHECK(video->hasCodecData());
    CHECK_EQ(video->getCodecData()->getFrameType(), uint32_t(FOURCC_H264));
    CHECK_EQ(video->getCodecData()->getSubtype(), uint32_t(Frame_IDR));

    int extra = 0;
    CHECK(video->setExtraData(1, &extra));
    CHECK_EQ(video->getExtraData(1), static_cast<void*>(&extra));
    CHECK(video->getExtraData(2) == nullptr);
}

TEST_CASE(pixfmt_fourcc_roundtrip)
{
    CHECK_EQ(PixfmtToFOURCC(PIXFMT_E_I420), int32_t(FOURCC_I420));
    CHECK_EQ(PixfmtToFOURCC(PIXFMT_E_NV12), int32_t(FOURCC_NV12));
    CHECK_EQ(FOURCCToPixfmt(FOURCC_I420), PIXFMT_E_I420);
    CHECK_EQ(FOURCCToPixfmt(FOURCC_IYUV), PIXFMT_E_I420);
    CHECK_EQ(FOURCCToPixfmt(FOURCC_YV12), PIXFMT_E_YV12);
    CHECK_EQ(FOURCCToPixfmt(0x12345678), PIXFMT_E_NONE);
}
