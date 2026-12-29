// Shows one file or clip: the picture, the position with its key frames, and In and Out.
#pragma once

#include "FramePreview.h"
#include "tscore/Timeline.h"

#include <QImage>
#include <QWidget>

class QLabel;
class QLineEdit;
class QPushButton;
class QToolButton;

class PictureView : public QWidget
{
    Q_OBJECT
public:
    explicit PictureView(QWidget *parent = nullptr);
    void setImage(const QImage &image);
    void setMessage(const QString &message);
    void setInfo(const QString &info);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QImage m_image;
    QString m_message, m_info;
};

class ScrubBar : public QWidget
{
    Q_OBJECT
public:
    explicit ScrubBar(QWidget *parent = nullptr);
    void setProgram(const tse::ProgramInfo *program);
    void setRange(tse::Ticks in, tse::Ticks out);
    void setPosition(tse::Ticks position);

signals:
    void moved(tse::Ticks position);

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    QSize sizeHint() const override { return {400, 42}; }

private:
    double toX(tse::Ticks t) const;
    tse::Ticks toTime(double x) const;
    tse::Ticks m_duration = 0, m_in = 0, m_out = 0, m_position = 0;
    std::vector<tse::Ticks> m_keys;
};

class Monitor : public QWidget
{
    Q_OBJECT
public:
    explicit Monitor(QWidget *parent = nullptr);

    // 'clip': part of the timeline; In and Out change it. Else a file that can be added.
    void show(const tse::Clip &source, bool clip);
    void clear();
    void seek(tse::Ticks position);
    tse::Ticks position() const { return m_position; }
    const tse::Clip &source() const { return m_source; }
    bool isClip() const { return m_clip; }

public slots:
    void setIn();
    void setOut();
    void step(int direction, bool key);
    void add();

signals:
    void rangeChanged(const tse::Clip &source);
    void addRequested(const tse::Clip &source);
    void positionChanged(tse::Ticks position);

private:
    const tse::ProgramInfo *program() const;
    void setPosition(tse::Ticks position);
    void update_();
    void rangeEdited();

    PictureView *m_picture;
    ScrubBar *m_bar;
    QLineEdit *m_positionEdit, *m_inEdit, *m_outEdit;
    QLabel *m_length;
    QPushButton *m_add;
    QWidget *m_controls;
    FramePreview m_preview;
    tse::Clip m_source;
    bool m_clip = false;
    tse::Ticks m_position = 0;
    std::ptrdiff_t m_unit = -1;
};
