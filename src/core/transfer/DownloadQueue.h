#pragma once

/// @file DownloadQueue.h
/// @brief Download queue manager — port of MFC CDownloadQueue.
///
/// Manages in-progress downloads (PartFile objects), provides file lookup,
/// add/remove, priority sorting, periodic processing, source management
/// with IPFilter/dead-source/dedup checks, and server UDP source queries.

#include "client/ClientStateDefs.h"
#include "kademlia/Kademlia.h"
#include "net/Address.h"
#include "utils/EntityList.h"
#include "utils/RowSerial.h"
#include "utils/StorageWatch.h"
#include "utils/Types.h"

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QStringList>

#include <array>
#include <vector>
#include <ctime>
#include <deque>
#include <map>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

class tst_DownloadQueue;  // fwd-decl for the white-box unit-test friend below

namespace eMule {

class ClientList;
class HostResolver;
class IPFilter;
class KnownFileList;
class PartFile;
class Preferences;
struct PartMetPreload;
class SafeMemFile;
class SearchFile;
class Server;
class ServerConnect;
class SharedFileList;
class UpDownClient;
struct ED2KLinkSource;

/// ED2K user ID standing in for "this source has no usable IPv4". A value below
/// 0x01000000 reads back as a LowID, which is exactly the semantics we want; Kad buddy
/// sources use the same marker.
inline constexpr uint32 kNoIPv4SourceId = 1;

/// Identity and capability hints a source ingress may carry beyond address and port.
/// Namespace scope rather than nested in DownloadQueue: a nested type's default member
/// initializers are not yet parsed where addVettedSource() names `{}` as a default argument.
struct SourceHints {
    uint32       serverIP       = 0;        ///< network byte order
    uint16       serverPort     = 0;
    const uint8* userHash       = nullptr;  ///< 16 bytes, or null
    uint8        connectOptions = 0;        ///< bits setConnectOptions() decodes
    uint16       kadPort        = 0;
    uint16       udpPort        = 0;
};

class DownloadQueue : public EntityList<PartFile> {
    Q_OBJECT

    // White-box access for the unit test (drives the private global-UDP-source
    // rotation state machine deterministically).
    friend class ::tst_DownloadQueue;

public:
    explicit DownloadQueue(QObject* parent = nullptr);
    ~DownloadQueue() override;

    DownloadQueue(const DownloadQueue&) = delete;
    DownloadQueue& operator=(const DownloadQueue&) = delete;

    // -- Init — scan temp dirs for .part.met files ----------------------------

    void init(const QStringList& tempDirs);

    /// The .part.met files init() loads, in its order. With loadPartMet() and a
    /// closing sortByPriority() this is init() in steps, for a caller that has an
    /// event loop to keep alive in between.
    [[nodiscard]] static QStringList partMetFiles(const QStringList& tempDirs);
    /// Load one of them, falling back to its .bak.
    /// @param preload  met bytes and .part stats read off-thread (PartMetPreload::read)
    void loadPartMet(const QString& metPath, const PartMetPreload* preload = nullptr);
    /// A temp dir back (disk plugged in again): its .part.met files not loaded yet
    /// @return how many were taken up
    int takeUpPartMets(const std::vector<PartMetPreload>& mets);

    /// Re-register every eligible part file with SharedFileList.
    ///
    /// SharedFileList::reload() clears its map, so a re-scan of the shared directories
    /// would otherwise silently drop every part file and leave us unadvertised as a
    /// partial source until the next part completed. MFC re-adds them for the same
    /// reason, from CSharedFileList::FindSharedFiles
    /// (srchybrid/DownloadQueue.cpp:68-75, srchybrid/SharedFileList.cpp:551).
    void addPartFilesToShare();

    // -- File management ------------------------------------------------------

