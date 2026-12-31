#include "MainWindow.h"

#include "AnalysisPage.h"
#include "EditorPage.h"
#include "FramePreview.h"
#include "MediaPanel.h"
#include "Monitor.h"
#include "RateBox.h"
#include "SenderPage.h"
#include "Theme.h"
#include "TimelineView.h"
#include "Util.h"
#include "WriteDialog.h"

#include <QAbstractSpinBox>
#include <QCloseEvent>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QDir>
#include <QDockWidget>
#include <QDragEnterEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QSaveFile>
#include <QSettings>
#include <QSplitter>
#include <QStatusBar>
#include <QTabWidget>
#include <QToolBar>

#include <algorithm>
#include <cmath>

static const char *const kMediaFilter = QT_TRANSLATE_NOOP("MainWindow", "Transport streams (*.ts *.m2ts *.mts *.m2t *.trp *.tp *.mpg);;All files (*)");
static const char *const kProjectFilter = QT_TRANSLATE_NOOP("MainWindow", "Projects (*.tsproj)");

MainWindow::MainWindow(QWidget *parent) : QMainWindow(parent)
{
    setAcceptDrops(true);
    auto *splitter = new QSplitter(Qt::Horizontal);
    m_media = new MediaPanel(m_library);
    m_editor = new EditorPage(m_document);
    m_sender = new SenderPage(m_library, m_document);
    m_analysis = new AnalysisPage(m_library);
    m_tabs = new QTabWidget;
    m_tabs->setDocumentMode(true);
    m_tabs->addTab(m_editor, tr("Editor"));
    m_tabs->addTab(m_sender, tr("Sender"));
    m_tabs->addTab(m_analysis, tr("Analysis"));
    splitter->addWidget(m_media);
    splitter->addWidget(m_tabs);
    splitter->setStretchFactor(1, 1);
    splitter->setSizes({262, 1180});
    setCentralWidget(splitter);

    auto *dock = new QDockWidget(tr("Messages"), this);
    dock->setObjectName(QStringLiteral("messages"));
    m_log = new QPlainTextEdit;
    m_log->setReadOnly(true);
    m_log->setMaximumBlockCount(2000);
    dock->setWidget(m_log);
    addDockWidget(Qt::BottomDockWidgetArea, dock);
    dock->hide();
    m_status = new QLabel;
    statusBar()->addWidget(m_status, 1);

    buildActions();
    menuBar()->findChild<QMenu *>(QStringLiteral("view"))->addAction(dock->toggleViewAction());

    connect(m_media, &MediaPanel::addFilesRequested, this, &MainWindow::addFiles);
    connect(m_media, &MediaPanel::selected, this, [this](const QString &path) {
        m_analysis->show(path);
        const MediaItem *item = m_library.find(path);
        if (item && item->index)
            m_editor->showFile(item->index);
    });
    connect(m_media, &MediaPanel::addToTimeline, this, [this](const QString &path, bool all) {
        const MediaItem *item = m_library.find(path);
        if (item && item->state == MediaItem::State::Ready) {
            m_editor->addWhole(item->index, all);
            m_tabs->setCurrentWidget(m_editor);
        }
    });
    connect(m_media, &MediaPanel::sendRequested, this, [this](const QStringList &paths) {
        m_sender->addFiles(paths);
        m_tabs->setCurrentWidget(m_sender);
    });
    connect(m_media, &MediaPanel::restampRequested, this, &MainWindow::restamp);
    connect(m_media, &MediaPanel::removeRequested, this, &MainWindow::removeFiles);
    connect(m_sender, &SenderPage::reported, this, &MainWindow::report);
    connect(m_sender, &SenderPage::edited, this, [this] {
        m_document.touch();
        updateTitle();
    });
    connect(&m_library, &MediaLibrary::ready, this, [this](const QString &path) {
        const MediaItem *item = m_library.find(path);
        m_document.replaceFile(item->index);
        if (m_media->current().isEmpty())
            m_media->select(path);
        else if (m_media->current() == path && !m_editor->monitor()->isClip())
            m_editor->showFile(item->index);
        report(tr("%1: %2, %3").arg(QFileInfo(path).fileName(), timeText(item->index->duration), rateText(item->index->bitrate)));
        for (const std::string &w : item->index->warnings)
            report(QFileInfo(path).fileName() + ": " + qs(w));
    });
    connect(&m_library, &MediaLibrary::itemChanged, this, [this](const QString &path) {
        const MediaItem *item = m_library.find(path);
        if (item && item->state == MediaItem::State::Failed)
            report(item->error);
    });
    connect(&m_library, &MediaLibrary::idle, this, &MainWindow::restoreTimeline);
    auto update = [this] {
        m_undo->setEnabled(m_document.canUndo());
        m_redo->setEnabled(m_document.canRedo());
        m_export->setEnabled(m_editor->plan() != nullptr);
        updateTitle();
    };
    connect(&m_document, &Document::changed, this, update);
    connect(m_editor, &EditorPage::planned, this, update);
    update();

    QSettings settings;
    resize(1360, 860);
    restoreGeometry(settings.value("geometry").toByteArray());
    if (!FramePreview::available())
        report(tr("This build has no FFmpeg, so the editor shows positions but no pictures."));
}

