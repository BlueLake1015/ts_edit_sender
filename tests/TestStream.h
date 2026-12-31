// Makes transport streams whose content is known to the last bit, and takes streams apart
// without using the code that is being tested.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace test {

using Bytes = std::vector<std::uint8_t>;

struct StreamOptions
{
    int program = 1;
    int pmtPid = 0x1000;
    int videoPid = 0x100;
    int audioPid = 0x101;
    std::string service = "Test";
    int frames = 250;               // 25 per second
    int gop = 25;
    bool openGop = false;           // pictures before the I picture refer to the group before
    bool reorder = true;            // with B pictures
    int framesPerPes = 5;           // audio
    bool unalignedAudio = false;    // frames are spread over PES packets
    double bitrate = 2e6;
    double delay = 0.5;             // s from the first bit of a picture to its DTS
    std::int64_t firstPcr = 900'000'000;
    int psiVersion = 0;
    bool splice = false;            // SCTE-35 on PID 0x120, pts_time = PTS of picture 100
    bool moreClocks = false;        // video with ESCR, TREF (the DTS) and, at key frames, DTS_next_AU
    int pesPerPicture = 1;          // only the first one has stamps
    int splicePicture = -1;         // splice_countdown and DTS_next_AU lead to this picture, a key frame
    int firstNumber = 0;            // of the pictures and audio frames, to tell streams apart
};

constexpr std::int64_t kFrame = 27'000'000 / 25;
constexpr std::int64_t kAudioFrame = 27'000'000LL * 1024 / 48000; // 576000

// Changes packets on the way out; false drops the packet
using Filter = std::function<bool(std::uint64_t number, std::uint8_t *packet)>;

Bytes makeStream(const StreamOptions &options, const Filter &filter = {});
void save(const std::string &path, const Bytes &data);
Bytes load(const std::string &path);

struct Pes
{
    std::uint64_t packet = 0;
    std::int64_t pts = -1, dts = -1;
    std::int64_t escr = -1, tref = -1, nextDts = -1; // the first in 27 MHz
    bool timeWindow = false;
    bool countdown = false;   // splice_countdown in its first packet
    Bytes data; // elementary stream
    std::vector<int> numbers; // of the pictures or audio frames in it
    char type = '?';
};

struct Demuxed
{
    std::uint64_t packets = 0, nulls = 0;
    std::map<int, std::vector<Pes>> pes;
    std::map<int, std::vector<std::pair<std::uint64_t, std::int64_t>>> pcr;
    std::map<int, std::uint64_t> ccErrors;
    std::map<int, std::vector<Bytes>> sections; // each version once
    std::string problem; // first violation of the syntax
};
Demuxed demux(const Bytes &stream, bool torn = false); // torn: it ends anywhere, for instance because nobody listened any more

// Goes through a stream of constant rate and puts other packets into it. They wait for null packets
// to replace, so that everything else stays in its place; the counters are written anew.
class Rewriter
{
public:
    // Gets each packet that is not a null packet; may change it, or return false to replace it by the
    // ones that it has added
    using Change = std::function<bool(std::uint64_t number, std::uint8_t *packet, Rewriter &)>;
    static Bytes run(const Bytes &stream, const Change &change);
    void section(int pid, const Bytes &section); // with its CRC
    void packet(const Bytes &packet); // comes after all sections

private:
    std::vector<Bytes> m_tables, m_others;
};
Bytes withCrc(Bytes section); // fills in length and CRC of a section
// A PES packet in one transport packet, with stuffing
Bytes smallPes(int pid, int streamId, const Bytes &data, std::int64_t pts = -1);
// Encrypts the packets of a PID, or decrypts them again
void crypt(Bytes &stream, int pid);

std::string scratch(const std::string &name); // path of a temporary file of this process

} // namespace test
