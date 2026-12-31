#include "FramePreview.h"

#ifdef TSE_WITH_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libswscale/swscale.h>
}
#endif

#include <algorithm>
#include <memory>

FramePreview::FramePreview(QObject *parent) : QObject(parent)
{
#ifdef TSE_WITH_FFMPEG
    av_log_set_level(AV_LOG_QUIET); // pictures at a cut may lack references; that is shown, not logged
    m_thread = std::thread([this] { run(); });
#endif
}

FramePreview::~FramePreview()
{
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
    }
    m_wake.notify_all();
    if (m_thread.joinable())
        m_thread.join();
}

bool FramePreview::available()
{
#ifdef TSE_WITH_FFMPEG
    return true;
#else
    return false;
#endif
}

void FramePreview::request(const tse::FileIndexPtr &file, int program, std::size_t unit)
{
    if (!available())
        return;
    {
        std::lock_guard lock(m_mutex);
        m_next = {file, program, unit};
        m_waiting = true;
    }
    m_wake.notify_all();
}

bool FramePreview::superseded()
{
    std::lock_guard lock(m_mutex);
    return m_waiting || m_stop;
}

void FramePreview::run()
{
    while (true) {
        Request r;
        {
            std::unique_lock lock(m_mutex);
            m_wake.wait(lock, [&] { return m_waiting || m_stop; });
            if (m_stop)
                return;
            r = std::move(m_next);
            m_next = {};
            m_waiting = false;
        }
        QImage image = decode(r);
        if (!superseded())
            emit decoded(image, QString::fromStdString(r.file->path), r.program, r.unit);
    }
}

#ifndef TSE_WITH_FFMPEG
QImage FramePreview::decode(const Request &) { return {}; }
#else

