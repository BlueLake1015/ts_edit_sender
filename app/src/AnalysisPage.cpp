#include "AnalysisPage.h"

#include "MediaLibrary.h"
#include "PlotView.h"
#include "Theme.h"
#include "Util.h"

#include <QBoxLayout>
#include <QComboBox>
#include <QFile>
#include <QFileDialog>
#include <QHeaderView>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QSplitter>
#include <QTableWidget>
#include <QTextStream>

#include <algorithm>
#include <map>

AnalysisPage::AnalysisPage(MediaLibrary &library, QWidget *parent) : QWidget(parent), m_library(library)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(10, 10, 10, 6);
    m_title = new QLabel;
    QFont font = m_title->font();
    font.setBold(true);
    m_title->setFont(font);
    m_title->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(m_title);

    auto *row = new QHBoxLayout;
    m_program = new QComboBox;
    m_program->setMinimumWidth(180);
    m_clock = new QComboBox;
    m_clock->addItem(tr("Automatic"), static_cast<int>(tse::ClockMode::Auto));
    m_clock->addItem(tr("Every PCR as it is"), static_cast<int>(tse::ClockMode::PcrPoints));
    m_clock->addItem(tr("PCR, constant rate"), static_cast<int>(tse::ClockMode::PcrLinear));
    m_clock->addItem(tr("DTS and PTS, without PCR"), static_cast<int>(tse::ClockMode::Stamps));
    m_clock->setToolTip(tr("What the clock of the stream is recovered from.\nAutomatic takes the jitter out of a constant rate, keeps every PCR of a variable one,\nand uses DTS and PTS when there is no PCR or it does not match them."));
    m_insert = new QComboBox;
    m_insert->addItem(tr("Where they are needed"), static_cast<int>(tse::InsertStamps::Auto));
    m_insert->addItem(tr("For every picture"), static_cast<int>(tse::InsertStamps::Always));
    m_insert->addItem(tr("Never"), static_cast<int>(tse::InsertStamps::Never));
    m_insert->setToolTip(tr("Missing PTS and DTS are computed from the picture order and the frame rate.\nMore than 0.7 s without a PTS is against the standard."));
    row->addWidget(new QLabel(tr("Program")));
    row->addWidget(m_program);
    row->addSpacing(16);
    row->addWidget(new QLabel(tr("Recover the clock from")));
    row->addWidget(m_clock);
    row->addSpacing(16);
    row->addWidget(new QLabel(tr("Add missing PTS/DTS")));
    row->addWidget(m_insert);
    row->addStretch(1);
    auto *save = new QPushButton(Theme::icon(Theme::Icon::Save), tr("Values as CSV..."));
    row->addWidget(save);
    layout->addLayout(row);

    m_facts = new QLabel;
    m_facts->setWordWrap(true);
    m_facts->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_facts->setStyleSheet(QStringLiteral("color: #9da3ad"));
    layout->addWidget(m_facts);
    m_warnings = new QLabel;
    m_warnings->setWordWrap(true);
    layout->addWidget(m_warnings);

    auto *splitter = new QSplitter(Qt::Vertical);
    layout->addWidget(splitter, 1);
    m_streams = new QTableWidget(0, 12);
    m_streams->setHorizontalHeaderLabels({tr("PID"), tr("Stream"), tr("Bitrate"), tr("Units"), tr("Key frames"), tr("Counter errors"), tr("Without PTS"), tr("Repaired"), tr("To add"), tr("Moved"), tr("Late"), tr("Scrambled")});
    const char *tips[] = {"", "", "", QT_TR_NOOP("PES packets"), QT_TR_NOOP("Pictures where decoding can start"), QT_TR_NOOP("Jumps of the continuity counter: packets were lost"), QT_TR_NOOP("PES packets without a time stamp"),
                          QT_TR_NOOP("Wrong time stamps that are replaced"), QT_TR_NOOP("Time stamps that are added when the multiplex is rebuilt"), QT_TR_NOOP("Time stamps that had jumped away from the clock and are moved back"),
                          QT_TR_NOOP("Frames that arrive after they should be decoded"), QT_TR_NOOP("Encrypted packets")};
    for (int i = 0; i < 12; ++i) {
        m_streams->horizontalHeaderItem(i)->setToolTip(tr(tips[i]));
        m_streams->horizontalHeaderItem(i)->setTextAlignment((i == 1 ? Qt::AlignLeft : Qt::AlignRight) | Qt::AlignVCenter);
    }
    m_streams->verticalHeader()->hide();
    m_streams->setShowGrid(false);
    m_streams->setAlternatingRowColors(true);
    m_streams->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_streams->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_streams->horizontalHeader()->setHighlightSections(false);
    m_streams->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    m_streams->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_streams->setMinimumHeight(110);
    splitter->addWidget(m_streams);
    auto *plots = new QWidget;
    auto *plotLayout = new QVBoxLayout(plots);
    plotLayout->setContentsMargins(0, 6, 0, 0);
    plotLayout->setSpacing(4);
    for (PlotView **p : {&m_pcr, &m_wait, &m_rate}) {
        *p = new PlotView;
        plotLayout->addWidget(*p, 1);
    }
    for (PlotView *p : {m_pcr, m_wait, m_rate})
        for (PlotView *q : {m_pcr, m_wait, m_rate})
            if (p != q)
                connect(p, &PlotView::viewChanged, q, &PlotView::setView);
    splitter->addWidget(plots);
    splitter->setStretchFactor(1, 1);
    splitter->setSizes({150, 500});

    connect(m_program, &QComboBox::activated, this, &AnalysisPage::showProgram);
    connect(m_clock, &QComboBox::activated, this, &AnalysisPage::applyRecovery);
    connect(m_insert, &QComboBox::activated, this, &AnalysisPage::applyRecovery);
    connect(save, &QPushButton::clicked, this, &AnalysisPage::saveValues);
    connect(&library, &MediaLibrary::itemChanged, this, [this](const QString &path) {
        if (path == m_path)
            refresh();
    });
    connect(&library, &MediaLibrary::listChanged, this, &AnalysisPage::refresh);
    refresh();
}

