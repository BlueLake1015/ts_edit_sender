#include "TimelineView.h"

#include "Theme.h"
#include "Util.h"

#include <QContextMenuEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QScrollBar>

#include <algorithm>
#include <cmath>

using tse::Ticks;

namespace {
constexpr int kHeader = 150;
constexpr int kRuler = 26;
constexpr int kRow = 62;
constexpr int kGap = 6;
} // namespace

TimelineView::TimelineView(Document &document, QWidget *parent) : QAbstractScrollArea(parent), m_document(document)
{
    setMinimumHeight(kRuler + kRow + 24);
    setFrameShape(QFrame::NoFrame);
    viewport()->setMouseTracking(true);
    setFocusPolicy(Qt::ClickFocus);
    connect(&document, &Document::changed, this, &TimelineView::rebuild);
    connect(horizontalScrollBar(), &QScrollBar::valueChanged, viewport(), qOverload<>(&QWidget::update));
    connect(verticalScrollBar(), &QScrollBar::valueChanged, viewport(), qOverload<>(&QWidget::update));
    rebuild();
}

void TimelineView::rebuild()
{
    m_blocks.clear();
    m_length = 0;
    for (const tse::Track &t : m_document.timeline().tracks) {
        std::vector<Block> row;
        Ticks at = 0;
        for (const tse::Clip &c : t.clips) {
            Block b;
            b.start = at;
            if (tse::clipRange(c, b.in, b.out))
                at += b.out - b.in;
            else
                b.in = b.out = 0;
            row.push_back(b);
        }
        m_length = std::max(m_length, at);
        m_blocks.push_back(std::move(row));
    }
    const int tracks = static_cast<int>(m_blocks.size());
    if (m_track >= tracks) {
        m_track = tracks - 1;
        m_clip = -1;
    }
    if (m_track >= 0 && m_clip >= static_cast<int>(m_blocks[static_cast<std::size_t>(m_track)].size()))
        m_clip = static_cast<int>(m_blocks[static_cast<std::size_t>(m_track)].size()) - 1;
    if (m_track < 0 && tracks)
        m_track = 0;
    if (m_playhead != tse::kNoTime && m_playhead > m_length)
        m_playhead = tse::kNoTime;
    m_drag = Drag::None;
    if (m_fitted)
        fit();
    updateBars();
    viewport()->update();
    emit selected(m_track, m_clip);
}

void TimelineView::fit()
{
    m_fitted = true;
    const double room = std::max(100, viewport()->width() - kHeader - 24);
    m_scale = m_length > 0 ? std::clamp(room / tse::toSeconds(m_length), 0.002, 400.0) : 40;
    updateBars();
    viewport()->update();
}

void TimelineView::updateBars()
{
    const int width = static_cast<int>(tse::toSeconds(m_length) * m_scale) + 24, room = viewport()->width() - kHeader;
    horizontalScrollBar()->setRange(0, m_fitted ? 0 : std::max(0, width - room));
    horizontalScrollBar()->setPageStep(room);
    horizontalScrollBar()->setSingleStep(40);
    const int height = static_cast<int>(m_blocks.size()) * kRow + 12, rows = viewport()->height() - kRuler;
    verticalScrollBar()->setRange(0, std::max(0, height - rows));
    verticalScrollBar()->setPageStep(rows);
    verticalScrollBar()->setSingleStep(kRow / 2);
}

void TimelineView::resizeEvent(QResizeEvent *event)
{
    QAbstractScrollArea::resizeEvent(event);
    if (m_fitted)
        fit();
    updateBars();
}

double TimelineView::toX(Ticks t) const { return kHeader + tse::toSeconds(t) * m_scale - horizontalScrollBar()->value(); }
Ticks TimelineView::toTime(double x) const { return tse::fromSeconds((x - kHeader + horizontalScrollBar()->value()) / m_scale); }

QRectF TimelineView::clipRect(int track, int clip) const
{
    const Block &b = m_blocks[static_cast<std::size_t>(track)][static_cast<std::size_t>(clip)];
    const double y = kRuler + track * kRow + kGap - verticalScrollBar()->value();
    const double left = toX(b.start), right = toX(b.start + b.out - b.in);
    return QRectF(left, y, std::max(3.0, right - left - 2), kRow - kGap); // 2 px between clips
}

