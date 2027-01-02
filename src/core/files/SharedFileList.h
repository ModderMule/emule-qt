#pragma once

/// @file SharedFileList.h
/// @brief Shared file management — port of MFC CSharedFileList.
///
/// Manages shared files, directory scanning, and background hashing.
/// Uses HashingThread for async file hashing.

#include "files/HashFailureStore.h"
#include "files/HashProgress.h"
#include "files/KadPublishStore.h"
#include "files/KnownFileList.h"
#include "files/PathId.h"
#include "utils/HeapEstimate.h"
#include "files/PublishKeywordList.h"
#include "files/ShareableFile.h"
#include "files/SharedDirWatcher.h"   // ListedFile
#include "files/SideHasher.h"
#include "protocol/Tag.h"
#include "net/Address.h"
#include "utils/EntityMap.h"

#include <QMutex>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QThread>
#include <QWaitCondition>

#include <array>
#include <memory>
#include <optional>
#include <atomic>
#include <deque>
#include <functional>
#include <vector>
#include <list>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

class QFileInfo;
class tst_SharedFileList;

namespace eMule {

class Collection;
class KnownFile;
class KnownFileList;
class PartFile;
class Server;
class SharedDirWatcher;
class ShareDiskWorker;
class SharedFileUpgrade;
struct SharedDirSet;
struct SharedDirWalk;
class ServerConnect;

// ---------------------------------------------------------------------------
// HashingThread — background file hashing
// ---------------------------------------------------------------------------

class HashingThread : public QThread {
    Q_OBJECT
public:
    struct Job {
        QString directory;
        QString filename;
        QString sharedDirectory;
        uint64_t generation = 0;
        /// Size and date the scan saw; mtime 0 = not known, hash whatever is there.
        uint64 scannedSize = 0;
        time_t scannedMtime = 0;

        // -- Part-file rehash (MFC's CAddFileThread carrying an m_partfile) --------
        // Set to re-verify an existing .part against a known hashset instead of
        // hashing a new shared file. Everything the worker needs is copied in here by
        // the main thread: the worker never touches the PartFile, which stays owned by
        // the download queue and may be deleted while the job is queued. The file hash
        // is how the completion finds its way back to the right object.
        QByteArray rehashFileHash{};
        QString rehashPartPath{};
        uint64 rehashFileSize = 0;
        std::vector<std::array<uint8, 16>> rehashPartHashes{};
        uint64 rehashToken = 0;   // echoed back so a stale result can be told apart

        [[nodiscard]] bool isRehash() const { return !rehashFileHash.isEmpty(); }

        /// Hash an already shared file again for SharedFileList::rehashAllFiles().
        /// Reported by fullRehashDone(), never added to the share by the worker.
        bool fullRehash = false;
        /// eD2K disabled: the side hash alone, its root the key (KnownFile::isEd3kOnly)
        bool ed3kOnly = false;
    };

    explicit HashingThread(QObject* parent = nullptr);
    /// A second hash fed from the same read (ed3k); set before start().
    void setSideHasher(std::shared_ptr<const SideHasherSlot> slot) { m_side = std::move(slot); }

    void enqueue(Job job);
    /// Drop queued work. Rehash jobs are kept: a share reload has nothing to do with
    /// a part file mid-verification, and dropping one would strand it in
    /// WaitingForHash with nothing left to move it on. Full-rehash jobs are kept too.
    void clearQueue();
    void requestStop();
    /// Bytes read of the shared file being hashed; 0 between files. Any thread.
    [[nodiscard]] uint64 bytesRead() const { return m_bytesRead.load(std::memory_order_relaxed); }
    /// directory + '/' + filename of the shared file being read; empty between files. Any thread.
    [[nodiscard]] QString currentPath() const;

signals:
    void hashingFinished(eMule::KnownFile* file, uint64 generation);
    /// @p size -1: the file is gone. Stat taken here, off the core thread.
    /// @p volumeAway: on a network share that may have dropped out, not the file's fault
    void hashingFailed(const QString& directory, const QString& filename, uint64 generation,
                       qint64 size, qint64 mtime, bool volumeAway);
    /// The file is not what the scan saw any more; nothing was read.
    void hashingDeferred(const QString& directory, const QString& filename, uint64 generation);
    /// One byte per part: 1 if it verified against the hashset, 0 if it did not.
    /// partOk holds one PartFile::PartVerdict value per part.
    void partFileRehashed(const QByteArray& fileHash, const QByteArray& partOk, uint64 token);
    /// A fullRehash job is done. @p fresh is null when the file could not be read
    /// (@p changed: it was not what the job expected or is gone, not a read error).
    void fullRehashDone(eMule::KnownFile* fresh, const QString& directory,
                        const QString& filename, bool changed);

protected:
    void run() override;

private:
    /// Re-verify one part file against the hashset carried in the job.
    void runRehash(const Job& job);

private:
    QMutex m_mutex;
    QWaitCondition m_condition;
    std::list<Job> m_queue;
    bool m_stopRequested = false;
    /// m_stopRequested for the job being read: checked there without the mutex
    std::atomic<bool> m_cancel{false};
    std::atomic<uint64> m_bytesRead{0};
    mutable QMutex m_currentMutex;
    QString m_currentPath;   ///< guarded by m_currentMutex
    std::shared_ptr<const SideHasherSlot> m_side;
};

// ---------------------------------------------------------------------------
// UnknownFileEntry — file waiting to be hashed
// ---------------------------------------------------------------------------

struct UnknownFileEntry {
    QString directory;
    QString filename;
    QString sharedDirectory;
    QString key;   // SharedFileList::pathKey of the file
    uint64 size = 0;     // as scanned
    time_t mtime = 0;    // as scanned; 0 = not known
    QString volume{};    // which disk it is on; filled when queued
};

// ---------------------------------------------------------------------------
// SharedFileList
// ---------------------------------------------------------------------------

class SharedFileList : public EntityMap<MD4Key, KnownFile> {
    Q_OBJECT

    // White-box access for the unit test: it exercises the offer filter and the cap
    // against a plain Server, which is otherwise reachable only through a live
    // ServerConnect socket.
    friend class ::tst_SharedFileList;

public:
    explicit SharedFileList(KnownFileList* knownFiles, QObject* parent = nullptr);
    ~SharedFileList() override;