void AnalysisPage::show(const QString &path)
{
    m_path = path;
    refresh();
}

void AnalysisPage::refresh()
{
    const MediaItem *item = m_library.find(m_path);
    const bool ready = item && item->index;
    m_program->setEnabled(ready);
    m_clock->setEnabled(ready && item->state == MediaItem::State::Ready);
    m_insert->setEnabled(m_clock->isEnabled());
    if (!ready) {
        m_index.reset();
        m_program->clear();
        m_title->setText(!item ? tr("Select a file on the left") : item->state == MediaItem::State::Failed ? item->error : tr("%1 is being read").arg(item->path));
        showProgram();
        return;
    }
    if (item->index == m_index)
        return;
    m_index = item->index;
    m_clock->setCurrentIndex(m_clock->findData(static_cast<int>(item->options.clock)));
    m_insert->setCurrentIndex(m_insert->findData(static_cast<int>(item->options.insert)));
    m_title->setText(tr("%1    %2 MB, %3, %4, %5 byte packets").arg(m_path).arg(static_cast<double>(m_index->bytes) / 1e6, 0, 'f', 1).arg(timeText(m_index->duration), rateText(m_index->bitrate)).arg(m_index->format.size));
    const int before = m_program->currentIndex();
    m_program->clear();
    for (const tse::ProgramInfo &p : m_index->programs)
        m_program->addItem(p.name.empty() ? tr("Program %1").arg(p.number) : tr("%1: %2").arg(p.number).arg(qs(p.name)));
    m_program->setCurrentIndex(std::clamp(before, 0, m_program->count() - 1));
    showProgram();
}