bool TimelineView::hit(const QPointF &at, int &track, int &clip, int &edge) const
{
    edge = 0;
    clip = -1;
    track = at.y() < kRuler ? -1 : static_cast<int>((at.y() - kRuler + verticalScrollBar()->value()) / kRow);
    if (track < 0 || track >= static_cast<int>(m_blocks.size())) {
        track = -1;
        return false;
    }
    if (at.x() < kHeader)
        return false;
    for (int i = 0; i < static_cast<int>(m_blocks[static_cast<std::size_t>(track)].size()); ++i) {
        const QRectF r = clipRect(track, i);
        if (at.x() >= r.left() - 1 && at.x() <= r.right() + 1) {
            clip = i;
            const double grip = std::min(7.0, r.width() / 4);
            edge = at.x() < r.left() + grip ? -1 : at.x() > r.right() - grip ? 1 : 0;
            return true;
        }
    }
    return false;
}

void TimelineView::dropTarget(const QPointF &at, int &track, int &clip) const
{
    track = std::clamp(static_cast<int>((at.y() - kRuler + verticalScrollBar()->value()) / kRow), 0, static_cast<int>(m_blocks.size()));
    clip = 0;
    if (track == static_cast<int>(m_blocks.size()))
        return;
    for (int i = 0; i < static_cast<int>(m_blocks[static_cast<std::size_t>(track)].size()); ++i)
        if (at.x() > clipRect(track, i).center().x())
            clip = i + 1;
}

void TimelineView::select(int track, int clip)
{
    m_track = track;
    m_clip = clip;
    viewport()->update();
    emit selected(track, clip);
}

void TimelineView::setPlayhead(Ticks position)
{
    if (m_track < 0 || m_clip < 0)
        return;
    const Block &b = m_blocks[static_cast<std::size_t>(m_track)][static_cast<std::size_t>(m_clip)];
    m_playhead = b.start + std::clamp(position, b.in, b.out) - b.in;
    viewport()->update();
}

void TimelineView::seekTo(double x)
{
    const Ticks t = std::clamp<Ticks>(toTime(x), 0, m_length);
    int track = std::max(m_track, 0);
    if (track >= static_cast<int>(m_blocks.size()))
        return;
    const auto &row = m_blocks[static_cast<std::size_t>(track)];
    int clip = -1;
    for (int i = 0; i < static_cast<int>(row.size()); ++i)
        if (row[static_cast<std::size_t>(i)].start <= t)
            clip = i;
    if (clip < 0)
        return;
    if (track != m_track || clip != m_clip)
        select(track, clip);
    m_playhead = t;
    viewport()->update();
    const Block &b = row[static_cast<std::size_t>(clip)];
    emit sought(std::min(b.in + t - b.start, b.out));
}

void TimelineView::mousePressEvent(QMouseEvent *event)
{
    if (event->button() != Qt::LeftButton)
        return;
    const QPointF at = event->position();
    m_from = m_at = at;
    if (at.y() < kRuler) {
        if (at.x() >= kHeader) {
            m_drag = Drag::Seek;
            seekTo(at.x());
        }
        return;
    }
    int track = -1, clip = -1, edge = 0;
    const bool found = hit(at, track, clip, edge);
    if (track < 0)
        return;
    select(track, clip);
    if (!found)
        return;
    m_drag = edge < 0 ? Drag::TrimIn : edge > 0 ? Drag::TrimOut : Drag::Press;
    m_trim = 0;
}

