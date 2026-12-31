#include "EditorPage.h"

#include "Document.h"
#include "Monitor.h"
#include "RateBox.h"
#include "Theme.h"
#include "TimelineView.h"
#include "Util.h"

#include <QBoxLayout>
#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QScrollArea>
#include <QSpinBox>
#include <QSplitter>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>

#include <algorithm>

EditorPage::EditorPage(Document &document, QWidget *parent) : QWidget(parent), m_document(document)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    auto *vertical = new QSplitter(Qt::Vertical);
    layout->addWidget(vertical);
    auto *upper = new QSplitter(Qt::Horizontal);
    vertical->addWidget(upper);
    m_monitor = new Monitor;
    upper->addWidget(m_monitor);

    auto *side = new QWidget;
    auto *sideLayout = new QVBoxLayout(side);
    sideLayout->setContentsMargins(10, 4, 10, 8);
    m_clipBox = new QGroupBox(tr("Clip"));
    auto *clipForm = new QFormLayout(m_clipBox);
    m_program = new QComboBox;
    m_program->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_exact = new QCheckBox(tr("End with any picture"));
    m_exact->setToolTip(tr("Otherwise the clip ends just before a key frame. With this, up to a few pictures after the end\ncan stay because others need them for decoding."));
    m_streams = new QTreeWidget;
    m_streams->setHeaderLabels({tr("Streams"), tr("Delay")});
    m_streams->headerItem()->setToolTip(1, tr("Plays the stream later, or earlier with a value below 0"));
    m_streams->setRootIsDecorated(false);
    m_streams->setMinimumHeight(100);
    m_streams->setMaximumHeight(130); // so that the output settings stay in view
    m_streams->header()->setStretchLastSection(false);
    m_streams->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_streams->header()->setSectionResizeMode(1, QHeaderView::Fixed);
    m_streams->header()->resizeSection(1, 92);
    m_streams->setSelectionMode(QAbstractItemView::NoSelection);
    clipForm->addRow(tr("Program"), m_program);
    clipForm->addRow(m_exact);
    clipForm->addRow(m_streams);
    sideLayout->addWidget(m_clipBox);

    m_programBox = new QGroupBox(tr("Program of the output"));
    auto *programForm = new QFormLayout(m_programBox);
    m_name = new QLineEdit;
    m_name->setPlaceholderText(tr("as in the first clip"));
    m_provider = new QLineEdit;
    m_provider->setPlaceholderText(tr("as in the first clip"));
    m_number = new QSpinBox;
    m_number->setRange(0, 65535);
    m_number->setSpecialValueText(tr("as in the first clip"));
    programForm->addRow(tr("Name"), m_name);
    programForm->addRow(tr("Provider"), m_provider);
    programForm->addRow(tr("Number"), m_number);
    sideLayout->addWidget(m_programBox);

    auto *outputBox = new QGroupBox(tr("Output"));
    auto *outputForm = new QFormLayout(outputBox);
    m_rate = new RateBox(false);
    m_pcrInterval = new QSpinBox;
    m_pcrInterval->setRange(5, 100);
    m_pcrInterval->setSuffix(tr(" ms"));
    m_pcrInterval->setToolTip(tr("At most this far apart. DVB allows 40 ms, MPEG 100 ms."));
    m_start = new QLineEdit;
    m_start->setToolTip(tr("Value of the first PCR. PTS and DTS follow from it. The counter wraps after 26:30:43."));
    outputForm->addRow(tr("Bitrate"), m_rate);
    outputForm->addRow(tr("PCR every"), m_pcrInterval);
    outputForm->addRow(tr("Clock starts at"), m_start);
    m_result = new QLabel;
    m_result->setWordWrap(true);
    m_result->setMinimumHeight(52);
    m_result->setAlignment(Qt::AlignTop);
    outputForm->addRow(m_result);
    sideLayout->addWidget(outputBox);
    sideLayout->addStretch(1);
    auto *scroll = new QScrollArea;
    scroll->setWidget(side);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setMinimumWidth(330);
    upper->addWidget(scroll);
    upper->setStretchFactor(0, 1);
    upper->setSizes({900, 350});

    auto *lower = new QWidget;
    auto *lowerLayout = new QVBoxLayout(lower);
    lowerLayout->setContentsMargins(0, 0, 0, 0);
    lowerLayout->setSpacing(0);
    auto *tools = new QHBoxLayout;
    tools->setContentsMargins(8, 4, 8, 4);
    auto tool = [&](Theme::Icon icon, const QString &text, const QString &tip, auto action) {
        auto *b = new QToolButton;
        b->setIcon(Theme::icon(icon));
        b->setText(text);
        b->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        b->setToolTip(tip);
        b->setAutoRaise(true);
        connect(b, &QToolButton::clicked, this, action);
        tools->addWidget(b);
        return b;
    };
    tool(Theme::Icon::Cut, tr("Split"), tr("Split the clip at the key frame at or before the position (S)"), [this] { split(); });
    tool(Theme::Icon::Remove, tr("Remove"), tr("Remove the selected clip (Delete)"), [this] { removeClip(); });
    m_newProgram = tool(Theme::Icon::Track, tr("New program"), tr("The next clip that is added starts another program, side by side with the ones that are there"), [] {});
    m_newProgram->setCheckable(true);
    tools->addStretch(1);
    m_summary = new QLabel;
    m_summary->setToolTip(tr("Length and rate of the output"));
    tools->addWidget(m_summary);
    tools->addSpacing(16);
    tool(Theme::Icon::Fit, tr("Show all"), tr("Fit the timeline into the window (Ctrl+wheel zooms)"), [this] { m_timeline->fit(); });
    lowerLayout->addLayout(tools);
    m_timeline = new TimelineView(document);
    lowerLayout->addWidget(m_timeline, 1);
    vertical->addWidget(lower);
    vertical->setStretchFactor(0, 1);
    vertical->setSizes({530, 270});
    vertical->setCollapsible(0, false);
    vertical->setCollapsible(1, false);

    m_planTimer = new QTimer(this);
    m_planTimer->setSingleShot(true);
    m_planTimer->setInterval(250);
    connect(m_planTimer, &QTimer::timeout, this, &EditorPage::makePlan);

    connect(m_timeline, &TimelineView::selected, this, &EditorPage::clipSelected);
    connect(m_timeline, &TimelineView::sought, m_monitor, &Monitor::seek);
    connect(m_timeline, &TimelineView::splitRequested, this, &EditorPage::split);
    connect(m_monitor, &Monitor::positionChanged, this, [this](tse::Ticks t) {
        if (m_monitor->isClip())
            m_timeline->setPlayhead(t);
    });
    connect(m_monitor, &Monitor::addRequested, this, [this](const tse::Clip &c) {
        m_document.addClip(c, trackForNext());
    });
    connect(m_monitor, &Monitor::rangeChanged, this, [this](const tse::Clip &c) {
        if (m_monitor->isClip())
            m_document.change([&](tse::Timeline &t) {
                if (tse::Clip *clip = clipIn(t)) {
                    clip->in = c.in;
                    clip->out = c.out;
                }
            });
    });

    connect(m_program, &QComboBox::activated, this, [this](int index) {
        if (m_showing || index < 0 || !m_monitor->source().file)
            return;
        const int program = m_program->itemData(index).toInt();
        if (m_monitor->isClip()) {
            m_document.change([&](tse::Timeline &t) {
                if (tse::Clip *clip = clipIn(t)) {
                    clip->program = program;
                    clip->leftOut.clear();
                    clip->delays.clear();
                }
            });
        } else {
            tse::Clip c;
            c.file = m_monitor->source().file;
            c.program = program;
            m_monitor->show(c, false);
            showProperties();
        }
    });
    connect(m_exact, &QCheckBox::toggled, this, [this](bool on) {
        if (m_showing)
            return;
        if (m_monitor->isClip()) {
            m_document.change([&](tse::Timeline &t) {
                if (tse::Clip *clip = clipIn(t))
                    clip->exactOut = on;
            });
        } else {
            tse::Clip c = m_monitor->source();
            c.exactOut = on;
            m_monitor->show(c, false);
        }
    });
    connect(m_streams, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem *, int column) {
        if (column == 0)
            storeStreams();
    });
    auto storeTrack = [this] {
        const int track = m_timeline->track();
        if (m_showing || track < 0 || static_cast<std::size_t>(track) >= m_document.timeline().tracks.size())
            return;
        const tse::Track &now = m_document.timeline().tracks[static_cast<std::size_t>(track)];
        const std::string name = m_name->text().toStdString(), provider = m_provider->text().toStdString();
        const int number = m_number->value();
        if (now.name != name || now.provider != provider || now.programNumber != number)
            m_document.change([&](tse::Timeline &t) {
                tse::Track &x = t.tracks[static_cast<std::size_t>(track)];
                x.name = name;
                x.provider = provider;
                x.programNumber = number;
            });
    };
    connect(m_name, &QLineEdit::editingFinished, this, storeTrack);
    connect(m_provider, &QLineEdit::editingFinished, this, storeTrack);
    connect(m_number, &QSpinBox::editingFinished, this, storeTrack);
    connect(m_rate, &RateBox::changed, this, &EditorPage::storeOutput);
    connect(m_pcrInterval, &QSpinBox::editingFinished, this, &EditorPage::storeOutput);
    connect(m_start, &QLineEdit::editingFinished, this, &EditorPage::storeOutput);

    connect(&document, &Document::changed, this, [this] {
        m_plan.reset();
        showOutput();
        schedulePlan();
    });
    showProperties();
    showOutput();
    makePlan();
}

