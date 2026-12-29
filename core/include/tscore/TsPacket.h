// Access to the fields of a single transport stream packet (ISO/IEC 13818-1, 2.4.3).
#pragma once

#include "tscore/Time.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace tse {

inline constexpr int kPacketSize = 188;
inline constexpr int kNullPid = 0x1FFF;
using Packet = std::array<std::uint8_t, kPacketSize>;

inline int packetPid(const std::uint8_t *p) { return ((p[1] & 0x1F) << 8) | p[2]; }
inline bool packetUnitStart(const std::uint8_t *p) { return (p[1] & 0x40) != 0; }
inline bool packetError(const std::uint8_t *p) { return (p[1] & 0x80) != 0; }
inline int packetScrambling(const std::uint8_t *p) { return p[3] >> 6; }
inline bool packetHasAdaptation(const std::uint8_t *p) { return (p[3] & 0x20) != 0; }
inline bool packetHasPayload(const std::uint8_t *p) { return (p[3] & 0x10) != 0; }
inline int packetCc(const std::uint8_t *p) { return p[3] & 0x0F; }

inline void setPacketPid(std::uint8_t *p, int pid)
{
    p[1] = static_cast<std::uint8_t>((p[1] & 0xE0) | ((pid >> 8) & 0x1F));
    p[2] = static_cast<std::uint8_t>(pid & 0xFF);
}
inline void setPacketCc(std::uint8_t *p, int cc) { p[3] = static_cast<std::uint8_t>((p[3] & 0xF0) | (cc & 0x0F)); }

// Offset of the payload, 188 when there is none
inline int packetPayloadOffset(const std::uint8_t *p)
{
    if (!packetHasPayload(p))
        return kPacketSize;
    int off = packetHasAdaptation(p) ? 5 + p[4] : 4;
    return off > kPacketSize ? kPacketSize : off;
}

inline bool packetDiscontinuity(const std::uint8_t *p) { return packetHasAdaptation(p) && p[4] > 0 && (p[5] & 0x80); }
inline bool packetRandomAccess(const std::uint8_t *p) { return packetHasAdaptation(p) && p[4] > 0 && (p[5] & 0x40); }
inline bool packetHasPcr(const std::uint8_t *p) { return packetHasAdaptation(p) && p[4] >= 7 && (p[5] & 0x10); }
inline bool packetHasOpcr(const std::uint8_t *p) { return packetHasAdaptation(p) && p[4] >= 7 && (p[5] & 0x08); }

std::int64_t packetPcr(const std::uint8_t *p);           // needs packetHasPcr()
void setPacketPcr(std::uint8_t *p, std::int64_t pcr27);  // replaces an existing PCR, wraps the value
void removeOpcr(std::uint8_t *p);
void removePcr(std::uint8_t *p);
void setPacketDiscontinuity(std::uint8_t *p, bool on);   // no effect without an adaptation field

void makeNullPacket(std::uint8_t *p);
// Packet that has only a PCR. The counter is the one of the last packet with payload.
void makePcrPacket(std::uint8_t *p, int pid, int cc, std::int64_t pcr27);

// Splits a payload into packets. The adaptation field (without its length byte) of the first
// packet is optional; stuffing is added where needed. Continuity counters stay 0.
void packetizePayload(int pid, const std::uint8_t *data, std::size_t size, const std::vector<std::uint8_t> &firstAdaptation,
                      std::vector<Packet> &out);
// The adaptation field without length and stuffing bytes
std::vector<std::uint8_t> adaptationFields(const std::uint8_t *p);

} // namespace tse
