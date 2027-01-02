#pragma once

/// @file Preferences.h
/// @brief Central preferences with YAML persistence — replaces MFC CPreferences.
///
/// Provides a thread-safe, non-static Preferences class with ~50 essential
/// settings across 9 categories.  Persists to YAML via yaml-cpp.
/// Factory methods bridge to existing config structs (ObfuscationConfig,
/// ProxySettings) used by already-ported modules.

#include "files/SharedDirSet.h"
#include "net/HttpValidators.h"
#include "prefs/ArrInstance.h"
#include "prefs/DownloadCategory.h"
#include "prefs/IndexerConfig.h"
#include "prefs/IndexerFeed.h"
#include "prefs/NewsServer.h"
#include "prefs/UsenetSubjectPattern.h"
#include "stats/NetworkCounters.h"
#include "utils/Types.h"

#include <functional>
#include <QByteArray>
#include <QCborArray>
#include <QCborMap>
#include <QHostAddress>
#include <QList>
#include <QMap>
#include <QReadWriteLock>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <array>
#include <cmath>
#include <atomic>
#include <memory>
#include <optional>
#include <vector>

namespace eMule {

// Forward declarations for factory method return types
struct ObfuscationConfig;
struct ProxySettings;

/// One HTTP Cache upload account (docs/protocol/http-cache-spec.md §8).
///
/// Defined here rather than under httpcache/ because it is a stored preference
/// first and a protocol object second: the manager reads the list, but the file
/// format, the encryption of the credential and the identity rules are all this
/// class's business.
struct HttpCacheServerConfig {
    QString name;      ///< display only, from the configuration link's name field
    QString baseUrl;   ///< normalised: trimmed, no trailing '/'
    QString apiKey;    ///< plaintext in memory, AES-encrypted in the YAML
    QString keyId;     ///< display only, the link's `k=`
    bool enabled = true;
};

/// What applying a configuration link would do to the server list.
enum class HttpCacheServerAction : uint8 {
    Add,         ///< a server we do not have
    UpdateKey,   ///< same base URL, different credential
    Unchanged,   ///< already configured, enabled, with this exact credential
    Full,        ///< the list is at kMaxHttpCacheServers and this is not in it
};

/// A ledger that moved to a new contract (credit.md §6.10, ed3k-chainctl `migrate`).
struct Ed3kLedgerMove {
    uint64 chainId = 0;
    QString from;             ///< 0x + 40 hex
    QString to;
    qint64 switchAt = 0;      ///< unix s: the new one is used from here on
    qint64 settleUntil = 0;   ///< unix s: receipts of the old one can be settled until then (snapshot)
};

/// Credits of the ed3k node (credit.md), YAML `ed3k: credit:`, IPC keys `ed3kCredit*`.
/// A config starts with the public network's ledger (publicLedger()); a named network never
/// uses it (§7.1). The key is not a preference: Config/ed3k/credit.key (Ed3kCredit).
struct Ed3kCreditPrefs {
    // public network: Avalanche L1, our node
    static constexpr uint64 kPublicChainId = 4662;
    static constexpr QLatin1StringView kPublicContract{"0x7dB47ff66ED4827F340C422dE2C13429DA50dB10"};
    static constexpr QLatin1StringView kPublicRpc{
        "https://chain.emule-qt.org:2096/ext/bc/2Z5DuiCiPPdcsJYcGs6LYYTbzr3zLbxkq2EqWikdviMUwmmzc6/rpc"};
    // both sides are on once the network's ledger is known
    bool useCredits = true;        ///< YAML only (read at start): false = nothing earned, sold, signed or bid
    uint64 chainId = 0;            ///< ed3kCreditChainId; 0 = none set
    QString contract;              ///< ed3kCreditContract: 0x + 40 hex; empty = none set
    uint32 quorum = 2;             ///< ed3kCreditQuorum: endpoints that must agree (§7.3), held to 1..endpoints
    uint64 bidMaxPrice = 0;        ///< ed3kCreditBidMaxPrice: µ per MiB at most per download; 0 = receipts only
    static constexpr uint64 kSellFloorMin = 2'000'000;   ///< regular priority: at least 2 credits per MiB
    uint64 sellFloor = kSellFloorMin;          ///< ed3kCreditSellFloor: µ per MiB, the lowest bid taken
    uint32 sellSlots = 0;          ///< ed3kCreditSellSlots: 0 = the upload queue's slots
    // autostart highspeed download: bid autoFactor from autoThreshold credits down to ~20 credits
    bool autoBid = false;          ///< ed3kCreditAutoBid
    uint32 autoFactor = 50;        ///< ed3kCreditAutoFactor: credits per MiB in tenths, 20..500
    uint64 autoThreshold = 2000;   ///< ed3kCreditAutoThreshold: credits, at least 200
    static constexpr uint32 kAutoFactorMin = 20;
    static constexpr uint32 kAutoFactorMax = 500;
    static constexpr uint64 kAutoThresholdMin = 200;
    /// YAML only: the balance is read this often (s) while a GUI shows it, else every 10 min
    uint32 visibleReadS = 60;
    static constexpr uint32 kVisibleReadMin = 60;   // credit.md §11: at most once a minute
    static constexpr uint32 kVisibleReadMax = 600;
    /// credits per MiB → tenths, rounded and held to 2.0..50.0
    [[nodiscard]] static uint32 autoFactorOf(double credits)
    {
        if (!(credits == credits))   // NaN
            return 50;
        return static_cast<uint32>(std::clamp(std::llround(credits * 10.0), qint64(kAutoFactorMin), qint64(kAutoFactorMax)));
    }
    /// the bid of the autostart in µ per MiB
    [[nodiscard]] uint64 autoPrice() const { return uint64(autoFactor) * 100'000; }
    /// defaults of a config: the ledger of the public network
    [[nodiscard]] static Ed3kCreditPrefs publicLedger()
    {
        Ed3kCreditPrefs c;
        c.chainId = kPublicChainId;
        c.contract = kPublicContract;
        return c;
    }
    /// The public network's ledger, also one it moved from or to.
    [[nodiscard]] bool isPublicLedger() const;
    /// Every move so far, oldest first; also of test networks. Changed by tests only.
    [[nodiscard]] static std::vector<Ed3kLedgerMove>& ledgerMoves();
    /// The move that takes this ledger away at @p now (unix s); null: none, or not yet.
    /// A ledger the user set himself is never in one.
    [[nodiscard]] const Ed3kLedgerMove* dueMove(qint64 now) const;
    bool operator==(const Ed3kCreditPrefs&) const = default;
};

/// The chaintube chain (chaintube.md §4.2), YAML `ed3k: chain:`, IPC keys `ed3kChain*`.
/// No defaults: the parameters come from the network (a test deployment is named in §4.2).
/// The RPC endpoints are ed3kChaintubeRpc.
struct Ed3kChainPrefs {
    uint64 chainId = 0;            ///< ed3kChainId; 0 = none set (chain reads off)
    QString content;               ///< ed3kChainContent: 0x + 40 hex; empty = none set
    QString comment;               ///< ed3kChainComment
    QString vote;                  ///< ed3kChainVote
    QString forwarder;             ///< ed3kChainForwarder: of requests a site sends; empty = none
    bool operator==(const Ed3kChainPrefs&) const = default;
};

/// The media server (Ed3kMediaServer, chaintube.md §5.6): sets served by path over HTTP to web
/// players of the chaintube sites the operator names. YAML `ed3k: media:`, IPC keys `ed3kMedia*`.
/// Opt-in: off by default, loopback only until other addresses are set.
struct Ed3kMediaPrefs {
    static constexpr int kFetchNone = 0;      ///< only what is held is served
    static constexpr int kFetchOrigins = 1;   ///< pages of the origins below (and local players) start fetches
    static constexpr int kFetchAny = 2;       ///< any request starts fetches
    bool enabled = false;          ///< ed3kMediaEnabled: run the server (a chaintube host)
    uint16 port = 0;               ///< ed3kMediaPort: 0 in the file = picked once at load, kept
    /// ed3kMediaBind: addresses listened on; others than loopback make it a public host
    QStringList bind{QStringLiteral("127.0.0.1"), QStringLiteral("::1")};
    /// ed3kMediaOrigins: the sites served (CORS): `https://site.example`, `site.example` (http
    /// and https), `*.site.example` (its subdomains); empty = no web page is served
    QStringList origins;
    /// ed3kMediaHostNames: names this server answers to besides its addresses and localhost
    /// (a public host behind its own name); others get 421
    QStringList hostNames;
    int fetch = kFetchOrigins;     ///< ed3kMediaFetch: who starts fetching a set not held
    int cacheMB = 20480;           ///< ed3kMediaCacheMB: disk cache of pinned sets and their members
    QString token;                 ///< ed3kMediaToken: asked of non-loopback clients when set
    int followsPerMinute = 10;     ///< YAML only: new sets fetched per minute at most
    /// YAML only: largest member fetched into RAM (all such ≤ 256 MiB together); bigger ones,
    /// and those ≥ 16 MiB RAM has no room for, fetched to disk (403 "preparing" meanwhile)
    int fetchMaxMB = 64;
    /// YAML only: a disk fetch with no block for Ed3kMediaFiles::kStallMs is retried (sources
    /// searched anew) this often, then given up (404 for a while)
    int fetchRetries = 3;
    /// YAML only: token holders may have set versions seeded (`PUT /ed3k/v1/seed/<b3>`, a site
    /// daemon): every member fetched, shared, never evicted
    bool seed = false;
    /// YAML only: HTTP base the seeded sets are also fetched from (the site daemon's public media
    /// URL: `<seedUrl>/ed3k/v1/set/<b3>/<path>`), handed out as HTTP source; empty = ed3k only
    QString seedUrl;
    bool operator==(const Ed3kMediaPrefs&) const = default;
};

/// A login at a hoster (hoster.md §3): never sent to a peer, never logged. IPC sends it
/// without the password; an entry without one keeps the stored password.
struct Ed3kHosterAccount {
    QString host;      ///< the resolver's plugin host, e.g. "rapidgator.net"
    QString user;
    QString password;  ///< encrypted in preferences.yml with the email key
    /// the plugin's session (JSON: an OAuth token, cookies) of this login, so a browser login
    /// is not asked again after a restart; encrypted like the password, never sent over IPC
    QByteArray session{};
    /// upload key (hoster-upload.local.md §6.7): API key, user hash or account id that some hosters
    /// want for uploads instead of the login password; encrypted like it, IPC only says whether one is set
    QString uploadKey{};
    /// GUI copy: the daemon holds an upload key (IPC `hasUploadKey`; the key itself never leaves it)
    bool hasUploadKey = false;
    /// upload in chunks where the hoster supports it (lockerup `chunked` hosts); off by default
    bool chunkedUpload = false;
    // proxy for others (proxy.md §2, §3): accounts list only; effective while the resolver says premium
    bool proxy = true;                       ///< offer fetches of this hoster to ed3k downloaders
    int proxyShare = 50;                     ///< percent of trafficMax offered per budget day
    quint64 proxyReserve = 0;                ///< bytes of trafficLeft kept for own downloads
    quint64 proxyFallbackCap = 40ULL << 30;  ///< bytes per day when trafficMax is unlimited or unknown
    bool operator==(const Ed3kHosterAccount&) const = default;
    /// host, user and password alike (the session aside)
    [[nodiscard]] bool sameLogin(const Ed3kHosterAccount& o) const
    {
        return host == o.host && user == o.user && password == o.password;
    }
};

/// Uploads to file hosters (docs/hoster-upload.local.md §6.7), YAML `ed3k: hoster: upload:`,
/// IPC keys `ed3kHosterUpload*`. Used by builds with EMULE_HAVE_HOSTER_UPLOAD; kept by all.
struct Ed3kHosterUploadPrefs {
    static constexpr int kPartSizeMin = 10;     ///< MiB
    static constexpr int kPartSizeMax = 4096;   ///< MiB: a sealed hoster link covers at most 4 GiB
    /// WinRAR, stored, volumes of {part} bytes; a token holding {password} is dropped without one
    static constexpr const char* kDefaultArchiverCommand = "rar a -m0 -ep1 -idq -v{part}b -hp{password} {out}.rar {in}";
    bool enabled = false;          ///< ed3kHosterUploadEnabled: uploads allowed at all
    int partSize = 200;            ///< ed3kHosterUploadPartSize: MiB per volume, one size for every hoster
    int mode = 0;                  ///< ed3kHosterUploadMode: 0 plain archive, 1 sealed volumes
    int archiver = 0;              ///< ed3kHosterUploadArchiver: 0 built-in zip (libarchive), 1 external tool
    QString archiverCommand = QString::fromLatin1(kDefaultArchiverCommand);   ///< ed3kHosterUploadArchiverCommand
    QString password;              ///< ed3kHosterUploadPassword: archive password, public in PACKED records
    QStringList hosts;             ///< ed3kHosterUploadHosts: account domains, in order of preference
    int copies = 2;                ///< ed3kHosterUploadCopies: hosters per volume
    int maxParallel = 1;           ///< ed3kHosterUploadMaxParallel
    int maxRate = 0;               ///< ed3kHosterUploadMaxRate: KiB/s cap on top of the split; 0 = none (YAML only)
    int rateShare = 25;            ///< ed3kHosterUploadRateShare: % of the upload limit kept while all upload; idle line is borrowed
    int dayCapGB = 40;             ///< ed3kHosterUploadDayCap: GiB per day; 0 = no cap
    bool keepVolumes = true;       ///< ed3kHosterUploadKeepVolumes: volumes stay shared after upload
    bool reupload = true;          ///< ed3kHosterUploadReupload: dead own links uploaded again
    bool withdraw = true;          ///< ed3kHosterUploadWithdraw: links withdrawn when the file is unshared
    bool direct = false;           ///< ed3kHosterUploadDirect: lockerup skips the bound interface (VPN)
    bool plainHttp = true;         ///< ed3kHosterUploadPlainHttp: http:// upload servers a hoster names; off = https only (YAML only for now)
    bool autoUpload = false;       ///< ed3kHosterUploadAuto: automatic uploads
    bool autoChosen = true;        ///< ed3kHosterUploadAutoChosen: files marked "Keep on hosters"
    QStringList autoCategories;    ///< ed3kHosterUploadAutoCategories: files completing there are uploaded
    bool autoPopular = true;       ///< ed3kHosterUploadAutoPopular
    int autoMinRequests = 20;      ///< ed3kHosterUploadAutoMinRequests: within autoDays
    int autoDays = 7;              ///< ed3kHosterUploadAutoDays
    int autoMaxSources = 20;        ///< ed3kHosterUploadAutoMaxSources: complete sources at most
    int autoMinSizeMB = 50;        ///< ed3kHosterUploadAutoMinSize
    int autoMaxSizeGB = 20;        ///< ed3kHosterUploadAutoMaxSize
    int autoMinAgeHours = 6;      ///< ed3kHosterUploadAutoMinAge: shared at least this long
    QString autoExclude;           ///< ed3kHosterUploadAutoExclude: name wildcards by ';'
    int autoMaxJobs = 300;           ///< ed3kHosterUploadAutoMaxJobs: automatic jobs per day
    /// part size in bytes
    [[nodiscard]] quint64 partBytes() const { return quint64(std::clamp(partSize, kPartSizeMin, kPartSizeMax)) << 20; }
    bool operator==(const Ed3kHosterUploadPrefs&) const = default;
};

/// Links at file hosters (hoster.md), YAML `ed3k: hoster:`, IPC keys `ed3kHoster*`.
/// Hoster downloads are on by default (they need the ed3k node); vouched links are published by
/// default (the user's choice; hoster.md §4.1 holds them back by default).
struct Ed3kHosterPrefs {
    bool enabled = true;           ///< ed3kHosterEnabled: the user allowed downloads from hosters
    bool singleTransfer = false;   ///< ed3kHosterSingleTransfer: no Hoster tab, its items in Transfers
    QString java;                  ///< ed3kHosterJava: path of `java`; empty = find one
    bool autoJava = true;          ///< ed3kHosterAutoJava: download a runtime when none is found
    uint32 maxStreams = 8;         ///< ed3kHosterMaxStreams: hoster streams at once, 1..16 (JD runs 8)
    uint32 maxPerHoster = 0;       ///< ed3kHosterMaxPerHoster: downloads at once per hoster, 0 = off (only maxStreams; JD default)
    int downMaxRate = 0;           ///< ed3kHosterDownloadMaxRate: KiB/s cap of all hoster downloads on top of the split; 0 = none
    int downRateShare = 25;        ///< ed3kHosterDownloadRateShare: % of the download limit kept while all download; idle line is borrowed
    bool askPuzzles = true;        ///< ed3kHosterPuzzles: show image puzzles; off = skip them
    bool genericHttp = true;       ///< ed3kHosterGenericHttp: plain http(s) links no hoster plugin takes (#202)
    bool direct = false;           ///< ed3kHosterDirect: JD sidecar + lockerup skip the bound interface (VPN), like JD itself
    bool publishLinks = true;      ///< ed3kHosterPublishLinks: publish and hand out vouched links (§4.1)
    bool fromPeers = true;         ///< ed3kHosterFromPeers: use links that peers name
    bool findOnEd3k = true;        ///< ed3kHosterFindOnEd3k: look links and folder links up on ed3k (§4), again while unfinished
    bool checkSearchLinks = true;  ///< ed3kHosterCheckSearchLinks: a web row's links dialog checks its links
    bool extract = true;           ///< ed3kHosterExtract: unpack finished archives into incoming/<package>/
    bool shareFiles = true;        ///< ed3kHosterShareFiles: share landed files on eD2K/Kad (and ed3k)
    bool deleteArchives = false;   ///< ed3kHosterDeleteArchives: delete the archives (kept in Temp) after a good unpack
    bool keepWritesAtStop = false; ///< ed3kHosterKeepWritesAtStop: queued block writes land at shutdown (slower exit) instead of being dropped
    bool clipboard = false;        ///< ed3kHosterClipboard: the GUI watches the clipboard for hoster links
    bool linkGrabber = false;      ///< ed3kHosterLinkGrabber: links collect in the Link Grabber before downloading
    bool grabAll = false;          ///< ed3kHosterGrabAll: Click'n'Load, Add Links and DLC go there too (needs linkGrabber)
    /// YAML only: Add Links "Download to" of the Hoster tab, last given; links added without that
    /// dialog (paste, search rows, Click'n'Load, web) land there too. Empty: incoming
    QString addDir;
    QString grabberAddDir;         ///< YAML only: the same for the Link Grabber (its packages)
    int checkMaxParallel = 30;     ///< YAML only: those link checks at once
    int checkMaxPerHost = 5;       ///< YAML only: of them at one hoster (its domains count as one)
    int recheckHours = 72;         ///< YAML only: a published link is checked again after this; 0: never
    int hashSaveDelay = 60;        ///< YAML only: s before a rootless download's hash state is saved (restart: no rehash); 0: never
    int reportRecheckHours = 6;    ///< YAML only: 3 peers' dead-link reports check it at once, at most this often; 0: never
    int accountCheckHours = 3;     ///< YAML only: logins (traffic left) of hosters with active downloads checked again; 0: never
    int maxItems = 50000;          ///< YAML only: hoster items (one per link, finished ones too) at most; more links are refused
    int maxSharedLinkFiles = 20000; ///< YAML only: finished files whose hoster links are handed out at most; the rest wait for room. Next node start
    int writeBacklogMB = 64;       ///< YAML only: MiB waiting for one drive, all hoster downloads to it together, before they wait; 0: only the limit per file
    QString sharedPluginDir;       ///< YAML only: resolver plugins, updates, Java once for several instances; empty: per instance
    bool autoUpdate = true;        ///< ed3kHosterAutoUpdate: fetch newer resolver.zip from the update manifest
    int autoUpdateHours = 24;      ///< YAML only: manifest check interval
    QList<Ed3kHosterAccount> accounts; ///< ed3kHosterAccounts
    bool solversEnabled = true;    ///< ed3kHosterSolversEnabled: puzzles go to the solver services below first
#ifdef EMULE_LOCAL_OCR_DEFAULT_ON
    bool localOcr = true;          // .env EMULE_LOCAL_OCR_DEFAULT=1
#else
    bool localOcr = false;         ///< ed3kHosterLocalOcr: image puzzles to the local OCR before the user (EMULE_LOCAL_OCR builds)
#endif
    /// ed3kHosterSolvers: captcha solver services (2captcha.com, ...); user empty for key-only ones
    QList<Ed3kHosterAccount> solvers;
    /// ed3kHosterDebridEnabled: links of hosters without an own premium login go through the multi-hosters below
    bool debridEnabled = true;
    /// ed3kHosterDebrid: multi-hoster logins (real-debrid.com, ...); user empty when the password is an API key
    QList<Ed3kHosterAccount> debrid;
    // hoster proxy (proxy.md §10.1), YAML `ed3k: hoster: proxy:`
    quint64 proxyCache = 50ULL << 30;      ///< ed3kHosterProxyCache: blob store cap in bytes; 0 = no cache
    bool proxyCacheSeed = true;            ///< ed3kHosterProxyCacheSeed: whole blobs seeded under their root (proxy.md §10.1: initial on)
    static constexpr quint64 kProxyPriceMin = 3'000'000;   ///< proxy downloads: at least 3 credits per MiB, both sides
    quint64 proxyFloor = kProxyPriceMin;   ///< ed3kHosterProxyFloor: µ credits per MiB
    quint64 proxyMaxSize = 8ULL << 30;     ///< ed3kHosterProxyMaxSize: non-resumable links up to this size (proxy.md §2: initial 8 GiB); 0 = no limit
    QString proxyDeny;                     ///< ed3kHosterProxyDeny: names and links never fetched for others, wildcards by ';'
    QString proxyCacheDir;                 ///< ed3kHosterProxyCacheDir: empty = hosterProxyTempDir()
    int proxyPartialDays = 3;              ///< YAML only (proxy: partialDays): partial unpinned blobs nobody asked for this long go; 0 = keep to the cap
    // proxy download (through others' proxies), YAML `ed3k: hoster: proxyBuy:`
    int proxyBuy = 1;                      ///< ed3kHosterProxyBuy: 0 off, 1 per download by hand, 2 by itself without premium
    quint64 proxyBuyMaxPrice = kProxyPriceMin;  ///< ed3kHosterProxyBuyMaxPrice: highest bid, µ credits per MiB
    quint64 proxyBuyRootlessCap = 8ULL << 30;   ///< ed3kHosterProxyBuyRootlessCap: bytes from a single proxy with nothing to compare with; 0 = no cap
    quint64 proxyBuyDayCap = 0;            ///< ed3kHosterProxyBuyDayCap: YAML/IPC only: µ credits per local day; 0 = no cap
    bool proxyBuySamples = true;           ///< ed3kHosterProxyBuySamples: pieces compared between proxies (proxy.md §7)
    Ed3kHosterUploadPrefs upload;          ///< uploads to hosters (docs/hoster-upload.local.md §6)
    bool operator==(const Ed3kHosterPrefs&) const = default;
};

// Bandwidth defaults (KiB/s) for a fresh install; also the first start wizard's
// "recommended defaults". Download unlimited, upload under half a 10 Mbit uplink.
inline constexpr uint32 kDefaultMaxUpload = 500;
inline constexpr uint32 kDefaultMaxDownload = 0;           // 0 = unlimited
inline constexpr uint32 kDefaultMaxGraphUploadRate = 1250;    // 10 Mbit/s
inline constexpr uint32 kDefaultMaxGraphDownloadRate = 12500; // 100 Mbit/s

class Preferences {
public:
    Preferences();
    ~Preferences();