tse::Clip *EditorPage::clipIn(tse::Timeline &t) const
{
    const int track = m_timeline->track(), clip = m_timeline->clip();
    if (track < 0 || clip < 0 || static_cast<std::size_t>(track) >= t.tracks.size() || static_cast<std::size_t>(clip) >= t.tracks[static_cast<std::size_t>(track)].clips.size())
        return nullptr;
    return &t.tracks[static_cast<std::size_t>(track)].clips[static_cast<std::size_t>(clip)];
}

void EditorPage::showFile(const tse::FileIndexPtr &file)
{
    if (!file)
        return;
    // Going back to a file keeps the range that was chosen last
    if (m_monitor->isClip() || m_monitor->source().file != file) {
        tse::Clip c;
        c.file = file;
        for (std::size_t i = 0; i < file->programs.size(); ++i)
            if (file->programs[i].reference >= 0) {
                c.program = static_cast<int>(i);
                break;
            }
        if (file->programs[static_cast<std::size_t>(c.program)].reference < 0)
            return;
        m_timeline->select(m_timeline->track(), -1);
        m_monitor->clear();
        m_monitor->show(c, false);
    }
    showProperties();
}

void EditorPage::forgetFile(const std::string &path)
{
    if (m_monitor->source().file && m_monitor->source().file->path == path && !m_monitor->isClip()) {
        m_monitor->clear();
        showProperties();
    }
}

