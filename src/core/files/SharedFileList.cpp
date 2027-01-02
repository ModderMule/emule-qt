#include "pch.h"
/// @file SharedFileList.cpp
/// @brief Shared file management — port of MFC CSharedFileList.

#include "files/SharedFileList.h"
#include "search/SeenFileIndex.h"
#include "app/AppContext.h"
#include "files/Collection.h"
#include "files/KnownFile.h"
#include "files/KnownFileList.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "kademlia/KadLog.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadFirewallTester.h"
#include "kademlia/KadPointerRoute.h"
#include "kademlia/KadPrefs.h"
#include "kademlia/KadSearch.h"
#include "kademlia/KadSearchManager.h"
#include "net/Packet.h"
#include "prefs/Preferences.h"
#include "protocol/Tag.h"
#include "server/Server.h"
#include "server/ServerConnect.h"
#include "utils/TimeUtils.h"
#include "utils/DiskLoadLimiter.h"
#include "files/PartFile.h"
#include "files/SharedDirWatcher.h"
#include "files/ShareDiskWorker.h"
#include "files/SharedFileUpgrade.h"
#include "transfer/DownloadQueue.h"
#include "transfer/UploadDiskIOThread.h"
#include "utils/FileDate.h"
#include "utils/PathUtils.h"
#include "utils/ShutdownFlag.h"
#include "utils/FolderList.h"
#include "utils/FolderMounts.h"
#include "utils/SharedDirState.h"
#include "utils/HashReads.h"
#include "utils/Log.h"
#include "utils/ArgStr.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QSaveFile>
#include <QTextStream>
#include <QThreadPool>

#include <thread>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

#include <map>
#include <numeric>
#include <optional>
#include <tuple>