    /// Bring the share in line with the disk: files that are still there with the
    /// same size and date are left alone, the rest leave, join, or go to hashing.
    void reload();
    /// The same for one shared directory.
    void rescanDirectory(const QString& dir);
    /// A read failed: are the shared folders still there (disk unplugged)? Those gone leave
    /// the share now, and come back with their folder.
    void checkFolders();
    /// Several changed directories as one diff, so a move between them is a move.
    void rescanDirectories(const QStringList& dirs);
    /// rescanDirectories() of @p dirs and every share folder below them, as the last
    /// tree walk found them; no disk read here.
    void rescanTrees(const QStringList& dirs);
    /// Follow the shared directories on disk from now on (the daemon; a unit test
    /// reloads by hand). Also holds back files that were written a moment ago.
    void setWatchingEnabled(bool enabled);
    [[nodiscard]] SharedDirWatcher* watcher() const { return m_watcher; }
    [[nodiscard]] bool watchingEnabled() const { return m_watcher != nullptr; }
    /// How often folders the OS cannot watch (network shares) are listed; 0 = never.
    void setPollMinutes(int minutes);
    /// New files feed this second hash from eD2K's read (ed3k: one read for both); an
    /// empty factory: none. Any thread; a file being read keeps the one it started with.
    void setSideHasher(SideHasherFactory factory) { m_sideHasher->set(std::move(factory)); }
    /// A walk of the share trees' subfolders runs or waits (they join once it is done).
    [[nodiscard]] bool treeWalkPending() const;
    /// A look for new subfolders of the recursive shared folders runs or waits.
    [[nodiscard]] bool recursiveWalkPending() const;
    /// Any off-thread disk job (tree walk, move probe, single file stats) runs or waits.
    [[nodiscard]] bool diskJobsPending() const;

    /// Add a file to the shared list and have it offered to the server: only a flag, the
    /// publisher gathers what is new (offerSpacingMs()).
    bool safeAddKFile(KnownFile* file);
    /// Offer @p file to the server again, e.g. once complete (MFC RepublishFile).
    void republishFile(KnownFile* file);
    /// As above against @p server (the connected one in production).
    void republishFile(KnownFile* file, const Server* server);
    /// Drop a file from the shared list, and remember the hash as unshared so
    /// isUnsharedFile() can answer a peer that asks for it. The mark is *not* a
    /// re-add gate — safeAddKFile() clears it (MFC AddFile, srchybrid/SharedFileList.cpp:695).
    bool removeFile(KnownFile* file);
    void process();
    /// ED2K server publishing: send the next OP_OFFERFILES when it is due. Called on every
    /// 100 ms tick, since an OFFERFILES v1 server may allow a packet every 500 ms.
    void processServerPublish();
    /// getTickCount() of the last OP_OFFERFILES sent (0 = none); kept over a disconnect,
    /// so the log can tell a server that drops us right after our list.
    [[nodiscard]] uint64 lastServerOfferMs() const { return m_lastOfferSentMs; }

    /// Re-read the media tags of every shared file that is not a part file, a few per
    /// tick; known.met is saved when the pass ends. MFC RebuildMetaData
    /// (srchybrid/SharedFileList.cpp:1381-1386), there in one blocking loop.
    /// @return number of files queued.
    int rebuildMetaData();
    [[nodiscard]] bool isRebuildingMetaData() const { return !m_metaRebuildQueue.empty() || m_metaReadBusy; }

    /// Hash every shared complete file again and rebuild known.met from the result,
    /// for after disk errors. Runs behind the workers, one file per worker at a time;
    /// the share keeps using the current records until the whole pass is done, then
    /// changed files are swapped in, unreadable ones unshared and known.met saved.
    /// Records of files that are not shared stay as they are.
    /// @return files queued, or -1 when a pass is already running.
    int rehashAllFiles();
    [[nodiscard]] bool isRehashingAllFiles() const { return m_fullRehash.active; }

    KnownFile* getFileByID(const uint8* hash) const;
    /// True when exactly this object is shared, not merely one with its hash.
    [[nodiscard]] bool isFilePtrInList(const KnownFile* file) const;
    bool isUnsharedFile(const uint8* hash) const;

    // -- Share membership (MFC CSharedFileList::ShouldBeShared and friends) ------

    /// Should this path be shared, per the user's preferences?
    ///
    /// @param dirPath        the directory the file lives in.
    /// @param filePath       the file itself, or empty to ask only about the directory.
    /// @param mustBeShared   ask only about directories that *cannot* be unshared —
    ///        the incoming directory. Used to grey out "Unshare".
    /// Port of srchybrid/SharedFileList.cpp:1388-1418.
    [[nodiscard]] bool shouldBeShared(const QString& dirPath, const QString& filePath,
                                      bool mustBeShared) const;

    /// The directory rules as path keys, resolved once for many questions — a scan or
    /// a list reply asks per file. Single-file entries are read live.
    struct ShareRules {
        QSet<QString> incomingDirs;
        QSet<QString> sharedDirs;
        QString usenetTempRoot;
        QString configDir;          ///< never shared itself, also as a download folder
        /// roots shared with all their subfolders (incoming dirs
        /// only, #131) and the folders below them that are not (temp, config)
        QStringList treeRoots;      ///< as on disk, to walk
        QStringList treeRootKeys;   ///< pathKey of each
        QStringList treeExcluded;   ///< pathKeys
    };
    [[nodiscard]] ShareRules shareRules() const;
    [[nodiscard]] bool shouldBeShared(const ShareRules& rules, const QString& dirPath,
                                      const QString& filePath, bool mustBeShared) const;
    /// Files never shared, whatever the directories: ed3k (batch 15 #12) opened plain
    /// copies of sealed set members (hidden-set.md §4.2 MUST). Shared ones go now.
    void setNeverShared(std::function<bool(const QString& filePath)> check);
    /// Files another engine is still writing (BitTorrent: an unfinished torrent).
    /// Kept out like setNeverShared; shared ones go now.
    void setStillWriting(std::function<bool(const QString& filePath)> check);
    /// Drops the shared files setNeverShared / setStillWriting name (one more came).
    void dropNeverShared();

