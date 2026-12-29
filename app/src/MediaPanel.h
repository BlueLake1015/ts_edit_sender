#pragma once

#include <QWidget>

class MediaLibrary;
class QTreeWidget;
class QTreeWidgetItem;

class MediaPanel : public QWidget
{
    Q_OBJECT
public:
    explicit MediaPanel(MediaLibrary &library, QWidget *parent = nullptr);
    QString current() const;
    QStringList selection() const;
    void select(const QString &path);

signals:
    void selected(const QString &path);
    void addFilesRequested();
    void addToTimeline(const QString &path, bool allPrograms);
    void sendRequested(const QStringList &paths);
    void restampRequested(const QString &path);
    void removeRequested(const QStringList &paths);

private:
    void rebuild();
    void update_(const QString &path);
    void fill(QTreeWidgetItem *item, const QString &path);

    MediaLibrary &m_library;
    QTreeWidget *m_list;
};
