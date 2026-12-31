#include "TestStream.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>

namespace test {

namespace {

class Bits
{
public:
    void put(unsigned v, int n)
    {
        for (int i = n - 1; i >= 0; --i) {
            if (m_used % 8 == 0)
                m_data.push_back(0);
            m_data.back() = static_cast<std::uint8_t>(m_data.back() | (((v >> i) & 1u) << (7 - m_used % 8)));
            ++m_used;
        }
    }
    void ue(unsigned v)
    {
        int n = 0;
        while (((v + 1) >> n) > 1)
            ++n;
        put(0, n);
        put(v + 1, n + 1);
    }
    Bytes nal(int header)
    {
        put(1, 1);
        Bytes out{0, 0, 0, 1, static_cast<std::uint8_t>(header)};
        int zeros = 0;
        for (std::uint8_t b : m_data) {
            if (zeros >= 2 && b <= 3) {
                out.push_back(3);
                zeros = 0;
            }
            zeros = b ? 0 : zeros + 1;
            out.push_back(b);
        }
        return out;
    }

private:
    Bytes m_data;
    int m_used = 0;
};

void append(Bytes &a, const Bytes &b) { a.insert(a.end(), b.begin(), b.end()); }

Bytes sps()
{
    Bits b; // Main profile, 320x180, 25 fps
    b.put(77, 8); b.put(0, 8); b.put(31, 8);
    b.ue(0); b.ue(0); b.ue(0); b.ue(4); b.ue(2); b.put(0, 1);
    b.ue(19); b.ue(11); b.put(1, 1); b.put(1, 1);
    b.put(1, 1); b.ue(0); b.ue(0); b.ue(0); b.ue(6);
    b.put(1, 1); b.put(0, 4); b.put(1, 1); b.put(0, 16); b.put(1, 16); b.put(0, 16); b.put(50, 16); b.put(1, 1);
    b.put(0, 4);
    return b.nal(0x67);
}

Bytes pps()
{
    Bits b;
    b.ue(0); b.ue(0); b.put(0, 2); b.ue(0); b.ue(0); b.ue(0); b.put(0, 3); b.ue(0); b.ue(0); b.ue(0); b.put(0, 3);
    return b.nal(0x68);
}

// The number of a frame in bytes that look like nothing else
Bytes mark(int number)
{
    Bytes m{0xA5, 0x5A};
    for (int i = 0; i < 6; ++i)
        m.push_back(static_cast<std::uint8_t>(0x40 | ((number >> (4 * i)) & 15)));
    return m;
}

std::vector<int> findMarks(const Bytes &d)
{
    std::vector<int> numbers;
    for (std::size_t i = 0; i + 8 <= d.size(); ++i)
        if (d[i] == 0xA5 && d[i + 1] == 0x5A) {
            int n = 0;
            for (int k = 0; k < 6; ++k)
                n |= (d[i + 2 + static_cast<std::size_t>(k)] & 15) << (4 * k);
            numbers.push_back(n);
            i += 7;
        }
    return numbers;
}

struct Picture
{
    int display = 0;
    char type = 'P';
    bool idr = false, recovery = false;
};

Bytes picture(const Picture &p, int number, int order, int frameNum)
{
    Bytes out{0, 0, 0, 1, 9, 0xF0};
    if (p.idr || p.recovery) {
        append(out, sps());
        append(out, pps());
    }
    if (p.recovery)
        append(out, {0, 0, 0, 1, 6, 6, 1, 0xC4, 0x80});
    Bits b;
    b.ue(0);
    b.ue(p.type == 'I' ? 7 : p.type == 'P' ? 5 : 6);
    b.ue(0);
    b.put(static_cast<unsigned>(frameNum & 15), 4);
    if (p.idr)
        b.ue(0);
    b.put(static_cast<unsigned>(order & 255), 8);
    append(out, b.nal(p.idr ? 0x65 : p.type == 'B' ? 0x01 : 0x41));
    append(out, mark(number));
    const std::size_t size = p.type == 'I' ? 22000 : p.type == 'P' ? 7000 : 2500;
    while (out.size() < size)
        out.push_back(static_cast<std::uint8_t>(0x30 + out.size() % 64));
    return out;
}

Bytes audioFrame(int number)
{
    const std::size_t size = 341; // 128 kbit/s
    Bytes f{0xFF, 0xF1, 0x4C, static_cast<std::uint8_t>(0x80 | (size >> 11)), static_cast<std::uint8_t>(size >> 3),
            static_cast<std::uint8_t>(((size & 7) << 5) | 0x1F), 0xFC};
    append(f, mark(number));
    while (f.size() < size)
        f.push_back(static_cast<std::uint8_t>(0x20 + f.size() % 90));
    return f;
}

void putStamp(Bytes &out, int prefix, std::int64_t t27)
{
    const std::int64_t s = (t27 / 300) & 0x1FFFFFFFFLL;
    out.push_back(static_cast<std::uint8_t>((prefix << 4) | ((s >> 29) & 14) | 1));
    out.push_back(static_cast<std::uint8_t>(s >> 22));
    out.push_back(static_cast<std::uint8_t>(((s >> 14) & 0xFE) | 1));
    out.push_back(static_cast<std::uint8_t>(s >> 7));
    out.push_back(static_cast<std::uint8_t>(((s << 1) & 0xFE) | 1));
}

Bytes pes(int id, std::int64_t pts, std::int64_t dts, const Bytes &data, bool more = false)
{
    const bool both = pts != dts;
    Bytes out{0, 0, 1, static_cast<std::uint8_t>(id), 0, 0, 0x84, static_cast<std::uint8_t>(both ? 0xC0 : 0x80), static_cast<std::uint8_t>(both ? 10 : 5)};
    putStamp(out, both ? 3 : 2, pts);
    if (both)
        putStamp(out, 1, dts);
    if (more) { // ESCR, ES_rate, CRC, and an extension with private data, a counter and TREF
        const std::int64_t clock = (dts - 1'000'003) % (300LL << 33), base = clock / 300, x = clock % 300;
        const std::uint64_t bits = (3ull << 46) | (static_cast<std::uint64_t>(base >> 30) << 43) | (1ull << 42) | (static_cast<std::uint64_t>((base >> 15) & 0x7FFF) << 27) | (1ull << 26)
            | (static_cast<std::uint64_t>(base & 0x7FFF) << 11) | (1ull << 10) | (static_cast<std::uint64_t>(x) << 1) | 1;
        for (int shift = 40; shift >= 0; shift -= 8)
            out.push_back(static_cast<std::uint8_t>(bits >> shift));
        append(out, {0x80, 0x12, 0x35, 0xAA, 0x55, 0xAF});
        append(out, Bytes(16, 0x5A));
        append(out, {0x81, 0xC1, 0x86, 0xFE});
        putStamp(out, 15, dts);
        out[7] = static_cast<std::uint8_t>(out[7] | 0x33);
        out[8] = static_cast<std::uint8_t>(out.size() - 9);
    }
    append(out, data);
    if (id < 0xE0) {
        const std::size_t n = out.size() - 6;
        out[4] = static_cast<std::uint8_t>(n >> 8);
        out[5] = static_cast<std::uint8_t>(n);
    }
    return out;
}

std::uint32_t crc(const Bytes &d, std::size_t n)
{
    std::uint32_t c = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < n; ++i) {
        c ^= static_cast<std::uint32_t>(d[i]) << 24;
        for (int k = 0; k < 8; ++k)
            c = c & 0x80000000u ? (c << 1) ^ 0x04C11DB7u : c << 1;
    }
    return c;
}

Bytes section(Bytes s)
{
    const std::size_t n = s.size() + 4 - 3;
    s[1] = static_cast<std::uint8_t>(s[1] | (n >> 8));
    s[2] = static_cast<std::uint8_t>(n);
    const std::uint32_t c = crc(s, s.size());
    for (int i = 3; i >= 0; --i)
        s.push_back(static_cast<std::uint8_t>(c >> (8 * i)));
    return s;
}

std::uint8_t hi(int v) { return static_cast<std::uint8_t>(v >> 8); }
std::uint8_t lo(int v) { return static_cast<std::uint8_t>(v); }

struct Item
{
    int pid = 0;
    std::int64_t release = 0, deadline = 0;
    Bytes data;
    std::size_t sent = 0;
    bool random = false;
    std::int64_t nextDts = -1;
    std::int64_t spliceDts = -1; // with splice_countdown
};

} // namespace