namespace {

struct Free
{
    void operator()(AVCodecContext *p) const { avcodec_free_context(&p); }
    void operator()(AVFrame *p) const { av_frame_free(&p); }
    void operator()(AVPacket *p) const { av_packet_free(&p); }
    void operator()(SwsContext *p) const { sws_freeContext(p); }
};

// Codecs that not every FFmpeg from 6.1 on knows
AVCodecID byName(const char *name)
{
    const AVCodecDescriptor *d = avcodec_descriptor_get_by_name(name);
    return d ? d->id : AV_CODEC_ID_NONE;
}

AVCodecID codecId(tse::Codec codec)
{
    switch (codec) {
    case tse::Codec::Mpeg1Video: return AV_CODEC_ID_MPEG1VIDEO;
    case tse::Codec::Mpeg2Video: return AV_CODEC_ID_MPEG2VIDEO;
    case tse::Codec::Mpeg4Video: return AV_CODEC_ID_MPEG4;
    case tse::Codec::H264: return AV_CODEC_ID_H264;
    case tse::Codec::Hevc: return AV_CODEC_ID_HEVC;
    case tse::Codec::Vvc: return AV_CODEC_ID_VVC;
    case tse::Codec::Evc: return byName("evc");
    case tse::Codec::Av1: return AV_CODEC_ID_AV1;
    case tse::Codec::Vc1: return AV_CODEC_ID_VC1;
    case tse::Codec::Avs: return AV_CODEC_ID_CAVS;
    case tse::Codec::Avs2: return AV_CODEC_ID_AVS2;
    case tse::Codec::Avs3: return AV_CODEC_ID_AVS3;
    case tse::Codec::Jpeg2000: return AV_CODEC_ID_JPEG2000;
    case tse::Codec::JpegXs: return byName("jpegxs");
    default: return AV_CODEC_ID_NONE;
    }
}

QImage toImage(const AVFrame *f)
{
    constexpr int kWidth = 960;
    double aspect = f->sample_aspect_ratio.num ? av_q2d(f->sample_aspect_ratio) : 1;
    if (aspect < 0.2 || aspect > 5)
        aspect = 1;
    const double shown = f->width * aspect;
    const double scale = std::min(1.0, kWidth / shown);
    const int width = std::max(2, static_cast<int>(shown * scale + 0.5)), height = std::max(2, static_cast<int>(f->height * scale + 0.5));
    std::unique_ptr<SwsContext, Free> sws(sws_getContext(f->width, f->height, static_cast<AVPixelFormat>(f->format), width, height, AV_PIX_FMT_RGB32,
                                                         SWS_BICUBIC, nullptr, nullptr, nullptr));
    if (!sws)
        return {};
    const int space = f->colorspace == AVCOL_SPC_UNSPECIFIED ? (f->height > 576 ? SWS_CS_ITU709 : SWS_CS_ITU601) : static_cast<int>(f->colorspace);
    sws_setColorspaceDetails(sws.get(), sws_getCoefficients(space), f->color_range == AVCOL_RANGE_JPEG, sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
    QImage image(width, height, QImage::Format_RGB32);
    std::uint8_t *data[4] = {image.bits(), nullptr, nullptr, nullptr};
    int stride[4] = {static_cast<int>(image.bytesPerLine()), 0, 0, 0};
    sws_scale(sws.get(), f->data, f->linesize, 0, f->height, data, stride);
    return image;
}

} // namespace

QImage FramePreview::decode(const Request &r)
{
    const tse::ProgramInfo &program = r.file->programs[static_cast<std::size_t>(r.program)];
    const tse::StreamInfo *s = program.referenceStream();
    if (!s || s->kind != tse::StreamKind::Video || r.unit >= s->units.size())
        return {};
    const AVCodec *codec = avcodec_find_decoder(codecId(s->codec));
    std::unique_ptr<AVCodecContext, Free> context(codec ? avcodec_alloc_context3(codec) : nullptr);
    if (!context)
        return {};
    context->thread_count = 4;
    context->thread_type = FF_THREAD_SLICE;
    tse::TsReader reader;
    std::string error;
    if (!reader.open(r.file->path, r.file->packetSize, r.file->runs, error))
        return {};

    const std::int64_t wanted = s->units[r.unit].pts;
    std::size_t first = r.unit; // decoding starts at the key frame before
    while (first > 0 && !s->units[first].randomAccess())
        --first;
    if (r.unit > first && wanted < s->units[first].pts && first > 0) { // shown before that key frame: needs the group before
        --first;
        while (first > 0 && !s->units[first].randomAccess())
            --first;
    }
    std::vector<std::uint8_t> pes;
    if (tse::readPes(reader, s->pid, s->units[first], pes)) {
        const std::size_t header = std::min<std::size_t>(s->units[first].headerSize, pes.size());
        const std::vector<std::uint8_t> setup = tse::decoderSetup(s->codec, pes.data() + header, pes.size() - header);
        if (!setup.empty()) {
            context->extradata = static_cast<std::uint8_t *>(av_mallocz(setup.size() + AV_INPUT_BUFFER_PADDING_SIZE));
            if (!context->extradata)
                return {};
            std::copy(setup.begin(), setup.end(), context->extradata);
            context->extradata_size = static_cast<int>(setup.size());
        }
    }
    if (avcodec_open2(context.get(), codec, nullptr) < 0)
        return {};
    std::unique_ptr<AVFrame, Free> frame(av_frame_alloc()), best(av_frame_alloc());
    std::unique_ptr<AVPacket, Free> packet(av_packet_alloc());
    bool found = false;
    auto receive = [&] {
        while (avcodec_receive_frame(context.get(), frame.get()) == 0) {
            if (!found && (frame->pts <= wanted || !best->width)) {
                av_frame_unref(best.get());
                av_frame_move_ref(best.get(), frame.get());
                found = best->pts == wanted;
            }
            av_frame_unref(frame.get());
        }
    };
    for (std::size_t i = first; i <= r.unit && !found; ++i) {
        const tse::PesUnit &u = s->units[i];
        if (superseded())
            return {};
        // What is not needed for the wanted picture is skipped where that is known
        if (u.type == 'B' && i != r.unit && s->codec == tse::Codec::Mpeg2Video)
            continue;
        if (!tse::readPes(reader, s->pid, u, pes) || pes.size() <= u.headerSize)
            continue;
        const std::vector<std::uint8_t> data = tse::decoderData(s->codec, pes.data() + u.headerSize, pes.size() - u.headerSize);
        if (av_new_packet(packet.get(), static_cast<int>(data.size())) < 0)
            break;
        std::copy(data.begin(), data.end(), packet->data);
        packet->pts = u.pts;
        packet->dts = u.dts;
        avcodec_send_packet(context.get(), packet.get());
        av_packet_unref(packet.get());
        receive();
    }
    avcodec_send_packet(context.get(), nullptr);
    receive();
    return best->width ? toImage(best.get()) : QImage();
}
#endif