    void addDownload(PartFile* file, bool paused = false);
    /// Refuses eNode meta hashes (torrent/Usenet rows). Empty @p tempDir = defaultTempDir(@p category).
    bool addDownloadFromED2KLink(const QString& link, const QString& tempDir,
                                  uint32 category = 0, bool paused = false);
    /// Temp dir of a new download: the one on the disk of @p category's incoming folder
    /// (completion renames, no copy), else the first; no temp dir: <configDir>/Temp.
    [[nodiscard]] static QString defaultTempDir(uint32 category = 0);
    void removeFile(PartFile* file);
    /// Cancel a download for good: remember the hash as cancelled, delete its temp
    /// files, unlink it from queue, known and shared lists and free it.
    /// The pointer is dead afterwards. A complete file instead has the finished
    /// file deleted from disk and leaves the queue (MFC MP_CANCEL); a completing
    /// one is left alone.
    void cancelFile(PartFile* file);
    void deleteAll();
    [[nodiscard]] int fileCount() const { return count(); }

    // -- Lookup ---------------------------------------------------------------

    [[nodiscard]] PartFile* fileByID(const uint8* hash) const;
    /// The source a UDP answer came from. Exact address + UDP port first; with
    /// @p ignorePortOnUniqueIP the only source on that address (a NAT may remap the
    /// port). MFC CDownloadQueue::GetDownloadClientByIP_UDP (DownloadQueue.cpp:1072).
    [[nodiscard]] UpDownClient* downloadClientByIP_UDP(const Address& addr, uint16 udpPort,
                                                       bool ignorePortOnUniqueIP,
                                                       bool* multipleIPs = nullptr) const;
    [[nodiscard]] PartFile* fileByIndex(int index) const;
    /// The file that owns the Kad source search @p id, if any.
    /// MFC CDownloadQueue::GetFileByKadFileSearchID (DownloadQueue.cpp:439).
    [[nodiscard]] PartFile* fileByKadFileSearchID(uint32 id) const;
    /// Shared (complete or part) or queued. MFC IsFileExisting: refuses a file
    /// that was downloaded already.
    [[nodiscard]] bool isFileExisting(const uint8* hash, bool logWarnings = false) const;
    /// The user's downloads; hidden candidates (PartFile::isCandidate) left out.
    [[nodiscard]] const std::vector<PartFile*>& files() const;
    /// Hashes that left files() after serial @p since (RowSerial); nullopt: not known that far
    /// back, the whole list is needed.
    [[nodiscard]] std::optional<std::vector<std::array<uint8, 16>>> removedSince(uint64 since) const;
    /// Anything about any row may have changed (preferences): removedSince() knows nothing older.
    void resyncRows();

    // -- Hidden candidates (Ed3kCandidates) -------------------------------------

    /// Queues @p file (setCandidate(true)) hidden: asked for like any download, very low
    /// priority. false: the hash is queued already (not taken).
    bool addCandidate(PartFile* file);
    /// Deletes a candidate with its temp files; no cancelled hash, no fileRemoved.
    void removeCandidate(PartFile* file);
    /// The user's download of @p hash; a candidate is not one.
    [[nodiscard]] PartFile* userFileByID(const uint8* hash) const;

    // -- Source management (basic) --------------------------------------------

    /// Add a freshly built source client. MFC CheckAndAddSource (srchybrid/DownloadQueue.cpp:454).
    /// @return the client now sourcing @p file — @p source, or an already known client it
    /// was folded into — or nullptr when rejected. Whenever the result is not @p source,
    /// the caller still owns @p source and must delete it.
    UpDownClient* checkAndAddSource(PartFile* file, UpDownClient* source);
    /// Add a client we are already talking to — one that asked us for a file we happen to
    /// be downloading — as a source for it. Unlike checkAndAddSource() the client stays in
    /// the ClientList either way, and a client that already sources another file becomes an
    /// A4AF request instead. MFC CheckAndAddKnownSource (srchybrid/DownloadQueue.cpp:540).
    /// @param ignoreGlobalDeadList a peer talking to us is alive whatever we concluded.
    bool checkAndAddKnownSource(PartFile* file, UpDownClient* source,
                                bool ignoreGlobalDeadList = false);
    void removeSource(UpDownClient* source);
    /// Check every indexed duplicate lookup against a full scan and abort on a
    /// difference. For tests; costs what the index saves.
    static void setVerifySourceIndex(bool on) { m_verifySourceIndex = on; }

