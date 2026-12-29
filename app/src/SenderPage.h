#pragma once

#include "Channel.h"

#include <QWidget>

#include <vector>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QSpinBox;
class QTableWidget;
class QToolButton;
class QPushButton;
class QFormLayout;
class RateBox;

class SenderPage : public QWidget
{
    Q_OBJECT
public:
    SenderPage(MediaLibrary &library, Document &document, QWidget *parent = nullptr);

    const std::vector<Channel *> &channels() const { return m_channels; }
    Channel *addChannel(ChannelConfig config);
    void clear();
    bool anyActive() const;
    void stopAll();
    QString freeAddress() const; // host:port that no channel uses

public slots:
    void addFiles(const QStringList &paths); // one channel for each file

signals:
    void edited();
    void reported(const QString &text);

protected:
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dropEvent(QDropEvent *event) override;

private:
    Channel *current() const;
    std::vector<Channel *> chosen() const;
    void updateRow(int row);
    void updateButtons();
    void showConfig();
    void storeConfig();
    void remove();
    void refreshInterfaces();
    QString rateName(const Channel &channel) const; // CBR, VBR; empty: not known yet
    void showMode();
    double suggestedRate() const;

    MediaLibrary &m_library;
    Document &m_document;
    std::vector<Channel *> m_channels;
    bool m_showing = false;

    QTableWidget *m_table;
    QPushButton *m_start, *m_stop, *m_pause, *m_remove;
    QWidget *m_details;
    QLineEdit *m_name, *m_host;
    QComboBox *m_source, *m_protocol, *m_interface, *m_mode;
    QListWidget *m_files;
    QWidget *m_fileBox;
    QSpinBox *m_port, *m_ttl, *m_dscp, *m_packets;
    QCheckBox *m_loop;
    RateBox *m_rate;
    QFormLayout *m_clockForm;
    QLabel *m_modeHelp, *m_numbers;
};
