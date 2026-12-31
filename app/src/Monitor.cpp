#include "Monitor.h"

#include "Theme.h"
#include "Util.h"

#include <QBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QToolButton>

#include <algorithm>
#include <cmath>

using tse::Ticks;

PictureView::PictureView(QWidget *parent) : QWidget(parent)
{
    setMinimumSize(240, 135);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
}

void PictureView::setImage(const QImage &image)
{
    m_image = image;
    m_message = image.isNull() ? tr("This picture cannot be decoded") : QString();
    update();
}

void PictureView::setMessage(const QString &message)
{
    m_image = {};
    m_message = message;
    update();
}

void PictureView::setInfo(const QString &info)
{
    m_info = info;
    update();
}

void PictureView::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.fillRect(rect(), QColor(0x0e, 0x0f, 0x11));
    if (!m_image.isNull()) {
        const QSize size = m_image.size().scaled(this->size(), Qt::KeepAspectRatio);
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        p.drawImage(QRect(QPoint((width() - size.width()) / 2, (height() - size.height()) / 2), size), m_image);
    } else {
        p.setPen(Theme::dim);
        p.drawText(rect().adjusted(20, 20, -20, -20), Qt::AlignCenter | Qt::TextWordWrap, m_message);
    }
    if (!m_info.isEmpty()) {
        const QRect box = p.fontMetrics().boundingRect(m_info).adjusted(-8, -4, 8, 4);
        const QRect at(8, height() - box.height() - 8, box.width(), box.height());
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0, 0, 0, 170));
        p.drawRoundedRect(at, 3, 3);
        p.setPen(Theme::text);
        p.drawText(at, Qt::AlignCenter, m_info);
    }
}

// ---------------------------------------------------------------------------------------------

ScrubBar::ScrubBar(QWidget *parent) : QWidget(parent)
{
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setCursor(Qt::PointingHandCursor);
}

void ScrubBar::setProgram(const tse::ProgramInfo *program)
{
    m_keys.clear();
    m_duration = program ? program->duration : 0;
    if (const tse::StreamInfo *s = program ? program->referenceStream() : nullptr; s && s->kind == tse::StreamKind::Video)
        for (std::size_t i = 0; i < s->units.size(); ++i)
            if (s->units[i].randomAccess())
                m_keys.push_back(tse::firstShown(*s, i) - program->origin);
    update();
}

void ScrubBar::setRange(Ticks in, Ticks out)
{
    m_in = in;
    m_out = out;
    update();
}

void ScrubBar::setPosition(Ticks position)
{
    m_position = position;
    update();
}

double ScrubBar::toX(Ticks t) const
{
    return m_duration > 0 ? 8 + (width() - 16) * static_cast<double>(t) / static_cast<double>(m_duration) : 8;
}

Ticks ScrubBar::toTime(double x) const
{
    return std::clamp<Ticks>(static_cast<Ticks>((x - 8) / std::max(1, width() - 16) * static_cast<double>(m_duration)), 0, m_duration);
}

void ScrubBar::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const QRectF bar(8, 14, width() - 16, 12);
    p.setPen(Qt::NoPen);
    p.setBrush(Theme::raised);
    p.drawRoundedRect(bar, 3, 3);
    if (m_duration <= 0)
        return;
    p.setBrush(QColor(0x23, 0x5f, 0xa8));
    p.drawRect(QRectF(QPointF(toX(m_in), bar.top()), QPointF(toX(m_out), bar.bottom())));
    // Key frames, as long as they can be told apart
    if (!m_keys.empty() && (width() - 16.0) / static_cast<double>(m_keys.size()) >= 3) {
        p.setPen(QPen(Theme::dim, 1));
        for (Ticks k : m_keys)
            p.drawLine(QPointF(toX(k), bar.bottom() + 3), QPointF(toX(k), bar.bottom() + 8));
    }
    p.setPen(QPen(Theme::text, 1.5));
    const double in = toX(m_in), out = toX(m_out);
    p.drawPolyline(QPolygonF{{in + 4, bar.top() - 2}, {in, bar.top() - 2}, {in, bar.bottom() + 2}, {in + 4, bar.bottom() + 2}});
    p.drawPolyline(QPolygonF{{out - 4, bar.top() - 2}, {out, bar.top() - 2}, {out, bar.bottom() + 2}, {out - 4, bar.bottom() + 2}});
    const double x = toX(m_position);
    p.setPen(QPen(Theme::second, 2));
    p.drawLine(QPointF(x, 8), QPointF(x, bar.bottom() + 8));
    p.setPen(Qt::NoPen);
    p.setBrush(Theme::second);
    p.drawPolygon(QPolygonF{{x - 6, 2}, {x + 6, 2}, {x + 6, 6}, {x, 12}, {x - 6, 6}});
}

void ScrubBar::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && m_duration > 0)
        emit moved(toTime(event->position().x()));
}

void ScrubBar::mouseMoveEvent(QMouseEvent *event)
{
    if ((event->buttons() & Qt::LeftButton) && m_duration > 0)
        emit moved(toTime(event->position().x()));
}

