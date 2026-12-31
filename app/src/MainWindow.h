#pragma once

#include "Document.h"
#include "MediaLibrary.h"
#include "tscore/FileSource.h"

#include <QJsonObject>
#include <QMainWindow>

class AnalysisPage;
class EditorPage;
class MediaPanel;
class SenderPage;
class QLabel;
class QPlainTextEdit;
class QTabWidget;

class MainWindow : public QMainWindow
{
    Q_OBJECT
public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

    // Media files are added, a project is opened
    void openPaths(const QStringList &paths);
    bool saveTo(const QString &path);
    bool openProject(const QString &path);
    bool exportTo(const QString &path, int packetSize = 188);
    bool restampTo(const QString &source, const QString &path, const tse::FileSourceOptions &options, int packetSize = 188);
    bool loading() const { return !m_pending.isEmpty(); } // the files of a project are still being read

    MediaLibrary &library() { return m_library; }
    Document &document() { return m_document; }
    EditorPage *editor() const { return m_editor; }
    SenderPage *sender() const { return m_sender; }
    AnalysisPage *analysis() const { return m_analysis; }
    MediaPanel *media() const { return m_media; }
    QTabWidget *tabs() const { return m_tabs; }

protected:
    void closeEvent(QCloseEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dropEvent(QDropEvent *event) override;

private:
    void buildActions();
    void addFiles();
    void newProject();
    void chooseProject();
    bool save();
    bool saveAs();
    bool mayDiscard();
    void restoreTimeline();
    void chooseExport();
    void restamp(const QString &path);
    void removeFiles(const QStringList &paths);
    bool isSource(const QString &path) const;
    void report(const QString &text);
    void updateTitle();

    MediaLibrary m_library;
    Document m_document;
    MediaPanel *m_media;
    EditorPage *m_editor;
    SenderPage *m_sender;
    AnalysisPage *m_analysis;
    QTabWidget *m_tabs;
    QPlainTextEdit *m_log;
    QLabel *m_status;
    QAction *m_undo, *m_redo, *m_export;
    QString m_project;
    QJsonObject m_pending; // project whose files are still being read
};
