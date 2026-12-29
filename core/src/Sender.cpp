#include "tscore/Sender.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <random>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmsystem.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#else
#include <arpa/inet.h>
#include <cerrno>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#endif

namespace tse {

namespace {

using Clock = std::chrono::steady_clock;
constexpr std::size_t kRing = 4096;
constexpr std::size_t kStart = 64; // datagrams in store before the first one is sent

#ifdef _WIN32
using Handle = SOCKET;
constexpr Handle kNoSocket = INVALID_SOCKET;
void closeSocket(Handle s) { closesocket(s); }
int lastError() { return WSAGetLastError(); }
std::string errorText(int code)
{
    char text[256] = {};
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, static_cast<DWORD>(code),
                             MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), text, sizeof text, nullptr);
    while (n && (text[n - 1] == '\n' || text[n - 1] == '\r' || text[n - 1] == '.'))
        text[--n] = 0;
    return n ? std::string(text) : "error " + std::to_string(code);
}
void startNetwork()
{
    static const bool once = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    (void)once;
}
#else
using Handle = int;
constexpr Handle kNoSocket = -1;
void closeSocket(Handle s) { ::close(s); }
int lastError() { return errno; }
std::string errorText(int code) { return std::strerror(code); }
void startNetwork() {}
#endif

template <typename T>
bool setOption(Handle s, int level, int name, const T &value)
{
    return setsockopt(s, level, name, reinterpret_cast<const char *>(&value), sizeof value) == 0;
}

struct Address
{
    sockaddr_storage data{};
    socklen_t size = 0;
    int family() const { return data.ss_family; }
    bool multicast() const
    {
        if (family() == AF_INET)
            return (ntohl(reinterpret_cast<const sockaddr_in *>(&data)->sin_addr.s_addr) >> 28) == 14;
        return family() == AF_INET6 && reinterpret_cast<const sockaddr_in6 *>(&data)->sin6_addr.s6_addr[0] == 0xFF;
    }
    bool broadcast() const
    {
        return family() == AF_INET && reinterpret_cast<const sockaddr_in *>(&data)->sin_addr.s_addr == INADDR_BROADCAST;
    }
};

bool resolve(const std::string &host, int port, int family, bool numeric, Address &out)
{
    startNetwork();
    addrinfo hints{}, *list = nullptr;
    hints.ai_family = family;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = numeric ? AI_NUMERICHOST : 0;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &list) != 0 || !list)
        return false;
    std::memcpy(&out.data, list->ai_addr, list->ai_addrlen);
    out.size = static_cast<socklen_t>(list->ai_addrlen);
    freeaddrinfo(list);
    return true;
}

} // namespace

std::string checkDestination(const Destination &d)
{
    if (d.host.empty())
        return "The address is missing";
    if (d.port < 1 || d.port > 65535)
        return "The port has to be between 1 and 65535";
    if (d.packetsPerDatagram < 1 || d.packetsPerDatagram > 7)
        return "A datagram has room for 1 to 7 packets";
    return {};
}

class Sender::Socket
{
public:
    ~Socket()
    {
        if (m_socket != kNoSocket)
            closeSocket(m_socket);
    }