void TimelineView::mouseMoveEvent(QMouseEvent *event)
{
    m_at = event->position();
    if (m_drag == Drag::None) {
        int track = -1, clip = -1, edge = 0;
        const bool found = hit(m_at, track, clip, edge);
        viewport()->setCursor(found && edge ? Qt::SizeHorCursor : Qt::ArrowCursor);
        return;
    }
    if (m_drag == Drag::Seek)
        seekTo(m_at.x());
    else if (m_drag == Drag::Press && (m_at - m_from).manhattanLength() > 6)
        m_drag = Drag::Move;
    if (m_drag == Drag::TrimIn || m_drag == Drag::TrimOut) {
        // Show where the edge would snap to
        tse::Clip c = m_document.timeline().tracks[static_cast<std::size_t>(m_track)].clips[static_cast<std::size_t>(m_clip)];
        const Block &b = m_blocks[static_cast<std::size_t>(m_track)][static_cast<std::size_t>(m_clip)];
        const Ticks moved = tse::fromSeconds((m_at.x() - m_from.x()) / m_scale);
        (m_drag == Drag::TrimIn ? c.in : c.out) = std::max<Ticks>(0, (m_drag == Drag::TrimIn ? b.in : b.out) + moved);
        Ticks in = 0, out = 0;
        if (tse::clipRange(c, in, out))
            m_trim = m_drag == Drag::TrimIn ? in - b.in : out - b.out;
    }
    viewport()->update();
}

void TimelineView::mouseReleaseEvent(QMouseEvent *event)
{
    const Drag drag = m_drag;
    m_drag = Drag::None;
    if (event->button() != Qt::LeftButton)
        return;
    if (drag == Drag::Press) {
        seekTo(event->position().x());
    } else if (drag == Drag::Move) {
        int track = 0, clip = 0;
        dropTarget(event->position(), track, clip);
        const int from = m_track, index = m_clip;
        // Keep the moved clip selected
        const bool vanishes = m_blocks[static_cast<std::size_t>(from)].size() == 1 && track != from;
        m_clip = track == from && clip > index ? clip - 1 : clip;
        m_track = vanishes && track > from ? track - 1 : track;
        m_document.moveClip(from, index, track, clip);
    } else if ((drag == Drag::TrimIn || drag == Drag::TrimOut) && m_trim) {
        const Block b = m_blocks[static_cast<std::size_t>(m_track)][static_cast<std::size_t>(m_clip)];
        const int track = m_track, clip = m_clip;
        const Ticks trim = m_trim;
        m_document.change([&](tse::Timeline &t) {
            tse::Clip &c = t.tracks[static_cast<std::size_t>(track)].clips[static_cast<std::size_t>(clip)];
            (drag == Drag::TrimIn ? c.in : c.out) = (drag == Drag::TrimIn ? b.in : b.out) + trim;
        });
    }
    viewport()->update();
}

void TimelineView::wheelEvent(QWheelEvent *event)
{
    if (event->modifiers() & Qt::ControlModifier) {
        const double x = event->position().x();
        const Ticks under = toTime(x);
        m_fitted = false;
        m_scale = std::clamp(m_scale * std::pow(1.0015, event->angleDelta().y()), 0.002, 400.0);
        updateBars();
        horizontalScrollBar()->setValue(static_cast<int>(tse::toSeconds(under) * m_scale - (x - kHeader)));
        viewport()->update();
        event->accept();
    } else if (event->modifiers() & Qt::ShiftModifier || verticalScrollBar()->maximum() == 0) {
        horizontalScrollBar()->setValue(horizontalScrollBar()->value() - event->angleDelta().y() - event->angleDelta().x());
        event->accept();
    } else {
        QAbstractScrollArea::wheelEvent(event);
    }
}

void TimelineView::contextMenuEvent(QContextMenuEvent *event)
{
    int track = -1, clip = -1, edge = 0;
    if (!hit(event->pos(), track, clip, edge))
        return;
    if (track != m_track || clip != m_clip)
        select(track, clip);
    QMenu menu(this);
    menu.addAction(Theme::icon(Theme::Icon::Cut), tr("Split at the position"), this, &TimelineView::splitRequested);
    menu.addAction(Theme::icon(Theme::Icon::Copy), tr("Duplicate"), this, [=, this] {
        m_document.change([&](tse::Timeline &t) {
            auto &list = t.tracks[static_cast<std::size_t>(track)].clips;
            const tse::Clip copy = list[static_cast<std::size_t>(clip)];
            list.insert(list.begin() + clip + 1, copy);
        });
    });
    menu.addAction(Theme::icon(Theme::Icon::Track), tr("Move to a program of its own"), this, [=, this] {
        m_document.moveClip(track, clip, static_cast<int>(m_blocks.size()), 0);
    })->setEnabled(m_blocks[static_cast<std::size_t>(track)].size() > 1);
    menu.addSeparator();
    menu.addAction(Theme::icon(Theme::Icon::Remove), tr("Remove"), this, [=, this] { m_document.removeClip(track, clip); });
    menu.exec(event->globalPos());
}

