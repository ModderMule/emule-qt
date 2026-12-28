#include "pch.h"
/// @file KnownFileList.cpp
/// @brief Known file database — port of MFC CKnownFileList.
///
/// Manages known.met and cancelled.met persistence.

#include "files/KnownFileList.h"
#include "app/AppContext.h"
#include "files/KnownFile.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "prefs/Preferences.h"
#include "transfer/DownloadQueue.h"
#include "protocol/Tag.h"
#include "utils/FileDate.h"
#include "utils/Log.h"
#include "utils/SafeFile.h"
#include "utils/ArgStr.h"
#include "utils/BackgroundFileWriter.h"

#include <QCoreApplication>
#include <QFile>
#include <QPointer>
#include <QThreadPool>

#include <algorithm>
#include <cstring>
#include <memory>
#include <span>
#include <utility>
#include <vector>


namespace eMule {

static constexpr uint32 kKnownFileListSaveInterval = MIN2S(11);
// New records wait at most this long. MFC only has the 11 min pass, which loses every
// hash of a first session that ends early (crash, kill) and hashes it all again.
static constexpr uint32 kKnownFileListDirtySaveDelay = MIN2S(1);

// cancelled.met: DownloadHistory (its layout is described there)
// known_ed3k.met: ed3k-only records (KnownFile::isEd3kOnly), apart so known.met never
// holds a key that is no eD2K hash (an older build would offer it)
static constexpr uint8 kEd3kOnlyMetVersion = 0x01;

// ---------------------------------------------------------------------------
// Construction / Destruction
// ---------------------------------------------------------------------------

KnownFileList::KnownFileList() = default;

KnownFileList::~KnownFileList()
{
    clear();
}

// ---------------------------------------------------------------------------
// init — load known.met + cancelled.met
// ---------------------------------------------------------------------------

bool KnownFileList::init(const QString& configDir)
{
    m_configDir = configDir;
    m_lastSaveTime = static_cast<uint32>(std::time(nullptr));

    Records records;
    bool ok = readKnownFiles(m_configDir, records);
    takeRecords(std::move(records));
    // off forgets, as in MFC (srchybrid/KnownFileList.cpp:126): DownloadHistory gates it
    if (!m_cancelled.load(m_configDir + QStringLiteral("/cancelled.met")))
        ok = false;
    return ok;
}

void KnownFileList::initAsync(const QString& configDir, QObject* context, std::function<void(bool ok)> done)
{
    m_configDir = configDir;
    m_lastSaveTime = static_cast<uint32>(std::time(nullptr));
    m_loading = true;

    // known.met: tens of MB on a big share; cancelled.met with it (was: both on the core thread)
    QThreadPool::globalInstance()->start([ctx = QPointer<QObject>(context), life = std::weak_ptr<int>(m_life),
                                          this, configDir, remembered = DownloadHistory::remembered(),
                                          done = std::move(done)]() mutable {
        auto records = std::make_shared<Records>();
        const bool ok = readKnownFiles(configDir, *records);
        const QString cancelledPath = configDir + QStringLiteral("/cancelled.met");
        auto cancelled = std::make_shared<DownloadHistory::Contents>(DownloadHistory::read(cancelledPath, remembered));
        // to the app, not to the context: that may go while this posts
        QCoreApplication* const app = QCoreApplication::instance();
        if (!app)
            return;
        QMetaObject::invokeMethod(app, [ctx, life, this, records, ok, cancelled, cancelledPath, done = std::move(done)] {
            if (!ctx || life.expired())
                return;   // list or its owner gone (shutdown mid-load)
            m_loading = false;
            takeRecords(std::move(*records));
            const bool cancelledOk = m_cancelled.adopt(cancelledPath, std::move(*cancelled));
            for (const auto& hash : std::exchange(m_cancelledWhileLoading, {}))
                m_cancelled.add(hash.data());
            if (done)
                done(ok && cancelledOk);
        }, Qt::QueuedConnection);
    });
}

// ---------------------------------------------------------------------------
// save — persist both files
// ---------------------------------------------------------------------------

void KnownFileList::save()
{
    if (m_configDir.isEmpty() || m_loading)
        return;   // never init()ed (tests): "/known.met" only failed, now it would hold up the writer
    const QString knownPath = m_configDir + QStringLiteral("/known.met");
    if (thePrefs.wantsFileSavingLog())
        logDebug([&]() -> QString { return QStringLiteral("Saving known files list file \"%1\"").arg(knownPath); });

    try {
        // What "Remember downloaded files" actually does: with it off, only files
        // we are currently sharing survive the write, so a completed download is
        // forgotten as soon as it leaves the shared list. MFC decides it the same
        // way (srchybrid/KnownFileList.cpp:211). Collected before the write rather
        // than rewinding to patch the count afterwards, as MFC does at :217.
        const bool rememberAll = thePrefs.rememberDownloadedFiles();
        std::vector<const KnownFile*> toWrite;
        toWrite.reserve(m_filesMap.size());
        for (const auto& [key, knownFile] : m_filesMap) {
            if (rememberAll
                || (theApp.sharedFileList
                    && theApp.sharedFileList->getFileByID(knownFile->fileHash()) == knownFile))
            {
                toWrite.push_back(knownFile);
            }
        }

        const auto ed3kFirst = std::ranges::stable_partition(toWrite, &KnownFile::isEd3kOnly);
        const std::span<const KnownFile* const> ed3kOnly(toWrite.begin(), ed3kFirst.begin());
        const std::span<const KnownFile* const> ed2k(ed3kFirst.begin(), toWrite.end());

        // encoded here, written by the background writer: a full rewrite (tens of MB, fsync)
        // stalled the core thread on a slow disk; .bak kept as commitAndReplace did
        auto& writer = BackgroundFileWriter::instance();
        const bool sync = theApp.commitFilesNow();
        {
            SafeMemFile file;
            file.reserve(m_lastSavedBytes + m_lastSavedBytes / 64);
            file.writeUInt8(MET_HEADER_I64TAGS);
            file.writeUInt32(static_cast<uint32>(ed2k.size()));
            for (const KnownFile* knownFile : ed2k)
                knownFile->writeToFile(file);
            m_lastSavedBytes = file.buffer().size();
            writer.write(knownPath, file.takeBuffer(), BackgroundFileWriter::rotatingSave(sync));
        }
        // ed3k-only records; none: no file
        const QString ed3kPath = m_configDir + QStringLiteral("/known_ed3k.met");
        if (ed3kOnly.empty()) {
            writer.write(ed3kPath, {}, [](const QString& path, const QByteArray&) {
                QFile::remove(path);
                return true;
            });
        } else {
            SafeMemFile file;
            file.writeUInt8(MET_HEADER_I64TAGS);
            file.writeUInt8(kEd3kOnlyMetVersion);
            file.writeUInt32(static_cast<uint32>(ed3kOnly.size()));
            for (const KnownFile* knownFile : ed3kOnly) {
                file.write(knownFile->ed3kOnlyRoot().constData(), 32);
                knownFile->writeToFile(file);
            }
            writer.write(ed3kPath, file.takeBuffer(), BackgroundFileWriter::rotatingSave(sync));
        }
    } catch (const std::exception& e) {
        logError(QStringLiteral("Failed to save known.met: %1").arg(QString::fromUtf8(e.what())));
    }

    m_cancelled.save();
    m_lastSaveTime = static_cast<uint32>(std::time(nullptr));
    m_dirtySince = 0;
}

// ---------------------------------------------------------------------------
// clear
// ---------------------------------------------------------------------------

std::size_t KnownFileList::memoryBytes() const
{
    constexpr std::size_t kNode = sizeof(MD4Key) + 3 * sizeof(void*) + 16;
    std::size_t n = (m_filesMap.size() + m_bySize.size()) * kNode
                  + (m_filesMap.bucket_count() + m_bySize.bucket_count()) * sizeof(void*)
                  + m_cancelled.memoryBytes();
    if (m_filesMap.empty())
        return n;
    // A walk touches every record: with them swapped out it held the core 11 s. Seldom,
    // and again at once when the list doubled (start)
    const uint64 now = getTickCount();
    if (m_walkedCount == 0 || now - m_walkedTick >= kMemoryWalkMs || m_filesMap.size() >= m_walkedCount * 2) {
        m_walkedBytes = 0;
        for (const auto& [key, file] : m_filesMap)
            m_walkedBytes += file->memoryBytes();
        m_walkedCount = m_filesMap.size();
        m_walkedTick = now;
    }
    return n + static_cast<std::size_t>(static_cast<double>(m_walkedBytes) / static_cast<double>(m_walkedCount)
                                        * static_cast<double>(m_filesMap.size()));
}

void KnownFileList::clear()
{
    for (auto& [key, file] : m_filesMap)
        delete file;
    m_filesMap.clear();
    m_bySize.clear();
    m_cancelled.unload();
    totalTransferred = 0;
    totalRequested = 0;
    totalAccepted = 0;
}

// ---------------------------------------------------------------------------
// process — periodic auto-save
// ---------------------------------------------------------------------------

void KnownFileList::process()
{
    const auto now = static_cast<uint32>(std::time(nullptr));
    if (now - m_lastSaveTime >= kKnownFileListSaveInterval
        || (m_dirtySince != 0 && now - m_dirtySince >= kKnownFileListDirtySaveDelay)
        || (now - m_lastSaveTime >= kKnownFileListDirtySaveDelay
            && BackgroundFileWriter::instance().failed(m_configDir + QStringLiteral("/known.met")))) {
        save();
    }
}

// ---------------------------------------------------------------------------
// safeAddKFile
// ---------------------------------------------------------------------------

bool KnownFileList::safeAddKFile(KnownFile* file)
{
    if (!file)
        return false;

    MD4Key key(file->fileHash());
    auto it = m_filesMap.find(key);
    if (it != m_filesMap.end()) {
        KnownFile* existing = it->second;
        if (existing == file)
            return true;

        // The old object is about to die; nothing may keep pointing at it
        // (MFC SafeAddKFile, srchybrid/KnownFileList.cpp:276-336).
        bool wasShared = false;
        if (theApp.sharedFileList && theApp.sharedFileList->isFilePtrInList(existing))
            wasShared = theApp.sharedFileList->removeFile(existing);
        if (theApp.downloadQueue && existing->isPartFile())
            theApp.downloadQueue->removeFile(static_cast<PartFile*>(existing));

        // The new file inherits the old one's history, so the totals only grow by
        // what the new file brought itself.
        totalTransferred += file->statistic.allTimeTransferred();
        totalRequested += file->statistic.allTimeRequests();
        totalAccepted += file->statistic.allTimeAccepts();
        if (file->fileSize() == existing->fileSize())
            file->statistic.mergeFileStats(existing->statistic);
        else {
            totalTransferred -= existing->statistic.allTimeTransferred();
            totalRequested -= existing->statistic.allTimeRequests();
            totalAccepted -= existing->statistic.allTimeAccepts();
        }

        existing->detachUploadingClients();
        unindexBySize(existing);
        delete existing;
        it->second = file;
        indexBySize(file);

        if (wasShared)
            theApp.sharedFileList->safeAddKFile(file);
        markDirty();
    } else {
        m_filesMap[key] = file;
        indexBySize(file);
        totalTransferred += file->statistic.allTimeTransferred();
        totalRequested += file->statistic.allTimeRequests();
        totalAccepted += file->statistic.allTimeAccepts();
        markDirty();
    }
    return true;
}

bool KnownFileList::dropSupersededRecord(KnownFile* fresh)
{
    if (!fresh)
        return false;
    const auto size = static_cast<uint64>(fresh->fileSize());
    if (size == 0 || size % PARTSIZE != 0)
        return false;

    const auto [first, last] = m_bySize.equal_range(size);
    for (auto it = first; it != last; ++it) {
        KnownFile* old = it->second;
        if (old == fresh || old->isEd3kOnly() || old->fileIdentifier().hasExpectedMD4HashCount()
            || md4equ(old->fileHash(), fresh->fileHash())
            || old->fileName().compare(fresh->fileName(), Qt::CaseInsensitive) != 0
            || !sameFileDate(old->utcFileDate(), fresh->utcFileDate(), true))
            continue;
        // The scan refused to match it, so it cannot be shared; stay safe anyway.
        if (theApp.sharedFileList && theApp.sharedFileList->isFilePtrInList(old))
            continue;

        // safeAddKFile(fresh) adds the merged figures to the totals again
        totalTransferred -= old->statistic.allTimeTransferred();
        totalRequested -= old->statistic.allTimeRequests();
        totalAccepted -= old->statistic.allTimeAccepts();
        fresh->statistic.mergeFileStats(old->statistic);
        (void)fresh->adoptCategory(old->category());

        old->detachUploadingClients();
        m_filesMap.erase(MD4Key(old->fileHash()));
        m_bySize.erase(it);
        delete old;
        markDirty();
        return true;
    }
    return false;
}

bool KnownFileList::replaceRecord(KnownFile* old, KnownFile* fresh)
{
    if (!old || !fresh || old == fresh)
        return false;
    // Same hash: safeAddKFile() swaps the objects and merges the statistics itself
    if (md4equ(old->fileHash(), fresh->fileHash()))
        return safeAddKFile(fresh);

    const auto it = m_filesMap.find(MD4Key(old->fileHash()));
    if (it == m_filesMap.end() || it->second != old)
        return false;   // not ours to delete

    // safeAddKFile(fresh) adds the merged figures to the totals again
    totalTransferred -= old->statistic.allTimeTransferred();
    totalRequested -= old->statistic.allTimeRequests();
    totalAccepted -= old->statistic.allTimeAccepts();
    fresh->statistic.mergeFileStats(old->statistic);

    unindexBySize(old);
    m_filesMap.erase(it);
    old->detachUploadingClients();
    delete old;
    return safeAddKFile(fresh);
}

bool KnownFileList::dropRecord(KnownFile* old)
{
    if (!old)
        return false;
    const auto it = m_filesMap.find(MD4Key(old->fileHash()));
    if (it == m_filesMap.end() || it->second != old)
        return false;
    unindexBySize(old);
    m_filesMap.erase(it);
    old->detachUploadingClients();
    delete old;
    markDirty();
    return true;
}

int KnownFileList::purgeUnseen(time_t cutoff)
{
    const time_t now = std::time(nullptr);
    std::vector<KnownFile*> stale;
    bool stamped = false;
    for (const auto& [key, file] : m_filesMap) {
        if (file->lastSeen() == 0) {
            file->setLastSeen(now);   // no FT_LASTSHARED: its clock starts now
            stamped = true;
            continue;
        }
        if (file->lastSeen() >= cutoff)
            continue;
        const uint8* hash = file->fileHash();
        if ((theApp.sharedFileList && theApp.sharedFileList->getFileByID(hash))
            || (theApp.downloadQueue && theApp.downloadQueue->fileByID(hash)))
            continue;
        stale.push_back(file);
    }
    for (KnownFile* file : stale)
        dropRecord(file);
    if (stamped)
        markDirty();
    return static_cast<int>(stale.size());
}

void KnownFileList::remove(const KnownFile* file)
{
    if (!file)
        return;
    MD4Key key(file->fileHash());
    // The record stored under this hash, which need not be the object passed in
    if (auto it = m_filesMap.find(key); it != m_filesMap.end()) {
        unindexBySize(it->second);
        m_filesMap.erase(it);
    }
}

// ---------------------------------------------------------------------------
// Lookup methods
// ---------------------------------------------------------------------------

KnownFile* KnownFileList::findKnownFile(const QString& filename, time_t date, uint64 size,
                                        bool localTimeVolume) const
{
    // Only the records of that size; a scan asks this once per file on disk.
    const auto [first, last] = m_bySize.equal_range(size);
    KnownFile* shifted = nullptr;
    for (auto it = first; it != last; ++it) {
        KnownFile* file = it->second;
        if (!sameFileDate(file->utcFileDate(), date, localTimeVolume)
            || file->fileName().compare(filename, Qt::CaseInsensitive) != 0)
            continue;
        // Hashed before the boundary-part fix: the record is one part hash short and
        // its file hash is one nobody else computes. Not a match, so it is rehashed.
        if (size > 0 && size % PARTSIZE == 0 && !file->isEd3kOnly()
            && !file->fileIdentifier().hasExpectedMD4HashCount())
            continue;
        if (file->utcFileDate() == date)
            return file;
        if (!shifted)
            shifted = file;
    }
    return shifted;
}

KnownFile* KnownFileList::findKnownFileByID(const uint8* hash) const
{
    auto it = m_filesMap.find(MD4Key(hash));
    return (it != m_filesMap.end()) ? it->second : nullptr;
}

KnownFile* KnownFileList::findKnownFileByPath(const QString& path) const
{
    for (const auto& [key, file] : m_filesMap) {
        if (file->filePath().compare(path, Qt::CaseInsensitive) == 0)
            return file;
    }
    return nullptr;
}

bool KnownFileList::isKnownFile(const KnownFile* file) const
{
    if (!file)
        return false;
    return findKnownFileByID(file->fileHash()) != nullptr;
}

bool KnownFileList::isFilePtrInList(const KnownFile* file) const
{
    for (const auto& [key, f] : m_filesMap) {
        if (f == file)
            return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Cancelled files
// ---------------------------------------------------------------------------

void KnownFileList::addCancelledFileID(const uint8* hash)
{
    if (m_loading) {   // cancelled.met not back yet: adopt() would drop it
        auto& h = m_cancelledWhileLoading.emplace_back();
        std::memcpy(h.data(), hash, h.size());
        return;
    }
    m_cancelled.add(hash);   // rememberCancelledFiles gated there
}

bool KnownFileList::isCancelledFileByID(const uint8* hash) const
{
    if (std::ranges::any_of(m_cancelledWhileLoading,
                            [hash](const auto& h) { return std::memcmp(h.data(), hash, h.size()) == 0; }))
        return true;
    return m_cancelled.contains(hash);
}

// ---------------------------------------------------------------------------
// loadKnownFiles
// ---------------------------------------------------------------------------

bool KnownFileList::readKnownFiles(const QString& configDir, Records& out)
{
    const QString filePath = configDir + QStringLiteral("/known.met");
    // a save of this run still queued (tests, a re-init)
    BackgroundFileWriter::instance().flush(filePath);
    BackgroundFileWriter::instance().flush(configDir + QStringLiteral("/known_ed3k.met"));

    // ed3k-only records apart; a damaged file costs a rehash of those only
    if (const QString ed3kPath = configDir + QStringLiteral("/known_ed3k.met");
        readKnownMet(ed3kPath, true, out) == MetRead::Damaged && QFileInfo(ed3kPath + QStringLiteral(".bak")).size() > 0)
        static_cast<void>(readKnownMet(ed3kPath + QStringLiteral(".bak"), true, out));

    const MetRead primary = readKnownMet(filePath, false, out);
    if (primary == MetRead::Ok)
        return true;

    // Missing, empty or damaged: the previous save is still there. A partial list must
    // not stand in for it, or the next save rotates the good copy away. Entries already
    // read stay; the .bak adds what they lack.
    const QString bakPath = filePath + QStringLiteral(".bak");
    if (QFileInfo(bakPath).size() > 0) {
        logWarning(QStringLiteral("known.met %1, reading known.met.bak")
                       .arg(primary == MetRead::Missing ? QStringLiteral("missing or empty")
                                                        : QStringLiteral("damaged")));
        if (readKnownMet(bakPath, false, out) == MetRead::Ok)
            return true;
    }
    return primary == MetRead::Missing; // no file at all is a first run
}

// ---------------------------------------------------------------------------
// .met readers (private)
// ---------------------------------------------------------------------------

KnownFileList::MetRead KnownFileList::readKnownMet(const QString& filePath, bool ed3kOnly, Records& out)
{
    if (QFileInfo(filePath).size() <= 0)
        return MetRead::Missing;

    try {
        SafeFile file(filePath, QIODevice::ReadOnly);

        uint8 version = file.readUInt8();
        if ((version != MET_HEADER && version != MET_HEADER_I64TAGS)
            || (ed3kOnly && (version != MET_HEADER_I64TAGS || file.readUInt8() != kEd3kOnlyMetVersion))) {
            logError(QStringLiteral("%1: unsupported version 0x%2")
                         .arg(argStr(QFileInfo(filePath).fileName()), argFmt(version, 2, 16, QChar(u'0'))));
            return MetRead::Damaged;
        }

        MetRead result = MetRead::Ok;
        uint32 count = file.readUInt32();
        for (uint32 i = 0; i < count; ++i) {
            // owned until listed: a truncated entry throws out of loadFromFile()
            auto owned = std::make_unique<KnownFile>();
            QByteArray root;
            if (ed3kOnly) {
                root.resize(32);
                if (file.read(root.data(), 32) != 32) {
                    result = MetRead::Damaged;
                    break;
                }
            }
            if (!owned->loadFromFile(file)) {
                // Read to its end, only the hashset is bad: this record alone is hashed
                // again (MFC KnownFileList.cpp:118). No name or size: out of step
                if (!owned->fileName().isEmpty() && static_cast<uint64>(owned->fileSize()) > 0) {
                    logWarning(QStringLiteral("known.met: bad part hashes, entry skipped: %1").arg(owned->fileName()));
                    continue;
                }
                logWarning(QStringLiteral("known.met: corrupt entry %1 of %2").arg(i).arg(count));
                result = MetRead::Damaged;
                break; // file cursor is at unknown position, can't continue
            }

            if (ed3kOnly)
                owned->setEd3kOnlyRoot(root);   // its file hash is the root's head
            out.push_back(std::move(owned));
        }
        return result;
    } catch (const std::exception& e) {
        logError(QStringLiteral("known.met load error: %1").arg(QString::fromUtf8(e.what())));
        return MetRead::Damaged;
    }
}

void KnownFileList::takeRecords(Records records)
{
    m_filesMap.reserve(m_filesMap.size() + records.size());
    for (auto& owned : records) {
        MD4Key key(owned->fileHash());
        if (m_filesMap.contains(key))
            continue;   // freed with records
        auto* kf = owned.release();
        if (kf->category() != 0 && !m_categoryRemaps.steps.isEmpty())
            kf->setCategory(static_cast<uint32>(m_categoryRemaps.apply(static_cast<int>(kf->category()))));
        m_filesMap[key] = kf;
        indexBySize(kf);
        totalTransferred += kf->statistic.allTimeTransferred();
        totalRequested += kf->statistic.allTimeRequests();
        totalAccepted += kf->statistic.allTimeAccepts();
    }
    if (!m_categoryRemaps.steps.isEmpty()) {
        m_categoryRemaps.steps.clear();
        markDirty();
    }
    logInfo(QStringLiteral("Loaded %1 known files").arg(m_filesMap.size()));
}

void KnownFileList::indexBySize(KnownFile* file)
{
    m_bySize.emplace(static_cast<uint64>(file->fileSize()), file);
}

void KnownFileList::unindexBySize(const KnownFile* file)
{
    const auto [first, last] = m_bySize.equal_range(static_cast<uint64>(file->fileSize()));
    for (auto it = first; it != last; ++it) {
        if (it->second == file) {
            m_bySize.erase(it);
            return;
        }
    }
    // Not under its size: it changed after the record was added. Find it the slow way
    // rather than leave a pointer behind.
    std::erase_if(m_bySize, [file](const auto& entry) { return entry.second == file; });
}

void KnownFileList::remapCategories(const QHash<uint32, uint32>& oldToNew,
                                    const std::function<bool(const KnownFile*)>& skip)
{
    if (m_loading)
        m_categoryRemaps.steps << oldToNew;
    bool any = false;
    for (const auto& [key, file] : m_filesMap) {
        if (file->category() == 0 || (skip && skip(file)))
            continue;
        const auto to = static_cast<uint32>(remapCategoryIndex(static_cast<int>(file->category()), oldToNew));
        if (to == file->category())
            continue;
        file->setCategory(to);
        any = true;
    }
    if (any)
        markDirty();
}

void KnownFileList::markDirty()
{
    if (m_dirtySince == 0)
        m_dirtySince = static_cast<uint32>(std::time(nullptr));
}

} // namespace eMule
