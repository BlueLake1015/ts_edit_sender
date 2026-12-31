// Headers of H.266, EVC, AV1, VC-1, AVS and the JPEG codecs: picture size, and where decoding can start
#include "BitReader.h"
#include "tscore/EsParser.h"

namespace tse {

namespace {

constexpr int kRates[9][2] = {{0, 1}, {24000, 1001}, {24, 1}, {25, 1}, {30000, 1001}, {30, 1}, {50, 1}, {60000, 1001}, {60, 1}};

std::uint32_t read32(const std::uint8_t *p) { return (std::uint32_t{p[0]} << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

bool hasTag(const std::uint8_t *d, std::size_t size, std::size_t at, const char *tag) { return at + 4 <= size && std::memcmp(d + at, tag, 4) == 0; }

bool plausible(unsigned width, unsigned height) { return width >= 16 && height >= 16 && width <= 32768 && height <= 32768; }

// ---- AV1 ----

struct Obu
{
    int type = 0;
    std::uint8_t header[2] = {};
    std::size_t headerSize = 0;
    const std::uint8_t *data = nullptr; // behind the header and the length
    std::size_t size = 0;
    bool complete = false;
};

bool startsWithCode(const std::uint8_t *d, std::size_t size) { return size >= 3 && d[0] == 0 && d[1] == 0 && d[2] == 1; }

// Calls f(obu) until it returns false. In transport streams each OBU has a start code and escaped
// bytes; some programs write them as in a file, one after the other.
template <typename F>
void forEachObu(const std::uint8_t *d, std::size_t size, F f)
{
    const bool codes = startsWithCode(d, size);
    for (std::size_t at = codes ? 3 : 0; at < size;) {
        Obu o;
        bool complete = true;
        const std::size_t whole = codes ? nalSize(d, size, at, complete) : size - at;
        const std::uint8_t *p = d + at;
        o.type = (p[0] >> 3) & 15;
        o.headerSize = p[0] & 4 ? 2 : 1;
        const bool hasSize = (p[0] & 2) != 0;
        if (whole <= o.headerSize)
            return;
        std::copy_n(p, o.headerSize, o.header);
        std::size_t n = o.headerSize, length = 0;
        for (int i = 0; hasSize && i < 8; ++i) {
            if (n >= whole)
                return;
            const std::uint8_t b = p[n++];
            length |= std::size_t{b & 0x7Fu} << (7 * i);
            if (!(b & 0x80))
                break;
        }
        o.data = p + n;
        o.size = whole - n;
        o.complete = complete;
        if (!codes && hasSize) {
            o.complete = length <= o.size;
            o.size = std::min(length, o.size);
        }
        if (!f(o))
            return;
        if (!codes && (!hasSize || !o.complete))
            return;
        at = codes ? nextStartCode(d, size, at) : at + n + length;
    }
}

} // namespace

// ---- H.266 ----

void VideoParser::vvcSps(const std::uint8_t *nal, std::size_t size)
{
    BitReader b(nal + 2, size - 2);
    b.skip(8);
    const int sublayers = static_cast<int>(b.bits(3));
    const unsigned chroma = b.bits(2);
    b.skip(2);
    int level = 0;
    if (b.flag()) { // profile_tier_level()
        b.skip(8);
        level = static_cast<int>(b.bits(8));
        b.skip(2);
        if (b.flag()) {
            b.skip(71);
            b.skip(static_cast<int>(b.bits(8)));
        }
        b.align();
        int present = 0;
        for (int i = 0; i < sublayers; ++i)
            present += b.flag();
        b.align();
        b.skip(8 * present);
        b.skip(32 * static_cast<int>(b.bits(8)));
    }
    b.flag();
    if (b.flag())
        b.flag();
    unsigned width = b.ue(), height = b.ue();
    if (b.flag()) { // conformance window
        const unsigned x = chroma == 1 || chroma == 2 ? 2 : 1, y = chroma == 1 ? 2 : 1;
        const unsigned left = b.ue(), right = b.ue(), top = b.ue(), bottom = b.ue();
        width -= std::min(width, x * (left + right));
        height -= std::min(height, y * (top + bottom));
    }
    if (!b.ok() || !plausible(width, height))
        return;
    m_format.width = static_cast<int>(width);
    m_format.height = static_cast<int>(height);
    if (level)
        m_format.level = levelText(level / 16, level % 16 / 3);
}

bool VideoParser::parseVvc(const std::uint8_t *d, std::size_t size, PictureInfo &info)
{
    for (std::size_t at = nextStartCode(d, size, 0); at + 1 < size; at = nextStartCode(d, size, at)) {
        const int type = d[at + 1] >> 3;
        if (type < 12) {
            info.randomAccess = type >= 7 && type <= 10;
            info.leadDecodable = type == 2;
            info.type = info.randomAccess ? 'I' : 'P';
            return true;
        }
        if (type == 15) {
            bool complete = false;
            const std::size_t n = nalSize(d, size, at, complete);
            if (!complete)
                return false;
            vvcSps(d + at, n);
        }
    }
    return false;
}

// ---- EVC: each NAL unit follows its length, there are no start codes ----

bool VideoParser::parseEvc(const std::uint8_t *d, std::size_t size, PictureInfo &info)
{
    for (std::size_t at = 0; at + 6 <= size;) {
        const std::uint8_t *nal = d + at + 4;
        const std::size_t n = read32(d + at);
        const int type = (nal[0] >> 1) - 1;
        if (n < 2 || (nal[0] & 0x80))
            return false;
        if (type == 0 || type == 1) {
            info.randomAccess = type == 1;
            info.type = type == 1 ? 'I' : 'P';
            return true;
        }
        if (n > size - at - 4)
            return false;
        if (type == 24) {
            BitReader b(nal + 2, n - 2, false);
            b.ue();
            const int profile = static_cast<int>(b.bits(8)), level = static_cast<int>(b.bits(8));
            b.skip(64);
            b.ue();
            const unsigned width = b.ue(), height = b.ue(), depth = b.ue();
            if (b.ok() && plausible(width, height) && depth <= 8) {
                m_format.width = static_cast<int>(width);
                m_format.height = static_cast<int>(height);
                m_format.bitDepth = 8 + static_cast<int>(depth);
                m_format.profile = profile == 0 ? "Baseline" : profile == 1 ? "Main" : "";
                m_format.level = levelText(level / 30, level % 30 / 3);
            }
        }
        at += 4 + n;
    }
    return false;
}

// ---- AV1 ----

void VideoParser::av1Sequence(const std::uint8_t *obu, std::size_t size, bool escaped)
{
    BitReader b(obu, size, escaped);
    VideoFormat f = m_format;
    const unsigned profile = b.bits(3);
    b.flag();
    const bool reduced = b.flag();
    unsigned level = 0;
    if (reduced) {
        level = b.bits(5);
    } else {
        bool model = false;
        int delayBits = 0;
        if (b.flag()) { // timing
            const unsigned units = b.bits(32), scale = b.bits(32);
            if (b.flag()) {
                const unsigned ticks = b.ue() + 1;
                if (units && ticks <= 0xFFFFFFFFu / units)
                    setRate(f, scale, units * ticks);
            }
            model = b.flag();
            if (model) {
                delayBits = static_cast<int>(b.bits(5)) + 1;
                b.skip(42);
            }
        }
        const bool displayDelay = b.flag();
        const unsigned points = b.bits(5) + 1;
        for (unsigned i = 0; i < points; ++i) {
            b.skip(12);
            const unsigned l = b.bits(5);
            if (i == 0)
                level = l;
            if (l > 7)
                b.flag();
            if (model && b.flag())
                b.skip(2 * delayBits + 1);
            if (displayDelay && b.flag())
                b.skip(4);
        }
    }
    const int widthBits = static_cast<int>(b.bits(4)) + 1, heightBits = static_cast<int>(b.bits(4)) + 1;
    const unsigned width = b.bits(widthBits) + 1, height = b.bits(heightBits) + 1;
    if (!b.ok() || !plausible(width, height))
        return;
    f.width = static_cast<int>(width);
    f.height = static_cast<int>(height);
    f.profile = profile == 0 ? "Main" : profile == 1 ? "High" : "Professional";
    f.level = level < 31 ? levelText(2 + static_cast<int>(level / 4), static_cast<int>(level % 4)) : "";
    if (!reduced && b.flag())
        b.skip(7); // frame numbers
    b.skip(3);
    if (!reduced) {
        b.skip(4);
        const bool order = b.flag();
        if (order)
            b.skip(2);
        const bool chooseTools = b.flag();
        const bool tools = chooseTools || b.flag();
        if (tools && !b.flag())
            b.flag();
        if (order)
            b.skip(3);
    }
    b.skip(3);
    const bool high = b.flag(), twelve = profile == 2 && high && b.flag();
    if (b.ok())
        f.bitDepth = twelve ? 12 : high ? 10 : 8;
    m_format = f;
    m_reducedStill = reduced;
}

bool VideoParser::parseAv1(const std::uint8_t *d, std::size_t size, PictureInfo &info)
{
    const bool escaped = startsWithCode(d, size);
    bool sequence = false, found = false;
    forEachObu(d, size, [&](const Obu &o) {
        if (o.type == 1) {
            if (!o.complete && o.size < 64)
                return false;
            av1Sequence(o.data, o.size, escaped);
            sequence = true;
        } else if ((o.type == 3 || o.type == 6) && o.size) {
            BitReader b(o.data, std::min<std::size_t>(o.size, 8), escaped);
            if (!m_reducedStill && b.flag()) { // shows a picture that is there already
                info.type = 'P';
                found = true;
                return false;
            }
            const unsigned type = m_reducedStill ? 0 : b.bits(2);
            // Key frames; with a delayed one (not shown at once) decoding can start, too
            info.randomAccess = sequence && type == 0;
            info.type = type == 0 || type == 2 ? 'I' : 'P';
            found = true;
            return false;
        }
        return true;
    });
    return found;
}

// ---- VC-1 ----

bool VideoParser::parseVc1(const std::uint8_t *d, std::size_t size, PictureInfo &info)
{
    bool entry = false;
    for (std::size_t at = nextStartCode(d, size, 0); at < size; at = nextStartCode(d, size, at)) {
        const int code = d[at];
        bool complete = false;
        const std::size_t n = nalSize(d, size, at, complete);
        if (code == 0x0F) {
            if (!complete)
                return false;
            BitReader b(d + at + 1, n - 1);
            if (b.bits(2) != 3) // only the advanced profile has these headers
                continue;
            VideoFormat f = m_format;
            const int level = static_cast<int>(b.bits(3));
            b.skip(11);
            const unsigned width = (b.bits(12) + 1) * 2, height = (b.bits(12) + 1) * 2;
            b.flag();
            m_interlaced = b.flag();
            b.skip(4);
            if (b.flag()) { // for the display
                b.skip(28);
                if (b.flag() && b.bits(4) == 15)
                    b.skip(16);
                if (b.flag()) {
                    if (b.flag()) {
                        setRate(f, b.bits(16) + 1, 32);
                    } else {
                        static constexpr unsigned rates[8] = {0, 24, 25, 30, 50, 60, 48, 72};
                        const unsigned rate = b.bits(8), divisor = b.bits(4);
                        if (rate < 8 && (divisor == 1 || divisor == 2))
                            setRate(f, rates[rate] * 1000, divisor == 2 ? 1001 : 1000);
                    }
                }
            }
            if (plausible(width, height)) {
                f.width = static_cast<int>(width);
                f.height = static_cast<int>(height);
                f.interlaced = m_interlaced;
                f.profile = "Advanced";
                f.level = std::to_string(level);
                m_format = f;
            }
        } else if (code == 0x0E) {
            entry = true;
        } else if (code == 0x0D) {
            if (n < 4 && !complete)
                return false;
            BitReader b(d + at + 1, std::min<std::size_t>(n - 1, 8));
            const bool fields = m_interlaced && b.flag() && b.flag();
            if (fields) {
                const unsigned type = b.bits(3);
                info.type = type < 2 ? 'I' : type < 4 ? 'P' : 'B';
            } else {
                int ones = 0;
                while (ones < 4 && b.flag())
                    ++ones;
                info.type = ones == 0 || ones == 4 ? 'P' : ones == 2 ? 'I' : 'B';
            }
            info.randomAccess = entry && info.type == 'I';
            return true;
        }
    }
    return false;
}

// ---- AVS, AVS2, AVS3 ----

bool VideoParser::parseAvs(const std::uint8_t *d, std::size_t size, PictureInfo &info)
{
    bool sequence = false;
    for (std::size_t at = nextStartCode(d, size, 0); at < size; at = nextStartCode(d, size, at)) {
        const int code = d[at];
        if (code == 0xB0) {
            if (size - at < 12)
                return false;
            sequence = true;
            if (m_codec == Codec::Avs3)
                continue; // its header is not read
            BitReader b(d + at + 1, 11, false);
            const unsigned profile = b.bits(8);
            b.skip(8);
            const bool progressive = b.flag();
            if (m_codec == Codec::Avs2)
                b.flag();
            const unsigned width = b.bits(14), height = b.bits(14);
            b.skip(5);
            unsigned depth = 1;
            if (m_codec == Codec::Avs2 && profile == 0x22)
                depth = b.bits(3);
            b.skip(4);
            const unsigned rate = b.bits(4);
            if (!plausible(width, height))
                continue;
            m_format.width = static_cast<int>(width);
            m_format.height = static_cast<int>(height);
            m_format.interlaced = !progressive;
            m_format.bitDepth = depth == 2 ? 10 : 8;
            if (rate >= 1 && rate <= 8) {
                m_format.fpsNum = kRates[rate][0];
                m_format.fpsDen = kRates[rate][1];
            }
        } else if (code == 0xB3 || code == 0xB6) {
            info.type = code == 0xB3 ? 'I' : 'P';
            info.randomAccess = code == 0xB3 && sequence;
            return true;
        }
    }
    return false;
}

// ---- JPEG 2000 and JPEG XS: every picture stands alone ----

bool VideoParser::parseJpeg(const std::uint8_t *d, std::size_t size, PictureInfo &info)
{
    const bool xs = m_codec == Codec::JpegXs;
    info.type = 'I';
    info.randomAccess = true;
    VideoFormat f = m_format;
    bool found = false;
    if (xs && size >= 16 && hasTag(d, size, 4, "jxes")) {
        const unsigned mode = d[12] >> 6, divisor = d[12] & 63;
        f.interlaced = mode != 0;
        if (divisor == 1 || divisor == 2)
            setRate(f, ((d[14] << 8) | d[15]) * 1000u, divisor == 2 ? 1001 : 1000);
    } else if (!xs && size >= 30 && hasTag(d, size, 0, "elsm") && hasTag(d, size, 4, "frat")) {
        setRate(f, static_cast<unsigned>((d[10] << 8) | d[11]), static_cast<unsigned>((d[8] << 8) | d[9]));
        f.interlaced = hasTag(d, size, 24, "fiel") && d[28] == 2;
    }
    for (std::size_t i = 0; i + 24 < size && i < 4096; ++i) {
        unsigned width = 0, height = 0;
        if (xs && d[i] == 0xFF && d[i + 1] == 0x12) {
            width = static_cast<unsigned>((d[i + 12] << 8) | d[i + 13]);
            height = static_cast<unsigned>((d[i + 14] << 8) | d[i + 15]);
        } else if (!xs && d[i] == 0xFF && d[i + 1] == 0x4F && d[i + 2] == 0xFF && d[i + 3] == 0x51) {
            width = read32(d + i + 8) - read32(d + i + 16);
            height = read32(d + i + 12) - read32(d + i + 20);
        } else {
            continue;
        }
        if (plausible(width, height)) {
            f.width = static_cast<int>(width);
            f.height = static_cast<int>(height) * (f.interlaced ? 2 : 1);
            found = true;
        }
        break;
    }
    if (found)
        m_format = f;
    return found || size >= 256; // enough for all headers
}

// ---- For decoders ----

std::vector<std::uint8_t> decoderData(Codec codec, const std::uint8_t *d, std::size_t size)
{
    std::vector<std::uint8_t> out;
    if (codec == Codec::Av1 && startsWithCode(d, size)) {
        out.reserve(size + 16);
        forEachObu(d, size, [&](const Obu &o) {
            std::vector<std::uint8_t> data;
            data.reserve(o.size);
            int zeros = 0;
            for (std::size_t i = 0; i < o.size; ++i) {
                if (zeros >= 2 && o.data[i] == 3) {
                    zeros = 0;
                    continue;
                }
                zeros = o.data[i] ? 0 : zeros + 1;
                data.push_back(o.data[i]);
            }
            out.push_back(static_cast<std::uint8_t>(o.header[0] | 2)); // with a length
            if (o.headerSize == 2)
                out.push_back(o.header[1]);
            std::size_t n = data.size();
            do {
                out.push_back(static_cast<std::uint8_t>((n & 0x7F) | (n > 0x7F ? 0x80 : 0)));
                n >>= 7;
            } while (n);
            out.insert(out.end(), data.begin(), data.end());
            return true;
        });
        return out;
    }
    const std::size_t header = codec == Codec::JpegXs && size > 8 && hasTag(d, size, 4, "jxes") ? read32(d) : 0;
    out.assign(d + (header < size ? header : 0), d + size);
    return out;
}

std::vector<std::uint8_t> decoderSetup(Codec codec, const std::uint8_t *d, std::size_t size)
{
    if (codec != Codec::Vc1)
        return {};
    std::size_t begin = size;
    for (std::size_t at = nextStartCode(d, size, 0); at < size; at = nextStartCode(d, size, at)) {
        if (d[at] == 0x0F)
            begin = at - 3;
        else if (d[at] == 0x0D && begin < at)
            return std::vector<std::uint8_t>(d + begin, d + at - 3);
    }
    return {};
}

} // namespace tse
