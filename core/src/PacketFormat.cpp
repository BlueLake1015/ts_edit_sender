#include "tscore/PacketFormat.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace tse {

namespace {

// Numbers of GF(256) with x^8 + x^4 + x^3 + x^2 + 1, as DVB, ISDB and ATSC use them
struct Field
{
    std::array<std::uint8_t, 512> exp{};
    std::array<int, 256> log{};
    Field()
    {
        int x = 1;
        for (int i = 0; i < 255; ++i) {
            exp[static_cast<std::size_t>(i)] = exp[static_cast<std::size_t>(i + 255)] = static_cast<std::uint8_t>(x);
            log[static_cast<std::size_t>(x)] = i;
            x <<= 1;
            if (x & 0x100)
                x ^= 0x11D;
        }
    }
    std::uint8_t power(int n) const { return exp[static_cast<std::size_t>(((n % 255) + 255) % 255)]; }
    std::uint8_t mul(std::uint8_t a, std::uint8_t b) const { return a && b ? exp[static_cast<std::size_t>(log[a] + log[b])] : std::uint8_t{0}; }
    std::uint8_t div(std::uint8_t a, std::uint8_t b) const { return a ? exp[static_cast<std::size_t>(log[a] + 255 - log[b])] : std::uint8_t{0}; }
};
const Field &field()
{
    static const Field f;
    return f;
}

// A shortened code: 'data' bytes and 'parity' bytes, the roots of its polynomial are 2^0, 2^1, ...
class ReedSolomon
{
    using Rest = std::array<std::uint64_t, 3>; // parity bytes, the first one on top

public:
    ReedSolomon(int data, int parity) : m_data(data), m_parity(parity)
    {
        const Field &f = field();
        std::vector<std::uint8_t> g{1}; // highest power first
        for (int i = 0; i < parity; ++i) {
            g.push_back(0);
            for (std::size_t k = g.size() - 1; k > 0; --k)
                g[k] = static_cast<std::uint8_t>(g[k] ^ f.mul(g[k - 1], f.power(i)));
        }
        for (int b = 0; b < 256; ++b) {
            Rest r{};
            for (int k = 0; k < parity; ++k)
                r[static_cast<std::size_t>(k / 8)] |= std::uint64_t{f.mul(static_cast<std::uint8_t>(b), g[static_cast<std::size_t>(k + 1)])} << (56 - k % 8 * 8);
            m_steps[0][static_cast<std::size_t>(b)] = r;
        }
        for (std::size_t n = 1; n < 4; ++n) // the same byte with n more behind it
            for (std::size_t b = 0; b < 256; ++b) {
                const Rest &r = m_steps[n - 1][b], &x = m_steps[0][r[0] >> 56];
                m_steps[n][b] = {(r[0] << 8 | r[1] >> 56) ^ x[0], (r[1] << 8 | r[2] >> 56) ^ x[1], (r[2] << 8) ^ x[2]};
            }
    }

    // Four bytes at a time; every packet of a file goes through this
    void encode(const std::uint8_t *data, std::uint8_t *out) const
    {
        Rest r{};
        auto step = [&](std::uint32_t four) {
            const std::uint32_t v = four ^ static_cast<std::uint32_t>(r[0] >> 32);
            const Rest &a = m_steps[3][v >> 24], &b = m_steps[2][(v >> 16) & 255], &c = m_steps[1][(v >> 8) & 255], &d = m_steps[0][v & 255];
            r = {(r[0] << 32 | r[1] >> 32) ^ a[0] ^ b[0] ^ c[0] ^ d[0], (r[1] << 32 | r[2] >> 32) ^ a[1] ^ b[1] ^ c[1] ^ d[1], (r[2] << 32) ^ a[2] ^ b[2] ^ c[2] ^ d[2]};
        };
        // Zeros in front change nothing
        int at = m_data % 4;
        std::uint32_t first = 0;
        for (int i = 0; i < at; ++i)
            first = first << 8 | data[i];
        if (at)
            step(first);
        for (; at < m_data; at += 4)
            step(std::uint32_t{data[at]} << 24 | std::uint32_t{data[at + 1]} << 16 | std::uint32_t{data[at + 2]} << 8 | data[at + 3]);
        for (int k = 0; k < m_parity; ++k)
            out[k] = static_cast<std::uint8_t>(r[static_cast<std::size_t>(k / 8)] >> (56 - k % 8 * 8));
    }

    bool fits(const std::uint8_t *code) const
    {
        std::uint8_t parity[kMaxParity];
        encode(code, parity);
        return std::memcmp(parity, code + m_data, static_cast<std::size_t>(m_parity)) == 0;
    }

