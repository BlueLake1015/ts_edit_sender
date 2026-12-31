#include "tscore/Timeline.h"

#include "PesTools.h"
#include "ReceiverModel.h"

#include <algorithm>
#include <cmath>
#include <queue>
#include <set>

namespace tse {

Timeline timelineFromFile(const FileIndexPtr &file)
{
    Timeline t;
    t.mux.transportStreamId = file->transportStreamId;
    for (std::size_t i = 0; i < file->programs.size(); ++i) {
        const ProgramInfo &p = file->programs[i];
        if (p.reference < 0 || !p.clock.valid())
            continue;
        Track track;
        track.name = p.name;
        track.provider = p.provider;
        track.programNumber = p.number;
        Clip clip;
        clip.file = file;
        clip.program = static_cast<int>(i);
        track.clips.push_back(clip);
        t.tracks.push_back(track);
    }
    return t;
}

namespace {

// ---- Which units of the streams belong to a clip ----

// Pictures [begin, end) in decoding order; start and stop are times of the program's clock
bool videoRange(const ProgramInfo &program, const Clip &clip, std::size_t &begin, std::size_t &end, Ticks &start, Ticks &stop)
{
    const StreamInfo &s = *program.referenceStream();
    std::ptrdiff_t key = keyUnitBefore(program, clip.in);
    if (key < 0)
        key = keyUnitAfter(program, clip.in);
    if (key < 0)
        return false;
    begin = static_cast<std::size_t>(key);
    start = firstShown(s, begin);
    end = s.units.size();
    const Ticks half = s.unitDuration / 2;
    if (clip.out != kNoTime && clip.out < program.duration - half) {
        const Ticks out = program.origin + clip.out;
        if (clip.exactOut) {
            // Up to the last picture (in decoding order) that is shown before 'out'
            for (std::size_t i = s.units.size(); i-- > begin;)
                if (s.units[i].pts < out - half) {
                    end = i + 1;
                    break;
                }
        } else {
            for (std::size_t i = begin + 1; i < s.units.size(); ++i)
                if (s.units[i].randomAccess() && s.units[i].pts > out - half) {
                    end = i;
                    break;
                }
        }
    }
    stop = start;
    for (std::size_t i = begin; i < end; ++i)
        if (s.units[i].pts >= start)
            stop = std::max(stop, s.units[i].pts + s.unitDuration);
    return end > begin;
}

// How far the audio of a clip reaches beyond the end of its last picture (or less far),
// for each codec and position among the streams with it
using AudioRest = std::map<std::pair<Codec, int>, Ticks>;

class ClipPlanner
{
public:
    // 'rest' is the one of the clip before and gets the one of this clip
    ClipPlanner(const Clip &clip, ClipPlan &plan, AudioRest &rest, bool entitlements) : m_clip(clip), m_plan(plan), m_rest(rest), m_entitlements(entitlements) {}

