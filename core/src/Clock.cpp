#include "tscore/Clock.h"

#include <algorithm>
#include <cmath>

namespace tse {

namespace {

struct Point
{
    double x = 0;    // packet
    double y = 0;    // time within the segment
};

struct Segment
{
    std::vector<std::uint64_t> packets;
    std::vector<Ticks> times; // unwrapped, starts with the first PCR
};

struct Line
{
    double rate = 0;
    double offset = 0;
    double at(double x) const { return offset + rate * x; }
};

double median(std::vector<double> v)
{
    if (v.empty())
        return 0;
    auto mid = v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2);
    std::nth_element(v.begin(), mid, v.end());
    return *mid;
}

// Splits at jumps and leaves out single points that do not fit to both neighbours
std::vector<Segment> split(const std::vector<PcrPoint> &points, Ticks tolerance, int &outliers)
{
    std::vector<double> rates, intervals;
    for (std::size_t i = 1; i < points.size(); ++i) {
        Ticks d = wrapDiff(points[i].pcr, points[i - 1].pcr, kPcrWrap);
        if (d > 0 && d < 5 * kSecond && points[i].packet > points[i - 1].packet) {
            rates.push_back(static_cast<double>(d) / static_cast<double>(points[i].packet - points[i - 1].packet));
            intervals.push_back(static_cast<double>(d));
        }
    }
    const double rate = median(rates), limit = std::max(static_cast<double>(tolerance), 5 * median(intervals));
    auto follows = [&](std::uint64_t packetA, std::int64_t pcrA, const PcrPoint &b) {
        double d = static_cast<double>(wrapDiff(b.pcr, pcrA, kPcrWrap));
        return d > 0 && (d <= limit || d <= 5 * rate * static_cast<double>(b.packet - packetA));
    };

    std::vector<Segment> segments;
    std::uint64_t lastPacket = 0;
    std::int64_t lastPcr = 0;
    for (std::size_t i = 0; i < points.size(); ++i) {
        const PcrPoint &p = points[i];
        const bool start = segments.empty();
        if (!start && p.packet <= lastPacket)
            continue;
        if (!start && follows(lastPacket, lastPcr, p)) {
            segments.back().times.push_back(segments.back().times.back() + wrapDiff(p.pcr, lastPcr, kPcrWrap));
            segments.back().packets.push_back(p.packet);
        } else {
            // A real jump goes on from here; otherwise the next ones go on from the last good one
            int here = 0, before = 0, others = 0;
            for (std::size_t k = i + 1; k < points.size() && others < 5; ++k, ++others) {
                here += follows(p.packet, p.pcr, points[k]);
                before += !start && follows(lastPacket, lastPcr, points[k]);
            }
            if (start ? here * 2 < others : before >= here) {
                ++outliers;
                continue;
            }
            segments.emplace_back();
            segments.back().packets.push_back(p.packet);
            segments.back().times.push_back(wrapped(p.pcr, kPcrWrap));
        }
        lastPacket = p.packet;
        lastPcr = p.pcr;
    }
    return segments;
}

Line fitLine(const std::vector<std::uint64_t> &x, const std::vector<Ticks> &y, const std::vector<char> *use = nullptr)
{
    double mx = 0, my = 0, n = 0;
    for (std::size_t i = 0; i < x.size(); ++i) {
        if (use && !(*use)[i])
            continue;
        mx += static_cast<double>(x[i] - x[0]);
        my += static_cast<double>(y[i] - y[0]);
        ++n;
    }
    if (n < 2)
        return {};
    mx /= n;
    my /= n;
    double xx = 0, xy = 0;
    for (std::size_t i = 0; i < x.size(); ++i) {
        if (use && !(*use)[i])
            continue;
        double dx = static_cast<double>(x[i] - x[0]) - mx;
        xx += dx * dx;
        xy += dx * (static_cast<double>(y[i] - y[0]) - my);
    }
    Line line;
    line.rate = xx > 0 ? xy / xx : 0;
    line.offset = my - line.rate * mx; // relative to the first point
    return line;
}

// Line through most points; a few that are far off do not pull it
Line robustLine(const Segment &s, std::vector<double> &residuals)
{
    Line line = fitLine(s.packets, s.times);
    auto measure = [&] {
        residuals.resize(s.packets.size());
        for (std::size_t i = 0; i < residuals.size(); ++i)
            residuals[i] = std::abs(static_cast<double>(s.times[i] - s.times[0]) - line.at(static_cast<double>(s.packets[i] - s.packets[0])));
    };
    measure();
    for (int pass = 0; pass < 3; ++pass) {
        double limit = std::max(8 * median(residuals), 30.0);
        std::vector<char> use(residuals.size());
        std::size_t kept = 0;
        for (std::size_t i = 0; i < use.size(); ++i)
            kept += static_cast<std::size_t>(use[i] = residuals[i] <= limit);
        if (kept == use.size() || kept < 3)
            break;
        line = fitLine(s.packets, s.times, &use);
        measure();
    }
    return line;
}

double percentile(std::vector<double> v, double p)
{
    if (v.empty())
        return 0;
    auto at = v.begin() + static_cast<std::ptrdiff_t>(static_cast<double>(v.size() - 1) * p);
    std::nth_element(v.begin(), at, v.end());
    return *at;
}

double averageRate(const Segment &s)
{
    return s.packets.size() < 2 ? 0
                                : static_cast<double>(s.times.back() - s.times.front()) / static_cast<double>(s.packets.back() - s.packets.front());
}

} // namespace

