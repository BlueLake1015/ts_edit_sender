#include "tscore/TsPacket.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace tse {

std::string formatTime(Ticks t)
{
    if (t == kNoTime)
        return "--:--:--.---";
    const bool negative = t < 0;
    std::int64_t ms = ((negative ? -t : t) + kMillisecond / 2) / kMillisecond;
    char text[48];
    std::snprintf(text, sizeof text, "%s%02lld:%02d:%02d.%03d", negative ? "-" : "", static_cast<long long>(ms / 3600000),
                  static_cast<int>(ms / 60000 % 60), static_cast<int>(ms / 1000 % 60), static_cast<int>(ms % 1000));
    return text;
}

bool parseTime(const std::string &text, Ticks &out)
{
    double total = 0;
    std::size_t pos = 0;
    int parts = 0;
    bool negative = false;
    if (!text.empty() && text[0] == '-') {
        negative = true;
        pos = 1;
    }
    while (parts < 3) {
        std::size_t end = text.find(':', pos);
        std::string part = text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        if (part.empty() || part.find_first_not_of("0123456789.") != std::string::npos)
            return false;
        char *stop = nullptr;
        double v = std::strtod(part.c_str(), &stop);
        if (*stop != 0)
            return false;
        total = total * 60 + v;
        ++parts;
        if (end == std::string::npos) {
            out = fromSeconds(negative ? -total : total);
            return true;
        }
        pos = end + 1;
    }
    return false;
}

std::int64_t packetPcr(const std::uint8_t *p)
{
    std::int64_t base = (std::int64_t{p[6]} << 25) | (std::int64_t{p[7]} << 17) | (std::int64_t{p[8]} << 9)
        | (std::int64_t{p[9]} << 1) | (p[10] >> 7);
    std::int64_t ext = ((p[10] & 1) << 8) | p[11];
    return base * 300 + ext;
}

static void writePcr(std::uint8_t *at, std::int64_t pcr)
{
    pcr = wrapped(pcr, kPcrWrap);
    std::int64_t base = pcr / 300;
    int ext = static_cast<int>(pcr % 300);
    at[0] = static_cast<std::uint8_t>(base >> 25);
    at[1] = static_cast<std::uint8_t>(base >> 17);
    at[2] = static_cast<std::uint8_t>(base >> 9);
    at[3] = static_cast<std::uint8_t>(base >> 1);
    at[4] = static_cast<std::uint8_t>(((base & 1) << 7) | 0x7E | (ext >> 8));
    at[5] = static_cast<std::uint8_t>(ext & 0xFF);
}

void setPacketPcr(std::uint8_t *p, std::int64_t pcr27) { writePcr(p + 6, pcr27); }

// Takes 6 bytes out of the adaptation field; stuffing at its end replaces them
static void removeClock(std::uint8_t *p, int at, std::uint8_t flag)
{
    int end = std::min(5 + p[4], kPacketSize);
    if (at + 6 > end)
        return;
    std::memmove(p + at, p + at + 6, static_cast<std::size_t>(end - at - 6));
    std::memset(p + end - 6, 0xFF, 6);
    p[5] = static_cast<std::uint8_t>(p[5] & ~flag);
}

void removeOpcr(std::uint8_t *p)
{
    if (packetHasOpcr(p))
        removeClock(p, packetHasPcr(p) ? 12 : 6, 0x08);
}

void removePcr(std::uint8_t *p)
{
    if (packetHasPcr(p))
        removeClock(p, 6, 0x10);
}

void setPacketDiscontinuity(std::uint8_t *p, bool on)
{
    if (packetHasAdaptation(p) && p[4] > 0)
        p[5] = static_cast<std::uint8_t>(on ? p[5] | 0x80 : p[5] & 0x7F);
}

void makeNullPacket(std::uint8_t *p)
{
    std::memset(p, 0xFF, kPacketSize);
    p[0] = 0x47;
    p[1] = 0x1F;
    p[2] = 0xFF;
    p[3] = 0x10;
}

void makePcrPacket(std::uint8_t *p, int pid, int cc, std::int64_t pcr27)
{
    std::memset(p, 0xFF, kPacketSize);
    p[0] = 0x47;
    p[1] = 0;
    setPacketPid(p, pid);
    p[3] = static_cast<std::uint8_t>(0x20 | (cc & 0x0F));
    p[4] = 183;
    p[5] = 0x10;
    writePcr(p + 6, pcr27);
}

void packetizePayload(int pid, const std::uint8_t *data, std::size_t size, const std::vector<std::uint8_t> &firstAdaptation,
                      std::vector<Packet> &out)
{
    bool first = true;
    std::size_t pos = 0;
    while (pos < size || first) {
        Packet packet;
        std::uint8_t *p = packet.data();
        p[0] = 0x47;
        p[1] = first ? 0x40 : 0;
        setPacketPid(p, pid);
        std::size_t fields = first ? firstAdaptation.size() : 0;
        std::size_t room = kPacketSize - 4 - (fields ? fields + 1 : 0);
        std::size_t n = std::min(room, size - pos);
        std::size_t adaptation = kPacketSize - 4 - n; // with the length byte
        p[3] = static_cast<std::uint8_t>(adaptation ? 0x30 : 0x10);
        if (adaptation) {
            p[4] = static_cast<std::uint8_t>(adaptation - 1);
            std::size_t at = 5;
            if (fields) {
                std::memcpy(p + at, firstAdaptation.data(), fields);
                at += fields;
            } else if (adaptation > 1) {
                p[at++] = 0;
            }
            std::memset(p + at, 0xFF, 4 + adaptation - at);
        }
        if (n)
            std::memcpy(p + kPacketSize - n, data + pos, n);
        pos += n;
        first = false;
        out.push_back(packet);
    }
}

std::vector<std::uint8_t> adaptationFields(const std::uint8_t *p)
{
    if (!packetHasAdaptation(p) || p[4] == 0)
        return {};
    const int end = std::min(5 + p[4], kPacketSize);
    const int flags = p[5];
    int at = 6;
    if (flags & 0x10)
        at += 6;
    if (flags & 0x08)
        at += 6;
    if (flags & 0x04)
        at += 1;
    if ((flags & 0x02) && at < end)
        at += 1 + p[at];
    if ((flags & 0x01) && at < end)
        at += 1 + p[at];
    at = std::min(at, end);
    if (at == 6 && flags == 0)
        return {};
    return std::vector<std::uint8_t>(p + 5, p + at);
}

} // namespace tse