    /// Vet one peer address the way every untrusted source ingress must: isGoodIP, the IP
    /// filter and the ban list. Returns a null Address when the address is unusable.
    [[nodiscard]] Address vetPeerAddress(const Address& addr) const;

    /// Build, inject and dial one peer source that has already been address-vetted.
    ///
    /// Owns the checks shared by every ingress — the firewalled-LowID drop and the
    /// per-file source cap — plus client construction and the connect attempt.
    /// @param ed2kUserId network-order IPv4 for a HighID, the raw low value for a LowID,
    ///                   or kNoIPv4SourceId when only IPv6 is usable.
    bool addVettedSource(PartFile* file, uint32 ed2kUserId, const Address& v6, uint16 port,
                         SourceFrom from, const SourceHints& hints = {});

    /// Seed @p file with the source hints carried by an eD2K link.
    ///
    /// IP literals are added immediately; hostnames are resolved asynchronously (A and
    /// AAAA) and the file is re-looked-up by hash when the answer arrives, so a
    /// meanwhile-removed download is handled safely. Link text is untrusted, so the
    /// number of DNS lookups one link may trigger is capped (kMaxLinkDnsSources).
    void addLinkSources(PartFile* file, const std::vector<ED2KLinkSource>& sources);

    /// Upper bound on hostname lookups triggered by a single link.
    static constexpr int kMaxLinkDnsSources = 4;

    /// Seed @p file with what the search result it was started from already knows: the
    /// clients that answered for it and its AICH hash. MFC CDownloadQueue::
    /// AddSearchToDownload and CPartFile(CSearchFile*). @p result is the top-level row;
    /// its children are read too, since merged answers keep their clients there.
    void seedFromSearchResult(PartFile* file, const SearchFile& result);

    /// Add a Kad-discovered file source. Finds the matching PartFile by hash
    /// and stores the source info for later connection.
    /// sourceType: 1/4=non-firewalled, 3/5=firewalled+buddy, 6=direct UDP callback, 7=routes in tags.
    void addKadSourceResult(const kad::Kademlia::KadSourceResult& result);

    /// A Kad `ip6` route (type 7) failed before any hello: that address is not dialled
    /// again for kFailedKadIPv6Secs, whatever record names it (ipv6-spec §5.6.2).
    void noteKadIPv6RouteFailed(const Address& address);
    [[nodiscard]] bool isKadIPv6RouteFailed(const Address& address);
    static constexpr time_t kFailedKadIPv6Secs = 3600;

    /// Store a Kad "notes" search result (filename + rating + comment) on the
    /// matching file — an in-progress download or an already-completed known file.
    /// Dedups by the note publisher's source ID and persists the result.
    void addKadNoteResult(const uint8* fileHash, const uint8* publisherId,
                          const QString& name, uint8 rating, const QString& comment);

    /// Process OP_FOUNDSOURCES / OP_FOUNDSOURCES_OBFU from the connected server.
    void addServerSourceResult(const uint8* data, uint32 size, bool obfuscated);

    /// Process an OP_GLOBFOUNDSOURCES (0x9B) UDP reply, which may pack several
    /// files' source blocks in one datagram. Sources are attributed to the
    /// answering server (`from`). Port of the OP_GLOBFOUNDSOURCES case in
    /// CUDPSocket::ProcessPacket.
    void addUDPGlobalSources(const uint8* data, uint32 size, const Endpoint& from);
    /// Record that @p server was sent a global source request at @p tick; only such a
    /// server's OP_GLOBFOUNDSOURCES is taken for the next two minutes.
    void noteUdpSourceRequest(const Address& server, uint64 tick);

    // -- Queue operations -----------------------------------------------------

    /// Resume the highest-ranked paused download. @p category -1 means "any";
    /// otherwise only that category is considered.
    /// @return whether a download was actually resumed — which is how
    /// startNextFileIfPrefs() knows a same-category search came up empty.
    bool startNextFile(int category = -1);