    /// eD2K disabled (Extended): new files are hashed for ed3k alone (KnownFile::isEd3kOnly,
    /// no MD4/AICH), shared like any other. Known files stay as they are. Back on, a
    /// reload() hashes them for eD2K; the eD2K record then takes their place.
    /// An ed3k-only file that wants its eD2K hash now (eD2K on).
    [[nodiscard]] static bool needsEd2kHash(const KnownFile* file);
    /// A folder below a tree root (ShareRules::treeRoots), the root itself included.
    [[nodiscard]] static bool inShareTree(const ShareRules& rules, const QString& dirKey);

    /// Cleaned and case-folded: two spellings of one path give one key (MFC compares
    /// with CompareNoCase).
    [[nodiscard]] static QString pathKey(const QString& path);
    /// Scan rule shared by the directory walk and the single-file add: not empty, not
    /// over MAX_EMULE_FILE_SIZE, not a thumbs.db (MFC CheckAndAddSingleFile).
    [[nodiscard]] static bool isShareableFile(const QString& fileName, uint64 size);
    /// The same plus what needs the file itself: a regular file, and on Windows
    /// neither system nor temporary.
    [[nodiscard]] static bool isShareableFile(const QFileInfo& fi);

    /// Stop sharing one file, durably: drops it from the list and records the path so
    /// no later scan picks it up again. Returns false if the file is not actually
    /// shared, or sits somewhere that cannot be unshared.
    /// Port of srchybrid/SharedFileList.cpp:1430-1465.
    bool excludeFile(const QString& filePath);

    /// Share one file that no shared directory covers. Returns false if its directory
    /// is not shareable at all. Port of srchybrid/SharedFileList.cpp:610-638.
    bool addSingleSharedFile(const QString& filePath);
    /// Batch of the above: watch roots and sharedfiles.dat updated once, not per file
    /// (a 10k-file unpack rewrote the list 10k times). Returns the refused paths.
    QStringList addSingleSharedFiles(const QStringList& filePaths);

    /// Pick up a file that has just appeared in a location the share already
    /// covers — a finished Usenet download landing in the incoming directory.
    ///
    /// Distinct from addSingleSharedFile(), which is for a file *no* shared
    /// directory covers and therefore needs its own sharedfiles.dat entry. That
    /// one refuses the incoming directory outright, because isShareableDirectory()
    /// excludes it: incoming is shared implicitly and can never be listed. Using
    /// it here would log a warning and share nothing until the next full rescan.
    ///
    /// Returns false when the location is not in fact shared, so a caller cannot
    /// use this to smuggle a file onto the network.
    bool addFileInSharedLocation(const QString& filePath);

    /// A finished download (ed3k, hoster, Usenet): addFileInSharedLocation(), else a single
    /// shared file. Downloads land in incoming subfolders (sets, packages, jobs), which only
    /// the incoming tree shares; MFC shares every completed download wherever it is.
    bool shareCompletedFile(const QString& filePath);
    /// Batch of the above; returns the paths not shared.
    QStringList shareCompletedFiles(const QStringList& filePaths);

    /// Does this directory hold any individually-shared file?
    /// Port of srchybrid/SharedFileList.cpp:1420-1427.
    [[nodiscard]] bool containsSingleSharedFiles(const QString& dirPath) const;

    /// The directories holding an individually-shared file, each once.
    [[nodiscard]] QStringList singleSharedDirs() const;

    /// The file of this pathKey() is shared one by one.
    [[nodiscard]] bool isSingleShared(PathId key) const { return m_singleSharedFiles.contains(key); }

    /// Persisted single-shared / excluded path lists (Config/sharedfiles.dat).
    void loadSharedFilesConfig();
    void saveSharedFilesConfig() const;
    /// Drops sharedfiles.dat entries (shared and excluded) whose file has been missing
    /// since before @p cutoff. Missing-since stamps live in sharedfiles_missing.dat; a
    /// shared entry's clock starts at its known record's last-seen (@p recordSeen, by
    /// PathId of its pathKey), anything else at the first run that misses it. Disk checks off-thread.
    void purgeUnseenEntries(time_t cutoff, QHash<PathId, time_t> recordSeen);
    int getCount() const;
    uint64 getDataSize(uint64& largestOut) const;

    void addKeywords(KnownFile* file);
    /// A download just completed: parse it if it is an .emulecollection
    /// (MFC PartFile.cpp:3028-3034). safeAddKFile() does not, the file is shared already.
    void attachCollection(KnownFile* file);
    void removeKeywords(KnownFile* file);

    /// The directories shared files sit in, as peers see them (sharedDirectory()),
    /// and the files of one — from an index, not a walk of the share.
    [[nodiscard]] std::vector<QString> sharedDirectories() const;
    /// Its paths, folder index and Kad keywords, not the files (estimate, a minute old at most).
    [[nodiscard]] std::size_t memoryBytes() const;
    /// The same by part, walked now (memory log).
    [[nodiscard]] HeapEstimate::Parts memoryParts() const;
    [[nodiscard]] std::vector<KnownFile*> filesInDirectory(const QString& dir) const;
    /// Re-file a shared file whose directory changed (a download that completed).
    void refreshDirectoryOf(KnownFile* file);

    // -- Browsing: a peer sees names, never local paths (MFC GetPseudoDirName) ----

    /// Names every shared directory anew and returns them, shared directories first,
    /// then the incoming ones. Main thread.
    [[nodiscard]] std::vector<QString> browseDirectoryNames();
    /// The name for @p dir: its last component, extended upwards while the parent is
    /// shared too, made unique. Empty when not shared or named already.
    [[nodiscard]] QString pseudoDirName(const QString& dir);
    /// The directory behind a name; empty when the name was never handed out.
    [[nodiscard]] QString dirNameByPseudo(const QString& pseudoName) const;
    void resetPseudoDirNames()
    {
        m_pseudoDirNames.clear();
        m_pseudoDirKeys.clear();
    }
    /// Complete files shared one by one, outside every shared directory ("!Other").
    [[nodiscard]] std::vector<KnownFile*> singleSharedFilesForBrowse() const;
    [[nodiscard]] bool hasSingleSharedFiles() const { return !m_singleSharedFiles.isEmpty(); }

