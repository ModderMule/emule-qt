#pragma once

/// @file SharedFilesFetch.h
/// @brief Fetch the daemon's whole shared-files list, a page at a time.

#include <QCborArray>

#include <functional>

class QObject;

namespace eMule {

class IpcClient;

/// A share of some ten thousand files does not fit one IPC frame, so the list is
/// asked for in pages. Each goes to @p page as it comes: all rows as CBOR at once took
/// some 275 MB at 50,000 files.
/// @p done gets ok = false when a request failed or the connection dropped (what @p page
/// had is not the whole list then); neither is called any more once @p context is gone, or once @p wanted says false (a newer
/// fetch took over: it stops asking for pages instead of piling up whole lists).
void fetchSharedFileRows(IpcClient* ipc, QObject* context,
                         std::function<void(const QCborArray& rows)> page,
                         std::function<void(bool ok)> done,
                         std::function<bool()> wanted = {});

/// The same for every file known.met remembers (hash, fileName, fileSize only).
void fetchKnownFileRows(IpcClient* ipc, QObject* context,
                        std::function<void(const QCborArray& rows)> page,
                        std::function<void(bool ok)> done);

} // namespace eMule