namespace eMule {

namespace {

/// Lookup by view, no QString per file
struct DirHash {
    using is_transparent = void;
    size_t operator()(QStringView dir) const noexcept { return qHash(dir); }
};

} // namespace

/// Minimum spacing between two OP_OFFERFILES sends. MFC ED2KREPUBLISHTIME,
/// srchybrid/Opcodes.h:88 — one minute.
constexpr time_t kEd2kRepublishSecs = 60;

/// Client-side ceiling on files per OP_OFFERFILES packet. A server's advertised
/// GetSoftFiles() may lower this, never raise it (srchybrid/SharedFileList.cpp:832-834).
/// OFFERFILES v1 keeps it too (aMule docs/ED2K_EXTENSIONS.md): v1 changes the pace.
constexpr uint32 kMaxOfferedFiles = 200;

/// OFFERFILES v1: the fastest pace we publish at, whatever a server advertises, so at most
/// 400 files a second (aMule's rule).
constexpr uint64 kMinOfferV1IntervalMs = 500;

/// OFFERFILES v1: how long the first offer of a connection waits for the post-login
/// OP_SERVERIDENT that may carry the advertisement. ed2k-server and eNode-go send it with
/// the ID; Lugdunum only answers OP_GETSERVERLIST, so it costs those five seconds.
constexpr uint64 kOfferIdentWaitMs = 5000;


// ===========================================================================
// HashingThread
// ===========================================================================

HashingThread::HashingThread(QObject* parent)
    : QThread(parent)
{
}

void HashingThread::enqueue(Job job)
{
    QMutexLocker locker(&m_mutex);
    if (job.isRehash()) {
        // A part file waits in WaitingForHash until this ran: ahead of shared files.
        const auto firstShared = std::ranges::find_if(
            m_queue, [](const Job& j) { return !j.isRehash(); });
        m_queue.insert(firstShared, std::move(job));
    } else {
        m_queue.push_back(std::move(job));
    }
    m_condition.wakeOne();
}

void HashingThread::clearQueue()
{
    QMutexLocker locker(&m_mutex);
    std::erase_if(m_queue, [](const Job& j) { return !j.isRehash() && !j.fullRehash; });
}

void HashingThread::requestStop()
{
    m_cancel.store(true, std::memory_order_relaxed);
    QMutexLocker locker(&m_mutex);
    m_stopRequested = true;
    m_condition.wakeAll();
}

void HashingThread::runRehash(const Job& job)
{
    logInfo(QStringLiteral("Rehashing part file: %1").arg(job.rehashPartPath));

    const QByteArray partOk = PartFile::verifyPartData(
        job.rehashPartPath, job.rehashFileSize, job.rehashFileHash, job.rehashPartHashes,
        [this](uint32 /*done*/, uint32 /*count*/) {
            return !m_cancel.load(std::memory_order_relaxed);
        });

    // Stopped part-way: the verdict is incomplete, and the file is verified again
    // at the next start anyway.
    if (m_cancel.load(std::memory_order_relaxed))
        return;
    emit partFileRehashed(job.rehashFileHash, partOk, job.rehashToken);
}

QString HashingThread::currentPath() const
{
    QMutexLocker locker(&m_currentMutex);
    return m_currentPath;
}

void HashingThread::run()
{
    DiskLoadLimiter::lowerThisThread();
    while (true) {
        Job job;

        {
            QMutexLocker locker(&m_mutex);
            while (m_queue.empty() && !m_stopRequested)
                m_condition.wait(&m_mutex);

            if (m_stopRequested)
                return;

            job = std::move(m_queue.front());
            m_queue.pop_front();
        }

        // left behind in a read when the core stops; saving the AICH set is waited for
        const HashReads::Scope hashing;
        if (job.isRehash()) {
            runRehash(job);
            continue;
        }

        // MFC logs it at Info (IDS_HASHINGFILE); its own switch here, a big share
        // flooded the log (#139)
        logSharedVerbose([&]() -> QString {
            return QStringLiteral("Hashing file: \"%1\"")
                .arg(QDir::toNativeSeparators(QDir(job.directory).filePath(job.filename)));
        });

        auto* kf = new KnownFile();
        const KnownFile::FileStamp scanned{job.scannedSize, job.scannedMtime};
        bool changedSinceScan = false;
        const QString path = job.directory + u'/' + job.filename;
        {
            QMutexLocker current(&m_currentMutex);
            m_currentPath = path;
        }
        // new files only: one read for eD2K and ed3k (a full rehash keeps what ed3k has)
        std::unique_ptr<SideHash> side;
        if (m_side && !job.fullRehash)
            side = m_side->make(path, job.scannedSize, job.ed3kOnly);
        const auto progress = [this](uint64 bytes) { m_bytesRead.store(bytes, std::memory_order_relaxed); };
        const KnownFile::FileStamp* const stamp = job.scannedMtime != 0 ? &scanned : nullptr;
        bool ok = job.ed3kOnly
            ? kf->createFromFileEd3kOnly(job.directory, job.filename, progress, stamp, &changedSinceScan, &m_cancel, side.get())
            : kf->createFromFile(job.directory, job.filename, progress, stamp, &changedSinceScan, &m_cancel, side.get());

        // before the result is sent: the core then counts the whole file as done
        m_bytesRead.store(0, std::memory_order_relaxed);
        {
            QMutexLocker current(&m_currentMutex);
            m_currentPath.clear();
        }

        // Stopped mid-file: neither hashed nor failed, it is hashed at the next start
        if (m_cancel.load(std::memory_order_relaxed)) {
            delete kf;
            return;
        }

        if (job.fullRehash) {
            if (ok && !job.sharedDirectory.isEmpty())
                kf->setSharedDirectory(job.sharedDirectory);
            if (!ok) {
                delete kf;
                kf = nullptr;
                changedSinceScan = changedSinceScan
                                   || !QFileInfo::exists(job.directory + u'/' + job.filename);
            }
            emit fullRehashDone(kf, job.directory, job.filename, changedSinceScan);
        } else if (ok) {
            logDebug([&]() -> QString { return QStringLiteral("Hashed OK: %1/%2 (%3 bytes)")
                         .arg(argStr(job.directory), argStr(job.filename),
                              argStr(kf->fileSize())); });
            if (!job.sharedDirectory.isEmpty())
                kf->setSharedDirectory(job.sharedDirectory);
            // before hashingFinished: queued to the same thread, its result is there first
            if (side && !kf->hasNullHash()) {
                const QFileInfo fi(path);
                side->finish(QByteArray(reinterpret_cast<const char*>(kf->fileHash()), 16), path,
                             static_cast<quint64>(kf->fileSize()), fi.lastModified().toMSecsSinceEpoch());
            }
            emit hashingFinished(kf, job.generation);
        } else {
            delete kf;
            if (changedSinceScan)
                emit hashingDeferred(job.directory, job.filename, job.generation);
            else {
                const QFileInfo fi(job.directory + u'/' + job.filename);
                // still listed on a network share: more likely the mount than the file
                const bool present = fi.isFile();
                const bool volumeAway = present && SharedDirWatcher::isOnNetworkShare(job.directory);
                emit hashingFailed(job.directory, job.filename, job.generation,
                                   present ? fi.size() : -1,
                                   fi.lastModified().toSecsSinceEpoch(), volumeAway);
            }
        }
    }
}

// ===========================================================================
// SharedFileList
// ===========================================================================

SharedFileList::SharedFileList(KnownFileList* knownFiles, QObject* parent)
    : EntityMap<MD4Key, KnownFile>(parent)
    , m_knownFiles(knownFiles)
    , m_upgrade(std::make_unique<SharedFileUpgrade>(
          [this](const MD4Key& key) -> KnownFile* {
              KnownFile* file = getFileByID(key.data.data());
              return file && !file->isPartFile() ? file : nullptr;
          },
          [this] {
              if (m_knownFiles)
                  m_knownFiles->save();
          }))
{
    loadSharedFilesConfig();
}

SharedFileList::~SharedFileList()
{
    for (HashingThread* worker : m_hashWorkers)
        worker->requestStop();
    const QDeadlineTimer grace(HashReads::kLeaveMs);   // one for all
    for (HashingThread* worker : m_hashWorkers) {
        if (HashReads::leave(worker, grace))
            continue;
        logInfo(QStringLiteral("Hashing: not waiting for a read of %1, hashed at the next start")
                    .arg(QDir::toNativeSeparators(worker->currentPath())));
        worker->setParent(nullptr);   // never deleted
    }
    // An unfinished rehash pass changes nothing: the old records stay
    for (const auto& [item, fresh] : m_fullRehash.changed)
        delete fresh;
    saveHashFailures();
    saveDuplicates();
    saveKadPublishStore();
    // Note: files in m_map are owned by KnownFileList, not us
}

void SharedFileList::setKadPublishStorePath(const QString& path)
{
    m_publishStorePath = path;
    m_publishStore.load(path);
    m_publishStoreSavedAt = std::time(nullptr);
}

void SharedFileList::saveKadPublishStore()
{
    if (m_publishStorePath.isEmpty() || !m_publishStore.isDirty())
        return;
    static_cast<void>(m_publishStore.save(m_publishStorePath, std::time(nullptr)));
    m_publishStoreSavedAt = std::time(nullptr);
}

// ---------------------------------------------------------------------------
// reload — rescan shared directories
// ---------------------------------------------------------------------------

void SharedFileList::reload()
{
    rescan(QStringList{});   // also hands the watcher its roots
}

void SharedFileList::rescanDirectory(const QString& dir)
{
    if (!dir.isEmpty())
        rescan(QStringList{dir});
}

void SharedFileList::checkFolders()
{
    if (m_watcher)
        m_watcher->checkPresence();
}

void SharedFileList::rescanDirectories(const QStringList& dirs)
{
    if (!dirs.isEmpty())
        rescan(dirs);
}

void SharedFileList::rescanTrees(const QStringList& dirs)
{
    QStringList scope = dirs;
    const QStringList roots = shareRoots();
    for (const QString& dir : dirs) {
        const QString below = pathKey(dir) + u'/';
        for (const QString& root : roots)
            if (pathKey(root).startsWith(below) && !scope.contains(root))
                scope.append(root);
    }
    rescanDirectories(scope);
}

QStringList SharedFileList::watchRoots() const
{
    return watchRoots(shareRoots());
}

QStringList SharedFileList::watchRoots(const QStringList& shareRoots) const
{
    // Files shared one by one live in directories that are not shared; a change to
    // them is only seen if those directories are watched as well.
    QStringList roots = shareRoots;
    QSet<QString> seen;
    for (const QString& dir : roots)
        seen.insert(pathKey(dir));
    for (const QString& filePath : m_singleSharedFiles) {
        const QString dir = QFileInfo(filePath).absolutePath();
        if (seen.contains(pathKey(dir)))
            continue;
        seen.insert(pathKey(dir));
        roots.append(dir);
    }
    return roots;
}

void SharedFileList::setWatchingEnabled(bool enabled)
{
    if (enabled == (m_watcher != nullptr))
        return;
    if (!enabled) {
        delete m_watcher;
        m_watcher = nullptr;
        m_settleSecs = 0;
        m_prelisted.clear();
        return;
    }
    m_settleSecs = 5;
    m_watcher = new SharedDirWatcher(this);
    m_watcher->setLister(&SharedFileList::scanDirectory);
    m_watcher->setPollInterval(m_pollMinutes * 60 * 1000);
    connect(m_watcher, &SharedDirWatcher::directoryListed, this,
            [this](const QString& dir, const DirListing& listing) {
                m_prelisted.insert(pathKey(dir), {listing, QDateTime::currentMSecsSinceEpoch()});
            });
    connect(m_watcher, &SharedDirWatcher::directoriesChanged,
            this, &SharedFileList::rescanDirectories);
    connect(m_watcher, &SharedDirWatcher::overflow, this, &SharedFileList::reload);
    m_watcher->setRoots(watchRoots());
}

void SharedFileList::setPollMinutes(int minutes)
{
    m_pollMinutes = std::max(minutes, 0);
    if (m_watcher && m_watcher->pollInterval() != m_pollMinutes * 60 * 1000)
        m_watcher->setPollInterval(m_pollMinutes * 60 * 1000);
}

bool SharedFileList::treeWalkPending() const
{
    return m_diskWorker && m_diskWorker->busy(QStringLiteral("tree"));
}

bool SharedFileList::recursiveWalkPending() const
{
    return m_diskWorker && m_diskWorker->busy(QStringLiteral("recursive"));
}

bool SharedFileList::diskJobsPending() const
{
    return m_diskWorker && m_diskWorker->busy();
}

void SharedFileList::republishFile(KnownFile* file)
{
    republishFile(file, m_serverConnect ? m_serverConnect->currentServer() : nullptr);
}

void SharedFileList::republishFile(KnownFile* file, const Server* srv)
{
    // only servers that tell complete from partial files need the second offer
    if (file && srv && srv->supportsZlib()) {
        m_republishED2K = true;
        file->setPublishedED2K(false);
    }
}

// ---------------------------------------------------------------------------
// safeAddKFile — add a file to the shared list
// ---------------------------------------------------------------------------

bool SharedFileList::safeAddKFile(KnownFile* file)
{
    // EntityMap::addEntity takes the lock and runs keyFor -> isDuplicate -> insert
    // -> onEntityAdded under it, then releases. Everything below runs unlocked,
    // matching MFC, which drops its own lock at srchybrid/SharedFileList.cpp:699
    // before exactly this work: collection parsing (disk I/O), keywords, last-seen.
    if (hasWrongSize(file) || !addEntity(file))
        return false;

    detectCollection(file);
    addKeywords(file);
    file->setLastSeen(std::time(nullptr));

    // Every new entry wakes the server publisher, as aMule's AddFile. MFC's bOnlyAdd did
    // not: a known file shared again waited for some other file to arm it.
    m_republishED2K = true;

    // What we share ourselves is a file we have seen, under the name we give it.
    if (SeenFileIndex* seen = theApp.seenFileIndex; seen && !file->isPartFile()) {
        seen->note(file->fileHash(), file->fileName(), static_cast<uint64>(file->fileSize()),
                   QDateTime::currentSecsSinceEpoch());
    }

    // Shared by an older build: its turn comes in the background (a file that just
    // finished hashing is already up to date).
    if (!file->isPartFile())
        m_upgrade->add(*file);

    emit fileAdded(file);
    return true;
}

// ---------------------------------------------------------------------------
// removeFile
// ---------------------------------------------------------------------------

bool SharedFileList::isFilePtrInList(const KnownFile* file) const
{
    return file && getFileByID(file->fileHash()) == file;
}

bool SharedFileList::removeFile(KnownFile* file)
{
    // EntityMap::removeEntity: erase by keyFor -> onEntityRemoved (under lock).
    if (!removeEntity(file))
        return false;

    removeKeywords(file);
    emit fileRemoved(file);
    return true;
}

// ---------------------------------------------------------------------------
// EntityMap hooks
// ---------------------------------------------------------------------------

MD4Key SharedFileList::keyFor(KnownFile* file) const
{
    return MD4Key(file->fileHash());
}

bool SharedFileList::isDuplicate(const MD4Key& key, KnownFile* file) const
{
    // Deliberately does NOT consult m_unsharedFiles. That set records what we used
    // to share so isUnsharedFile() can answer a peer; it is not a re-add gate, and
    // MFC's AddFile clears it on every successful add (srchybrid/SharedFileList.cpp:695).
    // What actually keeps an unshared file out is shouldBeShared(), applied by the
    // directory scan.
    if (m_map.contains(key)) {
        logDebug([&]() -> QString { return QStringLiteral("Duplicate hash: \"%1\" has same MD4 as existing \"%2\" — skipped")
                     .arg(file->fileName(), m_map.at(key)->fileName()); });
        return true;
    }
    return false;
}

// Both hooks run with the base's m_mutex held (EntityMap.h), so they carry only the
// m_unsharedFiles bookkeeping — which is guarded by that same lock. Collection
// parsing, keywords, last-seen and the signals live in safeAddKFile()/removeFile(),
// where the lock is no longer held.

void SharedFileList::onEntityAdded(KnownFile* file)
{
    // We share it again, so we no longer "used to" — MFC AddFile:695.
    m_unsharedFiles.erase(keyFor(file));
    indexDirectoryLocked(file);

    // A new file has a verdict nobody has asked for yet.
    m_containerSweepIdle = false;
    // ... and may be due for publishing
    m_srcProbeRestUntil = 0;
    m_notesProbeRestUntil = 0;
    m_keyProbeRestUntil = 0;
}

void SharedFileList::onEntityRemoved(KnownFile* file)
{
    // Remember the hash so isUnsharedFile() can tell a requesting peer we know this
    // file but are not offering it (MFC RemoveFile:776 -> BaseClient.cpp:2540).
    m_unsharedFiles.insert(keyFor(file));
    unindexDirectoryLocked(keyFor(file));
}

void SharedFileList::indexDirectoryLocked(KnownFile* file)
{
    const MD4Key key = keyFor(file);
    unindexDirectoryLocked(key);
    const QString& dir = file->sharedDirectory();
    if (dir.isEmpty())
        return;
    const auto it = m_byDirectory.try_emplace(dir).first;
    it->second.insert(key);
    // one string per folder, not per file (a part file's path is read on workers too)
    if (!file->isPartFile() && file->path() == it->first)
        file->setPath(it->first);
    m_directoryOf[key] = it->first;
}

void SharedFileList::unindexDirectoryLocked(const MD4Key& key)
{
    const auto it = m_directoryOf.find(key);
    if (it == m_directoryOf.end())
        return;
    if (const auto dirIt = m_byDirectory.find(it->second); dirIt != m_byDirectory.end()) {
        dirIt->second.erase(key);
        if (dirIt->second.empty())
            m_byDirectory.erase(dirIt);
    }
    m_directoryOf.erase(it);
}

std::vector<QString> SharedFileList::sharedDirectories() const
{
    QMutexLocker locker(&m_mutex);
    std::vector<QString> dirs;
    dirs.reserve(m_byDirectory.size());
    for (const auto& [dir, files] : m_byDirectory)
        dirs.push_back(dir);
    return dirs;
}

std::size_t SharedFileList::memoryBytes() const
{
    return m_memory.get([this] { return HeapEstimate::total(memoryParts()); });
}

HeapEstimate::Parts SharedFileList::memoryParts() const
{
    using namespace HeapEstimate;
    std::size_t paths = table(m_singleSharedFiles) + table(m_singleExcludedFiles);
    for (const auto* list : {&m_singleSharedFiles, &m_singleExcludedFiles})
        for (const QString& path : *list)
            paths += of(path);
    Parts out{{"paths", std::size_t(m_singleSharedFiles.size() + m_singleExcludedFiles.size()), paths},
              {"stats", std::size_t(m_singleStats.size()), table(m_singleStats)},
              {"keywords", std::size_t(m_keywords.keywordCount()), m_keywords.memoryBytes()}};
    QMutexLocker locker(&m_mutex);
    // each file is in its folder's set and in m_directoryOf
    std::size_t dirs = m_directoryOf.size() * (2 * (kHeapNode + sizeof(MD4Key)) + sizeof(QString));
    for (const auto& [dir, files] : m_byDirectory)
        dirs += kHeapNode + sizeof(dir) + sizeof(files) + of(dir);
    out.push_back({"folders", m_byDirectory.size(), dirs});
    out.push_back({"unshared", m_unsharedFiles.size(), m_unsharedFiles.size() * (kHeapNode + sizeof(MD4Key))});
    return out;
}

std::vector<KnownFile*> SharedFileList::filesInDirectory(const QString& dir) const
{
    QMutexLocker locker(&m_mutex);
    std::vector<KnownFile*> files;
    const auto collect = [&](const std::unordered_set<MD4Key>& keys) {
        for (const MD4Key& key : keys)
            if (const auto fileIt = m_map.find(key); fileIt != m_map.end())
                files.push_back(fileIt->second);
    };
    if (const auto it = m_byDirectory.find(dir); it != m_byDirectory.end()) {
        collect(it->second);
        return files;
    }
    // another spelling of the same path (MFC EqualPaths)
    const QString wanted = pathKey(dir);
    for (const auto& [stored, keys] : m_byDirectory)
        if (pathKey(stored) == wanted)
            collect(keys);
    return files;
}

std::vector<QString> SharedFileList::browseDirectoryNames()
{
    resetPseudoDirNames();   // purge stale names
    // once per request: a large share has thousands of dirs (issue #40)
    const ShareRules rules = shareRules();
    std::vector<QString> names;
    const auto add = [&](const QStringList& dirs) {
        for (const QString& dir : dirs) {
            if (dir.isEmpty())
                continue;
            if (const QString name = pseudoDirName(rules, dir); !name.isEmpty())
                names.push_back(name);
        }
    };
    add(thePrefs.sharedDirs());
    add(thePrefs.allIncomingDirs());
    add(shareRoots(rules));   // the share trees' subfolders; those named above are skipped
    return names;
}

QString SharedFileList::pseudoDirName(const QString& dir)
{
    return pseudoDirName(shareRules(), dir);
}

QString SharedFileList::dirNameByPseudo(const QString& pseudoName) const
{
    return m_pseudoDirNames.value(pseudoName);
}

std::vector<KnownFile*> SharedFileList::singleSharedFilesForBrowse() const
{
    const ShareRules rules = shareRules();
    std::vector<KnownFile*> files;
    QMutexLocker locker(&m_mutex);
    for (const auto& [key, file] : m_map) {
        // part files are listed as "!Incomplete Files"
        if (!file->isPartFile() && !shouldBeShared(rules, file->sharedDirectory(), {}, false))
            files.push_back(file);
    }
    return files;
}

void SharedFileList::refreshDirectoryOf(KnownFile* file)
{
    if (!file)
        return;
    QMutexLocker locker(&m_mutex);
    const auto it = m_map.find(keyFor(file));
    if (it != m_map.end() && it->second == file)
        indexDirectoryLocked(file);
}

// ---------------------------------------------------------------------------
// process — periodic tick
// ---------------------------------------------------------------------------

void SharedFileList::process()
{
    publish();

    // ED2K server publishing runs from processServerPublish(), on the 100 ms tick.

    warmContainerChecks();
    stepMetaDataRebuild();
    m_upgrade->step();
    stepDeferredScans();

    if (m_publishStore.isDirty()
        && std::time(nullptr) >= m_publishStoreSavedAt + kKadPublishResaveSecs)
        saveKadPublishStore();

    if (const time_t now = std::time(nullptr); now >= m_hashFailuresCheckedAt + 60) {
        m_hashFailuresCheckedAt = now;
        saveHashFailures();
        saveDuplicates();
    }
}

// ---------------------------------------------------------------------------
// Lookup
// ---------------------------------------------------------------------------

KnownFile* SharedFileList::getFileByID(const uint8* hash) const
{
    return findByKey(MD4Key(hash));
}

bool SharedFileList::isUnsharedFile(const uint8* hash) const
{
    QMutexLocker locker(&m_mutex);
    return m_unsharedFiles.contains(MD4Key(hash));
}

int SharedFileList::getCount() const
{
    return count();
}

uint64 SharedFileList::getDataSize(uint64& largestOut) const
{
    QMutexLocker locker(&m_mutex);
    uint64 total = 0;
    largestOut = 0;
    for (const auto& [key, file] : m_map) {
        auto sz = static_cast<uint64>(file->fileSize());
        total += sz;
        if (sz > largestOut)
            largestOut = sz;
    }
    return total;
}

// ---------------------------------------------------------------------------
// Share membership — MFC CSharedFileList::ShouldBeShared and friends
// ---------------------------------------------------------------------------

QString SharedFileList::pathKey(const QString& path)
{
    return path.isEmpty() ? QString() : QDir::cleanPath(path).toCaseFolded();
}

SharedFileList::ShareRules SharedFileList::shareRules() const
{
    ShareRules rules;
    rules.configDir = pathKey(QDir(thePrefs.configDir()).absolutePath());
    const QStringList incoming = thePrefs.allIncomingDirs();
    for (const QString& dir : incoming)
        if (!dir.isEmpty() && pathKey(dir) != rules.configDir)
            rules.incomingDirs.insert(pathKey(dir));
    for (const QString& dir : thePrefs.sharedDirs())
        if (!dir.isEmpty() && pathKey(dir) != rules.configDir)
            rules.sharedDirs.insert(pathKey(dir));
    if (const QString root = thePrefs.usenetTempDir(); !root.isEmpty())
        rules.usenetTempRoot = pathKey(QDir(root).absolutePath());

    // #124: downloads land in subfolders (torrents, Usenet jobs, hoster packages).
    // Incoming dirs only: a separate BT download dir or a shared dir stays flat (#131)
    // Always on, no setting (#163): finished torrents/other networks' files need it; browsing stays gated by viewSharedFilesAccess
    for (const QString& dir : incoming) {
        if (dir.isEmpty())
            continue;
        const QString clean = QDir::cleanPath(QDir(dir).absolutePath());
        if (pathKey(clean) != rules.configDir && !rules.treeRootKeys.contains(pathKey(clean))) {
            rules.treeRoots.append(clean);
            rules.treeRootKeys.append(pathKey(clean));
        }
    }
    // the app's own folders stay out, wherever they sit
    QStringList own = thePrefs.tempDirs();
    own << thePrefs.configDir() << thePrefs.usenetWatchDir() << thePrefs.btWatchDir();
    for (const QString& dir : own)
        if (!dir.isEmpty())
            rules.treeExcluded.append(pathKey(QDir(dir).absolutePath()));
    return rules;
}

bool SharedFileList::inShareTree(const ShareRules& rules, const QString& dirKey)
{
    if (dirKey.isEmpty())
        return false;
    const auto atOrBelow = [&dirKey](const QString& root) {
        return dirKey == root || dirKey.startsWith(root + u'/');
    };
    const auto root = std::ranges::find_if(rules.treeRootKeys, atOrBelow);
    if (root == rules.treeRootKeys.end())
        return false;
    // only a folder below the root counts: with --config incoming sits in the config dir
    if (std::ranges::any_of(rules.treeExcluded, [&](const QString& ex) {
            return ex.startsWith(*root + u'/') && atOrBelow(ex);
        }))
        return false;
    // hidden folders are not walked (shareRoots), so not shared either
    return !QStringView(dirKey).mid(root->size()).contains(u"/.");
}

void SharedFileList::setStillWriting(std::function<bool(const QString&)> check)
{
    m_stillWriting = std::move(check);
    dropNeverShared();
}

bool SharedFileList::isNeverShared(const QString& filePath) const
{
    return (m_neverShared && m_neverShared(filePath)) || (m_stillWriting && m_stillWriting(filePath));
}

void SharedFileList::setNeverShared(std::function<bool(const QString&)> check)
{
    m_neverShared = std::move(check);
    dropNeverShared();
}

void SharedFileList::dropNeverShared()
{
    if (!m_neverShared && !m_stillWriting)
        return;
    std::vector<KnownFile*> drop;
    forEach([&](KnownFile* file) {
        if (file && !file->isPartFile() && !file->filePath().isEmpty() && isNeverShared(file->filePath()))
            drop.push_back(file);
    });
    for (KnownFile* file : drop)
        removeFile(file);

    QMutexLocker hashLocker(&m_hashMutex);
    dropBlockedFromHashQueue();
}

bool SharedFileList::shouldBeShared(const QString& dirPath, const QString& filePath,
                                    bool mustBeShared) const
{
    return shouldBeShared(shareRules(), dirPath, filePath, mustBeShared);
}

bool SharedFileList::shouldBeShared(const ShareRules& rules, const QString& dirPath,
                                    const QString& filePath, bool mustBeShared) const
{
    // Usenet scratch is never shared, and this test comes FIRST — ahead of the
    // incoming-directory rule below, which returns true unconditionally. A user
    // whose temp directory sits inside incoming would otherwise advertise every
    // half-written article on ED2K and Kad.
    if (!rules.usenetTempRoot.isEmpty()) {
        const QString& asked = filePath.isEmpty() ? dirPath : filePath;
        const QString key = asked.isEmpty() ? QString()
                                            : pathKey(QFileInfo(asked).absoluteFilePath());
        // a separator after the root, so a sibling "Usenet Archive" does not match
        if (key == rules.usenetTempRoot || key.startsWith(rules.usenetTempRoot + QLatin1Char('/')))
            return false;
    }
    // ed3k: an opened plain copy of a sealed set member is never shared (setNeverShared);
    // nor a file BT is still writing (setStillWriting)
    if (!filePath.isEmpty() && isNeverShared(filePath))
        return false;

    const QString dirKey = pathKey(dirPath);
    if (!rules.configDir.isEmpty()
        && (dirKey == rules.configDir || (dirKey.startsWith(rules.configDir + u'/') && std::ranges::any_of(appSecretFolders(), [&](const QString& sub) {
               const QString key = pathKey(QDir(rules.configDir).filePath(sub));
               return dirKey == key || dirKey.startsWith(key + u'/');
           }))))
        return false;   // keys, tokens and passwords, before every other rule

    // The incoming directory is always shared and can never be unshared, and so
    // is every category that has an incoming directory of its own — those are
    // where completed downloads land, and a download you cannot be asked for is
    // not a download you shared. MFC makes both checks here, walking its
    // category array down to index 1 (srchybrid/SharedFileList.cpp:1390-1396);
    // allIncomingDirs() folds index 0 into the global dir for us.
    if (rules.incomingDirs.contains(dirKey))
        return true;

    if (mustBeShared)
        return false;

    if (!filePath.isEmpty()) {
        const PathId fileKey = PathId::of(pathKey(filePath));
        if (m_singleExcludedFiles.contains(fileKey))
            return false;
        if (m_singleSharedFiles.contains(fileKey))
            return true;
    }

    // a subfolder of incoming / the BT dir (#124); unlike incoming itself a file there
    // can be unshared, so after the single-file rules
    return rules.sharedDirs.contains(dirKey) || inShareTree(rules, dirKey);
}

bool SharedFileList::excludeFile(const QString& filePath)
{
    if (filePath.isEmpty())
        return false;

    const QString dirPath = QFileInfo(filePath).absolutePath();

    // First drop it from the explicitly-shared list, if that is why it was shared.
    const QString fileKey = pathKey(filePath);
    const PathId fileId = PathId::of(fileKey);
    const bool wasSingleShared = m_singleSharedFiles.remove(fileId);
    if (wasSingleShared && m_watcher)
        m_watcher->setRoots(watchRoots());

    if (!wasSingleShared && !shouldBeShared(dirPath, filePath, false))
        return false;   // we do not actually share it — nothing to exclude

    if (shouldBeShared(dirPath, filePath, /*mustBeShared=*/true)) {
        logWarning(QStringLiteral("Cannot unshare \"%1\": it is in the incoming directory")
                       .arg(filePath));
        return false;
    }

    m_singleExcludedFiles.insert(fileId, filePath);

    // Still waiting for a hash: no worker time. On a worker it finishes and is
    // dropped by onHashingFinished's shouldBeShared check
    {
        QMutexLocker hashLocker(&m_hashMutex);
        for (auto& [worker, queue] : m_waitingForHash) {
            std::erase_if(queue, [&, &tally = m_hashTally[worker]](const UnknownFileEntry& e) {
                if (e.key != fileKey)
                    return false;
                tally.waiting -= hashWork(e.size);
                return true;
            });
        }
    }

    // It need not be in the map — it may still be hashing, or not loaded yet.
    KnownFile* shared = nullptr;
    forEach([&](KnownFile* f) {
        if (!shared && pathKey(f->filePath()) == fileKey)
            shared = f;
    });
    if (shared)
        removeFile(shared);

    saveSharedFilesConfig();
    return true;
}

bool SharedFileList::addFileInSharedLocation(const QString& filePath)
{
    if (filePath.isEmpty())
        return false;

    const QString dirPath = QFileInfo(filePath).absolutePath();

    // shouldBeShared() already refuses the Usenet scratch tree ahead of the
    // incoming-directory rule, so this one test covers both questions: is this
    // location shared, and is it a place we must never publish from.
    if (!shouldBeShared(dirPath, filePath, false))
        return false;

    checkAndAddSingleFile(filePath);
    return true;
}

bool SharedFileList::shareCompletedFile(const QString& filePath)
{
    return shareCompletedFiles({filePath}).isEmpty();
}

QStringList SharedFileList::shareCompletedFiles(const QStringList& filePaths)
{
    QStringList singles;
    for (const QString& f : filePaths)
        if (!addFileInSharedLocation(f))
            singles.append(f);
    return singles.isEmpty() ? QStringList{} : addSingleSharedFiles(singles);
}

bool SharedFileList::addSingleSharedFile(const QString& filePath)
{
    return addSingleSharedFiles({filePath}).isEmpty();
}

QStringList SharedFileList::addSingleSharedFiles(const QStringList& filePaths)
{
    QStringList refused;
    QStringList accepted;
    for (const QString& filePath : filePaths) {
        if (filePath.isEmpty()) {
            refused.append(filePath);
            continue;
        }

        const QString dirPath = QFileInfo(filePath).absolutePath();
        // the file's own folder too: it may be a link into the config folder
        if (!thePrefs.isShareableDirectory(dirPath) || holdsAppSecrets(thePrefs.configDir(), dirPath)
            || holdsAppSecrets(thePrefs.configDir(), QFileInfo(filePath).canonicalPath())) {
            logWarning(QStringLiteral("Cannot share \"%1\": its directory is not shareable")
                           .arg(filePath));
            refused.append(filePath);
            continue;
        }

        // shouldBeShared() would refuse this anyway, but silently: the entry would go
        // into m_singleSharedFiles, persist to sharedfiles.dat, and never share
        // anything. Refuse here so the caller — and the log — get a straight answer.
        if (thePrefs.isUsenetTempPath(filePath)) {
            logWarning(QStringLiteral("Cannot share \"%1\": Usenet downloads are shared "
                                      "when they complete, not while in progress")
                           .arg(filePath));
            refused.append(filePath);
            continue;
        }

        // Un-excluding is enough when the directory already covers it.
        const PathId fileKey = PathId::of(pathKey(filePath));
        const bool wasExcluded = m_singleExcludedFiles.remove(fileKey);

        if (!wasExcluded && !shouldBeShared(dirPath, filePath, false))
            m_singleSharedFiles.insert(fileKey, filePath);   // the directory is not shared, so it needs its own entry
        accepted.append(filePath);
    }
    if (accepted.isEmpty())
        return refused;

    if (m_watcher)
        m_watcher->setRoots(watchRoots());
    for (const QString& filePath : std::as_const(accepted))
        checkAndAddSingleFile(filePath);
    saveSharedFilesConfig();
    return refused;
}

bool SharedFileList::containsSingleSharedFiles(const QString& dirPath) const
{
    const QString dirKey = pathKey(dirPath);
    for (const QString& p : m_singleSharedFiles)
        if (pathKey(QFileInfo(p).absolutePath()) == dirKey)
            return true;
    return false;
}

QStringList SharedFileList::singleSharedDirs() const
{
    QStringList dirs;
    QSet<QString> seen;
    for (const QString& p : m_singleSharedFiles) {
        const QString dir = QFileInfo(p).absolutePath();
        if (const QString key = pathKey(dir); !seen.contains(key)) {
            seen.insert(key);
            dirs.append(dir);
        }
    }
    return dirs;
}

// ---------------------------------------------------------------------------
// sharedfiles.dat — MFC's own format, so a config directory round-trips with eMule:
// UTF-16LE with a BOM, CRLF lines, a '-' prefix marking an excluded path.
// srchybrid/SharedFileList.cpp:1578-1600.
// ---------------------------------------------------------------------------

QString SharedFileList::sharedFilesConfigPath() const
{
    return QDir(thePrefs.configDir()).filePath(QStringLiteral("sharedfiles.dat"));
}

void SharedFileList::loadSharedFilesConfig()
{
    m_singleSharedFiles.clear();
    m_singleExcludedFiles.clear();

    QFile file(sharedFilesConfigPath());
    if (!file.open(QIODevice::ReadOnly))
        return;   // absent on a fresh install; not an error

    QTextStream in(&file);
    in.setEncoding(QStringConverter::Utf16LE);
    while (!in.atEnd()) {
        QString line = in.readLine().trimmed();
        // A BOM read as text arrives as U+FEFF on the first line.
        if (line.startsWith(QChar(0xFEFF)))
            line.remove(0, 1);
        if (line.isEmpty())
            continue;
        line.squeeze();   // read with room to grow, and kept (the known file shares it)
        if (line.startsWith(QLatin1Char('-')))
            m_singleExcludedFiles.insert(PathId::of(pathKey(line.mid(1))), line.mid(1));
        else
            m_singleSharedFiles.insert(PathId::of(pathKey(line)), line);
    }

    logDebug([&]() -> QString { return QStringLiteral("sharedfiles.dat: %1 shared, %2 excluded")
                 .arg(argStr(m_singleSharedFiles.size()),
                      argStr(m_singleExcludedFiles.size())); });
}

void SharedFileList::saveSharedFilesConfig() const
{
    const QString path = sharedFilesConfigPath();
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        logError(QStringLiteral("Failed to save %1").arg(path));
        return;
    }

    QTextStream out(&file);
    out.setEncoding(QStringConverter::Utf16LE);
    out.setGenerateByteOrderMark(true);
    for (const QString& p : m_singleSharedFiles)
        out << p << QStringLiteral("\r\n");
    for (const QString& p : m_singleExcludedFiles)
        out << QLatin1Char('-') << p << QStringLiteral("\r\n");
}

