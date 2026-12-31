#include "tscore/Timeline.h"

#include "PesTools.h"
#include "ReceiverModel.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <set>

namespace tse {

namespace {

struct QueuedPacket
{
    Packet data;
    Ticks release = 0;
    Ticks deadline = 0;
    Ticks until = 0; // it waits in the receiver
    bool timed = true; // the deadline is one, and not only a wish
    Ticks lead = 0; // so long before the deadline it must not wait any more
    bool pcr = false;
};

// Packets of one clip on one PID
struct ClipQueue
{
    std::uint64_t clip = 0;
    std::int64_t buffer = 0; // StreamPlan::buffer
    std::int64_t intake = 0; // intakeRate()
    bool waits = false;      // for room
    Ticks early = 0;         // so much earlier than in the file, compared to the stamps, packets may be sent
    bool closed = false;
    std::deque<QueuedPacket> packets;
};

struct OutPid
{
    int pid = 0;
    int cc = 15;
    bool listed = true; // in the PMT; keys are not
    std::deque<ClipQueue> clips;
    TransportBuffer intake;
    DecoderBuffer waiting;
};

using Pids = std::vector<OutPid>;

ClipQueue *queueOf(Pids &pids, int pid, std::uint64_t clip)
{
    for (OutPid &o : pids)
        if (o.pid == pid)
            for (ClipQueue &q : o.clips)
                if (q.clip == clip)
                    return &q;
    return nullptr;
}

// Reads the packets of a clip that are kept and gives them their place on the output's time
class ClipReader
{
public:
    // 'shift' leads from the time of the file to the time of the output, 'stampShift' to its stamps,
    // and 'clock' from the time of the output to its PCR
    ClipReader(const ClipPlan &plan, std::uint64_t id, Ticks shift, Ticks stampShift, Ticks clock, int pcrPid)
        : m_plan(plan), m_id(id), m_shift(shift), m_stampShift(stampShift), m_clockShift(clock), m_pcrPid(pcrPid), m_clock(&plan.program->clock)
    {
        for (const StreamPlan &p : plan.streams) {
            Stream s;
            s.plan = &p;
            s.unit = p.begin;
            m_streams.push_back(s);
        }
    }

    bool open(std::string &error)
    {
        const FileIndex &f = *m_plan.file;
        if (!m_reader.open(f.path, f.format, f.runs, error))
            return false;
        m_reader.seek(m_plan.firstPacket);
        advance();
        return true;
    }

    std::uint64_t id() const { return m_id; }
    bool done() const { return m_packet == nullptr; }

    // Delivers everything released up to 'now'
    void pump(Ticks now, Pids &pids)
    {
        while (m_packet && m_release <= now) {
            while (m_step + 1 < m_plan.pmts.size() && m_plan.pmts[m_step + 1].packet <= m_number)
                ++m_step;
            packet(pids);
            advance();
        }
        if (!m_packet)
            for (Stream &s : m_streams)
                close(s, pids);
    }

    // That is valid where the clip has been read to
    const Pmt &pmt() const { return m_plan.pmts[m_step].pmt; }

private:
    struct Stream
    {
        const StreamPlan *plan = nullptr;
        std::size_t unit = 0;  // next to begin
        std::int64_t position = 0; // of the packet in the unit
        bool keep = false;
        bool closed = false;
        int pid = -1;          // in the file, of the last packet
        int cc = -1;
        Ticks deadline = 0;
        bool timed = false;    // it comes from a DTS
        Ticks lead = 0;
        Ticks length = 0;      // of the sound in the unit
        std::int64_t moved = 0; // the stamps of the current unit, 90 kHz
        PesPatcher patcher;
    };

    void advance()
    {
        m_packet = m_reader.position() <= m_plan.lastPacket ? m_reader.next() : nullptr;
        if (m_packet) {
            m_number = m_reader.position() - 1;
            m_release = m_clock.at(m_number) + m_shift;
        }
    }

    void close(Stream &s, Pids &pids)
    {
        if (s.closed)
            return;
        s.closed = true;
        if (ClipQueue *q = queueOf(pids, s.plan->outPid, m_id))
            q->closed = true;
    }

