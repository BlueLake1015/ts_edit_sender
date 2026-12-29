#include "SenderPage.h"

#include "Document.h"
#include "MediaLibrary.h"
#include "RateBox.h"
#include "Theme.h"
#include "Util.h"

#include <QBoxLayout>
#include <QCheckBox>
#include <QComboBox>
#include <QDragEnterEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMimeData>
#include <QNetworkInterface>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QSplitter>
#include <QTableWidget>
#include <QTimer>
#include <QToolButton>

#include <algorithm>
#include <cmath>
#include <set>

namespace {

enum Column { kState, kName, kSourceColumn, kDestination, kRate, kBitrate, kPosition, kPasses, kAccuracy, kErrors, kColumns };

QString stateText(Channel::State s)
{
    switch (s) {
    case Channel::State::Stopped: return SenderPage::tr("Stopped");
    case Channel::State::Waiting: return SenderPage::tr("Reading files");
    case Channel::State::Preparing: return SenderPage::tr("Preparing");
    case Channel::State::Running: return SenderPage::tr("On air");
    case Channel::State::Paused: return SenderPage::tr("Paused");
    case Channel::State::Finished: return SenderPage::tr("Finished");
    case Channel::State::Failed: return SenderPage::tr("Failed");
    }
    return {};
}

QColor stateColor(Channel::State s)
{
    switch (s) {
    case Channel::State::Running: return Theme::good;
    case Channel::State::Waiting:
    case Channel::State::Preparing:
    case Channel::State::Paused: return Theme::warning;
    case Channel::State::Failed: return Theme::bad;
    default: return Theme::faint;
    }
}

} // namespace

