// Works with the real windows of the program.
//   ui_tests                      checks the functions with streams made for it
//   ui_tests rates                CBR and VBR on all pages
//   ui_tests <folder> FILE FILE   also saves pictures of the pages with these files
#include "AnalysisPage.h"
#include "Channel.h"
#include "EditorPage.h"
#include "FramePreview.h"
#include "MainWindow.h"
#include "MediaPanel.h"
#include "Monitor.h"
#include "RateBox.h"
#include "SenderPage.h"
#include "TestStream.h"
#include "Theme.h"
#include "TimelineView.h"
#include "WriteDialog.h"

#include <QApplication>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QMouseEvent>
#include <QPushButton>
#include <QScreen>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QUdpSocket>

#include <algorithm>
#include <cstdio>
#include <functional>

static int g_failures = 0;
#define CHECK(x) \
    do { \
        if (!(x)) { \
            ++g_failures; \
            std::printf("FAILED line %d: %s\n", __LINE__, #x); \
        } \
    } while (false)

static bool waitFor(const std::function<bool()> &condition, int ms = 15000)
{
    QElapsedTimer timer;
    timer.start();
    while (!condition() && timer.elapsed() < ms)
        QApplication::processEvents(QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents, 20);
    return condition();
}

static void settle(int ms)
{
    QTimer::singleShot(ms, qApp, [] {});
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < ms)
        QApplication::processEvents(QEventLoop::AllEvents, 10);
}

// Closes the export window as soon as it is finished
static void closeWhenDone()
{
    auto *timer = new QTimer(qApp);
    QObject::connect(timer, &QTimer::timeout, qApp, [timer] {
        auto *dialog = qobject_cast<WriteDialog *>(QApplication::activeModalWidget());
        if (dialog && (dialog->result().ok || !dialog->result().error.empty())) {
            timer->deleteLater();
            dialog->findChild<QPushButton *>()->click();
        }
    });
    timer->start(20);
}

static void mouse(QWidget *w, QEvent::Type type, QPointF at, Qt::MouseButtons buttons)
{
    QMouseEvent e(type, at, w->mapToGlobal(at), type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton, buttons, Qt::NoModifier);
    QApplication::sendEvent(w, &e);
}

// As a user does it: opens the list and takes the entry
static bool choose(QComboBox *box, const QString &text)
{
    const int i = box->findText(text);
    if (i < 0 || !box->isEnabled())
        return false;
    box->setCurrentIndex(i);
    emit box->activated(i);
    return true;
}

static QComboBox *boxWith(QWidget *parent, const QString &text)
{
    for (QComboBox *box : parent->findChildren<QComboBox *>())
        if (box->findText(text) >= 0)
            return box;
    return nullptr;
}