    /// What to do once a download in @p category finishes, per the user's
    /// "start next paused file" preferences. Port of MFC's
    /// StartNextFileIfPrefs (srchybrid/DownloadQueue.cpp:221-226), whose
    /// tri-state this port stores as three booleans: off; any category; prefer
    /// the same category but fall back; only the same category.
    void startNextFileIfPrefs(int category);

    /// The download limit an upload of @p maxUpBytes allows: below 4 KB/s up at most
    /// 3x comes down, up to 12 KB/s 4x, below 20 5x, from there 10x (SpeedRules.h). Bytes per second, 0 = unlimited on both sides.
    [[nodiscard]] static uint64 ratioLimitedDownload(uint64 maxDownBytes, uint64 maxUpBytes);
    /// The upload the ratio is taken from, bytes/s, 0 = unlimited: the measured rate while USS
    /// steers it and somebody waits (MFC GetMaxDownloadInBytesPerSec(true)), else the configured
    /// limit, without one the line capacity. The few-minute average upload replaces either when
    /// it is off by more than 50 % (ratioBase), but never goes above a configured limit.
    [[nodiscard]] static uint64 ratioUploadBytes();
    /// Same, limits read from @p prefs (the webserver's prefs object)
    [[nodiscard]] static uint64 ratioUploadBytes(const Preferences& prefs);
    /// Ratio base, bytes/s: @p capBytes (upload limit or line capacity), or @p avgBytes when it
    /// diverges more than 50 % from it; a low avg only counts with @p demand (clients
    /// waiting and uploads running) and is measured against @p shareBytes, eMule's part of
    /// @p capBytes next to BitTorrent and hoster uploads. 0 avg = no measurement yet; 0 result = no ratio.
    [[nodiscard]] static uint64 ratioBase(uint64 capBytes, uint64 avgBytes, bool demand, uint64 shareBytes);

    void sortByPriority();
    /// Sort at the start of the next process() pass; safe while the list is being walked.
    void requestPrioritySort() { m_prioritySortPending = true; }
    void process();

    // Source requests to the connected server — MFC srchybrid/DownloadQueue.cpp:1279-1395.
    // Files queue up here and go out a frame at a time from process().
    void sendLocalSrcRequest(PartFile* file);
    void removeLocalServerRequest(PartFile* file);
    /// New server session: forget the old queue and let every file ask again.
    void resetLocalServerRequests();

    /// Pause every download that cannot be written, and resume them when the
    /// volume has room again. Mirrors MFC's CDownloadQueue::CheckDiskspace
    /// (srchybrid/DownloadQueue.cpp:964).
    ///
    /// The pause is *not* the user's pause: PartFile::pauseFile(true) leaves
    /// m_paused clear and reports Insufficient instead, so a file paused for
    /// space resumes by itself and one the user paused stays paused. That whole
    /// mechanism was already ported and had no caller until now.
    void checkDiskspace();

    /// Before a flush: may `file` write `bytes` more without its volume going
    /// under the floor? Charges them against the volume's budget when it may.
    /// Unknown free space and a switched-off check both say yes.
    [[nodiscard]] bool reserveForWrite(const PartFile* file, uint64 bytes);

    /// Replaces the free-space measurement, for tests. With a probe set every
    /// distinct temp directory counts as its own volume.
    using FreeSpaceProbe = std::function<std::optional<uint64>(const QString& dir)>;
    void setFreeSpaceProbe(FreeSpaceProbe probe);

    /// A parked file comes back at floor + min(what the parked files need, this).
    static constexpr uint64 kDiskResumeHeadroom = 1024ull * 1024 * 1024;

    /// checkDiskspace() at most every kDiskCheckIntervalMs, for the tick to
    /// call. MFC re-checks every 15 minutes (DISKSPACERECHECKTIME); a write
    /// failure calls the unthrottled one directly instead of waiting.
    /// After an add: at most once a second.
    void checkDiskspaceTimed();