    bool run(std::string &error)
    {
        if (!m_clip.file || m_clip.program < 0 || static_cast<std::size_t>(m_clip.program) >= m_clip.file->programs.size()) {
            error = "A clip has no program";
            return false;
        }
        m_plan.file = m_clip.file;
        m_program = &m_clip.file->programs[static_cast<std::size_t>(m_clip.program)];
        m_plan.program = m_program;
        const std::string name = m_clip.file->name();
        const StreamInfo *reference = m_program->referenceStream();
        if (!reference || !m_program->clock.valid()) {
            error = name + ": program " + std::to_string(m_program->number) + " has neither video nor audio that can be edited";
            return false;
        }
        const Ticks in = m_program->origin + m_clip.in;
        const Ticks out = m_clip.out == kNoTime ? INT64_MAX : m_program->origin + m_clip.out;
        if (out <= in) {
            error = name + ": the end of the clip is not after its start";
            return false;
        }
        const bool video = reference->kind == StreamKind::Video;
        std::size_t videoBegin = 0, videoEnd = 0;
        if (video) {
            if (!videoRange(*m_program, m_clip, videoBegin, videoEnd, m_plan.start, m_plan.end)) {
                error = name + ": there is no key frame in the clip";
                return false;
            }
        } else {
            m_plan.start = std::max(in, m_program->origin);
            m_plan.end = std::min(out, m_program->origin + m_program->duration);
        }

        std::string readError;
        if (!m_reader.open(m_clip.file->path, m_clip.file->format, m_clip.file->runs, readError)) {
            error = readError;
            return false;
        }
        if (fileSize(m_clip.file->path) != m_clip.file->bytes) {
            error = name + " has changed since it was read";
            return false;
        }

        auto packetsOf = [](StreamPlan &p) {
            const std::vector<PesUnit> &units = p.stream->units;
            while (p.begin < p.end && !p.keeps(p.begin))
                ++p.begin;
            if (p.begin >= p.end) {
                p.begin = p.end = units.size(); // stays in the PMT but has nothing here
            } else {
                p.firstPacket = units[p.begin].packet;
                p.lastPacket = units[p.end - 1].lastPacket;
                if (p.stream->kind == StreamKind::Video)
                    decodingTimes(p);
            }
        };
        AudioRest rest;
        std::map<Codec, int> count;
        std::vector<std::size_t> layers;
        for (const StreamInfo &s : m_program->streams) {
            if (!s.packets || std::find(m_clip.leftOut.begin(), m_clip.leftOut.end(), s.pid) != m_clip.leftOut.end())
                continue;
            StreamPlan p;
            p.stream = &s;
            if (auto d = m_clip.delays.find(s.pid); d != m_clip.delays.end())
                p.delay = d->second;
            if (s.units.empty()) {
                p.byPosition = true;
            } else if (&s == reference && video) {
                p.begin = videoBegin;
                p.end = videoEnd;
                p.notBefore = m_plan.start;
            } else if (s.kind == StreamKind::Audio) {
                const std::pair<Codec, int> key{s.codec, count[s.codec]++};
                auto before = m_rest.find(key);
                rest[key] = audioRange(p, before == m_rest.end() ? 0 : before->second);
            } else if (video && codecIsLayer(s.codec)) {
                layers.push_back(m_plan.streams.size()); // when the video is known
            } else {
                otherRange(p);
            }
            if (!p.byPosition)
                packetsOf(p);
            m_plan.streams.push_back(std::move(p));
        }
        for (std::size_t i : layers) {
            layerRange(i);
            packetsOf(m_plan.streams[i]);
        }
        m_rest = std::move(rest);
        for (StreamPlan &p : m_plan.streams)
            if (std::any_of(p.stream->units.begin() + static_cast<std::ptrdiff_t>(p.begin), p.stream->units.begin() + static_cast<std::ptrdiff_t>(p.end), [](const PesUnit &u) { return u.sealed(); })) {
                // Encrypted: the packets as they are
                p.byPosition = m_plan.encrypted = true;
                p.notBefore = kNoTime;
                p.delay = 0;
                p.rebuilt.clear();
                p.decoding.clear();
            }
        for (StreamPlan &p : m_plan.streams) {
            ClockCursor clock(&m_program->clock);
            for (std::size_t i = p.begin; i < p.end; ++i)
                if (const Ticks dts = p.dts(i); dts != kNoTime)
                    p.late = std::max(p.late, clock.at(p.stream->units[i].lastPacket) - dts);
            if (p.stream->kind == StreamKind::Audio) // when encrypted sound is decoded is not known: it comes exactly as in the file
                p.buffer = p.byPosition && p.begin < p.end ? 1 : soundBuffer(*p.stream);
            else if (p.stream->kind == StreamKind::Video)
                p.buffer = pictureBuffer(p);
        }
        bool any = false;
        for (const StreamPlan &p : m_plan.streams) {
            if (p.begin >= p.end)
                continue;
            m_plan.firstPacket = any ? std::min(m_plan.firstPacket, p.firstPacket) : p.firstPacket;
            m_plan.lastPacket = any ? std::max(m_plan.lastPacket, p.lastPacket) : p.lastPacket;
            any = true;
        }
        if (!any) {
            error = name + ": the clip is empty";
            return false;
        }
        chooseTables();
        for (StreamPlan &p : m_plan.streams)
            if (p.byPosition && p.begin >= p.end) {
                p.firstPacket = m_plan.firstPacket;
                p.lastPacket = m_plan.lastPacket;
            }
        if (m_plan.encrypted) {
            const std::int64_t base = m_program->clock.baseAt(m_plan.firstPacket);
            for (const ClockMap::Node &n : m_program->clock.nodes())
                if (n.packet > m_plan.firstPacket && n.packet <= m_plan.lastPacket && n.base != base) {
                    error = name + ": the clock jumps within this clip. The time stamps of encrypted programs cannot be adapted to that; choose a part without the jump, or \"Keep packets\"";
                    return false;
                }
        }
        m_plan.firstRelease = INT64_MAX;
        for (const StreamPlan &p : m_plan.streams)
            if (p.byPosition || p.begin < p.end)
                m_plan.firstRelease = std::min(m_plan.firstRelease, m_program->clock.at(p.firstPacket) + p.delay);
        return true;
    }

private:
    // How much of the pictures waits in the receiver at most, with the timing of the file (and none of
    // them late). The buffer that the encoder counted on is at least that large.
    std::int64_t pictureBuffer(const StreamPlan &p) const
    {
        const std::vector<PesUnit> &u = p.stream->units;
        ClockCursor clock(&m_program->clock);
        std::int64_t fill = 0, most = 0;
        std::size_t gone = p.begin;
        for (std::size_t i = p.begin; i < p.end; ++i) {
            fill += u[i].size;
            const Ticks now = clock.at(u[i].lastPacket);
            while (gone < i && p.dts(gone) + p.late <= now)
                fill -= u[gone++].size;
            most = std::max(most, fill);
        }
        return most + intakeRate(*p.stream) / 8 / 200; // in front of it is one for 5 ms of the highest rate
    }