// sharedfiles_missing.dat: UTF-8, one "<epoch s>\t<path>" line per sharedfiles.dat
// entry whose file was missing at the last cleanup. Present files have no line.
void SharedFileList::purgeUnseenEntries(time_t cutoff, QHash<PathId, time_t> recordSeen)
{
    const QString storePath = QDir(thePrefs.configDir()).filePath(QStringLiteral("sharedfiles_missing.dat"));
    // own lane: a stats request on "singles" would replace it
    diskWorker()->run(QStringLiteral("purge-singles"),
        [this, cutoff, storePath, recordSeen = std::move(recordSeen),
         shared = m_singleSharedFiles, excluded = m_singleExcludedFiles]() -> ShareDiskApply {
            QHash<PathId, time_t> missingSince;
            if (QFile in(storePath); in.open(QIODevice::ReadOnly | QIODevice::Text)) {
                while (!in.atEnd()) {
                    const QString line = QString::fromUtf8(in.readLine()).trimmed();
                    const qsizetype tab = line.indexOf(QLatin1Char('\t'));
                    if (tab > 0)
                        missingSince.insert(PathId::of(pathKey(line.mid(tab + 1))), line.left(tab).toLongLong());
                }
            }

            const time_t now = std::time(nullptr);
            QHash<QString, time_t> stillMissing;
            QSet<PathId> dropShared, dropExcluded;
            const auto check = [&](const QHash<PathId, QString>& entries, bool isShared,
                                   QSet<PathId>& drop) {
                for (auto it = entries.cbegin(); it != entries.cend(); ++it) {
                    if (QFileInfo::exists(it.value()))
                        continue;
                    time_t since = missingSince.value(it.key(), 0);
                    if (since == 0) {
                        // an exclusion's record is not stamped while excluded: own clock
                        const time_t seen = isShared ? recordSeen.value(it.key(), 0) : 0;
                        since = seen > 0 ? seen : now;
                    }
                    if (since < cutoff)
                        drop.insert(it.key());
                    else
                        stillMissing.insert(it.value(), since);
                }
            };
            check(shared, true, dropShared);
            check(excluded, false, dropExcluded);

            if (stillMissing.isEmpty()) {
                QFile::remove(storePath);
            } else {
                QSaveFile out(storePath);
                if (out.open(QIODevice::WriteOnly | QIODevice::Text)) {
                    for (auto it = stillMissing.cbegin(); it != stillMissing.cend(); ++it)
                        out.write(QStringLiteral("%1\t%2\n").arg(argStr(static_cast<qint64>(it.value())), it.key()).toUtf8());
                    if (!out.commit())
                        logWarning(QStringLiteral("Failed to save %1").arg(storePath));
                }
            }

            return [this, dropShared = std::move(dropShared), dropExcluded = std::move(dropExcluded)] {
                qsizetype removed = 0;
                for (const PathId key : dropShared)
                    removed += m_singleSharedFiles.remove(key);
                for (const PathId key : dropExcluded)
                    removed += m_singleExcludedFiles.remove(key);
                if (removed == 0)
                    return;
                m_singleStats.removeIf([&](const auto& it) { return !m_singleSharedFiles.contains(it.key()); });
                if (m_watcher)
                    m_watcher->setRoots(watchRoots());
                saveSharedFilesConfig();
                logInfo(QStringLiteral("sharedfiles.dat: removed %1 entries not seen for %2 days")
                            .arg(argStr(removed), argStr(thePrefs.staleRecordDays())));
            };
        });
}

// ---------------------------------------------------------------------------
// Keywords
// ---------------------------------------------------------------------------

void SharedFileList::addKeywords(KnownFile* file)
{
    if (file && file->isEd3kOnly())
        return;   // no eD2K hash for Kad
    m_keywords.addKeywords(file);
}

void SharedFileList::removeKeywords(KnownFile* file)
{
    m_keywords.removeKeywords(file);
}

// ---------------------------------------------------------------------------
// Server / Kad publishing
// ---------------------------------------------------------------------------

/// Map internal priority to a sortable integer (higher = published first).

std::vector<KnownFile*> SharedFileList::takeFilesToOffer(const Server* srv)
{
    // A server that cannot index files over ~4 GB must not be offered them, or the
    // whole entry is wasted (srchybrid/SharedFileList.cpp:817).
    const bool serverTakesLargeFiles = srv && srv->supportsLargeFilesTCP();

    std::vector<KnownFile*> sortedFiles;

    // Selecting and marking happen under one lock, so a concurrent reload() cannot
    // free a file between reading the map and marking it published.
    QMutexLocker locker(&m_mutex);
    if (m_map.empty())
        return sortedFiles;

    for (auto& [key, file] : m_map) {
        if (file->publishedED2K() || file->isEd3kOnly())
            continue;
        if (file->isLargeFile() && !serverTakesLargeFiles)
            continue;
        sortedFiles.push_back(file);
    }

    std::sort(sortedFiles.begin(), sortedFiles.end(),
              [](const KnownFile* a, const KnownFile* b) {
                  return realPriority(a->upPriority()) > realPriority(b->upPriority());
              });

    const auto hashKey = [](const KnownFile* f) {
        return QByteArray(reinterpret_cast<const char*>(f->fileHash()), 16);
    };

    const std::optional<Server::OfferFilesV1> v1 = srv ? srv->offerFilesV1() : std::nullopt;
    if (!v1) {
        // The server's own soft limit, clamped: 0 means "unknown", and anything above our
        // own ceiling is ignored (srchybrid/SharedFileList.cpp:832-834).
        uint32 limit = srv ? srv->softFiles() : 0;
        if (limit == 0 || limit > kMaxOfferedFiles)
            limit = kMaxOfferedFiles;
        m_lastOfferFull = sortedFiles.size() > limit;
        if (m_lastOfferFull)
            sortedFiles.resize(limit);
    } else {
        // OFFERFILES v1 (aMule docs/ED2K_EXTENSIONS.md). Limits from later UDP status
        // replies may tighten the snapshot, never widen it.
        uint32 soft = v1->softFiles;
        uint32 hard = v1->hardFiles;
        if (srv->softFiles() > 0)
            soft = std::min(soft, srv->softFiles());
        if (srv->hardFiles() > 0)
            hard = std::min(hard, srv->hardFiles());
        // Every packet stays at the batch, strictly below the hard limit, and at our cap.
        const uint32 limit = std::min({v1->batchMax, hard > 0 ? hard - 1 : 0u, kMaxOfferedFiles});
        // Only a file not yet offered on this connection uses the soft budget; a re-offer
        // (after a rename or a completion) takes a packet slot but no budget.
        const auto offered = static_cast<uint32>(m_offeredThisConn.size());
        uint32 budget = soft > offered ? soft - offered : 0;
        m_lastOfferFull = false;
        std::vector<KnownFile*> picked;
        picked.reserve(std::min<size_t>(sortedFiles.size(), limit));
        for (KnownFile* file : sortedFiles) {
            if (picked.size() >= limit) {
                m_lastOfferFull = true;
                break;
            }
            if (!m_offeredThisConn.contains(hashKey(file))) {
                if (budget == 0)
                    continue;
                --budget;
            }
            picked.push_back(file);
        }
        sortedFiles = std::move(picked);
    }

    for (KnownFile* file : sortedFiles) {
        file->setPublishedED2K(true);
        m_offeredThisConn.insert(hashKey(file));
    }

    return sortedFiles;
}

void SharedFileList::sendListToServer()
{
    if (!m_serverConnect || !m_serverConnect->isConnected())
        return;

    Server* srv = m_serverConnect->currentServer();
    std::vector<KnownFile*> sortedFiles = takeFilesToOffer(srv);

    if (sortedFiles.empty()) {
        // Nothing left to offer — stop re-entering until something changes.
        m_republishED2K = false;
        // One line per offer round; an OFFERFILES v1 server takes it in many small packets
        if (m_offerRoundPackets > 0)
            logDebug([&]() -> QString { return QStringLiteral("Offered %1 shared files to the server in %2 packet(s)")
                         .arg(argStr(m_offerRoundFiles), argStr(m_offerRoundPackets)); });
        m_offerRoundFiles = 0;
        m_offerRoundPackets = 0;
        return;
    }

    const bool newServer = srv && srv->supportsZlib(); // compression flag as "newer server" indicator
    const bool useNewTags = srv && srv->supportsNewTags();
    const bool useUTF8 = srv && srv->supportsUnicode();
    const auto utfMode = useUTF8 ? UTF8Mode::Raw : UTF8Mode::None;

    SafeMemFile files;
    files.writeUInt32(static_cast<uint32>(sortedFiles.size()));

    for (KnownFile* file : sortedFiles) {
        // 16-byte MD4 hash
        files.writeHash16(file->fileHash());

        // Client ID + port — newer servers use magic values for file status
        uint32 clientID = 0;
        uint16 clientPort = 0;
        if (newServer) {
            if (file->isPartFile()) {
                clientID = 0xFCFCFCFC;
                clientPort = 0xFCFC;
            } else {
                clientID = 0xFBFBFBFB;
                clientPort = 0xFBFB;
            }
        }
        files.writeUInt32(clientID);
        files.writeUInt16(clientPort);

        const std::vector<Tag> tags = offeredTags(*file, srv);

        files.writeUInt32(static_cast<uint32>(tags.size()));
        for (const auto& tag : tags) {
            if (useNewTags)
                tag.writeNewEd2kTag(files, utfMode);
            else
                tag.writeTagToFile(files, utfMode);
        }
    }

    auto packet = std::make_unique<Packet>(files, OP_EDONKEYPROT, OP_OFFERFILES);
    if (srv && srv->supportsZlib())
        packet->packPacket();

    m_serverConnect->sendPacket(std::move(packet));
    m_largestOfferThisConn = std::max(m_largestOfferThisConn, static_cast<uint32>(sortedFiles.size()));
    m_lastOfferSentMs = getTickCount();
    m_offerRoundFiles += static_cast<uint32>(sortedFiles.size());
    ++m_offerRoundPackets;
    // the round's total is logged when it ends (above), not one line per packet
}

void SharedFileList::processServerPublish()
{
    if (!m_serverConnect || !m_serverConnect->isConnected())
        return;
    const Server* srv = m_serverConnect->currentServer();
    const uint64 now = getTickCount();

    // A late OFFERFILES v1 advertisement still binds the connection. A packet sent before
    // it that was larger than the batch was skipped by the server: offer this
    // connection's files again, within the new limits.
    if (srv && srv->offerFilesV1() && !m_offerV1Applied) {
        m_offerV1Applied = true;
        if (m_largestOfferThisConn > srv->offerFilesV1()->batchMax) {
            logDebug([&]() -> QString { return QStringLiteral("OFFERFILES v1 arrived after a batch of %1 files: offering again")
                                 .arg(m_largestOfferThisConn); });
            unpublishAllED2K();
        }
    }

    if (!m_republishED2K)
        return;
    // The first offer of a connection waits for the ident that may carry v1.
    if (srv && !srv->identReceived() && now < m_ed2kConnectedAtMs + kOfferIdentWaitMs)
        return;
    // MFC gates on a dirty flag plus a one-minute spacing (ED2KREPUBLISHTIME,
    // srchybrid/SharedFileList.cpp:1229-1236) rather than walking the whole share on
    // every tick; a v1 server sets a shorter spacing.
    if (m_lastPublishED2KMs != 0 && now < m_lastPublishED2KMs + offerSpacingMs(srv, m_lastOfferFull))
        return;
    sendListToServer();
    m_lastPublishED2KMs = now;
}

uint64 SharedFileList::offerIntervalMs(const Server* srv)
{
    if (srv && srv->offerFilesV1())
        return std::max<uint64>(srv->offerFilesV1()->minIntervalMs, kMinOfferV1IntervalMs);
    return static_cast<uint64>(kEd2kRepublishSecs) * 1000u;
}

uint64 SharedFileList::offerSpacingMs(const Server* srv, bool lastWasFull)
{
    // More waits behind a full packet: at the server's pace. Else new files are gathered, a
    // v1 server got one packet per finished file (server.offerBatchSecs)
    const uint64 interval = offerIntervalMs(srv);
    return lastWasFull ? interval : std::max<uint64>(interval, uint64{thePrefs.serverOfferBatchSecs()} * 1000u);
}

// ---------------------------------------------------------------------------
// setServerConnect — wire up reconnect signal to reset publish flags
// ---------------------------------------------------------------------------

void SharedFileList::setServerConnect(ServerConnect* sc)
{
    if (m_serverConnect)
        disconnect(m_serverConnect, nullptr, this, nullptr);

    m_serverConnect = sc;

    if (m_serverConnect) {
        connect(m_serverConnect, &ServerConnect::connectedToServer,
                this, [this]() { clearED2KPublishFlags(); });
    }
}

// ---------------------------------------------------------------------------
// clearED2KPublishFlags — reset all files so they get re-offered to new server
// ---------------------------------------------------------------------------

void SharedFileList::clearED2KPublishFlags()
{
    unpublishAllED2K();
    // A new connection: its OFFERFILES v1 state starts afresh, and so does the ident wait.
    m_offerV1Applied = false;
    m_ed2kConnectedAtMs = getTickCount();
    m_lastPublishED2KMs = 0;
    m_offerRoundFiles = 0;
    m_offerRoundPackets = 0;
}

void SharedFileList::clearKadSourcePublish()
{
    // set outside the lock, as unpublishAllED2K: the setter emits fileChanged
    std::vector<KnownFile*> files;
    {
        QMutexLocker locker(&m_mutex);
        files.reserve(m_map.size());
        for (auto& [key, file] : m_map)
            files.push_back(file);
    }
    for (KnownFile* file : files)
        file->setLastPublishTimeKadSrc(0, 0);
    m_publishStore.setSourcesChangedAt(std::time(nullptr));
    m_srcProbeRestUntil = 0;
}

void SharedFileList::kadIPv4Changed()
{
    clearKadSourcePublish();
    m_kadIPv4Moved = true;
}

void SharedFileList::noteKadSourceIPv6(const Address& published, time_t now)
{
    const Address& sent = m_publishStore.sourceIPv6();
    if (published == sent) {
        // back after a while: what went out meanwhile lacks it
        if (m_kadIPv6MissingSince != 0 && !published.isNull()) {
            std::vector<KnownFile*> files;
            forEach([&](KnownFile* file) {
                if (file->lastPublishTimeKadSrc() - KADEMLIAREPUBLISHTIMES >= m_kadIPv6MissingSince)
                    files.push_back(file);
            });
            for (KnownFile* file : files)   // outside the lock: it emits fileChanged
                file->setLastPublishTimeKadSrc(0, 0);
            m_srcProbeRestUntil = 0;
        }
        m_kadIPv6MissingSince = 0;
        m_kadIPv6Settled |= !published.isNull();
        return;
    }
    if (published.isNull() && !m_kadIPv6Settled) {
        // just started: it takes a moment to be found and proven
        if (m_kadIPv6MissingSince == 0)
            m_kadIPv6MissingSince = now;
        if (now < m_kadIPv6MissingSince + kKadIPv6SettleSecs)
            return;
    }
    m_kadIPv6MissingSince = 0;
    m_kadIPv6Settled = true;
    m_publishStore.setSourceIPv6(published);
    // the records out there name the old address (or none): republish them all now, as aMule
    // does (AdvertisedIPv6.h ShouldRepublishKadSources); the publish budget spreads them
    clearKadSourcePublish();
    logInfo(QStringLiteral("Kad: advertised IPv6 now %1, republishing sources")
                .arg(published.isNull() ? QStringLiteral("none") : published.toString()));
}

void SharedFileList::noteKadSourceIPv4(const Address& confirmed)
{
    if (confirmed.toUint32() == 0 || confirmed == m_publishStore.sourceIPv4())
        return;
    if (!m_publishStore.sourceIPv4().isNull() && !m_kadIPv4Moved) {
        clearKadSourcePublish();
        kad::logKad(QStringLiteral("Kad: external IPv4 is another one than the published sources name, republishing"));
    }
    m_kadIPv4Moved = false;
    m_publishStore.setSourceIPv4(confirmed);
}

void SharedFileList::unpublishAllED2K()
{
    // Set outside the lock: each setter emits fileChanged, and a listener that
    // looks the file up here would wait on m_mutex for ever (core hang on connect)
    std::vector<KnownFile*> files;
    {
        QMutexLocker locker(&m_mutex);
        files.reserve(m_map.size());
        for (auto& [key, file] : m_map)
            files.push_back(file);
    }
    for (KnownFile* file : files)
        file->setPublishedED2K(false);
    m_offeredThisConn.clear();
    m_largestOfferThisConn = 0;
    // MFC ClearED2KPublishInfo (srchybrid/SharedFileList.cpp:872-877) arms the flag
    // too — otherwise the whole share is marked unpublished and never re-offered.
    m_republishED2K = true;
}

void SharedFileList::publish()
{
    auto* kad = kad::Kademlia::instance();
    if (!kad || !kad->isKadReady())
        return;

    // Don't publish until self-lookup (NodeComplete) finishes populating
    // the routing table.  Matches MFC SharedFileList.cpp:1247.
    if (!kad->getPublish())
        return;

    // Pointer record naming our buddy, at ~userHash (ipv6-spec §5.6.1)
    kad::PointerRoute::publishIfDue();

    // Firewalled with no buddy and no direct callback: nobody could fetch from us.
    // MFC SharedFileList.cpp:1240-1249.
    if (!canPublishToKad()) {
        if (!m_kadPublishBlocked) {
            m_kadPublishBlocked = true;
            kad::logKad(QStringLiteral("Kad: publishing on hold — firewalled, no buddy, no direct callback and no public IPv6"));
        }
        return;
    }
    if (m_kadPublishBlocked) {
        m_kadPublishBlocked = false;
        kad::logKad(QStringLiteral("Kad: publishing resumed"));
    }

    const time_t tProbe = std::time(nullptr);
    // an address that changed since the last records, also while we were off
    noteKadSourceIPv4(Address::fromHostOrder(kad->getPrefs() ? kad->getPrefs()->confirmedIPAddress() : 0));
    noteKadSourceIPv6(theApp.shouldAdvertisePublicIPv6() ? theApp.publicIPv6() : Address{}, tProbe);
    publishDueSource(tProbe);
    publishDueNotes(tProbe);
    publishDueKeyword(tProbe);
}

bool SharedFileList::keywordIsDue(PublishKeyword& kw, time_t now)
{
    // First look at this keyword since the start: a publish from the last session
    // still stands if the same files are behind it.
    if (kw.nextPublishTime() == 0) {
        if (const auto due = m_publishStore.dueTime(kw.kadID(), keywordFingerprint(kw));
            due && *due > now) {
            kw.setNextPublishTime(*due);
        }
    }
    return now >= kw.nextPublishTime();
}

void SharedFileList::noteKeywordPublished(PublishKeyword& kw, time_t now, bool sent)
{
    // Not MFC: a keyword of more than 150 files publishes the next batch before the
    // last one expires on the storing nodes, so all of its files stay findable.
    kw.setNextPublishTime(now + KADEMLIAREPUBLISHTIMEK / kw.batches());
    if (sent)
        m_publishStore.note(kw.kadID(), kw.nextPublishTime(), keywordFingerprint(kw));
}

KadPublishStore::Fingerprint SharedFileList::keywordFingerprint(const PublishKeyword& kw)
{
    // The same files publish() would offer: shared, complete ones.
    KadPublishStore::Fingerprint fingerprint{};
    QMutexLocker locker(&m_mutex);
    for (const KnownFile* file : kw.fileRefs()) {
        if (file->isPartFile() || !m_map.contains(MD4Key(file->fileHash())))
            continue;
        KadPublishStore::mix(fingerprint, file->fileHash());
    }
    return fingerprint;
}

bool SharedFileList::isShareableFile(const QString& fileName, uint64 size)
{
    if (size == 0 || size > MAX_EMULE_FILE_SIZE)
        return false;
    // MFC also checks for an OLE storage; the name is the portable part of that
    return fileName.compare(QLatin1String("thumbs.db"), Qt::CaseInsensitive) != 0;
}

bool SharedFileList::isShareableFile(const QFileInfo& fi)
{
    if (!fi.isFile() || !isShareableFile(fi.fileName(), static_cast<uint64>(fi.size())))
        return false;
#ifdef Q_OS_WIN
    // MFC skips system and temporary files, shares hidden ones (SharedFileList.cpp:1474)
    const DWORD attrs = GetFileAttributesW(
        reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(fi.absoluteFilePath()).utf16()));
    if (attrs != INVALID_FILE_ATTRIBUTES
        && (attrs & (FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_TEMPORARY)) != 0)
        return false;
#endif
    return true;
}

// ---------------------------------------------------------------------------
// checkAndAddSingleFile — one explicitly-shared file
// ---------------------------------------------------------------------------

