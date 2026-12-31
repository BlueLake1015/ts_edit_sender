#include "Standard.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>

namespace test {

namespace {

constexpr double kClock = 27e6;
constexpr std::int64_t kWrap33 = std::int64_t{1} << 33, kWrapPcr = kWrap33 * 300;

std::int64_t distance(std::int64_t a, std::int64_t b, std::int64_t wrap) { return ((a - b) % wrap + wrap + wrap / 2) % wrap - wrap / 2; }

std::uint32_t crcOf(const Bytes &d)
{
    std::uint32_t c = 0xFFFFFFFFu;
    for (std::uint8_t b : d) {
        c ^= static_cast<std::uint32_t>(b) << 24;
        for (int k = 0; k < 8; ++k)
            c = c & 0x80000000u ? (c << 1) ^ 0x04C11DB7u : c << 1;
    }
    return c;
}

// A buffer that runs empty at a constant rate
struct Leaky
{
    double fill = 0, time = 0, highest = 0;
    bool used = false;
    // 'bytes' come evenly from 'from' to 'to'
    double put(double bytes, double from, double to, double bytesPerSecond)
    {
        if (used)
            fill = std::max(0.0, fill - (from - time) * bytesPerSecond);
        used = true;
        fill = std::max(0.0, fill + bytes - (to - from) * bytesPerSecond);
        time = to;
        highest = std::max(highest, fill);
        return fill;
    }
};

struct Unit // a PES packet
{
    std::uint64_t first = 0, last = 0;
    std::int64_t pts = -1, dts = -1;
    std::size_t bytes = 0, length = 0, payload = 0;
    int id = 0;
    Bytes sound; // without the header
};

struct Section_
{
    Bytes data;
    std::uint64_t packet = 0;
};

struct Es
{
    int type = 0;
    Bytes descriptors;
};

struct Table
{
    int pcrPid = 0x1FFF;
    std::map<int, Es> streams;
    std::set<int> keys;
    Bytes section;
};

bool isVideo(int type) { return type == 1 || type == 2 || type == 0x10 || type == 0x1B || type == 0x24 || type == 0x33; }
bool isAudio(int type) { return type == 3 || type == 4 || type == 0x0F || type == 0x11 || type == 0x81; }

class Checker
{
public:
    Checker(const Bytes &s, const Rules &rules) : m_s(s), m_rules(rules), m_count(s.size() / 188) {}

    Verdict run()
    {
        if (m_s.size() % 188)
            bad("size is not a multiple of 188");
        for (std::uint64_t n = 0; n < m_count; ++n)
            packet(m_s.data() + n * 188, n);
        clocks();
        streams();
        tables();
        keys();
        countdown();
        for (const auto &[what, where] : m_bad)
            m_result.violations.push_back(what + " (" + std::to_string(where.first) + "x, " + where.second + ")");
        return m_result;
    }

private:
    void bad(const std::string &what, const std::string &where = {})
    {
        auto &b = m_bad[what];
        if (!b.first++)
            b.second = where;
    }
    static std::string at(int pid, std::uint64_t n) { return "PID " + std::to_string(pid) + ", packet " + std::to_string(n); }

