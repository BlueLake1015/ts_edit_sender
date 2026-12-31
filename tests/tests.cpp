// Tests of tscore. Each group runs on its own: tscore_tests <group>
#include "Standard.h"
#include "TestStream.h"

#include "tscore/FileSource.h"
#include "tscore/Sender.h"
#include "tscore/Timeline.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <numeric>
#include <random>
#include <set>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using Handle = SOCKET;
static void closeHandle(Handle h) { closesocket(h); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using Handle = int;
static void closeHandle(Handle h) { ::close(h); }
#endif

using namespace tse;
using test::Bytes;
using test::Demuxed;
using test::StreamOptions;

static int g_failures = 0;
static const char *g_part = "";

static void check(bool ok, const char *what, int line)
{
    if (!ok) {
        ++g_failures;
        std::printf("FAILED line %d [%s]: %s\n", line, g_part, what);
    }
}
template <typename A, typename B>
static void checkEqual(const A &a, const B &b, const char *what, int line)
{
    if (!(a == static_cast<A>(b))) {
        ++g_failures;
        std::printf("FAILED line %d [%s]: %s: %s, expected %s\n", line, g_part, what, std::to_string(a).c_str(), std::to_string(b).c_str());
    }
}
#define CHECK(x) check(static_cast<bool>(x), #x, __LINE__)
#define EQUAL(a, b) checkEqual(a, b, #a, __LINE__)
#define PART(name) g_part = name

static FileIndexPtr scan(const std::string &name, const Bytes &data, const RecoveryOptions &options = {})
{
    const std::string path = test::scratch(name);
    test::save(path, data);
    std::string error;
    FileIndexPtr f = scanFile(path, options, error);
    if (!f)
        std::printf("scan of %s: %s\n", name.c_str(), error.c_str());
    check(f != nullptr, "the file can be read", __LINE__);
    if (!f)
        std::exit(1);
    return f;
}

static Bytes run(PacketSource &source)
{
    Bytes out;
    TimedPacket p;
    Ticks last = -1;
    bool ordered = true;
    while (source.next(p)) {
        ordered = ordered && p.time >= last;
        last = p.time;
        out.insert(out.end(), p.data.begin(), p.data.end());
    }
    CHECK(source.error().empty());
    CHECK(ordered);
    return out;
}

static Bytes render(const Timeline &t, int loops = 1, TimelinePlanPtr *planOut = nullptr)
{
    std::string error;
    TimelinePlanPtr plan = planTimeline(t, loops != 1, error);
    if (!plan) {
        std::printf("plan: %s\n", error.c_str());
        CHECK(!"planned");
        return {};
    }
    if (planOut)
        *planOut = plan;
    auto source = openTimeline(plan, loops);
    Bytes out = run(*source);
    EQUAL(source->status().late, 0);
    return out;
}

// PCRs against the exact line through the first one
static void checkPcrs(const Demuxed &d, int pid, double bitrate, double maxInterval)
{
    auto it = d.pcr.find(pid);
    CHECK(it != d.pcr.end() && it->second.size() > 5);
    if (it == d.pcr.end())
        return;
    double worst = 0, interval = 0;
    for (std::size_t i = 1; i < it->second.size(); ++i) {
        const double expected = static_cast<double>(it->second[i].first - it->second[0].first) * 188 * 8 * 27e6 / bitrate;
        worst = std::max(worst, std::abs(static_cast<double>(wrapDiff(it->second[i].second, it->second[0].second + static_cast<std::int64_t>(expected), kPcrWrap))));
        interval = std::max(interval, toSeconds(wrapDiff(it->second[i].second, it->second[i - 1].second, kPcrWrap)));
    }
    if (worst > 2 || interval > maxInterval)
        std::printf("PCR: %.1f ticks off, interval %.4f s\n", worst, interval);
    CHECK(worst <= 2);
    CHECK(interval <= maxInterval);
}

static std::vector<int> numbers(const Demuxed &d, int pid)
{
    std::vector<int> all;
    auto it = d.pes.find(pid);
    if (it != d.pes.end())
        for (const test::Pes &p : it->second)
            all.insert(all.end(), p.numbers.begin(), p.numbers.end());
    return all;
}

// Every distance of decoding times is one picture, and display times are complete
static void checkVideo(const Demuxed &d, int pid, std::size_t pictures)
{
    const auto &pes = d.pes.at(pid);
    EQUAL(pes.size(), pictures);
    std::vector<std::int64_t> shown;
    std::int64_t base = pes[0].pts;
    bool steps = true, order = true;
    for (std::size_t i = 0; i < pes.size(); ++i) {
        steps = steps && (i == 0 || std::abs(wrapDiff(pes[i].dts, pes[i - 1].dts, kPtsWrap) - 3600) <= 1);
        order = order && wrapDiff(pes[i].pts, pes[i].dts, kPtsWrap) >= 0;
        shown.push_back(wrapDiff(pes[i].pts, base, kPtsWrap));
    }
    CHECK(steps);
    CHECK(order);
    std::sort(shown.begin(), shown.end());
    bool complete = true;
    for (std::size_t i = 1; i < shown.size(); ++i)
        complete = complete && std::abs(shown[i] - shown[i - 1] - 3600) <= 1;
    CHECK(complete);
}

// Audio continues with at most 'tolerance' (90 kHz) between the end of one PES packet and the next
static void checkAudio(const Demuxed &d, int pid, double tolerance)
{
    const auto &pes = d.pes.at(pid);
    double worst = 0;
    for (std::size_t i = 1; i < pes.size(); ++i)
        worst = std::max(worst, std::abs(static_cast<double>(wrapDiff(pes[i].pts, pes[i - 1].pts, kPtsWrap)) - 1920.0 * static_cast<double>(pes[i - 1].numbers.size())));
    if (worst > tolerance)
        std::printf("audio off by %.0f\n", worst);
    CHECK(worst <= tolerance);
}

static void checkClean(const Demuxed &d)
{
    if (!d.problem.empty())
        std::printf("%s\n", d.problem.c_str());
    CHECK(d.problem.empty());
    CHECK(d.ccErrors.empty());
}

static Clip clipOf(const FileIndexPtr &f, double in = 0, double out = -1, bool exact = false)
{
    Clip c;
    c.file = f;
    c.in = fromSeconds(in);
    c.out = out < 0 ? kNoTime : fromSeconds(out);
    c.exactOut = exact;
    return c;
}

static Timeline single(std::vector<Clip> clips)
{
    Timeline t;
    t.tracks.emplace_back();
    t.tracks[0].clips = std::move(clips);
    return t;
}

// ---------------------------------------------------------------------------------------------

static void testPackets()
{
    PART("time text");
    Ticks t = 0;
    CHECK(parseTime("83.5", t) && t == fromSeconds(83.5));
    CHECK(parseTime("01:02:03.250", t) && t == fromSeconds(3723.25));
    CHECK(!parseTime("1:x", t));
    CHECK(!parseTime("", t));
    CHECK(formatTime(fromSeconds(3723.25)) == "01:02:03.250");
    CHECK(formatTime(-fromSeconds(1.5)) == "-00:00:01.500");

    PART("wrap");
    EQUAL(wrapDiff(5, kPtsWrap - 5, kPtsWrap), 10);
    EQUAL(wrapDiff(kPtsWrap - 5, 5, kPtsWrap), -10);
    EQUAL(toPts(-300), kPtsWrap - 1);

    PART("PCR");
    Packet p;
    for (std::int64_t v : {std::int64_t{0}, std::int64_t{299}, std::int64_t{123456789012}, kPcrWrap - 1}) {
        makePcrPacket(p.data(), 0x123, 7, v);
        CHECK(packetHasPcr(p.data()) && packetPcr(p.data()) == v && packetPid(p.data()) == 0x123 && packetCc(p.data()) == 7);
    }
    makePcrPacket(p.data(), 0x123, 7, kPcrWrap + 5);
    EQUAL(packetPcr(p.data()), 5);

    PART("adaptation field");
    // PCR, OPCR, splice countdown and private data
    p.fill(0xFF);
    const std::uint8_t fields[] = {0x47, 0x01, 0x00, 0x30, 30, 0x5E, 1, 2, 3, 4, 0x7E, 6, 11, 12, 13, 14, 0x7E, 16, 0x21, 3, 'a', 'b', 'c'};
    std::copy(std::begin(fields), std::end(fields), p.begin());
    removeOpcr(p.data());
    CHECK(!packetHasOpcr(p.data()) && packetHasPcr(p.data()) && p[6] == 1 && p[11] == 6 && p[12] == 0x21 && p[14] == 'a');
    removePcr(p.data());
    CHECK(!packetHasPcr(p.data()) && p[6] == 0x21 && p[8] == 'a' && p[10] == 'c' && p[11] == 0xFF && p[4] == 30);
    const auto kept = adaptationFields(p.data());
    CHECK(kept.size() == 6 && kept[1] == 0x21);

    PART("packetize");
    for (std::size_t size : {std::size_t{1}, std::size_t{182}, std::size_t{183}, std::size_t{184}, std::size_t{185}, std::size_t{1000}}) {
        Bytes data(size);
        for (std::size_t i = 0; i < size; ++i)
            data[i] = static_cast<std::uint8_t>(i * 7);
        std::vector<Packet> packets;
        packetizePayload(0x55, data.data(), size, size == 1000 ? std::vector<std::uint8_t>{0x40} : std::vector<std::uint8_t>{}, packets);
        Bytes back;
        for (const Packet &q : packets)
            back.insert(back.end(), q.begin() + packetPayloadOffset(q.data()), q.end());
        CHECK(back == data);
        CHECK(packetUnitStart(packets[0].data()));
        CHECK(packetRandomAccess(packets[0].data()) == (size == 1000));
    }

    PART("tables");
    Pat pat;
    pat.transportStreamId = 77;
    pat.version = 5;
    for (int i = 1; i <= 60; ++i) // more than one packet
        pat.programs.push_back({i, 0x100 + i});
    std::vector<Packet> packets;
    packetizeSection(buildPat(pat), 0, packets);
    CHECK(packets.size() == 2);
    SectionAssembler assembler;
    int found = 0;
    for (std::size_t i = 0; i < packets.size(); ++i) {
        setPacketCc(packets[i].data(), static_cast<int>(i));
        assembler.push(packets[i].data(), [&](const Section &s) {
            auto q = parsePat(s);
            CHECK(q && q->transportStreamId == 77 && q->version == 5 && q->programs.size() == 60 && q->programs[59].pmtPid == 0x13C);
            ++found;
        });
    }
    EQUAL(found, 1);
    Pmt pmt;
    pmt.program = 9;
    pmt.pcrPid = 0x200;
    pmt.descriptors = {5, 1, 2};
    pmt.streams = {{0x1B, 0x200, {}}, {0x0F, 0x201, {0x0A, 4, 'd', 'e', 'u', 0}}};
    auto q = parsePmt(buildPmt(pmt));
    CHECK(q && q->program == 9 && q->pcrPid == 0x200 && q->descriptors.size() == 3 && q->streams.size() == 2 && q->streams[1].descriptors.size() == 6);
    Section broken = buildPmt(pmt);
    broken[14] ^= 1;
    CHECK(!parsePmt(broken));
    auto services = parseSdt(buildSdt(1, 0, {{9, 1, "Prov", "\xD0\x9A\xD0\xB0\xD0\xBD\xD0\xB0\xD0\xBB"}}));
    CHECK(services.size() == 1 && services[0].id == 9 && services[0].provider == "Prov" && services[0].name == "\xD0\x9A\xD0\xB0\xD0\xBD\xD0\xB0\xD0\xBB");
}

static void testReader()
{
    StreamOptions o;
    o.frames = 100;
    const Bytes plain = test::makeStream(o);
    const std::size_t count = plain.size() / 188;
    auto all = [&](const Bytes &data, std::vector<std::uint64_t> *seeks) {
        test::save(test::scratch("reader.ts"), data);
        TsReader r;
        std::string error;
        Bytes out;
        CHECK(r.open(test::scratch("reader.ts"), error));
        while (const std::uint8_t *p = r.next())
            out.insert(out.end(), p, p + 188);
        if (seeks) { // with what the first pass has found, at any place
            TsReader again;
            CHECK(again.open(test::scratch("reader.ts"), r.format(), r.runs(), error));
            for (std::uint64_t n : *seeks) {
                const std::uint8_t *p = again.seek(n) ? again.next() : nullptr;
                CHECK(p && std::memcmp(p, out.data() + n * 188, 188) == 0);
                p = again.next();
                CHECK(p && std::memcmp(p, out.data() + (n + 1) * 188, 188) == 0);
            }
        }
        return out;
    };
    std::vector<std::uint64_t> seeks{0, count - 3, 5, count / 2, count / 2 + 1, 17};
    PART("188");
    CHECK(all(plain, &seeks) == plain);
    PART("192 and 204");
    for (std::size_t extra : {std::size_t{4}, std::size_t{16}}) {
        Bytes wide;
        for (std::size_t i = 0; i < count; ++i) {
            if (extra == 4) // M2TS has its time stamp before the packet
                wide.insert(wide.end(), {0x12, 0x34, static_cast<std::uint8_t>(i), 0x47});
            wide.insert(wide.end(), plain.begin() + static_cast<std::ptrdiff_t>(i * 188), plain.begin() + static_cast<std::ptrdiff_t>(i * 188 + 188));
            if (extra == 16)
                wide.insert(wide.end(), 16, 0x47);
        }
        CHECK(all(wide, &seeks) == plain);
    }
    PART("garbage");
    Bytes dirty(1234, 0x47);
    std::mt19937 random(1);
    auto junk = [&](std::size_t n) {
        for (std::size_t i = 0; i < n; ++i)
            dirty.push_back(static_cast<std::uint8_t>(random()));
    };
    junk(777);
    const std::ptrdiff_t half = static_cast<std::ptrdiff_t>(count / 2 * 188);
    dirty.insert(dirty.end(), plain.begin(), plain.begin() + half);
    junk(5000);
    dirty.insert(dirty.end(), plain.begin() + half, plain.end());
    junk(100);
    Bytes back = all(dirty, &seeks);
    CHECK(back.size() + 3 * 188 >= plain.size() && back.size() <= plain.size() + 3 * 188);
    PART("not a transport stream");
    TsReader r;
    std::string error;
    dirty.clear();
    junk(100000);
    test::save(test::scratch("junk.ts"), dirty);
    CHECK(!r.open(test::scratch("junk.ts"), error) && !error.empty());
    test::save(test::scratch("junk.ts"), {});
    CHECK(!r.open(test::scratch("junk.ts"), error));
    CHECK(!r.open(test::scratch("missing.ts"), error));
    CHECK(!r.open(test::scratch(""), error));
}

static Bytes hex(const char *text)
{
    Bytes out;
    for (; text[0] && text[1]; text += 2)
        out.push_back(static_cast<std::uint8_t>(std::stoi(std::string(text, 2), nullptr, 16)));
    return out;
}

// The packets with 'extra' bytes behind each: their parity, or anything
static Bytes widened(const Bytes &packets, int size, bool parity)
{
    Bytes out;
    for (std::size_t i = 0; i < packets.size(); i += 188) {
        const std::uint8_t *p = packets.data() + i;
        out.insert(out.end(), p, p + 188);
        std::uint8_t more[kMaxParity] = {0x47, 0x47, 0x47};
        if (parity)
            makeParity(p, size, more);
        out.insert(out.end(), more, more + size - 188);
    }
    return out;
}

// As DVB sends it: sequence and sync bytes after EN 300 429, one bit after the other
static Bytes asSent(const Bytes &packets, int firstPhase)
{
    Bytes out = packets;
    int state[15];
    for (std::size_t n = 0; n < out.size() / 188; ++n) {
        const int phase = (static_cast<int>(n) + firstPhase) % 8;
        if (phase == 0 || n == 0) {
            static const int start[15] = {1, 0, 0, 1, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0};
            std::copy_n(start, 15, state);
        }
        auto byte = [&] {
            int b = 0;
            for (int i = 0; i < 8; ++i) {
                const int bit = state[13] ^ state[14];
                std::copy_backward(state, state + 14, state + 15);
                state[0] = bit;
                b = b * 2 + bit;
            }
            return static_cast<std::uint8_t>(b);
        };
        if (n == 0)
            for (int i = 0; i < 188 * phase - (phase ? 1 : 0); ++i)
                byte();
        std::uint8_t *p = out.data() + n * 188;
        if (phase)
            byte();
        else
            p[0] = 0xB8;
        for (int i = 1; i < 188; ++i)
            p[i] ^= byte();
    }
    return out;
}

static void testFormats()
{
    PART("parity");
    std::uint8_t packet[208];
    packet[0] = 0x47;
    for (int i = 1; i < 188; ++i)
        packet[i] = static_cast<std::uint8_t>(i * 7 + 3);
    const std::pair<int, const char *> known[] = {{204, "73d853c1759a5e29ca3a03abd8468aa9"}, {208, "cb675f27695d830f3d2feca431c60a8c62f66bbb"}}; // from the Python package reedsolo
    std::mt19937 random(7);
    for (const auto &[size, text] : known) {
        makeParity(packet, size, packet + 188);
        CHECK(Bytes(packet + 188, packet + size) == hex(text));
        CHECK(parityFits(packet, size));
        const int most = (size - 188) / 2, first = size == 208 ? 1 : 0; // ATSC does not protect the sync byte
        for (int errors = 0; errors <= most + 4; ++errors)
            for (int round = 0; round < 20; ++round) {
                std::uint8_t damaged[208];
                std::copy_n(packet, size, damaged);
                std::vector<int> places(static_cast<std::size_t>(size - first));
                std::iota(places.begin(), places.end(), first);
                std::shuffle(places.begin(), places.end(), random);
                for (int i = 0; i < errors; ++i)
                    damaged[places[static_cast<std::size_t>(i)]] ^= static_cast<std::uint8_t>(1 + random() % 255);
                Bytes before(damaged, damaged + size);
                const int n = repairPacket(damaged, size);
                if (errors <= most)
                    CHECK(n == errors && std::equal(damaged, damaged + size, packet));
                else // nothing is changed when it is hopeless
                    CHECK(n == -1 && std::equal(damaged, damaged + size, before.begin()));
            }
    }

    PART("reading");
    StreamOptions o;
    o.frames = 60;
    const Bytes plain = test::makeStream(o);
    const std::size_t count = plain.size() / 188;
    const std::string path = test::scratch("format.ts");
    struct Result { PacketFormat format; std::uint64_t repaired = 0, broken = 0, skipped = 0; Bytes packets; };
    auto read = [&](const Bytes &data) {
        test::save(path, data);
        TsReader r;
        std::string error;
        Result out;
        CHECK(r.open(path, error));
        while (const std::uint8_t *p = r.next())
            out.packets.insert(out.packets.end(), p, p + 188);
        out.format = r.format();
        out.repaired = r.repairedBytes();
        out.broken = r.brokenPackets();
        out.skipped = r.skippedBytes();
        TsReader again; // at any place, with what the first pass has found
        CHECK(again.open(path, r.format(), r.runs(), error));
        for (std::size_t n : {std::size_t{0}, out.packets.size() / 188 - 2, std::size_t{5}, out.packets.size() / 400, std::size_t{13}})
            for (std::size_t k = 0; k < 2; ++k) {
                const std::uint8_t *p = k || again.seek(n) ? again.next() : nullptr;
                CHECK(p && std::memcmp(p, out.packets.data() + (n + k) * 188, 188) == 0);
            }
        return out;
    };
    for (int size : {204, 208})
        for (bool parity : {true, false}) {
            const Result r = read(widened(plain, size, parity));
            CHECK(r.packets == plain && r.format.size == size && r.format.parity == parity && !r.format.inverted && r.repaired == 0 && r.broken == 0);
        }
    {
        // 5 wrong bytes in every third packet, the sync byte is one of them now and then
        Bytes damaged = widened(plain, 204, true);
        for (std::size_t n = 70; n < count; n += 3)
            for (std::size_t k = 0; k < 5; ++k)
                damaged[n * 204 + (k * 41 + n) % 204] ^= 0x5A;
        damaged[90 * 204] = 0x11;
        Result r = read(damaged);
        CHECK(r.packets == plain && r.broken == 0 && r.skipped == 0 && r.repaired >= (count - 70) / 3 * 5);
        for (std::size_t k = 10; k < 60; ++k) // too many: the packet stays as it is
            damaged[100 * 204 + k] ^= 0x33;
        r = read(damaged);
        EQUAL(r.broken, 1);
        EQUAL(r.packets.size(), plain.size());
        // The end is torn off behind the last packet
        Bytes torn = widened(plain, 204, true);
        torn.resize(torn.size() - 16);
        CHECK(read(torn).packets == plain);
    }
    for (int phase : {0, 1, 5}) {
        const Bytes sent = asSent(plain, phase);
        Result r = read(sent);
        CHECK(r.packets == plain && r.format.size == 188 && r.format.inverted && r.format.randomized);
        Bytes wide = widened(sent, 204, true);
        for (std::size_t n = 20; n < count; n += 7)
            wide[n * 204 + 50 + n % 9] ^= 0x81;
        r = read(wide);
        CHECK(r.packets == plain && r.format.size == 204 && r.format.parity && r.format.randomized && r.repaired > 50 && r.broken == 0);
        // A part is missing: the group of eight has to be found again
        Bytes hole = sent;
        hole.erase(hole.begin() + 188 * 100 + 30, hole.begin() + 188 * 103 + 90);
        r = read(hole);
        CHECK(r.packets.size() >= plain.size() - 6 * 188 && std::equal(r.packets.end() - 188 * 200, r.packets.end(), plain.end() - 188 * 200));
    }
    {
        Bytes inverted = plain; // only the sync bytes
        for (std::size_t n = 0; n < count; n += 8)
            inverted[n * 188] = 0xB8;
        const Result r = read(inverted);
        CHECK(r.packets == plain && r.format.inverted && !r.format.randomized);
    }

    PART("writing");
    FileIndexPtr f = scan("source.ts", plain);
    FileSourceOptions keep;
    keep.stamps = StampMode::Original;
    for (int size : {188, 192, 204, 208}) {
        const WriteResult w = writeFile(*openFiles({f}, keep), path, {}, nullptr, size);
        CHECK(w.ok);
        const Bytes data = test::load(path);
        EQUAL(data.size(), count * static_cast<std::size_t>(size));
        const Result r = read(data);
        CHECK(r.packets == plain && r.format.size == size && r.format.parity == (size > 192) && r.repaired == 0);
        if (size == 192) { // the time of arrival goes on evenly
            bool even = true;
            for (std::size_t n = 1; n < count; ++n) {
                auto at = [&](std::size_t k) { return (std::int64_t{data[k * 192]} << 24) | (data[k * 192 + 1] << 16) | (data[k * 192 + 2] << 8) | data[k * 192 + 3]; };
                even = even && std::abs(at(n) - at(n - 1) - static_cast<std::int64_t>(188 * 8 * 27e6 / o.bitrate)) <= 2;
            }
            CHECK(even);
        }
        // Everything behind the reader is the same as with 188 bytes
        FileIndexPtr g = scan("again.ts", data);
        CHECK(render(single({clipOf(g, 0.5, 2)})) == render(single({clipOf(f, 0.5, 2)})));
        CHECK(run(*openFiles({g, f}, {})) == run(*openFiles({f, f}, {})));
    }
    CHECK(!writeFile(*openFiles({f}, keep), path, {}, nullptr, 200).ok);
}

// ESCR, TREF and DTS_next_AU move with PTS and DTS
static void checkClocks(const Demuxed &d, bool timeWindow, bool sameDistance = true)
{
    checkClean(d);
    int splices = 0;
    bool escr = true, tref = true, next = true, window = true;
    for (const test::Pes &p : d.pes.at(0x100)) {
        escr = escr && p.escr >= 0 && std::abs(wrapDiff(p.escr, p.dts * 300 - 1'000'003, kPcrWrap)) <= 600;
        tref = tref && std::abs(wrapDiff(p.tref, p.dts, kPtsWrap)) <= 1;
        if (p.nextDts < 0)
            continue;
        ++splices;
        next = next && std::abs(wrapDiff(p.nextDts, p.dts, kPtsWrap) - 3600) <= 1;
        window = window && p.timeWindow == timeWindow;
    }
    CHECK(escr || !sameDistance);
    CHECK(tref);
    CHECK(next || !sameDistance);
    CHECK(window);
    CHECK(splices >= 4);
}

static void testClocks()
{
    StreamOptions o;
    o.moreClocks = true;
    o.frames = 200;
    o.firstPcr = (300LL << 33) - 60'000'000; // all of them wrap within the file
    const Bytes stream = test::makeStream(o);
    PART("the source");
    checkClocks(test::demux(stream), true);
    FileIndexPtr f = scan("clocks.ts", stream);
    PART("packets stay");
    FileSourceOptions keep;
    keep.startPcr = 5 * kSecond;
    checkClocks(test::demux(run(*openFiles({f, f}, keep))), true);
    keep.rate = RateMode::Variable;
    checkClocks(test::demux(run(*openFiles({f, f}, keep))), false); // the legal time window was for the old rate
    keep.rate = RateMode::Constant;
    keep.bitrate = 3'000'000;
    checkClocks(test::demux(run(*openFiles({f}, keep))), false);
    PART("a new multiplex");
    checkClocks(test::demux(render(single({clipOf(f, 1, 4), clipOf(f, 5, 7)}))), false);
    // With new places for the DTS of the key frame: a layer still finds its video
    o.openGop = true;
    FileIndexPtr g = scan("clocksopen.ts", test::makeStream(o));
    checkClocks(test::demux(render(single({clipOf(g, 1, 4), clipOf(g, 5, 7)}))), false, false);
}

static void testScan()
{
    PART("content");
    StreamOptions o;
    o.splice = true;
    o.service = "Channel";
    const Bytes data = test::makeStream(o);
    const Demuxed d = test::demux(data);
    checkClean(d); // the generator itself
    FileIndexPtr f = scan("scan.ts", data);
    EQUAL(f->packets, d.packets);
    EQUAL(f->programs.size(), 1);
    const ProgramInfo &p = f->programs[0];
    CHECK(p.name == "Channel" && p.number == 1 && p.pcrPid == 0x100);
    EQUAL(p.streams.size(), 3);
    const StreamInfo &v = p.streams[0], &a = p.streams[1];
    CHECK(v.codec == Codec::H264 && v.video.width == 320 && v.video.height == 180 && v.video.fps() == 25 && !v.video.interlaced);
    CHECK(a.codec == Codec::AacAdts && a.audio.sampleRate == 48000 && a.audio.channels == 2 && a.language == "eng");
    CHECK(p.streams[2].codec == Codec::Scte35);
    EQUAL(v.units.size(), 250);
    EQUAL(std::count_if(v.units.begin(), v.units.end(), [](const PesUnit &u) { return u.randomAccess(); }), 10);
    EQUAL(p.duration, 250 * test::kFrame);
    CHECK(std::abs(f->bitrate - 2e6) < 2000);
    CHECK(p.clockReport.constantRate && p.clockReport.jitter <= 30);
    EQUAL(a.units[0].order, 5);
    CHECK(f->warnings.empty());

    PART("open groups");
    o.openGop = true;
    o.splice = false;
    FileIndexPtr g = scan("open.ts", test::makeStream(o));
    const auto &units = g->programs[0].streams[0].units;
    EQUAL(units.size(), 250);
    EQUAL(std::count_if(units.begin(), units.end(), [](const PesUnit &u) { return u.randomAccess(); }), 10);
    bool same = true; // the display order says the same as the PTS
    for (const PesUnit &u : units)
        same = same && std::abs(u.pts - units[0].pts - u.order / 2 * test::kFrame) <= 300;
    CHECK(same);

    PART("cancel and errors");
    std::string error;
    std::atomic<bool> cancel{true};
    StreamOptions big;
    big.frames = 1500;
    test::save(test::scratch("big.ts"), test::makeStream(big));
    CHECK(!scanFile(test::scratch("big.ts"), {}, error, {}, &cancel) && error.empty());
    double progress = 0;
    CHECK(scanFile(test::scratch("big.ts"), {}, error, [&](double x) { progress = x; }) && progress > 0.3 && progress <= 1);
    // Only null packets
    Bytes nothing;
    for (int i = 0; i < 100; ++i) {
        Packet n;
        makeNullPacket(n.data());
        nothing.insert(nothing.end(), n.begin(), n.end());
    }
    test::save(test::scratch("nothing.ts"), nothing);
    CHECK(!scanFile(test::scratch("nothing.ts"), {}, error) && !error.empty());
}

// The stream with another stream type and registration for the video, as if it had another codec
static test::Filter retyped(int type, const char *registration = nullptr)
{
    return [=](std::uint64_t, std::uint8_t *p) {
        if (packetPid(p) != 0x1000 || !packetUnitStart(p))
            return true;
        const std::size_t size = 3 + (((p[6] & 15u) << 8) | p[7]);
        std::optional<Pmt> pmt = parsePmt(Section(p + 5, p + 5 + size));
        CHECK(pmt.has_value());
        pmt->streams[0].type = type;
        if (registration)
            pmt->streams[0].descriptors = {5, 4, std::uint8_t(registration[0]), std::uint8_t(registration[1]), std::uint8_t(registration[2]), std::uint8_t(registration[3])};
        std::vector<Packet> packets;
        packetizeSection(buildPmt(*pmt), 0x1000, packets);
        setPacketCc(packets[0].data(), packetCc(p));
        std::copy(packets[0].begin(), packets[0].end(), p);
        return true;
    };
}

// Each picture has the distance between DTS and PTS that it has in the source, and the DTS never goes back
static void checkDistances(const Demuxed &source, const Demuxed &d, int pid = 0x100)
{
    std::map<int, std::int64_t> distance;
    for (const test::Pes &p : source.pes.at(0x100))
        distance[p.numbers.at(0)] = p.pts - p.dts;
    const auto &pes = d.pes.at(pid);
    bool same = true, forward = true;
    for (std::size_t i = 0; i < pes.size(); ++i) {
        same = same && std::abs(pes[i].pts - pes[i].dts - distance[pes[i].numbers.at(0)]) <= 1;
        forward = forward && (i == 0 || wrapDiff(pes[i].dts, pes[i - 1].dts, kPtsWrap) > 0);
    }
    CHECK(same);
    CHECK(forward);
}

struct Header
{
    Codec codec;
    const char *data;
    int width, height, depth;
    double fps;
    bool interlaced, key;
};

static void testCodecs()
{
    PART("stream types of H.222.0");
    const std::map<int, Codec> types{
        {0x01, Codec::Mpeg1Video}, {0x02, Codec::Mpeg2Video}, {0x03, Codec::MpegAudio}, {0x04, Codec::MpegAudio}, {0x0F, Codec::AacAdts}, {0x10, Codec::Mpeg4Video},
        {0x11, Codec::AacLatm}, {0x1B, Codec::H264}, {0x1C, Codec::Mpeg4Audio}, {0x1E, Codec::AuxVideo}, {0x1F, Codec::H264Svc}, {0x20, Codec::H264Mvc},
        {0x21, Codec::Jpeg2000}, {0x22, Codec::Mpeg2View}, {0x23, Codec::H264View}, {0x24, Codec::Hevc}, {0x25, Codec::HevcTemporal}, {0x26, Codec::H264Mvcd},
        {0x28, Codec::HevcLayer}, {0x29, Codec::HevcLayer}, {0x2A, Codec::HevcLayer}, {0x2B, Codec::HevcLayer}, {0x2D, Codec::MpegH}, {0x2E, Codec::MpegH},
        {0x31, Codec::HevcTiles}, {0x32, Codec::JpegXs}, {0x33, Codec::Vvc}, {0x34, Codec::VvcTemporal}, {0x35, Codec::Evc}, {0x36, Codec::Lcevc}};
    for (const auto &[type, codec] : types) {
        CHECK(codecFromPmt(type, {}, {}) == codec);
        CHECK(codecKind(codec) == (type == 3 || type == 4 || type == 0x0F || type == 0x11 || type == 0x1C || type == 0x2D || type == 0x2E ? StreamKind::Audio : StreamKind::Video));
        CHECK(std::string(codecName(codec)) != "Unknown");
    }
    for (int type : {0x05, 0x13, 0x14, 0x16, 0x2C, 0x2F, 0x30}) // tables, not PES packets
        CHECK(codecUsesSections(codecFromPmt(type, {}, {})));
    CHECK(codecFromPmt(0x7E, {}, {}) == Codec::Unknown);
    CHECK(codecFromPmt(0x06, {5, 4, 'A', 'V', '0', '1'}, {}) == Codec::Av1);
    CHECK(codecFromPmt(0x06, {0x7F, 2, 0x15, 0}, {}) == Codec::Ac4);
    CHECK(codecFromPmt(0xEA, {5, 4, 'V', 'C', '-', '1'}, {}) == Codec::Vc1);
    CHECK(codecFromPmt(0x83, {}, {}) == Codec::TrueHd);
    CHECK(codecFromPmt(0x82, {}, {5, 4, 'H', 'D', 'M', 'V'}) == Codec::Dts && codecFromPmt(0x82, {}, {}) == Codec::PrivateData);

    PART("headers"); // the first bytes of pictures from real encoders; JPEG 2000 and AVS2 made by hand
    const Header headers[] = {
        {Codec::Vvc, "0000000100a1a80000000100a18800000001007900ab022380000080140805a46a00737ffac21365630408270032831610860c442064883521e8f56a4bc926a4b2445a88bc449a88914911264889351964842d4217842f56a4bc97a865062c4031620204204040a8408081a4204040b1020204410102c820204840419020442040b2102048810682049041c20c81168412421c43425c000001003a00", 640, 360, 8, 0, false, true},
        {Codec::Vvc, "0000000100a1280000000100a22800000001008a06f982a0000001001280aabbcc", 0, 0, 8, 0, false, false},
        {Codec::Evc, "00000015320080000000000000000000200b080485b0001500000000043400fb0000000006040010203040", 352, 288, 10, 0, false, true},
        {Codec::Evc, "000001480200d87012ccd2e7fab9665a81d383a4738e0cfa", 0, 0, 8, 0, false, false},
        {Codec::Av1, "000001080200000d2627fb3895f200800000013010008580808204102fbc080f800bc0d9952b32a3bfb21fad792edc630c373c4b3c2aa1a48624d0ef", 640, 360, 8, 0, false, true},
        {Codec::Av1, "12000a0c0200000d2627fb3895f200803204100085808082", 640, 360, 8, 0, false, true},
        {Codec::Av1, "000001302810004000003d0fc1020810403f78000c00e374", 0, 0, 8, 0, false, false},
        {Codec::Vc1, "0000010fdbfe3bf21bca3bf886f180c90a2ca62727040000010e1adff8400000010db41080b9c8908458000128", 1920, 1080, 8, 30000.0 / 1001, true, true},
        {Codec::Vc1, "0000010fd3fe15f0ef8a15f83be313e00000010e4a27c00000010dc0400000", 704, 480, 8, 0, false, true},
        {Codec::Vc1, "0000010d1150001ee409d3894c2f195612f22cd246b399ce", 0, 0, 8, 0, false, false},
        {Codec::Avs, "000001b048410f0021c24cc513d800200fd880000001b3ffffff400884060000010020a9fd4ba85927838a", 1920, 1080, 8, 25, true, true},
        {Codec::Avs, "000001b6ffffff408c4011800000010020a80003adfb0240", 0, 0, 8, 0, false, false},
        {Codec::Avs2, "000001b022508f0021c1489800000554000001b30000000000", 3840, 2160, 10, 50, false, true},
        {Codec::Avs3, "000001b02050000000000000000000000001b30000000000", 0, 0, 8, 0, false, true},
        {Codec::Jpeg2000, "656c736d6672617403e975306272617400000000000000006669656c020174636f640000000062636f6c0100ff4fff51002f0000000007800000021c0000000000000000000007800000021c0000000000000000000301010101010101ff52000c", 1920, 1080, 8, 30000.0 / 1001, true, true},
        {Codec::JpegXs, "000000236a786573003d09000100001900000000000000000000000000000000000000ff10ff5000040080ff12001a000040000000000001000100000000040304081484005240ff13000808", 256, 256, 8, 25, false, true},
    };
    for (const Header &h : headers) {
        const Bytes data = hex(h.data);
        VideoParser parser(h.codec);
        PictureInfo info;
        CHECK(parser.supported());
        const bool found = parser.parse(data.data(), data.size(), info);
        const VideoFormat &f = parser.format();
        if (!found || f.width != h.width || f.height != h.height || f.bitDepth != h.depth || std::abs(f.fps() - h.fps) > 0.001 || f.interlaced != h.interlaced || info.randomAccess != h.key) {
            std::printf("%s %.40s: found %d, %dx%d, %d bit, %.3f fps, interlaced %d, key %d\n", codecName(h.codec), h.data, found, f.width, f.height, f.bitDepth, f.fps(), f.interlaced, info.randomAccess);
            CHECK(!"header");
        }
        for (std::size_t n = 0; n < data.size(); ++n) { // torn off anywhere: no crash, and no key frame that is none
            VideoParser part(h.codec);
            PictureInfo i;
            const Bytes piece(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(n));
            if (part.parse(piece.data(), piece.size(), i) && i.randomAccess)
                CHECK(h.key);
            decoderData(h.codec, piece.data(), piece.size());
            decoderSetup(h.codec, piece.data(), piece.size());
        }
    }

    PART("data for decoders");
    // AV1 with start codes and escaped bytes, and the same with lengths
    const Bytes code = hex("0000010802000003010d00000130100000030005"), plain = hex("0a05020000010d32051000000005");
    CHECK(decoderData(Codec::Av1, code.data(), code.size()) == plain);
    CHECK(decoderData(Codec::Av1, plain.data(), plain.size()) == plain);
    const Bytes xs = hex("0000000a6a7865730000ff10ff50");
    CHECK(decoderData(Codec::JpegXs, xs.data(), xs.size()) == hex("ff10ff50"));
    const Bytes vc1 = hex("0000010fdbfe0000010e1adf0000010db410");
    CHECK(decoderSetup(Codec::Vc1, vc1.data(), vc1.size()) == hex("0000010fdbfe0000010e1adf"));

    PART("time stamps of every codec");
    StreamOptions o;
    o.frames = 200;
    const Demuxed source = test::demux(test::makeStream(o));
    struct Label { int type; const char *registration; };
    for (const Label &l : {Label{0x7E, nullptr}, Label{0x35, nullptr}, Label{0x33, nullptr}, Label{0x36, nullptr}, Label{0x1F, nullptr}, Label{0xEA, "VC-1"}, Label{0x06, "AV01"}, Label{0x06, "????"}}) {
        FileIndexPtr f = scan("codec" + std::to_string(l.type) + ".ts", test::makeStream(o, retyped(l.type, l.registration)));
        const StreamInfo &s = f->programs[0].streams[0];
        EQUAL(s.type, l.type);
        EQUAL(std::count_if(s.units.begin(), s.units.end(), [](const PesUnit &u) { return u.randomAccess(); }), 8);
        FileSourceOptions keep;
        keep.stamps = StampMode::Continuous;
        Demuxed d = test::demux(run(*openFiles({f, f}, keep)));
        EQUAL(d.pes.at(0x100).size(), 400);
        checkDistances(source, d);
        d = test::demux(render(single({clipOf(f, 1, 3), clipOf(f, 5, 7)})));
        checkClean(d);
        checkDistances(source, d);
        const std::vector<int> n = numbers(d, 0x100);
        if (s.kind == StreamKind::Video)
            CHECK(n.size() == 100 && n[0] == 25 && n[50] == 125);
        else
            CHECK(n.size() >= 90);
    }
}

// The video again on PID 0x110, as a layer of another type
static Bytes withLayer(const Bytes &stream, int type)
{
    Bytes out;
    int cc = 0;
    for (std::size_t i = 0; i + kPacketSize <= stream.size(); i += kPacketSize) {
        Packet p;
        std::copy_n(stream.begin() + static_cast<std::ptrdiff_t>(i), kPacketSize, p.begin());
        if (packetPid(p.data()) == 0x1000) {
            std::optional<Pmt> pmt = parsePmt(Section(p.begin() + 5, p.begin() + 5 + 3 + (((p[6] & 15) << 8) | p[7])));
            pmt->streams.push_back({type, 0x110, {}});
            std::vector<Packet> packets;
            packetizeSection(buildPmt(*pmt), 0x1000, packets);
            setPacketCc(packets[0].data(), packetCc(p.data()));
            p = packets[0];
        }
        out.insert(out.end(), p.begin(), p.end());
        if (packetPid(p.data()) != 0x100 || !packetHasPayload(p.data()))
            continue;
        removePcr(p.data());
        setPacketPid(p.data(), 0x110);
        setPacketCc(p.data(), cc++);
        out.insert(out.end(), p.begin(), p.end());
    }
    return out;
}

static void testLayers()
{
    StreamOptions o;
    o.openGop = true;
    for (int type : {0x36, 0x1F, 0x20, 0x25, 0x28, 0x34}) {
        PART("a layer has the same pictures as its video");
        FileIndexPtr f = scan("layer.ts", withLayer(test::makeStream(o), type));
        const ProgramInfo &program = f->programs[0];
        EQUAL(program.referenceStream()->pid, 0x100);
        CHECK(codecIsLayer(program.stream(0x110)->codec));
        for (bool exact : {false, true}) {
            const Demuxed d = test::demux(render(single({clipOf(f, 2.1, 4.3, exact), clipOf(f, 5, 7.5, exact), clipOf(f, 0, 1.2, exact)})));
            checkClean(d);
            const auto &video = d.pes.at(0x100), &layer = d.pes.at(0x110);
            CHECK(numbers(d, 0x100) == numbers(d, 0x110));
            bool same = video.size() == layer.size();
            for (std::size_t i = 0; same && i < video.size(); ++i)
                same = video[i].pts == layer[i].pts && video[i].dts == layer[i].dts;
            CHECK(same);
        }
    }

    PART("pictures before a key frame");
    StreamInfo s;
    s.kind = StreamKind::Video;
    s.unitDuration = test::kFrame;
    const int shown[] = {3, 1, 2, 4, 7, 5, 6, 8}; // key frames: 3 and 7
    for (int i = 0; i < 8; ++i) {
        PesUnit u;
        u.pts = shown[i] * test::kFrame;
        u.flags = i % 4 == 0 ? PesUnit::RandomAccess : i < 4 || i == 5 ? PesUnit::LeadDecodable : 0;
        s.units.push_back(u);
    }
    EQUAL(firstShown(s, 0), test::kFrame);     // all of them can be decoded
    EQUAL(firstShown(s, 4), 7 * test::kFrame); // one cannot
    ProgramInfo p;
    p.streams.push_back(s);
    p.reference = 0;
    p.origin = test::kFrame;
    EQUAL(keyUnitBefore(p, 0), 0);
    EQUAL(keyUnitBefore(p, 5 * test::kFrame), 0);
    EQUAL(keyUnitBefore(p, 6 * test::kFrame), 4);
    EQUAL(keyUnitAfter(p, 0), 4);
}

static void testClock()
{
    std::mt19937 random(3);
    const double rate = 188 * 8 * 27e6 / 5e6; // ticks per packet
    auto points = [&](int count, std::int64_t start, int jitter, std::uint64_t from = 10) {
        std::vector<PcrPoint> v;
        for (int i = 0; i < count; ++i) {
            const std::uint64_t packet = from + static_cast<std::uint64_t>(i) * 100;
            const std::int64_t noise = jitter ? static_cast<std::int64_t>(random() % static_cast<unsigned>(2 * jitter + 1)) - jitter : 0;
            v.push_back({packet, wrapped(start + static_cast<std::int64_t>(static_cast<double>(packet) * rate) + noise, kPcrWrap)});
        }
        return v;
    };
    ClockMap map;
    ClockReport r;
    PART("exact, over the wrap");
    map.buildFromPcr(points(2000, kPcrWrap - 100 * kSecond / 10, 0), ClockMode::Auto, r);
    CHECK(r.constantRate && r.jitter <= 2 && r.discontinuities == 0 && r.outliers == 0);
    CHECK(std::abs(r.bitrate - 5e6) < 1);
    EQUAL(map.at(0), 0);
    CHECK(std::abs(static_cast<double>(map.at(200000)) - 200000 * rate) < 5);
    CHECK(map.packetAt(map.at(12345)) == 12345);
    // A stamp after the wrap that is in a packet before it
    const std::uint64_t before = static_cast<std::uint64_t>(9.9 * 27e6 / rate);
    CHECK(std::abs(map.resolve(90000, before) - fromSeconds(11)) < 1000);

    PART("jitter is taken out");
    map.buildFromPcr(points(3000, 5 * kSecond, 27000), ClockMode::Auto, r); // +-1 ms
    CHECK(r.constantRate && r.jitter > 20000 && r.jitter < 30000);
    double worst = 0;
    for (std::uint64_t n = 0; n < 300000; n += 1000)
        worst = std::max(worst, std::abs(static_cast<double>(map.at(n) - map.at(0)) - static_cast<double>(n) * rate));
    CHECK(worst < 2700); // 0.1 ms over 90 s
    map.buildFromPcr(points(3000, 5 * kSecond, 27000), ClockMode::PcrPoints, r);
    CHECK(r.method == ClockReport::Method::PcrPoints);

    PART("jumps");
    auto a = points(500, 0, 0), b = points(500, 1000 * kSecond, 0, 50010), c = points(500, 3 * kSecond, 0, 100010);
    a.insert(a.end(), b.begin(), b.end());
    a.insert(a.end(), c.begin(), c.end());
    map.buildFromPcr(a, ClockMode::Auto, r);
    EQUAL(r.discontinuities, 2);
    CHECK(r.constantRate);
    CHECK(std::abs(static_cast<double>(map.at(140000)) - 140000 * rate) < 50);
    CHECK(std::abs(map.pcrAt(60000) - wrapped(1000 * kSecond + static_cast<std::int64_t>(60000 * rate), kPcrWrap)) < 50);

    PART("single wrong values");
    a = points(1000, 0, 0);
    for (std::size_t i : {std::size_t{0}, std::size_t{100}, std::size_t{101}, std::size_t{500}, std::size_t{999}})
        a[i].pcr = static_cast<std::int64_t>(random()) * 300 % kPcrWrap;
    map.buildFromPcr(a, ClockMode::Auto, r);
    CHECK(r.discontinuities == 0 && r.outliers >= 4);
    CHECK(std::abs(static_cast<double>(map.at(50000)) - 50000 * rate) < 50);

    PART("variable rate");
    std::vector<PcrPoint> variable;
    std::uint64_t packet = 0;
    for (int i = 0; i < 1000; ++i) {
        variable.push_back({packet, i * 40 * kMillisecond});
        packet += 50 + random() % 400;
    }
    map.buildFromPcr(variable, ClockMode::Auto, r);
    CHECK(!r.constantRate && r.method == ClockReport::Method::PcrPoints && r.maxInterval == 40 * kMillisecond);
    EQUAL(map.at(variable[700].packet), 700 * 40 * kMillisecond);
}

static void testRecovery()
{
    StreamOptions o;
    o.frames = 500;
    const Bytes good = test::makeStream(o);
    FileIndexPtr reference = scan("reference.ts", good);
    // Compares all stamps relative to the first picture; 'exact' to a tick of 90 kHz
    auto compare = [&](const FileIndexPtr &f, double tolerance, std::size_t streams = 2) {
        const ProgramInfo &p = f->programs[0], &q = reference->programs[0];
        for (std::size_t k = 0; k < streams; ++k) {
            const auto &u = p.streams[k].units, &v = q.streams[k].units;
            EQUAL(u.size(), v.size());
            double worst = 0;
            for (std::size_t i = 0; i < u.size() && i < v.size(); ++i) {
                worst = std::max(worst, std::abs(static_cast<double>((u[i].pts - p.origin) - (v[i].pts - q.origin))));
                worst = std::max(worst, std::abs(static_cast<double>((u[i].dts - p.origin) - (v[i].dts - q.origin))));
            }
            if (worst > tolerance)
                std::printf("stream %zu: stamps off by %.0f ticks\n", k, worst);
            CHECK(worst <= tolerance);
        }
    };
    auto pesStart = [](const std::uint8_t *p, int pid) {
        const int off = packetPayloadOffset(p);
        return packetPid(p) == pid && packetUnitStart(p) && off + 19 < 188 ? off : 0;
    };

    PART("no PCR at all");
    FileIndexPtr f = scan("nopcr.ts", test::makeStream(o, [](std::uint64_t, std::uint8_t *p) { removePcr(p); return true; }));
    CHECK(f->programs[0].clockReport.method == ClockReport::Method::Stamps && f->programs[0].clockReport.count == 0);
    compare(f, 300);
    CHECK(std::abs(f->bitrate - 2e6) < 40000);
    EQUAL(f->programs[0].streams[0].stamps.late, 0);

    PART("another way of recovery for a file that was read");
    RecoveryOptions stamps;
    stamps.clock = ClockMode::Stamps;
    f = recoverClocks(*reference, stamps);
    CHECK(f->programs[0].clockReport.method == ClockReport::Method::Stamps);
    compare(f, 300);
    for (const StreamInfo &s : f->programs[0].streams)
        EQUAL(s.stamps.late, 0); // the sound is in time as well
    checkClean(test::demux(render(single({clipOf(f), clipOf(reference, 3, 6)}))));
    f = recoverClocks(*f, {});
    CHECK(f->programs[0].clockReport.method == ClockReport::Method::PcrLinear && f->programs[0].clock.at(5000) == reference->programs[0].clock.at(5000));

    PART("frames that are late in the file");
    StreamOptions tight = o;
    tight.delay = 0.5;
    f = scan("late.ts", test::makeStream(tight, [](std::uint64_t, std::uint8_t *p) {
        if (packetHasPcr(p))
            setPacketPcr(p, packetPcr(p) + 900 * kMillisecond); // everything arrives up to 0.8 s after its time
        return true;
    }));
    CHECK(f->programs[0].streams[0].stamps.late == 500);
    std::string error;
    Timeline slow = single({clipOf(f)});
    slow.mux.maxDelay = 2 * kSecond;
    TimelinePlanPtr plan = planTimeline(slow, false, error);
    CHECK(plan && plan->bitrate < 3'000'000 && plan->delay > 700 * kMillisecond);
    checkClean(test::demux(render(slow)));

    PART("PCR without relation to the stamps");
    f = scan("wrongpcr.ts", test::makeStream(o, [](std::uint64_t, std::uint8_t *p) {
        if (packetHasPcr(p))
            setPacketPcr(p, packetPcr(p) + 5000 * kSecond);
        return true;
    }));
    CHECK(f->programs[0].clockReport.method == ClockReport::Method::Stamps && !f->warnings.empty());
    compare(f, 300);

    PART("stamps only at key frames");
    std::mt19937 random(5);
    auto strip = [&](std::uint8_t *p, int off) { // the stamps become stuffing in the PES header
        p[off + 7] &= 0x3F;
        std::memset(p + off + 9, 0xFF, p[off + 8]);
    };
    f = scan("fewstamps.ts", test::makeStream(o, [&](std::uint64_t, std::uint8_t *p) {
        if (int off = pesStart(p, 0x100); off && !packetRandomAccess(p))
            strip(p, off);
        if (int off = pesStart(p, 0x101); off && random() % 3)
            strip(p, off);
        return true;
    }));
    CHECK(f->programs[0].streams[0].stamps.missing == 480);
    CHECK(f->programs[0].streams[0].stamps.inserted > 0);
    CHECK(std::abs(f->programs[0].origin - reference->programs[0].origin) <= 600);
    compare(f, 600);
    // They are really written to the output
    Bytes out = render(single({clipOf(f)}));
    Demuxed d = test::demux(out);
    checkClean(d);
    std::int64_t last = -1;
    double gap = 0;
    for (const test::Pes &p : d.pes[0x100])
        if (p.pts >= 0) {
            gap = last < 0 ? 0 : std::max(gap, static_cast<double>(p.dts - last) / 90000);
            last = p.dts;
        }
    CHECK(gap > 0 && gap <= 0.75);
    RecoveryOptions always;
    always.insert = InsertStamps::Always;
    f = recoverClocks(*f, always);
    d = test::demux(render(single({clipOf(f)})));
    checkClean(d);
    checkVideo(d, 0x100, 500);
    checkAudio(d, 0x101, 1);
    CHECK(numbers(d, 0x100) == numbers(test::demux(good), 0x100));

    PART("no stamps at all");
    f = scan("nostamps.ts", test::makeStream(o, [&](std::uint64_t, std::uint8_t *p) {
        for (int pid : {0x100, 0x101})
            if (int off = pesStart(p, pid))
                strip(p, off);
        return true;
    }), always);
    compare(f, 600, 1);
    EQUAL(f->programs[0].streams[0].stamps.late, 0);

    PART("damaged stamps");
    int damaged = 0;
    f = scan("damaged.ts", test::makeStream(o, [&](std::uint64_t n, std::uint8_t *p) {
        for (int pid : {0x100, 0x101})
            if (int off = pesStart(p, pid); off && n > 200 && random() % 12 == 0) {
                ++damaged;
                for (int i = 0; i < p[off + 8]; ++i)
                    if (i % 5)
                        p[off + 9 + i] = static_cast<std::uint8_t>(random() | (i % 5 == 1 ? 0 : 1));
            }
        return true;
    }));
    CHECK(damaged > 20);
    CHECK(f->programs[0].streams[0].stamps.repaired > 10);
    compare(f, 600);

    PART("stamps jump, the clock does not");
    f = scan("jump.ts", test::makeStream(o, [&](std::uint64_t n, std::uint8_t *p) {
        if (int off = pesStart(p, 0x101); off && n > 6000) {
            // 100 s back
            std::int64_t v = (static_cast<std::int64_t>((p[off + 9] >> 1) & 7) << 30) | (p[off + 10] << 22) | ((p[off + 11] >> 1) << 15) | (p[off + 12] << 7) | (p[off + 13] >> 1);
            v = wrapped(v - 9'000'000, kPtsWrap);
            p[off + 9] = static_cast<std::uint8_t>(0x21 | ((v >> 29) & 14));
            p[off + 10] = static_cast<std::uint8_t>(v >> 22);
            p[off + 11] = static_cast<std::uint8_t>((v >> 14) | 1);
            p[off + 12] = static_cast<std::uint8_t>(v >> 7);
            p[off + 13] = static_cast<std::uint8_t>((v << 1) | 1);
        }
        return true;
    }));
    CHECK(f->programs[0].streams[1].stamps.rebased > 20);
    compare(f, 600);

    PART("recording with a jump of everything");
    StreamOptions second = o;
    second.firstPcr = 77 * kSecond;
    second.firstNumber = 5000;
    Bytes both = good, more = test::makeStream(second);
    both.insert(both.end(), more.begin(), more.end());
    f = scan("both.ts", both);
    EQUAL(f->programs[0].clockReport.discontinuities, 1);
    d = test::demux(render(single({clipOf(f)})));
    checkClean(d);
    checkPcrs(d, 0x100, static_cast<double>(std::llround(f->bitrate)), 0.041);
    const auto &pes = d.pes[0x100];
    EQUAL(pes.size(), 1000);
    bool forward = true;
    for (std::size_t i = 1; i < pes.size(); ++i)
        forward = forward && wrapDiff(pes[i].dts, pes[i - 1].dts, kPtsWrap) > 0 && wrapDiff(pes[i].dts, pes[i - 1].dts, kPtsWrap) < 90000;
    CHECK(forward);
}

static void testCut()
{
    StreamOptions o;
    o.frames = 500; // 20 s, key frame every second
    FileIndexPtr f = scan("cut.ts", test::makeStream(o));

    PART("everything");
    TimelinePlanPtr plan;
    Demuxed d = test::demux(render(single({clipOf(f)}), 1, &plan));
    checkClean(d);
    checkVideo(d, 0x100, 500);
    checkAudio(d, 0x101, 1);
    checkPcrs(d, 0x100, static_cast<double>(plan->bitrate), 0.041);
    CHECK(d.nulls > 0);

    PART("part at key frames");
    d = test::demux(render(single({clipOf(f, 3.4, 7.2)}))); // 3 s to 8 s
    checkClean(d);
    checkVideo(d, 0x100, 125);
    checkAudio(d, 0x101, 1);
    auto n = numbers(d, 0x100);
    CHECK(*std::min_element(n.begin(), n.end()) == 75 && *std::max_element(n.begin(), n.end()) == 199);
    n = numbers(d, 0x101); // audio is cut to the frame: 3 s = frame 140.6
    CHECK(n.front() == 141 && n.back() == 374);
    // Lip sync: the distance of audio and video is what it was
    const std::int64_t video = d.pes[0x100][0].pts, audio = d.pes[0x101][0].pts;
    CHECK(std::abs(static_cast<double>(audio - video) - (141 * 1920.0 - 75 * 3600.0)) <= 1);

    PART("end at any picture");
    d = test::demux(render(single({clipOf(f, 2, 4.32, true)})));
    checkClean(d);
    n = numbers(d, 0x100);
    std::sort(n.begin(), n.end());
    CHECK(n.front() == 50 && std::includes(n.begin(), n.end(), n.begin(), n.begin() + 58));
    CHECK(n[57] == 107 && n.size() <= 60);

    PART("open group: pictures that need the part before are left out");
    o.openGop = true;
    FileIndexPtr g = scan("cutopen.ts", test::makeStream(o));
    d = test::demux(render(single({clipOf(g, 5, 9)})));
    checkClean(d);
    n = numbers(d, 0x100);
    std::sort(n.begin(), n.end());
    CHECK(n.front() == 125 && n.back() == 222 && n.size() == 98);
    // Joined, there is no hole in the display: each clip ends where its last picture ends
    d = test::demux(render(single({clipOf(g, 5, 9), clipOf(g, 12, 15)})));
    checkClean(d);
    std::vector<std::int64_t> shown;
    for (const test::Pes &p : d.pes[0x100])
        shown.push_back(p.pts);
    std::sort(shown.begin(), shown.end());
    bool complete = true;
    for (std::size_t i = 1; i < shown.size(); ++i)
        complete = complete && std::abs(shown[i] - shown[i - 1] - 3600) <= 1;
    CHECK(complete);
    // The key frame takes the time for decoding of the pictures left out: no step back at the join
    checkVideo(d, 0x100, shown.size());

    PART("audio frames that are spread over PES packets");
    o.openGop = false;
    o.unalignedAudio = true;
    FileIndexPtr u = scan("unaligned.ts", test::makeStream(o));
    d = test::demux(render(single({clipOf(u, 3, 8), clipOf(u, 11, 13)})));
    checkClean(d);
    Bytes es;
    for (const test::Pes &p : d.pes[0x101])
        es.insert(es.end(), p.data.begin(), p.data.end());
    AudioFormat format;
    const auto frames = parseAudioFrames(Codec::AacAdts, es.data(), es.size(), format);
    EQUAL(frames.size() * 341, es.size()); // whole frames and nothing in between
    n = numbers(d, 0x101);
    CHECK(std::is_sorted(n.begin(), n.end()) && n.front() == 141 && n.back() == 609 - 1);

    PART("without a stream, and with delayed audio");
    Clip c = clipOf(f, 3, 8);
    c.delays[0x101] = 200 * kMillisecond;
    d = test::demux(render(single({c})));
    checkClean(d);
    n = numbers(d, 0x101);
    CHECK(std::abs(static_cast<double>(d.pes[0x101][0].pts - d.pes[0x100][0].pts) - (n[0] * 1920.0 - 75 * 3600.0 + 18000)) <= 1);
    c.leftOut = {0x101};
    d = test::demux(render(single({c})));
    checkClean(d);
    CHECK(!d.pes.count(0x101) && d.sections[0x1000].size() == 1 && d.sections[0x1000][0].size() == 12 + 5 + 4);

    PART("errors");
    std::string error;
    CHECK(!planTimeline(single({clipOf(f, 5, 4)}), false, error) && !error.empty());
    CHECK(!planTimeline(Timeline{}, false, error) && !error.empty());
    CHECK(!planTimeline(single({Clip{}}), false, error) && !error.empty());
    test::save(f->path, Bytes(1880, 0x47));
    CHECK(!planTimeline(single({clipOf(f)}), false, error) && error.find("changed") != std::string::npos);
}

static void testJoin()
{
    StreamOptions o;
    o.frames = 250;
    FileIndexPtr a = scan("a.ts", test::makeStream(o));
    o.firstPcr = kPcrWrap - 3 * kSecond; // wraps inside the clip
    o.firstNumber = 1000;
    o.videoPid = 0x200;
    o.audioPid = 0x201;
    o.pmtPid = 0x50;
    o.program = 8;
    o.delay = 0.9;                       // other distance between clock and stamps
    FileIndexPtr b = scan("b.ts", test::makeStream(o));

    PART("two files with other PIDs");
    TimelinePlanPtr plan;
    Demuxed d = test::demux(render(single({clipOf(a, 2, 6), clipOf(b, 1, 7), clipOf(a)}), 1, &plan));
    checkClean(d);
    checkVideo(d, 0x100, 100 + 150 + 250);
    checkAudio(d, 0x101, 961);
    checkPcrs(d, 0x100, static_cast<double>(plan->bitrate), 0.041);
    EQUAL(d.sections[0x1000].size(), 1); // the same PMT all the time
    CHECK(!d.pes.count(0x200) && !d.pes.count(0x201));
    CHECK(plan->warnings.empty());
    CHECK(plan->delay <= plan->mux.maxDelay);

    PART("loop, and start value close to the wrap");
    Timeline t = single({clipOf(a, 0, 3), clipOf(b, 4, 6)});
    t.mux.startPcr = kPcrWrap - 7 * kSecond;
    d = test::demux(render(t, 5, &plan));
    checkClean(d);
    checkVideo(d, 0x100, 5 * 125);
    checkAudio(d, 0x101, 961);
    checkPcrs(d, 0x100, static_cast<double>(plan->bitrate), 0.041);
    EQUAL(d.pcr[0x100][0].second / kSecond, (kPcrWrap - 7 * kSecond) / kSecond);

    PART("audio does not drift over many joins");
    std::vector<Clip> many;
    for (int i = 0; i < 40; ++i)
        many.push_back(clipOf(i % 2 ? b : a, i % 7, i % 7 + 1));
    d = test::demux(render(single(many)));
    checkClean(d);
    checkVideo(d, 0x100, 40 * 25);
    checkAudio(d, 0x101, 961);
    const std::int64_t lastVideo = d.pes[0x100].back().dts, lastAudio = d.pes[0x101].back().pts;
    CHECK(std::abs(static_cast<double>(lastVideo - lastAudio)) < 0.2 * 90000);

    PART("variable rate");
    t = single({clipOf(a, 2, 6), clipOf(b, 1, 7)});
    t.mux.constantRate = false;
    d = test::demux(render(t));
    checkClean(d);
    checkVideo(d, 0x100, 250);
    EQUAL(d.nulls, 0);

    PART("given rate, too low rate");
    t.mux.constantRate = true;
    t.mux.bitrate = 6'000'000;
    d = test::demux(render(t));
    checkClean(d);
    checkPcrs(d, 0x100, 6e6, 0.041);
    t.mux.bitrate = 900'000;
    std::string error;
    plan = planTimeline(t, false, error);
    CHECK(plan && !plan->warnings.empty());

    PART("audio only");
    Clip c = clipOf(a, 2, 6);
    c.leftOut = {0x100};
    d = test::demux(render(single({c})));
    checkClean(d);
    CHECK(d.pcr.count(0x101) && numbers(d, 0x101).size() > 180);
}

static void testMerge()
{
    PART("programs side by side");
    StreamOptions o;
    o.frames = 250;
    FileIndexPtr a = scan("m1.ts", test::makeStream(o));
    o.firstNumber = 1000;
    o.service = "Other";
    FileIndexPtr b = scan("m2.ts", test::makeStream(o)); // the same PIDs and the same number
    Timeline t;
    t.tracks.resize(2);
    t.tracks[0].clips = {clipOf(a)};
    t.tracks[1].clips = {clipOf(b, 2, 6), clipOf(a, 0, 2)};
    t.tracks[1].name = "Renamed";
    TimelinePlanPtr plan;
    const Bytes out = render(t, 1, &plan);
    Demuxed d = test::demux(out);
    checkClean(d);
    const TrackPlan &second = plan->tracks[1];
    CHECK(second.programNumber == 2 && second.pcrPid != 0x100 && second.pmtPid != 0x1000);
    checkVideo(d, 0x100, 250);
    checkVideo(d, second.pcrPid, 150);
    checkPcrs(d, 0x100, static_cast<double>(plan->bitrate), 0.041);
    checkPcrs(d, second.pcrPid, static_cast<double>(plan->bitrate), 0.041);
    FileIndexPtr m = scan("merged.ts", out);
    EQUAL(m->programs.size(), 2);
    CHECK(m->programs[0].name == "Test" && m->programs[1].name == "Renamed");

    PART("and apart again");
    Timeline back = timelineFromFile(m);
    EQUAL(back.tracks.size(), 2);
    back.tracks.erase(back.tracks.begin());
    d = test::demux(render(back));
    checkClean(d);
    checkVideo(d, second.pcrPid, 150);
    CHECK(!d.pes.count(0x100));

    PART("endless: each program repeats on its own");
    std::string error;
    plan = planTimeline(t, true, error);
    CHECK(plan);
    auto source = openTimeline(plan, 0);
    CHECK(source->duration() == kNoTime);
    Bytes part;
    TimedPacket p;
    while (source->next(p) && p.time < 60 * kSecond)
        part.insert(part.end(), p.data.begin(), p.data.end());
    d = test::demux(part);
    for (int pid : {0x100, plan->tracks[1].pcrPid}) { // the end is torn off: only whole groups
        auto &pes = d.pes[pid];
        while (pes.back().type != 'I')
            pes.pop_back();
        pes.pop_back();
    }
    CHECK(d.ccErrors.empty());
    checkVideo(d, 0x100, d.pes[0x100].size());
    checkVideo(d, plan->tracks[1].pcrPid, d.pes[plan->tracks[1].pcrPid].size());
    CHECK(d.pes[0x100].size() > 1450 && source->status().loop >= 5);
}

static void testSplice()
{
    PART("SCTE-35 follows the stamps");
    StreamOptions o;
    o.splice = true;
    FileIndexPtr f = scan("splice.ts", test::makeStream(o));
    Demuxed d = test::demux(render(single({clipOf(f, 2, 8)})));
    checkClean(d); // includes the CRC
    CHECK(d.sections[0x120].size() == 1);
    if (d.sections[0x120].empty())
        return;
    const Bytes &s = d.sections[0x120][0];
    const std::int64_t adjustment = (static_cast<std::int64_t>(s[4] & 1) << 32) | (static_cast<std::int64_t>(s[5]) << 24) | (s[6] << 16) | (s[7] << 8) | s[8];
    const std::int64_t time = (static_cast<std::int64_t>(s[14] & 1) << 32) | (static_cast<std::int64_t>(s[15]) << 24) | (s[16] << 16) | (s[17] << 8) | s[18];
    std::int64_t pts = -1;
    for (const test::Pes &p : d.pes[0x100])
        if (!p.numbers.empty() && p.numbers[0] == 100)
            pts = p.pts;
    CHECK(std::abs(wrapDiff(time + adjustment, pts, kPtsWrap)) <= 1);
}

static void testPassThrough()
{
    StreamOptions o;
    o.frames = 250;
    o.splice = true;
    const Bytes data = test::makeStream(o);
    FileIndexPtr a = scan("p1.ts", data);

    PART("original: every bit");
    FileSourceOptions options;
    options.stamps = StampMode::Original;
    CHECK(run(*openFiles({a}, options)) == data);
    options.loops = 3;
    Bytes out = run(*openFiles({a}, options));
    CHECK(out.size() == 3 * data.size() && std::equal(data.begin(), data.end(), out.begin() + static_cast<std::ptrdiff_t>(data.size())));

    PART("continuous: once is nearly the same");
    options.stamps = StampMode::Continuous;
    options.loops = 1;
    out = run(*openFiles({a}, options));
    EQUAL(out.size(), data.size());
    Demuxed d = test::demux(out), e = test::demux(data);
    checkClean(d);
    CHECK(d.pes[0x100].size() == e.pes[0x100].size() && std::abs(d.pes[0x100][7].pts - e.pes[0x100][7].pts) <= 1);

    PART("continuous: repeated");
    options.loops = 4;
    out = run(*openFiles({a}, options));
    d = test::demux(out);
    checkClean(d);
    EQUAL(d.pes[0x100].size(), 1000);
    EQUAL(d.sections[0].size(), 1);
    checkPcrs(d, 0x100, 2e6, 0.041);
    auto monotonic = [&](const std::vector<test::Pes> &pes, double most) {
        for (std::size_t i = 1; i < pes.size(); ++i) {
            const auto step = static_cast<double>(wrapDiff(pes[i].dts, pes[i - 1].dts, kPtsWrap));
            if (step <= 0 || step > most) {
                std::printf("step %.0f at %zu\n", step, i);
                return false;
            }
        }
        return true;
    };
    CHECK(monotonic(d.pes[0x100], 3600 + 0.6 * 90000));
    CHECK(monotonic(d.pes[0x101], 5 * 1920 + 0.6 * 90000));

    PART("different files, given start");
    o.program = 3;
    o.pmtPid = 0x70;
    o.service = "B";
    o.audioPid = 0x111;
    o.firstNumber = 1000;
    o.firstPcr = 5 * kSecond;
    o.splice = false;
    FileIndexPtr b = scan("p2.ts", test::makeStream(o));
    options.loops = 2;
    options.startPcr = kPcrWrap - kSecond;
    out = run(*openFiles({a, b}, options));
    d = test::demux(out);
    checkClean(d);
    EQUAL(d.pes[0x100].size(), 1000);
    CHECK(monotonic(d.pes[0x100], 3600 + 0.9 * 90000));
    EQUAL(d.sections[0].size(), 4); // PATs of a, b, a, b...
    std::set<int> versions;
    for (const Bytes &s : d.sections[0])
        versions.insert((s[5] >> 1) & 31);
    EQUAL(versions.size(), 2); // ...that can be told apart by their version
    CHECK(std::abs(wrapDiff(d.pcr[0x100][0].second, kPcrWrap - kSecond, kPcrWrap)) < 40 * kMillisecond);

    PART("writer");
    std::atomic<bool> cancel{true};
    const std::string target = test::scratch("out.ts");
    test::save(target, {1, 2, 3});
    options.loops = 40;
    WriteResult r = writeFile(*openFiles({a}, options), target, {}, &cancel);
    CHECK(r.cancelled && !r.ok && test::load(target).size() == 3 && !std::filesystem::exists(target + ".part"));
    options.loops = 1;
    r = writeFile(*openFiles({a}, options), target);
    CHECK(r.ok && test::load(target).size() == data.size() && !std::filesystem::exists(target + ".part"));
    r = writeFile(*openFiles({a}, options), test::scratch("no/such/folder.ts"));
    CHECK(!r.ok && !r.error.empty());
}

// Is each PES packet complete before it is decoded? Counts the time from the positions in the
// output, which only works with a constant rate.
static void checkArrival(const Bytes &s, const Demuxed &d, int pcrPid, double bitrate)
{
    const auto &first = d.pcr.at(pcrPid).front();
    const auto at = [&](std::uint64_t packet) { return static_cast<double>(first.second) + (static_cast<double>(packet) - static_cast<double>(first.first)) * 188 * 8 * 27e6 / bitrate; };
    std::map<int, std::uint64_t> last;
    std::map<int, std::size_t> unit;
    double least = 1e18;
    auto finish = [&](int pid) {
        auto pes = d.pes.find(pid);
        if (pes == d.pes.end() || !last.count(pid) || unit[pid] >= pes->second.size())
            return;
        const test::Pes &p = pes->second[unit[pid]++];
        const std::int64_t now = wrapped(static_cast<std::int64_t>(at(last[pid])), kPcrWrap);
        least = std::min(least, static_cast<double>(wrapDiff(p.dts * 300, now, kPcrWrap)));
    };
    for (std::uint64_t n = 0; n < s.size() / 188; ++n) {
        const std::uint8_t *p = s.data() + n * 188;
        const int pid = ((p[1] & 31) << 8) | p[2];
        if ((p[1] & 0x40) && last.count(pid))
            finish(pid);
        if (p[3] & 0x10)
            last[pid] = n;
    }
    for (const auto &l : last)
        finish(l.first);
    if (least < 0)
        std::printf("a frame is %.1f ms late\n", -least / 27e3);
    CHECK(least >= 0 && least < 1e18);
}

static std::map<int, std::vector<Bytes>> payloads(const Bytes &s)
{
    std::map<int, std::vector<Bytes>> all;
    for (std::size_t i = 0; i < s.size(); i += 188) {
        const std::uint8_t *p = s.data() + i;
        const int pid = ((p[1] & 31) << 8) | p[2];
        const int off = (p[3] & 0x20) ? 5 + p[4] : 4;
        if (pid != 0x1FFF && (p[3] & 0x10))
            all[pid].emplace_back(p + off, p + 188);
    }
    return all;
}

static bool sameElements(const Demuxed &a, const Demuxed &b, std::size_t times = 1)
{
    for (const auto &[pid, pes] : a.pes) {
        auto it = b.pes.find(pid);
        if (it == b.pes.end() || it->second.size() != pes.size() * times)
            return false;
        for (std::size_t i = 0; i < it->second.size(); ++i)
            if (it->second[i].data != pes[i % pes.size()].data)
                return false;
    }
    return a.pes.size() == b.pes.size();
}

static void testRate()
{
    const auto noNulls = [](std::uint64_t, std::uint8_t *p) { return (((p[1] & 31) << 8) | p[2]) != 0x1FFF; };
    StreamOptions o;
    o.frames = 250; // 10 s
    const Bytes cbr = test::makeStream(o), vbr = test::makeStream(o, noNulls);
    FileIndexPtr c = scan("cbr.ts", cbr), v = scan("vbr.ts", vbr);
    const Demuxed source = test::demux(cbr);

    PART("what the file has");
    CHECK(c->master()->clockReport.constantRate && !v->master()->clockReport.constantRate);
    EQUAL(c->nullPackets, source.nulls);
    EQUAL(v->nullPackets, 0);
    std::uint64_t counted = 0;
    for (std::uint64_t i = 0; i < c->packets; ++i)
        counted += c->isNull(i);
    EQUAL(counted, source.nulls);
    CHECK(std::abs(c->payloadRate() - static_cast<double>(vbr.size()) * 8 / toSeconds(c->duration)) < 1);
    std::printf("payload %.3f Mbit/s\n", c->payloadRate() / 1e6);

    const auto play = [&](const std::vector<FileIndexPtr> &files, FileSourceOptions options, FileRate &rate) {
        rate = planFileRate(files, options);
        if (!rate.error.empty())
            std::printf("%s\n", rate.error.c_str());
        CHECK(rate.error.empty());
        return run(*openFiles(files, options));
    };
    FileSourceOptions options;
    FileRate rate;

    PART("VBR file to CBR, automatic");
    options.rate = RateMode::Constant;
    Bytes out = play({v}, options, rate);
    Demuxed d = test::demux(out);
    checkClean(d);
    CHECK(d.nulls > 0 && rate.bitrate > rate.payload && rate.bitrate < 2'000'000);
    std::printf("CBR at %.3f Mbit/s, %.1f ms delay\n", static_cast<double>(rate.bitrate) / 1e6, toSeconds(rate.delay) * 1e3);
    checkPcrs(d, 0x100, static_cast<double>(rate.bitrate), 0.04001);
    checkArrival(out, d, 0x100, static_cast<double>(rate.bitrate));
    CHECK(sameElements(source, d));
    FileIndexPtr again = scan("vbr2cbr.ts", out);
    CHECK(again->master()->clockReport.constantRate && again->master()->clockReport.jitter <= 30);
    CHECK(std::abs(again->bitrate - static_cast<double>(rate.bitrate)) < 5 && std::abs(toSeconds(again->duration - v->duration)) < 0.3);

    PART("VBR file to CBR, given rate");
    options.bitrate = 5'000'000;
    out = play({v}, options, rate);
    d = test::demux(out);
    checkClean(d);
    EQUAL(rate.delay, 0);
    checkPcrs(d, 0x100, 5e6, 0.04001);
    checkArrival(out, d, 0x100, 5e6);
    CHECK(sameElements(source, d) && payloads(out)[0x100].size() == payloads(cbr)[0x100].size());

    PART("CBR file at its own, a higher and a lower rate");
    options.bitrate = 0;
    out = play({c}, options, rate);
    EQUAL(rate.bitrate, 2'000'000);
    EQUAL(rate.delay, 0);
    CHECK(std::abs(static_cast<double>(out.size()) - static_cast<double>(cbr.size())) <= 2 * 188);
    checkClean(test::demux(out));
    options.bitrate = 3'000'000;
    out = play({c}, options, rate);
    d = test::demux(out);
    checkClean(d);
    checkPcrs(d, 0x100, 3e6, 0.04001);
    checkArrival(out, d, 0x100, 3e6);
    options.bitrate = static_cast<std::int64_t>(c->payloadRate() * 1.05);
    out = play({c}, options, rate); // packets wait, so that PCRs have to be added
    d = test::demux(out);
    checkClean(d);
    checkPcrs(d, 0x100, static_cast<double>(options.bitrate), 0.04001);
    checkArrival(out, d, 0x100, static_cast<double>(options.bitrate));
    CHECK(sameElements(source, d));

    PART("too low");
    options.bitrate = static_cast<std::int64_t>(c->payloadRate() * 0.8);
    rate = planFileRate({c}, options);
    CHECK(!rate.error.empty() && !openFiles({c}, options)->error().empty());
    const std::size_t at = rate.error.find("at least ");
    CHECK(at != std::string::npos);
    if (at != std::string::npos) { // the rate that it names has to work
        options.bitrate = std::llround(std::atof(rate.error.c_str() + at + 9) * 1e6);
        out = play({c}, options, rate);
        d = test::demux(out);
        checkClean(d);
        checkPcrs(d, 0x100, static_cast<double>(options.bitrate), 0.04001);
        checkArrival(out, d, 0x100, static_cast<double>(options.bitrate));
    }

    PART("CBR file to VBR");
    options.rate = RateMode::Variable;
    options.bitrate = 0;
    out = play({c}, options, rate);
    d = test::demux(out);
    checkClean(d);
    EQUAL(d.nulls, 0);
    EQUAL(rate.bitrate, 0);
    CHECK(sameElements(source, d));
    CHECK(d.pcr[0x100].size() == source.pcr.at(0x100).size());
    bool same = true;
    for (std::size_t i = 0; i < std::min(d.pcr[0x100].size(), source.pcr.at(0x100).size()); ++i)
        same = same && std::abs(wrapDiff(d.pcr[0x100][i].second, source.pcr.at(0x100)[i].second, kPcrWrap)) <= 30;
    CHECK(same); // nothing moves, there are only gaps

    PART("VBR with a peak limit");
    options.bitrate = static_cast<std::int64_t>(c->payloadRate() * 1.2);
    auto limited = openFiles({c}, options);
    CHECK(limited->error().empty() && !limited->rate().constant);
    const double step = 188 * 8 * 27e6 / static_cast<double>(options.bitrate);
    TimedPacket p;
    std::vector<Ticks> times;
    out.clear();
    while (limited->next(p)) {
        times.push_back(p.time);
        out.insert(out.end(), p.data.begin(), p.data.end());
    }
    bool kept = true;
    for (std::size_t i = 1; i < times.size(); ++i)
        kept = kept && static_cast<double>(times[i] - times[i - 1]) >= step - 1;
    CHECK(kept);
    d = test::demux(out);
    checkClean(d);
    CHECK(d.nulls == 0 && sameElements(source, d));
    double interval = 0;
    for (std::size_t i = 1; i < d.pcr[0x100].size(); ++i) {
        const auto &a = d.pcr[0x100][i - 1], &b = d.pcr[0x100][i];
        interval = std::max(interval, toSeconds(wrapDiff(b.second, a.second, kPcrWrap)));
        kept = kept && std::abs((b.second - a.second) - (times[b.first] - times[a.first])) <= 1; // the PCR is the time of its packet
    }
    CHECK(kept && interval <= 0.04001);

    PART("several files, repeated, with a given start");
    o.firstNumber = 1000;
    o.frames = 150;
    o.bitrate = 3e6;
    o.firstPcr = 5 * kSecond;
    FileIndexPtr v2 = scan("vbr2.ts", test::makeStream(o, noNulls));
    options.rate = RateMode::Constant;
    options.bitrate = 0;
    options.loops = 3;
    options.startPcr = kPcrWrap - 7 * kSecond;
    out = play({v, v2, c}, options, rate);
    d = test::demux(out);
    checkClean(d);
    EQUAL(d.pes[0x100].size(), 3 * 650);
    checkPcrs(d, 0x100, static_cast<double>(rate.bitrate), 0.04001);
    checkArrival(out, d, 0x100, static_cast<double>(rate.bitrate));
    CHECK(std::abs(wrapDiff(d.pcr[0x100][0].second, options.startPcr, kPcrWrap)) < 40 * kMillisecond);
    options.bitrate = static_cast<std::int64_t>(rate.payload * 0.97); // would never catch up
    options.loops = 0;
    CHECK(!planFileRate({v, v2, c}, options).error.empty());

    PART("no PCR in the file: they are added");
    options = {};
    options.rate = RateMode::Constant;
    options.bitrate = 3'000'000;
    o = {};
    FileIndexPtr bare = scan("bare.ts", test::makeStream(o, [](std::uint64_t, std::uint8_t *q) {
        if ((q[3] & 0x20) && q[4] >= 7 && (q[5] & 0x10)) {
            q[5] = static_cast<std::uint8_t>(q[5] & ~0x10);
            std::fill(q + 6, q + 12, std::uint8_t{0xFF});
        }
        return true;
    }));
    CHECK(bare->master() && bare->master()->pcrs.empty());
    out = play({bare}, options, rate);
    d = test::demux(out);
    checkClean(d);
    checkPcrs(d, 0x100, 3e6, 0.04001);
    checkArrival(out, d, 0x100, 3e6);

    PART("two programs, tables stay");
    Timeline t;
    t.tracks.resize(2);
    t.tracks[0].clips = {clipOf(c)};
    t.tracks[1].clips = {clipOf(v2)};
    const Bytes both = render(t);
    FileIndexPtr m = scan("both.ts", both);
    options.bitrate = static_cast<std::int64_t>(m->payloadRate() * 1.2); // the shorter program makes the start fuller than the average
    out = play({m}, options, rate);
    d = test::demux(out);
    checkClean(d);
    for (const ProgramInfo &program : m->programs)
        checkPcrs(d, program.pcrPid, static_cast<double>(options.bitrate), 0.04001);
    CHECK(sameElements(test::demux(both), d));
    CHECK(payloads(both)[0] == payloads(out)[0] && payloads(both)[0x11] == payloads(out)[0x11]);

    PART("what cannot be");
    options = {};
    options.stamps = StampMode::Original;
    options.rate = RateMode::Constant;
    CHECK(!openFiles({c}, options)->error().empty());

    PART("rebuilt: VBR with a peak, endless at too low a rate");
    t = single({clipOf(c), clipOf(v2)});
    t.mux.constantRate = false;
    t.mux.bitrate = 2'500'000;
    TimelinePlanPtr plan;
    d = test::demux(render(t, 1, &plan));
    checkClean(d);
    CHECK(d.nulls == 0 && plan->bitrate == 2'500'000);
    std::string error;
    auto rebuilt = openTimeline(plan);
    CHECK(!rebuilt->rate().constant && rebuilt->rate().bitrate == 2'500'000);
    Ticks before = kNoTime;
    kept = true;
    while (rebuilt->next(p)) {
        kept = kept && (before == kNoTime || static_cast<double>(p.time - before) >= 188 * 8 * 27e6 / 2.5e6 - 1);
        before = p.time;
    }
    CHECK(kept);
    t.mux.constantRate = true;
    t.mux.bitrate = 500'000;
    CHECK(!planTimeline(t, true, error) && error.find("too low") != std::string::npos);
    CHECK(planTimeline(t, false, error) != nullptr);
}

// ---------------------------------------------------------------------------------------------

struct Receiver
{
    Handle socket;
    int port = 0;
    std::vector<Bytes> datagrams;
    std::vector<double> times;
    std::thread thread;
    std::atomic<bool> stop{false};

    Receiver()
    {
        socket = ::socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(socket, reinterpret_cast<sockaddr *>(&a), sizeof a);
        socklen_t n = sizeof a;
        getsockname(socket, reinterpret_cast<sockaddr *>(&a), &n);
        port = ntohs(a.sin_port);
        const int buffer = 4 << 20;
        setsockopt(socket, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&buffer), sizeof buffer);
#ifdef _WIN32
        DWORD timeout = 100;
#else
        timeval timeout{0, 100000};
#endif
        setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout), sizeof timeout);
        thread = std::thread([this] {
            std::uint8_t data[2048];
            while (!stop) {
                const auto size = recv(socket, reinterpret_cast<char *>(data), sizeof data, 0);
                if (size <= 0)
                    continue;
                times.push_back(std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count());
                datagrams.emplace_back(data, data + size);
            }
        });
    }
    void finish()
    {
        stop = true;
        if (thread.joinable())
            thread.join();
    }
    ~Receiver()
    {
        finish();
        closeHandle(socket);
    }
};

