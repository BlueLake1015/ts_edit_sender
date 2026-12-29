#include "Theme.h"

#include <QApplication>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QStyleFactory>

#include <map>

namespace Theme {

void apply(QApplication &app)
{
    app.setStyle(QStyleFactory::create(QStringLiteral("Fusion")));
    QPalette p;
    p.setColor(QPalette::Window, window);
    p.setColor(QPalette::WindowText, text);
    p.setColor(QPalette::Base, QColor(0x16, 0x18, 0x1b));
    p.setColor(QPalette::AlternateBase, window);
    p.setColor(QPalette::Text, text);
    p.setColor(QPalette::Button, raised);
    p.setColor(QPalette::ButtonText, text);
    p.setColor(QPalette::BrightText, Qt::white);
    p.setColor(QPalette::ToolTipBase, raised);
    p.setColor(QPalette::ToolTipText, text);
    p.setColor(QPalette::PlaceholderText, faint);
    p.setColor(QPalette::Highlight, QColor(0x23, 0x5f, 0xa8));
    p.setColor(QPalette::HighlightedText, Qt::white);
    p.setColor(QPalette::Link, accent);
    p.setColor(QPalette::Light, line);
    p.setColor(QPalette::Mid, line);
    p.setColor(QPalette::Dark, QColor(0x12, 0x13, 0x15));
    p.setColor(QPalette::Shadow, Qt::black);
    for (const auto role : {QPalette::WindowText, QPalette::Text, QPalette::ButtonText})
        p.setColor(QPalette::Disabled, role, faint);
    p.setColor(QPalette::Disabled, QPalette::Highlight, line);
    app.setPalette(p);
    app.setStyleSheet(QStringLiteral(R"(
        QToolBar { background: #23262b; border: 0; border-bottom: 1px solid #3a3f47; spacing: 4px; padding: 5px 8px; }
        QToolBar::separator { width: 1px; background: #3a3f47; margin: 4px 5px; }
        QToolButton { padding: 5px 9px; border: 1px solid transparent; border-radius: 4px; }
        QToolButton:hover { background: #2f333a; border-color: #3a3f47; }
        QToolButton:pressed, QToolButton:checked { background: #235fa8; }
        QPushButton { padding: 5px 12px; border: 1px solid #474d57; border-radius: 4px; background: #2f333a; }
        QPushButton:hover { background: #3a3f47; }
        QPushButton:pressed { background: #235fa8; }
        QPushButton:disabled { color: #626872; border-color: #33373e; background: #25282d; }
        QPushButton:default { border-color: #338ced; }
        QLineEdit, QComboBox { padding: 3px 6px; border: 1px solid #3a3f47; border-radius: 3px; background: #16181b; min-height: 18px; }
        QLineEdit:focus, QComboBox:focus { border-color: #338ced; }
        QLineEdit:disabled, QComboBox:disabled { background: #202328; color: #626872; }
        QSpinBox, QDoubleSpinBox { min-height: 24px; }
        QCheckBox::indicator:unchecked, QTreeView::indicator:unchecked { width: 12px; height: 12px; border: 1px solid #7a818c; border-radius: 2px; background: #16181b; }
        QCheckBox::indicator:unchecked:disabled { border-color: #474d57; }
        QAbstractItemView { outline: 0; border: 1px solid #3a3f47; border-radius: 3px; }
        QHeaderView::section { background: #23262b; color: #9da3ad; border: 0; border-bottom: 1px solid #3a3f47; padding: 5px 7px; }
        QGroupBox { border: 1px solid #3a3f47; border-radius: 5px; margin-top: 18px; padding: 8px 8px 6px 8px; }
        QGroupBox::title { subcontrol-origin: margin; left: 2px; top: 0px; color: #9da3ad; font-weight: 600; }
        QTabWidget::pane { border: 0; border-top: 1px solid #3a3f47; }
        QTabBar::tab { padding: 8px 20px; color: #9da3ad; background: transparent; border-bottom: 2px solid transparent; }
        QTabBar::tab:selected { color: #e6e8eb; border-bottom-color: #338ced; }
        QTabBar::tab:hover { color: #e6e8eb; }
        QSplitter::handle { background: #2a2d33; }
        QStatusBar { background: #23262b; color: #9da3ad; }
        QStatusBar::item { border: 0; }
        QMenu { background: #23262b; border: 1px solid #474d57; padding: 4px 0; }
        QMenu::item { padding: 5px 28px 5px 24px; }
        QMenu::item:selected { background: #235fa8; }
        QMenu::item:disabled { color: #626872; }
        QMenu::separator { height: 1px; background: #3a3f47; margin: 4px 8px; }
        QProgressBar { border: 1px solid #3a3f47; border-radius: 3px; background: #16181b; text-align: center; min-height: 16px; }
        QProgressBar::chunk { background: #235fa8; }
        QScrollBar:vertical { background: transparent; width: 11px; margin: 0; }
        QScrollBar:horizontal { background: transparent; height: 11px; margin: 0; }
        QScrollBar::handle { background: #474d57; border-radius: 4px; margin: 1px; }
        QScrollBar::handle:vertical { min-height: 28px; }
        QScrollBar::handle:horizontal { min-width: 28px; }
        QScrollBar::handle:hover { background: #626872; }
        QScrollBar::add-line, QScrollBar::sub-line { height: 0; width: 0; }
        QScrollBar::add-page, QScrollBar::sub-page { background: transparent; }
    )"));
}

namespace {

// Drawn on a field of 16 x 16
void draw(QPainter &p, Icon which)
{
    auto triangle = [&](qreal x, qreal width) { // points to the right when the width is positive
        QPainterPath path;
        path.moveTo(x, 3.5);
        path.lineTo(x + width, 8);
        path.lineTo(x, 12.5);
        path.closeSubpath();
        p.fillPath(path, p.pen().color());
    };
    auto arrow = [&](QPointF from, QPointF to) {
        p.drawLine(from, to);
        const QPointF d = to - from;
        const qreal n = std::hypot(d.x(), d.y());
        const QPointF u = d / n * 3.2, v(-u.y(), u.x());
        p.drawPolyline(QPolygonF{to - u + v, to, to - u - v});
    };
    switch (which) {
    case Icon::Add: p.drawLine(QPointF(8, 3), QPointF(8, 13)); p.drawLine(QPointF(3, 8), QPointF(13, 8)); break;
    case Icon::Remove: p.drawLine(QPointF(4, 4), QPointF(12, 12)); p.drawLine(QPointF(12, 4), QPointF(4, 12)); break;
    case Icon::Open:
        p.drawPolyline(QPolygonF{{2.5, 12.5}, {2.5, 3.5}, {6.5, 3.5}, {8, 5.5}, {12.5, 5.5}, {12.5, 7.5}});
        p.drawPolygon(QPolygonF{{2.5, 12.5}, {4.8, 7.5}, {14.5, 7.5}, {12.3, 12.5}});
        break;
    case Icon::Save:
        p.drawPolygon(QPolygonF{{3, 3}, {11, 3}, {13, 5}, {13, 13}, {3, 13}});
        p.drawRect(QRectF(5.5, 8.5, 5, 4.5));
        p.drawLine(QPointF(5.5, 5.5), QPointF(9.5, 5.5));
        break;
    case Icon::Undo:
    case Icon::Redo: {
        if (which == Icon::Redo) {
            p.translate(16, 0);
            p.scale(-1, 1);
        }
        QPainterPath path(QPointF(3.5, 6.5));
        path.lineTo(9.5, 6.5);
        path.arcTo(QRectF(6.5, 6.5, 6, 6), 90, -180);
        path.lineTo(6, 12.5);
        p.drawPath(path);
        p.drawPolyline(QPolygonF{{6.3, 3.7}, {3.5, 6.5}, {6.3, 9.3}});
        break;
    }
    case Icon::Play: triangle(5, 8); break;
    case Icon::Stop: p.fillRect(QRectF(4, 4, 8, 8), p.pen().color()); break;
    case Icon::Pause: p.fillRect(QRectF(4.5, 4, 2.4, 8), p.pen().color()); p.fillRect(QRectF(9.2, 4, 2.4, 8), p.pen().color()); break;
    case Icon::Cut:
        p.drawEllipse(QPointF(4.5, 12), 1.8, 1.8);
        p.drawEllipse(QPointF(11.5, 12), 1.8, 1.8);
        p.drawLine(QPointF(5.4, 10.4), QPointF(11, 2.5));
        p.drawLine(QPointF(10.6, 10.4), QPointF(5, 2.5));
        break;
    case Icon::KeyBack: p.drawLine(QPointF(3.5, 3.5), QPointF(3.5, 12.5)); triangle(12.5, -7); break;
    case Icon::Back: triangle(11, -6.5); break;
    case Icon::Forward: triangle(5, 6.5); break;
    case Icon::KeyForward: p.drawLine(QPointF(12.5, 3.5), QPointF(12.5, 12.5)); triangle(3.5, 7); break;
    case Icon::In: p.drawPolyline(QPolygonF{{7, 3}, {4, 3}, {4, 13}, {7, 13}}); arrow({13, 8}, {7, 8}); break;
    case Icon::Out: p.drawPolyline(QPolygonF{{9, 3}, {12, 3}, {12, 13}, {9, 13}}); arrow({3, 8}, {9, 8}); break;
    case Icon::Up: arrow({8, 13}, {8, 3.5}); break;
    case Icon::Down: arrow({8, 3}, {8, 12.5}); break;
    case Icon::Export: p.drawPolyline(QPolygonF{{3, 9}, {3, 13}, {13, 13}, {13, 9}}); arrow({8, 2.5}, {8, 10}); break;
    case Icon::Send:
        p.drawArc(QRectF(1.5, 3, 10, 10), -50 * 16, 100 * 16);
        p.drawArc(QRectF(-2.5, 0, 16, 16), -45 * 16, 90 * 16);
        p.setBrush(p.pen().color());
        p.drawEllipse(QPointF(5, 8), 1.6, 1.6);
        break;
    case Icon::Copy: p.drawRect(QRectF(2.5, 2.5, 8, 8)); p.drawPolyline(QPolygonF{{12.5, 5.5}, {13.5, 5.5}, {13.5, 13.5}, {5.5, 13.5}, {5.5, 12.5}}); break;
    case Icon::Fit: arrow({7, 8}, {2, 8}); arrow({9, 8}, {14, 8}); break;
    case Icon::Track: p.drawRect(QRectF(2.5, 3, 11, 4)); p.drawLine(QPointF(8, 9), QPointF(8, 14)); p.drawLine(QPointF(5.5, 11.5), QPointF(10.5, 11.5)); break;
    }
}

} // namespace

QIcon icon(Icon which)
{
    static std::map<Icon, QIcon> cache;
    auto it = cache.find(which);
    if (it != cache.end())
        return it->second;
    QIcon icon;
    for (const auto mode : {QIcon::Normal, QIcon::Disabled})
        for (int size : {16, 24, 32, 48}) {
            QPixmap pixmap(size, size);
            pixmap.fill(Qt::transparent);
            QPainter p(&pixmap);
            p.setRenderHint(QPainter::Antialiasing);
            p.scale(size / 16.0, size / 16.0);
            p.setPen(QPen(mode == QIcon::Normal ? text : faint, 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            draw(p, which);
            p.end();
            icon.addPixmap(pixmap, mode);
        }
    cache[which] = icon;
    return icon;
}

QIcon dot(const QColor &color)
{
    QPixmap pixmap(24, 24);
    pixmap.fill(Qt::transparent);
    QPainter p(&pixmap);
    p.setRenderHint(QPainter::Antialiasing);
    p.setBrush(color);
    p.setPen(Qt::NoPen);
    p.drawEllipse(QRectF(5, 5, 14, 14));
    p.end();
    return QIcon(pixmap);
}

} // namespace Theme
