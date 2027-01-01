#pragma once

/// @file FolderLister.h
/// @brief The core's folders for pickers and share trees: read here for a local core,
/// asked over IPC (ListFolders) for one on another host. Never on the GUI thread; a
/// DiskWaitWatch on ctx or above it hears of every read.

#include "files/ShareScan.h"
#include "utils/FolderList.h"

#include <QList>
#include <QString>
#include <QStringList>

#include <functional>

class QObject;
class QWidget;

namespace eMule {
class IpcClient;
}

namespace eMule::FolderLister {

/// The core runs on another host: its disk is not ours to read
[[nodiscard]] bool remote(const IpcClient* ipc);

using Rows = std::function<void(bool ok, const QList<FolderEntry>& rows, const QString& home)>;

/// Folders right below @p path ("" = drives). Always answers later: a local core's
/// disk is read on a worker thread, a remote one over IPC; @p done runs on the GUI
/// thread and is dropped when @p ctx is gone.
void list(IpcClient* ipc, const QString& path, QObject* ctx, Rows done);

/// @p root and every folder below it (Ctrl+click share), as list()
void tree(IpcClient* ipc, const QString& root, QObject* ctx, std::function<void(const QStringList&)> done);

using States = std::function<void(bool ok, const QList<PathState>& states)>;

/// What each of @p paths is on the core's disk, one state per path, as list().
/// Not ok: no answer (states empty). A connected core is asked, also a local one: it
/// knows the drives it lost (PathState::Offline).
void pathStates(IpcClient* ipc, const QStringList& paths, QObject* ctx, States done);

/// pathStates() with access and free space
void folderStatus(IpcClient* ipc, const QStringList& paths, QObject* ctx,
                  std::function<void(bool ok, const QList<FolderStatus>& states)> done);

/// What sharing @p dirs would offer, as pathStates()
void shareScan(IpcClient* ipc, const QStringList& dirs, QObject* ctx,
               std::function<void(bool ok, const ShareScan& scan)> done);

/// Creates @p paths on this host's disk on a worker; @p done gets the first that
/// failed, "" when all are there
void makeLocalFolders(const QStringList& paths, QObject* ctx, std::function<void(const QString& failed)> done);

/// Asks for a UNC folder (MFC OnBnClickedAddUNC). "//server/share/..." with '/'
/// separators, "" when cancelled or refused.
[[nodiscard]] QString askUncShare(QWidget* parent);

} // namespace eMule::FolderLister
