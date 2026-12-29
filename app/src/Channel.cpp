#include "Channel.h"

#include "Document.h"
#include "MediaLibrary.h"
#include "RateBox.h"
#include "Util.h"
#include "tscore/FileSource.h"

#include <QJsonArray>

QJsonObject ChannelConfig::toJson() const
{
    QJsonObject o;
    o["name"] = name;
    o["timeline"] = timeline;
    o["files"] = QJsonArray::fromStringList(files);
    o["mode"] = mode == Rebuild ? "rebuild" : mode == Original ? "original" : "continuous";
    o["loop"] = loop;
    o["rate"] = rate == tse::RateMode::Constant ? "cbr" : rate == tse::RateMode::Variable ? "vbr" : "source";
    o["bitrate"] = static_cast<double>(bitrate);
    o["protocol"] = destination.rtp ? "rtp" : "udp";
    o["host"] = qs(destination.host);
    o["port"] = destination.port;
    o["interface"] = qs(destination.interfaceAddress);
    o["ttl"] = destination.ttl;
    o["dscp"] = destination.dscp;
    o["packetsPerDatagram"] = destination.packetsPerDatagram;
    return o;
}

ChannelConfig ChannelConfig::fromJson(const QJsonObject &o)
{
    ChannelConfig c;
    c.name = o["name"].toString();
    c.timeline = o["timeline"].toBool();
    for (const QJsonValue &v : o["files"].toArray())
        c.files << v.toString();
    const QString mode = o["mode"].toString();
    c.mode = mode == "rebuild" ? Rebuild : mode == "original" ? Original : Continuous;
    c.loop = o["loop"].toBool(true);
    if (const QString rate = o["rate"].toString(); !rate.isEmpty())
        c.rate = rate == "cbr" ? tse::RateMode::Constant : rate == "vbr" ? tse::RateMode::Variable : tse::RateMode::Source;
    else if (c.mode == Rebuild) // projects from before every mode had it
        c.rate = o["constantRate"].toBool(true) ? tse::RateMode::Constant : tse::RateMode::Variable;
    c.bitrate = static_cast<std::int64_t>(o["bitrate"].toDouble());
    c.destination.rtp = o["protocol"].toString() != "udp";
    c.destination.host = o["host"].toString().toStdString();
    c.destination.port = o["port"].toInt(1234);
    c.destination.interfaceAddress = o["interface"].toString().toStdString();
    c.destination.ttl = o["ttl"].toInt(16);
    c.destination.dscp = o["dscp"].toInt(0);
    c.destination.packetsPerDatagram = o["packetsPerDatagram"].toInt(7);
    return c;
}

QString ChannelConfig::address() const
{
    const QString host = qs(destination.host);
    return QStringLiteral("%1://%2:%3").arg(destination.rtp ? "rtp" : "udp", host.contains(':') ? "[" + host + "]" : host).arg(destination.port);
}

Channel::Channel(MediaLibrary &library, Document &document, QObject *parent) : QObject(parent), m_library(library), m_document(document)
{
    connect(&library, &MediaLibrary::itemChanged, this, [this] {
        if (m_state == State::Waiting)
            prepare();
    });
}

void Channel::setConfig(const ChannelConfig &config)
{
    m_config = config;
    emit changed();
}

void Channel::setState(State state, const QString &message)
{
    const bool news = state != m_state || message != m_message;
    m_state = state;
    m_message = message;
    if (news && !message.isEmpty() && state == State::Failed)
        emit reported(tr("%1: %2").arg(m_config.name, message));
    if (news)
        emit changed();
}

void Channel::start()
{
    if (active())
        return;
    m_stats = {};
    const std::string wrong = tse::checkDestination(m_config.destination);
    if (!wrong.empty())
        return setState(State::Failed, qs(wrong));
    if (!m_config.timeline) {
        if (m_config.files.isEmpty())
            return setState(State::Failed, tr("No file was chosen"));
        m_library.add(m_config.files);
    }
    setState(State::Waiting);
    prepare();
}