    // The PMTs of the clip, and the streams that are in none of them
    void chooseTables()
    {
        const std::vector<PmtChange> &pmts = m_program->pmts;
        std::set<const StreamInfo *> listed;
        for (std::size_t i = 0; i < pmts.size(); ++i) {
            if ((i + 1 < pmts.size() && pmts[i + 1].packet <= m_plan.firstPacket) || (i && pmts[i].packet > m_plan.lastPacket))
                continue;
            PmtStep step{pmts[i].packet, pmts[i].pmt, {}};
            for (int k : pmts[i].streams)
                step.streams.push_back(&m_program->streams[static_cast<std::size_t>(k)]);
            listed.insert(step.streams.begin(), step.streams.end());
            m_plan.pmts.push_back(std::move(step));
        }
        auto &streams = m_plan.streams;
        streams.erase(std::remove_if(streams.begin(), streams.end(), [&](const StreamPlan &p) { return p.begin >= p.end && !listed.count(p.stream); }), streams.end());
        auto keys = [&](const std::vector<StreamInfo> &all) {
            for (const StreamInfo &s : all)
                if (s.packets) {
                    StreamPlan p;
                    p.stream = &s;
                    p.byPosition = true;
                    streams.push_back(std::move(p));
                }
        };
        keys(m_program->keys);
        if (m_entitlements)
            keys(m_clip.file->entitlements);
    }

    // Subtitles and data by their stamps, a second video like the first by its key frames
    void otherRange(StreamPlan &p)
    {
        const std::vector<PesUnit> &u = p.stream->units;
        const Ticks from = m_plan.start - p.delay, to = m_plan.end - p.delay;
        auto time = [&](const PesUnit &x) { return x.pts != kNoTime ? x.pts : m_program->clock.at(x.packet); };
        p.begin = p.end = u.size();
        const bool video = p.stream->kind == StreamKind::Video;
        for (std::size_t i = 0; i < u.size(); ++i)
            if (time(u[i]) >= from && time(u[i]) < to && (!video || u[i].randomAccess())) {
                p.begin = i;
                p.notBefore = video ? time(u[i]) : kNoTime;
                break;
            }
        for (std::size_t i = u.size(); i-- > p.begin;)
            if (time(u[i]) < to) {
                p.end = i + 1;
                break;
            }
    }

    // Pictures that are left out at the start leave their time for decoding to the ones before them.
    // Otherwise the key frame would be decoded while the clip before still is.
    static void decodingTimes(StreamPlan &p)
    {
        const std::vector<PesUnit> &u = p.stream->units;
        std::size_t last = p.end;
        for (std::size_t i = p.begin; i < p.end; ++i)
            if (!p.keeps(i))
                last = i;
        if (last == p.end)
            return;
        p.decoding.resize(last + 1 - p.begin);
        std::size_t slot = last + 1;
        for (std::size_t i = last + 1; i-- > p.begin;) {
            p.decoding[i - p.begin] = u[i].dts;
            if (p.keeps(i))
                p.decoding[i - p.begin] = std::max(u[i].dts, std::min(u[--slot].dts, u[i].pts));
        }
    }

    // A layer has the same pictures as its video: the one before it in the PMT, or the reference
    void layerRange(std::size_t layer)
    {
        StreamPlan &p = m_plan.streams[layer];
        const StreamPlan *base = nullptr;
        for (std::size_t i = 0; i < m_plan.streams.size() && (i < layer || !base); ++i) {
            const StreamPlan &other = m_plan.streams[i];
            if (other.stream->kind == StreamKind::Video && !codecIsLayer(other.stream->codec) && !other.byPosition)
                base = &other;
        }
        if (!base) { // left out
            otherRange(p);
            return;
        }
        const std::vector<PesUnit> &u = p.stream->units, &v = base->stream->units;
        p.begin = p.end = u.size();
        if (base->begin >= base->end)
            return;
        const Ticks half = base->stream->unitDuration / 2;
        auto at = [&](Ticks time) {
            return static_cast<std::size_t>(std::find_if(u.begin(), u.end(), [&](const PesUnit &x) { return x.dts > time - half; }) - u.begin());
        };
        p.begin = at(v[base->begin].dts);
        if (base->end < v.size())
            p.end = at(v[base->end].dts);
        p.notBefore = base->notBefore;
    }

