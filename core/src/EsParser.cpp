#include "tscore/EsParser.h"

#include "BitReader.h"
#include "tscore/Psi.h"

#include <algorithm>
#include <cstring>

namespace tse {

const char *codecName(Codec codec)
{
    switch (codec) {
    case Codec::Mpeg1Video: return "MPEG-1 video";
    case Codec::Mpeg2Video: return "MPEG-2 video";
    case Codec::Mpeg4Video: return "MPEG-4 video";
    case Codec::H264: return "H.264";
    case Codec::Hevc: return "H.265";
    case Codec::Vvc: return "H.266";
    case Codec::Evc: return "EVC";
    case Codec::Av1: return "AV1";
    case Codec::Vc1: return "VC-1";
    case Codec::Avs: return "AVS";
    case Codec::Avs2: return "AVS2";
    case Codec::Avs3: return "AVS3";
    case Codec::Jpeg2000: return "JPEG 2000";
    case Codec::JpegXs: return "JPEG XS";
    case Codec::Mpeg2View: return "MPEG-2 second view";
    case Codec::H264Svc: return "H.264 SVC layer";
    case Codec::H264Mvc: return "H.264 MVC view";
    case Codec::H264Mvcd: return "H.264 MVCD view";
    case Codec::H264View: return "H.264 second view";
    case Codec::HevcTemporal: return "H.265 temporal layer";
    case Codec::HevcLayer: return "H.265 enhancement layer";
    case Codec::HevcTiles: return "H.265 tiles";
    case Codec::VvcTemporal: return "H.266 temporal layer";
    case Codec::Lcevc: return "LCEVC enhancement layer";
    case Codec::AuxVideo: return "Auxiliary video";
    case Codec::MpegAudio: return "MPEG audio";
    case Codec::AacAdts: return "AAC";
    case Codec::AacLatm: return "AAC (LATM)";
    case Codec::Mpeg4Audio: return "MPEG-4 audio";
    case Codec::MpegH: return "MPEG-H 3D Audio";
    case Codec::Ac3: return "AC-3";
    case Codec::Eac3: return "E-AC-3";
    case Codec::Ac4: return "AC-4";
    case Codec::TrueHd: return "Dolby TrueHD";
    case Codec::Dts: return "DTS";
    case Codec::Lpcm: return "LPCM";
    case Codec::Opus: return "Opus";
    case Codec::AvsAudio: return "AVS audio";
    case Codec::Smpte302: return "SMPTE 302M";
    case Codec::DvbSubtitle: return "DVB subtitles";
    case Codec::Teletext: return "Teletext";
    case Codec::TimedText: return "MPEG-4 timed text";
    case Codec::PgsSubtitle: return "PGS subtitles";
    case Codec::Scte35: return "SCTE-35";
    case Codec::Id3: return "ID3 metadata";
    case Codec::Klv: return "KLV metadata";
    case Codec::Temi: return "Timeline and external media (TEMI)";
    case Codec::Mpeg4Sl: return "MPEG-4 systems (SL)";
    case Codec::Ipmp: return "IPMP";
    case Codec::Auxiliary: return "Auxiliary data";
    case Codec::Ecm: return "ECM";
    case Codec::Emm: return "EMM";
    case Codec::PrivateSections: return "Private sections";
    case Codec::PrivateData: return "Private data";
    case Codec::Unknown: break;
    }
    return "Unknown";
}

StreamKind codecKind(Codec codec)
{
    if (codec >= Codec::Mpeg1Video && codec <= Codec::AuxVideo)
        return StreamKind::Video;
    if (codec >= Codec::MpegAudio && codec <= Codec::Smpte302)
        return StreamKind::Audio;
    if (codec >= Codec::DvbSubtitle && codec <= Codec::PgsSubtitle)
        return StreamKind::Subtitle;
    return StreamKind::Data;
}

bool codecUsesSections(Codec codec) { return codec == Codec::Scte35 || codec == Codec::PrivateSections || codec == Codec::Ecm || codec == Codec::Emm; }

bool codecIsLayer(Codec codec) { return codec >= Codec::Mpeg2View && codec <= Codec::AuxVideo; }

Codec codecFromPmt(int type, const std::vector<std::uint8_t> &descriptors, const std::vector<std::uint8_t> &programDescriptors)
{
    auto registration = [](const std::vector<std::uint8_t> &d, const char *id) {
        bool found = false;
        forEachDescriptor(d, [&](int tag, const std::uint8_t *p, std::size_t n) {
            found = found || (tag == 0x05 && n >= 4 && std::memcmp(p, id, 4) == 0);
        });
        return found;
    };
    const bool hdmv = registration(programDescriptors, "HDMV");
    switch (type) {
    case 0x01: return Codec::Mpeg1Video;
    case 0x02: return Codec::Mpeg2Video;
    case 0x03:
    case 0x04: return Codec::MpegAudio;
    case 0x05: return Codec::PrivateSections;
    case 0x08: // DSM-CC, H.222.1 and auxiliary data, which can be in PES packets
    case 0x09:
    case 0x0E: return Codec::Auxiliary;
    case 0x0F: return Codec::AacAdts;
    case 0x10: return Codec::Mpeg4Video;
    case 0x11: return Codec::AacLatm;
    case 0x12: return Codec::Mpeg4Sl;
    case 0x13: // MPEG-4 systems, DSM-CC and metadata in sections
    case 0x14:
    case 0x16:
    case 0x17:
    case 0x18:
    case 0x19: return Codec::PrivateSections;
    case 0x15: return registration(descriptors, "KLVA") ? Codec::Klv : Codec::Id3;
    case 0x1A:
    case 0x7F: return Codec::Ipmp;
    case 0x1B: return Codec::H264;
    case 0x1C: return Codec::Mpeg4Audio;
    case 0x1D: return Codec::TimedText;
    case 0x1E: return Codec::AuxVideo;
    case 0x1F: return Codec::H264Svc;
    case 0x20: return Codec::H264Mvc;
    case 0x21: return Codec::Jpeg2000;
    case 0x22: return Codec::Mpeg2View;
    case 0x23: return Codec::H264View;
    case 0x24: return Codec::Hevc;
    case 0x25: return Codec::HevcTemporal;
    case 0x26: return Codec::H264Mvcd;
    case 0x27: return Codec::Temi;
    case 0x28:
    case 0x29:
    case 0x2A:
    case 0x2B: return Codec::HevcLayer;
    case 0x2C: return Codec::PrivateSections; // green metadata
    case 0x2D:
    case 0x2E: return Codec::MpegH;
    case 0x2F:
    case 0x30: return Codec::PrivateSections; // quality metadata, media orchestration
    case 0x31: return Codec::HevcTiles;
    case 0x32: return Codec::JpegXs;
    case 0x33: return Codec::Vvc;
    case 0x34: return Codec::VvcTemporal;
    case 0x35: return Codec::Evc;
    case 0x36: return Codec::Lcevc;
    case 0x42: return Codec::Avs;
    case 0xD2: return Codec::Avs2;
    case 0xD4: return Codec::Avs3;
    case 0xD3:
    case 0xD5: return Codec::AvsAudio;
    case 0xEA: return Codec::Vc1;
    case 0x80: return hdmv ? Codec::Lpcm : Codec::Mpeg2Video;
    case 0x81: return Codec::Ac3;
    case 0x82:
        if (hdmv)
            return Codec::Dts;
        break; // the descriptors may tell
    case 0x83: return Codec::TrueHd;
    case 0x84:
    case 0x87: return Codec::Eac3;
    case 0x85: return Codec::Dts;
    case 0x86: return hdmv ? Codec::Dts : Codec::Scte35;
    case 0x8A: return Codec::Dts;
    case 0x90: return Codec::PgsSubtitle;
    case 0xA1:
    case 0xA2:
        if (hdmv)
            return type == 0xA1 ? Codec::Eac3 : Codec::Dts;
        break;
    default: break;
    }
    if (type != 0x06 && type < 0x80)
        return type >= 0x07 && type <= 0x0D ? Codec::PrivateSections : Codec::Unknown;
    Codec codec = Codec::PrivateData;
    forEachDescriptor(descriptors, [&](int tag, const std::uint8_t *p, std::size_t n) {
        switch (tag) {
        case 0x56:
        case 0x46: codec = Codec::Teletext; break;
        case 0x59: codec = Codec::DvbSubtitle; break;
        case 0x6A: codec = Codec::Ac3; break;
        case 0x7A: codec = Codec::Eac3; break;
        case 0x7B: codec = Codec::Dts; break;
        case 0x7C: codec = Codec::AacAdts; break;
        case 0x7F: // DVB extension
            if (n && p[0] == 0x15)
                codec = Codec::Ac4;
            else if (n && (p[0] == 0x0E || p[0] == 0x21)) // DTS-HD, DTS-UHD
                codec = Codec::Dts;
            break;
        case 0x05:
            if (n >= 4) {
                std::string id(reinterpret_cast<const char *>(p), 4);
                if (id == "AC-3") codec = Codec::Ac3;
                else if (id == "EAC3") codec = Codec::Eac3;
                else if (id == "HEVC") codec = Codec::Hevc;
                else if (id == "VVC ") codec = Codec::Vvc;
                else if (id == "AV01") codec = Codec::Av1;
                else if (id == "VC-1") codec = Codec::Vc1;
                else if (id == "AC-4") codec = Codec::Ac4;
                else if (id == "Opus") codec = Codec::Opus;
                else if (id == "BSSD") codec = Codec::Smpte302;
                else if (id == "KLVA") codec = Codec::Klv;
                else if (id.compare(0, 3, "DTS") == 0) codec = Codec::Dts;
            }
            break;
        default: break;
        }
    });
    return codec;
}

namespace {

void skipScalingList(BitReader &b, int size)
{
    int last = 8, next = 8;
    for (int i = 0; i < size && b.ok(); ++i) {
        if (next)
            next = (last + b.se() + 256) % 256;
        last = next ? next : last;
    }
}

const char *h264Profile(int idc)
{
    switch (idc) {
    case 66: return "Baseline";
    case 77: return "Main";
    case 88: return "Extended";
    case 100: return "High";
    case 110: return "High 10";
    case 122: return "High 4:2:2";
    case 244: return "High 4:4:4";
    default: return "";
    }
}

constexpr std::size_t kSliceHeader = 32; // enough of a slice for everything read from its header

} // namespace

bool VideoParser::parse(const std::uint8_t *data, std::size_t size, PictureInfo &info)
{
    info = PictureInfo{};
    switch (m_codec) {
    case Codec::H264: return parseH264(data, size, info);
    case Codec::Hevc: return parseHevc(data, size, info);
    case Codec::Vvc: return parseVvc(data, size, info);
    case Codec::Evc: return parseEvc(data, size, info);
    case Codec::Av1: return parseAv1(data, size, info);
    case Codec::Vc1: return parseVc1(data, size, info);
    case Codec::Avs:
    case Codec::Avs2:
    case Codec::Avs3: return parseAvs(data, size, info);
    case Codec::Jpeg2000:
    case Codec::JpegXs: return parseJpeg(data, size, info);
    case Codec::Mpeg1Video:
    case Codec::Mpeg2Video: return parseMpeg2(data, size, info);
    default: return true;
    }
}

void VideoParser::h264Sps(const std::uint8_t *nal, std::size_t size)
{
    BitReader b(nal + 1, size - 1);
    int profile = static_cast<int>(b.bits(8));
    b.skip(8);
    int level = static_cast<int>(b.bits(8));
    int id = static_cast<int>(b.ue());
    Sps sps;
    int bitDepth = 8;
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 || profile == 86
        || profile == 118 || profile == 128) {
        sps.chromaFormat = static_cast<int>(b.ue());
        if (sps.chromaFormat == 3)
            sps.separatePlanes = b.flag();
        bitDepth = 8 + static_cast<int>(b.ue());
        b.ue();
        b.flag();
        if (b.flag()) {
            for (int i = 0; i < (sps.chromaFormat != 3 ? 8 : 12); ++i)
                if (b.flag())
                    skipScalingList(b, i < 6 ? 16 : 64);
        }
    }
    sps.frameNumBits = 4 + static_cast<int>(b.ue());
    sps.pocType = static_cast<int>(b.ue());
    if (sps.pocType == 0) {
        sps.pocLsbBits = 4 + static_cast<int>(b.ue());
    } else if (sps.pocType == 1) {
        b.flag();
        b.se();
        b.se();
        unsigned n = b.ue();
        for (unsigned i = 0; i < n && b.ok(); ++i)
            b.se();
    }
    b.ue();
    b.flag();
    int width = 16 * (static_cast<int>(b.ue()) + 1);
    int height = static_cast<int>(b.ue()) + 1;
    sps.frameMbsOnly = b.flag();
    height *= sps.frameMbsOnly ? 16 : 32;
    if (!sps.frameMbsOnly)
        b.flag();
    b.flag();
    if (b.flag()) {
        int cropX = sps.chromaFormat == 1 || sps.chromaFormat == 2 ? 2 : 1;
        int cropY = (sps.chromaFormat == 1 ? 2 : 1) * (sps.frameMbsOnly ? 1 : 2);
        int left = static_cast<int>(b.ue()), right = static_cast<int>(b.ue());
        int top = static_cast<int>(b.ue()), bottom = static_cast<int>(b.ue());
        width -= cropX * (left + right);
        height -= cropY * (top + bottom);
    }
    if (!b.ok() || width <= 0 || height <= 0 || sps.frameNumBits > 16 || sps.pocLsbBits > 16)
        return;
    VideoFormat f;
    f.width = width;
    f.height = height;
    f.bitDepth = bitDepth;
    f.interlaced = !sps.frameMbsOnly;
    f.profile = h264Profile(profile);
    f.level = levelText(level / 10, level % 10);
    if (b.flag()) { // VUI
        if (b.flag() && b.bits(8) == 255)
            b.skip(32);
        if (b.flag())
            b.flag();
        if (b.flag()) {
            b.skip(4);
            if (b.flag())
                b.skip(24);
        }
        if (b.flag()) {
            b.ue();
            b.ue();
        }
        if (b.flag()) {
            unsigned units = b.bits(32), scale = b.bits(32);
            if (b.ok() && units < 0x80000000u)
                setRate(f, scale, units * 2);
        }
    }
    m_sps[id] = sps;
    m_format = f;
}

