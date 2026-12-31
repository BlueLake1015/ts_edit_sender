#include "tscore/FileSource.h"

#include "PesTools.h"
#include "tscore/TsReader.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <set>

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
        m_repeats = files.size() > 1 || options.loops != 1;
        FileRate rate = planFileRate(files, options);
        if (rate.error.empty() && options.rate == RateMode::Source && m_continuous && std::any_of(files.begin(), files.end(), [this](const FileIndexPtr &f) { return incomplete(f); }))
            rate = makeRoom();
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
        m_output.constant = m_options.rate != RateMode::Variable;
        m_output.bitrate = m_options.rate == RateMode::Source ? std::llround(m_files.front()->bitrate) : rate.bitrate;
        m_output.delay = rate.delay;
        for (const FileIndexPtr &f : m_files) {
            m_total += f->duration;
        }
        if (m_options.rate == RateMode::Source && !constantRate()) {
            m_output.constant = false;
            m_output.bitrate = 0;
        }
        begin(0);
    }

    bool next(TimedPacket &out) override
    {
        if (!(m_options.rate == RateMode::Source ? read(out) : shape(out)))
            return false;
        if (packetHasPcr(out.data.data()) && m_continuous)
            for (std::size_t i = 0; i < m_programs.size(); ++i)
                if (Program &p = m_programs[i]; p.jump && packetPid(out.data.data()) == p.jumpPid) {
                    setPacketDiscontinuity(out.data.data(), true);
                    p.jump = false;
                }
        return true;
    }

    SourceStatus status() const override { return m_status; }
    Ticks duration() const override { return m_options.loops == 0 ? kNoTime : m_total * m_options.loops; }
    OutputRate rate() const override { return m_output; }