MainWindow::~MainWindow()
{
    m_sender->clear();
    // The pages use the library and the document, which are members and go first otherwise
    delete takeCentralWidget();
}

void MainWindow::buildActions()
{
    auto *bar = addToolBar(tr("Main"));
    bar->setObjectName(QStringLiteral("main"));
    bar->setMovable(false);
    bar->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    bar->setIconSize({16, 16});
    setContextMenuPolicy(Qt::NoContextMenu);

    QMenu *file = menuBar()->addMenu(tr("&File"));
    QMenu *edit = menuBar()->addMenu(tr("&Edit"));
    QMenu *clip = menuBar()->addMenu(tr("&Clip"));
    QMenu *view = menuBar()->addMenu(tr("&View"));
    view->setObjectName(QStringLiteral("view"));

    file->addAction(tr("&New project"), QKeySequence::New, this, &MainWindow::newProject);
    auto *open = file->addAction(Theme::icon(Theme::Icon::Open), tr("&Open project..."), QKeySequence::Open, this, &MainWindow::chooseProject);
    auto *save = file->addAction(Theme::icon(Theme::Icon::Save), tr("&Save project"), QKeySequence::Save, this, [this] { this->save(); });
    file->addAction(tr("Save project &as..."), QKeySequence::SaveAs, this, [this] { saveAs(); });
    file->addSeparator();
    file->addAction(Theme::icon(Theme::Icon::Add), tr("&Add files..."), QKeySequence(Qt::CTRL | Qt::Key_I), this, &MainWindow::addFiles);
    m_export = file->addAction(Theme::icon(Theme::Icon::Export), tr("&Export timeline..."), QKeySequence(Qt::CTRL | Qt::Key_E), this, &MainWindow::chooseExport);
    file->addSeparator();
    file->addAction(tr("&Quit"), QKeySequence::Quit, this, &QWidget::close);

    m_undo = edit->addAction(Theme::icon(Theme::Icon::Undo), tr("&Undo"), QKeySequence::Undo, &m_document, &Document::undo);
    m_redo = edit->addAction(Theme::icon(Theme::Icon::Redo), tr("&Redo"), QKeySequence::Redo, &m_document, &Document::redo);

    // Single keys must reach text fields: they only work while none has the focus
    auto key = [this](QMenu *menu, const QString &text, const QKeySequence &keys, auto action) {
        auto *a = menu->addAction(text, this, [this, action] {
            if (m_tabs->currentWidget() == m_editor)
                action();
        });
        a->setShortcut(keys);
        return a;
    };
    Monitor *monitor = m_editor->monitor();
    key(clip, tr("Start here"), Qt::Key_I, [monitor] { monitor->setIn(); });
    key(clip, tr("End here"), Qt::Key_O, [monitor] { monitor->setOut(); });
    key(clip, tr("Add to timeline"), Qt::Key_Return, [this, monitor] {
        // In a text field, Enter finishes the input
        QWidget *focus = focusWidget();
        if (qobject_cast<QLineEdit *>(focus) || qobject_cast<QAbstractSpinBox *>(focus))
            focus->clearFocus();
        else
            monitor->add();
    });
    clip->addSeparator();
    key(clip, tr("Split"), Qt::Key_S, [this] { m_editor->split(); });
    key(clip, tr("Remove"), Qt::Key_Delete, [this] { m_editor->removeClip(); });
    clip->addSeparator();
    key(clip, tr("Previous picture"), Qt::Key_Left, [monitor] { monitor->step(-1, false); });
    key(clip, tr("Next picture"), Qt::Key_Right, [monitor] { monitor->step(1, false); });
    key(clip, tr("Previous key frame"), Qt::Key_PageUp, [monitor] { monitor->step(-1, true); });
    key(clip, tr("Next key frame"), Qt::Key_PageDown, [monitor] { monitor->step(1, true); });

    const QStringList names{tr("&Editor"), tr("&Sender"), tr("&Analysis")};
    for (int i = 0; i < 3; ++i)
        view->addAction(names[i], QKeySequence(Qt::CTRL | static_cast<Qt::Key>(Qt::Key_1 + i)), this, [this, i] { m_tabs->setCurrentIndex(i); });
    view->addSeparator();

    open->setIconText(tr("Open"));
    save->setIconText(tr("Save"));
    m_export->setIconText(tr("Export"));
    bar->addAction(open);
    bar->addAction(save);
    bar->addSeparator();
    bar->addAction(m_undo);
    bar->addAction(m_redo);
    bar->addSeparator();
    bar->addAction(m_export);
    bar->addAction(Theme::icon(Theme::Icon::Send), tr("Send timeline"), this, [this] {
        ChannelConfig c;
        c.name = tr("Timeline");
        c.timeline = true;
        m_sender->addChannel(c);
        m_tabs->setCurrentWidget(m_sender);
    })->setToolTip(tr("Make a channel that sends the timeline directly, without a file"));
}