Bytes makeStream(const StreamOptions &o, const Filter &filter)
{
    // Pictures in decoding order
    std::vector<Picture> pictures;
    for (int start = 0; start < o.frames; start += o.gop) {
        const int end = std::min(start + o.gop, o.frames);
        Picture i;
        i.display = start;
        i.type = 'I';
        i.idr = start == 0 || !o.openGop;
        i.recovery = !i.idr;
        pictures.push_back(i);
        if (i.recovery && o.reorder) // of the group before, but decoded after this I picture
            for (int k = std::max(start - 2, 1); k < start; ++k)
                pictures.push_back({k, 'B'});
        const int own = o.openGop && o.reorder && end < o.frames ? end - 2 : end;
        for (int k = start + 1; k < own; k += 3) {
            if (!o.reorder) {
                for (int j = k; j < std::min(k + 3, own); ++j)
                    pictures.push_back({j, 'P'});
                continue;
            }
            const int last = std::min(k + 2, own - 1);
            pictures.push_back({last, 'P'});
            for (int j = k; j < last; ++j)
                pictures.push_back({j, 'B'});
        }
    }

    const std::int64_t delay = static_cast<std::int64_t>(o.delay * 27e6);
    std::vector<Item> items;
    int sequence = 0, frameNum = 0;
    for (std::size_t i = 0; i < pictures.size(); ++i) {
        const Picture &p = pictures[i];
        if (p.idr) {
            sequence = p.display;
            frameNum = 0;
        }
        Item item;
        item.pid = o.videoPid;
        const std::int64_t dts = delay + static_cast<std::int64_t>(i) * kFrame;
        const std::int64_t pts = delay + (p.display + (o.reorder ? 1 : 0)) * kFrame;
        item.release = dts - delay;
        item.deadline = dts;
        item.random = p.type == 'I';
        item.data = pes(0xE0, o.firstPcr + pts, o.firstPcr + dts, picture(p, o.firstNumber + p.display, 2 * (p.display - sequence), frameNum), o.moreClocks);
        if (o.moreClocks && item.random)
            item.nextDts = o.firstPcr + dts + kFrame;
        if (const int distance = static_cast<int>(i) - o.splicePicture; o.splicePicture >= 0 && distance >= -4 && distance < 2)
            item.spliceDts = o.firstPcr + delay + o.splicePicture * kFrame;
        if (p.type != 'B')
            ++frameNum;
        const std::size_t part = item.data.size() / static_cast<std::size_t>(o.pesPerPicture) + 1;
        Bytes all = item.data;
        item.data.resize(std::min(part, all.size()));
        items.push_back(item);
        for (std::size_t from = part; from < all.size(); from += part) {
            item.random = false;
            item.nextDts = item.spliceDts = -1;
            item.data = {0, 0, 1, 0xE0, 0, 0, 0x80, 0, 0};
            item.data.insert(item.data.end(), all.begin() + static_cast<std::ptrdiff_t>(from), all.begin() + static_cast<std::ptrdiff_t>(std::min(from + part, all.size())));
            items.push_back(item);
        }
    }
    if (o.audioPid) {
        const int count = static_cast<int>(static_cast<std::int64_t>(o.frames) * kFrame / kAudioFrame);
        Bytes carry;
        for (int k = 0; k < count; k += o.framesPerPes) {
            Bytes data = carry;
            carry.clear();
            for (int j = k; j < std::min(k + o.framesPerPes, count); ++j)
                append(data, audioFrame(o.firstNumber + j));
            if (o.unalignedAudio && k + o.framesPerPes < count) {
                carry.assign(data.end() - 100, data.end());
                data.resize(data.size() - 100);
            }
            Item item;
            item.pid = o.audioPid;
            const std::int64_t pts = delay + (o.reorder ? kFrame : 0) + k * kAudioFrame;
            item.release = pts - std::min<std::int64_t>(delay / 4, 3'240'000); // more than 120 ms do not fit into the buffer
            item.deadline = pts;
            item.data = pes(0xC0, o.firstPcr + pts, o.firstPcr + pts, data);
            items.push_back(std::move(item));
        }
    }

    // PSI
    const auto version = static_cast<std::uint8_t>(0xC1 | (o.psiVersion << 1));
    Bytes pat = section({0, 0xB0, 0, 0, 1, version, 0, 0, hi(o.program), lo(o.program), hi(0xE000 | o.pmtPid), lo(o.pmtPid)});
    Bytes pmt{2, 0xB0, 0, hi(o.program), lo(o.program), version, 0, 0, hi(0xE000 | o.videoPid), lo(o.videoPid), 0xF0, 0,
              0x1B, hi(0xE000 | o.videoPid), lo(o.videoPid), 0xF0, 0};
    if (o.audioPid)
        append(pmt, {0x0F, hi(0xE000 | o.audioPid), lo(o.audioPid), 0xF0, 6, 0x0A, 4, 'e', 'n', 'g', 0});
    if (o.splice)
        append(pmt, {0x86, 0xE1, 0x20, 0xF0, 0});
    pmt = section(pmt);
    Bytes sdt{0x42, 0xF0, 0, 0, 1, version, 0, 0, 0, 1, 0xFF, hi(o.program), lo(o.program), 0xFC, 0x80, static_cast<std::uint8_t>(5 + o.service.size()),
              0x48, static_cast<std::uint8_t>(3 + o.service.size()), 1, 0, static_cast<std::uint8_t>(o.service.size())};
    append(sdt, Bytes(o.service.begin(), o.service.end()));
    sdt = section(sdt);
    Bytes splice;
    if (o.splice) { // time_signal
        const std::int64_t pts = ((o.firstPcr + delay + 101 * kFrame) / 300) & 0x1FFFFFFFFLL;
        splice = section({0xFC, 0x30, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xF0, 5, 6, static_cast<std::uint8_t>(0xFE | (pts >> 32)), static_cast<std::uint8_t>(pts >> 24),
                          static_cast<std::uint8_t>(pts >> 16), static_cast<std::uint8_t>(pts >> 8), static_cast<std::uint8_t>(pts), 0, 0});
    }

    // One slot after the other at the constant rate
    std::map<int, std::deque<Item *>> queues;
    std::size_t left = items.size();
    for (Item &i : items)
        queues[i.pid].push_back(&i);
    std::map<int, int> cc;
    Bytes out;
    std::int64_t nextPsi = 0, nextSdt = 0, nextPcr = 0;
    bool spliceSent = !o.splice;
    std::deque<std::pair<int, const Bytes *>> tables;
    std::uint64_t number = 0;
    std::int64_t videoPackets = 0, splice0 = 0;
    std::vector<std::pair<std::size_t, std::int64_t>> counts; // where they are, and the number of the packet
    for (std::uint64_t slot = 0; left; ++slot) {
        const auto now = static_cast<std::int64_t>(static_cast<double>(slot) * 188 * 8 * 27e6 / o.bitrate);
        std::uint8_t p[188];
        std::memset(p, 0xFF, sizeof p);
        p[0] = 0x47;
        auto head = [&](int pid, bool start, int flags) {
            p[1] = static_cast<std::uint8_t>((start ? 0x40 : 0) | (pid >> 8));
            p[2] = static_cast<std::uint8_t>(pid);
            if (flags & 1)
                cc[pid] = (cc.count(pid) ? cc[pid] + 1 : 0) & 15;
            p[3] = static_cast<std::uint8_t>((flags << 4) | (cc.count(pid) ? cc[pid] : 15));
        };
        if (now >= nextPsi) {
            nextPsi = now + 2'700'000;
            tables.push_back({0, &pat});
            tables.push_back({o.pmtPid, &pmt});
        }
        if (now >= nextSdt) {
            nextSdt = now + 27'000'000;
            tables.push_back({0x11, &sdt});
        }
        if (!spliceSent && now >= 95 * kFrame) {
            spliceSent = true;
            tables.push_back({0x120, &splice});
        }
        if (!tables.empty()) {
            head(tables.front().first, true, 1);
            p[4] = 0;
            std::copy(tables.front().second->begin(), tables.front().second->end(), p + 5);
            tables.pop_front();
        } else {
            Item *best = nullptr;
            for (auto &q : queues)
                if (!q.second.empty() && q.second.front()->release <= now && (!best || q.second.front()->deadline < best->deadline))
                    best = q.second.front();
            const bool pcr = now >= nextPcr;
            if (pcr) {
                nextPcr = now + 810'000;
                if (!best || best->pid != o.videoPid)
                    best = nullptr;
            }
            if (!best && !pcr) {
                p[1] = 0x1F;
                p[3] = 0x10;
            } else {
                const bool start = best && best->sent == 0;
                const bool splicing = start && best->nextDts >= 0;
                const std::size_t before = pcr ? 8 : start && best->random ? 2 : 0;
                const bool counting = start && best->spliceDts >= 0;
                const std::size_t head_ = counting && !before ? 2 : before;
                std::size_t fields = head_ + (splicing ? 12 : 0) + (counting ? 8 : 0);
                const std::size_t n = best ? std::min(best->data.size() - best->sent, 184 - fields) : 0;
                const std::size_t adaptation = 184 - n;
                head(best ? best->pid : o.videoPid, start, (adaptation ? 2 : 0) | (n ? 1 : 0));
                if (adaptation) {
                    p[4] = static_cast<std::uint8_t>(adaptation - 1);
                    if (adaptation > 1)
                        p[5] = static_cast<std::uint8_t>((pcr ? 0x10 : 0) | (start && best->random ? 0x40 : 0) | (splicing ? 1 : 0));
                    if (splicing) { // legal time window, piecewise rate, DTS_next_AU
                        Bytes e{11, 0xFF, 0x81, 0x23, 0xC0, 0x12, 0x34};
                        putStamp(e, 3, best->nextDts);
                        std::copy(e.begin(), e.end(), p + 4 + before);
                    }
                    if (counting) { // splice_countdown, and an extension with only DTS_next_AU
                        Bytes e{0, 6, 0x3F};
                        putStamp(e, 0, best->spliceDts);
                        std::copy(e.begin(), e.end(), p + 4 + head_);
                        p[5] = static_cast<std::uint8_t>(p[5] | 5);
                        counts.push_back({out.size() + 4 + head_, videoPackets});
                    }
                    if (pcr) {
                        const std::int64_t v = (o.firstPcr + now) % (300LL << 33);
                        const std::int64_t base = v / 300;
                        const int ext = static_cast<int>(v % 300);
                        p[6] = static_cast<std::uint8_t>(base >> 25);
                        p[7] = static_cast<std::uint8_t>(base >> 17);
                        p[8] = static_cast<std::uint8_t>(base >> 9);
                        p[9] = static_cast<std::uint8_t>(base >> 1);
                        p[10] = static_cast<std::uint8_t>(((base & 1) << 7) | 0x7E | (ext >> 8));
                        p[11] = static_cast<std::uint8_t>(ext);
                    }
                }
                if (n && best->pid == o.videoPid) {
                    if (start && best->spliceDts >= 0 && o.firstPcr + best->deadline == best->spliceDts)
                        splice0 = videoPackets;
                    ++videoPackets;
                }
                if (n) {
                    std::copy_n(best->data.begin() + static_cast<std::ptrdiff_t>(best->sent), n, p + 188 - n);
                    best->sent += n;
                    if (best->sent == best->data.size()) {
                        queues[best->pid].pop_front();
                        --left;
                    }
                }
            }
        }
        if (!filter || filter(number, p))
            out.insert(out.end(), p, p + 188);
        ++number;
    }
    for (const auto &[at, n] : counts)
        out[at] = static_cast<std::uint8_t>(splice0 - 1 - n);
    return out;
}