    Preferences(const Preferences&) = delete;
    Preferences& operator=(const Preferences&) = delete;

    // -- Persistence ----------------------------------------------------------

    /// Load preferences from YAML file.  Returns true on success or first run
    /// (missing file).  Returns false on parse error (defaults are applied).
    bool load(const QString& filePath);

    /// Save preferences to the file specified in load().
    bool save() const;
    /// save() on the BackgroundFileWriter: for periodic saves on the main thread (#169).
    /// A later save() or load() supersedes / waits for it.
    void saveInBackground() const;

    /// The file given to load(); empty before.
    [[nodiscard]] QString filePath() const;

    /// load() that never writes the file: for comparing it with live values.
    /// Keys the file left unset and load() picked at random are in autoPickedKeys().
    bool peek(const QString& filePath);
    [[nodiscard]] QStringList autoPickedKeys() const { return m_autoPicked; }

    /// Save preferences to a specific file.
    bool saveTo(const QString& filePath) const;

    /// Reset all settings to their defaults.
    void setDefaults();

    // -- General --------------------------------------------------------------

    [[nodiscard]] QString nick() const;
    void setNick(const QString& val);

    /// Our default nick (website URL).
    [[nodiscard]] static QString defaultNick();

    /// True for an MFC default nick (any emule-project homepage URL, see
    /// CPreferences::IsDefaultNick); such nicks are replaced by defaultNick().
    [[nodiscard]] static bool isMfcDefaultNick(const QString& nick);

    [[nodiscard]] std::array<uint8, 16> userHash() const;
    void setUserHash(const std::array<uint8, 16>& val);

    [[nodiscard]] bool autoConnect() const;
    void setAutoConnect(bool val);

    [[nodiscard]] bool reconnect() const;
    void setReconnect(bool val);

    [[nodiscard]] bool filterLANIPs() const;
    void setFilterLANIPs(bool val);

    [[nodiscard]] bool skipFirewalledChecksInLanMode() const;
    void setSkipFirewalledChecksInLanMode(bool val);

    // -- Server connection ----------------------------------------------------

    [[nodiscard]] bool safeServerConnect() const;
    void setSafeServerConnect(bool val);
    /// LowID<->LowID rendezvous through servers and Kad buddies (net/natt).
    [[nodiscard]] bool natTraversal() const;
    void setNatTraversal(bool val);
    /// Foreign NAT callback may use a source's server that is not in our list.
    [[nodiscard]] bool natDialUnlistedServers() const;
    void setNatDialUnlistedServers(bool val);

    [[nodiscard]] bool autoConnectStaticOnly() const;
    void setAutoConnectStaticOnly(bool val);

    [[nodiscard]] bool useServerPriorities() const;
    void setUseServerPriorities(bool val);

    [[nodiscard]] bool addServersFromServer() const;
    void setAddServersFromServer(bool val);

    [[nodiscard]] bool useUserSortedServerList() const;
    void setUseUserSortedServerList(bool val);

    [[nodiscard]] uint32 serverKeepAliveTimeout() const;
    void setServerKeepAliveTimeout(uint32 val);

    // -- Network --------------------------------------------------------------

    [[nodiscard]] uint16 port() const;
    void setPort(uint16 val);

    [[nodiscard]] uint16 udpPort() const;
    void setUdpPort(uint16 val);

    /// Pick new listen ports at every core start, inside [randomPortMin, randomPortMax]:
    /// TCP, UDP unless it is off, and the BitTorrent port when BitTorrent is on.
    [[nodiscard]] bool randomizePortsAtStart() const;
    void setRandomizePortsAtStart(bool val);
    [[nodiscard]] uint16 randomPortMin() const;
    void setRandomPortMin(uint16 val);
    [[nodiscard]] uint16 randomPortMax() const;
    void setRandomPortMax(uint16 val);
    static constexpr uint16 kRandomPortFloor = 1024;

    /// Connection checker (#115, not MFC): hold eD2K, BitTorrent and Usenet while the
    /// internet is down. Kad's offline detection decides; connectionCheckerUrl, if set,
    /// confirms it and is the only check while Kad is off.
    [[nodiscard]] bool connectionChecker() const;
    void setConnectionChecker(bool val);
    [[nodiscard]] QString connectionCheckerUrl() const;
    void setConnectionCheckerUrl(const QString& val);
    /// New shared files are gathered this long before the next OFFERFILES, 0 = off.
    /// YAML only (server.offerBatchSecs), no GUI.
    [[nodiscard]] uint32 serverOfferBatchSecs() const;

    /// Seconds between URL checks. YAML only (network.connectionCheckInterval), no GUI.
    [[nodiscard]] uint32 connectionCheckInterval() const;
    void setConnectionCheckInterval(uint32 val);
    static constexpr uint32 kConnectionCheckIntervalMin = 10;
    static constexpr uint32 kConnectionCheckIntervalMax = 3600;

    [[nodiscard]] uint16 serverUDPPort() const;
    void setServerUDPPort(uint16 val);

    [[nodiscard]] uint16 maxConnections() const;
    void setMaxConnections(uint16 val);

    [[nodiscard]] uint16 maxHalfConnections() const;
    void setMaxHalfConnections(uint16 val);
    /// Kad: how many firewalled nodes we serve as buddy while open (1-128, 0 = auto).
    /// MFC serves one.
    static constexpr uint16 kMaxServedBuddiesLimit = 128;
    [[nodiscard]] uint16 maxServedBuddies() const;
    void setMaxServedBuddies(uint16 val);
    /// The auto value, tiered by upload capacity (maxGraphUploadRate, not the upload limit).
    [[nodiscard]] static uint16 autoServedBuddies(uint32 uploadCapacityKiB);
    /// The limit in effect: maxServedBuddies() or its auto value, capped at a tenth of
    /// maxConnections() (min 1), as each served buddy holds a connection.
    [[nodiscard]] uint16 servedBuddyLimit() const;
    /// YAML only: minutes between our keep-alive pings to our Kad buddy (#388). MFC: 10. 4 stays
    /// under a 5-min idle TCP timeout of a NAT or VPN gateway and above the 3 min between two
    /// pings a receiver answers.
    static constexpr uint16 kDefaultBuddyPingMinutes = 4;
    static constexpr uint16 kMaxBuddyPingMinutes = 10;
    [[nodiscard]] uint16 buddyPingMinutes() const;
    void setBuddyPingMinutes(uint16 val);

    /// One IPv4 or IPv6 literal every P2P socket binds to; empty = any. See BindAddress.h.
    [[nodiscard]] QString bindAddress() const;
    void setBindAddress(const QString& val);

    /// Pin the public IPv6 we advertise, instead of auto-selecting a stable address.
    /// Must be a global-unicast IPv6 literal assigned to a local interface; anything
    /// else is reported and ignored. Not used while bindAddress is set (see BindAddress.h).
    [[nodiscard]] QString publicIPv6Override() const;
    void setPublicIPv6Override(const QString& val);

    // Distinct peers that must independently report the same public IPv6, within the
    // window, before we adopt it (only when no server has observed our egress). YAML-only.
    [[nodiscard]] uint32 ipv6PublicPeerConfirmThreshold() const;
    void setIpv6PublicPeerConfirmThreshold(uint32 val);
    [[nodiscard]] uint32 ipv6PublicPeerConfirmWindowSecs() const;
    void setIpv6PublicPeerConfirmWindowSecs(uint32 val);

    // Distinct ED2K servers that must independently reflect the same IPv4 back to us, within
    // the window, before we adopt it (only when neither Kad nor a session knows it). YAML-only.
    [[nodiscard]] uint32 ipv4PublicServerConfirmThreshold() const;
    void setIpv4PublicServerConfirmThreshold(uint32 val);
    [[nodiscard]] uint32 ipv4PublicServerConfirmWindowSecs() const;
    void setIpv4PublicServerConfirmWindowSecs(uint32 val);

    /// Give IPv6 peers their own share of the upload slots: when clients of both
    /// families are waiting, each freed slot alternates between them instead of going
    /// to the highest score outright. Off restores plain score ordering.
    [[nodiscard]] bool separateIPv6Queue() const;
    void setSeparateIPv6Queue(bool val);

    /// Send outgoing IPv6 from the rotating RFC 4941 temporary address (the OS choice)
    /// and advertise that one. Off (default): pin the stable address as the source of
    /// every IPv6 connection and datagram, so peers reach the address we advertise.
    [[nodiscard]] bool ipv6UsePrivacyAddress() const;
    void setIpv6UsePrivacyAddress(bool val);

    /// Treat our public IPv6 as reachable inbound without proof, so it is advertised to
    /// peers on servers that don't probe. Config file only, default off. A server probe
    /// that finds it closed still suppresses advertising.
    [[nodiscard]] bool ipv6AssumeReachable() const;
    void setIpv6AssumeReachable(bool val);

    /// Resolve a server hostname AAAA-first instead of A-first. Off by default: reaching
    /// a server over IPv6 without a routable IPv4 yields a LowID unconditionally, so
    /// preferring AAAA on a dual-stack server would cost a HighID for nothing. The other
    /// family is tried whenever the first returns no records. YAML-only.
    [[nodiscard]] bool serverPreferIPv6() const;
    void setServerPreferIPv6(bool val);

    // -- Bandwidth ------------------------------------------------------------

    /// Raw upload limit in KB/s. 0 means "no limit" — that is what the YAML store,
    /// the IPC prefs map and both GUI limit controls read and write.
    [[nodiscard]] uint32 maxUpload() const;
    void setMaxUpload(uint32 val);

    /// Upload limit in KB/s using MFC's sentinel: UNLIMITED when no limit is set.
    /// MFC normalises 0 to UNLIMITED inside SetMaxUpload (srchybrid/Preferences.cpp:2610),
    /// so every bandwidth path ported from MFC compares against UNLIMITED. Those paths
    /// must read this, not maxUpload() — with the raw 0 they silently degrade to a
    /// zero-byte budget (throttler) or a zero slot cap (upload queue).
    [[nodiscard]] uint32 maxUploadLimit() const;

    /// KB/s the upload may use: the limit, without one the line capacity, UNLIMITED when
    /// that is unknown too (0, or the shipped default nobody entered). What the sending side works with; maxUploadLimit() is for
    /// rules about the user's own limit (UL:DL ratio, display).
    [[nodiscard]] uint32 uploadLineKB() const;

    /// Download capacity in KB/s for sharing an unlimited line between engines, 0 = unknown.
    /// The shipped default counts as unknown: nobody entered it, and it would slow a
    /// faster line.
    [[nodiscard]] uint32 downloadSplitCapacity() const;

    [[nodiscard]] uint32 maxDownload() const;
    void setMaxDownload(uint32 val);

    /// Alternative speed ("turtle", KB/s, 0 = no limit): while on, maxUpload() /
    /// maxDownload() return these over the scheduler and the stored pair. Saved.
    [[nodiscard]] bool altSpeed() const;
    void setAltSpeed(bool on);
    [[nodiscard]] uint32 altSpeedUp() const;
    void setAltSpeedUp(uint32 kb);
    [[nodiscard]] uint32 altSpeedDown() const;
    void setAltSpeedDown(uint32 kb);

    /// Whether maxUpload() / maxDownload() hold this network too (eD2K + ed3k always).
    /// Off: only its own limits (usenetMaxDownloadKb, btMax*Kb, the hoster ones) do.
    [[nodiscard]] bool globalLimitUsenet() const;
    void setGlobalLimitUsenet(bool on);
    [[nodiscard]] bool globalLimitBt() const;
    void setGlobalLimitBt(bool on);
    [[nodiscard]] bool globalLimitHoster() const;
    void setGlobalLimitHoster(bool on);

    /// Limits a running schedule puts over the stored ones (MFC CScheduler).
    /// Getters such as maxUpload() return the scheduled value while one is set;
    /// setters, save() and toIpcMap() use the stored value, so a schedule never
    /// leaks into the user's settings. Runtime only.
    struct ScheduledLimits {
        std::optional<uint32> maxUpload;
        std::optional<uint32> maxDownload;
        std::optional<uint16> maxConnections;
        std::optional<uint16> maxSourcesPerFile;
        std::optional<uint16> maxConsPerFive;
        std::optional<uint32> usenetMaxDownloadKb;   // KB/s, 0 = no cap
        std::optional<uint32> btMaxDownloadKb;
        std::optional<uint32> btMaxUploadKb;
    };
    [[nodiscard]] ScheduledLimits scheduledLimits() const;
    void setScheduledLimits(const ScheduledLimits& limits);

    /// Stored limits, without the scheduler layer
    [[nodiscard]] uint32 configuredMaxUpload() const;
    [[nodiscard]] uint32 configuredMaxDownload() const;
    [[nodiscard]] uint16 configuredMaxConnections() const;
    [[nodiscard]] uint16 configuredMaxSourcesPerFile() const;
    [[nodiscard]] uint16 configuredMaxConsPerFive() const;

    [[nodiscard]] uint32 minUpload() const;
    void setMinUpload(uint32 val);

    [[nodiscard]] uint32 maxGraphUploadRate() const;
    void setMaxGraphUploadRate(uint32 val);

    [[nodiscard]] uint32 maxGraphDownloadRate() const;
    void setMaxGraphDownloadRate(uint32 val);

    // -- Encryption -----------------------------------------------------------

    [[nodiscard]] bool cryptLayerSupported() const;
    void setCryptLayerSupported(bool val);

    [[nodiscard]] bool cryptLayerRequested() const;
    void setCryptLayerRequested(bool val);

    [[nodiscard]] bool cryptLayerRequired() const;
    void setCryptLayerRequired(bool val);

    // Hidden option (MFC CryptLayerRequiredStrict, .ini-only, default false): when set, even
    // unencrypted server LowID/firewall-test callbacks are rejected while require-encryption is on.
    [[nodiscard]] bool cryptLayerRequiredStrict() const;
    /// NAT-T: never send a plain 0xB2 frame (QUIC NAT-T); no plain fallback when the
    /// peer cannot decrypt.
    [[nodiscard]] bool natTraversalStrictObfuscation() const;
    void setNatTraversalStrictObfuscation(bool val);
    void setCryptLayerRequiredStrict(bool val);

    /// Most random bytes after an obfuscated client TCP handshake (MFC cap 254)
    static constexpr uint8 kMaxCryptTCPPadding = 254;
    [[nodiscard]] uint8 cryptTCPPaddingLength() const;
    void setCryptTCPPaddingLength(uint8 val);

    // -- Proxy ----------------------------------------------------------------

    [[nodiscard]] int proxyType() const;
    void setProxyType(int val);

    [[nodiscard]] QString proxyHost() const;
    void setProxyHost(const QString& val);

    [[nodiscard]] uint16 proxyPort() const;
    void setProxyPort(uint16 val);

    [[nodiscard]] bool proxyEnablePassword() const;
    void setProxyEnablePassword(bool val);

    [[nodiscard]] QString proxyUser() const;
    void setProxyUser(const QString& val);

    [[nodiscard]] QString proxyPassword() const;
    void setProxyPassword(const QString& val);

    /// DoH endpoint for country-flag lookups while a proxy is set (DohResolver.h);
    /// "" = off: no flags for names then. An invalid URL falls back to the default.
    [[nodiscard]] QString proxyDohUrl() const;
    void setProxyDohUrl(const QString& val);
    /// User-added DoH endpoints offered beside the built-in ones (valid, unique, no built-ins).
    [[nodiscard]] QStringList proxyDohUrls() const;
    void setProxyDohUrls(const QStringList& val);
    [[nodiscard]] static QStringList cleanDohUrls(const QStringList& urls);

    // -- Directories ----------------------------------------------------------

    [[nodiscard]] QString incomingDir() const;
    void setIncomingDir(const QString& val);

    [[nodiscard]] QStringList tempDirs() const;
    void setTempDirs(const QStringList& val);

    [[nodiscard]] QString configDir() const;
    void setConfigDir(const QString& val);
    /// Stored path -> absolute: relative ones hang off @p root, ones under
    /// @p oldRoot (the folder before a move) are rebased onto @p root.
    [[nodiscard]] static QString fromPortablePath(const QString& path, const QString& root,
                                                  const QString& oldRoot);
    /// Absolute path -> stored: relative when under @p root.
    [[nodiscard]] static QString toPortablePath(const QString& path, const QString& root);

    [[nodiscard]] QString fileCommentsFilePath() const;
    void setFileCommentsFilePath(const QString& val);

    [[nodiscard]] QStringList sharedDirs() const;
    /// The plain list, as is. A user's change goes through editSharedDirs().
    void setSharedDirs(const QStringList& val);
    /// Shared folders whose new subfolders are shared too ("Share with Subdirectories")
    [[nodiscard]] QStringList sharedDirsRecursive() const;
    void setSharedDirsRecursive(const QStringList& val);
    /// The list with its recursive folders and what was unshared below them, as one
    [[nodiscard]] SharedDirSet sharedDirSet() const;
    void setSharedDirSet(const SharedDirSet& val);
    void editSharedDirs(const SharedDirsEdit& edit);

    /// May this directory be shared at all? Port of MFC CPreferences::IsShareableDirectory
    /// (srchybrid/Preferences.cpp:2578): the config directory and the temp directories
    /// are eMule's own working storage, and the incoming directory is shared
    /// unconditionally elsewhere, so none of them may be picked as a shared dir.
    /// A category's incoming directory is shared unconditionally too, so it is
    /// rejected here for the same reason the global one is.
    [[nodiscard]] bool isShareableDirectory(const QString& dir) const;

    // -- Download categories --------------------------------------------------
    //
    // MFC's catArr (srchybrid/Preferences.h:1424), kept in preferences.yml
    // instead of its own Category.ini. Index 0 is the implicit "All" category
    // and always exists; downloads store their category as that index, so the
    // list order is part of the on-disk format — see DownloadCategory.h.

    [[nodiscard]] QList<DownloadCategory> categories() const;

    /// Replaces the whole list. Sanitised first: index 0 is forced to exist
    /// with an empty path, unusable paths fall back to the global incoming
    /// dir, and the list is capped at kMaxCategories.
    void setCategories(const QList<DownloadCategory>& val);

    /// Never zero — index 0 always exists. MFC's GetCatCount().
    [[nodiscard]] int categoryCount() const;

    /// One category by index, or a default-constructed one when the index is
    /// out of range. MFC's GetCategory() returns NULL there and most of its
    /// call sites dereference it unchecked (srchybrid/PartFile.cpp:2840 among
    /// them); returning a value makes that class of crash unrepresentable.
    [[nodiscard]] DownloadCategory category(int index) const;

    /// Where a download in this category belongs once it completes, and a
    /// directory that is always shared while it is set.
    ///
    /// **The single resolution point for the whole core.** Port of MFC's
    /// inline decision at srchybrid/PartFile.cpp:2840-2843: the category's own
    /// path when it is set and exists, otherwise the global incoming dir. The
    /// existence test is not redundant with the load-time validation — the
    /// user can delete or unmount the folder while eMule runs, and a download
    /// that completes then must still land somewhere.
    [[nodiscard]] QString incomingDirForCategory(int index) const;

    /// Where a finished Usenet release of category @p index lands: the category's
    /// own folder, else usenetDownloadDir(), else the incoming dir. Same existence
    /// fallback as incomingDirForCategory().
    [[nodiscard]] QString usenetDirForCategory(int index) const;

    /// Logs an error when @p name is delivered to @p usedDir because the folder of its
    /// category @p index is gone. Nothing for a category without a folder of its own.
    void logCategoryFallback(int index, const QString& usedDir, const QString& name) const;

    /// Every distinct directory a completed download can land in: the global
    /// incoming dir, usenetDownloadDir() and every category that overrides it. The shared-file
    /// scan roots, in other words (MFC: srchybrid/SharedFileList.cpp:577-580).
    [[nodiscard]] QStringList allIncomingDirs() const;

