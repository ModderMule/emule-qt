#pragma once

/// @file FileMissingNotice.h
/// @brief Small notice that a file is gone (moved or deleted), and the checks that show it
///        before Preview, Open File or Open Folder would fail without a word.

#include <QString>
#include <QStringList>

#include <functional>

class QObject;
class QWidget;

namespace eMule {

namespace Ipc {
class IpcMessage;
}

/// A small notice over @p anchor's window: @p name can't be found. Closes by itself or on a click.
void showFileMissing(const QWidget* anchor, const QString& name);

/// The first of @p paths there is on this machine goes to @p then, empty when none is. At once
/// for local disks; on a network or external one looked for on a worker (a sleeping NAS must
/// not freeze the window), dropped when @p context went meanwhile.
void findLocalFile(const QObject* context, const QStringList& paths,
                   std::function<void(const QString& found)> then);

/// findLocalFile() for one: runs @p open when it is there, else showFileMissing() (@p name,
/// else the path's).
void whenLocalFile(const QWidget* anchor, const QString& path, const QString& name,
                   std::function<void()> open);

/// openLocalPath(); a small notice over @p anchor's window when no program opens it.
void openLocal(const QWidget* anchor, const QString& path);

/// An IPC error reply 404/410 (the core found no file on disk): the notice, and true
bool showIfFileMissing(const QWidget* anchor, const Ipc::IpcMessage& resp, const QString& name);

/// Asks the daemon's stream @p url for its first byte: 404 shows the notice, anything
/// else (or no answer within a few seconds) runs @p launch. A file still downloading
/// may hold the answer, so doubt always launches.
void whenStreamFound(const QWidget* anchor, const QString& url, const QString& name,
                     std::function<void()> launch);

} // namespace eMule