void MainWindow::report(const QString &text)
{
    m_status->setText(text);
    m_log->appendPlainText(QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss  ")) + text);
}

void MainWindow::updateTitle()
{
    const QString name = m_project.isEmpty() ? tr("New project") : QFileInfo(m_project).completeBaseName();
    setWindowTitle(tr("%1%2 - TsEditSender").arg(name, m_document.modified() ? "*" : ""));
}

void MainWindow::addFiles()
{
    QSettings settings;
    const QStringList paths = QFileDialog::getOpenFileNames(this, tr("Add files"), settings.value("folder").toString(), tr(kMediaFilter));
    if (paths.isEmpty())
        return;
    settings.setValue("folder", QFileInfo(paths.first()).absolutePath());
    openPaths(paths);
}

void MainWindow::openPaths(const QStringList &paths)
{
    QStringList media;
    for (const QString &path : paths) {
        if (path.endsWith(QStringLiteral(".tsproj"), Qt::CaseInsensitive)) {
            if (mayDiscard())
                openProject(path);
            return;
        }
        media << path;
    }
    m_library.add(media);
    if (m_media->current().isEmpty() && !media.isEmpty()) // not the one that happens to be read first
        m_media->select(MediaLibrary::normalized(media.first()));
    m_document.touch();
    updateTitle();
}

void MainWindow::removeFiles(const QStringList &paths)
{
    for (const QString &path : paths) {
        const std::string name = path.toStdString();
        if (m_document.uses(name)
            && QMessageBox::question(this, tr("Remove"), tr("%1 is used on the timeline. Remove its clips as well?").arg(QFileInfo(path).fileName())) != QMessageBox::Yes)
            continue;
        m_document.removeFile(name);
        m_editor->forgetFile(name);
        m_library.remove(path);
    }
}

// ---- Projects ----

bool MainWindow::saveTo(const QString &path)
{
    QJsonObject o;
    o["format"] = "TsEditSender project";
    o["version"] = 1;
    QJsonArray media;
    const QDir folder = QFileInfo(path).absoluteDir();
    for (const MediaItem &m : m_library.items()) {
        QJsonObject x;
        x["path"] = m.path;
        x["relative"] = folder.relativeFilePath(m.path);
        x["clock"] = static_cast<int>(m.options.clock);
        x["insertStamps"] = static_cast<int>(m.options.insert);
        media << x;
    }
    o["media"] = media;
    QJsonArray tracks;
    for (const tse::Track &t : m_document.timeline().tracks) {
        QJsonObject x;
        x["name"] = qs(t.name);
        x["provider"] = qs(t.provider);
        x["number"] = t.programNumber;
        QJsonArray clips;
        for (const tse::Clip &c : t.clips) {
            QJsonObject y;
            y["path"] = qs(c.file->path);
            y["program"] = c.file->programs[static_cast<std::size_t>(c.program)].number;
            y["in"] = static_cast<double>(c.in); // exact up to 2^53, which is ten years
            if (c.out != tse::kNoTime)
                y["out"] = static_cast<double>(c.out);
            y["exactOut"] = c.exactOut;
            QJsonArray left;
            for (int pid : c.leftOut)
                left << pid;
            y["leftOut"] = left;
            QJsonObject delays;
            for (const auto &[pid, delay] : c.delays)
                delays[QString::number(pid)] = static_cast<double>(delay);
            y["delays"] = delays;
            clips << y;
        }
        x["clips"] = clips;
        tracks << x;
    }
    o["programs"] = tracks;
    const tse::MuxSettings &m = m_document.timeline().mux;
    QJsonObject mux;
    mux["constantRate"] = m.constantRate;
    mux["bitrate"] = static_cast<double>(m.bitrate);
    mux["pcrInterval"] = m.pcrInterval;
    mux["startPcr"] = static_cast<double>(m.startPcr);
    o["output"] = mux;
    QJsonArray channels;
    for (const Channel *c : m_sender->channels())
        channels << c->config().toJson();
    o["channels"] = channels;

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(QJsonDocument(o).toJson()) < 0 || !file.commit()) {
        QMessageBox::warning(this, tr("Save project"), tr("%1 cannot be written: %2").arg(path, file.errorString()));
        return false;
    }
    m_project = path;
    m_document.setSaved();
    updateTitle();
    report(tr("Saved %1").arg(path));
    return true;
}