    /// The category's colour, or an invalid QColor-equivalent sentinel when it
    /// is kCategoryColorAuto. MFC's GetCatColor(), minus the GetSysColor()
    /// fallback — picking the default text colour is the GUI's job here.
    [[nodiscard]] quint32 categoryColor(int index) const;

    // -- UPnP -----------------------------------------------------------------

    [[nodiscard]] bool enableUPnP() const;
    void setEnableUPnP(bool val);

    [[nodiscard]] bool closeUPnPOnExit() const;
    void setCloseUPnPOnExit(bool val);

    /// Enabled port-mapping protocols, as a bitmask: 1 = PCP, 2 = NAT-PMP,
    /// 4 = UPnP. One mask rather than three booleans keeps the IPC and GUI
    /// plumbing to a single key.
    [[nodiscard]] uint32 portMapProtocols() const;
    void setPortMapProtocols(uint32 val);

    /// Lease length requested from the router, in seconds. Routers routinely
    /// grant less; the granted value is what gets renewed.
    [[nodiscard]] uint32 portMapLeaseSecs() const;
    void setPortMapLeaseSecs(uint32 val);

    /// Also open IPv6 firewall pinholes. On a CGNAT line this is the only path
    /// to real inbound reachability, so it defaults on.
    [[nodiscard]] bool portMapIPv6() const;
    void setPortMapIPv6(bool val);

    /// Learned state, not a user knob: the protocol that won the race last run,
    /// tried first on the next start. Values match PortMapMethod.
    [[nodiscard]] int portMapMethod() const;
    void setPortMapMethod(int val);

    /// Learned state, not a user knob: a per-install random secret (hex) that
    /// PCP mapping nonces are derived from. It has to survive restarts, because
    /// the nonce is what owns a mapping — coming back with a fresh one leaves
    /// the router refusing to renew or delete mappings we still hold.
    [[nodiscard]] QString portMapSecret() const;
    void setPortMapSecret(const QString& val);

    // -- Logging --------------------------------------------------------------

    /// Write emulecored.log, emulecored_Verbose.log, emulecored_Kad.log and the Usenet,
    /// Ed3k and Ed3kKad files in the config directory. One switch per process: the daemon and the GUI keep
    /// separate files, so a line's origin is never in doubt. @see logToDiskGui
    [[nodiscard]] bool logToDiskCore() const;
    void setLogToDiskCore(bool val);

    /// Write emuleqt.log, emuleqt_Verbose.log, emuleqt_Kad.log and the Usenet, Ed3k and
    /// Ed3kKad files in the config directory (Kad, Usenet, ed3k files stay empty — they run
    /// in the daemon).
    /// Set by the GUI but persisted by the daemon, which owns preferences.yml.
    [[nodiscard]] bool logToDiskGui() const;
    void setLogToDiskGui(bool val);

    [[nodiscard]] uint32 maxLogFileSize() const;
    void setMaxLogFileSize(uint32 val);

    [[nodiscard]] bool verbose() const;
    void setVerbose(bool val);

    [[nodiscard]] bool logPublicIP() const;
    void setLogPublicIP(bool val);

    /// Fake-file header warnings for shared files too; off = downloads only.
    [[nodiscard]] bool logFakeCheckShared() const;
    void setLogFakeCheckShared(bool val);

    [[nodiscard]] bool kadVerboseLog() const;
    void setKadVerboseLog(bool val);

    [[nodiscard]] bool serverVerboseLog() const;
    void setServerVerboseLog(bool val);

    /// Debug lines of BitTorrent, hoster and ed3k: own Verbose tabs, independent of verbose()
    [[nodiscard]] bool btVerboseLog() const;
    void setBtVerboseLog(bool val);
    /// with btVerboseLog: peer connect failures and disconnects (libtorrent connect/peer alerts)
    [[nodiscard]] bool btPeerConnectLog() const;
    void setBtPeerConnectLog(bool val);
    /// Usenet debug lines (Usenet tab, _Usenet file)
    [[nodiscard]] bool usenetVerboseLog() const;
    void setUsenetVerboseLog(bool val);
    /// Hashing and duplicate lines of the shared files (emule.sharedv, Verbose tab)
    [[nodiscard]] bool sharedFilesVerboseLog() const;
    void setSharedFilesVerboseLog(bool val);
    /// Upload SpeedSense host collection, route trace and pings (emule.uss, Verbose tab)
    [[nodiscard]] bool ussVerboseLog() const;
    void setUssVerboseLog(bool val);
    [[nodiscard]] bool hosterVerboseLog() const;
    void setHosterVerboseLog(bool val);
    [[nodiscard]] bool ed3kVerboseLog() const;
    void setEd3kVerboseLog(bool val);

    [[nodiscard]] uint32 maxLogLines() const;
    void setMaxLogLines(uint32 val);

    /// YAML only (logging.stallSleepGapSecs): a stall-watchdog tick this late means the system slept
    [[nodiscard]] uint32 stallSleepGapSecs() const;


    [[nodiscard]] bool logSourceExchange() const;
    /// MFC getters: the option counts only with verbose logging on.
    [[nodiscard]] bool wantsSourceExchangeLog() const { return verbose() && logSourceExchange(); }
    [[nodiscard]] bool wantsFileSavingLog() const { return verbose() && logFileSaving(); }
    [[nodiscard]] bool wantsA4AFLog() const { return verbose() && logA4AF(); }
    [[nodiscard]] bool wantsRatingDescLog() const { return verbose() && logRatingDescReceived(); }
    void setLogSourceExchange(bool val);

    [[nodiscard]] bool logBannedClients() const;
    void setLogBannedClients(bool val);

    [[nodiscard]] bool logRatingDescReceived() const;
    void setLogRatingDescReceived(bool val);

    [[nodiscard]] bool logSecureIdent() const;
    void setLogSecureIdent(bool val);

    [[nodiscard]] bool logFilteredIPs() const;
    void setLogFilteredIPs(bool val);

    [[nodiscard]] bool logFileSaving() const;
    void setLogFileSaving(bool val);

    [[nodiscard]] bool logA4AF() const;
    void setLogA4AF(bool val);

    [[nodiscard]] bool logUlDlEvents() const;
    void setLogUlDlEvents(bool val);

    [[nodiscard]] bool logRawSocketPackets() const;
    void setLogRawSocketPackets(bool val);

    /// What holds the core's RAM, in the verbose log every 10 min (MemoryLog). Default off.
    [[nodiscard]] bool logMemoryUsage() const;
    [[nodiscard]] bool wantsMemoryLog() const { return verbose() && logMemoryUsage(); }
    void setLogMemoryUsage(bool val);

    [[nodiscard]] bool logWebServer() const;
    void setLogWebServer(bool val);

    [[nodiscard]] bool enableIpcLog() const;
    void setEnableIpcLog(bool val);
    [[nodiscard]] bool showUsenetLog() const;
    void setShowUsenetLog(bool val);

    [[nodiscard]] bool startCoreWithConsole() const;
    void setStartCoreWithConsole(bool val);

    // -- Files ----------------------------------------------------------------

    [[nodiscard]] uint16 maxSourcesPerFile() const;
    void setMaxSourcesPerFile(uint16 val);

    [[nodiscard]] bool useICH() const;
    void setUseICH(bool val);

    [[nodiscard]] bool autoSharedFilesPriority() const;
    void setAutoSharedFilesPriority(bool val);

    [[nodiscard]] bool transferFullChunks() const;
    void setTransferFullChunks(bool val);

    [[nodiscard]] bool previewPrio() const;
    void setPreviewPrio(bool val);

    /// Preview of an unfinished eD2K/ed3k download: a player's seek fetches the parts
    /// there first and waits for them instead of reading zeros (WebServer preview route).
    [[nodiscard]] bool downloadSeeking() const;
    void setDownloadSeeking(bool val);

    /// With downloadSeeking: while nobody sends, a player passes the missing parts
    /// instead of waiting in them (WebServer::passHoles).
    [[nodiscard]] bool previewSkipsGaps() const;
    void setPreviewSkipsGaps(bool val);

    [[nodiscard]] bool startNextPausedFile() const;
    void setStartNextPausedFile(bool val);

    [[nodiscard]] bool startNextPausedFileSameCat() const;
    void setStartNextPausedFileSameCat(bool val);

    [[nodiscard]] bool startNextPausedFileOnlySameCat() const;
    void setStartNextPausedFileOnlySameCat(bool val);

    [[nodiscard]] bool rememberDownloadedFiles() const;
    void setRememberDownloadedFiles(bool val);

    [[nodiscard]] bool rememberCancelledFiles() const;
    void setRememberCancelledFiles(bool val);

    /// Rename a download once to the name most of its sources use. Off by default.
    [[nodiscard]] bool autoRenameToMajorityName() const;
    void setAutoRenameToMajorityName(bool val);

    /// Pick up files added to shared folders via the OS file watcher. On by default.
    [[nodiscard]] bool watchSharedDirs() const;
    void setWatchSharedDirs(bool val);
    /// Minutes between listings of shared folders the OS cannot watch (network
    /// shares); 0 = never. Default 5.
    [[nodiscard]] int sharedDirsPollMinutes() const;
    void setSharedDirsPollMinutes(int val);
    static constexpr int kSharedDirsPollMinutesMax = 1440;

    /// Share the subfolders of every incoming dir and of the BT download dir too
    /// (torrent, Usenet and hoster folders). On by default; MFC shares incoming flat.

    /// Keep a record of the files (and their names) seen in search results.
    [[nodiscard]] bool seenFileIndex() const;
    void setSeenFileIndex(bool val);

    /// Tried in order on an encrypted archive after the download's own password
    /// (Usenet, hoster). Blanks and repeats are dropped.
    [[nodiscard]] QStringList archivePasswords() const;
    void setArchivePasswords(const QStringList& val);

    /// Names never shared or hashed in shared/incoming dirs. Lower case, no repeats.
    /// ".dctmp" = extension, "synoindex_media_info" = name ending, "@eadir/" = folder
    /// (and all below it).
    [[nodiscard]] QStringList skippedShareExtensions() const;
    void setSkippedShareExtensions(const QStringList& val);
    /// Default list: unfinished downloads of other apps, sync placeholders, NAS/cache folders.
    [[nodiscard]] static QStringList defaultSkippedShareExtensions();
    /// Folder entries of the default list (added once to lists saved before them).
    [[nodiscard]] static QStringList defaultSkippedShareFolders();
    /// Keys and password stores of the default list (added once, like the folders).
    [[nodiscard]] static QStringList defaultSkippedSecrets();
    /// Trims, lowers; folder entries end in '/'; drops blanks and repeats.
    [[nodiscard]] static QStringList normalizedExtensions(const QStringList& val);
    /// Whether @p fileName ends in one of the file entries of @p exts.
    [[nodiscard]] static bool hasSkippedExtension(const QString& fileName, const QStringList& exts);
    /// Whether @p dirName is one of the folder entries of @p exts.
    [[nodiscard]] static bool isSkippedFolder(QStringView dirName, const QStringList& exts);
    /// Whether any folder of @p dirPath is one of the folder entries of @p exts.
    [[nodiscard]] static bool inSkippedFolder(const QString& dirPath, const QStringList& exts);

    /// Archives that come out of an archive are unpacked too (a few levels deep).
    [[nodiscard]] bool archiveRecursiveExtract() const;
    void setArchiveRecursiveExtract(bool val);

    // -- Transfer -------------------------------------------------------------

    [[nodiscard]] uint32 fileBufferSize() const;
    void setFileBufferSize(uint32 val);

    [[nodiscard]] uint32 fileBufferTimeLimit() const;
    void setFileBufferTimeLimit(uint32 val);

    // -- Extended (PPgTweaks) -------------------------------------------------

    [[nodiscard]] bool useCreditSystem() const;
    void setUseCreditSystem(bool val);

    /// Ban a peer that asks again for a part it already got from us twice in full within 12 h.
    /// YAML only (transfer.banRepeatChunkRequests), no GUI.
    [[nodiscard]] bool banRepeatChunkRequests() const;
    void setBanRepeatChunkRequests(bool val);

    [[nodiscard]] bool a4afSaveCpu() const;
    void setA4afSaveCpu(bool val);

    [[nodiscard]] bool autoArchivePreviewStart() const;
    void setAutoArchivePreviewStart(bool val);

    [[nodiscard]] QString ed2kHostname() const;
    void setEd2kHostname(const QString& val);

    /// Append our public IPv6 as an `s6=` source hint in generated eD2K links.
    /// Gated additionally by AppContext::shouldAdvertisePublicIPv6().
    [[nodiscard]] bool ed2kLinkAdvertiseIPv6() const;
    void setEd2kLinkAdvertiseIPv6(bool val);

    [[nodiscard]] bool showExtControls() const;
    void setShowExtControls(bool val);

    [[nodiscard]] int commitFiles() const;
    void setCommitFiles(int val);

    /// Share of the time hashing may keep a disk busy, in percent; 100 = no limit.
    [[nodiscard]] int hashingDiskLoad() const;
    void setHashingDiskLoad(int val);

    [[nodiscard]] int extractMetaData() const;
    void setExtractMetaData(int val);

    [[nodiscard]] uint32 queueSize() const;
    void setQueueSize(uint32 val);

    /// Target rate per upload slot in KiB/s; 0 = automatic (grows with the slot count).
    /// User range for core and YAML. MFC has no such pref (auto max 25 KiB/s).
    /// Max is no policy, only the overflow guard: rate * 1024 * 3 fits in uint32.
    static constexpr uint32 kMinUploadSlotTargetRate = 12;
    static constexpr uint32 kMaxUploadSlotTargetRate = 1'000'000;
    /// Options slider max; above it only via preferences.yml. A line of 500 Mbit/s
    /// (kFastUploadLineKB, limit or capacity when unlimited) gets the Fast max.
    static constexpr uint32 kMaxUploadSlotTargetRateGui = 384;
    static constexpr uint32 kMaxUploadSlotTargetRateGuiFast = 1024;
    static constexpr uint32 kFastUploadLineKB = (500'000'000 / 8 + 1023) / 1024;
    static_assert(uint64{kMaxUploadSlotTargetRate} * 1024 * 3 <= UINT32_MAX);
    [[nodiscard]] uint32 uploadSlotTargetRate() const;
    void setUploadSlotTargetRate(uint32 val);

    /// PowerShare (transfer/PowerShare.h): requesters of chosen files go first. The mode
    /// is a PowerShareMode and applies to files without one of their own.
    [[nodiscard]] uint32 powerShareMode() const;
    void setPowerShareMode(uint32 val);
    [[nodiscard]] uint32 powerShareOnSources() const;
    void setPowerShareOnSources(uint32 val);
    [[nodiscard]] uint32 powerShareOffSources() const;
    void setPowerShareOffSources(uint32 val);
    [[nodiscard]] uint32 powerShareStopCopies() const;
    void setPowerShareStopCopies(uint32 val);
    /// Comma separated; not empty: automatic only for files with one of them in the name.
    [[nodiscard]] QString powerShareKeywords() const;
    void setPowerShareKeywords(const QString& val);
    [[nodiscard]] uint32 powerShareSlotPercent() const;
    void setPowerShareSlotPercent(uint32 val);

    /// Options > Advanced > Automation: a program run for each finished download (CompletionCommand.h).
    [[nodiscard]] bool completionCommandEnabled() const;
    void setCompletionCommandEnabled(bool val);
    [[nodiscard]] QString completionCommand() const;
    void setCompletionCommand(const QString& val);
    /// CompletedDownload::Network bits
    [[nodiscard]] uint32 completionCommandNetworks() const;
    void setCompletionCommandNetworks(uint32 val);

    /// Open extra upload slots (up to twice the normal count) while the upload limit
    /// is not reached because the peers take too little. Off by default on purpose: extra
    /// slots are the user's choice, don't switch it on for everyone.
    [[nodiscard]] bool uploadUnderfillSlots() const;
    void setUploadUnderfillSlots(bool val);

    // Upload SpeedSense (USS)
    [[nodiscard]] bool dynUpEnabled() const;
    /// The option, or implied by an unknown upload capacity (0). What the core acts on;
    /// dynUpEnabled() is the checkbox.
    [[nodiscard]] bool isDynUpEnabled() const;
    void setDynUpEnabled(bool val);

    [[nodiscard]] int dynUpPingTolerance() const;
    void setDynUpPingTolerance(int val);

    [[nodiscard]] int dynUpPingToleranceMs() const;
    void setDynUpPingToleranceMs(int val);

    [[nodiscard]] bool dynUpUseMillisecondPingTolerance() const;
    void setDynUpUseMillisecondPingTolerance(bool val);

    [[nodiscard]] int dynUpGoingUpDivider() const;
    void setDynUpGoingUpDivider(int val);

    [[nodiscard]] int dynUpGoingDownDivider() const;
    void setDynUpGoingDownDivider(int val);

    [[nodiscard]] int dynUpNumberOfPings() const;
    void setDynUpNumberOfPings(int val);

    [[nodiscard]] bool allocFullFile() const;
    void setAllocFullFile(bool val);

#ifdef Q_OS_WIN


    [[nodiscard]] bool sparsePartFiles() const;
    void setSparsePartFiles(bool val);

    [[nodiscard]] bool resolveShellLinks() const;
    void setResolveShellLinks(bool val);

    [[nodiscard]] int multiUserSharing() const;
    void setMultiUserSharing(int val);
#endif

    // -- Statistics -----------------------------------------------------------

    [[nodiscard]] float connMaxDownRate() const;
    void setConnMaxDownRate(float val);

    [[nodiscard]] float connAvgDownRate() const;
    void setConnAvgDownRate(float val);

    [[nodiscard]] float connMaxAvgDownRate() const;
    void setConnMaxAvgDownRate(float val);

    [[nodiscard]] float connAvgUpRate() const;
    void setConnAvgUpRate(float val);

    [[nodiscard]] float connMaxAvgUpRate() const;
    void setConnMaxAvgUpRate(float val);

    [[nodiscard]] float connMaxUpRate() const;
    void setConnMaxUpRate(float val);

    [[nodiscard]] uint32 statsAverageMinutes() const;
    void setStatsAverageMinutes(uint32 val);

    [[nodiscard]] uint32 graphsUpdateSec() const;
    void setGraphsUpdateSec(uint32 val);

    [[nodiscard]] uint32 statsUpdateSec() const;
    void setStatsUpdateSec(uint32 val);

    [[nodiscard]] bool fillGraphs() const;
    void setFillGraphs(bool val);

    [[nodiscard]] uint32 statsConnectionsMax() const;
    void setStatsConnectionsMax(uint32 val);

    [[nodiscard]] uint32 statsConnectionsRatio() const;
    void setStatsConnectionsRatio(uint32 val);

    /// Seconds between two writes of the cumulative statistics; 0 = only at
    /// shutdown. MFC: [Statistics] SaveInterval, ini-only, default 60.
    [[nodiscard]] uint32 statsSaveInterval() const;
    void setStatsSaveInterval(uint32 val);

    /// Wall-clock second at which the statistics were last reset; 0 = never
    /// (MFC: statsDateTimeLastReset).
    [[nodiscard]] uint64 statsLastReset() const;
    void setStatsLastReset(uint64 val);

    // -- Cumulative Statistics ------------------------------------------------

    // Transfer totals
    [[nodiscard]] uint64 cumTotalUploaded() const;
    void setCumTotalUploaded(uint64 val);
    [[nodiscard]] uint64 cumTotalDownloaded() const;
    void setCumTotalDownloaded(uint64 val);
    [[nodiscard]] uint64 cumTotalUploadedToFriend() const;
    void setCumTotalUploadedToFriend(uint64 val);

    // Upload sessions
    [[nodiscard]] uint32 cumUpSuccessfulSessions() const;
    void setCumUpSuccessfulSessions(uint32 val);
    [[nodiscard]] uint32 cumUpFailedSessions() const;
    void setCumUpFailedSessions(uint32 val);
    [[nodiscard]] uint32 cumUpAvgTime() const;
    void setCumUpAvgTime(uint32 val);

    // Download sessions
    [[nodiscard]] uint32 cumDownSuccessfulSessions() const;
    void setCumDownSuccessfulSessions(uint32 val);
    [[nodiscard]] uint32 cumDownFailedSessions() const;
    void setCumDownFailedSessions(uint32 val);
    [[nodiscard]] uint32 cumDownCompletedFiles() const;
    void setCumDownCompletedFiles(uint32 val);
    [[nodiscard]] uint32 cumDownAvgTime() const;
    void setCumDownAvgTime(uint32 val);

    // Cumulative overhead — upload (bytes + packets)
    [[nodiscard]] uint64 cumUpOverheadTotal() const;
    void setCumUpOverheadTotal(uint64 val);
    [[nodiscard]] uint64 cumUpOverheadTotalPackets() const;
    void setCumUpOverheadTotalPackets(uint64 val);
    [[nodiscard]] uint64 cumUpOverheadFileReq() const;
    void setCumUpOverheadFileReq(uint64 val);
    [[nodiscard]] uint64 cumUpOverheadFileReqPackets() const;
    void setCumUpOverheadFileReqPackets(uint64 val);
    [[nodiscard]] uint64 cumUpOverheadSrcExch() const;
    void setCumUpOverheadSrcExch(uint64 val);
    [[nodiscard]] uint64 cumUpOverheadSrcExchPackets() const;
    void setCumUpOverheadSrcExchPackets(uint64 val);
    [[nodiscard]] uint64 cumUpOverheadServer() const;
    void setCumUpOverheadServer(uint64 val);
    [[nodiscard]] uint64 cumUpOverheadServerPackets() const;
    void setCumUpOverheadServerPackets(uint64 val);
    [[nodiscard]] uint64 cumUpOverheadKad() const;
    void setCumUpOverheadKad(uint64 val);
    [[nodiscard]] uint64 cumUpOverheadKadPackets() const;
    void setCumUpOverheadKadPackets(uint64 val);