    /// The tag list of a file record sent to a browsing client
    /// (MFC CreateOfferedFilePacket with pClient). @p emuleVersion 0 = not an eMule.
    [[nodiscard]] static std::vector<Tag> offeredTagsForClient(KnownFile& file, uint32 emuleVersion);

    /// See fileChanged(). Any thread.
    void noteFileChanged(const uint8* fileHash);
    /// A rename by the app is done: see fileRelocated().
    void noteFileRelocated(KnownFile* file, const QString& oldPath);

    /// Thread-safe iteration over all shared files. Lock is held during callback.
    void forEachFile(const std::function<void(KnownFile*)>& callback) const;
    /// The same for the files directly in folders of these pathKey()s: one pathKey() per
    /// folder, not per file (60 ms with 18,000 files at each finished download).
    void forEachFileIn(const QSet<QString>& dirKeys, const std::function<void(KnownFile*)>& callback) const;

    /// Number of files currently queued for hashing.
    int getHashingCount() const;
    /// The same per disk, with what is done since the queue was last empty. Main thread.
    [[nodiscard]] HashProgress hashProgress() const;
    /// Files given up on after the retry ladder. Main thread.
    [[nodiscard]] int failedHashCount() const;
    /// Network volumes whose hashing waits for them to come back. Main thread.
    [[nodiscard]] int pausedHashVolumes() const;
    /// One file of hashQueue().
    struct HashQueueRow {
        enum State { Reading, OnWorker, Waiting, FullRehash };
        QString path;
        uint64 size = 0;
        uint64 done = 0;   // bytes read, Reading only
        State state = Waiting;
    };
    /// The files being hashed or waiting for it, the ones being read first; at most
    /// @p limit rows. Main thread.
    [[nodiscard]] std::vector<HashQueueRow> hashQueue(size_t limit) const;
    /// Hash every given-up file again, now. Returns how many. Main thread.
    int retryFailedHashes();

    /// Queue a part file for re-verification against its own MD4 hashset, because its
    /// .part no longer matches the date recorded in the .part.met. MFC spawns a
    /// CAddFileThread for this (srchybrid/PartFile.cpp:1136).
    /// False when nothing was queued; the caller must then not wait for a result.
    bool enqueuePartFileRehash(PartFile* file);

    // Server / Kad publishing
    void sendListToServer();
    void publish();

    /// Keep keyword publish times in @p path: loads now, saves while running and on
    /// destruction. Without it every start publishes every keyword again.
    void setKadPublishStorePath(const QString& path);
    void saveKadPublishStore();

    /// Remember given-up hash failures in @p path (loads now, saves as they change).
    void setHashFailureStorePath(const QString& path);
    /// Remember copies of shared files in @p path (loads now, saves as they change).
    void setDuplicateStorePath(const QString& path);

    // Server connect integration
    void setServerConnect(ServerConnect* sc);

    /// Reset publishedED2K flag on all files (e.g., on server reconnect).
    void clearED2KPublishFlags();
    /// Every file is due for a Kad source publish at once (our own address changed), also one
    /// that joins the share later with an older publish time.
    void clearKadSourcePublish();
    /// Kad says our IPv4 changed: clearKadSourcePublish().
    void kadIPv4Changed();
    /// The IPv6 the source records are sent with now, null = none. One other than the records
    /// out there name, also of the run before: clearKadSourcePublish(). After a start a
    /// missing one is waited for kKadIPv6SettleSecs first.
    void noteKadSourceIPv6(const Address& published, time_t now);
    static constexpr time_t kKadIPv6SettleSecs = 10 * 60;

signals:
    void fileAdded(eMule::KnownFile* file);
    void fileRemoved(eMule::KnownFile* file);
    /// A shared file was renamed or moved from @p oldPath; same object, new name and path.
    void fileRelocated(eMule::KnownFile* file, const QString& oldPath);
    /// Something a list row shows changed for the file with this hash. By hash, not
    /// by pointer: it may come from the hashing thread, for a file that is gone by
    /// the time it is delivered — and for one that is not shared at all.
    void fileChanged(const QByteArray& fileHash);
    /// A part-file rehash result was applied (not emitted for a stale or orphaned one).
    void partFileRehashApplied(const QByteArray& fileHash, const QByteArray& partOk);
    /// A rescan was applied; @p full: the whole share (reload()).
    void scanned(bool full);

private:
    /// A file whose hashset proves its size wrong: offering it would spread that size
    [[nodiscard]] static bool hasWrongSize(const KnownFile* file);

    /// Pick the files to put in the next OP_OFFERFILES, honouring the server's large
    /// file support and its GetSoftFiles() limit, and mark them published. Split out of
    /// sendListToServer() so both rules can be tested without a live server socket.
    std::vector<KnownFile*> takeFilesToOffer(const Server* srv);

    /// Least time between two OP_OFFERFILES to @p srv, in ms: the legacy minute, or what
    /// an OFFERFILES v1 server advertised, but never under 500 ms.
    [[nodiscard]] static uint64 offerIntervalMs(const Server* srv);
    /// offerIntervalMs(), longer after a packet that was not full: files shared meanwhile are
    /// gathered into one (server.offerBatchSecs).
    [[nodiscard]] static uint64 offerSpacingMs(const Server* srv, bool lastWasFull);

    /// The confirmed IPv4 against the one the source records name (the run before included).
    void noteKadSourceIPv4(const Address& confirmed);

    /// Mark every file unpublished for the server and arm the republish. The files offered
    /// on this connection are forgotten too: the next ones are offered again.
    void unpublishAllED2K();

    /// The tag list of one OP_OFFERFILES record for @p srv
    /// (MFC CSharedFileList::CreateOfferedFilePacket).
    static std::vector<Tag> offeredTags(KnownFile& file, const Server* srv);
    static std::vector<Tag> offeredTagsFor(KnownFile& file, const Server* srv,
                                           bool forClient, uint32 emuleVersion);

    /// pseudoDirName() with the rules built once per browse, not once per directory
    [[nodiscard]] QString pseudoDirName(const ShareRules& rules, const QString& dir);

    /// Whether @p kw should be published now; takes over a stored due time first.
    [[nodiscard]] bool keywordIsDue(PublishKeyword& kw, time_t now);
    /// Schedule the next round and, when something was @p sent, remember it on disk.
    void noteKeywordPublished(PublishKeyword& kw, time_t now, bool sent);
    /// What a keyword's publish covers: the shared, complete files behind it.
    [[nodiscard]] KadPublishStore::Fingerprint keywordFingerprint(const PublishKeyword& kw);

