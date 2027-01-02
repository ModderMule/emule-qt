#pragma once

/// @file SliderSpeedTip.h
/// @brief Speed tooltip while a speed slider is dragged, with the UL:DL ratio on the limits.

#include "prefs/SpeedRules.h"

#include <QCoreApplication>
#include <QCursor>
#include <QSlider>
#include <QString>
#include <QToolTip>

namespace eMule {

/// Second tooltip row of a limit slider: the ratio at @p upKB upload.
/// @param linked moving one limit moves the other
inline QString ratioNote(uint32 upKB, bool linked)
{
    const uint32 coef = SpeedRules::ratioCoef(upKB);
    if (coef == 0)
        return {};
    using App = QCoreApplication;
    return linked ? App::translate("SpeedLimits", "UL:DL ratio 1:%1. Moving one limit adjusts the other; "
                                                  "enforced for eD2K + ed3k only.").arg(coef)
                  : App::translate("SpeedLimits", "UL:DL ratio 1:%1, enforced for eD2K + ed3k only.").arg(coef);
}

/// Speed at the cursor while @p slider is dragged, @p note on a second row.
/// Without a note above 0.5 MB/s only.
inline void showDragSpeed(const QSlider* slider, int kbps, const QString& note = {})
{
    if (!slider->isSliderDown())
        return;   // moved by code or a linked slider
    if (kbps <= 512 && note.isEmpty()) {
        QToolTip::hideText();
        return;
    }
    // not formatByteRate: it stays at KB/s up to 1000
    QString text = kbps > 512
        ? QStringLiteral("%1 %2").arg(kbps / 1024.0, 0, 'f', 2).arg(QCoreApplication::translate("Units", "MB/s"))
        : QStringLiteral("%1 %2").arg(kbps).arg(QCoreApplication::translate("Units", "KB/s"));
    if (!note.isEmpty())
        text += QLatin1Char('\n') + note;
    QToolTip::showText(QCursor::pos(), text);
}

} // namespace eMule
