#include "tscore/TsReader.h"

#include <algorithm>
#include <cstring>
#include <filesystem>

namespace tse {

namespace {

constexpr std::size_t kBuffer = 2 * 1024 * 1024;

std::filesystem::path toPath(const std::string &utf8)
{
    return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
}

bool seekFile(std::FILE *f, std::uint64_t offset)
{
#ifdef _WIN32
    return _fseeki64(f, static_cast<long long>(offset), SEEK_SET) == 0;
#else
    return fseeko(f, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
}

} // namespace

std::FILE *openFile(const std::string &path, const char *mode)
{
#ifdef _WIN32
    return _wfopen(toPath(path).c_str(), std::wstring(mode, mode + std::strlen(mode)).c_str());
#else
    return std::fopen(path.c_str(), mode);
#endif
}

std::uint64_t fileSize(const std::string &path)
{
    std::error_code ec;
    auto n = std::filesystem::file_size(toPath(path), ec);
    return ec ? 0 : static_cast<std::uint64_t>(n);
}

TsReader::~TsReader() { close(); }

void TsReader::close()
{
    if (m_file)
        std::fclose(m_file);
    m_file = nullptr;
}

bool TsReader::openHandle(const std::string &path, std::string &error)
{
    close();
    std::error_code ec;
    if (std::filesystem::is_directory(toPath(path), ec) || !(m_file = openFile(path, "rb"))) {
        error = "Cannot open " + path;
        return false;
    }
    std::setvbuf(m_file, nullptr, _IONBF, 0); // has its own buffer
    m_fileSize = fileSize(path);
    m_buffer.resize(kBuffer);
    m_pos = m_end = 0;
    m_bufferOffset = 0;
    m_packet = m_skipped = 0;
    m_eof = m_failed = false;
    m_runs.clear();
    return true;
}

bool TsReader::open(const std::string &path, std::string &error)
{
    if (!openHandle(path, error))
        return false;
    m_recordRuns = true;
    if (!detect()) {
        error = path + " is not an MPEG transport stream";
        close();
        return false;
    }
    return true;
}

bool TsReader::open(const std::string &path, int packetSize, const std::vector<SyncRun> &runs, std::string &error)
{
    if (!openHandle(path, error))
        return false;
    m_recordRuns = false;
    m_size = packetSize;
    m_runs = runs;
    if (runs.empty() || !seek(0)) {
        error = "Cannot read " + path;
        close();
        return false;
    }
    return true;
}

// Makes at least 'need' bytes available at m_pos, less only at the end of the file
bool TsReader::fill(std::size_t need)
{
    if (m_end - m_pos >= need)
        return true;
    if (m_eof)
        return false;
    std::memmove(m_buffer.data(), m_buffer.data() + m_pos, m_end - m_pos);
    m_bufferOffset += m_pos;
    m_end -= m_pos;
    m_pos = 0;
    while (m_end < need && !m_eof) {
        std::size_t n = std::fread(m_buffer.data() + m_end, 1, m_buffer.size() - m_end, m_file);
        m_end += n;
        if (n == 0) {
            m_eof = true;
            m_failed = std::ferror(m_file) != 0;
        }
    }
    return m_end - m_pos >= need;
}

bool TsReader::detect()
{
    fill(kBuffer / 2);
    const std::size_t limit = std::min<std::size_t>(m_end, 256 * 1024);
    // The size with the longest unbroken row of sync bytes wins; the earliest start among equals
    std::size_t bestStart = 0;
    int bestSize = 0;
    std::size_t bestCount = 0;
    for (int size : {188, 192, 204}) {
        for (std::size_t start = 0; start < limit; ++start) {
            if (m_buffer[start] != 0x47)
                continue;
            std::size_t count = 0;
            // adaptation_field_control 0 does not exist
            for (std::size_t i = start; i + 4 <= m_end && count < 64 && m_buffer[i] == 0x47 && (m_buffer[i + 3] & 0x30); i += static_cast<std::size_t>(size))
                ++count;
            if (count > bestCount) {
                bestCount = count;
                bestStart = start;
                bestSize = size;
            }
            if (count >= 64)
                break;
        }
    }
    // Short files may have only a few packets
    if (bestCount < 5 && !(bestCount >= 1 && bestStart == 0 && m_end <= bestCount * static_cast<std::size_t>(bestSize)))
        return false;
    m_size = bestSize;
    m_pos = bestStart;
    m_skipped = bestStart > 4 ? bestStart : 0;
    m_runs.push_back({0, bestStart});
    return true;
}

// Moves to the next place where at least three packets follow each other
bool TsReader::resync()
{
    const std::size_t size = static_cast<std::size_t>(m_size);
    std::uint64_t from = m_bufferOffset + m_pos;
    while (true) {
        fill(4 * size);
        if (m_end - m_pos < static_cast<std::size_t>(kPacketSize))
            return false;
        const void *hit = std::memchr(m_buffer.data() + m_pos, 0x47, m_end - m_pos);
        if (!hit) {
            m_pos = m_end;
            continue;
        }
        m_pos = static_cast<std::size_t>(static_cast<const std::uint8_t *>(hit) - m_buffer.data());
        fill(3 * size);
        if (m_end - m_pos < static_cast<std::size_t>(kPacketSize))
            return false;
        bool good = true;
        for (std::size_t k = 1; k < 3 && good; ++k)
            good = m_pos + k * size >= m_end || m_buffer[m_pos + k * size] == 0x47;
        if (good) {
            std::uint64_t at = m_bufferOffset + m_pos;
            m_skipped += at - from;
            if (m_recordRuns)
                m_runs.push_back({m_packet, at});
            return true;
        }
        ++m_pos;
    }
}

const std::uint8_t *TsReader::next()
{
    if (!m_file)
        return nullptr;
    const std::size_t step = static_cast<std::size_t>(m_size);
    fill(step); // the last packet of a file may lack the bytes between the packets
    if (m_end - m_pos < static_cast<std::size_t>(kPacketSize))
        return nullptr;
    if (m_buffer[m_pos] != 0x47) {
        if (!resync())
            return nullptr;
        fill(step);
    }
    // The data stays in place until the next call: fill() moves only then
    const std::uint8_t *p = m_buffer.data() + m_pos;
    ++m_packet;
    if (m_end - m_pos >= step)
        m_pos += step;
    else
        m_pos = m_end;
    return p;
}

bool TsReader::jump(std::uint64_t offset)
{
    if (offset >= m_bufferOffset && offset <= m_bufferOffset + m_end) {
        m_pos = static_cast<std::size_t>(offset - m_bufferOffset);
        return true;
    }
    if (!seekFile(m_file, offset))
        return false;
    std::clearerr(m_file);
    m_bufferOffset = offset;
    m_pos = m_end = 0;
    m_eof = false;
    return true;
}

bool TsReader::seek(std::uint64_t packet)
{
    if (!m_file || m_runs.empty())
        return false;
    auto run = std::upper_bound(m_runs.begin(), m_runs.end(), packet, [](std::uint64_t v, const SyncRun &r) { return v < r.packet; });
    --run;
    if (!jump(run->offset + (packet - run->packet) * static_cast<std::uint64_t>(m_size)))
        return false;
    m_packet = packet;
    return true;
}

} // namespace tse
