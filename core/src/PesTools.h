// Changes the times inside PES packets and adaptation fields
#pragma once

#include "tscore/TsIndex.h"
#include "tscore/TsPacket.h"

#include <algorithm>
#include <cstring>
#include <vector>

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

// Takes bytes out of the adaptation field; stuffing at its end replaces them
inline void cutAdaptation(std::uint8_t *p, int at, int count)
{
    const int end = std::min(5 + p[4], kPacketSize);
    if (at + count > end)
        return;
    std::memmove(p + at, p + at + count, static_cast<std::size_t>(end - at - count));
    std::memset(p + end - count, 0xFF, static_cast<std::size_t>(count));
}

// Where splice_countdown is, the number of packets of the PID up to a splicing point. 0: there is none.
inline int countdownAt(const std::uint8_t *p)
{
    if (!packetHasAdaptation(p) || p[4] < 2 || !(p[5] & 0x04))
        return 0;
    const int at = 6 + (p[5] & 0x10 ? 6 : 0) + (p[5] & 0x08 ? 6 : 0);
    return at < std::min(5 + p[4], kPacketSize) ? at : 0;
}

// Says no longer that a splicing point is near. DTS_next_AU goes with it.
inline void dropCountdown(std::uint8_t *p)
{
    const int count = countdownAt(p);
    if (!count)
        return;
    const int end = std::min(5 + p[4], kPacketSize);
    int at = count + 1;
    if ((p[5] & 0x02) && at < end)
        at += 1 + p[at];
    if ((p[5] & 0x01) && at + 2 <= end && (p[at + 1] & 0x20) && p[at] >= 6) {
        const int more = p[at + 1];
        cutAdaptation(p, at + 2 + (more & 0x80 ? 2 : 0) + (more & 0x40 ? 3 : 0), 5);
        p[at] = static_cast<std::uint8_t>(p[at] - 5);
        p[at + 1] = static_cast<std::uint8_t>(more & ~0x20);
    }
    cutAdaptation(p, count, 1);
    p[5] = static_cast<std::uint8_t>(p[5] & ~0x04);
}

enum class Splicing {
    Same,    // the splicing point is as far away as before
    Changed, // the packets up to it are not all there any more, or there are more of them
    Unknown  // the count does not lead to the start of a PES packet, in the file already
};

// Follows splice_countdown through the PES packets [begin, end). The packet that has it is number
// 'position' of 'unit'; plain(k) tells whether all packets of PES packet k go on, and no others.
template <typename Plain>
Splicing followCountdown(const std::vector<PesUnit> &units, std::size_t unit, std::int64_t position, int count, std::size_t begin, std::size_t end, Plain plain)
{
    if (unit >= end || !plain(unit))
        return Splicing::Changed;
    std::int64_t left = count >= 0 ? count - (std::int64_t{units[unit].packets} - 1 - position) : -std::int64_t{count} - 1 - position;
    while (left > 0) {
        if (count >= 0 ? ++unit >= end : unit-- <= begin)
            return Splicing::Changed;
        if (!plain(unit))
            return Splicing::Changed;
        left -= units[unit].packets;
    }
    return left == 0 ? Splicing::Same : Splicing::Unknown;
}

// The packet that begins a PES packet without stamps, with them. Often there are two then.
// None if the header cannot be changed.
inline std::vector<Packet> withStamps(const std::uint8_t *p, const PesUnit &u, std::int64_t pts, std::int64_t dts)
{
    std::vector<Packet> packets;
    const int off = packetPayloadOffset(p);
    const std::size_t size = static_cast<std::size_t>(kPacketSize - off);
    if (u.headerSize < 9 || size < u.headerSize || (p[off + 6] & 0xC0) != 0x80 || (p[off + 7] & 0xC0))
        return packets;
    const bool both = pts != dts, video = p[off + 3] >= 0xE0 && p[off + 3] <= 0xEF;
    const std::size_t more = both ? 10 : 5;
    if (p[off + 8] + more > 255)
        return packets;
    std::vector<std::uint8_t> data(p + off, p + off + 9);
    data[7] = static_cast<std::uint8_t>(data[7] | (both ? 0xC0 : 0x80));
    data[8] = static_cast<std::uint8_t>(data[8] + more);
    if (const std::size_t length = static_cast<std::size_t>((data[4] << 8) | data[5])) {
        std::size_t longer = length + more;
        if (longer > 0xFFFF) { // only video may leave the length open
            if (!video)
                return packets;
            longer = 0;
        }
        data[4] = static_cast<std::uint8_t>(longer >> 8);
        data[5] = static_cast<std::uint8_t>(longer);
    }
    data.resize(9 + more);
    writeStamp(data.data() + 9, both ? 3 : 2, pts);
    if (both)
        writeStamp(data.data() + 14, 1, dts);
    data.insert(data.end(), p + off + 9, p + kPacketSize);
    packetizePayload(packetPid(p), data.data(), data.size(), adaptationFields(p), packets);
    for (Packet &packet : packets)
        packet[1] = static_cast<std::uint8_t>(packet[1] | (p[1] & 0x20)); // transport_priority
    return packets;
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
