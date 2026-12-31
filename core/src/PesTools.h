// Changes the times inside PES packets and adaptation fields
#pragma once

#include "tscore/TsPacket.h"

#include <algorithm>
#include <cstring>

namespace tse {

// 33 bits in the way of PTS and DTS
inline std::int64_t readStamp(const std::uint8_t *p)
{
    return (static_cast<std::int64_t>((p[0] >> 1) & 7) << 30) | (std::int64_t{p[1]} << 22) | (static_cast<std::int64_t>(p[2] >> 1) << 15)
        | (std::int64_t{p[3]} << 7) | (p[4] >> 1);
}

inline void writeStamp(std::uint8_t *at, int prefix, std::int64_t stamp)
{
    at[0] = static_cast<std::uint8_t>((prefix << 4) | ((stamp >> 29) & 0x0E) | 1);
    at[1] = static_cast<std::uint8_t>(stamp >> 22);
    at[2] = static_cast<std::uint8_t>(((stamp >> 14) & 0xFE) | 1);
    at[3] = static_cast<std::uint8_t>(stamp >> 7);
    at[4] = static_cast<std::uint8_t>(((stamp << 1) & 0xFE) | 1);
}

inline void moveStamp(std::uint8_t *at, std::int64_t by) { writeStamp(at, at[0] >> 4, wrapped(readStamp(at) + by, kPtsWrap)); }

// The other times in the header at the start of a PES packet: ESCR, the clock of the elementary
// stream, and TREF, by which a layer names the access unit that it belongs to. 'pts' and 'dts' are
// how far these have moved, in 90 kHz.
inline void movePesClocks(std::uint8_t *p, std::size_t size, std::int64_t pts, std::int64_t dts)
{
    if (size < 9 || p[0] || p[1] || p[2] != 1 || (p[6] & 0xC0) != 0x80 || !(p[7] & 0x21))
        return;
    const std::size_t end = std::min<std::size_t>(size, 9u + p[8]);
    const int flags = p[7];
    std::size_t at = 9 + (flags & 0x80 ? 5 : 0) + (flags & 0x40 ? 5 : 0);
    if (flags & 0x20) {
        if (at + 6 > end)
            return;
        std::uint64_t v = 0;
        for (int i = 0; i < 6; ++i)
            v = (v << 8) | p[at + static_cast<std::size_t>(i)];
        const std::int64_t base = static_cast<std::int64_t>((((v >> 43) & 7) << 30) | (((v >> 27) & 0x7FFF) << 15) | ((v >> 11) & 0x7FFF));
        const std::uint64_t clock = static_cast<std::uint64_t>(wrapped(base * 300 + static_cast<std::int64_t>((v >> 1) & 0x1FF) + pts * 300, kPcrWrap));
        const std::uint64_t b = clock / 300, x = clock % 300;
        v = (v & 0xC00000000000u) | (((b >> 30) & 7) << 43) | (std::uint64_t{1} << 42) | (((b >> 15) & 0x7FFF) << 27) | (std::uint64_t{1} << 26) | ((b & 0x7FFF) << 11) | (1u << 10) | (x << 1) | 1u;
        for (int i = 5; i >= 0; --i, v >>= 8)
            p[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v);
        at += 6;
    }
    at += (flags & 0x10 ? 3 : 0) + (flags & 0x08 ? 1 : 0) + (flags & 0x04 ? 1 : 0) + (flags & 0x02 ? 2 : 0);
    if (!(flags & 0x01) || at >= end)
        return;
    const int extension = p[at++];
    at += extension & 0x80 ? 16 : 0;
    if ((extension & 0x40) && at < end)
        at += 1u + p[at];
    at += (extension & 0x20 ? 2 : 0) + (extension & 0x10 ? 2 : 0);
    if (!(extension & 0x01) || at + 7 > end || (p[at] & 0x7F) < 6)
        return;
    if ((p[at + 1] & 0x80) && !(p[at + 1] & 0x01)) // no stream_id_extension, but a TREF
        moveStamp(p + at + 2, dts);
}

// DTS_next_AU, the decoding time behind a splicing point, in an adaptation field
inline void moveSpliceTime(std::uint8_t *p, std::int64_t by)
{
    if (!packetHasAdaptation(p) || p[4] < 2 || !(p[5] & 0x01))
        return;
    const int end = std::min(5 + p[4], kPacketSize), flags = p[5];
    int at = 6 + (flags & 0x10 ? 6 : 0) + (flags & 0x08 ? 6 : 0) + (flags & 0x04 ? 1 : 0);
    if ((flags & 0x02) && at < end)
        at += 1 + p[at];
    if (at + 2 > end)
        return;
    const int more = p[at + 1], stop = std::min(at + 1 + p[at], end);
    at += 2 + (more & 0x80 ? 2 : 0) + (more & 0x40 ? 3 : 0);
    if ((more & 0x20) && at + 5 <= stop)
        moveStamp(p + at, by);
}

// The legal time window says how far a packet may move within its old multiplex; in another one it
// means nothing
inline void dropTimeWindow(std::uint8_t *p)
{
    if (!packetHasAdaptation(p) || p[4] < 2 || !(p[5] & 0x01))
        return;
    const int end = std::min(5 + p[4], kPacketSize), flags = p[5];
    int at = 6 + (flags & 0x10 ? 6 : 0) + (flags & 0x08 ? 6 : 0) + (flags & 0x04 ? 1 : 0);
    if ((flags & 0x02) && at < end)
        at += 1 + p[at];
    if (at + 4 <= end && (p[at + 1] & 0x80))
        p[at + 2] = static_cast<std::uint8_t>(p[at + 2] & 0x7F);
}

// Replaces the stamps of one PES packet while its transport packets pass by
class PesPatcher
{
public:
    void begin(bool hasPts, std::int64_t pts, bool hasDts, std::int64_t dts)
    {
        m_position = 0;
        m_size = 0;
        if (hasPts) {
            writeStamp(m_bytes, hasDts ? 3 : 2, pts);
            m_size = 5;
            if (hasDts) {
                writeStamp(m_bytes + 5, 1, dts);
                m_size = 10;
            }
        }
    }
    void stop() { m_size = 0; }
    void apply(std::uint8_t *payload, std::size_t size)
    {
        if (m_position < kAt + m_size) {
            for (std::size_t i = m_position < kAt ? kAt : m_position; i < kAt + m_size && i < m_position + size; ++i)
                payload[i - m_position] = m_bytes[i - kAt];
        }
        m_position += size;
    }

private:
    static constexpr std::size_t kAt = 9;
    std::uint8_t m_bytes[10] = {};
    std::size_t m_size = 0;
    std::size_t m_position = 0;
};

} // namespace tse