// CBR and VBR in the editor, in every mode of a channel and for a new file
static void rates()
{
    QTemporaryDir folder;
    const QString file = MediaLibrary::normalized(folder.filePath("rate.ts")), project = folder.filePath("p.tsproj");
    test::StreamOptions o;
    o.frames = 150; // 6 s
    test::save(file.toStdString(), test::makeStream(o));
    MainWindow w;
    w.resize(1360, 860);
    w.show();
    w.openPaths({file});
    CHECK(waitFor([&] { return !w.library().busy(); }));

    // Editor
    w.editor()->addWhole(w.library().find(file)->index, true);
    auto *rate = w.editor()->findChild<RateBox *>();
    CHECK(rate && rate->mode() == tse::RateMode::Constant && rate->bitrate() == 0);
    if (!rate)
        return;
    auto *choice = rate->findChild<QComboBox *>();
    auto *number = rate->findChild<QDoubleSpinBox *>();
    CHECK(choice->findText("As in the file") < 0 && !number->isVisible());
    const tse::MuxSettings &mux = w.document().timeline().mux;
    CHECK(waitFor([&] { return w.editor()->plan() && w.editor()->plan()->bitrate == 2'000'000; }));
    CHECK(choose(choice, "CBR, fixed rate") && number->isVisible() && mux.constantRate && mux.bitrate == 2'000'000); // begins with what was found
    number->setValue(4);
    CHECK(mux.bitrate == 4'000'000);
    CHECK(waitFor([&] { return w.editor()->plan() && w.editor()->plan()->bitrate == 4'000'000; }));
    CHECK(choose(choice, "VBR, limited peak") && !mux.constantRate && mux.bitrate == 4'000'000);
    CHECK(choose(choice, "VBR") && !mux.constantRate && mux.bitrate == 0 && !number->isVisible());
    w.document().undo();
    CHECK(rate->bitrate() == 4'000'000 && rate->mode() == tse::RateMode::Variable && number->isVisible());

    // Channel
    ChannelConfig c;
    c.name = "Rate";
    c.files << file;
    c.loop = false;
    QUdpSocket receiver;
    CHECK(receiver.bind(QHostAddress::LocalHost, 0));
    c.destination.host = "127.0.0.1";
    c.destination.port = receiver.localPort();
    w.sender()->addChannel(c);
    w.tabs()->setCurrentIndex(1);
    w.sender()->findChild<QTableWidget *>()->selectRow(0);
    Channel *channel = w.sender()->channels()[0];
    rate = w.sender()->findChild<RateBox *>();
    choice = rate->findChild<QComboBox *>();
    number = rate->findChild<QDoubleSpinBox *>();
    QComboBox *mode = boxWith(w.sender(), "Keep every bit");
    CHECK(mode && rate->mode() == tse::RateMode::Source && rate->isEnabled());
    if (!mode)
        return;
    const auto shown = [&] {
        for (int i = 0; i < w.sender()->findChild<QTableWidget *>()->columnCount(); ++i)
            if (w.sender()->findChild<QTableWidget *>()->horizontalHeaderItem(i)->text() == "Rate")
                return w.sender()->findChild<QTableWidget *>()->item(0, i)->text();
        return QString();
    };
    CHECK(shown() == "CBR"); // the file has it
    CHECK(choose(choice, "VBR") && channel->config().rate == tse::RateMode::Variable && shown() == "VBR");
    CHECK(choose(choice, "CBR, fixed rate") && channel->config().bitrate == 2'000'000);
    number->setValue(3);
    CHECK(channel->config().rate == tse::RateMode::Constant && channel->config().bitrate == 3'000'000);
    CHECK(choose(mode, "Keep every bit") && !rate->isEnabled() && channel->config().rate == tse::RateMode::Source);
    CHECK(choose(mode, "Rebuild the multiplex") && rate->isEnabled() && choice->findText("As in the file") < 0 && channel->config().rate == tse::RateMode::Constant);
    CHECK(choose(mode, "Keep packets, continuous stamps") && choice->findText("As in the file") == 0);
    CHECK(choose(choice, "CBR, fixed rate"));
    number->setValue(3);

    // It is really sent like that
    const auto received = [&] {
        test::Bytes all;
        channel->start();
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 2500 && channel->state() != Channel::State::Failed) {
            waitFor([&] { return receiver.hasPendingDatagrams(); }, 50);
            while (receiver.hasPendingDatagrams()) {
                QByteArray data(static_cast<qsizetype>(receiver.pendingDatagramSize()), 0);
                receiver.readDatagram(data.data(), data.size());
                all.insert(all.end(), data.begin() + 12, data.end());
            }
            channel->poll();
        }
        channel->stop();
        settle(50);
        while (receiver.hasPendingDatagrams())
            receiver.readDatagram(nullptr, 0);
        const test::Demuxed d = test::demux(all, true);
        if (!d.problem.empty() || !d.ccErrors.empty()) // datagrams that this program was too slow to read?
            std::printf("received %zu bytes, %zu PIDs with wrong counters, %s\n", all.size(), d.ccErrors.size(), d.problem.c_str());
        return d;
    };
    test::Demuxed d = received();
    const auto &pcr = d.pcr[0x100];
    CHECK(d.problem.empty() && d.ccErrors.empty() && d.nulls > 0 && pcr.size() > 20);
    if (pcr.size() > 20) {
        const double seconds = static_cast<double>(pcr.back().second - pcr.front().second) / 27e6;
        CHECK(std::abs(static_cast<double>(pcr.back().first - pcr.front().first) * 188 * 8 / seconds - 3e6) < 100);
    }
    CHECK(channel->rate().constant && channel->rate().bitrate == 3'000'000);
    CHECK(choose(choice, "VBR"));
    d = received();
    CHECK(d.problem.empty() && d.ccErrors.empty() && d.nulls == 0 && d.pcr[0x100].size() > 20 && !channel->rate().constant);
    CHECK(choose(choice, "CBR, fixed rate"));
    number->setValue(0.3);
    channel->start();
    CHECK(waitFor([&] { return channel->state() == Channel::State::Failed; }) && channel->message().contains("too low"));

    // The project keeps it
    CHECK(w.saveTo(project) && w.openProject(project));
    CHECK(waitFor([&] { return !w.loading() && !w.library().busy(); }));
    CHECK(w.sender()->channels().size() == 1 && w.sender()->channels()[0]->config().rate == tse::RateMode::Constant && w.sender()->channels()[0]->config().bitrate == 300'000);
    CHECK(!mux.constantRate && mux.bitrate == 4'000'000);
    QJsonObject old = c.toJson(); // a project from before
    old.remove("rate");
    old["constantRate"] = false;
    CHECK(ChannelConfig::fromJson(old).rate == tse::RateMode::Source);
    old["mode"] = "rebuild";
    CHECK(ChannelConfig::fromJson(old).rate == tse::RateMode::Variable);

    // A new file
    tse::FileSourceOptions options;
    options.rate = tse::RateMode::Variable;
    const QString out = folder.filePath("vbr.ts");
    closeWhenDone();
    CHECK(w.restampTo(file, out, options, 204));
    std::string error;
    const tse::FileIndexPtr result = tse::scanFile(out.toStdString(), {}, error);
    CHECK(result && result->nullPackets == 0 && !result->master()->clockReport.constantRate);
    CHECK(result && result->format.size == 204 && result->format.parity && result->brokenPackets == 0);
    CHECK(WriteDialog::packetSizeOf("M2TS, 192 byte packets (*.m2ts)") == 192 && WriteDialog::packetSizeOf("ATSC: 208 (*.ts)") == 208 && WriteDialog::packetSizeOf({}) == 188);
    w.document().setSaved();
}