bool MainWindow::openProject(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        QMessageBox::warning(this, tr("Open project"), tr("%1 cannot be read: %2").arg(path, file.errorString()));
        return false;
    }
    QJsonParseError wrong;
    QJsonObject o = QJsonDocument::fromJson(file.readAll(), &wrong).object();
    if (wrong.error != QJsonParseError::NoError || o["format"].toString() != "TsEditSender project") {
        QMessageBox::warning(this, tr("Open project"), tr("%1 is not a project of this program").arg(path));
        return false;
    }
    m_sender->clear();
    m_document.reset({});
    m_editor->monitor()->clear();
    m_library.clear();
    m_project = path;

    // Files that have moved together with the project are found by their relative path
    QJsonObject moved;
    const QDir folder = QFileInfo(path).absoluteDir();
    std::vector<std::pair<QString, tse::RecoveryOptions>> media;
    for (const QJsonValue &v : o["media"].toArray()) {
        const QString saved = v["path"].toString(), relative = QDir::cleanPath(folder.absoluteFilePath(v["relative"].toString()));
        const QString found = !QFileInfo::exists(saved) && QFileInfo::exists(relative) ? relative : saved;
        moved[saved] = found;
        tse::RecoveryOptions r;
        r.clock = static_cast<tse::ClockMode>(std::clamp(v["clock"].toInt(), 0, 3));
        r.insert = static_cast<tse::InsertStamps>(std::clamp(v["insertStamps"].toInt(), 0, 2));
        media.emplace_back(found, r);
    }
    o["moved"] = moved;
    m_pending = o;
    for (const auto &[file_, options] : media)
        m_library.add({file_}, options);
    if (!m_library.busy())
        restoreTimeline();
    updateTitle();
    return true;
}

