#include "pch.h"

/// @file ArchiveListingBridge.cpp
/// @brief Archive Preview for every network — see ArchiveListingBridge.h.

#include "ArchiveListingBridge.h"

#include "ArchiveCopies.h"
#include "ArchiveRecoveryJob.h"
#include "BtBridge.h"
#include "Ed3kDownloadsBridge.h"
#include "UsenetBridge.h"

#include "app/AppContext.h"
#include "archive/ArchiveReader.h"
#include "archive/ArchiveRecovery.h"
#include "files/KnownFile.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "prefs/Preferences.h"
#include "transfer/DownloadQueue.h"
#include "utils/DiskPool.h"
#include "utils/OtherFunctions.h"

#include <QCborArray>
#include <QCborMap>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QSet>
#include <QThreadPool>

#include <algorithm>
#include <array>
#include <vector>

namespace eMule::ArchiveListingBridge {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

/// one scan (a compressed tar is read to its end)
constexpr int kScanMaxMs = 30'000;
/// the least to fetch at one spot: headers are small
constexpr qint64 kFetchLeast = 64 * 1024;

[[nodiscard]] QThreadPool& scanPool()
{
    // own: a stalled drive must not hold up the global pool
    static QThreadPool* pool = [] {
        auto* p = new QThreadPool(qApp);
        p->setMaxThreadCount(2);
        p->setObjectName(QStringLiteral("ArchiveScan"));
        return p;
    }();
    return *pool;
}

[[nodiscard]] PartFile* downloadOf(const QString& hex)
{
    std::array<uint8, 16> hash{};
    if (!theApp.downloadQueue || hex.size() != 32 || decodeBase16(hex, hash.data(), hash.size()) != hash.size())
        return nullptr;
    return theApp.downloadQueue->fileByID(hash.data());
}

[[nodiscard]] ArchiveSource plainFile(const QString& path, const QString& name, qint64 size)
{
    ArchiveSource s;
    s.name = name;
    s.size = size;
    s.volumes = {ArchiveVolume{path, size, {}}};
    s.complete = true;
    return s;
}

/// What to fetch: the last scan's wishes, at least the start
[[nodiscard]] ArchiveGaps fetchRanges(const ArchiveGaps& wanted, qint64 size)
{
    ArchiveGaps out;
    const auto add = [&](qint64 from, qint64 to) {
        if (from >= 0 && from < size)
            out.append({from, std::min(std::max(to, from + kFetchLeast - 1), size - 1)});
    };
    if (wanted.isEmpty())
        add(0, 0);
    for (const auto& [from, to] : wanted)
        add(from, to);
    return out;
}

/// Seeking on: a listing of an eD2K / ed3k download has its headers fetched first
void fetchFirst(const Subject& subject, const ArchiveGaps& wanted, qint64 size)
{
    if (!thePrefs.downloadSeeking())
        return;
    const ArchiveGaps ranges = fetchRanges(wanted, size);
    if (subject.kind == QLatin1StringView("ed2k")) {
        if (PartFile* pf = downloadOf(subject.id)) {
            std::vector<Gap> list;
            for (const auto& [from, to] : ranges)
                list.push_back({static_cast<uint64>(from), static_cast<uint64>(to)});
            (void)pf->fetchFirst(list);
        }
    } else if (subject.kind == QLatin1StringView("ed3k")) {
        Ed3kDownloadsBridge::fetchFirst(subject.id, ranges);
    }
}

/// ExtractArchive's answer: no such folder here
constexpr int kFolderNotHere = 412;

[[nodiscard]] QThreadPool& extractPool()
{
    static QThreadPool* pool = [] {
        auto* p = new QThreadPool(qApp);
        p->setMaxThreadCount(1);
        p->setObjectName(QStringLiteral("ArchiveExtract"));
        return p;
    }();
    return *pool;
}

struct Extracted {
    QStringList files;
    QList<qint64> sizes;
    QString error;
};

/// @p names (normalizedEntryPath) of @p volumes into @p dir; a member that failed is deleted. Any thread.
[[nodiscard]] Extracted extractEntries(const QStringList& volumes, const QSet<QString>& names, const QString& dir)
{
    Extracted out;
    ArchiveReader reader;
    if (!(volumes.size() == 1 ? reader.open(volumes.first()) : reader.open(volumes))) {
        out.error = reader.lastError();
        return out;
    }
    reader.setEntryFilter([&names](const QString& path) { return names.contains(path); });
    if (!reader.extractAll(dir))
        out.error = reader.lastError();
    const QStringList failed = reader.failedFiles();
    const QSet<QString> cut(failed.begin(), failed.end());
    for (const QString& path : reader.extractedFiles()) {
        if (cut.contains(path)) {
            QFile::remove(path);
        } else {
            out.files << path;
            out.sizes << QFileInfo(path).size();
        }
    }
    return out;
}

/// @p work on a worker (a slow drive must not hold up the core), then @p then with its result
/// on the main thread; @p dropped with it instead when @p owner went.
template <typename Work, typename Then, typename Dropped>
void onDisk(QObject* owner, Work work, Then then, Dropped dropped)
{
    diskPool().start([guard = QPointer(owner), work = std::move(work), then = std::move(then), dropped = std::move(dropped)] {
        postToMainThread([guard, then, dropped, result = work()] {
            if (guard)
                then(result);
            else
                dropped(result);
        });
    });
}

[[nodiscard]] std::optional<ArchiveSource> ed2kSource(const QString& hex)
{
    if (PartFile* pf = downloadOf(hex)) {
        const auto size = static_cast<qint64>(static_cast<uint64>(pf->fileSize()));
        if (pf->status() == PartFileStatus::Complete && !pf->filePath().isEmpty())
            return plainFile(pf->filePath(), pf->fileName(), size);
        ArchiveSource s = plainFile(pf->partDataPath(), pf->fileName(), size);
        // buffered bytes read as zeros: missing until they are on disk
        pf->flushBufferAsync();
        for (const Gap& gap : pf->missingOnDisk())
            s.volumes.first().gapPairs << static_cast<qint64>(gap.start) << static_cast<qint64>(gap.end);
        s.complete = s.volumes.first().gapPairs.isEmpty();
        s.waiting = !s.complete && thePrefs.downloadSeeking() && !pf->isPaused() && !pf->isStopped()
            && (pf->status() == PartFileStatus::Ready || pf->status() == PartFileStatus::Empty);
        s.canRecover = pf->status() != PartFileStatus::Completing && pf->completedSize() > 0 && !pf->isRecoveringArchive();
        return s;
    }
    std::array<uint8, 16> hash{};
    if (hex.size() != 32 || decodeBase16(hex, hash.data(), hash.size()) != hash.size() || !theApp.sharedFileList)
        return std::nullopt;
    const KnownFile* kf = theApp.sharedFileList->getFileByID(hash.data());
    if (!kf)
        return std::nullopt;
    return plainFile(kf->filePath(), kf->fileName(), static_cast<qint64>(static_cast<uint64>(kf->fileSize())));
}

[[nodiscard]] Subject subjectOf(const IpcMessage& msg)
{
    return {msg.fieldString(0), msg.fieldString(1), int(msg.fieldInt(2))};
}

/// Has bytes, but its file is not on disk (worker thread: a NAS stat may stall)
bool volumeGone(const ArchiveVolume& v)
{
    if (v.path.isEmpty() || v.size <= 0)
        return false;
    const bool noBytes = v.gapPairs.size() == 2 && v.gapPairs.at(0) <= 0 && v.gapPairs.at(1) >= v.size - 1;
    return !noBytes && !QFileInfo::exists(v.path);
}

void handleListing(const IpcMessage& msg, QObject* owner, const Reply& reply)
{
    const Subject subject = subjectOf(msg);
    const bool fetch = msg.fieldBool(3);
    const int seq = msg.seqId();
    const auto notFound = [seq] { return IpcMessage::makeError(seq, 404, QStringLiteral("No such archive")); };
    if (!msg.fieldBool(4)) {   // the client reads the file itself
        const QCborArray pairs = msg.fieldArray(5);
        ArchiveGaps wanted;
        for (qsizetype i = 0; i + 1 < pairs.size(); i += 2)
            wanted.append({pairs.at(i).toInteger(), pairs.at(i + 1).toInteger()});
        const auto source = sourceOf(subject, fetch, wanted);
        reply(source ? IpcMessage::makeResult(seq, true, source->toCbor()) : notFound());
        return;
    }
    list(subject, fetch, owner, [seq, reply, notFound](const Listed& listed) {
        if (!listed) {
            reply(notFound());
            return;
        }
        if (listed->second.gone) {
            reply(IpcMessage::makeError(seq, 410, QStringLiteral("File not found on disk")));
            return;
        }
        QCborMap out = listed->first.toCbor();
        for (const auto& key : {"path", "gaps", "volumes"})   // of no use elsewhere
            out.remove(QLatin1StringView(key));
        out.insert(QStringLiteral("listing"), listed->second.toCbor());
        reply(IpcMessage::makeResult(seq, true, out));
    });
}

using Built = std::function<void(const QString& path, bool running)>;

[[nodiscard]] QString busyText()
{
    return QCoreApplication::translate("BtBridge", "A preview file is already being created.");
}

[[nodiscard]] QString unbuiltText()
{
    return QCoreApplication::translate("BtBridge", "No readable archive could be built from what has arrived so far.");
}

/// A readable archive from what has arrived, into @p outDir; the download is only read. @p done
/// on the main thread. False: one is being built already (eD2K).
bool buildCopy(const Subject& subject, const ArchiveSource& source, const QString& outDir, const Built& done)
{
    if (subject.kind == QLatin1StringView("ed2k")) {
        if (PartFile* pf = downloadOf(subject.id)) {
            if (pf->isRecoveringArchive())
                return false;
            // what is only buffered is not in the .part yet (was: flushBuffer(), inline)
            pf->whenFlushed([id = subject.id, outDir, done] {
                PartFile* pf = downloadOf(id);
                if (!pf || pf->isRecoveringArchive()) {
                    done(QString(), pf != nullptr);   // two asks waited for the same flush
                    return;
                }
                ArchiveRecovery::recoverToCopyAsync(pf, outDir, [done](const QString& path) {
                    QMetaObject::invokeMethod(qApp, [done, path] { done(path, false); }, Qt::QueuedConnection);
                });
            });
            return true;
        }
    }
    const ArchiveVolume& file = source.volumes.first();
    ArchiveRecoveryJob::start({.key = QStringLiteral("%1/%2/%3").arg(subject.kind, subject.id).arg(source.index),
                               .path = file.path, .name = source.name, .size = file.size, .gapPairs = file.gapPairs,
                               .outDir = outDir},
                              done);
    return true;
}

/// handleCreate() once there is a folder for it. Main thread
void createIn(const QString& outDir, const Subject& subject, const ArchiveSource& source, bool transfer, int seq,
              QObject* owner, const Reply& reply)
{
    if (outDir.isEmpty()) {
        reply(IpcMessage::makeError(seq, 500, QStringLiteral("No temp folder")));
        return;
    }
    // main thread
    const auto done = [seq, transfer, outDir, guard = QPointer(owner), reply](const QString& path, bool running) {
        if (path.isEmpty() || !guard) {
            if (transfer)
                ArchiveCopies::discard(outDir);
            if (guard)
                reply(IpcMessage::makeError(seq, running ? 409 : 422, running ? busyText() : unbuiltText()));
            return;
        }
        if (!transfer) {
            reply(IpcMessage::makeResult(seq, true, QCborValue(path)));
            return;
        }
        onDisk(guard, [path] { return QFileInfo(path).size(); },
               [seq, path, guard, reply](qint64 size) {
                   IpcMessage result = IpcMessage::makeResult(seq, true, QCborValue(path));
                   result.append(QCborMap{{QStringLiteral("id"), ArchiveCopies::add(path, guard)},
                                          {QStringLiteral("name"), QFileInfo(path).fileName()},
                                          {QStringLiteral("size"), size}});
                   reply(result);
               },
               [outDir](qint64) { ArchiveCopies::discard(outDir); });
    };
    if (!buildCopy(subject, source, outDir, done)) {
        if (transfer)
            ArchiveCopies::discard(outDir);
        reply(IpcMessage::makeError(seq, 409, busyText()));
    }
}

void handleCreate(const IpcMessage& msg, QObject* owner, const Reply& reply)
{
    const Subject subject = subjectOf(msg);
    const bool transfer = msg.fieldBool(3);
    const int seq = msg.seqId();
    const auto source = sourceOf(subject, false);
    if (!source || source->volumes.size() != 1 || source->volumes.first().path.isEmpty()) {
        reply(IpcMessage::makeError(seq, 404, QStringLiteral("No such archive")));
        return;
    }
    if (source->complete) {
        reply(IpcMessage::makeError(seq, 409, QStringLiteral("The file is complete")));
        return;
    }
    if (!transfer) {
        createIn(thePrefs.tempDirs().value(0), subject, *source, false, seq, owner, reply);
        return;
    }
    onDisk(owner, [] { return ArchiveCopies::makeFolder(); },
           [subject, source = *source, seq, owner, reply](const QString& outDir) {
               createIn(outDir, subject, source, true, seq, owner, reply);
           },
           [](const QString& outDir) { ArchiveCopies::discard(outDir); });
}

/// The named entries unpacked: straight from a whole archive or a set's volumes, from the
/// preview file of a lone one in progress (the entries that arrived whole).
void handleExtract(const IpcMessage& msg, QObject* owner, const Reply& reply)
{
    const bool transfer = msg.fieldBool(3);
    QSet<QString> names;
    for (const QCborValue& name : msg.fieldArray(4))
        names.insert(name.toString());
    const int seq = msg.seqId();
    extract(subjectOf(msg), names, transfer, msg.fieldString(5), owner,
            [seq, transfer, guard = QPointer(owner), reply](const ExtractOutcome& out) {
        if (out.code != 200) {
            reply(IpcMessage::makeError(seq, out.code, out.error));
            return;
        }
        QCborArray files;
        const QDir base(out.dir);
        for (qsizetype i = 0; i < out.files.size(); ++i) {
            const QString& path = out.files.at(i);
            QCborMap file{{QStringLiteral("path"), base.relativeFilePath(path)},
                          {QStringLiteral("size"), out.sizes.value(i)}};
            if (transfer)
                file.insert(QStringLiteral("id"), ArchiveCopies::add(path, guard, out.dir));
            files.append(file);
        }
        reply(IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("files"), files}}));
    });
}

