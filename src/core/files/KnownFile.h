#pragma once

/// @file KnownFile.h
/// @brief Known (completed) file — partial port of MFC CKnownFile.
///
/// Core file metadata, priority, upload client tracking, and media metadata.
/// GUI-dependent code (BarShader, CxImage, FrameGrabThread) is decoupled:
/// KnownFile exposes data via getters and emits change notifications through
/// a FileNotifier QObject member, so the GUI layer can react without coupling.

#include "files/ShareableFile.h"
#include "files/SourceAvailability.h"
#include "files/StatisticFile.h"
#include "transfer/PowerShareMode.h"
#include "utils/Opcodes.h"

#include <QByteArray>
#include <QFile>
#include <QObject>

#include <algorithm>
#include <atomic>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <vector>

namespace eMule {

class AICHRecoveryHashSet;

class AICHHashTree;
class Collection;
class FileDataIO;
struct MediaInfo;
class Packet;
class UpDownClient;
class SafeMemFile;
class SideHash;

// ---------------------------------------------------------------------------
// FileNotifier — lightweight QObject signal emitter owned by KnownFile.
//
// KnownFile cannot inherit QObject (would break the AbstractFile hierarchy
// which supports copying). Instead, KnownFile owns a FileNotifier member
// and GUI code connects to knownFile.notifier()->signals.
// ---------------------------------------------------------------------------

class FileNotifier : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;
signals:
    void fileUpdated();
    void priorityChanged(uint8 newPriority);
    void metadataUpdated();
    void grabFramesRequested(const QString& filePath, uint8 count,
                             double startTime, bool reduceColor, uint16 maxWidth);
};

// ---------------------------------------------------------------------------
// Priority constants (originally in PartFile.h)
// ---------------------------------------------------------------------------

inline constexpr uint8 kPrVeryLow  = 4;
inline constexpr uint8 kPrLow      = 0;
inline constexpr uint8 kPrNormal   = 1;
inline constexpr uint8 kPrHigh     = 2;
inline constexpr uint8 kPrVeryHigh = 3;
inline constexpr uint8 kPrAuto     = 5;

/// Priority as an ordinal (Very Low 0 … Very High 4); the constants are not ordered.
[[nodiscard]] constexpr int realPriority(uint8 prio)
{
    switch (prio) {
    case kPrVeryHigh: return 4;
    case kPrHigh:     return 3;
    case kPrNormal:   return 2;
    case kPrLow:      return 1;
    case kPrVeryLow:  return 0;
    default:          return 2;
    }
}

class KnownFile : public ShareableFile {
public:
    KnownFile();
    ~KnownFile() override;

    // Signal emitter — GUI connects here (not QObject inheritance)
    // Made on first use: a QObject per shared file cost more than the few that listen
    [[nodiscard]] FileNotifier* notifier()
    {
        if (!m_notifier)
            m_notifier = std::make_unique<FileNotifier>();
        return m_notifier.get();
    }

    // File size override — computes part counts
    void setFileSize(EMFileSize size) override;

    // Filename override — calls base
    void setFileName(const QString& name,
                     bool replaceInvalidChars = false,
                     bool autoSetFileType = true,
                     bool removeControlChars = false) override;

    // Serialization (known.met format)
    bool loadFromFile(FileDataIO& file);
    bool writeToFile(FileDataIO& file) const;

    // File date
    [[nodiscard]] time_t utcFileDate() const { return m_utcLastModified; }
    void setUtcFileDate(time_t date) { m_utcLastModified = date; }

    // Purge check
    [[nodiscard]] bool shouldPartiallyPurgeFile() const;
    [[nodiscard]] time_t lastSeen() const { return m_timeLastSeen; }
    void setLastSeen(time_t t) { m_timeLastSeen = t; }

    // Part counts
    [[nodiscard]] uint16 partCount() const { return m_partCount; }
    [[nodiscard]] uint16 ed2kPartCount() const { return m_ed2kPartCount; }

    /// Path of the file that actually holds the bytes.
    ///
    /// For a completed share that is the file itself; a PartFile overrides it
    /// with its `.part` temp file. Anything reading file data by offset —
    /// UploadDiskIOThread, HttpCachePublisher — goes through this rather than
    /// re-deriving the `.part.met` → `.part` rule.
    [[nodiscard]] virtual QString dataFilePath() const { return filePath(); }