    // 'part' tells how much of the unit comes before this packet, 0 to 1
    void add(Pids &pids, Stream &s, const Packet &data, Ticks release, double part = 0)
    {
        ClipQueue *q = queueOf(pids, s.plan->outPid, m_id);
        if (!q)
            return;
        QueuedPacket out;
        out.data = data;
        std::uint8_t *p = out.data.data();
        setPacketPid(p, s.plan->outPid);
        setPacketDiscontinuity(p, false);
        removeOpcr(p);
        if (s.plan->outPid != m_pcrPid)
            removePcr(p);
        out.pcr = packetHasPcr(p);
        out.release = release;
        out.timed = s.timed;
        out.lead = s.lead;
        out.deadline = s.deadline;
        out.until = s.deadline + static_cast<Ticks>(part * static_cast<double>(s.length));
        q->packets.push_back(out);
    }

    void packet(Pids &pids)
    {
        const std::uint8_t *p = m_packet;
        if (!packetHasPayload(p) || packetError(p))
            return; // PCRs without payload are made anew
        const int pid = packetPid(p);
        for (Stream &s : m_streams) {
            if (s.closed || !s.plan->stream->carries(pid, m_number) || m_number < s.plan->firstPacket)
                continue;
            if (pid == s.pid && packetCc(p) == s.cc)
                return; // sent twice
            s.pid = pid;
            s.cc = packetCc(p);
            if (s.plan->byPosition)
                section(pids, s, p);
            else
                element(pids, s, p);
            if (m_number >= s.plan->lastPacket)
                close(s, pids);
            return;
        }
    }

    void section(Pids &pids, Stream &s, const std::uint8_t *p)
    {
        Packet copy;
        std::copy_n(p, kPacketSize, copy.begin());
        if (s.plan->stream->codec == Codec::Scte35 && packetUnitStart(p) && !packetScrambling(p))
            adjustSplice(copy.data(), s.plan->delay);
        dropCountdown(copy.data());
        dropTimeWindow(copy.data());
        // Data that repeats can let pictures go first; keys and splice points cannot wait
        const Codec codec = s.plan->stream->codec;
        s.deadline = m_release + s.plan->delay + (codec == Codec::PrivateSections || codec == Codec::Emm ? kSecond : 100 * kMillisecond);
        if (s.plan->begin < s.plan->end) { // encrypted: its time is guessed
            const std::vector<PesUnit> &units = s.plan->stream->units;
            while (s.unit + 1 < s.plan->end && units[s.unit + 1].packet <= m_number)
                ++s.unit;
            s.deadline = std::max(s.deadline, units[s.unit].dts + s.plan->delay + m_stampShift - m_clockShift);
        }
        add(pids, s, copy, m_release + s.plan->delay);
    }

    // How far the clock has moved from the file to the output, 90 kHz
    std::int64_t clockMoved(Ticks delay) const { return toPts(m_stampShift + delay - m_plan.program->clock.baseAt(m_number)); }

    // SCTE-35 has a field for exactly this: what restamping has added to the stamps
    void adjustSplice(std::uint8_t *p, Ticks delay)
    {
        int at = packetPayloadOffset(p);
        if (at >= kPacketSize)
            return;
        at += 1 + p[at];
        if (at + 20 > kPacketSize || p[at] != 0xFC)
            return;
        const int size = 3 + (((p[at + 1] & 15) << 8) | p[at + 2]);
        if (at + size > kPacketSize || size < 20 || crc32Mpeg(p + at, static_cast<std::size_t>(size)) != 0)
            return;
        std::uint8_t *a = p + at + 4;
        std::int64_t adjustment = (static_cast<std::int64_t>(a[0] & 1) << 32) | (std::int64_t{a[1]} << 24) | (a[2] << 16) | (a[3] << 8) | a[4];
        adjustment = wrapped(adjustment + clockMoved(delay), kPtsWrap);
        a[0] = static_cast<std::uint8_t>((a[0] & 0xFE) | (adjustment >> 32));
        for (int i = 1; i < 5; ++i)
            a[i] = static_cast<std::uint8_t>(adjustment >> (32 - 8 * i));
        const std::uint32_t crc = crc32Mpeg(p + at, static_cast<std::size_t>(size - 4));
        for (int i = 0; i < 4; ++i)
            p[at + size - 4 + i] = static_cast<std::uint8_t>(crc >> (24 - 8 * i));
    }

