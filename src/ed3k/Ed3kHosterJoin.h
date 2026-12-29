#pragma once

/// @file Ed3kHosterJoin.h
/// @brief Downloads from links at file hosters (hoster.md): the host side of packmule's
/// hoster service. Contract: libs/packmule/docs/host-io.md "Links at file hosters".
///
/// A pasted link goes through these steps:
/// 1. match: does a resolver plugin take it (none: NoResolver)
/// 2. §4 lookup: the ALIAS record of the link (scheme url). A root found: the link joins
///    an ed3k download of that root, with Kad sources, and the first block from the link
///    tests the claim
/// 3. none found (§4.1): the link is downloaded whole and its root computed at the end
/// 4. the core asks the resolver (event::LinkResolve: check, open, expand); this class
///    answers it, reads the part file the resolver writes and hands the bytes in in order
/// 5. verified blocks (LinkBlock, peers' Block) and checked bytes of a rootless link
///    (LinkUnverified) are written into the item's file; when it is complete it moves to
///    the incoming folder, where eMule's shared files take it
///
/// Links peers name (event::Links) are used for roots this join downloads when the user
/// allows it. Everything runs on the daemon thread; the file reads on the session's pool.
/// An unfinished item lives in the temp dir on the disk of its dest folder (else the first):
/// <key>.hoster.part and <key>.hoster.part.met (its state,
/// JSON); both copied into any temp dir of another node carry the download over. Complete items
/// are saved in Config/ed3k/hoster/items.json; account data never is.
///
/// The app's IP filter is not applied to hosters: their links are HTTP to the hoster's
/// servers (CDNs, often in ranges a peer list blocks), not peers. ed3k peers a verified
/// link joins are filtered at the node's socket (Ed3kSession::setPeerFilter).

#include "Ed3kHosterUnpack.h"
#include "Ed3kJoinBase.h"
#include "Ed3kProxyBuyer.h"
#include "Ed3kResolver.h"
#include "files/DownloadHistory.h"
#include "prefs/Preferences.h"
#include "stats/NetworkCounters.h"
#include "utils/StorageWatch.h"
#include "utils/BlockFileWriter.h"

#include "utils/HeapEstimate.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>

namespace eMule::ed3k {

/// Removed hoster links: hoster/removed.met, url + mirrors + tried of each item.
class HosterRemovedLinks final : public DownloadHistory {
public:
    HosterRemovedLinks() : DownloadHistory(5000) {}
    void add(const QStringList& urls, bool complete)
    {
        for (const QString& u : urls)
            record(u.trimmed().toUtf8(), complete ? State::Downloaded : State::Cancelled);
    }
    [[nodiscard]] bool contains(const QString& url) const { return stateOf(url.trimmed().toUtf8()).has_value(); }
    /// A url's or release key's state; nullopt: not remembered.
    [[nodiscard]] std::optional<State> of(const QString& key) const { return stateOf(key.trimmed().toUtf8()); }
    /// True: any was there.
    bool remove(const QStringList& urls)
    {
        bool any = false;
        for (const QString& u : urls)
            any = forget(u.trimmed().toUtf8()) || any;
        return any;
    }
};

/// "Find links on ed3k" of added links, known before their first lookup (Ed3kHosterJoin::setFind()).
struct HosterFindChoice {
    int package = 0;
    QHash<QString, int> links;   ///< by url
};

class Ed3kHosterJoin : public Ed3kJoinBase {
    Q_OBJECT

public:
    enum class State : int {
        Matching = 0,   ///< asking which plugin takes the link
        Looking,        ///< §4 lookup of the link's ALIAS record
        Checking,       ///< the resolver checks name and size
        Queued,         ///< waits for a stream (streamsAt() per hoster, maxStreams)
        Waiting,        ///< a hoster timer or quota; until waitUntil
        Downloading,
        Puzzle,         ///< an image puzzle waits for the user
        Paused,
        Complete,
        Gone,           ///< the hoster removed the file
        NeedsUser,      ///< a login or a puzzle the resolver cannot show
        NoResolver,     ///< no plugin for this hoster, or no resolver at all
        Failed,
    };

    /// Why an item is in its state; the GUI words it (IPC carries no localized text).
    /// Values are sent over IPC and saved: append only.
    enum class Reason : int {
        None = 0,
        WaitingForNode,      ///< the ed3k node is not running
        NoResolverBuilt,     ///< built without a resolver
        ResolverNotReady,    ///< arg: why (Ed3kResolver::unavailableReason, technical)
        NoPlugin,            ///< arg: host
        HostersOff,          ///< the user's switch is off (§3)
        LinkRefused,         ///< arg: the core's error
        Busy,
        HosterTimer,         ///< waitUntil
        HosterQuota,
        HosterBusy,
        NeedsLogin,
        NeedsBrowserPuzzle,  ///< reCAPTCHA and the like
        Blocked,             ///< a puzzle, a login or a quota (the core's NEEDS_USER)
        EndedEarly,
        Removed,
        NotTheFile,          ///< CORRUPT: not the file ed3k knows
        OtherSize,           ///< SIZE_MISMATCH
        TransferFailed,
        ResolverError,       ///< arg: the resolver's code or text
        WriteFailed,         ///< arg: the file system's error
        MoveFailed,          ///< arg: the incoming folder
        Folder,              ///< Complete: a folder link not replaced by its links (list full, none usable); arg: their number
        PeerLink,            ///< downloading from a link a peer named; arg: its host
        LinkOffline,         ///< Complete: its link's recheck found it gone, no longer published
        HosterStep,          ///< Downloading, no bytes yet; arg: the resolver's status ("hoster", "puzzle", ...)
        PuzzleSkipped,       ///< the user skipped the image puzzle, or let it time out
        PuzzleWrong,         ///< the hoster refused the answer
        HosterSkipped,       ///< arg: the hoster whose puzzles the user skips until Retry
        PuzzlesOff,          ///< the puzzle switch is off (Options)
        UnpackWaiting,       ///< Complete: an archive in Temp, waits for the other volumes of its set
        Unpacking,           ///< Complete: its set is extracted; arg: percent
        Unpacked,            ///< Complete: its set was extracted; arg: the folder in incoming
        UnpackFailed,        ///< Complete: its set could not be extracted (archives stay in Temp); arg: why
        UnpackPassword,      ///< Complete: its set is encrypted and no password opens it
        HashChecking,        ///< rootless file whole: checked against the hoster's checksum; arg: its type
        HashMismatch,        ///< the file is not what the hoster's checksum says, dropped; arg: its type
        PrivateAddress,      ///< a generic link (or its redirect) points at a non-public address; arg: the host
        DebridFailed,        ///< Waiting: a multi-hoster could not download it, tried another way next; arg: its domain
        ViaDebrid,           ///< Downloading through a multi-hoster account; arg: its domain
        // hoster proxies (proxy.md), downloaded through Ed3kProxyBuyer
        ProxySearching,      ///< looking for nodes that offer fetches of the hoster
        ProxyNone,           ///< none found; tried again at waitUntil
        ProxyOverPrice,      ///< arg: the lowest price asked, µ per MiB
        ProxyNoCredits,      ///< arg: "off", "unread", "balance"
        ProxyHiding,         ///< not while hiding
        ProxyChecking,       ///< the proxies check the link
        ProxyQueued,         ///< arg: the best queue rank
        ViaProxy,            ///< Downloading; arg: proxies at work
        ProxyPaused,         ///< the proxies' daily budget is used up; until waitUntil
        ProxySpendCap,       ///< the user's daily spending cap; until waitUntil
        ProxyTooLarge,       ///< one proxy, nothing to compare with; arg: the cap in bytes
        ProxyDisputed,       ///< two proxies sent other bytes, waits for a third
        ProxyVerifying,      ///< whole: looks for proof of the file
        ProxyChanged,        ///< the hoster replaced the file meanwhile
        ProxyOff,            ///< downloading through proxies is off (Options)
        ProxyLedgerDown,     ///< Waiting: no credit ledger node answers; goes on by itself
        ProxyUnreachable,    ///< Waiting: the proxies went away; asked again at waitUntil
        HashingKept,         ///< Checking: the bytes kept on disk are hashed again before the open; arg: percent
        Ed3kOnly,            ///< Downloading from ed3k users alone: its link is gone, a record named the file
    };

    /// One download from a hoster link, as the GUI shows it.
    struct Item {
        quint32 id = 0;
        QString url;
        QString host;        ///< the plugin's host name
        QString name;
        std::uint64_t size = 0;      ///< 0 = unknown
        std::uint64_t done = 0;      ///< bytes in the file (verified, or checked when rootless)
        std::uint64_t speed = 0;     ///< bytes/s, from the hoster
        State state = State::Matching;
        Reason reason = Reason::None;
        QString reasonArg;           ///< technical detail for some reasons, not localized
        qint64 waitUntil = 0;        ///< ms since the epoch, while Waiting
        bool verified = false;       ///< downloaded under a root (§4) rather than whole (§4.1)
        int peerSources = 0;         ///< ed3k streams of the root
        QString file;                ///< where the bytes go; the incoming file once Complete
        QString rootHex;
        qint64 added = 0;
        QStringList mirrors;         ///< other links of the same file, not tried yet
        QStringList tried;           ///< the file's links before url, in order (retry() starts over)
        int mirrorNo = 0;            ///< which of the file's links url is (0: the first)
        quint32 packageId = 0;       ///< 0: no package; else the group it was added in
        QString package;             ///< the package's name; its folder under incoming
        /// JD's link priority, kMinPriority..kMaxPriority, 0 default: a free stream goes to the
        /// highest queued item first. 0 follows packagePriority (JD DownloadWatchDog)
        int priority = 0;
        int packagePriority = 0;     ///< its package's (each item holds a copy), 0 default
        [[nodiscard]] int effectivePriority() const { return priority != 0 ? priority : packagePriority; }
        /// its own "Find links on ed3k": 1 on, -1 off, 0 its package's, else the switch (findOnEd3k)
        int find = 0;
        int packageFind = 0;         ///< its package's (each item holds a copy)
        /// Add Links "Download to": where the file lands (its package folder in it); empty: incoming
        QString destDir;
        QStringList passwords;       ///< archive passwords (a container's), tried by the unpack
        /// chosen archive entries (hoster.md §6.1): first volume's name, lower case → paths;
        /// the unpack writes only those. Empty: everything
        QHash<QString, QStringList> keptEntries;
        /// only the generic http plugin takes url (#202): a plain web file, host stays the
        /// site; never looked up or published (the URL may carry a private token)
        bool generic = false;
        /// the resolver's download is muxed (HLS/DASH via ffmpeg): no bytes before it ends;
        /// told with each open, not saved
        bool muxed = false;
        /// removed from the list, its file left in incoming: kept out of every list, its
        /// links still published and rechecked until the file is gone (then dropped)
        bool retired = false;
        /// bytes come from hoster proxies, paid with credits (proxy.md), not from the link
        bool viaProxy = false;
        /// Complete, got through proxies and not proven to be the hoster's file: never shared,
        /// published or served (proxy.md §6.3)
        bool unverified = false;
        /// enodemeta release it came from (web link set or container): fold10 digest, 20 hex;
        /// empty: none. Marks the search rows of that release (#308)
        QString metaRelease;
        /// Move to folder: the copy so far, 0-1000; -1 when not moving. Not saved
        int movePermille = -1;
        /// the folder of its files that is not available (disk unplugged), empty: there. Nothing
        /// is done with the item meanwhile; it goes on by itself once back. Not saved
        QString missing;
        /// download category (Preferences::categories() index), 0 none: a label, the folder stays
        int category = 0;
    };