void AnalysisPage::showProgram()
{
    m_streams->setRowCount(0);
    m_warnings->hide();
    const int current = m_program->currentIndex();
    if (!m_index || current < 0) {
        m_facts->clear();
        m_pcr->setData(tr("Distance of the PCRs"), tr("ms"), {});
        m_wait->setData(tr("Time from arrival to decoding"), tr("ms"), {});
        m_rate->setData(tr("Bitrate"), tr("Mbit/s"), {});
        return;
    }
    const tse::ProgramInfo &p = m_index->programs[static_cast<std::size_t>(current)];
    const tse::ClockReport &c = p.clockReport;
    const auto ms = [](tse::Ticks t) { return tse::toSeconds(t) * 1000; };
    QString facts;
    switch (c.method) {
    case tse::ClockReport::Method::PcrLinear: facts = tr("Clock: a line through %1 PCRs. ").arg(c.count); break;
    case tse::ClockReport::Method::PcrPoints: facts = tr("Clock: %1 PCRs as they are. ").arg(c.count); break;
    case tse::ClockReport::Method::Stamps: facts = tr("Clock: from DTS and PTS, %1 PCRs are not used. ").arg(c.count); break;
    case tse::ClockReport::Method::None: facts = tr("No clock could be recovered. "); break;
    }
    if (c.count > 1 && c.averageInterval)
        facts += tr("A PCR every %1 ms, at most %2 ms. ").arg(ms(c.averageInterval), 0, 'f', 1).arg(ms(c.maxInterval), 0, 'f', 1);
    if (c.constantRate)
        facts += tr("Constant rate (CBR), PCR jitter up to %1 µs. ").arg(ms(c.jitter) * 1000, 0, 'f', 2);
    else if (c.method == tse::ClockReport::Method::PcrPoints)
        facts += tr("Variable rate (VBR). ");
    if (m_index->nullPackets)
        facts += tr("%1 % null packets, %2 without them. ").arg(100.0 * static_cast<double>(m_index->nullPackets) / static_cast<double>(m_index->packets), 0, 'f', 1).arg(rateText(m_index->payloadRate()));
    facts += tr("%1 jumps, %2 single wrong PCRs. ").arg(c.discontinuities).arg(c.outliers);
    if (m_index->format.parity)
        facts += tr("Reed-Solomon parity: %1 bytes repaired, %2 packets have too many errors. ").arg(m_index->repairedBytes).arg(m_index->brokenPackets);
    if (m_index->format.inverted)
        facts += tr("As sent by DVB, with inverted sync bytes. ");
    if (m_index->skippedBytes || m_index->errorPackets)
        facts += tr("%1 bytes without synchronisation, %2 packets marked as damaged.").arg(m_index->skippedBytes).arg(m_index->errorPackets);
    m_facts->setText(facts);
    if (!m_index->warnings.empty()) {
        QStringList lines;
        for (const std::string &w : m_index->warnings)
            lines << qs(w).toHtmlEscaped();
        m_warnings->setText(QStringLiteral("<span style='color:#e3a008'>&#9888;</span> ") + lines.join("<br>"));
        m_warnings->show();
    }

    for (const tse::StreamInfo &s : p.streams) {
        const int row = m_streams->rowCount();
        m_streams->insertRow(row);
        const auto keys = std::count_if(s.units.begin(), s.units.end(), [](const tse::PesUnit &u) { return u.randomAccess(); });
        const QString cells[] = {QString::number(s.pid), qs(s.description()), rateText(s.bitrate), QString::number(s.units.size()), s.kind == tse::StreamKind::Video ? QString::number(keys) : QString(),
                                 QString::number(s.ccErrors), QString::number(s.stamps.missing), QString::number(s.stamps.repaired), QString::number(s.stamps.inserted), QString::number(s.stamps.rebased),
                                 QString::number(s.stamps.late), QString::number(s.scrambled)};
        for (int i = 0; i < 12; ++i) {
            auto *item = new QTableWidgetItem(cells[i]);
            if (i != 1)
                item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            if (i >= 5 && cells[i] != "0" && i != 6 && i != 8)
                item->setForeground(Theme::warning);
            m_streams->setItem(row, i, item);
        }
    }

    // Distances of the PCRs, without those over a jump
    PlotSeries pcr{tr("Distance"), Theme::video, {}};
    for (std::size_t i = 1; i < p.pcrs.size() && p.clock.valid(); ++i) {
        const tse::Ticks d = tse::wrapDiff(p.pcrs[i].pcr, p.pcrs[i - 1].pcr, tse::kPcrWrap);
        if (d > 0 && d < 5 * tse::kSecond)
            pcr.points.emplace_back(tse::toSeconds(p.clock.at(p.pcrs[i].packet)), ms(d));
    }
    m_pcr->setData(tr("Distance of the PCRs in ms"), tr("ms"), {pcr}, {{40, tr("DVB limit")}, {100, tr("MPEG limit")}});

    // The first video and up to two audio streams
    std::vector<PlotSeries> wait, rate;
    int videos = 0, audios = 0;
    for (const tse::StreamInfo &s : p.streams) {
        if (s.units.empty() || !p.clock.valid())
            continue;
        QColor color;
        QString name;
        if (s.kind == tse::StreamKind::Video && videos++ == 0) {
            color = Theme::video;
            name = tr("Video (PID %1)").arg(s.pid);
        } else if (s.kind == tse::StreamKind::Audio && audios < 2) {
            color = audios++ ? Theme::second : Theme::audio;
            name = tr("Audio (PID %1)").arg(s.pid);
        } else {
            continue;
        }
        PlotSeries w{name, color, {}}, r{name, color, {}};
        tse::ClockCursor clock(&p.clock);
        std::map<int, double> seconds;
        for (const tse::PesUnit &u : s.units) {
            const tse::Ticks at = clock.at(u.lastPacket);
            w.points.emplace_back(tse::toSeconds(at), ms(u.dts - at));
            seconds[static_cast<int>(tse::toSeconds(at))] += u.packets * tse::kPacketBits;
        }
        const double end = tse::toSeconds(m_index->duration);
        for (const auto &[second, bits] : seconds)
            if (second + 1 <= end) // a torn off second says nothing
                r.points.emplace_back(second + 0.5, bits / 1e6);
        std::sort(w.points.begin(), w.points.end(), [](const QPointF &a, const QPointF &b) { return a.x() < b.x(); });
        wait.push_back(std::move(w));
        rate.push_back(std::move(r));
    }
    m_wait->setData(tr("Time from the arrival of a frame to its decoding in ms (below 0: too late)"), tr("ms"), std::move(wait));
    m_rate->setData(tr("Bitrate in Mbit/s, for each second"), tr("Mbit/s"), std::move(rate));
}

void AnalysisPage::applyRecovery()
{
    tse::RecoveryOptions options;
    options.clock = static_cast<tse::ClockMode>(m_clock->currentData().toInt());
    options.insert = static_cast<tse::InsertStamps>(m_insert->currentData().toInt());
    m_library.setOptions(m_path, options);
}

void AnalysisPage::saveValues()
{
    if (!m_index)
        return;
    const QString path = QFileDialog::getSaveFileName(this, tr("Save the values"), {}, tr("CSV (*.csv)"));
    if (path.isEmpty())
        return;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        QMessageBox::warning(this, tr("Save the values"), file.errorString());
        return;
    }
    QTextStream out(&file);
    out << "value,stream,seconds,number\n";
    const std::pair<const char *, const PlotView *> all[] = {{"pcr_distance_ms", m_pcr}, {"wait_ms", m_wait}, {"mbit_per_s", m_rate}};
    for (const auto &[name, plot] : all)
        for (const PlotSeries &s : plot->series())
            for (const QPointF &p : s.points)
                out << name << ",\"" << s.name << "\"," << QString::number(p.x(), 'f', 6) << ',' << QString::number(p.y(), 'f', 4) << '\n';
}