    /// No new upload reads for now: the data file is being moved (MFC bNoNewReads).
    /// Reads wait, the slot stays.
    [[nodiscard]] virtual bool uploadReadsOnHold() const { return false; }

    /// Do we hold every byte of part @p part?
    ///
    /// Always true for a completed shared file — a KnownFile has no gaps by
    /// definition. PartFile overrides it with its gap list. Callers that need
    /// "can I read this part off disk right now" (HttpCacheManager does) ask
    /// this instead of branching on the concrete type.
    [[nodiscard]] virtual bool isPartComplete(uint32 part) const
    {
        return part < m_partCount;
    }

    // Upload priority
    [[nodiscard]] uint8 upPriority() const { return m_upPriority; }
    void setUpPriority(uint8 priority, bool save = true);
    [[nodiscard]] bool isAutoUpPriority() const { return m_autoUpPriority; }
    void setAutoUpPriority(bool flag) { m_autoUpPriority = flag; }
    /// FT_ULPRIORITY as stored in known.met and .part.met (kPrAuto = automatic).
    void setUpPriorityFromTag(uint32 value);
    [[nodiscard]] uint32 upPriorityTagValue() const;

    // Auto-priority (adjusts priority based on uploading client count)
    void updateAutoUpPriority();

    // Category
    /// Index into Preferences::categories(), 0 = none. A complete file keeps the one it was
    /// downloaded in (known.met); the user may file any shared file.
    [[nodiscard]] uint32 category() const { return m_category; }
    void setCategory(uint32 category);
    /// The category of the download the file came from, unless it was ever given one (taken
    /// out of it counts). True: taken. Tells nobody: callers may hold the share's lock.
    bool adoptCategory(uint32 category);

    // PowerShare (transfer/PowerShare.h)
    /// PowerShareMode of this file, or kPowerShareDefault: as in the options.
    [[nodiscard]] int powerShareOverride() const { return m_powerShareOverride; }
    void setPowerShareOverride(int mode);
    [[nodiscard]] PowerShareMode powerShareMode() const;
    /// Its requesters get the PowerShare lane now. Complete files only.
    [[nodiscard]] bool isPowerShared() const;
    /// Automatic mode's state and when it last changed (tick, 0 = not yet). Kept in known.met
    /// while thePrefs.rememberUploadQueue().
    [[nodiscard]] bool powerShareAutoOn() const { return m_powerShareAutoOn; }
    [[nodiscard]] uint64 powerShareAutoSince() const { return cold().powerShareAutoSince; }
    /// @p guessed: without a source count, so the first one may change it at once.
    void setPowerShareAutoOn(bool on, uint64 nowMs, bool guessed = false);
    [[nodiscard]] bool powerShareGuessed() const { return m_powerShareGuessed; }
    [[nodiscard]] const SourceAvailability& sourceAvailability() const { return cold().sourceAvailability; }
    void setSourceAvailability(const SourceAvailability& a);
    /// What our own requesters say about the file's sources.
    [[nodiscard]] SourceAvailability::LocalView localSourceView() const;
    /// ed3k requesters holding it in part (PowerShare, not kept).
    void setEd3kPartialPeers(uint32 n)
    {
        if (n != cold().ed3kPartialPeers)
            makeCold().ed3kPartialPeers = n;
    }
    /// Bytes uploaded over ed3k, all time; the statistic is eD2K's.
    [[nodiscard]] uint64 ed3kUploaded() const { return m_ed3kUploaded; }
    void addEd3kUploaded(uint64 bytes);
    /// Copies uploaded on eD2K and ed3k, all time.
    [[nodiscard]] double uploadedCopies() const;

    // ED2K publishing
    [[nodiscard]] bool publishedED2K() const { return m_publishedED2K; }
    void setPublishedED2K(bool val);

    // Kademlia
    [[nodiscard]] uint32 kadFileSearchID() const { return m_kadFileSearchID; }
    void setKadFileSearchID(uint32 id);
    /// Tell the shared list that something a list row shows has changed.
    void noteChanged();
    /// RowSerial of the last change a list row shows, the statistic's too.
    [[nodiscard]] uint64 rowSerial() const { return std::max(m_rowSerial.value(), statistic.rowSerial()); }

    [[nodiscard]] time_t lastPublishTimeKadSrc() const { return m_lastPublishTimeKadSrc; }
    void setLastPublishTimeKadSrc(time_t t, uint32 buddyIP = 0, uint16 buddyPort = 0);