    // Audio frames whose middle is within the clip. At the ends of the clip PES packets are
    // built anew with only these frames, so that a join is exact to half a frame. Returns how far
    // the last frame reaches beyond the end of the clip.
    Ticks audioRange(StreamPlan &p, Ticks before)
    {
        const StreamInfo &s = *p.stream;
        const std::vector<PesUnit> &u = s.units;
        const Ticks from = m_plan.start - p.delay + before, to = m_plan.end - p.delay;
        p.begin = p.end = u.size();
        if (!audioFramesKnown(s.codec) || !s.frameDuration) {
            for (std::size_t i = 0; i < u.size(); ++i)
                if (u[i].pts + s.unitDuration / 2 >= from) {
                    p.begin = i;
                    break;
                }
            for (std::size_t i = u.size(); i-- > p.begin;)
                if (u[i].pts + s.unitDuration / 2 < to) {
                    p.end = i + 1;
                    break;
                }
            return 0;
        }

        const Ticks half = s.frameDuration / 2;
        std::vector<std::uint8_t> pes, more;
        std::size_t begin = u.size();
        for (std::size_t i = 0; i < u.size(); ++i)
            if (u[i].pts + s.durationOf(u[i]) - half >= from) {
                begin = i;
                break;
            }
        std::size_t last = u.size();
        for (std::size_t i = u.size(); i-- > begin;)
            if (u[i].pts + half < to) {
                last = i;
                break;
            }
        if (begin == u.size() || last == u.size())
            return 0;

        auto cut = [&](std::size_t unit, bool head, bool tail) {
            if (!readPes(m_reader, s, u[unit], pes) || pes.size() < 9)
                return;
            const std::size_t header = u[unit].headerSize;
            AudioFormat format;
            std::vector<AudioFrame> frames = parseAudioFrames(s.codec, pes.data() + header, pes.size() - header, format);
            if (frames.empty())
                return;
            std::size_t a = 0, b = frames.size();
            while (head && a < b && u[unit].pts + static_cast<Ticks>(a) * s.frameDuration + half < from)
                ++a;
            while (tail && b > a && u[unit].pts + static_cast<Ticks>(b - 1) * s.frameDuration + half >= to)
                --b;
            if (a >= b) {
                if (head && unit == p.begin)
                    ++p.begin;
                else if (tail && unit + 1 == p.end)
                    --p.end;
                return;
            }
            std::size_t start = head ? frames[a].offset : 0;
            std::size_t stop = tail ? frames[b - 1].offset + frames[b - 1].size : pes.size() - header;
            if (stop > pes.size() - header) {
                // The last frame continues in the next PES packet
                if (unit + 1 < u.size() && readPes(m_reader, s, u[unit + 1], more) && more.size() > u[unit + 1].headerSize) {
                    std::size_t need = std::min(stop - (pes.size() - header), more.size() - u[unit + 1].headerSize);
                    pes.insert(pes.end(), more.begin() + u[unit + 1].headerSize, more.begin() + u[unit + 1].headerSize + static_cast<std::ptrdiff_t>(need));
                }
                stop = std::min(stop, pes.size() - header);
            } else if (start == 0 && stop == pes.size() - header) {
                return; // nothing to cut off
            }
            StreamPlan::Rebuilt r;
            r.unit = unit;
            r.pts = u[unit].pts + static_cast<Ticks>(a) * s.frameDuration;
            if (u[unit].rawPts >= 0)
                r.data.assign(pes.begin(), pes.begin() + static_cast<std::ptrdiff_t>(header));
            else // a header with room for the PTS that is written later
                r.data = {0, 0, 1, pes[3], 0, 0, 0x84, 0x80, 5, 0x21, 0, 1, 0, 1};
            r.data.insert(r.data.end(), pes.begin() + static_cast<std::ptrdiff_t>(header + start), pes.begin() + static_cast<std::ptrdiff_t>(header + stop));
            const std::size_t length = r.data.size() - 6;
            r.data[4] = static_cast<std::uint8_t>(length > 0xFFFF ? 0 : length >> 8);
            r.data[5] = static_cast<std::uint8_t>(length > 0xFFFF ? 0 : length);
            p.rebuilt.push_back(std::move(r));
        };
        p.begin = begin;
        p.end = last + 1;
        if (begin == last) {
            cut(begin, true, true);
        } else {
            cut(begin, true, false);
            cut(last, false, true);
        }
        // The frame that is the last one with its middle inside
        const PesUnit &l = u[last];
        const Ticks frames = std::clamp<Ticks>((to - l.pts + half - 1) / s.frameDuration, 0, std::max(l.order, 1));
        const Ticks rest = l.pts + frames * s.frameDuration - to;
        return std::abs(rest) <= half ? rest : 0; // the file ends before: a gap that cannot be closed
    }