static void startNetwork()
{
    { // starts the network of Windows
        Destination d;
        d.host = "127.0.0.1";
        Sender warm;
        std::string error;
        CHECK(!warm.start(nullptr, d, error));
    }
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
}

static void testChannels()
{
    startNetwork();
    StreamOptions o;
    o.frames = 75; // 3 s
    std::vector<FileIndexPtr> files;
    std::vector<Bytes> data;
    for (int i = 0; i < 6; ++i) {
        o.firstNumber = i * 1000;
        o.bitrate = 1.5e6 + i * 1e6;
        data.push_back(test::makeStream(o));
        files.push_back(scan("send" + std::to_string(i) + ".ts", data.back()));
    }

    PART("six channels at once, RTP and UDP");
    std::vector<std::unique_ptr<Receiver>> receivers;
    std::vector<std::unique_ptr<Sender>> senders;
    for (std::size_t i = 0; i < files.size(); ++i) {
        receivers.push_back(std::make_unique<Receiver>());
        senders.push_back(std::make_unique<Sender>());
        Destination d;
        d.host = "127.0.0.1";
        d.port = receivers.back()->port;
        d.rtp = i % 2 == 0;
        FileSourceOptions options;
        options.stamps = StampMode::Original;
        std::string error;
        CHECK(senders.back()->start(openFiles({files[i]}, options), d, error));
    }
    bool running = true;
    for (int i = 0; i < 100 && running; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        running = std::any_of(senders.begin(), senders.end(), [](const auto &s) { return s->running(); });
    }
    CHECK(!running);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    for (std::size_t i = 0; i < files.size(); ++i) {
        Receiver &r = *receivers[i];
        r.finish();
        const bool rtp = i % 2 == 0;
        const SenderStats s = senders[i]->stats();
        CHECK(s.state == SenderStats::State::Finished && s.errors == 0);
        Bytes got;
        bool headers = true, timing = true;
        double worst = 0;
        for (std::size_t k = 0; k < r.datagrams.size(); ++k) {
            const Bytes &g = r.datagrams[k];
            if (rtp) {
                headers = headers && g[0] == 0x80 && g[1] == 33 && (g.size() - 12) % 188 == 0;
                const int seq = (g[2] << 8) | g[3];
                const std::uint32_t stamp = (static_cast<std::uint32_t>(g[4]) << 24) | (g[5] << 16u) | (g[6] << 8u) | g[7];
                if (k) {
                    const Bytes &h = r.datagrams[k - 1], &z = r.datagrams[0];
                    headers = headers && seq == ((((h[2] << 8) | h[3]) + 1) & 0xFFFF) && std::equal(g.begin() + 8, g.begin() + 12, h.begin() + 8);
                    const std::uint32_t first = (static_cast<std::uint32_t>(z[4]) << 24) | (z[5] << 16u) | (z[6] << 8u) | z[7];
                    // Arrival against the time stamp in the packet
                    worst = std::max(worst, std::abs((r.times[k] - r.times[0]) - (stamp - first) / 90000.0));
                }
            }
            got.insert(got.end(), g.begin() + (rtp ? 12 : 0), g.end());
        }
        timing = worst < 0.05;
        CHECK(headers);
        CHECK(timing);
        CHECK(got == data[i]);
        const double seconds = r.times.empty() ? 0 : r.times.back() - r.times.front();
        CHECK(std::abs(seconds - toSeconds(files[i]->duration)) < 0.1);
        std::printf("channel %zu: %zu datagrams in %.3f s, average delay %.0f us, max %.0f us, worst arrival %.2f ms\n", i, r.datagrams.size(), seconds, s.averageDelay, s.maxDelay, worst * 1e3);
    }

}

