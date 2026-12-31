// The buffers of a receiver, as H.222.0 / ISO/IEC 13818-1 describes them (2.4.2, 2.14, 2.17)
#pragma once

#include "tscore/TsIndex.h"

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <utility>

namespace tse {

// A buffer that runs empty at a constant rate: 512 bytes for each PID, and for the tables of a program
class TransportBuffer
{
public:
    TransportBuffer() = default;
    explicit TransportBuffer(std::int64_t rate, int size = 512) : m_size(size) { setRate(rate, 0); }
    // bit/s; 0: there is no limit that is known
    void setRate(std::int64_t rate, Ticks now)
    {
        const Ticks byte = rate ? kSecond * 8 / rate : 0;
        if (byte == m_byte)
            return;
        m_empty = m_byte && m_empty > now ? now + (m_empty - now) / m_byte * byte : now;
        m_byte = byte;
    }
    bool fits(Ticks now) const { return std::max(m_empty, now) + kPacketSize * m_byte - now <= m_size * m_byte; }
    void put(Ticks now) { m_empty = std::max(m_empty, now) + kPacketSize * m_byte; }

private:
    int m_size = 512;
    Ticks m_byte = 0;  // time for one byte
    Ticks m_empty = 0; // when it will be empty
};

inline constexpr std::int64_t kTableIntake = 1'000'000;

// Behind it tables have 1536 bytes, which run empty at this rate
inline constexpr int kTableStore = 1536;
inline std::int64_t tableRate(std::int64_t bitrate) { return std::max<std::int64_t>(80'000, bitrate * 2 / 125); }

// What waits in the receiver until it is decoded
class DecoderBuffer
{
public:
    void put(int bytes, Ticks until)
    {
        m_fill += bytes;
        m_waiting.push_back({until, bytes});
    }
    std::int64_t fill(Ticks now)
    {
        while (!m_waiting.empty() && m_waiting.front().first <= now) {
            m_fill -= m_waiting.front().second;
            m_waiting.pop_front();
        }
        return m_fill;
    }

private:
    std::deque<std::pair<Ticks, int>> m_waiting;
    std::int64_t m_fill = 0;
};

// How fast the transport buffer of a stream runs empty, in bit/s. 0: not known.
inline std::int64_t intakeRate(const StreamInfo &s)
{
    std::int64_t rate = 0;
    switch (s.codec) {
    case Codec::MpegAudio:
    case Codec::Ac3:
    case Codec::Eac3:
    case Codec::AacLatm: rate = 2'000'000; break;
    case Codec::AacAdts: rate = s.audio.channels <= 2 ? 2'000'000 : 5'529'600; break;
    case Codec::Mpeg2Video:
        rate = s.video.level == "Low" ? 4'800'000 : s.video.level == "Main" ? 18'000'000 : s.video.level == "High 1440" ? 72'000'000 : s.video.level == "High" ? 96'000'000 : 0;
        break;
    case Codec::H264:
    case Codec::Hevc: {
        struct Level
        {
            int level;            // times ten
            std::int64_t most[2]; // kbit/s; H.265: Main and High tier
        };
        static constexpr Level h264[] = {{10, {64, 64}}, {11, {192, 192}}, {12, {384, 384}}, {13, {768, 768}}, {20, {2000, 2000}}, {21, {4000, 4000}}, {22, {4000, 4000}},
                                         {30, {10000, 10000}}, {31, {14000, 14000}}, {32, {20000, 20000}}, {40, {20000, 20000}}, {41, {50000, 50000}}, {42, {50000, 50000}},
                                         {50, {135000, 135000}}, {51, {240000, 240000}}, {52, {240000, 240000}}};
        static constexpr Level hevc[] = {{10, {128, 128}}, {20, {1500, 1500}}, {21, {3000, 3000}}, {30, {6000, 6000}}, {31, {10000, 10000}}, {40, {12000, 30000}}, {41, {20000, 50000}},
                                         {50, {25000, 100000}}, {51, {40000, 160000}}, {52, {60000, 240000}}, {60, {60000, 240000}}, {61, {120000, 480000}}, {62, {240000, 800000}}};
        const int level = static_cast<int>(std::strtod(s.video.level.c_str(), nullptr) * 10 + 0.5);
        const bool newer = s.codec == Codec::Hevc;
        const auto find = [&](const Level *begin, const Level *end) {
            const Level *l = std::find_if(begin, end, [&](const Level &x) { return x.level == level; });
            return l == end ? 0 : l->most[newer && s.video.highTier ? 1 : 0];
        };
        rate = newer ? find(std::begin(hevc), std::end(hevc)) * 1100 : find(std::begin(h264), std::end(h264)) * 1200;
        break;
    }
    default: break;
    }
    return static_cast<double>(rate) > 1.2 * s.bitrate ? rate : 0; // else the stream does not keep to its level
}

// The buffer for coded sound in bytes. 0: not known.
inline std::int64_t soundBuffer(const StreamInfo &s)
{
    switch (s.codec) {
    case Codec::MpegAudio: return 3584;
    case Codec::AacLatm:
    case Codec::AacAdts: return s.audio.channels <= 2 ? 3584 : s.audio.channels <= 8 ? 8976 : 0;
    case Codec::Ac3:
    case Codec::Eac3: return 5696; // TS 101 154
    default: return 0;
    }
}

} // namespace tse