    const Clip &m_clip;
    ClipPlan &m_plan;
    AudioRest &m_rest;
    bool m_entitlements;
    const ProgramInfo *m_program = nullptr;
    TsReader m_reader;
};

// ---- PIDs of the output ----

class PidAllocator
{
public:
    PidAllocator() { m_used.insert(kNullPid); }
    int take(int wanted)
    {
        if (wanted >= 0x20 && wanted < kNullPid && m_used.insert(wanted).second)
            return wanted;
        while (!m_used.insert(m_next).second)
            ++m_next;
        return m_next;
    }

private:
    std::set<int> m_used;
    int m_next = 0x100;
};

struct Slot
{
    int pid = 0;
    StreamKind kind = StreamKind::Data;
    Codec codec = Codec::Unknown;
    int type = 0;
};

void assignPids(TrackPlan &track, PidAllocator &pids, std::vector<std::string> &warnings)
{
    std::vector<Slot> slots;
    for (std::size_t c = 0; c < track.clips.size(); ++c) {
        ClipPlan &clip = track.clips[c];
        std::vector<char> taken(slots.size());
        for (StreamPlan &p : clip.streams) {
            const StreamInfo &s = *p.stream;
            // The next free stream of the same kind. Another codec gets another PID: receivers notice
            // that, but hardly any looks at the type again while the PID stays.
            std::size_t found = slots.size();
            for (std::size_t i = 0; i < taken.size() && found == slots.size(); ++i)
                if (!taken[i] && slots[i].kind == s.kind && slots[i].codec == s.codec && slots[i].type == s.type)
                    found = i;
            if (found < taken.size()) {
                taken[found] = 1;
            } else {
                if (c && (s.kind == StreamKind::Video || s.kind == StreamKind::Audio))
                    warnings.push_back("Clip " + std::to_string(c + 1) + " of program " + std::to_string(track.programNumber) + " adds " + codecName(s.codec)
                                       + " on a PID of its own; not every receiver can follow such a change");
                Slot slot;
                slot.pid = pids.take(s.pid);
                slot.kind = s.kind;
                slot.codec = s.codec;
                slot.type = s.type;
                slots.push_back(slot);
                found = slots.size() - 1;
            }
            p.outPid = slots[found].pid;
        }
    }
    track.pcrPid = slots.empty() ? kNullPid : slots.front().pid;
    for (StreamKind kind : {StreamKind::Audio, StreamKind::Video}) // the video wins
        for (std::size_t i = slots.size(); i-- > 0;)
            if (slots[i].kind == kind && !codecIsLayer(slots[i].codec))
                track.pcrPid = slots[i].pid;
    for (ClipPlan &clip : track.clips) {
        std::map<int, int> keys;
        for (const StreamPlan &p : clip.streams)
            if (p.stream->codec == Codec::Ecm)
                keys[p.stream->pid] = p.outPid;
        for (PmtStep &step : clip.pmts) {
            std::vector<PmtStream> streams;
            for (std::size_t i = 0; i < step.streams.size(); ++i)
                for (const StreamPlan &p : clip.streams)
                    if (p.stream == step.streams[i]) {
                        streams.push_back({step.pmt.streams[i].type, p.outPid, step.pmt.streams[i].descriptors});
                        moveCaPids(streams.back().descriptors, keys);
                    }
            step.pmt.program = track.programNumber;
            step.pmt.pcrPid = track.pcrPid;
            step.pmt.streams = std::move(streams);
            moveCaPids(step.pmt.descriptors, keys);
        }
    }
}

// The CAT of the output: where the EMMs of all files are
void collectCa(TimelinePlan &plan)
{
    std::set<std::vector<std::uint8_t>> known;
    for (const TrackPlan &track : plan.tracks)
        for (const ClipPlan &clip : track.clips) {
            std::map<int, int> keys;
            for (const StreamPlan &p : clip.streams)
                if (p.stream->codec == Codec::Emm)
                    keys[p.stream->pid] = p.outPid;
            if (keys.empty())
                continue;
            std::vector<std::uint8_t> all = clip.file->caDescriptors;
            moveCaPids(all, keys);
            forEachDescriptor(all, [&](int, const std::uint8_t *p, std::size_t n) {
                const std::vector<std::uint8_t> one(p - 2, p + n);
                if (plan.caDescriptors.size() + one.size() + 12 <= kMaxSection && known.insert(one).second)
                    plan.caDescriptors.insert(plan.caDescriptors.end(), one.begin(), one.end());
            });
        }
}

// ---- Rate and delay ----

struct Job
{
    Ticks release = 0;
    Ticks end = 0; // last packet available
    Ticks deadline = 0;
    double packets = 0;
    std::size_t id = 0;
    bool picture = false;
    Ticks early = 0;       // it can wait so long after its release
    Ticks *lead = nullptr; // StreamPlan::lead
};

// With 'keep' the jobs of that pass know where their lead belongs
void addJobs(TimelinePlan &plan, int passes, std::vector<Job> &jobs, int keep = -1)
{
    for (TrackPlan &track : plan.tracks) {
        std::map<int, Ticks> previousEnd;
        Ticks position = plan.lead;
        for (int pass = 0; pass < passes; ++pass)
            for (ClipPlan &clip : track.clips) {
                for (StreamPlan &p : clip.streams) {
                    ClockCursor clock(&clip.program->clock);
                    const Ticks early = p.buffer ? std::max<Ticks>(plan.delay - p.late, 0) : 0;
                    if (keep == pass && early)
                        p.lead.assign(p.end - p.begin, 0);
                    const Ticks shift = position - clip.start + p.delay;
                    auto known = previousEnd.find(p.outPid);
                    Ticks blocked = known == previousEnd.end() ? INT64_MIN : known->second; // the clip before comes first on this PID
                    Ticks end = blocked;
                    for (std::size_t i = p.begin; i < p.end; ++i) {
                        const PesUnit &u = p.stream->units[i];
                        if (!p.keeps(i) || u.dts == kNoTime)
                            continue;
                        Job job;
                        job.release = std::max(clock.at(u.packet) + shift, blocked);
                        job.end = std::max(clock.at(u.lastPacket) + shift, job.release);
                        job.deadline = p.dts(i) + shift;
                        job.packets = u.packets;
                        job.early = early;
                        job.picture = p.stream->kind == StreamKind::Video;
                        if (keep == pass && early)
                            job.lead = &p.lead[i - p.begin];
                        end = std::max(end, job.end);
                        jobs.push_back(job);
                    }
                    previousEnd[p.outPid] = end;
                }
                position += clip.duration();
            }
    }
    std::sort(jobs.begin(), jobs.end(), [](const Job &a, const Job &b) { return a.release < b.release; });
}

// Plays the multiplexer through: how late does the latest frame get at this rate?
// 'late' gets the deadlines of those that are later than 'most'.
double latest(const std::vector<Job> &jobs, double ticksPerPacket, Ticks most = 0, std::vector<Ticks> *late = nullptr)
{
    struct Waiting
    {
        Ticks deadline;
        std::size_t job;
        bool operator<(const Waiting &o) const { return deadline > o.deadline; }
    };
    std::priority_queue<Waiting> queue;
    std::vector<double> left(jobs.size());
    double now = jobs.empty() ? 0 : static_cast<double>(jobs.front().release), worst = -1e18;
    std::size_t i = 0;
    while (i < jobs.size() || !queue.empty()) {
        if (queue.empty())
            now = std::max(now, static_cast<double>(jobs[i].release));
        while (i < jobs.size() && static_cast<double>(jobs[i].release) <= now) {
            left[i] = jobs[i].packets * ticksPerPacket;
            queue.push({jobs[i].deadline, i});
            ++i;
        }
        const std::size_t j = queue.top().job;
        const double next = i < jobs.size() ? static_cast<double>(jobs[i].release) : 1e300;
        if (now + left[j] <= next) {
            now += left[j];
            const double lateness = std::max(now, static_cast<double>(jobs[j].end)) - static_cast<double>(jobs[j].deadline);
            worst = std::max(worst, lateness);
            if (late && lateness > static_cast<double>(most))
                late->push_back(jobs[j].deadline);
            queue.pop();
        } else {
            left[j] -= next - now;
            now = next;
        }
    }
    return worst;
}

// Frames that are sent earlier than in the file, compared to their stamps, fill the buffer of the
// receiver. How long can each of them wait for room there without making others late?
void findLeads(TimelinePlan &plan, bool loop, double ticksPerPacket)
{
    const int passes = loop ? 3 : 1;
    std::vector<Job> jobs;
    addJobs(plan, passes, jobs, passes / 2);
    if (std::none_of(jobs.begin(), jobs.end(), [](const Job &j) { return j.early > 0; }))
        return;
    // From the end: each frame is complete at its DTS, or when the one after it has to begin
    std::vector<std::size_t> order(jobs.size());
    for (std::size_t i = 0; i < order.size(); ++i)
        order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return jobs[a].deadline > jobs[b].deadline; });
    std::vector<Ticks> start(jobs.size());
    double next = 1e300;
    for (std::size_t i : order) {
        next = std::min(next, static_cast<double>(jobs[i].deadline + plan.delay)) - jobs[i].packets * ticksPerPacket;
        start[i] = static_cast<Ticks>(next);
        if (!jobs[i].picture) // while sound waits, pictures use the time
            start[i] = jobs[i].deadline + plan.delay - static_cast<Ticks>(3 * jobs[i].packets * ticksPerPacket);
    }
    // Not all frames are there when it is their turn in this order. Where it does not work out, the
    // pictures in the time before must not wait, and if that does not help the sound: it is much less,
    // and its buffer is small.
    constexpr Ticks kInTime = 5 * kMillisecond, kBefore = 30 * kMillisecond;
    for (std::size_t i = 0; i < jobs.size(); ++i)
        jobs[i].id = i;
    std::vector<char> waits(jobs.size(), 1);
    Ticks reach = kSecond / 2;
    for (int pass = 0; pass < 12; ++pass) {
        const bool sound = pass >= 6;
        reach = pass == 6 ? kSecond / 2 : reach * 2;
        std::vector<Job> held = jobs;
        for (Job &j : held)
            if (waits[j.id])
                j.release = std::max(j.release, std::min(j.release + j.early, start[j.id] - kBefore));
        std::sort(held.begin(), held.end(), [](const Job &x, const Job &y) { return x.release < y.release; });
        std::vector<Ticks> late;
        latest(held, ticksPerPacket, plan.delay - kInTime, &late);
        if (late.empty())
            break;
        for (Ticks deadline : late) { // in the order of their release, as in 'jobs'
            const Ticks to = deadline + plan.delay;
            auto at = std::lower_bound(jobs.begin(), jobs.end(), to - reach, [](const Job &j, Ticks t) { return j.release < t; });
            for (; at != jobs.end() && at->release <= to; ++at)
                if (sound || at->picture)
                    waits[at->id] = 0;
        }
        if (pass == 11)
            std::fill(waits.begin(), waits.end(), 0);
    }
    for (const Job &j : jobs)
        if (j.lead)
            *j.lead = waits[j.id] ? j.deadline + plan.delay - start[j.id] + kBefore : INT64_MAX / 4;
}