    /// What a link check found. Values are sent over IPC: append only.
    enum class LinkStatus : int {
        Checking = 0,
        Online,
        Offline,        ///< gone, or not the file it claims
        Unknown,        ///< no plugin, a login, a puzzle, a wait or an error: tried as unchecked
    };

    /// §4.1: a link this node vouches for and publishes with a complete file: its own link
    /// first, then peers' links blocks from it verified for. Rechecked every recheckHours.
    struct SharedLink {
        QString url;
        qint64 checkedAt = 0;        ///< ms since the epoch: the vouch or the last recheck
        bool offline = false;        ///< the last recheck found it gone: withdrawn
        bool aliasConfirmed = false; ///< hoster.md §4.1: whole-file confirmed (eligible for ALIAS SAME)
        bool unknown = false;        ///< the last recheck could not tell: kept (not saved)
        bool aliasOut = false;       ///< the core keeps its ALIAS record (not saved)
        bool checking = false;       ///< a recheck runs (not saved)
        qint64 retryAt = 0;          ///< after an unknown recheck (not saved)
        /// sites (v4 /24, v6 /48) of downloaders that reported it gone or wrong since its last
        /// check, as the core counts them (not saved)
        std::vector<std::array<std::uint8_t, 16>> reporters{};
        qint64 reportCheckAt = 0;    ///< ms since the epoch: the last check the reports started
        bool reportCheck = false;    ///< the running recheck is the reports' (not saved)
    };

    /// What the downloads know of a link, for the folder link it came from (hoster.md §4).
    struct LinkFile {
        std::optional<ffi::Root> root;   ///< it delivers this whole file (confirmed as for SAME)
        std::uint64_t size = 0;
        QString name;
        bool deleted = false;            ///< deleted after unpacking, its records kept (alias.md §3)
        bool dead = false;               ///< the hoster said it is gone
    };

    /// The file a record names for a link (hoster.md §4 "Searcher"): a claim until a block from
    /// the link passes under its root.
    struct KnownFile {
        enum class By {
            List,       ///< a folder link's published list (setKnownFiles)
            Same,       ///< the link's own SAME record
            Checksum,   ///< the SAME record of the checksum its hoster told
        };
        ffi::Root root;
        std::uint64_t size = 0;
        QString name;
        std::vector<ffi::Key32> publishers;   ///< blamed together
        bool ownLink = false;                 ///< the hoster named the link too, not the list alone
        By by = By::List;
    };

    /// A link checked ahead of its download (web search rows), or what its item knows.
    struct LinkCheck {
        LinkStatus status = LinkStatus::Unknown;
        QString host;                ///< the plugin's host name; empty: none takes it
        QString name;
        std::uint64_t size = 0;      ///< 0 = unknown
        qint64 at = 0;               ///< ms since the epoch
        bool folder = false;         ///< it names several links: expand it
    };

    /// @p configDir: items go to <configDir>/ed3k/hoster.
    Ed3kHosterJoin(Ed3kSession& session, const QString& configDir, QObject* parent = nullptr);
    ~Ed3kHosterJoin() override;

    /// nullptr: no resolver (EMULE_HOSTER_JD off, or none yet); every ask is NO_RESOLVER.
    void setResolver(Ed3kResolver* resolver);
    [[nodiscard]] Ed3kResolver* resolver() const { return m_resolver; }
    /// The user's prefs; @p tempDirs: parts on the disk of their dest folder (partPathFor), .met files taken up from all, the
    /// resolver's scratch in the first; @p incomingDir: done files.
    void setConfig(const Ed3kHosterPrefs& prefs, const QStringList& tempDirs, const QString& incomingDir);
    void setConfig(const Ed3kHosterPrefs& prefs, const QString& tempDir, const QString& incomingDir)
    {
        setConfig(prefs, tempDir.isEmpty() ? QStringList{} : QStringList{tempDir}, incomingDir);
    }
    /// Statistics' session counters; null: not counted (tests). Same thread as the join.
    void setCounters(HosterCounters* counters) { m_counters = counters; }
    /// Session counters (null: none); the proxy side counts into them too.
    [[nodiscard]] HosterCounters* counters() const { return m_counters; }
    /// Called with files that landed in incoming (a download or what an archive held): the
    /// daemon shares them on eD2K (and so ed3k), also in a package's subfolder.
    void setPublishedHook(std::function<void(const QStringList&)> hook) { m_published = std::move(hook); }
    /// Gets the hash of each done file that is shared, made from its stream: kept for the share
    /// list (Ed3kShared::keepHash), which read the whole file again otherwise.
    void setHashHook(std::function<void(const QString& path, const FileHash& hashed)> hook) { m_hashed = std::move(hook); }
    /// Tests: caps Busy/EndedEarly retry waits at @p seconds (0: none); hoster-told waits stay.
    void setRetryCapForTests(int seconds) { m_retryCap = seconds; }
    /// Tests: unfinished downloads are looked up again after @p ms.
    void setRelookMsForTests(qint64 ms) { m_relookMs = ms; }
    static constexpr qint64 kLookupMs = 45 * 1000;   ///< a record's lookup is given up after this
    void setLookupMsForTests(qint64 ms) { m_lookupMs = ms; }
    void setTickMsForTests(int ms) { m_tick.setInterval(ms); }
    void setChecksSaveMsForTests(int ms) { m_checksSaveMs = ms; }
    void setShareRoomMsForTests(qint64 ms) { m_shareRoomMs = ms; }
    void setTrafficTtlForTests(qint64 ms) { m_trafficTtlMs = ms; }
    void setStorageCheckMsForTests(qint64 ms) { m_storage.setIntervalForTests(ms); }
    /// Tests: the part files' writer, to hold it up.
    [[nodiscard]] BlockFileWriter& writerForTests() { return *m_writer; }

    /// Ed3kShared shares @p root now (eMule's share list hashed the file): it serves it from
    /// here on, the join lets go without closing it. Like Ed3kDownloads::releaseShare.
    void releaseShare(const ::ed3k::Root& root);

    /// A done file moved (moveTo): from @p from to @p to. The daemon moves its share along.
    void setRelocatedHook(std::function<void(const QString& from, const QString& to)> hook) { m_relocated = std::move(hook); }

    /// Files got through proxies and not proven (proxy.md §6.3) are named here before they land in
    /// incoming (held true): never shared; false once proven.
    void setHoldHook(std::function<void(const QStringList&, bool held)> hook) { m_hold = std::move(hook); }
    /// What published folder lists say of a link (Ed3kFolderLookup): @p find its file, asked when no
    /// SAME record is found; @p wrong: the link delivered other bytes.
    void setKnownFiles(std::function<std::optional<KnownFile>(const QString& url)> find, std::function<void(const QString& url)> wrong)
    {
        m_knownFile = std::move(find);
        m_knownFileWrong = std::move(wrong);
    }
    /// Downloads through hoster proxies; null: none. Its signals are the join's.
    void setProxyBuyer(Ed3kProxyBuyer* buyer);
    /// Downloads @p id through hoster proxies, or no longer. Off: what was downloaded and not verified
    /// is thrown away. Empty: done; else why not.
    QString setViaProxy(quint32 id, bool on);
    /// The proxies of @p id and what was paid; nullopt: never downloaded through any.
    [[nodiscard]] std::optional<Ed3kProxyBuyer::Info> proxyInfo(quint32 id) const;

    void start() override;
    void stop() override;
    /// Temp dir scans (scratch removal, .met listing and reads) on a worker; start() finishes
    /// once its scan is in. Off (tests): all inline.
    void setBackgroundScans(bool on) { m_bgScans = on; }
    /// Every folder counts as one on a slow volume; the setting before.
    static bool setSlowDiskForTests(bool on) { return std::exchange(s_slowDiskForTests, on); }
    /// start() waits for its scan (background scans).
    [[nodiscard]] bool isStarting() const { return m_startState != StartState::None; }