private:
    // Where another file follows, the last PES packet needs a PTS if the one before is long ago:
    // the first one of the other file must not be too far away from it
    static bool endsWithout(const StreamInfo &s)
    {
        if (!s.mayInsert || s.units.empty() || s.kind == StreamKind::Data || s.kind == StreamKind::Subtitle || s.units.back().rawPts >= 0 || s.units.back().sealed())
            return false;
        const auto last = std::find_if(s.units.rbegin(), s.units.rend(), [](const PesUnit &u) { return u.rawPts >= 0 || (u.flags & PesUnit::InsertStamps); });
        return last == s.units.rend() || s.units.back().pts - last->pts > 350 * kMillisecond;
    }

    bool inserts(const StreamInfo &s, std::size_t unit) const
    {
        return (s.units[unit].flags & PesUnit::InsertStamps) || (m_repeats && unit + 1 == s.units.size() && endsWithout(s));
    }

    // The standard wants a PCR every 100 ms and a PTS every 700 ms
    bool incomplete(const FileIndexPtr &f) const
    {
        return std::any_of(f->programs.begin(), f->programs.end(), [this, &f](const ProgramInfo &p) {
            if (!p.clock.valid())
                return false;
            const bool pcr = p.pcrPid != kNullPid && (p.pcrs.size() < 2 || p.clockReport.maxInterval > 100 * kMillisecond + 27);
            // From the last PCR of a file to the first one of the next
            const bool end = m_repeats && p.pcrPid != kNullPid && !p.pcrs.empty()
                && p.clock.at(f->packets) - p.clock.at(p.pcrs.back().packet) + p.clock.at(p.pcrs.front().packet) - p.clock.at(0) > 100 * kMillisecond;
            return pcr || end || std::any_of(p.streams.begin(), p.streams.end(), [this](const StreamInfo &s) {
                return (m_repeats && endsWithout(s)) || std::any_of(s.units.begin(), s.units.end(), [](const PesUnit &u) { return (u.flags & PesUnit::InsertStamps) != 0; });
            });
        });
    }

    // CBR if all files are, at the same rate
    bool constantRate() const
    {
        return std::all_of(m_files.begin(), m_files.end(), [&](const FileIndexPtr &f) {
            return f->master()->clockReport.constantRate && std::abs(f->bitrate - m_files.front()->bitrate) < 1e-4 * f->bitrate;
        });
    }

    // Packets have to be added. At a constant rate they take the place of null packets; without a
    // constant rate, or without enough null packets, they come between the others.
    FileRate makeRoom()
    {
        if (constantRate()) {
            FileSourceOptions options = m_options;
            options.rate = RateMode::Constant;
            options.bitrate = static_cast<std::int64_t>(std::ceil(m_files.front()->bitrate - 0.01));
            const FileRate rate = planFileRate(m_files, options);
            if (rate.error.empty()) {
                m_options = options;
                return rate;
            }
        }
        m_options.rate = RateMode::Variable;
        m_options.bitrate = 0;
        m_keepNulls = true;
        return planFileRate(m_files, m_options);
    }

    // The next packet of the files with the time that it has there
    bool read(TimedPacket &out)
    {
        while (m_error.empty()) {
            if (!m_extra.empty()) {
                out = m_extra.front();
                m_extra.pop_front();
                return true;
            }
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
            if (m_continuous && !restamp(out.data.data(), n, out.time))
                continue;
            return true;
        }
        return false;
    }

    struct Element
    {
        const StreamInfo *stream = nullptr;
        std::size_t program = 0;
        std::size_t unit = 0;
        std::int64_t position = 0; // of the packet in the unit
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
        bool split = false; // the last packet has become two
        Packet start{};     // the last one that began a PES packet, as it was sent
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
        bool fixed = false;   // encrypted: stamps and clock stay as they are in the file
        bool jump = false;    // the next PCR has to announce that the clock has jumped
        int jumpPid = -1;
    };

    // From the time of the file to the stamps
    Ticks shiftAt(std::size_t program, std::uint64_t packet) const
    {
        const Program &p = m_programs[program];
        return p.fixed ? m_files[m_file]->programs[program].clock.baseAt(packet) : p.shift;
    }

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
                state.fixed = p.encrypted();
                if (state.fixed && !first && p.pcrPid != kNullPid) {
                    // A new clock: its first PCR comes before everything that counts by it
                    state.jump = true;
                    state.jumpPid = p.pcrPidAt(0);
                    const int cc = m_pids[static_cast<std::size_t>(state.jumpPid)].cc;
                    TimedPacket pcr;
                    makePcrPacket(pcr.data.data(), state.jumpPid, cc < 0 ? 0 : cc, p.clock.at(0) + p.clock.baseAt(0) - m_gapStep);
                    pcr.time = m_start;
                    m_extra.push_back(pcr);
                }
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
            pid.split = false;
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
        if (known == m_knownVersion.end()) {
            known = m_knownVersion.emplace(tables, m_nextVersion).first;
            // The tables can have several versions within the file; the next file gets one after them
            int most = (f.lastPatVersion - f.patVersion) & 31;
            for (const ProgramInfo &p : f.programs)
                for (const PmtChange &c : p.pmts)
                    most = std::max(most, (c.pmt.version - p.pmtVersion) & 31);
            m_nextVersion += most + 1;
        }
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
            for (int pid : p.pmtPids)
                table(pid, p.pmtVersion);
            if (!p.clock.valid())
                continue;
            auto clockPid = [&](int number) {
                auto &of = m_pids[static_cast<std::size_t>(number)].pcrOf;
                if (number != kNullPid && std::find(of.begin(), of.end(), i) == of.end())
                    of.push_back(i);
            };
            clockPid(p.pcrPid);
            for (const StreamPart &part : p.clocks)
                clockPid(part.pid);
            for (const StreamInfo &s : p.streams) {
                if (s.units.empty())
                    continue;
                std::set<int> pids;
                for (const StreamPart &part : s.parts)
                    pids.insert(part.pid);
                for (int number : pids) {
                    Element e;
                    e.stream = &s;
                    e.program = i;
                    m_pids[static_cast<std::size_t>(number)].elements.push_back(e);
                }
            }
        }
    }

    // False: this packet is not needed any more
    bool restamp(std::uint8_t *p, std::uint64_t n, Ticks time)
    {
        if (packetError(p))
            return true;
        const int number = packetPid(p);
        if (number == kNullPid)
            return true;
        Pid &pid = m_pids[static_cast<std::size_t>(number)];
        const FileIndex &f = *m_files[m_file];
        bool gap = false, again = false; // in the counter
        if (packetHasPayload(p)) {
            const int cc = packetCc(p);
            if (pid.source < 0) // go on where the file before ended; gaps inside the file stay visible
                pid.ccShift = pid.cc < 0 ? 0 : pid.cc + 1 - cc;
            again = pid.source >= 0 && cc == pid.source;
            gap = pid.source >= 0 && !again && cc != ((pid.source + 1) & 15);
            pid.source = cc;
            if (again && pid.split)
                return false; // the packet before was sent twice, but it is not the same any more
            pid.split = false;
            pid.cc = (cc + pid.ccShift) & 15;
            setPacketCc(p, pid.cc);
            if (again && packetUnitStart(p) && !pid.elements.empty()) { // the same stamps
                const int off = packetPayloadOffset(p);
                std::copy(pid.start.begin() + off, pid.start.end(), p + off);
            }
        } else if (pid.source >= 0) {
            gap = packetCc(p) != pid.source;
            setPacketCc(p, packetCc(p) + pid.ccShift);
        } else if (pid.cc >= 0) {
            setPacketCc(p, pid.cc);
        }
        if (packetHasPcr(p)) {
            auto of = std::find_if(pid.pcrOf.begin(), pid.pcrOf.end(), [&](std::size_t i) { return f.programs[i].pcrPidAt(n) == number; });
            if (of != pid.pcrOf.end()) {
                setPacketPcr(p, f.programs[*of].clock.at(n) + shiftAt(*of, n));
                m_programs[*of].lastPcr = m_start + m_clock.at(n);
                // The clock does not jump any more, but packets that are missing still are
                if (!gap && !m_programs[*of].fixed)
                    setPacketDiscontinuity(p, false);
            } else {
                removePcr(p);
            }
        }
        removeOpcr(p);
        auto element = std::find_if(pid.elements.begin(), pid.elements.end(), [&](const Element &e) { return e.stream->carries(number, n); });
        if (element != pid.elements.end()) {
            Element &e = *element;
            const ProgramInfo &program = f.programs[e.program];
            const std::vector<PesUnit> &units = e.stream->units;
            const Ticks shift = shiftAt(e.program, n);
            if (packetHasPayload(p) && !again)
                ++e.position;
            if (packetUnitStart(p) && packetHasPayload(p) && !again) {
                while (e.unit + 1 < units.size() && units[e.unit + 1].packet <= n)
                    ++e.unit;
                if (units[e.unit].packet == n)
                    e.position = 0;
                else if (n < units[e.unit].packet || n > units[e.unit].lastPacket)
                    e.known = false;
                e.patcher.stop();
            }
            splicing(e, p, e.known ? e.moved : toPts(shift - program.clock.baseAt(n)));
            if (packetUnitStart(p) && packetHasPayload(p) && !again && !packetScrambling(p) && units[e.unit].packet == n) {
                const PesUnit &u = units[e.unit];
                const std::int64_t pts = u.pts != kNoTime ? toPts(u.pts + shift) : 0, dts = u.dts != kNoTime ? toPts(u.dts + shift) : 0;
                e.known = u.pts != kNoTime && u.rawPts >= 0;
                const std::int64_t before = toPts(shift - program.clock.baseAt(n));
                e.moved = e.known ? pts - u.rawPts : before;
                if (e.moved != before)
                    moveSpliceTime(p, e.moved - before);
                const int off = packetPayloadOffset(p);
                movePesClocks(p + off, static_cast<std::size_t>(kPacketSize - off), e.moved, u.rawDts >= 0 && u.dts != kNoTime ? dts - u.rawDts : e.moved);
                if (inserts(*e.stream, e.unit)) {
                    const std::vector<Packet> packets = withStamps(p, u, pts, dts);
                    if (!packets.empty()) {
                        std::copy(packets[0].begin(), packets[0].end(), p);
                        setPacketCc(p, pid.cc);
                        pid.split = true;
                        for (std::size_t i = 1; i < packets.size(); ++i) {
                            TimedPacket more;
                            more.data = packets[i];
                            more.time = time;
                            ++pid.ccShift;
                            pid.cc = (pid.cc + 1) & 15;
                            setPacketCc(more.data.data(), pid.cc);
                            m_extra.push_back(more);
                        }
                        return true;
                    }
                }
                if (u.pts != kNoTime)
                    e.patcher.begin(u.rawPts >= 0, pts, u.rawDts >= 0, dts);
            }
            if (m_options.rate != RateMode::Source)
                dropTimeWindow(p);
        }
        if (!packetHasPayload(p) || packetScrambling(p))
            return true;
        if (pid.table && pid.versionAdd)
            pid.version.apply(p, pid.versionAdd);
        if (element != pid.elements.end() && !again) {
            const int off = packetPayloadOffset(p);
            element->patcher.apply(p + off, static_cast<std::size_t>(kPacketSize - off));
            if (packetUnitStart(p))
                std::copy_n(p, kPacketSize, pid.start.begin());
        }
        return true;
    }

    // Packets that are added make the count down to a splicing point wrong, and the end of the file
    // can come before the point
    void splicing(const Element &e, std::uint8_t *p, std::int64_t moved)
    {
        if (const int at = countdownAt(p)) {
            const std::vector<PesUnit> &units = e.stream->units;
            auto plain = [&](std::size_t k) { return !inserts(*e.stream, k); };
            if (e.unit < units.size() && followCountdown(units, e.unit, e.position, static_cast<std::int8_t>(p[at]), 0, units.size(), plain) == Splicing::Changed)
                dropCountdown(p);
        }
        moveSpliceTime(p, moved);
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
            m_programs[i].contentEnd = last + shiftAt(i, f.packets);
            m_pcrAtStart[i] = p.clock.at(f.packets) + shiftAt(i, f.packets);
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
                const int pcrPid = p.pcrPidAt(f.packets);
                if (!p.clock.valid() || pcrPid == kNullPid || p.pcrs.empty() || (state.lastPcr != kNoTime && now - state.lastPcr < 30 * kMillisecond))
                    continue;
                state.lastPcr = now;
                const int cc = m_pids[static_cast<std::size_t>(pcrPid)].cc;
                makePcrPacket(out.data.data(), pcrPid, cc < 0 ? 0 : cc, m_pcrAtStart[i] + now - m_gapStart);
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
            m_waiting = m_keepNulls || packetPid(m_head.data.data()) != kNullPid;
        }
        const bool constant = m_options.rate == RateMode::Constant;
        Ticks now = constant ? m_slot : std::max(m_slot, m_head.time);
        const bool again = m_onlyPcr && m_head.time <= now; // at a very low rate a PCR is always due; then every other slot is for the rest
        m_onlyPcr = false;
        if (std::size_t program = 0; !again && pcrDue(now, program)) {
            m_onlyPcr = true;
            if (!constant)
                now = std::max(m_slot, pcrDeadline(program));
            const int pid = pcrPid(program), cc = m_pids[static_cast<std::size_t>(pid)].sentCc;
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
        return m_files[m_file]->programs[program].clock.at(m_number) + shiftAt(program, m_number);
    }

    // Of a program at the packet that was read last
    int pcrPid(std::size_t program) const { return m_files[m_file]->programs[program].pcrPidAt(m_fromGap ? m_files[m_file]->packets : m_number); }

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
            const int number = pcrPid(i);
            const Pid &pid = m_pids[static_cast<std::size_t>(number)];
            const auto of = std::find_if(pid.pcrOf.begin(), pid.pcrOf.end(), [&](std::size_t k) { return pcrPid(k) == number; });
            if (of == pid.pcrOf.end() || *of != i || (pid.sentCc < 0 && !pid.elements.empty()))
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
        const bool same = m_head.time <= now && packetHasPcr(head) && packetPid(head) == pcrPid(program);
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
    bool m_repeats = false; // something follows the end of a file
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
    int m_nextVersion = 0;
    std::deque<TimedPacket> m_extra; // to be sent before the file goes on
    std::size_t m_following = 0;
    Ticks m_gapStart = 0, m_gapNext = 0, m_gapEnd = kNoTime, m_gapStep = 1;
    bool m_gapNulls = false;
    SourceStatus m_status;

    OutputRate m_output;

    // Only for CBR and VBR
    TimedPacket m_head;         // the next packet of the files...
    bool m_waiting = false;     // ...that has not been sent yet
    bool m_onlyPcr = false;     // the last packet had nothing else
    bool m_keepNulls = false;   // the rate of the file with packets that were missing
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