    // Cumulative overhead — download (bytes + packets)
    [[nodiscard]] uint64 cumDownOverheadTotal() const;
    void setCumDownOverheadTotal(uint64 val);
    [[nodiscard]] uint64 cumDownOverheadTotalPackets() const;
    void setCumDownOverheadTotalPackets(uint64 val);
    [[nodiscard]] uint64 cumDownOverheadFileReq() const;
    void setCumDownOverheadFileReq(uint64 val);
    [[nodiscard]] uint64 cumDownOverheadFileReqPackets() const;
    void setCumDownOverheadFileReqPackets(uint64 val);
    [[nodiscard]] uint64 cumDownOverheadSrcExch() const;
    void setCumDownOverheadSrcExch(uint64 val);
    [[nodiscard]] uint64 cumDownOverheadSrcExchPackets() const;
    void setCumDownOverheadSrcExchPackets(uint64 val);
    [[nodiscard]] uint64 cumDownOverheadServer() const;
    void setCumDownOverheadServer(uint64 val);
    [[nodiscard]] uint64 cumDownOverheadServerPackets() const;
    void setCumDownOverheadServerPackets(uint64 val);
    [[nodiscard]] uint64 cumDownOverheadKad() const;
    void setCumDownOverheadKad(uint64 val);
    [[nodiscard]] uint64 cumDownOverheadKadPackets() const;
    void setCumDownOverheadKadPackets(uint64 val);

    // Cumulative connection stats
    [[nodiscard]] uint32 cumConnPeak() const;
    void setCumConnPeak(uint32 val);
    [[nodiscard]] uint32 cumConnMaxLimitReached() const;
    void setCumConnMaxLimitReached(uint32 val);
    [[nodiscard]] uint32 cumConnReconnects() const;
    void setCumConnReconnects(uint32 val);
    [[nodiscard]] uint32 cumConnAvgConnections() const;
    void setCumConnAvgConnections(uint32 val);

    // Cumulative times
    [[nodiscard]] uint64 cumRunTime() const;
    void setCumRunTime(uint64 val);
    [[nodiscard]] uint64 cumTransferTime() const;
    void setCumTransferTime(uint64 val);
    [[nodiscard]] uint64 cumUploadTime() const;
    void setCumUploadTime(uint64 val);
    [[nodiscard]] uint64 cumDownloadTime() const;
    void setCumDownloadTime(uint64 val);
    [[nodiscard]] uint64 cumServerDuration() const;
    void setCumServerDuration(uint64 val);

    // Cumulative quality stats
    [[nodiscard]] uint64 cumCompressionGain() const;
    void setCumCompressionGain(uint64 val);
    [[nodiscard]] uint64 cumCorruptionLoss() const;
    void setCumCorruptionLoss(uint64 val);
    [[nodiscard]] uint32 cumIchPartsSaved() const;
    void setCumIchPartsSaved(uint32 val);

    // Per-client breakdown — cumulative upload bytes
    [[nodiscard]] uint64 cumUpEmule() const;
    void setCumUpEmule(uint64 val);
    [[nodiscard]] uint64 cumUpEDHybrid() const;
    void setCumUpEDHybrid(uint64 val);
    [[nodiscard]] uint64 cumUpEDonkey() const;
    void setCumUpEDonkey(uint64 val);
    [[nodiscard]] uint64 cumUpAMule() const;
    void setCumUpAMule(uint64 val);
    [[nodiscard]] uint64 cumUpMLdonkey() const;
    void setCumUpMLdonkey(uint64 val);
    [[nodiscard]] uint64 cumUpShareaza() const;
    void setCumUpShareaza(uint64 val);
    [[nodiscard]] uint64 cumUpEMCompat() const;
    void setCumUpEMCompat(uint64 val);
    [[nodiscard]] uint64 cumUpEmuleQt() const;
    void setCumUpEmuleQt(uint64 val);

    // Per-client breakdown — cumulative download bytes
    [[nodiscard]] uint64 cumDownEmule() const;
    void setCumDownEmule(uint64 val);
    [[nodiscard]] uint64 cumDownEDHybrid() const;
    void setCumDownEDHybrid(uint64 val);
    [[nodiscard]] uint64 cumDownEDonkey() const;
    void setCumDownEDonkey(uint64 val);
    [[nodiscard]] uint64 cumDownAMule() const;
    void setCumDownAMule(uint64 val);
    [[nodiscard]] uint64 cumDownMLdonkey() const;
    void setCumDownMLdonkey(uint64 val);
    [[nodiscard]] uint64 cumDownShareaza() const;
    void setCumDownShareaza(uint64 val);
    [[nodiscard]] uint64 cumDownEMCompat() const;
    void setCumDownEMCompat(uint64 val);
    [[nodiscard]] uint64 cumDownEmuleQt() const;
    void setCumDownEmuleQt(uint64 val);
    [[nodiscard]] uint64 cumDownURL() const;
    void setCumDownURL(uint64 val);

    // Per-port breakdown — cumulative bytes
    [[nodiscard]] uint64 cumUpPort4662() const;
    void setCumUpPort4662(uint64 val);
    [[nodiscard]] uint64 cumUpPortOther() const;
    void setCumUpPortOther(uint64 val);
    [[nodiscard]] uint64 cumDownPort4662() const;
    void setCumDownPort4662(uint64 val);
    [[nodiscard]] uint64 cumDownPortOther() const;
    void setCumDownPortOther(uint64 val);

    // Per-source breakdown — cumulative upload bytes
    [[nodiscard]] uint64 cumUpFromFile() const;
    void setCumUpFromFile(uint64 val);
    [[nodiscard]] uint64 cumUpFromPartfile() const;
    void setCumUpFromPartfile(uint64 val);

    // HTTP Cache / Usenet / indexer — cumulative blocks, one struct each.
    // Written absolutely by Statistics::flushCumulativeToPrefs, never
    // incremented in place.
    [[nodiscard]] HttpCacheCounters cumHttpCache() const;
    void setCumHttpCache(const HttpCacheCounters& val);
    [[nodiscard]] UsenetCounters cumUsenet() const;
    void setCumUsenet(const UsenetCounters& val);
    [[nodiscard]] IndexerCounters cumIndexer() const;
    void setCumIndexer(const IndexerCounters& val);
    [[nodiscard]] KadCounters cumKad() const;
    void setCumKad(const KadCounters& val);
    [[nodiscard]] NattCounters cumNatt() const;
    void setCumNatt(const NattCounters& val);
    [[nodiscard]] Ed2kRouteCounters cumEd2kRoute() const;
    void setCumEd2kRoute(const Ed2kRouteCounters& val);
    [[nodiscard]] BtCounters cumBt() const;
    void setCumBt(const BtCounters& val);
    [[nodiscard]] HosterCounters cumHoster() const;
    void setCumHoster(const HosterCounters& val);
    [[nodiscard]] Ed3kCounters cumEd3k() const;
    void setCumEd3k(const Ed3kCounters& val);

    // Records
    [[nodiscard]] uint32 recMaxWorkingServers() const;
    void setRecMaxWorkingServers(uint32 val);
    [[nodiscard]] uint32 recMaxUsersOnline() const;
    void setRecMaxUsersOnline(uint32 val);
    [[nodiscard]] uint32 recMaxFilesAvail() const;
    void setRecMaxFilesAvail(uint32 val);
    [[nodiscard]] uint64 recMaxSharedFiles() const;
    void setRecMaxSharedFiles(uint64 val);
    [[nodiscard]] uint64 recMaxSharedSize() const;
    void setRecMaxSharedSize(uint64 val);
    [[nodiscard]] uint64 recMaxAvgFileSize() const;
    void setRecMaxAvgFileSize(uint64 val);
    [[nodiscard]] uint64 recMaxLargestFile() const;
    void setRecMaxLargestFile(uint64 val);

    /// Zero every cumulative counter above and stamp statsLastReset with @p now.
    /// The records (rec*) and the session counters are left alone, as in MFC's
    /// CPreferences::ResetCumulativeStatistics.
    void resetCumulativeStats(uint64 now);

    /// Absolute path of the statistics backup, a sibling of the preferences file
    /// (MFC: statbkup.ini in the config directory).
    [[nodiscard]] QString cumulativeStatsBackupPath() const;

    /// True when a backup exists, i.e. when a restore is possible. The Restore
    /// Statistics menu item is greyed out when this is false, as in MFC
    /// (srchybrid/StatisticsTree.cpp:127).
    [[nodiscard]] bool hasCumulativeStatsBackup() const;

    /// Write the current cumulative counters, the records and statsLastReset to
    /// the backup file, so that a following resetCumulativeStats() can be undone.
    /// MFC does this from ResetCumulativeStatistics via SaveStats(1).
    bool backupCumulativeStats() const;

    /// Load the backup back into the cumulative counters. Returns false when there
    /// is no backup to load. The current values become the new backup, so calling
    /// this twice undoes the restore — MFC's statbkuptmp.ini rename
    /// (srchybrid/Preferences.cpp:1330-1334).
    bool restoreCumulativeStats();

    // -- HTTP Cache -----------------------------------------------------------
    //
    // Encrypted chunk offload (docs/protocol/http-cache-spec.md). Deliberately
    // YAML-only for now — no Options page — while the design is still moving.
    // Edit $HOME/eMuleQt/Config/preferences.yml under the `httpCache:` key.

    /// Master switch. Off means we neither publish nor accept offers, and the
    /// capability bit we advertise becomes a promise we simply never act on.
    [[nodiscard]] bool httpCacheEnabled() const;
    void setHttpCacheEnabled(bool val);

    /// Accept OP_HTTPCACHE offers from peers and fetch over HTTP.
    [[nodiscard]] bool httpCacheAllowDownload() const;
    void setHttpCacheAllowDownload(bool val);

    /// Publish chunks. Also needs a base URL and an API key to do anything.
    [[nodiscard]] bool httpCacheAllowUpload() const;
    void setHttpCacheAllowUpload(bool val);

    /// Pass a chunk we fetched and verified on to peers on our own upload queue.
    /// Needs no base URL and no API key — we hand out a URL, we never upload.
    [[nodiscard]] bool httpCacheAllowRelay() const;
    void setHttpCacheAllowRelay(bool val);

    /// Put chunk descriptors — URL, key, IV, digest — into our Kad source record.
    /// A DHT record is public and outlives the chunk, which is why this is its own
    /// switch rather than part of the upload one.
    [[nodiscard]] bool httpCachePublishToKad() const;
    void setHttpCachePublishToKad(bool val);

    /// Fetch chunks discovered through Kad, with no peer vouching for them.
    /// Separate from publishing: the URL comes from a stranger, so the two
    /// directions carry different risk and are switched independently.
    [[nodiscard]] bool httpCacheFetchFromKad() const;
    void setHttpCacheFetchFromKad(bool val);

    /// Cache servers we may publish to, in configuration order.
    ///
    /// Chunks are spread round-robin over the healthy ones, so this is a set of
    /// equals rather than a primary and its standbys — the order only decides
    /// where the rotation starts.
    [[nodiscard]] QList<HttpCacheServerConfig> httpCacheServers() const;
    void setHttpCacheServers(const QList<HttpCacheServerConfig>& val);

    /// Append @p server, or replace the credential of the entry that already has
    /// its base URL. False when the list is full — that is the only refusal.
    bool addOrUpdateHttpCacheServer(const HttpCacheServerConfig& server);

    /// What applying a configuration link would do, without doing it.
    [[nodiscard]] HttpCacheServerAction httpCacheServerAction(const QString& baseUrl,
                                                              const QString& apiKey) const;

    /// Trim and drop trailing slashes. A trailing slash would turn every request
    /// path into a double slash, which some servers 404, and two spellings of one
    /// server would each get their own list entry and their own backoff.
    [[nodiscard]] static QString normalizeHttpCacheBaseUrl(const QString& val);

    /// Ceiling on the list. A configuration link is a single paste, so without a
    /// cap a stream of them grows the file without bound.
    static constexpr int kMaxHttpCacheServers = 8;

    // -- Usenet -------------------------------------------------------------

    /// Whether the Usenet engine auto-starts. Following the connect-gating
    /// convention, this gates *automatic* activity only: the engine object
    /// always exists, and an explicit user action still works. Turning it on or
    /// off never needs a daemon restart.
    [[nodiscard]] bool usenetEnabled() const;
    void setUsenetEnabled(bool val);
    /// Single transfer mode (ed3k only): no Usenet tab, joined items in Transfers, the others paused.
    [[nodiscard]] bool usenetSingleTransfer() const;
    void setUsenetSingleTransfer(bool val);
    /// usenetSingleTransfer in effect: Usenet and ed3k on too
    [[nodiscard]] bool usenetSingleTransferOn() const;

    /// Configured provider accounts, in the order the user arranged them.
    ///
    /// Order is meaningful only within a priority level, where servers are
    /// equals and rotate. Across levels the ladder is what matters: an article
    /// missing on every level-0 server is retried at level 1.
    [[nodiscard]] QList<NewsServer> usenetServers() const;
    void setUsenetServers(const QList<NewsServer>& val);

    /// Seconds a server that failed at the transport level stays out of
    /// rotation. "Too many connections" is the commonest Usenet failure and it
    /// cures itself, so the answer is backoff rather than removal.
    [[nodiscard]] int usenetRetryIntervalSeconds() const;
    void setUsenetRetryIntervalSeconds(int val);

    /// Ceiling on the account list, for the same reason the HTTP Cache list has
    /// one: nothing else bounds what a config file can accumulate.
    static constexpr int kMaxUsenetServers = 16;
    /// Connections to one news server at most (the Options spin box)
    static constexpr int kMaxUsenetConnections = 100;

    /// Where in-progress Usenet articles are written: a "Usenet" subdirectory of
    /// the first temp dir. Derived, not stored — it follows tempDirs() so there
    /// is no second path for a user to set inconsistently.
    ///
    /// It lives in core rather than in the usenet module because SharedFileList
    /// has to recognise it to keep partial articles off the ED2K network, and
    /// core may not depend on eMule::Usenet. Same call already made for
    /// NewsServer. Empty when no temp dir is configured.
    [[nodiscard]] QString usenetTempDir() const;

    /// The hoster proxy's blob store when no cache folder is set: "HosterProxy" in the first
    /// temp dir (usually the bigger partition). Empty when no temp dir is configured.
    [[nodiscard]] QString hosterProxyTempDir() const;

    /// Whether @p path is inside usenetTempDir(). The one question SharedFileList
    /// asks, so the path comparison lives here rather than being re-spelled at
    /// each call site.
    [[nodiscard]] bool isUsenetTempPath(const QString& path) const;

    /// Suffix carried by every in-progress Usenet file, including one being
    /// copied into the incoming directory on completion. SharedFileList skips it
    /// by name, which is what makes a cross-volume completion safe: the file is
    /// invisible to a scan until the final rename.
    static constexpr QLatin1StringView kUsenetPartSuffix{".usenetpart"};
    /// A finished download being copied to another volume carries this suffix until
    /// the final in-place rename. Never shared, never listed.
    static constexpr QLatin1StringView kCompletingSuffix{".completing"};

    /// Usenet's share of the one global download budget, as a percentage, when
    /// both engines are downloading. ED2K gets the rest. Ignored entirely while
    /// only one engine is active — the idle one lends its whole share.
    [[nodiscard]] int usenetDownloadSharePercent() const;
    void setUsenetDownloadSharePercent(int val);

    /// Usenet's own cap on top of its share, KB/s, 0 = unlimited. The getter includes a
    /// running schedule; configured*() doesn't.
    [[nodiscard]] uint32 usenetMaxDownloadKb() const;
    void setUsenetMaxDownloadKb(uint32 val);
    [[nodiscard]] uint32 configuredUsenetMaxDownloadKb() const;

    // -- Usenet post-processing ----------------------------------------------
    //
    // All four default on. They gate the pipeline that runs once a release has
    // finished downloading: verify against its PAR2 set, repair from the
    // recovery volumes, restore obfuscated filenames, unpack the archives, and
    // publish only the payload.

    /// Verify and repair with PAR2. Off means a damaged release *fails* rather
    /// than being published — a file with holes in it is not something to offer
    /// to peers.
    [[nodiscard]] bool usenetPar2Repair() const;
    void setUsenetPar2Repair(bool val);

    /// Restore real filenames from PAR2 metadata before verifying. Obfuscated
    /// posts carry no readable name anywhere else, and without this the unpacker
    /// cannot tell which file is volume one.
    [[nodiscard]] bool usenetPar2RenameFiles() const;
    void setUsenetPar2RenameFiles(bool val);

    /// Unpack RAR/7z/ZIP volume sets after verification.
    [[nodiscard]] bool usenetUnpack() const;
    void setUsenetUnpack(bool val);

    /// Publish only what came out of the archives. Off keeps the archive volumes
    /// and the recovery set alongside the payload, which roughly doubles the
    /// disk cost and advertises files no ED2K peer has any use for.
    [[nodiscard]] bool usenetCleanupAfterUnpack() const;
    void setUsenetCleanupAfterUnpack(bool val);

    /// Unpack an archive set as its volumes land rather than after the download.
    /// Same extraction, moved earlier, so the payload is ready when the last
    /// article is. Only meaningful with usenetUnpack() on.
    [[nodiscard]] bool usenetDirectUnpack() const;
    void setUsenetDirectUnpack(bool val);

    /// Serve a preview of a *password-protected* set by re-running the external
    /// unpacker over the volumes that have landed.
    ///
    /// Separate from usenetDirectUnpack() because the cost is different in kind:
    /// an external tool cannot be fed volume by volume, so every refresh
    /// re-decrypts from volume one. Nothing runs unless a preview is actually
    /// open, and only RAR can do it at all — a partial 7z set decodes to
    /// nothing, its metadata living at the end of the set.
    [[nodiscard]] bool usenetEncryptedPreview() const;
    void setUsenetEncryptedPreview(bool val);

    /// Explicit path to a 7-Zip or unrar binary, empty to search PATH and the
    /// usual install locations. It exists because a daemon started by launchd or
    /// systemd inherits a minimal PATH, so a tool the user can run in a terminal
    /// may be invisible to emulecored.
    [[nodiscard]] QString usenetExternalUnpacker() const;
    void setUsenetExternalUnpacker(const QString& val);

    // -- Usenet health check (before downloading) -----------------------------

    /// Whether to ask the servers if they still hold a release before spending
    /// anything on it. 0 off, 1 sample (the first article of each file), 2 full
    /// (every article) — UsenetHealthCheck names these.
    ///
    /// Sampling is the default because expiry is wholesale: a provider retires
    /// articles by post date and every article of one posted file shares that
    /// date, so a file is overwhelmingly present or absent as a unit. Full is
    /// correct and honest about its cost — a 15 GB release is tens of thousands
    /// of round trips.
    ///
    /// **Whatever this says, a health check may never be the reason an article
    /// is not fetched.** It is advice given before the money is spent.
    [[nodiscard]] int usenetHealthCheck() const;
    void setUsenetHealthCheck(int val);

    /// Below this percentage a release is queued **paused**, with a reason, so
    /// the user decides rather than the guess. Never failed and never refused.
    /// A shortfall the release's own recovery volumes can cover does not trip it
    /// however low the percentage goes. 0 shows the figure and never pauses.
    [[nodiscard]] int usenetHealthMinPercent() const;
    void setUsenetHealthMinPercent(int val);

    /// Queue automatically-added downloads paused, so a feed or the watch folder
    /// proposes rather than decides. Off by default — automatic downloading that
    /// waits for a click is not automatic — and it applies to every automatic
    /// intake path at once because addNzb() enforces it, not its callers.
    [[nodiscard]] bool usenetAutoAddPaused() const;
    void setUsenetAutoAddPaused(bool val);

    /// A meta search file row (one file of an NZB) queues only that file, plus
    /// its archive set; the rest of the NZB is skipped. Off: the whole NZB. Default on.
    [[nodiscard]] bool usenetMetaSelectedFileOnly() const;
    void setUsenetMetaSelectedFileOnly(bool val);

    /// The whole Usenet engine is paused: nothing new starts, item states are
    /// untouched. Set through SetUsenetPaused only — deliberately not in the
    /// SetPreferences chain, so an Options dialog left open cannot undo it.
    [[nodiscard]] bool usenetPaused() const;
    void setUsenetPaused(bool val);

    /// Route news-server connections through the Proxy page's proxy. On by
    /// default: a user who set a proxy up meant their traffic to go through it.
    /// Meaningless while no proxy is configured.
    [[nodiscard]] bool usenetUseProxy() const;
    void setUsenetUseProxy(bool val);

    // -- Usenet release checks ------------------------------------------------
    //
    // The actions below take one of three values: 0 keep going, 1 pause (the
    // default), 2 fail. Resume from the queue overrides a check for that item.

    /// Verify a release against its .sfv when PAR2 did not run — none shipped,
    /// PAR2 is off, or this build has no PAR2 support.
    [[nodiscard]] bool usenetSfvCheck() const;
    void setUsenetSfvCheck(bool val);
    /// NNTP connections skip the bound interface (VPN) and leave by the default route.
    [[nodiscard]] bool usenetDirect() const;
    void setUsenetDirect(bool val);
    /// Share finished Usenet downloads on eD2K/Kad (and ed3k). Off keeps them out of the share.
    [[nodiscard]] bool usenetShareFiles() const;
    void setUsenetShareFiles(bool val);

    /// A download that provably cannot be repaired: more blocks damaged than
    /// its whole recovery set holds.
    [[nodiscard]] int usenetUnrepairableAction() const;
    void setUsenetUnrepairableAction(int val);

    /// No PAR2 gave the payload its names and the biggest file looks random:
    /// rename it (and its same-named siblings) to the job name.
    [[nodiscard]] bool usenetDeobfuscateNames() const;
    void setUsenetDeobfuscateNames(bool val);