    void packet(const std::uint8_t *p, std::uint64_t n)
    {
        if (p[0] != 0x47)
            return bad("sync byte", std::to_string(n));
        const int pid = ((p[1] & 31) << 8) | p[2], control = (p[3] >> 4) & 3, cc = p[3] & 15;
        if (pid == 0x1FFF)
            return;
        ++m_packets[pid];
        if (!control)
            return bad("adaptation_field_control is 0", at(pid, n));
        std::size_t off = 4;
        bool announced = false;
        if (control & 2) {
            off = 5u + p[4];
            if (control == 3 ? p[4] > 182 : p[4] != 183)
                return bad("adaptation_field_length", at(pid, n));
            if (p[4]) {
                announced = p[5] & 0x80;
                std::size_t end = 6;
                if (p[5] & 0x10) {
                    const std::int64_t base = (static_cast<std::int64_t>(p[6]) << 25) | (p[7] << 17) | (p[8] << 9) | (p[9] << 1) | (p[10] >> 7);
                    const int extension = ((p[10] & 1) << 8) | p[11];
                    if (extension > 299 || (p[10] & 0x7E) != 0x7E)
                        bad("PCR fields", at(pid, n));
                    m_pcr[pid].push_back({n, base * 300 + extension, announced});
                    end += 6;
                }
                end += p[5] & 0x08 ? 6 : 0;
                if (p[5] & 0x04) {
                    if (end < off && (control & 1))
                        m_splice[pid].push_back({m_payloads[pid].size(), static_cast<std::int8_t>(p[end])});
                    ++end;
                } else if ((p[5] & 0x01) && end + 1 < off && !(p[5] & 0x02) && (p[end + 1] & 0x20)) {
                    bad("DTS_next_AU without splicing_point_flag", at(pid, n));
                }
                if (p[5] & 0x02)
                    end += 1u + p[std::min<std::size_t>(end, 187)];
                if (p[5] & 0x01)
                    end += 1u + p[std::min<std::size_t>(end, 187)];
                if (end > off)
                    bad("adaptation field is too short for its content", at(pid, n));
                for (std::size_t i = end; i < off; ++i)
                    if (p[i] != 0xFF) {
                        bad("stuffing is not 0xFF", at(pid, n));
                        break;
                    }
            }
        }
        // The counter
        auto last = m_cc.find(pid);
        bool repeated = false;
        if (last != m_cc.end() && !announced) {
            if (control & 1) {
                repeated = cc == last->second && !m_repeated[pid];
                if (repeated && !std::equal(p + off, p + 188, m_last[pid].begin(), m_last[pid].end()))
                    bad("a repeated packet has other content", at(pid, n));
                if (!repeated && cc != ((last->second + 1) & 15))
                    bad("continuity_counter", at(pid, n));
            } else if (cc != last->second) {
                bad("continuity_counter without payload", at(pid, n));
            }
        }
        if (!(control & 1)) {
            if (last == m_cc.end())
                m_cc[pid] = cc;
            return;
        }
        m_cc[pid] = cc;
        m_repeated[pid] = repeated;
        if (repeated)
            return;
        m_last[pid].assign(p + off, p + 188);
        m_payloads[pid].push_back({n, (p[1] & 0x40) != 0});
        if (p[3] >> 6) {
            m_scrambled.insert(pid);
            return;
        }
        if (pid <= 1 || pid == 0x11 || m_pmtPids.count(pid))
            sections(pid, p + off, 188 - off, p[1] & 0x40, n);
        else
            pes(pid, p + off, 188 - off, p[1] & 0x40, n);
    }

    void sections(int pid, const std::uint8_t *p, std::size_t size, bool start, std::uint64_t n)
    {
        Section_ &s = m_open[pid];
        auto take = [&](const std::uint8_t *d, std::size_t bytes) {
            s.data.insert(s.data.end(), d, d + bytes);
            while (s.data.size() >= 3) {
                if (s.data[0] == 0xFF) {
                    s.data.clear();
                    break;
                }
                const std::size_t total = 3u + (((s.data[1] & 15u) << 8) | s.data[2]);
                if (s.data.size() < total)
                    break;
                section(pid, Bytes(s.data.begin(), s.data.begin() + static_cast<std::ptrdiff_t>(total)), n);
                s.data.erase(s.data.begin(), s.data.begin() + static_cast<std::ptrdiff_t>(total));
            }
        };
        if (start) {
            const std::size_t pointer = p[0];
            if (1 + pointer > size)
                return bad("pointer_field", at(pid, n));
            if (!s.data.empty())
                take(p + 1, pointer);
            if (!s.data.empty())
                bad("a section is not complete before the next one", at(pid, n));
            s.data.clear();
            take(p + 1 + pointer, size - 1 - pointer);
        } else if (!s.data.empty()) {
            take(p, size);
        }
    }