// Sent with a variable rate, a datagram must not collect packets over a pause, and the PCRs have
// to arrive when they say
static void testVbr()
{
    startNetwork();
    StreamOptions o;
    o.frames = 75; // 3 s
    FileIndexPtr f = scan("vbrsend.ts", test::makeStream(o));
    struct Way
    {
        const char *name;
        RateMode rate;
        std::int64_t bitrate;
    };
    const Way ways[] = {{"VBR", RateMode::Variable, 0}, {"VBR, limited", RateMode::Variable, 1'500'000}, {"CBR", RateMode::Constant, 4'000'000}};
    std::vector<std::unique_ptr<Receiver>> receivers;
    std::vector<std::unique_ptr<Sender>> senders;
    for (const Way &w : ways) {
        receivers.push_back(std::make_unique<Receiver>());
        senders.push_back(std::make_unique<Sender>());
        Destination d;
        d.host = "127.0.0.1";
        d.port = receivers.back()->port;
        FileSourceOptions options;
        options.rate = w.rate;
        options.bitrate = w.bitrate;
        std::string error;
        CHECK(senders.back()->start(openFiles({f}, options), d, error));
    }
    bool running = true;
    for (int i = 0; i < 100 && running; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        running = std::any_of(senders.begin(), senders.end(), [](const auto &s) { return s->running(); });
    }
    CHECK(!running);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    for (std::size_t i = 0; i < receivers.size(); ++i) {
        PART(ways[i].name);
        Receiver &r = *receivers[i];
        r.finish();
        CHECK(senders[i]->stats().state == SenderStats::State::Finished && senders[i]->stats().errors == 0);
        Bytes got;
        std::vector<double> stamps; // of the datagram with this packet, in s
        std::size_t shorter = 0;
        for (std::size_t k = 0; k < r.datagrams.size(); ++k) {
            const Bytes &g = r.datagrams[k];
            const std::uint32_t stamp = (static_cast<std::uint32_t>(g[4]) << 24) | (g[5] << 16u) | (g[6] << 8u) | g[7];
            const Bytes &z = r.datagrams[0];
            const std::uint32_t first = (static_cast<std::uint32_t>(z[4]) << 24) | (z[5] << 16u) | (z[6] << 8u) | z[7];
            got.insert(got.end(), g.begin() + 12, g.end());
            stamps.insert(stamps.end(), (g.size() - 12) / 188, (stamp - first) / 90000.0);
            shorter += g.size() < 12 + 7 * 188;
        }
        const Demuxed d = test::demux(got);
        checkClean(d);
        EQUAL(d.pes.at(0x100).size(), 75);
        const auto &pcr = d.pcr.at(0x100);
        double low = 1e9, high = -1e9; // PCR against the time of sending
        for (const auto &x : pcr) {
            const double distance = toSeconds(wrapDiff(x.second, pcr[0].second, kPcrWrap)) - stamps[x.first];
            low = std::min(low, distance);
            high = std::max(high, distance);
        }
        std::printf("%s: %zu datagrams, %zu short, PCR %.2f ms around the time of sending\n", ways[i].name, r.datagrams.size(), shorter, (high - low) * 1e3);
        CHECK(high - low < 0.0105);
        if (ways[i].rate == RateMode::Constant) {
            CHECK(shorter <= 1); // only the last one
            const double seconds = r.times.back() - r.times.front();
            CHECK(std::abs(static_cast<double>(got.size()) * 8 / seconds - 4e6) < 0.03 * 4e6);
        } else {
            EQUAL(d.nulls, 0);
        }
    }
}