// For a section of this size, with its pointer
std::size_t packetsOf(std::size_t section) { return (section + 1 + 183) / 184; }

// False when the clips cannot be sent endlessly at the given rate
bool findRate(TimelinePlan &plan, bool loop, std::string &error)
{
    std::vector<Job> jobs;
    addJobs(plan, 1, jobs);
    if (loop && jobs.size() < 400'000) { // does the end of one pass fit to the start of the next?
        jobs.clear();
        addJobs(plan, 3, jobs);
    }
    if (jobs.empty())
        return true;
    // Packets that the multiplexer adds, and those without a time of their own
    const double tables = 1000.0 / plan.mux.psiInterval;
    double added = tables + 2 + (plan.caDescriptors.empty() ? 0 : tables * static_cast<double>(packetsOf(plan.caDescriptors.size() + 12)));
    double source = 0;
    bool constant = plan.tracks.size() == 1;
    for (const TrackPlan &track : plan.tracks) {
        double sections = 0, longest = 0;
        for (const ClipPlan &clip : track.clips) {
            double here = 0;
            for (const StreamPlan &p : clip.streams)
                if (p.begin >= p.end && p.byPosition && clip.file->duration > 0)
                    here += static_cast<double>(p.stream->packets) / toSeconds(clip.file->duration);
            sections = std::max(sections, here);
            for (const PmtStep &step : clip.pmts)
                longest = std::max(longest, static_cast<double>(packetsOf(buildPmt(step.pmt).size())));
        }
        added += 1000.0 / plan.mux.pcrInterval + (1 + longest) * tables + sections;
        for (const ClipPlan &clip : track.clips) {
            constant = constant && clip.file->programs.size() == 1 && clip.program->clockReport.constantRate;
            source = std::max(source, clip.file->bitrate);
        }
    }
    const double second = static_cast<double>(kSecond);
    auto lateness = [&](double bitrate) {
        const double packets = bitrate / kPacketBits - added;
        return packets <= 0 ? 1e18 : latest(jobs, second / packets);
    };
    // Frames that are late in the source are so at any rate; only the delay helps them
    double packets = 0;
    for (const Job &job : jobs)
        packets += job.packets;
    const double span = std::max(static_cast<double>(jobs.back().end - jobs.front().release), 0.1 * second);
    const double average = (packets * second / span + added) * kPacketBits;
    // What is late has to be sent earlier, compared to its stamps, than in the file, and waits longer in
    // the receiver. A constant rate of the file is worth that; a rate that is chosen here avoids it.
    const double least = lateness(100 * average) + 0.05 * second, limit = std::max(0.2 * second, least), wanted = std::max(0.0, least);
    double rate = static_cast<double>(plan.mux.bitrate), late = 0;
    if (rate > 0) {
        if (rate / kPacketBits <= added) { // nothing but these would ever be sent
            char text[200];
            std::snprintf(text, sizeof text, "%.3f Mbit/s is too low: tables and clocks alone need %.3f Mbit/s", rate / 1e6, added * kPacketBits / 1e6);
            error = text;
            return false;
        }
        if (loop && rate < average - 5 * kPacketBits) { // more and more would be waiting
            char text[200];
            std::snprintf(text, sizeof text, "%.3f Mbit/s is too low: what is to be repeated has %.3f Mbit/s on average", rate / 1e6, average / 1e6);
            error = text;
            return false;
        }
        late = lateness(rate);
    } else if (constant && (late = lateness(source)) <= limit) {
        rate = std::round(source); // the rate that the file had
    } else {
        double low = average, high = low * 1.05;
        while ((late = lateness(high)) > wanted && high < 40 * average) {
            low = high;
            high *= 1.25;
        }
        for (int i = 0; i < 7; ++i) {
            double middle = (low + high) / 2, l = lateness(middle);
            (l <= wanted ? high : low) = middle;
        }
        rate = std::ceil(high * (plan.mux.constantRate ? 1.01 : 1.25) / 10000) * 10000;
        late = lateness(rate);
    }
    plan.bitrate = static_cast<std::int64_t>(rate);
    plan.delay = static_cast<Ticks>(std::clamp(late + 0.02 * second, 0.0, 30 * second));
    if (plan.delay > plan.mux.maxDelay) {
        char text[200];
        std::snprintf(text, sizeof text, "%.2f Mbit/s is too low: some pictures would need %.1f s more to arrive. The first %.1f s of that are compensated.",
                      rate / 1e6, toSeconds(plan.delay), toSeconds(plan.mux.maxDelay));
        plan.warnings.push_back(text);
        plan.delay = plan.mux.maxDelay;
    }
    findLeads(plan, loop, second / (static_cast<double>(plan.bitrate) / kPacketBits - added));
    return true;
}

} // namespace

