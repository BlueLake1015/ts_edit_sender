// How packets lie in a file. The standard knows only the 188 bytes; everything around them comes
// from the systems that use it.
#pragma once

#include "tscore/TsPacket.h"

#include <cstdint>

namespace tse {

struct PacketFormat
{
    // 188
    // 192: M2TS, a time of arrival in 4 bytes before each packet
    // 204: DVB and ISDB, 16 bytes behind it
    // 208: ATSC, 20 bytes behind it
    int size = kPacketSize;
    bool parity = false;     // the bytes behind the packet are its Reed-Solomon parity
    bool inverted = false;   // as sent by DVB: every eighth sync byte is B8
    bool randomized = false; // ... and the data is mixed with a pseudo-random sequence
};

bool packetSizeKnown(int size);

constexpr int kMaxParity = 20;
// Parity of a packet for files with 204 or 208 bytes, 16 or 20 bytes
void makeParity(const std::uint8_t *packet, int size, std::uint8_t *parity);
bool parityFits(const std::uint8_t *packet, int size);
// Repairs up to 8 (204) or 10 (208) wrong bytes. Returns how many there were, -1 if there are too many.
int repairPacket(std::uint8_t *packet, int size);

// Adds or removes the energy dispersal of DVB (EN 300 429). 'phase' is the position in the group of
// eight packets, 0 has the inverted sync byte; the sync byte becomes 47.
void randomizePacket(std::uint8_t *packet, int phase);

} // namespace tse
