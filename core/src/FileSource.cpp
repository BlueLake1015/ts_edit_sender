#include "tscore/FileSource.h"

#include "PesTools.h"
#include "tscore/TsReader.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

namespace tse {

namespace {

// Gives a table another version while its packets pass by. The CRC is corrected without knowing
// the whole section: CRCs are linear, so the changed bits can be computed on their own.
class VersionPatcher
{
public:
    void apply(std::uint8_t *p, int add)
    {
        if (!packetHasPayload(p) || packetScrambling(p))
            return;
        int off = packetPayloadOffset(p);
        if (off >= kPacketSize)
            return;
        if (packetUnitStart(p)) {
            const int start = off + 1 + p[off];
            for (int i = off + 1; i < start && i < kPacketSize; ++i)
                byte(p[i], add);
            m_position = 0;
            off = start;
        } else if (m_position < 0) {
            return;
        }
        for (int i = off; i < kPacketSize; ++i)
            byte(p[i], add);
    }

private:
    void byte(std::uint8_t &b, int add)
    {
        if (m_position < 0)
            return;
        if (m_position == 0) {
            m_table = b;
            if (b == 0xFF) {
                m_position = -1;
                return;
            }
        } else if (m_position == 1) {
            m_size = (b & 15) << 8;
        } else if (m_position == 2) {
            m_size = 3 + (m_size | b);
        } else if (m_position == 5 && m_table <= 2) {
            const std::uint8_t changed = static_cast<std::uint8_t>((b & 0xC1) | ((((b >> 1) + add) & 31) << 1));
            std::uint8_t difference = changed ^ b;
            m_crc = crc32Mpeg(&difference, 1, 0);
            const std::uint8_t zero = 0;
            for (int i = 6; i < m_size - 4; ++i)
                m_crc = crc32Mpeg(&zero, 1, m_crc);
            b = changed;
        } else if (m_position >= 6 && m_position >= m_size - 4 && m_table <= 2) {
            b = static_cast<std::uint8_t>(b ^ (m_crc >> (8 * (m_size - 1 - m_position))));
        }
        ++m_position;
        if (m_position >= 3 && m_position >= m_size)
            m_position = 0; // another section can follow
    }

    int m_position = -1;
    int m_size = 0;
    int m_table = 0;
    std::uint32_t m_crc = 0;
};

class FileSource : public PacketSource
{
public:
    FileSource(const std::vector<FileIndexPtr> &files, const FileSourceOptions &options) : m_files(files), m_options(options), m_pids(8192)
    {
        m_continuous = options.stamps == StampMode::Continuous;
        const FileRate rate = planFileRate(files, options);
        m_error = rate.error;
        if (!m_error.empty())
            return;
        m_delay = rate.delay;
        if (m_options.startPcr >= 0) // so that the first PCR gets this value in spite of the delay
            m_options.startPcr += m_delay;
        if (rate.bitrate) { // ticks per packet as a fraction, so that no rounding adds up
            m_rate = rate.bitrate;
            m_step = 188 * 8 * kSecond / m_rate;
            m_stepRest = 188 * 8 * kSecond % m_rate;
        }
        m_output.constant = options.rate != RateMode::Variable;
        m_output.bitrate = options.rate == RateMode::Source ? std::llround(m_files.front()->bitrate) : rate.bitrate;
        m_output.delay = rate.delay;
        for (const FileIndexPtr &f : m_files) {
            m_total += f->duration;
            if (options.rate == RateMode::Source) { // CBR only if all files are, and at the same rate
                const bool constant = f->master()->clockReport.constantRate && std::abs(f->bitrate - m_files.front()->bitrate) < 1e-4 * f->bitrate;
                m_output.constant = m_output.constant && constant;
            }
        }
        if (options.rate == RateMode::Source && !m_output.constant)
            m_output.bitrate = 0;
        begin(0);
    }

    bool next(TimedPacket &out) override
    {
        return m_options.rate == RateMode::Source ? read(out) : shape(out);
    }

