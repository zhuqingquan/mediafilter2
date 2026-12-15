/*
 * @file    mediafilter2.h
 * @brief   便捷汇总头文件：包含数据层与 Filter 层的全部公开接口。
 */
#pragma once
#ifndef MEDIAFILTER2_MEDIAFILTER2_H_
#define MEDIAFILTER2_MEDIAFILTER2_H_

#include "mediafilter2/avcommon/audio_format.h"
#include "mediafilter2/avcommon/fourcc.h"
#include "mediafilter2/avcommon/frame_metadata.h"
#include "mediafilter2/avcommon/mem_buffer.h"
#include "mediafilter2/avcommon/memory_allocator.h"
#include "mediafilter2/avcommon/video_format.h"

#include "mediafilter2/buffer/async_frame_buffer.h"
#include "mediafilter2/capture/capture_exclusion.h"
#include "mediafilter2/buffer/buffer_pool.h"
#include "mediafilter2/buffer/gl_texture_surface.h"
#include "mediafilter2/buffer/media_buffer.h"
#include "mediafilter2/buffer/nvbuf_surface.h"
#include "mediafilter2/buffer/surface.h"
#include "mediafilter2/buffer/texture_ref.h"

#if defined(MEDIAFILTER2_WITH_CUDA)
#include "mediafilter2/buffer/cuda_surface.h"
#endif

#include "mediafilter2/demux/avi_demuxer.h"
#include "mediafilter2/demux/media_demuxer.h"
#include "mediafilter2/demux/media_splitter.h"
#include "mediafilter2/demux/mov_demuxer.h"
#include "mediafilter2/demux/mp4_demuxer.h"
#include "mediafilter2/demux/mp4_splitter.h"

#include "mediafilter2/frame/audio_data.h"
#include "mediafilter2/frame/codec_data.h"
#include "mediafilter2/frame/frame_clone.h"
#include "mediafilter2/frame/media_data.h"
#include "mediafilter2/frame/pcm_data.h"
#include "mediafilter2/frame/picture_raw.h"
#include "mediafilter2/frame/video_data.h"

#include "mediafilter2/filter/filter_result.h"
#include "mediafilter2/filter/mediafilter.h"
#include "mediafilter2/filter/mediafilter_chain.h"
#include "mediafilter2/filter/passthrough_filter.h"

#include "mediafilter2/graph/filter_registry.h"
#include "mediafilter2/graph/json.h"
#include "mediafilter2/graph/media_kind.h"
#include "mediafilter2/graph/clock.h"
#include "mediafilter2/graph/executor.h"
#include "mediafilter2/graph/mediafilter_graph.h"
#include "mediafilter2/graph/runtime_policy.h"

#include "mediafilter2/filters/audio_gain_filter.h"
#include "mediafilter2/filters/async_video_source_filter.h"
#include "mediafilter2/filters/nvenc_filter.h"
#include "mediafilter2/filters/screen_capture_filter.h"
#include "mediafilter2/filters/video_display_filter.h"
#include "mediafilter2/filters/audio_source_filter.h"
#include "mediafilter2/filters/video_flip_filter.h"
#include "mediafilter2/filters/video_source_filter.h"

#endif // MEDIAFILTER2_MEDIAFILTER2_H_
