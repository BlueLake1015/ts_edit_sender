#include "tscore/TsIndex.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace tse {

std::string FileIndex::name() const
{
    std::size_t at = path.find_last_of("/\\");
    return at == std::string::npos ? path : path.substr(at + 1);
}

const ProgramInfo *FileIndex::master() const
{
    for (const ProgramInfo &p : programs)
        if (p.clock.valid())
            return &p;
    return nullptr;
}

const StreamInfo *ProgramInfo::stream(int pid) const
{
    for (const StreamInfo &s : streams)
        if (s.pid == pid)
            return &s;
    return nullptr;
}

std::string StreamInfo::description() const
{
    std::string text = codecName(codec);
    char part[96];
    if (kind == StreamKind::Video && video.width) {
        std::snprintf(part, sizeof part, " %dx%d%s", video.width, video.height, video.interlaced ? "i" : "p");
        text += part;
        if (video.fpsNum) {
            std::snprintf(part, sizeof part, " %.4g fps", video.fps());
            text += part;
        }
        if (video.bitDepth > 8)
            text += " " + std::to_string(video.bitDepth) + " bit";
    } else if (kind == StreamKind::Audio && audio.sampleRate) {
        std::snprintf(part, sizeof part, " %.4g kHz", audio.sampleRate / 1000.0);
        text += part;
        if (audio.channels)
            text += audio.channels == 1 ? " mono" : audio.channels == 2 ? " stereo" : " " + std::to_string(audio.channels) + " channels";
    }
    if (!language.empty())
        text += " [" + language + "]";
    return text;
}

namespace {

constexpr std::size_t kMaxStart = 256 * 1024; // of a picture until its first slice

std::int64_t readStamp(const std::uint8_t *p)
{
    return (static_cast<std::int64_t>((p[0] >> 1) & 7) << 30) | (std::int64_t{p[1]} << 22) | (static_cast<std::int64_t>(p[2] >> 1) << 15)
        | (std::int64_t{p[3]} << 7) | (p[4] >> 1);
}

bool hasPesExtension(int streamId)
{
    return streamId != 0xBC && streamId != 0xBE && streamId != 0xBF && streamId != 0xF0 && streamId != 0xF1 && streamId != 0xF2
        && streamId != 0xF8 && streamId != 0xFF;
}

struct EsState
{
    int program = 0;
    int stream = 0;
    VideoParser parser;
    bool open = false;
    bool parsed = false;
    bool header = false;
    std::size_t nextTry = 0;
    std::vector<std::uint8_t> data; // start of the PES packet; all of it for audio
};

struct PidState
{
    int cc = -1;
    bool repeated = false;
    std::uint64_t packets = 0;
    std::uint64_t ccErrors = 0;
    std::uint64_t scrambled = 0;
    std::vector<EsState> streams;
    std::vector<int> pcrOf; // programs
    int pmt = -1;           // program whose PMT is on this PID, -2: PAT, -3: SDT
};

class Scanner
{
public:
    Scanner(FileIndex &index, TsReader &reader) : m_index(index), m_reader(reader), m_pids(8192)
    {
        m_pids[0].pmt = -2;
        m_pids[0x11].pmt = -3;
    }