    /// Are the folders of the files there (disk unplugged)? Looked up on a worker; process()
    /// asks every 30 s. Sets PartFile::missingFolder.
    void checkStorage();
    void setStorageCheckMsForTests(qint64 ms) { m_storage.setIntervalForTests(ms); }

    // -- Category management --------------------------------------------------
    //
    // A download's category is an index into Preferences::categories(), so
    // every list mutation has to renumber the downloads that point past it.
    // MFC keeps the same pair (ResetCatParts / MoveCat,
    // srchybrid/DownloadQueue.cpp:1105-1115, 1202-1220).

    /// The downloads a bulk action on category tab @p category covers, MFC
    /// SetCatStatus: its members; for tab 0 what that tab shows (everything, or its
    /// view filter's choice); -1 everything; -2 the uncategorised ones.
    [[nodiscard]] std::vector<PartFile*> filesInCategoryScope(int category) const;
    void setCatStatus(int category, bool paused);
    /// Stop (not pause) them — the scheduler's action, MFC MP_STOP.
    void stopCategory(int category);

    /// A source the user typed in — MFC CAddSourceDlg. The address is vetted like
    /// any untrusted one; false when it is not usable or the file takes no more,
    /// @p why then says which, for the user.
    bool addUserSource(PartFile* file, const QString& host, uint16 port, QString* why = nullptr);
    /// An HTTP source the user typed in.
    bool addUserUrlSource(PartFile* file, const QString& url);
    /// Take the category's files off automatic priority and give them @p newPrio
    /// (MFC RemoveAutoPrioInCat). Category 0 means every file.
    void removeAutoPrioInCat(uint32 category, uint8 newPrio);

    /// Point every download at where its category has moved to.
    ///
    /// @param oldToNew  old index -> new index. An index the map does not
    ///        mention has been deleted, and its downloads fall back to 0.
    ///
    /// One primitive instead of MFC's two (ResetCatParts for a deletion,
    /// MoveCat for a reorder — srchybrid/DownloadQueue.cpp:1105, 1202). Both are
    /// special cases of a remap, and inferring which one happened from the
    /// before/after lengths is exactly the guess that re-files a download into
    /// the wrong category when the user removes one *and* reorders in the same
    /// edit — which the GUI, sending the whole list at once, can do.
    void remapCategories(const QHash<uint32, uint32>& oldToNew);

    /// Give a brand-new download the category whose autocat pattern matches its
    /// name, if any. Called from addDownload(); never overrides a category the
    /// caller already chose.
    void applyAutoCategory(PartFile* file) const;

    // -- List integration -----------------------------------------------------

    void setSharedFileList(SharedFileList* sfl) { m_sharedFileList = sfl; }
    void setKnownFileList(KnownFileList* kfl) { m_knownFileList = kfl; }
    void setIPFilter(IPFilter* filter) { m_ipFilter = filter; }
    void setClientList(ClientList* cl) { m_clientList = cl; }
    void setServerConnect(ServerConnect* sc) { m_serverConnect = sc; }

    // -- Kad file request rate-limiter ----------------------------------------

    [[nodiscard]] bool doKademliaFileRequest() const;
    void setLastKademliaFileRequest();
    /// The file the next Kad source search goes to: of those that want one, the one
    /// with the fewest valid sources (ties: queue order). Null if none wants one.
    [[nodiscard]] PartFile* pickKadSearchFile(uint64 curTick) const;
    /// True if `file` is that one. Only meaningful inside process().
    [[nodiscard]] bool isKadSearchTurn(const PartFile* file) const { return file == m_kadSearchTurn; }

    // -- Stats ----------------------------------------------------------------

    [[nodiscard]] uint32 datarate() const { return m_datarate; }
    /// Mean rate over the samples of the last @p windowMs (bytes/s). Shorter than
    /// datarate()'s 10 s MFC window; the ED2K/Usenet split reads it.
    [[nodiscard]] uint32 datarateOver(uint32 windowMs) const;
    [[nodiscard]] bool hasActiveTransfers() const;
    [[nodiscard]] uint32 completedDownloadCount() const { return m_successfulDownCount; }