    bool open(const Destination &d, std::string &error)
    {
        if (!(error = checkDestination(d)).empty())
            return false;
        if (!resolve(d.host, d.port, AF_UNSPEC, false, m_to)) {
            error = "Unknown address: " + d.host;
            return false;
        }
        m_socket = ::socket(m_to.family(), SOCK_DGRAM, IPPROTO_UDP);
        if (m_socket == kNoSocket) {
            error = "Cannot open a socket: " + errorText(lastError());
            return false;
        }
        const int one = 1, buffer = 2 * 1024 * 1024;
        setOption(m_socket, SOL_SOCKET, SO_SNDBUF, buffer);
        if (m_to.family() == AF_INET)
            setOption(m_socket, SOL_SOCKET, SO_BROADCAST, one); // also for the broadcast address of a subnet
        const bool v6 = m_to.family() == AF_INET6;
        const int ttl = std::clamp(d.ttl, 1, 255), tos = (d.dscp & 63) << 2, loop = d.multicastLoop ? 1 : 0;
        bool ok = true;
        if (m_to.multicast()) {
            ok = v6 ? setOption(m_socket, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, ttl) : setOption(m_socket, IPPROTO_IP, IP_MULTICAST_TTL, ttl);
            v6 ? setOption(m_socket, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, loop) : setOption(m_socket, IPPROTO_IP, IP_MULTICAST_LOOP, loop);
        } else {
            ok = v6 ? setOption(m_socket, IPPROTO_IPV6, IPV6_UNICAST_HOPS, ttl) : setOption(m_socket, IPPROTO_IP, IP_TTL, ttl);
        }
        if (!ok) {
            error = "Cannot set the TTL: " + errorText(lastError());
            return false;
        }
        if (tos) { // Windows only accepts this and leaves the packets as they are unless a policy allows it
#ifdef IPV6_TCLASS
            v6 ? setOption(m_socket, IPPROTO_IPV6, IPV6_TCLASS, tos) : setOption(m_socket, IPPROTO_IP, IP_TOS, tos);
#else
            setOption(m_socket, IPPROTO_IP, IP_TOS, tos);
#endif
        }
        if (!d.interfaceAddress.empty()) {
            Address from;
            if (!resolve(d.interfaceAddress, 0, m_to.family(), true, from)) {
                error = d.interfaceAddress + " is not a local address of the kind that " + d.host + " needs";
                return false;
            }
            if (bind(m_socket, reinterpret_cast<const sockaddr *>(&from.data), from.size) != 0) {
                error = "Cannot send from " + d.interfaceAddress + ": " + errorText(lastError());
                return false;
            }
            if (m_to.multicast()) {
                if (v6) {
                    const auto scope = reinterpret_cast<const sockaddr_in6 *>(&from.data)->sin6_scope_id;
                    ok = !scope || setOption(m_socket, IPPROTO_IPV6, IPV6_MULTICAST_IF, scope);
                } else {
                    ok = setOption(m_socket, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const sockaddr_in *>(&from.data)->sin_addr);
                }
                if (!ok) {
                    error = "Cannot send multicast from " + d.interfaceAddress + ": " + errorText(lastError());
                    return false;
                }
            }
        }
        return true;
    }

    // 0 or the error code
    int send(const std::uint8_t *data, std::size_t size)
    {
        auto n = sendto(m_socket, reinterpret_cast<const char *>(data), static_cast<int>(size), 0, reinterpret_cast<const sockaddr *>(&m_to.data), m_to.size);
        return n == static_cast<decltype(n)>(size) ? 0 : lastError();
    }

private:
    Handle m_socket = kNoSocket;
    Address m_to;
};

// Sleeps to a point in time with an accuracy of well below a millisecond
class Sender::Timer
{
public:
#ifdef _WIN32
    Timer()
    {
        timeBeginPeriod(1);
        m_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!m_timer) // before Windows 10 1803
            m_timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    }
    ~Timer()
    {
        if (m_timer)
            CloseHandle(m_timer);
        timeEndPeriod(1);
    }
    void sleepUntil(Clock::time_point t)
    {
        const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(t - Clock::now()).count() / 100;
        if (left <= 0)
            return;
        LARGE_INTEGER due;
        due.QuadPart = -left;
        if (m_timer && SetWaitableTimer(m_timer, &due, 0, nullptr, nullptr, FALSE))
            WaitForSingleObject(m_timer, INFINITE);
        else
            Sleep(static_cast<DWORD>(left / 10000));
    }

private:
    HANDLE m_timer = nullptr;
#else
    void sleepUntil(Clock::time_point t)
    {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
        timespec at{};
        at.tv_sec = static_cast<time_t>(ns / 1'000'000'000);
        at.tv_nsec = static_cast<long>(ns % 1'000'000'000);
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, nullptr) == EINTR) {
        }
    }
#endif
};

Sender::Sender() = default;
Sender::~Sender() { stop(); }

