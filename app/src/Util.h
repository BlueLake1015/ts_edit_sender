// Small helpers for the interface
#pragma once

#include "tscore/Time.h"

#include <QCoreApplication>
#include <QMetaObject>
#include <QPointer>
#include <QString>
#include <QThreadPool>

#include <memory>
#include <utility>

inline QString qs(const std::string &s) { return QString::fromStdString(s); }
inline QString timeText(tse::Ticks t) { return qs(tse::formatTime(t)); }
inline QString rateText(double bitsPerSecond)
{
    return bitsPerSecond >= 1e6 ? QStringLiteral("%1 Mbit/s").arg(bitsPerSecond / 1e6, 0, 'f', 3) : QStringLiteral("%1 kbit/s").arg(bitsPerSecond / 1e3, 0, 'f', 1);
}

// Runs 'work' in another thread and then 'done' with its result here, unless 'context' is gone
template <typename Work, typename Done>
void runAsync(QObject *context, Work work, Done done)
{
    QPointer<QObject> guard(context);
    QThreadPool::globalInstance()->start([guard, work = std::move(work), done = std::move(done)]() mutable {
        auto result = std::make_shared<decltype(work())>(work());
        QMetaObject::invokeMethod(qApp, [guard, result, done = std::move(done)]() mutable {
            if (guard)
                done(std::move(*result));
        }, Qt::QueuedConnection);
    });
}