    /// A source left Downloading (srchybrid/DownloadClient.cpp:676-682): successful
    /// if it delivered anything and did not end in an error.
    void noteDownloadSession(bool successful, uint32 seconds);
    [[nodiscard]] uint32 successfulDownSessions() const { return m_downSessionsOk; }
    [[nodiscard]] uint32 failedDownSessions() const { return m_downSessionsFailed; }
    [[nodiscard]] uint64 totalDownSessionTime() const { return m_downSessionSeconds; }
    [[nodiscard]] uint32 averageDownTime() const;

    /// UDP file re-asks sent this session, and how many of them went unanswered.
    /// MFC CDownloadQueue::AddUDPFileReasks / AddFailedUDPFileReasks
    /// (srchybrid/DownloadQueue.h:114-117). A re-ask is charged as failed at the head of
    /// UpDownClient::askForDownload(), i.e. when we fall back to TCP while the datagram
    /// is still outstanding. Session counters, like their neighbours above — the
    /// statistics reset deliberately leaves them running.
    /// Sources of all downloads by state, origin and network (MFC SDownloadStats).
    struct SourceStats {
        uint32 total = 0, transferring = 0;
        uint32 onQueue = 0, queueFull = 0, noNeededParts = 0, asking = 0, recvHashset = 0;
        uint32 connecting = 0, viaServerCallback = 0, tooManyConns = 0, lowToLow = 0;
        uint32 unknown = 0, problematic = 0, banned = 0, a4af = 0;
        uint32 fromServer = 0, fromKad = 0, fromSourceExchange = 0, fromPassive = 0;
        uint32 netEd2k = 0, netKad = 0, netBoth = 0;
        uint32 deadPerFile = 0;
    };
    [[nodiscard]] SourceStats sourceStats() const;

    void addUDPFileReasks() { ++m_udpFileReasks; }
    [[nodiscard]] uint32 udpFileReasks() const { return m_udpFileReasks; }
    void addFailedUDPFileReasks() { ++m_failedUDPFileReasks; }
    [[nodiscard]] uint32 failedUDPFileReasks() const { return m_failedUDPFileReasks; }

signals:
    void fileAdded(eMule::PartFile* file);
    void fileRemoved(eMule::PartFile* file);
    void fileCompleted(eMule::PartFile* file);
    /// A candidate left the queue (discarded, or the user added its hash as a download).
    void candidateRemoved(const QByteArray& md4);

private:
    /// Downloads whose .part is gone: their .met is renamed *.orphan once, so the error
    /// does not repeat every start. Only where another download of the same folder
    /// loaded: a folder on an absent drive is left alone.
    void retireMissingDataMets();

    /// Filters both source-add paths share: stopped download, obfuscation compatibility,
    /// a usable High ID, the IP filter and the global dead list.
    [[nodiscard]] bool sourceFiltersPass(PartFile* file, UpDownClient* source,
                                        bool ignoreGlobalDeadList) const;

    /// Same advertised IPv6 and TCP port. Not in MFC; kept out of UpDownClient::compare()
    /// because an advertised address must not re-home a live socket in attachToAlreadyKnown.
    /// checkAndAddSource(), then delete @p client if unused or dial it if fresh.
    /// @return whether @p file gained a source.
    bool addSourceAndConnect(PartFile* file, UpDownClient* client);

    static inline bool m_verifySourceIndex = false;

    void storageChecked(const StorageAnswer& answer);
    /// Where finished files go: the incoming dir and the categories' own.
    [[nodiscard]] static QStringList finishedDirs();
    StorageWatch m_storage{this, [this](const StorageAnswer& a) { storageChecked(a); }};

    /// When the volume was last measured, for checkDiskspaceTimed().
    QElapsedTimer m_diskCheckClock;