void SharedFileList::checkAndAddSingleFile(const QString& filePath)
{
    // Stat on the disk thread; the rest runs back here
    diskWorker()->run({}, [this, filePath]() -> ShareDiskApply {
        const QFileInfo fi(filePath);
        // A shortcut is only ever shared through its directory (scanDirectory)
        if (fi.isShortcut() || !isShareableFile(fi))
            return {};
        DiskEntry entry{fi.absolutePath(), fi.fileName(), {}, static_cast<uint64>(fi.size()),
                        static_cast<time_t>(fi.lastModified().toSecsSinceEpoch())};
        const bool localTime = isLocalTimeVolume(entry.directory);
        static_cast<void>(cachedVolumeRoot(entry.directory));   // warm the cache
        return [this, filePath, entry = std::move(entry), localTime] {
            addStattedSingleFile(filePath, entry, localTime);
        };
    });
}

void SharedFileList::addStattedSingleFile(const QString& filePath, const DiskEntry& entry, bool localTime)
{
    const QString key = pathKey(filePath);
    if (m_singleExcludedFiles.contains(PathId::of(key)))
        return;   // unshared while the stat was out

    if (m_knownFiles) {
        KnownFile* existing = m_knownFiles->findKnownFile(entry.filename, entry.mtime, entry.size, localTime);
        if (existing) {
            adoptDiskDate(existing, entry.mtime);
            existing->setPath(entry.directory);
            existing->setFilePath(heldPath(key, entry.directory + u'/' + entry.filename));
            safeAddKFile(existing);
            if (!needsEd2kHash(existing))
                return;   // else: shared on, hashed for eD2K below
        }
    }

    m_hashFailures.remove(key);   // asked for by hand: try again
    const QString volume = volumeKeyFor(entry.directory);

    QMutexLocker hashLocker(&m_hashMutex);
    const auto& queue = m_waitingForHash[workerFor(volume)];
    const bool waiting = std::ranges::any_of(
        queue, [&key](const UnknownFileEntry& e) { return e.key == key; });
    if (!waiting && !m_hashing.contains(key))
        queueForHash({entry.directory, entry.filename, {}, key, entry.size, entry.mtime, volume});
    hashNextFile();
}

// ---------------------------------------------------------------------------
// detectCollection — attach a parsed .emulecollection, if this is one
// ---------------------------------------------------------------------------

void SharedFileList::detectCollection(KnownFile* file)
{
    // setCollection() rebuilds the Kad keyword list to include the collection's
    // author key, and publishing that key is what makes "Search Author's
    // Collections" work (srchybrid/SharedFileList.cpp:703-721). The file is read
    // on the disk worker (#84), so the keywords are redone when it lands.
    if (file->isPartFile() || file->collection()
        || !Collection::hasCollectionExtension(file->fileName()))
        return;

    std::array<uint8, 16> hash{};
    std::copy_n(file->fileHash(), hash.size(), hash.begin());
    diskWorker()->run({}, [this, hash, path = file->filePath(), name = file->fileName()]() -> ShareDiskApply {
        // shared_ptr: the apply must be copyable
        auto coll = std::make_shared<std::unique_ptr<Collection>>(std::make_unique<Collection>());
        try {
            if (!(*coll)->initFromFile(path, name))
                return {};
        } catch (const std::exception& ex) {
            // Peer-supplied bytes: nothing may escape
            logWarning(QStringLiteral("Collection \"%1\" could not be read: %2")
                           .arg(name, QString::fromUtf8(ex.what())));
            return {};
        }
        return [this, hash, path, coll] { applyCollection(hash, path, std::move(*coll)); };
    });
}

void SharedFileList::attachCollection(KnownFile* file)
{
    if (!file || file->collection() || !Collection::hasCollectionExtension(file->fileName())
        || getFileByID(file->fileHash()) != file)
        return;
    detectCollection(file);
}

// ---------------------------------------------------------------------------
// hashNextFile — feed one file to the hashing thread
// ---------------------------------------------------------------------------

void SharedFileList::hashNextFile()
{
    // What each worker holds now
    struct Load {
        int files = 0;
        uint64 bytes = 0;
    };
    QHash<HashingThread*, Load> load;
    for (const Hashing& h : m_hashing) {
        Load& l = load[h.worker];
        ++l.files;
        l.bytes += h.entry.size;
    }
    const auto hasRoom = [](const Load& l) {
        return l.files == 0 || (l.files < kMaxJobsPerWorker && l.bytes < kMaxBytesPerWorker);
    };

    // Each worker only from its own queue: no walk past other disks' files
    for (auto& [worker, queue] : m_waitingForHash) {
        Load& l = load[worker];
        while (!queue.empty() && hasRoom(l)) {
            UnknownFileEntry& entry = queue.front();
            // its network volume is away: the worker waits (with more disks than
            // workers, the volumes behind it on this queue wait too). No queue walk (#67)
            if (!m_volumeHolds.isEmpty() && isVolumeHeld(entry.volume))
                break;
            // a retry of a file still being written: no worker time (#122). Per popped
            // file only, no queue walk here (#67)
            if (isNeverShared(entry.directory + u'/' + entry.filename)) {
                skipBlockedRetry(entry.key);
                m_hashTally[worker].waiting -= hashWork(entry.size);
                queue.pop_front();
                continue;
            }
            // eD2K disabled: ed3k's hash alone (ed3k shares no empty file)
            const bool ed3kOnly = thePrefs.disableEd2k();
            if (ed3kOnly && entry.size == 0) {
                m_hashTally[worker].waiting -= hashWork(entry.size);
                queue.pop_front();
                continue;
            }
            HashingThread::Job job;
            job.directory = entry.directory;
            job.filename = entry.filename;
            job.sharedDirectory = entry.sharedDirectory;
            job.generation = m_generation;
            job.scannedSize = entry.size;
            job.scannedMtime = entry.mtime;
            job.ed3kOnly = ed3kOnly;
            ++l.files;
            l.bytes += entry.size;
            m_hashTally[worker].waiting -= hashWork(entry.size);
            const QString key = entry.key;
            m_hashing.insert(key, {worker, std::move(entry)});
            queue.pop_front();
            worker->enqueue(std::move(job));
        }
    }
}

void SharedFileList::queueForHash(UnknownFileEntry entry)
{
    startHashRunIfIdle();
    HashingThread* worker = workerFor(entry.volume);
    m_hashTally[worker].waiting += hashWork(entry.size);
    m_waitingForHash[worker].push_back(std::move(entry));
}

void SharedFileList::dropBlockedFromHashQueue()
{
    if (!m_neverShared && !m_stillWriting)
        return;
    for (auto& [worker, queue] : m_waitingForHash) {
        std::erase_if(queue, [this, &tally = m_hashTally[worker]](const UnknownFileEntry& e) {
            if (!isNeverShared(e.directory + u'/' + e.filename))
                return false;
            skipBlockedRetry(e.key);
            tally.waiting -= hashWork(e.size);
            return true;
        });
    }
}

void SharedFileList::skipBlockedRetry(const QString& key)
{
    // still a failure, tried again later: the torrent may be gone by then
    if (const auto it = m_hashFailures.find(key); it != m_hashFailures.end()) {
        it->queued = false;
        it->retryAt = std::time(nullptr) + m_hashRetrySecs.back();
    }
}

size_t SharedFileList::waitingForHashCount() const
{
    size_t count = 0;
    for (const auto& [worker, queue] : m_waitingForHash)
        count += queue.size();
    return count;
}

UnknownFileEntry SharedFileList::takeHashing(const QString& key, bool hashed)
{
    Hashing taken = m_hashing.take(key);
    if (hashed && taken.worker)
        m_hashTally[taken.worker].done += hashWork(taken.entry.size);
    return std::move(taken.entry);
}

void SharedFileList::startHashRunIfIdle()
{
    if (!m_hashing.isEmpty() || m_fullRehashLeft.load(std::memory_order_relaxed) > 0
        || waitingForHashCount() > 0)
        return;
    for (auto& [worker, tally] : m_hashTally)
        tally.done = 0;
}

QString SharedFileList::volumeKeyFor(const QString& directory)
{
    const QString dirKey = pathKey(directory);
    if (const auto it = m_volumeOfDir.constFind(dirKey); it != m_volumeOfDir.constEnd())
        return *it;
    const QString volume = m_volumeKeyFn ? m_volumeKeyFn(directory) : cachedVolumeRoot(directory);
    if (volume.isEmpty())
        return QStringLiteral("/");   // not mounted or gone: any worker will do, ask again later
    m_volumeOfDir.insert(dirKey, volume);
    return volume;
}

HashingThread* SharedFileList::workerFor(const QString& volume)
{
    if (const auto it = m_workerOfVolume.constFind(volume); it != m_workerOfVolume.constEnd())
        return *it;

    // volumes of one drive (partitions, shares of one NAS) have one worker
    QString drive = UploadDiskIOThread::driveOf(volume);
    if (drive.isEmpty())
        drive = volume;
    if (const auto it = m_workerOfDrive.constFind(drive); it != m_workerOfDrive.constEnd()) {
        m_workerOfVolume.insert(volume, *it);
        return *it;
    }

    HashingThread* worker = nullptr;
    if (static_cast<int>(m_hashWorkers.size()) < kMaxHashWorkers) {
        worker = new HashingThread(this);
        worker->setSideHasher(m_sideHasher);
        connect(worker, &HashingThread::hashingFinished,
                this, &SharedFileList::onHashingFinished, Qt::QueuedConnection);
        connect(worker, &HashingThread::hashingFailed,
                this, &SharedFileList::onHashingFailed, Qt::QueuedConnection);
        connect(worker, &HashingThread::hashingDeferred,
                this, &SharedFileList::onHashingDeferred, Qt::QueuedConnection);
        connect(worker, &HashingThread::partFileRehashed,
                this, &SharedFileList::onPartFileRehashed, Qt::QueuedConnection);
        connect(worker, &HashingThread::fullRehashDone,
                this, &SharedFileList::onFullRehashDone, Qt::QueuedConnection);
        worker->start();
        m_hashWorkers.push_back(worker);
    } else {
        // More disks than workers: the extra ones share.
        worker = m_hashWorkers[qHash(volume) % m_hashWorkers.size()];
    }
    m_workerOfVolume.insert(volume, worker);
    m_workerOfDrive.insert(drive, worker);
    return worker;
}

void SharedFileList::orderForHashing(std::vector<UnknownFileEntry>& entries, bool coldStart)
{
    // Path order within a volume: files of one directory lie together on disk.
    std::ranges::sort(entries, [](const UnknownFileEntry& a, const UnknownFileEntry& b) {
        return std::tie(a.volume, a.key) < std::tie(b.volume, b.key);
    });
    if (!coldStart || entries.size() < 2)
        return;

    // Nothing hashed yet: the smallest files go first, so a new profile has
    // something to offer within seconds instead of after the first big file.
    std::vector<size_t> bySize(entries.size());
    std::iota(bySize.begin(), bySize.end(), size_t{0});
    std::ranges::stable_sort(bySize, {}, [&](size_t i) { return entries[i].size; });

    std::vector<bool> early(entries.size(), false);
    std::vector<UnknownFileEntry> ordered;
    ordered.reserve(entries.size());
    uint64 bytes = 0;
    for (size_t i : bySize) {
        if (static_cast<int>(ordered.size()) >= kColdStartFiles
            || bytes + entries[i].size > kColdStartBytes)
            break;
        bytes += entries[i].size;
        early[i] = true;
        ordered.push_back(entries[i]);
    }
    for (size_t i = 0; i < entries.size(); ++i)
        if (!early[i])
            ordered.push_back(std::move(entries[i]));
    entries = std::move(ordered);
}

// ---------------------------------------------------------------------------
// Hashing callbacks
// ---------------------------------------------------------------------------

void SharedFileList::onHashingFinished(KnownFile* file, uint64 generation)
{
    if (!file)
        return;

    {
        QMutexLocker hashLocker(&m_hashMutex);
        const UnknownFileEntry hashed = takeHashing(pathKey(file->filePath()));   // its worker is free
        // a file read OK: its volume is there (again)
        if (!m_volumeHolds.isEmpty() && m_volumeHolds.remove(hashed.volume))
            logInfo(QStringLiteral("Hashing on %1 goes on: a file was read").arg(hashed.volume));
        // Reject stale completions from a previous generation
        if (generation != m_generation) {
            delete file;
            return;
        }
    }

    // eD2K back on: the eD2K record takes the place of the ed3k-only one of this path
    if (KnownFile* old = file->isEd3kOnly() || !m_knownFiles ? nullptr
            : m_knownFiles->findKnownFile(file->fileName(), file->utcFileDate(), static_cast<uint64>(file->fileSize()));
        old && old->isEd3kOnly() && isFilePtrInList(old) && pathKey(old->filePath()) == pathKey(file->filePath())) {
        m_hashFailures.remove(pathKey(file->filePath()));
        replaceSharedRecord(old, file);
        QMutexLocker hashLocker(&m_hashMutex);
        hashNextFile();
        return;
    }

    // Same content already shared from another path: keep the one we have and never
    // let the known list replace (and delete) an object that is still shared —
    // MFC FileHashingFinished, srchybrid/SharedFileList.cpp:735-741.
    if (const KnownFile* dup = getFileByID(file->fileHash())) {
        // Each start again for every duplicate: the shared files switch (#139)
        logSharedVerbose([&]() -> QString {
            return QStringLiteral("Duplicate file not shared: %1 has the same content as %2")
                .arg(file->filePath(), dup->filePath());
        });
        // Remembered, or the next rescan hashes it again
        m_duplicates.insert(pathKey(file->filePath()),
                            {file->filePath(), static_cast<uint64>(file->fileSize()),
                             file->utcFileDate(),
                             QByteArray(reinterpret_cast<const char*>(file->fileHash()), 16)});
        delete file;
        QMutexLocker hashLocker(&m_hashMutex);
        hashNextFile();
        return;
    }

    if (const QString key = pathKey(file->filePath()); !key.isEmpty()) {
        m_hashFailures.remove(key);
        file->setFilePath(heldPath(key, file->filePath()));
    }

    // Blocked while it hashed (a torrent still writing it, #122): the hash is of
    // unfinished data, so it is no known file either. Hashed again once released.
    if (!file->filePath().isEmpty() && isNeverShared(file->filePath())) {
        delete file;
        QMutexLocker hashLocker(&m_hashMutex);
        hashNextFile();
        return;
    }

    // Add to known files
    if (m_knownFiles) {
        m_knownFiles->dropSupersededRecord(file);
        m_knownFiles->safeAddKFile(file);
    }

    // The user may have unshared it while it hashed — MFC re-checks at the same point
    // (FileHashingFinished, srchybrid/SharedFileList.cpp:743). A shell link's target is
    // judged by the link's directory, as there (GetSharedDirectory).
    if (!file->filePath().isEmpty()
        && !shouldBeShared(file->isShellLinked() ? file->sharedDirectory()
                                                 : QFileInfo(file->filePath()).absolutePath(),
                           file->filePath(), false))
    {
        QMutexLocker hashLocker(&m_hashMutex);
        hashNextFile();
        return;
    }

    // Add to shared list, which also has it offered to the server
    // (MFC FileHashingFinished, srchybrid/SharedFileList.cpp:751).
    safeAddKFile(file);

    // Hash next file in queue
    QMutexLocker hashLocker(&m_hashMutex);
    hashNextFile();
}

bool SharedFileList::enqueuePartFileRehash(PartFile* file)
{
    if (!file)
        return false;

    HashingThread::Job job;
    job.rehashToken = file->beginRehash();
    job.rehashFileHash = QByteArray(reinterpret_cast<const char*>(file->fileHash()), 16);
    job.rehashPartPath = file->partDataPath();
    job.rehashFileSize = static_cast<uint64>(file->fileSize());
    job.rehashPartHashes = file->fileIdentifier().getRawMD4HashSet();

    // Everything the worker needs is copied above, on this thread — it must not reach
    // back into the PartFile, which the download queue may delete meanwhile.
    const QString volume = volumeKeyFor(QFileInfo(job.rehashPartPath).absolutePath());
    QMutexLocker hashLocker(&m_hashMutex);
    workerFor(volume)->enqueue(std::move(job));
    return true;
}

void SharedFileList::onPartFileRehashed(const QByteArray& fileHash, const QByteArray& partOk,
                                        uint64 token)
{
    if (fileHash.size() != 16 || !theApp.downloadQueue)
        return;

    // Look the file up rather than trusting a pointer: it may have been cancelled
    // while the rehash ran, and the queue is the authority on what still exists.
    PartFile* file = theApp.downloadQueue->fileByID(
        reinterpret_cast<const uint8*>(fileHash.constData()));
    if (!file)
        return;

    // Same hash, different object: cancelled and re-added while the worker ran.
    if (token != file->rehashToken())
        return;

    file->applyRehashResult(partOk);
    emit partFileRehashApplied(fileHash, partOk);
}

void SharedFileList::onHashingFailed(const QString& directory, const QString& filename, uint64 generation,
                                     qint64 size, qint64 mtime, bool volumeAway)
{
    QMutexLocker hashLocker(&m_hashMutex);

    const QString path = directory + u'/' + filename;
    const QString key = pathKey(path);
    UnknownFileEntry tried = takeHashing(key, false);   // its worker is free

    // Reject stale completions from a previous generation
    if (generation != m_generation)
        return;

    // Often passing — a file still being copied, or held open by another program — so
    // it gets a few more tries before it is left alone until it changes.
    HashFailure& failure = m_hashFailures[key];
    if (failure.entry.key.isEmpty()) {
        // The entry as it was queued: a rebuilt one lost its shared directory.
        if (tried.key.isEmpty())
            tried = {directory, filename, {}, key};
        failure.entry = std::move(tried);
    }
    failure.entry.mtime = 0;   // a retry hashes whatever is there by then
    failure.queued = false;
    failure.size = size < 0 ? 0 : static_cast<uint64>(size);
    failure.mtime = static_cast<time_t>(mtime);

    // A network share that dropped out fails every file in a row: the volume waits
    // with a growing back-off instead of the files being given up. The file is to
    // blame only when it fails again after the volume came back and hashed a file OK.
    if (volumeAway) {
        if (failure.entry.volume.isEmpty())
            failure.entry.volume = volumeKeyFor(directory);
        const QString& volume = failure.entry.volume;
        const auto hold = m_volumeHolds.constFind(volume);
        const bool held = hold != m_volumeHolds.constEnd() && hold->resumeAt != 0;
        const bool volumeWorks = hold == m_volumeHolds.constEnd() || hold->okSinceResume;
        if (held || !volumeWorks || !failure.volumeHeld) {
            if (!held)
                holdVolume(volume);
            failure.volumeHeld = true;
            failure.queued = true;
            failure.retryAt = 0;
            UnknownFileEntry entry = failure.entry;
            entry.size = failure.size;
            queueForHash(std::move(entry));   // at the back: the rest of the volume first
            hashNextFile();
            return;
        }
    }

    if (size < 0) {
        m_hashFailures.remove(key);   // gone: nothing to retry
    } else if (static_cast<size_t>(failure.attempts) < m_hashRetrySecs.size()) {
        failure.retryAt = std::time(nullptr) + m_hashRetrySecs[static_cast<size_t>(failure.attempts)];
        ++failure.attempts;
        logDebug([&]() -> QString { return QStringLiteral("Failed to hash file, will retry: %1").arg(path); });
    } else {
        failure.retryAt = 0;
        failure.givenUp = true;
        logWarning(QStringLiteral("Failed to hash file: %1 (not tried again until it changes)")
                       .arg(path));
    }

    // Continue with next file
    hashNextFile();
}

void SharedFileList::onHashingDeferred(const QString& directory, const QString& filename,
                                       uint64 /*generation*/)
{
    // Not a failure: the file moved on between the scan and the read. Look at the
    // directory again once it has had time to settle.
    m_settleDirs.insert(directory, std::time(nullptr) + kSettleRecheckSecs);

    QMutexLocker hashLocker(&m_hashMutex);
    static_cast<void>(takeHashing(pathKey(directory + u'/' + filename), false));
    hashNextFile();
}

void SharedFileList::setHashFailureStorePath(const QString& path)
{
    m_hashFailureStorePath = path;
    loadHashFailures();
}

