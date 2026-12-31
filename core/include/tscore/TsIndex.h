// Everything the program knows about a transport stream file after reading it once.
#pragma once

#include "tscore/Clock.h"
#include "tscore/EsParser.h"
#include "tscore/Psi.h"
#include "tscore/TsReader.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace tse {

// One PES packet: a picture, or some frames of audio
struct PesUnit
{
    enum Flag : std::uint8_t {
        RandomAccess = 1,
        HasOrder = 2,
        NewSequence = 4,
        PtsRepaired = 8,  // pts/dts below differ from what is in the file
        DtsRepaired = 16,
        InsertStamps = 32, // the file has no PTS here but should have one
        Aligned = 64,
        LeadDecodable = 128 // if shown before its key frame: does not need the group before
    };
    std::uint64_t packet = 0;     // first packet
    std::uint64_t lastPacket = 0; // last packet of the PID that belongs to it
    std::int64_t rawPts = -1;     // 90 kHz, -1: none
    std::int64_t rawDts = -1;
    Ticks pts = kNoTime;          // continuous time of the program's clock, after recovery
    Ticks dts = kNoTime;
    std::uint32_t packets = 0;
    std::uint32_t size = 0;       // bytes with the PES header
    std::int32_t order = 0;       // display order; for audio the number of frames
    std::uint16_t headerSize = 0;
    std::uint8_t flags = 0;
    char type = '?';
    bool randomAccess() const { return (flags & RandomAccess) != 0; }
};

struct StampReport
{
    std::uint64_t missing = 0;   // PES packets without a PTS
    std::uint64_t repaired = 0;  // wrong stamps that were replaced
    std::uint64_t inserted = 0;  // stamps to add
    std::uint64_t rebased = 0;   // stamps moved because they had jumped away from the clock
    std::uint64_t late = 0;      // frames that arrive after they should be decoded
};

struct StreamInfo
{
    int pid = 0;
    int type = 0;
    Codec codec = Codec::Unknown;
    StreamKind kind = StreamKind::Data;
    std::vector<std::uint8_t> descriptors;
    std::string language;
    VideoFormat video;
    AudioFormat audio;
    std::uint64_t packets = 0;
    std::uint64_t ccErrors = 0;
    std::uint64_t scrambled = 0;
    double bitrate = 0;
    std::vector<PesUnit> units;
    Ticks unitDuration = 0; // usual distance of two units
    Ticks frameDuration = 0; // of an audio frame
    StampReport stamps;
    std::string description() const;
    Ticks durationOf(const PesUnit &u) const { return kind == StreamKind::Audio && frameDuration && u.order > 0 ? frameDuration * u.order : unitDuration; }
};

struct ProgramInfo
{
    int number = 0;
    int pmtPid = 0;
    int pcrPid = kNullPid;
    int pmtVersion = 0;
    std::string name;
    std::string provider;
    std::vector<std::uint8_t> descriptors;
    std::vector<StreamInfo> streams;
    std::vector<PcrPoint> pcrs;
    ClockMap clock;
    ClockReport clockReport;
    int reference = -1;   // stream that decides about cuts: the video, or the first audio
    Ticks origin = 0;     // continuous time of the first picture; positions in the editor count from here
    Ticks duration = 0;   // from there to the end of the last picture
    const StreamInfo *referenceStream() const { return reference < 0 ? nullptr : &streams[static_cast<std::size_t>(reference)]; }
    const StreamInfo *stream(int pid) const;
};

struct PidInfo
{
    int pid = 0;
    std::uint64_t packets = 0;
    std::uint64_t ccErrors = 0;
    std::uint64_t scrambled = 0;
    std::string label;
};

struct FileIndex
{
    std::string path;
    std::uint64_t bytes = 0;
    PacketFormat format;
    std::vector<SyncRun> runs;
    std::uint64_t packets = 0;
    std::uint64_t skippedBytes = 0;
    std::uint64_t repairedBytes = 0;  // with the parity of the file
    std::uint64_t brokenPackets = 0;  // had too many errors for that
    std::uint64_t errorPackets = 0; // with transport_error_indicator
    int transportStreamId = 1;
    int patVersion = 0;
    Ticks duration = 0;             // of the multiplex, by the clock of the first program
    double bitrate = 0;
    std::vector<ProgramInfo> programs;
    std::vector<PidInfo> pids;
    std::uint64_t nullPackets = 0;
    std::vector<std::uint64_t> nullMap; // a bit for each packet, up to the last null packet
    std::vector<std::string> warnings;
    std::size_t readWarnings = 0;   // the first ones, which do not depend on the recovery
    std::string name() const; // file name without its folder
    bool isNull(std::uint64_t packet) const { return packet / 64 < nullMap.size() && ((nullMap[packet / 64] >> (packet % 64)) & 1); }
    double payloadRate() const { return packets ? bitrate * static_cast<double>(packets - nullPackets) / static_cast<double>(packets) : 0; }
    const ProgramInfo *master() const; // its clock is the one of the multiplex; null: there is no clock
};

enum class InsertStamps { Auto, Never, Always }; // Auto: where more than 700 ms are without a PTS

struct RecoveryOptions
{
    ClockMode clock = ClockMode::Auto;
    bool repairStamps = true;
    InsertStamps insert = InsertStamps::Auto;
};

using FileIndexPtr = std::shared_ptr<const FileIndex>;
using Progress = std::function<void(double)>;

// Null on error or when cancelled; then 'error' says why (empty: cancelled)
FileIndexPtr scanFile(const std::string &path, const RecoveryOptions &options, std::string &error, const Progress &progress = {},
                      const std::atomic<bool> *cancel = nullptr);
// The same file with other settings for the recovery, without reading it again
FileIndexPtr recoverClocks(const FileIndex &index, const RecoveryOptions &options);

// When the first picture is shown if decoding starts at a key frame. Pictures shown before the key
// frame count when none of them needs the group before.
Ticks firstShown(const StreamInfo &video, std::size_t key);

// Unit of the reference stream where decoding can start: the last one at or before a position
// (counted from ProgramInfo::origin), or the first one after it. -1: there is none.
std::ptrdiff_t keyUnitBefore(const ProgramInfo &program, Ticks position);
std::ptrdiff_t keyUnitAfter(const ProgramInfo &program, Ticks position);

// Bytes of one PES packet, with its header
bool readPes(TsReader &reader, int pid, const PesUnit &unit, std::vector<std::uint8_t> &out);

} // namespace tse
