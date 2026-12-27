#pragma once

/// @file ArchiveListingBridge.h
/// @brief Archive Preview for every network (GetArchiveListing 1236, CreateArchivePreview 1237,
///        DropArchiveCopy 1238, ExtractArchive 1239), over IPC and for the web server.

#include "IpcMessage.h"
#include "archive/ArchiveListing.h"

#include <QSet>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

class QObject;

namespace eMule::ArchiveListingBridge {

using Reply = std::function<void(const Ipc::IpcMessage&)>;

/// Which archive: kind "ed2k" (a download or a shared file, 32 hex), "ed3k" (a download's
/// root, 64 hex), "torrent" or "usenet" (id and file index, -1: the core picks).
struct Subject {
    QString kind;
    QString id;
    int index = 0;
};

/// 1236-1238. False: not one of them. @p owner outlives the work or the reply is dropped.
bool handleRequest(const Ipc::IpcMessage& msg, QObject* owner, const Reply& reply);

/// Where it is and what is missing. @p fetch: its table of contents comes first; @p wanted:
/// what the last scan asked for (eD2K and ed3k, only with Download seeking).
[[nodiscard]] std::optional<ArchiveSource> sourceOf(const Subject& subject, bool fetch, const ArchiveGaps& wanted = {});

/// sourceOf() and what is in it, read on a worker. @p done on the main thread, not called
/// when @p owner went; nullopt: no such archive.
using Listed = std::optional<std::pair<ArchiveSource, ArchiveListing>>;
void list(const Subject& subject, bool fetch, QObject* owner, const std::function<void(const Listed&)>& done);

/// extract()'s answer: code 200 with files (absolute paths) in dir, else an HTTP-style code.
struct ExtractOutcome {
    int code = 200;
    QString error;
    QStringList files;
    QString dir;
    QList<qint64> sizes = {};   ///< of files
};
/// Unpacks the entries @p names (archive paths) into @p folder (existing, on the core's disk),
/// or with @p transfer into a temp folder for the GUI. A partial single-volume archive is
/// recovered to a scratch copy first. @p done on the main thread, not called when @p owner went.
void extract(const Subject& subject, const QSet<QString>& names, bool transfer, const QString& folder,
             QObject* owner, const std::function<void(const ExtractOutcome&)>& done);

} // namespace eMule::ArchiveListingBridge
