// At which rate can files be sent whose packets stay in their order?
#include "tscore/FileSource.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace tse {

namespace {

constexpr double kTicks = static_cast<double>(kSecond);
constexpr Ticks kMaxDelay = 500 * kMillisecond; // most that is added between clock and stamps
constexpr Ticks kReserve = 50 * kMillisecond;   // between the arrival of a frame and its decoding, if the file has it

// PCRs a second and program, when they have to be added: they come with the last slot before the limit
double pcrPackets(double bitrate)
{
    const double slot = kPacketBits / bitrate, limit = static_cast<double>(kPcrLimit) / kTicks;
    return std::max(26.0, 1 / (slot * std::max(1.0, std::floor(limit / slot + 1e-9))));
}

// How long the last packet of a frame may wait before the frame is late
struct Deadline
{
    std::uint64_t packet = 0;
    Ticks slack = 0;
};

struct Load
{
    const FileIndex *file = nullptr;
    const ClockMap *clock = nullptr;
    std::vector<Deadline> deadlines;
};

struct Played
{
    double late = -1e18;  // of the latest frame, in ticks
    double longest = 0;   // time that a packet has waited
};

class Planner
{
public:
    Planner(const std::vector<FileIndexPtr> &files, bool repeats) : m_repeats(repeats)
    {
        for (const FileIndexPtr &f : files) {
            Load load;
            load.file = f.get();
            load.clock = &f->master()->clock;
            double programs = 0, sparse = 0;
            for (const ProgramInfo &p : f->programs) {
                if (!p.clock.valid())
                    continue;
                ++programs;
                sparse += !p.clockReport.averageInterval || p.clockReport.averageInterval > kPcrLimit - 2 * kMillisecond;
                for (const StreamInfo &s : p.streams) {
                    ClockCursor clock(&p.clock);
                    for (const PesUnit &u : s.units) {
                        m_added += (u.flags & PesUnit::InsertStamps) != 0;
                        if (u.dts != kNoTime) // what is late in the file cannot get better here
                            load.deadlines.push_back({u.lastPacket, std::max<Ticks>(u.dts - clock.at(u.lastPacket) - kReserve, 0)});
                    }
                }
            }
            std::sort(load.deadlines.begin(), load.deadlines.end(), [](const Deadline &a, const Deadline &b) { return a.packet < b.packet; });
            m_programs = std::max(m_programs, programs);
            m_sparse = std::max(m_sparse, sparse);
            m_packets += static_cast<double>(f->packets - f->nullPackets);
            m_time += static_cast<double>(load.clock->at(f->packets));
            m_loads.push_back(std::move(load));
        }
        m_added = m_time > 0 ? m_added * kTicks / m_time : 0;
    }

    bool valid() const { return m_time > 0 && m_packets > 0; }
    double payload() const { return m_packets * kPacketBits * kTicks / m_time; }

    // What has to be set between clock and stamps at this rate; infinite if the rate is too low
    double delay(double bitrate) const
    {
        // Below the average more and more would be waiting
        double rest = bitrate - (pcrPackets(bitrate) * m_sparse + m_added) * kPacketBits;
        if (rest < payload() * (1 - 2e-6))
            return HUGE_VAL;
        Played p = play(kPacketBits * kTicks / rest);
        if (p.longest > 10.0 * kMillisecond && m_programs > m_sparse) {
            // Waiting packets move the PCRs apart, so that others have to be added
            rest = bitrate - (pcrPackets(bitrate) * m_programs + m_added) * kPacketBits;
            if (rest < payload())
                return HUGE_VAL;
            p = play(kPacketBits * kTicks / rest);
        }
        const double late = p.late + 2 * kPacketBits * kTicks / bitrate; // the grid of the slots, and a PCR in between
        return late > 0 ? late + 5.0 * kMillisecond : 0;
    }