// Second part of opening a project, as soon as its files have been read
void MainWindow::restoreTimeline()
{
    if (m_pending.isEmpty())
        return;
    const QJsonObject o = m_pending;
    m_pending = {};
    const QJsonObject moved = o["moved"].toObject();
    auto place = [&](const QString &saved) { return moved.contains(saved) ? moved[saved].toString() : saved; };
    tse::Timeline t;
    int lost = 0;
    for (const QJsonValue &v : o["programs"].toArray()) {
        tse::Track track;
        track.name = v["name"].toString().toStdString();
        track.provider = v["provider"].toString().toStdString();
        track.programNumber = v["number"].toInt();
        for (const QJsonValue &w : v["clips"].toArray()) {
            const MediaItem *item = m_library.find(MediaLibrary::normalized(place(w["path"].toString())));
            tse::Clip c;
            c.program = -1;
            if (item && item->index) {
                c.file = item->index;
                for (std::size_t i = 0; i < c.file->programs.size(); ++i)
                    if (c.file->programs[i].number == w["program"].toInt() && c.file->programs[i].reference >= 0)
                        c.program = static_cast<int>(i);
            }
            if (c.program < 0) {
                ++lost;
                continue;
            }
            c.in = static_cast<tse::Ticks>(w["in"].toDouble());
            c.out = w["out"].isDouble() ? static_cast<tse::Ticks>(w["out"].toDouble()) : tse::kNoTime;
            c.exactOut = w["exactOut"].toBool();
            for (const QJsonValue &pid : w["leftOut"].toArray())
                c.leftOut.push_back(pid.toInt());
            const QJsonObject delays = w["delays"].toObject();
            for (auto i = delays.begin(); i != delays.end(); ++i)
                c.delays[i.key().toInt()] = static_cast<tse::Ticks>(i.value().toDouble());
            track.clips.push_back(c);
        }
        if (!track.clips.empty())
            t.tracks.push_back(track);
    }
    const QJsonObject mux = o["output"].toObject();
    t.mux.constantRate = mux["constantRate"].toBool(true);
    t.mux.bitrate = static_cast<std::int64_t>(mux["bitrate"].toDouble());
    t.mux.pcrInterval = mux["pcrInterval"].toInt(30);
    t.mux.startPcr = static_cast<std::int64_t>(mux["startPcr"].toDouble());
    m_document.reset(t);
    for (const QJsonValue &v : o["channels"].toArray()) {
        ChannelConfig c = ChannelConfig::fromJson(v.toObject());
        for (QString &path : c.files)
            path = place(path);
        m_sender->addChannel(c);
    }
    m_document.setSaved();
    updateTitle();
    if (lost)
        QMessageBox::warning(this, tr("Open project"), tr("Clips that are missing because their files cannot be read: %1. Save the project under another name if you want to keep them.").arg(lost));
}

bool MainWindow::save() { return m_project.isEmpty() ? saveAs() : saveTo(m_project); }

bool MainWindow::saveAs()
{
    QString path = QFileDialog::getSaveFileName(this, tr("Save project"), m_project, tr(kProjectFilter));
    if (path.isEmpty())
        return false;
    if (!path.endsWith(QStringLiteral(".tsproj"), Qt::CaseInsensitive))
        path += QStringLiteral(".tsproj");
    return saveTo(path);
}

bool MainWindow::mayDiscard()
{
    const bool anything = !m_document.timeline().tracks.empty() || !m_sender->channels().empty();
    if (!m_document.modified() || !anything)
        return true;
    const auto answer = QMessageBox::question(this, tr("Project"), tr("Save the changes to the project?"), QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel);
    return answer == QMessageBox::Discard || (answer == QMessageBox::Save && save());
}

void MainWindow::newProject()
{
    if (!mayDiscard())
        return;
    m_pending = {};
    m_sender->clear();
    m_document.reset({});
    m_editor->monitor()->clear();
    m_library.clear();
    m_project.clear();
    m_document.setSaved();
    updateTitle();
}

void MainWindow::chooseProject()
{
    if (!mayDiscard())
        return;
    const QString path = QFileDialog::getOpenFileName(this, tr("Open project"), {}, tr(kProjectFilter));
    if (!path.isEmpty())
        openProject(path);
}

// ---- Writing files ----

// Files that are being read must not be overwritten
bool MainWindow::isSource(const QString &path) const
{
    const QFileInfo target(path);
    return std::any_of(m_library.items().begin(), m_library.items().end(), [&](const MediaItem &m) {
        return QFileInfo(m.path) == target || m.path.compare(MediaLibrary::normalized(path), Qt::CaseInsensitive) == 0;
    });
}

void MainWindow::chooseExport()
{
    QSettings settings;
    int packetSize = 188;
    const QString path = WriteDialog::askForFile(this, tr("Export timeline"), settings.value("exportFolder").toString(), packetSize);
    if (path.isEmpty())
        return;
    settings.setValue("exportFolder", QFileInfo(path).absolutePath());
    exportTo(path, packetSize);
}