std::size_t ClockMap::find(std::uint64_t packet) const
{
    auto it = std::upper_bound(m_nodes.begin(), m_nodes.end(), packet, [](std::uint64_t v, const Node &n) { return v < n.packet; });
    return it == m_nodes.begin() ? 0 : static_cast<std::size_t>(it - m_nodes.begin()) - 1;
}

std::int64_t ClockMap::pcrAt(std::uint64_t packet) const
{
    std::size_t i = find(packet);
    return wrapped(timeAt(i, packet) + m_nodes[i].base, kPcrWrap);
}

std::uint64_t ClockMap::packetAt(Ticks time) const
{
    auto it = std::upper_bound(m_nodes.begin(), m_nodes.end(), time, [](Ticks v, const Node &n) { return v < n.time; });
    const Node &n = it == m_nodes.begin() ? *it : *(it - 1);
    if (n.rate <= 0)
        return n.packet;
    double d = std::ceil(static_cast<double>(time - n.time) / n.rate - 1e-6);
    double packet = static_cast<double>(n.packet) + d;
    std::uint64_t result = packet < 0 ? 0 : static_cast<std::uint64_t>(packet);
    return it != m_nodes.end() ? std::min(result, it->packet) : result;
}

Ticks ClockMap::resolve(std::int64_t stamp, std::uint64_t packet) const
{
    const std::size_t i = find(packet);
    const Ticks now = timeAt(i, packet);
    auto with = [&](std::int64_t base) { return now + wrapDiff(stamp * 300, now + base, kPcrWrap); };
    auto plausible = [&](Ticks t) { return t - now >= -kSecond && t - now <= 12 * kSecond; };
    const Ticks result = with(m_nodes[i].base);
    if (plausible(result))
        return result;
    // Near a jump the stamp can already, or still, belong to the clock on its other side
    for (std::size_t k = i + 1; k < m_nodes.size() && m_nodes[k].time - now < 2 * kSecond; ++k)
        if (m_nodes[k].segment != m_nodes[i].segment && plausible(with(m_nodes[k].base)))
            return with(m_nodes[k].base);
    for (std::size_t k = i; k-- > 0 && now - m_nodes[k].time < 2 * kSecond;)
        if (m_nodes[k].segment != m_nodes[i].segment && plausible(with(m_nodes[k].base)))
            return with(m_nodes[k].base);
    return result;
}

// Packet 0 gets time 0
void ClockMap::normalize()
{
    if (m_nodes.empty())
        return;
    const Ticks start = timeAt(0, 0);
    for (Node &n : m_nodes) {
        n.time -= start;
        n.base += start;
    }
}

