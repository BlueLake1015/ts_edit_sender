#include "tscore/Timeline.h"

#include "PesTools.h"

#include <algorithm>
#include <cmath>
#include <deque>

namespace tse {

namespace {

struct QueuedPacket
{
    Packet data;
    Ticks release = 0;
    Ticks deadline = 0;
    bool pcr = false;
};

// Packets of one clip on one PID
struct ClipQueue
{
    std::uint64_t clip = 0;
    bool closed = false;
    std::deque<QueuedPacket> packets;
};

struct OutPid
{
    int pid = 0;
    int cc = 15;
    std::deque<ClipQueue> clips;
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
    // 'shift' leads from the time of the file to the time of the output, 'stampShift' to its stamps
    ClipReader(const ClipPlan &plan, std::uint64_t id, Ticks shift, Ticks stampShift, int pcrPid)
        : m_plan(plan), m_id(id), m_shift(shift), m_stampShift(stampShift), m_pcrPid(pcrPid), m_clock(&plan.program->clock)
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
            packet(pids);
            advance();
        }
        if (!m_packet)
            for (Stream &s : m_streams)
                close(s, pids);
    }

private:
    struct Stream
    {
        const StreamPlan *plan = nullptr;
        std::size_t unit = 0;  // next to begin
        bool keep = false;
        bool closed = false;
        int cc = -1;
        Ticks deadline = 0;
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

    void add(Pids &pids, Stream &s, const Packet &data, Ticks release)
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
        out.deadline = s.deadline;
        q->packets.push_back(out);
    }

