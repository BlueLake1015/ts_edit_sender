#include "tscore/TsIndex.h"

#include "PesTools.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>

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

int ProgramInfo::pcrPidAt(std::uint64_t packet) const
{
    for (const StreamPart &p : clocks)
        if (packet < p.end)
            return p.pid;
    return clocks.empty() ? pcrPid : clocks.back().pid;
}

bool ProgramInfo::encrypted() const
{
    return std::any_of(streams.begin(), streams.end(), [](const StreamInfo &s) { return s.scrambled > 0; });
}

bool StreamInfo::carries(int wanted, std::uint64_t packet) const
{
    if (parts.empty())
        return wanted == pid;
    return std::any_of(parts.begin(), parts.end(), [&](const StreamPart &p) { return p.pid == wanted && packet >= p.begin && packet < p.end; });
}

int StreamInfo::pidAt(std::uint64_t packet) const
{
    for (const StreamPart &p : parts)
        if (packet < p.end)
            return p.pid;
    return parts.empty() ? pid : parts.back().pid;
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

bool hasPesExtension(int streamId)
{
    return streamId != 0xBC && streamId != 0xBE && streamId != 0xBF && streamId != 0xF0 && streamId != 0xF1 && streamId != 0xF2
        && streamId != 0xF8 && streamId != 0xFF;
}

struct EsState
{
    int program = 0;
    int stream = 0;
    bool sections = false;
    bool leaving = false;    // the PMT does not have it any more...
    std::int64_t since = -1; // ...from this PCR on
    VideoParser parser;
    bool open = false;
    bool parsed = false;
    bool header = false;
    bool begins = false; // a picture begins in the PES packet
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
    std::vector<EsState *> streams;  // that are here at the moment
    std::vector<EsState *> arriving; // begin with the next PES packet or section, as the PMT says
    std::vector<int> pcrOf; // programs
    std::vector<int> pcrArriving;
    int pmt = -1;           // 0: a PMT is on this PID, -2: PAT, -3: SDT, -4: CAT
};

class Scanner
{
public:
    Scanner(FileIndex &index, TsReader &reader) : m_index(index), m_reader(reader), m_pids(8192)
    {
        m_pids[0].pmt = -2;
        m_pids[1].pmt = -4;
        m_pids[0x11].pmt = -3;
    }

    // Looks for the programs at the start of the file, so that nothing before the first PMT is missed
    void findPrograms()
    {
        std::uint64_t n = 0;
        while (const std::uint8_t *p = m_reader.next()) {
            tables(p, 0);
            const bool all = !m_index.programs.empty()
                && std::all_of(m_index.programs.begin(), m_index.programs.end(), [](const ProgramInfo &i) { return !i.streams.empty(); });
            if (all || ++n > 400'000)
                break;
        }
        for (auto &a : m_assemblers)
            a.second.reset();
        m_searching = false;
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
        for (EsState &es : m_states)
            finishUnit(es);
        for (PidState &pid : m_pids)
            for (EsState *es : pid.arriving) // announced, but there is nothing of it
                stream(*es).parts.back().begin = n;
        m_index.packets = n;
        summary();
        return true;
    }

private:
    void tables(const std::uint8_t *p, std::uint64_t n)
    {
        const int pid = packetPid(p);
        const int table = m_pids[static_cast<std::size_t>(pid)].pmt;
        if (table == -1)
            return;
        m_assemblers[pid].push(p, [&](const Section &s) {
            if (table == -2) {
                if (auto pat = parsePat(s))
                    takePat(*pat, n);
            } else if (table == -3) {
                for (const SdtService &service : parseSdt(s))
                    for (ProgramInfo &program : m_index.programs)
                        if (program.number == service.id) {
                            program.name = service.name;
                            program.provider = service.provider;
                        }
            } else if (table == -4) {
                if (auto cat = parseCat(s))
                    takeCat(*cat);
            } else if (auto pmt = parsePmt(s)) {
                takePmt(pid, *pmt, n);
            }
        });
    }

    void takePat(const Pat &pat, std::uint64_t n)
    {
        std::vector<ProgramInfo> &programs = m_index.programs;
        if (programs.empty()) {
            m_index.transportStreamId = pat.transportStreamId;
            m_index.patVersion = pat.version;
        } else if (m_searching && pat.whole) {
            return; // changes have their time later
        }
        m_index.lastPatVersion = pat.version;
        auto listed = [&](const ProgramInfo &p) {
            return std::any_of(pat.programs.begin(), pat.programs.end(), [&](const PatEntry &e) { return e.program == p.number && e.pmtPid == p.pmtPids.back(); });
        };
        for (const PatEntry &e : pat.programs) {
            const bool known = std::any_of(programs.begin(), programs.end(), [&](const ProgramInfo &p) { return p.number == e.program && p.pmtPids.back() == e.pmtPid; });
            if (known || e.pmtPid < 0x10 || e.pmtPid == kNullPid)
                continue;
            m_pids[static_cast<std::size_t>(e.pmtPid)].pmt = 0;
            // The number is what makes a program; its PMT can move to another PID
            auto moved = std::find_if(programs.begin(), programs.end(), [&](const ProgramInfo &p) { return pat.whole && p.number == e.program && !listed(p); });
            if (moved != programs.end()) {
                moved->pmtPids.push_back(e.pmtPid);
                continue;
            }
            ProgramInfo program;
            program.number = e.program;
            program.pmtPid = e.pmtPid;
            program.pmtPids = {e.pmtPid};
            programs.push_back(program);
            m_current.emplace_back();
        }
        if (m_searching || !pat.whole)
            return;
        for (std::size_t k = 0; k < programs.size(); ++k)
            if (!listed(programs[k]) && !m_current[k].streams.empty()) { // off the air
                Pmt none;
                none.program = programs[k].number;
                change(k, none, n);
            }
    }

    void takeCat(const std::vector<std::uint8_t> &descriptors)
    {
        std::vector<std::uint8_t> &all = m_index.caDescriptors;
        forEachDescriptor(descriptors, [&](int tag, const std::uint8_t *p, std::size_t size) {
            bool known = false;
            forEachDescriptor(all, [&](int tag2, const std::uint8_t *q, std::size_t size2) { known = known || (tag == tag2 && size == size2 && std::equal(p, p + size, q)); });
            if (!known)
                all.insert(all.end(), p - 2, p + size);
        });
        takeKeys(descriptors, Codec::Emm, m_index.entitlements);
    }

    static void takeKeys(const std::vector<std::uint8_t> &descriptors, Codec codec, std::vector<StreamInfo> &keys)
    {
        for (const CaEntry &e : caEntries(descriptors)) {
            if (e.pid == kNullPid || std::any_of(keys.begin(), keys.end(), [&](const StreamInfo &s) { return s.pid == e.pid; }))
                continue;
            StreamInfo s;
            s.pid = e.pid;
            s.type = e.system;
            s.codec = codec;
            keys.push_back(std::move(s));
        }
    }

    void takePmt(int pid, const Pmt &pmt, std::uint64_t n)
    {
        for (std::size_t k = 0; k < m_index.programs.size(); ++k) {
            const ProgramInfo &program = m_index.programs[k];
            if (program.number != pmt.program || program.pmtPids.back() != pid)
                continue;
            if (m_searching && (pmt.streams.empty() || !program.pmts.empty()))
                continue;
            if (program.pmts.empty() || !same(m_current[k], pmt))
                change(k, pmt, n);
        }
    }

    // Whatever the version says
    static bool same(const Pmt &a, const Pmt &b)
    {
        return a.pcrPid == b.pcrPid && a.descriptors == b.descriptors
            && std::equal(a.streams.begin(), a.streams.end(), b.streams.begin(), b.streams.end(),
                          [](const PmtStream &x, const PmtStream &y) { return x.type == y.type && x.pid == y.pid && x.descriptors == y.descriptors; });
    }

    // From packet n on the program has these streams
    void change(std::size_t k, const Pmt &pmt, std::uint64_t n)
    {
        ProgramInfo &program = m_index.programs[k];
        m_current[k] = pmt;
        if (program.streams.empty()) {
            program.descriptors = pmt.descriptors;
            program.pmtVersion = pmt.version;
        }
        if (pmt.pcrPid != kNullPid && (program.clocks.empty() || program.clocks.back().pid != pmt.pcrPid)) {
            PidState &pid = m_pids[static_cast<std::size_t>(pmt.pcrPid)];
            if (program.clocks.empty()) {
                program.pcrPid = pmt.pcrPid;
                program.clocks.push_back({0, UINT64_MAX, pmt.pcrPid});
                pid.pcrOf.push_back(static_cast<int>(k));
            } else if (std::find(pid.pcrArriving.begin(), pid.pcrArriving.end(), static_cast<int>(k)) == pid.pcrArriving.end()) {
                pid.pcrArriving.push_back(static_cast<int>(k));
            }
        }
        takeKeys(pmt.descriptors, Codec::Ecm, program.keys);

        PmtChange c;
        c.packet = n;
        c.pmt = pmt;
        c.pmt.streams.clear();
        std::vector<Codec> codecs;
        for (const PmtStream &e : pmt.streams) {
            takeKeys(e.descriptors, Codec::Ecm, program.keys);
            if (std::any_of(c.pmt.streams.begin(), c.pmt.streams.end(), [&](const PmtStream &x) { return x.pid == e.pid; }))
                continue; // twice in the list
            c.pmt.streams.push_back(e);
            codecs.push_back(codecFromPmt(e.type, e.descriptors, pmt.descriptors));
        }

        // Which streams are the ones that were there before?
        c.streams.assign(c.pmt.streams.size(), -1);
        std::vector<char> used(program.streams.size());
        auto assign = [&](auto fits) {
            for (std::size_t i = 0; i < c.streams.size(); ++i) {
                std::uint64_t latest = 0;
                for (std::size_t j = 0; j < used.size() && c.streams[i] < 0; ++j) {
                    const StreamInfo &s = program.streams[j];
                    if (!used[j] && s.type == c.pmt.streams[i].type && s.codec == codecs[i] && fits(s, c.pmt.streams[i].pid))
                        latest = std::max(latest, s.parts.back().end);
                }
                for (std::size_t j = 0; latest && j < used.size() && c.streams[i] < 0; ++j) {
                    const StreamInfo &s = program.streams[j];
                    if (!used[j] && s.type == c.pmt.streams[i].type && s.codec == codecs[i] && fits(s, c.pmt.streams[i].pid) && s.parts.back().end == latest) {
                        c.streams[i] = static_cast<int>(j);
                        used[j] = 1;
                    }
                }
            }
        };
        assign([](const StreamInfo &s, int pid) { return s.parts.back().pid == pid; });
        assign([](const StreamInfo &s, int pid) { return std::any_of(s.parts.begin(), s.parts.end(), [&](const StreamPart &p) { return p.pid == pid; }); });
        assign([](const StreamInfo &s, int) { return s.kind == StreamKind::Video; }); // the picture goes on on another PID

        if (!program.pmts.empty())
            for (int j : program.pmts.back().streams)
                if (!used[static_cast<std::size_t>(j)]) {
                    EsState &es = state(k, static_cast<std::size_t>(j));
                    es.leaving = true;
                    es.since = program.pcrs.empty() ? -1 : program.pcrs.back().pcr;
                }
        for (std::size_t i = 0; i < c.streams.size(); ++i) {
            const PmtStream &e = c.pmt.streams[i];
            if (c.streams[i] >= 0) {
                const StreamInfo &s = program.streams[static_cast<std::size_t>(c.streams[i])];
                state(k, static_cast<std::size_t>(c.streams[i])).leaving = false;
                if (s.parts.back().end == UINT64_MAX && s.parts.back().pid == e.pid)
                    continue;
            } else {
                StreamInfo s;
                s.pid = e.pid;
                s.type = e.type;
                s.codec = codecs[i];
                s.kind = codecKind(s.codec);
                s.descriptors = e.descriptors;
                forEachDescriptor(e.descriptors, [&](int tag, const std::uint8_t *d, std::size_t size) {
                    if ((tag == 0x0A || tag == 0x59 || tag == 0x56) && size >= 3 && s.language.empty())
                        s.language.assign(reinterpret_cast<const char *>(d), 3);
                });
                EsState es;
                es.program = static_cast<int>(k);
                es.stream = c.streams[i] = static_cast<int>(program.streams.size());
                es.sections = codecUsesSections(s.codec);
                es.parser = VideoParser(s.codec);
                if (s.kind == StreamKind::Video && !codecIsLayer(s.codec)
                    && std::any_of(program.streams.begin(), program.streams.end(), [](const StreamInfo &x) { return x.kind == StreamKind::Video && !codecIsLayer(x.codec) && x.parts.back().end != UINT64_MAX; }))
                    m_index.warnings.push_back("Program " + std::to_string(program.number) + ": the video changes to " + codecName(s.codec) + " within the file. Only the part before can be edited; "
                                               "everything is sent with \"Keep packets\"");
                program.streams.push_back(std::move(s));
                m_states.push_back(std::move(es));
            }
            program.streams[static_cast<std::size_t>(c.streams[i])].parts.push_back({n, UINT64_MAX, e.pid});
            PidState &pid = m_pids[static_cast<std::size_t>(e.pid)];
            (program.pmts.empty() ? pid.streams : pid.arriving).push_back(&state(k, static_cast<std::size_t>(c.streams[i])));
        }
        program.pmts.push_back(std::move(c));
    }

    EsState &state(std::size_t program, std::size_t stream)
    {
        return *std::find_if(m_states.begin(), m_states.end(), [&](const EsState &s) { return s.program == static_cast<int>(program) && s.stream == static_cast<int>(stream); });
    }

    // The last part but 'later' ends before packet n
    void stop(EsState &es, std::uint64_t n, std::size_t later = 0)
    {
        std::vector<StreamPart> &parts = stream(es).parts;
        StreamPart &part = parts[parts.size() - 1 - later];
        part.end = n;
        finishUnit(es);
        auto &here = m_pids[static_cast<std::size_t>(part.pid)].streams;
        here.erase(std::remove(here.begin(), here.end(), &es), here.end());
    }

    // The first PES packet on a PID after a PMT that gives it to other streams
    void arrive(PidState &pid, std::uint64_t n)
    {
        for (EsState *es : pid.arriving) {
            const std::vector<EsState *> here = pid.streams;
            for (EsState *old : here) // had the PID before
                if (old->program == es->program && old != es)
                    stop(*old, n);
            std::vector<StreamPart> &parts = stream(*es).parts;
            if (parts.size() > 1 && parts[parts.size() - 2].end == UINT64_MAX)
                stop(*es, n, 1);
            parts.back().begin = n;
            es->leaving = false;
            pid.streams.push_back(es);
        }
        pid.arriving.clear();
    }

    // The clock of a program goes on on another PID
    void clockArrives(PidState &pid, std::uint64_t n)
    {
        for (int k : pid.pcrArriving) {
            std::vector<StreamPart> &clocks = m_index.programs[static_cast<std::size_t>(k)].clocks;
            auto &of = m_pids[static_cast<std::size_t>(clocks.back().pid)].pcrOf;
            of.erase(std::remove(of.begin(), of.end(), k), of.end());
            clocks.back().end = n;
            clocks.push_back({n, UINT64_MAX, m_current[static_cast<std::size_t>(k)].pcrPid});
            pid.pcrOf.push_back(k);
        }
        pid.pcrArriving.clear();
    }

    // A stream that the PMT does not have any more is not waited for longer than two seconds
    void leave(int program, std::int64_t pcr, std::uint64_t n)
    {
        for (EsState &es : m_states)
            if (es.leaving && es.program == program && stream(es).parts.back().end == UINT64_MAX) {
                const std::int64_t passed = wrapDiff(pcr, es.since, kPcrWrap);
                if (es.since < 0 || passed < 0 || passed > 2 * kSecond)
                    stop(es, n);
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
        if (!pid.arriving.empty() && packetUnitStart(p) && packetHasPayload(p))
            arrive(pid, n);
        for (const EsState *es : pid.streams)
            ++stream(*es).packets;
        if (packetHasPcr(p)) {
            if (!pid.pcrArriving.empty())
                clockArrives(pid, n);
            for (int program : pid.pcrOf) {
                ProgramInfo &info = m_index.programs[static_cast<std::size_t>(program)];
                info.pcrs.push_back({n, packetPcr(p)});
                if (info.pmts.size() > 1)
                    leave(program, packetPcr(p), n);
            }
        }
        if (!packetHasPayload(p))
            return;
        const int cc = packetCc(p);
        if (pid.cc >= 0 && cc != ((pid.cc + 1) & 15)) {
            if (cc == pid.cc && !pid.repeated) {
                pid.repeated = true;
                return; // sent twice, which is allowed once
            }
            if (!packetDiscontinuity(p)) {
                ++pid.ccErrors;
                for (const EsState *es : pid.streams)
                    ++stream(*es).ccErrors;
            }
        }
        pid.repeated = false;
        pid.cc = cc;
        if (packetScrambling(p)) {
            ++pid.scrambled;
            for (EsState *es : pid.streams)
                sealed(*es, p, n);
            return;
        }
        if (pid.pmt != -1)
            tables(p, n);
        for (EsState *es : pid.streams)
            if (!es->sections)
                element(*es, p, n);
    }

    StreamInfo &stream(const EsState &es)
    {
        return m_index.programs[static_cast<std::size_t>(es.program)].streams[static_cast<std::size_t>(es.stream)];
    }

    // Of an encrypted PES packet only its place and the flags of the transport stream are known
    void sealed(EsState &es, const std::uint8_t *p, std::uint64_t n)
    {
        StreamInfo &s = stream(es);
        ++s.scrambled;
        if (es.sections)
            return;
        if (packetUnitStart(p)) {
            finishUnit(es);
            PesUnit unit;
            unit.packet = n;
            if (packetRandomAccess(p))
                unit.flags |= PesUnit::RandomAccess;
            s.units.push_back(unit);
            es.open = true;
        }
        if (!es.open)
            return;
        PesUnit &unit = s.units.back();
        unit.type = PesUnit::kSealed;
        unit.lastPacket = n;
        ++unit.packets;
        unit.size += static_cast<std::uint32_t>(kPacketSize - packetPayloadOffset(p));
        es.parsed = true; // as far as it goes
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
            es.parsed = es.header = es.begins = false;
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
        es.begins = !info.continues;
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
        if (s.kind == StreamKind::Video && es.header) {
            if (!es.parsed)
                picture(es, s, unit, true);
            // Large pictures can be in several PES packets; only the first one has a PTS
            if (es.parser.supported() && !es.begins && unit.rawPts < 0 && !unit.sealed() && s.units.size() > 1 && !s.units[s.units.size() - 2].sealed()) {
                PesUnit &whole = s.units[s.units.size() - 2];
                whole.lastPacket = unit.lastPacket;
                whole.packets += unit.packets;
                whole.size += unit.size;
                s.units.pop_back();
            }
            return;
        }
        if (es.parsed || !es.header)
            return;
        if (s.kind == StreamKind::Audio)
            unit.order = static_cast<std::int32_t>(
                parseAudioFrames(s.codec, es.data.data() + unit.headerSize, es.data.size() - unit.headerSize, s.audio).size());
    }

    void summary()
    {
        std::map<int, std::string> labels{{0, "PAT"}, {1, "CAT"}, {0x10, "NIT"}, {0x11, "SDT/BAT"}, {0x12, "EIT"}, {0x13, "RST"}, {0x14, "TDT/TOT"}, {kNullPid, "Null packets"}};
        for (ProgramInfo &program : m_index.programs) {
            for (int pid : program.pmtPids)
                labels[pid] = "PMT of program " + std::to_string(program.number);
            for (const StreamInfo &s : program.streams)
                for (const StreamPart &part : s.parts) {
                    std::string &label = labels[part.pid];
                    const std::string text = s.description();
                    if (label.find(text) == std::string::npos)
                        label += (label.empty() ? "" : ", then ") + text;
                }
            for (const PmtChange &c : program.pmts)
                if (c.pmt.pcrPid != kNullPid && !labels.count(c.pmt.pcrPid))
                    labels[c.pmt.pcrPid] = "PCR of program " + std::to_string(program.number);
            for (StreamInfo &s : program.keys) {
                s.packets = m_pids[static_cast<std::size_t>(s.pid)].packets;
                labels.emplace(s.pid, "ECM of program " + std::to_string(program.number));
            }
            if (program.pmts.size() > 1)
                m_index.warnings.push_back("Program " + std::to_string(program.number) + ": its streams or their descriptions (PMT) change " + std::to_string(program.pmts.size() - 1)
                                           + (program.pmts.size() > 2 ? " times" : " time") + " within the file");
            if (program.encrypted())
                m_index.warnings.push_back("Program " + std::to_string(program.number) + " is encrypted: its time stamps cannot be changed, and pictures cannot be shown. "
                                           "It can be cut, but not joined");
        }
        for (StreamInfo &s : m_index.entitlements) {
            s.packets = m_pids[static_cast<std::size_t>(s.pid)].packets;
            labels.emplace(s.pid, "EMM");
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
    std::deque<EsState> m_states;
    std::vector<Pmt> m_current; // for each program
    bool m_searching = true;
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
        else if (!u[i].sealed())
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
        if (std::any_of(u.begin(), u.end(), [](const PesUnit &x) { return x.sealed(); })) {
            // Encrypted: how long frames wait is not known, only that they follow each other
            for (PesUnit &x : u)
                x.dts = clock.at(x.lastPacket) + 100 * kMillisecond;
            return;
        }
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

// Which PES packets need a PTS that they do not have? The first one, and so many of the others that
// no two PTS that follow each other are more than 0.7 s apart (H.222.0, 2.7.4).
void markMissing(StreamInfo &s, bool all)
{
    constexpr Ticks kLimit = 700 * kMillisecond;
    std::vector<PesUnit> &u = s.units;
    auto present = [&](std::size_t i) { return u[i].rawPts >= 0 || u[i].sealed(); };
    auto insert = [&](std::size_t i) {
        u[i].flags |= PesUnit::InsertStamps;
        ++s.stamps.inserted;
    };
    if (all) {
        for (std::size_t i = 0; i < u.size(); ++i)
            if (!present(i))
                insert(i);
        return;
    }
    if (!present(0))
        insert(0);
    for (std::size_t last = 0, next = 1; next < u.size(); ++next) {
        if (!present(next) && next + 1 < u.size())
            continue;
        // From one PTS to the next one in the file, or to the end
        while (u[next].pts - u[last].pts > kLimit) {
            std::size_t best = last + 1;
            for (std::size_t i = best; i < next && u[i].dts - u[last].pts <= kLimit; ++i)
                if (u[i].pts - u[last].pts <= kLimit)
                    best = i;
            if (best >= next)
                break; // a gap in the stream
            insert(best);
            last = best;
        }
        last = next;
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
            if (u.rawPts < 0) {
                if (u.sealed())
                    u.pts = u.dts = clock.at(u.lastPacket) + 100 * kMillisecond;
                continue;
            }
            u.pts = u.dts = clock.resolve(u.rawPts, u.packet);
            // It may be a video that is not known: the DTS keeps its distance
            const Ticks delay = u.rawDts >= 0 ? wrapDiff(u.rawPts, u.rawDts, kPtsWrap) * 300 : 0;
            if (delay > 0 && delay <= 10 * kSecond)
                u.dts -= delay;
        }
        return;
    }
    if (s.units.size() > 1 && s.units.front().sealed() && s.units.back().sealed() && !medianStep(s))
        s.unitDuration = (clock.at(s.units.back().packet) - clock.at(s.units.front().packet)) / static_cast<Ticks>(s.units.size() - 1);
    recoverDecodeTimes(s, clock, options.repairStamps);
    recoverPresentationTimes(s);

    s.mayInsert = options.insert != InsertStamps::Never;
    if (s.mayInsert)
        markMissing(s, options.insert == InsertStamps::Always);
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
    if (p.reference >= 0) {
        StreamInfo &s = p.streams[static_cast<std::size_t>(p.reference)];
        if (s.kind == StreamKind::Video && s.units.front().sealed() && std::none_of(s.units.begin(), s.units.end(), [](const PesUnit &u) { return u.randomAccess(); })) {
            warnings.push_back(label + "the encrypted video does not mark its key frames. It can be cut at any picture, but it is only shown from the next key frame on");
            for (PesUnit &u : s.units)
                u.flags |= PesUnit::RandomAccess;
        }
    }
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
    index->format = reader.format();
    if (!scanner.run(progress, cancel))
        return nullptr;
    if (reader.failed()) {
        error = "Error while reading " + path;
        return nullptr;
    }
    index->runs = reader.runs();
    index->skippedBytes = reader.skippedBytes();
    index->repairedBytes = reader.repairedBytes();
    index->brokenPackets = reader.brokenPackets();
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

bool readPes(TsReader &reader, const StreamInfo &stream, const PesUnit &unit, std::vector<std::uint8_t> &out)
{
    out.clear();
    if (!reader.seek(unit.packet))
        return false;
    const int pid = stream.pidAt(unit.packet);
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
        int from = packetPayloadOffset(p);
        if (packetUnitStart(p) && !out.empty() && from + 9 <= kPacketSize && !p[from] && !p[from + 1] && p[from + 2] == 1)
            from = std::min(from + 9 + p[from + 8], kPacketSize); // the picture goes on in another PES packet
        out.insert(out.end(), p + from, p + kPacketSize);
    }
    return out.size() >= unit.headerSize && !out.empty();
}

} // namespace tse