SenderPage::SenderPage(MediaLibrary &library, Document &document, QWidget *parent) : QWidget(parent), m_library(library), m_document(document)
{
    setAcceptDrops(true);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    auto *bar = new QHBoxLayout;
    bar->setContentsMargins(10, 10, 10, 8);
    auto button = [&](Theme::Icon icon, const QString &text, const QString &tip, auto action) {
        auto *b = new QPushButton(Theme::icon(icon), text);
        b->setToolTip(tip);
        connect(b, &QPushButton::clicked, this, action);
        bar->addWidget(b);
        return b;
    };
    button(Theme::Icon::Add, tr("Files..."), tr("A new channel for each file"), [this] {
        addFiles(QFileDialog::getOpenFileNames(this, tr("Files to send"), {}, tr("Transport streams (*.ts *.m2ts *.mts *.m2t *.trp *.tp *.mpg);;All files (*)")));
    });
    button(Theme::Icon::Add, tr("Timeline"), tr("A new channel that sends the timeline of the editor"), [this] {
        ChannelConfig c;
        c.name = tr("Timeline");
        c.timeline = true;
        addChannel(c);
    });
    m_remove = button(Theme::Icon::Remove, tr("Remove"), tr("Remove the selected channels"), [this] { remove(); });
    bar->addStretch(1);
    m_start = button(Theme::Icon::Play, tr("Start"), tr("Start the selected channels"), [this] {
        for (Channel *c : chosen())
            c->start();
    });
    m_pause = button(Theme::Icon::Pause, tr("Pause"), tr("Pause or go on"), [this] {
        for (Channel *c : chosen())
            c->togglePause();
    });
    m_stop = button(Theme::Icon::Stop, tr("Stop"), tr("Stop the selected channels"), [this] {
        for (Channel *c : chosen())
            c->stop();
    });
    bar->addSpacing(16);
    button(Theme::Icon::Play, tr("Start all"), {}, [this] {
        for (Channel *c : m_channels)
            c->start();
    });
    button(Theme::Icon::Stop, tr("Stop all"), {}, [this] { stopAll(); });
    layout->addLayout(bar);

    auto *splitter = new QSplitter(Qt::Horizontal);
    layout->addWidget(splitter, 1);
    m_table = new QTableWidget(0, kColumns);
    m_table->setHorizontalHeaderLabels({tr("State"), tr("Channel"), tr("Source"), tr("Destination"), tr("Rate"), tr("Bitrate"), tr("Sent"), tr("Passes"), tr("Delay in µs"), tr("Errors")});
    m_table->horizontalHeaderItem(kAccuracy)->setToolTip(tr("How long after its exact time a datagram was given to the network, on average and at most"));
    m_table->horizontalHeaderItem(kErrors)->setToolTip(tr("Datagrams that the network did not take, and times when the source was too slow"));
    m_table->verticalHeader()->hide();
    m_table->verticalHeader()->setDefaultSectionSize(30);
    m_table->setShowGrid(false);
    m_table->setAlternatingRowColors(true);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_table->horizontalHeader()->setHighlightSections(false);
    m_table->horizontalHeader()->setStretchLastSection(true);
    const int widths[] = {82, 90, 92, 156, 44, 90, 66, 54, 88, 50};
    for (int i = 0; i < kColumns; ++i) {
        m_table->setColumnWidth(i, widths[i]);
        m_table->horizontalHeaderItem(i)->setTextAlignment((i >= kBitrate ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignVCenter);
    }
    splitter->addWidget(m_table);

    // Settings of the selected channel
    m_details = new QWidget;
    auto *details = new QVBoxLayout(m_details);
    auto *sourceBox = new QGroupBox(tr("Source"));
    auto *sourceForm = new QFormLayout(sourceBox);
    m_name = new QLineEdit;
    m_source = new QComboBox;
    m_source->addItems({tr("Files, one after the other"), tr("Timeline of the editor")});
    m_files = new QListWidget;
    m_files->setMaximumHeight(84);
    m_files->setTextElideMode(Qt::ElideMiddle);
    m_fileBox = new QWidget;
    auto *fileRow = new QHBoxLayout(m_fileBox);
    fileRow->setContentsMargins(0, 0, 0, 0);
    fileRow->addWidget(m_files, 1);
    auto *fileButtons = new QVBoxLayout;
    auto fileButton = [&](Theme::Icon icon, const QString &tip, auto action) {
        auto *b = new QToolButton;
        b->setIcon(Theme::icon(icon));
        b->setToolTip(tip);
        connect(b, &QToolButton::clicked, this, [this, action] {
            action();
            storeConfig();
        });
        fileButtons->addWidget(b);
    };
    fileButton(Theme::Icon::Add, tr("Add files"), [this] {
        const QStringList paths = QFileDialog::getOpenFileNames(this, tr("Files to send"), {}, tr("Transport streams (*.ts *.m2ts *.mts *.m2t *.trp *.tp *.mpg);;All files (*)"));
        for (const QString &path : paths) {
            auto *i = new QListWidgetItem(QFileInfo(path).fileName(), m_files);
            i->setData(Qt::UserRole, MediaLibrary::normalized(path));
            i->setToolTip(path);
        }
        m_library.add(paths);
    });
    fileButton(Theme::Icon::Remove, tr("Remove"), [this] { delete m_files->takeItem(m_files->currentRow()); });
    auto move = [this](int by) {
        const int row = m_files->currentRow();
        if (row < 0 || row + by < 0 || row + by >= m_files->count())
            return;
        auto *i = m_files->takeItem(row);
        m_files->insertItem(row + by, i);
        m_files->setCurrentRow(row + by);
    };
    fileButton(Theme::Icon::Up, tr("Earlier"), [move] { move(-1); });
    fileButton(Theme::Icon::Down, tr("Later"), [move] { move(1); });
    fileButtons->addStretch(1);
    fileRow->addLayout(fileButtons);
    m_loop = new QCheckBox(tr("Repeat endlessly"));
    sourceForm->addRow(tr("Name"), m_name);
    sourceForm->addRow(tr("Send"), m_source);
    sourceForm->addRow(QString(), m_fileBox);
    sourceForm->addRow(QString(), m_loop);
    details->addWidget(sourceBox);

    auto *networkBox = new QGroupBox(tr("Destination"));
    auto *networkForm = new QFormLayout(networkBox);
    m_protocol = new QComboBox;
    m_protocol->addItems({tr("RTP (RFC 2250)"), tr("UDP")});
    m_host = new QLineEdit;
    m_host->setToolTip(tr("Address or host name; 224.0.0.0 to 239.255.255.255 is multicast"));
    m_port = new QSpinBox;
    m_port->setRange(1, 65535);
    m_interface = new QComboBox;
    m_interface->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_interface->setMinimumContentsLength(18);
    m_ttl = new QSpinBox;
    m_ttl->setRange(1, 255);
    m_ttl->setToolTip(tr("Number of routers the packets may pass"));
    m_dscp = new QSpinBox;
    m_dscp->setRange(0, 63);
    m_dscp->setToolTip(tr("Priority in the network. Windows ignores it unless a QoS policy allows it."));
    m_packets = new QSpinBox;
    m_packets->setRange(1, 7);
    m_packets->setToolTip(tr("7 packets fill an Ethernet frame"));
    networkForm->addRow(tr("Protocol"), m_protocol);
    networkForm->addRow(tr("Address"), m_host);
    networkForm->addRow(tr("Port"), m_port);
    networkForm->addRow(tr("Interface"), m_interface);
    auto *small = new QHBoxLayout;
    small->addWidget(m_ttl, 1);
    small->addWidget(new QLabel(tr("DSCP")));
    small->addWidget(m_dscp, 1);
    networkForm->addRow(tr("TTL"), small);
    networkForm->addRow(tr("TS packets"), m_packets);
    details->addWidget(networkBox);

    auto *clockBox = new QGroupBox(tr("Clock and bitrate"));
    auto *clockForm = new QFormLayout(clockBox);
    m_mode = new QComboBox;
    m_mode->addItem(tr("Rebuild the multiplex"), ChannelConfig::Rebuild);
    m_mode->addItem(tr("Keep packets, continuous stamps"), ChannelConfig::Continuous);
    m_mode->addItem(tr("Keep every bit"), ChannelConfig::Original);
    m_modeHelp = new QLabel;
    m_modeHelp->setWordWrap(true);
    m_modeHelp->setStyleSheet(QStringLiteral("color: #9da3ad"));
    m_rate = new RateBox(true);
    m_clockForm = clockForm;
    clockForm->addRow(tr("Mode"), m_mode);
    clockForm->addRow(m_modeHelp);
    clockForm->addRow(tr("Bitrate"), m_rate);
    details->addWidget(clockBox);
    m_numbers = new QLabel;
    m_numbers->setWordWrap(true);
    m_numbers->setTextInteractionFlags(Qt::TextSelectableByMouse);
    details->addWidget(m_numbers);
    details->addStretch(1);

    auto *scroll = new QScrollArea;
    scroll->setWidget(m_details);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setMinimumWidth(330);
    splitter->addWidget(scroll);
    splitter->setStretchFactor(0, 1);
    splitter->setSizes({900, 350});

    connect(m_table, &QTableWidget::itemSelectionChanged, this, [this] {
        showConfig();
        updateButtons();
    });
    connect(m_table, &QTableWidget::cellDoubleClicked, this, [this] {
        if (Channel *c = current())
            c->active() ? c->stop() : c->start();
    });
    for (QLineEdit *e : {m_name, m_host})
        connect(e, &QLineEdit::editingFinished, this, &SenderPage::storeConfig);
    for (QComboBox *b : {m_source, m_protocol, m_interface, m_mode})
        connect(b, &QComboBox::activated, this, &SenderPage::storeConfig);
    for (QSpinBox *b : {m_port, m_ttl, m_dscp, m_packets})
        connect(b, &QSpinBox::valueChanged, this, &SenderPage::storeConfig);
    connect(m_rate, &RateBox::changed, this, &SenderPage::storeConfig);
    // The rate of the timeline and of files that have just been read
    const auto refresh = [this] {
        showMode();
        for (std::size_t i = 0; i < m_channels.size(); ++i)
            if (!m_channels[i]->active())
                updateRow(static_cast<int>(i));
    };
    connect(&m_document, &Document::changed, this, refresh);
    connect(&m_library, &MediaLibrary::itemChanged, this, refresh);
    connect(m_loop, &QCheckBox::toggled, this, &SenderPage::storeConfig);

    auto *timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, [this] {
        for (std::size_t i = 0; i < m_channels.size(); ++i)
            if (m_channels[i]->active()) {
                m_channels[i]->poll();
                updateRow(static_cast<int>(i));
            }
        updateButtons();
    });
    timer->start(400);
    refreshInterfaces();
    showConfig();
    updateButtons();
}