    void packet(Pids &pids)
    {
        const std::uint8_t *p = m_packet;
        if (!packetHasPayload(p) || packetError(p))
            return; // PCRs without payload are made anew
        const int pid = packetPid(p);
        for (Stream &s : m_streams) {
            if (s.plan->stream->pid != pid || s.closed)
                continue;
            if (packetCc(p) == s.cc)
                return; // sent twice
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
        s.deadline = m_release + s.plan->delay + 100 * kMillisecond;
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
        if (packetUnitStart(p)) {
            while (s.unit < units.size() && units[s.unit].packet < m_number)
                ++s.unit;
            const bool known = s.unit < units.size() && units[s.unit].packet == m_number;
            s.keep = known && s.plan->keeps(s.unit);
            if (!s.keep)
                return;
            const PesUnit &u = units[s.unit];
            const Ticks decoding = s.plan->dts(s.unit);
            s.deadline = decoding != kNoTime ? decoding + stamps : release + 100 * kMillisecond;
            const std::int64_t newPts = toPts(u.pts + stamps), newDts = toPts(decoding + stamps);
            s.moved = u.rawPts >= 0 && u.pts != kNoTime ? newPts - u.rawPts : clockMoved(s.plan->delay);
            const std::int64_t movedDts = u.rawDts >= 0 && decoding != kNoTime ? newDts - u.rawDts : s.moved;
            for (const StreamPlan::Rebuilt &r : s.plan->rebuilt)
                if (r.unit == s.unit) {
                    rebuilt(pids, s, r, u);
                    s.keep = false;
                    return;
                }
            moveSpliceTime(copy.data(), s.moved);
            dropTimeWindow(copy.data());
            const int start = packetPayloadOffset(copy.data());
            movePesClocks(copy.data() + start, static_cast<std::size_t>(kPacketSize - start), s.moved, movedDts);
            if ((u.flags & PesUnit::InsertStamps) && insertStamps(pids, s, copy.data(), u, newPts, newDts))
                return;
            s.patcher.begin(u.rawPts >= 0 && u.pts != kNoTime, newPts, u.rawDts >= 0, newDts);
        } else {
            moveSpliceTime(copy.data(), s.moved);
            dropTimeWindow(copy.data());
        }
        if (!s.keep)
            return;
        const int off = packetPayloadOffset(copy.data());
        s.patcher.apply(copy.data() + off, static_cast<std::size_t>(kPacketSize - off));
        add(pids, s, copy, release);
    }

    void rebuilt(Pids &pids, Stream &s, const StreamPlan::Rebuilt &r, const PesUnit &u)
    {
        std::vector<std::uint8_t> data = r.data;
        const std::int64_t pts = toPts(r.pts + m_stampShift + s.plan->delay);
        movePesClocks(data.data(), data.size(), s.moved, s.moved);
        s.patcher.begin(true, pts, u.rawDts >= 0, pts);
        s.patcher.apply(data.data(), data.size());
        s.deadline = r.pts + m_stampShift + s.plan->delay;
        std::vector<Packet> packets;
        packetizePayload(s.plan->outPid, data.data(), data.size(), u.randomAccess() ? std::vector<std::uint8_t>{0x40} : std::vector<std::uint8_t>{}, packets);
        const Ticks from = m_clock.at(u.packet) + m_shift + s.plan->delay;
        const Ticks to = m_plan.program->clock.at(u.lastPacket) + m_shift + s.plan->delay;
        for (std::size_t i = 0; i < packets.size(); ++i)
            add(pids, s, packets[i], from + (to - from) * static_cast<Ticks>(i) / static_cast<Ticks>(packets.size()));
    }

    // Makes room in the header. False if the header cannot be changed.
    bool insertStamps(Pids &pids, Stream &s, const std::uint8_t *p, const PesUnit &u, std::int64_t pts, std::int64_t dts)
    {
        const int off = packetPayloadOffset(p);
        const std::size_t size = static_cast<std::size_t>(kPacketSize - off);
        if (u.headerSize < 9 || size < u.headerSize || (p[off + 6] & 0xC0) != 0x80 || (p[off + 7] & 0xC0))
            return false;
        const bool both = pts != dts;
        const std::size_t more = both ? 10 : 5;
        if (p[off + 8] + more > 255)
            return false;
        std::vector<std::uint8_t> data(p + off, p + off + 9);
        data[7] = static_cast<std::uint8_t>(data[7] | (both ? 0xC0 : 0x80));
        data[8] = static_cast<std::uint8_t>(data[8] + more);
        const std::size_t length = static_cast<std::size_t>((data[4] << 8) | data[5]);
        if (length) {
            const std::size_t longer = length + more > 0xFFFF ? 0 : length + more;
            data[4] = static_cast<std::uint8_t>(longer >> 8);
            data[5] = static_cast<std::uint8_t>(longer);
        }
        data.resize(9 + more);
        writeStamp(data.data() + 9, both ? 3 : 2, pts);
        if (both)
            writeStamp(data.data() + 14, 1, dts);
        data.insert(data.end(), p + off + 9, p + kPacketSize);
        std::vector<Packet> packets;
        packetizePayload(s.plan->outPid, data.data(), data.size(), adaptationFields(p), packets);
        for (const Packet &packet : packets)
            add(pids, s, packet, m_release + s.plan->delay);
        s.patcher.stop();
        return true;
    }

    const ClipPlan &m_plan;
    std::uint64_t m_id;
    Ticks m_shift;
    Ticks m_stampShift;
    int m_pcrPid;
    ClockCursor m_clock;
    TsReader m_reader;
    std::vector<Stream> m_streams;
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
            m_tracks.push_back(std::move(s));
            pat.programs.push_back({t.programNumber, t.pmtPid});
            SdtService service;
            service.id = t.programNumber;
            service.type = t.pcrPid == kNullPid ? 0x0C : hasVideo(t) ? 1 : 2;
            service.provider = t.provider;
            service.name = t.name;
            names = names || !t.name.empty();
            services.push_back(service);
        }
        packetizeSection(buildPat(pat), 0, m_patPackets);
        if (names)
            packetizeSection(buildSdt(pat.transportStreamId, 0, services), 0x11, m_sdtPackets);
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
    struct TrackState
    {
        const TrackPlan *plan = nullptr;
        std::size_t nextClip = 0;
        int loop = 0;
        std::uint64_t id = 0;
        Ticks position = 0; // where the next clip starts
        std::vector<std::unique_ptr<ClipReader>> readers;
        Pids pids;
        Ticks lastPcr = kNoTime;
        Section pmt;
        int pmtVersion = -1;
        bool done = false;
    };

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
            auto reader = std::make_unique<ClipReader>(clip, t.id, shift, shift + m_plan->delay + m_plan->mux.startPcr, t.plan->pcrPid);
            if (!reader->open(m_error))
                return false;
            for (const StreamPlan &p : clip.streams) {
                auto pid = std::find_if(t.pids.begin(), t.pids.end(), [&](const OutPid &o) { return o.pid == p.outPid; });
                if (pid == t.pids.end()) {
                    t.pids.push_back({});
                    pid = t.pids.end() - 1;
                    pid->pid = p.outPid;
                }
                pid->clips.push_back({t.id, false, {}});
            }
            t.readers.push_back(std::move(reader));
            usePmt(t, clip.pmt);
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
        m_nextPsi = m_now; // at once
    }

    void queueTables(Ticks now)
    {
        if (now < m_nextPsi)
            return;
        m_nextPsi = now + m_plan->mux.psiInterval * kMillisecond;
        m_tables.insert(m_tables.end(), m_patPackets.begin(), m_patPackets.end());
        for (TrackState &t : m_tracks) {
            if (t.pmt.empty())
                continue;
            Section s = t.pmt;
            s[5] = static_cast<std::uint8_t>((s[5] & 0xC1) | (t.pmtVersion << 1));
            updateSectionCrc(s);
            std::vector<Packet> packets;
            packetizeSection(s, t.plan->pmtPid, packets);
            m_tables.insert(m_tables.end(), packets.begin(), packets.end());
        }
        if (!m_sdtPackets.empty() && now >= m_nextSdt) {
            m_nextSdt = now + kSecond;
            m_tables.insert(m_tables.end(), m_sdtPackets.begin(), m_sdtPackets.end());
        }
    }

    // What is sent now? False: nothing has to be.
    bool choose(std::uint8_t *out, Ticks now)
    {
        queueTables(now);
        if (!m_tables.empty()) {
            std::copy(m_tables.front().begin(), m_tables.front().end(), out);
            m_tables.pop_front();
            int &cc = m_tableCc[packetPid(out)];
            setPacketCc(out, cc);
            cc = (cc + 1) & 15;
            return true;
        }
        const Ticks interval = m_plan->mux.pcrInterval * kMillisecond;
        for (TrackState &t : m_tracks) {
            if (t.done || t.pmt.empty() || t.plan->pcrPid == kNullPid || (t.lastPcr != kNoTime && now - t.lastPcr < interval))
                continue;
            int cc = 15;
            for (const OutPid &o : t.pids)
                if (o.pid == t.plan->pcrPid)
                    cc = o.cc;
            t.lastPcr = now;
            makePcrPacket(out, t.plan->pcrPid, cc, now + m_plan->mux.startPcr);
            return true;
        }
        // The packet whose picture is due first among those that may already be sent
        TrackState *track = nullptr;
        OutPid *pid = nullptr;
        for (TrackState &t : m_tracks)
            for (OutPid &o : t.pids) {
                if (o.clips.empty() || o.clips.front().packets.empty())
                    continue;
                const QueuedPacket &q = o.clips.front().packets.front();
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
        if (q.pcr) {
            setPacketPcr(out, now + m_plan->mux.startPcr);
            track->lastPcr = now;
        }
        const Ticks late = now + m_plan->mux.startPcr - q.deadline;
        if (late > 0) {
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
    std::deque<Packet> m_tables;
    std::map<int, int> m_tableCc;
    Ticks m_now = 0, m_step = 0;
    std::int64_t m_nowRest = 0, m_stepRest = 0;
    Ticks m_nextPsi = 0, m_nextSdt = 0;
    SourceStatus m_status;
};

} // namespace

std::unique_ptr<PacketSource> openTimeline(TimelinePlanPtr plan, int loops)
{
    return std::make_unique<TimelineSource>(std::move(plan), loops);
}

} // namespace tse