void ClockMap::buildFromPcr(const std::vector<PcrPoint> &points, ClockMode mode, ClockReport &report)
{
    m_nodes.clear();
    report = ClockReport{};
    report.count = points.size();
    if (points.size() < 2)
        return;
    std::vector<Segment> segments = split(points, 200 * kMillisecond, report.outliers);
    segments.erase(std::remove_if(segments.begin(), segments.end(), [](const Segment &s) { return s.packets.size() < 2; }), segments.end());
    if (segments.empty())
        return;
    report.discontinuities = static_cast<int>(segments.size()) - 1;

    // Intervals and the rate
    Ticks total = 0;
    std::uint64_t packets = 0, intervals = 0;
    report.minInterval = INT64_MAX;
    for (const Segment &s : segments) {
        for (std::size_t i = 1; i < s.times.size(); ++i) {
            Ticks d = s.times[i] - s.times[i - 1];
            report.minInterval = std::min(report.minInterval, d);
            report.maxInterval = std::max(report.maxInterval, d);
        }
        total += s.times.back() - s.times.front();
        packets += s.packets.back() - s.packets.front();
        intervals += s.times.size() - 1;
    }
    report.averageInterval = total / static_cast<Ticks>(intervals);
    report.bitrate = static_cast<double>(packets) * kPacketBits * static_cast<double>(kSecond) / static_cast<double>(total);

    // Constant rate: all segments are lines with the same slope
    std::vector<Line> lines;
    bool constant = true;
    double jitter = 0;
    const double overall = static_cast<double>(total) / static_cast<double>(packets);
    for (const Segment &s : segments) {
        std::vector<double> residuals;
        lines.push_back(robustLine(s, residuals));
        if (s.packets.size() < 5)
            continue; // too short to tell
        constant = constant && percentile(residuals, 0.99) < 5.0 * kMillisecond && std::abs(lines.back().rate / overall - 1) < 0.01;
        jitter = std::max(jitter, *std::max_element(residuals.begin(), residuals.end()));
    }
    constant = constant && intervals >= 5;
    report.constantRate = constant;
    if (constant)
        report.jitter = static_cast<Ticks>(jitter + 0.5);

    const bool linear = mode == ClockMode::PcrLinear || (mode == ClockMode::Auto && constant);
    report.method = linear ? ClockReport::Method::PcrLinear : ClockReport::Method::PcrPoints;
    for (std::size_t k = 0; k < segments.size(); ++k) {
        const Segment &s = segments[k];
        const std::size_t firstNode = m_nodes.size();
        const double rate = linear && lines[k].rate > 0 ? lines[k].rate : averageRate(s);
        std::int64_t shift = 0; // from the times of the segment to continuous time
        if (linear) {
            Node n;
            n.packet = s.packets.front();
            n.time = s.times.front() + static_cast<Ticks>(std::llround(lines[k].rate > 0 ? lines[k].offset : 0));
            n.rate = rate;
            m_nodes.push_back(n);
        } else {
            for (std::size_t i = 0; i < s.packets.size(); ++i) {
                Node n;
                n.packet = s.packets[i];
                n.time = s.times[i];
                n.rate = i + 1 < s.packets.size()
                    ? static_cast<double>(s.times[i + 1] - s.times[i]) / static_cast<double>(s.packets[i + 1] - s.packets[i]) : rate;
                m_nodes.push_back(n);
            }
        }
        if (firstNode)
            shift = timeAt(firstNode - 1, m_nodes[firstNode].packet) - m_nodes[firstNode].time;
        for (std::size_t i = firstNode; i < m_nodes.size(); ++i) {
            m_nodes[i].time += shift;
            m_nodes[i].base = -shift;
            m_nodes[i].segment = static_cast<int>(k);
        }
    }
    // Before the first PCR the average rate is better than the one of its first interval
    if (m_nodes.front().packet > 0) {
        Node n = m_nodes.front();
        n.rate = linear ? n.rate : averageRate(segments.front());
        n.time -= static_cast<Ticks>(std::llround(n.rate * static_cast<double>(n.packet)));
        n.packet = 0;
        m_nodes.insert(m_nodes.begin(), n);
    }
    normalize();
}