    /// Minutes a release waits after its newest post before it downloads, so it
    /// reaches every provider first. 0 = off.
    static constexpr int kMaxUsenetPropagationDelayMinutes = 1440;
    [[nodiscard]] int usenetPropagationDelayMinutes() const;
    void setUsenetPropagationDelayMinutes(int val);

    /// A failed job that came from an indexer grabs another NZB of the same release.
    [[nodiscard]] bool usenetRetryOtherNzb() const;
    void setUsenetRetryOtherNzb(bool val);

    /// Same show episode (or air date) already queued or downloaded:
    /// 0 off, 1 refuse like a duplicate, 2 add paused. PROPER/REPACK pass.
    [[nodiscard]] int usenetEpisodeDupes() const;
    void setUsenetEpisodeDupes(int val);

    /// A media release carrying a file with one of usenetUnwantedExtensions(),
    /// or a media file whose bytes are no media container.
    [[nodiscard]] int usenetUnwantedAction() const;
    void setUsenetUnwantedAction(int val);

    /// Comma-separated, dots optional. Empty turns the unwanted check off.
    [[nodiscard]] QString usenetUnwantedExtensions() const;
    void setUsenetUnwantedExtensions(const QString& val);

    static constexpr QLatin1StringView kDefaultUsenetUnwantedExtensions{
        "exe, com, scr, pif, lnk, bat, cmd, vbs, vbe, js, jse, wsf, hta, cpl, msi, ps1, jar, reg"};

    /// A folder watched for .nzb files, empty when the feature is off.
    ///
    /// Refused when it sits inside the temp tree, the incoming directory or the
    /// config directory: the scanner would then be reading files the daemon
    /// itself is still writing.
    [[nodiscard]] QString usenetWatchDir() const;
    void setUsenetWatchDir(const QString& val);

    /// Folder finished Usenet releases land in; empty = the incoming folder. A
    /// category's own folder wins. Always shared like incoming (usenetShareFiles
    /// still decides for the releases). Refused inside temp or config.
    [[nodiscard]] QString usenetDownloadDir() const;
    void setUsenetDownloadDir(const QString& val);

    /// Rules for reading a yEnc subject line. Empty means the compiled-in set,
    /// which is what every installation runs until somebody edits the file.
    ///
    /// Hand-edited only: no Options page, no IPC. The GUI never parses a subject
    /// — eMule::Usenet is linked by the daemon alone — so there is nothing there
    /// to show it.
    [[nodiscard]] QList<UsenetSubjectPattern> usenetSubjectPatterns() const;
    void setUsenetSubjectPatterns(const QList<UsenetSubjectPattern>& val);

    /// Bumped on every change, and on every load().
    ///
    /// The parser compiles these once and caches the result; this is how it
    /// knows to throw the cache away. A counter rather than a signal because
    /// Preferences is not a QObject — and because a counter cannot be forgotten
    /// the way a call to an invalidate() function can.
    ///
    /// ⚠️ Process-scope, deliberately not a field in Data: load() replaces the
    /// whole Data object, so a member would reset to 0 and a cache still holding
    /// 0 would look *fresh* while its rules were stale.
    [[nodiscard]] static quint64 usenetSubjectPatternsRevision();

    /// Ceiling on the list, same reasoning as kMaxUsenetServers — and it bounds
    /// the per-subject cost at this many regex matches.
    static constexpr int kMaxSubjectPatterns = 32;

    // -- Indexers (newznab / torznab) ----------------------------------------
    //
    // Deliberately *not* under usenet:. The client is shared — newznab and
    // torznab are the same API with a different attribute namespace — so a
    // BitTorrent indexer configured inside a Usenet block would be nonsense,
    // and moving it later would mean a migration.

    /// Configured indexer accounts, in the order the user arranged them.
    /// Entries are stored with their API key encrypted at rest, under the same
    /// file-wide key as the news-server passwords; see the header comment on
    /// save() for the four rules that go with it.
    [[nodiscard]] QList<IndexerConfig> indexers() const;
    void setIndexers(const QList<IndexerConfig>& val);

    /// Ceiling on the list, same reasoning as kMaxUsenetServers.
    static constexpr int kMaxIndexers = 16;

    /// Saved feeds, polled on a schedule. Each one spends an indexer request per
    /// interval and can queue downloads without anyone watching, which is why
    /// the interval floor is enforced by setIndexerFeeds() rather than by the
    /// dialog alone.
    [[nodiscard]] QList<IndexerFeed> indexerFeeds() const;
    void setIndexerFeeds(const QList<IndexerFeed>& val);

    /// Generous, but bounded: every feed is a recurring request against someone
    /// else's API.
    static constexpr int kMaxFeeds = 32;

    /// Rows to request per API call. Clamped at request time to whatever the
    /// indexer advertises in `limits/@max`, which is often lower.
    [[nodiscard]] int indexerResultLimit() const;
    void setIndexerResultLimit(int val);

    /// How many pages one search may fetch. This is a **quota** decision, not a
    /// performance one: every page is an API call against an allowance the user
    /// pays for, and an unbounded search would spend it silently.
    [[nodiscard]] int indexerMaxPages() const;
    void setIndexerMaxPages(int val);

    /// Default per-request timeout. IndexerConfig::timeoutMs overrides it.
    [[nodiscard]] int indexerTimeoutSeconds() const;
    void setIndexerTimeoutSeconds(int val);

    /// Age at which a cached `t=caps` document is re-probed. Never a reason to
    /// fail a search — a stale cache is used until a fresh one arrives.
    [[nodiscard]] int indexerCapsRefreshDays() const;
    void setIndexerCapsRefreshDays(int val);

    /// The feed for Sonarr/Radarr gets IMDb ids, a file's other names as releases of
    /// their own, the movie year behind the title, and a status list in the GUI.
    [[nodiscard]] bool indexerEnhanceFeed() const;
    void setIndexerEnhanceFeed(bool val);

    /// RSS address feeds take ed2k:// and ed3k: file links too (IndexerFeedList).
    [[nodiscard]] bool indexerFeedFileLinks() const;
    void setIndexerFeedFileLinks(bool val);

    // -- BitTorrent ------------------------------------------------------------
    //
    // YAML block `bittorrent:`, IPC keys `bt*`. Consumed by the daemon-only
    // eMule::Bt module; core just stores them.

    /// Engine auto-starts. Off by default: a second network is opt-in.
    [[nodiscard]] bool btEnabled() const;
    void setBtEnabled(bool val);
    /// Single transfer mode (ed3k only): no Torrents tab, joined torrents in Transfers, the others paused.
    [[nodiscard]] bool btSingleTransfer() const;
    void setBtSingleTransfer(bool val);
    /// btSingleTransfer in effect: BitTorrent and ed3k on too
    [[nodiscard]] bool btSingleTransferOn() const;
    /// BitTorrent peers of torrents joined with ed3k in the Transfers client lists. Default off.
    /// Always on while btSingleTransferOn.
    [[nodiscard]] bool btPeersInTransfers() const;
    void setBtPeersInTransfers(bool val);
    /// Jobs single transfer mode paused ("bt:<id>", "usenet:<id>"), resumed when it ends. YAML only.
    [[nodiscard]] QStringList singleTransferPaused() const;
    void setSingleTransferPaused(const QStringList& val);

    /// TCP + UDP listen port.
    [[nodiscard]] uint16 btListenPort() const;
    void setBtListenPort(uint16 val);

    /// Where torrents are saved. Empty = incomingDir().
    [[nodiscard]] QString btDownloadDir() const;
    void setBtDownloadDir(const QString& val);

    /// KB/s, 0 = unlimited. Getters include a running schedule; configured*() don't.
    [[nodiscard]] uint32 btMaxDownloadKb() const;
    void setBtMaxDownloadKb(uint32 val);
    [[nodiscard]] uint32 btMaxUploadKb() const;
    void setBtMaxUploadKb(uint32 val);
    [[nodiscard]] uint32 configuredBtMaxDownloadKb() const;
    [[nodiscard]] uint32 configuredBtMaxUploadKb() const;

    /// New torrents stop once their file list is known, to pick files first. A magnet
    /// fetches its metadata, a .torrent is added stopped.
    [[nodiscard]] bool btStopAfterMetadata() const;
    void setBtStopAfterMetadata(bool val);
    /// Finished torrents shared on eD2K/Kad (and ed3k): 0 none, 1 public (not private/ALT, not I2P), 2 all.
    /// Left out: kept out also inside incoming.
    [[nodiscard]] int btShareMode() const;
    void setBtShareMode(int val);
    /// Deleting the last wanted file of a torrent in Shared Files removes the torrent
    /// (its other files stay). YAML only (bittorrent.removeEmptiedTorrent). Default on.
    [[nodiscard]] bool btRemoveEmptiedTorrent() const;
    void setBtRemoveEmptiedTorrent(bool val);

    /// A meta search file row (one file of a torrent) downloads only that file; the
    /// others start skipped. Off: the whole torrent. Default on.
    [[nodiscard]] bool btMetaSelectedFileOnly() const;
    void setBtMetaSelectedFileOnly(bool val);

    [[nodiscard]] bool btDht() const;
    void setBtDht(bool val);
    /// With a SOCKS5 proxy the DHT's start servers are looked up (system DNS, around the proxy)
    /// only without saved DHT nodes or with ones older than this; yaml only, 0 = at each start.
    [[nodiscard]] int btDhtNodesMaxAgeDays() const;
    /// Local service discovery.
    [[nodiscard]] bool btLsd() const;
    void setBtLsd(bool val);
    /// LSD also while bindAddress selects an interface; yaml only. Off: LSD's
    /// 0.0.0.0:6771 socket would ignore the selection.
    [[nodiscard]] bool btLsdWhenBound() const;
    void setBtLsdWhenBound(bool val);
    /// Peer exchange.
    [[nodiscard]] bool btPex() const;
    void setBtPex(bool val);
    /// Announce to every tracker and tier. Off = libtorrent's default, the first
    /// working tracker per tier (#144)
    [[nodiscard]] bool btAnnounceToAll() const;
    void setBtAnnounceToAll(bool val);

    /// 0 enabled (prefer), 1 forced, 2 disabled.
    [[nodiscard]] int btEncryption() const;
    void setBtEncryption(int val);

    /// 1–100.
    [[nodiscard]] int btMaxActiveDownloads() const;
    void setBtMaxActiveDownloads(int val);
    /// 0–100.
    [[nodiscard]] int btMaxActiveSeeds() const;
    void setBtMaxActiveSeeds(int val);

    /// Stop seeding at this share ratio, in percent (100 = 1.0). 0 = no limit.
    [[nodiscard]] int btSeedRatioPercent() const;
    void setBtSeedRatioPercent(int val);

    /// Stop seeding after this many minutes. 0 = no limit.
    [[nodiscard]] int btSeedTimeLimitMinutes() const;
    void setBtSeedTimeLimitMinutes(int val);

    /// Stop seeding once the swarm has this many other seeds. 0 = no limit.
    [[nodiscard]] int btSeedMinSeeds() const;
    void setBtSeedMinSeeds(int val);

    /// Share of the global limits BitTorrent keeps while eD2K and Usenet are busy,
    /// percent 1–99. Below them in priority; idle bandwidth is borrowed in full.
    [[nodiscard]] int btDownloadSharePercent() const;
    void setBtDownloadSharePercent(int val);
    [[nodiscard]] int btUploadSharePercent() const;
    void setBtUploadSharePercent(int val);

    /// Peer connections, session-wide and per torrent.
    [[nodiscard]] int btMaxConnections() const;
    void setBtMaxConnections(int val);
    [[nodiscard]] int btMaxConnectionsPerTorrent() const;
    void setBtMaxConnectionsPerTorrent(int val);
    /// Upload slots (unchoked peers), session-wide and per torrent; 0 = no limit
    [[nodiscard]] int btMaxUploads() const;
    void setBtMaxUploads(int val);
    [[nodiscard]] int btMaxUploadsPerTorrent() const;
    void setBtMaxUploadsPerTorrent(int val);
    /// YAML only (bittorrent.seedChokingAlgorithm): who keeps an upload slot while seeding;
    /// 0 round robin, 1 fastest upload, 2 anti-leech
    [[nodiscard]] int btSeedChokingAlgorithm() const;
    /// YAML only (bittorrent.mixedModeAlgorithm): TCP next to uTP; 0 prefer TCP, 1 peer proportional
    [[nodiscard]] int btMixedModeAlgorithm() const;
    /// YAML only (bittorrent.stopTrackerTimeoutSecs): a stop waits this long (0–30 s) for trackers
    /// to answer "stopped"; 0 = they are not told.
    [[nodiscard]] int btStopTrackerTimeoutSecs() const;

    /// <config>/BT: session state, resume files, the torrents-only IP list
    [[nodiscard]] QString btStateDir() const;

    // -- Anti-leech: a hit gets no upload, its connection stays

    /// Ban peers that take much more than the progress they report
    [[nodiscard]] bool btAntiLeech() const;
    void setBtAntiLeech(bool val);
    /// Ban known leecher clients (peer ID, client name)
    [[nodiscard]] bool btBanLeecherClients() const;
    void setBtBanLeecherClients(bool val);
    /// Private tracker torrents (ALT): none of the checks, the IP list included. Default on.
    [[nodiscard]] bool btAntiLeechSkipPrivate() const;
    void setBtAntiLeechSkipPrivate(bool val);
    /// Torrents-only IP list, <config>/BT/ipfilter.dat. YAML `bittorrent: ipFilter:`
    [[nodiscard]] bool btIpFilter() const;
    void setBtIpFilter(bool val);
    /// Never empty: falls back to kDefaultBtIpFilterUrl
    [[nodiscard]] QString btIpFilterUrl() const;
    void setBtIpFilterUrl(const QString& val);
    static constexpr QLatin1StringView kDefaultBtIpFilterUrl{
        "https://raw.githubusercontent.com/PBH-BTN/BTN-Collected-Rules/main/combine/all.txt"};
    [[nodiscard]] bool btIpFilterAutoUpdate() const;
    void setBtIpFilterAutoUpdate(bool val);
    /// 1..365
    static constexpr int kDefaultBtIpFilterUpdateDays = 7;
    static constexpr int kMaxBtIpFilterUpdateDays = 365;
    [[nodiscard]] int btIpFilterUpdateDays() const;
    void setBtIpFilterUpdateDays(int val);
    /// Secs since epoch of the last successful check, 0 = never. Written by the core.
    [[nodiscard]] qint64 btIpFilterLastUpdate() const;
    void setBtIpFilterLastUpdate(qint64 val);

    /// Map the listen port through the app's PortMapper (needs enableUPnP).
    [[nodiscard]] bool btPortMapping() const;
    void setBtPortMapping(bool val);

    // -- I2P for BitTorrent (libtorrent's SAM client). YAML `bittorrent: i2p:`, IPC btI2p*

    /// kBtI2pOff, kBtI2pBundled (our i2pd helper) or kBtI2pExternal (a router of the user's).
    [[nodiscard]] int btI2pMode() const;
    void setBtI2pMode(int val);
    /// SAM bridge of the external router.
    [[nodiscard]] QString btI2pHost() const;
    void setBtI2pHost(const QString& val);
    [[nodiscard]] uint16 btI2pPort() const;
    void setBtI2pPort(uint16 val);
    /// I2P torrents may also use clearnet peers, DHT and trackers (allow_i2p_mixed).
    [[nodiscard]] bool btI2pMixed() const;
    void setBtI2pMixed(bool val);
    /// New torrents are added as I2P only.
    [[nodiscard]] bool btI2pOnlyNew() const;
    void setBtI2pOnlyNew(bool val);
    /// I2P torrents may join ed3k (torrent.md §4).
    [[nodiscard]] bool btI2pEd3kJoin() const;
    void setBtI2pEd3kJoin(bool val);
    /// Hops per tunnel 1–7, tunnels each way 1–16.
    [[nodiscard]] int btI2pTunnelLength() const;
    void setBtI2pTunnelLength(int val);
    [[nodiscard]] int btI2pTunnelQuantity() const;
    void setBtI2pTunnelQuantity(int val);
    /// Torrent Creator's public tracker drop-down: defaults + user-added, minus removed.
    [[nodiscard]] QStringList btPublicTrackers() const;
    void setBtPublicTrackers(const QStringList& val);
    /// .torrent files dropped here are added (BtWatchFolder); empty = off. Sanitised as
    /// usenetWatchDir: not at or below temp, incoming or config.
    [[nodiscard]] QString btWatchDir() const;
    void setBtWatchDir(const QString& val);
    /// Announce URLs added to new public torrents (not private/ALT, not I2P); empty by default.
    [[nodiscard]] QStringList btDefaultTrackers() const;
    void setBtDefaultTrackers(const QStringList& val);
    /// Announce URLs added to I2P torrents (and to all while mixed).
    [[nodiscard]] QStringList btI2pTrackers() const;
    void setBtI2pTrackers(const QStringList& val);
    /// NTCP2/SSU2 port of the bundled router: picked once at load, then kept.
    [[nodiscard]] uint16 btI2pRouterPort() const;
    void setBtI2pRouterPort(uint16 val);
    /// Share of the bundled router's bandwidth for others' tunnels, percent 0–100.
    [[nodiscard]] int btI2pShare() const;
    void setBtI2pShare(int val);
    /// Bundled router serves an HTTP proxy for browsers on btI2pBrowserProxyAddress:Port.
    [[nodiscard]] bool btI2pBrowserProxy() const;
    void setBtI2pBrowserProxy(bool val);
    /// Bind address of that proxy: YAML only (bittorrent.i2p.browserProxyAddress), no UI.
    /// Default 127.0.0.1; a bad address falls back to it. Port default 4444.
    [[nodiscard]] QString btI2pBrowserProxyAddress() const;
    void setBtI2pBrowserProxyAddress(const QString& val);
    [[nodiscard]] uint16 btI2pBrowserProxyPort() const;
    void setBtI2pBrowserProxyPort(uint16 val);
    /// Bundled router serves its status page (i2pd webconsole) on btI2pBrowserProxyAddress.
    [[nodiscard]] bool btI2pStatusPage() const;
    void setBtI2pStatusPage(bool val);
    [[nodiscard]] uint16 btI2pStatusPagePort() const;
    void setBtI2pStatusPagePort(uint16 val);
    /// Basic auth of the status page: on with a password; empty user = i2pd's "i2pd".
    [[nodiscard]] QString btI2pStatusPageUser() const;
    void setBtI2pStatusPageUser(const QString& val);
    [[nodiscard]] QString btI2pStatusPagePassword() const;
    void setBtI2pStatusPagePassword(const QString& val);
    /// The public I2P trackers of issue #118 (http only: no UDP over SAM in libtorrent).
    [[nodiscard]] static QStringList defaultBtI2pTrackers();
    /// Public clearnet trackers offered by the Torrent Creator, most reliable first.
    [[nodiscard]] static QStringList defaultBtPublicTrackers();
    /// First URL of @p urls that is no http/https/udp announce URL with a host; empty = all fine.
    [[nodiscard]] static QString badAnnounceUrl(const QStringList& urls);
    /// First URL of @p urls that is no http/https URL with a host; empty = all fine.
    [[nodiscard]] static QString badWebUrl(const QStringList& urls);

    static constexpr int kBtI2pOff = 0;
    static constexpr int kBtI2pBundled = 1;
    static constexpr int kBtI2pExternal = 2;
    static constexpr uint16 kDefaultBtI2pSamPort = 7656;
    /// i2pd's and Java I2P's usual HTTP proxy port
    static constexpr uint16 kDefaultBtI2pBrowserProxyPort = 4444;
    /// i2pd's webconsole port
    static constexpr uint16 kDefaultBtI2pStatusPagePort = 7070;
    /// i2pd's own pick range for its router port
    static constexpr uint16 kBtI2pRouterPortMin = 9111;
    static constexpr uint16 kBtI2pRouterPortMax = 30777;

    static constexpr uint16 kDefaultBtListenPort = 6881;
    static constexpr int kDefaultBtSharePercent = 25;
    static constexpr int kDefaultBtMaxConnections = 200;
    static constexpr int kDefaultBtMaxConnectionsPerTorrent = 100;
    static constexpr int kMaxBtConnections = 5000;
    // as qBittorrent
    static constexpr int kDefaultBtMaxUploads = 20;
    static constexpr int kDefaultBtMaxUploadsPerTorrent = 4;
    static constexpr int kMaxBtSeedRatioPercent = 10000;
    static constexpr int kMaxBtSeedTimeLimitMinutes = 525600;   // one year
    static constexpr int kMaxBtSeedMinSeeds = 1000;

    // -- ed3k (packmule) -------------------------------------------------------
    //
    // YAML block `ed3k:`, IPC keys `ed3k*`. Consumed by the daemon-only
    // eMule::Ed3k module (EMULE_HAVE_ED3K); core just stores them.

    /// Engine auto-starts. Off by default: opt-in.
    [[nodiscard]] bool ed3kEnabled() const;
    void setEd3kEnabled(bool val);

    /// UDP port of the ed3k node, a socket of its own (not the eD2K UDP one).
    /// 0 in the file = a random free port, picked once at load and saved.
    [[nodiscard]] uint16 ed3kUdpPort() const;
    void setEd3kUdpPort(uint16 val);

