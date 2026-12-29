// What is being edited: the tracks with their clips and the settings of the output. With undo.
#pragma once

#include "tscore/Timeline.h"

#include <QObject>
#include <QString>

#include <functional>
#include <vector>

class Document : public QObject
{
    Q_OBJECT
public:
    explicit Document(QObject *parent = nullptr) : QObject(parent) {}

    const tse::Timeline &timeline() const { return m_now; }
    // Everything that changes goes through here and can be undone
    void change(const std::function<void(tse::Timeline &)> &edit);
    void reset(const tse::Timeline &timeline);
    // The same file with a new index (after other settings for the clock)
    void replaceFile(const tse::FileIndexPtr &file);
    bool uses(const std::string &path) const;
    void removeFile(const std::string &path);

    bool canUndo() const { return !m_undo.empty(); }
    bool canRedo() const { return !m_redo.empty(); }
    void undo();
    void redo();
    bool modified() const { return m_modified; }
    void setSaved() { m_modified = false; }
    void touch() { m_modified = true; } // channels and media are part of the project as well

    // Appends a clip; a new track is made when there is none
    void addClip(const tse::Clip &clip, int track);
    void split(int track, int clip, tse::Ticks sourcePosition);
    void removeClip(int track, int clip);
    void moveClip(int track, int clip, int toTrack, int toClip);

signals:
    void changed();

private:
    static void dropEmptyTracks(tse::Timeline &t);
    tse::Timeline m_now;
    std::vector<tse::Timeline> m_undo, m_redo;
    bool m_modified = false;
};
