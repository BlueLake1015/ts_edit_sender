#include "WriteDialog.h"

#include "Util.h"

#include <QBoxLayout>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QLabel>
#include <QProgressBar>
#include <QPushButton>
#include <QTimer>

QString WriteDialog::askForFile(QWidget *parent, const QString &title, const QString &suggestion, int &packetSize)
{
    const QStringList filters{tr("Transport stream, 188 byte packets (*.ts)"), tr("M2TS, 192 byte packets with time of arrival (*.m2ts)"),
                              tr("DVB, ISDB: 204 byte packets with parity (*.ts)"), tr("ATSC: 208 byte packets with parity (*.ts)")};
    QString filter;
    const QString path = QFileDialog::getSaveFileName(parent, title, suggestion, filters.join(";;"), &filter);
    packetSize = packetSizeOf(filter);
    return path.isEmpty() || !QFileInfo(path).suffix().isEmpty() ? path : path + (packetSize == 192 ? ".m2ts" : ".ts");
}

int WriteDialog::packetSizeOf(const QString &filter)
{
    for (int size : {192, 204, 208})
        if (filter.contains(QString::number(size)))
            return size;
    return 188;
}

WriteDialog::WriteDialog(const QString &path, Open open, int packetSize, QWidget *parent)
    : QDialog(parent), m_path(path), m_packetSize(packetSize), m_cancel(std::make_shared<std::atomic<bool>>(false)), m_progress(std::make_shared<std::atomic<double>>(0.0))
{
    setWindowTitle(tr("Export"));
    setMinimumWidth(460);
    auto *layout = new QVBoxLayout(this);
    m_text = new QLabel(tr("Writing %1").arg(QDir::toNativeSeparators(path)));
    m_text->setWordWrap(true);
    layout->addWidget(m_text);
    m_bar = new QProgressBar;
    m_bar->setRange(0, 1000);
    layout->addWidget(m_bar);
    auto *row = new QHBoxLayout;
    row->addStretch(1);
    m_button = new QPushButton(tr("Cancel"));
    connect(m_button, &QPushButton::clicked, this, &WriteDialog::reject);
    row->addWidget(m_button);
    layout->addLayout(row);

    auto *timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, [this] {
        if (m_running)
            m_bar->setValue(static_cast<int>(m_progress->load() * 1000));
    });
    timer->start(100);
    runAsync(this, [path, packetSize, open = std::move(open), cancel = m_cancel, progress = m_progress] {
        tse::WriteResult r;
        auto source = open(r.error);
        if (!source)
            return r;
        return tse::writeFile(*source, path.toStdString(), [&](double p) { progress->store(p); }, cancel.get(), packetSize);
    }, [this](const tse::WriteResult &r) { finished(r); });
}

void WriteDialog::finished(const tse::WriteResult &r)
{
    m_running = false;
    m_result = r;
    if (r.cancelled) {
        QDialog::reject();
        return;
    }
    m_button->setText(tr("Close"));
    m_button->setDefault(true);
    if (!r.ok) {
        m_text->setText(QStringLiteral("<span style='color:#f85149'>%1</span>").arg(qs(r.error).toHtmlEscaped()));
        m_bar->hide();
        return;
    }
    m_bar->setValue(1000);
    QString text = tr("%1 is finished: %2, %3 MB.").arg(QDir::toNativeSeparators(m_path), timeText(r.duration)).arg(static_cast<double>(r.packets) * m_packetSize / 1e6, 0, 'f', 1);
    if (r.late)
        text += tr("\n%1 packets come up to %2 ms too late for their picture. A higher bitrate avoids that.").arg(r.late).arg(tse::toSeconds(r.maxLate) * 1000, 0, 'f', 1);
    m_text->setText(text);
}

void WriteDialog::reject()
{
    if (!m_running) {
        m_result.ok ? QDialog::accept() : QDialog::reject();
        return;
    }
    m_cancel->store(true);
    m_text->setText(tr("Cancelling"));
    m_button->setEnabled(false);
}