    SourceStatus status() const override { return m_status; }
    Ticks duration() const override { return m_options.loops == 0 ? kNoTime : m_total * m_options.loops; }
    OutputRate rate() const override { return m_output; }

private:
    // The next packet of the files with the time that it has there
    bool read(TimedPacket &out)
    {
        while (m_error.empty()) {
            if (m_finished)
                return false;
            if (m_gapEnd != kNoTime) {
                if (gap(out)) {
                    m_fromGap = true;
                    return true;
                }
                continue;
            }
            const std::uint8_t *p = m_reader.next();
            if (!p) {
                if (m_reader.failed()) {
                    m_error = "Error while reading " + m_files[m_file]->path;
                    return false;
                }
                finishFile();
                continue;
            }
            const std::uint64_t n = m_reader.position() - 1;
            m_fromGap = false;
            m_number = n;
            out.time = m_start + m_clock.at(n);
            std::copy_n(p, kPacketSize, out.data.begin());
            if (m_continuous)
                restamp(out.data.data(), n);
            return true;
        }
        return false;
    }

    struct Element
    {
        const StreamInfo *stream = nullptr;
        std::size_t program = 0;
        std::size_t unit = 0;
        PesPatcher patcher;
        std::int64_t moved = 0; // the stamps of the current unit, 90 kHz
        bool known = false;     // else by the clock
    };
    struct Pid
    {
        int cc = -1;       // last one sent
        int sentCc = -1;   // last one sent, when the output has a rate of its own
        int source = -1;   // last one in the file
        int ccShift = 0;
        std::vector<Element> elements;
        std::vector<std::size_t> pcrOf;
        bool table = false;
        int versionBase = -1; // of the first file that had the table
        int versionAdd = 0;
        VersionPatcher version;
    };
    struct Program
    {
        Ticks shift = 0;      // from the time of the file to the stamps
        Ticks lastPcr = kNoTime; // on the output's time, for the gap between files
        Ticks contentEnd = kNoTime; // stamps of the last file reach up to here
        Ticks lastSent = kNoTime; // PCR in the output, when it has a rate of its own
    };

    static int masterOf(const FileIndex &f)
    {
        for (std::size_t i = 0; i < f.programs.size(); ++i)
            if (f.programs[i].clock.valid())
                return static_cast<int>(i);
        return -1;
    }

    // First and last moment of video and audio; a program without them counts from packet to packet
    static void content(const FileIndex &f, const ProgramInfo &p, Ticks &first, Ticks &end)
    {
        first = INT64_MAX;
        end = INT64_MIN;
        for (const StreamInfo &s : p.streams) {
            if (s.kind != StreamKind::Video && s.kind != StreamKind::Audio)
                continue;
            for (std::size_t i = 0; i < s.units.size() && i < 32; ++i)
                first = std::min(first, s.units[i].pts);
            for (std::size_t i = s.units.size() > 32 ? s.units.size() - 32 : 0; i < s.units.size(); ++i)
                end = std::max(end, s.units[i].pts + s.durationOf(s.units[i]));
        }
        if (first == INT64_MAX) {
            first = 0;
            end = p.clock.at(f.packets);
        }
    }

    bool begin(std::size_t file)
    {
        m_file = file;
        const FileIndex &f = *m_files[file];
        if (!m_reader.open(f.path, f.format, f.runs, m_error))
            return false;
        if (m_reader.size() != f.bytes) {
            m_error = f.name() + " has changed since it was read";
            return false;
        }
        const ProgramInfo &master = f.programs[static_cast<std::size_t>(masterOf(f))];
        m_clock = ClockCursor(&master.clock);
        m_status.item = f.name();
        const bool first = m_programs.empty();
        if (m_programs.size() < f.programs.size())
            m_programs.resize(f.programs.size());
        if (m_continuous) {
            for (std::size_t i = 0; i < f.programs.size(); ++i) {
                const ProgramInfo &p = f.programs[i];
                if (!p.clock.valid())
                    continue;
                Program &state = m_programs[i];
                if (first || state.contentEnd == kNoTime)
                    state.shift = m_options.startPcr >= 0 ? m_options.startPcr + m_start : p.clock.baseAt(0) + m_start;
                else
                    state.shift = m_pcrAtStart[i] - p.clock.at(0);
            }
            prepare(f);
        }
        return true;
    }