    /// One file found on disk by a scan.
    struct DiskEntry {
        QString directory;
        QString filename;
        QString sharedDirectory;
        uint64 size = 0;
        time_t mtime = 0;
    };
    /// Of a file shared one by one; its path is in m_singleSharedFiles.
    struct SingleStat {
        uint64 size = 0;
        time_t mtime = 0;
        bool shareable = false;   ///< false: not there or not shareable
        friend bool operator==(const SingleStat&, const SingleStat&) = default;
    };

    /// What a rescan may ask the disk thread for afterwards.
    struct RescanFollowUps {
        bool walkTrees = true;     ///< a scan touching a share tree walks it again
        bool probeMoves = true;    ///< files gone from a partial scope are looked for elsewhere
        bool statSingles = true;   ///< files shared one by one in scope are stat'ed again
    };
    /// The diff behind reload() (@p onlyDirs empty) and rescanDirectories().
    void rescan(const QStringList& onlyDirs) { rescan(onlyDirs, RescanFollowUps{}); }
    void rescan(const QStringList& onlyDirs, RescanFollowUps follow);
    /// A record matched a file whose date shifted without the file changing.
    void adoptDiskDate(KnownFile* file, time_t onDisk);
    using DirListings = QList<QPair<QString, QList<ListedFile>>>;
    /// A known file found on disk at @p entry (pathKey @p key) shares from there; false: not added.
    bool joinKnownFile(KnownFile* file, const QString& key, const DiskEntry& entry);
    /// The copy at @p entry takes the record of its original, no longer shared: nothing
    /// to hash. False: no such record. The original's path is now the remembered copy.
    bool takeOverRecord(const QByteArray& fileHash, const QString& key, const DiskEntry& entry);
    /// @p path, or the equal string m_singleSharedFiles holds under @p key: one for both.
    [[nodiscard]] QString heldPath(const QString& key, const QString& path) const;
    /// Known files of folders listed so far join ahead of the full pass.
    void joinKnownEarly(const DirListings& listings);
    /// Off-thread: @p dirs listed one thread per volume, so a sleeping disk does not
    /// hold up the others. @p volumeDone gets each volume's listings but the last's,
    /// from that volume's thread. Thread-safe.
    [[nodiscard]] static DirListings listByVolume(const QStringList& dirs,
                                                  const std::function<void(DirListings)>& volumeDone);
    /// What the watcher looks at: the scan roots plus the directories of files
    /// shared one by one.
    [[nodiscard]] QStringList watchRoots() const;
    [[nodiscard]] QStringList watchRoots(const QStringList& shareRoots) const;
    /// setNeverShared or setStillWriting names @p filePath.
    [[nodiscard]] bool isNeverShared(const QString& filePath) const;
    /// The shareable files of one directory, from disk. Thread-safe: runs on the
    /// watcher's worker and the disk thread.
    [[nodiscard]] static QList<ListedFile> scanDirectory(const QString& dir);
    /// The in-memory half: what a scan found, minus what is not shared.
    void addListed(const QList<ListedFile>& listing, QHash<QString, DiskEntry>& out) const;
    /// What was listed off-thread for @p dir a moment ago, if fresh; taken once.
    [[nodiscard]] std::optional<QList<ListedFile>> takePrelisted(const QString& dir);
    [[nodiscard]] bool hasPrelisted(const QString& dir) const;
    /// Every directory a scan walks: incoming directories first, then shared ones.
    /// The share trees' subfolders as the last walk found them; nothing read from disk.
    [[nodiscard]] QStringList shareRoots() const;
    [[nodiscard]] QStringList shareRoots(const ShareRules& rules) const;
    /// The subfolders of the share trees, from disk. Thread-safe: runs on the walker.
    [[nodiscard]] static QStringList walkShareTrees(const ShareRules& rules);
    /// What a tree walk depends on; a cached walk for other rules is not used.
    [[nodiscard]] static QString treeKey(const ShareRules& rules);
    /// Walk the share trees off-thread; the result rescans the folders that came or went.
    void requestTreeWalk(const ShareRules& rules);
    void onTreeWalked(const QString& key, const QStringList& folders);
    /// Look off-thread for new and gone subfolders of the recursive shared folders: below
    /// @p scope (a change there), or everywhere when empty. What is found joins the list.
    void requestRecursiveWalk(const QStringList& scope);
    void onRecursiveWalked(const SharedDirSet& walked, const SharedDirWalk& walk);
    /// A shared file gone from a scanned directory, looked for in the other roots.
    struct MoveCandidate {
        QString path;
        QString filename;
        uint64 size = 0;
        time_t mtime = 0;
    };
    /// Off-thread: the other roots that hold a gone file join the scope, which is then
    /// listed there and rescanned. Nothing changes until then.
    void probeMoves(const QStringList& scopeDirs, std::vector<MoveCandidate> gone, QStringList others);
    /// Off-thread: list @p listDirs, then rescan @p scopeDirs (empty: all) from that
    /// listing. Merged into a listing still waiting.
    void listThenRescan(const QStringList& scopeDirs, const QStringList& listDirs, RescanFollowUps follow);
    /// Off-thread: stat the files shared one by one; the ones that changed are rescanned.
    void requestSingleStats();
    [[nodiscard]] ShareDiskWorker* diskWorker();
    /// Point a shared file at the name and place it has on disk now.
    void relocateFile(KnownFile* file, const DiskEntry& entry);
    /// Hash retries and held-back directories that have come due.
    void stepDeferredScans();
    /// Queue one explicitly-shared file for hashing (or re-add it if already known).
    /// Port of srchybrid/SharedFileList.cpp:1468. Stats on the disk thread.
    void checkAndAddSingleFile(const QString& filePath);
    /// checkAndAddSingleFile()'s core-thread half.
    void addStattedSingleFile(const QString& filePath, const DiskEntry& entry, bool localTime);
    /// Top up every worker with waiting files of its volume, up to kMaxJobsPerWorker
    /// files or kMaxBytesPerWorker bytes. m_hashMutex held.
    void hashNextFile();
    /// Append to the hash queue. m_hashMutex held.
    void queueForHash(UnknownFileEntry entry);
    /// Takes files isNeverShared names off the hash queue: a torrent blocked after
    /// the scan queued its files (#122). A retry waits for its next turn. m_hashMutex held.
    void dropBlockedFromHashQueue();
    /// A dropped hash-failure retry waits for its next turn. m_hashMutex held.
    void skipBlockedRetry(const QString& key);
    /// Files waiting for any worker. m_hashMutex held.
    [[nodiscard]] size_t waitingForHashCount() const;
    /// The file a worker reported on is off it; @p hashed: counts as done in
    /// hashProgress(), else as dropped. m_hashMutex held.
    [[nodiscard]] UnknownFileEntry takeHashing(const QString& key, bool hashed = true);
    /// A new hashProgress() run starts if nothing is queued. m_hashMutex held.
    void startHashRunIfIdle();
    /// The disk a directory is on (QStorageInfo::rootPath), cached. Main thread.
    [[nodiscard]] QString volumeKeyFor(const QString& directory);
    /// The worker for a volume: one per disk up to kMaxHashWorkers, shared beyond.
    [[nodiscard]] HashingThread* workerFor(const QString& volume);
    /// Smallest files first for a share nobody has hashed yet, the rest in path order.
    static void orderForHashing(std::vector<UnknownFileEntry>& entries, bool coldStart);
    void loadHashFailures();
    void saveHashFailures();
    void loadDuplicates();
    void saveDuplicates();

