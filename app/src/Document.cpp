#include "Document.h"

#include <algorithm>

void Document::change(const std::function<void(tse::Timeline &)> &edit)
{
    m_undo.push_back(m_now);
    if (m_undo.size() > 200)
        m_undo.erase(m_undo.begin());
    m_redo.clear();
    edit(m_now);
    m_modified = true;
    emit changed();
}

void Document::reset(const tse::Timeline &timeline)
{
    m_now = timeline;
    m_undo.clear();
    m_redo.clear();
    m_modified = false;
    emit changed();
}

void Document::undo()
{
    if (m_undo.empty())
        return;
    m_redo.push_back(std::move(m_now));
    m_now = std::move(m_undo.back());
    m_undo.pop_back();
    m_modified = true;
    emit changed();
}

void Document::redo()
{
    if (m_redo.empty())
        return;
    m_undo.push_back(std::move(m_now));
    m_now = std::move(m_redo.back());
    m_redo.pop_back();
    m_modified = true;
    emit changed();
}

void Document::replaceFile(const tse::FileIndexPtr &file)
{
    bool found = false;
    auto replace = [&](tse::Timeline &t) {
        for (tse::Track &track : t.tracks)
            for (tse::Clip &clip : track.clips)
                if (clip.file && clip.file->path == file->path && clip.file != file) {
                    clip.file = file;
                    clip.program = std::min(clip.program, static_cast<int>(file->programs.size()) - 1);
                    found = true;
                }
    };
    replace(m_now);
    const bool visible = found;
    for (auto *list : {&m_undo, &m_redo})
        for (tse::Timeline &t : *list)
            replace(t);
    if (visible)
        emit changed();
}

bool Document::uses(const std::string &path) const
{
    for (const tse::Track &track : m_now.tracks)
        for (const tse::Clip &clip : track.clips)
            if (clip.file && clip.file->path == path)
                return true;
    return false;
}

void Document::dropEmptyTracks(tse::Timeline &t)
{
    t.tracks.erase(std::remove_if(t.tracks.begin(), t.tracks.end(), [](const tse::Track &x) { return x.clips.empty(); }), t.tracks.end());
}

void Document::removeFile(const std::string &path)
{
    if (!uses(path))
        return;
    change([&](tse::Timeline &t) {
        for (tse::Track &track : t.tracks)
            track.clips.erase(std::remove_if(track.clips.begin(), track.clips.end(), [&](const tse::Clip &c) { return c.file && c.file->path == path; }), track.clips.end());
        dropEmptyTracks(t);
    });
}

void Document::addClip(const tse::Clip &clip, int track)
{
    change([&](tse::Timeline &t) {
        std::size_t at = track < 0 ? t.tracks.size() : static_cast<std::size_t>(track);
        if (at >= t.tracks.size()) {
            t.tracks.emplace_back();
            at = t.tracks.size() - 1;
        }
        t.tracks[at].clips.push_back(clip);
    });
}

void Document::split(int track, int clip, tse::Ticks position)
{
    const auto &clips = m_now.tracks.at(static_cast<std::size_t>(track)).clips;
    const tse::Clip whole = clips.at(static_cast<std::size_t>(clip));
    tse::Ticks in = 0, out = 0;
    if (!tse::clipRange(whole, in, out) || position <= in || position >= out)
        return;
    change([&](tse::Timeline &t) {
        auto &list = t.tracks[static_cast<std::size_t>(track)].clips;
        tse::Clip &first = list[static_cast<std::size_t>(clip)];
        tse::Clip second = first;
        first.out = position;
        first.exactOut = false;
        second.in = position;
        list.insert(list.begin() + clip + 1, second);
    });
}

void Document::removeClip(int track, int clip)
{
    change([&](tse::Timeline &t) {
        auto &list = t.tracks.at(static_cast<std::size_t>(track)).clips;
        list.erase(list.begin() + clip);
        dropEmptyTracks(t);
    });
}

void Document::moveClip(int track, int clip, int toTrack, int toClip)
{
    if (track == toTrack && (toClip == clip || toClip == clip + 1))
        return;
    change([&](tse::Timeline &t) {
        auto &from = t.tracks.at(static_cast<std::size_t>(track)).clips;
        const tse::Clip moved = from.at(static_cast<std::size_t>(clip));
        from.erase(from.begin() + clip);
        if (static_cast<std::size_t>(toTrack) >= t.tracks.size()) {
            t.tracks.emplace_back();
            toTrack = static_cast<int>(t.tracks.size()) - 1;
            toClip = 0;
        } else if (track == toTrack && toClip > clip) {
            --toClip;
        }
        auto &to = t.tracks[static_cast<std::size_t>(toTrack)].clips;
        to.insert(to.begin() + std::min<std::ptrdiff_t>(toClip, static_cast<std::ptrdiff_t>(to.size())), moved);
        dropEmptyTracks(t);
    });
}
