#include "tscore/Psi.h"

#include <algorithm>
#include <array>

namespace tse {

namespace {

std::array<std::uint32_t, 256> makeCrcTable()
{
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i << 24;
        for (int k = 0; k < 8; ++k)
            c = (c & 0x80000000u) ? (c << 1) ^ 0x04C11DB7u : c << 1;
        table[i] = c;
    }
    return table;
}

void put16(Section &s, int v)
{
    s.push_back(static_cast<std::uint8_t>(v >> 8));
    s.push_back(static_cast<std::uint8_t>(v));
}

// Header up to last_section_number; the length is filled in by finish()
Section beginSection(int tableId, int extension, int version, bool dvb)
{
    Section s;
    s.push_back(static_cast<std::uint8_t>(tableId));
    put16(s, dvb ? 0xF000 : 0xB000);
    put16(s, extension);
    s.push_back(static_cast<std::uint8_t>(0xC1 | ((version & 31) << 1)));
    s.push_back(0);
    s.push_back(0);
    return s;
}

void finish(Section &s)
{
    std::size_t length = s.size() - 3 + 4;
    s[1] = static_cast<std::uint8_t>((s[1] & 0xF0) | ((length >> 8) & 0x0F));
    s[2] = static_cast<std::uint8_t>(length);
    s.resize(s.size() + 4);
    updateSectionCrc(s);
}

bool validSection(const Section &s, int tableId)
{
    return s.size() >= 12 && s[0] == tableId && (s[5] & 1) && crc32Mpeg(s.data(), s.size()) == 0;
}

void appendUtf8(std::string &out, unsigned c)
{
    if (c < 0x80) {
        out += static_cast<char>(c);
    } else if (c < 0x800) {
        out += static_cast<char>(0xC0 | (c >> 6));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
        out += static_cast<char>(0xE0 | (c >> 12));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    }
}

// The character tables that occur in practice: UTF-8, Latin and Cyrillic (EN 300 468, annex A)
std::string dvbText(const std::uint8_t *p, std::size_t n)
{
    std::string out;
    int table = 0;
    if (n && p[0] < 0x20) {
        if (p[0] == 0x15) {
            out.assign(reinterpret_cast<const char *>(p + 1), n - 1);
            return out;
        }
        if (p[0] == 0x10 && n >= 3) {
            table = p[2];
            p += 3;
            n -= 3;
        } else {
            table = p[0] + 4; // 0x01 = ISO 8859-5 ...
            ++p;
            --n;
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        unsigned c = p[i];
        if (c == 0x8A)
            c = '\n';
        else if (c < 0x20 || (c >= 0x80 && c < 0xA0))
            continue;
        else if (table == 5 && c > 0xA0 && c != 0xAD)
            c = c == 0xF0 ? 0x2116 : c == 0xFD ? 0xA7 : c + 0x360;
        appendUtf8(out, c);
    }
    return out;
}

} // namespace

std::uint32_t crc32Mpeg(const std::uint8_t *data, std::size_t size, std::uint32_t start)
{
    static const std::array<std::uint32_t, 256> table = makeCrcTable();
    std::uint32_t c = start;
    for (std::size_t i = 0; i < size; ++i)
        c = (c << 8) ^ table[(c >> 24) ^ data[i]];
    return c;
}

void SectionAssembler::reset()
{
    m_data.clear();
    m_active = false;
    m_cc = -1;
}

void SectionAssembler::push(const std::uint8_t *p, const Handler &handler)
{
    if (!packetHasPayload(p) || packetError(p) || packetScrambling(p))
        return;
    const int cc = packetCc(p);
    if (m_cc >= 0) {
        if (cc == m_cc)
            return; // repeated packet
        if (cc != ((m_cc + 1) & 15)) {
            m_active = false;
            m_data.clear();
        }
    }
    m_cc = cc;
    int off = packetPayloadOffset(p);
    if (off >= kPacketSize)
        return;
    if (packetUnitStart(p)) {
        const int pointer = p[off++];
        const int start = off + pointer;
        if (start > kPacketSize) {
            reset();
            return;
        }
        if (m_active && pointer)
            take(p + off, static_cast<std::size_t>(pointer), handler);
        m_data.clear();
        m_active = true;
        take(p + start, static_cast<std::size_t>(kPacketSize - start), handler);
    } else if (m_active) {
        take(p + off, static_cast<std::size_t>(kPacketSize - off), handler);
    }
}

void SectionAssembler::take(const std::uint8_t *data, std::size_t size, const Handler &handler)
{
    m_data.insert(m_data.end(), data, data + size);
    while (m_active && m_data.size() >= 3) {
        if (m_data[0] == 0xFF) { // stuffing up to the end of the packet
            m_active = false;
            m_data.clear();
            return;
        }
        std::size_t total = 3 + (((m_data[1] & 0x0Fu) << 8) | m_data[2]);
        if (m_data.size() < total)
            return;
        Section section(m_data.begin(), m_data.begin() + static_cast<std::ptrdiff_t>(total));
        m_data.erase(m_data.begin(), m_data.begin() + static_cast<std::ptrdiff_t>(total));
        handler(section);
    }
}

std::optional<Pat> parsePat(const Section &s)
{
    if (!validSection(s, 0x00))
        return std::nullopt;
    Pat pat;
    pat.transportStreamId = (s[3] << 8) | s[4];
    pat.version = (s[5] >> 1) & 31;
    pat.whole = s[7] == 0;
    for (std::size_t i = 8; i + 4 <= s.size() - 4; i += 4) {
        PatEntry e{(s[i] << 8) | s[i + 1], ((s[i + 2] & 0x1F) << 8) | s[i + 3]};
        if (e.program)
            pat.programs.push_back(e);
    }
    return pat;
}

std::optional<Pmt> parsePmt(const Section &s)
{
    if (!validSection(s, 0x02) || s.size() < 16)
        return std::nullopt;
    Pmt pmt;
    pmt.program = (s[3] << 8) | s[4];
    pmt.version = (s[5] >> 1) & 31;
    pmt.pcrPid = ((s[8] & 0x1F) << 8) | s[9];
    const std::size_t end = s.size() - 4;
    std::size_t length = ((s[10] & 0x0Fu) << 8) | s[11];
    std::size_t i = 12;
    if (i + length > end)
        return std::nullopt;
    pmt.descriptors.assign(s.begin() + static_cast<std::ptrdiff_t>(i), s.begin() + static_cast<std::ptrdiff_t>(i + length));
    i += length;
    while (i + 5 <= end) {
        PmtStream e;
        e.type = s[i];
        e.pid = ((s[i + 1] & 0x1F) << 8) | s[i + 2];
        length = ((s[i + 3] & 0x0Fu) << 8) | s[i + 4];
        i += 5;
        if (i + length > end)
            break;
        e.descriptors.assign(s.begin() + static_cast<std::ptrdiff_t>(i), s.begin() + static_cast<std::ptrdiff_t>(i + length));
        i += length;
        pmt.streams.push_back(std::move(e));
    }
    return pmt;
}

std::optional<std::vector<std::uint8_t>> parseCat(const Section &s)
{
    if (!validSection(s, 0x01))
        return std::nullopt;
    return std::vector<std::uint8_t>(s.begin() + 8, s.end() - 4);
}

std::vector<SdtService> parseSdt(const Section &s)
{
    std::vector<SdtService> services;
    if (!validSection(s, 0x42))
        return services;
    const std::size_t end = s.size() - 4;
    std::size_t i = 11;
    while (i + 5 <= end) {
        SdtService service;
        service.id = (s[i] << 8) | s[i + 1];
        std::size_t length = ((s[i + 3] & 0x0Fu) << 8) | s[i + 4];
        i += 5;
        if (i + length > end)
            break;
        std::vector<std::uint8_t> d(s.begin() + static_cast<std::ptrdiff_t>(i), s.begin() + static_cast<std::ptrdiff_t>(i + length));
        i += length;
        forEachDescriptor(d, [&](int tag, const std::uint8_t *p, std::size_t n) {
            if (tag != 0x48 || n < 3)
                return;
            std::size_t provider = p[1];
            if (2 + provider >= n)
                return;
            std::size_t name = std::min<std::size_t>(p[2 + provider], n - 3 - provider);
            service.type = p[0];
            service.provider = dvbText(p + 2, provider);
            service.name = dvbText(p + 3 + provider, name);
        });
        services.push_back(std::move(service));
    }
    return services;
}

Section buildPat(const Pat &pat)
{
    Section s = beginSection(0x00, pat.transportStreamId, pat.version, false);
    for (const PatEntry &e : pat.programs) {
        put16(s, e.program);
        put16(s, 0xE000 | e.pmtPid);
    }
    finish(s);
    return s;
}

Section buildPmt(const Pmt &pmt)
{
    Section s = beginSection(0x02, pmt.program, pmt.version, false);
    put16(s, 0xE000 | pmt.pcrPid);
    put16(s, 0xF000 | static_cast<int>(pmt.descriptors.size()));
    s.insert(s.end(), pmt.descriptors.begin(), pmt.descriptors.end());
    for (const PmtStream &e : pmt.streams) {
        s.push_back(static_cast<std::uint8_t>(e.type));
        put16(s, 0xE000 | e.pid);
        put16(s, 0xF000 | static_cast<int>(e.descriptors.size()));
        s.insert(s.end(), e.descriptors.begin(), e.descriptors.end());
    }
    finish(s);
    return s;
}

Section buildCat(const std::vector<std::uint8_t> &descriptors)
{
    Section s = beginSection(0x01, 0xFFFF, 0, false);
    s.insert(s.end(), descriptors.begin(), descriptors.end());
    finish(s);
    return s;
}

Section buildSdt(int transportStreamId, int version, const std::vector<SdtService> &services, int number, int last)
{
    Section s = beginSection(0x42, transportStreamId, version, true);
    s[6] = static_cast<std::uint8_t>(number);
    s[7] = static_cast<std::uint8_t>(last);
    put16(s, 1); // original network
    s.push_back(0xFF);
    for (const SdtService &service : services) {
        // Names in UTF-8 (0x15), at most what fits into a descriptor
        std::string provider = service.provider.substr(0, 80);
        std::string name = service.name.substr(0, 120);
        put16(s, service.id);
        s.push_back(0xFC);
        std::size_t descriptor = 3 + (provider.empty() ? 0 : provider.size() + 1) + (name.empty() ? 0 : name.size() + 1);
        put16(s, (service.encrypted ? 0x9000 : 0x8000) | static_cast<int>(descriptor + 2)); // running
        s.push_back(0x48);
        s.push_back(static_cast<std::uint8_t>(descriptor));
        s.push_back(static_cast<std::uint8_t>(service.type));
        for (const std::string &text : {provider, name}) {
            s.push_back(static_cast<std::uint8_t>(text.empty() ? 0 : text.size() + 1));
            if (!text.empty()) {
                s.push_back(0x15);
                s.insert(s.end(), text.begin(), text.end());
            }
        }
    }
    finish(s);
    return s;
}

std::vector<CaEntry> caEntries(const std::vector<std::uint8_t> &descriptors)
{
    std::vector<CaEntry> entries;
    forEachDescriptor(descriptors, [&](int tag, const std::uint8_t *p, std::size_t n) {
        if (tag == 0x09 && n >= 4)
            entries.push_back({(p[0] << 8) | p[1], ((p[2] & 0x1F) << 8) | p[3]});
    });
    return entries;
}

void moveCaPids(std::vector<std::uint8_t> &d, const std::map<int, int> &pids)
{
    for (std::size_t i = 0; i + 2 <= d.size() && i + 2 + d[i + 1] <= d.size(); i += 2 + std::size_t{d[i + 1]}) {
        if (d[i] != 0x09 || d[i + 1] < 4)
            continue;
        const auto to = pids.find(((d[i + 4] & 0x1F) << 8) | d[i + 5]);
        if (to == pids.end())
            continue;
        d[i + 4] = static_cast<std::uint8_t>((d[i + 4] & 0xE0) | (to->second >> 8));
        d[i + 5] = static_cast<std::uint8_t>(to->second);
    }
}

void updateSectionCrc(Section &s)
{
    std::uint32_t crc = crc32Mpeg(s.data(), s.size() - 4);
    for (int i = 0; i < 4; ++i)
        s[s.size() - 4 + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(crc >> (24 - 8 * i));
}

void packetizeSection(const Section &section, int pid, std::vector<Packet> &out)
{
    std::size_t pos = 0;
    bool first = true;
    while (pos < section.size()) {
        Packet packet;
        packet.fill(0xFF);
        packet[0] = 0x47;
        packet[1] = first ? 0x40 : 0;
        setPacketPid(packet.data(), pid);
        packet[3] = 0x10;
        std::size_t at = 4;
        if (first)
            packet[at++] = 0; // pointer_field
        std::size_t n = std::min(section.size() - pos, kPacketSize - at);
        std::copy_n(section.begin() + static_cast<std::ptrdiff_t>(pos), n, packet.begin() + static_cast<std::ptrdiff_t>(at));
        pos += n;
        first = false;
        out.push_back(packet);
    }
}

} // namespace tse