static void functions()
{
    QTemporaryDir folder;
    const QString a = folder.filePath("first.ts"), b = folder.filePath("second.ts"), out = folder.filePath("out.ts"), project = folder.filePath("p.tsproj");
    test::StreamOptions o;
    o.frames = 250; // 10 s
    test::save(a.toStdString(), test::makeStream(o));
    o.frames = 150;
    o.videoPid = 0x300;
    o.audioPid = 0x301;
    o.firstNumber = 1000;
    test::save(b.toStdString(), test::makeStream(o));

    MainWindow w;
    w.resize(1360, 860);
    w.show();
    w.openPaths({a, b, a});
    CHECK(w.library().items().size() == 2);
    CHECK(waitFor([&] { return !w.library().busy(); }));
    CHECK(waitFor([&] { return w.editor()->monitor()->source().file != nullptr; }));

    // A part of the first file: 2 s to 5 s
    Monitor *m = w.editor()->monitor();
    CHECK(!m->isClip());
    m->seek(tse::fromSeconds(2.4));
    m->setIn();
    CHECK(m->source().in == tse::fromSeconds(2));
    m->seek(tse::fromSeconds(5));
    m->setOut();
    CHECK(m->source().out == tse::fromSeconds(5));
    m->step(1, false);
    CHECK(m->position() == tse::fromSeconds(5.04));
    m->step(-1, true);
    CHECK(m->position() == tse::fromSeconds(5));
    m->step(-1, true);
    CHECK(m->position() == tse::fromSeconds(4));
    m->add();
    const auto &tracks = w.document().timeline().tracks;
    CHECK(tracks.size() == 1 && tracks[0].clips.size() == 1);
    // The second file whole
    w.media()->select(b);
    CHECK(waitFor([&] { return m->source().file && m->source().file->name() == "second.ts"; }));
    m->add();
    CHECK(tracks.size() == 1 && tracks[0].clips.size() == 2);
    CHECK(waitFor([&] { return w.editor()->plan() != nullptr; }));
    CHECK(w.editor()->plan() && w.editor()->plan()->duration == 225 * test::kFrame);

    // Split, undo, redo, move
    w.editor()->timeline()->select(0, 1);
    CHECK(m->isClip());
    m->seek(tse::fromSeconds(3.5));
    w.editor()->split();
    CHECK(tracks[0].clips.size() == 3 && tracks[0].clips[1].out == tse::fromSeconds(3) && tracks[0].clips[2].in == tse::fromSeconds(3));
    w.document().undo();
    CHECK(tracks[0].clips.size() == 2);
    w.document().redo();
    CHECK(tracks[0].clips.size() == 3);
    w.document().moveClip(0, 2, 0, 0);
    CHECK(tracks[0].clips[0].in == tse::fromSeconds(3));
    w.document().undo();
    // With the mouse: drag the right edge of the first clip from 5 s to 4 s
    TimelineView *view = w.editor()->timeline();
    view->fit();
    const double scale = (view->viewport()->width() - 150 - 24) / 9.0;
    const QPointF edge(150 + 3 * scale - 5, 26 + 30);
    mouse(view->viewport(), QEvent::MouseButtonPress, edge, Qt::LeftButton);
    mouse(view->viewport(), QEvent::MouseMove, edge - QPointF(1.1 * scale, 0), Qt::LeftButton);
    mouse(view->viewport(), QEvent::MouseButtonRelease, edge - QPointF(1.1 * scale, 0), Qt::NoButton);
    CHECK(tracks[0].clips[0].out == tse::fromSeconds(4));
    // Drag the first clip behind the last one
    const QPointF body(150 + 0.6 * scale, 26 + 30), end(150 + 7.9 * scale, 26 + 30);
    mouse(view->viewport(), QEvent::MouseButtonPress, body, Qt::LeftButton);
    mouse(view->viewport(), QEvent::MouseMove, body + QPointF(20, 0), Qt::LeftButton);
    mouse(view->viewport(), QEvent::MouseMove, end, Qt::LeftButton);
    mouse(view->viewport(), QEvent::MouseButtonRelease, end, Qt::NoButton);
    CHECK(tracks[0].clips[2].file->name() == "first.ts" && view->clip() == 2);
    // Another program next to it
    w.editor()->addWhole(w.library().find(a)->index, true);
    CHECK(tracks.size() == 2);

    // Export
    CHECK(waitFor([&] { return w.editor()->plan() != nullptr; }));
    closeWhenDone();
    CHECK(w.exportTo(out));
    std::string error;
    tse::FileIndexPtr result = tse::scanFile(out.toStdString(), {}, error);
    CHECK(result && result->programs.size() == 2);
    if (result) {
        CHECK(result->programs[0].streams[0].units.size() == 200 && result->programs[1].streams[0].units.size() == 250);
        CHECK(result->programs[0].streams[0].ccErrors == 0 && result->warnings.empty());
    }

    // Save and open again
    ChannelConfig c;
    c.name = "Test";
    c.files << a << b;
    c.mode = ChannelConfig::Rebuild;
    QUdpSocket receiver;
    CHECK(receiver.bind(QHostAddress::LocalHost, 0));
    c.destination.host = "127.0.0.1";
    c.destination.port = receiver.localPort();
    w.sender()->addChannel(c);
    const std::vector<tse::Track> before = tracks;
    CHECK(w.saveTo(project));
    CHECK(w.openProject(project));
    CHECK(waitFor([&] { return !w.loading() && !w.library().busy(); }));
    CHECK(tracks.size() == before.size());
    for (std::size_t i = 0; i < std::min(tracks.size(), before.size()); ++i) {
        CHECK(tracks[i].clips.size() == before[i].clips.size());
        for (std::size_t k = 0; k < std::min(tracks[i].clips.size(), before[i].clips.size()); ++k)
            CHECK(tracks[i].clips[k].in == before[i].clips[k].in && tracks[i].clips[k].out == before[i].clips[k].out && tracks[i].clips[k].file->path == before[i].clips[k].file->path);
    }

    // Other settings for the clock reach the timeline
    tse::RecoveryOptions options;
    options.clock = tse::ClockMode::Stamps;
    w.library().setOptions(MediaLibrary::normalized(a), options);
    CHECK(waitFor([&] { return !w.library().busy(); }));
    CHECK(tracks[1].clips[0].file->programs[0].clockReport.method == tse::ClockReport::Method::Stamps);
    w.analysis()->show(MediaLibrary::normalized(a));

    // Send: the channel from the project, and the timeline itself
    CHECK(w.sender()->channels().size() == 1);
    if (w.sender()->channels().empty())
        return;
    Channel *files = w.sender()->channels()[0];
    CHECK(files->config().files.size() == 2 && files->config().destination.port == receiver.localPort());
    int datagrams = 0, wrong = 0;
    QObject::connect(&receiver, &QUdpSocket::readyRead, &receiver, [&] {
        while (receiver.hasPendingDatagrams()) {
            QByteArray data(static_cast<qsizetype>(receiver.pendingDatagramSize()), 0);
            receiver.readDatagram(data.data(), data.size());
            ++datagrams;
            wrong += data.size() != 12 + 7 * 188 || static_cast<unsigned char>(data[0]) != 0x80 || data[1] != 33 || data[12] != 0x47;
        }
    });
    files->start();
    CHECK(waitFor([&] { return datagrams > 200 || files->state() == Channel::State::Failed; }));
    if (!files->message().isEmpty())
        std::printf("%s\n", qPrintable(files->message()));
    CHECK(wrong == 0 && files->state() == Channel::State::Running);
    c.timeline = true;
    c.destination.rtp = false;
    c.destination.port = 9; // discard
    Channel *timeline = w.sender()->addChannel(c);
    timeline->start();
    CHECK(waitFor([&] { timeline->poll(); return timeline->stats().packets > 100 || timeline->state() == Channel::State::Failed; }));
    w.sender()->stopAll();
    CHECK(!w.sender()->anyActive() && files->state() == Channel::State::Stopped);
    c.destination.host = "no.such.host.invalid";
    Channel *bad = w.sender()->addChannel(c);
    bad->start();
    CHECK(waitFor([&] { return bad->state() == Channel::State::Failed; }));
    CHECK(!bad->message().isEmpty());

    // A file that is no transport stream
    test::save(folder.filePath("text.ts").toStdString(), test::Bytes(5000, 'x'));
    w.openPaths({folder.filePath("text.ts")});
    CHECK(waitFor([&] { return !w.library().busy(); }));
    const MediaItem *text = w.library().find(folder.filePath("text.ts"));
    CHECK(text && text->state == MediaItem::State::Failed && !text->error.isEmpty());
    w.document().setSaved();
}