/// Where extract() unpacks to; scratch: for the copy of a partial archive
struct Folders {
    bool found = false;
    QString out;
    QString scratch;

    void discard(bool transfer) const
    {
        if (transfer)
            ArchiveCopies::discard(out);
        ArchiveCopies::discard(scratch);
    }
};

/// extract() once its folders are there; no @p scratch: a whole archive. Main thread
void extractInto(const QString& outDir, const QString& scratch, const Subject& subject, const QSet<QString>& names,
                 const ArchiveSource& source, bool transfer, QObject* owner,
                 const std::function<void(const ExtractOutcome&)>& done)
{
    const auto finish = [transfer, outDir, scratch, guard = QPointer(owner), done](const Extracted& got) {
        ArchiveCopies::discard(scratch);
        if (!guard || got.files.isEmpty()) {
            if (transfer)
                ArchiveCopies::discard(outDir);
            if (guard)
                done({422, got.error.isEmpty()
                    ? QCoreApplication::translate("BtBridge", "None of the files could be extracted.")
                    : QCoreApplication::translate("BtBridge", "None of the files could be extracted: %1").arg(got.error),
                    {}, {}});
            return;
        }
        done({200, {}, got.files, outDir, got.sizes});
    };
    const auto unpack = [names, outDir, finish](const QStringList& volumes) {
        extractPool().start([names, outDir, finish, volumes] {
            const Extracted got = extractEntries(volumes, names, outDir);
            QMetaObject::invokeMethod(qApp, [finish, got] { finish(got); }, Qt::QueuedConnection);
        });
    };
    if (scratch.isEmpty()) {   // whole: straight from it
        QStringList volumes;
        for (const ArchiveVolume& v : source.volumes)
            volumes << v.path;
        unpack(volumes);
        return;
    }
    const auto built = [transfer, outDir, scratch, guard = QPointer(owner), done, unpack](const QString& path, bool running) {
        if (path.isEmpty() || !guard) {
            ArchiveCopies::discard(scratch);
            if (transfer)
                ArchiveCopies::discard(outDir);
            if (guard)
                done({running ? 409 : 422, running ? busyText() : unbuiltText(), {}, {}});
            return;
        }
        unpack({path});
    };
    if (!buildCopy(subject, source, scratch, built))
        built({}, true);
}

} // namespace

