// Writes a stream to a file and shows how far it is
#pragma once

#include "tscore/PacketSource.h"

#include <QDialog>

#include <atomic>
#include <functional>
#include <memory>

class QLabel;
class QProgressBar;
class QPushButton;

class WriteDialog : public QDialog
{
    Q_OBJECT
public:
    // 'open' runs in the writing thread and returns null with an error
    using Open = std::function<std::unique_ptr<tse::PacketSource>(std::string &error)>;
    WriteDialog(const QString &path, Open open, QWidget *parent = nullptr);
    const tse::WriteResult &result() const { return m_result; }

protected:
    void reject() override;

private:
    void finished(const tse::WriteResult &result);

    QString m_path;
    std::shared_ptr<std::atomic<bool>> m_cancel;
    std::shared_ptr<std::atomic<double>> m_progress;
    tse::WriteResult m_result;
    bool m_running = true;
    QLabel *m_text;
    QProgressBar *m_bar;
    QPushButton *m_button;
};