void SenderPage::refreshInterfaces()
{
    m_interface->clear();
    m_interface->addItem(tr("Automatic"), QString());
    for (const QNetworkInterface &i : QNetworkInterface::allInterfaces()) {
        if (!(i.flags() & QNetworkInterface::IsUp))
            continue;
        for (const QNetworkAddressEntry &e : i.addressEntries()) {
            const QHostAddress a = e.ip();
            if (a.protocol() == QAbstractSocket::IPv4Protocol || !a.isLinkLocal())
                m_interface->addItem(QStringLiteral("%1 (%2)").arg(a.toString(), i.humanReadableName()), a.toString());
        }
    }
}

QString SenderPage::freeAddress() const
{
    std::set<QString> used;
    for (const Channel *c : m_channels)
        used.insert(qs(c->config().destination.host));
    for (int i = 1; i < 255; ++i) {
        const QString host = QStringLiteral("239.10.10.%1").arg(i);
        if (!used.count(host))
            return host;
    }
    return QStringLiteral("239.10.10.1");
}

Channel *SenderPage::addChannel(ChannelConfig config)
{
    if (config.destination.host == tse::Destination{}.host)
        config.destination.host = freeAddress().toStdString();
    if (config.name.isEmpty())
        config.name = tr("Channel %1").arg(m_channels.size() + 1);
    auto *c = new Channel(m_library, m_document, this);
    c->setConfig(config);
    m_channels.push_back(c);
    const int row = m_table->rowCount();
    m_table->insertRow(row);
    for (int i = 0; i < kColumns; ++i) {
        auto *item = new QTableWidgetItem;
        if (i >= kBitrate)
            item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        m_table->setItem(row, i, item);
    }
    connect(c, &Channel::changed, this, [this, c] {
        const auto it = std::find(m_channels.begin(), m_channels.end(), c);
        if (it != m_channels.end())
            updateRow(static_cast<int>(it - m_channels.begin()));
        updateButtons();
    });
    connect(c, &Channel::reported, this, &SenderPage::reported);
    updateRow(row);
    m_table->selectRow(row);
    emit edited();
    return c;
}