bool MainWindow::exportTo(const QString &path, int packetSize)
{
    if (isSource(path)) {
        QMessageBox::warning(this, tr("Export"), tr("%1 is one of the files of this project. Choose another name.").arg(path));
        return false;
    }
    WriteDialog dialog(path, [timeline = m_document.timeline()](std::string &error) -> std::unique_ptr<tse::PacketSource> {
        auto plan = tse::planTimeline(timeline, false, error);
        return plan ? tse::openTimeline(plan) : nullptr;
    }, packetSize, this);
    dialog.exec();
    if (dialog.result().ok)
        report(tr("Exported %1").arg(path));
    return dialog.result().ok;
}

void MainWindow::restamp(const QString &source)
{
    const MediaItem *item = m_library.find(source);
    if (!item || !item->index)
        return;
    QDialog question(this);
    question.setWindowTitle(tr("New time stamps"));
    auto *form = new QFormLayout(&question);
    auto *help = new QLabel(tr("All packets and tables of %1 stay. PCR, PTS and DTS are written anew from the recovered clock, so that jumps and wrong values disappear.").arg(QFileInfo(source).fileName()));
    help->setWordWrap(true);
    help->setMinimumWidth(420);
    auto *first = new QLineEdit(QStringLiteral("00:00:00.000"));
    first->setToolTip(tr("Hours:minutes:seconds. Empty: as in the file"));
    auto *rate = new RateBox(true);
    rate->suggest(std::ceil(1.5 * item->index->payloadRate() / 1e5) * 1e5);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, &question, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &question, &QDialog::reject);
    form->addRow(help);
    form->addRow(tr("Clock starts at"), first);
    form->addRow(tr("Bitrate"), rate);
    form->addRow(buttons);
    if (question.exec() != QDialog::Accepted)
        return;
    const QString text = first->text();
    tse::FileSourceOptions options;
    options.rate = rate->mode();
    options.bitrate = rate->bitrate();
    tse::Ticks start = 0;
    if (!text.trimmed().isEmpty()) {
        if (!tse::parseTime(text.trimmed().toStdString(), start) || start < 0) {
            QMessageBox::warning(this, tr("New time stamps"), tr("%1 is not a time").arg(text));
            return;
        }
        options.startPcr = tse::wrapped(start, tse::kPcrWrap);
    }
    const QFileInfo info(source);
    int packetSize = 188;
    const QString path = WriteDialog::askForFile(this, tr("New time stamps"), info.dir().filePath(info.completeBaseName() + "_restamped.ts"), packetSize);
    if (!path.isEmpty())
        restampTo(source, path, options, packetSize);
}

bool MainWindow::restampTo(const QString &source, const QString &path, const tse::FileSourceOptions &options, int packetSize)
{
    const MediaItem *item = m_library.find(source);
    if (!item || !item->index)
        return false;
    if (isSource(path)) {
        QMessageBox::warning(this, tr("New time stamps"), tr("%1 is one of the files of this project. Choose another name.").arg(path));
        return false;
    }
    WriteDialog dialog(path, [index = item->index, options](std::string &error) -> std::unique_ptr<tse::PacketSource> {
        auto s = tse::openFiles({index}, options);
        error = s->error();
        return error.empty() ? std::move(s) : nullptr;
    }, packetSize, this);
    dialog.exec();
    if (dialog.result().ok)
        report(tr("Written %1").arg(path));
    return dialog.result().ok;
}

// ---- Window ----

void MainWindow::closeEvent(QCloseEvent *event)
{
    if (m_sender->anyActive()
        && QMessageBox::question(this, tr("Quit"), tr("Channels are still sending. Stop them and quit?")) != QMessageBox::Yes) {
        event->ignore();
        return;
    }
    if (!mayDiscard()) {
        event->ignore();
        return;
    }
    m_sender->stopAll();
    QSettings().setValue("geometry", saveGeometry());
    event->accept();
}

void MainWindow::dragEnterEvent(QDragEnterEvent *event)
{
    if (event->mimeData()->hasUrls())
        event->acceptProposedAction();
}

void MainWindow::dropEvent(QDropEvent *event)
{
    QStringList paths;
    for (const QUrl &url : event->mimeData()->urls())
        if (url.isLocalFile())
            paths << url.toLocalFile();
    openPaths(paths);
}