    void element(Pids &pids, Stream &s, const std::uint8_t *p)
    {
        const std::vector<PesUnit> &units = s.plan->stream->units;
        const Ticks release = m_release + s.plan->delay, stamps = m_stampShift + s.plan->delay;
        Packet copy;
        std::copy_n(p, kPacketSize, copy.begin());
        const bool start = packetUnitStart(p);
        if (start)
            while (s.unit + 1 < units.size() && units[s.unit + 1].packet <= m_number)
                ++s.unit;
        // A picture can go on in another PES packet, which has no stamps
        const bool more = start && s.unit < units.size() && m_number > units[s.unit].packet && m_number <= units[s.unit].lastPacket;
        if (start && !more) {
            const bool known = s.unit < units.size() && units[s.unit].packet == m_number;
            s.keep = known && s.plan->keeps(s.unit);
            s.position = 0;
            if (!s.keep)
                return;
            const PesUnit &u = units[s.unit];
            const Ticks decoding = s.plan->dts(s.unit);
            s.deadline = decoding != kNoTime ? decoding + stamps - m_clockShift : release + 100 * kMillisecond;
            s.timed = decoding != kNoTime;
            s.lead = s.unit - s.plan->begin < s.plan->lead.size() ? s.plan->lead[s.unit - s.plan->begin] : 0;
            s.length = s.plan->stream->kind == StreamKind::Audio ? s.plan->stream->durationOf(u) : 0;
            const std::int64_t newPts = u.pts != kNoTime ? toPts(u.pts + stamps) : 0, newDts = decoding != kNoTime ? toPts(decoding + stamps) : 0;
            s.moved = u.rawPts >= 0 && u.pts != kNoTime ? newPts - u.rawPts : clockMoved(s.plan->delay);
            const std::int64_t movedDts = u.rawDts >= 0 && decoding != kNoTime ? newDts - u.rawDts : s.moved;
            for (const StreamPlan::Rebuilt &r : s.plan->rebuilt)
                if (r.unit == s.unit) {
                    rebuilt(pids, s, r, u);
                    s.keep = false;
                    return;
                }
            splicing(s, copy.data());
            const int start = packetPayloadOffset(copy.data());
            movePesClocks(copy.data() + start, static_cast<std::size_t>(kPacketSize - start), s.moved, movedDts);
            if (inserts(*s.plan, s.unit)) {
                const std::vector<Packet> packets = withStamps(copy.data(), u, newPts, newDts);
                for (const Packet &packet : packets)
                    add(pids, s, packet, release);
                if (!packets.empty()) {
                    s.patcher.stop();
                    return;
                }
            }
            s.patcher.begin(u.rawPts >= 0 && u.pts != kNoTime, newPts, u.rawDts >= 0, newDts);
        } else {
            ++s.position;
            if (!s.keep)
                return;
            splicing(s, copy.data());
            if (more) {
                s.patcher.stop();
                const int at = packetPayloadOffset(copy.data());
                movePesClocks(copy.data() + at, static_cast<std::size_t>(kPacketSize - at), s.moved, s.moved);
            }
        }
        const int off = packetPayloadOffset(copy.data());
        s.patcher.apply(copy.data() + off, static_cast<std::size_t>(kPacketSize - off));
        add(pids, s, copy, release, static_cast<double>(s.position) / std::max(1u, units[s.unit].packets));
    }

    // Does this PES packet get a PTS that it does not have in the file? The first one of a clip always has one.
    static bool inserts(const StreamPlan &p, std::size_t unit)
    {
        const PesUnit &u = p.stream->units[unit];
        return (u.flags & PesUnit::InsertStamps) || (unit == p.begin && u.rawPts < 0 && u.pts != kNoTime && p.stream->mayInsert && p.stream->kind != StreamKind::Data);
    }

