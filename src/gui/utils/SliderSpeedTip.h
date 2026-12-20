#pragma once

/// @file SliderSpeedTip.h
/// @brief MB/s tooltip while a speed slider is dragged.

#include <QCoreApplication>
#include <QCursor>
#include <QSlider>
#include <QString>
#include <QToolTip>

namespace eMule {

/// MB/s at the cursor while @p slider is dragged, above 0.5 MB/s only.
inline void showDragSpeed(const QSlider* slider, int kbps)
{
    if (!slider->isSliderDown())
        return;   // moved by code or a linked slider
    if (kbps <= 512) {
        QToolTip::hideText();
        return;
    }
    // not formatByteRate: it stays at KB/s up to 1000
    QToolTip::showText(QCursor::pos(),
                       QStringLiteral("%1 %2").arg(kbps / 1024.0, 0, 'f', 2)
                           .arg(QCoreApplication::translate("Units", "MB/s")));
}

} // namespace eMule