    void prepare(const FileIndex &f)
    {
        for (Pid &pid : m_pids) {
            pid.elements.clear();
            pid.pcrOf.clear();
            pid.table = false;
            pid.source = -1;
        }
        // Tables get another version when they are not the ones of the file before
        std::string tables;
        for (const ProgramInfo &p : f.programs) {
            tables += std::to_string(p.number) + "," + std::to_string(p.pmtPid) + "," + std::to_string(p.pcrPid) + ":";
            for (const StreamInfo &s : p.streams)
                tables += std::to_string(s.pid) + "/" + std::to_string(s.type) + "/" + std::string(s.descriptors.begin(), s.descriptors.end()) + " ";
        }
        auto known = m_knownVersion.find(tables);
        if (known == m_knownVersion.end())
            known = m_knownVersion.emplace(tables, static_cast<int>(m_knownVersion.size())).first;
        auto table = [&](int number, int version) {
            Pid &pid = m_pids[static_cast<std::size_t>(number)];
            pid.table = true;
            if (pid.versionBase < 0)
                pid.versionBase = version;
            pid.versionAdd = (pid.versionBase + known->second - version) & 31;
        };
        table(0, f.patVersion);
        for (std::size_t i = 0; i < f.programs.size(); ++i) {
            const ProgramInfo &p = f.programs[i];
            table(p.pmtPid, p.pmtVersion);
            if (!p.clock.valid())
                continue;
            if (p.pcrPid != kNullPid)
                m_pids[static_cast<std::size_t>(p.pcrPid)].pcrOf.push_back(i);
            for (const StreamInfo &s : p.streams)
                if (!s.units.empty()) {
                    Element e;
                    e.stream = &s;
                    e.program = i;
                    m_pids[static_cast<std::size_t>(s.pid)].elements.push_back(e);
                }
        }
    }

    void restamp(std::uint8_t *p, std::uint64_t n)
    {
        if (packetError(p))
            return;
        const int number = packetPid(p);
        if (number == kNullPid)
            return;
        Pid &pid = m_pids[static_cast<std::size_t>(number)];
        const FileIndex &f = *m_files[m_file];
        if (packetHasPayload(p)) {
            const int cc = packetCc(p);
            if (pid.source < 0) // go on where the file before ended; gaps inside the file stay visible
                pid.ccShift = pid.cc < 0 ? 0 : pid.cc + 1 - cc;
            pid.source = cc;
            pid.cc = (cc + pid.ccShift) & 15;
            setPacketCc(p, pid.cc);
        } else if (pid.source >= 0) {
            setPacketCc(p, packetCc(p) + pid.ccShift);
        } else if (pid.cc >= 0) {
            setPacketCc(p, pid.cc);
        }
        if (packetHasPcr(p)) {
            if (!pid.pcrOf.empty()) {
                const std::size_t i = pid.pcrOf.front();
                setPacketPcr(p, f.programs[i].clock.at(n) + m_programs[i].shift);
                m_programs[i].lastPcr = m_start + m_clock.at(n);
                setPacketDiscontinuity(p, false);
            } else {
                removePcr(p);
            }
        }
        removeOpcr(p);
        if (!pid.elements.empty()) {
            Element &e = pid.elements.front();
            const ProgramInfo &program = f.programs[e.program];
            const std::vector<PesUnit> &units = e.stream->units;
            const Ticks shift = m_programs[e.program].shift;
            if (packetUnitStart(p) && packetHasPayload(p)) {
                while (e.unit < units.size() && units[e.unit].packet < n)
                    ++e.unit;
                e.patcher.stop();
                e.known = false;
                if (e.unit < units.size() && units[e.unit].packet == n && !packetScrambling(p)) {
                    const PesUnit &u = units[e.unit];
                    const std::int64_t pts = toPts(u.pts + shift), dts = toPts(u.dts + shift);
                    e.known = u.pts != kNoTime && u.rawPts >= 0;
                    e.moved = e.known ? pts - u.rawPts : toPts(shift - program.clock.baseAt(n));
                    const int off = packetPayloadOffset(p);
                    movePesClocks(p + off, static_cast<std::size_t>(kPacketSize - off), e.moved, u.rawDts >= 0 && u.dts != kNoTime ? dts - u.rawDts : e.moved);
                    if (u.pts != kNoTime)
                        e.patcher.begin(u.rawPts >= 0, pts, u.rawDts >= 0, dts);
                }
            }
            moveSpliceTime(p, e.known ? e.moved : toPts(shift - program.clock.baseAt(n)));
            if (m_options.rate != RateMode::Source)
                dropTimeWindow(p);
        }
        if (!packetHasPayload(p) || packetScrambling(p))
            return;
        if (pid.table && pid.versionAdd)
            pid.version.apply(p, pid.versionAdd);
        const int off = packetPayloadOffset(p);
        if (pid.elements.empty())
            return;
        Element &e = pid.elements.front();
        e.patcher.apply(p + off, static_cast<std::size_t>(kPacketSize - off));
    }