void EditorPage::addWhole(const tse::FileIndexPtr &file, bool allPrograms)
{
    const tse::Timeline whole = tse::timelineFromFile(file);
    if (whole.tracks.empty())
        return;
    if (!allPrograms) {
        m_document.addClip(whole.tracks.front().clips.front(), trackForNext());
        return;
    }
    m_document.change([&](tse::Timeline &t) {
        for (const tse::Track &track : whole.tracks)
            t.tracks.push_back(track);
    });
}

int EditorPage::trackForNext()
{
    const int track = m_newProgram->isChecked() ? -1 : std::max(m_timeline->track(), 0);
    m_newProgram->setChecked(false);
    return track;
}

void EditorPage::split()
{
    if (!m_monitor->isClip())
        return;
    const tse::Clip &c = m_monitor->source();
    const tse::ProgramInfo &p = c.file->programs[static_cast<std::size_t>(c.program)];
    const std::ptrdiff_t key = tse::keyUnitBefore(p, m_monitor->position());
    if (key >= 0)
        m_document.split(m_timeline->track(), m_timeline->clip(), tse::firstShown(*p.referenceStream(), static_cast<std::size_t>(key)) - p.origin);
}

void EditorPage::removeClip()
{
    if (m_timeline->clip() >= 0)
        m_document.removeClip(m_timeline->track(), m_timeline->clip());
}

