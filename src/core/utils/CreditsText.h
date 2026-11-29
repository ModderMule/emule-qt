#pragma once

/// @file CreditsText.h
/// @brief An ed3k credit amount as shown everywhere: one decimal, rounded down.

#include <QLocale>
#include <QString>

namespace eMule {

/// µ credits → "1,234.5"; never more than there is.
[[nodiscard]] inline QString creditsNumber(qint64 micro)
{
    const qint64 tenths = (micro < 0 ? micro - 99'999 : micro) / 100'000;
    return QLocale().toString(double(tenths) / 10.0, 'f', 1);
}

} // namespace eMule