bool handleRequest(const IpcMessage& msg, QObject* owner, const Reply& reply)
{
    switch (msg.type()) {
    case IpcMsgType::GetArchiveListing:
        handleListing(msg, owner, reply);
        return true;
    case IpcMsgType::CreateArchivePreview:
        handleCreate(msg, owner, reply);
        return true;
    case IpcMsgType::ExtractArchive:
        handleExtract(msg, owner, reply);
        return true;
    case IpcMsgType::DropArchiveCopy:
        reply(IpcMessage::makeResult(msg.seqId(), ArchiveCopies::drop(msg.fieldString(0), owner)));
        return true;
    default:
        return false;
    }
}

std::optional<ArchiveSource> sourceOf(const Subject& subject, bool fetch, const ArchiveGaps& wanted)
{
    if (subject.kind == QLatin1StringView("torrent"))
        return BtBridge::archiveSource(subject.id, subject.index, fetch);
    if (subject.kind == QLatin1StringView("usenet"))
        return UsenetBridge::archiveSource(subject.id, subject.index, fetch);
    std::optional<ArchiveSource> source;
    if (subject.kind == QLatin1StringView("ed2k"))
        source = ed2kSource(subject.id);
    else if (subject.kind == QLatin1StringView("ed3k"))
        source = Ed3kDownloadsBridge::archiveSource(subject.id);
    if (source && fetch && source->waiting)
        fetchFirst(subject, wanted, source->size);
    return source;
}