    /// Is the file published as a Kad source right now — MFC
    /// CSharedFilesCtrl::IsSharedInKad (srchybrid/SharedFilesCtrl.cpp:1479-1487).
    [[nodiscard]] bool isSharedInKad() const;
    /// The rule behind isSharedInKad(), without the globals.
    [[nodiscard]] static bool sharedInKad(time_t now, time_t lastPublish, bool kadConnected,
                                          bool kadFirewalled, bool buddyMatches,
                                          bool udpOpenVerified, bool ipv6Route = false);

    /// Kad keywords of the file name, a collection's author key first. Made for the call:
    /// only PublishKeywordList asks, once per file.
    [[nodiscard]] std::vector<QString> kadKeywords() const;

    [[nodiscard]] time_t lastPublishTimeKadNotes() const { return m_lastPublishTimeKadNotes; }
    void setLastPublishTimeKadNotes(time_t t) { m_lastPublishTimeKadNotes = t; }

    [[nodiscard]] uint32 lastBuddyIP() const { return m_lastBuddyIP; }
    /// Buddy UDP port of the last source publish; FT_SERVERPORT carries it.
    [[nodiscard]] uint16 lastBuddyPort() const { return m_lastBuddyPort; }

    // Cached results of a Kad "notes" search (the only Kad lookup that returns a
    // filename for a given file hash). Keyed by the note publisher's source ID so
    // re-running the search never double-counts the same publisher. Persisted in the
    // .met record, pruned by the kadFileName{ExpiryDays,MaxCount} prefs.
    struct KadNoteInfo {
        QString fileName;
        QString comment;
        uint8   rating = 0;
        time_t  lastSeen = 0;
    };
    void addKadNote(const QByteArray& publisherId, const QString& fileName,
                    const QString& comment, uint8 rating, time_t now);
    [[nodiscard]] const std::map<QByteArray, KadNoteInfo>& kadNotes() const { return cold().kadNotes; }

    // ed3k-only: hashed while eD2K was disabled. No MD4/AICH: its file hash is the first
    // 16 bytes of its ed3k root, never an eD2K hash, kept out of every eD2K list/publish.
    [[nodiscard]] bool isEd3kOnly() const { return !cold().ed3kOnlyRoot.isEmpty(); }
    [[nodiscard]] bool hasEd2kHash() const override { return !isEd3kOnly(); }
    [[nodiscard]] const QByteArray& ed3kOnlyRoot() const { return cold().ed3kOnlyRoot; }
    /// @p root 32 B; also sets the file hash from it.
    void setEd3kOnlyRoot(const QByteArray& root);

    // AICH
    [[nodiscard]] bool isAICHRecoverHashSetAvailable() const { return m_aichRecoverHashSetAvailable; }
    /// RAM of this file object: names, tags, hash sets, Kad keywords and notes (estimate).
    [[nodiscard]] std::size_t memoryBytes() const;
    void setAICHRecoverHashSetAvailable(bool val) { m_aichRecoverHashSetAvailable = val; }

    // Metadata version
    [[nodiscard]] uint32 metaDataVer() const { return m_metaDataVer; }
    void setMetaDataVer(uint32 ver) { m_metaDataVer = ver; }
    /// Version stamped on tags this client extracted (MFC META_DATA_VER).
    static constexpr uint32 kMetaDataVer = 2;

    /// Version of the media extractor that last read this file; 0 = never read.
    /// Stamped whether or not it found anything, so a file with nothing to find is
    /// not read again on every start, and a better extractor still gets its turn.
    [[nodiscard]] uint32 mediaExtractVer() const { return m_mediaExtractVer; }
    void setMediaExtractVer(uint32 ver) { m_mediaExtractVer = ver; }
    /// True when updateMetaDataTags() has something new to offer this file.
    [[nodiscard]] bool mediaExtractIsStale() const;
    [[nodiscard]] bool hasMetaDataTags() const;

    /// A media header read: done off the main thread (a NAS file blocks for seconds, #200)
    struct MetaDataRead {
        bool readable = false;
        std::shared_ptr<const MediaInfo> info;   ///< null: nothing found
    };
    /// Reads @p path's media header. Thread-safe, touches no KnownFile.
    [[nodiscard]] static MetaDataRead readMetaData(const QString& path);
    /// Media tags from @p read (readMetaData of this file). No disk.
    void applyMetaData(const MetaDataRead& read);