    // A splicing point in the file is only one in the output if everything up to it is still there
    void splicing(Stream &s, std::uint8_t *p)
    {
        if (const int at = countdownAt(p)) {
            const StreamPlan &plan = *s.plan;
            auto plain = [&](std::size_t k) {
                return plan.keeps(k) && !inserts(plan, k) && std::none_of(plan.rebuilt.begin(), plan.rebuilt.end(), [&](const StreamPlan::Rebuilt &r) { return r.unit == k; });
            };
            if (followCountdown(plan.stream->units, s.unit, s.position, static_cast<std::int8_t>(p[at]), plan.begin, plan.end, plain) != Splicing::Same)
                dropCountdown(p);
        }
        moveSpliceTime(p, s.moved);
        dropTimeWindow(p);
    }

    void rebuilt(Pids &pids, Stream &s, const StreamPlan::Rebuilt &r, const PesUnit &u)
    {
        std::vector<std::uint8_t> data = r.data;
        const std::int64_t pts = toPts(r.pts + m_stampShift + s.plan->delay);
        movePesClocks(data.data(), data.size(), s.moved, s.moved);
        s.patcher.begin(true, pts, u.rawDts >= 0, pts);
        s.patcher.apply(data.data(), data.size());
        s.deadline = r.pts + m_stampShift + s.plan->delay - m_clockShift;
        s.length = s.length * static_cast<Ticks>(r.data.size()) / std::max<Ticks>(u.size, 1);
        std::vector<Packet> packets;
        packetizePayload(s.plan->outPid, data.data(), data.size(), u.randomAccess() ? std::vector<std::uint8_t>{0x40} : std::vector<std::uint8_t>{}, packets);
        const Ticks from = m_clock.at(u.packet) + m_shift + s.plan->delay;
        const Ticks to = m_plan.program->clock.at(u.lastPacket) + m_shift + s.plan->delay;
        for (std::size_t i = 0; i < packets.size(); ++i)
            add(pids, s, packets[i], from + (to - from) * static_cast<Ticks>(i) / static_cast<Ticks>(packets.size()), static_cast<double>(i) / static_cast<double>(packets.size()));
    }

    const ClipPlan &m_plan;
    std::uint64_t m_id;
    Ticks m_shift;
    Ticks m_stampShift;
    Ticks m_clockShift;
    int m_pcrPid;
    ClockCursor m_clock;
    TsReader m_reader;
    std::vector<Stream> m_streams;
    std::size_t m_step = 0; // in the PMTs of the clip
    const std::uint8_t *m_packet = nullptr;
    std::uint64_t m_number = 0;
    Ticks m_release = 0;
};

class TimelineSource : public PacketSource
{
public:
    TimelineSource(TimelinePlanPtr plan, int loops) : m_plan(std::move(plan)), m_loops(loops)
    {
        // Ticks per packet as a fraction, so that no rounding adds up
        const std::int64_t bits = 188 * 8 * kSecond;
        m_step = bits / m_plan->bitrate;
        m_stepRest = bits % m_plan->bitrate;
        Pat pat;
        pat.transportStreamId = m_plan->mux.transportStreamId;
        std::vector<SdtService> services;
        bool names = false;
        for (const TrackPlan &t : m_plan->tracks) {
            TrackState s;
            s.plan = &t;
            s.position = m_plan->lead;
            s.store = TransportBuffer(tableRate(m_plan->bitrate), kTableStore);
            m_tracks.push_back(std::move(s));
            pat.programs.push_back({t.programNumber, t.pmtPid});
            SdtService service;
            service.id = t.programNumber;
            service.type = t.pcrPid == kNullPid ? 0x0C : hasVideo(t) ? 1 : 2;
            service.provider = t.provider;
            service.name = t.name;
            service.encrypted = t.encrypted;
            names = names || !t.name.empty();
            services.push_back(service);
        }
        packetizeSection(buildPat(pat), 0, m_patPackets);
        if (!m_plan->caDescriptors.empty())
            packetizeSection(buildCat(m_plan->caDescriptors), 1, m_patPackets);
        if (names)
            packSdt(pat.transportStreamId, services);
    }