bool VideoParser::parseH264(const std::uint8_t *d, std::size_t size, PictureInfo &info)
{
    bool spsHere = false, recovery = false;
    for (std::size_t at = nextStartCode(d, size, 0); at < size; at = nextStartCode(d, size, at)) {
        const int type = d[at] & 31;
        bool complete = false;
        std::size_t n = nalSize(d, size, at, complete);
        if (type == 1 || type == 2 || type == 5) {
            if (!complete && n < kSliceHeader)
                return false;
            BitReader b(d + at + 1, std::min(n, kSliceHeader) - 1);
            info.continues = b.ue() != 0;
            unsigned slice = b.ue() % 5;
            info.type = slice == 2 || slice == 4 ? 'I' : slice == 1 ? 'B' : 'P';
            int pps = static_cast<int>(b.ue());
            info.randomAccess = type == 5 || recovery || (spsHere && info.type == 'I');
            info.newSequence = type == 5;
            auto p = m_pps.find(pps);
            auto s = p == m_pps.end() ? m_sps.end() : m_sps.find(p->second.sps);
            if (s == m_sps.end())
                return true;
            const Sps &sps = s->second;
            if (sps.separatePlanes)
                b.skip(2);
            b.bits(sps.frameNumBits);
            bool field = false;
            if (!sps.frameMbsOnly && (field = b.flag()))
                b.flag();
            if (type == 5)
                b.ue();
            if (sps.pocType == 0) {
                std::int64_t lsb = b.bits(sps.pocLsbBits), max = std::int64_t{1} << sps.pocLsbBits;
                if (type == 5)
                    m_prevMsb = m_prevLsb = 0;
                std::int64_t msb = m_prevMsb;
                if (lsb < m_prevLsb && m_prevLsb - lsb >= max / 2)
                    msb += max;
                else if (lsb > m_prevLsb && lsb - m_prevLsb > max / 2)
                    msb -= max;
                if ((d[at] >> 5) & 3) { // reference picture
                    m_prevMsb = msb;
                    m_prevLsb = lsb;
                }
                info.order = msb + lsb;
                info.hasOrder = b.ok();
            }
            return true;
        }
        if (!complete && type != 9)
            return false; // more data is needed for this unit
        if (type == 7) {
            h264Sps(d + at, n);
            spsHere = true;
        } else if (type == 8) {
            BitReader b(d + at + 1, n - 1);
            int id = static_cast<int>(b.ue());
            Pps pps;
            pps.sps = static_cast<int>(b.ue());
            if (b.ok())
                m_pps[id] = pps;
        } else if (type == 6) {
            std::size_t i = at + 1;
            const std::size_t end = at + n;
            while (i + 2 < end) { // SEI messages
                unsigned payload = 0, length = 0;
                while (i < end && d[i] == 0xFF) {
                    payload += 255;
                    ++i;
                }
                payload += i < end ? d[i++] : 0;
                while (i < end && d[i] == 0xFF) {
                    length += 255;
                    ++i;
                }
                length += i < end ? d[i++] : 0;
                recovery = recovery || payload == 6;
                i += length;
            }
        }
    }
    return false;
}