    [[nodiscard]] static bool diskCheckApplies(const PartFile* file);
    [[nodiscard]] QString volumeKey(const QString& dir) const;
    /// Free bytes on dir's volume; cached for a second unless `fresh`.
    /// Without a probe injected it never asks the disk here: the last answer, and a
    /// new one is fetched on a worker when that is older.
    [[nodiscard]] std::optional<uint64> probeFreeSpace(const QString& dir, bool fresh);
    /// Measures @p key on a worker; @p sweep: then pause / resume its files.
    void measureVolume(const QString& key, const QString& dir, bool sweep);
    void onVolumeMeasured(const QString& key, std::optional<uint64> free);
    /// checkDiskspace() for the volumes @p measured, off m_volumeFree.
    void sweepDiskspace(const QSet<QString>& measured);

    struct VolumeFree {
        std::optional<uint64> free;
        qint64 stamp = -1;
        bool measuring = false;
        bool sweep = false;   ///< a sweep waits for the answer
    };
    QHash<QString, VolumeFree> m_volumeFree;
    QElapsedTimer m_volumeClock;
    FreeSpaceProbe m_freeSpaceProbe;

    /// Volumes whose "no room" line has already been said for the current stall.
    QSet<QString> m_diskStalled;

    void onDownloadCompleted(PartFile* file);
    void connectPartFileSignals(PartFile* file);

    // Shared server-source parsing (TCP OP_FOUNDSOURCES and UDP OP_GLOBFOUNDSOURCES).
    // parseServerSourceBlock reads one [count][source...] block starting at `offset`
    // (the count byte) and returns the offset past it; addServerSourceClient runs the
    // per-source validation and construction.
    uint32 parseServerSourceBlock(PartFile* file, const uint8* data, uint32 size,
                                  uint32 offset, bool obfuscated,
                                  uint32 srvIP, uint16 srvPort);
    void addServerSourceClient(PartFile* file, uint32 userId, uint16 port,
                               bool obfuscated, uint8 cryptFlags,
                               const uint8* userHash, bool hasHash,
                               uint32 srvIP, uint16 srvPort);
    // S3a inline-sentinel counterpart: build a source from an inline IPv6 (16 bytes).
    void addServerSourceClientIPv6(PartFile* file, const uint8* ipv6, uint16 port,
                                   bool obfuscated, uint8 cryptFlags,
                                   const uint8* userHash, bool hasHash);

    // Shared source construction for the server and link paths. Vetting stays with the
    // callers, since each ingress trusts its input differently.
    // @param ed2kUserId  ED2K user ID: network-order IPv4 for a HighID, the raw low
    //                    value for a LowID, or 1 (the LowID marker) when there is no
    //                    usable IPv4 at all.
    // @param v6          IPv6 user address, or null. When @p ed2kUserId is the marker,
    //                    userAddress/connectAddress point at it so the peer is dialed
    //                    over IPv6 directly.
    UpDownClient* makeSourceClient(PartFile* file, uint32 ed2kUserId, const Address& v6,
                                   uint16 port, SourceFrom from,
                                   uint32 srvIP = 0, uint16 srvPort = 0);

    // One vetted peer source from a link (either or both families).
    void addLinkPeerSource(PartFile* file, const Address& v4, const Address& v6, uint16 port);
    // One HTTP source from an `s=<url>` link parameter.
    void addLinkUrlSource(PartFile* file, const ED2KLinkSource& source);

    // Global UDP source acquisition — port of CDownloadQueue::SendNextUDPPacket &
    // friends. Walks the server list ONCE per pass (non-wrapping getSuccServer),
    // batching several files' hashes into one OP_GLOBGETSOURCES(2) datagram per
    // server, skipping the connected server + dead servers, then idles until the
    // next UDPSERVERREASKTIME. Driven from process(); state carried in the
    // m_curUdpServer / m_lastUdpFile cursors below.
    bool sendNextUDPPacket();
    bool sendGlobGetSourcesUDPPacket(SafeMemFile& data, bool ext2Packet,
                                     uint32 nFiles, uint32 nIncludedLargeFiles);
    [[nodiscard]] bool isMaxFilesPerUDPServerPacketReached(uint32 nFiles,
                                                           uint32 nIncludedLargeFiles) const;
    void stopUDPRequests();

