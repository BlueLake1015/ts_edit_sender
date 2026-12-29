#include "RateBox.h"

#include "Util.h"

#include <QBoxLayout>
#include <QComboBox>
#include <QDoubleSpinBox>

#include <cmath>

namespace {
enum Choice { kSource, kCbr, kCbrFixed, kVbr, kVbrLimited };
} // namespace

RateBox::RateBox(bool sourceAllowed, QWidget *parent) : QWidget(parent)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);
    m_choice = new QComboBox;
    const auto add = [this](const QString &text, Choice choice, const QString &tip) {
        m_choice->addItem(text, choice);
        m_choice->setItemData(m_choice->count() - 1, tip, Qt::ToolTipRole);
    };
    add(tr("CBR, automatic"), kCbr, tr("Constant: the rate of the file if that is constant, else the lowest one at which every picture arrives in time. Null packets fill the rest."));
    add(tr("CBR, fixed rate"), kCbrFixed, tr("Constant at the rate below, filled up with null packets"));
    add(tr("VBR"), kVbr, tr("Variable: no null packets, each packet leaves when it is due"));
    add(tr("VBR, limited peak"), kVbrLimited, tr("Variable, but never faster than the rate below"));
    m_bitrate = new QDoubleSpinBox;
    m_bitrate->setRange(0.05, 1000);
    m_bitrate->setDecimals(3);
    m_bitrate->setValue(5);
    m_bitrate->setSuffix(tr(" Mbit/s"));
    m_bitrate->setKeyboardTracking(false); // not after every digit
    layout->addWidget(m_choice);
    layout->addWidget(m_bitrate);
    setSourceAllowed(sourceAllowed);
    m_choice->setCurrentIndex(0);
    showBitrate();

    connect(m_choice, &QComboBox::activated, this, [this] {
        if (m_bitrate->isHidden() && m_suggested > 0) {
            const QSignalBlocker quiet(m_bitrate);
            m_bitrate->setValue(m_suggested / 1e6);
        }
        showBitrate();
        emit changed();
    });
    connect(m_bitrate, &QDoubleSpinBox::valueChanged, this, &RateBox::changed);
}

void RateBox::showBitrate()
{
    const int choice = m_choice->currentData().toInt();
    m_bitrate->setVisible(choice == kCbrFixed || choice == kVbrLimited);
}

void RateBox::setSourceAllowed(bool allowed)
{
    const int at = m_choice->findData(kSource);
    if (allowed == (at >= 0))
        return;
    const QSignalBlocker quiet(m_choice);
    if (allowed) {
        m_choice->insertItem(0, tr("As in the file"), kSource);
        m_choice->setItemData(0, tr("Every packet at its time in the file, null packets included"), Qt::ToolTipRole);
    } else {
        m_choice->removeItem(at); // CBR follows
    }
    showBitrate();
}

void RateBox::set(tse::RateMode mode, std::int64_t bitrate)
{
    const QSignalBlocker quiet(m_choice), quietToo(m_bitrate);
    const Choice choice = mode == tse::RateMode::Source ? kSource
        : mode == tse::RateMode::Constant               ? (bitrate > 0 ? kCbrFixed : kCbr)
                                                        : (bitrate > 0 ? kVbrLimited : kVbr);
    m_choice->setCurrentIndex(std::max(0, m_choice->findData(choice)));
    if (bitrate > 0)
        m_bitrate->setValue(static_cast<double>(bitrate) / 1e6);
    showBitrate();
}

tse::RateMode RateBox::mode() const
{
    const int choice = m_choice->currentData().toInt();
    return choice == kSource ? tse::RateMode::Source : choice == kCbr || choice == kCbrFixed ? tse::RateMode::Constant : tse::RateMode::Variable;
}

std::int64_t RateBox::bitrate() const
{
    const int choice = m_choice->currentData().toInt();
    return choice == kCbrFixed || choice == kVbrLimited ? std::llround(m_bitrate->value() * 1e6) : 0;
}

QString RateBox::name(bool constant) { return constant ? tr("CBR") : tr("VBR"); }

QString RateBox::describe(tse::RateMode mode, std::int64_t bitrate)
{
    if (mode == tse::RateMode::Source)
        return tr("as in the file");
    if (bitrate > 0)
        return describe(tse::OutputRate{mode == tse::RateMode::Constant, bitrate, 0});
    return mode == tse::RateMode::Constant ? tr("CBR, automatic") : tr("VBR");
}

QString RateBox::describe(const tse::OutputRate &rate)
{
    if (!rate.bitrate)
        return name(rate.constant);
    return (rate.constant ? tr("CBR at %1") : tr("VBR, at most %1")).arg(rateText(static_cast<double>(rate.bitrate)));
}
