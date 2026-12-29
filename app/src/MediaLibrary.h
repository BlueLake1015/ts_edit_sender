// The files of the project. Reads them in the background and keeps what was found.
#pragma once

#include "tscore/TsIndex.h"

#include <QObject>
#include <QStringList>

#include <atomic>
#include <memory>
#include <vector>

struct MediaItem
{
    enum class State { Waiting, Reading, Ready, Failed };
    QString path;
    State state = State::Waiting;
    double progress = 0;
    QString error;
    tse::RecoveryOptions options;
    tse::FileIndexPtr index;
    std::shared_ptr<std::atomic<bool>> cancel;
    quint64 job = 0; // results of an older job are ignored
};

class MediaLibrary : public QObject
{
    Q_OBJECT
public:
    explicit MediaLibrary(QObject *parent = nullptr);
    ~MediaLibrary() override;

    // Adds files that are not there yet
    void add(const QStringList &paths, const tse::RecoveryOptions &options = {});
    void remove(const QString &path);
    void clear();
    void reload(const QString &path);
    void setOptions(const QString &path, const tse::RecoveryOptions &options);

    const std::vector<MediaItem> &items() const { return m_items; }
    const MediaItem *find(const QString &path) const;
    bool busy() const;
    static QString normalized(const QString &path);

signals:
    void listChanged();
    void itemChanged(const QString &path);
    void ready(const QString &path);
    void idle(); // nothing is being read any more

private:
    MediaItem *item(const QString &path);
    void read(MediaItem &item);

    std::vector<MediaItem> m_items;
    quint64 m_jobs = 0;
};