    using FindChoice = HosterFindChoice;
    /// Every http(s) link in @p text becomes an item (duplicates skipped); their ids.
    /// @p package, @p paused, @p destDir: see addMirrored().
    QList<quint32> addLinks(const QString& text, const QString& package = {}, quint32 packageId = 0,
                            bool paused = false, const QString& destDir = {});
    /// One item per entry of @p files: its first link, the others mirrors to go on with
    /// when that one fails or is stuck. An entry with any link already an item is skipped.
    /// @p package not empty: the items form a new package of that name (never nested).
    /// @p packageId an existing package: they join it instead (wins over @p package).
    /// @p passwords: archive passwords for the unpack (a container's)
    /// @p keptEntries: the archive entries to extract (Item::keptEntries)
    /// @p paused: new items wait as Paused until resumed
    /// @p destDir: an absolute folder the files land in (shared from there); empty: incoming
    /// @p choice: "Find links on ed3k" of the package and of single links
    /// a temp dir back (disk plugged in again): its items taken up
    void rescanTempDirs() { scanTempDirs(); }
    QList<quint32> addMirrored(const QList<QStringList>& files, const QString& package = {},
                               quint32 packageId = 0, const QStringList& passwords = {},
                               const QHash<QString, QStringList>& keptEntries = {}, bool paused = false,
                               const QString& destDir = {}, const FindChoice& choice = {});
    /// The archive entries to extract of package @p packageId (0: item @p itemId alone), hoster.md
    /// §6.1; empty: everything. false: nothing matched, or its unpack ran or runs already.
    bool setKeptEntries(quint32 packageId, quint32 itemId, const QHash<QString, QStringList>& entries);
    /// Its kept entries, and whether they can still change (no unpack yet).
    [[nodiscard]] QHash<QString, QStringList> keptEntries(quint32 packageId, quint32 itemId, bool* editable = nullptr) const;
    /// Reads the links of a container file (DLC, RSDF, CCF; @p data its bytes, @p fileName for
    /// the plugin and the GUI). containerOpened() follows with the token returned; 0: refused
    /// (no resolver, hosters off or too big), nothing follows.
    quint64 openContainer(const QByteArray& data, const QString& fileName);
    /// A Click'n'Load post (hoster.md "Click'n'Load"): a link site or browser add-on sent
    /// links to port 9666 of the GUI's machine, the GUI hands them on.
    struct ClickNLoad {
        QString urls;            ///< plain links, one per line (flash/add)
        QString crypted;         ///< base64 AES-128-CBC of the links (flash/addcrypted2)
        QString jk;              ///< JavaScript function f() returning the key as hex
        QString k;               ///< the key as hex, instead of jk
        QString package;
        QString source;          ///< the page that posted
        QStringList passwords;   ///< archive passwords
    };
    /// Reads the links of @p post; the encrypted part through JD's DummyCNL crawler.
    /// clickNLoadOpened() follows with the token returned; 0: refused (hosters off, no
    /// resolver, nothing in it, too many open), nothing follows.
    quint64 openClickNLoad(const ClickNLoad& post);
    /// The link JD's DummyCNL crawler decrypts @p post's encrypted part from; empty: none.
    [[nodiscard]] static QString dummyCnlUrl(const ClickNLoad& post);
    void pause(quint32 id);
    void resume(quint32 id);
    /// Runs @p fn (pause/resume/retry/remove of many items, a package): one save and one
    /// pump at the end. Per item, thousands took minutes and queued items started meanwhile.
    void batch(const std::function<void()>& fn);
    /// "Move to" (#187): the unfinished file (+ .met) to @p dir (a package's: dir/<package>),
    /// one of the temp dirs from then on; running or failed (disk full) items go on there.
    /// It completes into @p dest (empty: @p dir) from then on. A done file goes to @p dest
    /// (a package's: dest/<package>), shared there. @p folder: the temp dir it goes to, empty
    /// for a done file. Empty: started; else why not.
    [[nodiscard]] QString moveTo(quint32 id, const QString& dir, QString* folder = nullptr, const QString& dest = {});
    /// Starts @p id over from its first link; puzzles of its hosters are asked again.
    void retry(quint32 id);
    /// Extracts the archive sets of @p ids now, also with automatic extraction off or a scan
    /// running; done ones again. @p overwrite: files of the same name are replaced, else " (n)".
    /// Every item of a set must be complete. Returns the sets queued, @p why of the first refused.
    int extract(const QList<quint32>& ids, bool overwrite, QString* why = nullptr);
    static constexpr int kMinPriority = -3;   ///< JD's Priority.LOWEST
    static constexpr int kMaxPriority = 3;    ///< JD's Priority.HIGHEST
    /// JD's link priority of @p id (clamped); started or running items keep going.
    void setPriority(quint32 id, int priority);
    bool setCategory(quint32 id, int category);
    /// The category list was reordered or trimmed (remapCategoryIndex)
    void remapCategories(const QHash<uint32, uint32>& oldToNew);
    /// JD's package priority: its items at 0 follow it, items added to it later too.
    void setPackagePriority(quint32 packageId, int priority);
    /// "Find links on ed3k" of @p id alone: 1 on, -1 off, 0 as its package, else as the switch.
    void setFind(quint32 id, int find);
    /// The same for a package: its items at 0 follow it, items added to it later too.
    void setPackageFind(quint32 packageId, int find);
    /// An archive password the user typed for @p id's encrypted set: kept with its package
    /// (each of its items; without a package, the sets waiting for one in its folder), tried
    /// before the others, and the extraction runs again. False: @p id waits for no password.
    bool setArchivePassword(quint32 id, const QString& password);
    /// Removes the item; its unfinished file always, a complete one only with @p deleteFile.
    void remove(quint32 id, bool deleteFile);
    /// @p url (or a mirror) was removed by the user, complete or not, while
    /// rememberCancelledFiles (DownloadHistory).
    /// The clipboard watcher skips such links; an explicit add takes them back.
    [[nodiscard]] bool wasRemoved(const QString& url) const;
    /// @p urls belong to enodemeta release @p release (20 hex): items added from them
    /// later carry it. A fetched web link set; containers note their own links.
    void noteMetaRelease(const QStringList& urls, const QString& release);
    /// Releases of the list's items in SearchFile::KnownType numbering: 3 all complete,
    /// else 2 (downloading).
    [[nodiscard]] QHash<QString, int> metaReleaseKnownTypes() const;
    /// A release whose items left the list: 3 downloaded, 4 cancelled, 0 not remembered.
    [[nodiscard]] int removedMetaReleaseKnownType(const QString& release) const;
    /// Empty @p text skips; @p skipHoster also skips every later puzzle of that hoster until
    /// retry() of an item with a link there.
    void answerPuzzle(quint64 puzzle, const QString& text, bool skipHoster = false);
    /// Checks a login with the resolver; accountChecked() follows (first a Login event when the
    /// plugin waits for a browser login). Empty @p password: the stored login of @p host / @p user.
    void checkAccount(const QString& host, const QString& user, const QString& password);
    /// Background checks (no browser login) of every stored login in use, solvers too, that was
    /// not checked for kShownAccountTtlMs: the user looks at them.
    void checkStaleAccounts();
    /// A login's check as Options shows it.
    struct LoginCheck {
        bool checking = false;   ///< a check runs
        qint64 at = 0;           ///< the last one of this run ended (unix seconds); 0: none yet
        QString error;           ///< it failed: ResolverEvent::code
    };
    [[nodiscard]] LoginCheck loginCheck(const QString& host, const QString& user) const;
    /// The user's confirmation code for the running check of @p host / @p user (its Code event);
    /// empty @p code cancels. False: no check of that login waits.
    bool answerAccountCode(const QString& host, const QString& user, const QString& code);
    /// Checks @p urls through the core, as an item's own check goes: linkChecked() for each,
    /// a fresh result at once. The core keeps what it learns (a dead link stays dead), so a
    /// download soon after starts from it. False: hosters off, no resolver or no node.
    bool checkLinks(const QStringList& urls);
    /// 2: an account at @p host that is premium with traffic left, or a multi-hoster that
    /// downloads it now; 1: any other account; 0: none.
    [[nodiscard]] int accountTier(const QString& host) const;
    /// What a download of @p url would use: accountTier(), the multi-hoster's domain (via), or
    /// ed3k proxies in Kad when no premium login of the user's takes it (proxy).
    struct AccountUse {
        int tier = 0;
        QString via;
        bool proxy = false;
    };
    [[nodiscard]] AccountUse accountUse(const QString& url) const;
    /// The hoster's own stored login (no multi-hoster) and what its last check found: the
    /// hoster proxy's view of premium and traffic (proxy.md §2, §3).
    struct OwnAccount {
        Ed3kHosterAccount login;   ///< with its proxy fields; password: never logged or sent
        bool known = false;        ///< checked (false: not yet, or the check failed)
        bool valid = false;
        bool premium = false;      ///< premium, not expired
        bool unlimited = false;
        qint64 trafficLeft = -1;   ///< bytes; -1 = unlimited or unknown
        qint64 trafficMax = -1;
        bool noRefill = false;     ///< bought traffic, never refilled by itself
        qint64 at = 0;             ///< ms since the epoch of the check
    };
    [[nodiscard]] std::optional<OwnAccount> ownAccount(const QString& host) const;
    /// The resolver login for @p host (the hoster's own), with its plugin session.
    [[nodiscard]] std::optional<ResolverAccount> loginFor(const QString& host) const { return accountFor(host); }
    /// The hoster's main domain of @p host (its plugin's aliases as one).
    [[nodiscard]] QString hosterSite(const QString& host) const { return siteOf(host); }
    /// Every host name known to be @p site's (its main domain first).
    [[nodiscard]] QStringList hostsOf(const QString& site) const;
    /// Opens running here at @p site (hoster stream limits hold over these and the proxy's).
    [[nodiscard]] int runningOpens(const QString& site) const;
    /// Any open of the user's runs at a hoster (bandwidth demand).
    [[nodiscard]] bool anyOpenRunning() const;
    /// The hoster an open of the user's own runs at with the hoster's own login; empty: none such.
    [[nodiscard]] QString siteOfOpen(Ed3kResolver::TaskId task) const;
    /// Resolver tasks @p foreign names are someone else's (the hoster proxy): never taken here,
    /// so their puzzles and codes never reach the user.
    // was: one predicate (the proxy's); now one per owner, the proxy's under nullptr
    void setForeignTasks(std::function<bool(Ed3kResolver::TaskId)> foreign) { setForeignTasksOf(nullptr, std::move(foreign)); }
    /// Opens the hoster proxy runs at a site (they count against the hoster's streams).
    void setForeignOpens(std::function<int(const QString& site)> opens) { setForeignOpensOf(nullptr, std::move(opens)); }
    /// Notes a login's traffic left (host, user, bytes), returns its recent peak: the total when
    /// JD tells none (its max = left). Unset: none such.
    void setTrafficPeak(std::function<qint64(const QString&, const QString&, qint64)> peak) { m_trafficPeak = std::move(peak); }
    /// The same for another owner of resolver tasks (ed3k download helpers); empty: removed.
    void setForeignTasksOf(const void* owner, std::function<bool(Ed3kResolver::TaskId)> foreign)
    {
        if (foreign)
            m_foreignTasks[owner] = std::move(foreign);
        else
            m_foreignTasks.erase(owner);
    }
    void setForeignOpensOf(const void* owner, std::function<int(const QString& site)> opens)
    {
        if (opens)
            m_foreignOpens[owner] = std::move(opens);
        else
            m_foreignOpens.erase(owner);
    }
    /// What the last check of a multi-hoster login found (Options status).
    struct DebridSummary {
        QString host;
        QString user;
        bool known = false;   ///< checked (false: not yet, or the check failed)
        bool valid = false;
        bool premium = false;
        qint64 expires = 0;   ///< unix seconds; 0 = unknown
        qint64 trafficLeft = -1;   ///< bytes; -1 = unlimited or unknown
        qint64 trafficMax = -1;
        bool unlimited = false;   ///< JD says unlimited traffic
        QString unusable{};   ///< ResolverEvent::unusable
        qint64 checked = 0;   ///< unix seconds
        int hosts = 0;        ///< hosters it names
        int working = 0;      ///< of them usable now (working, quota left, not skipped)
    };
    [[nodiscard]] QList<DebridSummary> debridSummaries() const;
    /// hoster.md §3: streams at once at @p host: with a premium account (tier 2) JD's limit for
    /// it, capped at maxStreams (maxStreams when JD names none); else 1. maxPerHoster (on) caps
    /// it below maxStreams.
    [[nodiscard]] int streamsAt(const QString& host) const;
    /// @p urls (mirrors of one file) best first: offline last, then accountTier(), then
    /// checked online before unchecked; else in their order.
    [[nodiscard]] QStringList rankMirrors(const QStringList& urls) const;

