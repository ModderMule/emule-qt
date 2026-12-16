#pragma once

/// @file FileMissingNotice.h
/// @brief Small notice that a file is gone (moved or deleted), and the checks that show it
///        before Preview, Open File or Open Folder would fail without a word.

#include <QString>

#include <functional>

class QWidget;

namespace eMule {

namespace Ipc {
class IpcMessage;
}

/// A small notice over @p anchor's window: @p name can't be found. Closes by itself or on a click.
void showFileMissing(const QWidget* anchor, const QString& name);

/// True when @p path exists on this machine; else showFileMissing() (@p name, else the path's).
bool requireLocalFile(const QWidget* anchor, const QString& path, const QString& name = {});

/// An IPC error reply 404/410 (the core found no file on disk): the notice, and true
bool showIfFileMissing(const QWidget* anchor, const Ipc::IpcMessage& resp, const QString& name);

/// Asks the daemon's stream @p url for its first byte: 404 shows the notice, anything
/// else (or no answer within a few seconds) runs @p launch. A file still downloading
/// may hold the answer, so doubt always launches.
void whenStreamFound(const QWidget* anchor, const QString& url, const QString& name,
                     std::function<void()> launch);

} // namespace eMule