    void finishFile()
    {
        const FileIndex &f = *m_files[m_file];
        const ProgramInfo &master = f.programs[static_cast<std::size_t>(masterOf(f))];
        const Ticks end = m_start + master.clock.at(f.packets);
        std::size_t following = m_file + 1;
        if (following == m_files.size()) {
            following = 0;
            ++m_status.loop;
            if (m_options.loops && m_status.loop >= m_options.loops) {
                m_finished = true;
                return;
            }
        }
        m_start = end;
        if (!m_continuous) {
            begin(following);
            return;
        }
        // The stamps of the next file must not start before those of this one end
        const FileIndex &g = *m_files[following];
        Ticks wait = 0;
        m_pcrAtStart.resize(m_programs.size(), 0);
        for (Ticks &pcr : m_pcrAtStart) // clocks of programs that this file does not have
            pcr += master.clock.at(f.packets);
        for (std::size_t i = 0; i < f.programs.size(); ++i) {
            const ProgramInfo &p = f.programs[i];
            if (!p.clock.valid())
                continue;
            Ticks first = 0, last = 0;
            content(f, p, first, last);
            m_programs[i].contentEnd = last + m_programs[i].shift;
            m_pcrAtStart[i] = p.clock.at(f.packets) + m_programs[i].shift;
            if (i < g.programs.size() && g.programs[i].clock.valid()) {
                content(g, g.programs[i], first, last);
                wait = std::max(wait, m_programs[i].contentEnd - (m_pcrAtStart[i] + first));
            }
        }
        m_following = following;
        m_gapStart = m_gapNext = end;
        m_gapEnd = end + std::min(wait, 10 * kSecond);
        m_gapStep = static_cast<Ticks>(kPacketBits * static_cast<double>(kSecond) / std::max(f.bitrate, 10000.0));
        m_gapNulls = master.clockReport.constantRate;
    }

    // Between two files: null packets at the rate of the file, and the clocks go on
    bool gap(TimedPacket &out)
    {
        while (m_gapNext < m_gapEnd) {
            const Ticks now = m_gapNext;
            m_gapNext += m_gapStep;
            out.time = now;
            const FileIndex &f = *m_files[m_file];
            for (std::size_t i = 0; i < f.programs.size(); ++i) {
                const ProgramInfo &p = f.programs[i];
                Program &state = m_programs[i];
                if (!p.clock.valid() || p.pcrPid == kNullPid || p.pcrs.empty() || (state.lastPcr != kNoTime && now - state.lastPcr < 30 * kMillisecond))
                    continue;
                state.lastPcr = now;
                const int cc = m_pids[static_cast<std::size_t>(p.pcrPid)].cc;
                makePcrPacket(out.data.data(), p.pcrPid, cc < 0 ? 0 : cc, m_pcrAtStart[i] + now - m_gapStart);
                return true;
            }
            if (m_gapNulls) {
                makeNullPacket(out.data.data());
                return true;
            }
        }
        for (Ticks &pcr : m_pcrAtStart)
            pcr += m_gapNext - m_gapStart;
        m_start = m_gapNext;
        m_gapEnd = kNoTime;
        begin(m_following);
        return false;
    }