    [[nodiscard]] QList<Item> items() const;
    [[nodiscard]] std::optional<Item> item(quint32 id) const;
    /// While metsLoading(): the packages with .met files not read yet (pending.json says whose).
    /// @p all: a .met of no known package is left, or the list is not there yet: any may get more.
    [[nodiscard]] QSet<quint32> packagesLoading(bool* all) const;
    /// Preview read (seeking on or off, a click asks for these bytes): item @p id read from
    /// @p offset; the end of the bytes held from there (@p offset: none yet). Rooted: the blocks
    /// from the first missing one go first to ed3k peers for PartFile::kStreamFocusMs. The
    /// hoster's own link streams in file order and is not moved; a rootless read far ahead near
    /// the end starts a tail fetch (tailHeld). nullopt: no such item.
    [[nodiscard]] std::optional<std::uint64_t> playFrom(quint32 id, std::uint64_t offset);
    /// The links @p id publishes or held back (SharedLink).
    [[nodiscard]] QList<SharedLink> sharedLinks(quint32 id) const;
    /// The links of complete downloads that may be published (whole file confirmed, not under
    /// the anonymous key, nothing unproven), and those found gone.
    [[nodiscard]] QHash<QString, LinkFile> linkFiles() const;
    /// The rows of the list (estimate, a minute old at most).
    [[nodiscard]] std::size_t memoryBytes() const;
    /// The same by part, walked now (memory log).
    [[nodiscard]] HeapEstimate::Parts memoryParts() const;
    /// http(s) links in @p text, one per line or separated by spaces (tests).
    [[nodiscard]] static QStringList linksIn(const QString& text);
    /// Lowercase hex digest of @p path for a hoster checksum type ("md5", "sha1", "sha224",
    /// "sha256", "sha384", "sha512", "crc32", "crc32c"); empty: unknown type or unreadable.
    [[nodiscard]] static QString fileDigest(const QString& path, const QString& type);
    /// Whether @p type is one fileDigest() computes.
    [[nodiscard]] static bool digestKnown(const QString& type);

signals:
    void itemChanged(quint32 id);
    void itemRemoved(quint32 id);
    /// A download is done: @p files landed (an archive set once unpacked: its files, one signal
    /// for all volumes, @p id the first of them)
    void downloadFinished(quint32 id, const QStringList& files);
    /// A puzzle for @p id (0: a check no item started). Answer with answerPuzzle(). No image but
    /// @p page: a captcha page that shows the response to paste. @p user: the login an account
    /// check needs it for.
    void puzzleAsked(quint32 id, quint64 puzzle, const QByteArray& image, const QString& host,
                     const QString& explain, int timeoutS, const QString& page, const QString& user);
    /// @p puzzle needs no answer any more: its window closes.
    void puzzleEnded(quint64 puzzle);
    void accountChecked(const QString& host, const QString& user, const eMule::ed3k::ResolverEvent& result);
    /// A stored login's plugin session changed (a browser login, a new token): for preferences.
    void sessionSaved(const QString& host, const QString& user, const QByteArray& session);
    /// An openContainer() result: its links, or empty with the resolver's @p code and @p text.
    void containerOpened(quint64 token, const QString& fileName, const QList<eMule::ed3k::ResolverLink>& links,
                         const QString& code, const QString& text);
    /// An openClickNLoad() result: its links (package and passwords of the post), or empty
    /// with the resolver's @p code and @p text.
    void clickNLoadOpened(quint64 token, const QString& source, const QList<eMule::ed3k::ResolverLink>& links,
                          const QString& code, const QString& text);
    /// A download of @p site (link host, or the multi-hoster's) gets its bytes from @p server.
    void downloadServer(const QString& site, const QString& server);
    /// A checkLinks() result.
    void linkChecked(const QString& url, const eMule::ed3k::Ed3kHosterJoin::LinkCheck& check);

protected:
    [[nodiscard]] std::vector<std::uint64_t> wantedBlocks(const Download& d) const override;
    [[nodiscard]] QString downloadName(const ffi::Root& root, const Download& d) const override;
    void onFileBlock(const Download& d, const ::ed3k::event::Block& b) override;
    bool takeLocalBlock(const Download& d, std::uint64_t offset, std::span<const std::byte> data) override;
    void onLocalCopyDone(const Download& d, int blocks) override;
    void onBlobFetched(const QString& owner, int member, const ::ed3k::Root& root, const QByteArray& data) override;
    [[nodiscard]] std::optional<FileRead> sharedRead(const Shared& s, std::uint64_t offset, std::uint32_t len) const override;
    void onDownloadHashes(const Download& d, const ffi::Bytes& blob) override;
    void onOtherEvent(const ::ed3k::Event& event) override;
    [[nodiscard]] bool hasOwner(const QString& owner) const override;
    void saveOwner(const QString& owner) override;
    [[nodiscard]] bool savesAllOwners() const override { return true; }
    [[nodiscard]] LogCategory logCategory() const override;   ///< emule.hoster: the Hoster tab

private:
    struct Entry;
    /// A resolver task the core asked for (event::LinkResolve).
    struct Ask {
        std::uint64_t link = 0;
        quint32 item = 0;            ///< 0: a peer's link of no item
        QString url;                 ///< the link asked for (the item's own or a peer's)
        std::uint32_t kind = 0;      ///< ED3K_LINK_*
        QString dir;                 ///< open: the scratch folder
        QString path;                ///< open: the part file, then the done file
        std::uint64_t fed = 0;       ///< bytes handed to linkData (from where the stream opened)
        std::uint64_t have = 0;      ///< open: bytes put at the front of the part file to resume
        std::uint64_t onDisk = 0;    ///< bytes the resolver wrote
        bool opened = false;
        bool done = false;           ///< the resolver finished the file
        QString via;                 ///< open through a multi-hoster: its account key (host|user); empty: direct
        QString viaSite;             ///< siteOf() of the hoster it downloads for
        bool reading = false;
        bool ended = false;
        bool backlogged = false;     ///< feed() waits for the item's writes to catch up
        int readFailures = 0;
    };

    [[nodiscard]] Entry* find(quint32 id) const;
    [[nodiscard]] Entry* byLink(std::uint64_t link) const;
    [[nodiscard]] Entry* byRoot(const ::ed3k::Root& root) const;
    [[nodiscard]] static QString ownerOf(quint32 id);
    [[nodiscard]] static quint32 idOf(const QString& owner);
    void setState(Entry& e, State s, Reason why = Reason::None, const QString& arg = {});
    /// The link of @p e names a folder: asks the resolver for its links.
    void expandFolder(Entry& e);
    /// expandFolder() gave no links.
    void expandFailed(Entry& e, const ResolverEvent& ev);
    /// The links of folder item @p id become items in its place (its package, else one of their own).
    void replaceFolder(quint32 id, const QList<ResolverLink>& links);
    /// Takes @p e out of the list, with what it has on disk (a complete one's file only with @p deleteFile).
    void dropEntry(Entry& e, bool deleteFile);
    void changed(const Entry& e);
    [[nodiscard]] std::optional<ResolverAccount> accountFor(const QString& host) const;
    [[nodiscard]] const Ed3kHosterAccount* accountEntry(const QString& host) const;
    /// The stored login of exactly @p host and @p user (hoster, multi-hoster or solver list).
    [[nodiscard]] const Ed3kHosterAccount* storedLogin(const QString& host, const QString& user) const;
    /// @p a's plugin session: this run's, else the saved one.
    [[nodiscard]] QByteArray sessionOf(const Ed3kHosterAccount& a) const;
    /// sessionSaved() for stored logins whose session of this run is not saved yet.
    void saveSessions();
    /// The login an open of @p e's link @p url uses: the hoster's own premium one, else a
    /// multi-hoster's that downloads the hoster (sets @p a's via), else the hoster's free one.
    [[nodiscard]] std::optional<ResolverAccount> openAccount(const Entry& e, const QString& url, Ask& a) const;

