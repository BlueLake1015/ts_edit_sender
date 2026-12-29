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
    Unknown, Mpeg1Video, Mpeg2Video, Mpeg4Video, H264, Hevc, Vvc, Avs,
    MpegAudio, AacAdts, AacLatm, Ac3, Eac3, Dts, Lpcm, Opus, Smpte302,
    DvbSubtitle, Teletext, PgsSubtitle, Scte35, Id3, Klv, PrivateSections, PrivateData
};

const char *codecName(Codec codec);
StreamKind codecKind(Codec codec);
bool codecUsesSections(Codec codec);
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
};

class VideoParser
{
public:
    explicit VideoParser(Codec codec = Codec::Unknown) : m_codec(codec) {}
    // Data from the start of an access unit. False while the first picture has not been found yet.
    bool parse(const std::uint8_t *data, std::size_t size, PictureInfo &info);
    bool supported() const { return m_codec == Codec::H264 || m_codec == Codec::Hevc || m_codec == Codec::Vvc || m_codec == Codec::Mpeg2Video || m_codec == Codec::Mpeg1Video; }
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
};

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