    [[nodiscard]] QString sharedFilesConfigPath() const;

    void onHashingFinished(KnownFile* file, uint64 generation);
    void onPartFileRehashed(const QByteArray& fileHash, const QByteArray& partOk, uint64 token);
    void onHashingFailed(const QString& directory, const QString& filename, uint64 generation,
                         qint64 size, qint64 mtime, bool volumeAway);
    /// Holds @p volume's hashing for the next back-off step. m_hashMutex held.
    void holdVolume(const QString& volume);
    /// True while @p volume waits. m_hashMutex held.
    [[nodiscard]] bool isVolumeHeld(const QString& volume) const;
    void onHashingDeferred(const QString& directory, const QString& filename, uint64 generation);
    void onFullRehashDone(KnownFile* fresh, const QString& directory, const QString& filename,
                          bool changed);
    /// Hand each idle worker its next full-rehash file. Main thread.
    void feedFullRehash();
    /// All full-rehash files are back: apply the results and save known.met.
    void finishFullRehash();
    /// @p fresh takes over @p old's place in the share and in known.met.
    void replaceSharedRecord(KnownFile* old, KnownFile* fresh);
    /// Unshare @p old and forget its record; a rescan picks the file up again.
    void dropSharedRecord(KnownFile* old);

    /// Last file a publish walk handed out; the next walk starts after it.
    using PublishCursor = std::optional<MD4Key>;
    /// First file after @p cursor (wrapping) for which @p due says yes; the cursor
    /// moves to it. Resumes by key in O(1), not by index: a walk from begin() per
    /// pick made a pass over a large share quadratic. Cursor file gone: from begin().
    KnownFile* nextDueFile(PublishCursor& cursor, const std::function<bool(KnownFile*)>& due);
    /// False while firewalled without a connected buddy or a direct UDP callback.
    [[nodiscard]] static bool canPublishToKad();
    /// Pace of one kind of Kad store searches.
    struct PublishBudget {
        int startsPerProbe;   ///< store searches one probe may start
        time_t spacingSecs;   ///< seconds between probes
        uint32 maxSearches;   ///< concurrent store searches
    };
    /// Pace of Kad source publishing for a share of @p sharedFiles files.
    [[nodiscard]] static PublishBudget sourcePublishBudget(int sharedFiles);
    /// Pace of Kad keyword publishing for @p units 150-file publishes per 24 h.
    [[nodiscard]] static PublishBudget keywordPublishBudget(int units);
    /// Source / notes / keyword store searches for the next due entries, paced by the
    /// budget (notes: one per KADEMLIAPUBLISHTIME) and only below the concurrent cap.
    void publishDueSource(time_t tProbe);
    void publishDueNotes(time_t tProbe);
    void publishDueKeyword(time_t tProbe);

    /// Parse an .emulecollection into the file, if it is one. Read on the disk
    /// worker, attached later by applyCollection().
    void detectCollection(KnownFile* file);
    /// Core half of detectCollection(): attach if the file is still shared there.
    void applyCollection(const std::array<uint8, 16>& hash, const QString& path,
                         std::unique_ptr<Collection> coll);

    /// Settle a few files' container verdicts per tick, off the IPC poll path.
    ///
    /// handleGetSharedFiles() walks the whole share on every poll and must never
    /// open a file for it, so the reading happens here instead: 12 bytes per file
    /// with a media extension, memoised on the file, under a millisecond budget.
    /// The list payloads then report whatever this has resolved so far.
    void warmContainerChecks();

    /// One slice of the sweep: files whose heads are read on the pool.
    struct ContainerReadBatch {
        struct Item {
            MD4Key key;
            const KnownFile* file;   // identity only, never dereferenced off the main thread
            QString name;            // a rename meanwhile voids the read
            ShareableFile::ContainerHeadSource source;
            std::optional<QByteArray> head;
        };
        std::vector<Item> items;
        size_t tried = 0;
        size_t stillUnresolved = 0;
    };
    void applyContainerReads(const ContainerReadBatch& batch);
    void finishContainerSlice(size_t tried, size_t stillUnresolved);

    /// One batch of a running rebuildMetaData() pass: read on the thread pool, applied
    /// here; the next batch starts right after.
    void stepMetaDataRebuild();
    void finishMetaDataRebuild();

    // EntityMap<MD4Key, KnownFile> hooks. Storage (m_map) and the mutex guarding it
    // live in the base. These carry only work that must happen under that lock;
    // everything with a side effect lives in safeAddKFile()/removeFile().
    [[nodiscard]] MD4Key keyFor(KnownFile* file) const override;
    [[nodiscard]] bool isDuplicate(const MD4Key& key, KnownFile* file) const override;
    void onEntityAdded(KnownFile* file) override;
    void onEntityRemoved(KnownFile* file) override;