void EditorPage::clipSelected(int track, int clip)
{
    if (track >= 0 && clip >= 0) {
        const tse::Clip &c = m_document.timeline().tracks[static_cast<std::size_t>(track)].clips[static_cast<std::size_t>(clip)];
        m_monitor->show(c, true);
        m_timeline->setPlayhead(m_monitor->position());
    } else if (m_monitor->isClip()) {
        m_monitor->clear();
    }
    showProperties();
}

void EditorPage::showProperties()
{
    m_showing = true;
    const tse::Clip &c = m_monitor->source();
    m_clipBox->setTitle(!c.file ? tr("Clip") : m_monitor->isClip() ? tr("Clip on the timeline") : tr("File"));
    m_clipBox->setEnabled(c.file != nullptr);
    m_program->clear();
    m_streams->clear();
    m_exact->setChecked(c.exactOut);
    if (c.file) {
        for (std::size_t i = 0; i < c.file->programs.size(); ++i) {
            const tse::ProgramInfo &p = c.file->programs[i];
            if (p.reference < 0)
                continue;
            m_program->addItem(p.name.empty() ? tr("Program %1").arg(p.number) : tr("%1: %2").arg(p.number).arg(qs(p.name)), static_cast<int>(i));
        }
        m_program->setCurrentIndex(m_program->findData(c.program));
        const tse::ProgramInfo &p = c.file->programs[static_cast<std::size_t>(c.program)];
        for (const tse::StreamInfo &s : p.streams) {
            auto *item = new QTreeWidgetItem(m_streams, {qs(s.description())});
            item->setData(0, Qt::UserRole, s.pid);
            item->setToolTip(0, tr("PID %1, %2").arg(s.pid).arg(rateText(s.bitrate)));
            item->setIcon(0, Theme::dot(s.kind == tse::StreamKind::Video ? Theme::video : s.kind == tse::StreamKind::Audio ? Theme::audio : Theme::faint));
            const bool reference = &s == p.referenceStream();
            item->setFlags(reference ? Qt::ItemIsEnabled : Qt::ItemIsEnabled | Qt::ItemIsUserCheckable);
            item->setCheckState(0, std::find(c.leftOut.begin(), c.leftOut.end(), s.pid) == c.leftOut.end() ? Qt::Checked : Qt::Unchecked);
            if (!reference) {
                auto *delay = new QSpinBox;
                delay->setRange(-2000, 2000);
                delay->setSuffix(tr(" ms"));
                const auto d = c.delays.find(s.pid);
                delay->setValue(d == c.delays.end() ? 0 : static_cast<int>(d->second / tse::kMillisecond));
                m_streams->setItemWidget(item, 1, delay);
                connect(delay, &QSpinBox::editingFinished, this, &EditorPage::storeStreams);
            }
        }
    }
    const int track = m_timeline->track();
    const auto &tracks = m_document.timeline().tracks;
    const bool any = track >= 0 && static_cast<std::size_t>(track) < tracks.size();
    m_programBox->setEnabled(any);
    m_name->setText(any ? qs(tracks[static_cast<std::size_t>(track)].name) : QString());
    m_provider->setText(any ? qs(tracks[static_cast<std::size_t>(track)].provider) : QString());
    m_number->setValue(any ? tracks[static_cast<std::size_t>(track)].programNumber : 0);
    m_showing = false;
}