namespace {

// profile_tier_level()
void hevcProfile(BitReader &b, int subLayers, VideoFormat *f)
{
    b.skip(2);
    const bool highTier = b.flag();
    int profile = static_cast<int>(b.bits(5));
    b.skip(32 + 4 + 43 + 1);
    int level = static_cast<int>(b.bits(8));
    if (f) {
        f->profile = profile == 1 ? "Main" : profile == 2 ? "Main 10" : profile == 3 ? "Main Still" : profile == 4 ? "RExt" : "";
        f->level = levelText(level / 30, level % 30 / 3);
        f->highTier = highTier;
    }
    bool profilePresent[8] = {}, levelPresent[8] = {};
    for (int i = 0; i < subLayers; ++i) {
        profilePresent[i] = b.flag();
        levelPresent[i] = b.flag();
    }
    if (subLayers > 0)
        for (int i = subLayers; i < 8; ++i)
            b.skip(2);
    for (int i = 0; i < subLayers; ++i)
        b.skip((profilePresent[i] ? 88 : 0) + (levelPresent[i] ? 8 : 0));
}

bool hevcShortTermSet(BitReader &b, int index, std::vector<int> &counts)
{
    bool predicted = index && b.flag();
    if (predicted) {
        b.flag();
        b.ue();
        int previous = counts[static_cast<std::size_t>(index) - 1], count = 0;
        for (int j = 0; j <= previous; ++j) {
            bool used = b.flag();
            if (used || b.flag())
                ++count;
        }
        counts.push_back(count);
    } else {
        int negative = static_cast<int>(b.ue()), positive = static_cast<int>(b.ue());
        if (negative > 16 || positive > 16)
            return false;
        for (int j = 0; j < negative + positive; ++j) {
            b.ue();
            b.flag();
        }
        counts.push_back(negative + positive);
    }
    return b.ok();
}

} // namespace