void SenderPage::addFiles(const QStringList &paths)
{
    m_library.add(paths);
    for (const QString &path : paths) {
        ChannelConfig c;
        c.name = QFileInfo(path).completeBaseName();
        c.files << MediaLibrary::normalized(path);
        addChannel(c);
    }
}

void SenderPage::clear()
{
    stopAll();
    m_table->setRowCount(0);
    for (Channel *c : m_channels)
        delete c;
    m_channels.clear();
    showConfig();
    updateButtons();
}

bool SenderPage::anyActive() const
{
    return std::any_of(m_channels.begin(), m_channels.end(), [](const Channel *c) { return c->active(); });
}

void SenderPage::stopAll()
{
    for (Channel *c : m_channels)
        c->stop();
}

Channel *SenderPage::current() const
{
    const auto rows = m_table->selectionModel()->selectedRows();
    return rows.size() == 1 && rows[0].row() < static_cast<int>(m_channels.size()) ? m_channels[static_cast<std::size_t>(rows[0].row())] : nullptr;
}

std::vector<Channel *> SenderPage::chosen() const
{
    std::vector<Channel *> list;
    for (const QModelIndex &i : m_table->selectionModel()->selectedRows())
        if (i.row() < static_cast<int>(m_channels.size()))
            list.push_back(m_channels[static_cast<std::size_t>(i.row())]);
    return list;
}

void SenderPage::remove()
{
    for (Channel *c : chosen()) {
        c->stop();
        const auto it = std::find(m_channels.begin(), m_channels.end(), c);
        const int row = static_cast<int>(it - m_channels.begin());
        m_channels.erase(it);
        m_table->removeRow(row);
        c->deleteLater();
    }
    showConfig();
    updateButtons();
    emit edited();
}

