// The functions of tscore on the command line, for scripts and for checking results.
#include "tscore/FileSource.h"
#include "tscore/Sender.h"
#include "tscore/Timeline.h"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace tse;

namespace {

std::atomic<bool> g_stop{false};
void onSignal(int) { g_stop = true; }

const char *const kUsage =
    "tstool info FILE [--units]                        what is in the file and how good its clocks are\n"
    "tstool cut IN OUT [--in T] [--out T] [--exact]    cut a part out (starts at a key frame)\n"
    "tstool join OUT FILE FILE...                      one after the other, without a jump\n"
    "tstool merge OUT FILE FILE...                     side by side, as programs of one stream\n"
    "tstool restamp IN OUT [--start T] [--loops N]     new PCR, PTS and DTS; everything else stays\n"
    "tstool send rtp://HOST:PORT FILE...               also udp://; stops with Ctrl+C\n"
    "\n"
    "Options for all of them:\n"
    "  --clock auto|points|linear|stamps  how the clock is recovered\n"
    "  --insert auto|always|never         add missing PTS and DTS\n"
    "Rate of the output, for all but info:\n"
    "  --cbr  --vbr      constant with null packets, or variable without them. Without one of them,\n"
    "                    cut, join, merge and send --remux make CBR; restamp and send keep the rate\n"
    "  --bitrate BITS    of CBR, or the peak of VBR; else it is found automatically\n"
    "Packets in the file that is written, for cut, join, merge and restamp:\n"
    "  --packets N       188; 192: M2TS; 204: with the parity of DVB; 208: with the one of ATSC\n"
    "Options for cut, join, merge and send --remux:\n"
    "  --pcr-interval MS  --start T  --program N\n"
    "Options for send:\n"
    "  --loop  --original  --remux  --ttl N  --interface ADDRESS  --seconds N\n"
    "T is in seconds or as [HH:]MM:SS.mmm\n";

struct Arguments
{
    std::vector<std::string> files;
    RecoveryOptions recovery;
    MuxSettings mux;
    Ticks in = 0, out = kNoTime;
    std::int64_t start = -1;
    int program = -1, loops = 1, ttl = 16, packets = 188;
    double seconds = 0;
    bool exact = false, units = false, original = false, remux = false;
    RateMode rate = RateMode::Source;
    std::string interfaceAddress;
};

bool parse(const std::vector<std::string> &args, Arguments &a, std::string &error)
{
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string &s = args[i];
        if (s.compare(0, 2, "--") != 0) {
            a.files.push_back(s);
            continue;
        }
        if (s == "--exact") a.exact = true;
        else if (s == "--units") a.units = true;
        else if (s == "--original") a.original = true;
        else if (s == "--remux") a.remux = true;
        else if (s == "--loop") a.loops = 0;
        else if (s == "--cbr") a.rate = RateMode::Constant;
        else if (s == "--vbr") a.rate = RateMode::Variable;
        else {
            if (i + 1 >= args.size()) {
                error = s + " needs a value, or is not known";
                return false;
            }
            const std::string v = args[++i];
            Ticks t = 0;
            if ((s == "--in" || s == "--out" || s == "--start") && !parseTime(v, t)) {
                error = v + " is not a time";
                return false;
            }
            if (s == "--in") a.in = t;
            else if (s == "--out") a.out = t;
            else if (s == "--start") a.start = a.mux.startPcr = t;
            else if (s == "--bitrate") a.mux.bitrate = std::atoll(v.c_str());
            else if (s == "--pcr-interval") a.mux.pcrInterval = std::atoi(v.c_str());
            else if (s == "--program") a.program = std::atoi(v.c_str());
            else if (s == "--loops") a.loops = std::atoi(v.c_str());
            else if (s == "--packets") a.packets = std::atoi(v.c_str());
            else if (s == "--ttl") a.ttl = std::atoi(v.c_str());
            else if (s == "--seconds") a.seconds = std::atof(v.c_str());
            else if (s == "--interface") a.interfaceAddress = v;
            else if (s == "--clock" && (v == "auto" || v == "points" || v == "linear" || v == "stamps"))
                a.recovery.clock = v == "points" ? ClockMode::PcrPoints : v == "linear" ? ClockMode::PcrLinear : v == "stamps" ? ClockMode::Stamps : ClockMode::Auto;
            else if (s == "--insert" && (v == "auto" || v == "always" || v == "never"))
                a.recovery.insert = v == "always" ? InsertStamps::Always : v == "never" ? InsertStamps::Never : InsertStamps::Auto;
            else {
                error = "Not known: " + s + " " + v;
                return false;
            }
        }
    }
    if (!packetSizeKnown(a.packets)) {
        error = "--packets can be 188, 192, 204 or 208";
        return false;
    }
    a.mux.constantRate = a.rate != RateMode::Variable;
    if (a.mux.bitrate > 0 && a.rate == RateMode::Source)
        a.rate = RateMode::Constant;
    return true;
}