    // Media metadata extraction: readMetaData + applyMetaData in one, reads on the caller's thread
    void updateMetaDataTags();
    void removeMetaDataTags();

    // Frame grabbing request (emits signal only — GUI spawns thread)
    void requestGrabFrames(uint8 count, double startTime,
                           bool reduceColor, uint16 maxWidth);

    // Upload client tracking
    void addUploadingClient(UpDownClient* client);
    void removeUploadingClient(UpDownClient* client);
    /// Make every uploading client let go of this file. The destructor calls it too.
    void detachUploadingClients();
    [[nodiscard]] const std::vector<UpDownClient*>& uploadingClients() const { return cold().uploadingClients; }
    [[nodiscard]] int uploadingClientCount() const { return static_cast<int>(cold().uploadingClients.size()); }
    [[nodiscard]] bool hasUploadingClients() const { return !cold().uploadingClients.empty(); }

    // Complete sources tracking
    [[nodiscard]] uint16 completeSourcesCount() const { return m_completeSourcesCount; }
    [[nodiscard]] uint16 completeSourcesCountLo() const { return m_completeSourcesCountLo; }
    [[nodiscard]] uint16 completeSourcesCountHi() const { return m_completeSourcesCountHi; }
    [[nodiscard]] time_t completeSourcesTime() const { return m_completeSourcesTime; }

    // Part frequency
    [[nodiscard]] const std::vector<uint16>& availPartFrequency() const { return cold().availPartFrequency; }

    // Statistics
    StatisticFile statistic;

    /// All-time uploaded bytes over the file size. An empty file counts as served.
    [[nodiscard]] double allTimeUploadRatio() const
    {
        const uint64 size = static_cast<uint64>(fileSize());
        return size ? static_cast<double>(statistic.allTimeTransferred()) / static_cast<double>(size) : 1.0;
    }

    // Hashing — creates MD4 hashset and AICH from disk file
    /// Size and date a directory scan saw for a file.
    struct FileStamp {
        uint64 size = 0;
        time_t mtime = 0;
    };

    /// @param scanned       What the scan that queued this file saw, if anything. A
    ///                      file that differs by the time it is opened is not read.
    /// @param changedSinceScan  Set when that is why the call returned false.
    /// @param cancel        Set from another thread to stop reading; the call then
    ///                      returns false without logging (MFC IsClosing() checks,
    ///                      srchybrid/KnownFile.cpp:413).
    /// @param progressCallback  Bytes read so far, of the file size.
    /// @param side          Fed every byte read (ed3k's hash from the same read); the
    ///                      caller finishes it when this returns true.
    bool createFromFile(const QString& directory, const QString& filename,
                        std::function<void(uint64)> progressCallback = {},
                        const FileStamp* scanned = nullptr, bool* changedSinceScan = nullptr,
                        const std::atomic<bool>* cancel = nullptr, SideHash* side = nullptr);
    /// eD2K disabled: @p side alone (its root() is the key), no MD4/AICH. @p side required.
    bool createFromFileEd3kOnly(const QString& directory, const QString& filename,
                                std::function<void(uint64)> progressCallback, const FileStamp* scanned,
                                bool* changedSinceScan, const std::atomic<bool>* cancel, SideHash* side);
    /// createFromFile hashes AICH on its own thread from this size up (tests: 0 / max)
    static inline std::atomic<uint64> aichPipeFrom = 16ull << 20;
    bool createAICHHashSetOnly();
    /// Read @p path and build its complete AICH recovery set into @p out. Touches no
    /// KnownFile, so it is safe on a worker thread. @p onProgress: bytes read, per part.
    static bool buildAICHHashSet(const QString& path, uint64 expectedSize,
                                 AICHRecoveryHashSet& out,
                                 const std::atomic<bool>* cancel = nullptr,
                                 const std::function<void(uint64, uint64)>& onProgress = {});

    // Core hash computation
    /// @param cancel  checked before every read; a cancelled call returns false
    static bool createHash(QIODevice& device, uint64 length,
                           uint8* md4HashOut, AICHHashTree* aichTree,
                           const std::atomic<bool>* cancel = nullptr, SideHash* side = nullptr);
    static bool createHashFromFile(const QString& filePath, uint64 length,
                                   uint8* md4HashOut, AICHHashTree* aichTree);
    static bool createHashFromMemory(const uint8* data, uint32 size,
                                     uint8* md4HashOut, AICHHashTree* aichTree);