    /// Hashes we used to share. Guarded by the base's m_mutex, alongside m_map:
    /// written from the add/remove hooks, read by isUnsharedFile().
    std::unordered_set<MD4Key> m_unsharedFiles;

    /// sharedDirectory() -> hashes of the files in it, and the directory each hash is
    /// filed under. Same lock, same hooks. By hash, so a replaced object leaves no
    /// pointer behind.
    std::unordered_map<QString, std::unordered_set<MD4Key>> m_byDirectory;
    std::unordered_map<MD4Key, QString> m_directoryOf;
    void indexDirectoryLocked(KnownFile* file);
    void unindexDirectoryLocked(const MD4Key& key);

    /// The durable share membership, persisted to Config/sharedfiles.dat. MFC's
    /// m_liSingleSharedFiles / m_liSingleExcludedFiles. Id of its pathKey() -> the path as given
    /// (that is what sharedfiles.dat keeps). Main thread only.
    QHash<PathId, QString> m_singleSharedFiles;
    QHash<PathId, QString> m_singleExcludedFiles;
    std::function<bool(const QString&)> m_neverShared;   ///< setNeverShared
    std::function<bool(const QString&)> m_stillWriting;  ///< setStillWriting
    /// The share trees' subfolders as the last walk found them, and for which rules
    QStringList m_treeFolders;
    QString m_treeFoldersKey;
    /// The recursive walk still waiting: requests merge into it. Empty = everywhere
    QStringList m_recursiveScope;
    bool m_recursiveCapLogged = false;
    ShareDiskWorker* m_diskWorker = nullptr;
    /// m_singleSharedFiles as last stat'ed off-thread, by path key.
    /// A file not stat'ed yet is left as it is.
    QHash<PathId, SingleStat> m_singleStats;
    /// The listing job still waiting on the disk thread; requests merge into it.
    struct ListRequest {
        bool full = false;
        QStringList scopeDirs;
        QStringList listDirs;
        QSet<QString> listKeys;
        RescanFollowUps follow{false, false, false};
    };
    ListRequest m_listWaiting;

    /// Pseudo name -> directory, as last sent to a browsing client. Main thread only.
    QHash<QString, QString> m_pseudoDirNames;
    /// pathKey() of every directory in m_pseudoDirNames, for an O(1) "named already"
    QSet<QString> m_pseudoDirKeys;

    PublishKeywordList m_keywords;
    HeapEstimate::Cached m_memory;
    KadPublishStore m_publishStore;        // keyword due times across restarts
    QString m_publishStorePath;            // empty = not persisted
    QString m_hashFailureStorePath;        // empty = not persisted
    QString m_duplicateStorePath;          // empty = not persisted
    time_t m_publishStoreSavedAt = 0;
    bool m_kadIPv4Moved = false;           // cleared for it, its confirmed value not stored yet
    bool m_kadIPv6Settled = false;         // an IPv6 was seen in this run, or given up on
    time_t m_kadIPv6MissingSince = 0;
    KnownFileList* m_knownFiles = nullptr;

    /// One sequential worker per physical disk, disks in parallel: two files on the
    /// same spindle only make each other slower. Created on first use.
    static constexpr int kMaxHashWorkers = 4;
    /// Files handed to one worker ahead of time. One at a time, a small file costs a
    /// round trip through the event loop and the worker sits idle in between (#46).
    static constexpr int kMaxJobsPerWorker = 32;
    /// ... unless they are big: a reload still takes back what has not been handed out.
    static constexpr uint64 kMaxBytesPerWorker = 64ull * 1024 * 1024;
    /// A share nobody has hashed yet offers its smallest files first.
    static constexpr int kColdStartFiles = 200;
    static constexpr uint64 kColdStartBytes = 256ull * 1024 * 1024;
    std::vector<HashingThread*> m_hashWorkers;
    QHash<QString, HashingThread*> m_workerOfVolume;
    QHash<QString, HashingThread*> m_workerOfDrive;
    QHash<QString, QString> m_volumeOfDir;
    /// Test seam: which volume a directory counts as (default: its mount point).
    std::function<QString(const QString&)> m_volumeKeyFn;
    /// shared with every worker (they outlive no SharedFileList, but read it unlocked)
    std::shared_ptr<SideHasherSlot> m_sideHasher = std::make_shared<SideHasherSlot>();
    ServerConnect* m_serverConnect = nullptr;

    /// Guards the hashing pipeline below — and nothing else. Deliberately separate
    /// from the base's m_mutex, which guards m_map/m_unsharedFiles: a directory scan
    /// holds this one while feeding files in through safeAddKFile(), which takes the
    /// other. The two must never nest in either direction.
    mutable QMutex m_hashMutex;
    /// Waiting files, one queue per worker: topping up a worker must not walk the
    /// files of every other disk (#67, a full walk per hashed file froze the core).
    std::unordered_map<HashingThread*, std::deque<UnknownFileEntry>> m_waitingForHash;
    uint64 m_generation = 0;
    /// The files on the workers, by path key.
    struct Hashing {
        HashingThread* worker = nullptr;
        UnknownFileEntry entry;
    };
    QHash<QString, Hashing> m_hashing;
    /// hashProgress() per worker, in hashWork() bytes. Guarded by m_hashMutex.
    struct HashTally {
        uint64 waiting = 0;      // in m_waitingForHash
        uint64 fullRehash = 0;   // in m_fullRehash, the busy one included
        uint64 done = 0;         // this run
    };
    std::unordered_map<HashingThread*, HashTally> m_hashTally;

    /// A file that could not be hashed: tried again after a growing wait, then left
    /// alone until its size or date changes. By path key. Main thread only.
    struct HashFailure {
        UnknownFileEntry entry;
        uint64 size = 0;
        time_t mtime = 0;
        int attempts = 0;
        time_t retryAt = 0;    // 0: no retry scheduled
        bool queued = false;   // back in the hash queue
        bool givenUp = false;
        bool volumeHeld = false;   // last failed while its network volume was away
    };
    QHash<QString, HashFailure> m_hashFailures;
    /// A network volume that failed a read: its hashing waits, files are not blamed.
    /// After the wait a file must hash OK before a failure counts against a file again.
    /// By volume key. Guarded by m_hashMutex.
    struct VolumeHold {
        time_t resumeAt = 0;   // 0: not held
        int strikes = 0;       // holds in a row without a file hashed OK
        bool okSinceResume = true;
    };
    QHash<QString, VolumeHold> m_volumeHolds;
    std::array<int, 5> m_volumeHoldSecs{30, 60, 120, 300, 600};
    size_t m_hashFailuresSaved = 0;     // signature of the given-up set on disk
    time_t m_hashFailuresCheckedAt = 0;
    std::array<int, 3> m_hashRetrySecs{5, 30, 120};