    void section(int pid, const Bytes &s, std::uint64_t n)
    {
        const std::string where = at(pid, n);
        if (s.size() > 1024)
            bad("section is longer than 1024 bytes", where + ": " + std::to_string(s.size()));
        if (crcOf(s))
            return bad("CRC of a section", where);
        if (s.size() < 12)
            return;
        if (pid == 0 && s[0] == 0) {
            m_pat = true;
            for (std::size_t i = 8; i + 8 <= s.size(); i += 4)
                if ((s[i] << 8) | s[i + 1])
                    m_pmtPids[((s[i + 2] & 31) << 8) | s[i + 3]] = (s[i] << 8) | s[i + 1];
        } else if (pid == 1 && s[0] == 1) {
            m_cat = true;
            addKeys(Bytes(s.begin() + 8, s.end() - 4), m_catKeys);
        } else if (s[0] == 2) {
            auto &all = m_tables[pid];
            if (!all.empty() && all.back().second.section == s)
                return;
            const int version = (s[5] >> 1) & 31;
            if (!all.empty() && ((all.back().second.section[5] >> 1) & 31) == version)
                bad("the PMT has other content but no other version", where);
            m_result.pmtVersions.push_back(version);
            Table t;
            t.section = s;
            t.pcrPid = ((s[8] & 31) << 8) | s[9];
            std::size_t i = 12, length = ((s[10] & 15u) << 8) | s[11];
            addKeys(Bytes(s.begin() + 12, s.begin() + 12 + static_cast<std::ptrdiff_t>(length)), t.keys);
            for (i += length; i + 5 <= s.size() - 4; i += 5 + length) {
                length = ((s[i + 3] & 15u) << 8) | s[i + 4];
                Es es;
                es.type = s[i];
                es.descriptors.assign(s.begin() + static_cast<std::ptrdiff_t>(i) + 5, s.begin() + static_cast<std::ptrdiff_t>(i + 5 + length));
                addKeys(es.descriptors, t.keys);
                if (!t.streams.emplace(((s[i + 1] & 31) << 8) | s[i + 2], es).second)
                    bad("the PMT has a PID twice", where);
            }
            all.push_back({n, std::move(t)});
        }
    }

    static void addKeys(const Bytes &d, std::set<int> &keys)
    {
        for (std::size_t i = 0; i + 2 <= d.size(); i += 2u + d[i + 1])
            if (d[i] == 9)
                keys.insert(((d[i + 4] & 31) << 8) | d[i + 5]);
    }

    void pes(int pid, const std::uint8_t *p, std::size_t size, bool start, std::uint64_t n)
    {
        std::vector<Unit> &units = m_units[pid];
        if (start) {
            if (size < 6 || p[0] || p[1] || p[2] != 1)
                return;
            Unit u;
            u.first = u.last = n;
            u.id = p[3];
            u.length = static_cast<std::size_t>((p[4] << 8) | p[5]);
            u.payload = size - 6;
            const auto stamp = [&](std::size_t i, int prefix) {
                if ((p[i] >> 4) != prefix || !(p[i] & 1) || !(p[i + 2] & 1) || !(p[i + 4] & 1))
                    bad("PTS or DTS without its marker bits", at(pid, n));
                return (static_cast<std::int64_t>((p[i] >> 1) & 7) << 30) | (p[i + 1] << 22) | ((p[i + 2] >> 1) << 15) | (p[i + 3] << 7) | (p[i + 4] >> 1);
            };
            if (size >= 9 && u.id != 0xBE && u.id != 0xBF) {
                const int flags = p[7] >> 6;
                if (flags == 1)
                    bad("PTS_DTS_flags is 01", at(pid, n));
                if ((flags & 2) && size >= 14)
                    u.pts = u.dts = stamp(9, flags);
                if (flags == 3 && size >= 19) {
                    u.dts = stamp(14, 1);
                    if (distance(u.pts, u.dts, kWrap33) < 0)
                        bad("PTS before DTS", at(pid, n));
                }
                u.bytes = size - std::min<std::size_t>(size, 9u + p[8]);
                if (u.id >= 0xC0 && u.id < 0xE0)
                    u.sound.assign(p + size - u.bytes, p + size);
            }
            units.push_back(u);
        } else if (!units.empty()) {
            units.back().last = n;
            units.back().bytes += size;
            units.back().payload += size;
            if (units.back().id >= 0xC0 && units.back().id < 0xE0)
                units.back().sound.insert(units.back().sound.end(), p, p + size);
        }
    }

