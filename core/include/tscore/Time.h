// Time in transport streams. Everything inside tscore is counted in ticks of 27 MHz.
#pragma once

#include <cstdint>
#include <string>

namespace tse {

using Ticks = std::int64_t;

inline constexpr Ticks kSecond = 27'000'000;
inline constexpr Ticks kMillisecond = kSecond / 1000;
inline constexpr Ticks kNoTime = INT64_MIN;
inline constexpr std::int64_t kPtsWrap = std::int64_t{1} << 33;
inline constexpr std::int64_t kPcrWrap = kPtsWrap * 300;
inline constexpr double kPacketBits = 188 * 8;

// Value in [0, wrap)
inline std::int64_t wrapped(std::int64_t value, std::int64_t wrap)
{
    value %= wrap;
    return value < 0 ? value + wrap : value;
}

// Shortest way from b to a on a counter that wraps, in [-wrap/2, wrap/2)
inline std::int64_t wrapDiff(std::int64_t a, std::int64_t b, std::int64_t wrap)
{
    std::int64_t d = wrapped(a - b, wrap);
    return d >= wrap / 2 ? d - wrap : d;
}

// 90 kHz counter value of a time
inline std::int64_t toPts(Ticks t)
{
    std::int64_t w = wrapped(t, kPcrWrap);
    return wrapped((w + 150) / 300, kPtsWrap);
}

inline double toSeconds(Ticks t) { return static_cast<double>(t) / static_cast<double>(kSecond); }
inline Ticks fromSeconds(double s) { return static_cast<Ticks>(s * static_cast<double>(kSecond) + (s < 0 ? -0.5 : 0.5)); }

// "00:01:02.345"
std::string formatTime(Ticks t);
// "83.5", "01:23.5" or "00:01:23.500"
bool parseTime(const std::string &text, Ticks &out);

} // namespace tse
