#pragma once

/// @file TrayIconWin.h
/// @brief Windows: is our QSystemTrayIcon really known to the shell, and put it back if not.
///
/// QSystemTrayIcon::geometry() can't tell: Qt returns an empty rect for an icon in the
/// overflow area too (Win10 / Server 2019+: Shell_NotifyIconGetRect gives S_FALSE).

#include <QtGlobal>

#ifdef Q_OS_WIN

namespace eMule {

/// The shell holds our icon, on the taskbar or in the overflow area.
[[nodiscard]] bool trayIconRegistered();

/// Add the icon again without removing it first, so a healthy one can't get lost.
/// False = Qt has no tray window yet, or the shell refused (Explorer down or busy).
bool readdTrayIcon();

} // namespace eMule

#endif