    // Frames of AAC that begin in a PES packet, and how long one is
    static std::pair<int, double> soundFrames(const Bytes &d)
    {
        static const double rates[16] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350, 1e9, 1e9, 1e9};
        int frames = 0;
        double length = 0;
        for (std::size_t i = 0; i + 6 < d.size();) {
            const std::size_t size = ((d[i + 3] & 3u) << 11) | (d[i + 4] << 3) | (d[i + 5] >> 5);
            if (d[i] != 0xFF || (d[i + 1] & 0xF6) != 0xF0 || size < 7) {
                ++i;
                continue;
            }
            ++frames;
            length = 1024 / rates[(d[i + 2] >> 2) & 15];
            i += size;
        }
        return {std::max(frames, 1), length};
    }

    // Time of a packet in seconds, by the PCRs of a PID. A clock that jumps goes on for this.
    struct Line
    {
        std::vector<std::uint64_t> packets;
        std::vector<double> times;
        std::vector<std::int64_t> bases; // PCR at time 0 of the part that begins here
        double at(std::uint64_t n) const
        {
            const std::size_t i = index(n);
            const double rate = (times[i + 1] - times[i]) / static_cast<double>(packets[i + 1] - packets[i]);
            return times[i] + (static_cast<double>(n) - static_cast<double>(packets[i])) * rate;
        }
        std::size_t index(std::uint64_t n) const
        {
            const auto it = std::upper_bound(packets.begin(), packets.end(), n);
            const std::size_t i = it == packets.begin() ? 0 : static_cast<std::size_t>(it - packets.begin()) - 1;
            return std::min(i, packets.size() - 2);
        }
        std::int64_t baseAt(std::uint64_t n) const
        {
            const auto it = std::upper_bound(packets.begin(), packets.end(), n);
            return bases[it == packets.begin() ? 0 : static_cast<std::size_t>(it - packets.begin()) - 1];
        }
    };

    struct Pcr
    {
        std::uint64_t packet = 0;
        std::int64_t value = 0;
        bool announced = false;
    };

    void clocks()
    {
        if (!m_pat)
            bad("no PAT");
        for (const auto &[pid, number] : m_pmtPids) {
            const auto t = m_tables.find(pid);
            if (t == m_tables.end()) {
                bad("the PAT has a program without PMT", std::to_string(number));
                continue;
            }
            // The PCRs of the program, wherever the PMT has them
            std::vector<Pcr> all;
            for (std::size_t i = 0; i < t->second.size(); ++i) {
                const std::uint64_t from = i ? t->second[i].first : 0, to = i + 1 < t->second.size() ? t->second[i + 1].first : m_count;
                for (const Pcr &p : m_pcr[t->second[i].second.pcrPid])
                    if (p.packet >= from && p.packet < to)
                        all.push_back(p);
            }
            if (all.size() < 2) {
                bad("a program without PCR", std::to_string(number));
                continue;
            }
            Line line;
            double time = 0, rate = 0;
            std::int64_t base = all[0].value;
            for (std::size_t i = 0; i < all.size(); ++i) {
                if (i) {
                    const double step = static_cast<double>(distance(all[i].value, all[i - 1].value, kWrapPcr)) / kClock;
                    if (step <= 0 || step > 1 || all[i].announced) {
                        if (!all[i].announced) {
                            bad("the clock jumps without discontinuity_indicator", at(0, all[i].packet));
                        } else {
                            m_result.clockJumps += step <= 0 || step > 1;
                        }
                        time += static_cast<double>(all[i].packet - all[i - 1].packet) * rate;
                        base = all[i].value - static_cast<std::int64_t>(time * kClock);
                    } else {
                        if (m_rules.intervals && step > 0.1 + 1e-6)
                            bad("PCRs more than 100 ms apart", at(0, all[i].packet) + ": " + std::to_string(step * 1e3) + " ms");
                        time += step;
                        rate = step / static_cast<double>(all[i].packet - all[i - 1].packet);
                    }
                }
                line.packets.push_back(all[i].packet);
                line.times.push_back(time);
                line.bases.push_back(base);
            }
            m_lines[pid] = std::move(line);
        }
    }

