// Values over time: lines with a crosshair, zoom with the wheel, move by dragging.
#pragma once

#include <QColor>
#include <QPointF>
#include <QString>
#include <QWidget>

#include <vector>

struct PlotSeries
{
    QString name;
    QColor color;
    std::vector<QPointF> points; // x in seconds, ascending
};

struct PlotLimit
{
    double value = 0;
    QString name;
};

class PlotView : public QWidget
{
    Q_OBJECT
public:
    explicit PlotView(QWidget *parent = nullptr);
    void setData(const QString &title, const QString &unit, std::vector<PlotSeries> series, std::vector<PlotLimit> limits = {});
    const std::vector<PlotSeries> &series() const { return m_series; }
    void setView(double from, double to); // the same part of the time in several plots

signals:
    void viewChanged(double from, double to);

protected:
    void paintEvent(QPaintEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void leaveEvent(QEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    QSize minimumSizeHint() const override { return {300, 130}; }

private:
    QRectF area() const;
    void clampView();

    QString m_title, m_unit;
    std::vector<PlotSeries> m_series;
    std::vector<PlotLimit> m_limits;
    double m_begin = 0, m_end = 1;   // of the data
    double m_from = 0, m_to = 1;     // shown
    double m_hover = -1, m_drag = 0;
};