void list(const Subject& subject, bool fetch, QObject* owner, const std::function<void(const Listed&)>& done)
{
    const auto source = sourceOf(subject, fetch);
    if (!source) {
        done(std::nullopt);
        return;
    }
    if (source->skipped) {
        done(std::pair{*source, ArchiveListing{}});
        return;
    }
    scanPool().start([subject, fetch, source = *source, guard = QPointer(owner), done] {
        ArchiveListing listing;
        // a volume with bytes moved or deleted: say so, read nothing
        if (std::ranges::any_of(source.volumes, volumeGone))
            listing.gone = true;
        else
            listing = listArchive(source, kScanMaxMs);
        QMetaObject::invokeMethod(qApp, [subject, fetch, source, guard, done, listing] {
            if (!guard)
                return;
            if (fetch && source.waiting && !listing.wanted.isEmpty())
                fetchFirst(subject, listing.wanted, source.size);
            done(std::pair{source, listing});
        }, Qt::QueuedConnection);
    });
}

void extract(const Subject& subject, const QSet<QString>& namesIn, bool transfer, const QString& folder,
             QObject* owner, const std::function<void(const ExtractOutcome&)>& done)
{
    const auto fail = [&done](int code, const QString& error) { done({code, error, {}, {}}); };
    QSet<QString> names;
    for (const QString& name : namesIn)
        names.insert(ArchiveReader::normalizedEntryPath(name));
    const auto source = sourceOf(subject, false);
    if (!source || source->skipped || source->volumes.isEmpty())
        return fail(404, QStringLiteral("No such archive"));
    if (std::ranges::any_of(source->volumes, [](const ArchiveVolume& v) { return v.path.isEmpty(); }))
        return fail(409, QCoreApplication::translate("BtBridge", "Not every volume of the set is here yet."));
    names.remove(QString());
    if (names.isEmpty())
        return fail(400, QStringLiteral("Nothing to extract"));
    const bool fromCopy = !source->complete && source->single;
    if (fromCopy && !source->canRecover)
        return fail(422, unbuiltText());
    onDisk(owner, [transfer, fromCopy, folder] {
        Folders f;
        f.found = transfer || QFileInfo(folder).isDir();
        if (f.found) {
            f.out = transfer ? ArchiveCopies::makeFolder() : folder;
            f.scratch = fromCopy ? ArchiveCopies::makeFolder() : QString();
        }
        return f;
    }, [subject, names, source = *source, transfer, fromCopy, owner, done](const Folders& f) {
        if (!f.found) {
            done({kFolderNotHere, QStringLiteral("No such folder on the core's disk"), {}, {}});
        } else if (f.out.isEmpty() || (fromCopy && f.scratch.isEmpty())) {
            f.discard(transfer);
            done({500, QStringLiteral("No temp folder"), {}, {}});
        } else {
            extractInto(f.out, f.scratch, subject, names, source, transfer, owner, done);
        }
    }, [transfer](const Folders& f) { f.discard(transfer); });
}

} // namespace eMule::ArchiveListingBridge