    /// eMule's shared files served over ed3k (Ed3kShared); only while ed3k runs. Default on.
    /// YAML only (ed3k.shareFiles), no GUI/IPC.
    [[nodiscard]] bool ed3kShareFiles() const;
    void setEd3kShareFiles(bool val);
    /// Free RAM below this % of total: the ed3k engine keeps only block hashes in use, the rest
    /// is read from disk when needed. 0 = off. Default 20 (ed3k.hashCacheLowRamPercent).
    [[nodiscard]] int ed3kHashCacheLowRamPercent() const;
    void setEd3kHashCacheLowRamPercent(int val);
    /// RAM of the ed3k engine for block hashes of shared files, MiB; idle ones over it are
    /// read from disk again when needed. 0 = auto: 2 % of RAM, 64–512 MiB (ed3k.hashRamMiB).
    [[nodiscard]] int ed3kHashRamMiB() const;
    void setEd3kHashRamMiB(int val);
    static constexpr int kMaxEd3kHashRamMiB = 65536;
    /// RAM of the ed3k engine for the Kad records it stores for other nodes, MiB; over it a
    /// store is answered BUSY. 0 = not chosen yet: the node start sets it by the RAM (256 over
    /// 40 GiB, else 128). Next node start (ed3k.kadStoreMiB, no GUI).
    [[nodiscard]] int ed3kKadStoreMiB() const;
    void setEd3kKadStoreMiB(int val);
    static constexpr int kMaxEd3kKadStoreMiB = 65536;
    /// Full Kad record store: a Store arriving first evicts records of targets far outside
    /// this node's zone (e.g. left behind by an IP change), furthest first; else BUSY. Never
    /// on a timer. Default on. Next node start (ed3k.kadFarEvict, no GUI).
    [[nodiscard]] bool ed3kKadFarEvict() const;
    void setEd3kKadFarEvict(bool val);
    /// alias.md §3 "Deleted file": days volumes deleted after unpacking keep their ALIAS
    /// records out (checked against their network; the age limit is a MAY). Default 365,
    /// 0 = no age limit, -1 = none kept. YAML only (ed3k.deletedFileDays).
    [[nodiscard]] int ed3kDeletedFileDays() const;
    void setEd3kDeletedFileDays(int val);
    // was: static constexpr int kMaxEd3kDeletedFileDays = 365;
    static constexpr int kMaxEd3kDeletedFileDays = 36500;
    /// Recent ed3k room posts kept on disk (rooms/<room>.posts), shown again after a restart.
    /// Default on (ed3k.roomHistoryStore).
    [[nodiscard]] bool ed3kRoomHistoryStore() const;
    void setEd3kRoomHistoryStore(bool val);
    /// This node serves as a room gateway (gateway.md): holds chat rooms for phones that keep
    /// their member keys. Default off; live, no node restart (ed3k.roomGateway).
    [[nodiscard]] bool ed3kRoomGateway() const;
    void setEd3kRoomGateway(bool val);
    /// Zero bits of the Argon2id puzzle a new account solves once at this gateway (gateway.md
    /// §1.1), against spam accounts; +1 doubles the work. 0 = none. Default 10: about 30 s on
    /// a fast computer. Live (ed3k.roomGatewayPuzzleBits).
    [[nodiscard]] int ed3kRoomGatewayPuzzleBits() const;
    void setEd3kRoomGatewayPuzzleBits(int val);
    static constexpr int kDefaultEd3kGatewayPuzzleBits = 10;
    static constexpr int kMaxEd3kGatewayPuzzleBits = 16;
    /// Posts kept per room, in memory and on disk. Default 5000 (ed3k.roomHistoryMax).
    [[nodiscard]] int ed3kRoomHistoryMax() const;
    void setEd3kRoomHistoryMax(int val);
    static constexpr int kMinEd3kRoomHistoryMax = 100;
    static constexpr int kMaxEd3kRoomHistoryMax = 100000;
    /// Disk cache of room media (room.md §2.6), MiB; oldest used dropped beyond. Default 200,
    /// yaml only (ed3k.roomMediaCacheMiB).
    [[nodiscard]] int ed3kRoomMediaCacheMiB() const;
    void setEd3kRoomMediaCacheMiB(int val);
    static constexpr int kMinEd3kRoomMediaCacheMiB = 16;
    static constexpr int kMaxEd3kRoomMediaCacheMiB = 1 << 20;
    /// Media fetched by itself per room and hour; beyond: a click fetches. Default 60, yaml
    /// only (ed3k.roomMediaPerHour); 0 = never by itself.
    [[nodiscard]] int ed3kRoomMediaPerHour() const;
    void setEd3kRoomMediaPerHour(int val);
    /// eD2K downloads also fetch from ed3k peers, dual peers over ed3k (Protocol.md §14.4)
    [[nodiscard]] bool ed3kJointDownloads() const;
    void setEd3kJointDownloads(bool val);
    [[nodiscard]] bool ed3kCandidates() const;
    void setEd3kCandidates(bool val);
    /// Downloads with fewer sources look for candidates. YAML only (`candidateSources`).
    [[nodiscard]] int ed3kCandidateSources() const;
    void setEd3kCandidateSources(int val);
    static constexpr int kMaxEd3kCandidateSources = 100000;
    /// Share of a file proven under both hashes from which a candidate's `ed2k` ALIAS goes out
    /// before the download is complete; 0 = never before. YAML only (`candidateAliasPercent`).
    [[nodiscard]] int ed3kCandidateAliasPercent() const;
    void setEd3kCandidateAliasPercent(int val);

    /// Share Usenet posts over ed3k. Off holds them back (usenet.md §6): no article list,
    /// post set or nzb/nzb-file ALIAS records go out; the members are shared all the same. Default on.
    [[nodiscard]] bool ed3kShareUsenetPosts() const;
    void setEd3kShareUsenetPosts(bool val);
    /// Publish what archives unpacked here hold (hoster.md §6.1): contents manifest and
    /// `b3` SET record per archive; others see the entries before downloading. Default on.
    [[nodiscard]] bool ed3kArchiveContents() const;
    void setEd3kArchiveContents(bool val);
    /// LAN peers' ed3k file data outside the upload/download limits (lan-discovery.md §3
    /// MAY). Default on; off: limits hold for every peer, as eD2K's.
    [[nodiscard]] bool ed3kLanUnlimited() const;
    void setEd3kLanUnlimited(bool val);
    /// Own ed3k sets' folders watched: a changed folder publishes a new version. Default on.
    [[nodiscard]] bool ed3kOwnSetsWatch() const;
    void setEd3kOwnSetsWatch(bool val);
    /// hops.md §1: files of a network's ed3k join (eD2K, BitTorrent, Usenet, hoster) follow the
    /// hiding switch: downloads, shares, set and ALIAS records under the anonymous key while
    /// hiding runs. Off: node key only. BitTorrent and eD2K show this address to their peers
    /// (default off); Usenet and hosters only to the provider (default on).
    [[nodiscard]] bool ed3kAnonEd2k() const;
    void setEd3kAnonEd2k(bool val);
    [[nodiscard]] bool ed3kAnonTorrent() const;
    void setEd3kAnonTorrent(bool val);
    [[nodiscard]] bool ed3kAnonUsenet() const;
    void setEd3kAnonUsenet(bool val);
    [[nodiscard]] bool ed3kAnonHoster() const;
    void setEd3kAnonHoster(bool val);
    /// An ed3k download also joins the torrent, post and hoster links of its sets: ask which
    /// other files of a found set to add too (Extended; off: that file only).
    [[nodiscard]] bool ed3kJoinAskFiles() const;
    void setEd3kJoinAskFiles(bool val);
    /// Those hoster links only at hosters with a premium (or multi-hoster) account.
    [[nodiscard]] bool ed3kJoinPremiumHostersOnly() const;
    void setEd3kJoinPremiumHostersOnly(bool val);

    /// JSON-RPC endpoints of the credit ledger / the chaintube chain (https, or http to
    /// a loopback node); operator n of a call is the n-th. Empty = calls answered failed.
    /// IPC/REST keys `ed3kCreditRpc` / `ed3kChaintubeRpc`: URLs separated by spaces.
    [[nodiscard]] QStringList ed3kCreditRpc() const;
    void setEd3kCreditRpc(const QStringList& urls);
    [[nodiscard]] QStringList ed3kChaintubeRpc() const;
    void setEd3kChaintubeRpc(const QStringList& urls);
    /// "a b c" or an array of strings → the list (empty entries dropped).
    [[nodiscard]] static QStringList rpcUrlList(const QCborValue& value);
    /// Decline lists fetched from these URLs (declined-records.md §2 "Shared lists": the
    /// operator's choice, none by default), merged with decline.txt. YAML ed3k.declineUrls;
    /// set by the Declined records dialog (SetEd3kDeclined 1209).
    [[nodiscard]] QStringList ed3kDeclineUrls() const;
    void setEd3kDeclineUrls(const QStringList& urls);

    /// Optional ed3k extensions turned off at start (socket-modes.md "extensions"), by the
    /// names of their documents (ed3kExtensionNames()). A change restarts the node.
    /// IPC/REST key `ed3kExtOff`: names separated by spaces. Default: none off.
    [[nodiscard]] QStringList ed3kExtOff() const;
    void setEd3kExtOff(const QStringList& names);
    /// The names ed3kExtOff takes: the optional extensions of wire version 1.
    [[nodiscard]] static QStringList ed3kExtensionNames();
    /// LAN discovery (lan-discovery.md) on the local networks. Default off. A change restarts
    /// the node. IPC/REST key `ed3kLan`.
    [[nodiscard]] bool ed3kLan() const;
    void setEd3kLan(bool val);
    /// Operator declares the node open in both families (Protocol.md §9.2 "The first nodes of a
    /// network"): ROUTER without reach tests. For seed nodes only. Default off; a change restarts
    /// the node. IPC/REST key `ed3kForceOpen`.
    [[nodiscard]] bool ed3kForceOpen() const;
    void setEd3kForceOpen(bool val);
    /// eD2K Kad's "UDP open" (tested by other clients) counts as proof for ed3k's IPv4: only
    /// while both use one UDP port and one public endpoint. Live. Default on. IPC/REST
    /// `ed3kKadOpenProof`.
    [[nodiscard]] bool ed3kKadOpenProof() const;
    void setEd3kKadOpenProof(bool val);
    /// While a player waits on an ed3k download (preview, seeking): few block requests per
    /// source, by its rate and the media bitrate, so a seek isn't stuck behind 16 old ranges
    /// (Protocol.md §12.6). YAML `ed3k.playFewRanges` only, no GUI. Default on.
    [[nodiscard]] bool ed3kPlayFewRanges() const;
    void setEd3kPlayFewRanges(bool val);
    /// Dial the index node an eD2K server names (ST_ED3K, ed3k §11) on its own. Default off:
    /// kept only. Live; off again drops a dialled one at a node restart. IPC/REST `ed3kAutoIndexNode`.
    [[nodiscard]] bool ed3kAutoIndexNode() const;
    void setEd3kAutoIndexNode(bool val);
    /// Hiding (hops.md §1), the global switch: new ed3k searches, downloads and shares go under
    /// the anonymous key while on; files keep their key. Default off; live. IPC/REST `ed3kHide`.
    [[nodiscard]] bool ed3kHide() const;
    void setEd3kHide(bool val);
    /// Hiding off this many days (plus 0 to 7 random ones per file): shared files of the
    /// anonymous key go to the node key. 0 = never. YAML `ed3k.hideFallbackDays` only, no GUI.
    /// Default 14.
    [[nodiscard]] int ed3kHideFallbackDays() const;
    void setEd3kHideFallbackDays(int val);
    /// HTTP sources (ws=/wh=) of anonymous downloads through the report proxy alone, never
    /// direct (hops.md §1); without that proxy they are not used. Default off; live. `ed3kAnonHttp`.
    [[nodiscard]] bool ed3kAnonHttp() const;
    void setEd3kAnonHttp(bool val);
    /// Hops 0 to 3 for every use while hiding (0 = deniable, not hidden: hops.md §2.6).
    /// Default 1. `ed3kHops`. Forwarding for others is always on while hiding (§1, §5).
    [[nodiscard]] int ed3kHops() const;
    void setEd3kHops(int val);
    /// Share of the upload limit for others' paths, 1 to 100 %. Default 25. `ed3kHopShare`.
    [[nodiscard]] int ed3kHopShare() const;
    void setEd3kHopShare(int val);
    /// Forward for others' paths also while not hiding (hops.md §5; HOP needs ROUTER or a cone
    /// leaf). Default on; live. IPC/REST `ed3kForward`.
    [[nodiscard]] bool ed3kForward() const;
    void setEd3kForward(bool val);
    /// The proxy share reports under the anonymous key go through (subscription.md §5.3,
    /// ED3K_HTTP_VIA_ANON_REPORT_PROXY), never directly; type 0 = off (no reports there).
    /// Types: PROXYTYPE_SOCKS5, PROXYTYPE_HTTP11.
    [[nodiscard]] int ed3kReportProxyType() const;
    void setEd3kReportProxyType(int val);
    [[nodiscard]] QString ed3kReportProxyHost() const;
    void setEd3kReportProxyHost(const QString& val);
    [[nodiscard]] int ed3kReportProxyPort() const;
    void setEd3kReportProxyPort(int val);
    [[nodiscard]] QString ed3kReportProxyUser() const;
    void setEd3kReportProxyUser(const QString& val);
    [[nodiscard]] QString ed3kReportProxyPassword() const;
    void setEd3kReportProxyPassword(const QString& val);
    /// The report proxy as ProxySettings; useProxy only with a type, host and port.
    [[nodiscard]] ProxySettings ed3kReportProxy() const;
    /// @p type if a report proxy type (SOCKS5, HTTP), else PROXYTYPE_NOPROXY.
    [[nodiscard]] static int reportProxyType(int type);
    /// Node list sources for the first contact (bootstrap.md §3) as `ed3k:nodes?url=…&key=…`
    /// links. IPC/REST key `ed3kNodeLists`: links separated by spaces. Never empty: an empty
    /// value falls back to kDefaultEd3kNodeList (like nodesDatURL).
    [[nodiscard]] QStringList ed3kNodeLists() const;
    void setEd3kNodeLists(const QStringList& links);
    /// The list scripts/publish-ed3k-nodes.sh publishes; key = ED3K_NODELIST_KEY of the publisher.
    static constexpr QLatin1StringView kDefaultEd3kNodeList{
        "ed3k:nodes?url=https%3A%2F%2Femule-qt.org%2Fpub%2Fnodes.ed3knod"
        "&key=davfofchnzlgiiosx4wofu7zdxhaquqqzmwrk5g6v3tz4bgrnn2a"};
    /// Node lists fetched by themselves when too few nodes answer (bootstrap.md §1). Default
    /// on. IPC/REST key `ed3kNodeListAuto`.
    [[nodiscard]] bool ed3kNodeListAuto() const;
    void setEd3kNodeListAuto(bool val);
    /// Age in days a fetched or opened node list may have (bootstrap.md §2); 0 = no limit.
    /// The shipped list has none. Default 30. IPC/REST key `ed3kNodeListMaxAgeDays`.
    [[nodiscard]] int ed3kNodeListMaxAgeDays() const;
    void setEd3kNodeListMaxAgeDays(int days);
    /// Open ed3k connections at most (packmule, local policy); one more closes the one idle
    /// the longest, transfers stay. 0 = no limit. Default 1000. IPC/REST key `ed3kMaxConnections`.
    [[nodiscard]] int ed3kMaxConnections() const;
    void setEd3kMaxConnections(int max);
    /// Sources per ed3k download at most: streams + waits for a turn at a node another
    /// download of ours holds (A4AF). A per-file limit replaces it. 0 = no limit. Default 800.
    /// IPC/REST key `ed3kMaxSourcesPerFile`.
    [[nodiscard]] int ed3kMaxSourcesPerFile() const;
    void setEd3kMaxSourcesPerFile(int max);
    /// eD2K peers with a derived user hash seed ed3k Kad while it has < 10 contacts
    /// (bootstrap.md §1 source 4). Default on. IPC/REST key `ed3kSeedFromEd2k`.
    [[nodiscard]] bool ed3kSeedFromEd2k() const;
    void setEd3kSeedFromEd2k(bool val);
    /// Cache servers (http-source.md §4.1) as the `ed3k:cache?url=…&key=…` links the user
    /// agreed to: credentials (the upload key), AES-encrypted in the YAML like the other
    /// secrets, never logged nor sent over IPC/REST. Default: none.
    [[nodiscard]] QStringList ed3kCacheServers() const;
    void setEd3kCacheServers(const QStringList& links);
    /// TCP port of the local ed3k website server (name.md §6.2, 127.0.0.1 and ::1 only). It
    /// is part of every site's origin: 0 in the file = a random free port, picked once at
    /// load and saved. IPC/REST key `ed3kSitePort`; a change rebinds the server.
    [[nodiscard]] uint16 ed3kSitePort() const;
    void setEd3kSitePort(uint16 val);
    /// Credits (credit.md); see Ed3kCreditPrefs. A change reconfigures the node (no restart).
    [[nodiscard]] Ed3kCreditPrefs ed3kCredit() const;
    void setEd3kCredit(const Ed3kCreditPrefs& val);
    /// One `ed3kCredit*` IPC key into @p c (unknown values keep the field). False: not one.
    static bool applyEd3kCreditKey(Ed3kCreditPrefs& c, const QString& key, const QCborValue& val);
    /// The chaintube chain (chaintube.md §4.2); see Ed3kChainPrefs. A change configures the
    /// running node again (no restart).
    [[nodiscard]] Ed3kChainPrefs ed3kChain() const;
    void setEd3kChain(const Ed3kChainPrefs& val);
    /// One `ed3kChain*` IPC key into @p c (unknown values keep the field). False: not one.
    static bool applyEd3kChainKey(Ed3kChainPrefs& c, const QString& key, const QCborValue& val);
    /// The media server (chaintube.md §5.6); see Ed3kMediaPrefs. A change rebinds it.
    [[nodiscard]] Ed3kMediaPrefs ed3kMedia() const;
    void setEd3kMedia(const Ed3kMediaPrefs& val);
    /// One `ed3kMedia*` IPC key into @p m (unknown values keep the field). False: not one.
    static bool applyEd3kMediaKey(Ed3kMediaPrefs& m, const QString& key, const QCborValue& val);
    /// Hoster links (hoster.md); see Ed3kHosterPrefs. A change reconfigures the join (no restart).
    [[nodiscard]] Ed3kHosterPrefs ed3kHoster() const;
    /// Hoster downloads run: they are allowed and the ed3k node they run on is enabled
    [[nodiscard]] bool hosterDownloadsOn() const;
    /// ed3kHoster().singleTransfer in effect: hoster downloads on
    [[nodiscard]] bool hosterSingleTransferOn() const;
    void setEd3kHoster(const Ed3kHosterPrefs& val);
    /// One `ed3kHoster*` IPC key into @p h. False: not one. An account without a password
    /// keeps the one of the same host and user in @p h.
    static bool applyEd3kHosterKey(Ed3kHosterPrefs& h, const QString& key, const QCborValue& val);

    /// ED2K's current slice of maxDownload(), in KB/s. Runtime only: it is
    /// recomputed twice a second from the live split and never written to
    /// preferences.yml, so a crash cannot leave a user permanently throttled.
    ///
    /// Demand-driven both ways (UsenetSession::computeDownloadSplit): ED2K is
    /// held back only while Usenet is downloading, and only by what Usenet
    /// measurably uses — and Usenet likewise borrows whatever ED2K leaves idle.
    ///
    /// **DownloadQueue::process() must read this, not maxDownload()** — reading
    /// the raw ceiling makes both engines aim at the whole line and the combined
    /// rate lands at roughly double the cap. 0 means unlimited, as it does for
    /// maxDownload(); there is no UNLIMITED sentinel on the download side.
    [[nodiscard]] uint32 maxDownloadForEd2k() const;

    /// Publish ED2K's slice. Negative clears the split, so maxDownloadForEd2k()
    /// falls back to the raw ceiling — which is what must happen when the Usenet
    /// engine stops, or ED2K would stay throttled to its old share forever.
    void setEd2kDownloadBudget(qint64 kbPerSecOrNegative);

    /// ED2K's current slice of the upload line in KB/s, or UNLIMITED. Runtime only,
    /// like the download budget; set by the daemon's BandwidthCoordinator while
    /// BitTorrent uploads. Both upload gates (slot count and throttler) must read
    /// it, or ED2K opens slots for bandwidth it no longer has.
    [[nodiscard]] uint32 ed2kUploadBudget() const;
    /// Negative clears the split.
    void setEd2kUploadBudget(qint64 kbPerSecOrNegative);

    /// How many peers must want the same part before it is worth publishing.
    /// The feature's whole premise is one upload serving many, so the default is
    /// 2; set it to 1 only to exercise the path with a single peer.
    [[nodiscard]] uint32 httpCacheMinClients() const;
    void setHttpCacheMinClients(uint32 val);

    /// TTL requested from the cache server, in seconds.
    [[nodiscard]] uint32 httpCacheChunkTtlSeconds() const;
    void setHttpCacheChunkTtlSeconds(uint32 val);

    /// Ceiling on bytes published per day, so a misconfigured node cannot burn
    /// an operator's quota overnight.
    [[nodiscard]] uint64 httpCacheMaxPublishBytesPerDay() const;
    void setHttpCacheMaxPublishBytesPerDay(uint64 val);

    /// Publish rate cap in KB/s. 0 derives one from the upload limit, so the
    /// offload never starves the ed2k uploads it is meant to relieve.
    [[nodiscard]] uint32 httpCachePublishRateKBs() const;
    void setHttpCachePublishRateKBs(uint32 val);

    [[nodiscard]] uint32 httpCacheMaxConcurrentPublishes() const;
    void setHttpCacheMaxConcurrentPublishes(uint32 val);

    [[nodiscard]] uint32 httpCacheMaxConcurrentFetches() const;
    void setHttpCacheMaxConcurrentFetches(uint32 val);

    // -- Security -------------------------------------------------------------

    [[nodiscard]] uint32 ipFilterLevel() const;
    void setIpFilterLevel(uint32 val);
    /// eD2K ipfilter.dat on/off (MFC had none: an empty list was the off switch)
    [[nodiscard]] bool ipFilterEnabled() const;
    void setIpFilterEnabled(bool val);


