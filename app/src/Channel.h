// One output of the sender page: what is sent, how and where to.
#pragma once

#include "tscore/Sender.h"
#include "tscore/Timeline.h"

#include <QJsonObject>
#include <QObject>
#include <QStringList>

#include <memory>

class MediaLibrary;
class Document;

struct ChannelConfig
{
    enum Mode { Rebuild, Continuous, Original };
    QString name;
    bool timeline = false; // the timeline of the editor instead of files
    QStringList files;
    Mode mode = Continuous;
    bool loop = true;
    tse::RateMode rate = tse::RateMode::Source; // Rebuild makes CBR of Source, Original is always Source
    std::int64_t bitrate = 0; // 0: automatic, or VBR without a limit
    tse::Destination destination;

    QJsonObject toJson() const;
    static ChannelConfig fromJson(const QJsonObject &o);
    QString address() const; // rtp://host:port
};

class Channel : public QObject
{
    Q_OBJECT
public:
    enum class State { Stopped, Waiting, Preparing, Running, Paused, Finished, Failed };

    Channel(MediaLibrary &library, Document &document, QObject *parent = nullptr);

    const ChannelConfig &config() const { return m_config; }
    void setConfig(const ChannelConfig &config);
    State state() const { return m_state; }
    bool active() const { return m_state == State::Waiting || m_state == State::Preparing || m_state == State::Running || m_state == State::Paused; }
    QString message() const { return m_message; }
    const tse::SenderStats &stats() const { return m_stats; }
    const tse::OutputRate &rate() const { return m_rate; } // of the last start

    void start();
    void stop();
    void togglePause();
    void poll(); // takes over the numbers of the sender

signals:
    void changed();
    void reported(const QString &text);

private:
    void prepare();
    void setState(State state, const QString &message = {});

    MediaLibrary &m_library;
    Document &m_document;
    ChannelConfig m_config;
    State m_state = State::Stopped;
    QString m_message;
    std::shared_ptr<tse::Sender> m_sender;
    tse::SenderStats m_stats;
    tse::OutputRate m_rate;
    quint64 m_run = 0;
};
