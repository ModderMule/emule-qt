#pragma once

/// @file OpenLocalPath.h
/// @brief Opens a file or folder of this machine with the system's default program.

#include <QObject>
#include <QString>

#include <functional>

namespace eMule {

/// Opens @p path without holding up the caller: `open` / `xdg-open` as a process of its own,
/// ShellExecuteEx on a thread of its own (a slow drive or a shell dialog may hold it).
/// QDesktopServices does it on the GUI thread, and not at all in the headless core.
///
/// Main thread only. @p done hears there whether it opened; still busy after a few seconds
/// counts as opened. Dropped when @p context went meanwhile. A failure is logged here.
/// Asked again for the same path while that runs: opened once, both hear of it.
void openLocalPath(const QString& path, const QObject* context = nullptr,
                   std::function<void(bool opened)> done = {});

} // namespace eMule
