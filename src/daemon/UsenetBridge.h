#pragma once

/// @file UsenetBridge.h
/// @brief The daemon's one implementation of each Usenet request.
///
/// IPC and the web server (page and REST API) answer the same questions about
/// the Usenet queue. Their wire formats differ; what a row contains, how an add
/// is counted and how a category-wide action walks the queue must not. Before
/// this file each lived inline in an IpcClientHandler handler.
///
/// Header stays free of the Usenet module, like IpcClientHandler.h: the enums are
/// forward-declared with their fixed underlying type.

#include "IpcMessage.h"
#include "RowDelta.h"
#include "SingleTransfer.h"
#include "archive/ArchiveListing.h"
#include "webserver/UsenetWebBackend.h"

#include <QCborArray>
#include <QCborMap>
#include <QCborValue>
#include <QString>
#include <QUrl>

#include <QStringList>

#include <functional>
#include <optional>

class QObject;

namespace eMule {

struct NewsServer;

namespace DownloadProgress {
struct Totals;
}

namespace usenet {
class UsenetQueue;
class UsenetQueueItem;
struct UsenetAddOptions;
enum class UsenetAddOutcome : quint8;
enum class UsenetAddOrigin : quint8;
} // namespace usenet

namespace UsenetBridge {

/// The queue, or null before the daemon built the engine / after it tore it down.
[[nodiscard]] usenet::UsenetQueue* queue();

/// Queue item @p itemId as another name of an ed3k root (Transfers tooltip, Details):
/// {network: "usenet", name, id: item id}; empty: no such item.
[[nodiscard]] QCborMap aliasOf(const QString& itemId);

/// The news servers item @p itemId gets articles from now, as GetDownloadClients rows
/// (network "usenet").
void appendDownloading(QCborArray& out, const QString& itemId);

/// Queue item @p itemId as a Transfers row in single transfer mode (SingleTransfer); nullopt: none.
[[nodiscard]] std::optional<SingleTransfer::Job> transferJob(const QString& itemId);
/// Adds every unfinished, unpaused release to @p totals in one pass (DownloadProgress).
void addProgress(DownloadProgress::Totals& totals);
/// SingleTransfer::control on Queue item @p itemId. False: not done.
bool transferControl(const QString& itemId, int action, qint64 value);
/// Item ids; @p downloadingOnly: those fetching now (not paused, not complete), what
/// single transfer mode may pause. Empty while the engine is not running.
[[nodiscard]] QStringList jobIds(bool downloadingOnly);

/// One GetUsenetQueue row. Also what PushUsenetQueueItem carries.
[[nodiscard]] QCborMap itemToCbor(const usenet::UsenetQueueItem& item);

/// GetUsenetQueue [since]: only the rows changed since (RowDelta::end). @p nowMs: monotonic.
[[nodiscard]] QCborMap changesToCbor(const usenet::UsenetQueue& queue, RowDelta<QString>& delta, uint64 since, qint64 nowMs);

/// The row plus per-file detail: subjects, poster, groups, article tallies.
[[nodiscard]] QCborMap itemDetailsToCbor(const usenet::UsenetQueueItem& item);

/// ListUsenetArchiveEntries. Asks for the header bytes it is missing.
[[nodiscard]] QCborMap archiveEntriesToCbor(const QString& itemId, int fileIndex);

/// The archive of file @p fileIndex (any volume; -1: the largest) as the Archive Preview reads
/// it; @p fetch: its table of contents comes first.
[[nodiscard]] std::optional<ArchiveSource> archiveSource(const QString& itemId, int fileIndex, bool fetch);

/// The split of the global limits (BandwidthCoordinator) into @p stats, KB/s, 0 = unlimited:
/// `maxDownloadKb`, `ed2kBudgetKb`, `usenetLimitKb`, `btDownLimitKb`, `uploadLineKb`,
/// `ed2kUploadBudgetKb`, `btUpLimitKb`.
void insertDownloadSplit(QCborMap& stats);

[[nodiscard]] bool categoryExists(int category);

/// Count an intake attempt for the statistics. Every add path calls this once.
void noteAdd(usenet::UsenetAddOrigin origin, usenet::UsenetAddOutcome outcome);

struct AddResult {
    QString itemId;
    QString error;
    usenet::UsenetAddOutcome outcome = static_cast<usenet::UsenetAddOutcome>(3); // Failed

    /// addNzb() ran. False for a rejected URL, a failed fetch or a missing
    /// engine — none of which has an outcome to report.
    bool attempted = false;
};

/// addNzb(), counted. A refusal always carries a sentence.
[[nodiscard]] AddResult addNzbData(const QByteArray& data, const QString& name,
                                   const usenet::UsenetAddOptions& options,
                                   usenet::UsenetAddOrigin origin);

/// Validate, fetch, then addNzbData(). @p done runs exactly once. The caller
/// caps concurrency and guards its own lifetime.
void addNzbUrl(QObject* context, const QString& url, const usenet::UsenetAddOptions& options,
               std::function<void(const AddResult&)> done);

/// Empty when the probe started, else why not.
[[nodiscard]] QString recheck(const QString& itemId);

/// The password stored for @p server's account, for a client that sent none. Empty when the
/// host is another one now, or TLS was switched off. A new port keeps it.
[[nodiscard]] QString storedServerPassword(const NewsServer& server);

/// The NZB inspectNzb() handed out @p token for; empty: unknown or expired.
[[nodiscard]] QByteArray previewNzb(const QString& token);

/// InspectNzb: the files of an .nzb, without queueing it. Empty with @p error
/// set when it does not parse.
[[nodiscard]] QCborMap inspectNzb(const QByteArray& data, const QString& name, QString& error);

/// The indexer's cover for @p token's NZB, fetched with its images. From the search result,
/// never from a client.
void setPreviewCover(const QString& token, const QUrl& coverUrl);

/// FetchNzbImages: posted images, video frames and the cover (setPreviewCover()) of an NZB
/// that inspectNzb() handed out a `previewToken` for (kept 3 h). Runs once per token;
/// accounts over their allowance are skipped and the bytes go on the meters;
/// later calls get the cached answer. @p done: true + {images: [{name, kind, data}],
/// note}, or false + error.
void fetchPreviewImages(const QString& token, std::function<void(bool ok, const QCborValue& result)> done);

/// FetchNzbNfo: the .nfo text of a previewToken's NZB, the same way.
/// @p done: true + {nfos: [{name, text}], note}, or false + error.
void fetchPreviewNfo(const QString& token, std::function<void(bool ok, const QCborValue& result)> done);

/// Pause, resume (Bulk intent) or cancel every release in @p category, 0 being
/// all of them. Returns how many it acted on, -1 for an unknown category.
int applyCategoryAction(int category, UsenetWebCategoryAction action);

/// The engine-wide pause: persist `usenet.paused`, then apply it to the queue.
void setEnginePaused(bool paused);

/// The engine-wide pause for now only (the scheduler); `usenet.paused` stays.
void setEnginePausedRuntime(bool paused);

/// Whether the engine is paused now, the scheduler's runtime pause included.
[[nodiscard]] bool enginePaused();

} // namespace UsenetBridge
} // namespace eMule
