// Program specific information: PAT, PMT and the names in the SDT.
#pragma once

#include "tscore/TsPacket.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace tse {

using Section = std::vector<std::uint8_t>;

std::uint32_t crc32Mpeg(const std::uint8_t *data, std::size_t size, std::uint32_t start = 0xFFFFFFFFu);

// Collects the sections of one PID
class SectionAssembler
{
public:
    using Handler = std::function<void(const Section &)>;
    void push(const std::uint8_t *packet, const Handler &handler);
    void reset();

private:
    void take(const std::uint8_t *data, std::size_t size, const Handler &handler);
    Section m_data;
    bool m_active = false;
    int m_cc = -1;
};

struct PatEntry
{
    int program = 0;
    int pmtPid = 0;
};

struct Pat
{
    int transportStreamId = 1;
    int version = 0;
    std::vector<PatEntry> programs; // without the network PID (program 0)
};

struct PmtStream
{
    int type = 0;
    int pid = 0;
    std::vector<std::uint8_t> descriptors;
};

struct Pmt
{
    int program = 0;
    int version = 0;
    int pcrPid = kNullPid;
    std::vector<std::uint8_t> descriptors;
    std::vector<PmtStream> streams;
};

struct SdtService
{
    int id = 0;
    int type = 1;
    std::string provider;
    std::string name;
};

// Empty when the section is damaged, of another kind or not yet valid
std::optional<Pat> parsePat(const Section &section);
std::optional<Pmt> parsePmt(const Section &section);
std::vector<SdtService> parseSdt(const Section &section);

Section buildPat(const Pat &pat);
Section buildPmt(const Pmt &pmt);
Section buildSdt(int transportStreamId, int version, const std::vector<SdtService> &services);

void updateSectionCrc(Section &section);
void packetizeSection(const Section &section, int pid, std::vector<Packet> &out);

// Calls f(tag, data, size) for every descriptor
template <typename F>
void forEachDescriptor(const std::vector<std::uint8_t> &d, F f)
{
    for (std::size_t i = 0; i + 2 <= d.size() && i + 2 + d[i + 1] <= d.size(); i += 2 + std::size_t{d[i + 1]})
        f(int{d[i]}, d.data() + i + 2, std::size_t{d[i + 1]});
}

} // namespace tse
