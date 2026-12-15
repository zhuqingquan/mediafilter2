/*
 * @file    media_demuxer.cpp
 * @brief   MP4 / MOV / AVI 自动识别与分发。
 */
#include "mediafilter2/demux/media_demuxer.h"

#include <cstring>
#include <fstream>
#include <memory>
#include <utility>

#include "mediafilter2/demux/avi_demuxer.h"
#include "mediafilter2/demux/mp4_demuxer.h"

namespace zMedia
{
namespace
{

bool looksLikeAvi(const std::string& path)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
        return false;
    char header[12] = {};
    stream.read(header, sizeof(header));
    if (stream.gcount() < 12)
        return false;
    return std::memcmp(header, "RIFF", 4) == 0
        && std::memcmp(header + 8, "AVI ", 4) == 0;
}

bool looksLikeMov(const std::string& path)
{
    // 先看 ftyp major brand；没有 ftyp 时按扩展名回退。
    std::ifstream stream(path, std::ios::binary);
    if (stream)
    {
        char header[12] = {};
        stream.read(header, sizeof(header));
        if (stream.gcount() == 12 && std::memcmp(header + 4, "ftyp", 4) == 0
            && std::memcmp(header + 8, "qt  ", 4) == 0)
        {
            return true;
        }
    }

    const size_t slash = path.find_last_of("/\\");
    const std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    const size_t dot = name.find_last_of('.');
    if (dot == std::string::npos)
        return false;
    std::string extension = name.substr(dot + 1);
    for (char& c : extension)
    {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return extension == "mov" || extension == "qt";
}

} // namespace

struct MediaDemuxer::Impl
{
    std::string path;
    uint64_t fileSize = 0;
    DemuxFormat format = DemuxFormat::Unknown;
    std::vector<DemuxTrackInfo> tracks;
    std::unique_ptr<Mp4Demuxer> iso;
    std::unique_ptr<AviDemuxer> avi;

    ~Impl() { close(); }

    void close()
    {
        iso.reset();
        avi.reset();
        tracks.clear();
        format = DemuxFormat::Unknown;
        path.clear();
        fileSize = 0;
    }

    bool isOpen() const { return iso != nullptr || avi != nullptr; }

    bool open(const std::string& filePath, std::string* errorOut)
    {
        close();
        std::string error;
        if (looksLikeAvi(filePath))
        {
            auto demuxer = std::make_unique<AviDemuxer>();
            if (!demuxer->open(filePath, &error))
            {
                if (errorOut != nullptr)
                    *errorOut = error;
                return false;
            }
            fileSize = demuxer->fileSize();
            tracks = demuxer->tracks();
            avi = std::move(demuxer);
            format = DemuxFormat::Avi;
            path = filePath;
            if (errorOut != nullptr)
                errorOut->clear();
            return true;
        }

        auto demuxer = std::make_unique<Mp4Demuxer>();
        if (!demuxer->open(filePath, &error))
        {
            if (errorOut != nullptr)
                *errorOut = error;
            return false;
        }
        fileSize = demuxer->fileSize();
        tracks = demuxer->tracks();
        iso = std::move(demuxer);
        format = looksLikeMov(filePath) ? DemuxFormat::Mov : DemuxFormat::Mp4;
        path = filePath;
        if (errorOut != nullptr)
            errorOut->clear();
        return true;
    }

    DemuxReadStatus readNextPacket(DemuxPacket& packet, std::string* error)
    {
        if (iso != nullptr)
            return iso->readNextPacket(packet, error);
        if (avi != nullptr)
            return avi->readNextPacket(packet, error);
        if (error != nullptr)
            *error = "MediaDemuxer 尚未打开";
        return DemuxReadStatus::Error;
    }

    void rewind()
    {
        if (iso != nullptr)
            iso->rewind();
        if (avi != nullptr)
            avi->rewind();
    }

    DemuxStatistics statistics() const
    {
        if (iso != nullptr)
            return iso->statistics();
        if (avi != nullptr)
            return avi->statistics();
        return DemuxStatistics{};
    }

    void resetStatistics()
    {
        if (iso != nullptr)
            iso->resetStatistics();
        if (avi != nullptr)
            avi->resetStatistics();
    }
};

MediaDemuxer::MediaDemuxer() : m_impl(new Impl()) {}

MediaDemuxer::~MediaDemuxer() = default;

MediaDemuxer::MediaDemuxer(MediaDemuxer&&) noexcept = default;

MediaDemuxer& MediaDemuxer::operator=(MediaDemuxer&&) noexcept = default;

bool MediaDemuxer::open(const std::string& path, std::string* error)
{
    try
    {
        return m_impl->open(path, error);
    }
    catch (const std::exception& e)
    {
        close();
        if (error != nullptr)
            *error = path + ": " + e.what();
        return false;
    }
    catch (...)
    {
        close();
        if (error != nullptr)
            *error = path + ": 未知异常";
        return false;
    }
}

void MediaDemuxer::close()
{
    m_impl->close();
}

bool MediaDemuxer::isOpen() const
{
    return m_impl->isOpen();
}

const std::string& MediaDemuxer::path() const
{
    return m_impl->path;
}

uint64_t MediaDemuxer::fileSize() const
{
    return m_impl->fileSize;
}

DemuxFormat MediaDemuxer::format() const
{
    return m_impl->format;
}

const std::vector<DemuxTrackInfo>& MediaDemuxer::tracks() const
{
    return m_impl->tracks;
}

DemuxReadStatus MediaDemuxer::readNextPacket(DemuxPacket& packet, std::string* error)
{
    return m_impl->readNextPacket(packet, error);
}

void MediaDemuxer::rewind()
{
    m_impl->rewind();
}

MediaDemuxer::Statistics MediaDemuxer::statistics() const
{
    return m_impl->statistics();
}

void MediaDemuxer::resetStatistics()
{
    m_impl->resetStatistics();
}

} // namespace zMedia