    // PES packets of the streams that the PMT has
    void streams()
    {
        for (const auto &[table, versions] : m_tables) {
            const auto l = m_lines.find(table);
            if (l == m_lines.end())
                continue;
            const Line &line = l->second;
            std::map<int, int> types;
            for (const auto &v : versions)
                for (const auto &[pid, es] : v.second.streams) {
                    if (types.count(pid) && types[pid] != es.type)
                        types[pid] = 0; // changes; not looked at any closer
                    else
                        types[pid] = es.type;
                    m_listed.insert(pid);
                }
            std::vector<std::uint64_t> changes;
            for (const auto &v : versions)
                changes.push_back(v.first);
            for (const auto &[pid, type] : types)
                stream(pid, type, line, changes);
            for (const auto &v : versions)
                m_listed.insert(v.second.pcrPid);
        }
        for (const auto &[pid, count] : m_packets)
            if (pid > 0x1F && !m_listed.count(pid) && !m_pmtPids.count(pid) && !m_catKeys.count(pid)) {
                bool key = false;
                for (const auto &t : m_tables)
                    for (const auto &v : t.second)
                        key = key || v.second.keys.count(pid);
                if (!key)
                    bad("packets on a PID that no table has", at(pid, 0));
            }
        // A stream does not begin before a PMT has it
        for (const auto &t : m_tables) {
            std::set<int> before;
            for (const auto &[from, table_] : t.second) {
                for (const auto &e : table_.streams)
                    if (!before.count(e.first) && m_payloads.count(e.first) && !m_payloads[e.first].empty() && m_payloads[e.first][0].first < from && t.second.front().first < from)
                        bad("a stream begins before the PMT that has it", at(e.first, m_payloads[e.first][0].first));
                for (const auto &e : table_.streams)
                    before.insert(e.first);
            }
        }
    }

