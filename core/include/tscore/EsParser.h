// Reads as much of the elementary streams as editing needs: formats, picture types, picture
// order, places where decoding can start, and the frames of audio streams.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace tse {

enum class StreamKind { Video, Audio, Subtitle, Data };

enum class Codec {
    Unknown,
    Mpeg1Video, Mpeg2Video, Mpeg4Video, H264, Hevc, Vvc, Evc, Av1, Vc1, Avs, Avs2, Avs3, Jpeg2000, JpegXs,
    // Parts of a video that is in another stream: more views, layers or tiles
    Mpeg2View, H264Svc, H264Mvc, H264Mvcd, H264View, HevcTemporal, HevcLayer, HevcTiles, VvcTemporal, Lcevc, AuxVideo,
    MpegAudio, AacAdts, AacLatm, Mpeg4Audio, MpegH, Ac3, Eac3, Ac4, TrueHd, Dts, Lpcm, Opus, AvsAudio, Smpte302,
    DvbSubtitle, Teletext, TimedText, PgsSubtitle, Scte35, Id3, Klv, Temi, Mpeg4Sl, Ipmp, Auxiliary, PrivateSections, PrivateData,
    Ecm, Emm // keys of encrypted programs; they are not in the list of streams
};

const char *codecName(Codec codec);
StreamKind codecKind(Codec codec);
bool codecUsesSections(Codec codec);
bool codecIsLayer(Codec codec); // cannot be decoded without the video it belongs to
// From the stream type in the PMT and its descriptors
Codec codecFromPmt(int streamType, const std::vector<std::uint8_t> &descriptors, const std::vector<std::uint8_t> &programDescriptors);

struct VideoFormat
{
    int width = 0;
    int height = 0;
    int fpsNum = 0; // 0: not in the stream
    int fpsDen = 1;
    int bitDepth = 8;
    bool interlaced = false;
    std::string profile;
    std::string level;
    bool highTier = false; // H.265
    double fps() const { return fpsNum ? static_cast<double>(fpsNum) / fpsDen : 0; }
};

struct AudioFormat
{
    int sampleRate = 0;
    int channels = 0;
    int samplesPerFrame = 0;
};

struct PictureInfo
{
    bool randomAccess = false;
    char type = '?';       // I, P or B
    bool hasOrder = false;
    std::int64_t order = 0; // display order, only comparable within a sequence
    bool newSequence = false; // display order starts again here
    bool continues = false;     // the data begins within a picture
    bool leadDecodable = false; // even if shown before its key frame, it does not need the group before
};

class VideoParser
{
public:
    explicit VideoParser(Codec codec = Codec::Unknown) : m_codec(codec) {}
    // Data from the start of an access unit. False while the first picture has not been found yet.
    bool parse(const std::uint8_t *data, std::size_t size, PictureInfo &info);
    bool supported() const { return m_codec >= Codec::Mpeg1Video && m_codec <= Codec::JpegXs && m_codec != Codec::Mpeg4Video; }
    const VideoFormat &format() const { return m_format; }

private:
    struct Sps
    {
        int frameNumBits = 4, pocType = 0, pocLsbBits = 4;
        bool frameMbsOnly = true, separatePlanes = false;
        int chromaFormat = 1;
    };
    struct Pps
    {
        int sps = 0, extraBits = 0;
        bool dependentSlices = false, outputFlag = false;
    };

    bool parseH264(const std::uint8_t *data, std::size_t size, PictureInfo &info);
    bool parseHevc(const std::uint8_t *data, std::size_t size, PictureInfo &info);
    bool parseVvc(const std::uint8_t *data, std::size_t size, PictureInfo &info);
    bool parseMpeg2(const std::uint8_t *data, std::size_t size, PictureInfo &info);
    bool parseEvc(const std::uint8_t *data, std::size_t size, PictureInfo &info);
    bool parseAv1(const std::uint8_t *data, std::size_t size, PictureInfo &info);
    bool parseVc1(const std::uint8_t *data, std::size_t size, PictureInfo &info);
    bool parseAvs(const std::uint8_t *data, std::size_t size, PictureInfo &info);
    bool parseJpeg(const std::uint8_t *data, std::size_t size, PictureInfo &info);
    void vvcSps(const std::uint8_t *nal, std::size_t size);
    void av1Sequence(const std::uint8_t *obu, std::size_t size, bool escaped);
    void h264Sps(const std::uint8_t *nal, std::size_t size);
    void hevcSps(const std::uint8_t *nal, std::size_t size);

    Codec m_codec;
    VideoFormat m_format;
    std::map<int, Sps> m_sps;
    std::map<int, Pps> m_pps;
    std::int64_t m_prevMsb = 0;
    std::int64_t m_prevLsb = 0;
    std::int64_t m_gopBase = 0;
    std::int64_t m_gopMax = -1;
    bool m_interlaced = false, m_reducedStill = false, m_closedGop = false; // needed to read the picture headers
};

// The data of an access unit as decoders expect it: without what is only added for transport
// streams (start codes of AV1, the header of JPEG XS)
std::vector<std::uint8_t> decoderData(Codec codec, const std::uint8_t *data, std::size_t size);
// Headers that a decoder needs before the first picture, from the start of a key frame (VC-1)
std::vector<std::uint8_t> decoderSetup(Codec codec, const std::uint8_t *data, std::size_t size);

struct AudioFrame
{
    std::size_t offset = 0;
    std::size_t size = 0;
};

// True for codecs whose frames parseAudioFrames() can find
bool audioFramesKnown(Codec codec);
// All frames that begin in the data. The last one may be longer than the data.
std::vector<AudioFrame> parseAudioFrames(Codec codec, const std::uint8_t *data, std::size_t size, AudioFormat &format);

} // namespace tse
