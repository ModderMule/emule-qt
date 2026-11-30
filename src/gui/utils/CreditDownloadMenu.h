#pragma once

/// @file CreditDownloadMenu.h
/// @brief "Highspeed Download (Credits)" of the Transfers menu: bid credits for one file by hand
/// (Set/GetEd3kCreditFiles 1223/1222). Only with EMULE_CREDIT_DOWNLOAD_MENU (off by default).

#include <QStringList>

class QMenu;
class QWidget;

namespace eMule {

class IpcClient;

namespace CreditDownloadMenu {

[[nodiscard]] QString menuText();

/// Adds the submenu while ed3k is on. @p ed3k: ed3k transfers are selected, it opens even without
/// credits; else it is grey until the core answers that one of @p hashes (MD4 32 hex or ed3k
/// root 64 hex) is known over ed3k. Its entries are grey until the core allows them.
void add(QMenu* menu, QWidget* parent, IpcClient* ipc, const QStringList& hashes, bool ed3k);

} // namespace CreditDownloadMenu
} // namespace eMule