static void testControl()
{
    startNetwork();
    PART("pause, stop, endless");
    StreamOptions o;
    o.frames = 50; // 2 s
    std::vector<FileIndexPtr> files{scan("control0.ts", test::makeStream(o))};
    o.firstNumber = 1000;
    files.push_back(scan("control1.ts", test::makeStream(o)));
    Receiver r;
    Sender sender;
    Destination d;
    d.host = "127.0.0.1";
    d.port = r.port;
    std::string error;
    FileSourceOptions options;
    options.loops = 0;
    CHECK(sender.start(openFiles({files[0], files[1]}, options), d, error));
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    sender.setPaused(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const std::uint64_t paused = sender.stats().packets;
    CHECK(sender.stats().state == SenderStats::State::Paused && paused > 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EQUAL(sender.stats().packets, paused);
    sender.setPaused(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(2500)); // past the end of the first file
    CHECK(sender.running() && sender.stats().underruns == 0);
    const auto begin = std::chrono::steady_clock::now();
    sender.stop();
    CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds(1));
    CHECK(!sender.running() && sender.stats().state == SenderStats::State::Idle);
    r.finish();
    Bytes got;
    for (const Bytes &g : r.datagrams)
        got.insert(got.end(), g.begin() + 12, g.end());
    Demuxed e = test::demux(got);
    CHECK(e.ccErrors.empty() && e.pes[0x100].size() > 60);

    PART("wrong destinations");
    d.host = "no.such.host.invalid";
    CHECK(!sender.start(openFiles({files[0]}, options), d, error) && !error.empty());
    d.host = "127.0.0.1";
    d.port = 0;
    CHECK(!sender.start(openFiles({files[0]}, options), d, error) && !error.empty());
    d.port = 5000;
    d.interfaceAddress = "203.0.113.7";
    CHECK(!sender.start(openFiles({files[0]}, options), d, error) && !error.empty());
}

// ---- The rules of H.222.0 ----

// Nothing may be wrong, in the source neither: else the test would say nothing
static test::Verdict conforms(const Bytes &s, const test::Rules &rules = {}, int line = __builtin_LINE())
{
    const test::Verdict v = test::checkStandard(s, rules);
    if (!v.violations.empty())
        std::printf("line %d:\n%s", line, v.text().c_str());
    check(!s.empty() && v.violations.empty(), "the stream follows the standard", line);
    return v;
}

static Bytes play(const std::vector<FileIndexPtr> &files, const FileSourceOptions &options = {})
{
    auto source = openFiles(files, options);
    if (!source->error().empty())
        std::printf("%s\n", source->error().c_str());
    return run(*source);
}

static FileSourceOptions keeping(RateMode rate, std::int64_t bitrate = 0, int loops = 1)
{
    FileSourceOptions o;
    o.rate = rate;
    o.bitrate = bitrate;
    o.loops = loops;
    return o;
}

// A PMT with the video on 0x100 and what else is given
static Bytes pmtSection(const std::vector<PmtStream> &streams, int version = 0, int pcrPid = 0x100, const Bytes &descriptors = {})
{
    Bytes s{2, 0xB0, 0, 0, 1, static_cast<std::uint8_t>(0xC1 | (version << 1)), 0, 0, static_cast<std::uint8_t>(0xE0 | (pcrPid >> 8)), static_cast<std::uint8_t>(pcrPid),
            static_cast<std::uint8_t>(0xF0 | (descriptors.size() >> 8)), static_cast<std::uint8_t>(descriptors.size())};
    s.insert(s.end(), descriptors.begin(), descriptors.end());
    for (const PmtStream &e : streams) {
        s.insert(s.end(), {static_cast<std::uint8_t>(e.type), static_cast<std::uint8_t>(0xE0 | (e.pid >> 8)), static_cast<std::uint8_t>(e.pid),
                           static_cast<std::uint8_t>(0xF0 | (e.descriptors.size() >> 8)), static_cast<std::uint8_t>(e.descriptors.size())});
        s.insert(s.end(), e.descriptors.begin(), e.descriptors.end());
    }
    return test::withCrc(s);
}

static const Bytes kEnglish{0x0A, 4, 'e', 'n', 'g', 0}, kGerman{0x0A, 4, 'd', 'e', 'u', 0};

static void testStandard()
{
    StreamOptions o;
    o.frames = 300;
    test::Rules rules;
    rules.videoBuffer = 125'000; // 1 s of 1 Mbit/s
    const Bytes good = test::makeStream(o);

    PART("the check finds what is wrong");
    conforms(good, rules);
    auto with = [&](const test::Filter &filter) {
        std::uint64_t n = 0;
        Bytes s = good;
        for (std::size_t i = 0; i < s.size(); i += 188)
            if (!filter(n++, s.data() + i))
                makeNullPacket(s.data() + i);
        return test::checkStandard(s, rules);
    };
    auto pid = [](const std::uint8_t *p) { return packetPid(p); };
    CHECK(with([&](std::uint64_t n, std::uint8_t *p) { return n != 5000 || pid(p) != 0x100 || !packetHasPayload(p); }).has("continuity_counter")
          || with([&](std::uint64_t n, std::uint8_t *p) { return n != 5001 || pid(p) != 0x100; }).has("continuity_counter"));
    CHECK(with([&](std::uint64_t n, std::uint8_t *p) { if (n > 4000 && n < 5000) removePcr(p); return true; }).has("100 ms"));
    CHECK(with([&](std::uint64_t, std::uint8_t *p) { if (pid(p) == 0x1000) p[20] ^= 1; return true; }).has("CRC"));
    CHECK(with([&](std::uint64_t n, std::uint8_t *p) { if (n > 5000 && packetHasPcr(p)) setPacketPcr(p, packetPcr(p) + 40 * kSecond); return true; }).has("without discontinuity_indicator"));
    CHECK(with([&](std::uint64_t, std::uint8_t *p) { if (packetHasPcr(p)) setPacketPcr(p, packetPcr(p) + 480 * kMillisecond); return true; }).has("not complete at its DTS"));
    CHECK(with([&](std::uint64_t, std::uint8_t *p) { if (packetHasPcr(p)) setPacketPcr(p, packetPcr(p) - kSecond); return true; }).has("coded frames overflows"));
    CHECK(with([&](std::uint64_t, std::uint8_t *p) {
        if (pid(p) == 0x101 && packetUnitStart(p))
            p[packetPayloadOffset(p) + 7] &= 0x3F;
        return true;
    }).has("700 ms") == false); // without any PTS there is nothing to measure...
    CHECK(with([&](std::uint64_t, std::uint8_t *p) {
        if (pid(p) == 0x101 && packetUnitStart(p))
            p[packetPayloadOffset(p) + 7] &= 0x3F;
        return true;
    }).has("no PTS")); // ...but the first one is missing
    CHECK(with([&](std::uint64_t, std::uint8_t *p) { if (pid(p) == 0x1000) p[2] = 1; return true; }).has("without PMT"));

    PART("cut");
    FileIndexPtr f = scan("std.ts", good);
    for (bool exact : {false, true})
        for (bool constant : {true, false}) {
            Timeline t = single({clipOf(f, 3.3, 8.7, exact)});
            t.mux.constantRate = constant;
            conforms(render(t), rules);
        }
    PART("join of streams with other fillings of the buffer");
    StreamOptions p = o;
    p.delay = 0.95;
    p.firstNumber = 1000;
    p.firstPcr = kPcrWrap - 5 * kSecond;
    FileIndexPtr g = scan("std2.ts", test::makeStream(p));
    conforms(test::load(g->path), rules);
    Timeline t = single({clipOf(f, 1, 4), clipOf(g, 2, 7), clipOf(f, 6, 9), clipOf(g)});
    conforms(render(t), rules);
    t.mux.startPcr = kPcrWrap - 8 * kSecond;
    conforms(render(t, 3), rules);
    PART("merge");
    Timeline m = single({clipOf(f, 2, 9)});
    m.tracks.resize(3);
    m.tracks[1].clips = {clipOf(g, 1, 8)};
    m.tracks[2].clips = {clipOf(f, 0, 3), clipOf(g, 0, 4)};
    conforms(render(m), rules);
    m.mux.bitrate = 12'000'000;
    conforms(render(m), rules);
    PART("a rate at which frames have to wait, but the sound not too long");
    int waiting = 0;
    for (std::int64_t rate = 3'240'000; rate < 3'420'000; rate += 20'000) {
        m.mux.bitrate = rate;
        std::string error;
        const TimelinePlanPtr plan = planTimeline(m, false, error);
        if (!plan || !plan->warnings.empty() || plan->delay < 25 * kMillisecond || plan->delay > 250 * kMillisecond)
            continue;
        ++waiting;
        conforms(render(m));
    }
    CHECK(waiting > 1);
    PART("packets kept");
    for (const FileSourceOptions &options : {keeping(RateMode::Source), keeping(RateMode::Source, 0, 3), keeping(RateMode::Constant, 2'500'000, 2), keeping(RateMode::Constant, 1'700'000), keeping(RateMode::Variable)})
        conforms(play({f}, options), rules);
    p.delay = o.delay;
    conforms(play({f, scan("std3.ts", test::makeStream(p))}, keeping(RateMode::Source, 0, 2)), rules);
    // Between files with other delays there are no pictures for a moment, and at a rate that is only just
    // enough everything has to wait longer in the receiver: the packets keep their order
    test::Rules most = rules;
    most.intervals = false;
    conforms(play({f, g}, keeping(RateMode::Source, 0, 2)), most);
    most = rules;
    most.buffers = false;
    conforms(play({f}, keeping(RateMode::Constant, 1'300'000)), most);
}

// Tables that change or are long
static void testTables()
{
    StreamOptions o;
    o.frames = 300; // 12 s
    const Bytes plain = test::makeStream(o);
    const std::uint64_t half = plain.size() / 188 / 2;
    std::vector<int> video(300);
    for (int i = 0; i < 300; ++i)
        video[static_cast<std::size_t>(i)] = i;
    auto shown = [](const Demuxed &d, int number) {
        std::vector<int> n = numbers(d, number);
        std::sort(n.begin(), n.end());
        return n;
    };
    PART("the sound moves to another PID and speaks another language");
    // The new PMT comes a little before the first packet that needs it
    const Bytes first = pmtSection({{0x1B, 0x100, {}}, {0x0F, 0x101, kEnglish}}), second = pmtSection({{0x1B, 0x100, {}}, {0x0F, 0x105, kGerman}}, 1);
    auto follow = [&](int from, int to, const Bytes &before, const Bytes &after, bool key = false, std::uint64_t early = 0) {
        std::uint64_t at = 0;
        for (std::uint64_t n = half; !at; ++n)
            if (const std::uint8_t *p = plain.data() + n * 188; packetPid(p) == from && packetUnitStart(p) && (!key || packetRandomAccess(p)))
                at = n;
        std::uint64_t table = at - early; // it takes the place of the last null packet before
        while (packetPid(plain.data() + table * 188) != kNullPid)
            --table;
        while (packetPid(plain.data() + table * 188) == kNullPid)
            --table;
        bool told = false;
        return test::Rewriter::run(plain, [&](std::uint64_t n, std::uint8_t *p, test::Rewriter &r) {
            if (n >= table && !told) {
                told = true;
                r.section(0x1000, after);
            }
            if (packetPid(p) == 0x1000) {
                r.section(0x1000, n < table ? before : after);
                return false;
            }
            if (n >= at && packetPid(p) == from)
                setPacketPid(p, to);
            return true;
        });
    };
    Bytes s = follow(0x101, 0x105, first, second);
    conforms(s);
    FileIndexPtr f = scan("pmt1.ts", s);
    CHECK(f->programs[0].streams.size() == 3 && f->programs[0].pmts.size() == 2);
    Bytes out = render(single({clipOf(f)}));
    test::Verdict v = conforms(out);
    CHECK((v.pmtVersions == std::vector<int>{0, 1}));
    Demuxed d = test::demux(out);
    checkClean(d);
    CHECK(shown(d, 0x100) == video && d.sections[0x1000].size() == 2);
    std::vector<int> sound = numbers(d, 0x101), rest = numbers(d, 0x105);
    CHECK(!sound.empty() && !rest.empty());
    sound.insert(sound.end(), rest.begin(), rest.end());
    CHECK(sound == numbers(test::demux(plain), 0x101));
    auto has = [&](const Bytes &x, const Bytes &descriptor) { return std::search(x.begin(), x.end(), descriptor.begin(), descriptor.end()) != x.end(); };
    CHECK(has(d.sections[0x1000][0], kEnglish) && !has(d.sections[0x1000][0], kGerman) && has(d.sections[0x1000][1], kGerman) && !has(d.sections[0x1000][1], kEnglish));
    // Only before, only after, and both in the wrong order
    d = test::demux(render(single({clipOf(f, 1, 4)})));
    CHECK(d.sections[0x1000].size() == 1 && has(d.sections[0x1000][0], kEnglish) && !d.pes.count(0x105));
    d = test::demux(render(single({clipOf(f, 8, 11)})));
    CHECK(d.sections[0x1000].size() == 1 && has(d.sections[0x1000][0], kGerman) && !has(d.sections[0x1000][0], kEnglish));
    conforms(render(single({clipOf(f, 8, 11), clipOf(f, 1, 7), clipOf(f, 5, 8)})));
    conforms(render(single({clipOf(f, 3, 9)}), 3));
    for (const FileSourceOptions &options : {keeping(RateMode::Source, 0, 3), keeping(RateMode::Constant, 2'500'000, 2), keeping(RateMode::Variable, 0, 2)}) {
        v = conforms(play({f}, options));
        CHECK(static_cast<int>(v.pmtVersions.size()) == 2 * options.loops);
    }
    // Another file after this one: its version is not one of those that were there
    FileIndexPtr g = scan("pmt1b.ts", plain);
    conforms(play({f, g}, keeping(RateMode::Source, 0, 2)));

    PART("the type changes and the PID stays");
    s = follow(0x101, 0x101, first, pmtSection({{0x1B, 0x100, {}}, {0x06, 0x101, {5, 4, 'T', 'E', 'S', 'T'}}}, 1));
    f = scan("pmt2.ts", s);
    CHECK(f->programs[0].streams.size() == 3 && f->programs[0].streams[1].codec == Codec::AacAdts && f->programs[0].streams[2].codec == Codec::PrivateData);
    out = render(single({clipOf(f)}));
    conforms(out);
    d = test::demux(out);
    CHECK(d.sections[0x1000].size() == 2 && d.pes.size() == 3); // each type has a PID of its own
    sound.clear();
    for (const auto &[number, pes] : d.pes)
        if (number != 0x100)
            for (const test::Pes &x : pes)
                sound.insert(sound.end(), x.numbers.begin(), x.numbers.end());
    std::sort(sound.begin(), sound.end());
    CHECK(sound == numbers(test::demux(plain), 0x101));
    d = test::demux(play({f}));
    checkClean(d);
    CHECK(d.pes[0x101].size() == test::demux(plain).pes[0x101].size());

    PART("the picture moves, and the clock with it");
    s = follow(0x100, 0x200, first, pmtSection({{0x1B, 0x200, {}}, {0x0F, 0x101, kEnglish}}, 1, 0x200), true);
    conforms(s);
    f = scan("pmt3.ts", s);
    CHECK(f->programs[0].streams.size() == 2 && f->programs[0].streams[0].parts.size() == 2 && f->programs[0].streams[0].units.size() == 300);
    CHECK(f->programs[0].clockReport.discontinuities == 0 && f->programs[0].clockReport.maxInterval < 50 * kMillisecond);
    out = render(single({clipOf(f)}));
    conforms(out);
    d = test::demux(out);
    checkClean(d);
    checkVideo(d, 0x100, 300);
    CHECK(shown(d, 0x100) == video && d.sections[0x1000].size() == 1); // for the receiver nothing happens
    for (const FileSourceOptions &options : {keeping(RateMode::Source, 0, 2), keeping(RateMode::Constant, 2'500'000, 2), keeping(RateMode::Variable)}) {
        out = play({f}, options);
        conforms(out);
        d = test::demux(out);
        EQUAL(d.pes[0x100].size() + d.pes[0x200].size(), 300u * static_cast<unsigned>(options.loops));
    }

    PART("announced long before");
    // Half a second in which the old PID goes on although the PMT does not have it any more
    s = follow(0x100, 0x200, first, pmtSection({{0x1B, 0x200, {}}, {0x0F, 0x105, kGerman}}, 1, 0x200), true, 665);
    f = scan("pmt3b.ts", s);
    CHECK(f->programs[0].streams[0].units.size() == 300 && f->programs[0].clockReport.maxInterval < 50 * kMillisecond);
    // The sound goes on although it is not in the PMT any more: two seconds of it count
    const StreamInfo &gone = f->programs[0].streams[1];
    const Ticks after = f->programs[0].clock.at(gone.units.back().packet) - f->programs[0].clock.at(f->programs[0].pmts[1].packet);
    CHECK(gone.pid == 0x101 && after > kSecond && after < 2.2 * kSecond);
    out = render(single({clipOf(f)}));
    conforms(out);
    checkVideo(test::demux(out), 0x100, 300);
    d = test::demux(play({f}, keeping(RateMode::Source, 0, 2)));
    checkClean(d);
    std::vector<std::int64_t> steps;
    for (int number : {0x100, 0x200})
        for (const test::Pes &x : d.pes[number])
            steps.push_back(wrapDiff(x.dts, d.pes[0x100][0].dts, kPtsWrap));
    std::sort(steps.begin(), steps.end());
    CHECK(steps.size() == 600 && steps[1] == 3600 && steps[299] == 299 * 3600 && steps[599] - steps[300] == 299 * 3600);

    PART("the PMT moves to another PID");
    const auto pat = [](int number, int version) { return test::withCrc({0, 0xB0, 0, 0, 1, static_cast<std::uint8_t>(0xC1 | (version << 1)), 0, 0, 0, 1, static_cast<std::uint8_t>(0xE0 | (number >> 8)), static_cast<std::uint8_t>(number)}); };
    s = test::Rewriter::run(plain, [&](std::uint64_t n, std::uint8_t *p, test::Rewriter &r) {
        if (packetPid(p) == 0)
            r.section(0, n < half ? pat(0x1000, 0) : pat(0x1100, 1));
        else if (packetPid(p) == 0x1000)
            r.section(n < half ? 0x1000 : 0x1100, first);
        else
            return true;
        return false;
    });
    f = scan("pmt4.ts", s);
    CHECK(f->programs.size() == 1 && f->programs[0].streams.size() == 2 && f->programs[0].streams[0].units.size() == 300);
    out = render(single({clipOf(f)}));
    conforms(out);
    checkVideo(test::demux(out), 0x100, 300);
    checkClean(test::demux(play({f}, keeping(RateMode::Source, 0, 2))));

    PART("long tables, and other ones after them");
    // 24 streams with descriptors: 800 bytes; the second half has others, so that all together would be too long
    auto longPmt = [](int from, int version) {
        std::vector<PmtStream> all{{0x1B, 0x100, {}}, {0x0F, 0x101, kEnglish}};
        for (int i = 0; i < 24; ++i) {
            Bytes more{5, 4, 'T', 'E', 'S', 'T', 0x0A, 4, 'd', 'e', 'u', 0, 0xF0, 14};
            more.resize(28, 0x55);
            all.push_back({6, from + i, more});
        }
        return pmtSection(all, version);
    };
    int turn = 0, tables = 0;
    s = test::Rewriter::run(plain, [&](std::uint64_t n, std::uint8_t *p, test::Rewriter &r) {
        if (packetPid(p) == 0x1000) {
            if (++tables % 2) // every 200 ms is enough
                r.section(0x1000, longPmt(n < half ? 0x300 : 0x400, n >= half));
            return false;
        }
        if (n % 40 == 0 && (n < half - 200 || n > half + 400) && n > 200)
            r.packet(test::smallPes((n < half ? 0x300 : 0x400) + turn++ % 24, 0xBD, Bytes(100, 0x77)));
        return true;
    });
    conforms(s);
    f = scan("pmt5.ts", s);
    EQUAL(f->programs[0].streams.size(), 50);
    for (std::int64_t bitrate : {0, 5'000'000, 12'000'000, 40'000'000}) {
        Timeline t = single({clipOf(f, 2, 11)});
        t.mux.bitrate = bitrate;
        v = conforms(render(t));
        CHECK(v.tableBuffer > 300 && v.pmtVersions.size() == 2);
    }
    conforms(play({f}));

    PART("a stream waits for the PMT that has it");
    bool told = false;
    s = test::Rewriter::run(plain, [&](std::uint64_t n, std::uint8_t *p, test::Rewriter &r) {
        if (n > half && !told) {
            told = true;
            r.section(0x1000, longPmt(0x400, 1));
            for (int i = 0; i < 24; ++i) // at once
                r.packet(test::smallPes(0x400 + i, 0xBD, Bytes(100, 0x77)));
        }
        if (packetPid(p) != 0x1000)
            return true;
        if (!told || n > half + 400)
            r.section(0x1000, told ? longPmt(0x400, 1) : first);
        return false;
    });
    test::Rules fast;
    fast.buffers = false; // of the source: these tables come every 100 ms
    conforms(s, fast);
    f = scan("pmt6.ts", s);
    for (std::int64_t bitrate : {0, 5'000'000, 20'000'000}) {
        Timeline t = single({clipOf(f, 2, 11)});
        t.mux.bitrate = bitrate;
        conforms(render(t));
    }

    PART("names of many programs");
    Timeline many;
    for (int i = 0; i < 24; ++i) {
        Track t;
        t.clips = {clipOf(g, 0, 1)};
        t.name = "Program with a long name " + std::to_string(i) + std::string(60, 'x');
        many.tracks.push_back(t);
    }
    out = render(many);
    conforms(out);
    f = scan("many.ts", out);
    CHECK(f->programs.size() == 24 && f->programs[23].name == many.tracks[23].name && f->programs[0].name == many.tracks[0].name);

    PART("all stream types of the standard have a name");
    for (int type = 1; type <= 0x36; ++type)
        CHECK(codecFromPmt(type, {}, {}) != Codec::Unknown);
    CHECK(codecFromPmt(0x7F, {}, {}) == Codec::Ipmp && codecFromPmt(0x27, {}, {}) == Codec::Temi && codecFromPmt(0x1D, {}, {}) == Codec::TimedText);
    CHECK(codecFromPmt(0x12, {}, {}) == Codec::Mpeg4Sl && codecFromPmt(0x1A, {}, {}) == Codec::Ipmp);
}

// Encrypted programs: nothing in them can be changed, and the keys have to come along
static void testEncrypted()
{
    StreamOptions o;
    o.frames = 300;
    const Bytes plain = test::makeStream(o);
    // ECMs on 0x600, EMMs on 0x500, a CAT
    const Bytes ca{9, 4, 0x0B, 0, 0xE6, 0}, cat = test::withCrc({1, 0xB0, 0, 0xFF, 0xFF, 0xC1, 0, 0, 9, 4, 0x0B, 0, 0xE5, 0});
    const Bytes pmt = pmtSection({{0x1B, 0x100, {}}, {0x0F, 0x101, kEnglish}}, 0, 0x100, ca);
    const std::uint64_t packets = plain.size() / 188;
    int ecms = 0;
    auto encrypted = [&](std::uint64_t from) { // what comes before is in the clear
        Bytes s = test::Rewriter::run(plain, [&](std::uint64_t n, std::uint8_t *p, test::Rewriter &r) {
            if (n % 130 == 0) {
                r.section(0x600, test::withCrc({0x80, 0x30, 0, 1, 2, 3, static_cast<std::uint8_t>(++ecms), 5}));
                r.section(0x500, test::withCrc({0x82, 0x30, 0, 1, 2, 3, 4, 5}));
            }
            if (n % 650 == 30)
                r.section(1, cat);
            if (packetPid(p) != 0x1000)
                return true;
            r.section(0x1000, pmt);
            return false;
        });
        Bytes clear(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(from * 188)), rest(s.begin() + static_cast<std::ptrdiff_t>(from * 188), s.end());
        test::crypt(rest, 0x100);
        test::crypt(rest, 0x101);
        clear.insert(clear.end(), rest.begin(), rest.end());
        return clear;
    };
    auto decrypted = [](Bytes s, int video = 0x100, int audio = 0x101) {
        for (std::size_t i = 0; i < s.size(); i += 188)
            if (std::uint8_t *p = s.data() + i; packetScrambling(p)) {
                CHECK(packetPid(p) == video || packetPid(p) == audio);
                for (int k = packetPayloadOffset(p); k < kPacketSize; ++k)
                    p[k] ^= 0x5C;
                p[3] &= 0x3F;
            }
        return s;
    };
    const Demuxed source = test::demux(plain);
    // After decryption each frame must be there in time, and its stamps are the ones of the file
    auto original = [&](const Demuxed &d, int pid, int from) {
        std::map<int, std::pair<std::int64_t, std::int64_t>> stamps;
        for (const test::Pes &p : source.pes.at(from))
            stamps[p.numbers.at(0)] = {p.pts, p.dts};
        bool same = true;
        for (const test::Pes &p : d.pes.at(pid))
            same = same && stamps[p.numbers.at(0)] == std::pair{p.pts, p.dts};
        return same;
    };

    PART("cut");
    const Bytes all = encrypted(0);
    conforms(all);
    conforms(decrypted(all));
    FileIndexPtr f = scan("enc.ts", all);
    CHECK(f->programs[0].encrypted() && f->programs[0].streams[0].units.size() == 300 && f->programs[0].keys.size() == 1 && f->entitlements.size() == 1);
    CHECK(std::abs(toSeconds(f->programs[0].duration) - 12) < 0.3);
    TimelinePlanPtr plan;
    Timeline t = single({clipOf(f, 3, 8)});
    t.mux.startPcr = 5 * kSecond; // cannot be kept
    Bytes out = render(t, 1, &plan);
    conforms(out);
    CHECK(!plan->warnings.empty());
    conforms(decrypted(out));
    Demuxed d = test::demux(decrypted(out));
    checkClean(d);
    EQUAL(d.pes[0x100].size(), 125);
    CHECK(d.pes[0x100][0].type == 'I' && d.pes[0x100][0].numbers.at(0) == 75 && original(d, 0x100, 0x100) && original(d, 0x101, 0x101));
    CHECK(d.sections.count(0x600) && d.sections[0x600].size() > 20 && d.sections.count(0x500) && d.sections.count(1));

    PART("merge");
    StreamOptions other = o;
    other.firstNumber = 1000;
    FileIndexPtr g = scan("clear.ts", test::makeStream(other));
    t = single({clipOf(g, 0, 6)});
    t.tracks.resize(3);
    t.tracks[1].clips = {clipOf(f, 2, 7)};
    t.tracks[2].clips = {clipOf(f, 5, 10)};
    out = render(t, 1, &plan);
    conforms(out);
    int videos[2] = {0, 0};
    for (int k : {0, 1}) {
        const ClipPlan &clip = plan->tracks[static_cast<std::size_t>(k) + 1].clips[0];
        int audio = 0;
        for (const StreamPlan &p : clip.streams)
            (p.stream->pid == 0x100 ? videos[k] : p.stream->pid == 0x101 ? audio : ecms) = p.outPid;
        CHECK(videos[k] != 0x100 && audio != 0x101); // these are taken
    }
    Bytes open = out;
    for (std::size_t i = 0; i < open.size(); i += 188)
        if (std::uint8_t *p = open.data() + i; packetScrambling(p)) {
            for (int k = packetPayloadOffset(p); k < kPacketSize; ++k)
                p[k] ^= 0x5C;
            p[3] &= 0x3F;
        }
    conforms(open);
    d = test::demux(open);
    for (int number : videos)
        CHECK(d.pes[number].size() == 125 && original(d, number, 0x100));
    checkVideo(d, 0x100, 150);

    PART("a join would need other stamps");
    std::string error;
    CHECK(!planTimeline(single({clipOf(f, 0, 3), clipOf(f, 6, 9)}), false, error) && error.find("encrypted") != std::string::npos);
    CHECK(!planTimeline(single({clipOf(f, 0, 3)}), true, error) && error.find("encrypted") != std::string::npos);

    PART("packets kept: the clock jumps where the file repeats, and says so");
    for (const FileSourceOptions &options : {keeping(RateMode::Source, 0, 3), keeping(RateMode::Constant, 2'500'000, 3), keeping(RateMode::Variable, 0, 3)}) {
        out = play({f}, options);
        test::Verdict v = conforms(out);
        EQUAL(v.clockJumps, 2);
        out = decrypted(out);
        conforms(out);
        d = test::demux(out);
        CHECK(d.pes[0x100].size() == 900 && original(d, 0x100, 0x100) && original(d, 0x101, 0x101));
    }

    PART("only a part is encrypted");
    f = scan("partly.ts", encrypted(packets / 2));
    out = render(single({clipOf(f, 1, 4), clipOf(f, 0, 3)})); // before that everything works
    conforms(out);
    checkVideo(test::demux(out), 0x100, 150);
    out = render(single({clipOf(f, 4, 8.9)}));
    conforms(out);
    d = test::demux(decrypted(out));
    checkClean(d);
    CHECK(d.pes[0x100].size() == 125 && original(d, 0x100, 0x100));

    PART("no marks for key frames");
    f = scan("unmarked.ts", [&] {
        Bytes s = all;
        for (std::size_t i = 0; i < s.size(); i += 188)
            if (packetRandomAccess(s.data() + i))
                s[i + 5] &= 0xBF;
        return s;
    }());
    out = render(single({clipOf(f, 3, 8)}));
    conforms(decrypted(out));
}

// Missing PCRs and PTS are added, everywhere
static void testIntervals()
{
    StreamOptions o;
    o.frames = 300;
    o.firstPcr = kPcrWrap - 6 * kSecond;
    int pcrs = 0;
    auto few = [&](bool pcr, bool pts) {
        return test::makeStream(o, [&, pcr, pts](std::uint64_t, std::uint8_t *p) {
            if (pcr && packetHasPcr(p) && pcrs++ % 5) {
                if (packetHasPayload(p))
                    removePcr(p);
                else
                    makeNullPacket(p);
            }
            const int off = packetPayloadOffset(p);
            if (pts && packetUnitStart(p) && off + 19 < 188 && (packetPid(p) == 0x100 ? !packetRandomAccess(p) : packetPid(p) == 0x101)) {
                p[off + 7] &= 0x3F; // the stamps become stuffing
                std::memset(p + off + 9, 0xFF, p[off + 8]);
            }
            return true;
        });
    };
    const Demuxed source = test::demux(test::makeStream(o));
    for (int kind = 1; kind < 4; ++kind) {
        PART(kind == 1 ? "few PCRs" : kind == 2 ? "few PTS" : "few PCRs and PTS");
        const Bytes s = few(kind & 1, kind & 2);
        const test::Verdict v = test::checkStandard(s);
        CHECK(!(kind & 1) == !v.has("100 ms") && !(kind & 2) == !v.has("PTS"));
        FileIndexPtr f = scan("few" + std::to_string(kind) + ".ts", s);
        conforms(render(single({clipOf(f)})));
        conforms(render(single({clipOf(f, 2.5, 4.5, true), clipOf(f, 7, 9)})));
        for (const FileSourceOptions &options : {keeping(RateMode::Source), keeping(RateMode::Source, 0, 2), keeping(RateMode::Constant, 2'500'000), keeping(RateMode::Variable)}) {
            const Bytes out = play({f}, options);
            conforms(out);
            const Demuxed d = test::demux(out);
            checkClean(d);
            CHECK(options.loops > 1 || sameElements(source, d));
            if (options.rate == RateMode::Source) // still at the rate of the file
                checkPcrs(d, 0x100, 2e6, 0.101);
        }
        // Without room for more packets the constant rate cannot stay
        Bytes tight;
        for (std::size_t i = 0; i < s.size(); i += 188)
            if (packetPid(s.data() + i) != kNullPid)
                tight.insert(tight.end(), s.begin() + static_cast<std::ptrdiff_t>(i), s.begin() + static_cast<std::ptrdiff_t>(i) + 188);
        f = scan("tight.ts", tight);
        const Bytes out = play({f});
        test::Rules rules;
        rules.buffers = false; // the rate of this file is anything
        conforms(out, rules);
        CHECK(sameElements(source, test::demux(out)));
    }
    PART("each clip begins with a PTS");
    const Bytes unmarked = test::makeStream(o, [](std::uint64_t, std::uint8_t *p) { // it is missing just where decoding starts
        const int off = packetPayloadOffset(p);
        if (packetPid(p) == 0x100 && packetUnitStart(p) && packetRandomAccess(p) && off + 19 < 188) {
            p[off + 7] &= 0x3F;
            std::memset(p + off + 9, 0xFF, p[off + 8]);
        }
        return true;
    });
    FileIndexPtr k = scan("keys.ts", unmarked);
    CHECK(k->programs[0].streams[0].stamps.inserted <= 1);
    const Bytes joined = render(single({clipOf(k, 3, 5), clipOf(k, 8, 10)}));
    conforms(joined);
    const Demuxed e = test::demux(joined);
    CHECK(e.pes.at(0x100).size() == 100 && e.pes.at(0x100)[0].pts >= 0 && e.pes.at(0x100)[50].pts >= 0);
    PART("as it is, if that is wanted");
    RecoveryOptions never;
    never.insert = InsertStamps::Never;
    FileIndexPtr f = scan("never.ts", few(false, true), never);
    CHECK(test::checkStandard(play({f})).has("PTS") && test::checkStandard(render(single({clipOf(f)}))).has("PTS"));
}

// Pictures in several PES packets, of which only the first has stamps
static void testParts()
{
    StreamOptions o;
    o.frames = 250;
    const Bytes whole = test::makeStream(o);
    o.pesPerPicture = 5;
    const Bytes s = test::makeStream(o);
    auto elements = [](const Demuxed &d) {
        Bytes all;
        for (const test::Pes &p : d.pes.at(0x100))
            all.insert(all.end(), p.data.begin(), p.data.end());
        return all;
    };
    auto stamps = [](const Demuxed &d) {
        std::vector<std::pair<std::int64_t, std::int64_t>> all;
        for (const test::Pes &p : d.pes.at(0x100))
            if (p.pts >= 0)
                all.push_back({p.pts, p.dts});
        return all;
    };
    const Demuxed source = test::demux(s);
    PART("they are one picture");
    conforms(s);
    CHECK(source.pes.at(0x100).size() == 1250 && elements(source) == elements(test::demux(whole)));
    FileIndexPtr f = scan("parts.ts", s);
    const StreamInfo &v = f->programs[0].streams[0];
    CHECK(v.units.size() == 250 && v.stamps.missing == 0 && v.stamps.repaired == 0 && std::abs(toSeconds(f->programs[0].duration) - 10) < 0.05);
    TsReader reader;
    std::string error;
    Bytes pes;
    CHECK(reader.open(f->path, error) && readPes(reader, v, v.units[25], pes) && pes.size() == v.units[25].headerSize + 22000u);
    PART("and stay together");
    for (const Bytes &out : {render(single({clipOf(f)})), play({f}), play({f}, keeping(RateMode::Constant, 2'500'000)), play({f}, keeping(RateMode::Variable))}) {
        conforms(out);
        const Demuxed d = test::demux(out);
        checkClean(d);
        CHECK(elements(d) == elements(source) && stamps(d).size() == 250);
        for (std::size_t i = 1; i < stamps(d).size(); i += 50)
            CHECK(std::abs(wrapDiff(stamps(d)[i].second, stamps(d)[0].second, kPtsWrap) - 3600 * static_cast<std::int64_t>(i)) <= 1);
    }
    Demuxed d = test::demux(render(single({clipOf(f, 2, 4), clipOf(f, 6, 8)})));
    checkClean(d);
    CHECK(d.pes[0x100].size() == 500 && stamps(d).size() == 100);
}

// A stream that needs less than its clock does
static void testSlow()
{
    PART("very low rates come to an end");
    StreamOptions o;
    o.frames = 100;
    o.audioPid = 0;
    const Bytes all = test::makeStream(o);
    // Only what begins a picture: 25 packets a second
    Bytes s;
    for (std::size_t i = 0; i < all.size(); i += 188)
        if (const auto *p = all.data() + i; packetPid(p) != kNullPid && (packetPid(p) != 0x100 || packetUnitStart(p) || packetHasPcr(p)))
            s.insert(s.end(), p, p + 188);
    int cc = 15;
    for (std::size_t i = 0; i < s.size(); i += 188)
        if (auto *p = s.data() + i; packetPid(p) == 0x100) {
            cc = (cc + packetHasPayload(p)) & 15;
            setPacketCc(p, cc);
        }
    FileIndexPtr f = scan("slow.ts", s);
    auto limited = [](PacketSource &source) { // must not go on forever
        std::uint64_t n = 0;
        TimedPacket p;
        Bytes out;
        while (n++ < 200'000 && source.next(p))
            out.insert(out.end(), p.data.begin(), p.data.end());
        CHECK(n < 200'000 && source.error().empty());
        return out;
    };
    test::Rules rules;
    rules.buffers = false;
    for (std::int64_t rate : {0, 90'000, 120'000, 300'000}) {
        auto source = openFiles({f}, keeping(RateMode::Constant, rate));
        if (!source->error().empty()) {
            CHECK(rate && rate < 300'000 && source->error().find("too low") != std::string::npos);
            continue;
        }
        const Bytes out = limited(*source);
        conforms(out, rules);
        EQUAL(test::demux(out).pes.at(0x100).size(), 100);
    }
    for (std::int64_t rate : {0, 20'000, 40'000, 60'000, 100'000}) {
        Timeline t = single({clipOf(f)});
        t.mux.bitrate = rate;
        std::string error;
        TimelinePlanPtr plan = planTimeline(t, false, error);
        CHECK(plan || (rate && rate < 100'000 && error.find("too low") != std::string::npos));
        if (plan)
            EQUAL(test::demux(limited(*openTimeline(plan))).pes.at(0x100).size(), 100);
    }
}

// Packets that are missing, and the stream says so; packets that are there twice
static void testGaps()
{
    StreamOptions o;
    o.frames = 250;
    PART("a gap that is announced");
    int state = 0;
    const Bytes s = test::makeStream(o, [&](std::uint64_t n, std::uint8_t *p) {
        if (packetPid(p) == 0x100 && packetHasPayload(p) && n > 5000 && state < 3) { // three packets are lost...
            ++state;
            makeNullPacket(p);
        } else if (state == 3 && packetPid(p) == 0x100 && packetHasPayload(p) && packetHasPcr(p)) { // ...and later one with a PCR says so
            setPacketDiscontinuity(p, true);
            state = 4;
        } else if (state == 3 && packetPid(p) == 0x100 && packetHasPayload(p)) {
            makeNullPacket(p);
        }
        return true;
    });
    CHECK(state == 4);
    test::Rules rules;
    rules.buffers = false;
    conforms(s, rules);
    FileIndexPtr f = scan("gap.ts", s);
    for (const FileSourceOptions &options : {keeping(RateMode::Source, 0, 2), keeping(RateMode::Constant, 2'500'000, 2), keeping(RateMode::Variable, 0, 2)})
        conforms(play({f}, options), rules);
    conforms(render(single({clipOf(f)})), rules);

    PART("a clock that jumps goes on evenly");
    StreamOptions later = o;
    later.firstPcr = 77 * kSecond;
    Bytes both = test::makeStream(o), more = test::makeStream(later);
    bool first = true;
    for (std::size_t i = 0; i < more.size() && first; i += 188)
        if (packetHasPcr(more.data() + i)) {
            setPacketDiscontinuity(more.data() + i, true);
            first = false;
        }
    both.insert(both.end(), more.begin(), more.end());
    f = scan("jumps.ts", both);
    const Bytes out = play({f});
    CHECK(test::checkStandard(out, rules).clockJumps == 0);
    for (std::size_t i = 0; i < out.size(); i += 188)
        if (packetDiscontinuity(out.data() + i)) {
            CHECK(!"nothing to announce");
            break;
        }

    PART("packets that are sent twice");
    const Bytes plain = test::makeStream(o);
    Bytes twice;
    int starts = 0;
    for (std::size_t i = 0; i < plain.size(); i += 188) {
        const auto *p = plain.data() + i;
        const bool again = (packetPid(p) == 0x100 || packetPid(p) == 0x101) && packetHasPayload(p) && !packetHasPcr(p) && (packetUnitStart(p) ? ++starts % 3 == 0 : i % 11 == 0);
        for (int k = 0; k < (again ? 2 : 1); ++k)
            twice.insert(twice.end(), p, p + 188);
    }
    rules.intervals = false;
    f = scan("twice.ts", twice);
    EQUAL(f->programs[0].streams[0].ccErrors, 0);
    CHECK(test::checkStandard(twice, rules).has("repeated") == false);
    FileSourceOptions options;
    options.startPcr = 1000 * kSecond;
    CHECK(test::checkStandard(play({f}, options), rules).has("repeated") == false);
    CHECK(sameElements(test::demux(plain), test::demux(render(single({clipOf(f)})))));
}

// splice_countdown leads to the place that it means, or is not there
static void testSplicePoint()
{
    StreamOptions o;
    o.frames = 300;
    o.splicePicture = 150;
    const Bytes s = test::makeStream(o);
    PART("in the source");
    EQUAL(conforms(s).countdowns, 6);
    FileIndexPtr f = scan("point.ts", s);
    auto counts = [](const Bytes &out, int line) {
        return conforms(out, {}, line).countdowns;
    };
    auto nextDts = [](const Bytes &out) { // each DTS_next_AU is the DTS of the picture at the splicing point
        const Demuxed d = test::demux(out);
        checkClean(d);
        bool good = true;
        for (const test::Pes &p : d.pes.at(0x100))
            for (const test::Pes &q : d.pes.at(0x100))
                if (p.nextDts >= 0 && q.numbers.at(0) == 150)
                    good = good && std::abs(wrapDiff(p.nextDts, q.dts, kPtsWrap)) <= 1;
        return good;
    };
    PART("kept where it is complete");
    Timeline t = single({clipOf(f, 2, 9)});
    t.mux.startPcr = 300 * kSecond;
    Bytes out = render(t);
    EQUAL(counts(out, __LINE__), 6);
    CHECK(nextDts(out));
    out = render(single({clipOf(f, 0, 6)})); // ends there
    EQUAL(counts(out, __LINE__), 4);
    out = render(single({clipOf(f, 0, 6), clipOf(f, 2, 4)}));
    EQUAL(counts(out, __LINE__), 4);
    out = render(single({clipOf(f, 6, 9)})); // begins there
    EQUAL(counts(out, __LINE__), 2);
    PART("dropped where the way to it is cut");
    out = render(single({clipOf(f, 1, 5.92, true), clipOf(f, 8, 10)}));
    EQUAL(counts(out, __LINE__), 0);
    CHECK(nextDts(out));
    PART("dropped where packets are added");
    RecoveryOptions always;
    always.insert = InsertStamps::Always;
    int pictures = 0;
    f = scan("point2.ts", test::makeStream(o, [&](std::uint64_t, std::uint8_t *p) {
        const int off = packetPayloadOffset(p);
        if (packetPid(p) == 0x100 && packetUnitStart(p) && ++pictures == 149) {
            p[off + 7] &= 0x3F;
            std::memset(p + off + 9, 0xFF, p[off + 8]);
        }
        return true;
    }), always);
    CHECK(f->programs[0].streams[0].stamps.inserted == 1);
    // Before the picture that has been changed, and in it; what comes after the point stays
    out = render(single({clipOf(f)}));
    CHECK(nextDts(out) && counts(out, __LINE__) == 3);
    out = play({f});
    CHECK(nextDts(out) && counts(out, __LINE__) == 3);
    out = play({f}, keeping(RateMode::Constant, 3'000'000, 2));
    CHECK(counts(out, __LINE__) == 6);
}

int main(int argc, char **argv)
{
    const std::map<std::string, void (*)()> groups{
        {"packets", testPackets}, {"reader", testReader}, {"formats", testFormats}, {"scan", testScan}, {"clocks", testClocks}, {"codecs", testCodecs}, {"layers", testLayers}, {"clock", testClock}, {"recovery", testRecovery}, {"cut", testCut},
        {"join", testJoin}, {"merge", testMerge}, {"splice", testSplice}, {"passthrough", testPassThrough}, {"rate", testRate}, {"channels", testChannels}, {"vbr", testVbr}, {"control", testControl},
        {"standard", testStandard}, {"tables", testTables}, {"encrypted", testEncrypted}, {"intervals", testIntervals}, {"parts", testParts}, {"slow", testSlow}, {"gaps", testGaps}, {"splicepoint", testSplicePoint}};
    int count = 0;
    for (const auto &g : groups) {
        if (argc > 1 && std::find_if(argv + 1, argv + argc, [&](const char *a) { return g.first == a; }) == argv + argc)
            continue;
        const int before = g_failures;
        g.second();
        std::printf("%-12s %s\n", g.first.c_str(), g_failures == before ? "ok" : "FAILED");
        std::fflush(stdout);
        ++count;
    }
    std::error_code ec;
    std::filesystem::remove_all(test::scratch(""), ec);
    return g_failures || !count ? 1 : 0;
}
