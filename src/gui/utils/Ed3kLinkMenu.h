#pragma once

/// @file Ed3kLinkMenu.h
/// @brief "Copy ed3k Links" / "ed3k Links..." for the Transfers, Shared Files and Search menus,
/// the counterparts of the eD2K link entries (only while ed3k is on). The daemon writes the
/// links (GetEd3kFileLinks 1149): eD2K files by their root once hashed, ed3k rows by theirs.

#include "dialogs/LinkPage.h"

#include <QList>
#include <QString>

#include <functional>

class QMenu;
class QWidget;

namespace eMule {

class IpcClient;

namespace Ed3kLinkMenu {

/// One file: MD4 (32 hex) or ed3k root (64 hex), with its name and size.
using File = Ed3kLinkPage::File;

/// Adds both entries to @p menu while ed3k is on: grey until the core answers that at least
/// one of @p files has a root (asked once on open; the click uses that answer). "ed3k Links..."
/// runs @p showDetails (File Details at its ed3k Link tab, as "eD2K Links..." does), or without
/// one opens the ed3k Link page alone.
void addActions(QMenu* menu, QWidget* parent, IpcClient* ipc, const QList<File>& files,
                std::function<void()> showDetails = {});

/// The entries' texts (menus that grey all but a few keep them on).
[[nodiscard]] QString copyText();
[[nodiscard]] QString showText();

} // namespace Ed3kLinkMenu
} // namespace eMule