    // Looks for the programs at the start of the file, so that nothing before the first PMT is missed
    void findPrograms()
    {
        std::uint64_t n = 0;
        while (const std::uint8_t *p = m_reader.next()) {
            tables(p);
            const bool all = !m_index.programs.empty()
                && std::all_of(m_index.programs.begin(), m_index.programs.end(), [](const ProgramInfo &i) { return !i.streams.empty(); });
            if (all || ++n > 400'000)
                break;
        }
        for (auto &a : m_assemblers)
            a.second.reset();
    }

    bool run(const Progress &progress, const std::atomic<bool> *cancel)
    {
        std::uint64_t n = 0;
        while (const std::uint8_t *p = m_reader.next()) {
            packet(p, n++);
            if ((n & 0x3FFF) == 0) {
                if (cancel && cancel->load(std::memory_order_relaxed))
                    return false;
                if (progress && m_reader.size())
                    progress(static_cast<double>(m_reader.bytesRead()) / static_cast<double>(m_reader.size()));
            }
        }
        for (PidState &pid : m_pids)
            for (EsState &es : pid.streams)
                finishUnit(es);
        m_index.packets = n;
        summary();
        return true;
    }

private:
    void tables(const std::uint8_t *p)
    {
        const int pid = packetPid(p);
        const int table = m_pids[static_cast<std::size_t>(pid)].pmt;
        if (table == -1)
            return;
        m_assemblers[pid].push(p, [&](const Section &s) {
            if (table == -2) {
                if (auto pat = parsePat(s))
                    takePat(*pat);
            } else if (table == -3) {
                for (const SdtService &service : parseSdt(s))
                    for (ProgramInfo &program : m_index.programs)
                        if (program.number == service.id) {
                            program.name = service.name;
                            program.provider = service.provider;
                        }
            } else if (auto pmt = parsePmt(s)) {
                takePmt(pid, *pmt);
            }
        });
    }

    void takePat(const Pat &pat)
    {
        if (m_index.programs.empty()) {
            m_index.transportStreamId = pat.transportStreamId;
            m_index.patVersion = pat.version;
        }
        for (const PatEntry &e : pat.programs) {
            bool known = std::any_of(m_index.programs.begin(), m_index.programs.end(),
                                     [&](const ProgramInfo &p) { return p.number == e.program && p.pmtPid == e.pmtPid; });
            if (known || e.pmtPid < 0x10 || e.pmtPid == kNullPid)
                continue;
            ProgramInfo program;
            program.number = e.program;
            program.pmtPid = e.pmtPid;
            m_index.programs.push_back(program);
            m_pids[static_cast<std::size_t>(e.pmtPid)].pmt = 0;
        }
    }

    void takePmt(int pid, const Pmt &pmt)
    {
        for (std::size_t k = 0; k < m_index.programs.size(); ++k) {
            ProgramInfo &program = m_index.programs[k];
            if (program.number != pmt.program || program.pmtPid != pid)
                continue;
            if (program.streams.empty()) {
                program.descriptors = pmt.descriptors;
                program.pmtVersion = pmt.version;
            }
            if (pmt.pcrPid != kNullPid) {
                auto &of = m_pids[static_cast<std::size_t>(pmt.pcrPid)].pcrOf;
                if (std::find(of.begin(), of.end(), static_cast<int>(k)) == of.end())
                    of.push_back(static_cast<int>(k));
                if (program.pcrPid == kNullPid)
                    program.pcrPid = pmt.pcrPid;
            }
            for (const PmtStream &e : pmt.streams) {
                Codec codec = codecFromPmt(e.type, e.descriptors, pmt.descriptors);
                if (const StreamInfo *known = program.stream(e.pid)) {
                    if (known->type != e.type && !m_typeChanged) {
                        m_typeChanged = true;
                        m_index.warnings.push_back("The PMT changes the type of PID " + std::to_string(e.pid) + " within the file");
                    }
                    continue;
                }
                StreamInfo s;
                s.pid = e.pid;
                s.type = e.type;
                s.codec = codec;
                s.kind = codecKind(codec);
                s.descriptors = e.descriptors;
                forEachDescriptor(e.descriptors, [&](int tag, const std::uint8_t *d, std::size_t n) {
                    if ((tag == 0x0A || tag == 0x59 || tag == 0x56) && n >= 3 && s.language.empty())
                        s.language.assign(reinterpret_cast<const char *>(d), 3);
                });
                EsState es;
                es.program = static_cast<int>(k);
                es.stream = static_cast<int>(program.streams.size());
                es.parser = VideoParser(codec);
                program.streams.push_back(std::move(s));
                if (!codecUsesSections(codec))
                    m_pids[static_cast<std::size_t>(e.pid)].streams.push_back(std::move(es));
            }
        }
    }

    void packet(const std::uint8_t *p, std::uint64_t n)
    {
        if (packetPid(p) == kNullPid) {
            ++m_index.nullPackets;
            if (n / 64 >= m_index.nullMap.size())
                m_index.nullMap.resize(n / 64 + 1);
            m_index.nullMap[n / 64] |= std::uint64_t{1} << (n % 64);
        }
        if (packetError(p)) {
            ++m_index.errorPackets;
            return;
        }
        PidState &pid = m_pids[static_cast<std::size_t>(packetPid(p))];
        ++pid.packets;
        if (packetPid(p) == kNullPid)
            return;
        if (packetHasPcr(p))
            for (int program : pid.pcrOf)
                m_index.programs[static_cast<std::size_t>(program)].pcrs.push_back({n, packetPcr(p)});
        if (!packetHasPayload(p))
            return;
        const int cc = packetCc(p);
        if (pid.cc >= 0 && cc != ((pid.cc + 1) & 15)) {
            if (cc == pid.cc && !pid.repeated) {
                pid.repeated = true;
                return; // sent twice, which is allowed once
            }
            if (!packetDiscontinuity(p))
                ++pid.ccErrors;
        }
        pid.repeated = false;
        pid.cc = cc;
        if (packetScrambling(p)) {
            ++pid.scrambled;
            return;
        }
        if (pid.pmt != -1)
            tables(p);
        for (EsState &es : pid.streams)
            element(es, p, n);
    }

    StreamInfo &stream(const EsState &es)
    {
        return m_index.programs[static_cast<std::size_t>(es.program)].streams[static_cast<std::size_t>(es.stream)];
    }

    void element(EsState &es, const std::uint8_t *p, std::uint64_t n)
    {
        const int off = packetPayloadOffset(p);
        const std::size_t size = static_cast<std::size_t>(kPacketSize - off);
        StreamInfo &s = stream(es);
        if (packetUnitStart(p)) {
            finishUnit(es);
            if (size >= 6 && (p[off] || p[off + 1] || p[off + 2] != 1))
                return;
            PesUnit unit;
            unit.packet = n;
            if (packetRandomAccess(p))
                unit.flags |= PesUnit::RandomAccess;
            s.units.push_back(unit);
            es.open = true;
            es.parsed = es.header = false;
            es.nextTry = 0;
            es.data.clear();
        }
        if (!es.open)
            return;
        PesUnit &unit = s.units.back();
        unit.lastPacket = n;
        ++unit.packets;
        unit.size += static_cast<std::uint32_t>(size);
        if (es.parsed)
            return;
        es.data.insert(es.data.end(), p + off, p + kPacketSize);
        if (!es.header)
            header(es, unit);
        if (es.header && s.kind == StreamKind::Video && es.data.size() >= es.nextTry) {
            es.nextTry = es.data.size() * 2;
            picture(es, s, unit, es.data.size() > kMaxStart);
        } else if (es.header && s.kind != StreamKind::Video && !(s.kind == StreamKind::Audio && audioFramesKnown(s.codec))) {
            es.parsed = true;
        }
    }

    void header(EsState &es, PesUnit &unit)
    {
        const auto &d = es.data;
        if (d.size() < 9)
            return;
        if (!hasPesExtension(d[3])) {
            unit.headerSize = 6;
            es.header = true;
            return;
        }
        if (d.size() < 9u + d[8])
            return;
        es.header = true;
        unit.headerSize = static_cast<std::uint16_t>(9 + d[8]);
        if (d[6] & 0x04)
            unit.flags |= PesUnit::Aligned;
        if ((d[7] & 0x80) && d[8] >= 5) {
            unit.rawPts = readStamp(d.data() + 9);
            if ((d[7] & 0x40) && d[8] >= 10)
                unit.rawDts = readStamp(d.data() + 14);
        }
    }

    void picture(EsState &es, StreamInfo &s, PesUnit &unit, bool last)
    {
        PictureInfo info;
        if (!es.parser.supported()) {
            es.parsed = true; // random_access_indicator has to do
            return;
        }
        bool found = es.parser.parse(es.data.data() + unit.headerSize, es.data.size() - unit.headerSize, info);
        if (!found && !last)
            return;
        es.parsed = true;
        s.video = es.parser.format();
        if (!found)
            return;
        unit.type = info.type;
        unit.flags = static_cast<std::uint8_t>(unit.flags & ~PesUnit::RandomAccess);
        if (info.randomAccess)
            unit.flags |= PesUnit::RandomAccess;
        if (info.newSequence)
            unit.flags |= PesUnit::NewSequence;
        if (info.leadDecodable)
            unit.flags |= PesUnit::LeadDecodable;
        if (info.hasOrder) {
            unit.flags |= PesUnit::HasOrder;
            unit.order = static_cast<std::int32_t>(info.order);
        }
    }

    void finishUnit(EsState &es)
    {
        if (!es.open)
            return;
        es.open = false;
        StreamInfo &s = stream(es);
        PesUnit &unit = s.units.back();
        if (es.parsed || !es.header)
            return;
        if (s.kind == StreamKind::Video)
            picture(es, s, unit, true);
        else if (s.kind == StreamKind::Audio)
            unit.order = static_cast<std::int32_t>(
                parseAudioFrames(s.codec, es.data.data() + unit.headerSize, es.data.size() - unit.headerSize, s.audio).size());
    }

    void summary()
    {
        std::map<int, std::string> labels{{0, "PAT"}, {1, "CAT"}, {0x10, "NIT"}, {0x11, "SDT/BAT"}, {0x12, "EIT"}, {0x13, "RST"}, {0x14, "TDT/TOT"}, {kNullPid, "Null packets"}};
        for (ProgramInfo &program : m_index.programs) {
            labels[program.pmtPid] = "PMT of program " + std::to_string(program.number);
            for (StreamInfo &s : program.streams) {
                const PidState &pid = m_pids[static_cast<std::size_t>(s.pid)];
                s.packets = pid.packets;
                s.ccErrors = pid.ccErrors;
                s.scrambled = pid.scrambled;
                labels[s.pid] = s.description();
            }
            if (program.pcrPid != kNullPid && !labels.count(program.pcrPid))
                labels[program.pcrPid] = "PCR of program " + std::to_string(program.number);
        }
        for (std::size_t i = 0; i < m_pids.size(); ++i) {
            const PidState &pid = m_pids[i];
            if (pid.packets)
                m_index.pids.push_back({static_cast<int>(i), pid.packets, pid.ccErrors, pid.scrambled, labels.count(static_cast<int>(i)) ? labels[static_cast<int>(i)] : ""});
        }
    }

    FileIndex &m_index;
    TsReader &m_reader;
    std::vector<PidState> m_pids;
    std::map<int, SectionAssembler> m_assemblers;
    bool m_typeChanged = false;
};

// ---- Recovery of PTS and DTS ----

Ticks medianStep(const StreamInfo &s)
{
    std::vector<std::int64_t> steps;
    for (std::size_t i = 1; i < s.units.size(); ++i) {
        const PesUnit &a = s.units[i - 1], &b = s.units[i];
        std::int64_t from = a.rawDts >= 0 ? a.rawDts : a.rawPts, to = b.rawDts >= 0 ? b.rawDts : b.rawPts;
        if (from < 0 || to < 0)
            continue;
        std::int64_t d = wrapDiff(to, from, kPtsWrap);
        if (d > 0 && d < 5 * 90000)
            steps.push_back(d);
    }
    if (steps.empty())
        return 0;
    auto mid = steps.begin() + static_cast<std::ptrdiff_t>(steps.size() / 2);
    std::nth_element(steps.begin(), mid, steps.end());
    return *mid * 300;
}

void findDurations(StreamInfo &s)
{
    const Ticks step = medianStep(s);
    s.unitDuration = step;
    s.frameDuration = 0;
    if (s.kind == StreamKind::Video) {
        if (s.video.fpsNum) {
            // Exact, unless a unit is a field or the stream says something else than it does
            const Ticks exact = kSecond * s.video.fpsDen / s.video.fpsNum;
            for (Ticks candidate : {exact, exact / 2, exact * 2})
                if (!step || std::abs(static_cast<double>(step - candidate)) < 0.02 * static_cast<double>(candidate)) {
                    s.unitDuration = candidate;
                    break;
                }
        }
        if (!s.unitDuration)
            s.unitDuration = kSecond / 25;
    } else if (s.kind == StreamKind::Audio) {
        if (s.audio.sampleRate) {
            s.frameDuration = kSecond * s.audio.samplesPerFrame / s.audio.sampleRate;
        } else if (step && !s.units.empty()) { // LATM: the format is in the stream, but the distances tell as well
            std::vector<double> frames;
            for (const PesUnit &u : s.units)
                frames.push_back(u.order);
            std::nth_element(frames.begin(), frames.begin() + static_cast<std::ptrdiff_t>(frames.size() / 2), frames.end());
            double usual = frames[frames.size() / 2];
            if (usual > 0)
                s.frameDuration = static_cast<Ticks>(static_cast<double>(step) / usual + 0.5);
        }
    }
}

void recoverDecodeTimes(StreamInfo &s, const ClockMap &clock, bool repair)
{
    std::vector<PesUnit> &u = s.units;
    const std::size_t count = u.size();
    std::vector<Ticks> found(count, kNoTime), arrival(count);
    ClockCursor cursor(&clock);
    for (std::size_t i = 0; i < count; ++i) {
        arrival[i] = cursor.at(u[i].packet);
        const std::int64_t raw = u[i].rawDts >= 0 ? u[i].rawDts : u[i].rawPts;
        if (raw >= 0)
            found[i] = clock.resolve(raw, u[i].packet);
        else
            ++s.stamps.missing;
    }
    auto plausible = [&](std::size_t i, Ticks t) { return t - arrival[i] >= -kSecond && t - arrival[i] <= 12 * kSecond; };
    const Ticks tolerance = std::max<Ticks>(kSecond, 10 * s.unitDuration);
    // Do the next stamps continue from the one of unit i?
    auto confirmed = [&](std::size_t i) {
        int good = 0, bad = 0;
        Ticks expected = found[i];
        for (std::size_t k = i + 1; k < count && k < i + 600 && good + bad < 5; ++k) { // some streams have few stamps
            expected += s.durationOf(u[k - 1]);
            if (found[k] == kNoTime)
                continue;
            (std::abs(found[k] - expected) < tolerance / 2 && found[k] > found[i] ? good : bad)++;
        }
        return good > bad || good + bad == 0; // nothing speaks against the only one
    };

    std::size_t first = 0;
    if (repair) {
        while (first < count && (found[first] == kNoTime || !plausible(first, found[first]) || !confirmed(first)))
            ++first;
    }
    if (first == count) {
        // Not a single usable stamp: decode as soon as possible without a frame being late
        Ticks t = 0, start = 0;
        for (std::size_t i = 0; i < count; ++i) {
            start = std::max(start, clock.at(u[i].lastPacket) - t);
            t += s.durationOf(u[i]);
        }
        t = start + 100 * kMillisecond;
        for (std::size_t i = 0; i < count; ++i) {
            u[i].dts = t;
            u[i].flags |= PesUnit::DtsRepaired;
            t += s.durationOf(u[i]);
        }
        return;
    }

    Ticks last = kNoTime, expected = kNoTime, shift = 0;
    for (std::size_t i = first; i < count; ++i) {
        const Ticks t = found[i];
        Ticks result = kNoTime;
        bool changed = false;
        if (t != kNoTime && !repair) {
            result = t;
        } else if (t != kNoTime) {
            if (last == kNoTime) {
                result = t;
            } else {
                auto fits = [&](Ticks v) { return v > last && std::abs(v - expected) <= tolerance; };
                if (fits(t) && plausible(i, t)) {
                    result = t;
                    shift = 0;
                } else if (shift && fits(t + shift)) {
                    result = t + shift;
                    changed = true;
                    ++s.stamps.rebased;
                } else if (confirmed(i)) {
                    if (plausible(i, t) && t > last) {
                        result = t; // a gap in the stream
                        shift = 0;
                    } else { // the stamps have jumped, but the clock has not
                        shift = expected - t;
                        result = expected;
                        changed = true;
                        ++s.stamps.rebased;
                    }
                }
            }
        }
        if (result == kNoTime) {
            result = expected == kNoTime ? arrival[i] : expected;
            changed = true;
            if (t != kNoTime)
                ++s.stamps.repaired;
        }
        u[i].dts = result;
        if (changed)
            u[i].flags |= PesUnit::DtsRepaired;
        last = result;
        expected = result + s.durationOf(u[i]);
    }
    for (std::size_t i = first; i-- > 0;) {
        u[i].dts = u[i + 1].dts - s.durationOf(u[i]);
        u[i].flags |= PesUnit::DtsRepaired;
        if (found[i] != kNoTime)
            ++s.stamps.repaired;
    }
}

void recoverPresentationTimes(StreamInfo &s)
{
    std::vector<PesUnit> &u = s.units;
    const std::size_t count = u.size();
    std::vector<char> good(count);
    for (std::size_t i = 0; i < count; ++i) {
        const Ticks delay = u[i].rawPts >= 0 && u[i].rawDts >= 0 ? wrapDiff(u[i].rawPts, u[i].rawDts, kPtsWrap) * 300 : 0;
        const bool replaced = (u[i].flags & PesUnit::DtsRepaired) != 0;
        // A stamp that was moved keeps its distance; one that was wrong says nothing about the PTS
        good[i] = u[i].rawPts >= 0 && delay >= 0 && delay <= 2 * kSecond && (!replaced || u[i].rawDts >= 0);
        u[i].pts = u[i].dts + (good[i] ? delay : 0);
    }
    if (s.kind != StreamKind::Video)
        return;
    const bool reordered = std::any_of(u.begin(), u.end(), [](const PesUnit &a) { return a.type == 'B'; })
        || std::any_of(u.begin(), u.end(), [&](const PesUnit &a) { return good[static_cast<std::size_t>(&a - u.data())] && a.pts != a.dts; });

    // How long is one step of the display order? From neighbours whose PTS are known.
    auto comparable = [&](std::size_t i) { return (u[i].flags & PesUnit::HasOrder) != 0; };
    std::vector<double> steps;
    for (std::size_t i = 1; i < count && steps.size() < 2000; ++i) {
        if (good[i] && good[i - 1] && comparable(i) && comparable(i - 1) && !(u[i].flags & PesUnit::NewSequence) && u[i].order != u[i - 1].order)
            steps.push_back(static_cast<double>(u[i].pts - u[i - 1].pts) / (u[i].order - u[i - 1].order));
    }
    double step = 0;
    if (steps.size() >= 3) {
        std::nth_element(steps.begin(), steps.begin() + static_cast<std::ptrdiff_t>(steps.size() / 2), steps.end());
        step = steps[steps.size() / 2];
    }

    for (std::size_t begin = 0; begin < count;) {
        std::size_t end = begin + 1;
        while (end < count && !(u[end].flags & PesUnit::NewSequence))
            ++end;
        double unit = step;
        if (unit <= 0) { // the smallest distance of two pictures is one frame
            std::vector<std::int32_t> orders;
            for (std::size_t i = begin; i < end; ++i)
                if (comparable(i))
                    orders.push_back(u[i].order);
            std::sort(orders.begin(), orders.end());
            std::int32_t least = 0;
            for (std::size_t i = 1; i < orders.size(); ++i)
                if (orders[i] > orders[i - 1] && (!least || orders[i] - orders[i - 1] < least))
                    least = orders[i] - orders[i - 1];
            unit = least ? static_cast<double>(s.unitDuration) / least : 0;
        }
        std::size_t anchor = end;
        for (std::size_t i = begin; i < end; ++i)
            if (good[i] && comparable(i)) {
                anchor = i;
                break;
            }
        Ticks delay = 0; // of the first picture when no PTS of the sequence is known
        if (anchor == end && unit > 0)
            for (std::size_t i = begin; i < end; ++i)
                if (comparable(i))
                    delay = std::max(delay, u[i].dts - u[begin].dts - static_cast<Ticks>(unit * (u[i].order - u[begin].order)));
        for (std::size_t i = begin; i < end; ++i) {
            if (good[i]) {
                if (comparable(i))
                    anchor = i;
                continue;
            }
            Ticks pts = kNoTime;
            if (!reordered)
                pts = u[i].dts;
            else if (comparable(i) && unit > 0 && anchor < end)
                pts = u[anchor].pts + static_cast<Ticks>(std::llround(unit * (u[i].order - u[anchor].order)));
            else if (comparable(i) && comparable(begin) && unit > 0)
                pts = u[begin].dts + delay + static_cast<Ticks>(std::llround(unit * (u[i].order - u[begin].order)));
            if (pts == kNoTime)
                pts = u[i].dts;
            u[i].pts = std::max(pts, u[i].dts);
            u[i].flags |= PesUnit::PtsRepaired;
        }
        begin = end;
    }
}

void recoverStream(StreamInfo &s, const ClockMap &clock, const RecoveryOptions &options)
{
    s.stamps = StampReport{};
    for (PesUnit &u : s.units) {
        u.flags = static_cast<std::uint8_t>(u.flags & ~(PesUnit::PtsRepaired | PesUnit::DtsRepaired | PesUnit::InsertStamps));
        u.pts = u.dts = kNoTime;
    }
    if (s.units.empty())
        return;
    if (s.kind != StreamKind::Video && s.kind != StreamKind::Audio) {
        // Subtitles and data come when they come: only onto the common clock
        for (PesUnit &u : s.units) {
            if (u.rawPts < 0)
                continue;
            u.pts = u.dts = clock.resolve(u.rawPts, u.packet);
            // It may be a video that is not known: the DTS keeps its distance
            const Ticks delay = u.rawDts >= 0 ? wrapDiff(u.rawPts, u.rawDts, kPtsWrap) * 300 : 0;
            if (delay > 0 && delay <= 10 * kSecond)
                u.dts -= delay;
        }
        return;
    }
    recoverDecodeTimes(s, clock, options.repairStamps);
    recoverPresentationTimes(s);

    Ticks lastStamp = kNoTime;
    for (PesUnit &u : s.units) {
        const bool present = u.rawPts >= 0;
        if (!present && options.insert != InsertStamps::Never
            && (options.insert == InsertStamps::Always || lastStamp == kNoTime || u.dts - lastStamp > 700 * kMillisecond)) {
            u.flags |= PesUnit::InsertStamps;
            ++s.stamps.inserted;
        }
        if (present || (u.flags & PesUnit::InsertStamps))
            lastStamp = u.dts;
    }
    ClockCursor cursor(&clock);
    for (const PesUnit &u : s.units)
        if (cursor.at(u.lastPacket) > u.dts)
            ++s.stamps.late;
}

// The clock from the stamps of the video has to suit the sound as well: every frame has to be
// complete 50 ms before it is decoded
void makeRoom(ProgramInfo &p)
{
    Ticks least = 50 * kMillisecond;
    for (const StreamInfo &s : p.streams) {
        if (s.kind != StreamKind::Video && s.kind != StreamKind::Audio)
            continue;
        std::vector<Ticks> waits;
        for (const PesUnit &u : s.units)
            if (const std::int64_t raw = u.rawDts >= 0 ? u.rawDts : u.rawPts; raw >= 0)
                waits.push_back(p.clock.resolve(raw, u.packet) - p.clock.at(u.lastPacket));
        if (waits.empty())
            continue;
        auto middle = waits.begin() + static_cast<std::ptrdiff_t>(waits.size() / 2);
        std::nth_element(waits.begin(), middle, waits.end());
        const Ticks usual = *middle; // stamps that are far from it are wrong
        for (Ticks w : waits)
            if (w > usual - 3 * kSecond)
                least = std::min(least, w);
    }
    if (least < 50 * kMillisecond && least > -10 * kSecond)
        p.clock.setBack(50 * kMillisecond - least);
}

std::vector<PcrPoint> stampPoints(const ProgramInfo &p)
{
    std::vector<PcrPoint> points;
    if (p.reference < 0)
        return points;
    const StreamInfo &s = *p.referenceStream();
    for (const PesUnit &u : s.units) {
        std::int64_t raw = u.rawDts >= 0 ? u.rawDts : u.rawPts;
        if (raw >= 0)
            points.push_back({u.packet, raw * 300});
    }
    return points;
}

void recoverProgram(ProgramInfo &p, const RecoveryOptions &options, std::vector<std::string> &warnings)
{
    const std::string label = "Program " + std::to_string(p.number) + ": ";
    p.reference = -1;
    auto choose = [&](auto suits) {
        for (std::size_t i = 0; i < p.streams.size() && p.reference < 0; ++i)
            if (!p.streams[i].units.empty() && suits(p.streams[i]))
                p.reference = static_cast<int>(i);
    };
    choose([](const StreamInfo &s) { return s.kind == StreamKind::Video && !codecIsLayer(s.codec); });
    choose([](const StreamInfo &s) { // a layer whose video is missing
        return codecIsLayer(s.codec) && std::any_of(s.units.begin(), s.units.end(), [](const PesUnit &u) { return u.randomAccess(); });
    });
    choose([](const StreamInfo &s) { return s.kind == StreamKind::Audio; });
    for (StreamInfo &s : p.streams)
        findDurations(s);
    p.clock = ClockMap{};

    if (options.clock != ClockMode::Stamps)
        p.clock.buildFromPcr(p.pcrs, options.clock, p.clockReport);
    else
        p.clockReport = ClockReport{};
    if (p.clock.valid() && options.clock == ClockMode::Auto && p.reference >= 0) {
        // A PCR that has nothing to do with the stamps is of no use
        std::uint64_t good = 0, all = 0;
        for (const PesUnit &u : p.referenceStream()->units) {
            std::int64_t raw = u.rawDts >= 0 ? u.rawDts : u.rawPts;
            if (raw < 0)
                continue;
            Ticks d = p.clock.resolve(raw, u.packet) - p.clock.at(u.packet);
            good += d >= -kSecond && d <= 12 * kSecond;
            ++all;
        }
        if (all >= 10 && good * 2 < all) {
            warnings.push_back(label + "the PCR does not match the time stamps; the clock was recovered from DTS and PTS");
            p.clock = ClockMap{};
        }
    } else if (!p.clock.valid() && options.clock != ClockMode::Stamps && p.reference >= 0) {
        warnings.push_back(label + "no usable PCR; the clock was recovered from DTS and PTS");
    }
    if (!p.clock.valid()) {
        p.clockReport.count = p.pcrs.size();
        p.clock.buildFromStamps(stampPoints(p), p.clockReport);
        if (p.clock.valid())
            makeRoom(p);
    }
    if (!p.clock.valid()) {
        if (!p.streams.empty())
            warnings.push_back(label + "neither PCR nor time stamps; it cannot be edited or sent");
        return;
    }

    for (StreamInfo &s : p.streams)
        recoverStream(s, p.clock, options);

    p.origin = 0;
    p.duration = 0;
    if (const StreamInfo *s = p.referenceStream()) {
        Ticks begin = kNoTime, end = kNoTime;
        for (std::size_t i = 0; i < s->units.size(); ++i) {
            const PesUnit &u = s->units[i];
            if (begin == kNoTime && (s->kind != StreamKind::Video || u.randomAccess()))
                begin = firstShown(*s, i);
            end = std::max(end, u.pts + s->durationOf(u));
        }
        if (begin == kNoTime) {
            begin = s->units.front().pts;
            warnings.push_back(label + "no picture where decoding can start was found");
        }
        p.origin = begin;
        p.duration = std::max<Ticks>(end - begin, 0);
    }
}

void recoverAll(FileIndex &index, const RecoveryOptions &options)
{
    for (ProgramInfo &p : index.programs)
        recoverProgram(p, options, index.warnings);
    index.duration = 0;
    index.bitrate = 0;
    for (ProgramInfo &p : index.programs) {
        if (!p.clock.valid())
            continue;
        const Ticks duration = p.clock.at(index.packets) - p.clock.at(0);
        if (duration <= 0)
            continue;
        if (!index.duration) {
            index.duration = duration;
            index.bitrate = static_cast<double>(index.packets) * kPacketBits / toSeconds(duration);
        }
        for (StreamInfo &s : p.streams)
            s.bitrate = static_cast<double>(s.packets) * kPacketBits / toSeconds(duration);
    }
}

} // namespace

FileIndexPtr scanFile(const std::string &path, const RecoveryOptions &options, std::string &error, const Progress &progress,
                      const std::atomic<bool> *cancel)
{
    error.clear();
    TsReader reader;
    if (!reader.open(path, error))
        return nullptr;
    auto index = std::make_shared<FileIndex>();
    index->path = path;
    Scanner scanner(*index, reader);
    scanner.findPrograms();
    if (!reader.open(path, error)) // from the start again
        return nullptr;
    index->bytes = reader.size();
    index->packetSize = reader.packetSize();
    if (!scanner.run(progress, cancel))
        return nullptr;
    if (reader.failed()) {
        error = "Error while reading " + path;
        return nullptr;
    }
    index->runs = reader.runs();
    index->skippedBytes = reader.skippedBytes();
    const bool any = std::any_of(index->programs.begin(), index->programs.end(), [](const ProgramInfo &p) { return !p.streams.empty(); });
    if (!any) {
        error = path + " has no program (PAT and PMT are missing)";
        return nullptr;
    }
    index->readWarnings = index->warnings.size();
    recoverAll(*index, options);
    return index;
}

FileIndexPtr recoverClocks(const FileIndex &index, const RecoveryOptions &options)
{
    auto copy = std::make_shared<FileIndex>(index);
    copy->warnings.resize(copy->readWarnings);
    recoverAll(*copy, options);
    return copy;
}

Ticks firstShown(const StreamInfo &video, std::size_t key)
{
    const std::vector<PesUnit> &u = video.units;
    Ticks first = u[key].pts;
    if (video.kind != StreamKind::Video)
        return first;
    for (std::size_t i = key + 1; i < u.size() && !u[i].randomAccess(); ++i) {
        if (u[i].pts >= u[key].pts)
            continue;
        if (!(u[i].flags & PesUnit::LeadDecodable))
            return u[key].pts;
        first = std::min(first, u[i].pts);
    }
    return first;
}

std::ptrdiff_t keyUnitBefore(const ProgramInfo &program, Ticks position)
{
    const StreamInfo *s = program.referenceStream();
    std::ptrdiff_t best = -1;
    if (!s)
        return best;
    const Ticks limit = program.origin + position + s->unitDuration / 2;
    for (std::size_t i = 0; i < s->units.size(); ++i) {
        const PesUnit &u = s->units[i];
        if (s->kind == StreamKind::Video && !u.randomAccess())
            continue;
        if (firstShown(*s, i) > limit)
            break;
        best = static_cast<std::ptrdiff_t>(i);
    }
    return best;
}

std::ptrdiff_t keyUnitAfter(const ProgramInfo &program, Ticks position)
{
    const StreamInfo *s = program.referenceStream();
    if (!s)
        return -1;
    const Ticks limit = program.origin + position + s->unitDuration / 2;
    for (std::size_t i = 0; i < s->units.size(); ++i)
        if ((s->kind != StreamKind::Video || s->units[i].randomAccess()) && firstShown(*s, i) > limit)
            return static_cast<std::ptrdiff_t>(i);
    return -1;
}

bool readPes(TsReader &reader, int pid, const PesUnit &unit, std::vector<std::uint8_t> &out)
{
    out.clear();
    if (!reader.seek(unit.packet))
        return false;
    int cc = -1;
    while (reader.position() <= unit.lastPacket) {
        const std::uint8_t *p = reader.next();
        if (!p)
            break;
        if (packetPid(p) != pid || !packetHasPayload(p) || packetError(p) || packetScrambling(p))
            continue;
        if (packetCc(p) == cc)
            continue; // sent twice
        cc = packetCc(p);
        out.insert(out.end(), p + packetPayloadOffset(p), p + kPacketSize);
    }
    return out.size() >= unit.headerSize && !out.empty();
}

} // namespace tse