void save(const std::string &path, const Bytes &data)
{
    std::FILE *f = std::fopen(path.c_str(), "wb");
    if (f) {
        if (!data.empty())
            std::fwrite(data.data(), 1, data.size(), f);
        std::fclose(f);
    }
}

Bytes load(const std::string &path)
{
    Bytes data;
    if (std::FILE *f = std::fopen(path.c_str(), "rb")) {
        std::fseek(f, 0, SEEK_END);
        data.resize(static_cast<std::size_t>(std::ftell(f)));
        std::fseek(f, 0, SEEK_SET);
        data.resize(std::fread(data.data(), 1, data.size(), f));
        std::fclose(f);
    }
    return data;
}

Demuxed demux(const Bytes &s, bool torn)
{
    Demuxed r;
    std::map<int, int> last;
    std::map<int, Bytes> open;
    std::map<int, std::uint64_t> openAt;
    std::map<int, std::pair<std::int64_t, bool>> openSplice;
    std::map<int, bool> openCount;
    auto close = [&](int pid) {
        auto it = open.find(pid);
        if (it == open.end())
            return;
        const Bytes &d = it->second;
        Pes p;
        p.packet = openAt[pid];
        auto stamp = [&](std::size_t i) {
            return (static_cast<std::int64_t>((d[i] >> 1) & 7) << 30) | (d[i + 1] << 22) | ((d[i + 2] >> 1) << 15) | (d[i + 3] << 7) | (d[i + 4] >> 1);
        };
        if (d.size() < 9 || d[0] || d[1] || d[2] != 1) {
            r.problem = "PES without start code on PID " + std::to_string(pid);
        } else {
            const std::size_t header = 9u + d[8], length = static_cast<std::size_t>((d[4] << 8) | d[5]);
            if (d[7] & 0x80)
                p.pts = p.dts = stamp(9);
            if (d[7] & 0x40)
                p.dts = stamp(14);
            std::size_t at = 9u + (d[7] & 0x80 ? 5 : 0) + (d[7] & 0x40 ? 5 : 0);
            if (d[7] & 0x20) {
                std::uint64_t v = 0;
                for (std::size_t i = 0; i < 6; ++i)
                    v = (v << 8) | d[at + i];
                if (!((v >> 42) & 1) || !((v >> 26) & 1) || !((v >> 10) & 1) || !(v & 1))
                    r.problem = "ESCR without marker bits";
                p.escr = static_cast<std::int64_t>((((v >> 43) & 7) << 30 | ((v >> 27) & 0x7FFF) << 15 | ((v >> 11) & 0x7FFF)) * 300 + ((v >> 1) & 0x1FF));
                // What follows is always the same in these streams
                if (d[at + 6] != 0x80 || d[at + 11] != 0xAF || d[at + 27] != 0x5A || d[at + 31] != 0xFE || (d[at + 32] >> 4) != 15 || header != at + 37)
                    r.problem = "The PES header is damaged";
                p.tref = stamp(at + 32);
            }
            if (length && length + 6 != d.size())
                r.problem = "PES_packet_length " + std::to_string(length) + " but " + std::to_string(d.size() - 6) + " bytes on PID " + std::to_string(pid);
            p.data.assign(d.begin() + static_cast<std::ptrdiff_t>(std::min(header, d.size())), d.end());
            p.numbers = findMarks(p.data);
            p.nextDts = openSplice[pid].first;
            p.timeWindow = openSplice[pid].second;
            p.countdown = openCount[pid];
            for (std::size_t i = 0; i + 6 < p.data.size() && p.type == '?' && d[3] >= 0xE0; ++i)
                if (!p.data[i] && !p.data[i + 1] && p.data[i + 2] == 1 && ((p.data[i + 3] & 31) == 5 || (p.data[i + 3] & 31) == 1))
                    p.type = (p.data[i + 3] & 31) == 5 ? 'I' : p.data[i + 3] == 1 ? 'B' : 'P';
        }
        r.pes[pid].push_back(std::move(p));
        open.erase(it);
    };
    if (s.size() % 188)
        r.problem = "The size is not a multiple of 188";
    for (std::size_t at = 0; at + 188 <= s.size(); at += 188, ++r.packets) {
        const std::uint8_t *p = s.data() + at;
        if (p[0] != 0x47) {
            r.problem = "No sync byte";
            break;
        }
        const int pid = ((p[1] & 31) << 8) | p[2];
        if (pid == 0x1FFF) {
            ++r.nulls;
            continue;
        }
        const bool payload = p[3] & 0x10;
        if (payload) {
            if (last.count(pid) && ((last[pid] + 1) & 15) != (p[3] & 15))
                ++r.ccErrors[pid];
            last[pid] = p[3] & 15;
        }
        std::size_t off = 4;
        if (p[3] & 0x20) {
            off = 5u + p[4];
            if (off > 188 || (!payload && p[4] != 183))
                r.problem = "Bad adaptation field length";
            if (p[4] >= 7 && (p[5] & 0x10)) {
                const std::int64_t base = (static_cast<std::int64_t>(p[6]) << 25) | (p[7] << 17) | (p[8] << 9) | (p[9] << 1) | (p[10] >> 7);
                r.pcr[pid].push_back({r.packets, base * 300 + (((p[10] & 1) << 8) | p[11])});
            }
        }
        if (!payload || off >= 188)
            continue;
        if (p[1] & 0x40) {
            if (p[off] == 0 && p[off + 1] == 0 && p[off + 2] == 1) {
                close(pid);
                open[pid].assign(p + off, p + 188);
                openAt[pid] = r.packets;
                openSplice[pid] = {-1, false};
                openCount[pid] = (p[3] & 0x20) && p[4] > 0 && (p[5] & 4);
                if ((p[3] & 0x20) && p[4] > 0 && (p[5] & 5) == 5) {
                    const std::uint8_t *e = p + 7 + (p[5] & 0x10 ? 6 : 0);
                    if (e[0] != 6 || e[1] != 0x3F)
                        r.problem = "The adaptation field is damaged";
                    openSplice[pid].first = (static_cast<std::int64_t>((e[2] >> 1) & 7) << 30) | (e[3] << 22) | ((e[4] >> 1) << 15) | (e[5] << 7) | (e[6] >> 1);
                } else if ((p[3] & 0x20) && p[4] > 0 && (p[5] & 1) && p[6 + (p[5] & 0x10 ? 6 : 0)] == 1) {
                    // DTS_next_AU has been taken out of it
                } else if ((p[3] & 0x20) && p[4] > 0 && (p[5] & 1)) {
                    const std::uint8_t *e = p + 6 + (p[5] & 0x10 ? 6 : 0);
                    if (e[0] != 11 || (e[1] & 0xE0) != 0xE0 || (e[7] >> 4) != 3 || e[4] != 0xC0)
                        r.problem = "The adaptation field is damaged";
                    openSplice[pid] = {(static_cast<std::int64_t>((e[7] >> 1) & 7) << 30) | (e[8] << 22) | ((e[9] >> 1) << 15) | (e[10] << 7) | (e[11] >> 1), (e[2] & 0x80) != 0};
                }
                continue;
            }
            const std::size_t start = off + 1u + p[off];
            if (start + 3 < 188) {
                const std::size_t n = 3u + (((p[start + 1] & 15u) << 8) | p[start + 2]);
                if (start + n <= 188) {
                    Bytes section(p + start, p + start + n);
                    if (crc(section, n))
                        r.problem = "Wrong CRC on PID " + std::to_string(pid);
                    auto &all = r.sections[pid];
                    if (all.empty() || all.back() != section)
                        all.push_back(section);
                }
            }
        } else if (open.count(pid)) {
            open[pid].insert(open[pid].end(), p + off, p + 188);
        }
    }
    const std::string problem = r.problem;
    while (!open.empty())
        close(open.begin()->first);
    if (torn) // the last PES packets do not have to be complete
        r.problem = problem;
    return r;
}

