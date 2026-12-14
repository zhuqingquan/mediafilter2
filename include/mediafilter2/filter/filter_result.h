/*
 * @file    filter_result.h
 * @brief   Filter 接口的返回码。
 *
 *          参考 media_filter 中的 MF_ERROR_CODE：
 *          MFERR_SUCCESS / MFERR_BUSY，其中 MF_ERR_BUSY 保持为 -100，
 *          语义同样是「队列已满，请上游降低推送速度（背压）」。
 */
#pragma once
#ifndef MEDIAFILTER2_FILTER_FILTER_RESULT_H_
#define MEDIAFILTER2_FILTER_FILTER_RESULT_H_

namespace zMedia
{

enum FilterResult : int
{
    MF_SUCCESS        = 0,
    MF_ERR_UNKNOWN    = -1,
    MF_ERR_INVALID_ARG = -2,
    MF_ERR_UNSUPPORTED = -3,
    MF_ERR_EMPTY      = -4,    ///< 没有可处理/可获取的数据
    MF_ERR_BUSY       = -100,  ///< 队列已满（背压）
};

/// 节点队列后端
enum class QueueBackend
{
    Auto = -1,  ///< Graph 自动选择：单输入 SPSC/Latest，多输入 Mutex
    Mutex = 0,  ///< 默认，兼容任意多生产者/多消费者
    Spsc,       ///< 有界 SPSC RingBuffer；要求配置为单生产者/单消费者
    Latest,     ///< 单槽最新值（LatestSlot）；覆盖旧帧，用于直播 drop-oldest
    Mpmc,       ///< 有界 MPMC RingBuffer；支持多生产者/多消费者
};

/// 输入/输出队列满时的处理策略
enum class QueuePolicy
{
    Block = 0,     ///< 返回 MF_ERR_BUSY，由上游降速
    DropOldest,    ///< 丢弃队列最旧帧，接纳新帧
    DropNewest,    ///< 丢弃新帧（计数并返回成功，避免上游阻塞）
};

inline const char* filterResultString(int code)
{
    switch (code)
    {
    case MF_SUCCESS:         return "success";
    case MF_ERR_UNKNOWN:     return "unknown error";
    case MF_ERR_INVALID_ARG: return "invalid argument";
    case MF_ERR_UNSUPPORTED: return "unsupported";
    case MF_ERR_EMPTY:       return "empty";
    case MF_ERR_BUSY:        return "busy";
    default:                 return "unrecognized result";
    }
}

} // namespace zMedia

#endif // MEDIAFILTER2_FILTER_FILTER_RESULT_H_