void SharedFileList::loadHashFailures()
{
    for (const HashFailureRecord& rec : HashFailureFile::read(m_hashFailureStorePath)) {
        const QString key = pathKey(rec.directory + u'/' + rec.filename);
        HashFailure& failure = m_hashFailures[key];
        failure.entry = {rec.directory, rec.filename, {}, key};
        failure.size = rec.size;
        failure.mtime = rec.mtime;
        failure.attempts = static_cast<int>(m_hashRetrySecs.size());
        failure.givenUp = true;
    }
    m_hashFailuresSaved = 0;
    m_hashFailuresCheckedAt = 0;
}

void SharedFileList::saveHashFailures()
{
    if (m_hashFailureStorePath.isEmpty())
        return;

    // Only what we gave up on: a retry in progress starts over after a restart anyway.
    std::vector<HashFailureRecord> records;
    for (const HashFailure& failure : m_hashFailures)
        if (failure.givenUp)
            records.push_back({failure.entry.directory, failure.entry.filename,
                               failure.size, failure.mtime});
    std::ranges::sort(records, {}, [](const HashFailureRecord& r) {
        return std::tie(r.directory, r.filename);
    });

    size_t signature = qHash(records.size()) + 1;   // never 0, the "nothing saved" mark
    for (const HashFailureRecord& rec : records)
        signature = qHashMulti(signature, rec.directory, rec.filename, rec.size,
                               static_cast<qint64>(rec.mtime));
    if (signature == m_hashFailuresSaved)
        return;
    // Nothing on disk and nothing to say: no empty file.
    if (records.empty() && m_hashFailuresSaved == 0
        && !QFile::exists(m_hashFailureStorePath)) {
        m_hashFailuresSaved = signature;
        return;
    }
    if (HashFailureFile::write(m_hashFailureStorePath, records))
        m_hashFailuresSaved = signature;
}

void SharedFileList::setDuplicateStorePath(const QString& path)
{
    m_duplicateStorePath = path;
    loadDuplicates();
}

void SharedFileList::loadDuplicates()
{
    for (DuplicateRecord& rec : DuplicateFileStore::read(m_duplicateStorePath)) {
        // key first: argument order is unspecified, MSVC moved the path out before
        QString key = pathKey(rec.path);
        m_duplicates.insert(std::move(key), {std::move(rec.path), rec.size, rec.mtime,
                                             std::move(rec.fileHash)});
    }
    m_duplicatesSaved = 0;
    m_hashFailuresCheckedAt = 0;   // shared save tick
}

void SharedFileList::saveDuplicates()
{
    if (m_duplicateStorePath.isEmpty())
        return;

    std::vector<DuplicateRecord> records;
    records.reserve(static_cast<size_t>(m_duplicates.size()));
    for (const DuplicateFile& dup : m_duplicates)
        records.push_back({dup.path, dup.size, dup.mtime, dup.fileHash});
    std::ranges::sort(records, {}, &DuplicateRecord::path);

    size_t signature = qHash(records.size()) + 1;   // never 0, the "nothing saved" mark
    for (const DuplicateRecord& rec : records)
        signature = qHashMulti(signature, rec.path, rec.size, static_cast<qint64>(rec.mtime),
                               rec.fileHash);
    if (signature == m_duplicatesSaved)
        return;
    // Nothing on disk and nothing to say: no empty file
    if (records.empty() && m_duplicatesSaved == 0 && !QFile::exists(m_duplicateStorePath)) {
        m_duplicatesSaved = signature;
        return;
    }
    if (DuplicateFileStore::write(m_duplicateStorePath, records))
        m_duplicatesSaved = signature;
}

// ---------------------------------------------------------------------------
// rescan — bring the share in line with the disk
// ---------------------------------------------------------------------------

QStringList SharedFileList::shareRoots() const
{
    return shareRoots(shareRules());
}

QStringList SharedFileList::shareRoots(const ShareRules& rules) const
{
    QStringList roots;
    QSet<QString> seen;
    const auto add = [&](const QString& dir) {
        if (dir.isEmpty() || pathKey(dir) == rules.configDir || seen.contains(pathKey(dir)))
            return;
        seen.insert(pathKey(dir));
        roots.append(dir);
    };
    // Every incoming directory: the global one plus each category that has one
    // of its own (MFC scans the same set, srchybrid/SharedFileList.cpp:577-580).
    for (const QString& dir : thePrefs.allIncomingDirs())
        add(dir);
    for (const QString& dir : thePrefs.sharedDirs())
        add(dir);
    for (const QString& tree : rules.treeRoots)
        add(tree);   // in already: an incoming dir
    // Share trees: every subfolder, flat roots like the rest, as the last walk found
    // them. Walked off-thread: a tree on a NAS made every rescan wait (#84).
    if (m_treeFoldersKey == treeKey(rules))
        for (const QString& dir : m_treeFolders)
            add(dir);
    return roots;
}

QStringList SharedFileList::walkShareTrees(const ShareRules& rules)
{
    // Links followed, each folder once (a loop ends); hidden and the app's own
    // folders skipped.
    QStringList folders;
    QSet<QString> walked;
    QString rootKey;   // the tree being walked: only folders below it are excluded
    const QStringList skipped = thePrefs.skippedShareExtensions();   // "@eadir/" ...
    const QString configDir = thePrefs.configDir();
    const auto excluded = [&rules, &rootKey](const QString& key) {
        const auto hit = [&](const QString& ex) {
            return !ex.isEmpty() && ex.startsWith(rootKey + u'/')
                && (key == ex || key.startsWith(ex + u'/'));
        };
        return std::ranges::any_of(rules.treeExcluded, hit) || hit(rules.usenetTempRoot);
    };
    std::function<void(const QString&)> walk = [&](const QString& dir) {
        const QString canonical = QFileInfo(dir).canonicalFilePath();
        if (canonical.isEmpty() || walked.contains(canonical))
            return;
        walked.insert(canonical);
        if (sameOnDisk(configDir, dir))   // reached by a link or another spelling
            return;
        for (const QFileInfo& fi : QDir(dir).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            if (fi.fileName().startsWith(u'.') || Preferences::isSkippedFolder(fi.fileName(), skipped))
                continue;
            const QString path = fi.absoluteFilePath();
            if (excluded(pathKey(path)))
                continue;
            folders.append(path);
            walk(path);
        }
    };
    for (const QString& tree : rules.treeRoots) {
        rootKey = pathKey(tree);
        walk(tree);
    }
    return folders;
}

QString SharedFileList::treeKey(const ShareRules& rules)
{
    // skipped folder entries: a change re-walks the trees
    QStringList folders = thePrefs.skippedShareExtensions();
    folders.removeIf([](const QString& e) { return !e.endsWith(u'/'); });
    return rules.treeRootKeys.join(u'\n') + u'\x1f' + rules.treeExcluded.join(u'\n')
        + u'\x1f' + rules.usenetTempRoot + u'\x1f' + folders.join(u'\n');
}

QList<ListedFile> SharedFileList::scanDirectory(const QString& dir)
{
    QList<ListedFile> listing;
    if (!QDir(dir).exists() || holdsAppSecrets(thePrefs.configDir(), dir))
        return listing;
    // user list (Files page): other apps' unfinished downloads, never hashed;
    // folder entries ("@eadir/") drop the whole folder, also one shared by hand
    const QStringList skippedExts = thePrefs.skippedShareExtensions();
    if (Preferences::inSkippedFolder(dir, skippedExts))
        return listing;

#ifdef Q_OS_WIN
    // Hidden files are shared as in MFC; system ones are dropped by isShareableFile()
    const QDir::Filters filters = QDir::Files | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System;
#else
    const QDir::Filters filters = QDir::Files | QDir::NoDotAndDotDot;
#endif
    QDirIterator it(dir, filters);
    while (it.hasNext()) {
        it.next();
        QFileInfo fi = it.fileInfo();

        QString sharedDirectory;
#ifdef Q_OS_WIN
        // Shell link: not shared itself; with the option on, its target is, shown under
        // the link's directory (MFC :1488-1524).
        if (fi.isShortcut()) {
            if (!thePrefs.resolveShellLinks())
                continue;
            sharedDirectory = fi.absolutePath();
            fi = QFileInfo(fi.symLinkTarget());
            if (fi.isShortcut())
                continue;
        }
#endif
        // a link to a key or the preferences: its own folder is clean, the target's is not
        // (sharedDirectory set: a shell link's target, no link itself any more)
        if ((fi.isSymLink() || !sharedDirectory.isEmpty())
            && holdsAppSecrets(thePrefs.configDir(), QFileInfo(fi.canonicalFilePath()).path()))
            continue;
        // after link resolving: ".lnk" in the list must not kill resolveShellLinks (Windows)
        if (Preferences::hasSkippedExtension(fi.fileName(), skippedExts))
            continue;
        if (!isShareableFile(fi))
            continue;
        fi.lastModified();   // size and date cached for a reader on another thread
        listing.append({std::move(fi), sharedDirectory});
    }
    // asked by the rescan for each file's folder: cached here, off the core thread
    QSet<QString> asked;
    for (const ListedFile& file : listing)
        if (const QString path = file.info.absolutePath(); !asked.contains(path)) {
            asked.insert(path);
            (void)isLocalTimeVolume(path);
            (void)cachedVolumeRoot(path);
        }
    return listing;
}

void SharedFileList::addListed(const QList<ListedFile>& listing, QHash<QString, DiskEntry>& out) const
{
    for (const auto& [fi, sharedDirectory] : listing) {
        // ed3k: an opened plain copy (setNeverShared): a known file would join unasked;
        // a torrent still downloading (setStillWriting)
        if (isNeverShared(fi.absoluteFilePath()))
            continue;

        const QString filename = fi.fileName();

        // Skip .part and .part.met files
        if (filename.endsWith(QStringLiteral(".part"), Qt::CaseInsensitive)
            || filename.endsWith(QStringLiteral(".part.met"), Qt::CaseInsensitive))
            continue;

        // Usenet scratch. This directory walk does not recurse, so a Usenet temp
        // folder nested under a shared directory is already invisible; the suffix
        // covers the two cases that are not. One: a user who adds the Usenet temp
        // directory itself to sharedDirs. Two, and the reason it matters more —
        // a completion across volumes, where QFile::rename degrades to a copy and
        // the growing file is briefly visible *inside the incoming directory*,
        // which is always shared. The copy carries this suffix until the final
        // in-place rename, so a scan racing it finds nothing to publish.
        if (filename.endsWith(Preferences::kUsenetPartSuffix, Qt::CaseInsensitive)
            || filename.endsWith(Preferences::kCompletingSuffix, Qt::CaseInsensitive))
            continue;

        // The user unshared this one individually. This — not the m_unsharedFiles
        // hash set — is what makes an unshare survive a reload and a restart.
        const QString key = pathKey(fi.absoluteFilePath());
        if ((!m_singleExcludedFiles.isEmpty() && m_singleExcludedFiles.contains(PathId::of(key))) || out.contains(key))
            continue;

        out.insert(key, {fi.absolutePath(), filename, sharedDirectory,
                         static_cast<uint64>(fi.size()),
                         static_cast<time_t>(fi.lastModified().toSecsSinceEpoch())});
    }
}

void SharedFileList::rescan(const QStringList& onlyDirs, RescanFollowUps follow)
{
    // The directories looked at as one: a file that left one of them and turned up in
    // another is a move, not a removal and an addition.
    QSet<QString> scope;
    for (const QString& dir : onlyDirs)
        if (!dir.isEmpty())
            scope.insert(pathKey(dir));
    const bool full = scope.isEmpty();
    const ShareRules rules = shareRules();
    const QStringList roots = shareRoots(rules);   // the last tree walk, no disk

    // The core thread reads no folder (#84): one not listed a moment ago goes to the
    // disk thread, and this pass runs again with its listing.
    QStringList unlisted;
    for (const QString& dir : roots)
        if ((full || scope.contains(pathKey(dir))) && !hasPrelisted(dir))
            unlisted.append(dir);
    if (!unlisted.isEmpty()) {
        listThenRescan(onlyDirs, unlisted, follow);
        return;
    }

    // A share tree that changed may have grown or lost folders: walked again
    // off-thread, and what came or went is scanned then (onTreeWalked).
    if (follow.walkTrees && (full || treeKey(rules) != m_treeFoldersKey
                             || std::ranges::any_of(scope, [&](const QString& key) { return inShareTree(rules, key); })))
        requestTreeWalk(rules);
    if (follow.walkTrees)
        requestRecursiveWalk(full ? QStringList{} : onlyDirs);
    const time_t now = std::time(nullptr);
    QElapsedTimer took;   // core-thread time of the pass, in the log line
    took.start();

    // 1. What the disk offers, as listed off-thread just now.
    QHash<QString, DiskEntry> onDisk;
    for (const QString& dir : roots) {
        if (!full && !scope.contains(pathKey(dir)))
            continue;
        if (auto listed = takePrelisted(dir))
            addListed(*listed, onDisk);
    }
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    m_prelisted.removeIf([nowMs](const auto& it) { return nowMs - it.value().atMs > kPrelistMaxAgeMs; });

    // Files shared individually, outside any shared directory — otherwise a reload
    // would silently drop them (srchybrid/SharedFileList.cpp:586-587). Their stats
    // come from the disk thread; one not stat'ed yet stays as it is.
    QSet<QString> keep;
    bool singlesInScope = false;
    for (auto single = m_singleSharedFiles.cbegin(); single != m_singleSharedFiles.cend(); ++single) {
        const QFileInfo fi(single.value());   // path strings only, no stat
        const QString dir = fi.absolutePath();
        const QString dirKey = pathKey(dir);
        if (dirKey == rules.configDir || (!full && !scope.contains(dirKey)))
            continue;
        const QString key = pathKey(fi.absoluteFilePath());
        singlesInScope = true;
        if (onDisk.contains(key))
            continue;
        if (const auto stat = m_singleStats.constFind(single.key()); stat == m_singleStats.constEnd())
            keep.insert(key);
        else if (stat->shareable)
            onDisk.insert(key, {dir, fi.fileName(), {}, stat->size, stat->mtime});
    }
    if (singlesInScope && follow.statSingles)
        requestSingleStats();
    const QSet<QString> present(onDisk.keyBegin(), onDisk.keyEnd());

    // The two ends of a move are reported apart, sometimes seconds apart. A file gone
    // from a partial scope is looked for in the other roots off-thread; this pass stops
    // and a root that has it is scanned with the scope, so the diff sees one file
    // moving instead of one leaving now and one arriving later.
    if (!full && follow.probeMoves) {
        std::vector<MoveCandidate> gone;
        forEachFileIn(scope, [&](KnownFile* file) {
            if (file->isPartFile())
                return;
            const QString key = pathKey(file->filePath());
            if (!present.contains(key) && !keep.contains(key))
                gone.push_back({file->filePath(), file->fileName(),
                                static_cast<uint64>(file->fileSize()), file->utcFileDate()});
        });
        QStringList others;
        for (const QString& root : roots)
            if (!scope.contains(pathKey(root)))
                others.append(root);
        if (!gone.empty() && !others.isEmpty()) {
            probeMoves(onlyDirs, std::move(gone), std::move(others));
            return;
        }
    }

    // 2. Shared files the disk still backs stay exactly as they are; the others leave.
    // Part files are not found by a scan and are not its business.
    std::vector<KnownFile*> leaving;
    std::vector<std::pair<QString, DiskEntry>> ed2kDue;   // ed3k-only, eD2K on again
    const auto judge = [&](KnownFile* file) {
        if (!file || file->isPartFile())
            return;
        const QString key = pathKey(file->filePath());
        const auto it = onDisk.constFind(key);
        if (it != onDisk.constEnd() && it->size == static_cast<uint64>(file->fileSize())
            && sameFileDate(file->utcFileDate(), it->mtime, isLocalTimeVolume(it->directory))) {
            adoptDiskDate(file, it->mtime);
            if (needsEd2kHash(file))   // stays shared on ed3k meanwhile, hashed in step 4
                ed2kDue.emplace_back(it.key(), *it);
            onDisk.erase(it);
            return;
        }
        if (!keep.contains(key))
            leaving.push_back(file);
    };
    if (full)
        forEach(judge);
    else
        forEachFileIn(scope, judge);

    // Remembered as a copy of a shared file, and not changed since
    const auto isKnownCopy = [&](const QString& key, const DiskEntry& entry) {
        const auto dup = m_duplicates.constFind(key);
        return dup != m_duplicates.constEnd() && dup->size == entry.size
            && sameFileDate(dup->mtime, entry.mtime, isLocalTimeVolume(entry.directory));
    };

    // 3. One file went and one came with the same size and date, and nothing else
    // fits: it was renamed. Keep the record and its hash.
    int relocated = 0;
    if (!leaving.empty() && !onDisk.isEmpty()) {
        using Stamp = std::pair<uint64, time_t>;
        std::map<Stamp, std::vector<KnownFile*>> gone;
        for (KnownFile* file : leaving)
            if (!present.contains(pathKey(file->filePath())))
                gone[{static_cast<uint64>(file->fileSize()), file->utcFileDate()}].push_back(file);
        std::map<Stamp, std::vector<QString>> came;
        for (auto it = onDisk.constBegin(); it != onDisk.constEnd(); ++it) {
            const auto goneIt = gone.find(Stamp{it->size, it->mtime});
            if (goneIt == gone.end())
                continue;
            // a copy beside it (hard link, cp -p) was there before, it did not come (#372)
            if (isKnownCopy(it.key(), *it))
                continue;
            // A known file of that name, size and date joins by itself below — unless
            // it is the very file that went: same name in another directory is a move.
            KnownFile* known = m_knownFiles
                ? m_knownFiles->findKnownFile(it->filename, it->mtime, it->size) : nullptr;
            if (known && std::ranges::find(goneIt->second, known) == goneIt->second.end())
                continue;
            came[{it->size, it->mtime}].push_back(it.key());
        }
        for (const auto& [stamp, keys] : came) {
            const auto& files = gone[stamp];
            if (keys.size() != 1 || files.size() != 1)
                continue;
            relocateFile(files.front(), onDisk.value(keys.front()));
            std::erase(leaving, files.front());
            onDisk.remove(keys.front());
            ++relocated;
        }
    }

    for (KnownFile* file : leaving)
        removeFile(file);

    // 4. What is new: known files join at once, the rest go to hashing.
    const bool coldStart = full && m_knownFiles && m_knownFiles->count() == 0;
    int joined = 0;
    std::vector<UnknownFileEntry> toHash;
    QSet<QString> wantedUnknown;
    // Not a known file: wanted, and hashed unless it failed before or is still settling
    const auto considerUnknown = [&](const QString& key, const DiskEntry& entry) {
        wantedUnknown.insert(key);

        if (const auto failure = m_hashFailures.find(key); failure != m_hashFailures.end()) {
            const bool same = failure->size == entry.size && failure->mtime == entry.mtime;
            if (!failure->givenUp || same)
                return;   // a retry is on its way, or nothing changed since we gave up
            m_hashFailures.erase(failure);
        }

        // Written a moment ago, probably still being written: look again later
        // rather than hash a file that is not all there.
        if (m_settleSecs > 0 && entry.mtime <= now && now - entry.mtime < m_settleSecs) {
            m_settleDirs.insert(entry.directory, now + kSettleRecheckSecs);
            return;
        }

        toHash.push_back({entry.directory, entry.filename, entry.sharedDirectory, key,
                          entry.size, entry.mtime, volumeKeyFor(entry.directory)});
    };
    // A copy that was moved or renamed (#372): it has no record in known.met to be found
    // by. Same rules as for a shared file: name, size and date, or the only one that went
    // and came with that size and date. Indexed at the first file nobody knows.
    using CopyStamp = std::pair<uint64, time_t>;
    struct CopiesOfStamp {
        std::vector<DuplicateFile> copies;
        int came = 0;   // files on disk not known as a copy
    };
    std::optional<std::map<CopyStamp, CopiesOfStamp>> copyIndex;
    const auto findMovedCopy = [&](const DiskEntry& entry) -> std::optional<DuplicateFile> {
        if (m_duplicates.isEmpty())
            return std::nullopt;
        if (!copyIndex) {
            copyIndex.emplace();
            for (const DuplicateFile& dup : std::as_const(m_duplicates))
                (*copyIndex)[{dup.size, dup.mtime}].copies.push_back(dup);
            for (auto it = onDisk.constBegin(); it != onDisk.constEnd(); ++it)
                if (const auto at = copyIndex->find({it->size, it->mtime});
                    at != copyIndex->end() && !isKnownCopy(it.key(), *it))
                    ++at->second.came;
        }
        const auto at = copyIndex->find({entry.size, entry.mtime});
        if (at == copyIndex->end())
            return std::nullopt;
        const DuplicateFile* named = nullptr;
        const DuplicateFile* went = nullptr;
        int goneCount = 0;
        for (const DuplicateFile& dup : at->second.copies) {
            const QFileInfo fi(dup.path);   // path strings only, no stat
            if (fi.fileName().compare(entry.filename, Qt::CaseInsensitive) == 0) {
                if (named && named->fileHash != dup.fileHash)
                    return std::nullopt;   // two contents fit
                named = &dup;
            }
            if (!present.contains(pathKey(dup.path)) && (full || scope.contains(pathKey(fi.absolutePath())))) {
                went = &dup;
                ++goneCount;
            }
        }
        if (named)
            return *named;
        if (goneCount == 1 && at->second.came == 1)
            return *went;
        return std::nullopt;
    };
    std::vector<decltype(onDisk.constBegin())> copies;
    for (auto it = onDisk.constBegin(); it != onDisk.constEnd(); ++it) {
        const QString& key = it.key();
        const DiskEntry& entry = *it;

        if (KnownFile* existing = m_knownFiles
                ? m_knownFiles->findKnownFile(entry.filename, entry.mtime, entry.size,
                                              isLocalTimeVolume(entry.directory)) : nullptr) {
            // Another path with the same name, size and date as a shared file is not
            // allowed to pull that file's record over to itself.
            if (isFilePtrInList(existing))
                continue;
            if (joinKnownFile(existing, key, entry))
                ++joined;
            if (needsEd2kHash(existing))
                considerUnknown(key, entry);   // stays shared on ed3k meanwhile
            continue;
        }

        // A copy of a shared file: judged once every known file has joined, as its
        // original may come later in this loop (first scan after a restart)
        if (isKnownCopy(key, entry)) {
            copies.push_back(it);
            continue;
        }
        m_duplicates.remove(key);
        if (std::optional<DuplicateFile> moved = findMovedCopy(entry)) {
            moved->path = entry.directory + u'/' + entry.filename;
            m_duplicates.insert(key, *std::move(moved));
            copies.push_back(it);
            continue;
        }

        considerUnknown(key, entry);
    }
    // Nothing new to learn from a copy while its original stays shared
    for (const auto& it : copies) {
        const auto dup = m_duplicates.constFind(it.key());
        const QByteArray fileHash = dup->fileHash;
        if (getFileByID(reinterpret_cast<const uint8*>(fileHash.constData())))
            continue;
        m_duplicates.erase(dup);
        // was: always hashed again, each time a folder with originals was unshared (#372)
        if (takeOverRecord(fileHash, it.key(), *it))
            ++joined;
        else
            considerUnknown(it.key(), *it);
    }
    for (const auto& [key, entry] : ed2kDue)
        considerUnknown(key, entry);
    orderForHashing(toHash, coldStart);

    // 5. The hash queue: what is no longer wanted leaves it, what is new joins it.
    // The file on the worker is left to finish.
    {
        QMutexLocker hashLocker(&m_hashMutex);
        QSet<QString> waiting;
        for (auto& [worker, queue] : m_waitingForHash) {
            HashTally& tally = m_hashTally[worker];
            std::erase_if(queue, [&](const UnknownFileEntry& e) {
                const bool inScope = full || scope.contains(pathKey(e.directory));
                if (!inScope || wantedUnknown.contains(e.key))
                    return false;
                tally.waiting -= hashWork(e.size);
                return true;
            });
            for (const UnknownFileEntry& e : queue)
                waiting.insert(e.key);
        }
        for (UnknownFileEntry& e : toHash)
            if (!waiting.contains(e.key) && !m_hashing.contains(e.key))
                queueForHash(std::move(e));
        hashNextFile();
    }

    if (full) {
        // Part files are shared files too (MFC re-adds them from inside
        // FindSharedFiles, srchybrid/SharedFileList.cpp:551); a no-op for those present.
        if (theApp.downloadQueue)
            theApp.downloadQueue->addPartFilesToShare();
        m_keywords.purgeUnreferencedKeywords();
        m_hashFailures.removeIf([&](const auto& it) { return !present.contains(it.key()); });
        // One in a folder not shared now stays while its content is known: shared again
        // it is not hashed again (#372)
        QSet<QString> rootKeys;
        for (const QString& dir : roots)
            rootKeys.insert(pathKey(dir));
        m_duplicates.removeIf([&](const auto& it) {
            if (present.contains(it.key()))
                return false;
            return !m_knownFiles || rootKeys.contains(pathKey(QFileInfo(it->path).absolutePath()))
                || !m_knownFiles->findKnownFileByID(reinterpret_cast<const uint8*>(it->fileHash.constData()));
        });
    }

    if (m_watcher)
        m_watcher->setRoots(watchRoots(roots));

    if (joined > 0 || relocated > 0 || !leaving.empty() || !toHash.empty())
    {
        // a few folders by name: a new folder tree can bring hundreds
        constexpr qsizetype kNamed = 3;
        QString in;
        if (!full) {
            in = QStringLiteral(" in ") + onlyDirs.first(std::min(kNamed, onlyDirs.size())).join(QStringLiteral(", "));
            if (onlyDirs.size() > kNamed)
                in += QStringLiteral(" and %1 more folder(s)").arg(onlyDirs.size() - kNamed);
        }
        logInfo(QStringLiteral("Shared files%1: %2 joined, %3 left, %4 renamed, %5 to hash (%6 ms)")
                    .arg(argStr(in),
                         argStr(joined), argStr(leaving.size()), argStr(relocated), argStr(toHash.size()),
                         argStr(took.elapsed())));
    }
    emit scanned(full);
}

