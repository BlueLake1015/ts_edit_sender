// Sends a transport stream over UDP or RTP (RFC 2250) in real time. One object per channel;
// any number of them can run side by side.
#pragma once

#include "tscore/PacketSource.h"

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace tse {

struct Destination
{
    std::string host = "239.1.1.1";
    int port = 1234;
    bool rtp = true;
    std::string interfaceAddress; // local address to send from, empty: as the system decides
    int ttl = 16;
    int dscp = 0;
    int packetsPerDatagram = 7;
    bool multicastLoop = true;    // receivers on this computer get it as well
};

// Empty when the destination is usable, else what is wrong with it
std::string checkDestination(const Destination &destination);

struct SenderStats
{
    enum class State { Idle, Running, Paused, Finished, Failed };
    State state = State::Idle;
    Ticks position = 0;            // sent so far, in time of the stream
    double bitrate = 0;            // of the transport stream during the last second
    std::uint64_t packets = 0;
    std::uint64_t datagrams = 0;
    std::uint64_t errors = 0;      // datagrams that the system did not take
    std::uint64_t underruns = 0;   // the source was too slow or the computer slept
    double averageDelay = 0;       // µs behind the exact time, during the last second
    double maxDelay = 0;           // µs, since the start
    SourceStatus source;
    std::string message;           // of the last error
};

class Sender
{
public:
    Sender();
    ~Sender();
    Sender(const Sender &) = delete;
    Sender &operator=(const Sender &) = delete;

    bool start(std::unique_ptr<PacketSource> source, const Destination &destination, std::string &error);
    void stop();
    void setPaused(bool paused);
    bool running() const { return m_running.load(); } // false after the end as well
    SenderStats stats() const;

private:
    struct Datagram
    {
        Ticks time = 0;
        std::size_t size = 0;
        std::uint8_t data[12 + 7 * 188];
    };
    class Socket;
    class Timer;

    void produce();
    void consume();

    std::unique_ptr<PacketSource> m_source;
    std::unique_ptr<Socket> m_socket;
    Destination m_destination;
    std::thread m_producer, m_consumer;

    std::vector<Datagram> m_ring;
    std::size_t m_head = 0, m_count = 0; // guarded by m_mutex
    bool m_sourceEnded = false;
    std::deque<std::pair<Ticks, SourceStatus>> m_statuses; // what the source said, for the time when it is sent
    std::mutex m_mutex;
    std::condition_variable m_space, m_data;
    std::atomic<bool> m_stop{false}, m_paused{false}, m_running{false};

    mutable std::mutex m_statsMutex;
    SenderStats m_stats;
};

} // namespace tse