// ---------------------------------------------------------------------------------------------

Monitor::Monitor(QWidget *parent) : QWidget(parent)
{
    m_picture = new PictureView;
    m_bar = new ScrubBar;
    m_controls = new QWidget;
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(2);
    layout->addWidget(m_picture, 1);
    layout->addWidget(m_bar);
    layout->addWidget(m_controls);

    auto *row = new QHBoxLayout(m_controls);
    row->setContentsMargins(8, 0, 8, 8);
    row->setSpacing(4);
    auto button = [&](Theme::Icon icon, const QString &tip, auto action) {
        auto *b = new QToolButton;
        b->setIcon(Theme::icon(icon));
        b->setToolTip(tip);
        b->setAutoRaise(true);
        connect(b, &QToolButton::clicked, this, action);
        row->addWidget(b);
        return b;
    };
    auto edit = [&](const QString &tip) {
        auto *e = new QLineEdit;
        e->setFixedWidth(104);
        e->setAlignment(Qt::AlignCenter);
        e->setToolTip(tip);
        row->addWidget(e);
        return e;
    };
    button(Theme::Icon::KeyBack, tr("Previous key frame (Page Up)"), [this] { step(-1, true); });
    button(Theme::Icon::Back, tr("Previous picture (Left)"), [this] { step(-1, false); });
    m_positionEdit = edit(tr("Position"));
    button(Theme::Icon::Forward, tr("Next picture (Right)"), [this] { step(1, false); });
    button(Theme::Icon::KeyForward, tr("Next key frame (Page Down)"), [this] { step(1, true); });
    row->addStretch(1);
    button(Theme::Icon::In, tr("Start here (I). Decoding can only start at a key frame, so the one at or before this position is used."), [this] { setIn(); });
    m_inEdit = edit(tr("Start of the clip"));
    m_outEdit = edit(tr("End of the clip"));
    button(Theme::Icon::Out, tr("End here (O)"), [this] { setOut(); });
    m_length = new QLabel;
    m_length->setMinimumWidth(100);
    m_length->setToolTip(tr("Length of the clip"));
    row->addWidget(m_length);
    row->addStretch(1);
    m_add = new QPushButton(Theme::icon(Theme::Icon::Add), tr("Add to timeline"));
    m_add->setToolTip(tr("Append this part to the selected program (Enter)"));
    connect(m_add, &QPushButton::clicked, this, &Monitor::add);
    row->addWidget(m_add);

    connect(m_bar, &ScrubBar::moved, this, &Monitor::seek);
    connect(m_positionEdit, &QLineEdit::editingFinished, this, [this] {
        Ticks t = 0;
        if (tse::parseTime(m_positionEdit->text().trimmed().toStdString(), t) && timeText(m_position) != m_positionEdit->text())
            seek(t);
        update_();
    });
    for (QLineEdit *e : {m_inEdit, m_outEdit})
        connect(e, &QLineEdit::editingFinished, this, &Monitor::rangeEdited);
    connect(&m_preview, &FramePreview::decoded, this, [this](const QImage &image, const QString &path, int program, qulonglong unit) {
        if (m_source.file && m_source.file->path == path.toStdString() && m_source.program == program && m_unit == static_cast<std::ptrdiff_t>(unit))
            m_picture->setImage(image);
    });
    clear();
}

const tse::ProgramInfo *Monitor::program() const
{
    return m_source.file ? &m_source.file->programs[static_cast<std::size_t>(m_source.program)] : nullptr;
}

void Monitor::show(const tse::Clip &source, bool clip)
{
    const bool sameFile = m_source.file == source.file && m_source.program == source.program && m_source.file;
    m_source = source;
    m_clip = clip;
    m_controls->setEnabled(true);
    m_add->setVisible(!clip);
    if (!sameFile) {
        m_bar->setProgram(program());
        m_unit = -1;
        setPosition(source.in);
    }
    update_();
}

void Monitor::clear()
{
    m_source = {};
    m_clip = false;
    m_unit = -1;
    m_position = 0;
    m_bar->setProgram(nullptr);
    m_controls->setEnabled(false);
    m_picture->setInfo({});
    m_picture->setMessage(tr("Add transport stream files on the left, or drop them here.\nThen choose the part you need and add it to the timeline."));
    for (QLineEdit *e : {m_positionEdit, m_inEdit, m_outEdit})
        e->clear();
    m_length->clear();
}

void Monitor::seek(Ticks position)
{
    setPosition(position);
    update_();
}

