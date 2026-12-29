#pragma once

#include <QColor>
#include <QIcon>
#include <QString>

class QApplication;

namespace Theme {

inline const QColor window(0x1b, 0x1d, 0x21);
inline const QColor panel(0x23, 0x26, 0x2b);
inline const QColor raised(0x2f, 0x33, 0x3a);
inline const QColor line(0x3a, 0x3f, 0x47);
inline const QColor text(0xe6, 0xe8, 0xeb);
inline const QColor dim(0x9d, 0xa3, 0xad);
inline const QColor faint(0x62, 0x68, 0x72);

// Kinds of streams and series in plots; checked to be distinguishable with colour vision deficiency
inline const QColor video(0x33, 0x8c, 0xed);
inline const QColor second(0xe7, 0x66, 0x24);
inline const QColor audio(0x00, 0xa8, 0x88);
inline const QColor accent = video;

// States; always together with a word
inline const QColor good(0x3f, 0xb9, 0x50);
inline const QColor warning(0xe3, 0xa0, 0x08);
inline const QColor bad(0xf8, 0x51, 0x49);

void apply(QApplication &app);

enum class Icon { Add, Remove, Open, Save, Undo, Redo, Play, Stop, Pause, Cut, KeyBack, Back, Forward, KeyForward, In, Out, Up, Down, Export, Send, Copy, Fit, Track };
QIcon icon(Icon which);
QIcon dot(const QColor &color);

} // namespace Theme
