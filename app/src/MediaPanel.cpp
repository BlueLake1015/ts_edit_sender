#include "MediaPanel.h"

#include "MediaLibrary.h"
#include "Theme.h"
#include "Util.h"

#include <QBoxLayout>
#include <QFileInfo>
#include <QHeaderView>
#include <QMenu>
#include <QPushButton>
#include <QTreeWidget>

MediaPanel::MediaPanel(MediaLibrary &library, QWidget *parent) : QWidget(parent), m_library(library)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(8, 8, 4, 8);
    auto *add = new QPushButton(Theme::icon(Theme::Icon::Add), tr("Add files..."));
    connect(add, &QPushButton::clicked, this, &MediaPanel::addFilesRequested);
    layout->addWidget(add);
    m_list = new QTreeWidget;
    m_list->setHeaderHidden(true);
    m_list->setRootIsDecorated(false);
    m_list->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_list->setTextElideMode(Qt::ElideMiddle);
    m_list->setContextMenuPolicy(Qt::CustomContextMenu);
    m_list->setIconSize({12, 12});
    layout->addWidget(m_list, 1);

    connect(m_list, &QTreeWidget::currentItemChanged, this, [this] { emit selected(current()); });
    connect(m_list, &QTreeWidget::itemClicked, this, [this] { emit selected(current()); });
    connect(m_list, &QTreeWidget::itemDoubleClicked, this, [this] { emit addToTimeline(current(), false); });
    connect(m_list, &QTreeWidget::customContextMenuRequested, this, [this](const QPoint &at) {
        QTreeWidgetItem *item = m_list->itemAt(at);
        if (!item)
            return;
        const QString path = item->data(0, Qt::UserRole).toString();
        const MediaItem *media = m_library.find(path);
        const bool ready = media && media->state == MediaItem::State::Ready;
        QMenu menu(this);
        menu.addAction(Theme::icon(Theme::Icon::Add), tr("Add to timeline"), this, [=, this] { emit addToTimeline(path, false); })->setEnabled(ready);
        if (ready && media->index->programs.size() > 1)
            menu.addAction(Theme::icon(Theme::Icon::Track), tr("Add all %1 programs side by side").arg(media->index->programs.size()), this, [=, this] { emit addToTimeline(path, true); });
        menu.addAction(Theme::icon(Theme::Icon::Send), tr("Send"), this, [this] { emit sendRequested(selection()); });
        menu.addAction(Theme::icon(Theme::Icon::Export), tr("New time stamps, CBR or VBR..."), this, [=, this] { emit restampRequested(path); })->setEnabled(ready);
        menu.addSeparator();
        menu.addAction(tr("Read again"), this, [=, this] { m_library.reload(path); });
        menu.addAction(Theme::icon(Theme::Icon::Remove), tr("Remove from the list"), this, [this] { emit removeRequested(selection()); });
        menu.exec(m_list->viewport()->mapToGlobal(at));
    });
    connect(&library, &MediaLibrary::listChanged, this, &MediaPanel::rebuild);
    connect(&library, &MediaLibrary::itemChanged, this, &MediaPanel::update_);
}

QString MediaPanel::current() const
{
    return m_list->currentItem() ? m_list->currentItem()->data(0, Qt::UserRole).toString() : QString();
}

QStringList MediaPanel::selection() const
{
    QStringList paths;
    for (const QTreeWidgetItem *i : m_list->selectedItems())
        paths << i->data(0, Qt::UserRole).toString();
    return paths;
}

void MediaPanel::select(const QString &path)
{
    for (int i = 0; i < m_list->topLevelItemCount(); ++i)
        if (m_list->topLevelItem(i)->data(0, Qt::UserRole).toString() == path)
            m_list->setCurrentItem(m_list->topLevelItem(i));
}

void MediaPanel::rebuild()
{
    const QString before = current();
    m_list->blockSignals(true);
    m_list->clear();
    for (const MediaItem &m : m_library.items()) {
        auto *item = new QTreeWidgetItem(m_list);
        item->setData(0, Qt::UserRole, m.path);
        fill(item, m.path);
        if (m.path == before)
            m_list->setCurrentItem(item);
    }
    m_list->blockSignals(false);
    if (current() != before)
        emit selected(current());
}

void MediaPanel::update_(const QString &path)
{
    for (int i = 0; i < m_list->topLevelItemCount(); ++i)
        if (m_list->topLevelItem(i)->data(0, Qt::UserRole).toString() == path)
            fill(m_list->topLevelItem(i), path);
}

void MediaPanel::fill(QTreeWidgetItem *item, const QString &path)
{
    const MediaItem *m = m_library.find(path);
    if (!m)
        return;
    QString line;
    QColor color = Theme::faint;
    switch (m->state) {
    case MediaItem::State::Waiting:
    case MediaItem::State::Reading:
        line = tr("Reading, %1 %").arg(static_cast<int>(m->progress * 100));
        color = Theme::warning;
        break;
    case MediaItem::State::Failed:
        line = tr("Cannot be read");
        color = Theme::bad;
        break;
    case MediaItem::State::Ready:
        line = tr("%1  %2 Mbit/s").arg(timeText(m->index->duration).left(8)).arg(m->index->bitrate / 1e6, 0, 'f', 2);
        if (const tse::ProgramInfo *p = m->index->master(); p && (p->clockReport.constantRate || p->clockReport.method == tse::ClockReport::Method::PcrPoints))
            line += p->clockReport.constantRate ? tr(" CBR") : tr(" VBR");
        if (m->index->programs.size() > 1)
            line += tr("  %1 prog.").arg(m->index->programs.size());
        color = m->index->warnings.empty() ? Theme::good : Theme::warning;
        break;
    }
    item->setText(0, QFileInfo(path).fileName() + "\n" + line);
    item->setIcon(0, Theme::dot(color));
    QString tip = path;
    if (!m->error.isEmpty())
        tip += "\n" + m->error;
    if (m->index)
        for (const std::string &w : m->index->warnings)
            tip += "\n" + qs(w);
    item->setToolTip(0, tip);
}