void Rewriter::section(int pid, const Bytes &section)
{
    Bytes data{0};
    append(data, section);
    for (std::size_t at = 0; at < data.size(); at += 184) {
        Bytes p{0x47, static_cast<std::uint8_t>((at ? 0 : 0x40) | (pid >> 8)), lo(pid), 0x10};
        p.insert(p.end(), data.begin() + static_cast<std::ptrdiff_t>(at), data.begin() + static_cast<std::ptrdiff_t>(std::min(at + 184, data.size())));
        p.resize(188, 0xFF);
        m_tables.push_back(p);
    }
}

void Rewriter::packet(const Bytes &packet) { m_others.push_back(packet); }

Bytes Rewriter::run(const Bytes &stream, const Change &change)
{
    Rewriter r;
    Bytes out;
    out.reserve(stream.size());
    std::map<int, int> cc;
    std::int64_t table = -2;
    for (std::size_t at = 0; at + 188 <= stream.size(); at += 188) {
        Bytes p(stream.begin() + static_cast<std::ptrdiff_t>(at), stream.begin() + static_cast<std::ptrdiff_t>(at) + 188);
        const auto number = static_cast<std::int64_t>(at / 188);
        const bool own = !(p[1] == 0x1F && p[2] == 0xFF) && change(static_cast<std::uint64_t>(number), p.data(), r);
        if (!own) {
            // A receiver takes in tables at 1 Mbit/s, which is every other packet of 2 Mbit/s
            if (!r.m_tables.empty() && number >= table + 2) {
                p = r.m_tables.front();
                r.m_tables.erase(r.m_tables.begin());
                table = number;
            } else if (r.m_tables.empty() && !r.m_others.empty()) {
                p = r.m_others.front();
                r.m_others.erase(r.m_others.begin());
            } else {
                p.assign(188, 0xFF);
                p[0] = 0x47;
                p[1] = 0x1F;
                p[3] = 0x10;
            }
        }
        const int pid = ((p[1] & 31) << 8) | p[2];
        if (pid != 0x1FFF) {
            int &c = cc.emplace(pid, 15).first->second;
            if (p[3] & 0x10)
                c = (c + 1) & 15;
            p[3] = static_cast<std::uint8_t>((p[3] & 0xF0) | c);
        }
        append(out, p);
    }
    return out;
}