void TimelineView::paintEvent(QPaintEvent *)
{
    QPainter p(viewport());
    p.setRenderHint(QPainter::Antialiasing);
    const int width = viewport()->width(), height = viewport()->height();
    p.fillRect(viewport()->rect(), Theme::window);
    const auto &tracks = m_document.timeline().tracks;
    const QFontMetrics metrics = p.fontMetrics();

    p.save();
    p.setClipRect(QRect(0, kRuler, width, height - kRuler));
    for (int t = 0; t < static_cast<int>(m_blocks.size()); ++t) {
        const double y = kRuler + t * kRow + kGap - verticalScrollBar()->value();
        p.save();
        p.setClipRect(QRectF(kHeader, y - kGap, width - kHeader, kRow), Qt::IntersectClip);
        for (int c = 0; c < static_cast<int>(m_blocks[static_cast<std::size_t>(t)].size()); ++c) {
            QRectF r = clipRect(t, c);
            const bool selected = t == m_track && c == m_clip;
            if (selected && m_trim && m_drag == Drag::TrimIn)
                r.setLeft(std::min(r.right() - 3, r.left() + tse::toSeconds(m_trim) * m_scale));
            if (selected && m_trim && m_drag == Drag::TrimOut)
                r.setRight(std::max(r.left() + 3, r.right() + tse::toSeconds(m_trim) * m_scale));
            if (r.right() < kHeader || r.left() > width)
                continue;
            const tse::Clip &clip = tracks[static_cast<std::size_t>(t)].clips[static_cast<std::size_t>(c)];
            const Block &b = m_blocks[static_cast<std::size_t>(t)][static_cast<std::size_t>(c)];
            const bool video = clip.file && clip.file->programs[static_cast<std::size_t>(clip.program)].referenceStream()
                && clip.file->programs[static_cast<std::size_t>(clip.program)].referenceStream()->kind == tse::StreamKind::Video;
            QColor fill = video ? QColor(0x21, 0x46, 0x73) : QColor(0x12, 0x57, 0x4b);
            if (selected)
                fill = fill.lighter(135);
            if (m_drag == Drag::Move && selected)
                fill.setAlpha(120);
            p.setPen(selected ? QPen(Theme::text, 1.5) : QPen(Qt::NoPen));
            p.setBrush(fill);
            p.drawRoundedRect(selected ? r.adjusted(0.75, 0.75, -0.75, -0.75) : r, 4, 4);
            QRectF inner = r.adjusted(8, 5, -8, -5);
            inner.setLeft(std::max(inner.left(), kHeader + 4.0)); // the text stays visible while scrolling
            inner.setRight(std::min(inner.right(), width - 4.0));
            if (inner.width() > 24) {
                p.setPen(Theme::text);
                p.drawText(inner, Qt::AlignLeft | Qt::AlignTop | Qt::TextSingleLine, metrics.elidedText(clip.file ? qs(clip.file->name()) : QString(), Qt::ElideMiddle, static_cast<int>(inner.width())));
                p.setPen(QColor(0xc4, 0xcb, 0xd6));
                const QString range = b.out > b.in ? tr("%1 to %2").arg(timeText(b.in), timeText(b.out)) : tr("no key frame in it");
                p.drawText(inner, Qt::AlignLeft | Qt::AlignBottom | Qt::TextSingleLine, metrics.elidedText(range, Qt::ElideRight, static_cast<int>(inner.width())));
            }
        }
        p.restore();
        // Header of the program
        const QRectF head(0, y - kGap / 2.0, kHeader - 6, kRow - 1);
        p.fillRect(head, t == m_track ? Theme::raised : Theme::panel);
        if (t == m_track)
            p.fillRect(QRectF(0, head.top(), 3, head.height()), Theme::accent);
        const tse::Track &track = tracks[static_cast<std::size_t>(t)];
        const tse::Clip *first = track.clips.empty() ? nullptr : &track.clips.front();
        const tse::ProgramInfo *info = first && first->file ? &first->file->programs[static_cast<std::size_t>(first->program)] : nullptr;
        const QString name = !track.name.empty() ? qs(track.name) : info && !info->name.empty() ? qs(info->name) : tr("Program %1").arg(t + 1);
        p.setPen(Theme::text);
        p.drawText(head.adjusted(12, 8, -6, 0), Qt::AlignLeft | Qt::AlignTop | Qt::TextSingleLine, metrics.elidedText(name, Qt::ElideRight, kHeader - 26));
        p.setPen(Theme::dim);
        const Ticks length = m_blocks[static_cast<std::size_t>(t)].empty() ? 0
            : m_blocks[static_cast<std::size_t>(t)].back().start + m_blocks[static_cast<std::size_t>(t)].back().out - m_blocks[static_cast<std::size_t>(t)].back().in;
        p.drawText(head.adjusted(12, 0, -6, -8), Qt::AlignLeft | Qt::AlignBottom, timeText(length));
    }
    if (m_blocks.empty()) {
        p.setPen(Theme::dim);
        p.drawText(QRect(0, kRuler, width, height - kRuler), Qt::AlignCenter, tr("The timeline is empty. Clips in one row are joined; each further row becomes another program of the stream."));
    }
    if (m_drag == Drag::Move) {
        int track = 0, clip = 0;
        dropTarget(m_at, track, clip);
        const double y = kRuler + track * kRow + kGap - verticalScrollBar()->value();
        double x = kHeader;
        if (track < static_cast<int>(m_blocks.size())) {
            const auto &row = m_blocks[static_cast<std::size_t>(track)];
            if (clip < static_cast<int>(row.size()))
                x = clipRect(track, clip).left() - 1;
            else if (!row.empty())
                x = clipRect(track, clip - 1).right() + 1;
        } else {
            p.setPen(Theme::dim);
            p.drawText(QPointF(kHeader + 10, y + 20), tr("New program"));
        }
        p.setPen(QPen(Theme::second, 3));
        p.drawLine(QPointF(x, y), QPointF(x, y + kRow - kGap));
    }
    p.restore();

    // Ruler
    p.fillRect(QRect(0, 0, width, kRuler), Theme::panel);
    p.save();
    p.setClipRect(QRect(kHeader, 0, width - kHeader, height));
    static const double steps[] = {0.04, 0.2, 1, 2, 5, 10, 30, 60, 120, 300, 600, 1800, 3600, 7200, 14400};
    double step = steps[std::size(steps) - 1];
    for (double s : steps)
        if (s * m_scale >= 90) {
            step = s;
            break;
        }
    const double from = tse::toSeconds(toTime(kHeader));
    for (double s = std::floor(from / step) * step; toX(tse::fromSeconds(s)) < width; s += step) {
        const double x = toX(tse::fromSeconds(s));
        p.setPen(QPen(Theme::line, 1));
        p.drawLine(QPointF(x, 4), QPointF(x, kRuler));
        p.setPen(Theme::dim);
        QString label = timeText(tse::fromSeconds(s));
        p.drawText(QPointF(x + 5, 17), step >= 1 ? label.left(8) : label);
    }
    if (m_playhead != tse::kNoTime && !m_blocks.empty()) {
        const double x = toX(m_playhead);
        p.setPen(QPen(Theme::second, 2));
        p.drawLine(QPointF(x, 10), QPointF(x, kRuler + static_cast<double>(m_blocks.size()) * kRow));
        p.setPen(Qt::NoPen);
        p.setBrush(Theme::second);
        p.drawPolygon(QPolygonF{{x - 6, 4}, {x + 6, 4}, {x + 6, 9}, {x, 15}, {x - 6, 9}});
    }
    p.restore();
}