    int repair(std::uint8_t *code) const
    {
        const Field &f = field();
        const int length = m_data + m_parity;
        std::uint8_t syndrome[kMaxParity] = {};
        bool wrong = false;
        for (int i = 0; i < m_parity; ++i) {
            std::uint8_t s = 0;
            for (int k = 0; k < length; ++k)
                s = static_cast<std::uint8_t>(f.mul(s, f.power(i)) ^ code[k]);
            syndrome[i] = s;
            wrong = wrong || s;
        }
        if (!wrong)
            return 0;
        // Berlekamp-Massey: the polynomial whose roots tell where the errors are, lowest power first
        std::array<std::uint8_t, kMaxParity + 1> where{1}, before{1};
        int errors = 0, gap = 1;
        std::uint8_t last = 1;
        for (int i = 0; i < m_parity; ++i) {
            std::uint8_t d = syndrome[i];
            for (int k = 1; k <= errors; ++k)
                d = static_cast<std::uint8_t>(d ^ f.mul(where[static_cast<std::size_t>(k)], syndrome[i - k]));
            if (!d) {
                ++gap;
                continue;
            }
            const auto kept = where;
            const std::uint8_t factor = f.div(d, last);
            for (int k = gap; k <= m_parity; ++k)
                where[static_cast<std::size_t>(k)] = static_cast<std::uint8_t>(where[static_cast<std::size_t>(k)] ^ f.mul(factor, before[static_cast<std::size_t>(k - gap)]));
            if (2 * errors <= i) {
                errors = i + 1 - errors;
                before = kept;
                last = d;
                gap = 1;
            } else {
                ++gap;
            }
        }
        if (2 * errors > m_parity)
            return -1;
        std::uint8_t values[kMaxParity] = {}; // for the size of the errors
        for (int i = 0; i < m_parity; ++i)
            for (int k = 0; k <= std::min(i, errors); ++k)
                values[i] = static_cast<std::uint8_t>(values[i] ^ f.mul(where[static_cast<std::size_t>(k)], syndrome[i - k]));
        auto at = [&](const std::uint8_t *p, int size, int step, int x) { // p(2^x), every 'step'th power
            std::uint8_t v = 0;
            for (int k = 0; k < size; k += step)
                v = static_cast<std::uint8_t>(v ^ f.mul(p[k], f.power(x * k)));
            return v;
        };
        std::vector<std::pair<int, std::uint8_t>> changes;
        for (int position = 0; position < length; ++position) {
            const int power = length - 1 - position;
            if (at(where.data(), errors + 1, 1, -power))
                continue;
            const std::uint8_t slope = at(where.data() + 1, errors, 2, -power);
            if (!slope)
                return -1;
            changes.emplace_back(position, f.mul(f.power(power), f.div(at(values, m_parity, 1, -power), slope)));
        }
        if (static_cast<int>(changes.size()) != errors)
            return -1;
        for (const auto &c : changes)
            code[c.first] = static_cast<std::uint8_t>(code[c.first] ^ c.second);
        if (fits(code))
            return errors;
        for (const auto &c : changes)
            code[c.first] = static_cast<std::uint8_t>(code[c.first] ^ c.second);
        return -1;
    }

private:
    int m_data;
    int m_parity;
    std::array<std::array<Rest, 256>, 4> m_steps{};
};

// ATSC does not send the sync byte, so its parity does not include it
const ReedSolomon &codeOf(int size)
{
    static const ReedSolomon dvb(188, 16), atsc(187, 20);
    return size == 208 ? atsc : dvb;
}
int firstOf(int size) { return size == 208 ? 1 : 0; }

} // namespace

bool packetSizeKnown(int size) { return size == 188 || size == 192 || size == 204 || size == 208; }

void makeParity(const std::uint8_t *packet, int size, std::uint8_t *parity) { codeOf(size).encode(packet + firstOf(size), parity); }

bool parityFits(const std::uint8_t *packet, int size) { return codeOf(size).fits(packet + firstOf(size)); }

int repairPacket(std::uint8_t *packet, int size) { return codeOf(size).repair(packet + firstOf(size)); }

void randomizePacket(std::uint8_t *packet, int phase)
{
    // 1 + x^14 + x^15, started anew with every inverted sync byte. It runs on during the other
    // sync bytes but leaves them alone.
    constexpr std::size_t kPeriod = 8 * kPacketSize - 1;
    static const std::array<std::uint8_t, kPeriod> sequence = [] {
        std::array<std::uint8_t, kPeriod> s{};
        unsigned state = 0x00A9; // 100101010000000, the first bit in bit 0
        for (std::uint8_t &byte : s)
            for (int i = 0; i < 8; ++i) {
                const unsigned bit = ((state >> 13) ^ (state >> 14)) & 1;
                state = ((state << 1) | bit) & 0x7FFF;
                byte = static_cast<std::uint8_t>((byte << 1) | bit);
            }
        return s;
    }();
    const std::uint8_t *mix = sequence.data() + phase * kPacketSize;
    for (int i = 1; i < kPacketSize; ++i)
        packet[i] = static_cast<std::uint8_t>(packet[i] ^ mix[i - 1]);
    packet[0] = 0x47;
}

} // namespace tse