void SenderPage::updateRow(int row)
{
    const Channel &c = *m_channels[static_cast<std::size_t>(row)];
    const ChannelConfig &g = c.config();
    const tse::SenderStats &s = c.stats();
    const bool sent = s.datagrams > 0 || c.state() == Channel::State::Running;
    auto set = [&](int column, const QString &text) { m_table->item(row, column)->setText(text); };
    m_table->item(row, kState)->setIcon(Theme::dot(stateColor(c.state())));
    m_table->item(row, kState)->setToolTip(c.message());
    set(kState, stateText(c.state()));
    set(kName, g.name);
    QString source = g.timeline ? tr("Timeline") : g.files.isEmpty() ? tr("No file") : QFileInfo(g.files.first()).fileName();
    if (g.files.size() > 1 && !g.timeline)
        source = c.active() && !s.source.item.empty() ? qs(s.source.item) : tr("%1 files").arg(g.files.size());
    set(kSourceColumn, source);
    m_table->item(row, kSourceColumn)->setToolTip(g.timeline ? QString() : g.files.join('\n'));
    set(kDestination, g.address());
    set(kRate, rateName(c));
    m_table->item(row, kRate)->setToolTip(g.timeline ? tr("The output settings of the editor") : RateBox::describe(g.rate, g.bitrate));
    set(kBitrate, sent ? rateText(s.bitrate) : QString());
    set(kPosition, sent ? timeText(s.position).left(8) : QString());
    set(kPasses, sent ? QString::number(s.source.loop) : QString());
    set(kAccuracy, sent ? tr("%1 / %2").arg(s.averageDelay, 0, 'f', 0).arg(s.maxDelay, 0, 'f', 0) : QString());
    set(kErrors, sent ? QString::number(s.errors + s.underruns) : QString());
    m_table->item(row, kErrors)->setForeground(s.errors + s.underruns ? Theme::bad : Theme::text);
    if (&c == current()) {
        QString text;
        if (!c.message().isEmpty())
            text = QStringLiteral("<span style='color:#f85149'>%1</span><br>").arg(c.message().toHtmlEscaped());
        if (sent) {
            text += RateBox::describe(c.rate());
            if (c.rate().delay > tse::kMillisecond)
                text += tr(", frames wait %1 ms longer in the receiver so that none is late").arg(c.rate().delay / tse::kMillisecond);
            text += tr("<br>") + tr("%1 packets in %2 datagrams, %3 not accepted by the network, %4 interruptions of the source, %5 packets later than their picture")
                        .arg(s.packets).arg(s.datagrams).arg(s.errors).arg(s.underruns).arg(s.source.late);
        }
        m_numbers->setText(text);
    }
}

void SenderPage::updateButtons()
{
    const auto list = chosen();
    const bool active = std::any_of(list.begin(), list.end(), [](const Channel *c) { return c->active(); });
    const bool idle = std::any_of(list.begin(), list.end(), [](const Channel *c) { return !c->active(); });
    m_start->setEnabled(idle);
    m_stop->setEnabled(active);
    m_pause->setEnabled(std::any_of(list.begin(), list.end(), [](const Channel *c) { return c->state() == Channel::State::Running || c->state() == Channel::State::Paused; }));
    m_remove->setEnabled(!list.empty());
    m_details->setEnabled(list.size() == 1 && !active); // the settings of a running channel stay as they are
}

void SenderPage::showConfig()
{
    Channel *c = current();
    m_showing = true;
    const ChannelConfig g = c ? c->config() : ChannelConfig{};
    m_name->setText(c ? g.name : QString());
    m_source->setCurrentIndex(g.timeline ? 1 : 0);
    m_files->clear();
    for (const QString &path : g.files) {
        auto *i = new QListWidgetItem(QFileInfo(path).fileName(), m_files);
        i->setData(Qt::UserRole, path);
        i->setToolTip(path);
    }
    m_loop->setChecked(g.loop);
    m_protocol->setCurrentIndex(g.destination.rtp ? 0 : 1);
    m_host->setText(c ? qs(g.destination.host) : QString());
    m_port->setValue(g.destination.port);
    int found = m_interface->findData(qs(g.destination.interfaceAddress));
    if (found < 0) {
        m_interface->addItem(tr("%1 (not present)").arg(qs(g.destination.interfaceAddress)), qs(g.destination.interfaceAddress));
        found = m_interface->count() - 1;
    }
    m_interface->setCurrentIndex(found);
    m_ttl->setValue(g.destination.ttl);
    m_dscp->setValue(g.destination.dscp);
    m_packets->setValue(g.destination.packetsPerDatagram);
    m_mode->setCurrentIndex(m_mode->findData(static_cast<int>(g.mode)));
    m_rate->setSourceAllowed(true); // showMode() takes it away where it is no choice
    m_rate->set(g.rate, g.bitrate);
    m_numbers->clear();
    m_showing = false;
    storeConfig(); // only shows and hides what depends on it
    if (c)
        updateRow(static_cast<int>(std::find(m_channels.begin(), m_channels.end(), c) - m_channels.begin()));
}