    /// Paths dropped as a copy of a shared file, by path key. Not hashed again while
    /// unchanged and the original is still shared: every rescan hashed them again
    /// (#130, AICH "already present" loop). Main thread only.
    struct DuplicateFile {
        QString path;
        uint64 size = 0;
        time_t mtime = 0;
        QByteArray fileHash;   // MD4 of the shared original
    };
    QHash<QString, DuplicateFile> m_duplicates;
    size_t m_duplicatesSaved = 0;       // signature of the set on disk

    /// Directories with a file too fresh to hash, and when to look again.
    QHash<QString, time_t> m_settleDirs;
    int m_settleSecs = 0;   // 0: hash at once (set by setWatchingEnabled)
    static constexpr int kSettleRecheckSecs = 10;

    SharedDirWatcher* m_watcher = nullptr;
    int m_pollMinutes = 5;
    /// Folders listed off-thread (watcher poll or disk thread), by path key: the
    /// rescan takes them instead of reading the disk itself (#84).
    struct Prelisted {
        QList<ListedFile> listing;
        qint64 atMs = 0;
    };
    QHash<QString, Prelisted> m_prelisted;
    static constexpr qint64 kPrelistMaxAgeMs = 60'000;

    /// Set once a whole pass found every file resolved; cleared when a file joins the
    /// share. A part file whose first part has not landed never resolves and so keeps
    /// the sweep awake — which is the point, it has to be caught when the bytes come.
    /// Main thread only.
    bool m_containerSweepIdle = false;

    /// How many still-unresolved files to step over before filling the next slice, so
    /// files that cannot answer (an unreadable one, a part file with no first part)
    /// cannot fill every slice forever and starve the rest. Wraps to 0 at the end.
    size_t m_containerSweepSkip = 0;

    /// A verdict known.met keeps (FT_CONTAINERCHECK) was settled since the last save
    /// request. Asked for once the sweep runs dry, not per slice: a 50k share would
    /// otherwise rewrite known.met every minute while it fills in.
    bool m_containerSweepNewVerdicts = false;

    /// Files an older build shared, brought up to date in the background. Main thread only.
    std::unique_ptr<SharedFileUpgrade> m_upgrade;

    /// Files still to visit in a rebuildMetaData() pass, by hash — a file may leave the
    /// share between ticks. Main thread only.
    std::vector<MD4Key> m_metaRebuildQueue;
    int m_metaRebuildTotal = 0;
    /// A batch of the pass being read on the thread pool (a NAS stalled the core, #200)
    bool m_metaReadBusy = false;
    /// A slice of the container sweep being read on the thread pool (#200)
    bool m_containerReadBusy = false;

    /// A rehashAllFiles() pass. Main thread only, but for the counter
    /// getHashingCount() reads.
    struct FullRehashItem {
        MD4Key oldHash;   // the record shared when the pass started
        QString directory;
        QString filename;
        QString sharedDirectory;
        uint64 size = 0;
    };
    struct FullRehash {
        bool active = false;
        /// Waiting files per worker, so each disk is read one file at a time
        QHash<HashingThread*, std::deque<FullRehashItem>> waiting;
        QHash<HashingThread*, FullRehashItem> busy;
        /// Fresh records that differ from the shared one, applied at the end
        std::vector<std::pair<FullRehashItem, KnownFile*>> changed;
        std::vector<FullRehashItem> unreadable;
        int total = 0;
        int unchanged = 0;
        int skipped = 0;
    };
    FullRehash m_fullRehash;
    std::atomic<int> m_fullRehashLeft{0};

    /// ED2K republish throttle — MFC m_lastPublishED2KFlag / m_lastPublishED2K
    /// (srchybrid/SharedFileList.cpp:1229-1236). Main thread only.
    bool m_republishED2K = false;
    uint64 m_lastPublishED2KMs = 0;     ///< getTickCount() of the last OP_OFFERFILES
    bool m_lastOfferFull = false;       ///< it was a full packet: more waits behind it
    uint64 m_lastOfferSentMs = 0;       ///< lastServerOfferMs()
    uint32 m_offerRoundFiles = 0;       ///< files / packets of the offer round under way, for its log line
    uint32 m_offerRoundPackets = 0;
    /// OFFERFILES v1 state of the current server connection, reset on every connect.
    uint64 m_ed2kConnectedAtMs = 0;     ///< when the ID was assigned; the ident wait starts here
    uint32 m_largestOfferThisConn = 0;  ///< most records in one packet sent on this connection
    bool m_offerV1Applied = false;      ///< the v1 advertisement has been seen and acted on
    QSet<QByteArray> m_offeredThisConn; ///< hashes offered on this connection: the soft budget

    // Kad publishing round-robin state
    PublishCursor m_currFileSrc;
    PublishCursor m_currFileNotes;
    /// A probe that found nothing due is not repeated every tick (MFC probes one
    /// file per call and rests). Cleared when a file joins the share.
    static constexpr time_t kPublishProbeRestSecs = 10;
    time_t m_srcProbeRestUntil = 0;
    time_t m_notesProbeRestUntil = 0;
    time_t m_keyProbeRestUntil = 0;
    bool m_kadPublishBlocked = false;   // log the hold once, not every tick
    time_t m_lastPublishKadSrc = 0;
    time_t m_lastPublishKadNotes = 0;

    /// The budget that keeps @p units publishes current within @p republishSecs when
    /// one store search holds its slot some @p slotHoldSecs; at most @p maxStarts
    /// starts/s and @p maxSlots searches (the store counters are uint8).
    [[nodiscard]] static PublishBudget publishBudget(int units, time_t republishSecs,
                                                     time_t slotHoldSecs, uint32 minSearches,
                                                     int maxStarts, uint32 maxSlots);
};

} // namespace eMule