void ClockMap::buildFromStamps(const std::vector<PcrPoint> &points, ClockReport &report)
{
    m_nodes.clear();
    const std::uint64_t count = report.count;
    report = ClockReport{};
    report.count = count;
    if (points.size() < 2)
        return;
    std::vector<Segment> segments = split(points, 2 * kSecond, report.outliers);
    segments.erase(std::remove_if(segments.begin(), segments.end(), [](const Segment &s) { return s.packets.size() < 2; }), segments.end());
    if (segments.empty())
        return;
    report.method = ClockReport::Method::Stamps;
    report.discontinuities = static_cast<int>(segments.size()) - 1;
    Ticks total = 0;
    std::uint64_t packets = 0;
    for (std::size_t k = 0; k < segments.size(); ++k) {
        const Segment &s = segments[k];
        const std::size_t count_ = s.packets.size(), firstNode = m_nodes.size();
        total += s.times.back() - s.times.front();
        packets += s.packets.back() - s.packets.front();

        // A constant rate if no frame has to wait for more than 1.5 s that way
        Line line = fitLine(s.packets, s.times);
        double low = 0, high = 0;
        for (std::size_t i = 0; i < count_; ++i) {
            double d = static_cast<double>(s.times[i] - s.times[0]) - line.at(static_cast<double>(s.packets[i] - s.packets[0]));
            low = i ? std::min(low, d) : d;
            high = i ? std::max(high, d) : d;
        }
        if (line.rate > 0 && high - low <= 1.5 * static_cast<double>(kSecond)) {
            Node n;
            n.packet = s.packets.front();
            n.time = s.times.front() + static_cast<Ticks>(std::llround(line.offset));
            n.rate = line.rate;
            m_nodes.push_back(n);
        } else {
            // Otherwise a rate averaged over half a second of frames
            const double step = static_cast<double>(s.times.back() - s.times.front()) / static_cast<double>(count_ - 1);
            const std::size_t half = std::clamp<std::size_t>(static_cast<std::size_t>(0.25 * static_cast<double>(kSecond) / std::max(step, 1.0)), 1, 500);
            std::vector<double> sums(count_ + 1);
            for (std::size_t i = 0; i < count_; ++i)
                sums[i + 1] = sums[i] + static_cast<double>(s.packets[i] - s.packets[0]);
            for (std::size_t i = 0; i < count_; ++i) {
                std::size_t reach = std::min({half, i, count_ - 1 - i});
                double mean = (sums[i + reach + 1] - sums[i - reach]) / static_cast<double>(2 * reach + 1);
                std::uint64_t packet = s.packets[0] + static_cast<std::uint64_t>(mean);
                if (m_nodes.size() > firstNode && packet <= m_nodes.back().packet)
                    continue;
                Node n;
                n.packet = packet;
                n.time = s.times[i];
                m_nodes.push_back(n);
            }
            for (std::size_t i = firstNode; i < m_nodes.size(); ++i)
                m_nodes[i].rate = i + 1 < m_nodes.size()
                    ? static_cast<double>(m_nodes[i + 1].time - m_nodes[i].time) / static_cast<double>(m_nodes[i + 1].packet - m_nodes[i].packet)
                    : averageRate(s);
        }
        // Early enough: each frame has to be complete 50 ms before it is decoded
        Ticks shift = INT64_MAX;
        std::size_t node = firstNode;
        for (std::size_t i = 0; i + 1 < count_; ++i) {
            while (node + 1 < m_nodes.size() && m_nodes[node + 1].packet <= s.packets[i + 1])
                ++node;
            shift = std::min(shift, s.times[i] - timeAt(node, s.packets[i + 1]));
        }
        shift -= 50 * kMillisecond;
        for (std::size_t i = firstNode; i < m_nodes.size(); ++i)
            m_nodes[i].time += shift; // the clock runs earlier than the stamps

        std::int64_t join = 0;
        if (firstNode)
            join = timeAt(firstNode - 1, m_nodes[firstNode].packet) - m_nodes[firstNode].time;
        for (std::size_t i = firstNode; i < m_nodes.size(); ++i) {
            m_nodes[i].time += join;
            m_nodes[i].base = -join;
            m_nodes[i].segment = static_cast<int>(k);
        }
    }
    if (total > 0)
        report.bitrate = static_cast<double>(packets) * kPacketBits * static_cast<double>(kSecond) / static_cast<double>(total);
    normalize();
}

} // namespace tse
