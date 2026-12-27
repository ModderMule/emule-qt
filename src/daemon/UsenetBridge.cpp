/// @file UsenetBridge.cpp
/// @brief The daemon's one implementation of each Usenet request — implementation.

#include "UsenetBridge.h"

#include "BandwidthCoordinator.h"
#include "DownloadProgress.h"
#include "Ed3kUploadsBridge.h"
#include "IndexerQuery.h"
#include "UsenetSession.h"
#include "nzb/NzbFile.h"
#include "nzb/NzbUrlFetch.h"
#include "post/UsenetUnpacker.h"
#include "queue/UsenetHealth.h"
#include "queue/UsenetQueue.h"
#include "queue/UsenetQueueItem.h"
#include "stream/UsenetImagePreview.h"
#include "stream/UsenetNfoPreview.h"

#include "net/HttpFileDownload.h"
#include "net/ProxySettings.h"
#include "prefs/Preferences.h"
#include "utils/DiskPool.h"
#include "utils/Log.h"
#include "utils/PathUtils.h"

#include <QCborArray>
#include <QCryptographicHash>
#include <QDateTime>
#include <QHash>
#include <QThreadPool>
#include <QSet>
#include <QMutex>
#include <QPointer>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QUrl>

#include <algorithm>
#include <optional>

