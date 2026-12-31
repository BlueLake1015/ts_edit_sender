// Cutting and joining. A track is one program of the output and has clips that follow each
// other; several tracks give a stream with several programs.
#pragma once

#include "tscore/PacketSource.h"
#include "tscore/TsIndex.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace tse {

struct Clip
{
    FileIndexPtr file;
    int program = 0;            // position in file->programs
    Ticks in = 0;               // from ProgramInfo::origin; moved to the key frame at or before it
    Ticks out = kNoTime;        // kNoTime: to the end
    bool exactOut = false;      // end with any picture instead of before a key frame
    std::vector<int> leftOut;   // PIDs
    std::map<int, Ticks> delays; // PID -> play it later (or earlier)
};

// What a clip really covers, counted from ProgramInfo::origin: from its key frame to the end of
// its last picture. False when there is no key frame in it.
bool clipRange(const Clip &clip, Ticks &in, Ticks &out);

struct Track
{
    std::string name;
    std::string provider;
    int programNumber = 0;      // 0: as in the first clip
    std::vector<Clip> clips;
};

struct MuxSettings
{
    bool constantRate = true;   // fill up with null packets
    std::int64_t bitrate = 0;   // bit/s, 0: find out
    int pcrInterval = 30;       // ms
    int psiInterval = 100;      // ms
    std::int64_t startPcr = 0;  // 27 MHz, first clock value of the output
    int transportStreamId = 1;
    Ticks maxDelay = 500 * kMillisecond; // most that may be added between clock and stamps
};

struct Timeline
{
    std::vector<Track> tracks;
    MuxSettings mux;
};

// ---- What planTimeline() has worked out ----

struct StreamPlan
{
    const StreamInfo *stream = nullptr;
    int outPid = 0;
    bool byPosition = false;    // sections and encrypted streams: all packets from the first to the last
    std::uint64_t firstPacket = 0;
    std::uint64_t lastPacket = 0;
    std::size_t begin = 0;      // units
    std::size_t end = 0;
    Ticks notBefore = kNoTime;  // leave out pictures shown before this; they need the part cut off
    Ticks delay = 0;
    struct Rebuilt
    {
        std::size_t unit = 0;
        std::vector<std::uint8_t> data; // PES packet with the frames to keep
        Ticks pts = 0;
    };
    std::vector<Rebuilt> rebuilt; // audio at the ends of the clip
    std::int64_t buffer = 0;      // bytes of it that may wait in the receiver; 0: not known
    Ticks late = 0;               // how much the latest frame comes too late in the file
    std::vector<Ticks> lead;      // of each unit: so long before its DTS it has to be sent at the latest. Empty: at once
    std::vector<Ticks> decoding;  // new DTS of the first units, when pictures between them are left out
    Ticks dts(std::size_t unit) const { return unit >= begin && unit - begin < decoding.size() ? decoding[unit - begin] : stream->units[unit].dts; }
    bool keeps(std::size_t unit) const
    {
        return unit >= begin && unit < end && (notBefore == kNoTime || stream->units[unit].pts >= notBefore);
    }
};

// The PMT from one packet of the file on
struct PmtStep
{
    std::uint64_t packet = 0;
    Pmt pmt; // without version
    std::vector<const StreamInfo *> streams; // for each stream in 'pmt'
};

struct ClipPlan
{
    FileIndexPtr file;
    const ProgramInfo *program = nullptr;
    std::uint64_t firstPacket = 0;
    std::uint64_t lastPacket = 0;
    Ticks start = 0;            // of the first picture, in continuous time of the file
    Ticks end = 0;              // of the last picture
    Ticks firstRelease = 0;     // arrival of the first packet
    std::vector<StreamPlan> streams;
    std::vector<PmtStep> pmts;  // the first one from the start of the clip
    bool encrypted = false;     // its stamps have to stay as they are
    Ticks duration() const { return end - start; }
};

struct TrackPlan
{
    std::vector<ClipPlan> clips;
    int programNumber = 1;
    int pmtPid = 0x1000;
    int pcrPid = 0x100;
    std::string name;
    std::string provider;
    Ticks duration = 0;
    bool encrypted = false;
    std::int64_t clockOffset = 0; // of its PCR from MuxSettings::startPcr, when its stamps have to stay
};

struct TimelinePlan
{
    std::vector<TrackPlan> tracks;
    MuxSettings mux;
    std::int64_t bitrate = 0;
    Ticks lead = 0;             // from the first packet to the time stamp of the first picture
    Ticks delay = 0;            // added to it so that no picture is late
    Ticks duration = 0;         // of the longest track
    std::vector<std::uint8_t> caDescriptors; // for the CAT; empty: there is none
    std::vector<std::string> warnings;
};
using TimelinePlanPtr = std::shared_ptr<const TimelinePlan>;

// Null when the timeline cannot be played; 'error' says why
TimelinePlanPtr planTimeline(const Timeline &timeline, bool loop, std::string &error);

// The multiplexer. Restamps everything: PCR from the position of the packet in the output,
// PTS and DTS from their distance to the recovered clock.
std::unique_ptr<PacketSource> openTimeline(TimelinePlanPtr plan, int loops = 1); // 0: endless

// A track for each program of a file
Timeline timelineFromFile(const FileIndexPtr &file);

} // namespace tse