QString SharedFileList::heldPath(const QString& key, const QString& path) const
{
    const auto it = m_singleSharedFiles.constFind(PathId::of(key));
    return it != m_singleSharedFiles.cend() && *it == path ? *it : path;
}

bool SharedFileList::joinKnownFile(KnownFile* file, const QString& key, const DiskEntry& entry)
{
    adoptDiskDate(file, entry.mtime);
    file->setPath(entry.directory);
    file->setFilePath(heldPath(key, entry.directory + u'/' + entry.filename));
    if (!entry.sharedDirectory.isEmpty())
        file->setSharedDirectory(entry.sharedDirectory);
    // Through the front door: writing m_map here would skip the duplicate
    // check, the collection detection and addKeywords() — which is why a
    // re-scanned known file used to be invisible to Kad keyword publishing.
    return safeAddKFile(file);
}

bool SharedFileList::takeOverRecord(const QByteArray& fileHash, const QString& key, const DiskEntry& entry)
{
    KnownFile* file = m_knownFiles && fileHash.size() == 16
        ? m_knownFiles->findKnownFileByID(reinterpret_cast<const uint8*>(fileHash.constData())) : nullptr;
    // ed3k-only or hashed before the boundary-part fix: still to be read for eD2K
    if (!file || file->isPartFile() || file->isEd3kOnly()
        || static_cast<uint64>(file->fileSize()) != entry.size
        || !file->fileIdentifier().hasExpectedMD4HashCount())
        return false;

    // Shared again the original is the copy; the record has one name only
    if (const QString oldPath = file->filePath(); !oldPath.isEmpty() && pathKey(oldPath) != key)
        m_duplicates.insert(pathKey(oldPath), {oldPath, entry.size, file->utcFileDate(), fileHash});

    if (file->fileName() != entry.filename)
        file->setFileName(entry.filename);
    file->setSharedDirectory(entry.sharedDirectory);
    m_knownFiles->markDirty();
    return joinKnownFile(file, key, entry);
}

void SharedFileList::joinKnownEarly(const DirListings& listings)
{
    // Known files of a volume that answered while another still spins up: shared
    // now, not when the slowest disk is done. Only joins; what leaves, moves or
    // needs hashing is the full pass's business, which finds these in place.
    if (!m_knownFiles)
        return;
    QHash<QString, DiskEntry> onDisk;
    for (const auto& [dir, listing] : listings)
        addListed(listing, onDisk);
    int joined = 0;
    for (auto it = onDisk.cbegin(); it != onDisk.cend(); ++it) {
        const DiskEntry& entry = *it;
        KnownFile* existing = m_knownFiles->findKnownFile(entry.filename, entry.mtime, entry.size,
                                                          isLocalTimeVolume(entry.directory));
        if (existing && !isFilePtrInList(existing) && joinKnownFile(existing, it.key(), entry))
            ++joined;
    }
    if (joined == 0)
        return;
    logInfo(QStringLiteral("Shared files: %1 joined from %2 folder(s) before slower drives answered")
                .arg(argStr(joined), argStr(listings.size())));
}

bool SharedFileList::needsEd2kHash(const KnownFile* file)
{
    return file && file->isEd3kOnly() && !thePrefs.disableEd2k();
}

void SharedFileList::adoptDiskDate(KnownFile* file, time_t onDisk)
{
    // Matched across a rounding step or a DST hour (sameFileDate()): take the date
    // the disk reports now, so the next scan compares exactly.
    if (file->utcFileDate() == onDisk)
        return;
    file->setUtcFileDate(onDisk);
    if (m_knownFiles)
        m_knownFiles->markDirty();
}

void SharedFileList::relocateFile(KnownFile* file, const DiskEntry& entry)
{
    const QString oldPath = file->filePath();
    removeKeywords(file);
    if (file->fileName() != entry.filename)
        file->setFileName(entry.filename);
    file->setPath(entry.directory);
    file->setFilePath(entry.directory + u'/' + entry.filename);
    file->setSharedDirectory(entry.sharedDirectory);
    addKeywords(file);
    refreshDirectoryOf(file);
    emit fileRelocated(file, oldPath);
}

void SharedFileList::stepDeferredScans()
{
    const time_t now = std::time(nullptr);

    if (!m_volumeHolds.isEmpty()) {
        QMutexLocker hashLocker(&m_hashMutex);
        bool resumed = false;
        for (auto it = m_volumeHolds.begin(); it != m_volumeHolds.end(); ++it) {
            if (it->resumeAt == 0 || it->resumeAt > now)
                continue;
            it->resumeAt = 0;
            it->okSinceResume = false;   // until a file is read OK
            resumed = true;
            logInfo(QStringLiteral("Hashing on network volume %1: trying again").arg(it.key()));
        }
        if (resumed)
            hashNextFile();
    }

    if (!m_hashFailures.isEmpty()) {
        QMutexLocker hashLocker(&m_hashMutex);
        for (HashFailure& failure : m_hashFailures) {
            if (failure.givenUp || failure.queued || failure.retryAt == 0 || failure.retryAt > now)
                continue;
            failure.queued = true;
            failure.retryAt = 0;
            UnknownFileEntry entry = failure.entry;
            if (entry.volume.isEmpty())
                entry.volume = volumeKeyFor(entry.directory);
            queueForHash(std::move(entry));
        }
        hashNextFile();
    }

    QStringList due;
    for (auto it = m_settleDirs.begin(); it != m_settleDirs.end(); ) {
        if (it.value() <= now) {
            due.append(it.key());
            it = m_settleDirs.erase(it);
        } else {
            ++it;
        }
    }
    for (const QString& dir : due)
        rescanDirectory(dir);
}

void SharedFileList::noteFileChanged(const uint8* fileHash)
{
    emit fileChanged(QByteArray(reinterpret_cast<const char*>(fileHash), 16));
}

void SharedFileList::noteFileRelocated(KnownFile* file, const QString& oldPath)
{
    emit fileRelocated(file, oldPath);
}

void SharedFileList::forEachFile(const std::function<void(KnownFile*)>& callback) const
{
    forEach(callback);
}

void SharedFileList::forEachFileIn(const QSet<QString>& dirKeys, const std::function<void(KnownFile*)>& callback) const
{
    std::unordered_map<QString, bool, DirHash, std::equal_to<>> wanted;   // per folder as spelled
    forEach([&](KnownFile* file) {
        if (!file)
            return;
        const QString& path = file->filePath();
        qsizetype slash = path.lastIndexOf(u'/');
#ifdef Q_OS_WIN
        slash = std::max(slash, path.lastIndexOf(u'\\'));
#endif
        const QStringView dir = QStringView(path).left(std::max<qsizetype>(slash, 0));
        auto it = wanted.find(dir);
        if (it == wanted.end())
            it = wanted.emplace(dir.toString(), dirKeys.contains(pathKey(dir.toString()))).first;
        if (it->second)
            callback(file);
    });
}

int SharedFileList::getHashingCount() const
{
    QMutexLocker hashLocker(&m_hashMutex);
    return static_cast<int>(waitingForHashCount() + static_cast<size_t>(m_hashing.size()))
           + m_fullRehashLeft.load(std::memory_order_relaxed);
}

HashProgress SharedFileList::hashProgress() const
{
    HashProgress progress;
    progress.files = getHashingCount();
    QMutexLocker hashLocker(&m_hashMutex);
    for (const auto& [worker, tally] : m_hashTally) {
        uint64 left = tally.waiting + tally.fullRehash;
        for (const Hashing& h : m_hashing)
            if (h.worker == worker)
                left += hashWork(h.entry.size);
        // the file being read; it may have grown since it was queued
        const uint64 reading = std::min(worker->bytesRead(), left);
        progress.disks.push_back({worker, tally.done + reading, left - reading});
    }
    return progress;
}

std::vector<SharedFileList::HashQueueRow> SharedFileList::hashQueue(size_t limit) const
{
    std::vector<HashQueueRow> rows;
    const auto full = [&] { return rows.size() >= limit; };
    const auto pathOf = [](const QString& dir, const QString& name) { return dir + u'/' + name; };
    QHash<HashingThread*, QString> reading;
    for (HashingThread* worker : m_hashWorkers)
        if (QString path = worker->currentPath(); !path.isEmpty())
            reading.insert(worker, std::move(path));

    // a full rehash: busy files first, then the rest
    for (auto it = m_fullRehash.busy.cbegin(); it != m_fullRehash.busy.cend() && !full(); ++it) {
        const QString path = pathOf(it->directory, it->filename);
        const bool now = reading.value(it.key()) == path;
        rows.push_back({path, it->size, now ? std::min(it.key()->bytesRead(), it->size) : 0,
                        now ? HashQueueRow::Reading : HashQueueRow::FullRehash});
    }

    QMutexLocker hashLocker(&m_hashMutex);
    std::vector<HashQueueRow> onWorker;
    for (const Hashing& h : m_hashing) {
        const QString path = pathOf(h.entry.directory, h.entry.filename);
        if (h.worker && reading.value(h.worker) == path) {
            if (!full())
                rows.push_back({path, h.entry.size, std::min(h.worker->bytesRead(), h.entry.size),
                                HashQueueRow::Reading});
        } else {
            onWorker.push_back({path, h.entry.size, 0, HashQueueRow::OnWorker});
        }
    }
    for (HashQueueRow& row : onWorker) {
        if (full())
            break;
        rows.push_back(std::move(row));
    }
    for (const auto& [worker, queue] : m_waitingForHash)
        for (const UnknownFileEntry& entry : queue) {
            if (full())
                return rows;
            rows.push_back({pathOf(entry.directory, entry.filename), entry.size, 0, HashQueueRow::Waiting});
        }
    hashLocker.unlock();
    for (const auto& queue : m_fullRehash.waiting)
        for (const FullRehashItem& item : queue) {
            if (full())
                return rows;
            rows.push_back({pathOf(item.directory, item.filename), item.size, 0, HashQueueRow::FullRehash});
        }
    return rows;
}

int SharedFileList::failedHashCount() const
{
    return static_cast<int>(std::ranges::count_if(
        m_hashFailures, [](const HashFailure& failure) { return failure.givenUp; }));
}

int SharedFileList::pausedHashVolumes() const
{
    QMutexLocker hashLocker(&m_hashMutex);
    return static_cast<int>(std::ranges::count_if(
        m_volumeHolds, [](const VolumeHold& hold) { return hold.resumeAt != 0; }));
}

int SharedFileList::retryFailedHashes()
{
    const time_t now = std::time(nullptr);
    int count = 0;
    for (HashFailure& failure : m_hashFailures) {
        if (!failure.givenUp)
            continue;
        failure.givenUp = false;
        failure.attempts = 0;
        failure.volumeHeld = false;
        failure.queued = false;
        failure.retryAt = now;   // queued by stepDeferredScans()
        failure.entry.size = failure.size;
        ++count;
    }
    if (count == 0)
        return 0;
    logInfo(QStringLiteral("Hashing %1 failed files again").arg(count));
    saveHashFailures();
    stepDeferredScans();
    return count;
}

// ---------------------------------------------------------------------------
// nextDueFile — round-robin pick for Kad publishing
// ---------------------------------------------------------------------------

KnownFile* SharedFileList::nextDueFile(PublishCursor& cursor, const std::function<bool(KnownFile*)>& due)
{
    // due() marks the file as published when it says yes, so it may only be asked
    // until the first yes. Two walks, each file asked at most once: from after the
    // cursor to the end, then from begin() up to it.
    QMutexLocker locker(&m_mutex);
    auto start = m_map.begin();
    if (cursor) {
        if (const auto it = m_map.find(*cursor); it != m_map.end())
            start = std::next(it);
    }
    const auto pick = [&](auto from, auto to) -> KnownFile* {
        for (auto it = from; it != to; ++it) {
            if (it->second && due(it->second)) {
                cursor = it->first;
                return it->second;
            }
        }
        return nullptr;
    };
    if (KnownFile* file = pick(start, m_map.end()))
        return file;
    return pick(m_map.begin(), start);
}

// ---------------------------------------------------------------------------
// rebuildMetaData — re-read media tags, a slice per tick
// ---------------------------------------------------------------------------

int SharedFileList::rebuildMetaData()
{
    m_metaRebuildQueue.clear();
    forEach([this](KnownFile* file) {
        if (file && !file->isPartFile())
            m_metaRebuildQueue.emplace_back(file->fileHash());
    });
    m_metaRebuildTotal = static_cast<int>(m_metaRebuildQueue.size());
    if (m_metaRebuildTotal > 0)
        logInfo(QStringLiteral("Rebuilding meta data of %1 shared files").arg(m_metaRebuildTotal));
    return m_metaRebuildTotal;
}

void SharedFileList::stepMetaDataRebuild()
{
    if (m_metaReadBusy)
        return;
    if (m_metaRebuildQueue.empty()) {
        finishMetaDataRebuild();
        return;
    }

    // was: read here under a 50 ms budget: one NAS open blocked the core for seconds (#200).
    // A batch per job keeps the pool from a task per file of a big share
    constexpr std::size_t kBatch = 32;
    std::vector<std::pair<MD4Key, QString>> batch;
    while (!m_metaRebuildQueue.empty() && batch.size() < kBatch) {
        const MD4Key key = m_metaRebuildQueue.back();
        m_metaRebuildQueue.pop_back();
        // Looked up again: the file may have left the share since it was queued.
        if (KnownFile* file = getFileByID(key.data.data()); file && !file->isPartFile())
            batch.emplace_back(key, file->filePath());
    }
    if (batch.empty()) {
        finishMetaDataRebuild();
        return;
    }
    m_metaReadBusy = true;
    QThreadPool::globalInstance()->start([self = QPointer<SharedFileList>(this), batch = std::move(batch)] {
        std::vector<KnownFile::MetaDataRead> reads;
        reads.reserve(batch.size());
        for (const auto& [key, path] : batch) {
            if (shuttingDown())
                return;   // read again next start
            reads.push_back(KnownFile::readMetaData(path));
        }
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, batch, reads = std::move(reads)] {
            if (!self)
                return;
            self->m_metaReadBusy = false;
            for (std::size_t i = 0; i < batch.size(); ++i) {
                // gone, or moved meanwhile: its read is of another file
                KnownFile* file = self->getFileByID(batch[i].first.data.data());
                if (file && !file->isPartFile() && file->filePath() == batch[i].second)
                    file->applyMetaData(reads[i]);
            }
            self->stepMetaDataRebuild();
        });
    });
}

