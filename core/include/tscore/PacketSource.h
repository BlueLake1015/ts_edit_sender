// Something that delivers a finished transport stream packet by packet, each with the time at
// which it has to be sent. A file writer ignores the times, the sender keeps to them.
#pragma once

#include "tscore/TsPacket.h"

#include <atomic>
#include <functional>
#include <string>

namespace tse {

// What the output does with null packets
enum class RateMode {
    Source,   // stays as in the file
    Constant, // CBR: a packet in every slot, null packets where there is nothing to send
    Variable  // VBR: no null packets, each packet leaves when it is due
};

struct TimedPacket
{
    Packet data;
    Ticks time = 0; // from the start of the output
};

struct SourceStatus
{
    std::string item;          // file or clip being read
    int loop = 0;              // completed passes
    std::uint64_t late = 0;    // packets sent after their picture should have been decoded
    Ticks maxLate = 0;
};

struct OutputRate
{
    bool constant = true;     // CBR, else VBR
    std::int64_t bitrate = 0; // or the peak of VBR; 0: no limit, or not known
    Ticks delay = 0;          // added between clock and stamps, so that no picture is late
};

class PacketSource
{
public:
    virtual ~PacketSource() = default;
    // False at the end or after an error
    virtual bool next(TimedPacket &out) = 0;
    virtual SourceStatus status() const = 0;
    // Expected length in time, kNoTime if it never ends
    virtual Ticks duration() const = 0;
    virtual OutputRate rate() const { return {}; }
    const std::string &error() const { return m_error; }

protected:
    std::string m_error;
};

struct WriteResult
{
    bool ok = false;
    bool cancelled = false;
    std::string error;
    std::uint64_t packets = 0;
    Ticks duration = 0;
    std::uint64_t late = 0;
    Ticks maxLate = 0;
};

// Writes to a temporary file next to 'path' and renames it at the end, so that a cancelled or
// failed export never leaves half a file and never destroys an existing one. 'packetSize' is one of
// those of PacketFormat; with 204 and 208 each packet gets its parity.
WriteResult writeFile(PacketSource &source, const std::string &path, const std::function<void(double)> &progress = {},
                      const std::atomic<bool> *cancel = nullptr, int packetSize = 188);

} // namespace tse