bool Sender::start(std::unique_ptr<PacketSource> source, const Destination &destination, std::string &error)
{
    stop();
    if (!source || !source->error().empty()) {
        error = source ? source->error() : "Nothing to send";
        return false;
    }
    auto socket = std::make_unique<Socket>();
    if (!socket->open(destination, error))
        return false;
    m_source = std::move(source);
    m_socket = std::move(socket);
    m_destination = destination;
    m_ring.resize(kRing);
    m_head = m_count = 0;
    m_sourceEnded = false;
    m_statuses.clear();
    m_stop = false;
    m_paused = false;
    {
        std::lock_guard lock(m_statsMutex);
        m_stats = SenderStats{};
        m_stats.state = SenderStats::State::Running;
    }
    m_running = true;
    m_producer = std::thread([this] { produce(); });
    m_consumer = std::thread([this] { consume(); });
    return true;
}

void Sender::stop()
{
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
    }
    m_space.notify_all();
    m_data.notify_all();
    if (m_producer.joinable())
        m_producer.join();
    if (m_consumer.joinable())
        m_consumer.join();
    m_source.reset();
    m_socket.reset();
    m_running = false;
    std::lock_guard lock(m_statsMutex);
    if (m_stats.state == SenderStats::State::Running || m_stats.state == SenderStats::State::Paused)
        m_stats.state = SenderStats::State::Idle;
    m_stats.bitrate = 0;
}

void Sender::setPaused(bool paused)
{
    m_paused = paused;
    std::lock_guard lock(m_statsMutex);
    if (m_stats.state == SenderStats::State::Running || m_stats.state == SenderStats::State::Paused)
        m_stats.state = paused ? SenderStats::State::Paused : SenderStats::State::Running;
}

SenderStats Sender::stats() const
{
    std::lock_guard lock(m_statsMutex);
    return m_stats;
}

// Reads ahead, so that a slow disk does not disturb the timing
void Sender::produce()
{
    std::random_device random;
    const std::uint32_t ssrc = random(), stampBase = random();
    std::uint16_t sequence = static_cast<std::uint16_t>(random());
    const std::size_t header = m_destination.rtp ? 12 : 0;
    const std::size_t full = header + static_cast<std::size_t>(m_destination.packetsPerDatagram) * kPacketSize;
    // With a variable rate a packet can come long after the one before. A datagram that waits for it
    // would bring it too early, and its PCR with it.
    const Ticks longest = m_source->rate().constant ? INT64_MAX : 10 * kMillisecond;
    Datagram d;
    TimedPacket packet;
    int counter = 0;
    bool more = m_source->next(packet);
    while (more && !m_stop) {
        d.size = header;
        d.time = packet.time;
        do {
            std::memcpy(d.data + d.size, packet.data.data(), kPacketSize);
            d.size += kPacketSize;
            more = m_source->next(packet);
        } while (more && d.size < full && packet.time - d.time <= longest);
        if (header) {
            const std::uint32_t stamp = stampBase + static_cast<std::uint32_t>(d.time / 300);
            d.data[0] = 0x80;
            d.data[1] = 33; // MP2T
            d.data[2] = static_cast<std::uint8_t>(sequence >> 8);
            d.data[3] = static_cast<std::uint8_t>(sequence);
            for (int i = 0; i < 4; ++i) {
                d.data[4 + i] = static_cast<std::uint8_t>(stamp >> (24 - 8 * i));
                d.data[8 + i] = static_cast<std::uint8_t>(ssrc >> (24 - 8 * i));
            }
            ++sequence;
        }
        std::unique_lock lock(m_mutex);
        if (counter++ % 32 == 0)
            m_statuses.emplace_back(d.time, m_source->status());
        if (m_count == kRing)
            m_space.wait(lock, [&] { return m_count <= kRing / 2 || m_stop; });
        if (m_stop)
            return;
        m_ring[(m_head + m_count) % kRing] = d;
        if (++m_count == 1 || m_count == kStart)
            m_data.notify_one();
    }
    {
        std::lock_guard lock(m_mutex);
        m_statuses.emplace_back(d.time, m_source->status());
    }
    {
        std::lock_guard lock(m_statsMutex);
        if (!m_source->error().empty()) {
            m_stats.message = m_source->error();
            m_stats.state = SenderStats::State::Failed;
        }
    }
    std::lock_guard lock(m_mutex);
    m_sourceEnded = true;
    m_data.notify_one();
}