    /// A link checked for checkLinks(): the core's link, until an item takes it or it expires.
    struct Probe {
        QString url;
        QString host;
        qint64 at = 0;
        bool pending = true;         ///< the core's check runs
        bool adopted = false;        ///< an item took the link while it ran
        quint32 item = 0;            ///< a recheck of this complete item's shared link
    };
    /// A checkLinks() check asked of the resolver itself while the ed3k node is off.
    struct DirectCheck {
        QString url;
        QString host;
    };
    /// Waits for a free check slot (checkMaxParallel, checkMaxPerHost) or for the core (busy).
    struct QueuedProbe {
        QString url;
        QString host;
        qint64 since = 0;
        quint32 item = 0;            ///< Probe::item
    };
    /// The last account check of host|user; kept in memory only.
    struct AccountStatus {
        bool known = false;          ///< a check answered (false: none did, or not for long)
        QString error;               ///< the last one failed: ResolverEvent::code
        qint64 failedAt = 0;         ///< then
        QString checkedPassword;     ///< what the check that answered used
        bool valid = false;
        bool premium = false;
        qint64 expires = 0;
        qint64 trafficLeft = -1;
        qint64 trafficMax = -1;
        bool unlimited = false;
        bool noRefill = false;       ///< ResolverEvent::noRefill
        QString unusable{};
        int maxDownloads = 0;        ///< JD's downloads at once; -1 unlimited, 0 unknown
        qint64 at = 0;
        bool multi = false;          ///< a multi-hoster: hosts is what it downloads
        QList<DebridHost> hosts{};
        QByteArray state{};          ///< the plugin's session, handed back with the login
        QString password{};          ///< the login state came with (saved only for that one)
    };
    /// host|user of a stored login
    [[nodiscard]] static QString keyOf(const Ed3kHosterAccount& a) { return a.host + QLatin1Char('|') + a.user; }
    /// accountTier() of the hoster's own login only
    [[nodiscard]] int ownTier(const QString& host) const;
    /// @p h of login @p key can take a link of @p need bytes now
    [[nodiscard]] static bool debridUsable(const DebridHost& h, std::uint64_t need);
    /// The multi-hoster login that downloads @p host now (enabled, checked, the host working, quota
    /// left for @p need bytes, not blocked), and its host entry; none while the hoster's own
    /// premium login is there (JD's order).
    [[nodiscard]] std::pair<const Ed3kHosterAccount*, const DebridHost*> debridFor(const QString& host, std::uint64_t need) const;
    /// @p st's entry for @p host (one of its domains, or the same site)
    [[nodiscard]] const DebridHost* debridHostOf(const AccountStatus& st, const QString& host) const;
    /// The multi-hoster of @p a failed: that pair (all of the account for a login error) is
    /// skipped for a while; true when @p ev is such a failure.
    bool debridFailed(const Ask& a, const ResolverEvent& ev);
    /// A file came through a multi-hoster: its quota for the host goes down until the next check.
    void chargeDebrid(const Ask& a, std::uint64_t bytes);
    void pumpProbes();
    /// pumpProbes() without the ed3k node: the resolver checks the queued links itself.
    void pumpDirectChecks();
    /// A direct check's answer (or its timeout, @p ev null): its result goes out.
    void directCheckDone(Ed3kResolver::TaskId task, const ResolverEvent* ev);
    void probeDone(std::uint64_t link, LinkStatus status, const QString& name = {}, std::uint64_t size = 0, bool folder = false);
    /// Stores @p c for @p url; a final one goes out with linkChecked().
    void setCheck(const QString& url, const LinkCheck& c);
    /// What the item of @p url (its current link) tells; none: no item on it.
    [[nodiscard]] std::optional<LinkCheck> itemCheck(const QString& url) const;
    void expireProbes(qint64 now);
    /// Removes an ended, unowned check of @p url.
    void dropProbe(const QString& url);
    /// Account checks for stored logins not checked lately (accountTier()); sites queries
    /// for account hosts of unknown aliases.
    void refreshAccounts();
    /// @p s still downloads (or waits to): its hoster's login is checked every accountCheckHours
    [[nodiscard]] static bool isActive(State s);
    /// Checks the stored login @p a in the background when its last check is @p ttlMs old.
    void checkInBackground(const Ed3kHosterAccount& a, qint64 ttlMs);
    /// True while the traffic left of @p host's own limited login is being asked: a start waits.
    [[nodiscard]] bool awaitTraffic(const QString& host);
    /// Its last check (or failure) is younger than @p ttlMs: no new check due.
    [[nodiscard]] bool accountFresh(const Ed3kHosterAccount& a, qint64 ttlMs) const;
    /// The hoster @p host belongs to: its plugin's main domain once the resolver named its
    /// aliases (rg.to → rapidgator.net); else @p host, lower case, without "www.".
    [[nodiscard]] QString siteOf(const QString& host) const;
    /// @p site (from siteOf()) is in m_skipSites, also under a name learnt later
    [[nodiscard]] bool isSkippedSite(const QString& site) const;
    /// @p sites: one hoster's domains, main first.
    void learnSites(const QStringList& sites);

    /// The steps of a pasted link.
    void begin(Entry& e);
    /// begin() once it is known how much of the part file is there (@p onDisk, -1: no file).
    void beginWith(Entry& e, qint64 onDisk);
    /// startRootless(): the kept bytes go on, @p size of the part file is there.
    void sized(Entry& e, qint64 size);
    /// temp folder gone (disk unplugged): Failed, the bytes kept for a Resume once it is back
    bool failIfTempGone(Entry& e);
    void failTempGone(Entry& e, const QString& dir);
    /// @p next with the part file's size (-1: none), after failIfTempGone(). On a slow volume the
    /// disk is asked on a worker (stalls of up to 150 s on a cloud mount); void once the item is
    /// let go of meanwhile (release()).
    void withPart(Entry& e, std::function<void(Entry&, qint64 size)> next);
    /// A stat, rename or unlink there may take minutes: never on the main thread.
    [[nodiscard]] static bool slowDisk(const QString& path);
    /// Are the folders of the items' files there? Looked up on a worker, then storageChecked().
    void checkStorage();
    void storageChecked(const StorageAnswer& answer);
    /// What @p e needs on disk: StorageWatch entries.
    [[nodiscard]] QStringList storageOf(const Entry& e) const;
    /// Stats now: true and noted (Item::missing) when @p e's storage is not available.
    bool noteIfStorageGone(Entry& e);
    /// The same, on a slow volume looked up on a worker.
    void noteStorageLater(Entry& e);
    /// storageOf(), or the folder of an unfinished item's file.
    [[nodiscard]] QStringList storageNeeds(const Entry& e) const;
    /// @p entry (of StorageWatch) of @p e is not available: noted and logged.
    void noteMissing(Entry& e, const QString& entry);
    void onMatched(Entry& e, const ResolverEvent& ev);
    void lookUp(Entry& e);
    void onAliasFound(const ::ed3k::event::AliasFound& found);
    void startRooted(Entry& e, const ::ed3k::Root& root, std::uint64_t size, const QString& name,
                     const std::optional<::ed3k::Key32>& publisher);
    void startRootless(Entry& e);
    /// The item under @p root: its part file and its ed3k download.
    void takeRoot(Entry& e, const ::ed3k::Root& root, std::uint64_t size, const QString& name);
    /// On under the root @p known claims; with bytes kept from the link, from the link alone.
    void startClaimed(Entry& e, KnownFile known);
    /// The link delivered another file than @p known says: its publishers are blamed (§7).
    void claimWrong(const QString& url, const KnownFile& known);
    /// Unfinished downloads without a root: their link's record is looked for again, in turn.
    void relook(qint64 now);
    [[nodiscard]] bool relookable(const Entry& e) const;
    /// Whether @p e is looked up on ed3k: its own choice, its package's, the switch.
    [[nodiscard]] bool finds(const Entry& e) const;
    void onRelookFound(const ::ed3k::event::AliasFound& found);
    /// Under the root a folder's published list names for its link (setKnownFiles); false: none.
    bool startFromFolder(Entry& e);
    /// The claimed root's publisher is banned: the link alone, or failed when only its list named it.
    void claimRefused(Entry& e);
    /// Nobody has the block values of the claimed root: from the link alone, compared once whole.
    void leaveClaimedRoot(Entry& e);
    /// The item without its root and what came under it.
    void forgetRoot(Entry& e);
    /// Its last link is gone (or no plugin takes it), but a record named the file:
    /// on from ed3k users alone. false: not such an item.
    /// Refused for a rootless item with bytes of its link kept, unless @p linkGone: a root drops them.
    bool goEd3kOnly(Entry& e, bool linkGone = false);
    /// linkAsk when a stream is free; else Queued and tried by the tick.
    void askOpen(Entry& e);
    /// Queued until a stream of its hoster is free; a peer's link elsewhere goes meanwhile.
    void queueBusy(Entry& e);
    /// Every stream streamsAt(@p host) allows is in use at @p site (siteOf()).
    [[nodiscard]] bool siteFull(const QString& site, const QString& host) const;
    /// Queued links of hosters with a free stream again are asked in this tick.
    void wakeFreeSites(qint64 now);
    /// m_streamWaiters again: items queued for a stream, highest effectivePriority() first.
    void listStreamWaiters();
    /// A waiter of higher priority that could take the stream @p e is about to: it is woken,
    /// @p e waits. nullptr: @p e takes it.
    Entry* streamTakenBy(const Entry& e);
    [[nodiscard]] int activeStreams() const;
    /// The core's link table is full: the item that waits longest for another hoster's quota lets
    /// go of its link (its wait stays, begin() adds it again). false: none.
    bool freeQuotaLink(const Entry& e);
    /// ... and nothing to let go: @p e waits for room, no failure
    void waitForLinkRoom(Entry& e);

    /// The core asks the resolver.
    void onResolve(const ::ed3k::event::LinkResolve& r);
    void onResolverEvent(Ed3kResolver::TaskId task, const ResolverEvent& ev);
    /// a login's confirmation code waits (account check or download): to the GUI, once per login
    void onCodeAsked(Ed3kResolver::TaskId task, const ResolverEvent& ev);
    /// Resolver became ready: NoResolver/ResolverNotReady items start again.
    void retryNotReady();
    void answer(std::uint64_t link, std::uint32_t kind, const QString& text = {}, std::optional<std::uint64_t> value = {});
    /// Resume: the first @p offset bytes of @p from go to the task's part file in the
    /// background, then the resolver opens from there (prefilled()).
    void prefill(Ask a, const QString& from, std::uint64_t offset);
    void prefilled(std::uint64_t link, bool ok);
    void openTask(Ask a);
    /// Answers OPENED once where the bytes start is known; false: not yet.
    bool opened(Ask& a, const ResolverEvent& ev);
    /// Where an open of a rooted item starts: the first block not held from 0.
    /// Rootless: the core's hash state kept at release (Entry::keptHash) handed back, else
    /// the bytes kept by an earlier run hashed again (checkpointInBackground), then
    /// linkResume; the open waits for it.
    /// @p size: the item's file now (-1: missing), asked on the writer thread.
    void resumeRootless(Entry& e, qint64 size);
    /// Rootless from 0: the file, its hash state and the kept bytes dropped.
    void startOver(Entry& e);
    /// Checking, with the rehash's percent while the kept bytes are hashed again.
    void setChecking(Entry& e);
    [[nodiscard]] static int resumePercent(const Entry& e);
    /// release(): the core's hash state of a rootless link that keeps its file, for the next
    /// resumeRootless (a move, a pause), cut to the bytes written.
    void keepHash(Entry& e, bool keepFile);
    static void dropKeptHash(Entry& e);
    /// Rootless bytes not the link's any more: wholeAt 0, the saved hash state (<part>.hash) gone.
    void resetWhole(Entry& e);
    /// onTick: takes a rootless download's hash state over bytes written, saves it to <part>.hash
    /// once hashSaveDelay old (a power loss can drop bytes written just now): a restart goes on
    /// from it, no rehash.
    void saveHashState(Entry& e, qint64 now);
    /// stop(), after release(): the state kept saved at once, no hashSaveDelay: the next start
    /// goes on where this one stopped.
    void saveKeptHash(Entry& e);
    /// <part>.hash: the hash over [0, @p at) of @p url, on the writer thread.
    static void writeHashState(Entry& e, const QString& url, std::uint64_t at, const QByteArray& blob);
    /// readMet: <part>.hash of the same link as the kept hash state.
    static void loadHashState(Entry& e);
    [[nodiscard]] std::uint64_t resumeOffset(const Entry& e) const;
    /// Reads what the resolver wrote past Ask::fed and hands it in.
    void feed(Ed3kResolver::TaskId task);
    void fed(Ed3kResolver::TaskId task, std::optional<QByteArray> data);
    void endStream(Ed3kResolver::TaskId task, bool broken);
    /// A read of the resolver's file failed: JD may have renamed data.part to data (read from
    /// there), else it lags behind its progress. false: too many failures, give up.
    [[nodiscard]] static bool rereadLater(Ask& a);

