// Reads the packets of a file. Finds their format (188, 192, 204 or 208 bytes, raw DVB) itself,
// repairs them if they have their parity, and synchronises again after damaged parts.
#pragma once

#include "tscore/PacketFormat.h"
#include "tscore/TsPacket.h"

#include <cstdio>
#include <string>
#include <vector>

namespace tse {

// From this packet on, packets follow each other without a gap
struct SyncRun
{
    std::uint64_t packet = 0;
    std::uint64_t offset = 0; // of the sync byte
    int phase = 0;            // in the group of eight packets, if every eighth sync byte is inverted
};

// Opens a file whose name is in UTF-8, also on Windows
std::FILE *openFile(const std::string &path, const char *mode);
std::uint64_t fileSize(const std::string &path);

class TsReader
{
public:
    TsReader() = default;
    ~TsReader();
    TsReader(const TsReader &) = delete;
    TsReader &operator=(const TsReader &) = delete;

    bool open(const std::string &path, std::string &error);
    // Opens without searching: with what an earlier pass has found
    bool open(const std::string &path, const PacketFormat &format, const std::vector<SyncRun> &runs, std::string &error);
    void close();

    // The next packet, null at the end. Valid until the next call.
    const std::uint8_t *next();
    // Number of the packet that next() returns next
    std::uint64_t position() const { return m_packet; }
    bool seek(std::uint64_t packet);

    const PacketFormat &format() const { return m_format; }
    std::uint64_t size() const { return m_fileSize; }
    std::uint64_t bytesRead() const { return m_bufferOffset + m_pos; }
    std::uint64_t skippedBytes() const { return m_skipped; }
    std::uint64_t repairedBytes() const { return m_repaired; }
    std::uint64_t brokenPackets() const { return m_broken; } // too many errors for the parity
    const std::vector<SyncRun> &runs() const { return m_runs; }
    bool failed() const { return m_failed; } // read error, not just the end

private:
    bool openHandle(const std::string &path, std::string &error);
    bool detect();
    bool fill(std::size_t need);
    bool resync();
    bool jump(std::uint64_t offset);
    bool detectInverted(std::size_t limit, std::size_t &start, int &size, std::size_t &count);
    void examine();
    bool synced(std::size_t at) const { return m_buffer[at] == 0x47 || (m_format.inverted && m_buffer[at] == 0xB8); }
    int phaseAt(std::size_t at);
    const std::uint8_t *restored(const std::uint8_t *packet, bool whole);

    std::FILE *m_file = nullptr;
    std::vector<std::uint8_t> m_buffer;
    std::size_t m_pos = 0;             // in the buffer
    std::size_t m_end = 0;
    std::uint64_t m_bufferOffset = 0;  // of the buffer in the file
    std::uint64_t m_fileSize = 0;
    std::uint64_t m_packet = 0;
    std::uint64_t m_skipped = 0;
    std::uint64_t m_repaired = 0;
    std::uint64_t m_broken = 0;
    PacketFormat m_format;
    int m_phase = 0;
    std::array<std::uint8_t, 208> m_restored{};
    bool m_eof = false;
    bool m_failed = false;
    bool m_recordRuns = false;
    std::vector<SyncRun> m_runs;
};

} // namespace tse