    void stream(int pid, int type, const Line &line, const std::vector<std::uint64_t> &changes)
    {
        const auto it = m_units.find(pid);
        if (it == m_units.end() || it->second.empty() || m_scrambled.count(pid))
            return;
        const std::vector<Unit> &units = it->second;
        const bool video = isVideo(type), audio = isAudio(type);
        for (std::size_t i = 0; i < units.size(); ++i) {
            const Unit &u = units[i];
            if (!u.length && !video && type != 6 && type != 0)
                bad("PES_packet_length 0 outside of video", at(pid, u.first));
            if (u.length && u.length != u.payload && i + 1 < units.size())
                bad("PES_packet_length", at(pid, u.first) + ": " + std::to_string(u.length) + ", but " + std::to_string(u.payload));
        }
        if (!video && !audio)
            return;
        if (units[0].pts < 0)
            bad("the first PES packet has no PTS", at(pid, units[0].first));
        struct Event
        {
            double time = 0;
            double bytes = 0; // that come (or go, if negative)
        };
        struct Stay
        {
            double from = 0, to = 0, until = 0, bytes = 0;
            int frames = 1;
            double length = 0;
        };
        struct Shown
        {
            double time = 0;
            std::uint64_t packet = 0;
            std::int64_t base = 0;
            bool operator<(const Shown &o) const { return time < o.time; }
        };
        std::vector<Stay> stays;
        std::vector<Shown> shown;
        double last = -1e18;
        double lastJump = -1;
        for (std::size_t i = 0; i < units.size(); ++i) {
            const Unit &u = units[i];
            if (u.dts < 0)
                continue;
            if (u.last > line.packets.back())
                break; // after the last PCR the time is only guessed
            const double from = line.at(u.first), to = line.at(u.last + 1);
            const std::int64_t base = line.baseAt(u.first);
            const auto time = [&](std::int64_t stamp) { return from + static_cast<double>(distance(stamp * 300, base + static_cast<std::int64_t>(from * kClock), kWrapPcr)) / kClock; };
            const double decode = time(u.dts);
            if (static_cast<double>(base) != lastJump) { // a new clock
                last = -1e18;
                lastJump = static_cast<double>(base);
            }
            if (decode <= last + 1e-7)
                bad("DTS does not increase", at(pid, u.first));
            last = decode;
            if (to > decode + 1e-6)
                bad("a frame is not complete at its DTS", at(pid, u.first) + ": " + std::to_string((to - decode) * 1e3) + " ms");
            if (decode - from > (type == 0x1B || type == 0x24 || type == 0x33 ? 10 : 1))
                bad("data waits too long in the receiver", at(pid, u.first) + ": " + std::to_string(decode - from) + " s");
            shown.push_back({time(u.pts), u.first, base});
            const auto [frames, length] = soundFrames(u.sound);
            stays.push_back({from, to, decode, static_cast<double>(u.bytes), frames, length});
        }
        if (m_rules.intervals) {
            std::sort(shown.begin(), shown.end());
            for (std::size_t i = 1; i < shown.size(); ++i) {
                const Shown &x = shown[i - 1], &y = shown[i];
                // A stream that the PMT does not have for a while has no PTS there
                const bool same = x.base == y.base && std::none_of(changes.begin(), changes.end(), [&](std::uint64_t c) { return c > std::min(x.packet, y.packet) && c <= std::max(x.packet, y.packet); });
                if (same && y.time - x.time > 0.7 + 1e-4)
                    bad("PTS more than 700 ms apart", at(pid, y.packet) + ": " + std::to_string((y.time - x.time) * 1e3) + " ms");
            }
        }
        if (!m_rules.buffers)
            return;
        // The transport buffer
        const double rate = audio ? 2e6 : 24e6; // level 4 of H.264
        Leaky transport;
        for (const auto &p : m_payloads[pid])
            if (transport.put(188, line.at(p.first), line.at(p.first + 1), rate / 8) > 512)
                bad("transport buffer overflow", at(pid, p.first));
        // The buffer for what waits to be decoded
        const double limit = audio ? (type == 0x81 ? 5696 : 3584) : m_rules.videoBuffer ? m_rules.videoBuffer + (0.004 + 1.0 / 750) * rate / 8 : 0;
        if (!limit)
            return;
        std::vector<Event> events;
        for (const Stay &s : stays) {
            events.push_back({s.to, s.bytes});
            for (int k = 0; k < s.frames; ++k) // each frame leaves at its own time
                events.push_back({s.until + k * s.length, -s.bytes / s.frames});
        }
        std::sort(events.begin(), events.end(), [](const Event &a, const Event &b) { return a.time < b.time || (a.time == b.time && a.bytes < b.bytes); });
        double fill = 0;
        std::size_t arriving = 0;
        for (const Event &e : events) {
            fill += e.bytes;
            while (arriving < stays.size() && stays[arriving].to <= e.time)
                ++arriving;
            double part = 0; // of the frame that is just coming
            if (arriving < stays.size() && stays[arriving].from < e.time)
                part = stays[arriving].bytes * (e.time - stays[arriving].from) / (stays[arriving].to - stays[arriving].from);
            if (e.bytes > 0 && fill + part > limit)
                bad("the buffer for coded frames overflows", at(pid, 0) + " at " + std::to_string(e.time) + " s: " + std::to_string(fill + part) + " of " + std::to_string(limit));
        }
    }