    bool next(TimedPacket &out) override
    {
        while (m_error.empty()) {
            const Ticks now = m_now;
            bool running = false;
            for (TrackState &t : m_tracks) {
                if (!prepare(t, now))
                    return false;
                running = running || !t.done;
            }
            if (!running)
                return false;
            m_now += m_step;
            if ((m_nowRest += m_stepRest) >= m_plan->bitrate) {
                m_nowRest -= m_plan->bitrate;
                ++m_now;
            }
            out.time = now;
            if (choose(out.data.data(), now))
                return true;
            if (m_plan->mux.constantRate) {
                makeNullPacket(out.data.data());
                return true;
            }
        }
        return false;
    }

    SourceStatus status() const override { return m_status; }
    OutputRate rate() const override { return {m_plan->mux.constantRate, m_plan->bitrate, m_plan->delay}; }

    Ticks duration() const override
    {
        return m_loops == 0 ? kNoTime : m_plan->lead + m_plan->duration * m_loops;
    }

private:
    // As many sections as the names need
    void packSdt(int transportStream, const std::vector<SdtService> &services)
    {
        std::vector<std::vector<SdtService>> parts(1);
        for (const SdtService &s : services) {
            parts.back().push_back(s);
            if (parts.back().size() > 1 && buildSdt(transportStream, 0, parts.back()).size() > kMaxSection) {
                parts.back().pop_back();
                parts.push_back({s});
            }
        }
        for (std::size_t i = 0; i < parts.size(); ++i)
            packetizeSection(buildSdt(transportStream, 0, parts[i], static_cast<int>(i), static_cast<int>(parts.size()) - 1), 0x11, m_sdtPackets);
    }

    struct TrackState
    {
        TrackState() = default;
        TrackState(TrackState &&) = default; // says to all compilers that it cannot be copied
        TrackState &operator=(TrackState &&) = default;
        const TrackPlan *plan = nullptr;
        std::size_t nextClip = 0;
        int loop = 0;
        std::uint64_t id = 0;
        Ticks position = 0; // where the next clip starts
        std::vector<std::unique_ptr<ClipReader>> readers;
        Pids pids;
        Ticks lastPcr = kNoTime;
        const Pmt *current = nullptr;
        Section pmt;
        int pmtVersion = -1;
        std::set<int> announced; // PIDs that were in a PMT already sent
        bool waits = false;      // the newest PMT has not been sent yet
        Ticks waitsUntil = 0;
        TransportBuffer buffer{kTableIntake}, store;
        bool done = false;
    };

    struct Table
    {
        Packet packet;
        TrackState *track = nullptr;   // whose PMT it is
        bool system = false;           // PAT or CAT, which all receivers read
        std::vector<int> announces;    // with its last packet a PMT is complete
        int completes = -1;            // its version
    };

    Ticks clockOf(const TrackState &t) const { return m_plan->mux.startPcr + t.plan->clockOffset; }

    static bool hasVideo(const TrackPlan &t)
    {
        return t.clips.front().program->referenceStream()->kind == StreamKind::Video;
    }