    /// ipfilter source for the Security page's "Update from URL".
    /// Never empty: an empty value falls back to kDefaultIpFilterUpdateUrl.
    [[nodiscard]] QString ipFilterUpdateUrl() const;
    void setIpFilterUpdateUrl(const QString& val);

    static constexpr QLatin1StringView kDefaultIpFilterUpdateUrl{
        "https://upd.emule-security.org/ipfilter.zip"};

    /// Check ipFilterUpdateUrl() every ipFilterUpdateDays() days; an unchanged list
    /// (HTTP 304) is not downloaded again.
    [[nodiscard]] bool ipFilterAutoUpdate() const;
    void setIpFilterAutoUpdate(bool val);
    /// 1..365, default 1.
    [[nodiscard]] int ipFilterUpdateDays() const;
    void setIpFilterUpdateDays(int val);
    /// Secs since epoch of the last successful check (download or 304), 0 = never.
    /// Written by the core.
    [[nodiscard]] qint64 ipFilterLastUpdate() const;
    void setIpFilterLastUpdate(qint64 val);

    [[nodiscard]] bool useSafeKad() const;
    void setUseSafeKad(bool val);

    [[nodiscard]] bool useFastKad() const;
    void setUseFastKad(bool val);

    [[nodiscard]] QString appToken() const;
    void setAppToken(const QString& val);

    [[nodiscard]] QString bugReportApiKey() const;
    [[nodiscard]] QString bugReportDomain() const;

    // -- IRC ------------------------------------------------------------------

    [[nodiscard]] QString ircServer() const;
    void setIrcServer(const QString& val);

    [[nodiscard]] QString ircNick() const;
    void setIrcNick(const QString& val);

    [[nodiscard]] bool ircEnableUTF8() const;
    void setIrcEnableUTF8(bool val);
    /// Off: the Status tab shows "Ping? Pong!" for every server ping, as MFC.
    [[nodiscard]] bool ircIgnorePingPong() const;
    void setIrcIgnorePingPong(bool val);
    /// Smileys in IRC text; separate from the Messages page's switch, as in MFC.
    [[nodiscard]] bool ircShowSmileys() const;
    void setIrcShowSmileys(bool val);
    /// CTCP SOUND: play the named file from the sounds folder.
    [[nodiscard]] bool ircPlaySoundEvents() const;
    void setIrcPlaySoundEvents(bool val);

    [[nodiscard]] bool ircUsePerform() const;
    void setIrcUsePerform(bool val);

    [[nodiscard]] QString ircPerformString() const;
    void setIrcPerformString(const QString& val);

    [[nodiscard]] bool ircConnectHelpChannel() const;
    void setIrcConnectHelpChannel(bool val);

    [[nodiscard]] bool ircLoadChannelList() const;
    void setIrcLoadChannelList(bool val);

    [[nodiscard]] bool ircAddTimestamp() const;
    void setIrcAddTimestamp(bool val);

    [[nodiscard]] bool ircIgnoreMiscInfoMessages() const;
    void setIrcIgnoreMiscInfoMessages(bool val);

    [[nodiscard]] bool ircIgnoreJoinMessages() const;
    void setIrcIgnoreJoinMessages(bool val);

    [[nodiscard]] bool ircIgnorePartMessages() const;
    void setIrcIgnorePartMessages(bool val);

    [[nodiscard]] bool ircIgnoreQuitMessages() const;
    void setIrcIgnoreQuitMessages(bool val);

    // eMule's CTCP extensions on IRC: a peer may ask to add us as a friend or send an
    // eD2K link (MFC IRCAcceptLink, IRCAcceptLinkFriends, IRCAllowEmuleAddFriend,
    // IRCIgnoreEmuleAddFriendMsgs, IRCIgnoreEmuleSendLinkMsgs).
    [[nodiscard]] bool ircAcceptLinks() const;
    void setIrcAcceptLinks(bool val);
    [[nodiscard]] bool ircAcceptLinksFriendsOnly() const;
    void setIrcAcceptLinksFriendsOnly(bool val);
    [[nodiscard]] bool ircAllowEmuleAddFriend() const;
    void setIrcAllowEmuleAddFriend(bool val);
    [[nodiscard]] bool ircIgnoreEmuleAddFriendMsgs() const;
    void setIrcIgnoreEmuleAddFriendMsgs(bool val);
    [[nodiscard]] bool ircIgnoreEmuleSendLinkMsgs() const;
    void setIrcIgnoreEmuleSendLinkMsgs(bool val);

    [[nodiscard]] bool ircUseChannelFilter() const;
    void setIrcUseChannelFilter(bool val);

    [[nodiscard]] QString ircChannelFilter() const;
    void setIrcChannelFilter(const QString& val);

    // -- IPC Daemon -----------------------------------------------------------

    [[nodiscard]] bool ipcEnabled() const;
    void setIpcEnabled(bool val);

    [[nodiscard]] uint16 ipcPort() const;
    void setIpcPort(uint16 val);

    [[nodiscard]] QString ipcListenAddress() const;
    void setIpcListenAddress(const QString& val);

    /// The first address the core listens at for an ipc.listenAddress value: "*" =
    /// every interface, both families; "" or a name = loopback; else the literal.
    [[nodiscard]] static QHostAddress ipcBindAddressOf(const QString& value);
    /// Every address the core listens at: ipcBindAddressOf(), for a name followed by
    /// all its own addresses, temporary IPv6 ones only with ipcListenTemporaryIpv6()
    /// (DNS, up to OwnAddress::kLookupTimeoutMs).
    /// nullopt = the lookup timed out.
    [[nodiscard]] static std::optional<QList<QHostAddress>> ipcBindAddressesOf(const QString& value);
    /// Where a client on this machine dials a core listening at @p value: a wildcard
    /// ("*", 0.0.0.0, ::), "" or a name over loopback.
    [[nodiscard]] static QString ipcDialHostOf(const QString& value);
    /// The OS refuses TCP @p port on ipcBindAddressOf(@p host) for access, not use:
    /// a Windows excluded range (Hyper-V, WSL2, Docker), a privileged port.
    [[nodiscard]] static bool ipcPortReserved(const QString& host, uint16 port);
    /// A port the IPC server can listen on at @p host: the 300 after @p from first,
    /// then random (Windows reserves blocks of 100). Never one of @p avoid. 0 = none.
    [[nodiscard]] static uint16 freeIpcPort(const QString& host, uint16 from,
                                            const QList<uint16>& avoid);
    /// ipc.port saved in the preferences file @p filePath; 0 = none or unreadable.
    [[nodiscard]] static uint16 savedIpcPort(const QString& filePath);

    /// Path to emulecored binary. Empty = search next to GUI executable.
    [[nodiscard]] QString ipcDaemonPath() const;
    void setIpcDaemonPath(const QString& val);

    /// Remote IPC polling interval in milliseconds (default 1500).
    [[nodiscard]] int ipcRemotePollingMs() const;
    void setIpcRemotePollingMs(int val);

    /// ipc.listenRecheckMinutes: a name listen value is looked up again this often
    /// (default 60, 0 = only on adapter or host name changes). No UI.
    [[nodiscard]] int ipcListenRecheckMinutes() const;
    /// ipc.listenTemporaryIpv6: a name listen value also binds RFC 4941 temporary IPv6
    /// addresses (default off: they rotate). No UI.
    [[nodiscard]] bool ipcListenTemporaryIpv6() const;
    void setIpcListenTemporaryIpv6(bool val);

    /// IPC authentication tokens (array for future multi-token support).
    [[nodiscard]] QStringList ipcTokens() const;
    void setIpcTokens(const QStringList& val);

    /// ipc.tunnel: paired phones reach IPC over the ed3k tunnel (ALPN emuleqt-ipc/1,
    /// libs/qDonkey/docs/ed3k-tunnel.md). Default on; listened only while a phone is paired
    /// or a pair secret is out.
    [[nodiscard]] bool ipcTunnel() const;
    void setIpcTunnel(bool val);
    /// ipc.upnp: map the IPC port by UPnP/NAT-PMP/PCP (needs enableUPnP and a listen address
    /// beyond loopback). Default off: TLS and the token guard it, but it opens the core to
    /// the Internet. Set over IPC (phone app), not by REST.
    [[nodiscard]] bool ipcUPnP() const;
    void setIpcUPnP(bool val);
    /// ipc.tunnelPeers: paired phones, "<node id 32 hex> <name>" each.
    [[nodiscard]] QStringList ipcTunnelPeers() const;
    void setIpcTunnelPeers(const QStringList& val);

    // -- Web Server -----------------------------------------------------------

    [[nodiscard]] bool webServerEnabled() const;
    void setWebServerEnabled(bool val);

    [[nodiscard]] uint16 webServerPort() const;
    void setWebServerPort(uint16 val);

    [[nodiscard]] QString webServerApiKey() const;
    void setWebServerApiKey(const QString& val);

    [[nodiscard]] QString webServerListenAddress() const;
    void setWebServerListenAddress(const QString& val);

    [[nodiscard]] bool webServerRestApiEnabled() const;
    void setWebServerRestApiEnabled(bool val);

    /// The MCP endpoint (/mcp) for LLM clients. Its own switch: on or off whatever
    /// the REST API is set to. Same port and API key.
    [[nodiscard]] bool webServerMcpEnabled() const;
    void setWebServerMcpEnabled(bool val);

    /// MCP offers only tools that change nothing.
    [[nodiscard]] bool webServerMcpReadOnly() const;
    void setWebServerMcpReadOnly(bool val);

    [[nodiscard]] bool webServerGzipEnabled() const;
    void setWebServerGzipEnabled(bool val);

    /// Sonarr/Radarr bridge: qBittorrent API (/api/v2) and Torznab (/torznab/api) on
    /// the web server port, password / apikey = webServerApiKey.
    [[nodiscard]] bool arrApiEnabled() const;
    void setArrApiEnabled(bool val);
    /// Arr instances polled for Wanted > Missing (synthetic Torznab RSS).
    [[nodiscard]] QList<ArrInstance> arrInstances() const;
    void setArrInstances(const QList<ArrInstance>& val);
    /// Minutes between Wanted polls; 0 = no synthetic feed.
    [[nodiscard]] int arrWantedPollMinutes() const;
    void setArrWantedPollMinutes(int val);
    /// How long a Torznab search waits for eD2K/Kad results.
    [[nodiscard]] int arrSearchWaitSeconds() const;
    void setArrSearchWaitSeconds(int val);

    /// Gluetun control server: forwarded VPN port -> eD2K or BitTorrent port.
    [[nodiscard]] bool gluetunEnabled() const;
    void setGluetunEnabled(bool val);
    [[nodiscard]] QString gluetunUrl() const;
    void setGluetunUrl(const QString& val);
    [[nodiscard]] QString gluetunApiKey() const;
    void setGluetunApiKey(const QString& val);
    /// "ed2k" (TCP + UDP) or "bt"
    [[nodiscard]] QString gluetunPortTarget() const;
    void setGluetunPortTarget(const QString& val);

    /// Origins allowed to call the REST API from a browser. Empty = no CORS.
    [[nodiscard]] QStringList webServerCorsAllowedOrigins() const;
    void setWebServerCorsAllowedOrigins(const QStringList& val);

    /// The website's API playground (emule-qt.org/pub/api/) may call the REST API: its
    /// origin is on corsAllowedOrigins. Setting it leaves the other origins alone.
    [[nodiscard]] bool webServerWebsitePlayground() const;
    void setWebServerWebsitePlayground(bool val);

    [[nodiscard]] bool webServerUPnP() const;
    void setWebServerUPnP(bool val);

    [[nodiscard]] QString webServerTemplatePath() const;
    void setWebServerTemplatePath(const QString& val);

    [[nodiscard]] int webServerSessionTimeout() const;
    void setWebServerSessionTimeout(int val);

    [[nodiscard]] bool webServerHttpsEnabled() const;
    void setWebServerHttpsEnabled(bool val);

    [[nodiscard]] QString webServerCertPath() const;
    void setWebServerCertPath(const QString& val);

    [[nodiscard]] QString webServerKeyPath() const;
    void setWebServerKeyPath(const QString& val);

    /// Stored as `pbkdf2$…` (crypto/SecretCompare.h). The setter takes that or
    /// the SHA-256 hex the GUI sends, which it wraps. Not in toIpcMap().
    [[nodiscard]] QString webServerAdminPassword() const;
    void setWebServerAdminPassword(const QString& val);

    [[nodiscard]] bool webServerAdminAllowHiLevFunc() const;
    void setWebServerAdminAllowHiLevFunc(bool val);

    [[nodiscard]] bool webServerGuestEnabled() const;
    void setWebServerGuestEnabled(bool val);

    /// Same format as webServerAdminPassword().
    [[nodiscard]] QString webServerGuestPassword() const;
    void setWebServerGuestPassword(const QString& val);

    // -- Scheduler ------------------------------------------------------------

    [[nodiscard]] bool schedulerEnabled() const;
    void setSchedulerEnabled(bool val);

    // -- Kademlia -------------------------------------------------------------

    [[nodiscard]] bool kadEnabled() const;
    /// Kad runs over the client UDP port: without one it stays off
    /// (MFC GetNetworkKademlia()).
    [[nodiscard]] bool kadUsable() const { return kadEnabled() && udpPort() != 0; }
    void setKadEnabled(bool val);

    [[nodiscard]] uint32 kadUDPKey() const;
    void setKadUDPKey(uint32 val);

    /// nodes.dat source for the Kad panel's bootstrap-from-URL.
    /// Never empty: an empty value falls back to kDefaultNodesDatURL.
    [[nodiscard]] QString nodesDatURL() const;
    void setNodesDatURL(const QString& val);

    static constexpr QLatin1StringView kDefaultNodesDatURL{
        "https://upd.emule-security.org/nodes.dat"};

    // Cached Kad notes-search filenames/comments on the File Details page (core-only).
    [[nodiscard]] int kadFileNameExpiryDays() const;
    void setKadFileNameExpiryDays(int val);

    [[nodiscard]] int kadFileNameMaxCount() const;
    void setKadFileNameMaxCount(int val);

    // -- Connection -----------------------------------------------------------

    [[nodiscard]] uint16 maxConsPerFive() const;
    void setMaxConsPerFive(uint16 val);

    [[nodiscard]] bool showOverhead() const;
    void setShowOverhead(bool val);

    // -- Server management (extended) -----------------------------------------

    [[nodiscard]] bool addServersFromClients() const;
    void setAddServersFromClients(bool val);

    [[nodiscard]] bool filterServerByIP() const;
    void setFilterServerByIP(bool val);

    [[nodiscard]] uint32 deadServerRetries() const;
    void setDeadServerRetries(uint32 val);

    /// Remove a server once disabled as dead, instead of keeping it greyed (#161).
    [[nodiscard]] bool removeDeadServers() const;
    void setRemoveDeadServers(bool val);

    /// Days a removed dead server is refused when announced again. YAML-only, 0 = no block.
    [[nodiscard]] uint32 deadServerBlockDays() const;
    /// files.staleRecordDays (YAML-only): known.met / sharedfiles.dat cleanup age, 0 = off
    [[nodiscard]] uint32 staleRecordDays() const;
    /// files.upgradeSharedFiles (YAML-only): files shared by an older build are read again in the
    /// background when an update needs it (SharedFileUpgrade)
    [[nodiscard]] bool upgradeSharedFiles() const;
    void setUpgradeSharedFiles(bool val);
    /// files.ownVolumeFolders (YAML-only): folders that count as their own drive for hashing
    /// and upload reads, polled like network shares (cloud drive mounted into a folder)
    [[nodiscard]] QStringList ownVolumeFolders() const;
    void setDeadServerBlockDays(uint32 val);

    /// Servers that must send catalogue rows before a global UDP search declines them
    /// from the rest (SRVCAP_UDP_NO_META); 0 = never. YAML-only, no UI.
    [[nodiscard]] uint32 globalSearchCatalogueServers() const;
    void setGlobalSearchCatalogueServers(uint32 val);

    /// Files after which a global UDP search stops asking further servers; 0 = ask all.
    /// Default 2000. Options › Server.
    static constexpr uint32 kGlobalSearchMaxFilesLimit = 100'000;
    [[nodiscard]] uint32 globalSearchMaxFiles() const;
    void setGlobalSearchMaxFiles(uint32 val);

    [[nodiscard]] bool autoUpdateServerList() const;
    void setAutoUpdateServerList(bool val);

    /// server.met sources (MFC addresses.dat): the Servers panel drop-down and the
    /// startup auto-update, which tries them in order until one works.
    /// Never empty: an empty list falls back to defaultServerListURLs().
    [[nodiscard]] QStringList serverListURLs() const;
    void setServerListURLs(const QStringList& val);
    [[nodiscard]] static QStringList defaultServerListURLs();
    /// The only default before the list (v0.8.19 and older), saved in every profile.
    static constexpr QLatin1StringView kOldDefaultServerListURL{
        "https://upd.emule-security.org/server.met"};

    [[nodiscard]] bool smartLowIdCheck() const;
    void setSmartLowIdCheck(bool val);

    /// #156: watch for the port opening while LowID / Kad firewalled.
    [[nodiscard]] bool reachabilityWatch() const;
    void setReachabilityWatch(bool val);
    /// Epoch s of the last HighID or Kad TCP open; 0 = never.
    [[nodiscard]] int64 lastHighIdAt() const;
    void setLastHighIdAt(int64 epochSecs);

    [[nodiscard]] bool manualServerHighPriority() const;
    void setManualServerHighPriority(bool val);

    // -- Network modes --------------------------------------------------------

    [[nodiscard]] bool networkED2K() const;
    void setNetworkED2K(bool val);
    /// Hard off for eD2K: drops every eD2K TCP/UDP packet, no server/Kad/peer connects.
    /// ed3k on a shared UDP port keeps working.
    [[nodiscard]] bool disableEd2k() const;
    void setDisableEd2k(bool val);

    // -- Chat / Messages ------------------------------------------------------

    [[nodiscard]] bool msgOnlyFriends() const;
    void setMsgOnlyFriends(bool val);

    [[nodiscard]] bool msgSecure() const;
    void setMsgSecure(bool val);

    [[nodiscard]] bool useChatCaptchas() const;
    void setUseChatCaptchas(bool val);

    [[nodiscard]] bool enableSpamFilter() const;
    void setEnableSpamFilter(bool val);

    [[nodiscard]] QString messageFilter() const;
    void setMessageFilter(const QString& val);

    [[nodiscard]] QString commentFilter() const;
    void setCommentFilter(const QString& val);

    [[nodiscard]] bool showSmileys() const;
    void setShowSmileys(bool val);

    /// Chats (friends, IRC, ed3k rooms): what a new message does while not on screen.
    enum ChatAlert : int { ChatAlertNever = 0, ChatAlertMention = 1, ChatAlertAll = 2 };
    [[nodiscard]] bool chatSound() const;
    void setChatSound(bool val);
    [[nodiscard]] int chatAlert() const;
    void setChatAlert(int val);
    [[nodiscard]] bool chatUnreadBadge() const;
    void setChatUnreadBadge(bool val);
    /// chats: http(s)/www/ftp clickable too; off: only ed2k, ed3k and magnet links
    [[nodiscard]] bool chatWebLinks() const;
    void setChatWebLinks(bool val);
    /// ed3k room moderators marked by a gold star; off: the IRC "@"
    [[nodiscard]] bool chatModStar() const;
    void setChatModStar(bool val);
    /// ed3k room members may invite us to a private chat (room.md §2.7); default off
    [[nodiscard]] bool chatRoomPrivateMessages() const;
    void setChatRoomPrivateMessages(bool val);
    /// ed3k room images (and videos, chatRoomVideos) fetched and shown in the chat; off: a
    /// file line, a click fetches
    [[nodiscard]] bool chatRoomMedia() const;
    void setChatRoomMedia(bool val);
    /// room videos fetched by themselves too (played muted); default off
    [[nodiscard]] bool chatRoomVideos() const;
    void setChatRoomVideos(bool val);

    [[nodiscard]] bool indicateRatings() const;
    void setIndicateRatings(bool val);

    // -- Security (extended) --------------------------------------------------

    [[nodiscard]] bool useSecureIdent() const;
    void setUseSecureIdent(bool val);

    /// specialdlp anti-leecher checks (eMule Xtreme DLP port).
    [[nodiscard]] bool antiLeecher() const;
    void setAntiLeecher(bool val);
    /// Anti-leecher level: 0 lite, 1 strict, 2 strict + Chinese (VeryCD/easyMule).
    [[nodiscard]] int antiLeecherLevel() const;
    void setAntiLeecherLevel(int val);
    /// specialdlp rule variant derived from the level, SDLP_VARIANT_*.
    [[nodiscard]] int antiLeecherVariant() const;
    /// Soft hits (mod/user soft, md4 tag) reduce the score instead of banning; lite only.
    [[nodiscard]] bool antiLeecherSoftReduceScore() const;
    /// Behaviour score per user hash (ClientAnalyzer), times the credit ratio. Off by default.
    [[nodiscard]] bool clientAnalyzer() const;
    void setClientAnalyzer(bool val);

    // -- Shared file visibility -----------------------------------------------

    /// Who can browse our shared files: 0=nobody, 1=friends, 2=everybody.
    [[nodiscard]] int viewSharedFilesAccess() const;
    void setViewSharedFilesAccess(int val);
    /// The same for the ed3k node (browse.md): 0=nobody, 1=friends (default), 2=everybody. Live.
    [[nodiscard]] int ed3kBrowseAccess() const;
    void setEd3kBrowseAccess(int val);
    /// The ed3k list also shows files shared under the anonymous key: ties them to this node.
    /// Default off; live.
    [[nodiscard]] bool ed3kBrowseAnon() const;
    void setEd3kBrowseAnon(bool val);