static void pictures(const QString &folder, const QStringList &files)
{
    MainWindow w;
    w.resize(1440, 900);
    w.show();
    w.openPaths(files);
    CHECK(waitFor([&] { return !w.library().busy(); }));
    Monitor *m = w.editor()->monitor();
    for (const QString &file : files) {
        w.media()->select(MediaLibrary::normalized(file));
        settle(100);
        m->seek(tse::fromSeconds(4));
        m->setIn();
        m->seek(tse::fromSeconds(12));
        m->setOut();
        m->add();
    }
    w.editor()->addWhole(w.library().find(MediaLibrary::normalized(files.last()))->index, true);
    w.editor()->timeline()->select(0, 0);
    m->seek(tse::fromSeconds(6.5));
    waitFor([&] { return w.editor()->plan() != nullptr; });
    settle(1500);
    CHECK(w.grab().save(folder + "/editor.png"));

    for (int i = 0; i < files.size(); ++i) {
        ChannelConfig c;
        c.name = QFileInfo(files[i]).completeBaseName();
        c.files << files[i];
        c.mode = i % 2 ? ChannelConfig::Rebuild : ChannelConfig::Continuous;
        if (i == 0) {
            c.rate = tse::RateMode::Constant;
            c.bitrate = 6'000'000;
        } else if (i == 2) {
            c.rate = tse::RateMode::Variable;
        }
        c.destination.host = "127.0.0.1";
        c.destination.port = 40000 + 2 * i;
        c.destination.rtp = i % 3 != 2;
        w.sender()->addChannel(c)->start();
    }
    ChannelConfig c;
    c.name = "Timeline";
    c.timeline = true;
    c.destination.host = "127.0.0.1";
    c.destination.port = 40100;
    w.sender()->addChannel(c)->start();
    c.name = "Reserve";
    w.sender()->addChannel(c);
    w.tabs()->setCurrentIndex(1);
    w.sender()->findChild<QTableWidget *>()->selectRow(0);
    settle(3500);
    CHECK(w.grab().save(folder + "/sender.png"));
    w.sender()->stopAll();

    w.analysis()->show(MediaLibrary::normalized(files.first()));
    w.tabs()->setCurrentIndex(2);
    settle(300);
    CHECK(w.grab().save(folder + "/analysis.png"));
    w.document().setSaved();
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("TsEditSenderTest"));
    QApplication::setApplicationName(QStringLiteral("TsEditSenderTest"));
    Theme::apply(app);
    const QStringList arguments = QApplication::arguments();
    if (arguments.size() >= 3)
        pictures(arguments[1], arguments.mid(2));
    else if (arguments.size() == 2 && arguments[1] == "rates")
        rates();
    else
        functions();
    std::printf("ui %s\n", g_failures ? "FAILED" : "ok");
    return g_failures ? 1 : 0;
}