    // A rate that does not have to be used up completely
    double comfortable() const { return std::max((payload() + (26 * m_programs + m_added) * kPacketBits) * 1.02, payload() + 100'000 * m_programs); }

    // The lowest rate with at most this delay
    double lowest(double limit) const
    {
        double low = payload() * 0.98, high = payload() * 1.05;
        while (delay(high) > limit && high < 1000 * payload()) {
            low = high;
            high *= 1.25;
        }
        for (int i = 0; i < 8; ++i) {
            const double middle = (low + high) / 2;
            (delay(middle) <= limit ? high : low) = middle;
        }
        return high;
    }

private:
    // One packet after the other through a line with this rate
    Played play(double step) const
    {
        Played result;
        double start = 0, free = 0;
        for (int pass = 0; pass < (m_repeats ? 2 : 1); ++pass) {
            for (const Load &load : m_loads) {
                ClockCursor clock(load.clock);
                auto deadline = load.deadlines.begin();
                for (std::uint64_t n = 0; n < load.file->packets; ++n) {
                    if (load.file->isNull(n))
                        continue;
                    const double due = start + static_cast<double>(clock.at(n)), sent = std::max(due, free), wait = sent - due;
                    free = sent + step;
                    result.longest = std::max(result.longest, wait);
                    for (; deadline != load.deadlines.end() && deadline->packet <= n; ++deadline)
                        result.late = std::max(result.late, wait - static_cast<double>(deadline->slack));
                }
                start += static_cast<double>(load.clock->at(load.file->packets));
            }
            if (free <= start + 2 * step)
                break; // nothing is left over: the next pass would be like this one
        }
        return result;
    }

    bool m_repeats;
    std::vector<Load> m_loads;
    double m_programs = 0, m_sparse = 0, m_packets = 0, m_time = 0;
    double m_added = 0; // packets a second for stamps that are missing in the files
};

} // namespace

FileRate planFileRate(const std::vector<FileIndexPtr> &files, const FileSourceOptions &options)
{
    FileRate result;
    if (files.empty()) {
        result.error = "No file";
        return result;
    }
    for (const FileIndexPtr &f : files)
        if (!f->master()) {
            result.error = f->name() + " has no clock";
            return result;
        }
    if (options.rate == RateMode::Source)
        return result;
    if (options.stamps == StampMode::Original) {
        result.error = "Every bit can only stay as it is at the rate of the file; CBR and VBR need new PCRs";
        return result;
    }
    const Planner planner(files, options.loops != 1);
    if (!planner.valid()) {
        result.error = "The files are too short";
        return result;
    }
    result.payload = planner.payload();
    if (options.rate == RateMode::Variable && options.bitrate <= 0)
        return result;

    double rate = static_cast<double>(options.bitrate), delay = HUGE_VAL;
    if (rate > 0) {
        delay = planner.delay(rate);
        if (delay > static_cast<double>(kMaxDelay)) {
            char text[200];
            std::snprintf(text, sizeof text, "%.3f Mbit/s is too low: %s at least %.3f Mbit/s, the average is %.3f Mbit/s", rate / 1e6,
                          files.size() > 1 ? "these files need" : "this file needs", std::ceil(planner.lowest(static_cast<double>(kMaxDelay)) / 1000) / 1000, result.payload / 1e6);
            result.error = text;
            return result;
        }
    } else {
        // The rate of the files if it is constant
        double source = 0;
        const bool constant = std::all_of(files.begin(), files.end(), [&](const FileIndexPtr &f) {
            source = std::max(source, f->bitrate);
            return f->master()->clockReport.constantRate;
        });
        if (constant) {
            rate = std::ceil(source - 0.01);
            delay = planner.delay(rate);
        }
        if (delay > static_cast<double>(kMaxDelay)) {
            rate = std::ceil(std::max(planner.lowest(200.0 * kMillisecond) * 1.01, planner.comfortable()) / 10000) * 10000;
            delay = planner.delay(rate);
        }
    }
    result.bitrate = static_cast<std::int64_t>(rate);
    result.delay = static_cast<Ticks>(std::clamp(delay, 0.0, static_cast<double>(kMaxDelay)));
    return result;
}

} // namespace tse
