#include "MediaLibrary.h"

#include "Util.h"

#include <QDir>
#include <QFileInfo>

#include <algorithm>

MediaLibrary::MediaLibrary(QObject *parent) : QObject(parent) {}

MediaLibrary::~MediaLibrary()
{
    for (MediaItem &i : m_items)
        if (i.cancel)
            i.cancel->store(true);
    QThreadPool::globalInstance()->waitForDone();
}

QString MediaLibrary::normalized(const QString &path) { return QDir::cleanPath(QFileInfo(path).absoluteFilePath()); }

MediaItem *MediaLibrary::item(const QString &path)
{
    auto it = std::find_if(m_items.begin(), m_items.end(), [&](const MediaItem &i) { return i.path == path; });
    return it == m_items.end() ? nullptr : &*it;
}

const MediaItem *MediaLibrary::find(const QString &path) const { return const_cast<MediaLibrary *>(this)->item(path); }

bool MediaLibrary::busy() const
{
    return std::any_of(m_items.begin(), m_items.end(), [](const MediaItem &i) { return i.state == MediaItem::State::Waiting || i.state == MediaItem::State::Reading; });
}

void MediaLibrary::add(const QStringList &paths, const tse::RecoveryOptions &options)
{
    std::vector<QString> added;
    for (const QString &given : paths) {
        const QString path = normalized(given);
        if (item(path))
            continue;
        MediaItem i;
        i.path = path;
        i.options = options;
        m_items.push_back(i);
        added.push_back(path);
    }
    if (added.empty())
        return;
    emit listChanged();
    for (const QString &path : added)
        if (MediaItem *i = item(path))
            read(*i);
}

void MediaLibrary::remove(const QString &path)
{
    auto it = std::find_if(m_items.begin(), m_items.end(), [&](const MediaItem &i) { return i.path == path; });
    if (it == m_items.end())
        return;
    if (it->cancel)
        it->cancel->store(true);
    m_items.erase(it);
    emit listChanged();
}

void MediaLibrary::clear()
{
    for (MediaItem &i : m_items)
        if (i.cancel)
            i.cancel->store(true);
    m_items.clear();
    emit listChanged();
}

void MediaLibrary::reload(const QString &path)
{
    if (MediaItem *i = item(path))
        read(*i);
}

void MediaLibrary::read(MediaItem &i)
{
    if (i.cancel)
        i.cancel->store(true);
    i.cancel = std::make_shared<std::atomic<bool>>(false);
    i.state = MediaItem::State::Reading;
    i.progress = 0;
    i.error.clear();
    i.job = ++m_jobs;
    emit itemChanged(i.path);

    struct Result
    {
        tse::FileIndexPtr index;
        std::string error;
    };
    const QString path = i.path;
    const quint64 job = i.job;
    auto cancel = i.cancel;
    QPointer<MediaLibrary> self(this);
    runAsync(this, [path, job, cancel, self, options = i.options] {
        Result r;
        int shown = -1;
        r.index = tse::scanFile(path.toStdString(), options, r.error, [&](double p) {
            const int percent = static_cast<int>(p * 100);
            if (percent == shown)
                return;
            shown = percent;
            QMetaObject::invokeMethod(qApp, [self, path, job, p] {
                MediaItem *item = self ? self->item(path) : nullptr;
                if (item && item->job == job && item->state == MediaItem::State::Reading) {
                    item->progress = p;
                    emit self->itemChanged(path);
                }
            }, Qt::QueuedConnection);
        }, cancel.get());
        return r;
    }, [this, path, job](Result r) {
        MediaItem *item = this->item(path);
        if (item && item->job == job) {
            item->index = r.index ? r.index : item->index;
            item->state = r.index ? MediaItem::State::Ready : MediaItem::State::Failed;
            item->error = qs(r.error);
            item->progress = 1;
            emit itemChanged(path);
            if (r.index)
                emit ready(path);
        }
        if (!busy())
            emit idle();
    });
}

void MediaLibrary::setOptions(const QString &path, const tse::RecoveryOptions &options)
{
    MediaItem *i = item(path);
    if (!i)
        return;
    i->options = options;
    if (!i->index || i->state != MediaItem::State::Ready)
        return;
    i->state = MediaItem::State::Reading;
    i->progress = 0.99;
    const quint64 job = i->job = ++m_jobs;
    emit itemChanged(path);
    runAsync(this, [index = i->index, options] { return tse::recoverClocks(*index, options); }, [this, path, job](tse::FileIndexPtr index) {
        MediaItem *item = this->item(path);
        if (item && item->job == job) {
            item->index = index;
            item->state = MediaItem::State::Ready;
            item->progress = 1;
            emit itemChanged(path);
            emit ready(path);
        }
        if (!busy())
            emit idle();
    });
}