bool clipRange(const Clip &clip, Ticks &in, Ticks &out)
{
    if (!clip.file || clip.program < 0 || static_cast<std::size_t>(clip.program) >= clip.file->programs.size())
        return false;
    const ProgramInfo &p = clip.file->programs[static_cast<std::size_t>(clip.program)];
    const StreamInfo *s = p.referenceStream();
    if (!s)
        return false;
    if (s->kind != StreamKind::Video) {
        in = std::max<Ticks>(clip.in, 0);
        out = clip.out == kNoTime ? p.duration : std::min(clip.out, p.duration);
        return out > in;
    }
    std::size_t begin = 0, end = 0;
    if (!videoRange(p, clip, begin, end, in, out))
        return false;
    in -= p.origin;
    out -= p.origin;
    return true;
}

TimelinePlanPtr planTimeline(const Timeline &timeline, bool loop, std::string &error)
{
    error.clear();
    auto plan = std::make_shared<TimelinePlan>();
    plan->mux = timeline.mux;
    plan->mux.pcrInterval = std::clamp(plan->mux.pcrInterval, 5, 100);
    plan->mux.psiInterval = std::clamp(plan->mux.psiInterval, 20, 1000);
    PidAllocator pids;
    std::set<int> numbers;
    std::map<const FileIndex *, const Track *> entitlements; // the EMMs of a file are needed only once
    for (const Track &track : timeline.tracks) {
        if (track.clips.empty())
            continue;
        TrackPlan t;
        AudioRest rest;
        for (const Clip &clip : track.clips) {
            ClipPlan c;
            const bool first = clip.file && entitlements.emplace(clip.file.get(), &track).first->second == &track;
            if (!ClipPlanner(clip, c, rest, first).run(error))
                return nullptr;
            t.encrypted = t.encrypted || c.encrypted;
            t.duration += c.duration();
            t.clips.push_back(std::move(c));
        }
        const ProgramInfo &first = *t.clips.front().program;
        if (t.encrypted) {
            const std::string name = "Program " + std::to_string(first.number) + " is encrypted, so its time stamps cannot be changed";
            if (loop || t.clips.size() > 1) {
                error = name + ". It can be cut or merged with others, but not joined or repeated; \"Keep packets\" can do that, with a jump of the clock that the stream announces";
                return nullptr;
            }
            plan->warnings.push_back(name + ": it keeps the ones of the file, and sound and picture can end up to a second apart");
        }
        t.programNumber = track.programNumber > 0 ? track.programNumber : first.number;
        while (!numbers.insert(t.programNumber).second)
            t.programNumber = t.programNumber % 65535 + 1;
        t.name = track.name.empty() ? first.name : track.name;
        t.provider = track.provider.empty() ? first.provider : track.provider;
        assignPids(t, pids, plan->warnings);
        plan->tracks.push_back(std::move(t));
    }
    if (plan->tracks.empty()) {
        error = "There is no clip on the timeline";
        return nullptr;
    }
    for (TrackPlan &t : plan->tracks) {
        t.pmtPid = pids.take(t.clips.front().program->pmtPid);
        plan->duration = std::max(plan->duration, t.duration);
        plan->lead = std::max(plan->lead, t.clips.front().start - t.clips.front().firstRelease);
    }
    collectCa(*plan);
    if (!findRate(*plan, loop, error))
        return nullptr;
    for (TrackPlan &t : plan->tracks)
        if (t.encrypted) { // so that the stamps are the ones of the file
            const ClipPlan &clip = t.clips.front();
            t.clockOffset = clip.program->clock.baseAt(clip.firstPacket) - (plan->lead - clip.start) - plan->delay - plan->mux.startPcr;
        }
    if (plan->bitrate <= 0) {
        error = "The clips have no time stamps";
        return nullptr;
    }
    return plan;
}

} // namespace tse