void Sender::consume()
{
    using namespace std::chrono;
    Timer timer;
    Datagram d;
    Clock::time_point start{}, windowStart = Clock::now();
    bool started = false;
    std::uint64_t packets = 0, datagrams = 0, errors = 0, underruns = 0, windowPackets = 0, windowCount = 0;
    double windowDelay = 0, maxDelay = 0;
    int lastErrorCode = 0;
    SourceStatus source;
    const std::size_t header = m_destination.rtp ? 12 : 0;
    const auto at = [&](Ticks t) { return start + nanoseconds(t / 27 * 1000 + t % 27 * 1000 / 27); };
    const auto publish = [&](Clock::time_point now) {
        const double seconds = duration<double>(now - windowStart).count();
        std::lock_guard lock(m_statsMutex);
        m_stats.packets = packets;
        m_stats.datagrams = datagrams;
        m_stats.errors = errors;
        m_stats.underruns = underruns;
        m_stats.position = d.time;
        m_stats.maxDelay = maxDelay;
        m_stats.source = source;
        if (seconds >= 1) {
            m_stats.bitrate = static_cast<double>(windowPackets) * kPacketBits / seconds;
            m_stats.averageDelay = windowCount ? windowDelay / static_cast<double>(windowCount) : 0;
            windowStart = now;
            windowPackets = windowCount = 0;
            windowDelay = 0;
        }
        if (lastErrorCode)
            m_stats.message = "Sending failed: " + errorText(lastErrorCode);
    };
    Clock::time_point published = windowStart;

    while (true) {
        {
            std::unique_lock lock(m_mutex);
            if (m_count == 0 && started && !m_sourceEnded)
                ++underruns;
            m_data.wait(lock, [&] { return m_count >= (started ? 1 : kStart) || m_sourceEnded || m_stop; });
            if (m_stop || m_count == 0)
                break;
            const Datagram &front = m_ring[m_head];
            d.time = front.time;
            d.size = front.size;
            std::memcpy(d.data, front.data, front.size);
            m_head = (m_head + 1) % kRing;
            while (!m_statuses.empty() && m_statuses.front().first <= d.time) {
                source = std::move(m_statuses.front().second);
                m_statuses.pop_front();
            }
            if (--m_count == kRing / 2) // wakes the reader seldom, for many packets at once
                m_space.notify_one();
        }
        if (m_paused) {
            const auto from = Clock::now();
            while (m_paused && !m_stop)
                std::this_thread::sleep_for(milliseconds(20));
            start += Clock::now() - from;
            windowStart = Clock::now();
            windowPackets = windowCount = 0;
            windowDelay = 0;
        }
        if (!started) {
            started = true;
            start = Clock::now() + milliseconds(5) - (at(d.time) - start);
        }
        auto due = at(d.time);
        auto now = Clock::now();
        if (now - due > milliseconds(500)) { // go on from here instead of sending everything at once
            start += now - due;
            due = now;
            ++underruns;
        }
        while (due - now > microseconds(30) && !m_stop) {
            timer.sleepUntil(std::min(due, now + milliseconds(100)));
            now = Clock::now();
        }
        if (m_stop)
            break;
        const double delay = std::max(0.0, duration<double, std::micro>(now - due).count());
        const int code = m_socket->send(d.data, d.size);
        if (code) {
            ++errors;
            lastErrorCode = code;
        } else {
            lastErrorCode = 0;
        }
        const std::uint64_t n = (d.size - header) / kPacketSize;
        packets += n;
        windowPackets += n;
        ++datagrams;
        ++windowCount;
        windowDelay += delay;
        maxDelay = std::max(maxDelay, delay);
        if (now - published > milliseconds(200)) {
            published = now;
            publish(now);
        }
    }
    publish(Clock::now());
    if (!m_stop) {
        std::lock_guard lock(m_statsMutex);
        if (m_stats.state != SenderStats::State::Failed)
            m_stats.state = SenderStats::State::Finished;
        m_stats.bitrate = 0;
    }
    m_running = false;
}

} // namespace tse