FileIndexPtr load(const std::string &path, const Arguments &a)
{
    std::string error;
    FileIndexPtr f = scanFile(path, a.recovery, error, {}, &g_stop);
    if (!f)
        std::fprintf(stderr, "%s\n", error.empty() ? "Cancelled" : error.c_str());
    return f;
}

int info(const Arguments &a)
{
    FileIndexPtr f = load(a.files[0], a);
    if (!f)
        return 1;
    std::printf("%s\n  %llu bytes, %d byte packets, %llu packets, %s, %.3f Mbit/s\n", f->name().c_str(), static_cast<unsigned long long>(f->bytes),
                f->format.size, static_cast<unsigned long long>(f->packets), formatTime(f->duration).c_str(), f->bitrate / 1e6);
    if (f->format.inverted)
        std::printf("  as sent by DVB: inverted sync bytes%s\n", f->format.randomized ? ", energy dispersal (removed)" : "");
    if (f->format.parity)
        std::printf("  Reed-Solomon parity: %llu bytes repaired, %llu packets have too many errors\n", static_cast<unsigned long long>(f->repairedBytes),
                    static_cast<unsigned long long>(f->brokenPackets));
    if (f->nullPackets)
        std::printf("  %llu null packets, %.3f Mbit/s without them\n", static_cast<unsigned long long>(f->nullPackets), f->payloadRate() / 1e6);
    if (f->skippedBytes || f->errorPackets)
        std::printf("  %llu bytes without synchronisation, %llu packets marked as damaged\n", static_cast<unsigned long long>(f->skippedBytes),
                    static_cast<unsigned long long>(f->errorPackets));
    for (const ProgramInfo &p : f->programs) {
        const ClockReport &c = p.clockReport;
        static const char *const methods[] = {"none", "PCR", "PCR, line", "DTS/PTS"};
        std::printf("Program %d \"%s\", PMT %d, PCR %d, %s\n", p.number, p.name.c_str(), p.pmtPid, p.pcrPid, formatTime(p.duration).c_str());
        std::printf("  clock from %s: %llu PCRs every %.1f ms (%.1f..%.1f), %s, jitter %.3f us, %d jumps, %d outliers\n", methods[static_cast<int>(c.method)],
                    static_cast<unsigned long long>(c.count), toSeconds(c.averageInterval) * 1e3, toSeconds(c.minInterval) * 1e3,
                    toSeconds(c.maxInterval) * 1e3, c.constantRate ? "CBR" : c.method == ClockReport::Method::PcrPoints ? "VBR" : "rate from the stamps", toSeconds(c.jitter) * 1e6, c.discontinuities, c.outliers);
        for (const StreamInfo &s : p.streams) {
            std::uint64_t keys = 0, backward = 0;
            double gap = 0, least = 1e9, most = -1e9;
            for (std::size_t i = 0; i < s.units.size(); ++i) {
                const PesUnit &u = s.units[i];
                keys += u.randomAccess();
                if (u.dts == kNoTime)
                    continue;
                const double wait = toSeconds(u.dts - p.clock.at(u.lastPacket));
                least = std::min(least, wait);
                most = std::max(most, wait);
                if (i && s.units[i - 1].dts != kNoTime) {
                    backward += u.dts <= s.units[i - 1].dts;
                    gap = std::max(gap, std::abs(toSeconds(u.dts - s.units[i - 1].dts - s.durationOf(s.units[i - 1]))));
                }
            }
            std::printf("  PID %d %s, type 0x%02x, %.3f Mbit/s, %zu units, %llu key, CC errors %llu\n", s.pid, s.description().c_str(), s.type, s.bitrate / 1e6,
                        s.units.size(), static_cast<unsigned long long>(keys), static_cast<unsigned long long>(s.ccErrors));
            if (!s.units.empty() && least < 1e9)
                std::printf("    stamps: %llu missing, %llu repaired, %llu inserted, %llu rebased, %llu late, %llu backward; DTS gap up to %.1f ms, wait %.1f..%.1f ms\n",
                            static_cast<unsigned long long>(s.stamps.missing), static_cast<unsigned long long>(s.stamps.repaired),
                            static_cast<unsigned long long>(s.stamps.inserted), static_cast<unsigned long long>(s.stamps.rebased),
                            static_cast<unsigned long long>(s.stamps.late), static_cast<unsigned long long>(backward), gap * 1e3, least * 1e3, most * 1e3);
            if (a.units)
                for (const PesUnit &u : s.units)
                    std::printf("    %llu %c%c pts %s dts %s order %d flags %02x\n", static_cast<unsigned long long>(u.packet), u.type, u.randomAccess() ? '*' : ' ',
                                formatTime(u.pts == kNoTime ? kNoTime : u.pts - p.origin).c_str(), formatTime(u.dts == kNoTime ? kNoTime : u.dts - p.origin).c_str(), u.order, u.flags);
        }
    }
    for (const std::string &w : f->warnings)
        std::printf("Warning: %s\n", w.c_str());
    return 0;
}