    /// Tail fetch: a player reads rootless @p e far ahead of its stream near the end (an MP4's
    /// index): a second open of the link from @p offset, its bytes copied into the item's file.
    void startTail(Entry& e, std::uint64_t offset);
    /// Rootless @p e read from @p offset: the end a tail fetch holds or is fetching there (one
    /// started if the read is near the end, ahead of the stream); nullopt: the stream's bytes.
    [[nodiscard]] std::optional<std::uint64_t> tailHeld(Entry& e, std::uint64_t offset);
    /// Whether a second open of @p e's link costs only its bytes (direct file, premium).
    [[nodiscard]] bool tailAllowed(const Entry& e) const;
    void onTailEvent(Ed3kResolver::TaskId task, const ResolverEvent& ev);
    void copyTail(Ed3kResolver::TaskId task);
    void tailCopied(Ed3kResolver::TaskId task, std::optional<QByteArray> data);
    /// Drops the tail task; @p cancel: the resolver still runs it.
    void endTail(Ed3kResolver::TaskId task, bool cancel);

    void onLinkBlock(std::uint64_t link, const ::ed3k::Root& root, std::uint64_t offset, const ::ed3k::Bytes& data);
    void onLinkUnverified(std::uint64_t link, std::uint64_t offset, const ::ed3k::Bytes& data);
    void onLinkRootless(std::uint64_t link, const ::ed3k::Root& root, std::uint64_t size, ffi::Bytes blocks);
    void onLinkEnded(std::uint64_t link, std::uint32_t code, std::uint64_t bytes);
    void onLinkClaim(std::uint64_t link, const ::ed3k::Root& root, bool holds);
    void onLinkVouched(std::uint64_t link, const ::ed3k::Root& root);
    void onPeerLinks(const ::ed3k::event::Links& links);
    /// A peer's link of @p e not tried yet is opened when its own cannot deliver; false: none.
    bool tryPeerLink(Entry& e);
    /// The item's own link went nowhere for now: whether a peer's link could stand in.
    [[nodiscard]] static bool ownLinkStuck(const Entry& e);
    /// Whether @p it should leave its link for the next mirror: the hoster failed or is stuck
    /// for long, for a reason another hoster may not have.
    [[nodiscard]] static bool mirrorDue(const Item& it);
    /// Goes on with the next mirror of @p e; verified blocks under a root stay.
    void nextMirror(Entry& e);
    /// §4.1: the live shared links of @p e (linkLive) go with its source record, to
    /// downloaders and as ALIAS records while links are published; the others are withdrawn.
    void publishShared(Entry& e);
    /// Not offline, and checked within recheckHours (or unknown at its recheck).
    [[nodiscard]] bool linkLive(const SharedLink& l, qint64 now) const;
    [[nodiscard]] qint64 recheckMs() const;
    /// Queues the rechecks due of complete items' shared links (recheckHours).
    void queueRechecks(qint64 now);
    void onRechecked(quint32 item, const QString& url, LinkStatus status);
    /// hoster.md §2: downloaders' results for links handed out with a file: 3 gone or wrong
    /// from downloaders in 3 sites check the link at once (reportRecheckHours apart at most).
    void onHttpResults(const ::ed3k::event::HttpResults& r);
    /// Whether 3 reports wait for a check of @p l and reportRecheckHours passed.
    [[nodiscard]] bool reportDue(const SharedLink& l, qint64 now) const;

