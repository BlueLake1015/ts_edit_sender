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
    m_packet = m_skipped = m_repaired = m_broken = 0;
    m_format = PacketFormat{};
    m_phase = 0;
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

bool TsReader::open(const std::string &path, const PacketFormat &format, const std::vector<SyncRun> &runs, std::string &error)
{
    if (!openHandle(path, error))
        return false;
    m_recordRuns = false;
    m_format = format;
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
    for (int size : {188, 192, 204, 208}) {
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
    m_format.inverted = bestCount < 64 && detectInverted(limit, bestStart, bestSize, bestCount);
    // Short files may have only a few packets
    if (bestCount < 5 && !(bestCount >= 1 && bestStart == 0 && m_end <= bestCount * static_cast<std::size_t>(bestSize)))
        return false;
    m_format.size = bestSize;
    m_pos = bestStart;
    m_skipped = bestStart > 4 ? bestStart : 0;
    m_phase = phaseAt(m_pos);
    m_runs.push_back({0, bestStart, m_phase});
    examine();
    return true;
}

// DVB as it is sent: B8 and seven times 47 at the start of the packets
bool TsReader::detectInverted(std::size_t limit, std::size_t &start, int &size, std::size_t &count)
{
    bool found = false;
    for (int s : {188, 204}) {
        const std::size_t step = static_cast<std::size_t>(s);
        for (std::size_t at = 0; at < limit; ++at) {
            if (m_buffer[at] != 0xB8)
                continue;
            std::size_t n = 0;
            for (std::size_t i = at; i < m_end && n < 64 && m_buffer[i] == (n % 8 ? 0x47 : 0xB8); i += step)
                ++n;
            if (n > count && n > 8) {
                count = n;
                size = s;
                start = at;
                for (int k = 0; k < 7 && start >= step && m_buffer[start - step] == 0x47; ++k)
                    start -= step;
                found = true;
            }
            if (n >= 64)
                break;
        }
    }
    return found;
}

// Position in the group of eight packets
int TsReader::phaseAt(std::size_t at)
{
    if (!m_format.inverted)
        return 0;
    for (int k = 0; k < 8; ++k)
        if (const std::size_t i = at + static_cast<std::size_t>(k * m_format.size); i < m_end && m_buffer[i] == 0xB8)
            return (8 - k) % 8;
    return 0;
}

// Are the bytes behind the packets their parity, and is the data randomized? The first packets tell.
void TsReader::examine()
{
    int all = 0, fitting = 0, plain = 0, mixed = 0;
    for (std::size_t at = m_pos; at + static_cast<std::size_t>(m_format.size) <= m_end && all < 64; at += static_cast<std::size_t>(m_format.size)) {
        ++all;
        if (m_format.size > 192)
            fitting += parityFits(m_buffer.data() + at, m_format.size);
        if (!m_format.inverted)
            continue;
        auto likely = [](const std::uint8_t *p) { return !packetError(p) && !packetScrambling(p) && (p[3] & 0x30); };
        Packet p;
        std::copy_n(m_buffer.data() + at, kPacketSize, p.begin());
        plain += likely(p.data());
        randomizePacket(p.data(), (m_phase + all - 1) % 8);
        mixed += likely(p.data());
    }
    m_format.parity = fitting * 2 > all;
    m_format.randomized = mixed > plain;
}

// The packet as it was before it was sent
const std::uint8_t *TsReader::restored(const std::uint8_t *packet, bool whole)
{
    const int phase = m_phase;
    m_phase = (m_phase + 1) % 8;
    const bool repair = m_format.parity && whole && !parityFits(packet, m_format.size);
    if (!repair && !m_format.inverted)
        return packet;
    std::copy_n(packet, repair ? m_format.size : kPacketSize, m_restored.begin());
    if (repair) {
        const int n = repairPacket(m_restored.data(), m_format.size);
        if (n < 0)
            ++m_broken;
        else
            m_repaired += static_cast<std::uint64_t>(n);
    }
    if (m_format.randomized)
        randomizePacket(m_restored.data(), phase);
    m_restored[0] = 0x47;
    return m_restored.data();
}

// Moves to the next place where at least three packets follow each other
bool TsReader::resync()
{
    const std::size_t size = static_cast<std::size_t>(m_format.size);
    std::uint64_t from = m_bufferOffset + m_pos;
    while (true) {
        fill(4 * size);
        if (m_end - m_pos < static_cast<std::size_t>(kPacketSize))
            return false;
        while (m_pos < m_end && !synced(m_pos))
            ++m_pos;
        if (m_pos == m_end)
            continue;
        fill(m_format.inverted ? 8 * size : 3 * size);
        if (m_end - m_pos < static_cast<std::size_t>(kPacketSize))
            return false;
        bool good = true;
        for (std::size_t k = 1; k < 3 && good; ++k)
            good = m_pos + k * size >= m_end || synced(m_pos + k * size);
        if (good) {
            std::uint64_t at = m_bufferOffset + m_pos;
            m_skipped += at - from;
            m_phase = phaseAt(m_pos);
            if (m_recordRuns)
                m_runs.push_back({m_packet, at, m_phase});
            return true;
        }
        ++m_pos;
    }
}

const std::uint8_t *TsReader::next()
{
    if (!m_file)
        return nullptr;
    const std::size_t step = static_cast<std::size_t>(m_format.size);
    fill(step); // the last packet of a file may lack the bytes between the packets
    if (m_end - m_pos < static_cast<std::size_t>(kPacketSize))
        return nullptr;
    if (!synced(m_pos)) {
        // With parity a wrong sync byte is repaired like any other, if the next packets are in place
        fill(3 * step);
        const bool inPlace = m_format.parity && m_format.size == 204 && m_end - m_pos >= 3 * step && synced(m_pos + step) && synced(m_pos + 2 * step);
        if (!inPlace && !resync())
            return nullptr;
        fill(step);
    }
    // The data stays in place until the next call: fill() moves only then
    const std::uint8_t *p = m_buffer.data() + m_pos;
    ++m_packet;
    const bool whole = m_end - m_pos >= step;
    m_pos = whole ? m_pos + step : m_end;
    return m_format.parity || m_format.inverted ? restored(p, whole) : p;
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
    if (!jump(run->offset + (packet - run->packet) * static_cast<std::uint64_t>(m_format.size)))
        return false;
    m_packet = packet;
    m_phase = static_cast<int>((static_cast<std::uint64_t>(run->phase) + packet - run->packet) % 8);
    return true;
}

} // namespace tse