int finish(PacketSource &source, const std::string &path, int packetSize)
{
    WriteResult r = writeFile(source, path, {}, &g_stop, packetSize);
    if (!r.ok) {
        std::fprintf(stderr, "%s\n", r.cancelled ? "Cancelled" : r.error.c_str());
        return 1;
    }
    std::printf("%s: %llu packets, %s, %llu late (up to %.1f ms)\n", path.c_str(), static_cast<unsigned long long>(r.packets), formatTime(r.duration).c_str(),
                static_cast<unsigned long long>(r.late), toSeconds(r.maxLate) * 1e3);
    return 0;
}

bool setProgram(const FileIndexPtr &f, const Arguments &a, Clip &clip)
{
    clip.file = f;
    for (std::size_t i = 0; i < f->programs.size(); ++i)
        if (a.program < 0 ? f->programs[i].reference >= 0 : f->programs[i].number == a.program) {
            clip.program = static_cast<int>(i);
            return true;
        }
    std::fprintf(stderr, "%s has no such program\n", f->name().c_str());
    return false;
}

TimelinePlanPtr plan(const Timeline &t, bool loop)
{
    std::string error;
    const auto begin = std::chrono::steady_clock::now();
    TimelinePlanPtr p = planTimeline(t, loop, error);
    if (!p) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return nullptr;
    }
    for (const std::string &w : p->warnings)
        std::printf("Warning: %s\n", w.c_str());
    std::printf("%s %.3f Mbit/s, %.0f ms delay added, planned in %.0f ms\n", p->mux.constantRate ? "CBR" : "VBR, at most", static_cast<double>(p->bitrate) / 1e6,
                toSeconds(p->delay) * 1e3, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count());
    return p;
}

std::unique_ptr<PacketSource> keepPackets(const std::vector<FileIndexPtr> &files, const Arguments &a)
{
    FileSourceOptions o;
    o.stamps = a.original ? StampMode::Original : StampMode::Continuous;
    o.loops = a.loops;
    o.startPcr = a.start;
    o.rate = a.rate;
    o.bitrate = a.mux.bitrate;
    auto source = openFiles(files, o);
    if (!source->error().empty()) {
        std::fprintf(stderr, "%s\n", source->error().c_str());
        return nullptr;
    }
    const OutputRate r = source->rate();
    std::printf("%s", r.constant ? "CBR" : "VBR");
    if (r.bitrate)
        std::printf("%s %.3f Mbit/s", r.constant ? "" : ", at most", static_cast<double>(r.bitrate) / 1e6);
    std::printf(o.rate == RateMode::Source ? ", as in the file\n" : ", %.0f ms delay added\n", toSeconds(r.delay) * 1e3);
    return source;
}

int edit(const std::string &command, const Arguments &a)
{
    Timeline t;
    t.mux = a.mux;
    std::string target;
    if (command == "cut") {
        FileIndexPtr f = load(a.files[0], a);
        Clip clip;
        if (!f || !setProgram(f, a, clip))
            return 1;
        clip.in = a.in;
        clip.out = a.out;
        clip.exactOut = a.exact;
        t.tracks.emplace_back();
        t.tracks[0].clips.push_back(clip);
        target = a.files[1];
    } else {
        target = a.files[0];
        for (std::size_t i = 1; i < a.files.size(); ++i) {
            FileIndexPtr f = load(a.files[i], a);
            Clip clip;
            if (!f || !setProgram(f, a, clip))
                return 1;
            clip.in = a.in;
            clip.out = a.out;
            clip.exactOut = a.exact;
            if (t.tracks.empty() || command == "merge")
                t.tracks.emplace_back();
            t.tracks.back().clips.push_back(clip);
        }
    }
    TimelinePlanPtr p = plan(t, a.loops != 1);
    if (!p)
        return 1;
    return finish(*openTimeline(p, std::max(a.loops, 1)), target, a.packets);
}