    bool prepare(TrackState &t, Ticks now)
    {
        while (t.nextClip < t.plan->clips.size()) {
            const ClipPlan &clip = t.plan->clips[t.nextClip];
            const Ticks shift = t.position - clip.start;
            if (clip.firstRelease + shift > now)
                break;
            auto reader = std::make_unique<ClipReader>(clip, t.id, shift, shift + m_plan->delay + clockOf(t), clockOf(t), t.plan->pcrPid);
            if (!reader->open(m_error))
                return false;
            for (const StreamPlan &p : clip.streams) {
                auto pid = std::find_if(t.pids.begin(), t.pids.end(), [&](const OutPid &o) { return o.pid == p.outPid; });
                if (pid == t.pids.end()) {
                    t.pids.push_back({});
                    pid = t.pids.end() - 1;
                    pid->pid = p.outPid;
                    pid->listed = p.stream->codec != Codec::Ecm && p.stream->codec != Codec::Emm;
                }
                ClipQueue queue;
                queue.clip = t.id;
                queue.buffer = p.buffer;
                queue.intake = intakeRate(*p.stream);
                queue.early = std::max<Ticks>(m_plan->delay - p.late, 0);
                queue.waits = p.buffer && !p.lead.empty();
                pid->clips.push_back(std::move(queue));
            }
            t.readers.push_back(std::move(reader));
            usePmt(t, clip.pmts.front().pmt);
            m_status.item = clip.file->name();
            m_status.loop = t.loop;
            t.position += clip.duration();
            ++t.id;
            if (++t.nextClip == t.plan->clips.size() && (m_loops == 0 || t.loop + 1 < m_loops)) {
                t.nextClip = 0;
                ++t.loop;
            }
        }
        for (auto &reader : t.readers)
            reader->pump(now, t.pids);
        if (!t.readers.empty() && t.readers.back()->id() + 1 == t.id) // the clip that began last decides
            if (const Pmt &pmt = t.readers.back()->pmt(); &pmt != t.current) {
                t.current = &pmt;
                usePmt(t, pmt);
            }
        t.readers.erase(std::remove_if(t.readers.begin(), t.readers.end(), [](const auto &r) { return r->done(); }), t.readers.end());
        bool waiting = false;
        for (OutPid &o : t.pids) {
            while (!o.clips.empty() && o.clips.front().closed && o.clips.front().packets.empty())
                o.clips.pop_front();
            waiting = waiting || !o.clips.empty();
        }
        t.done = !waiting && t.readers.empty() && t.nextClip == t.plan->clips.size();
        return true;
    }

    void usePmt(TrackState &t, Pmt pmt)
    {
        pmt.version = 0;
        Section section = buildPmt(pmt);
        if (section == t.pmt)
            return;
        t.pmt = section;
        t.pmtVersion = (t.pmtVersion + 1) & 31;
        t.waits = true;
        t.waitsUntil = m_now + 60 * kMillisecond; // not longer, or pictures would be late
        m_nextPsi = m_now; // at once
    }

    void queueTables(Ticks now)
    {
        if (now < m_nextPsi || !m_tables.empty())
            return;
        std::size_t longest = 0;
        for (const Packet &p : m_patPackets) {
            Table t;
            t.packet = p;
            t.system = true;
            m_tables.push_back(std::move(t));
        }
        for (TrackState &t : m_tracks) {
            if (t.pmt.empty())
                continue;
            Section s = t.pmt;
            s[5] = static_cast<std::uint8_t>((s[5] & 0xC1) | (t.pmtVersion << 1));
            updateSectionCrc(s);
            std::vector<Packet> packets;
            packetizeSection(s, t.plan->pmtPid, packets);
            longest = std::max(longest, packets.size());
            for (const Packet &p : packets) {
                Table table;
                table.packet = p;
                table.track = &t;
                m_tables.push_back(std::move(table));
            }
            for (const PmtStream &e : t.current->streams)
                m_tables.back().announces.push_back(e.pid);
            m_tables.back().completes = t.pmtVersion;
        }
        if (!m_sdtPackets.empty() && now >= m_nextSdt) {
            m_nextSdt = now + kSecond;
            for (const Packet &p : m_sdtPackets) {
                Table t;
                t.packet = p;
                m_tables.push_back(std::move(t));
            }
        }
        // With long tables there is more time in between, a quarter more than a receiver needs for them
        const Ticks needed = static_cast<Ticks>(m_patPackets.size() + longest) * kPacketSize * 10 * kSecond / tableRate(m_plan->bitrate);
        m_nextPsi = now + std::max<Ticks>(m_plan->mux.psiInterval * kMillisecond, needed);
    }

    bool sendTable(std::uint8_t *out, Ticks now)
    {
        if (m_tables.empty())
            return false;
        Table &table = m_tables.front();
        if (table.system) {
            if (!std::all_of(m_tracks.begin(), m_tracks.end(), [&](const TrackState &t) { return t.buffer.fits(now) && t.store.fits(now); }))
                return false;
            for (TrackState &t : m_tracks) {
                t.buffer.put(now);
                t.store.put(now);
            }
        } else if (table.track) {
            if (!table.track->buffer.fits(now) || !table.track->store.fits(now))
                return false;
            table.track->buffer.put(now);
            table.track->store.put(now);
            table.track->announced.insert(table.announces.begin(), table.announces.end());
            if (table.completes == table.track->pmtVersion)
                table.track->waits = false;
        }
        std::copy(table.packet.begin(), table.packet.end(), out);
        m_tables.pop_front();
        int &cc = m_tableCc[packetPid(out)];
        setPacketCc(out, cc);
        cc = (cc + 1) & 15;
        return true;
    }

