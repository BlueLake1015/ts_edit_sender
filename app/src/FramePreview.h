// Decodes single pictures for the monitor in a thread of its own. Without FFmpeg it does nothing.
#pragma once

#include "tscore/TsIndex.h"

#include <QImage>
#include <QObject>

#include <condition_variable>
#include <mutex>
#include <thread>

class FramePreview : public QObject
{
    Q_OBJECT
public:
    explicit FramePreview(QObject *parent = nullptr);
    ~FramePreview() override;

    static bool available();
    // Only the latest request counts; an unfinished one before it is dropped
    void request(const tse::FileIndexPtr &file, int program, std::size_t unit);

signals:
    void decoded(const QImage &image, const QString &path, int program, qulonglong unit);

private:
    struct Request
    {
        tse::FileIndexPtr file;
        int program = 0;
        std::size_t unit = 0;
    };
    void run();
    QImage decode(const Request &r);
    bool superseded();

    std::thread m_thread;
    std::mutex m_mutex;
    std::condition_variable m_wake;
    Request m_next;
    bool m_waiting = false;
    bool m_stop = false;
};
