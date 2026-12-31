// Reads the headers of elementary streams
#pragma once

#include "tscore/EsParser.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace tse {

// Bits of a NAL unit without the emulation prevention bytes
class BitReader
{
public:
    BitReader(const std::uint8_t *data, std::size_t size, bool nal = true)
    {
        m_data.reserve(std::min<std::size_t>(size, 1024));
        int zeros = 0;
        for (std::size_t i = 0; i < size && m_data.size() < 1024; ++i) {
            if (nal && zeros >= 2 && data[i] == 3) {
                zeros = 0;
                continue;
            }
            zeros = data[i] == 0 ? zeros + 1 : 0;
            m_data.push_back(data[i]);
        }
    }
    unsigned bits(int n)
    {
        unsigned v = 0;
        while (n-- > 0) {
            unsigned bit = 0;
            if (m_pos / 8 < m_data.size())
                bit = (m_data[m_pos / 8] >> (7 - m_pos % 8)) & 1u;
            else
                m_over = true;
            v = (v << 1) | bit;
            ++m_pos;
        }
        return v;
    }
    bool flag() { return bits(1) != 0; }
    void skip(int n) { m_pos += static_cast<std::size_t>(n); }
    unsigned ue()
    {
        int zeros = 0;
        while (!flag()) {
            if (m_over || ++zeros > 31)
                return 0;
        }
        return zeros ? (1u << zeros) - 1 + bits(zeros) : 0;
    }
    int se()
    {
        unsigned v = ue();
        return v & 1 ? static_cast<int>((v + 1) / 2) : -static_cast<int>(v / 2);
    }
    void align() { m_pos = (m_pos + 7) / 8 * 8; }
    bool ok() const { return !m_over && m_pos <= m_data.size() * 8; }

private:
    std::vector<std::uint8_t> m_data;
    std::size_t m_pos = 0;
    bool m_over = false;
};

// Position after the next 00 00 01, or size
inline std::size_t nextStartCode(const std::uint8_t *d, std::size_t size, std::size_t from)
{
    std::size_t i = from + 2;
    while (i < size) {
        const void *hit = std::memchr(d + i, 1, size - i);
        if (!hit)
            return size;
        i = static_cast<std::size_t>(static_cast<const std::uint8_t *>(hit) - d);
        if (d[i - 1] == 0 && d[i - 2] == 0)
            return i + 1;
        ++i;
    }
    return size;
}

// Bytes of the NAL unit that begins at 'at'. 'complete' tells whether its end is in the data.
inline std::size_t nalSize(const std::uint8_t *d, std::size_t size, std::size_t at, bool &complete)
{
    std::size_t end = nextStartCode(d, size, at);
    complete = end < size;
    return (complete ? end - 3 : size) - at;
}

inline void setRate(VideoFormat &f, unsigned timeScale, unsigned units)
{
    if (!timeScale || !units)
        return;
    double fps = static_cast<double>(timeScale) / units;
    if (fps < 1 || fps > 300)
        return;
    f.fpsNum = static_cast<int>(timeScale);
    f.fpsDen = static_cast<int>(units);
}

inline std::string levelText(int major, int minor) { return minor ? std::to_string(major) + "." + std::to_string(minor) : std::to_string(major); }

} // namespace tse
