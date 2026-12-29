#include "PlotView.h"

#include "Theme.h"
#include "Util.h"

#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>

#include <algorithm>
#include <cmath>

PlotView::PlotView(QWidget *parent) : QWidget(parent)
{
    setMouseTracking(true);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
}

void PlotView::setData(const QString &title, const QString &unit, std::vector<PlotSeries> series, std::vector<PlotLimit> limits)
{
    m_title = title;
    m_unit = unit;
    m_series = std::move(series);
    m_limits = std::move(limits);
    m_begin = 0;
    m_end = 0;
    for (const PlotSeries &s : m_series)
        if (!s.points.empty()) {
            m_begin = std::min(m_begin, s.points.front().x());
            m_end = std::max(m_end, s.points.back().x());
        }
    if (m_end <= m_begin)
        m_end = m_begin + 1;
    m_from = m_begin;
    m_to = m_end;
    m_hover = -1;
    update();
}

void PlotView::setView(double from, double to)
{
    m_from = from;
    m_to = to;
    clampView();
    update();
}

void PlotView::clampView()
{
    const double span = std::clamp(m_to - m_from, 0.2, std::max(0.2, m_end - m_begin));
    m_from = std::clamp(m_from, m_begin, std::max(m_begin, m_end - span));
    m_to = m_from + span;
}

QRectF PlotView::area() const { return QRectF(58, 30, width() - 58 - 14, height() - 30 - 24); }

static double niceStep(double range, int count)
{
    const double raw = range / std::max(1, count), power = std::pow(10, std::floor(std::log10(raw)));
    for (double m : {1.0, 2.0, 5.0})
        if (m * power >= raw)
            return m * power;
    return 10 * power;
}