void SharedFileList::finishMetaDataRebuild()
{
    if (m_metaRebuildTotal == 0)
        return;
    logInfo(QStringLiteral("Meta data of %1 shared files rebuilt").arg(m_metaRebuildTotal));
    m_metaRebuildTotal = 0;
    if (m_knownFiles)
        m_knownFiles->save();
}

// ---------------------------------------------------------------------------
// rehashAllFiles — rebuild known.met from a fresh hash of every shared file
// ---------------------------------------------------------------------------

int SharedFileList::rehashAllFiles()
{
    if (m_fullRehash.active)
        return -1;

    std::vector<FullRehashItem> items;
    forEach([&items](KnownFile* file) {
        // ed3k-only: no MD4/AICH to rebuild
        if (!file || file->isPartFile() || file->isEd3kOnly() || file->filePath().isEmpty())
            return;
        const QFileInfo fi(file->filePath());
        items.push_back({MD4Key(file->fileHash()), fi.absolutePath(), fi.fileName(),
                         file->sharedDirectory(), static_cast<uint64>(file->fileSize())});
    });
    if (items.empty()) {
        logInfo(QStringLiteral("Rehash all files: nothing shared"));
        return 0;
    }

    // Path order: files of one directory lie together on disk
    std::ranges::sort(items, [](const FullRehashItem& a, const FullRehashItem& b) {
        return std::tie(a.directory, a.filename) < std::tie(b.directory, b.filename);
    });

    m_fullRehash = {};
    m_fullRehash.active = true;
    m_fullRehash.total = static_cast<int>(items.size());
    {
        QMutexLocker hashLocker(&m_hashMutex);
        startHashRunIfIdle();
    }
    for (FullRehashItem& item : items) {
        const QString volume = volumeKeyFor(item.directory);
        HashingThread* worker = nullptr;
        {
            QMutexLocker hashLocker(&m_hashMutex);
            worker = workerFor(volume);
            m_hashTally[worker].fullRehash += hashWork(item.size);
        }
        m_fullRehash.waiting[worker].push_back(std::move(item));
    }
    m_fullRehashLeft.store(m_fullRehash.total, std::memory_order_relaxed);

    logInfo(QStringLiteral("Rehashing all %1 shared files; known.met is replaced when done")
                .arg(m_fullRehash.total));
    feedFullRehash();
    return m_fullRehash.total;
}

void SharedFileList::feedFullRehash()
{
    // One file per worker at a time: new files to share are not held up behind
    // the whole pass, they queue behind one file at most.
    for (auto it = m_fullRehash.waiting.begin(); it != m_fullRehash.waiting.end(); ) {
        HashingThread* worker = it.key();
        if (it->empty()) {
            it = m_fullRehash.waiting.erase(it);
            continue;
        }
        if (!m_fullRehash.busy.contains(worker)) {
            FullRehashItem item = std::move(it->front());
            it->pop_front();
            HashingThread::Job job;
            job.directory = item.directory;
            job.filename = item.filename;
            job.sharedDirectory = item.sharedDirectory;
            job.fullRehash = true;
            m_fullRehash.busy.insert(worker, std::move(item));
            worker->enqueue(std::move(job));
        }
        ++it;
    }

    if (m_fullRehash.active && m_fullRehash.busy.isEmpty() && m_fullRehash.waiting.isEmpty())
        finishFullRehash();
}

void SharedFileList::onFullRehashDone(KnownFile* fresh, const QString& directory,
                                      const QString& filename, bool changed)
{
    std::optional<FullRehashItem> done;
    for (auto it = m_fullRehash.busy.begin(); it != m_fullRehash.busy.end(); ++it) {
        if (it->directory == directory && it->filename == filename) {
            done = std::move(*it);
            {
                QMutexLocker hashLocker(&m_hashMutex);
                HashTally& tally = m_hashTally[it.key()];
                tally.fullRehash -= hashWork(done->size);
                tally.done += hashWork(done->size);
            }
            m_fullRehash.busy.erase(it);
            break;
        }
    }
    if (!done) {
        delete fresh;   // not from the running pass
        return;
    }
    m_fullRehashLeft.fetch_sub(1, std::memory_order_relaxed);

    if (!fresh) {
        // Changed or gone since the pass started: the next scan deals with it
        if (changed)   // includes gone (worker checked)
            ++m_fullRehash.skipped;
        else
            m_fullRehash.unreadable.push_back(std::move(*done));
    } else {
        // Same content and AICH hash: the record stays as it is
        const KnownFile* old = getFileByID(done->oldHash.data.data());
        const bool sameAich = old && old->fileIdentifier().hasAICHHash()
                              && fresh->fileIdentifier().hasAICHHash()
                              && old->fileIdentifier().getAICHHash()
                                     == fresh->fileIdentifier().getAICHHash();
        if (md4equ(fresh->fileHash(), done->oldHash.data.data())
            && (sameAich || !fresh->fileIdentifier().hasAICHHash())) {
            ++m_fullRehash.unchanged;
            delete fresh;
        } else {
            m_fullRehash.changed.emplace_back(std::move(*done), fresh);
        }
    }

    feedFullRehash();
}

void SharedFileList::finishFullRehash()
{
    FullRehash pass = std::exchange(m_fullRehash, {});
    m_fullRehashLeft.store(0, std::memory_order_relaxed);

    // The record shared from that path when the pass started, if it still is
    const auto stillShared = [this](const FullRehashItem& item) -> KnownFile* {
        KnownFile* old = getFileByID(item.oldHash.data.data());
        if (!old || old->isPartFile()
            || pathKey(old->filePath()) != pathKey(item.directory + u'/' + item.filename))
            return nullptr;
        return old;
    };

    int updated = 0;
    int dropped = 0;
    for (auto& [item, fresh] : pass.changed) {
        KnownFile* old = stillShared(item);
        if (!old) {
            delete fresh;
            ++pass.skipped;
            continue;
        }
        if (!md4equ(fresh->fileHash(), old->fileHash())) {
            // The same content is shared from another path already
            if (const KnownFile* dup = getFileByID(fresh->fileHash())) {
                logWarning(QStringLiteral("Rehash: %1 changed and now has the same content as %2, "
                                          "no longer shared")
                               .arg(old->filePath(), dup->filePath()));
                delete fresh;
                dropSharedRecord(old);
                ++dropped;
                continue;
            }
            logWarning(QStringLiteral("Rehash: content of %1 changed, shared under its new hash")
                           .arg(old->filePath()));
        }
        replaceSharedRecord(old, fresh);
        ++updated;
    }

    for (const FullRehashItem& item : pass.unreadable) {
        KnownFile* old = stillShared(item);
        if (!old) {
            ++pass.skipped;
            continue;
        }
        logWarning(QStringLiteral("Rehash: cannot read %1, no longer shared").arg(old->filePath()));
        dropSharedRecord(old);
        ++dropped;
    }

    if (m_knownFiles)
        m_knownFiles->save();
    logInfo(QStringLiteral("known.met rebuilt: %1 files rehashed, %2 unchanged, %3 updated, "
                           "%4 unshared, %5 skipped")
                .arg(pass.total).arg(pass.unchanged).arg(updated).arg(dropped).arg(pass.skipped));

    // Unshared files go through the usual hashing again, with its retries
    if (dropped > 0)
        reload();
}

void SharedFileList::replaceSharedRecord(KnownFile* old, KnownFile* fresh)
{
    // The user's settings follow the file, whatever its content is now
    fresh->setUpPriorityFromTag(old->upPriorityTagValue());
    fresh->setPowerShareOverride(old->powerShareOverride());
    fresh->setCategory(old->category());
    if (fresh->isAutoUpPriority())
        fresh->updateAutoUpPriority();
    if (!md4equ(fresh->fileHash(), old->fileHash())) {
        // fileinfo.ini keys them by hash
        if (const QString comment = old->getFileComment(); !comment.isEmpty())
            fresh->setFileComment(comment);
        if (const uint32 rating = old->getFileRating(); rating != 0)
            fresh->setFileRating(rating);
    }

    removeFile(old);
    if (m_knownFiles && !m_knownFiles->replaceRecord(old, fresh)) {
        // old was not a known record: keep it alive, add fresh beside it
        m_knownFiles->safeAddKFile(fresh);
    }
    safeAddKFile(fresh);
}

void SharedFileList::dropSharedRecord(KnownFile* old)
{
    removeFile(old);
    if (m_knownFiles)
        m_knownFiles->dropRecord(old);
}

// ---------------------------------------------------------------------------
// warmContainerChecks — settle fake-file verdicts a slice at a time
// ---------------------------------------------------------------------------

void SharedFileList::warmContainerChecks()
{
    if (m_containerSweepIdle || m_containerReadBusy)
        return;

    // A verdict costs one open + 512-byte read, only for the ~20 media extensions
    // expectedContainer() promises anything about, and only once: known.met keeps it.
    // was: read here under a 15 ms budget: one NAS open blocked the core for seconds (#200).
    constexpr size_t kSliceFiles = 512;
    constexpr size_t kReadBatch = 64;

    // Collect under the map lock, settle outside it: forEach() holds the lock for the
    // whole callback. Raw pointers across the release are safe because files join and
    // leave the share on this same thread.
    std::vector<KnownFile*> pending;
    pending.reserve(kSliceFiles);
    size_t unresolved = 0;
    forEach([&](KnownFile* file) {
        if (!file || file->containerCheckResolved())
            return;
        if (unresolved++ < m_containerSweepSkip)
            return;
        if (pending.size() < kSliceFiles)
            pending.push_back(file);
    });

    if (pending.empty()) {
        // Nothing left, or we stepped past the end of the ones that refuse to answer.
        m_containerSweepIdle = (m_containerSweepSkip == 0);
        m_containerSweepSkip = 0;
        if (m_containerSweepNewVerdicts && m_knownFiles)
            m_knownFiles->markDirty();
        m_containerSweepNewVerdicts = false;
        return;
    }

    // Settle by name and find the bytes here (no disk), read on the pool.
    ContainerReadBatch batch;
    for (auto* file : pending) {
        ++batch.tried;
        if (file->settleContainerCheckByName()) {
            noteFileChanged(file->fileHash());
        } else if (auto src = file->containerHeadSource()) {
            batch.items.push_back({MD4Key(file->fileHash()), file, file->fileName(), std::move(*src), {}});
            if (batch.items.size() >= kReadBatch)
                break;
        } else {
            ++batch.stillUnresolved;   // part file, first part not there yet
        }
    }
    if (batch.items.empty()) {
        finishContainerSlice(batch.tried, batch.stillUnresolved);
        return;
    }

    m_containerReadBusy = true;
    QThreadPool::globalInstance()->start([self = QPointer<SharedFileList>(this), batch = std::move(batch)]() mutable {
        for (auto& item : batch.items) {
            if (shuttingDown())
                return;   // a head not read would count as no container
            item.head = ShareableFile::readContainerHead(item.source);
        }
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, batch = std::move(batch)] {
            if (self)
                self->applyContainerReads(batch);
        });
    });
}

// ---------------------------------------------------------------------------
// offeredTags (private)
// ---------------------------------------------------------------------------

std::vector<Tag> SharedFileList::offeredTags(KnownFile& file, const Server* srv)
{
    return offeredTagsFor(file, srv, false, 0);
}

std::vector<Tag> SharedFileList::offeredTagsForClient(KnownFile& file, uint32 emuleVersion)
{
    return offeredTagsFor(file, nullptr, true, emuleVersion);
}

std::vector<Tag> SharedFileList::offeredTagsFor(KnownFile& file, const Server* srv,
                                                bool forClient, uint32 emuleVersion)
{
    std::vector<Tag> tags;
    tags.emplace_back(FT_FILENAME, file.fileName());

    const auto sz = static_cast<uint64>(file.fileSize());
    tags.emplace_back(FT_FILESIZE, static_cast<uint32>(sz & 0xFFFFFFFF));
    if (file.isLargeFile())
        tags.emplace_back(FT_FILESIZE_HI, static_cast<uint32>(sz >> 32));

    // Archives and CD images are published as "Pro"; servers that take an integer
    // type get one where there is one. MFC SharedFileList.cpp:967-985.
    const ED2KFileType typeId = getED2KFileTypeID(file.fileName());
    const ED2KFileType searchId = ed2kFileTypeSearchID(typeId);
    if (srv && (srv->tcpFlags() & SrvTcpFlag::TypeTagInteger) && searchId != ED2KFileType::Any) {
        tags.emplace_back(FT_FILETYPE, static_cast<uint32>(searchId));
    } else if (const QString term = ed2kFileTypeSearchTerm(typeId); !term.isEmpty()) {
        tags.emplace_back(FT_FILETYPE, term);
    }

    // A client gets the rating as a server would relay it, 0-255 (MFC :953-965).
    if (file.getFileRating() > 0)
        tags.emplace_back(FT_FILERATING, file.getFileRating() * (forClient ? 255 / 5 : 1));

    // Only clients that are no eMule still want the extension (MFC :989-995).
    if (forClient && emuleVersion == 0) {
        if (const QString ext = QFileInfo(file.fileName()).suffix().toLower(); !ext.isEmpty())
            tags.emplace_back(FT_FILEFORMAT, ext);
    }

    // Media tags, so the server can match the length / bitrate / codec constraints of
    // a search. Artist, album and title go to clients only. MFC SharedFileList.cpp:997-1056.
    if (file.metaDataVer() == 0)
        return tags;

    const bool newTags = srv && srv->supportsNewTags();
    static constexpr struct { bool toServer; uint8 id; const char* name; } kMediaTags[] = {
        {false, FT_MEDIA_ARTIST, FT_ED2K_MEDIA_ARTIST},
        {false, FT_MEDIA_ALBUM, FT_ED2K_MEDIA_ALBUM},
        {false, FT_MEDIA_TITLE, FT_ED2K_MEDIA_TITLE},
        {true, FT_MEDIA_LENGTH, FT_ED2K_MEDIA_LENGTH},
        {true, FT_MEDIA_BITRATE, FT_ED2K_MEDIA_BITRATE},
        {true, FT_MEDIA_CODEC, FT_ED2K_MEDIA_CODEC},
    };
    for (const auto& [toServer, id, name] : kMediaTags) {
        if (!forClient && !toServer)
            continue;
        const Tag* tag = file.getTag(id);
        if (!tag)
            continue;
        if (tag->isStr() && !tag->strValue().isEmpty()) {
            if (newTags)
                tags.emplace_back(id, tag->strValue());
            else
                tags.emplace_back(QByteArray(name), tag->strValue());
        } else if (tag->isInt() && tag->intValue() != 0) {
            const uint32 value = tag->intValue();
            if (id == FT_MEDIA_LENGTH && !(srv && srv->supportsZlib())
                && emuleVersion < makeClientVersion(0, 42, 4)) {
                // Servers and clients that old take the length as "h:mm:ss" text only.
                const QString text = value >= 3600
                    ? QStringLiteral("%1:%2:%3").arg(value / 3600)
                          .arg((value / 60) % 60, 2, 10, QChar(u'0')).arg(value % 60, 2, 10, QChar(u'0'))
                    : QStringLiteral("%1:%2").arg(value / 60).arg(value % 60, 2, 10, QChar(u'0'));
                tags.emplace_back(QByteArray(name), text);
            } else if (newTags) {
                tags.emplace_back(id, value);
            } else {
                tags.emplace_back(QByteArray(name), value);
            }
        }
    }
    return tags;
}

bool SharedFileList::canPublishToKad()
{
    if (!theApp.isFirewalled())
        return true;
    if (theApp.clientList && theApp.clientList->buddyStatus() == BuddyStatus::Connected)
        return true;
    if (kad::UDPFirewallTester::isOpenAndVerified())
        return true;
    // Not MFC: a public IPv6 is a way in for v6-capable peers
    return theApp.shouldAdvertisePublicIPv6();
}

// Not MFC, which starts one store per KADEMLIAPUBLISHTIME into 3 slots whatever the
// share size. A store search holds its slot some 25 s, so that keeps under 3,000
// files inside the KADEMLIAREPUBLISHTIMES window; the rest of a large share is
// published late or expired. The pace follows the share instead, one start/s per
// 18,000 files, up to 3 (54,000 files in 5 h) in 90 slots.
// Other nodes see no more of us per file: a search sends one PUBLISH_SOURCE_REQ to
// the ~10 nodes nearest that hash (their limit: 2-3/min per sender). First hops go
// to our own contacts; kad::OutboundGuard keeps each under its KADEMLIA2_REQ limit.
SharedFileList::PublishBudget SharedFileList::sourcePublishBudget(int sharedFiles)
{
    return publishBudget(sharedFiles, KADEMLIAREPUBLISHTIMES, 30, KADEMLIATOTALSTORESRC, 3, 90);
}

// Not MFC, which looks at one keyword per KADEMLIAPUBLISHTIME, due or not, into 3
// slots. A keyword store holds its slot up to 120 s (kSearchStoreKeywordLifetime),
// so that keeps a few thousand keywords published; a large share has tens of
// thousands. The pace follows the publishes due in 24 h, one per 150 files of a
// keyword. Each keyword lands on its own ~10 nodes, and a 150-file publish is 3
// PUBLISH_KEY_REQ per node against their limit of 4/min per sender.
SharedFileList::PublishBudget SharedFileList::keywordPublishBudget(int units)
{
    return publishBudget(units, KADEMLIAREPUBLISHTIMEK, 60, KADEMLIATOTALSTOREKEY, 2, 60);
}

// MFC SharedFileList.cpp:1314-1329, paced by sourcePublishBudget().
void SharedFileList::publishDueSource(time_t tProbe)
{
    auto* kad = kad::Kademlia::instance();
    if (!kad || tProbe < m_lastPublishKadSrc || tProbe < m_srcProbeRestUntil)
        return;
    const PublishBudget budget = sourcePublishBudget(getCount());
    // The counter is refreshed once a tick: count this probe's own starts on top
    uint32 running = kad->getTotalStoreSrc();
    if (running >= budget.maxSearches)
        return;

    m_lastPublishKadSrc = tProbe + budget.spacingSecs;
    for (int i = 0; i < budget.startsPerProbe && running < budget.maxSearches; ++i) {
        KnownFile* file = nextDueFile(m_currFileSrc, [at = m_publishStore.sourcesChangedAt()](KnownFile* f) { return f->publishSrc(at); });
        if (!file) {
            m_srcProbeRestUntil = tProbe + kPublishProbeRestSecs;
            return;
        }
        kad::UInt128 target;
        target.setValueBE(file->fileHash());
        auto* search = kad::SearchManager::prepareLookup(
                kad::SearchType::StoreFile, true, target);
        if (!search) {
            file->setLastPublishTimeKadSrc(0, 0);
        } else {
            ++running;
            search->setGUIName(file->fileName());
            kad::logKad(QStringLiteral("Kad: publishing source for %1").arg(file->fileName()));
        }
    }
}

// MFC SharedFileList.cpp:1331-1346.
void SharedFileList::publishDueNotes(time_t tProbe)
{
    auto* kad = kad::Kademlia::instance();
    if (!kad || kad->getTotalStoreNotes() >= KADEMLIATOTALSTORENOTES
        || tProbe < m_lastPublishKadNotes || tProbe < m_notesProbeRestUntil)
        return;

    m_lastPublishKadNotes = tProbe + KADEMLIAPUBLISHTIME;
    if (KnownFile* file = nextDueFile(m_currFileNotes, [](KnownFile* f) { return f->publishNotes(); })) {
        kad::UInt128 target;
        target.setValueBE(file->fileHash());
        auto* search = kad::SearchManager::prepareLookup(
                kad::SearchType::StoreNotes, true, target);
        if (!search) {
            file->setLastPublishTimeKadNotes(0);
        } else {
            search->setGUIName(file->fileName());
            kad::logKad(QStringLiteral("Kad: publishing comment/rating for %1").arg(file->fileName()));
        }
    } else {
        m_notesProbeRestUntil = tProbe + kPublishProbeRestSecs;
    }
}

