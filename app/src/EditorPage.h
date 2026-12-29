// Monitor, timeline and the settings of clip, program and output
#pragma once

#include "tscore/Timeline.h"

#include <QWidget>

class Document;
class Monitor;
class TimelineView;
class QCheckBox;
class QComboBox;
class QGroupBox;
class QLabel;
class QLineEdit;
class QSpinBox;
class QTimer;
class QToolButton;
class QTreeWidget;
class RateBox;

class EditorPage : public QWidget
{
    Q_OBJECT
public:
    explicit EditorPage(Document &document, QWidget *parent = nullptr);

    void showFile(const tse::FileIndexPtr &file);
    void forgetFile(const std::string &path);
    void addWhole(const tse::FileIndexPtr &file, bool allPrograms);
    Monitor *monitor() const { return m_monitor; }
    TimelineView *timeline() const { return m_timeline; }
    tse::TimelinePlanPtr plan() const { return m_plan; } // of the timeline as it is now, null while it is worked out

public slots:
    void split();
    void removeClip();

signals:
    void planned();

private:
    int trackForNext();
    void clipSelected(int track, int clip);
    void showProperties();
    void storeStreams();
    void showOutput();
    void storeOutput();
    void schedulePlan();
    void makePlan();
    tse::Clip *clipIn(tse::Timeline &t) const;

    Document &m_document;
    Monitor *m_monitor;
    TimelineView *m_timeline;
    bool m_showing = false;

    QGroupBox *m_clipBox, *m_programBox;
    QComboBox *m_program;
    QCheckBox *m_exact;
    QTreeWidget *m_streams;
    QLineEdit *m_name, *m_provider;
    QSpinBox *m_number;
    RateBox *m_rate;
    QSpinBox *m_pcrInterval;
    QLineEdit *m_start;
    QLabel *m_result;
    QLabel *m_summary;
    QToolButton *m_newProgram; // checked: the next clip starts another program

    QTimer *m_planTimer;
    quint64 m_planRun = 0;
    tse::TimelinePlanPtr m_plan;
};
