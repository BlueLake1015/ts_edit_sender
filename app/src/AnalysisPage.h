// What is in a file, how good its clocks are, and how they are to be recovered.
#pragma once

#include "tscore/TsIndex.h"

#include <QWidget>

class MediaLibrary;
class PlotView;
class QComboBox;
class QLabel;
class QTableWidget;

class AnalysisPage : public QWidget
{
    Q_OBJECT
public:
    explicit AnalysisPage(MediaLibrary &library, QWidget *parent = nullptr);
    void show(const QString &path);

private:
    void refresh();
    void showProgram();
    void applyRecovery();
    void saveValues();

    MediaLibrary &m_library;
    QString m_path;
    tse::FileIndexPtr m_index;
    QLabel *m_title, *m_facts, *m_warnings;
    QComboBox *m_program, *m_clock, *m_insert;
    QTableWidget *m_streams;
    PlotView *m_pcr, *m_wait, *m_rate;
};