    void processLocalRequests();
    /// The next frame: up to 15 OP_GETSOURCES packets back to back, longest-waiting
    /// file first. Takes those files off the queue. Empty when nothing is due.
    [[nodiscard]] QByteArray buildLocalRequestFrame(uint64 curTick, const Server* server);

    // EntityList hooks — emit the queue's signals + run side-effects on add/remove.
    void onEntityAdded(PartFile* file) override;
    void onEntityRemoved(PartFile* file) override;
    /// The user wants @p hash itself: its candidate makes room.
    void dropCandidate(const uint8* hash);
    void indexFile(PartFile* file);
    void unindexFile(const PartFile* file);
    /// fileByID(): hash → file. m_items decides on a miss only while m_unindexed > 0.
    std::map<std::array<uint8, 16>, PartFile*> m_byHash;
    int m_unindexed = 0;   ///< listed files whose hash another one holds in m_byHash
    /// files() while candidates are queued
    mutable std::vector<PartFile*> m_visible;
    mutable bool m_visibleDirty = true;
    int m_candidates = 0;
    /// removedSince(): serial and hash, oldest first; complete after serial m_removedFrom
    std::deque<std::pair<uint64, std::array<uint8, 16>>> m_removed;
    uint64 m_removedFrom = RowSerial::next();
    static constexpr std::size_t kMaxRemoved = 4096;

    HostResolver* m_hostResolver = nullptr;   // created on first hostname source
    SharedFileList* m_sharedFileList = nullptr;
    KnownFileList* m_knownFileList = nullptr;
    IPFilter* m_ipFilter = nullptr;
    std::map<std::array<uint8, 16>, time_t> m_failedKadIPv6;   // address → retry after
    ClientList* m_clientList = nullptr;
    ServerConnect* m_serverConnect = nullptr;
    uint32 m_datarate = 0;
    uint32 m_successfulDownCount = 0;
    uint32 m_downSessionsOk = 0;
    uint32 m_downSessionsFailed = 0;
    uint64 m_downSessionSeconds = 0;
    uint32 m_udpFileReasks = 0;         // m_nUDPFileReasks
    uint32 m_failedUDPFileReasks = 0;   // m_nFailedUDPFileReasks
    std::deque<TransferredData> m_averageDRList;  // 10-second averaging window
    uint32 m_udCounter = 0;
    uint64 m_lastKademliaFileRequest = 0;
    uint64 m_lastA4AFTime = 0;          // m_dwLastA4AFtime
    const PartFile* m_kadSearchTurn = nullptr;   // chosen per process() pass

    std::vector<PartFile*> m_localServerReqQueue;   // non-owning
    bool m_prioritySortPending = false;
    bool m_diskCheckPending = false;   // a download was added since the last pass
    bool m_wasConnected = false;     // edge detector for PartFile::setActive
    uint64 m_nextTcpSrcReq = 0;                     // m_dwNextTCPSrcReq

    // Global-UDP-source rotation cursors (port of CDownloadQueue members).
    Server*   m_curUdpServer = nullptr;       // cur_udpserver — current pass cursor (non-owning)
    PartFile* m_lastUdpFile = nullptr;        // m_lastfile — file cursor within the current server
    uint64    m_lastUdpSearchTime = 0;        // m_lastudpsearchtime — 0 ⇒ start a new pass now
    uint32    m_searchedServers = 0;          // m_iSearchedServers — servers covered this pass
    uint32    m_requestsSentToServer = 0;     // m_cRequestsSentToServer — per-server batch counter

    // Servers asked for sources over UDP and when; expires by time, so an answer that
    // arrives after the pass moved on still counts.
    struct UdpSourceRequest { Address server; uint64 tick = 0; };
    std::vector<UdpSourceRequest> m_udpSourceRequests;
    /// .met paths and names of downloads whose .part was missing at load (retireMissingDataMets)
    std::vector<std::pair<QString, QString>> m_missingDataMets;
    [[nodiscard]] bool wasAskedForUdpSources(const Address& server) const;
};

} // namespace eMule