    // CBR and VBR: takes the null packets out and gives the other ones new places
    bool shape(TimedPacket &out)
    {
        while (!m_waiting) {
            if (!read(m_head))
                return false;
            m_waiting = packetPid(m_head.data.data()) != kNullPid;
        }
        const bool constant = m_options.rate == RateMode::Constant;
        Ticks now = constant ? m_slot : std::max(m_slot, m_head.time);
        if (std::size_t program = 0; pcrDue(now, program)) {
            if (!constant)
                now = std::max(m_slot, pcrDeadline(program));
            const int pid = m_files[m_file]->programs[program].pcrPid, cc = m_pids[static_cast<std::size_t>(pid)].sentCc;
            makePcrPacket(out.data.data(), pid, cc < 0 ? 0 : cc, clockAtHead(program) + now - m_head.time - m_delay);
            pcrSent(pid, now);
        } else if (constant && m_head.time > now) {
            makeNullPacket(out.data.data());
        } else {
            out.data = m_head.data;
            std::uint8_t *p = out.data.data();
            const int pid = packetPid(p);
            if (!packetError(p)) {
                if (packetHasPcr(p)) {
                    setPacketPcr(p, packetPcr(p) + now - m_head.time - m_delay);
                    pcrSent(pid, now);
                }
                m_pids[static_cast<std::size_t>(pid)].sentCc = packetCc(p);
            }
            m_waiting = false;
        }
        out.time = now;
        m_slot = now + m_step;
        if ((m_slotRest += m_stepRest) >= m_rate) {
            m_slotRest -= m_rate;
            ++m_slot;
        }
        return true;
    }

    // Clock of a program at the packet that was read last
    Ticks clockAtHead(std::size_t program) const
    {
        if (m_fromGap)
            return m_pcrAtStart[program] + m_head.time - m_gapStart;
        return m_files[m_file]->programs[program].clock.at(m_number) + m_programs[program].shift;
    }

    // When the next PCR has to be there
    Ticks pcrDeadline(std::size_t program) const
    {
        return m_programs[program].lastSent + kPcrLimit - m_step;
    }

    // Some files have too few PCRs, and packets that wait for each other can move them too far apart
    bool pcrDue(Ticks now, std::size_t &program)
    {
        const FileIndex &f = *m_files[m_file];
        Ticks first = now;
        bool due = false;
        for (std::size_t i = 0; i < f.programs.size(); ++i) {
            const ProgramInfo &p = f.programs[i];
            if (!p.clock.valid() || p.pcrPid == kNullPid)
                continue;
            const Pid &pid = m_pids[static_cast<std::size_t>(p.pcrPid)];
            if (pid.pcrOf.empty() || pid.pcrOf.front() != i || (pid.sentCc < 0 && !pid.elements.empty()))
                continue; // the counter starts with the first packet of the PID
            Program &state = m_programs[i];
            if (state.lastSent == kNoTime)
                state.lastSent = now;
            if (pcrDeadline(i) <= first) {
                first = pcrDeadline(i);
                program = i;
                due = true;
            }
        }
        // The one that is sent now anyway is the better one, unless there is a long pause before it
        const std::uint8_t *head = m_head.data.data();
        const bool same = m_head.time <= now && packetHasPcr(head) && packetPid(head) == f.programs[program].pcrPid;
        return due && !(same && now - std::max(first, m_slot) < kMillisecond);
    }

    void pcrSent(int pid, Ticks now)
    {
        for (std::size_t i : m_pids[static_cast<std::size_t>(pid)].pcrOf)
            m_programs[i].lastSent = now;
    }

    std::vector<FileIndexPtr> m_files;
    FileSourceOptions m_options;
    bool m_continuous = true;
    bool m_finished = false;
    TsReader m_reader;
    std::size_t m_file = 0;
    ClockCursor m_clock;
    Ticks m_start = 0;  // of the current file on the output's time
    Ticks m_total = 0;
    std::vector<Pid> m_pids;
    std::vector<Program> m_programs;
    std::vector<Ticks> m_pcrAtStart;
    std::map<std::string, int> m_knownVersion;
    std::size_t m_following = 0;
    Ticks m_gapStart = 0, m_gapNext = 0, m_gapEnd = kNoTime, m_gapStep = 1;
    bool m_gapNulls = false;
    SourceStatus m_status;

    OutputRate m_output;

    // Only for CBR and VBR
    TimedPacket m_head;         // the next packet of the files...
    bool m_waiting = false;     // ...that has not been sent yet
    bool m_fromGap = false;     // where it is from
    std::uint64_t m_number = 0;
    Ticks m_slot = 0, m_step = 0, m_delay = 0;
    std::int64_t m_rate = 1, m_stepRest = 0, m_slotRest = 0;
};

} // namespace

std::unique_ptr<PacketSource> openFiles(const std::vector<FileIndexPtr> &files, const FileSourceOptions &options)
{
    return std::make_unique<FileSource>(files, options);
}

} // namespace tse