    // Protocol
    virtual std::unique_ptr<Packet> createSrcInfoPacket(const UpDownClient* forClient,
                                                         uint8 version, uint16 options) const;

    // Kad publishing
    /// @p addressChangedAt: a record sent before it names an old address of ours, due at once.
    bool publishSrc(time_t addressChangedAt = 0);
    bool publishNotes();

    void updateFileRatingCommentAvail(bool forceUpdate = false) override;
    /// Rebuild part availability from the peers uploading this file, and refresh the
    /// complete-source estimate at most once a minute. PartFile overrides it to count
    /// download sources instead. MFC KnownFile.cpp:204.
    virtual void updatePartsInfo();

    // Comment / rating — the user's own, i.e. the write half of
    // AbstractFile::loadComment(). Distinct from hasComment()/userRating(), which
    // aggregate what *other* people said and belong to updateFileRatingCommentAvail().
    // They live on KnownFile rather than AbstractFile for MFC's reason: only a known
    // file has the uploading-client list a new comment has to be pushed to.

    /// Port of CKnownFile::SetFileComment (srchybrid/KnownFile.cpp:1161). A no-op when
    /// unchanged; otherwise persists to fileinfo.ini, clears the Kad notes republish
    /// timer so PublishNotes goes out again, and marks every client we are uploading
    /// to so its next OP_FILEDESC carries the new text. Truncated to
    /// MAXFILECOMMENTLEN — neither a peer nor a Kad note will carry more.
    void setFileComment(const QString& comment);

    /// Port of CKnownFile::SetFileRating (srchybrid/KnownFile.cpp:1174).
    /// 0 = not rated, 1 = fake, 2..5 = poor..excellent; anything else is ignored.
    void setFileRating(uint32 rating);

    // Collection support (for .emulecollection files shared on the network)
    [[nodiscard]] Collection* collection() const { return m_collection.get(); }
    void setCollection(std::unique_ptr<Collection> coll);

protected:
    /// fileUpdated(), when somebody asked for the notifier.
    void emitFileUpdated()
    {
        if (m_notifier)
            emit m_notifier->fileUpdated();
    }

    bool loadTagsFromFile(FileDataIO& file);
    bool loadDateFromFile(FileDataIO& file);

    // Extended Source Exchange: write one source's variable tag block (tagCount + tags),
    // replacing the fixed serverIP/serverPort record so a source can carry its public IPv6.
    // Shared by KnownFile::createSrcInfoPacket and PartFile::createSrcInfoPacket.
    // @p peerSkipsUnknownTags is the *requester's* MODMISC_EXTXS_SKIPTAGS bit — only then may
    // the user-hash and crypt-options tags be added; see the comment at the emission site.
    void writeExtendedSourceExchangeData(SafeMemFile& data, const UpDownClient* src,
                                         bool peerSkipsUnknownTags) const;

    /// The whole source-exchange packet format in one place: version/ExtSX selection,
    /// header, source cap, the ID field, and either the tag block or the legacy
    /// serverIP/userHash/crypt tail. Both createSrcInfoPacket overrides funnel through
    /// here so the two sides cannot drift — they differ only in which clients they
    /// offer (@p candidates) and how they judge one usable (@p eligible), since the
    /// upload side reads upPartStatus() and the download side partStatus().
    /// @param eligible  Called per candidate before the low-ID/self filters below;
    ///                  return false to skip it. Returns nullptr if nothing qualifies.
    [[nodiscard]] std::unique_ptr<Packet> buildSrcInfoPacket(
        const UpDownClient* forClient, uint8 version,
        const std::vector<UpDownClient*>& candidates,
        const std::function<bool(const UpDownClient*)>& eligible) const;

    // Kad notes cache (re)serialization — shared by KnownFile (known.met) and
    // PartFile (.part.met) so both record formats use one implementation.
    [[nodiscard]] QByteArray serializeKadNotes() const;
    void deserializeKadNotes(const QByteArray& blob);
    /// FT_POWERSHAREAUTO: the automatic state, its switch in wall clock time.
    [[nodiscard]] QByteArray packPowerShareAuto() const;
    void unpackPowerShareAuto(const QByteArray& blob);

