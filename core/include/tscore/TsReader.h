// Reads the packets of a file. Finds the packet size (188, 192 or 204 bytes) itself and
// synchronises again after damaged parts.
#pragma once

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
    bool open(const std::string &path, int packetSize, const std::vector<SyncRun> &runs, std::string &error);
    void close();

    // The next packet, null at the end. Valid until the next call.
    const std::uint8_t *next();
    // Number of the packet that next() returns next
    std::uint64_t position() const { return m_packet; }
    bool seek(std::uint64_t packet);

    int packetSize() const { return m_size; }
    std::uint64_t size() const { return m_fileSize; }
    std::uint64_t bytesRead() const { return m_bufferOffset + m_pos; }
    std::uint64_t skippedBytes() const { return m_skipped; }
    const std::vector<SyncRun> &runs() const { return m_runs; }
    bool failed() const { return m_failed; } // read error, not just the end

private:
    bool openHandle(const std::string &path, std::string &error);
    bool detect();
    bool fill(std::size_t need);
    bool resync();
    bool jump(std::uint64_t offset);

    std::FILE *m_file = nullptr;
    std::vector<std::uint8_t> m_buffer;
    std::size_t m_pos = 0;             // in the buffer
    std::size_t m_end = 0;
    std::uint64_t m_bufferOffset = 0;  // of the buffer in the file
    std::uint64_t m_fileSize = 0;
    std::uint64_t m_packet = 0;
    std::uint64_t m_skipped = 0;
    int m_size = 188;
    bool m_eof = false;
    bool m_failed = false;
    bool m_recordRuns = false;
    std::vector<SyncRun> m_runs;
};

} // namespace tse