    // The buffers for the tables that a receiver of one program reads
    void tables()
    {
        for (const auto &[pid, line] : m_lines) {
            const double bitrate = 188 * 8 / ((line.times.back() - line.times.front()) / static_cast<double>(line.packets.back() - line.packets.front()));
            const double store = std::max(80'000.0, bitrate * 8 / 500) / 8;
            std::vector<std::uint64_t> packets;
            for (int source : {0, 1, pid})
                for (const auto &p : m_payloads[source])
                    packets.push_back(p.first);
            std::sort(packets.begin(), packets.end());
            Leaky transport, main;
            for (std::uint64_t n : packets) {
                const double from = line.at(n), to = line.at(n + 1);
                const double fill = transport.put(188, from, to, 1e6 / 8);
                if (m_rules.buffers && fill > 512)
                    bad("transport buffer for tables overflows", at(pid, n) + ": " + std::to_string(fill) + " bytes");
                if (m_rules.buffers && main.put(184, from, to, store) > 1536)
                    bad("buffer for tables overflows", at(pid, n));
            }
            m_result.tableBuffer = std::max(m_result.tableBuffer, transport.highest);
            m_result.tableStore = std::max(m_result.tableStore, main.highest);
        }
    }

    // Encrypted streams, and where their keys are
    void keys()
    {
        bool scrambled = false;
        for (const auto &t : m_tables)
            for (const auto &v : t.second) {
                for (int key : v.second.keys)
                    if (!m_packets.count(key))
                        bad("a CA descriptor has a PID without packets", std::to_string(key));
                for (const auto &e : v.second.streams)
                    if (m_scrambled.count(e.first)) {
                        scrambled = true;
                        if (v.second.keys.empty())
                            bad("an encrypted stream without a CA descriptor", std::to_string(e.first));
                    }
            }
        if (scrambled && !m_cat)
            bad("encrypted streams, but no CAT");
        for (int key : m_catKeys)
            if (!m_packets.count(key))
                bad("the CAT has a PID without packets", std::to_string(key));
    }

    // Behind the packet that splice_countdown leads to a PES packet begins
    void countdown()
    {
        for (const auto &[pid, all] : m_splice) {
            const auto &packets = m_payloads[pid];
            for (const auto &[index, count] : all) {
                const std::int64_t next = static_cast<std::int64_t>(index) + count + 1;
                const bool good = next >= 0 && next <= static_cast<std::int64_t>(packets.size())
                    && (next == static_cast<std::int64_t>(packets.size()) || packets[static_cast<std::size_t>(next)].second);
                if (good)
                    ++m_result.countdowns;
                else
                    bad("splice_countdown does not lead to a splicing point", at(pid, packets[index].first) + ": " + std::to_string(count));
            }
        }
    }

    const Bytes &m_s;
    Rules m_rules;
    std::uint64_t m_count;
    Verdict m_result;
    std::map<std::string, std::pair<int, std::string>> m_bad;
    std::map<int, std::uint64_t> m_packets;
    std::map<int, int> m_cc;
    std::map<int, bool> m_repeated;
    std::map<int, Bytes> m_last;
    std::map<int, std::vector<std::pair<std::uint64_t, bool>>> m_payloads; // packet, start of a PES packet or section
    std::map<int, std::vector<std::pair<std::size_t, int>>> m_splice;      // position in m_payloads, countdown
    std::map<int, std::vector<Pcr>> m_pcr;
    std::map<int, Section_> m_open;
    std::map<int, int> m_pmtPids;
    std::map<int, std::vector<std::pair<std::uint64_t, Table>>> m_tables;
    std::map<int, std::vector<Unit>> m_units;
    std::map<int, Line> m_lines;
    std::set<int> m_scrambled, m_listed, m_catKeys;
    bool m_pat = false, m_cat = false;
};

} // namespace

bool Verdict::has(const std::string &part) const
{
    return std::any_of(violations.begin(), violations.end(), [&](const std::string &v) { return v.find(part) != std::string::npos; });
}

std::string Verdict::text() const
{
    std::string all;
    for (const std::string &v : violations)
        all += "  " + v + "\n";
    return all;
}

Verdict checkStandard(const Bytes &stream, const Rules &rules) { return Checker(stream, rules).run(); }

} // namespace test