QString SenderPage::rateName(const Channel &channel) const
{
    const ChannelConfig &g = channel.config();
    if (channel.stats().datagrams > 0 || channel.state() == Channel::State::Running)
        return RateBox::name(channel.rate().constant);
    if (g.timeline)
        return RateBox::name(m_document.timeline().mux.constantRate);
    if (g.mode == ChannelConfig::Rebuild || (g.mode == ChannelConfig::Continuous && g.rate != tse::RateMode::Source))
        return RateBox::name(g.rate != tse::RateMode::Variable);
    bool constant = !g.files.isEmpty();
    for (const QString &path : g.files) {
        const MediaItem *item = m_library.find(MediaLibrary::normalized(path));
        if (!item || !item->index || !item->index->master())
            return {};
        constant = constant && item->index->master()->clockReport.constantRate;
    }
    return g.files.isEmpty() ? QString() : RateBox::name(constant);
}

// A fixed rate begins with one that works
double SenderPage::suggestedRate() const
{
    double rate = 0;
    for (int i = 0; i < m_files->count(); ++i) {
        const MediaItem *item = m_library.find(MediaLibrary::normalized(m_files->item(i)->data(Qt::UserRole).toString()));
        if (item && item->index && item->index->master())
            rate = std::max(rate, item->index->master()->clockReport.constantRate ? item->index->bitrate : 1.5 * item->index->payloadRate());
    }
    return std::ceil(rate / 1e5 - 0.001) * 1e5;
}

// Shows and explains what the source and the mode allow
void SenderPage::showMode()
{
    const bool timeline = m_source->currentIndex() == 1;
    const auto mode = static_cast<ChannelConfig::Mode>(m_mode->currentData().toInt());
    m_fileBox->setVisible(!timeline);
    m_mode->setEnabled(!timeline);
    m_clockForm->setRowVisible(m_rate, !timeline);
    m_rate->setSourceAllowed(mode != ChannelConfig::Rebuild);
    if (mode == ChannelConfig::Original)
        m_rate->set(tse::RateMode::Source, 0);
    m_rate->setEnabled(mode != ChannelConfig::Original);
    m_rate->suggest(suggestedRate());
    const tse::MuxSettings &mux = m_document.timeline().mux;
    m_modeHelp->setText(timeline ? tr("The timeline is multiplexed anew with the output settings of the editor: %1.").arg(RateBox::describe(mux.constantRate ? tse::RateMode::Constant : tse::RateMode::Variable, mux.bitrate))
                            : mode == ChannelConfig::Rebuild ? tr("New PCR, PTS and DTS. Files follow each other without any gap, sound included. Only programs with video or audio are sent.")
                            : mode == ChannelConfig::Original ? tr("The stream is sent exactly as it is in the file, at the rate of the file. Receivers see a jump whenever a file ends.")
                            : m_rate->mode() == tse::RateMode::Source ? tr("All packets and tables stay. PCR, PTS, DTS and counters go on when a file ends or repeats.")
                                                                      : tr("All packets and tables stay in their order, only null packets are added or taken out. PCRs get the values for their new places."));
}

void SenderPage::storeConfig()
{
    if (m_showing)
        return;
    showMode();
    const bool timeline = m_source->currentIndex() == 1;
    const auto mode = static_cast<ChannelConfig::Mode>(m_mode->currentData().toInt());
    Channel *c = current();
    if (!c || c->active())
        return;
    ChannelConfig g = c->config();
    const QJsonObject before = g.toJson();
    g.name = m_name->text();
    g.timeline = timeline;
    g.files.clear();
    for (int i = 0; i < m_files->count(); ++i)
        g.files << m_files->item(i)->data(Qt::UserRole).toString();
    g.loop = m_loop->isChecked();
    g.mode = mode;
    g.rate = m_rate->mode();
    g.bitrate = m_rate->bitrate();
    g.destination.rtp = m_protocol->currentIndex() == 0;
    g.destination.host = m_host->text().trimmed().toStdString();
    g.destination.port = m_port->value();
    g.destination.interfaceAddress = m_interface->currentData().toString().toStdString();
    g.destination.ttl = m_ttl->value();
    g.destination.dscp = m_dscp->value();
    g.destination.packetsPerDatagram = m_packets->value();
    if (g.toJson() == before)
        return;
    c->setConfig(g);
    emit edited();
}

void SenderPage::dragEnterEvent(QDragEnterEvent *event)
{
    if (event->mimeData()->hasUrls())
        event->acceptProposedAction();
}

void SenderPage::dropEvent(QDropEvent *event)
{
    QStringList paths;
    for (const QUrl &url : event->mimeData()->urls())
        if (url.isLocalFile())
            paths << url.toLocalFile();
    addFiles(paths);
}