Bytes withCrc(Bytes s)
{
    s[1] = static_cast<std::uint8_t>(s[1] & 0xF0);
    return section(std::move(s));
}

Bytes smallPes(int pid, int streamId, const Bytes &data, std::int64_t pts)
{
    Bytes d{0, 0, 1, static_cast<std::uint8_t>(streamId), 0, 0, 0x80, static_cast<std::uint8_t>(pts < 0 ? 0 : 0x80), static_cast<std::uint8_t>(pts < 0 ? 0 : 5)};
    if (pts >= 0)
        putStamp(d, 2, pts * 300);
    append(d, data);
    d[5] = static_cast<std::uint8_t>(d.size() - 6);
    Bytes p{0x47, static_cast<std::uint8_t>(0x40 | (pid >> 8)), lo(pid), 0x30, static_cast<std::uint8_t>(183 - d.size()), 0};
    p.resize(188 - d.size(), 0xFF);
    append(p, d);
    return p;
}

void crypt(Bytes &stream, int pid)
{
    for (std::size_t at = 0; at + 188 <= stream.size(); at += 188) {
        std::uint8_t *p = stream.data() + at;
        if ((((p[1] & 31) << 8) | p[2]) != pid || !(p[3] & 0x10))
            continue;
        for (std::size_t i = p[3] & 0x20 ? 5u + p[4] : 4u; i < 188; ++i)
            p[i] = static_cast<std::uint8_t>(p[i] ^ 0x5C);
        p[3] ^= 0x80;
    }
}

std::string scratch(const std::string &name)
{
    static const std::string folder = [] {
        const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
        std::filesystem::path p = std::filesystem::temp_directory_path() / ("tscore-test-" + std::to_string(id));
        std::filesystem::create_directories(p);
        return p.string();
    }();
    return folder + "/" + name;
}

} // namespace test