    /// Queues @p data for @p offset of the item's file (m_writer); @p then runs once it is
    /// written, unless the item let go of its writes meanwhile (dropWrites). A failed write
    /// fails the item.
    void writeAt(Entry& e, std::uint64_t offset, QByteArray data, std::function<void(Entry&)> then);
    /// #224: the local copy was read; the link opens once its blocks are written, unless whole.
    void openAfterCopy(quint32 id, int blocks);
    /// The item's queued writes dropped, those under way void: its file goes or moves next.
    /// @p wait false: no wait for a write under way (a remove queued behind it).
    void dropWrites(Entry& e, bool wait = true);
    /// Waits for the item's queued writes: its file is read, renamed or served next.
    void settleWrites(Entry& e);
    /// Shutdown with keepWritesAtStop: every queued write lands and its done() runs (the
    /// block counts) before stop() releases the items, which would drop them.
    void landWritesAtStop();
    /// @p next once its queued writes landed; false, none queued: the caller goes on now
    bool afterWrites(Entry& e, std::function<void(Entry&)> next);
    /// dropWrites() + the item's file removed on the writer thread, then @p rmdirs if empty.
    void removeFile(Entry& e, QStringList rmdirs = {});
    /// The writes of @p e, or all to its drive (writeBacklogMB), lag the disk: feeds wait.
    [[nodiscard]] bool writesBehind(const Entry& e) const;
    [[nodiscard]] bool writesBehind(const Download& d) const override;
    void checkComplete(Entry& e);
    /// Into incoming; across volumes the copy runs off the main thread (e.moving), then
    /// @p then once Complete.
    void finish(Entry& e, std::function<void(Entry&)> then = {});
    /// A finished file on its way to where it stays.
    struct Landing;
    /// Slow volume: folder made and a free name found on a worker, then land().
    void pickPlace(quint32 id, std::shared_ptr<Landing> l);
    void land(Entry& e, const std::shared_ptr<Landing>& l);
    /// Names files on their way there already have.
    [[nodiscard]] QSet<QString> landingPaths() const;
    /// A file beside a finished part file goes; no wait on a slow volume.
    void removeBeside(const QString& path);
    QString moveComplete(Entry& e, const QString& dir);
    /// Where a done file goes: a free name, the file's date (to keep over a copy); or why not.
    struct Place {
        QString to;
        QDateTime date;
        QString error;
    };
    /// A done file is at @p to (its item, if still there); before the save.
    using MoveEnded = std::function<void(Entry* e, const QString& to)>;
    /// Moves the done file of @p e into @p dir. All on workers when either end is a slow volume,
    /// errors logged then; else why not. @p renames: at once where a rename does it.
    QString moveDone(Entry& e, const QString& dir, bool renames, MoveEnded ended);
    /// The Place in @p dir for @p from, on a worker; its name is taken (m_moveTargets) from then on.
    void findPlace(const QString& from, const QString& dir, std::function<void(const Place&)> next);
    void moveDoneEnded(quint32 id, const QString& from, const Place& p, bool held, const QString& error,
                       const MoveEnded& ended);
    void beginMove(Entry& e);
    static void endMove(Entry& e);
    /// A small file to a new place, also across volumes; false: not there, @p from gone.
    static bool carryFile(const QString& from, const QString& to);
    /// "Move to" of an archive waiting for its set: unpacks into @p dest; moved to the
    /// hoster-archives folder of dest's disk (@p tempDir adopted if it has none), else stays.
    QString moveWaitingArchive(Entry& e, const QString& tempDir, const QString& dest, QString* folder);
    /// Its folder; joins the package of its name already there
    void setDestDir(Entry& e, const QString& dir);
    void finishMoved(Entry& e, const QString& to, bool archive, bool vouched, const QStringList& mirrors);
    /// Rootless file whole: hashed off the main thread against the hoster's checksum, then
    /// finish(); false: no checksum to check, finish() now.
    bool checkHash(Entry& e);
    void hashChecked(quint32 id, std::uint64_t link, const QString& digest);
    /// §4.1: @p link of @p e vouched for under @p root: kept to publish with the file.
    /// @p aliasConfirmed: whole-file correspondence confirmed (eligible for ALIAS SAME).
    void vouch(Entry& e, std::uint64_t link, const ::ed3k::Root& root, bool aliasConfirmed);
    /// The bytes of a rootless @p e are bad (checksum): dropped, Failed (a mirror follows).
    void dropBadFile(Entry& e, const QString& type);
    /// @p dir/@p name, or "name (n).ext" when there or in @p taken
    [[nodiscard]] static QString freePath(const QString& dir, const QString& name, const QSet<QString>& taken = {});
    /// incoming, or incoming/<package>
    [[nodiscard]] QString destDirOf(const Item& it) const;
    /// Where archives wait for their unpack: <first temp>/hoster-archives/<package or "_">.
    [[nodiscard]] QString archiveDirOf(const Item& it) const;
    /// Starts the next archive set whose volumes are all done (one unpack at a time).
    /// On a slow volume the folder is listed on a worker first, then @p listed has it.
    struct ListedSets {
        QString dir;
        QList<quint32> ids;   ///< the set's items when asked
        QString gone;         ///< storage entry not available: not listed
        QList<Ed3kHosterUnpack::Set> sets;
    };
    void queueUnpacks(const ListedSets* listed = nullptr);
    void listSets(const QString& dir, const QList<quint32>& ids, const QStringList& needs);
    /// A resume file not read yet, in no index, may be a volume of any set.
    [[nodiscard]] bool scanUnsure() const { return m_scanRunning && (!m_scanListed || !m_scanUnknown.isEmpty()); }
    /// Sets put off until the scan ends are tried again.
    void dropScanHolds();
    /// Volumes marked failed although their set was extracted (older builds, a disk gone for a
    /// moment): proven on a worker by names and the archive's listing, once per start.
    void confirmFailed();
    /// What ed3k says the link of @p e delivers is a volume of another set than @p key.
    [[nodiscard]] static bool aliasDisagrees(const Entry& e, const QString& key);
    /// Retired items whose file left incoming: links withdrawn, item dropped.
    void dropGoneRetired();
    void dropRetired(const QList<quint32>& gone);
    /// alias.md §3: a volume deleted after unpacking, its records still out.
    [[nodiscard]] bool volumeDeleted(const Entry& e) const;
    /// The unpacked @p volumes and then @p dir, if empty, go.
    void dropVolumes(const QString& dir, const QStringList& volumes);
    /// alias.md §3 "Deleted file": the items of @p volumes, deleted after unpacking, keep their
    /// links' ALIAS records (rechecked as before) for deletedDays().
    void keepDeletedVolumes(const QStringList& volumes);
    void onDeletedEnded(const DeletedFile& f) override;
    /// alias.md §3: a deleted row's links are asked at least every kDeletedCheckMs, whatever
    /// recheckHours says (0: never, or over 168 h); results come to onRechecked.
    void checkDeleted(qint64 now) override;
    void onUnpacked(const HosterUnpackResult& r);
    /// @p gone: failed for this storage entry, not available.
    void unpackEnded(const HosterUnpackResult& r, const QString& gone);
    /// Extraction switched off: archives waiting in Temp go to incoming as they are.
    void releaseArchives();
    void published(const QStringList& files);
    /// A done file (no archive: only what it holds is shared) on ed3k at once from its block
    /// values, like a torrent's member at 100 %; eD2K's share list takes over once it hashed
    /// it (releaseShare). Not when sharing is off, not proven, or without the values.
    void shareDone(Entry& e);
    /// shareDone's share of @p e closed (removed, deleted, sharing switched off)
    void unshareDone(const Entry& e);
    /// The steps of an item bought through proxies: the hoster's checksum, an ALIAS root, the buy.
    void beginProxy(Entry& e);
    void startProxy(Entry& e, const std::optional<::ed3k::Root>& root, std::uint64_t size,
                    const std::vector<::ed3k::Key32>& publishers, std::uint32_t sites = 0);
    /// startProxy() once its part file was looked for.
    void startBuy(Entry& e, bool partThere, const std::optional<::ed3k::Root>& root, std::uint64_t size,
                  const std::vector<::ed3k::NodeId>& nodes, std::uint32_t sites);
    /// A Hoster log line when a proxy download gets to another phase.
    void logProxyPhase(Entry& e, int phase, const QString& arg, qint64 until);
    void onProxyPhase(quint32 id, int phase, const QString& arg, qint64 until);
    void onProxyBlock(quint32 id, quint64 offset, const QByteArray& data, bool rooted);
    void onProxyLost(quint32 id, const QList<quint32>& pieces);
    void onProxyWhole(quint32 id);
    void onProxyVerified(quint32 id, const QByteArray& root);
    void onProxyUnverified(quint32 id);
    /// The own account fetches one piece of a bought file to compare (proxy.md §7), Ed3kProxyOwn.
    class OwnFetcher;
    /// A running one: a resolver open of @p url from the piece's offset, held at its end.
    struct OwnSample {
        quint32 id = 0;
        std::uint32_t piece = 0;
        std::uint64_t size = 0;
        std::uint64_t from = 0;
        std::uint64_t to = 0;
        QString url;
        QString dir;
        QString path;
        std::uint64_t onDisk = 0;
        std::uint32_t day = 0;
        bool opened = false;
        bool reading = false;
        bool proves = false;
        bool link = false;
        bool claim = false;    ///< one block for checkClaim(), nothing for the buyer
        int readFailures = 0;
    };
    /// A link the own account can fetch @p e's file from.
    struct OwnLink {
        QString url;
        bool proves = false;   ///< the link itself, or a mirror with the same checksum
        bool link = false;
    };
    [[nodiscard]] std::optional<OwnLink> ownLink(const Entry& e) const;
    /// A premium login of @p host's own with traffic for one piece beyond the user's reserve.
    [[nodiscard]] bool ownTraffic(const QString& host) const;
    [[nodiscard]] bool ownCan(quint32 id) const;
    bool ownFetch(quint32 id, std::uint32_t piece, std::uint64_t size);
    void ownCancel(quint32 id);
    /// Opens @p s (its url, range and purpose set); false: no scratch folder.
    bool openSample(OwnSample s, int timeoutMs);
    /// hoster.md §4.1: links whose whole-file correspondence is proven, before release() drops them.
    void confirmLinks(Entry& e);
    /// Whole under a claimed root, no byte of it from the link: one random block of the link is
    /// compared first. False: the link cannot be asked, complete it.
    bool checkClaim(Entry& e);
    /// Opens the sample once a stream is free; ends the check at its limit.
    void pumpClaimCheck(Entry& e, qint64 now);
    /// @p same none: nothing to compare, complete as without the check.
    void claimChecked(quint32 id, std::optional<bool> same);
    void onOwnEvent(Ed3kResolver::TaskId task, const ResolverEvent& ev);
    void readOwn(Ed3kResolver::TaskId task);
    /// Its task cancelled, its files gone; @p failed: the buyer is told.
    void endOwn(Ed3kResolver::TaskId task, bool failed, const QString& why = {});
    /// The own Checks of links that may serve own samples: whether they resume, the mirrors' files.
    void onProxyCheck(quint32 id, const QString& url, const ResolverEvent& ev);
    /// Bought through no proxy so far and none sells it: its next mirror may be sold.
    [[nodiscard]] bool proxyMirrorDue(const Entry& e) const;
    /// Its other links a proxy may be told (§7.1, §12).
    [[nodiscard]] QStringList proxyMirrors(const Entry& e) const;
    /// The own Checks of its link and mirrors: checksums, whether they resume.
    void checkProxyLinks(Entry& e);
    /// §6.3: @p e's own link is vouched for and published with the complete file.
    void shareOwnLink(Entry& e, bool aliasConfirmed = false);
    /// The same of any link of it.
    void shareLink(Entry& e, const QString& url, bool aliasConfirmed = false);
    /// hoster.md §4.1: looks for a record of the checksum told; false: none to look for.
    bool lookUpHash(Entry& e);
    /// Whole and @p proven (own checksum) or not: to incoming, held out of sharing when not.
    void finishProxy(Entry& e, bool proven);
    /// A link to proxies of the user's own making: never sent to one by itself.
    [[nodiscard]] bool autoProxy(const Entry& e) const;
    /// Drops the link, the ed3k download and the resolver task of @p e.
    void release(Entry& e, bool keepFile);
    void retryLater(Entry& e, int seconds, Reason why, const QString& arg = {});
    /// @p seconds, at most m_retryCap when set (tests).
    [[nodiscard]] int cappedWait(int seconds) const { return m_retryCap > 0 ? std::min(seconds, m_retryCap) : seconds; }
    void onTick();
    void load();
    void save();
    /// The .met files that are behind, and whose each is.
    void saveUnfinished();
    /// items.json is behind: a finished item changed, came or went, or link checks waited long enough.
    [[nodiscard]] bool rowsDue() const;
    /// pumpSession(), once at the end of a batch()
    void pumpAfterAction();
    /// The .met of @p e is to be written (debounced).
    void touch(Entry& e);
    /// Items of .met files in the temp dirs not known yet (copied in) are taken up.
    void scanTempDirs();
    /// A scan on the worker (scanMets); its .met files come back in batches.
    void launchScan();
    /// The .met at @p metPath (read as @p e) becomes an item unless known; false: the list is full.
    /// What the list holds, for many takeUp() in a row.
    struct TakenUp {
        QSet<QString> keys;
        QHash<QString, quint32> urls;   ///< not Failed ones
        QHash<std::pair<QString, QString>, quint32> packages;   ///< name and folder → packageId
    };
    [[nodiscard]] TakenUp takenUp() const;
    bool takeUp(const QString& metPath, std::unique_ptr<Entry> e, TakenUp& known);
    /// One .met of a scan batch; none after the list is full.
    void takeScanned(const QString& metPath, std::unique_ptr<Entry> e);
    /// After a scan batch; the start's first one calls finishStart(), the rest start as taken up.
    void scanBatchDone(bool last);
    /// A folder of the scan listed; @p last: all of them.
    void scanListed(const QString& dir, const QStringList& paths, bool last);
    /// The .met of @p key is read: no longer waited for.
    void scanRead(const QString& key);
    /// pending.json: key → package and folder of the unfinished items, so a start's scan knows
    /// which packages still get items before it reads their .met (hours on a cloud mount).
    [[nodiscard]] QString pendingIndexFile() const;
    void savePendingIndex() const;
    /// start() after its scan (a background scan: after its first batch).
    void finishStart();
    /// An item loaded before or while starting goes on as it stood (finishStart(), takeUp()).
    void startLoaded(Entry& e);
    void startByPriority(std::vector<Entry*> loaded);
    /// The scan batch taken up last (m_scanStart) goes on.
    void startScanned();
    [[nodiscard]] QSet<QString> itemKeys() const;
    [[nodiscard]] QJsonObject toJson(const Entry& e) const;
    /// Fields toJson() wrote; id, file and package id are the caller's.
    static void fromJson(const QJsonObject& o, Entry& e);
    /// Any thread: touches no member.
    /// @p landed: where its file was being moved when the core went (m_landing).
    [[nodiscard]] static std::unique_ptr<Entry> readMet(const QString& metPath, const QString& landed = {});
    void writeMet(Entry& e);
    /// What of a .met a restart goes by, with its @p path: equal, no write is needed.
    [[nodiscard]] static QByteArray metSumOf(const QString& path, QJsonObject o);
    /// The part file of a new item: <temp dir on the disk of its dest folder>/<key>.hoster.part.
    [[nodiscard]] QString partPathFor(const Entry& e) const;
    [[nodiscard]] static QString metPathOf(const Entry& e);
    [[nodiscard]] static QString hashPathOf(const QString& partFile);
    void count(uint64 HosterCounters::* field, uint64 n = 1);
    [[nodiscard]] QString itemsFile() const;
    /// <temp>/ed3k-hoster: the resolver's scratch, a folder per run below it
    [[nodiscard]] QString scratchDir() const;
    [[nodiscard]] static const QString& scratchRun();
    /// Any thread: the scratch of earlier runs
    static void removeOldScratch(const QString& dir);
    [[nodiscard]] QString workDir(quint32 id) const;
    /// an ask's jd-/tail-/sample- dir, then its item's work dir when that is empty
    static void dropAskDir(const QString& dir, bool whenFree = false);
    /// The same on a worker when @p dir is on a slow drive.
    static void dropAskDirAtStop(const QString& dir);
    void rememberRemoved(const Item& it, bool complete);
    /// added again: no longer "removed"
    void forgetRemoved(const QStringList& urls);