void EditorPage::storeStreams()
{
    if (m_showing || !m_monitor->source().file)
        return;
    std::vector<int> leftOut;
    std::map<int, tse::Ticks> delays;
    for (int i = 0; i < m_streams->topLevelItemCount(); ++i) {
        QTreeWidgetItem *item = m_streams->topLevelItem(i);
        const int pid = item->data(0, Qt::UserRole).toInt();
        if (item->checkState(0) == Qt::Unchecked)
            leftOut.push_back(pid);
        if (const auto *delay = qobject_cast<QSpinBox *>(m_streams->itemWidget(item, 1)); delay && delay->value())
            delays[pid] = delay->value() * tse::kMillisecond;
    }
    const tse::Clip &now = m_monitor->source();
    if (leftOut == now.leftOut && delays == now.delays)
        return;
    if (m_monitor->isClip()) {
        // Later: the list is built again, which must not happen while it reports a change
        QTimer::singleShot(0, this, [this, leftOut, delays] {
            m_document.change([&](tse::Timeline &t) {
                if (tse::Clip *clip = clipIn(t)) {
                    clip->leftOut = leftOut;
                    clip->delays = delays;
                }
            });
        });
    } else {
        tse::Clip c = now;
        c.leftOut = leftOut;
        c.delays = delays;
        m_monitor->show(c, false);
    }
}

void EditorPage::showOutput()
{
    m_showing = true;
    const tse::MuxSettings &m = m_document.timeline().mux;
    m_rate->set(m.constantRate ? tse::RateMode::Constant : tse::RateMode::Variable, m.bitrate);
    m_pcrInterval->setValue(m.pcrInterval);
    m_start->setText(timeText(m.startPcr));
    m_showing = false;
}

void EditorPage::storeOutput()
{
    if (m_showing)
        return;
    tse::MuxSettings m = m_document.timeline().mux;
    const tse::MuxSettings before = m;
    m.constantRate = m_rate->mode() == tse::RateMode::Constant;
    m.bitrate = m_rate->bitrate();
    m.pcrInterval = m_pcrInterval->value();
    tse::Ticks start = 0;
    if (m_start->text() != timeText(before.startPcr) && tse::parseTime(m_start->text().trimmed().toStdString(), start))
        m.startPcr = tse::wrapped(start, tse::kPcrWrap);
    if (m.constantRate != before.constantRate || m.bitrate != before.bitrate || m.pcrInterval != before.pcrInterval || m.startPcr != before.startPcr)
        m_document.change([&](tse::Timeline &t) { t.mux = m; });
    else
        showOutput();
}

void EditorPage::schedulePlan()
{
    ++m_planRun;
    m_planTimer->start();
}

void EditorPage::makePlan()
{
    const quint64 run = ++m_planRun;
    if (m_document.timeline().tracks.empty()) {
        m_plan.reset();
        m_summary->clear();
        m_result->setText(QStringLiteral("<span style='color:#9da3ad'>%1</span>").arg(tr("Add clips to the timeline to export or send them.")));
        emit planned();
        return;
    }
    struct Result
    {
        tse::TimelinePlanPtr plan;
        std::string error;
    };
    runAsync(this, [timeline = m_document.timeline()] {
        Result r;
        r.plan = tse::planTimeline(timeline, false, r.error);
        return r;
    }, [this, run](const Result &r) {
        if (run != m_planRun)
            return;
        m_plan = r.plan;
        QString text;
        if (!r.plan) {
            text = QStringLiteral("<span style='color:#f85149'>%1</span>").arg(qs(r.error).toHtmlEscaped());
            m_summary->setText(text);
        } else {
            m_rate->suggest(static_cast<double>(r.plan->bitrate));
            text = timeText(r.plan->duration) + ", " + RateBox::describe(tse::OutputRate{r.plan->mux.constantRate, r.plan->bitrate, 0});
            m_summary->setText(r.plan->warnings.empty() ? text : text + QStringLiteral("  <span style='color:#e3a008'>&#9888; ") + (r.plan->warnings.size() == 1 ? tr("1 warning") : tr("%1 warnings").arg(r.plan->warnings.size())) + "</span>");
            QStringList all;
            for (const std::string &w : r.plan->warnings)
                all << qs(w);
            m_summary->setToolTip(all.isEmpty() ? tr("Length and rate of the output") : all.join('\n'));
            if (r.plan->delay > tse::kMillisecond)
                text += tr("<br>Frames wait %1 ms longer in the receiver so that none is late.").arg(r.plan->delay / tse::kMillisecond);
            for (const std::string &w : r.plan->warnings)
                text += QStringLiteral("<br><span style='color:#e3a008'>&#9888;</span> ") + qs(w).toHtmlEscaped();
        }
        m_result->setText(text);
        emit planned();
    });
}
