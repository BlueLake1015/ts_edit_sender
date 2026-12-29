// Changes PTS and DTS inside PES packets
#pragma once

#include "tscore/TsPacket.h"

#include <cstring>

namespace tse {

inline void writeStamp(std::uint8_t *at, int prefix, std::int64_t stamp)
{
    at[0] = static_cast<std::uint8_t>((prefix << 4) | ((stamp >> 29) & 0x0E) | 1);
    at[1] = static_cast<std::uint8_t>(stamp >> 22);
    at[2] = static_cast<std::uint8_t>(((stamp >> 14) & 0xFE) | 1);
    at[3] = static_cast<std::uint8_t>(stamp >> 7);
    at[4] = static_cast<std::uint8_t>(((stamp << 1) & 0xFE) | 1);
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