    QPointer<Ed3kResolver> m_resolver;
    Ed3kHosterUnpack m_unpack;
    std::function<void(const QStringList&, bool)> m_hold;
    std::function<void(const QString&, const QString&)> m_relocated;
    quint32 m_sideDirs = 0;   ///< tail and sample folders: never one name twice, the last may still be held
    QPointer<Ed3kProxyBuyer> m_buyer;
    /// proxied items' own Checks, for the hoster's checksum
    struct ProxyCheck {
        quint32 id = 0;
        QString url;   ///< the item's link or a mirror
    };
    std::map<Ed3kResolver::TaskId, ProxyCheck> m_proxyChecks;
    std::unique_ptr<OwnFetcher> m_ownFetcher;
    HosterRemovedLinks m_removed;   ///< see wasRemoved()
    std::map<Ed3kResolver::TaskId, OwnSample> m_ownSamples;
    // was: std::function<int(const QString&)> m_foreignOpens;
    std::map<const void*, std::function<int(const QString&)>> m_foreignOpens;   ///< setForeignOpensOf
    std::function<qint64(const QString&, const QString&, qint64)> m_trafficPeak;   ///< setTrafficPeak
    std::function<void(const QStringList&)> m_published;
    std::function<void(const QString&, const FileHash&)> m_hashed;
    Ed3kHosterPrefs m_prefs;
    QStringList m_tempDirs;
    enum class StartState : std::uint8_t { None, Scanning };
    bool m_bgScans = false;
    StartState m_startState = StartState::None;
    bool m_scanRunning = false;
    bool m_scanAgain = false;   ///< asked while one ran
    bool m_scannedOnce = false;
    PendingCategoryRemaps m_categoryRemaps;   ///< for the .met files not read yet
    bool m_scanFull = false;    ///< the list filled during the scan: the rest left alone
    std::optional<TakenUp> m_scanKnown;   ///< per scan batch
    std::vector<quint32> m_scanStart;     ///< taken up in this batch, not started yet
    bool m_stopping = false;              ///< in stop(): late writes only count their blocks
    using PackageRef = std::pair<QString, QString>;   ///< name and folder
    QHash<QString, PackageRef> m_pendingIndex;   ///< pending.json: .met not read yet, whose each is
    bool m_hadIndex = false;            ///< pending.json was there, or a scan finished
    QSet<QString> m_scanSeen;           ///< keys listed by the scan
    QSet<QString> m_scanUnknown;        ///< listed, not read yet, in no index
    QSet<QString> m_scanUnknownLocal;   ///< of them, not on a network or cloud mount
    QSet<QString> m_scanLocalDirs;      ///< such temp dirs not listed yet
    /// key → since when (ms) a listing lacks it. A cloud mount lists only a part at times: kept in
    /// the index kUnlistedKeepMs, its package does not wait meanwhile; in pending.json
    QHash<QString, qint64> m_unlisted;
    static constexpr qint64 kUnlistedKeepMs = 30LL * 24 * 3600 * 1000;
    bool m_unpackUnsure = false;        ///< the running unpack began while scanUnsure()
    bool m_scanListed = false;          ///< every folder of the scan
    QHash<QString, QString> m_landing;  ///< key → target of a move into incoming; in pending.json
    QSet<QString> m_moveTargets;        ///< names moveDone() gives, not all there yet
    QSet<QString> m_droppingDirs;       ///< archive folders with volumes being deleted
    bool m_listingSets = false;         ///< listSets() waits for its worker
    bool m_retiredLooking = false;      ///< dropGoneRetired() too
    static inline bool s_slowDiskForTests = false;
    QString m_incomingDir;
    std::map<quint32, std::unique_ptr<Entry>> m_items;
    HeapEstimate::Cached m_memory;
    quint32 m_nextId = 1;
    quint32 m_nextPackageId = 1;
    /// resolver tasks → what they are for
    std::map<Ed3kResolver::TaskId, quint32> m_matches;
    std::map<Ed3kResolver::TaskId, Ask> m_asks;
    /// tail fetches (startTail): no core link, fed = the end copied into the item's file
    std::map<Ed3kResolver::TaskId, Ask> m_tails;
    struct AccountCheck {
        QString host;
        QString user;
        QString password;   ///< checked; the stored login's when it is the same, its session is saved
        bool asked = false;     ///< the user's Check (askLogin)
        bool captcha = false;   ///< its captcha is being solved
        bool operator==(const AccountCheck& o) const { return host == o.host && user == o.user; }
    };
    std::map<Ed3kResolver::TaskId, AccountCheck> m_accountChecks;
    /// tasks waiting for a login's confirmation code (account checks and downloads): the login, its ask
    struct CodeAsk {
        QString host;
        QString user;
        ResolverEvent ev;
    };
    std::map<Ed3kResolver::TaskId, CodeAsk> m_codeAsks;
    /// checkLinks(): match tasks → url, links waiting, links checking, results by url
    std::map<Ed3kResolver::TaskId, QString> m_probeMatches;
    QList<QueuedProbe> m_probeQueue;   ///< the user's (item 0) before rechecks
    std::vector<quint32> m_streamWaiters;   ///< listStreamWaiters(), per tick
    std::map<std::uint64_t, Probe> m_probes;
    std::map<Ed3kResolver::TaskId, DirectCheck> m_directChecks;
    /// items whose ALIAS waits for the root to be shared (publishAlias State) → since
    std::map<quint32, qint64> m_aliasPending;
    std::set<quint32> m_sharePending;   ///< items whose links wait for room in the core (linkShare Busy)
    /// rootless links downloaded whole → item, for their Vouched (the link is let go first)
    std::map<std::uint64_t, quint32> m_rootlessDone;
    std::map<QString, LinkCheck> m_checks;
    /// host|user → the last account check
    std::map<QString, AccountStatus> m_accountStatus;
    /// "host|user|site" (a multi-hoster for one hoster) or "host|user|*" (all of it) → skipped until, ms
    std::map<QString, qint64> m_debridBlocks;
    qint64 m_sharesFullUntil = 0;       ///< the core's table of files with links was full: no new one before
    qint64 m_shareRoomMs = 60 * 1000;   ///< ... for this long
    qint64 m_linksFullUntil = 0;        ///< the core's link table was full: not tried again before
    qint64 m_accountsRefreshedAt = 0;   ///< onTick's last refreshAccounts()
    qint64 m_retiredCheckedAt = 0;      ///< onTick's last dropGoneRetired()
    StorageWatch m_storage{this, [this](const StorageAnswer& a) { storageChecked(a); }};
    /// sites tasks → account host; domain → its hoster's main domain (siteOf())
    std::map<Ed3kResolver::TaskId, QString> m_siteQueries;
    /// openContainer() tasks → token, scratch file, the file's name
    struct ContainerAsk {
        quint64 token = 0;
        QString path;
        QString fileName;
        QString release;   ///< enodemeta release of the container's bytes (noteMetaRelease)
    };
    std::map<Ed3kResolver::TaskId, ContainerAsk> m_containerAsks;
    /// noteMetaRelease(): link → release, until added (cleared past a cap)
    QHash<QString, QString> m_releaseOfUrl;
    /// openClickNLoad() expands → token, the post's source and its plain links
    struct CnlAsk {
        quint64 token = 0;
        QString source;
        QString package;
        QStringList passwords;
        QList<ResolverLink> plain;
    };
    std::map<Ed3kResolver::TaskId, CnlAsk> m_cnlAsks;
    quint64 m_nextContainer = 1;
    QHash<QString, QString> m_siteOf;
    /// ALIAS searches (§4 lookup) → item
    std::map<std::uint32_t, quint32> m_searches;
    struct Relook {
        quint32 item = 0;
        QString url;
        qint64 endAt = 0;
    };
    std::map<std::uint32_t, Relook> m_relooks;   ///< searches of relook()
    qint64 m_nextRelook = 0;
    /// links peers named for our roots
    struct PeerLink {
        quint32 item = 0;
        std::uint64_t offset = 0;    ///< of the range it delivers; 0: the file from its start
        QString url;
    };
    std::map<std::uint64_t, PeerLink> m_peerLinks;
    /// opens waiting for their part file to be prefilled, by link
    std::map<std::uint64_t, Ask> m_preparing;
    /// links the core took to open, its Resolve not here yet
    struct Opening {
        QString site;
        qint64 at = 0;
    };
    std::map<std::uint64_t, Opening> m_opening;
    int m_batch = 0;               ///< batch() depth: save/pump wait for its end
    bool m_batchSave = false;
    std::size_t m_rowsSaved = 0;   ///< finished items in items.json
    int m_checksSaveMs = 10 * 60 * 1000;
    qint64 m_checksSaveAt = 0;     ///< items.json lacks check times of links: written then; 0: none
    bool m_batchPump = false;
    QHash<QString, QString> m_fullSites;   ///< siteOf() → a host of it: no free stream at the last look
    /// puzzle → item and siteOf(host), to clear the state on answer
    struct AskedPuzzle {
        quint32 item = 0;
        QString site;
    };
    std::map<quint64, AskedPuzzle> m_puzzles;
    /// siteOf() of hosters whose puzzles the user skips (this run only)
    QSet<QString> m_skipSites;
    QTimer m_tick;
    HosterCounters* m_counters = nullptr;
    // was: std::function<bool(Ed3kResolver::TaskId)> m_foreignTask;
    std::map<const void*, std::function<bool(Ed3kResolver::TaskId)>> m_foreignTasks;   ///< setForeignTasksOf
    bool m_resolverReady = false;   ///< last resolver available(), for retryNotReady
    qint64 m_lookupMs = kLookupMs;
    qint64 m_relookMs = 60 * 60 * 1000;   ///< between two lookups of an item's record
    int m_retryCap = 0;             ///< setRetryCapForTests
    std::function<std::optional<KnownFile>(const QString&)> m_knownFile;   ///< setKnownFiles
    std::function<void(const QString&)> m_knownFileWrong;
    /// A limited login's traffic left counts this long for new downloads, then it is asked again
    qint64 m_trafficTtlMs = 5 * 60 * 1000;
    /// block writes off the main thread; let go of first (~Ed3kHosterJoin)
    std::unique_ptr<BlockFileWriter> m_writer = std::make_unique<BlockFileWriter>(this);
};

} // namespace eMule::ed3k