void VideoParser::hevcSps(const std::uint8_t *nal, std::size_t size)
{
    if (size < 4)
        return;
    BitReader b(nal + 2, size - 2);
    VideoFormat f;
    b.skip(4);
    int subLayers = static_cast<int>(b.bits(3));
    b.flag();
    hevcProfile(b, subLayers, &f);
    int id = static_cast<int>(b.ue());
    Sps sps;
    sps.chromaFormat = static_cast<int>(b.ue());
    if (sps.chromaFormat == 3)
        sps.separatePlanes = b.flag();
    f.width = static_cast<int>(b.ue());
    f.height = static_cast<int>(b.ue());
    if (b.flag()) {
        int cropX = sps.chromaFormat == 1 || sps.chromaFormat == 2 ? 2 : 1, cropY = sps.chromaFormat == 1 ? 2 : 1;
        int left = static_cast<int>(b.ue()), right = static_cast<int>(b.ue());
        int top = static_cast<int>(b.ue()), bottom = static_cast<int>(b.ue());
        f.width -= cropX * (left + right);
        f.height -= cropY * (top + bottom);
    }
    f.bitDepth = 8 + static_cast<int>(b.ue());
    b.ue();
    sps.pocLsbBits = 4 + static_cast<int>(b.ue());
    if (!b.ok() || f.width <= 0 || f.height <= 0 || sps.pocLsbBits > 16)
        return;
    m_sps[id] = sps;

    // Only for the frame rate in the VUI
    bool all = b.flag();
    for (int i = all ? 0 : subLayers; i <= subLayers; ++i) {
        b.ue();
        b.ue();
        b.ue();
    }
    for (int i = 0; i < 6; ++i)
        b.ue();
    if (b.flag() && b.flag()) { // scaling lists
        for (int sizeId = 0; sizeId < 4; ++sizeId)
            for (int m = 0; m < 6; m += sizeId == 3 ? 3 : 1) {
                if (!b.flag()) {
                    b.ue();
                } else {
                    if (sizeId > 1)
                        b.se();
                    for (int i = 0; i < std::min(64, 1 << (4 + (sizeId << 1))) && b.ok(); ++i)
                        b.se();
                }
            }
    }
    b.skip(2);
    if (b.flag()) {
        b.skip(8);
        b.ue();
        b.ue();
        b.flag();
    }
    unsigned sets = b.ue();
    std::vector<int> counts;
    bool ok = sets <= 64;
    for (unsigned i = 0; i < sets && ok; ++i)
        ok = hevcShortTermSet(b, static_cast<int>(i), counts);
    if (ok && b.flag()) {
        unsigned n = b.ue();
        for (unsigned i = 0; i < n && b.ok(); ++i)
            b.skip(sps.pocLsbBits + 1);
    }
    b.skip(2);
    if (ok && b.flag()) {
        if (b.flag() && b.bits(8) == 255)
            b.skip(32);
        if (b.flag())
            b.flag();
        if (b.flag()) {
            b.skip(4);
            if (b.flag())
                b.skip(24);
        }
        if (b.flag()) {
            b.ue();
            b.ue();
        }
        b.flag();
        f.interlaced = b.flag();
        b.flag();
        if (b.flag())
            for (int i = 0; i < 4; ++i)
                b.ue();
        if (b.flag()) {
            unsigned units = b.bits(32), scale = b.bits(32);
            if (b.ok())
                setRate(f, scale, units);
        }
    }
    m_format = f;
}