// Goes to the picture that is shown at this time
void Monitor::setPosition(Ticks position)
{
    const tse::ProgramInfo *p = program();
    const tse::StreamInfo *s = p ? p->referenceStream() : nullptr;
    if (!s)
        return;
    const Ticks wanted = p->origin + std::clamp<Ticks>(position, 0, p->duration);
    std::ptrdiff_t best = -1;
    // Decoding times rise: the picture is within the reordering distance of where they pass the wanted time
    auto from = std::lower_bound(s->units.begin(), s->units.end(), wanted - 2 * tse::kSecond, [](const tse::PesUnit &u, Ticks t) { return u.dts < t; });
    for (auto it = from; it != s->units.end() && it->dts <= wanted + s->unitDuration; ++it)
        if (it->pts >= p->origin && it->pts <= wanted + s->unitDuration / 4 && (best < 0 || it->pts > s->units[static_cast<std::size_t>(best)].pts))
            best = it - s->units.begin();
    if (best < 0)
        best = std::max<std::ptrdiff_t>(tse::keyUnitAfter(*p, -s->unitDuration), 0);
    const bool changed = best != m_unit;
    m_unit = best;
    m_position = s->units[static_cast<std::size_t>(best)].pts - p->origin;
    if (!changed)
        return;
    if (s->kind != tse::StreamKind::Video) {
        m_picture->setMessage(tr("%1 without video").arg(qs(m_source.file->name())));
        m_picture->setInfo({});
    } else {
        const tse::PesUnit &u = s->units[static_cast<std::size_t>(best)];
        if (u.sealed())
            m_picture->setInfo(tr("Encrypted   %1 bytes").arg(u.size));
        else
            m_picture->setInfo(tr("%1%2   PTS %3   %4 bytes").arg(QChar::fromLatin1(u.type), u.randomAccess() ? tr("  key frame") : QString())
                               .arg(tse::toPts(u.pts + p->clock.baseAt(u.packet))).arg(u.size));
        if (u.sealed())
            m_picture->setMessage(tr("%1\n\nEncrypted: the pictures cannot be shown. Times are the ones of arrival.").arg(qs(m_source.file->name())));
        else if (FramePreview::available())
            m_preview.request(m_source.file, m_source.program, static_cast<std::size_t>(best));
        else
            m_picture->setMessage(tr("%1\n\nBuilt without FFmpeg: positions and key frames can be used, but no pictures are shown.").arg(qs(m_source.file->name())));
    }
    emit positionChanged(m_position);
}

void Monitor::update_()
{
    if (!m_source.file)
        return;
    Ticks in = 0, out = 0;
    const bool good = tse::clipRange(m_source, in, out);
    m_bar->setRange(in, out);
    m_bar->setPosition(m_position);
    m_positionEdit->setText(timeText(m_position));
    m_inEdit->setText(timeText(good ? in : m_source.in));
    m_outEdit->setText(timeText(good ? out : m_source.out));
    m_length->setText(good ? timeText(out - in) : tr("empty"));
    m_add->setEnabled(good);
}

void Monitor::step(int direction, bool key)
{
    const tse::ProgramInfo *p = program();
    const tse::StreamInfo *s = p ? p->referenceStream() : nullptr;
    if (!s)
        return;
    if (key) {
        const std::ptrdiff_t unit = direction > 0 ? tse::keyUnitAfter(*p, m_position) : tse::keyUnitBefore(*p, m_position - s->unitDuration);
        if (unit >= 0)
            seek(tse::firstShown(*s, static_cast<std::size_t>(unit)) - p->origin);
    } else {
        seek(m_position + direction * s->unitDuration + s->unitDuration / 8);
    }
}

void Monitor::setIn()
{
    if (!m_source.file)
        return;
    tse::Clip c = m_source;
    c.in = m_position;
    if (c.out != tse::kNoTime && c.out <= c.in)
        c.out = tse::kNoTime;
    Ticks in = 0, out = 0;
    if (!tse::clipRange(c, in, out))
        return;
    c.in = in;
    m_source = c;
    update_();
    emit rangeChanged(m_source);
}

void Monitor::setOut()
{
    if (!m_source.file || m_position <= m_source.in)
        return;
    tse::Clip c = m_source;
    c.out = m_position;
    Ticks in = 0, out = 0;
    if (!tse::clipRange(c, in, out))
        return;
    if (!c.exactOut)
        c.out = out;
    m_source = c;
    update_();
    emit rangeChanged(m_source);
}

void Monitor::rangeEdited()
{
    if (!m_source.file)
        return;
    tse::Clip c = m_source;
    Ticks in = 0, out = 0, oldIn = 0, oldOut = 0;
    const bool typed = tse::parseTime(m_inEdit->text().trimmed().toStdString(), in) && tse::parseTime(m_outEdit->text().trimmed().toStdString(), out);
    tse::clipRange(m_source, oldIn, oldOut);
    // Unchanged fields keep their exact value, not the one rounded to milliseconds
    if (typed && m_inEdit->text() != timeText(oldIn))
        c.in = in;
    if (typed && m_outEdit->text() != timeText(oldOut))
        c.out = out;
    if (typed && (c.in != m_source.in || c.out != m_source.out) && tse::clipRange(c, in, out)) {
        c.in = in;
        if (!c.exactOut && c.out != tse::kNoTime)
            c.out = out;
        m_source = c;
        update_();
        emit rangeChanged(m_source);
    } else {
        update_();
    }
}

void Monitor::add()
{
    if (m_source.file && !m_clip && m_add->isEnabled())
        emit addRequested(m_source);
}
