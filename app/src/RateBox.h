// CBR or VBR, and at which rate
#pragma once

#include "tscore/PacketSource.h"

#include <QWidget>

#include <cstdint>

class QComboBox;
class QDoubleSpinBox;

class RateBox : public QWidget
{
    Q_OBJECT
public:
    explicit RateBox(bool sourceAllowed, QWidget *parent = nullptr);

    // Is "As in the file" one of the choices? Without it CBR takes its place.
    void setSourceAllowed(bool allowed);
    void set(tse::RateMode mode, std::int64_t bitrate); // without changed()
    tse::RateMode mode() const;
    std::int64_t bitrate() const;    // 0: automatic, or VBR without a limit
    void suggest(double bitrate) { m_suggested = bitrate; } // to begin with when a rate has to be given

    static QString name(bool constant); // CBR, VBR
    static QString describe(tse::RateMode mode, std::int64_t bitrate); // what is set
    static QString describe(const tse::OutputRate &rate);              // what came out

signals:
    void changed();

private:
    void showBitrate();

    QComboBox *m_choice;
    QDoubleSpinBox *m_bitrate;
    double m_suggested = 0;
};