bool VideoParser::parseHevc(const std::uint8_t *d, std::size_t size, PictureInfo &info)
{
    for (std::size_t at = nextStartCode(d, size, 0); at < size; at = nextStartCode(d, size, at)) {
        const int type = (d[at] >> 1) & 63;
        bool complete = false;
        std::size_t n = nalSize(d, size, at, complete);
        if (type < 32) {
            if (!complete && n < kSliceHeader)
                return false;
            const bool irap = type >= 16 && type <= 23, idr = type == 19 || type == 20;
            info.randomAccess = irap;
            info.newSequence = idr || (type >= 16 && type <= 18);
            info.leadDecodable = type == 6 || type == 7;
            BitReader b(d + at + 2, std::min(n, kSliceHeader) - 2);
            bool firstSlice = b.flag();
            info.continues = !firstSlice;
            if (irap)
                b.flag();
            auto p = m_pps.find(static_cast<int>(b.ue()));
            auto s = p == m_pps.end() ? m_sps.end() : m_sps.find(p->second.sps);
            if (irap)
                info.type = 'I';
            if (!firstSlice || s == m_sps.end())
                return true;
            b.skip(p->second.extraBits);
            unsigned slice = b.ue();
            info.type = slice == 2 ? 'I' : slice == 1 ? 'P' : 'B';
            if (p->second.outputFlag)
                b.flag();
            if (s->second.separatePlanes)
                b.skip(2);
            std::int64_t lsb = 0, msb = 0;
            const std::int64_t max = std::int64_t{1} << s->second.pocLsbBits;
            if (!idr) {
                lsb = b.bits(s->second.pocLsbBits);
                if (!info.newSequence) {
                    msb = m_prevMsb;
                    if (lsb < m_prevLsb && m_prevLsb - lsb >= max / 2)
                        msb += max;
                    else if (lsb > m_prevLsb && lsb - m_prevLsb > max / 2)
                        msb -= max;
                }
            }
            const int temporalId = (d[at + 1] & 7) - 1;
            const bool leading = type >= 6 && type <= 9, notReference = type <= 14 && type % 2 == 0;
            if (temporalId == 0 && !leading && !notReference) {
                m_prevMsb = msb;
                m_prevLsb = lsb;
            }
            info.order = msb + lsb;
            info.hasOrder = b.ok();
            return true;
        }
        if (!complete && type != 35)
            return false;
        if (type == 33) {
            hevcSps(d + at, n);
        } else if (type == 34) {
            BitReader b(d + at + 2, n - 2);
            int id = static_cast<int>(b.ue());
            Pps pps;
            pps.sps = static_cast<int>(b.ue());
            pps.dependentSlices = b.flag();
            pps.outputFlag = b.flag();
            pps.extraBits = static_cast<int>(b.bits(3));
            if (b.ok())
                m_pps[id] = pps;
        }
    }
    return false;
}