int send(const Arguments &a)
{
    const std::string &url = a.files[0];
    Destination d;
    std::size_t colon = url.rfind(':');
    if ((url.compare(0, 6, "rtp://") != 0 && url.compare(0, 6, "udp://") != 0) || colon < 6) {
        std::fprintf(stderr, "Where to? For example rtp://239.1.1.1:1234\n");
        return 2;
    }
    d.rtp = url[0] == 'r';
    d.host = url.substr(6, colon - 6);
    if (d.host.size() > 2 && d.host.front() == '[' && d.host.back() == ']')
        d.host = d.host.substr(1, d.host.size() - 2);
    d.port = std::atoi(url.c_str() + colon + 1);
    d.ttl = a.ttl;
    d.interfaceAddress = a.interfaceAddress;
    std::vector<FileIndexPtr> files;
    for (std::size_t i = 1; i < a.files.size(); ++i) {
        files.push_back(load(a.files[i], a));
        if (!files.back())
            return 1;
    }
    std::unique_ptr<PacketSource> source;
    if (a.remux) {
        Timeline t = timelineFromFile(files[0]);
        t.mux = a.mux;
        for (std::size_t i = 1; i < files.size(); ++i) {
            Timeline more = timelineFromFile(files[i]);
            for (std::size_t k = 0; k < more.tracks.size() && k < t.tracks.size(); ++k)
                t.tracks[k].clips.push_back(more.tracks[k].clips[0]);
        }
        TimelinePlanPtr p = plan(t, a.loops != 1);
        if (!p)
            return 1;
        source = openTimeline(p, a.loops);
    } else {
        source = keepPackets(files, a);
        if (!source)
            return 1;
    }
    Sender sender;
    std::string error;
    if (!sender.start(std::move(source), d, error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    const auto begin = std::chrono::steady_clock::now();
    int tick = 0;
    while (sender.running() && !g_stop) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (a.seconds > 0 && std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count() > a.seconds)
            break;
        if (++tick % 20 == 0) {
            SenderStats s = sender.stats();
            std::printf("%s  %.3f Mbit/s  %llu packets  delay %.0f us (max %.0f)  %s\n", formatTime(s.position).c_str(), s.bitrate / 1e6,
                        static_cast<unsigned long long>(s.packets), s.averageDelay, s.maxDelay, s.source.item.c_str());
            std::fflush(stdout);
        }
    }
    sender.stop();
    SenderStats s = sender.stats();
    std::printf("Sent %llu packets, %llu errors, %llu underruns, max delay %.0f us, %llu late\n", static_cast<unsigned long long>(s.packets),
                static_cast<unsigned long long>(s.errors), static_cast<unsigned long long>(s.underruns), s.maxDelay, static_cast<unsigned long long>(s.source.late));
    if (!s.message.empty())
        std::fprintf(stderr, "%s\n", s.message.c_str());
    return s.state == SenderStats::State::Failed ? 1 : 0;
}

int run(std::vector<std::string> args)
{
    Arguments a;
    std::string error;
    const std::string command = args.empty() ? "" : args[0];
    if (!args.empty())
        args.erase(args.begin());
    if (!parse(args, a, error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 2;
    }
    const std::size_t n = a.files.size();
    if (command == "info" && n == 1)
        return info(a);
    if ((command == "cut" && n == 2) || ((command == "join" || command == "merge") && n >= 2))
        return edit(command, a);
    if (command == "send" && n >= 2)
        return send(a);
    if (command == "restamp" && n == 2) {
        FileIndexPtr f = load(a.files[0], a);
        if (!f)
            return 1;
        a.loops = std::max(a.loops, 1);
        auto source = keepPackets({f}, a);
        return source ? finish(*source, a.files[1], a.packets) : 1;
    }
    std::fputs(kUsage, stderr);
    return 2;
}

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t **argv)
{
    SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        const int n = WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(static_cast<std::size_t>(std::max(n, 1)), '\0');
        WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, s.data(), n, nullptr, nullptr);
        s.resize(std::strlen(s.c_str()));
        args.push_back(s);
    }
#else
int main(int argc, char **argv)
{
    std::vector<std::string> args(argv + 1, argv + argc);
#endif
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    return run(std::move(args));
}