void PlotView::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.fillRect(rect(), Theme::window);
    const QRectF a = area();
    const QFontMetrics fm = p.fontMetrics();

    // Title and, for two series and more, the legend
    p.setPen(Theme::text);
    p.drawText(QPointF(12, 19), m_title);
    if (m_series.size() > 1) {
        double x = width() - 14;
        for (auto s = m_series.rbegin(); s != m_series.rend(); ++s) {
            x -= fm.horizontalAdvance(s->name);
            p.setPen(Theme::dim);
            p.drawText(QPointF(x, 19), s->name);
            p.setPen(QPen(s->color, 2, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(x - 18, 15), QPointF(x - 6, 15));
            x -= 32;
        }
    }
    const bool empty = std::all_of(m_series.begin(), m_series.end(), [](const PlotSeries &s) { return s.points.empty(); });
    if (empty) {
        p.setPen(Theme::dim);
        p.drawText(a, Qt::AlignCenter, tr("No data"));
        return;
    }

    // Range of the visible values, with zero
    auto visible = [&](const PlotSeries &s) {
        auto first = std::lower_bound(s.points.begin(), s.points.end(), m_from, [](const QPointF &q, double v) { return q.x() < v; });
        auto last = std::upper_bound(s.points.begin(), s.points.end(), m_to, [](double v, const QPointF &q) { return v < q.x(); });
        if (first != s.points.begin())
            --first;
        if (last != s.points.end())
            ++last;
        return std::pair(first, last);
    };
    double low = 0, high = 0;
    for (const PlotSeries &s : m_series)
        for (auto [i, end] = visible(s); i != end; ++i) {
            low = std::min(low, i->y());
            high = std::max(high, i->y());
        }
    for (const PlotLimit &l : m_limits)
        if (l.value < high * 2.5)
            high = std::max(high, l.value);
    if (high <= low)
        high = low + 1;
    const double step = niceStep(high - low, static_cast<int>(a.height() / 32));
    low = std::floor(low / step) * step;
    high = std::ceil(high / step * 1.02) * step;
    auto toX = [&](double x) { return a.left() + (x - m_from) / (m_to - m_from) * a.width(); };
    auto toY = [&](double y) { return a.bottom() - (y - low) / (high - low) * a.height(); };

    for (int i = 0; low + i * step <= high + step / 2; ++i) {
        const double v = low + i * step, y = toY(v);
        p.setPen(QPen(std::abs(v) < step / 1000 ? Theme::faint : QColor(0x30, 0x34, 0x3b), 1));
        p.drawLine(QPointF(a.left(), std::round(y) + 0.5), QPointF(a.right(), std::round(y) + 0.5));
        p.setPen(Theme::dim);
        p.drawText(QRectF(0, y - 9, a.left() - 7, 18), Qt::AlignRight | Qt::AlignVCenter, QString::number(v, 'f', step < 0.1 ? 2 : step < 1 ? 1 : 0));
    }
    static const double steps[] = {0.1, 0.2, 0.5, 1, 2, 5, 10, 30, 60, 120, 300, 600, 1800, 3600, 7200};
    double tick = 14400;
    for (double s : steps)
        if (s / (m_to - m_from) * a.width() >= 90) {
            tick = s;
            break;
        }
    for (double t = std::ceil(m_from / tick) * tick; t <= m_to; t += tick) {
        const double x = toX(t);
        const QString label = timeText(tse::fromSeconds(t));
        if (x + 30 > width())
            continue;
        p.setPen(Theme::dim);
        p.drawText(QRectF(x - 60, a.bottom() + 4, 120, 18), Qt::AlignHCenter | Qt::AlignTop, tick < 1 ? label.mid(3) : label.left(8));
    }

    for (const PlotLimit &l : m_limits) {
        if (l.value > high || l.value < low)
            continue;
        const double y = toY(l.value);
        QPen pen(Theme::dim, 1.5);
        pen.setDashPattern({4, 2.7});
        p.setPen(pen);
        p.drawLine(QPointF(a.left(), y), QPointF(a.right(), y));
    }
    p.save();
    p.setClipRect(a.adjusted(0, -2, 0, 2));
    for (const PlotSeries &s : m_series) {
        QPainterPath path;
        bool begun = false;
        auto line = [&](double x, double y) {
            begun ? path.lineTo(x, y) : path.moveTo(x, y);
            begun = true;
        };
        auto [i, end] = visible(s);
        // Many values on one pixel: from the lowest to the highest of them, so that no peak is lost
        while (i != end) {
            const double x = toX(i->x());
            double least = i->y(), most = least, last = least;
            auto k = i + 1;
            for (; k != end && toX(k->x()) < x + 1; ++k) {
                least = std::min(least, k->y());
                most = std::max(most, k->y());
                last = k->y();
            }
            line(x, toY(i->y()));
            if (most > least) {
                line(x, toY(most));
                line(x, toY(least));
                line(x, toY(last));
            }
            i = k;
        }
        p.setPen(QPen(s.color, 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.setBrush(Qt::NoBrush);
        p.drawPath(path);
    }
    p.restore();
    for (const PlotLimit &l : m_limits) {
        if (l.value > high || l.value < low)
            continue;
        const double y = toY(l.value);
        const QString text = l.name + QStringLiteral(" ") + QString::number(l.value) + QStringLiteral(" ") + m_unit;
        const QRectF box(a.right() - fm.horizontalAdvance(text) - 8, y - 17, fm.horizontalAdvance(text) + 8, 15);
        p.fillRect(box, Theme::window);
        p.setPen(Theme::dim);
        p.drawText(box, Qt::AlignCenter, text);
    }


    if (m_hover < a.left() || m_hover > a.right())
        return;
    // Crosshair with the values at the nearest points
    const double at = m_from + (m_hover - a.left()) / a.width() * (m_to - m_from);
    p.setPen(QPen(Theme::faint, 1));
    p.drawLine(QPointF(m_hover, a.top()), QPointF(m_hover, a.bottom()));
    struct Row
    {
        QColor color;
        QString text;
    };
    std::vector<Row> rows{{QColor(), timeText(tse::fromSeconds(at))}};
    for (const PlotSeries &s : m_series) {
        if (s.points.empty())
            continue;
        auto i = std::lower_bound(s.points.begin(), s.points.end(), at, [](const QPointF &q, double v) { return q.x() < v; });
        if (i == s.points.end() || (i != s.points.begin() && at - (i - 1)->x() < i->x() - at))
            --i;
        rows.push_back({s.color, QStringLiteral("%1: %2 %3").arg(s.name, QString::number(i->y(), 'f', 2), m_unit)});
        const double x = toX(i->x());
        if (x >= a.left() && x <= a.right()) {
            p.setPen(QPen(Theme::window, 2));
            p.setBrush(s.color);
            p.drawEllipse(QPointF(x, toY(i->y())), 5, 5);
        }
    }
    int widest = 0;
    for (const Row &r : rows)
        widest = std::max(widest, fm.horizontalAdvance(r.text));
    QRectF box(m_hover + 12, a.top() + 4, widest + 34, static_cast<double>(rows.size()) * 18 + 8);
    if (box.right() > width() - 4)
        box.moveRight(m_hover - 12);
    p.setPen(QPen(Theme::line, 1));
    p.setBrush(Theme::raised);
    p.drawRoundedRect(box, 4, 4);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const double y = box.top() + 17 + static_cast<double>(i) * 18;
        if (i) {
            p.setPen(QPen(rows[i].color, 2, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(box.left() + 9, y - 4), QPointF(box.left() + 19, y - 4));
        }
        p.setPen(i ? Theme::text : Theme::dim);
        p.drawText(QPointF(box.left() + (i ? 25 : 9), y), rows[i].text);
    }
}

void PlotView::mousePressEvent(QMouseEvent *event) { m_drag = event->position().x(); }

void PlotView::mouseMoveEvent(QMouseEvent *event)
{
    m_hover = event->position().x();
    if (event->buttons() & Qt::LeftButton) {
        const double by = (m_drag - m_hover) / area().width() * (m_to - m_from);
        m_drag = m_hover;
        m_from += by;
        m_to += by;
        clampView();
        emit viewChanged(m_from, m_to);
    }
    update();
}

void PlotView::mouseDoubleClickEvent(QMouseEvent *)
{
    m_from = m_begin;
    m_to = m_end;
    emit viewChanged(m_from, m_to);
    update();
}

void PlotView::leaveEvent(QEvent *)
{
    m_hover = -1;
    update();
}

void PlotView::wheelEvent(QWheelEvent *event)
{
    const QRectF a = area();
    const double part = std::clamp((event->position().x() - a.left()) / a.width(), 0.0, 1.0), at = m_from + part * (m_to - m_from);
    const double span = (m_to - m_from) * std::pow(0.9985, event->angleDelta().y());
    m_from = at - part * span;
    m_to = m_from + span;
    clampView();
    emit viewChanged(m_from, m_to);
    update();
    event->accept();
}
