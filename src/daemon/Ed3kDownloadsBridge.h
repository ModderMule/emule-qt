#pragma once

/// @file Ed3kDownloadsBridge.h
/// @brief Plain ed3k downloads over IPC (requests 1140-1143, push 1180), for Ed3kBridge.
/// Free of the ed3k module like Ed3kBridge.h: without it GetEd3kDownloads answers an empty
/// list and every other request [false, {error}].
/// A row's bar: `blocks` (held, encodeBlockRuns of BlockRuns.h) of `blockSize` bytes,
/// `pending` (asked for; only while running), `avail` (a byte per `pieceSize` piece: sources
/// holding it; only when one told its bitmap).

#include "RowDelta.h"
#include "IpcMessage.h"
#include "SingleTransfer.h"
#include "archive/ArchiveListing.h"
#include "utils/Types.h"

#include <QCborMap>
#include <QHash>

#include <optional>

#include <functional>

namespace eMule {

namespace ed3k {
class Ed3kDownloads;
class Ed3kSearch;
class Ed3kSets;
class Ed3kEd2kJoin;
} // namespace ed3k

struct UsenetStreamSource;

namespace Ed3kDownloadsBridge {

/// The followed sets (set by DaemonApp, null when absent): each with downloads gets a row of
/// its own in the list, key "set|<id>", network "set" (dir in path, files; its members name it
/// in owner and their place in setPath). Ed3kDownloadControl on that key acts on all of them.
void setSets(ed3k::Ed3kSets* sets);

/// Set by DaemonApp, null when absent.
void setDownloads(ed3k::Ed3kDownloads* downloads);
/// The notes search (Comments of a download's Details); null when absent.
void setSearch(ed3k::Ed3kSearch* search);
/// An add whose eD2K hash is known (request field 5, the link's `ed2k`, else the search row
/// of the root) goes there: one eD2K download fed from both networks (§14.4).
void setEd2kJoin(ed3k::Ed3kEd2kJoin* join);
/// "Search Kad" of a download's Details (or its File Names / Metadata tab opened): its notes
/// and the names and media tags others publish for it. False: neither started.
[[nodiscard]] bool searchKad(const QByteArray& root);

/// Whether an opcode is one of 1140-1149.
[[nodiscard]] bool isDownloadsRequest(Ipc::IpcMsgType type);

/// Answers a downloads request through `reply`. False: not one of them.
bool handleRequest(const Ipc::IpcMessage& msg, const std::function<void(const Ipc::IpcMessage&)>& reply);

/// An ed3k download of @p root (32 B): `inProgress` set true unless it is complete, `folder`
/// to where its file is. false: none (or no node).
[[nodiscard]] bool downloadOf(const QByteArray& root, bool& inProgress, QString& folder);
/// @p root (32 B) was cancelled unfinished (Ed3kDownloads::wasCancelled).
[[nodiscard]] bool wasCancelled(const QByteArray& root);

/// The file of an ed3k download named by @p hexRoot (64 hex): the part file while unfinished,
/// else the final one. false: none, failed, or no node. Backs preview and FlushDownload.
[[nodiscard]] bool fileOf(const QString& hexRoot, QString& path, QString& name);

/// Preview with seeking on: the download of @p hexRoot read by a player from @p offset —
/// its file, size and the end of the bytes held from there (Ed3kDownloads::playFrom, which
/// fetches the blocks there first when @p steer). `found` false: none, failed, or no node.
[[nodiscard]] UsenetStreamSource streamFrom(const QString& hexRoot, qint64 offset, bool steer);
/// The download of @p hexRoot as the Archive Preview reads it. nullopt: none, failed, or no node.
[[nodiscard]] std::optional<ArchiveSource> archiveSource(const QString& hexRoot);
/// A listing reads the first of @p ranges not held (Ed3kDownloads::fetchFirst).
void fetchFirst(const QString& hexRoot, const ArchiveGaps& ranges);

/// "Move to" (#187) of the download of @p hexRoot; @p partDir: Ed3kDownloads::moveTo.
/// Empty: started; else why not.
[[nodiscard]] QString moveTo(const QString& hexRoot, const QString& dir, const QString& partDir = {});
/// Mass Rename of an ed3k row (64 hex root); the error, empty when done.
[[nodiscard]] QString rename(const QString& hexRoot, const QString& name);
/// Add Sources of an ed3k row: an http(s) URL of the whole file; false: not taken.
[[nodiscard]] bool addWebSource(const QString& hexRoot, const QString& url);
/// Source Limit... of an ed3k row (0: by priority); false: no such unfinished download.
[[nodiscard]] bool setSourceLimit(const QString& hexRoot, int limit);
/// Swap All A4AF Sources to This File of an ed3k row: the nodes it waits for; nullopt: none.
[[nodiscard]] std::optional<int> swapA4af(const QString& hexRoot);

/// The HTTP (ws=) source row of the download of @p root (32 B), as an eD2K URL source
/// (isUrl); @p peerRate is what its ed3k sources bring, the rest of the rate is the HTTP
/// source's. Empty: none attached.
[[nodiscard]] std::optional<QCborMap> webSourceRow(const QByteArray& root, qint64 peerRate);

/// GetDownloadDetails of the ed3k download @p hexRoot: the General page's fields as eD2K
/// sends them (FileDetailDialog), network "ed3k", plus ed3kKey and ed3kAliases. Without
/// @p generalOnly also the other pages: NOTE comments, media info, ed3k link, archive gaps.
/// Empty: none. The file is read on the pool: @p reply runs on the core thread, if @p guard
/// still exists then.
void detailsOf(const QString& hexRoot, bool generalOnly, QObject* guard,
               const std::function<void(const std::optional<QCborMap>&)>& reply);

/// The GetEd3kDownloads row of download @p hexRoot; nullopt: none.
[[nodiscard]] std::optional<QCborMap> rowOf(const QString& hexRoot);

/// GetEd3kDownloads, also what PushEd3kDownloads carries.
[[nodiscard]] QCborMap listToCbor();
/// GetEd3kDownloads [since]: only the rows changed since (RowDelta::end), plus `running`.
/// @p nowMs: monotonic. @p allNetworks: the jobs of networks with a window of their own too
/// (SingleTransfer::appendRows).
[[nodiscard]] QCborMap changesToCbor(RowDelta<QString>& delta, uint64 since, qint64 nowMs, bool allNetworks = false);
/// Differs once a download came, went or changed its state.
[[nodiscard]] qint64 statesStamp();

/// The plain ed3k downloads as jobs (size, done, transferring, state) for DownloadProgress.
[[nodiscard]] QList<SingleTransfer::Job> progressJobs();

/// Broadcasts an empty PushEd3kDownloads on every change of @p downloads for as long as it
/// lives, while @p wanted says a client listens. IpcClientHandler fills it in per client.
void connectPushes(ed3k::Ed3kDownloads& downloads, std::function<void(const Ipc::IpcMessage&)> broadcast,
                   std::function<bool()> wanted);
/// The same when a row of a set without its list of files changes (after setSets()).
void connectSetPushes(ed3k::Ed3kSets& sets, std::function<void(const Ipc::IpcMessage&)> broadcast, std::function<bool()> wanted);

/// The category list was reordered or trimmed (remapCategoryIndex): the files and the followed sets.
void remapCategories(const QHash<uint32, uint32>& oldToNew);

} // namespace Ed3kDownloadsBridge
} // namespace eMule