// MFC SharedFileList.cpp:1254-1312, paced by keywordPublishBudget().
void SharedFileList::publishDueKeyword(time_t tProbe)
{
    auto* kad = kad::Kademlia::instance();
    if (!kad || tProbe < m_keywords.nextPublishTime() || tProbe < m_keyProbeRestUntil)
        return;
    const PublishBudget budget = keywordPublishBudget(m_keywords.publishUnits());
    uint32 running = kad->getTotalStoreKey();
    if (running >= budget.maxSearches)
        return;

    // Not-due keywords are skipped within the probe, not one per probe as in MFC.
    // Bounded: a keyword's first look may hash its file set (keywordIsDue).
    constexpr int kMaxLooksPerProbe = 2000;
    m_keywords.setNextPublishTime(tProbe + budget.spacingSecs);
    for (int i = 0; i < budget.startsPerProbe && running < budget.maxSearches; ++i) {
        PublishKeyword* kw = m_keywords.nextDueKeyword(
                kMaxLooksPerProbe, [&](PublishKeyword& k) { return keywordIsDue(k, tProbe); });
        if (!kw) {
            if (m_keywords.keywordCount() <= kMaxLooksPerProbe)
                m_keyProbeRestUntil = tProbe + kPublishProbeRestSecs;
            return;
        }

        // Overloaded keyword or one already searched for: due again next lap
        auto* search = kad::SearchManager::prepareLookup(
                kad::SearchType::StoreKeyword, false, kw->kadID());
        if (!search)
            continue;
        search->setGUIName(kw->keyword());

        // Up to 150 shared, complete files, then rotate past the ones looked at
        int added = 0;
        int looked = 0;
        {
            QMutexLocker locker(&m_mutex);
            for (KnownFile* file : kw->fileRefs()) {
                if (added >= PublishKeyword::kMaxFilesPerPublish)
                    break;
                ++looked;
                if (file->isPartFile() || !m_map.contains(MD4Key(file->fileHash())))
                    continue;
                kad::UInt128 fileID;
                fileID.setValueBE(file->fileHash());
                search->addFileID(fileID);
                ++added;
            }
        }

        if (added > 0) {
            kad::logKad(QStringLiteral("Kad: publishing keyword \"%1\" (%2 files)")
                            .arg(argStr(kw->keyword()), argStr(added)));
            kad::SearchManager::startSearch(search);
            kw->incPublishedCount();
            ++running;
        } else {
            delete search;
        }
        kw->rotateReferences(looked);
        noteKeywordPublished(*kw, tProbe, added > 0);
    }
}

// ---------------------------------------------------------------------------
// pseudoDirName (private)
// ---------------------------------------------------------------------------

QString SharedFileList::pseudoDirName(const ShareRules& rules, const QString& dir)
{
    if (!shouldBeShared(rules, dir, {}, false))
        return {};
    const QString key = pathKey(dir);
    if (m_pseudoDirKeys.contains(key))
        return {};   // not sending the same directory again

    // Last component; a shared parent is kept in front, an unshared one is never named.
    QString rest = QDir::cleanPath(dir);
    QString name;
    for (qsizetype pos; (pos = rest.lastIndexOf(QLatin1Char('/'))) >= 0;) {
        name.prepend(rest.mid(pos));
        rest.truncate(pos);
        if (rest.isEmpty() || !shouldBeShared(rules, rest, {}, false))
            break;
    }
    if (name.size() <= 1)
        name = rest.isEmpty() ? QStringLiteral("/") : rest;   // a root directory
    else
        name.remove(0, 1);

    if (m_pseudoDirNames.contains(name)) {
        QString unique;
        for (int i = 2;; ++i) {
            unique = QStringLiteral("%1_%2").arg(argStr(name), argStr(i));
            if (!m_pseudoDirNames.contains(unique))
                break;
            if (i > 200)
                return {};
        }
        name = unique;
    }
    m_pseudoDirNames.insert(name, dir);
    m_pseudoDirKeys.insert(key);
    return name;
}

SharedFileList::PublishBudget SharedFileList::publishBudget(int units, time_t republishSecs,
                                                            time_t slotHoldSecs, uint32 minSearches,
                                                            int maxStarts, uint32 maxSlots)
{
    const int work = std::max(units, 0);
    const int perSlot = static_cast<int>(republishSecs / slotHoldSecs);
    // What one start per KADEMLIAPUBLISHTIME keeps current
    const int mfcPace = static_cast<int>(republishSecs / KADEMLIAPUBLISHTIME);

    PublishBudget budget{1, KADEMLIAPUBLISHTIME, minSearches};
    if (work > mfcPace) {
        budget.spacingSecs = 1;
        // One start/s keeps republishSecs publishes current
        const int perStart = static_cast<int>(republishSecs);
        budget.startsPerProbe = std::min((work + perStart - 1) / perStart, maxStarts);
    }
    budget.maxSearches = std::clamp(static_cast<uint32>((work + perSlot - 1) / perSlot),
                                    minSearches, maxSlots);
    return budget;
}

bool SharedFileList::hasWrongSize(const KnownFile* file)
{
    if (!file)
        return false;
    // A download logs its own case and looks the size up
    if (file->isPartFile())
        return static_cast<const PartFile*>(file)->isSizeContradicted();
    // A finished one is a truncated download from before the check
    if (!file->fileIdentifier().md4TailContradictsSize())
        return false;
    static QMutex mutex;
    static QSet<QByteArray> warned;
    const QByteArray hash(reinterpret_cast<const char*>(file->fileHash()), 16);
    {
        QMutexLocker lock(&mutex);
        if (warned.contains(hash))
            return true;
        warned.insert(hash);
    }
    logWarning(QStringLiteral("Not sharing \"%1\": it is incomplete — its hashset is for a "
                              "larger file than its %2 bytes. Delete it and download it again.")
                   .arg(argStr(file->fileName()), argStr(static_cast<uint64>(file->fileSize()))));
    return true;
}

std::optional<QList<ListedFile>> SharedFileList::takePrelisted(const QString& dir)
{
    const auto it = m_prelisted.find(pathKey(dir));
    if (it == m_prelisted.end())
        return std::nullopt;
    Prelisted entry = std::move(*it);
    m_prelisted.erase(it);
    if (QDateTime::currentMSecsSinceEpoch() - entry.atMs > kPrelistMaxAgeMs)
        return std::nullopt;
    return std::move(entry.listing);
}

void SharedFileList::requestTreeWalk(const ShareRules& rules)
{
    diskWorker()->run(QStringLiteral("tree"), [this, rules]() -> ShareDiskApply {
        QStringList folders = walkShareTrees(rules);
        return [this, key = treeKey(rules), folders = std::move(folders)] { onTreeWalked(key, folders); };
    });
}

void SharedFileList::onTreeWalked(const QString& key, const QStringList& folders)
{
    const ShareRules rules = shareRules();
    if (key != treeKey(rules)) {
        // walked for rules that changed since; a walk for the new ones is asked by
        // the rescan that came with the change
        if (!m_diskWorker->busy(QStringLiteral("tree")))
            requestTreeWalk(rules);
        return;
    }
    const QStringList old = key == m_treeFoldersKey ? m_treeFolders : QStringList{};
    QSet<QString> oldKeys;
    for (const QString& dir : old)
        oldKeys.insert(pathKey(dir));
    QSet<QString> newKeys;
    QStringList changed;
    for (const QString& dir : folders) {
        newKeys.insert(pathKey(dir));
        if (!oldKeys.contains(pathKey(dir)))
            changed.append(dir);   // a new folder: listed
    }
    for (const QString& dir : old)
        if (!newKeys.contains(pathKey(dir)))
            changed.append(dir);   // a folder gone: its files leave
    m_treeFolders = folders;
    m_treeFoldersKey = key;
    if (!changed.isEmpty())
        rescan(changed, {.walkTrees = false});
}

void SharedFileList::requestRecursiveWalk(const QStringList& scope)
{
    const SharedDirSet set = thePrefs.sharedDirSet();
    if (set.recursive.isEmpty())
        return;
    const QString lane = QStringLiteral("recursive");
    if (!diskWorker()->waiting(lane))
        m_recursiveScope = scope;
    else if (scope.isEmpty() || m_recursiveScope.isEmpty())
        m_recursiveScope.clear();
    else
        for (const QString& dir : scope)
            if (!m_recursiveScope.contains(dir))
                m_recursiveScope.append(dir);

    SharedDirWalkRules rules;
    rules.skipped = thePrefs.skippedShareExtensions();
    rules.configDir = thePrefs.configDir();
    // the app's own folders; incoming shares its subfolders itself
    QStringList own = thePrefs.tempDirs() + thePrefs.allIncomingDirs();
    own << rules.configDir << thePrefs.usenetTempDir() << thePrefs.usenetWatchDir() << thePrefs.btWatchDir();
    for (const QString& dir : std::as_const(own))
        if (!dir.isEmpty())
            rules.refused.insert(SharedDirState::dirKey(QDir(dir).absolutePath()));

    diskWorker()->run(lane, [this, set, rules, dirs = m_recursiveScope]() -> ShareDiskApply {
        return [this, set, walk = walkRecursiveDirs(set, rules, dirs)] { onRecursiveWalked(set, walk); };
    });
}

void SharedFileList::onRecursiveWalked(const SharedDirSet& walked, const SharedDirWalk& walk)
{
    if (walk.capped && !std::exchange(m_recursiveCapLogged, true))
        logWarning(QStringLiteral("Shared folders: %1 folders are shared, new subfolders are no longer added")
                       .arg(kFolderTreeCap));
    if (walk.isEmpty())
        return;
    const SharedDirSet now = thePrefs.sharedDirSet();
    if (now != walked) {
        requestRecursiveWalk({});   // edited meanwhile: the result may be what was just unshared
        return;
    }
    thePrefs.setSharedDirSet(applySharedDirWalk(now, walk));
    thePrefs.save();
    logInfo(QStringLiteral("Shared folders: %1 new subfolder(s) shared, %2 no longer there")
                .arg(walk.found.size()).arg(walk.gone.size()));
    // both in one pass: a renamed folder's files move instead of leaving and coming back
    rescan(walk.found + walk.gone, {.walkTrees = false});
}

void SharedFileList::probeMoves(const QStringList& scopeDirs, std::vector<MoveCandidate> gone, QStringList others)
{
    diskWorker()->run({}, [this, scopeDirs, gone = std::move(gone), others = std::move(others)]() -> ShareDiskApply {
        QStringList dirs = scopeDirs;
        QSet<QString> found;
        for (const MoveCandidate& g : gone) {
            if (QFileInfo::exists(g.path))
                continue;   // still where it was
            for (const QString& root : others) {
                if (found.contains(root))
                    continue;
                const QFileInfo fi(root + u'/' + g.filename);
                if (fi.isFile() && static_cast<uint64>(fi.size()) == g.size
                    && static_cast<time_t>(fi.lastModified().toSecsSinceEpoch()) == g.mtime) {
                    found.insert(root);
                    dirs.append(root);
                }
            }
        }
        QList<QPair<QString, QList<ListedFile>>> listings;
        for (const QString& dir : dirs)
            listings.append({dir, scanDirectory(dir)});
        return [this, dirs, listings = std::move(listings)] {
            const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
            for (const auto& [dir, listing] : listings)
                m_prelisted.insert(pathKey(dir), {listing, nowMs});
            rescan(dirs, {.walkTrees = false, .probeMoves = false, .statSingles = false});
        };
    });
}

bool SharedFileList::hasPrelisted(const QString& dir) const
{
    const auto it = m_prelisted.constFind(pathKey(dir));
    return it != m_prelisted.constEnd() && QDateTime::currentMSecsSinceEpoch() - it->atMs <= kPrelistMaxAgeMs;
}

void SharedFileList::listThenRescan(const QStringList& scopeDirs, const QStringList& listDirs, RescanFollowUps follow)
{
    const QString lane = QStringLiteral("list");
    if (!diskWorker()->waiting(lane))
        m_listWaiting = {};   // the last one runs already: a new one
    ListRequest& req = m_listWaiting;
    req.full = req.full || scopeDirs.isEmpty();
    for (const QString& dir : scopeDirs)
        if (!req.scopeDirs.contains(dir))
            req.scopeDirs.append(dir);
    for (const QString& dir : listDirs)
        if (!req.listKeys.contains(pathKey(dir))) {
            req.listKeys.insert(pathKey(dir));
            req.listDirs.append(dir);
        }
    req.follow.walkTrees = req.follow.walkTrees || follow.walkTrees;
    req.follow.probeMoves = req.follow.probeMoves || follow.probeMoves;
    req.follow.statSingles = req.follow.statSingles || follow.statSingles;

    diskWorker()->run(lane, [this, req]() -> ShareDiskApply {
        // A drive asleep took 40 s to answer and left the whole list empty meanwhile:
        // known files of the volumes that answered join at once.
        const ShareDiskPost post = ShareDiskJobRunner::poster();
        DirListings listings = listByVolume(req.listDirs, [this, &post](DirListings done) {
            post([this, done = std::move(done)] { joinKnownEarly(done); });
        });
        return [this, req, listings = std::move(listings)] {
            const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
            for (const auto& [dir, listing] : listings)
                m_prelisted.insert(pathKey(dir), {listing, nowMs});
            rescan(req.full ? QStringList{} : req.scopeDirs, req.follow);
        };
    });
}

SharedFileList::DirListings SharedFileList::listByVolume(const QStringList& dirs,
                                                         const std::function<void(DirListings)>& volumeDone)
{
    // Windows folder mounts (C:\\Cloud) get their own volume, found before grouping
    detectFolderMounts(dirs);
    // grouped by volume, in the order given (incoming dirs first)
    QList<QPair<QString, QStringList>> volumes;
    for (const QString& dir : dirs) {
        // mount table only: QStorageInfo statfs()es the path and woke each sleeping
        // drive in turn before any listing began
        const QString volume = UploadDiskIOThread::driveOf(dir);
        const auto it = std::ranges::find(volumes, volume, &QPair<QString, QStringList>::first);
        if (it != volumes.end())
            it->second.append(dir);
        else
            volumes.append({volume, {dir}});
    }
    const auto listVolume = [](const QStringList& volumeDirs) {
        DirListings out;
        for (const QString& dir : volumeDirs)
            out.append({dir, scanDirectory(dir)});
        return out;
    };
    if (volumes.size() <= 1)
        return listVolume(dirs);

    QMutex mutex;
    DirListings all;
    qsizetype left = volumes.size();
    {
        std::vector<std::jthread> threads;
        threads.reserve(static_cast<std::size_t>(volumes.size()));
        for (const auto& [volume, volumeDirs] : volumes)
            threads.emplace_back([&, volumeDirs] {
                DirListings mine = listVolume(volumeDirs);
                QMutexLocker locker(&mutex);
                all.append(mine);
                if (--left > 0 && volumeDone) {
                    locker.unlock();
                    volumeDone(std::move(mine));
                }
            });
    }   // joined: every listing is in
    return all;
}

void SharedFileList::requestSingleStats()
{
    diskWorker()->run(QStringLiteral("singles"), [this, files = m_singleSharedFiles, configDir = thePrefs.configDir()]() -> ShareDiskApply {
        QHash<PathId, SingleStat> stats;
        stats.reserve(files.size());
        // shared before the config folder was closed, or a link into it: a known file joins unasked
        QHash<QString, bool> secretDirs;
        const auto isSecret = [&](const QString& dir) {
            const auto it = secretDirs.constFind(dir);
            return it != secretDirs.cend() ? *it : *secretDirs.insert(dir, holdsAppSecrets(configDir, dir));
        };
        for (auto file = files.cbegin(); file != files.cend(); ++file) {
            const QFileInfo fi(file.value());
            SingleStat stat;
            if (!fi.isShortcut() && isShareableFile(fi) && !isSecret(fi.canonicalPath()))
                stat = {static_cast<uint64>(fi.size()), static_cast<time_t>(fi.lastModified().toSecsSinceEpoch()), true};
            stats.insert(file.key(), stat);
        }
        return [this, stats = std::move(stats)] {
            QStringList changed;
            QSet<QString> seen;
            for (auto it = stats.cbegin(); it != stats.cend(); ++it) {
                const auto old = m_singleStats.constFind(it.key());
                if (old != m_singleStats.constEnd() && *old == *it)
                    continue;
                m_singleStats.insert(it.key(), *it);
                const auto path = m_singleSharedFiles.constFind(it.key());
                if (path == m_singleSharedFiles.constEnd())
                    continue;   // unshared meanwhile
                const QString dir = QFileInfo(*path).absolutePath();
                if (!seen.contains(pathKey(dir))) {
                    seen.insert(pathKey(dir));
                    changed.append(dir);
                }
            }
            m_singleStats.removeIf([&](const auto& it) { return !m_singleSharedFiles.contains(it.key()); });
            if (!changed.isEmpty())
                rescan(changed, {.walkTrees = false, .statSingles = false});
        };
    });
}

ShareDiskWorker* SharedFileList::diskWorker()
{
    if (!m_diskWorker)
        m_diskWorker = new ShareDiskWorker(this);
    return m_diskWorker;
}

void SharedFileList::applyCollection(const std::array<uint8, 16>& hash, const QString& path,
                                     std::unique_ptr<Collection> coll)
{
    KnownFile* file = getFileByID(hash.data());
    if (!file || file->collection() || file->filePath() != path)
        return;   // unshared or replaced while it was read
    // A signed collection changes the Kad keywords (author key)
    removeKeywords(file);
    file->setCollection(std::move(coll));
    addKeywords(file);
}

// ---------------------------------------------------------------------------
// applyContainerReads / finishContainerSlice (private) — the sweep's main-thread half
// ---------------------------------------------------------------------------

void SharedFileList::applyContainerReads(const ContainerReadBatch& batch)
{
    m_containerReadBusy = false;
    size_t stillUnresolved = batch.stillUnresolved;
    for (const auto& item : batch.items) {
        // Gone, renamed or replaced meanwhile: its bytes judge another name.
        KnownFile* file = getFileByID(item.key.data.data());
        if (file != item.file || file->fileName() != item.name || file->containerCheckResolved()) {
            if (file == item.file && file && !file->containerCheckResolved())
                ++stillUnresolved;
            continue;
        }
        if (!item.head) {
            ++stillUnresolved;
            continue;
        }
        file->applyContainerHead(*item.head);
        noteFileChanged(file->fileHash());   // the row carries the verdict
        if (file->containerCheckIfResolved().verdict != ContainerVerdict::Unchecked)
            m_containerSweepNewVerdicts = true;
    }
    finishContainerSlice(batch.tried, stillUnresolved);
}

void SharedFileList::finishContainerSlice(size_t tried, size_t stillUnresolved)
{
    // Step over the ones that could not answer so the next slice reaches new files.
    // A part file gets its turn again on the next wrap, by which time the first part
    // may have landed.
    m_containerSweepSkip = (tried == stillUnresolved) ? m_containerSweepSkip + tried : 0;
}

void SharedFileList::holdVolume(const QString& volume)
{
    VolumeHold& hold = m_volumeHolds[volume];
    const size_t step = std::min(static_cast<size_t>(hold.strikes), m_volumeHoldSecs.size() - 1);
    const int secs = m_volumeHoldSecs[step];
    ++hold.strikes;
    hold.resumeAt = std::time(nullptr) + secs;
    hold.okSinceResume = false;
    logWarning(QStringLiteral("Network volume %1 failed a read: hashing there waits %2 s")
                   .arg(argStr(volume), argStr(secs)));
}

bool SharedFileList::isVolumeHeld(const QString& volume) const
{
    const auto it = m_volumeHolds.constFind(volume);
    return it != m_volumeHolds.constEnd() && it->resumeAt != 0;
}

} // namespace eMule