// Goes on as soon as all files have been read
void Channel::prepare()
{
    std::vector<tse::FileIndexPtr> files;
    if (!m_config.timeline)
        for (const QString &path : m_config.files) {
            const MediaItem *item = m_library.find(MediaLibrary::normalized(path));
            if (!item || item->state == MediaItem::State::Failed)
                return setState(State::Failed, item ? item->error : tr("%1 is not in the media list any more").arg(path));
            if (item->state != MediaItem::State::Ready)
                return;
            files.push_back(item->index);
        }
    setState(State::Preparing);
    const quint64 run = ++m_run;
    auto sender = std::make_shared<tse::Sender>();
    // Working out the multiplex and resolving a host name can take a while
    struct Result
    {
        std::string error;
        std::vector<std::string> warnings;
        tse::OutputRate rate;
    };
    runAsync(this, [config = m_config, timeline = m_document.timeline(), files, sender] {
        Result result;
        std::string &error = result.error;
        std::unique_ptr<tse::PacketSource> source;
        if (config.timeline || config.mode == ChannelConfig::Rebuild) {
            tse::Timeline t = timeline;
            if (!config.timeline) {
                t = tse::timelineFromFile(files.front());
                for (std::size_t i = 1; i < files.size(); ++i) {
                    const tse::Timeline more = tse::timelineFromFile(files[i]);
                    for (std::size_t k = 0; k < more.tracks.size(); ++k) {
                        if (k < t.tracks.size())
                            t.tracks[k].clips.push_back(more.tracks[k].clips.front());
                        else
                            t.tracks.push_back(more.tracks[k]);
                    }
                }
                t.mux.constantRate = config.rate != tse::RateMode::Variable;
                t.mux.bitrate = config.bitrate;
            }
            tse::TimelinePlanPtr plan = tse::planTimeline(t, config.loop, error);
            if (plan) {
                source = tse::openTimeline(plan, config.loop ? 0 : 1);
                result.warnings = plan->warnings;
            }
        } else {
            tse::FileSourceOptions options;
            options.stamps = config.mode == ChannelConfig::Original ? tse::StampMode::Original : tse::StampMode::Continuous;
            options.loops = config.loop ? 0 : 1;
            if (config.mode != ChannelConfig::Original) {
                options.rate = config.rate;
                options.bitrate = config.bitrate;
            }
            source = tse::openFiles(files, options);
        }
        if (source) {
            result.rate = source->rate();
            sender->start(std::move(source), config.destination, error);
        }
        return result;
    }, [this, run, sender](const Result &r) {
        if (run != m_run)
            return; // stopped in the meantime; the sender ends with its last reference
        if (!r.error.empty())
            return setState(State::Failed, qs(r.error));
        m_sender = sender;
        m_rate = r.rate;
        setState(State::Running);
        emit reported(tr("%1: sending to %2, %3").arg(m_config.name, m_config.address(), RateBox::describe(r.rate)));
        for (const std::string &w : r.warnings)
            emit reported(QStringLiteral("%1: %2").arg(m_config.name, qs(w)));
    });
}

void Channel::stop()
{
    ++m_run;
    if (m_sender) {
        m_sender->stop();
        m_stats = m_sender->stats();
        m_sender.reset();
    }
    if (active())
        setState(State::Stopped);
}

void Channel::togglePause()
{
    if (!m_sender || (m_state != State::Running && m_state != State::Paused))
        return;
    m_sender->setPaused(m_state == State::Running);
    setState(m_state == State::Running ? State::Paused : State::Running);
}

void Channel::poll()
{
    if (!m_sender)
        return;
    m_stats = m_sender->stats();
    if (m_stats.state == tse::SenderStats::State::Finished || m_stats.state == tse::SenderStats::State::Failed) {
        const bool failed = m_stats.state == tse::SenderStats::State::Failed;
        m_sender->stop();
        m_sender.reset();
        setState(failed ? State::Failed : State::Finished, failed ? qs(m_stats.message) : QString());
        if (!failed)
            emit reported(tr("%1: finished").arg(m_config.name));
    } else if (m_state == State::Running) {
        setState(State::Running, m_stats.errors ? qs(m_stats.message) : QString());
    }
}
