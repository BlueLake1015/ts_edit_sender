// Plays files as they are: all packets, all programs, all tables, in their order.
#pragma once

#include "tscore/PacketSource.h"
#include "tscore/TsIndex.h"

#include <memory>
#include <string>
#include <vector>

namespace tse {

enum class StampMode {
    Original,   // every bit as in the file; the stamps jump where a file ends
    Continuous  // PCR, PTS, DTS and counters go on across the end of a file and jumps inside it
};

struct FileSourceOptions
{
    StampMode stamps = StampMode::Continuous;
    int loops = 1;                    // 0: endless
    std::int64_t startPcr = -1;       // 27 MHz; -1: as in the first file
    RateMode rate = RateMode::Source; // the other ones need StampMode::Continuous
    std::int64_t bitrate = 0;         // bit/s; 0: find out (Constant), no limit (Variable)
};

// Longest time between two PCRs in CBR and VBR, as DVB wants it. Where the file has too few of them,
// or where they move apart because packets have to wait, others are added.
inline constexpr Ticks kPcrLimit = 40 * kMillisecond;

// What openFiles() makes of the settings for the rate
struct FileRate
{
    std::string error;        // not empty: it cannot work, for instance because the rate is too low
    std::int64_t bitrate = 0; // of the output (Constant) or its peak (Variable); 0: no limit
    double payload = 0;       // bit/s without null packets, on average
    Ticks delay = 0;          // set between clock and stamps, so that no picture is late
};
FileRate planFileRate(const std::vector<FileIndexPtr> &files, const FileSourceOptions &options);

// Works out the rate again, which can take a moment for long files; see error() of the result
std::unique_ptr<PacketSource> openFiles(const std::vector<FileIndexPtr> &files, const FileSourceOptions &options);

} // namespace tse