namespace eMule::UsenetBridge {

using Ipc::IpcMessage;

namespace {

/// These sentences used to be tr() calls in IpcClientHandler; keeping the context
/// keeps their translations.
QString trIpc(const char* text)
{
    return QCoreApplication::translate("eMule::IpcClientHandler", text);
}

/// The archive @p fileIndex is of; -1: the release's largest.
std::optional<usenet::UsenetQueue::ArchiveFile> archiveFileOf(const QString& itemId, int fileIndex, bool fetch)
{
    auto* q = queue();
    const auto* item = q ? q->findItem(itemId) : nullptr;
    if (!item)
        return std::nullopt;
    if (fileIndex < 0) {
        qint64 best = -1;
        for (const auto& set : usenet::UsenetQueue::archiveSets(*item)) {
            qint64 size = 0;
            for (const int v : set.volumes)
                size += item->nzb.files.at(v).encodedBytes();
            if (size > best && !item->files.at(set.volumes.first()).isSkipped()) {
                best = size;
                fileIndex = set.volumes.first();
            }
        }
    }
    return q->archiveFile(itemId, fileIndex, fetch);
}

} // namespace

usenet::UsenetQueue* queue()
{
    return usenet::theUsenetSession ? usenet::theUsenetSession->queue() : nullptr;
}

QCborMap aliasOf(const QString& itemId)
{
    const auto* q = queue();
    const auto* item = q ? q->findItem(itemId) : nullptr;
    if (!item)
        return {};
    return QCborMap{{QStringLiteral("network"), QStringLiteral("usenet")},
                    {QStringLiteral("name"), item->name},
                    {QStringLiteral("id"), item->id}};
}

void appendDownloading(QCborArray& out, const QString& itemId)
{
    const auto* q = queue();
    const auto* item = q ? q->findItem(itemId) : nullptr;
    if (!item || item->status != usenet::UsenetItemStatus::Downloading)
        return;
    for (const auto& s : q->itemServers(itemId)) {
        out.append(QCborMap{
            {QStringLiteral("network"), QStringLiteral("usenet")},
            {QStringLiteral("userName"), s.name.isEmpty() ? s.accountId : s.name},
            // the details key of the row: one per server and item
            {QStringLiteral("userHash"), QString(QStringLiteral("usenet:") + itemId + u'|' + s.accountId)},
            {QStringLiteral("software"), QStringLiteral("NNTP")},
            {QStringLiteral("softwareId"), -1},
            {QStringLiteral("reqFileName"), item->name},
            {QStringLiteral("downloadState"), QStringLiteral("Downloading")},
            {QStringLiteral("datarate"), s.rate},
            {QStringLiteral("sessionDown"), s.bytes},
            {QStringLiteral("transferredDown"), s.bytes},
            {QStringLiteral("addr"), s.host},
            {QStringLiteral("port"), int(s.port)},
            {QStringLiteral("isConnected"), true},
            {QStringLiteral("noViewSharedFiles"), true},
            {QStringLiteral("sourceFrom"), -1},
        });
    }
}

namespace {

/// ed3k's priorities (0 low, 1 normal, 2 high, 3 very high, 4 very low) as Usenet's
constexpr int kUsenetOfEd3k[] = {usenet::kUsenetPriorityLow, usenet::kUsenetPriorityNormal,
                                 usenet::kUsenetPriorityHigh, usenet::kUsenetPriorityVeryHigh,
                                 usenet::kUsenetPriorityVeryLow};

int ed3kPriorityOf(int usenetPriority)
{
    for (int i = 0; i < 5; ++i)
        if (kUsenetOfEd3k[i] == usenetPriority)
            return i;
    return 1;
}

} // namespace

std::optional<SingleTransfer::Job> transferJob(const QString& itemId)
{
    auto* q = queue();
    const auto* item = q ? q->findItem(itemId) : nullptr;
    if (!item)
        return std::nullopt;
    using S = SingleTransfer::RowState;
    using U = usenet::UsenetItemStatus;
    SingleTransfer::Job j;
    j.name = item->name;
    j.size = item->totalEncodedBytes();
    j.done = std::min(item->doneEncodedBytes(), j.size);
    j.rate = item->status == U::Downloading ? q->itemRate(itemId) : 0;
    const auto servers = q->itemServers(itemId);
    j.sources = int(servers.size());
    j.transferring = j.rate > 0 ? j.sources : 0;
    j.priority = ed3kPriorityOf(item->priority);
    j.category = item->category;
    // landed: where its first file went (Open Folder)
    j.path = item->publishedPaths.isEmpty() ? item->workDir(thePrefs.usenetTempDir()) : item->publishedPaths.first();
    j.files = item->publishedPaths;
    j.error = item->error;
    switch (item->status) {
    case U::Paused: j.state = S::Paused; break;
    case U::Complete: j.state = S::Complete; j.done = j.size; break;
    case U::Failed: j.state = S::Error; break;
    case U::Verifying:
    case U::Repairing:
    case U::Unpacking:
    case U::Checking: j.state = S::Checking; break;
    case U::Queued:
    case U::Downloading: break;
    }
    if (!item->missing.isEmpty()) {
        j.state = S::Error;
        j.error = QStringLiteral("folder not available: %1").arg(item->missing);
    }
    return j;
}

void addProgress(DownloadProgress::Totals& totals)
{
    const auto* q = queue();
    if (!q)
        return;
    using U = usenet::UsenetItemStatus;
    for (const auto* item : q->items()) {
        if (item->status == U::Paused || item->status == U::Complete)
            continue;   // before the segments are summed
        const qint64 size = std::max<qint64>(0, item->totalEncodedBytes());
        totals.size += size;
        totals.done += std::clamp<qint64>(item->doneEncodedBytes(), 0, size);
        if (item->status == U::Downloading && q->itemRate(item->id) > 0)
            totals.transferring += q->itemServers(item->id).size();
        if (item->status == U::Failed)
            ++totals.errors;
    }
}

bool transferControl(const QString& itemId, int action, qint64 value)
{
    auto* q = queue();
    const auto* item = q ? q->findItem(itemId) : nullptr;
    if (!item)
        return false;
    switch (action) {
    case 0: return q->pauseItem(itemId);
    case 1: return q->resumeItem(itemId);
    // cancel as eD2K's: an unfinished release's files go, a finished one's stay (7: go)
    case 2: return q->removeItem(itemId, item->status != usenet::UsenetItemStatus::Complete);
    case 7: return q->removeItem(itemId, true);
    case 3: return q->setItemPriority(itemId, kUsenetOfEd3k[std::clamp<qint64>(value, 0, 4)]);
    case 4: return categoryExists(int(value)) && q->setItemCategory(itemId, int(value));
    default: return false;
    }
}

QStringList jobIds(bool downloadingOnly)
{
    QStringList out;
    if (const auto* q = queue())
        for (const auto* item : q->items())
            if (!downloadingOnly || item->isActive())
                out << item->id;
    return out;
}

namespace {

/// Size of a published file, from a cache a worker refreshes after 30 s: the queue is
/// polled and a stat on a cloud/NAS folder can hang for seconds. 0 until first read
qint64 publishedSize(const QString& path)
{
    struct Seen {
        qint64 size = 0;
        qint64 at = 0;
    };
    struct Cache {
        QMutex mutex;
        QHash<QString, Seen> seen;
        QSet<QString> pending;
        bool running = false;
    };
    static Cache& c = *new Cache;   // leaked: a hung job may outlive the statics

    const qint64 now = QDateTime::currentSecsSinceEpoch();
    QMutexLocker lock(&c.mutex);
    const auto it = c.seen.constFind(path);
    const qint64 known = it != c.seen.constEnd() ? it->size : 0;
    if (it != c.seen.constEnd() && qAbs(now - it->at) < 30)
        return known;
    c.pending.insert(path);
    if (!c.running) {
        c.running = true;
        diskPool().start([] {
            for (;;) {
                QSet<QString> batch;
                {
                    QMutexLocker l(&c.mutex);
                    if (c.pending.isEmpty()) {
                        c.running = false;
                        return;
                    }
                    batch.swap(c.pending);
                }
                QHash<QString, qint64> sizes;
                for (const QString& p : std::as_const(batch))
                    sizes.insert(p, QFileInfo(p).size());
                const qint64 at = QDateTime::currentSecsSinceEpoch();
                QMutexLocker l(&c.mutex);
                if (c.seen.size() + sizes.size() >= 1000)
                    c.seen.clear();
                for (auto s = sizes.cbegin(); s != sizes.cend(); ++s)
                    c.seen.insert(s.key(), {s.value(), at});
            }
        });
    }
    return known;
}

} // namespace

QCborMap itemToCbor(const usenet::UsenetQueueItem& item)
{
    // Preview is container-aware since phase 6b, and only the queue's streaming
    // index knows whether a `.rXX` is a mappable stored volume. Absent a queue
    // (never, in the daemon) the answer degrades to the phase 6a predicate.
    auto* q = queue();
    const QList<usenet::UsenetQueue::FileView> views =
        q ? q->fileViews(item.id) : QList<usenet::UsenetQueue::FileView>{};
    // Done articles plus the bytes of those still being read: completions come in
    // lockstep batches under a rate limit, so a count of them steps.
    const QList<qint64> progress = q ? q->fileProgressBytes(item.id) : QList<qint64>{};

    QCborArray files;
    for (int i = 0; i < item.files.size() && i < item.nzb.files.size(); ++i) {
        const auto& st = item.files.at(i);
        const auto& info = item.nzb.files.at(i);

        const auto preview =
            q ? q->previewability(item.id, i)
              : usenet::UsenetQueue::PreviewInfo{
                    item.isFilePreviewable(i) && st.availableEnd() > 0, {}, false};

        // PAR2's name, then the article's own =ybegin, then the subject: for an
        // obfuscated post the subject carries nothing readable, and for a fully
        // obfuscated one neither does =ybegin.
        QString name = item.bestFileName(i);
        if (name.isEmpty())
            name = info.subject;

        const int done = int(st.done.count(true));
        const int total = int(info.segments.size());
        const qint64 encoded = info.encodedBytes();
        const qint64 fileProgress = i < progress.size() ? progress.at(i) : st.doneEncodedBytes(info);
        const int filePercent = encoded > 0 ? int(std::min<qint64>(fileProgress * 100 / encoded, 100))
                                : total > 0 ? done * 100 / total : 0;

        QCborMap fileMap{
            {QStringLiteral("name"),      name},
            {QStringLiteral("size"),      static_cast<qint64>(st.declaredSize > 0
                                              ? st.declaredSize : info.encodedBytes())},
            {QStringLiteral("percent"),   filePercent},
            {QStringLiteral("finalPath"), st.finalPath},
            {QStringLiteral("isPar2"),    info.isPar2()},
            {QStringLiteral("missingSegments"), st.missingSegments},
            // The position in the NZB, which is what the preview URL addresses.
            // Sent explicitly rather than left as the array index, so a future
            // filtered list cannot silently shift it.
            {QStringLiteral("index"),     i},
            // Whether a Preview action should be offered at all. Decided here,
            // not in the GUI: it needs the file's real (post-yEnc) name, the
            // ED2K type table, and how far the *contiguous* prefix has got —
            // none of which the GUI has.
            {QStringLiteral("previewable"), preview.previewable},
            // Why not, when not. A stored RAR set streams; a compressed or
            // encrypted one never will, and the GUI shows this instead of
            // leaving the user with an unexplained greyed-out entry.
            {QStringLiteral("previewNote"), preview.note},
            // The Archive Preview lists it (GetArchiveListing).
            {QStringLiteral("archive"), preview.archive},
        };

        // What the file is doing and where its articles stand. The map rides
        // only on files that are not uniform, so a 250 ms push stays small.
        const usenet::UsenetQueue::FileView view =
            i < views.size() ? views.at(i) : usenet::UsenetQueue::FileView{};
        fileMap.insert(QStringLiteral("state"), int(view.state));
        // finished release: a file made whole without all its articles is at 100 %, too
        if (item.status == usenet::UsenetItemStatus::Complete && view.state == usenet::UsenetFileWireState::Complete)
            fileMap.insert(QStringLiteral("percent"), 100);
        fileMap.insert(QStringLiteral("skipped"), st.skipped);
        if (!view.segmentMap.isEmpty())
            fileMap.insert(QStringLiteral("segmentMap"), view.segmentMap);
        files.append(fileMap);
    }

    // Same unit as totalEncodedBytes(), which is what makes the two comparable.
    const qint64 totalBytes = item.totalEncodedBytes();
    qint64 progressBytes = 0;
    for (int i = 0; i < progress.size() && i < item.files.size(); ++i) {
        if (!item.files.at(i).isSkipped())
            progressBytes += progress.at(i);
    }
    if (progress.isEmpty())
        progressBytes = item.doneEncodedBytes();
    // Complete = verified, unpacked, published: recovery volumes nobody needed are not left to do
    const bool complete = item.status == usenet::UsenetItemStatus::Complete;
    progressBytes = complete ? totalBytes : std::min(progressBytes, totalBytes);
    const double percent = complete         ? 100.0
                           : totalBytes > 0 ? double(progressBytes) * 100.0 / double(totalBytes) : 0.0;

    int missing = 0;
    for (const auto& st : item.files) {
        if (!st.isSkipped())
            missing += st.missingSegments;
    }

    // What the release actually put on disk. `files` cannot answer this: an
    // unpacked release publishes the extracted members, which are not NZB files.
    // Empty until the item completes, so a running queue pays nothing for it.
    //
    // relPath is resolved here rather than in the GUI because the daemon's
    // incoming directory is the authoritative one — against a remote core the
    // GUI's own copy is somebody else's setting.
    // browse roots: the item's category ("!N"), the Usenet folder ("!u"), incoming ("")
    QList<QPair<QDir, QString>> roots;
    if (const auto cat = thePrefs.category(item.category); item.category > 0 && !cat.incomingPath.isEmpty())
        roots.append({QDir(cat.incomingPath), QStringLiteral("!%1/").arg(item.category)});
    if (const QString un = thePrefs.usenetDownloadDir(); !un.isEmpty() && !samePath(un, thePrefs.incomingDir()))   // as WebServer
        roots.append({QDir(un), QStringLiteral("!u/")});
    roots.append({QDir(thePrefs.incomingDir()), QString()});
    QCborArray publishedFiles;
    for (const QString& path : item.publishedPaths) {
        const QFileInfo fi(path);
        // A result that escapes every root cannot be addressed by the browse
        // route at all; say so with an empty string rather than a traversal
        // the web server would refuse anyway.
        QString rel;
        for (const auto& [dir, prefix] : roots) {
            const QString r = dir.relativeFilePath(path);
            if (!r.startsWith(QLatin1String("..")) && !QDir::isAbsolutePath(r)) {
                rel = prefix + r;
                break;
            }
        }
        publishedFiles.append(QCborMap{
            {QStringLiteral("name"),    fi.fileName()},
            {QStringLiteral("path"),    path},
            {QStringLiteral("relPath"), rel},
            {QStringLiteral("size"),    publishedSize(path)},
        });
    }

    return QCborMap{
        {QStringLiteral("id"),              item.id},
        {QStringLiteral("name"),            item.name},
        {QStringLiteral("status"),          int(item.status)},
        {QStringLiteral("statusText"),      usenet::describeUsenetItemStatus(item.status)},
        {QStringLiteral("priority"),        item.priority},
        {QStringLiteral("category"),        item.category},
        {QStringLiteral("percent"),         percent},
        {QStringLiteral("totalBytes"),      totalBytes},
        {QStringLiteral("progressBytes"),   progressBytes},
        {QStringLiteral("decodedBytes"),    static_cast<qint64>(item.decodedBytes())},
        // Wire bytes/s. Not derivable from decodedBytes, which moves in batches.
        {QStringLiteral("speed"),           item.status == usenet::UsenetItemStatus::Downloading && queue()
                                                ? queue()->itemRate(item.id) : qint64(0)},
        {QStringLiteral("segmentCount"),    item.segmentCount()},
        {QStringLiteral("doneSegments"),    item.doneSegmentCount()},
        {QStringLiteral("missingSegments"), missing},
        {QStringLiteral("error"),           item.error},
        // Whether a password is set, never the password itself — the same
        // one-way contract GetNewsServers keeps for provider accounts.
        {QStringLiteral("hasPassword"),     !item.nzb.password.isEmpty()},
        // The release is password-protected and no password we have opens it.
        // A flag rather than a match on `error`, which is translated.
        {QStringLiteral("passwordRequired"), item.passwordRequired},
        // Post-processing progress. Separate from `percent`, which is segment
        // counts: a repair or an unpack moves no segments at all, so a single
        // figure would sit frozen at 100% for the whole of it.
        {QStringLiteral("postPercent"),     item.postPercent},
        {QStringLiteral("postDetail"),      item.postDetail},
        // Why a queued item is standing still — an allowance spent, today.
        // Separate from `error`, which means the download failed.
        {QStringLiteral("stalledReason"),   item.stalledReason},
        // Move to folder: 0-1000 while the copy runs, else -1
        {QStringLiteral("movePermille"),    item.movePermille},
        // Complete, but the folder of its files is not available (disk unplugged): that folder
        {QStringLiteral("missing"),         item.missing},
        // How much of the release looks obtainable, combining what the NZB never
        // listed with what no account still holds. **-1 means not assessed**,
        // which the GUI must not render as 100.
        {QStringLiteral("healthPercent"),   item.healthPercent},
        {QStringLiteral("healthMissingBytes"),
                                            static_cast<qint64>(item.healthMissingBytes)},
        {QStringLiteral("healthRecoveryBytes"),
                                            static_cast<qint64>(item.healthRecoveryBytes)},
        // False means the figure is the NZB's own arithmetic and no server was
        // asked — a different statement from the same number with a probe behind it.
        {QStringLiteral("healthProbed"),    item.healthProbed},
        {QStringLiteral("files"),           files},
        {QStringLiteral("publishedFiles"),  publishedFiles},
        // joined with ed3k: its ed3k sources (Ed3kUploadsBridge::jobSources rows)
        {QStringLiteral("ed3kSources"),     Ed3kUploadsBridge::jobSources(QStringLiteral("usenet"), item.id)},
    };
}

namespace {

/// Differs once the row of @p item does; far cheaper than the row. @p changes: UsenetQueue::forEachItem.
size_t stampOf(const usenet::UsenetQueueItem& item, quint64 changes)
{
    size_t h = qHashMulti(0, changes, item.name, int(item.status), item.priority, item.category, item.error,
                          item.passwordRequired, item.nzb.password.isEmpty(), item.stalledReason, item.movePermille,
                          item.missing);
    h = qHashMulti(h, item.postPercent, item.postDetail, item.healthPercent, item.healthMissingBytes,
                   item.healthRecoveryBytes, item.healthProbed, item.requestedPar2.size(), item.files.size());
    for (const auto& st : item.files)
        h = qHashMulti(h, st.decodedBytes, st.declaredSize, st.missingSegments, st.finalized, st.skipped,
                       st.neededForRepair, st.finalPath);
    for (const QString& path : item.publishedPaths)
        h = qHashMulti(h, path, publishedSize(path));
    return h;
}

} // namespace

QCborMap changesToCbor(const usenet::UsenetQueue& queue, RowDelta<QString>& delta, uint64 since, qint64 nowMs)
{
    QCborArray rows;
    delta.begin(since, nowMs);
    queue.forEachItem([&](const usenet::UsenetQueueItem& item, quint64 changes, bool inFlight) {
        using U = usenet::UsenetItemStatus;
        // ed3k sources come and go without a signal
        const bool busy = inFlight || item.status == U::Downloading || item.status == U::Checking || item.isPostProcessing()
            || item.movePermille >= 0 || !Ed3kUploadsBridge::jobSources(QStringLiteral("usenet"), item.id).isEmpty();
        if (delta.wants(item.id, stampOf(item, changes), busy))
            rows.append(itemToCbor(item));
    });
    return delta.end(rows);
}

QCborMap itemDetailsToCbor(const usenet::UsenetQueueItem& item)
{
    // Built on itemToCbor() rather than beside it, so the details view and the
    // list can never disagree about a field they share. What is added here is the
    // per-file detail that would be wasteful on a 250 ms push.
    QCborMap out = itemToCbor(item);

    // Re-emit `files` with the detail fields merged in, keeping every key the
    // queue row already carries (percent, previewable, previewNote, index, ...).
    const QCborArray base = out.value(QStringLiteral("files")).toArray();
    QCborArray files;
    for (int i = 0; i < item.nzb.files.size(); ++i) {
        const usenet::NzbFileInfo& info = item.nzb.files.at(i);
        const usenet::UsenetFileState& st =
            i < item.files.size() ? item.files.at(i) : usenet::UsenetFileState{};

        QCborMap f = i < base.size() ? base.at(i).toMap() : QCborMap{};

        const int done = int(st.done.count(true));

        QCborArray groups;
        for (const QString& g : info.groups)
            groups.append(g);

        f.insert(QStringLiteral("subject"),      info.subject);
        f.insert(QStringLiteral("poster"),       info.poster);
        f.insert(QStringLiteral("date"),         static_cast<qint64>(info.date));
        f.insert(QStringLiteral("groups"),       groups);
        f.insert(QStringLiteral("segmentCount"), int(info.segments.size()));
        f.insert(QStringLiteral("doneSegments"), done);
        // What the subject's (n/m) counter claims, and what it claims the NZB
        // never listed. Distinct from missingSegments, which is what no server
        // would serve — one is the indexer's shortfall, the other the network's.
        f.insert(QStringLiteral("partsTotal"),        info.partsTotal);
        f.insert(QStringLiteral("nzbMissingSegments"), info.missingSegmentCount());
        f.insert(QStringLiteral("encodedBytes"),  static_cast<qint64>(info.encodedBytes()));
        f.insert(QStringLiteral("declaredSize"),  static_cast<qint64>(st.declaredSize));
        f.insert(QStringLiteral("decodedBytes"),  static_cast<qint64>(st.decodedBytes));
        f.insert(QStringLiteral("par2Blocks"),    info.par2RecoveryBlocks());
        f.insert(QStringLiteral("requestedPar2"), item.requestedPar2.contains(i));
        f.insert(QStringLiteral("finalized"),     st.finalized);
        f.insert(QStringLiteral("tempPath"),      st.tempPath);

        files.append(f);
    }
    out.insert(QStringLiteral("files"), files);

    QCborArray archives;
    for (const auto& set : usenet::UsenetQueue::archiveSets(item)) {
        const int first = set.volumes.first();
        if (base.at(first).toMap().value(QStringLiteral("archive")).toBool())
            archives.append(QCborMap{{QStringLiteral("index"), first}, {QStringLiteral("name"), set.name}});
    }
    out.insert(QStringLiteral("archives"), archives);
    return out;
}

QCborMap archiveEntriesToCbor(const QString& itemId, int fileIndex)
{
    auto* q = queue();
    if (!q)
        return QCborMap{{QStringLiteral("status"), 0}};

    const auto listing = q->listArchiveEntries(itemId, fileIndex);

    QCborArray entries;
    for (const auto& e : listing.entries) {
        entries.append(QCborMap{
            {QStringLiteral("entry"),    e.entry},
            {QStringLiteral("name"),     e.name},
            {QStringLiteral("size"),     e.size},
            {QStringLiteral("playable"), e.playable},
            {QStringLiteral("note"),     e.note},
        });
    }

    return QCborMap{
        {QStringLiteral("status"),  int(listing.status)},
        {QStringLiteral("note"),    listing.note},
        {QStringLiteral("entries"), entries},
    };
}

std::optional<ArchiveSource> archiveSource(const QString& itemId, int fileIndex, bool fetch)
{
    const auto archive = archiveFileOf(itemId, fileIndex, fetch);
    if (!archive)
        return std::nullopt;
    ArchiveSource s;
    s.index = archive->index;
    s.name = archive->name;
    s.single = false;
    s.joined = archive->joined;
    s.complete = archive->complete;
    s.listed = archive->listed;
    s.waiting = archive->waiting;
    s.skipped = archive->skipped;
    s.canRecover = !archive->complete && archive->volumes.size() == 1 && !archive->volumes.first().path.isEmpty();
    for (const auto& v : archive->volumes) {
        ArchiveVolume volume{v.path, v.size, {}};
        for (const auto& [from, to] : v.gaps)
            volume.gapPairs << from << to;
        s.volumes.append(volume);
        s.size += v.size;
    }
    return s;
}

void insertDownloadSplit(QCborMap& stats)
{
    // Not yet constructed reads as unthrottled, which is what it is. 0 = unlimited.
    BandwidthCoordinator::Snapshot split;
    if (const auto* coordinator = BandwidthCoordinator::instance()) {
        split = coordinator->snapshot();
    } else {
        split.maxDownloadKb = split.ed2kDownKb = thePrefs.maxDownload();
        split.uploadLineKb = split.ed2kUpKb = thePrefs.maxUpload();
    }
    stats.insert(QStringLiteral("maxDownloadKb"), split.maxDownloadKb);
    stats.insert(QStringLiteral("usenetLimitKb"), split.usenetDownKb);
    stats.insert(QStringLiteral("ed2kBudgetKb"), split.ed2kDownKb);
    stats.insert(QStringLiteral("btDownLimitKb"), split.btDownKb);
    stats.insert(QStringLiteral("uploadLineKb"), split.uploadLineKb);
    stats.insert(QStringLiteral("ed2kUploadBudgetKb"), split.ed2kUpKb);
    stats.insert(QStringLiteral("btUpLimitKb"), split.btUpKb);
    // ed3k's received file bytes (B/s → KB/s); its sent bytes are in rateUp already (noteForeignBytesSent)
    // was: split.ed3kDownRate (wire): Kad, routing and upload acks showed as a download
    stats.insert(QStringLiteral("rateDownEd3k"), static_cast<double>(split.ed3kFileDownRate) / 1024.0);
    // the rest of the wire is overhead (added to downOverheadRate by the GUI)
    stats.insert(QStringLiteral("rateDownEd3kOverhead"),
                 static_cast<double>(std::max<qint64>(0, split.ed3kDownRate - split.ed3kFileDownRate)) / 1024.0);
    // Added to rateDown by the GUI's status bar and tray.
    const auto* q = queue();
    stats.insert(QStringLiteral("rateDownUsenet"),
                 q ? static_cast<double>(q->currentRate()) / 1024.0 : 0.0);
}

QString storedServerPassword(const NewsServer& server)
{
    const QList<NewsServer> all = thePrefs.usenetServers();
    // By id first: key() is host:port/user, so matching on it alone lost the password
    // whenever the user switched a provider to TLS, which changes the port.
    auto it = server.accountId.isEmpty()
                  ? all.cend()
                  : std::ranges::find(all, server.accountId, &NewsServer::accountId);
    if (it == all.cend())
        it = std::ranges::find_if(all, [key = server.key()](const NewsServer& s) { return s.key() == key; });
    if (it == all.cend())
        return {};
    // as NntpSocket: any other value is cleartext
    const auto tls = [](const NewsServer& s) {
        return s.tlsMode == NntpTlsMode::Implicit || s.tlsMode == NntpTlsMode::StartTls;
    };
    if (it->pass.isEmpty()
        || (it->host.compare(server.host, Qt::CaseInsensitive) == 0 && (tls(server) || !tls(*it))))
        return it->pass;
    logUsenetWarning(QStringLiteral("Usenet: \"%1\": the stored password is not used for another host or without TLS, "
                                    "enter it again").arg(server.displayName()));
    return {};
}

bool categoryExists(int category)
{
    return category >= 0 && category < int(thePrefs.categoryCount());
}

void noteAdd(usenet::UsenetAddOrigin origin, usenet::UsenetAddOutcome outcome)
{
    if (auto* q = queue())
        q->stats().noteAdd(origin, outcome);
}

AddResult addNzbData(const QByteArray& data, const QString& name,
                     const usenet::UsenetAddOptions& options, usenet::UsenetAddOrigin origin)
{
    AddResult r;
    auto* q = queue();
    if (!q) {
        r.error = trIpc("The Usenet engine is not running.");
        return r;
    }

    r.attempted = true;
    r.itemId = q->addNzb(data, name, r.error, options, &r.outcome);
    noteAdd(origin, r.outcome);

    // A user-facing refusal: every surface shows it as a sentence.
    if (r.itemId.isEmpty() && r.error.isEmpty())
        r.error = trIpc("The NZB could not be read.");
    return r;
}

void addNzbUrl(QObject* context, const QString& urlText, const usenet::UsenetAddOptions& options,
               std::function<void(const AddResult&)> done)
{
    const QUrl url(urlText.trimmed(), QUrl::StrictMode);
    if (const QString why = usenet::NzbUrlFetch::rejectReason(url); !why.isEmpty()) {
        AddResult r;
        r.error = why;
        done(r);
        return;
    }

    usenet::NzbUrlFetch::fetch(context, url,
                               [options, done = std::move(done)]
                               (const usenet::NzbUrlFetch::Result& result) {
        // A fetch failure and a parse failure are different problems and the
        // user fixes them differently: one means the link or the network is
        // wrong, the other means the link was fine and what came back was not an
        // NZB — an indexer's HTML login page, most often. Qt embeds the request
        // URL in its own error strings, so the key rides out with them unless
        // this is redacted.
        if (!result.ok()) {
            AddResult r;
            r.error = indexer::redactApiKey(result.error);
            done(r);
            return;
        }

        // An empty name is deliberate and useful: addNzb() then falls back to the
        // NZB's own <meta type="name">, which is a better answer than anything
        // an API-style URL could have told us.
        done(addNzbData(result.data, result.name, options, usenet::UsenetAddOrigin::Url));
    });
}

QString recheck(const QString& itemId)
{
    auto* q = queue();
    if (!q)
        return trIpc("The Usenet engine is not running.");

    // Not an error about the release: the item may be downloading, may already
    // be checking, or there may be no account to ask. A probe that cannot run
    // produces no verdict, which is the whole safety property.
    return q->recheckItem(itemId) ? QString()
                                  : trIpc("This download cannot be checked right now.");
}

namespace {

using PreviewWaiter = std::function<void(bool, const QCborValue&)>;

/// One Details tab's fetch: running (waiters) or done (result).
struct PreviewPending {
    bool done = false;
    QCborMap result;
    std::vector<PreviewWaiter> waiters;
};

/// NZBs Details may ask images or NFO of, and what they gave. Daemon thread only.
struct PreviewEntry {
    QByteArray nzb;
    qint64 at = 0;
    QUrl coverUrl;   ///< setPreviewCover()
    PreviewPending images;
    PreviewPending nfo;
    [[nodiscard]] bool busy() const { return !images.waiters.empty() || !nfo.waiters.empty(); }
};
using PreviewSlot = PreviewPending PreviewEntry::*;
constexpr qint64 kPreviewKeepSecs = 3 * 3600;
constexpr int kPreviewMaxEntries = 32;
constexpr qint64 kPreviewMaxBytes = 64 * 1024 * 1024;   ///< NZB text held; the newest always stays

QHash<QString, PreviewEntry>& previewEntries()
{
    static QHash<QString, PreviewEntry> entries;
    return entries;
}

void prunePreviewEntries(const QString& newest)
{
    auto& entries = previewEntries();
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    for (auto it = entries.begin(); it != entries.end();) {
        if (!it->busy() && now - it->at > kPreviewKeepSecs)
            it = entries.erase(it);
        else
            ++it;
    }
    qint64 bytes = 0;
    for (const PreviewEntry& e : std::as_const(entries))
        bytes += e.nzb.size();
    // oldest idle first
    while (entries.size() > kPreviewMaxEntries || bytes > kPreviewMaxBytes) {
        auto oldest = entries.end();
        for (auto it = entries.begin(); it != entries.end(); ++it)
            if (!it->busy() && it.key() != newest && (oldest == entries.end() || it->at < oldest->at))
                oldest = it;
        if (oldest == entries.end())
            break;
        bytes -= oldest->nzb.size();
        entries.erase(oldest);
    }
}

QString rememberPreviewNzb(const QByteArray& data)
{
    const QString token = QString::fromLatin1(
        QCryptographicHash::hash(data, QCryptographicHash::Sha1).toHex().left(32));
    auto& entry = previewEntries()[token];
    if (entry.nzb.isEmpty())
        entry.nzb = data;
    entry.at = QDateTime::currentSecsSinceEpoch();
    prunePreviewEntries(token);
    return token;
}

/// @p keep false: answered once, asked again next time (no server yet, all failed).
void finishPreview(const QString& token, PreviewSlot slot, const QCborMap& result, bool keep)
{
    auto& entries = previewEntries();
    const auto it = entries.find(token);
    if (it == entries.end())
        return;
    PreviewPending& p = (*it).*slot;
    p.done = keep;
    p.result = keep ? result : QCborMap();
    it->at = QDateTime::currentSecsSinceEpoch();
    auto waiters = std::exchange(p.waiters, {});
    for (auto& w : waiters)
        w(true, result);
}

/// Answers @p done from the cache or joins a running fetch; returns the NZB
/// only when the caller has to start the fetch.
std::optional<usenet::NzbInfo> beginPreview(const QString& token, PreviewSlot slot, PreviewWaiter done)
{
    auto& entries = previewEntries();
    const auto it = entries.find(token);
    if (it == entries.end() || it->nzb.isEmpty()) {
        done(false, QCoreApplication::translate("eMule::usenet::UsenetQueue",
                                                "The NZB is no longer known. Open the Details again."));
        return std::nullopt;
    }
    PreviewPending& p = (*it).*slot;
    if (p.done) {
        it->at = QDateTime::currentSecsSinceEpoch();
        done(true, p.result);
        return std::nullopt;
    }
    const bool running = !p.waiters.empty();
    p.waiters.push_back(std::move(done));
    if (running)
        return std::nullopt;

    usenet::NzbInfo nzb;
    QString error;
    if (!usenet::NzbFile::parse(it->nzb, nzb, error)) {
        auto waiters = std::exchange(p.waiters, {});
        for (auto& w : waiters)
            w(false, error);
        return std::nullopt;
    }
    return nzb;
}

/// The configured accounts, those over their allowance switched off; every byte
/// the grab reads is charged to its account like the queue's own.
template <typename Grab>
Grab* makePreviewGrab()
{
    QList<NewsServer> servers = thePrefs.usenetServers();
    auto* q = queue();
    for (NewsServer& s : servers)
        if (q && q->isOverQuota(s))
            s.enabled = false;
    auto* job = new Grab(std::move(servers), toNetworkProxy(thePrefs.usenetProxySettings()),
                         QCoreApplication::instance());
    QObject::connect(job, &usenet::UsenetArticleGrab::bytesUsed, job,
                     [](const QString& accountId, qint64 bytes) {
        if (auto* q = queue())
            q->chargeUsage(accountId, bytes);
    });
    return job;
}

QCborMap imageMap(const usenet::UsenetPreviewImage& img)
{
    using K = usenet::UsenetPreviewImage::Kind;
    return QCborMap{{QStringLiteral("name"), img.name},
                    {QStringLiteral("kind"), img.kind == K::Cover   ? QStringLiteral("cover")
                                             : img.kind == K::Frame ? QStringLiteral("frame")
                                                                    : QStringLiteral("posted")},
                    {QStringLiteral("data"), img.data}};
}

} // namespace

QCborMap inspectNzb(const QByteArray& data, const QString& name, QString& error)
{
    usenet::NzbInfo nzb;
    if (!usenet::NzbFile::parse(data, nzb, error))
        return {};
    if (nzb.isEmpty()) {
        error = QCoreApplication::translate("eMule::usenet::UsenetQueue",
                                            "The NZB contains no files.");
        return {};
    }

    QCborArray files;
    // release facts for the Details view: first poster/date, all groups
    QString poster;
    qint64 date = 0;
    QStringList groups;
    for (int i = 0; i < nzb.files.size(); ++i) {
        const usenet::NzbFileInfo& info = nzb.files.at(i);
        if (poster.isEmpty())
            poster = info.poster;
        if (info.date > 0 && (date == 0 || info.date < date))
            date = info.date;
        for (const auto& g : info.groups)
            if (!groups.contains(g))
                groups.append(g);
        // The same key the queue widens a skip by, so the dialog can check a
        // whole set at once and agree with what the daemon will do.
        const auto position = usenet::UsenetUnpacker::volumePositionOf(info.fileName);
        files.append(QCborMap{
            {QStringLiteral("index"),  i},
            {QStringLiteral("name"),   info.fileName.isEmpty() ? info.subject : info.fileName},
            {QStringLiteral("size"),   static_cast<qint64>(info.encodedBytes())},
            {QStringLiteral("isPar2"), info.isPar2()},
            {QStringLiteral("setKey"), position.index >= 0 ? position.baseName : QString()},
            {QStringLiteral("segments"), static_cast<qint64>(info.segments.size())},
            {QStringLiteral("missingSegments"), info.missingSegmentCount()},
        });
    }
    return QCborMap{
        {QStringLiteral("name"),      name.isEmpty() ? nzb.name : name},
        {QStringLiteral("files"),     files},
        {QStringLiteral("poster"),    poster},
        {QStringLiteral("groups"),    QCborArray::fromStringList(groups)},
        {QStringLiteral("date"),      date},
        {QStringLiteral("articles"),  nzb.segmentCount()},
        {QStringLiteral("totalSize"), static_cast<qint64>(nzb.totalEncodedBytes())},
        {QStringLiteral("password"),  !nzb.password.isEmpty()},
        {QStringLiteral("previewToken"), rememberPreviewNzb(data)},
        // which Details tabs have something to show: posted images or a video, an .nfo
        {QStringLiteral("hasImages"), [&nzb] {
             const auto plan = usenet::UsenetImagePreview::plan(nzb);
             return !plan.images.isEmpty() || plan.video >= 0;
         }()},
        {QStringLiteral("hasNfo"), !usenet::UsenetNfoPreview::plan(nzb).isEmpty()},
    };
}

void setPreviewCover(const QString& token, const QUrl& coverUrl)
{
    if (const auto it = previewEntries().find(token); it != previewEntries().end())
        it->coverUrl = coverUrl;
}

void fetchPreviewImages(const QString& token, std::function<void(bool ok, const QCborValue& result)> done)
{
    const auto parsed = beginPreview(token, &PreviewEntry::images, std::move(done));
    if (!parsed)
        return;
    const usenet::NzbInfo nzb = *parsed;
    const QUrl coverUrl = previewEntries().value(token).coverUrl;
    auto images = std::make_shared<QList<usenet::UsenetPreviewImage>>();
    // cover first (cheap, HTTP), then the articles
    auto runArticles = [token, nzb, images] {
        auto* job = makePreviewGrab<usenet::UsenetImagePreview>();
        QObject::connect(job, &usenet::UsenetImagePreview::finished, job,
                         [token, images, job](const QList<usenet::UsenetPreviewImage>& found,
                                              const QString& note) {
            images->append(found);
            QCborArray list;
            for (const auto& img : std::as_const(*images))
                list.append(imageMap(img));
            logUsenet(QStringLiteral("Usenet: preview found %1 image(s)").arg(images->size()));
            finishPreview(token, &PreviewEntry::images,
                          QCborMap{{QStringLiteral("images"), list}, {QStringLiteral("note"), note}},
                          note.isEmpty() || job->serverAnswered());
            job->deleteLater();
        });
        job->start(nzb);
    };

    if (!coverUrl.isValid() || !coverUrl.scheme().startsWith(QLatin1String("http"))) {
        runArticles();
        return;
    }
    HttpFileDownload::Options opts;
    opts.timeoutMs = 20'000;
    opts.maxBytes = 8 * 1024 * 1024;
    opts.maxUnpackedBytes = opts.maxBytes;   // an image, no archive
    opts.redactUrls = true;   // may carry the API key
    HttpFileDownload::fetch(QCoreApplication::instance(), coverUrl, opts,
                            [images, coverUrl, runArticles](const HttpFileDownload::Result& r) {
        if (r.ok && !r.data.isEmpty())
            images->append({QFileInfo(coverUrl.path()).fileName(),
                            usenet::UsenetPreviewImage::Kind::Cover, r.data});
        else if (!r.ok)
            logUsenetWarning(QStringLiteral("Usenet: cover not fetched: %1").arg(r.error));
        runArticles();
    });
}

void fetchPreviewNfo(const QString& token, std::function<void(bool ok, const QCborValue& result)> done)
{
    const auto parsed = beginPreview(token, &PreviewEntry::nfo, std::move(done));
    if (!parsed)
        return;
    auto* job = makePreviewGrab<usenet::UsenetNfoPreview>();
    QObject::connect(job, &usenet::UsenetNfoPreview::finished, job,
                     [token, job](const QList<usenet::UsenetNfoText>& nfos, const QString& note) {
        QCborArray list;
        for (const auto& nfo : nfos)
            list.append(QCborMap{{QStringLiteral("name"), nfo.name}, {QStringLiteral("text"), nfo.text}});
        logUsenet(QStringLiteral("Usenet: preview found %1 NFO(s)").arg(nfos.size()));
        finishPreview(token, &PreviewEntry::nfo,
                      QCborMap{{QStringLiteral("nfos"), list}, {QStringLiteral("note"), note}},
                      note.isEmpty() || job->serverAnswered());
        job->deleteLater();
    });
    job->start(*parsed);
}

void setEnginePaused(bool paused)
{
    // Saved first: the queue's signal reaches every client, and one that reads
    // GetPreferences in reaction must see the new value.
    if (thePrefs.usenetPaused() != paused) {
        thePrefs.setUsenetPaused(paused);
        thePrefs.saveInBackground();
    }
    if (auto* q = queue())
        q->setEnginePaused(paused);
}

void setEnginePausedRuntime(bool paused)
{
    if (auto* q = queue(); q && q->isEnginePaused() != paused)
        q->setEnginePaused(paused);
}

bool enginePaused()
{
    auto* q = queue();
    return q ? q->isEnginePaused() : thePrefs.usenetPaused();
}

int applyCategoryAction(int category, UsenetWebCategoryAction action)
{
    auto* q = queue();
    if (!q || !categoryExists(category))
        return -1;

    // Snapshot the ids first: Cancel removes items while we walk, and items()
    // hands out pointers into the very list it is about to mutate.
    QStringList ids;
    for (const auto* item : q->items()) {
        // Index 0 is "All" and means every release, categorised or not — the
        // same thing the "All" tab shows.
        if (category == 0 || item->category == category)
            ids.append(item->id);
    }

    int acted = 0;
    for (const QString& id : std::as_const(ids)) {
        switch (action) {
        case UsenetWebCategoryAction::Pause:
            acted += q->pauseItem(id) ? 1 : 0;
            break;
        case UsenetWebCategoryAction::Resume:
            // Bulk: a category-wide resume must not wave through a release a
            // check stopped, which nobody looked at.
            acted += q->resumeItem(id, usenet::UsenetQueue::ResumeIntent::Bulk) ? 1 : 0;
            break;
        case UsenetWebCategoryAction::Cancel:
            acted += q->removeItem(id, /*deleteFiles*/ true) ? 1 : 0;
            break;
        }
    }

    const QString verb = action == UsenetWebCategoryAction::Pause    ? QStringLiteral("Pause")
                         : action == UsenetWebCategoryAction::Resume ? QStringLiteral("Resume")
                                                                     : QStringLiteral("Cancel");
    logUsenet(QStringLiteral("Usenet: %1 applied to %2 item(s) in \"%3\"")
                .arg(verb, QString::number(acted), thePrefs.category(category).displayName()));
    return acted;
}

QByteArray previewNzb(const QString& token)
{
    const auto it = previewEntries().constFind(token);
    return it == previewEntries().constEnd() ? QByteArray() : it->nzb;
}

} // namespace eMule::UsenetBridge
