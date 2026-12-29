// Recovery of the program clock: when did each packet of a file pass the multiplexer?
#pragma once

#include "tscore/Time.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace tse {

struct PcrPoint
{
    std::uint64_t packet = 0;
    std::int64_t pcr = 0; // as in the stream
};

enum class ClockMode {
    Auto,      // PcrLinear for a constant rate, else PcrPoints; Stamps when there is no usable PCR
    PcrPoints, // every PCR as it is
    PcrLinear, // constant rate: a line through the PCRs, which takes out all jitter
    Stamps     // without PCR, from DTS/PTS and the positions of the frames
};

struct ClockReport
{
    enum class Method { None, PcrPoints, PcrLinear, Stamps };
    Method method = Method::None;
    std::uint64_t count = 0;    // PCRs
    Ticks minInterval = 0;
    Ticks maxInterval = 0;
    Ticks averageInterval = 0;
    bool constantRate = false;
    Ticks jitter = 0;           // greatest distance of a PCR from the line, only for a constant rate
    double bitrate = 0;         // of the whole multiplex
    int discontinuities = 0;
    int outliers = 0;           // single wrong PCRs that were left out
};

// Continuous time for every packet. Starts at 0 with packet 0 and has no jumps, whatever the
// PCRs do: each part between two jumps ("segment") has its own distance to the PCR.
class ClockMap
{
public:
    struct Node
    {
        std::uint64_t packet = 0;
        Ticks time = 0;
        double rate = 0;     // ticks per packet up to the next node
        std::int64_t base = 0; // PCR = time + base
        int segment = 0;
    };

    bool valid() const { return !m_nodes.empty(); }
    const std::vector<Node> &nodes() const { return m_nodes; }
    Ticks at(std::uint64_t packet) const { return timeAt(find(packet), packet); }
    std::int64_t pcrAt(std::uint64_t packet) const;
    // What has to be added to the time to get the PCR here
    std::int64_t baseAt(std::uint64_t packet) const { return m_nodes[find(packet)].base; }
    // First packet at or after a time
    std::uint64_t packetAt(Ticks time) const;
    // Time of a PTS or DTS (90 kHz) that is in this packet
    Ticks resolve(std::int64_t stamp, std::uint64_t packet) const;

    void buildFromPcr(const std::vector<PcrPoint> &points, ClockMode mode, ClockReport &report);
    // Points are the first packets of the frames with their DTS in 27 MHz
    void buildFromStamps(const std::vector<PcrPoint> &points, ClockReport &report);
    // Sets the clock back, so that all stamps are later by this much
    void setBack(Ticks by)
    {
        for (Node &n : m_nodes)
            n.base -= by;
    }

private:
    friend class ClockCursor;
    std::size_t find(std::uint64_t packet) const;
    Ticks timeAt(std::size_t node, std::uint64_t packet) const
    {
        const Node &n = m_nodes[node];
        double d = packet >= n.packet ? static_cast<double>(packet - n.packet) : -static_cast<double>(n.packet - packet);
        double ticks = d * n.rate;
        return n.time + static_cast<Ticks>(ticks < 0 ? ticks - 0.5 : ticks + 0.5);
    }
    void normalize();

    std::vector<Node> m_nodes;
};

// Faster than ClockMap::at() for packets in ascending order
class ClockCursor
{
public:
    explicit ClockCursor(const ClockMap *map = nullptr) : m_map(map) {}
    Ticks at(std::uint64_t packet)
    {
        const auto &nodes = m_map->m_nodes;
        if (packet < nodes[m_node].packet)
            m_node = m_map->find(packet);
        while (m_node + 1 < nodes.size() && nodes[m_node + 1].packet <= packet)
            ++m_node;
        return m_map->timeAt(m_node, packet);
    }

private:
    const ClockMap *m_map;
    std::size_t m_node = 0;
};

} // namespace tse