bool VideoParser::parseMpeg2(const std::uint8_t *d, std::size_t size, PictureInfo &info)
{
    bool sequence = false, gop = false;
    for (std::size_t at = nextStartCode(d, size, 0); at < size; at = nextStartCode(d, size, at)) {
        const int code = d[at];
        const std::uint8_t *p = d + at + 1;
        const std::size_t left = size - at - 1;
        if (code == 0xB3) {
            if (left < 8)
                return false;
            static constexpr int rates[9][2] = {{0, 1}, {24000, 1001}, {24, 1}, {25, 1}, {30000, 1001}, {30, 1}, {50, 1}, {60000, 1001}, {60, 1}};
            VideoFormat f = m_format;
            f.width = (p[0] << 4) | (p[1] >> 4);
            f.height = ((p[1] & 15) << 8) | p[2];
            int rate = p[3] & 15;
            if (rate >= 1 && rate <= 8) {
                f.fpsNum = rates[rate][0];
                f.fpsDen = rates[rate][1];
            }
            m_format = f;
            sequence = true;
        } else if (code == 0xB5 && left >= 3 && (p[0] >> 4) == 1) {
            static const char *const profiles[8] = {"", "High", "Spatial", "SNR", "Main", "Simple", "", ""};
            int level = ((p[0] & 7) << 4 | (p[1] >> 4)) & 15;
            m_format.profile = profiles[p[0] & 7];
            m_format.level = level == 4 ? "High" : level == 6 ? "High 1440" : level == 8 ? "Main" : level == 10 ? "Low" : "";
            m_format.interlaced = !(p[1] & 0x08);
        } else if (code == 0xB8) {
            gop = true;
            m_closedGop = left >= 4 && (p[3] & 0x40);
        } else if (code == 0x00) {
            if (left < 2)
                return false;
            const int reference = (p[0] << 2) | (p[1] >> 6);
            const int type = (p[1] >> 3) & 7;
            info.type = type == 1 ? 'I' : type == 2 ? 'P' : 'B';
            info.leadDecodable = m_closedGop;
            info.randomAccess = info.type == 'I' && (sequence || gop);
            if (gop) { // temporal_reference counts from the start of the group
                m_gopBase += m_gopMax + 1;
                m_gopMax = -1;
            }
            m_gopMax = std::max<std::int64_t>(m_gopMax, reference);
            info.order = m_gopBase + reference;
            info.hasOrder = true;
            return true;
        }
    }
    return false;
}

