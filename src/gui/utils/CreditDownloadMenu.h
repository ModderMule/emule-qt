#pragma once

/// @file CreditDownloadMenu.h
/// @brief "Highspeed Download (Credits)" of the Transfers menu: bid credits for one file by hand
/// (Set/GetEd3kCreditFiles 1029/1028). Build with NO_CREDIT_DOWNLOAD_MENU to drop it.

#include <QStringList>

class QMenu;
class QWidget;

namespace eMule {

class IpcClient;

namespace CreditDownloadMenu {

/// Adds the submenu while ed3k is on: grey until the core answers that at least one of
/// @p hashes (MD4 32 hex or ed3k root 64 hex) is known over ed3k.
void add(QMenu* menu, QWidget* parent, IpcClient* ipc, const QStringList& hashes);

} // namespace CreditDownloadMenu
} // namespace eMule
