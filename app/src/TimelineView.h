// The tracks with their clips. One row for each program of the output.
#pragma once

#include "Document.h"

#include <QAbstractScrollArea>

class TimelineView : public QAbstractScrollArea
{
    Q_OBJECT
public:
    explicit TimelineView(Document &document, QWidget *parent = nullptr);

    int track() const { return m_track; }
    int clip() const { return m_clip; } // -1: none
    void select(int track, int clip);
    void setPlayhead(tse::Ticks sourcePosition); // within the selected clip
    void fit();

signals:
    void selected(int track, int clip);
    void sought(tse::Ticks sourcePosition); // in the selected clip, by a click
    void splitRequested();
    void filesDropped(const QStringList &paths);

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;

private:
    struct Block
    {
        tse::Ticks start = 0; // on the timeline
        tse::Ticks in = 0, out = 0; // in the file
    };
    enum class Drag { None, Seek, Press, Move, TrimIn, TrimOut };

    void rebuild();
    void updateBars();
    double toX(tse::Ticks t) const;
    tse::Ticks toTime(double x) const;
    QRectF clipRect(int track, int clip) const;
    bool hit(const QPointF &at, int &track, int &clip, int &edge) const;
    void dropTarget(const QPointF &at, int &track, int &clip) const;
    void seekTo(double x);

    Document &m_document;
    std::vector<std::vector<Block>> m_blocks;
    tse::Ticks m_length = 0;
    double m_scale = 40; // pixels per second
    bool m_fitted = true;
    int m_track = -1, m_clip = -1;
    tse::Ticks m_playhead = tse::kNoTime; // on the timeline
    Drag m_drag = Drag::None;
    QPointF m_from, m_at;
    tse::Ticks m_trim = 0;
};