    // Is there anything of the streams to be sent?
    bool waiting(Ticks now) const
    {
        return std::any_of(m_tracks.begin(), m_tracks.end(), [&](const TrackState &t) {
            return std::any_of(t.pids.begin(), t.pids.end(), [&](const OutPid &o) { return !o.clips.empty() && !o.clips.front().packets.empty() && o.clips.front().packets.front().release <= now; });
        });
    }

    // What is sent now? False: nothing has to be.
    bool choose(std::uint8_t *out, Ticks now)
    {
        queueTables(now);
        if (sendTable(out, now))
            return true;
        const Ticks interval = m_plan->mux.pcrInterval * kMillisecond;
        const bool again = m_onlyPcr; // at a very low rate a PCR is always due; then every other slot is for the rest
        m_onlyPcr = false;
        for (TrackState &t : m_tracks) {
            if (again && waiting(now))
                break;
            if (t.done || t.pmt.empty() || t.plan->pcrPid == kNullPid || (t.lastPcr != kNoTime && now - t.lastPcr < interval))
                continue;
            int cc = 15;
            for (const OutPid &o : t.pids)
                if (o.pid == t.plan->pcrPid)
                    cc = o.cc;
            t.lastPcr = now;
            makePcrPacket(out, t.plan->pcrPid, cc, now + clockOf(t));
            m_onlyPcr = true;
            return true;
        }
        // The packet whose picture is due first among those that may already be sent
        TrackState *track = nullptr;
        OutPid *pid = nullptr;
        for (TrackState &t : m_tracks)
            for (OutPid &o : t.pids) {
                if (o.clips.empty() || o.clips.front().packets.empty() || (t.waits && now < t.waitsUntil && o.listed && !t.announced.count(o.pid)))
                    continue;
                const QueuedPacket &q = o.clips.front().packets.front();
                o.intake.setRate(o.clips.front().intake, now);
                if (!o.intake.fits(now))
                    continue;
                // Earlier than in the file, compared to its stamps: only as far as the receiver has room for it
                const ClipQueue &c = o.clips.front();
                if (c.waits && now < q.release + c.early && now < q.deadline - q.lead && o.waiting.fill(now) + kPacketSize > c.buffer)
                    continue;
                if (q.release <= now && (!pid || q.deadline < pid->clips.front().packets.front().deadline)) {
                    pid = &o;
                    track = &t;
                }
            }
        if (!pid)
            return false;
        QueuedPacket &q = pid->clips.front().packets.front();
        std::copy(q.data.begin(), q.data.end(), out);
        pid->cc = (pid->cc + 1) & 15;
        setPacketCc(out, pid->cc);
        pid->intake.put(now);
        pid->waiting.fill(now);
        pid->waiting.put(kPacketSize - packetPayloadOffset(out), q.until);
        if (q.pcr) {
            setPacketPcr(out, now + clockOf(*track));
            track->lastPcr = now;
        }
        const Ticks late = now - q.deadline;
        if (late > 0 && q.timed) {
            ++m_status.late;
            m_status.maxLate = std::max(m_status.maxLate, late);
        }
        pid->clips.front().packets.pop_front();
        return true;
    }

    TimelinePlanPtr m_plan;
    int m_loops;
    std::vector<TrackState> m_tracks;
    std::vector<Packet> m_patPackets, m_sdtPackets;
    std::deque<Table> m_tables;
    std::map<int, int> m_tableCc;
    Ticks m_now = 0, m_step = 0;
    std::int64_t m_nowRest = 0, m_stepRest = 0;
    Ticks m_nextPsi = 0, m_nextSdt = 0;
    bool m_onlyPcr = false; // was the last packet
    SourceStatus m_status;
};

} // namespace

std::unique_ptr<PacketSource> openTimeline(TimelinePlanPtr plan, int loops)
{
    return std::make_unique<TimelineSource>(std::move(plan), loops);
}

} // namespace tse