    /// Fold the complete-source counts our peers report into count/Lo/Hi and stamp the
    /// next refresh. @p seen is the lowest part frequency we see ourselves; @p blend
    /// mixes 80% network with 20% of that, which MFC does for a part file
    /// (PartFile.cpp:2596-2655) but not for a complete one (KnownFile.cpp:255-291).
    void updateCompleteSourceCounts(std::vector<uint16>& peerCounts, uint16 seen, bool blend);
    /// A file just completed here is a complete source; the count is refreshed next.
    void ensureOneCompleteSource()
    {
        if (m_completeSourcesCount == 0)
            m_completeSourcesCount = m_completeSourcesCountLo = m_completeSourcesCountHi = 1;
        m_completeSourcesTime = 0;
        noteRowChanged();
    }
    [[nodiscard]] bool completeSourcesDue(time_t now) const { return now - m_completeSourcesTime > 0; }

protected:
    uint32 m_category = 0;
    bool m_categorySet = false;   ///< given one before, 0 included: adoptCategory() keeps off

private:
    /// createFromFile*: opens the file, checks it against @p scanned and takes its name,
    /// size and date. false: not to be read (open failed or changed since the scan)
    bool openForHashing(QFile& file, const QString& directory, const QString& filename,
                        const FileStamp* scanned, bool* changedSinceScan);
    /// createFromFile*: gone, or size or date moved during the read (still being written).
    /// Closes @p file on Windows: read it to the end before.
    [[nodiscard]] bool changedWhileHashed(QFile& file) const;

    void pruneKadNotes();  // drop expired entries, then cap to the newest N

    /// Flag every peer we are uploading this file to, so its next OP_FILEDESC carries
    /// the comment we just changed (MFC walks m_ClientUploadList in both setters).
    void markUploadersCommentDirty();

    /// True when `src` holds at least one chunk the requester still wants, so it is
    /// worth exchanging. `requesterParts` is the requester's upload part status; an
    /// empty one means it doesn't report chunk status, in which case any source with
    /// at least one complete part qualifies.
    [[nodiscard]] bool sourceHasNeededPart(const UpDownClient* src,
                                           const std::vector<uint8>& requesterParts) const;

    std::unique_ptr<FileNotifier> m_notifier;   ///< null: nobody asked for it
    std::unique_ptr<Collection> m_collection;
    /// Take master + part hashes from a finished set and save it to known2. Returns
    /// whether recovery data can now be served.
    bool adoptAndStoreAICHHashSet(AICHRecoveryHashSet& hashSet);

    /// What few files of a share have: made on the first write, then kept, so a reference
    /// into it stays good as long as the file. Main thread writes, as with the rest.
    struct Cold {
        std::vector<UpDownClient*> uploadingClients;
        std::vector<uint16> availPartFrequency;
        std::map<QByteArray, KadNoteInfo> kadNotes;
        QByteArray ed3kOnlyRoot;   ///< isEd3kOnly(): its ed3k root
        SourceAvailability sourceAvailability;
        uint64 powerShareAutoSince = 0;
        uint32 ed3kPartialPeers = 0;
    };
    /// To read: all empty while there is none.
    [[nodiscard]] const Cold& cold() const
    {
        static const Cold kNone;
        return m_cold ? *m_cold : kNone;
    }
    /// To write.
    [[nodiscard]] Cold& makeCold()
    {
        if (!m_cold)
            m_cold = std::make_unique<Cold>();
        return *m_cold;
    }
    std::unique_ptr<Cold> m_cold;

    time_t m_utcLastModified = static_cast<time_t>(-1);
    time_t m_timeLastSeen = 0;
    time_t m_lastPublishTimeKadSrc = 0;
    time_t m_lastPublishTimeKadNotes = 0;
    time_t m_completeSourcesTime = 0;

    uint64 m_ed3kUploaded = 0;
    uint32 m_kadFileSearchID = 0;
    uint32 m_lastBuddyIP = 0;
    uint16 m_lastBuddyPort = 0;
    uint32 m_metaDataVer = 0;
    uint32 m_mediaExtractVer = 0;

    uint16 m_partCount = 0;
    uint16 m_ed2kPartCount = 0;
    uint16 m_completeSourcesCount = 1;
    uint16 m_completeSourcesCountLo = 1;
    uint16 m_completeSourcesCountHi = 1;

    int8 m_powerShareOverride = kPowerShareDefault;
    bool m_powerShareAutoOn = false;
    bool m_powerShareGuessed = false;
    uint8 m_upPriority = kPrNormal;
    bool m_autoUpPriority = true;
    bool m_publishedED2K = false;
    bool m_aichRecoverHashSetAvailable = false;
};

} // namespace eMule