    // -- Download behavior ----------------------------------------------------

    [[nodiscard]] bool autoDownloadPriority() const;
    void setAutoDownloadPriority(bool val);

    [[nodiscard]] bool addNewFilesPaused() const;
    void setAddNewFilesPaused(bool val);

    /// Save/Load Sources — write each download's best sources to a MorphXT-compatible
    /// `<TempDir>/Source Lists/*.txtsrc` and restore them on the next run.
    [[nodiscard]] bool useSaveLoadSources() const;
    void setUseSaveLoadSources(bool val);

    /// Upload Queue Storage — write the top waiting uploaders to
    /// `<ConfigDir>/uploadqueue.met` and restore their queue positions on the next run.
    [[nodiscard]] bool rememberUploadQueue() const;
    void setRememberUploadQueue(bool val);

    // -- Disk space -----------------------------------------------------------

    [[nodiscard]] bool checkDiskspace() const;
    void setCheckDiskspace(bool val);

    [[nodiscard]] uint64 minFreeDiskSpace() const;
    void setMinFreeDiskSpace(uint64 val);

    // -- Search ---------------------------------------------------------------

    [[nodiscard]] bool enableSearchResultFilter() const;
    void setEnableSearchResultFilter(bool val);

    // Our public IP lives on AppContext (theApp.publicIP()), not here: it is
    // session state that must be re-derived each run, and it has a Kad source
    // that Preferences cannot reach. Persisting it made hasValidUDPKey() match
    // server UDP keys issued for an IP we no longer hold. MFC keeps it on
    // CemuleApp for the same reason.

    // -- GUI (General page) ---------------------------------------------------

    [[nodiscard]] bool promptOnExit() const;
    void setPromptOnExit(bool val);

    [[nodiscard]] bool startMinimized() const;
    void setStartMinimized(bool val);

    [[nodiscard]] bool showSplashScreen() const;
    void setShowSplashScreen(bool val);

    [[nodiscard]] QString language() const;
    void setLanguage(const QString& val);

    [[nodiscard]] bool enableOnlineSignature() const;
    void setEnableOnlineSignature(bool val);

    [[nodiscard]] bool enableMiniMule() const;
    void setEnableMiniMule(bool val);

    [[nodiscard]] bool preventStandby() const;
    void setPreventStandby(bool val);

    [[nodiscard]] bool startWithOS() const;
    void setStartWithOS(bool val);

    [[nodiscard]] uint32 startVersion() const;
    void setStartVersion(uint32 val);

    /// YAML only (general: newerPeersNotice): hint when ed3k nodes run a newer eMule Qt
    /// and no version check worked for 30 days. Sends nothing.
    [[nodiscard]] bool newerPeersNotice() const;

    [[nodiscard]] bool versionCheckEnabled() const;
    void setVersionCheckEnabled(bool val);

    [[nodiscard]] int versionCheckDays() const;
    void setVersionCheckDays(int val);
    // The timestamp of the last check lives in UiState, not here: the daemon owns
    // preferences.yml but never runs a check, so only the GUI can record one.

    [[nodiscard]] bool bringToFrontOnLinkClick() const;
    void setBringToFrontOnLinkClick(bool val);

    // -- GUI (Display page) ---------------------------------------------------

    [[nodiscard]] int depth3D() const;
    void setDepth3D(int val);

    [[nodiscard]] int tooltipDelay() const;
    void setTooltipDelay(int val);

    [[nodiscard]] bool minimizeToTray() const;
    void setMinimizeToTray(bool val);

    /// Tray icon shown at all; off disables minimize/close/start to tray.
    [[nodiscard]] bool showTrayIcon() const;
    void setShowTrayIcon(bool val);

    /// Close button hides to the tray instead of quitting. Tray Exit / Cmd+Q still quit.
    [[nodiscard]] bool closeToTray() const;
    void setCloseToTray(bool val);

    /// Santa hat on the tray and app icons Dec 20-31. YAML only (display.xmasIcons), no GUI/IPC.
    [[nodiscard]] bool xmasIcons() const;
    void setXmasIcons(bool val);

    [[nodiscard]] bool transferDoubleClick() const;
    void setTransferDoubleClick(bool val);

    [[nodiscard]] bool showDwlPercentage() const;
    void setShowDwlPercentage(bool val);
    /// Display > download bar: 0 MFC chunks, 1 + MorphXT part detail
    /// (unfinished part data, boundary dots), 2 simple linear bar (GUI enum DownloadBarMode).
    [[nodiscard]] int downloadBarMode() const;
    void setDownloadBarMode(int val);
    /// Display > Obtained Parts of the upload lists as one plain bar with its percentage.
    [[nodiscard]] bool simpleUploadBar() const;
    void setSimpleUploadBar(bool val);
    /// Display > Networks columns of all lists: names instead of icons.
    [[nodiscard]] bool showNetworkNames() const;
    void setShowNetworkNames(bool val);
    /// Display > date format (DateFormatMode): 0 OS locale, 1 language, 2 ISO. The GUI
    /// keeps its own copy in uistate.yml and sends it here for the web interface (#250).
    [[nodiscard]] int dateFormat() const;
    void setDateFormat(int val);
    /// Downloads with a transferring source, and those sources (A4AF rows too), in bold.
    [[nodiscard]] bool showActiveDownloadsBold() const;
    void setShowActiveDownloadsBold(bool val);

    [[nodiscard]] bool showRatesInTitle() const;
    void setShowRatesInTitle(bool val);

    /// Free space of the current window's save folder in the status bar (#165)
    [[nodiscard]] bool showStatusBarFreeSpace() const;
    void setShowStatusBarFreeSpace(bool val);

    /// Session download/upload totals of all networks in the status bar (#223)
    [[nodiscard]] bool showStatusBarSessionTotals() const;
    void setShowStatusBarSessionTotals(bool val);

    /// YAML only (display.statusMessageSecs): the status bar's left message is removed after
    /// this many seconds, its room goes to the other panes; 0 = stays
    [[nodiscard]] int statusMessageSecs() const;

    [[nodiscard]] bool showCatTabInfos() const;
    void setShowCatTabInfos(bool val);

    /// More categories than this: the rest leaves the tab bar for a drop-down list of all.
    /// 0 = every category is a tab
    static constexpr int kDefaultCategoryTabLimit = 8;
    [[nodiscard]] int categoryTabLimit() const;
    void setCategoryTabLimit(int val);

    /// The drop-down list indents "TV/Anime" below "TV"
    [[nodiscard]] bool categoryListGroups() const;
    void setCategoryListGroups(bool val);
    /// YAML only (display.categoryGroupSeparators): what splits a name into group and rest.
    /// Blanks count (" - " leaves "tv-sonarr" alone); an empty list = no groups
    [[nodiscard]] QStringList categoryGroupSeparators() const;
    [[nodiscard]] static QStringList defaultCategoryGroupSeparators();

    [[nodiscard]] bool autoRemoveFinishedDownloads() const;
    void setAutoRemoveFinishedDownloads(bool val);

    [[nodiscard]] bool showTransToolbar() const;
    void setShowTransToolbar(bool val);

    [[nodiscard]] bool showSpeedGraph() const;
    void setShowSpeedGraph(bool val);

    [[nodiscard]] uint32 speedGraphTimeRangeMin() const;
    void setSpeedGraphTimeRangeMin(uint32 val);

    [[nodiscard]] bool storeSearches() const;
    void setStoreSearches(bool val);

    [[nodiscard]] bool disableKnownClientList() const;
    void setDisableKnownClientList(bool val);

    [[nodiscard]] bool disableQueueList() const;
    void setDisableQueueList(bool val);

    [[nodiscard]] bool useAutoCompletion() const;
    void setUseAutoCompletion(bool val);

    [[nodiscard]] bool useOriginalIcons() const;
    void setUseOriginalIcons(bool val);

    // -- IP2Country (MaxMind GeoLite2 / DB-IP download) -------------------------

    /// GeoIpSource as int: 0 = MaxMind GeoLite2 (default), 1 = DB-IP Country Lite
    [[nodiscard]] int geoIpSource() const;
    void setGeoIpSource(int val);

    [[nodiscard]] QString geoIpAccountId() const;
    void setGeoIpAccountId(const QString& val);

    [[nodiscard]] QString geoIpLicenseKey() const;
    void setGeoIpLicenseKey(const QString& val);

    [[nodiscard]] bool geoIpAutoUpdate() const;
    void setGeoIpAutoUpdate(bool val);

    [[nodiscard]] qint64 geoIpLastCheck() const;
    void setGeoIpLastCheck(qint64 val);

    // -- Conditional downloads ------------------------------------------------

    /// ETag / Last-Modified of the last automatic download for @p key ("ipfilter",
    /// "servermet"); empty when they were stored for a different @p url.
    [[nodiscard]] HttpValidators downloadValidators(const QString& key, const QString& url) const;
    /// Empty @p validators forgets the entry.
    void setDownloadValidators(const QString& key, const QString& url,
                               const HttpValidators& validators);

    [[nodiscard]] QString logFont() const;
    void setLogFont(const QString& val);

    // -- GUI (Files page) -----------------------------------------------------

    [[nodiscard]] bool watchClipboard4ED2KLinks() const;
    void setWatchClipboard4ED2KLinks(bool val);

    [[nodiscard]] bool useAdvancedCalcRemainingTime() const;
    void setUseAdvancedCalcRemainingTime(bool val);

    [[nodiscard]] QString videoPlayerCommand() const;
    void setVideoPlayerCommand(const QString& val);

    [[nodiscard]] QString videoPlayerArgs() const;
    void setVideoPlayerArgs(const QString& val);

    [[nodiscard]] bool autoCleanupFilenames() const;
    void setAutoCleanupFilenames(bool val);
    /// '|'-separated substrings the auto cleanup strips from a new download's name.
    [[nodiscard]] QString filenameCleanups() const;
    void setFilenameCleanups(const QString& val);
    /// Mass Rename "Simple cleanup" settings (massrename::SimpleCleanupOptions).
    [[nodiscard]] int simpleCleanupOptions() const;
    void setSimpleCleanupOptions(int val);
    [[nodiscard]] QString simpleCleanupSearch() const;
    void setSimpleCleanupSearch(const QString& val);
    [[nodiscard]] QString simpleCleanupReplace() const;
    void setSimpleCleanupReplace(const QString& val);
    [[nodiscard]] QStringList simpleCleanupSearchChars() const;
    void setSimpleCleanupSearchChars(const QStringList& val);
    [[nodiscard]] QStringList simpleCleanupReplaceChars() const;
    void setSimpleCleanupReplaceChars(const QStringList& val);

    // -- Notifications (GUI-side) --------------------------------------------

    [[nodiscard]] int notifySoundType() const;       // 0=noSound, 1=soundFile, 2=speech
    void setNotifySoundType(int val);
    [[nodiscard]] QString notifySoundFile() const;
    void setNotifySoundFile(const QString& val);

    // -- Notifications (daemon-side triggers + email) -------------------------

    [[nodiscard]] bool notifyOnLog() const;
    void setNotifyOnLog(bool val);
    [[nodiscard]] bool notifyOnChat() const;
    void setNotifyOnChat(bool val);
    [[nodiscard]] bool notifyOnChatMsg() const;
    void setNotifyOnChatMsg(bool val);
    [[nodiscard]] bool notifyOnDownloadAdded() const;
    void setNotifyOnDownloadAdded(bool val);
    [[nodiscard]] bool notifyOnDownloadFinished() const;
    void setNotifyOnDownloadFinished(bool val);
    /// Click on a "Download finished" pop-up opens the file (local core only)
    [[nodiscard]] bool notifyOpenFinishedOnClick() const;
    void setNotifyOpenFinishedOnClick(bool val);
    [[nodiscard]] bool notifyOnNewVersion() const;
    void setNotifyOnNewVersion(bool val);
    [[nodiscard]] bool notifyOnUrgent() const;
    void setNotifyOnUrgent(bool val);
    [[nodiscard]] bool notifyEmailEnabled() const;
    void setNotifyEmailEnabled(bool val);
    [[nodiscard]] QString notifyEmailSmtpServer() const;
    void setNotifyEmailSmtpServer(const QString& val);
    [[nodiscard]] uint16 notifyEmailSmtpPort() const;
    void setNotifyEmailSmtpPort(uint16 val);
    [[nodiscard]] int notifyEmailSmtpAuth() const;
    void setNotifyEmailSmtpAuth(int val);
    /// SmtpSecurity: 0 none, 1 SSL/TLS, 2 STARTTLS.
    [[nodiscard]] int notifyEmailSmtpSecurity() const;
    void setNotifyEmailSmtpSecurity(int val);
    [[nodiscard]] QString notifyEmailSmtpUser() const;
    void setNotifyEmailSmtpUser(const QString& val);
    [[nodiscard]] QString notifyEmailSmtpPassword() const;
    void setNotifyEmailSmtpPassword(const QString& val);
    [[nodiscard]] QString notifyEmailRecipient() const;
    void setNotifyEmailRecipient(const QString& val);
    [[nodiscard]] QString notifyEmailSender() const;
    void setNotifyEmailSender(const QString& val);

    // -- IPC sync -------------------------------------------------------------

    /// Overwrite all daemon-owned settings from the CBOR map returned by the
    /// daemon's GetPreferences IPC response.  Called once at IPC connect time
    /// so the GUI's thePrefs always reflects live daemon values.
    void updateFromCbor(const QCborMap& prefs);

    /// The daemon-owned settings exactly as GetPreferences sends them. The Options
    /// dialog's offline path reads the same map, so neither path misses a key.
    [[nodiscard]] QCborMap toIpcMap() const;

    // -- Factory methods (bridge to existing config structs) -------------------

    /// Build an ObfuscationConfig from current encryption + general settings.
    [[nodiscard]] ObfuscationConfig obfuscationConfig() const;

    /// Build a ProxySettings struct from current proxy settings.
    [[nodiscard]] ProxySettings proxySettings() const;

    /// proxySettings(), switched off unless usenetUseProxy(). The one answer to
    /// "which route does a news-server connection take", for downloads and the
    /// Test button alike.
    [[nodiscard]] ProxySettings usenetProxySettings() const;

    // -- Static utilities -----------------------------------------------------

    /// A port in @p lo..@p hi that @p isFree accepts (some port after 50 refusals).
    [[nodiscard]] static uint16 randomPort(const std::function<bool(uint16)>& isFree,
                                           uint16 lo = 4096, uint16 hi = 65095);
    /// Generate a random TCP port in [4096, 65095].
    [[nodiscard]] static uint16 randomTCPPort();

    /// Generate a random UDP port in [4096, 65095].
    [[nodiscard]] static uint16 randomUDPPort();

    /// Nothing else listens on TCP / UDP @p port, on the wildcard or the IPv4 one.
    [[nodiscard]] static bool tcpPortFree(uint16 port);
    [[nodiscard]] static bool udpPortFree(uint16 port);

    /// Generate a 16-byte user hash with eMule markers at [5]=14 and [14]=111.
    [[nodiscard]] static std::array<uint8, 16> generateUserHash();

    /// A random port free for both TCP and UDP: eD2K TCP, UDP and ed3k on one number.
    [[nodiscard]] static uint16 randomSharedPort();

    /// The user hash of a new identity: derived from the ed3k node ID (ed3k Protocol.md
    /// §14.2). Set by the daemon before load(); unset or nullopt = random (generateUserHash).
    using UserHashSource = std::function<std::optional<std::array<uint8, 16>>()>;
    static void setUserHashSource(UserHashSource source);
    /// That source's hash; nullopt when unset or it fails (no random fallback).
    [[nodiscard]] static std::optional<std::array<uint8, 16>> derivedUserHash();
    /// The GUI: a new config gets no user hash here; the core mints it (with the source above).
    static void setDeferUserHash(bool defer);

    /// Generate a 32-char hex REST API key (128-bit random).
    [[nodiscard]] static QString generateApiKey();

private:
    struct Data;

    // Thread-safe accessors for trivial preference fields. Defined in the .cpp
    // where Data is complete; all instantiations live in that single TU, so the
    // Data layout stays fully encapsulated. Locking lives here in one place.
    template<class T> [[nodiscard]] T get(T Data::*member) const;
    template<class T> void           set(T Data::*member, const T& value);
    /// Stored field, or its scheduler override when one is set
    template<class T> [[nodiscard]] T getScheduled(T Data::*member,
                                                   std::optional<T> ScheduledLimits::*over) const;

    /// Visit every field a statistics reset clears — the cumulative counters plus
    /// the six cumulative rate records — as (key, reference) pairs. Reset, backup
    /// and restore all walk this, so the field list exists in exactly one place.
    /// @p D is Data or const Data, so one walk serves both the mutating visitors
    /// and the const one.
    template<class D, class F> static void forEachCumulativeStat(D& d, F&& f);
    /// Visit the all-time records, which a reset leaves alone and a restore merges
    /// with max() so a record set after the reset is not thrown away (MFC's
    /// "Smart Load For Restores", srchybrid/Preferences.cpp:1299).
    template<class D, class F> static void forEachStatRecord(D& d, F&& f);

    /// Write the cumulative block of @p d to @p filePath. Caller holds the lock.
    static bool writeStatsBackup(const Data& d, const QString& filePath);

    /// Apply the `--config` override to a stored config directory. Shared by
    /// configDir() and by the lock-free paths below, so the override rule lives
    /// in one place.
    [[nodiscard]] static QString resolveConfigDir(const QString& stored);

    /// The lock-free core of isShareableDirectory(). Takes the three
    /// directories it judges against so code that already holds the lock — the
    /// YAML loader — can ask the same question without deadlocking on the
    /// non-recursive QReadWriteLock.
    [[nodiscard]] static bool isShareableDirectory(const QString& dir,
                                                  const QString& configDir,
                                                  const QString& incomingDir,
                                                  const QStringList& tempDirs);

    /// Empty unless @p dir is a usable watch folder. Refuses one that sits at or
    /// below the config, incoming or temp trees — see the implementation for why
    /// this is containment where isShareableDirectory() is equality.
    /// Drop invalid and duplicate feeds, clamp the interval to its floor, and cap
    /// the list. Shared by setIndexerFeeds() and the YAML loader — a hand-edited
    /// file is exactly as capable of writing nonsense as an IPC client is.
    [[nodiscard]] static QList<IndexerFeed> sanitizeFeeds(const QList<IndexerFeed>& feeds);

    /// Drop unusable news servers, hold each field to its range, mint missing account
    /// ids, cap the list. Shared by setUsenetServers() and the YAML loader.
    [[nodiscard]] static QList<NewsServer> sanitizeUsenetServers(const QList<NewsServer>& servers);

    /// Drop unusable and duplicate indexers, cap the list. Shared by setIndexers() and
    /// the YAML loader.
    [[nodiscard]] static QList<IndexerConfig> sanitizeIndexers(const QList<IndexerConfig>& indexers);

    /// Drop what is structurally unusable, de-duplicate on key(), cap the list.
    ///
    /// Deliberately does **not** compile-check the patterns. Deleting a user's
    /// typo on the next save is worse than keeping it: the typo is the only
    /// record of what they meant, and a broken rule costs nothing at run time
    /// because the role falls back to its built-ins.
    [[nodiscard]] static QList<UsenetSubjectPattern> sanitizeSubjectPatterns(
        const QList<UsenetSubjectPattern>& patterns);

    [[nodiscard]] static QString sanitizeWatchDir(const QString& dir, const QString& configDir,
                                                  const QString& incomingDir,
                                                  const QStringList& tempDirs);

    /// Enforce the category-list invariants the rest of the code assumes:
    /// index 0 exists and has no path of its own, an unusable path degrades to
    /// the global incoming dir rather than losing the category, and the list is
    /// capped. Shared by setCategories() and the YAML loader — a hand-edited
    /// file is exactly as capable of writing nonsense as an IPC client is.
    /// Lock-free for the same reason as above.
    [[nodiscard]] static QList<DownloadCategory>
    sanitizeCategories(const QList<DownloadCategory>& cats, const QString& configDir,
                       const QString& incomingDir, const QStringList& tempDirs);

    void validate();
    void resolveDefaultDirectories();
    /// A fresh config: user hash (newUserHash) and one port for TCP, UDP and ed3k.
    void newIdentity();
    /// btI2pRouterPort 0 → a random free port, once; true if it picked one (to save).
    bool resolveI2pRouterPort();
    /// The user hash source's (setUserHashSource), else a random one.
    [[nodiscard]] static std::array<uint8, 16> newUserHash();
    void resolveDefaultVideoPlayer();
    bool saveImpl(const QString& filePath) const;
    /// The YAML file's bytes for @p filePath; lock held.
    [[nodiscard]] QByteArray encode(const QString& filePath) const;

    /// Data root of a portable copy whose own config @p prefsFile is, else empty.
    /// Paths under it are stored relative so the folder can move (#317).
    [[nodiscard]] static QString portableRoot(const QString& prefsFile);

    std::unique_ptr<Data> m_data;
    QString m_filePath;
    bool m_peekOnly = false;      ///< peek(): saveImpl() writes nothing
    QStringList m_autoPicked;     ///< peek(): IPC keys picked because the file had none
    /// hasCumulativeStatsBackup() answer: -1 not looked yet. The stats poll asks every
    /// second on the main thread; a stat of a busy disk stalled it for seconds.
    mutable std::atomic<int> m_statsBackupState{-1};
    mutable QReadWriteLock m_lock;
};

/// Global preferences instance.
extern Preferences thePrefs;

/// The "arrInstances" IPC list: entries without a URL dropped, at most 16.
[[nodiscard]] QList<ArrInstance> arrInstancesFromCbor(const QCborArray& list);

} // namespace eMule