bool audioFramesKnown(Codec codec)
{
    return codec == Codec::AacAdts || codec == Codec::AacLatm || codec == Codec::MpegAudio || codec == Codec::Ac3 || codec == Codec::Eac3;
}

namespace {

// Size of the frame that begins at p, 0 if none does
std::size_t audioFrameSize(Codec codec, const std::uint8_t *p, std::size_t n, AudioFormat &f)
{
    static constexpr int aacRates[16] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350, 0, 0, 0};
    switch (codec) {
    case Codec::AacAdts: {
        if (n < 7 || p[0] != 0xFF || (p[1] & 0xF6) != 0xF0)
            return 0;
        std::size_t size = ((p[3] & 3u) << 11) | (p[4] << 3) | (p[5] >> 5);
        int rate = aacRates[(p[2] >> 2) & 15];
        if (size < 7 || !rate)
            return 0;
        f.sampleRate = rate;
        int channels = ((p[2] & 1) << 2) | (p[3] >> 6);
        f.channels = channels == 7 ? 8 : channels;
        f.samplesPerFrame = 1024 * ((p[6] & 3) + 1);
        return size;
    }
    case Codec::AacLatm:
        if (n < 3 || p[0] != 0x56 || (p[1] & 0xE0) != 0xE0)
            return 0;
        return 3 + (((p[1] & 0x1Fu) << 8) | p[2]);
    case Codec::MpegAudio: {
        if (n < 4 || p[0] != 0xFF || (p[1] & 0xE0) != 0xE0)
            return 0;
        static constexpr int bitrates[5][16] = {
            {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0}, // MPEG-1 layer I
            {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0},    // II
            {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0},     // III
            {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0},    // MPEG-2 layer I
            {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0}};        // II and III
        static constexpr int rates[3] = {44100, 48000, 32000};
        const int version = (p[1] >> 3) & 3, layer = 4 - ((p[1] >> 1) & 3), rate = (p[2] >> 2) & 3;
        if (version == 1 || layer == 4 || rate == 3)
            return 0;
        const bool mpeg1 = version == 3;
        const int kbps = bitrates[mpeg1 ? layer - 1 : layer == 1 ? 3 : 4][p[2] >> 4];
        if (!kbps)
            return 0;
        const int sampleRate = rates[rate] / (mpeg1 ? 1 : version == 2 ? 2 : 4), padding = (p[2] >> 1) & 1;
        f.sampleRate = sampleRate;
        f.channels = (p[3] >> 6) == 3 ? 1 : 2;
        f.samplesPerFrame = layer == 1 ? 384 : layer == 3 && !mpeg1 ? 576 : 1152;
        if (layer == 1)
            return static_cast<std::size_t>((12000 * kbps / sampleRate + padding) * 4);
        return static_cast<std::size_t>(f.samplesPerFrame / 8 * 1000 * kbps / sampleRate + padding);
    }
    case Codec::Ac3:
    case Codec::Eac3: {
        if (n < 7 || p[0] != 0x0B || p[1] != 0x77)
            return 0;
        static constexpr int rates[3] = {48000, 44100, 32000};
        static constexpr int channels[8] = {2, 1, 2, 3, 3, 4, 4, 5};
        const int bsid = p[5] >> 3, fscod = p[4] >> 6;
        if (bsid <= 10) {
            static constexpr int kbps[19] = {32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512, 576, 640};
            const int code = p[4] & 63;
            if (fscod == 3 || code >= 38)
                return 0;
            const int rate = kbps[code >> 1];
            f.sampleRate = rates[fscod];
            f.channels = channels[p[6] >> 5];
            f.samplesPerFrame = 1536;
            int words = fscod == 0 ? rate * 2 : fscod == 2 ? rate * 3 : 320 * rate / 147 + (code & 1);
            return static_cast<std::size_t>(words * 2);
        }
        static constexpr int blocks[4] = {1, 2, 3, 6};
        const int numblks = (p[4] >> 4) & 3;
        f.sampleRate = fscod == 3 ? (numblks == 3 ? 0 : rates[numblks] / 2) : rates[fscod];
        f.channels = channels[(p[4] >> 1) & 7] + (p[4] & 1);
        f.samplesPerFrame = 256 * (fscod == 3 ? 6 : blocks[numblks]);
        return static_cast<std::size_t>((((p[2] & 7) << 8) | p[3]) + 1) * 2;
    }
    default: return 0;
    }
}

} // namespace

std::vector<AudioFrame> parseAudioFrames(Codec codec, const std::uint8_t *data, std::size_t size, AudioFormat &format)
{
    std::vector<AudioFrame> frames;
    std::size_t at = 0;
    bool synced = false;
    while (at < size) {
        AudioFormat f;
        std::size_t n = audioFrameSize(codec, data + at, size - at, f);
        // The first frame counts only when another one follows it
        if (n && !synced && at + n + 7 <= size) {
            AudioFormat next;
            if (!audioFrameSize(codec, data + at + n, size - at - n, next))
                n = 0;
        }
        if (!n) {
            ++at;
            synced = false;
            continue;
        }
        // Dependent E-AC-3 substreams belong to the frame before them
        if (codec == Codec::Eac3 && (data[at + 2] >> 6) == 1 && (data[at + 5] >> 3) > 10 && !frames.empty())
            frames.back().size += n;
        else {
            frames.push_back({at, n});
            if (f.sampleRate || !format.sampleRate)
                format = f;
        }
        synced = true;
        at += n;
    }
    return frames;
}

} // namespace tse
