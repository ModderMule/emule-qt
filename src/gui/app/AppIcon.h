#pragma once

/// @file AppIcon.h
/// @brief App/dock/tray icon: the avatar donkey, ears down while LowID, Santa hat at Christmas.

#include <QDate>
#include <QIcon>

namespace eMule {

/// Donkey at every size in :/icons/app (scripts/generate_donkey_icons.py).
/// @p lowId picks the drooped-ears variant for the dock while firewalled.
[[nodiscard]] QIcon appIcon(bool lowId = false, bool xmas = false);

/// Tray donkey resource. A skin's own tray icon wins over the hat.
[[nodiscard]] QString trayIconPath(bool connected, bool lowId, bool xmas);

/// Day 354 to the year's end, as VLC: Dec 20-31 (from Dec 19 in leap years).
[[nodiscard]] bool isXmasSeason(QDate date);

/// Hat on now: the season and display.xmasIcons.
[[nodiscard]] bool xmasHatOn();

} // namespace eMule
