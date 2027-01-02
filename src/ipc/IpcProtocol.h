#pragma once

/// @file IpcProtocol.h
/// @brief IPC wire protocol: message types, framing constants, encode/decode.
///
/// Every IPC message is a length-prefixed CBOR payload:
///   [4 bytes: big-endian uint32 payload length][CBOR payload]
///
/// The CBOR payload is always a QCborArray:
///   [ msgType: int, seqId: int, ...fields ]

#include <QByteArray>
#include <QCborArray>
#include <QString>

#include <cstdint>
#include <optional>

namespace eMule::Ipc {

// ---------------------------------------------------------------------------
// Message type enumeration
// ---------------------------------------------------------------------------

/// What a PushNotifierEvent reports (MFC ShowNotifier's TBN_* cases that the core
/// raises). The text field carries the one variable part.
enum class NotifierEvent : int {
    DownloadFinished = 0,   ///< text: file name, field 2: full path (MFC PartFile.cpp:3021)
    ConnectionLost   = 1,   ///< text: server name; not sent for a manual disconnect
    OutOfDiskSpace   = 2,   ///< text: file name (MFC PartFile.cpp:4292)
    PortBindFailed   = 3,   ///< text: port number (MFC emuleDlg.cpp:718-730)
    DownloadAdded    = 4,   ///< text: file names, '\n' separated, batched ~1 s (MFC DownloadQueue.cpp:317)
    /// text: file name, field 2: [networks ("eD2K/Kad"), more: int]: an ed3k file of the
    /// anonymous key (and that many more) is also shared there, its address shows (ed3k
    /// hops.md §1 SHOULD warn)
    Ed3kAnonExposed  = 5,
    /// text: file name: an ed3k download of a root or eD2K hash in decline.txt was added
    /// paused (ed3k declined-records.md §2)
    Ed3kDeclinedAdded = 6,
    /// text: mount point, drive or share, field 2: [our folders on it]. Once per loss
    DriveLost        = 7,
};

enum class IpcMsgType : int {
    // -- Requests (GUI -> Core) -----------------------------------------------

    /// [version, token ("" = none), clientKind ("gui"), pid, relaunch: [exe, args...]]
    /// Fields 2-4 optional: a GUI names itself so the auto-updater can restart it.
    Handshake            = 100,
    Ping                 = 101,  ///< [] — keepalive probe; daemon responds with Result(true)
    /// [slim?: bool] — slim: only name, size, progress, rate, sources, state, priority and
    /// category fields (no part maps, sources or gaps: phones over a slow link)
    /// [false, since: int] — only what changed: {serial, full, count, rows, removed: [hash]}.
    /// since: serial of the last reply, 0 = all. full: rows is the whole list (DownloadDelta)
    GetDownloads         = 110,
    GetDownload          = 111,  ///< [hash: string]
    PauseDownload        = 112,  ///< [hash: string]
    ResumeDownload       = 113,  ///< [hash: string]
    CancelDownload       = 114,  ///< [hash: string]
    SetDownloadPriority  = 115,  ///< [hash, priority, isAuto]
    ClearCompleted       = 116,  ///< [hashes?: array] — remove completed downloads (all, or just these)
    /// [key: string, info?: bool] — source clients for one download. key: MD4, ed3k root or
    /// "<torrent|usenet|hoster>|<id>". info: also rows that are no source (`info`: "network",
    /// "lookup", "dropped", see DownloadInsight.h)
    GetDownloadSources   = 117,
    /// [key as GetDownloadSources] → [ok, {name, reasons: [[SlowReason, n, of]], rows: [info rows],
    /// firewalled: FirewalledNet bits}]
    GetDownloadInsight   = 125,
    RenameDownload       = 118,  ///< [hash: string, newName: string] — rename an unfinished download
    RenameFiles          = 119,  ///< [[hash, newName]...] → [[hash, ok, error]...] — Mass Rename
    /// → [ok, {uploading[], waiting[]}]: client maps; ed3k rows (network "ed3k") add root, queueRank,
    /// lan, due and key ("Node" / "Anonymous": the anonymous node's queue, no addr, hops.md §1)
    GetUploads           = 120,
    GetDownloadClients   = 121,  ///< [] — source clients we are downloading from
    /// [] — all known clients, and the ed3k relay partners ("buddy")
    /// [since: int] — only what changed, as GetDownloads; removed: [rowId]
    GetKnownClients      = 122,
    /// [] -> [ok, {running, hiding, totals: {paths, streams, neighbours, bytes, speed, refused},
    ///   own: [{path, hops: [8 hex], answered, built, gate, streams, speed}],
    ///   neighbours: [client map + {paths, streams, speed, given, taken (7 days), limit (0 none),
    ///     waiting, forwarded: [{path, next (8 hex), nextName, role: ""|"middle"|"last"|"gate",
    ///     open, streams, out, in, speed, age (s)}]}]}] — ed3k forwarding (hops.md §5)
    GetEd3kForwarding    = 124,
    /// [network: int (0 eD2K, 1 ed3k, 2 BitTorrent, 3 Usenet, 4 Hoster), ids: [string], dir: string]
    /// → [[id, ok, error]...]. "Move to" (#187): the unfinished data to dir; for eD2K, ed3k,
    /// Usenet and hoster dir joins the temp dirs. A finished eD2K/ed3k file whose completion
    /// failed completes into dir. Async: the rows show Moving; ok = started.
    MoveDownloads        = 123,
    GetServers           = 130,
    // Server-keyed requests carry `addr` — the literal address — in addition to the
    // legacy numeric `ip`, which is 0 for an IPv6 server. The daemon prefers `addr`
    // when present and falls back to `ip`, so an older GUI still works.
    RemoveServer         = 131,  ///< [ip: int64, port: int64, addr: string]
    RemoveAllServers     = 132,  ///< []
    SetServerPriority    = 133,  ///< [ip: int64, port: int64, priority: int, addr: string]
    SetServerStatic      = 134,  ///< [ip: int64, port: int64, isStatic: bool, addr: string]
    AddServer            = 135,  ///< [address: string, port: int64, name: string, addr6?: string] — addr6 = other-family address of a dual-stack server
    SetServerOrder       = 136,  ///< [CborArray of [ip:int64, port:int64, addr:string]] (#24)
    SetServerEnabled     = 137,  ///< [ip: int64, port: int64, enabled: bool, addr: string] — lift or set the "disabled after too many failures" mark
    GetConnection        = 140,
    ConnectToServer      = 141,  ///< [] or [ip: int64, port: int64, addr: string, indexNode?: bool] — indexNode: only its ed3k index node, the eD2K session stays
    DisconnectFromServer = 142,
    ReleaseConnectHold   = 143,  ///< [] — first start wizard closed: do the auto-connect a `--hold-connect` daemon deferred
    StartSearch          = 150,  ///< [expression, fileType, method, minSize, maxSize, avail, ext, completeSrc, codec, minBitrate, minLength, title, album, artist, blendMeta, targetKeyword, ed3kIndexOnly, audioLanguages: [string], allAudioLanguages: bool, subtitleLanguages: [string], videoQuality: [string]] — targetKeyword: Kad / ed3k, the word to look up; empty = the longest. audioLanguages: any of them, all of them with allAudioLanguages; results that state none left out; [] = any. subtitleLanguages: the same, any of them. videoQuality: any of the resolutions ("2160p", "1080p", "720p", "SD") and any of "HDR", "DV" (MediaFilter)
    GetSearchResults     = 151,  ///< [searchID, since?: int64] — since = the stamp of the last answer: only rows changed after it. Answer: [ok, rows, stamp, total, more: bool] — more = ask again with stamp. A row's audioLanguages (["fr", "pt-BR"]; absent: unknown): stated by its source, with audioLanguagesOwn read from our copy; subtitleLanguages and subtitleLanguagesOwn likewise; videoQuality (["2160p", "DV", "HDR"]): from the name or the indexer
    StopSearch           = 152,  ///< [searchID: int]
    RemoveSearch         = 153,  ///< [searchID: int]
    ClearAllSearches     = 154,  ///< []
    DownloadSearchFile   = 155,  ///< [hash: string, fileName: string, fileSize: int64, link: string, category: int, searchID: int, paused: bool, row: map] — link wins if set; category on are optional, paused absent or null = the option decides, row = SearchResultRow::fileRef() of a restored tab (searchID 0)
    /// [searchID: int] → bool. Next page of a finished Usenet / torrent (Server)
    /// search whose PushSearchState said hasMore; false when it has none.
    SearchMore           = 157,
    /// [name, excludeHash?] → [{name, hash, size, folder, status (KnownType), score 0-100}]
    /// Similar Files tab: names like this one among downloads, shared and known files,
    /// best first. Scanned on demand in a worker, nothing indexed (no network search).
    FindSimilarFiles     = 158,
    /// hashes: MD4 hex, ed3k "<root>[:<md4>]", or a torrent id "bt:v1:<hex>" (list, else BT history)
    GetKnownTypes        = 156,  ///< [hashes: QCborArray of strings] → [types: QCborArray of ints, localFolders: QCborArray of strings]
    /// [afterHash?, limit?] -> {files: [row], more, total}. Rows in hash order behind
    /// afterHash; no fields = all rows in one reply (may not fit a frame for a large share).
    /// With a third field ["", limit (<= 5000), {text, type, offset}] -> {files, matched, total}:
    /// the files with all words of text in the name and of that type ("Video", "Arc", ...), by
    /// name from offset on; rows only with hash, fileName, fileSize, uploadingClients,
    /// uploadDataRate, isPartFile and ed3kOnly (the last two when true).
    GetSharedFiles       = 160,
    SetSharedFilePriority = 161, ///< [hash: string, priority: int, isAuto: bool]
    ReloadSharedFiles    = 162, ///< [rebuildMetaData?] — rescan shared directories, or re-read media tags
    GetEd2kLink          = 163, ///< [hashes: QCborArray of strings, hashset: bool,
                                ///<  sourceHint: bool, html: bool, mediaInfo?: bool]
                                ///<   mediaInfo (optional, html only): a media line
                                ///<   under each complete file's link
                                ///<   → [ok: bool, [links: QCborArray of strings,
                                ///<                 sourceHintAvailable: bool]]
                                ///<   links[i] pairs with hashes[i]; a hash that no longer
                                ///<   resolves yields an empty string, never an error.
    SetPowerShareMode    = 164, ///< [hash: string, mode: int] — PowerShareMode 0-2, -1 = as in the options
    RetryFailedHashes    = 165, ///< [] → [count] — hash the given-up files again
    /// [limit?] → [ok, {total, rows: [{path, size, done, state}]}] — files being hashed,
    /// read ones first; state 0 reading, 1 handed to a worker, 2 waiting, 3 full rehash
    GetHashingFiles      = 166,
    SetSharedFileCategory = 167, ///< [hash: string, category: int] — 0 = none; shared and part files
    GetFriends           = 170,
    AddFriend            = 171,  ///< [hash, name, ip, port, addr: string] — addr wins if set
    RemoveFriend         = 172,  ///< [hash, addr: string, port] — addr+port when hash empty
    SendChatMessage      = 173,  ///< [hash: string, message: string]
    SetFriendSlot        = 174,  ///< [hash: string, enabled: bool, addr: string, port] — addr+port when hash empty
    EndChatSession       = 175,  ///< [hash: string, addr: string, port] — addr+port when
                                ///<   hash empty. The chat window closed, so the
                                ///<   peer goes back to ChatState::None and a dial we
                                ///<   started for it is cancelled. MFC does this from
                                ///<   CChatSelector::EndSession (ChatSelector.cpp:464).
    RenameFriend         = 176,  ///< [hash, name (empty: its own again), addr: string, port] — addr+port when hash empty
    SendFriendMessage    = 177,  ///< [addr: string, port, message] — chat to a friend added by IP, no hash known yet
    /// {...StatsSnapshot, streamToken, streamHttps?, streamLocalHost?, maxDownloadKb,
    /// usenetLimitKb, ed2kBudgetKb}. streamToken is empty while the web server is not
    /// listening; the two stream* fields come only while it is (TLS, host for a local player).
    /// The last three are the live download split, effective caps in KB/s with
    /// every sentinel resolved: 0 = unlimited (maxDownloadKb is 0 then too). A cap below
    /// maxDownloadKb: another engine is busy, Usenet's own maximum, or eD2K's UL:DL ratio.
    GetStats             = 180,
    GetPreferences       = 190,
    SetPreferences       = 191,  ///< [key, value, ...]
    /// [] → [ok, {changed: [key...], prefs: map, path, ports, network, tcpPort, udpPort}]
    /// Re-reads preferences.yml and applies what differs, as SetPreferences would.
    ReloadPreferences    = 192,
    /// [name: string] -> [ok, {path, text: bytes, exists: bool}] or Error. A config file
    /// of the core for the GUI's text editor; name: ConfigFileName below. text = qCompress'd
    /// UTF-8; a missing file reads empty (webservices.dat: the shipped copy).
    ReadConfigFile       = 193,
    /// [name: string, text: bytes] -> [ok, {path}] or Error. text = qCompress'd UTF-8,
    /// written atomically. Nothing reloads: the GUI sends ReloadIPFilter/ReloadPreferences.
    WriteConfigFile      = 194,
    Subscribe            = 200,  ///< [eventMask: int] — PushGroup bits; pushes outside a group always go
    GetKadContacts       = 210,
    GetKadStatus         = 211,
    BootstrapKad         = 212,  ///< [ip: string, port: int]  (empty = from nodes.dat)
    DisconnectKad        = 213,
    /// [lastLogId: int64, fetch: int, follow: int] -> [ok, entries, newest: [id per LogChannel]]
    /// — buffered lines after lastLogId of the LogChannel bits `fetch`; from now on only
    /// lines of `follow` are pushed. Without the masks: all lines, the pushes stay as they are.
    SyncLogs             = 214,
    Shutdown             = 215,  ///< [restart?: bool] — graceful daemon shutdown; restart = start again with the same arguments
    GetKadSearches       = 216,
    GetKadLookupHistory  = 217,  ///< [searchId: int] — lookup history for a search; per entry addr = ip:udpPort, plus tcpPort
    GetNetworkInfo       = 218,  ///< [] — all network info for the Network Information dialog
    RecheckFirewall      = 219,  ///< [] — restart TCP + UDP firewall checks
    ReloadIPFilter       = 220,  ///< [bt: bool] — reload IP filter from ipfilter.dat; bt = the torrents-only one, BT/ipfilter.dat.
                                 ///< [ok, entries], or Error [413, text, {sizeMB, limitMB, entries}]: too large, the ranges in use stay
    GetSchedules         = 221,  ///< [] — returns schedulerEnabled + full schedule list
    GetNetworkInterfaces = 223,  ///< [] → CborArray of {name, friendlyName, index, addresses[], internetRoute?} — the daemon's active interfaces, for the bind selection
    /// [network: int (1 BitTorrent, 2 ed3k)] → [ok, {network, tcpPort?, udpPort,
    /// targets: [{family: 4|6, ip, tcp?: {open, reason}, udp?: {open, reason}}]}] or an
    /// Error [PortTestApi::Failure, English detail, {listeners, ...}]. Always along:
    /// listeners: [{address, port, tcp}], the sockets open now; BitTorrent: configuredPort.
    /// mapped? (both): [{port, internalPort, tcp, family, method}], opened by PCP/NAT-PMP/UPnP.
    /// Runs the emule-qt.org port test from the daemon (PortTestRunner); takes up to ~20 s.
    TestPorts            = 224,
    /// [dir?: string] → [ok, [{kind: 0 eMule | 1 aMule, dir, wine?, nick, tempDirs: [string],
    /// partFiles: int}]]. eMule / aMule installs on the daemon's host, the likely one first;
    /// with a dir only that one (a picked folder, its parent or a Wine prefix).
    FindLegacyProfiles   = 225,
    /// [dir: string, settings: bool, parts: bool, tempDirs?: [string]] → [ok, {restart: bool,
    /// queued: int}] or [false, error text]. tempDirs replaces the detected download folders.
    /// Settings: imported on a core restart that follows the reply (parts with it).
    /// Parts only: the download folders are queued for conversion now; dir may be empty.
    ImportLegacyProfile  = 226,
    /// [countOnly?] -> [ok, [{agoMs, type, target, name, addr, cc, contacts, results, records, stored,
    /// load, answered}]] — recent requests other Kad nodes sent us, newest first (ops::kadIncoming);
    /// countOnly true -> [ok, count] (hidden tab title)
    GetKadIncoming       = 227,
    /// [id] -> [ok, {found, row of GetKadIncoming, wanted, own: {id}, asker: {id, addr, cc,
    /// version}, handed: [{id, addr, cc, version}]}] — one request for the incoming search graph
    GetKadIncomingGraph  = 228,
    /// [destFolder: string, allowReadable?: bool] -> [ok, {folder, files, bytes, failed}] |
    /// [false, error, readable: bool] — copy of the config folder into
    /// destFolder/eMuleQt-config-<stamp> on the core's disk (#268). readable: others could read
    /// it there; asked again with allowReadable it is made
    BackupConfig         = 229,
    /// [folder: string] -> [ok, {folder, version, newer, created: secs, files, bytes, failed, nick,
    /// parts: [string], missing: [string]}] | [false, error] — what a config backup holds (#371)
    InspectConfigBackup  = 234,
    /// [folder: string] -> [ok, {configDir}] | [false, error] — the backup is copied beside the
    /// live config, then the core restarts and swaps it in at its start (ConfigBackup)
    RestoreConfig        = 235,
    /// [] -> [ok, {done: bool, error, undoFolder, files}] — what this core's start did with it
    GetRestoreResult     = 236,
    SaveSchedules        = 222,  ///< [enabled: bool, schedules: CborArray] — replace all
    ScanImportFolder     = 230,  ///< [folder: string, removeSource: bool] → scan + queue + return jobs
    GetConvertJobs       = 231,  ///< [] → current job list with statuses
    RemoveConvertJob     = 232,  ///< [index: int] → remove non-in-progress job
    RetryConvertJob      = 233,  ///< [index: int] → re-queue a failed job

    StopDownload         = 240,  ///< [hash: string] — stop (not pause) a download
    OpenDownloadFile     = 241,  ///< [hash: string] — open completed file on daemon
    OpenDownloadFolder   = 242,  ///< [hash: string] — open folder containing file on daemon
    /// [searchID: int, hash: string, isSpam: bool = true] — mark/unmark a search
    /// result as spam. Field 2 is optional so older senders keep marking as spam.
    MarkSearchSpam       = 243,
    ResetStats           = 244,  ///< [] — reset session statistics
    RenameSharedFile     = 245,  ///< [hash: string, newName: string]
    DeleteSharedFile     = 246,  ///< [hash: string] — delete file from disk + shared list
    UnshareFile          = 247,  ///< [hash: string] — remove from shared list (keep on disk)
    SetDownloadCategory  = 248,  ///< [hash: string, category: int]
    GetDownloadDetails   = 249,  ///< [hash: string, generalOnly?: bool] → extended info (filePath, comments); generalOnly: General page fields only (live refresh)
    PreviewDownload      = 250,  ///< [hash: string] — preview partial file on daemon
    RequestClientSharedFiles = 251, ///< [clientHash: string, addr: string, port] — ask client for shared list; addr+port of a friend when hash empty
    GetClientDetails     = 252, ///< [key: string] → extended client info for detail dialog; key: user hash, a row's detailsKey (hash unknown; echoed) or an ed3k row's
    GetSharedFileDetails = 253, ///< [hash: string] → extended shared file info for detail dialog
    GetServerState       = 254, ///< [] → connected/connecting/firewalled/clientID/serverId
    SearchKadNotes       = 255, ///< [hash: string, fileName: string] — trigger Kad notes lookup for file

    GetCollectionInfo       = 256, ///< [hash: string] → collection metadata for shared file
    SaveCollection          = 257, ///< [name, fileHashes[], textFormat, sign, overwrite] → create & share; error "exists" unless overwrite
    // 258 was SearchAuthorCollections; the GUI now drives that search through StartSearch.
    GetServerMessages       = 259, ///< [fromId] → CborArray of [id, type, text] — Server Info backlog
    /// [searchID: int, hash: string] → comments/tags for one search result.
    /// The searchID is required because a hash is only unique within a search tab.
    GetSearchResultDetails  = 260,
    /// [searchID: int, hash: string] — ask the peer behind a browsed file for preview
    /// frames. The frames arrive later as PushSearchPreview.
    RequestSearchPreview    = 276,

    /// [] -> [ok, map]. The Kademlia branch of the Statistics window; its own
    /// request for the same reason GetUsenetStats is.
    /// { session: KadCounters, cumulative: KadCounters,
    ///   current: { running, connected, firewalled, udpFirewalled, lanMode,
    ///              contacts, verified, bootstrap, byType: [5 counts],
    ///              byVersion: [[kadVersion, count]], users, files,
    ///              indexedKeywords, indexedSources, indexedNotes, indexedLoad,
    ///              activeSearches, safeKadTracked, safeKadBanned },
    ///   seen: { session | cumulative: { contacted, listed (distinct node IDs,
    ///           estimated), countries: [[cc, nodes]] most first, cc "" = unknown } } }
    GetKadStats             = 277,

    /// [] -> [ok, map]. Distinct eD2K clients by user hash, for the Clients
    /// branch of the Statistics window.
    /// { seen: { session | cumulative: { seen, identified (SecureIdent passed;
    ///           both estimated), countries: [[cc, clients]] most first,
    ///           cc "" = unknown } } }
    GetClientStats          = 278,

    /// [] → re-read the web server template from disk. For "same path, edited
    /// content"; a changed templatePath is a config change and already goes
    /// through SetPreferences → restartWebServer().
    ReloadWebTemplate       = 272,

    /// [] → {loaded, buildDate (secs), type (mmdb database_type), source (GeoIpSource),
    /// lastCheck (secs), updating} — IP2Country state for the Options page.
    GetGeoIpStatus          = 273,
    /// [] → [ok: bool, message: string, status: map as GetGeoIpStatus]. Downloads the
    /// selected source now (GeoLite2 with the stored MaxMind credentials, or DB-IP
    /// Country Lite); answers when done.
    UpdateGeoIpDatabase     = 274,
    /// [hosts: string[]] → {host: cc}. Resolves each hostname daemon-side and maps
    /// the address to a country; "" when unknown. Used by the news-server list.
    LookupHostCountries     = 275,

    /// [fromSeq: int] -> {epoch, oldestSeq, samples: [[seq, down, up], ...]}
    /// Sample history for the toolbar download/upload graph. Core samples once a
    /// second and every GUI replays from its own seq, so a restarted GUI comes back
    /// to a full trace and two GUIs draw the same one.
    GetSpeedHistory         = 261,
    /// [fromSeq: int] -> {epoch, intervalSec, oldestSeq, samples: [[seq, ts, ...], ...]}
    /// Same replay for the three statistics graphs; see StatsGraphSample for the
    /// field order inside each sample.
    GetStatsHistory         = 262,
    /// [] — put the cumulative counters back to the values ResetStats saved.
    /// The current values become the new backup, so sending it twice undoes the
    /// restore (MFC: srchybrid/StatisticsTree.cpp:175).
    RestoreStats            = 263,

    /// [baseUrl: string, secret: string] -> {ok, error, service, version,
    ///   implementation, uploadRequiresAuth, maxChunkSize, currentBaseUrl, unchanged}
    /// GET <baseUrl>/v1/info, so a config link can be shown to the user only once
    /// the endpoint has identified itself as a cache. The secret never leaves the
    /// daemon: it is compared against the stored key to answer `unchanged`, and
    /// the probe request itself carries no credential at all.
    ProbeHttpCacheServer    = 264,
    /// [baseUrl: string, secret: string] -> [ok: bool, error: string]
    /// Store an HTTP Cache configuration from an ed2k://|httpcache| link. Probes
    /// again before writing — the caller having probed is not a reason to skip it,
    /// and the CLI path never probes at all.
    ApplyHttpCacheConfig    = 265,

    /// [path: string, shared: bool] -> [ok: bool, error: string]
    /// Share or unshare one file by path. Unsharing records the path durably, so a
    /// reload or a restart does not put the file back — the in-memory hash set never
    /// did that (MFC CSharedFileList::ExcludeFile / AddSingleSharedFile).
    SetFileShared           = 266,
    /// [dirPath: string] -> [{name, path, size, shared, canToggle, hash}]
    /// List one directory's files with their share state, so the "All Directories"
    /// tree can show unshared files alongside shared ones and offer a checkbox.
    /// `canToggle` is false where the state is forced — the incoming directory is
    /// always shared, a non-shareable directory never is.
    BrowseDirectory         = 267,
    /// [path: string ("" = the machine's drives), tree: bool] → [ok, [[label, path,
    /// hasSubfolders]...], home: string] or [false, error]. Folder pickers and share trees
    /// for a GUI on another host. tree: path and every folder below it (labels empty).
    ListFolders             = 298,
    /// [paths: [string], details?: bool] → [ok, [state: int]] one per path: 0 missing, 1 folder,
    /// 2 file, 3 its drive is gone. details: [[state, readable, writable, free: int (-1 unknown)]]
    /// Read on a worker: a sleeping disk answers late, never stalls the core.
    CheckFolders            = 159,
    /// [dirs: [string]] → [ok, files: int, sensitive: int, listed: [path], cut: bool]: what
    /// sharing these folders (not their subfolders) would offer, names that look like keys or
    /// passwords listed (ShareScan)
    ScanShareFolders        = 168,
    /// [value: string] -> [ok, error, listen: string, addresses: [string], notOwn: bool]
    /// Moves the IPC server to ipc.listenAddress @p value now and saves it; "" only
    /// reports where it listens ("*" = dual stack). notOwn: @p value is no address of this machine.
    /// Changing it: local clients only.
    ListenIpcAddress        = 299,

    // -- Download categories (268-270) ---------------------------------------
    //
    // Their own opcodes rather than keys in Get/SetPreferences, for the reason
    // the news-server and indexer lists have theirs: a list of maps whose
    // *order is its identity* needs a contract of its own. A category's index
    // is what part.met stores, so a set that silently reordered would
    // re-file every download in the queue.

    /// [] -> [[{index, title, incoming, resolvedIncoming, comment, autocat,
    ///          autocatRegexp, color, prio}]]
    /// Index 0 first and always present. `resolvedIncoming` is what
    /// incomingDirForCategory() would answer — the GUI shows the effective
    /// folder, which for index 0 and for an unset category is the global one.
    GetCategories           = 268,
    /// [[{...same shape, minus resolvedIncoming, plus oldIndex...}]]
    ///     -> [ok: bool, error: string]
    /// Replaces the whole list; entry 0 is forced to exist.
    ///
    /// `oldIndex` is the entry's `index` from the last GetCategories, or absent
    /// for one the user just created. It is how the daemon moves each
    /// download's category along with the category itself: position alone
    /// cannot distinguish "category 2 was deleted" from "category 2 moved to
    /// slot 3", and guessing wrong silently re-files live downloads.
    /// A changed folder also re-scans the share.
    SetCategories           = 269,
    /// [category: int, action: int] -> [ok: bool]
    /// Bulk pause/resume/stop/cancel over one category, plus "resume next".
    /// See Ipc::CategoryAction.
    SetCategoryStatus       = 270,

    /// [hash: string | hashes: array, comment: string, rating: int, keepEmpty?: bool]
    ///   -> [ok: bool, applied: int]
    /// Post the local user's own comment and rating for one file or a batch — the write
    /// half of MFC's CCommentDialog::OnApply (srchybrid/CommentDialog.cpp:166-184). An
    /// empty comment clears it; rating 0 means "not rated", 1 means fake, 2-5
    /// poor..excellent. For a batch whose files disagreed (MFC m_bMergedComment):
    /// rating -1 keeps each file's rating, and keepEmpty makes an empty comment keep
    /// each file's comment. Unshared files in a batch are skipped; 404 only if all are.
    ///
    /// The file must be in the shared list. eMule never publishes a comment for a file
    /// it is not sharing, which is exactly why the original greys its whole comment page
    /// out for those (CommentDialog.cpp:117-121) rather than letting the user type into
    /// a void. Part files are shared files here, so a download qualifies.
    ///
    /// The daemon persists both to fileinfo.ini, clears the Kad notes republish timer so
    /// the next STORENOTES carries them, and marks every peer we are uploading to so its
    /// next OP_FILEDESC does too. Nothing comes back but `ok`: your own comment never
    /// appears in the `comments[]` of a details reply, which is other people's.
    SetFileComment          = 271,

    /// [userHash: string] → lift a ban on that client (MFC MP_UNBAN).
    UnbanClient             = 279,

    // -- Download menu, advanced entries (MFC DownloadListCtrl) ---------------
    /// [hash: string, url: bool, text: string, port: int] → ok when the source was
    /// taken. A peer is `text` = address (or "address:port") + `port`; a URL source
    /// is `text` alone.
    AddDownloadSource       = 280,
    /// [hashes: string[], limit: int] — the file's own source limit, 0 = global.
    SetDownloadSourceLimit  = 281,
    /// [hashes: string[], previewPrio: int, pauseOnPreview: int] — each -1 leave,
    /// 0 off, 1 on (MFC "Increase priority for preview parts" / "Pause when
    /// preview is possible").
    SetDownloadPreviewFlags = 282,
    /// [hash: string, path: string] — import the parts of a file on the daemon's
    /// host that match this download's hashes. Runs in the background; the row's
    /// fileOp reads "importing" meanwhile. An empty path stops a running import.
    ImportDownloadParts     = 283,
    /// [hash: string] → [ok, partFilePath: string]. Writes buffered data out, for a
    /// preview application that reads the part file itself (MFC ExecutePartFile).
    FlushDownload           = 284,
    /// [url: string] → Result when done. The daemon fetches a nodes.dat and reads it
    /// in, also while Kad is running (MFC CKademliaWnd::UpdateNodesDatFromURL).
    ImportKadNodes          = 285,
    /// [] → [ok, {sharedDirs: [string], sharedDirsRecursive: [string], singleSharedDirs:
    /// [string]}]. What the folder tree marks shared folders from: the shared directories,
    /// those of them that share new subfolders too, and the folders that
    /// hold an individually shared file (each once, however many files).
    GetSharedDirState       = 286,
    /// [searchID: int, hash: string, name: string] — drop a result from the daemon's
    /// list too; an empty name is the file with all its names, else that one name row.
    RemoveSearchResult      = 287,

    /// [offset: int] -> [ok, {files: [{hash, fileName, fileSize}], next: int, more: bool}].
    /// Every file known.met remembers, shared or not, a page at a time — the
    /// "Known" side of the collection editor (MFC CopyKnownFileMap).
    GetKnownFiles           = 288,

    // 289 was RecoverArchivePreview (now CreateArchivePreview 1237), now ReleaseIPFilter

    /// [hash: string] -> [ok, swapped: int]. Moves the download's idle A4AF sources
    /// to it (Source Handling > Swap All A4AF Sources to This File).
    SwapA4AFToFile          = 290,

    /// [url: string, bt: bool] -> [ok, [success: bool, entries: int, message: string]] when done.
    /// The daemon downloads ipfilter.dat (empty url = the configured one), saves and
    /// reloads it. Security page "Load" button. bt = the torrents-only list.
    UpdateIpFilterNow       = 291,

    /// [] -> [ok, queued: int]. Hash every shared file again and rebuild known.met
    /// when all are done; queued -1 = a pass is running already. Files page button.
    RehashAllSharedFiles    = 292,

    /// [apply: bool] -> [ok, {hashChange: bool, port, udpFrom, ed3kFrom, busy: bool,
    /// restart: bool}]. eD2K compat (ed3k Protocol.md §14): the user hash derived from the
    /// ed3k node ID, eD2K UDP and ed3k UDP on the eD2K TCP port. apply false = the plan
    /// only; busy = another program holds that UDP port (nothing applied). restart = the
    /// core restarts for the new user hash. Failure: [false, {error}].
    MigrateEd2kCompat       = 293,

    // -- IP Filter dialog (MFC CIPFilterDlg, Tools > IP Filter...) -------------

    /// [hold: bool] -> [ok, {list: bytes, modified: bool, enabled: bool}]. hold: the dialog
    /// opens; a filter switched off is read for display/edit until ReleaseIPFilter or the
    /// client goes (one hold per client). list = qCompress'd UTF-8 lines
    /// "family\tstart\tend\tlevel\thits\tdesc\n"; v4 bounds decimal host order,
    /// v6 bounds 32 hex chars. Compressed: a full list would pass MaxPayloadSize.
    GetIPFilter             = 294,

    /// [all: bool, v4Starts: bytes (4 B big-endian each), v6Starts: bytes (16 B each)]
    /// -> [ok, {removed: int, entries: int}]. Not saved until SaveIPFilter.
    RemoveIPFilters         = 295,

    /// [fileName: string, content: bytes] -> [ok, {added: int, entries: int}] or
    /// [false, error: string]. Appends a list file (format by name, as on load). Not saved.
    AppendIPFilter          = 296,

    /// [] -> [ok]. Writes the current ranges to ipfilter.dat.
    SaveIPFilter            = 297,

    /// [] -> [ok]. The IP Filter dialog closed: ends GetIPFilter's hold; a filter switched
    /// off leaves memory again (unsaved edits too).
    ReleaseIPFilter         = 289,

    // -- Indexers (700-719) --------------------------------------------------
    //
    // The shared newznab/torznab client, reserved here when the Usenet blocks
    // were allocated. It belongs to neither network: newznab (Usenet) and
    // torznab (BitTorrent) are the same API with a different XML attribute
    // namespace, and Prowlarr and NZBHydra2 serve both from one endpoint.
    //
    // StartSearch = 150 is deliberately not reused. Its payload is ED2K-shaped
    // (fileType, minSize, avail, completeSrc) and the daemon would have to guess
    // which network a request meant.

    /// [] -> [{name, url, kind, enabled, hasApiKey, capsProbedAt, capsOk}]
    /// The API key is never sent to the GUI — only whether one is stored. Same
    /// rule as GetNewsServers, and for the same reason: a key that never reaches
    /// the GUI cannot leak through a screenshot, a log, or an IPC session on a
    /// non-loopback socket. It also rides in every request URL, so it is the one
    /// secret here that is easy to spill by accident.
    GetIndexers             = 700,
    /// [[{...same shape, plus optional `apiKey`...}]] -> [ok: bool, error: string]
    /// Replaces the whole list. An entry that omits `apiKey` keeps the stored
    /// one, which is what lets the Options page round-trip a list whose secrets
    /// it was never given.
    SetIndexers             = 701,
    /// [{url, apiKey, kind}] -> [ok, response, error]
    /// Runs t=caps and reports the indexer's **own** error text. "Incorrect user
    /// credentials" tells a user which field to fix where "Unauthorized" does
    /// not — the same judgement TestNewsServer makes with its status line.
    TestIndexer             = 702,
    /// [name: string] -> [{limitMax, modes: [{name, available, params}],
    ///                     categories: [{id, name, subcats}]}]
    /// The cached capabilities, so the search form can grey out what this
    /// indexer does not advertise instead of sending a query it will reject.
    GetIndexerCaps          = 703,
    /// [query, cat: [int], mode, indexers: [string], kind: 0 Usenet | 1 torrent, season, episode,
    ///  imdbId, minSize, maxSize, audioLanguages: [string], allAudioLanguages: bool,
    ///  subtitleLanguages: [string], videoQuality: [string]] — the last four as StartSearch
    ///   -> [ok, searchId | error, "noIndexer"?]
    /// searchId is 0 with an error when nothing is configured — which is worth
    /// saying, because an empty result list reads as "nothing matched". Field 2
    /// "noIndexer": no enabled account serves that kind (GUI offers Options).
    StartIndexerSearch      = 704,
    /// [searchId: int] -> [ok]
    StopIndexerSearch       = 705,
    /// [searchId: int] -> [ok]
    RemoveIndexerSearch     = 706,
    /// [searchId: int, resultId: string, force: bool, category: int,
    ///  priority: int, paused: bool] -> [ok, itemIdOrError]
    /// The daemon fetches the .nzb itself and hands it to the Usenet queue. The
    /// download URL carries the API key, so it never travels to the GUI and the
    /// GUI never issues the request. A .torrent or magnet (Torznab) goes to the
    /// BitTorrent engine instead: [ok, torrentIdOrError, "torrent"].
    ///
    /// Fields 3-5 are AddNzb's, and absent read the same way: 0 means "nobody
    /// chose a category", so a grab with no opinion still gets
    /// auto-categorisation.
    /// Optional field 6 keptFiles: [int], the files checked in the Details
    /// window (NZB file or torrent file indices); absent/empty = all.
    /// Optional field 7 entries: {firstVolumeName: [path]}, archive entries to
    /// extract (hoster.md §6.1); field 8 password: an archive password. NZB only.
    GrabIndexerResult       = 707,

    /// [] -> [[{name, kind, enabled, query, categories, indexers, url, hasUrl,
    ///          network (auto|usenet|bittorrent, URL feeds), accept, reject, minSize, maxSize, maxAgeDays, intervalMinutes,
    ///          grabExisting, listOnly, historyLimit, lastPolled, lastError, lastMatched,
    ///          seenCount, itemCount, polling}]]
    /// `url` arrives **redacted** and `hasUrl` says whether one is stored. A
    /// pasted RSS link carries the API key in its query, so it is a credential
    /// wearing a URL's clothes and gets the GetIndexers treatment.
    GetIndexerFeeds         = 708,
    /// [[{...same shape, plus optional `url`...}]] -> [ok: bool, error: string]
    /// Replaces the whole list. An entry that omits `url` keeps the stored one,
    /// which is what lets the Options page round-trip a feed whose URL it was
    /// only ever shown redacted.
    SetIndexerFeeds         = 709,
    /// [name: string] -> [ok, error]
    /// Check one feed now, or every enabled feed when the name is empty. Even
    /// then they go one per tick rather than at once: a "check everything" click
    /// must not open one request per feed at the same instant.
    PollIndexerFeedNow      = 710,
    /// [searchId: int, resultId: string] -> [ok, {kind: "torrent" | "nzb",
    /// inspection}] or [false, error]. The search row's Details: the daemon
    /// fetches the .torrent/.nzb as GrabIndexerResult would and parses it
    /// (InspectNzb's map, or BtBridge::inspectTorrent's). Nothing is queued. The
    /// payload stays 3 h in MetaFileCache, so the Download that follows does not
    /// spend a second grab. A row whose `hasFile` is false has only a magnet.
    /// Optional [raw: bool] (field 2): no parse, the file for another client instead:
    /// {kind: "torrent" | "nzb", content: bytes, fileName} or {kind: "magnet", magnet}.
    InspectIndexerResult    = 711,
    /// [name: string] -> [ok, searchId | error, torrents: bool, count: int, lastError: string]
    /// The rows a feed holds, as an indexer search: PushIndexerResults and
    /// PushIndexerSearchDone follow, later polls append. A feed holding none is
    /// polled. Grab, Inspect and RemoveIndexerSearch work as on any search.
    ShowIndexerFeed         = 712,
    /// [] -> [ok, {on, polling, kad: bool, feedRows: int,
    ///   sources: [{name, kind, lastPolled: secs, error, wanted: int}],
    ///   titles: [{title, detail, source, searched: secs (0 = not yet), searching, hits}]}]
    /// The feed served to Sonarr/Radarr (ArrWanted, ArrSearchBridge).
    GetArrFeedStatus        = 713,
    /// [] -> [ok, error]: read the Wanted lists now.
    PollArrWanted           = 714,

    // -- Usenet (720-799) ----------------------------------------------------
    //
    // A block, not the next free integer. The core request space runs 100-299
    // and the response block starts at 300, leaving roughly thirty slots; a
    // second network taking them would leave ED2K none. IpcMsgType is a plain
    // int over CBOR, so the space above 600 costs nothing. 700-719 is reserved
    // for the shared newznab/torznab indexer client, which Usenet and a future
    // BitTorrent module both use.

    /// [] -> [{name, host, port, tls, user, hasPassword, level, group, optional,
    ///         retention, joinGroup, maxConnections, certVerification, enabled}]
    /// The password is never sent to the GUI — only whether one is stored. A
    /// GUI that never holds the secret cannot leak it into a screenshot, a log,
    /// or an unencrypted IPC session on a non-loopback socket.
    GetNewsServers          = 720,
    /// [[{...same shape, plus optional `password`...}]] -> [ok: bool, error: string]
    /// Replaces the whole list. An entry that omits `password` keeps the one
    /// already stored, which is what lets the GUI round-trip a list it was never
    /// given the secrets for.
    SetNewsServers          = 721,
    /// [{host, port, tls, user, password, certVerification}] -> [ok, response, error]
    /// Connect, authenticate and disconnect. `response` carries the provider's
    /// literal status line, because "281 Authentication accepted" tells a user
    /// far more than a green tick.
    TestNewsServer          = 722,

    /// [] -> [{id, name, status, statusText, priority, percent, totalBytes,
    ///         decodedBytes, segmentCount, doneSegments, missingSegments, error,
    ///         files: [{name, size, percent, finalPath, isPar2, missingSegments,
    ///                   index, previewable, previewNote}]}]
    /// `previewable` says a Preview action is worth offering for that file, and
    /// `index` is what the preview URL addresses. The GUI cannot decide it: the
    /// answer needs the real post-yEnc filename, the contiguous-prefix length,
    /// and — since phase 6b — whether the file is a volume of a *stored* archive
    /// set holding a playable file. Every volume of such a set reports true,
    /// because they all describe the same set; *which* file inside it gets
    /// played is chosen separately, by ListUsenetArchiveEntries and the preview
    /// URL's `entry=`. With no choice made it is the first playable file, so a
    /// release that packs an `.nfo` ahead of the feature plays the feature.
    /// `previewNote` is why not, when there is something to say: a compressed,
    /// solid or encrypted archive can never be streamed, and the GUI shows the
    /// sentence rather than leaving an unexplained greyed-out menu entry.
    /// The whole queue. The GUI polls this; individual changes arrive as
    /// PushUsenetQueueItem, which carries one item in the same shape.
    /// [since: int64] -> {serial, full, count, rows, removed: [id]}, only the rows changed
    /// since the reply with that serial (RowDelta.h); 0 = all. No field: [rows], all.
    GetUsenetQueue          = 723,
    /// [nzbBytes: bytes, name: string, automatic: bool] -> [ok, idOrError]
    /// The GUI sends the file's contents rather than a path: the daemon may be on
    /// another machine, and a path that resolves on one would silently open the
    /// wrong file — or nothing — on the other.
    ///
    /// `automatic` decides how the caller treats an "already downloaded" answer,
    /// and whether autoAddPaused applies. Absent reads as false, which is what
    /// every GUI caller is — the field exists for the watch folder and for feeds.
    ///
    /// Field 3 `force` re-sends an add the user was asked about and said yes to.
    /// It suppresses the "already downloaded" refusal and nothing else: a release
    /// still arriving is refused whatever this says. Same probe-ask-resend shape
    /// as ProbeHttpCacheServer followed by ApplyHttpCacheConfig, and it keeps no
    /// daemon-side state between the two.
    ///
    /// The reply's field 2 is a UsenetAddOutcome int. Without it a caller has to
    /// tell "we already have this" from "that broke" by reading the sentence,
    /// which stops working the first time one is reworded or translated.
    ///
    /// Field 4 `password` is an archive passphrase the user typed in the Add NZB
    /// dialog. A manual add's password wins over the NZB's own
    /// `<meta type="password">`, because a person typed it; see
    /// UsenetQueue::addNzb() for the full precedence.
    ///
    /// Fields 5-7 are what the Add NZB dialog now asks for: `category` (an index
    /// into the category list, 0 meaning "nobody chose", which is what lets
    /// auto-categorisation run), `priority` (-2..+2, clamped by the daemon) and
    /// `paused`. All three absent read as 0/0/false, which is exactly what every
    /// older GUI sends and exactly what this did before they existed.
    AddNzb                  = 724,
    /// [id: string, deleteFiles: bool] -> [ok]
    RemoveUsenetItem        = 725,
    /// [id: string] -> [ok]
    PauseUsenetItem         = 726,
    /// [id: string] -> [ok]
    ResumeUsenetItem        = 727,
    /// [id: string, priority: int] -> [ok]
    SetUsenetItemPriority   = 728,

    /// [id: string, fileIndex: int] -> [{status, note, entries: [{entry, name,
    ///                                   size, playable, note}]}]
    /// The files *inside* an archive set, so the GUI can offer a choice when a
    /// release holds more than one playable file — a season pack, or a feature
    /// beside its `.nfo`. `entry` is the ordinal the preview URL's `entry=`
    /// takes; it is sent explicitly and never inferred from array position,
    /// because a partial and a finished scan must agree on it.
    ///
    /// **This one fetches.** The header of the second file inside a set sits
    /// past the first file's payload, usually in a later volume, so listing
    /// costs articles where `previewable` above costs nothing. `status` is
    /// therefore a state machine the GUI polls: 0 Unknown (nothing on disk and
    /// nothing being fetched — paused or gone), 1 Scanning (ask again; entries
    /// grows), 2 Complete, 3 NotSeekable (solid or header-encrypted: there is
    /// nothing to list), 4 NotAnArchive (a raw post or a `.001` split — one
    /// file, and there was never a choice). Only 1 is non-terminal.
    ListUsenetArchiveEntries = 729,

    /// [url: string] -> [ok, idOrError]
    /// **This one fetches.** The daemon downloads the .nzb itself rather than
    /// having the GUI fetch it and post the bytes through AddNzb, for the reason
    /// GrabIndexerResult fetches daemon-side: the URL is often reachable only
    /// from the daemon's own network — a self-hosted indexer on the LAN it sits
    /// on — and the bytes have to end up in its queue regardless.
    ///
    /// Only http and https are accepted. QNetworkAccessManager also speaks
    /// file: and qrc:, and a client naming one of those would be asking the
    /// daemon to read its own disk. Size, timeout and the no-downgrade redirect
    /// policy are HttpFileDownload's, already.
    ///
    /// One URL per request. A paste of several is several requests, so a dead
    /// link costs its own line and nothing more, and no reply waits out another
    /// URL's timeout.
    ///
    /// Field 1 is the same `automatic` bit AddNzb takes, field 2 the same `force`,
    /// field 3 the same `password`, fields 4-6 the same `category`, `priority`
    /// and `paused`, and the reply carries the same outcome int.
    AddNzbUrl               = 730,

    /// [accountId: string, periodBytes: int64, totalBytes: int64] -> [ok, error]
    ///
    /// Correct one account's usage meter. -1 leaves a figure alone, so a plain
    /// reset is [id, 0, -1].
    ///
    /// It exists because the meter is *measured*, not reported: NNTP has no
    /// command that asks a provider what you have spent, so our figure is the
    /// application-level inbound byte count and reads a few percent under theirs.
    /// A user who switches plans, corrects a billing day or tops up a block
    /// account has no other way to make it true. The counter itself travels
    /// read-only on GetNewsServers, the way `hasPassword` does.
    SetNewsServerUsage      = 731,

    /// [itemId] -> [ok, error]. Re-run the availability probe for one queued
    /// release: ask the configured accounts, with STAT, whether they still hold
    /// it. A release queued a week ago is a different question from the one
    /// answered when it was added, and there is otherwise no way to ask again.
    ///
    /// The verdict itself needs no opcode — it rides the item map that
    /// GetUsenetQueue and PushUsenetQueueItem already carry, as postPercent and
    /// stalledReason do. `ok` false means the item is unknown or is in a state
    /// that cannot be probed; it never means the release is bad.
    CheckUsenetItem         = 732,

    /// [titles: QCborArray of strings] -> [ok, types: QCborArray of ints]
    ///
    /// What we already know about each indexer search row, so the Search panel
    /// can mark it and ask before re-downloading. The Usenet counterpart of
    /// GetKnownTypes = 156, and it reuses that enumeration's *numbering* so one
    /// colour helper serves both result models: 0 unknown, 2 in the Usenet queue
    /// right now, 3 downloaded, 4 cancelled. 1 (Shared) is never emitted — a
    /// Usenet release is not a shared file.
    ///
    /// Titles only, no sizes. An indexer's reported size is its own arithmetic
    /// over the NZB and disagrees with totalEncodedBytes() often enough that
    /// matching on it produces *false negatives* — no warning at all, which is
    /// the wrong way to be wrong. A false positive costs one dismissible
    /// question. What an add actually does is still decided by the article
    /// digest, which this cannot see.
    GetUsenetKnownTypes     = 733,

    /// [itemId] -> [ok, map]. Everything about one queued release that the queue
    /// row deliberately leaves out: per-file article counts, poster, date,
    /// newsgroups, the NZB's own subject and part counter, and the scratch and
    /// published paths.
    ///
    /// On-demand and never pushed. PushUsenetQueueItem fires every 250 ms per
    /// changing item, and a newsgroup list plus a per-file segment tally on each
    /// of those would be paying, continuously, for a dialog nobody has open. The
    /// details dialog polls this instead, and only while it is on screen.
    GetUsenetItemDetails    = 734,

    /// [itemId, password] -> [ok, error]. Set the archive passphrase for one
    /// queued release.
    ///
    /// **Write-only.** The password never travels the other way — GetUsenetQueue
    /// reports `hasPassword`, exactly as GetNewsServers reports it for provider
    /// accounts. An empty string clears it, which is how a user takes back a
    /// wrong guess.
    ///
    /// Setting it on a *failed* item retries it, because the whole release is
    /// already on disk and the password was the only thing missing. `ok` false
    /// means the item is unknown, never that the password is wrong — nothing
    /// knows that until the unpack runs.
    ///
    /// Numbered explicitly because the two above it are not: an opcode inserted
    /// anywhere in this block renumbers everything after it, and the GUI and the
    /// daemon then disagree about what 734 means.
    SetUsenetItemPassword   = 735,

    /// [itemId, category: int] -> [ok, error]. Move one queued release into a
    /// download category, or out of one with 0.
    ///
    /// The *index* travels, never a path: which folder that is gets resolved at
    /// completion, so a category repointed between queueing and landing does the
    /// right thing without anything being re-sent.
    SetUsenetItemCategory   = 736,

    /// [category: int, action: Ipc::CategoryAction] -> [ok, error]. Apply one
    /// action to every queued release in a category.
    ///
    /// Reuses the ED2K action enum rather than minting a Usenet-shaped twin, but
    /// only **Pause**, **Resume** and **Cancel** mean anything here: `Stop` is
    /// ED2K's "keep the file, drop the sources" and Usenet has no sources, and
    /// `ResumeNext` ranks paused files by the category's a4af priority, which is
    /// an ED2K concept. Both are refused with a reason rather than silently
    /// ignored — a GUI that sends one has a bug worth seeing.
    SetUsenetCategoryStatus = 737,
    /// [] -> [ok, map]. The Usenet branch of the Statistics window. A request of
    /// its own rather than GetStats keys, because GetStats is polled every second
    /// for the status bar whether or not the panel is open.
    ///
    /// Counter maps are keyed by the field walks in core/stats/NetworkCounters.h —
    /// decode them with countersFromCbor():
    /// { usenet: { session: UsenetCounters, cumulative: UsenetCounters,
    ///             current: { running, downRate (B/s wire), limitKb (0 = none),
    ///                        activeConnections, openConnections, paused,
    ///                        queue: { count, downloading, queued, paused, checking,
    ///                                 postProcessing, failed, complete,
    ///                                 totalBytes, downloadedBytes, leftBytes } },
    ///             servers: [ { accountId, name, host, enabled, openConnections,
    ///                          session: UsenetServerCounters,
    ///                          <GetNewsServers usage fields: quotaKind, quotaBytes,
    ///                           periodBytes, totalBytes, periodStart, resetsOn,
    ///                           overQuota> } ] },
    ///   indexer: { session: IndexerCounters, cumulative: IndexerCounters } }
    GetUsenetStats          = 738,

    /// [itemId, fileIndices: [int], skipped: bool] -> [ok, error]. Leave files of
    /// one release out of the download, or bring them back. The daemon widens a
    /// request to the whole archive set and refuses par2 files, every payload file
    /// at once, and releases already post-processing or complete.
    SetUsenetFilesSkipped   = 739,

    /// [paused: bool] -> [ok]. Pause the whole Usenet engine: nothing new starts,
    /// articles in flight finish, and no item's status changes. Persisted as
    /// `usenet.paused`; PushUsenetEngineState tells every client.
    SetUsenetPaused         = 740,

    /// [nzbBytes, name] -> [ok, {name, files: [{index, name, size, isPar2,
    /// setKey, segments, missingSegments}], poster, groups, date, articles,
    /// totalSize, password: bool, previewToken, hasImages, hasNfo}] or [false, error]. Parse an .nzb without
    /// queueing it, so the Add NZB dialog can offer its files. `index` is what
    /// AddNzb's field 8 names; `setKey` groups the volumes of one archive set,
    /// empty for other files.
    InspectNzb              = 741,
    /// [] -> [ok, count]. Remove every Complete item from the list, files kept.
    /// The Usenet twin of ClearCompleted.
    ClearUsenetCompleted    = 742,
    /// [previewToken] (field 1, the cover's URL, is ignored: the token names it) -> [true, {images: [{name, kind: posted|frame|cover,
    /// data: bytes}], note}] or [false, error]. Search Details › Images: pictures of
    /// an NZB that InspectNzb/FetchMetaFile/InspectIndexerResult returned a
    /// `previewToken` for. Fetches only the articles needed; once per token (3 h).
    FetchNzbImages          = 743,
    /// [previewToken] -> [true, {nfos: [{name, text}], note}] or [false, error].
    /// Search Details › NFO: the .nfo files of the NZB, decoded (UTF-8 or CP437).
    /// Shown when the inspection says `hasNfo`; once per token (3 h).
    FetchNzbNfo             = 744,
    /// [kind: "web"|"nzb"|"torrent"|"roots", payload: map] -> [true, {archives: [{name,
    /// state: found|notPublished|noRoot|failed|timedOut, first?: hex, manifest?: hex, sites,
    /// password, entries: [{path, size, root: hex}], parts?: [name] (a multi-part set, opening
    /// volume first: one record for all)}]}] or [false, error]. Search/Transfers
    /// Details › Archive: what each archive holds (hoster.md §6.1), by Kad lookups; the reply
    /// comes when they end (up to 2 min). payload: web {links: [{url, name}]}; nzb
    /// {previewToken | usenetItem: id, files: [int]}; torrent {btih?: hex, btmh?: hex,
    /// names: [path]} | {torrentId}; roots {volumes: [{name, root: hex}]} | {hosterPackage: id}.
    LookupArchiveContents   = 745,
    /// [entries: [{root: hex, size, path}], folder: string, category: int] -> [ok, {added: int}].
    /// Archive entries downloaded by root from ed3k into incoming/<folder>/<path>.
    DownloadArchiveEntries  = 746,
    /// [target: {usenetItem: id} | {hosterPackage: id, hosterItem: id}, entries: {firstVolumeName:
    /// [path]}] -> [ok, true] or [false, error]. What a queued download extracts (hoster.md §6.1);
    /// empty entries: everything. Refused once its unpack started. LookupArchiveContents of a
    /// queued download answers kept: [path] per archive and editable: bool.
    SetArchiveEntries       = 747,
    /// [target: {usenetItem: id} | {hosterPackage: id, hosterItem: id}, archives: [{name, parts?:
    /// [name], entries: [{root: hex, size, path}]}], folder: string, category: int] -> [ok,
    /// {added: int, skipped: int, note?: string}] or [false, error]. #224: every entry of the
    /// archives is on disk here (LookupArchiveContents entry local: true): the entries come by
    /// root from those files (DownloadArchiveEntries), the archives' volumes are skipped in the
    /// queued download (Usenet files skipped, hoster items removed).
    TakeArchiveFromDisk     = 748,
    /// [folders: [string]] -> [ok, {files, candidates, hashed, matched, paths: [string]}] or
    /// [false, error]. #224 folder scan (docs/biglybt-locate-files.md): the folders (on the
    /// core's disk) walked for files of the size of an open ed3k download of any network, those
    /// hashed; a root that matches is copied from there. The reply when the scan ends.
    LocateLocalCopies       = 749,

    // -- eNode meta search (750-754) -------------------------------------------
    //
    // Torrent/Usenet rows an eNode server blends into eD2K search answers. A row
    // is recognised by its meta hash (`metaKind` in GetSearchResults), never by
    // its name. The metafile comes from that server's Meta API, which may need
    // an account. Every failure carries a MetaStatus map as the LAST field:
    //   {status: MetaStatus, serverName, serverAddr: "addr:port", authMode,
    //    registrationUrl, accountUrl, msgCode, pendingSteps: [{title, kind, url}]}

    /// [searchID, hash, (row), (inspect: bool), (siblings: [hash])] -> [true, {content: bytes,
    /// fileName, kind, (inspection | inspectError), (rowFileIndex), (rowFiles)}] or [false, error, meta].
    /// Torrent rows: rowFiles = the torrent file indices this row and its siblings
    /// (other picked rows of the same torrent) stand for; absent when one is the
    /// whole torrent or btMetaSelectedFileOnly is off. rowFileIndex: the row's own file, -1 whole set (NZB with inspect too).
    /// For saving the .torrent/.nzb in the GUI; capped below MaxPayloadSize.
    /// `inspect` adds the parsed file for the row's Details: InspectNzb's map for
    /// an NZB, BtBridge::inspectTorrent's for a torrent. The daemon keeps fetched
    /// files 3 h (MetaFileCache), so a Download after Details does not fetch again.
    ///
    /// Optional `row` {name, metaKind, metaCatalogId, metaServers: [[ip, port]]}
    /// is used when the search is gone (a tab restored after a restart).
    FetchMetaFile           = 750,

    /// [searchID, hash, force, category, priority, paused, (row), (siblings),
    /// (unchecked)] -> the AddNzb reply ([ok, itemId|error, outcome]) plus meta as
    /// field 3. Usenet rows only: the daemon fetches, verifies and queues the NZB.
    /// `row` as above. `siblings`: hashes of the other picked rows of the same
    /// NZB (usenetMetaSelectedFileOnly). `unchecked`: NZB file indices unchecked
    /// in the Details window, overriding that option (empty = all); absent = not
    /// chosen there. Field 9 `entries` {firstVolumeName: [path]}: archive entries to
    /// extract (hoster.md §6.1); field 10 `password`: an archive password.
    DownloadMetaResult      = 751,

    /// [serverAddr] -> [true, {meta keys + loggedIn, username, state,
    /// expiresAt}] or [false, error, meta]. AccountApi.GetAuthStatus.
    GetMetaAuthStatus       = 752,

    /// [serverAddr, username, password] -> [ok, error, meta + loggedIn,
    /// username, state]. AccountApi.Login; the daemon keeps the token, never
    /// the password.
    MetaLogin               = 753,

    /// [serverAddr] -> [ok, error]. AccountApi.Logout, then forget the token.
    MetaLogout              = 754,

    // -- Usenet, continued (755-799) -------------------------------------------

    // 755, 756 free (were GetUsenetArchivePreview, RecoverUsenetArchive: now 1236, 1237)

    // -- BitTorrent (800-899) -------------------------------------------------
    //
    // The block of research doc §5.1. A torrent is named by its id, minted by the
    // daemon: "bt:v1:<40 hex>" or "bt:v2:<64 hex>" (src/bt/BtIds.h). Rows are the
    // CBOR maps of src/daemon/BtBridge.cpp. 503 = the BitTorrent module is not built
    // or not running.

    /// [] -> [{id, name, savePath, state, size, done, progress, rateDown, rateUp,
    ///         peers, seeds, peersTotal, seedsTotal, downloaded, uploaded,
    ///         sessionUploaded, failedBytes, error,
    ///         hashV1, hashV2, paused, hasMetadata, private, addedAt, completedAt,
    ///         seedingSeconds, queuePosition, pieceMap, lackMap, pieces, pieceLength,
    ///         numFiles, eta, comment, creator, createdAt, lastActivity,
    ///         activeSeconds, haveBytes, totalSize, availability}]
    /// [since: int64] -> {serial, full, count, rows, removed}, as GetUsenetQueue.
    GetTorrents             = 800,
    /// [data: bytes, savePath: string (empty = BT download dir, or the category's folder), paused: bool,
    ///  i2pOnly: bool?, stopAfterMetadata: bool?, wantedFiles: [int]?, category: int?] -> {outcome, id, message};
    /// outcome is BtAddOutcome (0 added, 1 duplicate, 2 invalid, 3 not running,
    /// 4 failed). An optional field absent or null = the core's default.
    /// wantedFiles: file indices to download, the rest skipped; absent/empty = all.
    /// On a duplicate those files are switched on in the listed torrent.
    /// category: download category index; absent/null/0 = auto-category by name. Added only,
    /// a duplicate keeps its own.
    AddTorrentFile          = 801,
    /// [uri: string, savePath: string, paused: bool, i2pOnly: bool?,
    ///  stopAfterMetadata: bool?, (field 5 unused: null), category: int?] -> {outcome, id, message}
    AddMagnet               = 802,
    /// [id: string, deleteFiles: bool] -> bool
    RemoveTorrent           = 803,
    /// [id: string] -> bool
    PauseTorrent            = 804,
    /// [id: string] -> bool
    ResumeTorrent           = 805,
    /// [id: string, withPieces: bool = false] ->
    ///                 {files: [{index, path, size, done, priority, pad,
    ///                           availability, lacking, pieceMap?, lackMap?}],
    ///                  peers: [{address, client, progress, rateDown, rateUp,
    ///                           downloaded, uploaded, seed, encrypted, utp, source,
    ///                           flags}],
    ///                  trackers: [{url, tier, working, message, seeds, peers,
    ///                              downloaded, nextAnnounce, updating, fails,
    ///                              hasError}],
    ///                  availabilityMap: bytes, options: {see SetTorrentOptions},
    ///                  paused: bool}
    /// pieceMap/lackMap: as GetTorrents, of the file's own pieces; withPieces and unfinished only
    /// flags: Transmission's peer letters; nextAnnounce: seconds, -1 = none
    /// ed3kPeers: [GetDownloadSources ed3k row + fileName] of a torrent joined with ed3k
    GetTorrentDetails       = 806,
    /// [id: string, priorities: [int 0..7, one per file]] -> bool
    SetTorrentFilePriorities = 807,
    /// [id: string] -> bool
    RecheckTorrent          = 808,
    /// [id: string] -> bool
    ReannounceTorrent       = 809,
    /// [id: string, {downloadLimitKb, uploadLimitKb, maxPeers, maxUploads, ratioMode,
    ///  ratioPercent, seedTimeMode, seedTimeMinutes, minSeedsMode, minSeeds}] -> bool
    /// Limits in KiB/s, 0 = none; maxPeers / maxUploads 0 = default; modes are BtLimitMode
    /// (0 global, 1 unlimited, 2 custom)
    SetTorrentOptions       = 810,
    /// [id: string, urls: [string]] -> bool
    AddTorrentTrackers      = 811,
    /// [id: string, urls: [string]] -> bool
    RemoveTorrentTrackers   = 812,
    /// [ids: [string]] -> [ok, {id: [url]}] tier order; unknown ids left out
    GetTorrentTrackerUrls   = 813,
    /// [ids: [string], add: [string], remove: [string], exact: bool] -> [ok, changed: int]
    /// One edit for many torrents (#143). New URLs go to the last tier. exact: each list
    /// becomes `add`, `remove` ignored. changed: torrents whose list changed.
    EditTorrentTrackers     = 814,
    /// [ids: [string], options: {any SetTorrentOptions keys}] -> [ok, changed: int]
    /// Options… for many torrents (#143): only the keys sent change, the rest stay.
    /// changed: torrents whose options changed.
    SetTorrentOptionsMany   = 815,
    /// [ids: [string]] -> [ok, {id: {see SetTorrentOptions}}]; unknown ids left out
    GetTorrentOptionsMany   = 816,
    /// [id: string] -> [ok, {data: bytes (.torrent), name}] (#196); error 404/409: no
    /// such torrent / no metadata or v2 piece layers yet
    ExportTorrent           = 817,
    /// [] -> {running, listenPort, listening, dhtNodes, torrents, rateDown, rateUp}
    GetBtStatus             = 818,
    /// [] -> [ok, map]. The BitTorrent branch of the Statistics window; answered
    /// with the engine off too (the totals are core's).
    /// { session: BtCounters, cumulative: BtCounters,
    ///   current: { running, downRate, upRate (B/s payload), downLimitKb, upLimitKb
    ///              (0 = none), peers, dhtNodes,
    ///              torrents: { count, downloading, seeding, paused, checking, queued,
    ///                          error, totalBytes, doneBytes, leftBytes } } }
    GetBtStats              = 819,
    /// Torrent creator (#191), works with the engine off. [{path, onlyFiles: [string]
    ///  (names below a folder path; empty = all), format (0 v1, 1 v2, 2 hybrid),
    ///  pieceSize (bytes, 0 = auto), private, ignoreDotfiles, trackers: [string] ("" = next
    ///  tier), webSeeds: [string], comment, source, seed: bool}] -> [ok, jobId: int].
    /// PushTorrentCreation reports progress, PushTorrentCreated the end.
    CreateTorrent           = 820,
    /// [jobId: int] -> bool (false: no such running job)
    CancelTorrentCreation   = 821,
    /// [jobId: int] -> [ok, {data: bytes (.torrent), name}]; kept 1 h after the job
    GetCreatedTorrent       = 822,
    /// [id: string, folders: [string]] -> [ok, {files, candidates, hashed, linked, partial,
    /// copied, failed}] or error. #224: unfinished files found in the folders (core's disk),
    /// proved by the torrent's hashes, used in place, then rechecked; v1 files with an
    /// unprovable edge piece: their proved pieces copied in. The reply when it ends.
    LocateTorrentFiles      = 823,
    /// [id: string, fileIndex: int (-1: the core picks, the largest playable file first),
    /// fetch: bool] -> [ok, {index, name, size, path (core's disk), gaps: [start, end, ...]
    /// (inclusive), complete, skipped (not selected for download), canRecover}] or error.
    /// What Preview of a torrent file opens; fetch: its first and last pieces come first.
    GetTorrentFilePreview   = 824,
    /// [items: array of magnet strings or .torrent bytes] -> [ok, types: array of int]. Each in
    /// GetKnownTypes numbering: 2 in the list, 3 removed complete, 4 removed unfinished (BT
    /// history, rememberCancelledFiles), 5 none or unreadable. Engine off: history only.
    GetTorrentKnownTypes    = 825,   // was RecoverTorrentArchive, now CreateArchivePreview 1237
    /// [torrentBytes] -> [ok, BtBridge::inspectTorrent's map] or [false, error]. Parse a
    /// .torrent without adding it: the Add Torrent dialog's file tree. `files[].index` is
    /// what AddTorrentFile's wantedFiles names. Works with the engine off.
    InspectTorrentFile      = 826,
    /// [ids: [string], category: int (0 = none)] -> [ok, changed: int]. Files stay where they
    /// are; the category's folder only decides where a new torrent is saved.
    SetTorrentCategory      = 827,
    /// [on: bool, own?: bool] -> [ok] — toolbar Connect / Disconnect: off = no DHT and no tracker requests,
    /// torrents and their peers go on. This run only; a user's eD2K, Kad or ed3k connect turns
    /// it on again, but not after an off with own (the Torrents window's button): that ends with
    /// on only. GetBtStatus: `connected`.
    SetBtConnected          = 828,
    /// [id: string, name: string] -> [ok] or error. Renames the torrent's folder (single file:
    /// the file) on disk; its name in GetTorrents follows. All files or none, the reply when
    /// done. Refused: name in use there, no metadata, files being moved or located.
    RenameTorrent           = 829,

    // -- ed3k (1000-1049; more in 1100-1149) -----------------------------------------------------
    //
    // The ed3k node (packmule, src/ed3k). Maps of src/daemon/Ed3kBridge.cpp. Answered
    // with the node off or not built too (available / running false).

    /// [] -> [ok, {available, running, starting (waits for the core to load), udpPort, nodeId (hex), contacts, class4, class6
    ///   (0 unknown, 1 open, 2 cone, 3 symmetric), natChecking (bits 0 v4, 1 v6: reach
    ///   test without verdict), natUntested (bits 0 v4, 1 v6: verdict not open, but no
    ///   test proved it: no prober / no 2nd site), router, wireSent, wireRecv (bytes),
    ///   relays4, relays6: [{address "ip:port", node (hex)}] (§9.4, the Kad buddy),
    ///   leavesServed: [{address, node, hop}] (leaves we relay for: buddies served),
    ///   indexNodes: [{address, node, state (0 waiting, 1 dialling, 2 connected, 3 given up),
    ///                current, tries, upSecs, rttMs (0 none), agent, nick}] (§11),
    ///   users, usersExperimental (eMule's Kad estimates: table, lookups), files, leafPct,
    ///   rateUp, rateDown (B/s), limitUpKb, limitDownKb (0 = none),
    ///   stats: {connections, lookups, records, recordBytes, published, queueLen,
    ///           bannedNodes, bannedHosts, sentFile, sentOther, recvFile, recvOther},
    ///   session, cumulative: Ed3kCounters (stats/NetworkCounters.h; session = this daemon run)
    ///     + clientsIPv4, clientsIPv6 (distinct nodes connected, RouteCensus),
    ///   queue: {slotCount, holders, waiting} (engine's upload queue policy, while running;
    ///          holders, waiting of both nodes while hiding),
    ///   credit: {enabled, configured, endpoints, address, problem, balance (µ, -1 unknown),
    ///           mature, overdrawn, lastTxWhat, lastTxState, lastTxRevert, lastTx,
    ///           receiptsSigned, kibSigned, receiptsTaken, kibTaken, slotHints, lateBids,
    ///           pendingReceipts, pending (µ, not settled yet, estimate), coin (gas of a settlement:
    ///           0 not read, 1 too little, 2 enough), spent (µ signed, not settled), nextSettle
    ///           (unix s, 0 none), settling, viaRelay, earnRate (µ/h), cappedPeers (at the weekly
    ///           limit of 10 GiB), weekEnd (unix s),
    ///           wrongChain: [endpoint], stakeRate (uint256 hex, "" unknown), stakeDelay (s),
    ///           claims: [{id, to, amount (uint256 hex), readyAt, state}]},
    ///   hoster: {..., loading?: {listed (-1: still listing), read, all: any package may get items, packages[]: else these ids}: unfinished items still read
    ///           from the temp dirs, they come in as found}}]
    GetEd3kStatus           = 1000,

    // ed3k friends and chat (1001-1009, src/daemon/Ed3kFriendsBridge.cpp). Keys (32 B) and
    // nodes (16 B) as hex; a chat is keyed by node. Failure: [false, {error: ed3k::Error}].
    /// [] -> [ok, {running, starting (as GetEd3kDownloads), friends: [{key, node, name, mutual, asking, heldLink, addr,
    ///   lastSeen, friendSlot, paired (a phone of ipc.tunnelPeers)}], requests: [{key, node, text, issued}]}]
    GetEd3kFriends          = 1001,
    /// [link: string, text: string] -> [ok, {key}]; text goes with a request (`r`), <= 96 B
    AddEd3kFriend           = 1002,
    /// [key] -> [ok]
    RemoveEd3kFriend        = 1003,
    /// [key, accept: bool] -> [ok]
    AnswerEd3kFriendRequest = 1004,
    /// [withRequest: bool, name: string] -> [ok, link: string]
    GetEd3kMyFriendLink     = 1005,
    /// [node, text, edits (an own message's id, 0 none), retract] -> [ok, ids: array] (chat.md §2); each id ends as PushEd3kChatSent / _Failed
    SendEd3kChat            = 1006,
    /// [node, clear: bool] -> [ok] — the chat window closed; clear: its log goes too
    EndEd3kChat             = 1007,
    /// [key, enabled: bool] -> [ok] — the friend slot (one for both networks: clears the eD2K one)
    SetEd3kFriendSlot       = 1008,
    /// [node] -> [ok, {editSecs, retractSecs, messages: [entry]}], oldest first. node "": [ok, {chats:
    ///   [{node, name, last: entry, arrivals: [at]}]}], arrivals: of the messages received. The core's log of
    ///   this run (memory only). entry: {at (ms, unique, rising), id, mine, text, state (0 sending, 1 sent,
    ///   2 failed), why: ED3K_ASK_*, retryAfter: s, whole (can be changed), edited, retracted}
    GetEd3kChatLog          = 1009,

    // ed3k readable names and websites (1010-1019, src/daemon/Ed3kNamesBridge.cpp, name.md).
    // Zones/keys as hex. Failure: [false, {error: ed3k::Error}] (0: no node).
    /// [text: string (ed3k:name link, petname, alice, a domain, a handle)] -> [ok, {id}];
    /// PushEd3kNameResolved / PushEd3kNameFailed follow with that id
    ResolveEd3kName         = 1010,
    /// [id] -> [ok, {links: [string], url: string}] — the user opens it (pinned, §4.4);
    /// url: the website of the first ed3k:set link (empty: none, open the links)
    OpenEd3kName            = 1011,
    /// [] -> [ok, {running, sitePort, pins: [{name, zone, since, how, howA, howB, vouched,
    ///   link}], petnames: [{text, zone, shareable}], lists: [{id, link, label, entries,
    ///   refused}]}] (lists in the user's order: the first wins)
    GetEd3kNames            = 1012,
    /// [text, zone (hex or base32), shareable: bool] -> [ok]
    SetEd3kPetname          = 1013,
    /// [text] -> [ok]
    RemoveEd3kPetname       = 1014,
    /// [name] -> [ok] — only the user changes a pin
    UnpinEd3kName           = 1015,
    /// [name, on: bool] -> [ok] — vouching publishes a claim (§4.2)
    VouchEd3kName           = 1016,
    /// [link (ed3k:set), label] -> [ok, {id}]
    FollowEd3kNameList      = 1017,
    /// [id] -> [ok]
    UnfollowEd3kNameList    = 1018,
    /// [id, place] -> [ok] — 0 = first
    MoveEd3kNameList        = 1019,

    // ed3k credits (1020-1027, 1222-1223, src/daemon/Ed3kCreditBridge.cpp, credit.md). The credit key is
    // a secret: these go to a local GUI only (403 for a remote one); never logged.
    // Failure: [false, {error: string}]. The rest is in GetEd3kStatus "credit".
    /// [] -> [ok, {address}] — a new key replaces credit.key (a new address, §2)
    NewEd3kCreditKey        = 1020,
    /// [key: hex (64)] -> [ok, {address}] — replaces credit.key
    ImportEd3kCreditKey     = 1021,
    /// [] -> [ok, {key: hex (64), address}]
    ExportEd3kCreditKey     = 1022,

    // -- ed3k stake (batch 12): the stake token of credit.md §6.7 (Ed3kCreditBridge). The main
    // credit key only, never the anonymous one (§9.1). Failure: [false, {error}] (ed3k::Error
    // as int, 0: no node / credits not in use).
    /// [micro: int (µ credits), to: string (0x + 40 hex)] -> [ok] — a burn cannot be undone
    /// and is public (§6.7, §9); the claim follows as PushEd3kStakeClaims
    BurnEd3kStake           = 1023,
    /// [id: int] -> [ok] — claimStake of a kept claim (ready); PushEd3kStakeTx / _Claims follow
    ClaimEd3kStake          = 1024,
    /// [] -> [ok, {claims: [{id, to, amount (uint256 hex), readyAt, state (0 waiting,
    ///   1 claiming, 2 paid)}], rate (uint256 hex, "" unknown), delay (s), address}]
    GetEd3kStakeClaims      = 1025,
    /// [] -> [ok] — reads every claim not paid again (stakeClaims); PushEd3kStakeClaims follows
    RefreshEd3kStakeClaims  = 1026,
    // -- ed3k stake typed ids (batch 13), Ed3kCreditBridge. Claims also carry burnTx, claimTx
    // (hash hex, "" unknown). ClaimEd3kStake takes a kept id or one read by this (§9.1)
    /// [id: int] -> [ok] — reads stakeClaims(id) of any id; PushEd3kStakeLookup follows
    ReadEd3kStakeClaim      = 1027,
    // -- highspeed download per file (Transfers menu), Ed3kCreditBridge
    /// [[MD4 (32 hex) or root (64 hex)]] -> [ok, {configured, autoActive, factor (tenths, the
    ///   prefs'), onError, onNeeded, manualError, manualNeeded (Set's error and needed of mode 1 and
    ///   of mode 2 at the lowest factor; error 0 = may), files: [{h, mode (0 off, 1 the prefs' factor, 2 own), factor (tenths, mode 2)}]}]
    ///   — only files with an ed3k root
    GetEd3kCreditFiles      = 1222,   // was 1028: AddEd3kPassLink's
    /// [[hash], mode, factor (tenths, mode 2)] -> [ok, {set: n}]. Failure: [false, {error: 1 not
    ///   in use, 2 overdrawn, 3 not enough credits, 4 autostart running (mode 0), needed (µ, 3)}]
    SetEd3kCreditFiles      = 1223,   // was 1029: AnswerEd3kPaidScopes'
    /// [] -> [ok] — a GUI shows the HighSpeed Credits counter: sent every 30 s while it does; the
    ///   core reads the balance every ed3k.credit.visibleReadS (YAML) until 75 s after the last
    WatchEd3kCredits        = 1225,

    // ed3k plumbing (1030-1039): node list sources (bootstrap.md §3), Ed3kBridge.cpp
    /// [link: string (ed3k:nodes?url=…&key=…)] -> [ok, {ask}]; PushEd3kBootstrapAsk follows.
    /// Failure: node off, link invalid
    OpenEd3kNodesLink       = 1030,
    /// [ask: int, yes: bool] -> [ok]; yes adds the source to ed3kNodeLists
    AnswerEd3kBootstrapAsk  = 1031,
    // -- ed3k other links (batch 15), src/daemon/Ed3kLinksBridge.cpp. The GUI asks the user
    // first. Failure: [false, {error}] (0 no node, else ed3k::Error)
    /// [link (ed3k:node, Protocol.md §13.2)] -> [ok, {lookups}] — its endpoints bootstrapped
    OpenEd3kNodeLink        = 1032,
    /// [link (ed3k:cache, http-source.md §4.1: a credential, never logged)] -> [ok, {servers}]
    /// — configured with the others, kept in ed3kCacheServers
    AddEd3kCacheLink        = 1049,
    /// [file: bytes] -> [ok, {nodes}] — a node list file opened by hand (bootstrap.md §3)
    OpenEd3kNodeListFile    = 1137,

    // ed3k Kad window (1200-1209), Ed3kKadBridge.cpp. Failure: [false, {error}], 0 = no node.
    /// [] -> [ok, [{id, ip, port, family (4|6, dialled first), dual, cc, distance (hex, "" = own
    /// address unknown), fails, dialledIn, checkInS, agent (Hello.agent, "" = not met since
    /// restart)}]] — one row per node
    GetEd3kKadContacts      = 1200,
    /// [] -> [ok, [{id, purpose, target (hex), kind, store, answered, asked, candidates,
    /// ended, endedAgoMs}]] — running lookups, then up to 32 ended, newest first
    GetEd3kKadLookups       = 1201,
    /// [lookup id] -> [ok, [{id, distance (hex), from: [index], asked, askedAgoMs, answered,
    /// failed, closer}]] — candidates by distance for the lookup graph; error NotFound: gone
    GetEd3kKadLookupGraph   = 1202,
    /// [comment] -> [ok, {file: bytes}] — own contacts as a signed node list (bootstrap.md §3)
    ExportEd3kNodeList      = 1203,
    /// [link?] -> [ok] — fetch node lists from the sources now (bootstrap.md §3); link: the
    /// update manifest's "ed3kNodes" ed3k:nodes link, one more source for this run
    FetchEd3kNodeLists      = 1204,
    /// [on: bool] -> [ok] — connect or disconnect the node for this run (toolbar Connect);
    /// starts as the autoConnect pref, ed3kEnabled still gates it
    SetEd3kConnected        = 1205,
    /// [countOnly?] -> [ok, [rows as GetKadIncoming; type: KadRequest.kind + 100 × (0 find, 1 search,
    /// 2 store)]] — recent KadRequests other nodes sent this node, newest first; countOnly: [ok, count]
    GetEd3kKadIncoming      = 1206,
    /// [id] -> [ok, as GetKadIncomingGraph; ids are routing ids, `node` the node ID] — one
    /// request for the incoming search graph
    GetEd3kKadIncomingGraph = 1207,
    /// [] -> [ok] — reach tests of both families now ("Recheck Firewall" of the ed3k page), the
    /// port mapping too; natChecking of GetEd3kStatus shows them
    RecheckEd3kFirewall     = 1274,
    /// [] -> [ok, {text (decline.txt), running, loaded: {roots, ed2k, keys, kinds, keywords},
    /// invalid: [line], dropped, urls: [url], urlStatus: [{url, fetchedAt, triedAt, error,
    /// entries, fetching}]}] — §10.3 declined records (declined-records.md); loaded: what
    /// the running node uses (URL lists merged), else the file parsed. Works with the node off.
    GetEd3kDeclined         = 1208,
    /// [text, urls] -> [ok, as GetEd3kDeclined] — decline.txt written, the node reads it at
    /// once; urls (array): pref ed3k.declineUrls, a change fetches them
    SetEd3kDeclined         = 1209,

    // -- Link Grabber (1210-1219, hoster.md "Link Grabber"), Ed3kHosterBridge.cpp. A package:
    // {id, name, passwords: [string], source, destDir (empty: incoming), added (ms)}; a link: {id, packageId, url, name, host,
    // size, status (Ed3kHosterJoin::LinkStatus: 0 checking, 1 online, 2 offline, 3 unknown),
    // enabled, dupe (a hoster download already), priority (package and link: JD's, -3..3, 0 default;
    // the downloads keep it), variants?: [{name, height (0: no video)}] (media
    // qualities, JD variants), variant?: index of the chosen one}. Failure: [false, {error}]
    /// [] -> [ok, {packages: [package], links: [link], crawling: int, deep: bool (crawls pages)}]
    GetLinkGrabber          = 1210,
    /// [text: string, source: string, deep: bool, package: string, passwords: [string], ask: bool,
    ///  clipboard: bool, paused?: bool, destDir?: string, remember?: bool] -> [ok, {token}]; crawls the http(s) links of text. ask: no list, the
    /// links come back as PushHosterLinks item 0 with {token, grab: true, clipboard, source, code}
    /// (the GUI asks which to add); clipboard: links no plugin takes are dropped silently;
    /// paused: their packages start their downloads paused; destDir: they download there (empty: the
    /// remembered one, ed3k.hoster.grabberAddDir); remember: the Add Links dialog's, kept as that.
    /// Failure while hoster downloads or the resolver are off, or with no links
    GrabLinks               = 1211,
    /// [packageIds: [int], name: string (empty: kept), passwords?: [string]] -> [ok];
    /// [packageIds, "", null, destDir: string (absolute), linkIds: [int]]: "Download to" of the packages
    /// and the links; only some links of a package: they move to one of the same name there
    EditGrabberPackages     = 1212,
    /// [linkIds: [int], enabled: bool] -> [ok]
    SetGrabberLinksEnabled  = 1213,
    /// [linkIds: [int], packageId: int (0: a new package), newName: string] -> [ok, {packageId}];
    /// [[], 0, "", splitPackageIds: [int]]: one package per hoster of each
    MoveGrabberLinks        = 1214,
    /// [linkIds: [int], packageIds: [int], cleanup: string ("offline"|"disabled"|"dupes"|"all"; empty:
    ///  the ids)] -> [ok]
    RemoveGrabberLinks      = 1215,
    /// [linkIds: [int], packageIds: [int]] -> [ok]; checks them again
    RecheckGrabberLinks     = 1216,
    /// [packageIds: [int], linkIds: [int], includeOffline: bool] -> [ok, {ids: [hoster item]}];
    /// enabled links become hoster downloads, one package each, and leave the list
    ConfirmGrabberLinks     = 1217,
    /// [] -> [ok]; stops the crawls
    AbortGrabberCrawls      = 1218,

    // -- Add account dialogs (Ed3kHosterCatalog, as JD's)
    /// [] -> [ok, {hosts: [{host, name?, multi?, solver?}], asking: bool}]: every resolver plugin
    /// that takes a premium account, as last known; asking: PushHosterCatalog {hosts} follows
    GetHosterAccountHosts   = 1219,
    /// [hosts: [string]] -> [ok, {icons: {host: bytes (PNG; empty: the site has none)}}]; the
    /// others are fetched, a PushHosterCatalog {icons} each
    GetHosterFavicons       = 1220,
    /// [host, user, code] -> [ok]; the confirmation code a login asked for (any account check or a
    /// download; PushHosterAccount error "code", any GUI shows it); empty code cancels. Local clients only
    AnswerHosterAccountCode = 1221,
    /// [] -> [ok]; background checks of the stored logins not checked for an hour;
    /// PushHosterAccount each (Ed3kStatus hoster.accounts: checking)
    CheckHosterAccounts     = 1224,
    /// [linkIds: [int], name: string] -> [ok, {changed: int}]; the Link Grabber links with a variant
    /// of that name (a media quality) switch to it and are checked again
    SetGrabberLinkVariant   = 1226,
    /// [packageIds: [int], linkIds: [int], priority: int (-3..3)] -> [ok]; JD's Priority, the
    /// downloads made of them keep it
    SetGrabberPriority      = 1227,
    /// [packageIds: [int], linkIds: [int], find: int] -> [ok]; "Find links on ed3k" of them alone:
    /// 1 on, -1 off, 0 as the package, else as the switch; the downloads made of them keep it
    SetGrabberFind          = 1228,

    // -- remote streaming + pairing (1230-1239): daemon/IpcStreamBridge.cpp. File bytes over the
    // IPC link itself, so a phone (qDonkey) needs no second port. id: 32 hex (eD2K hash of a
    // download or shared file), 64 hex (root of an ed3k download, or of a file being uploaded),
    // CreateArchivePreview's, or the `root` of a finished job of another network whose row says
    // `readable` (its largest file; StatStream names it). Stateless: no open/close.
    // Failure: [false, {error: string}].
    /// [id] -> [ok, {name, size, complete, seekable (downloadSeeking on and unfinished)}]
    StatStream              = 1230,
    /// [id, offset, maxLen (<= 1 MiB), player?] -> [ok, {data: bytes, size, availableEnd, complete}];
    /// seeking on: waits up to ~15 s for bytes at offset (fetched first), then empty data
    /// with waiting: true (ask again). Off: the file as it is on disk. player: a media player
    /// reads, number of its connection (1.., rising): the newest one's bytes come first, and
    /// while nobody sends it passes missing parts (previewSkipsGaps). Without it no filler is sent.
    ReadStream              = 1231,
    /// [pair?] -> [ok, {fingerprint (IPC TLS cert, "AB:CD:.."), port, tunnel, nodeId, endpoints,
    /// relays ["<node hex>@ip:port"], udpPort, friendLink (ed3k:friend of the node), seeds (Kad
    /// contacts, as relays), lan ["ip:port"], with pair: pairSecret (hex, 10 min, one use),
    /// pairLink (open ed3k:friend link, a credential: finds the core in Kad)}] —
    /// pairing code for a phone (Ed3kTunnelBridge, libs/qDonkey/docs/ed3k-tunnel.md)
    GetIpcIdentity          = 1232,
    /// [] -> [ok, {enabled (web interface on), port, https, listen (its address, empty: all),
    /// hosts [address: LAN, then public], id, secret}] — the web interface for a phone's browser:
    /// GET /ui/hello?id=<id>&n=<nonce> answers HMAC-SHA256(secret, "emuleqt-web" || nonce) in hex, so the
    /// phone knows its core; /?ticket=<id>.<secret> signs in, once, within 2 min
    GetWebAccess            = 1273,
    /// [node id hex, name (empty: kept or "Phone N"), node key hex?] -> [ok] — a phone paired
    /// on the LAN may use the ed3k tunnel; with the key it becomes an ed3k friend
    RegisterTunnelPeer      = 1233,
    /// [] -> [ok, [{nodeId, name}]] — phones paired for the ed3k tunnel
    GetTunnelPeers          = 1234,
    /// [node id hex] -> [ok] — unpairs a phone; its open tunnel closes
    RemoveTunnelPeer        = 1235,

    // -- Archive Preview, every network (1236-1238): daemon/ArchiveListingBridge.cpp. kind
    // "ed2k" (hash of a download or shared file), "ed3k" (download root), "torrent" or "usenet"
    // (id + fileIndex: any volume; -1: the core picks)
    /// [kind, id, fileIndex, fetch: bool, scan: bool, wanted: [start, end, ...]] -> [ok, {index,
    /// name, size, joined, complete, listed, waiting (its headers are fetched), skipped (not
    /// selected for download), canRecover; scan off, for a client on the core's disk: path, gaps
    /// [start, end, ...] (inclusive) or volumes: [{path, size, gaps}]; scan on: listing:
    /// ArchiveListing::toCbor}] or error. fetch: the table of contents comes first; eD2K and
    /// ed3k: only with Download seeking, and wanted is what the client's last scan missed
    GetArchiveListing       = 1236,
    /// [kind, id, fileIndex, transfer: bool] -> [ok, path (core's disk), transfer on: {id, name,
    /// size}] or error. A readable archive from what has arrived, into a file of its own; the
    /// download is only read (MFC "Create preview file"). transfer: for this client to read with
    /// ReadStream(id), deleted on DropArchiveCopy, when the client goes, or unread for 10 min
    CreateArchivePreview    = 1237,
    /// [id] -> [ok]
    DropArchiveCopy         = 1238,
    /// [kind, id, fileIndex, transfer: bool, entries: [name], folder] -> [ok, {files: [{path
    /// (under the folder), size, transfer on: id}]}] or error. The named entries, unpacked: a
    /// download in progress from its preview file (CreateArchivePreview). transfer off: into
    /// folder, a client on the core's disk (error 412: no such folder there); on: each file for
    /// ReadStream(id) as CreateArchivePreview's
    ExtractArchive          = 1239,
    /// [kind, id, fileIndex (-1: the largest), fetch: bool] -> [ok, the body of REST GET
    /// /api/v1/media/{kind}/{id}: {name, size, complete, status (ok, noMedia, insufficientData),
    /// waiting, format, length, video, audio, subtitles: [MediaTrack::toCbor without type]}] or
    /// error (406: why it can't be read). kind: as above, or "hoster". IpcClientHandler.cpp
    GetMediaInfo            = 1275,

    // -- ed3k set options (Ed3kSetsBridge.cpp; the rest of the sets at 1110-1119)
    /// [id, exts ([ext]; null: back to the author's or the default)] -> [ok] — the file types a
    /// set with policy download takes (file-set.md §5.3)
    SetEd3kSetFilter        = 1240,
    /// [id, dir ("" the default)] -> [ok] — refused once a file of the set is downloaded
    SetEd3kSetFolder        = 1241,
    // the GUI's "ed3k Folder": a set added as a torrent is. A set (GetEd3kSets) also has draft,
    // canUpdate (newer versions may come or be asked for), category, whole list of members
    /// [link (ed3k:set, or ed3k:file of a manifest), manifest (bytes of a .ed3kset, else empty),
    ///   name, {root (hex), size} of a search row instead of both] -> [ok, {set, existed (followed already: no draft)}] — fetched and shown, nothing
    ///   downloads before AcceptEd3kFolder; UnfollowEd3kSet drops it
    OpenEd3kFolder          = 1265,
    /// [id, {skipped: [path], dir ("" incoming; the folder goes below it), category, keep (new
    ///   versions download by themselves), paused}] -> [ok]
    AcceptEd3kFolder        = 1266,
    /// [id] -> [ok, set]
    GetEd3kSet              = 1267,
    /// [root (hex), size] -> [ok, {title, files: [{index, path, size}], total}] — a look into the
    ///   manifest of a search row; answered once fetched (up to 3 min)
    GetEd3kFolderFiles      = 1268,
    /// Ed3kOwnSetsBridge.cpp: [own set id] -> [ok, {name, data}] — the .ed3kset file to save
    GetEd3kOwnSetFile       = 1269,
    /// [key, name (empty: none)] -> [ok] — an ed3k friend's name here (Ed3kFriendsBridge); a paired
    /// phone's name in ipc.tunnelPeers follows
    RenameEd3kFriend        = 1270,
    /// [node (hex), title, addr, port] -> [ok] or [false, {error: Ed3kBrowse::Refusal}] — lists the shared
    /// files of an ed3k node (browse.md); addr + port "" / 0 for a friend. PushClientSharedFiles
    /// (node as the hash) per folder; why it failed goes to the status log
    BrowseEd3kNode          = 1276,
    /// [image: bytes (PNG/JPEG/GIF/BMP), type: string ("" = IMAGE, JD's CAPTCHA_TYPE), solver: string (a solver
    /// domain, "local", "" = any), length: int (letters, 0 = any; local OCR only)] -> [ok, {text, solver}]
    /// once a solver answered (seconds; minutes for 9kw.eu). The captcha solver accounts of Options › Hoster
    /// (Ed3kHosterBridge); costs the solver's price. Built with EMULE_LOCAL_OCR, "" tries the free local OCR
    /// first (solver "local"), then the accounts; "local" asks it only.
    /// Failure {error}: "off" (hoster downloads or solvers off), "unavailable" (no resolver / no local OCR),
    /// "bad" (no image, over 1 MiB, bad type or length), "noSolver", "unsolved", "busy" (8 at once), else the resolver's code
    SolveCaptcha            = 1271,
    /// [rooms: [room]] -> [ok, {identities: {room: code}}] — our member key in those rooms, for a phone
    /// (core/utils/RoomIdentity.h); rooms not known are left out. Secrets: to a local GUI only (403)
    ExportEd3kRoomIdentities = 1272,

    // -- hoster proxy store (proxy.md §10.1), daemon/Ed3kProxyBridge.cpp; (was: 1245-1249 free for it; now multi-author sets)
    /// [] -> [ok, {running, cap, used, seed (pref), rows: [{link (hex), size, name, host, have
    ///   (pieces), total, lastUse (s), pinnedUntil (s), seed, whole, root (hex, "" unknown),
    ///   sold (fetched from the hoster), uploaded (bytes), users (that got some), onDisk (bytes)}]}]
    GetProxyCache           = 1242,
    /// [action (1 remove, 2 seeding on, 3 seeding off, 4 export a decrypted copy), link (hex),
    ///   size, folder (4 only)] -> [ok]; export: the copy is written in the background, a
    ///   Hoster log line tells the end
    ProxyCacheAction        = 1243,
    /// Ed3kHosterBridge.cpp: [item id] -> [ok, {phase (Ed3kProxyBuyer::Phase), spent (µ credits, this
    ///   file), spentToday (µ, all), samples (open), disputes, ownChecked (pieces
    ///   fetched with the own account to compare), ownInconclusive (of them other, too late to count),
    ///   checksum (agreed by two proxies, a
    ///   claim), kadOnly (only Kad records say its links are one file), mirrors: [{host, state
    ///   ("used"|"waiting"|"no"|"left"|"out"), by ("root"|"checksum"|"kad"|""), note, pieces}],
    ///   proxies: [{node (hex), site, floor, price (µ/MiB), paid (µ), pieces, state
    ///   ("connected"|"checking"|"queued"|"turn"|"waiting"|"dropped"|"idle"), note, resumeAt (s), sampled, ownSampled,
    ///   host (the mirror it fetches, "" the file's own link)}]}]
    GetHosterProxyBuy       = 1244,

    // -- sets with several authors (multi-author-set.md, 2026-12-04), Ed3kOwnSetsBridge.cpp
    /// [] -> [ok, {coOwnerKey, issuerKey}] — this node's keys (base32), made once: an owner adds the
    /// co-owner key, a set's rules name the issuer key
    GetEd3kAuthorKeys       = 1245,
    /// [authorKey (base32 or hex), name, days (0: no end)] -> [ok, {cert}] — "ed3kcert:…" of this
    /// node's issuer key for the author (§3.2)
    IssueEd3kCert           = 1246,
    /// [invite ("ed3kgrant:…"), title, folder ("" = files), files: [path]] -> [ok, {id}] — joins
    /// another's set as a co-owner with this node's co-owner key (§1)
    JoinEd3kCoOwner         = 1247,
    /// [] -> [ok, {posts: [post]}] — posts from websites waiting for the user's yes (name.md §6.6);
    /// post = {id, link (of the set), title, files: [{path, size}], authorKey (base32; "" = a new
    /// key at the yes), certName}
    GetEd3kSitePosts        = 1248,
    /// [id, yes] -> [ok, {partId}] — the user's answer to a post: yes publishes it as a new version
    /// of this node's part of the set (Ed3kOwnSets::post), no drops it; [false, {error}]: gone or failed
    AnswerEd3kSitePost      = 1249,

    // hoster links (1100-1109, hoster.md), Ed3kHosterBridge.cpp. An item: {id, url, host,
    // name, size, done, speed, state (Ed3kHosterJoin::State), reason (Ed3kHosterJoin::Reason, the
    // GUI words it), reasonArg (technical, not localized), waitUntil (ms), verified, file, root,
    // packageId (0: none), package (its name), priority / packagePriority (JD's, -3..3, 0 default;
    // an item at 0 follows its package's; the free stream goes to the highest queued), viaProxy (downloaded through hoster proxies), unverified
    // (Complete, downloaded and not proven: not shared), hadProxy (details to ask: GetHosterProxyBuy)}
    /// [] -> [ok, {items: [item], status: {...GetEd3kStatus "hoster"...}}]
    /// [true] -> [ok, {sources: {id: [GetDownloadSources ed3k row + fileName]}}]: the ed3k
    /// sources of the items joined with ed3k
    GetHosterItems          = 1100,
    /// [text: string (links, one per line), files?: [[url, mirror…]], package?: string,
    ///  packageId?: int, passwords?: [string], entries?: {firstVolumeName: [path]}, paused?: bool,
    ///  destDir?: string, remember?: bool] -> [ok, {ids: [int]}]; paused: new items wait as Paused; destDir: an
    /// absolute folder the files land in and are shared from (empty: the remembered one, ed3k.hoster.addDir,
    /// else incoming; joining a package: its folder); remember: destDir is the Add Links dialog's, kept as that;
    /// passwords: archive passwords for the unpack (a container's); entries: only these
    /// archive entries are extracted (hoster.md §6.1);
    /// files given: one item per file, its other links tried when the first fails or is
    /// stuck, text ignored. package: the items form a new package (a folder under incoming);
    /// packageId != 0: they join that package instead. PushHosterItem follows each
    AddHosterLinks          = 1101,
    /// [id: int, op: "pause"|"resume"|"retry"|"remove"|"delete"|"password"|"proxy"|"proxyStop", password?: string] -> [ok];
    /// delete also removes a complete file; retry starts over from the first link and asks the
    /// puzzles of its hosters again; password: an archive password for its encrypted set, kept
    /// with its package and tried first, the extraction runs again (failure: none is wanted);
    /// proxy: downloaded through hoster proxies from now on (credits), proxyStop: no longer.
    /// [[id], op, priority?] -> [ok, {done}]: many at once (pause|resume|retry|remove|delete|priority);
    /// op "packagePriority": field 0 holds package ids. priority: -3..3 (JD's Priority), 0 default.
    /// ops "find" / "packageFind" the same way, value 1 on, -1 off, 0 follows: "Find links on ed3k"
    /// of these alone (item fields find, packageFind)
    /// [[id], "extract", overwrite: bool] -> [ok, {done: sets queued, error: why the first other one was not}]:
    /// extracts the archive sets of these items now; item fields archiveSet (key its parts share with those of
    /// its package, empty: no archive), archivePart (one of several by its name)
    HosterAction            = 1102,
    /// [puzzle: int, text: string, skipHoster?: bool] -> [ok]; empty text skips the puzzle;
    /// skipHoster: also every later puzzle of that hoster, until a retry
    AnswerHosterPuzzle      = 1103,
    /// [host, user, password] -> [ok]; PushHosterAccount follows (first one with "login": URL when the
    /// plugin waits for a browser login, error "puzzle" while a login's captcha is solved, or error "code" + codeText/codeTitle when it waits for a
    /// confirmation code: AnswerHosterAccountCode). Empty password: the stored login. Local clients only (a password)
    CheckHosterAccount      = 1104,
    /// [] -> [ok]; fetches a Java runtime into the eMuleQt folder (PushEd3kStatus shows progress)
    DownloadJavaRuntime     = 1105,
    /// [] -> [ok]; looks for a Java runtime again
    LocateJavaRuntime       = 1106,
    /// [] -> [ok, map]. The Hoster branch of the Statistics window; failure without a join.
    /// { session: HosterCounters, cumulative: HosterCounters,
    ///   current: { downRate (B/s), items: { count, downloading, queued, waiting, puzzle,
    ///              paused, needsUser, complete, failed, totalBytes, doneBytes, leftBytes } } }
    GetHosterStats          = 1107,
    /// [urls: array] -> [ok, {url: {account, via?, proxy?}}]; checks each link through the core as its
    /// download would (a links dialog of a web search row). The reply tells the login each would use
    /// (as PushHosterLinkCheck) before any check ends; PushHosterLinkCheck follows each.
    /// Failure while hoster downloads, the resolver or ed3kHosterCheckSearchLinks are off
    CheckHosterLinks        = 1108,
    /// [fileName: string, data: bytes (at most 4 MiB), grab: bool (optional)] -> [ok, {token}]; reads
    /// the links of a link container (DLC, RSDF, CCF; the extension of fileName picks the plugin). DLC
    /// asks JD's key service. PushHosterLinks follows with item 0 and its container map; grab (dropped
    /// onto the Link Grabber) puts the links there while it is on, the map says grabbed. Failure
    /// while hoster downloads or the resolver are off.
    /// Field 3 add: bool (optional, the phone app): all its links go into the downloads, no push and
    /// no GUI asks; answered once it was read: [ok, {added: int}] or [false, {error: "code: text"}]
    OpenHosterContainer     = 1109,
    /// [urls: string (links, one per line), crypted: string, jk: string, k: string, package: string,
    ///  passwords: [string], source: string] -> [ok, {token}]; a Click'n'Load post the GUI took
    /// on its port 9666 (hoster.md "Click'n'Load"). crypted + jk or k: JD's DummyCNL decrypts it.
    /// PushHosterLinks follows with item 0 and {token, cnl: true, source, code, text}. Failure
    /// while hoster downloads or the resolver are off, or with nothing to add
    AddClickNLoad           = 1139,

    // -- ed3k downloads (batch 12): plain ed3k files (search rows, ed3k:file links without bt=),
    // src/daemon/Ed3kDownloadsBridge.cpp. Roots (32 B) as hex. A download: {root, name, size,
    // done, rate (B/s), sources, transferring, state (0 downloading, 1 paused, 2 verifying,
    // 3 complete, 4 failed), priority (eMule's kPr*: 0 low, 1 normal, 2 high, 3 very high,
    // 4 very low), category, owner, path, addedOn, completedOn, error, webDropped (HTTP
    // sources not used under the anonymous key, absent: none), waitingHashes (true: sources
    // answered, none gave the block hashes yet; absent: no)}; a local GUI opens
    // `path` itself. Failure: [false,
    // {error: string (localized)}]. (1100-1109 were taken by the hoster links: 1140-1149.)
    /// [] -> [ok, {running, starting: the node waits for the core to load or the temp dirs are
    ///   still read, rows may be missing; downloads: [download]}]
    /// [since: int] — only what changed, as GetDownloads, + running; removed: [root]
    /// field 1 (bool): also the jobs of BitTorrent, Usenet and hosters outside single transfer mode
    GetEd3kDownloads        = 1140,
    /// [root, size, name, category, paused] -> [ok, {root}]
    AddEd3kDownload         = 1141,
    /// [link (ed3k:file without bt=), category, paused] -> [ok, {root}]
    AddEd3kDownloadLink     = 1142,
    /// [root, action (0 pause, 1 resume, 2 cancel (complete: leaves list), 3 priority, 4 category,
    /// 5 clear completed: root ignored, 6 preview prio, 7 cancel (complete: file deleted)), value] -> [ok]
    Ed3kDownloadControl     = 1143,

    // -- ed3k filter lists (batch 12): filter-list.md, src/daemon/Ed3kFiltersBridge.cpp.
    // Entry ids (16 B) as hex; subject 1 file root (first 16 B), 2 ed2k MD4, 3 author (node
    // ID); verdict 0 none, 1 fake, 2 harmful, 3 spam, 4 good. Failure:
    // [false, {error: ed3k::Error}] (0: no node).
    /// [] -> [ok, {running, lists: [{id, label, mode (bit 1 hide, 2 refuse), byHand, set (hex,
    ///   "" none), seq (-1 none yet), files, entries, waiting}], ownMode, own: [{subject, id,
    ///   verdict, reason}], batch 13: published: {link ("" none), title}}]
    GetEd3kFilters          = 1130,
    /// [link (ed3k:set), label] -> [ok, {id}]
    FollowEd3kFilter        = 1131,
    /// [id] -> [ok]
    UnfollowEd3kFilter      = 1132,
    /// [id (0: the own list), hide: bool, refuse: bool] -> [ok]
    SetEd3kFilterMode       = 1133,
    /// [subject, id (hex), verdict (0 takes it back), reason] -> [ok]
    SetEd3kFilterOwn        = 1134,
    /// [subject, id (hex)] -> [ok, {hide, refuse, shown, own (verdict, -1 none), ownReason,
    ///   said: [{filter, verdict, label, title, reason}]}]
    JudgeEd3kFilter         = 1135,
    /// [label, file: bytes (<= 4 MiB)] -> [ok, {id}] — a list file opened by hand (§2: no
    /// author, no updates)
    OpenEd3kFilterFile      = 1136,

    // -- ed3k rooms (batch 12): room.md, src/daemon/Ed3kRoomsBridge.cpp. Rooms (16 B) and post
    // ids (16 B) as hex, member keys as base32 (52, §1.1). A link with `s` is a credential:
    // never logged. Failure: [false, {error: ed3k::Error}] (0: no node).
    /// [] -> [ok, {running, starting, rooms: [{room, link, title, about, nick, owner, moderator, private,
    ///   closed, moderated, joined, neighbours, generation, keyHeld, keyMissing, memberKey,
    ///   mods: [key], members: [{key, nick, moderator, invites}], invitePosts: [{key, id, count}]
    ///   (moderators: hidden invite posts per author, §2.7), privateChat, batch 13: muted: [member ID hex],
    ///   notAdmitted (a member answered ROOM_MEMBER since the last join), hasInfo (its room info
    ///   is here; until then title is the link's)}], invites: [{id, room,
    ///   title, author, authorId, nick, sent, key}] (open private chat invites), privateMessages}]
    GetEd3kRooms            = 1120,
    /// [room, since?] -> [ok, posts: [{id, author, authorId, nick, moderator, sent, text, replyTo,
    ///   edited, retracted (room.md §2.8, only when true)}]]; since: only posts with `sent` from
    ///   then on (Unix seconds)
    GetEd3kRoomPosts        = 1121,
    /// [title, about, flags (ED3K_ROOM_PRIVATE 1, _CLOSED 2, _MODERATED 4), nick] -> [ok, {room, link}]
    CreateEd3kRoom          = 1122,
    /// [link (ed3k:room?...), nick] -> [ok, {room}]
    JoinEd3kRoom            = 1123,
    /// [room, dropRoomKey (owner: also delete the room key)] -> [ok]
    LeaveEd3kRoom           = 1124,
    /// [room, text, replyTo (hex, "" none), withoutInfo, edits (hex, "" none), retract] -> [ok, ids: array];
    ///   edits: an own post whose text it changes, or with retract takes back (§2.8), a moderator also another member's; rows carry
    ///   editSecs, retractSecs (how long, 0 not). Shown as
    ///   PushEd3kRoomPost. Fails with waitsInfo: true while a room with a secret has no room info
    ///   (room.md §2.1): ask the user, then post with withoutInfo
    PostEd3kRoom            = 1125,
    /// [room, nick] -> [ok]
    SetEd3kRoomNick         = 1126,
    /// [room, title, about, flags (_CLOSED 2, _MODERATED 4), mods: [key]] -> [ok] — owner
    SetEd3kRoomInfo         = 1127,
    /// [room, action (0 admit, 1 ban, 2 lift, 3 new generation, 4 ban keeping posts), member key, until (Unix, 0)]
    ///   -> [ok, {admit: text} | {generation}] — moderator
    ModerateEd3kRoom        = 1128,
    /// [admit text (ed3k-admit:...)] -> [ok, {room}] — newcomer of a closed room
    ImportEd3kRoomAdmit     = 1129,

    // -- ed3k room media and history (room.md §2.6, §4.3, §4.6): Ed3kRoomsBridge, 1250-1259 (1050-1099 = pushes). A root is hex (64).
    /// [room, mediaMax (bytes, 0 none), keepHours, keepPosts, files] -> [ok] — owner; files:
    /// text/NZB/DLC/torrent too (§2.6); rows carry mediaMax, keepHours, keepPosts (clamped), files
    SetEd3kRoomLimits       = 1250,
    /// [room, token, offset, total, data (≤ 4 MiB), text, replyTo, name, width, height] ->
    ///   [ok, {more: true}] until offset + data = total, then [ok, ids] — a post with a file,
    ///   sent in parts (MaxPayloadSize); token: the GUI's, one per file
    PostEd3kRoomMedia       = 1251,
    /// [root, offset] -> [ok, {type, size, offset, data (≤ 4 MiB)}] — a cached file, opened
    GetEd3kRoomMedia        = 1252,
    /// [room, root] -> [ok] — fetch now (a click), whatever the hourly limit says
    FetchEd3kRoomMedia      = 1253,
    // rooms found (room.md §5.1, §5.2): Ed3kRoomDirectory
    /// [] -> [ok, {running, searching, asking, friendsNext (Unix s, 0 now), friendsAsked, friendsAnswered (last round), rooms: [{link, title, about,
    ///   moderated, media, until, kad, marked, friends: [name]}]}]
    GetEd3kRoomDirectory    = 1254,
    /// [words] -> [ok] — searches listed rooms by words of their title; PushEd3kRoomDirectory as they come.
    ///   [""] -> [ok] — clears: search stopped, rooms found by searches (kad, own) dropped; friends' rooms stay
    FindEd3kRooms           = 1255,
    /// [] -> [ok] — asks every friend for the rooms it recommends; -16 one runs or ran within 5 min,
    /// -18 no friends
    AskEd3kFriendRooms      = 1256,
    /// [room, on] -> [ok] — owner of a public room: listed for everyone (rows: listed, listWanted)
    SetEd3kRoomListed       = 1257,
    /// [room, on] -> [ok] — recommended to friends (rows: recommended)
    SetEd3kRoomRecommended  = 1258,
    /// Private chats (room.md §2.7). [0, room, member key] -> [ok, {room}] — start: a private room made,
    ///   the member (members: invites true) invited; -17 it takes none, -16 asked again within 10 min.
    ///   [1, invite id, nick ("" the shared room's)] -> [ok, {room}] — accept; [2, invite id] -> [ok] — decline
    Ed3kRoomPrivateChat     = 1259,

    // -- hoster uploads (docs/hoster-upload.local.md §6.8), daemon/Ed3kHosterUploadBridge.cpp; builds
    // without EMULE_HAVE_HOSTER_UPLOAD answer [false, {error}]. Failure: [false, {error}]
    /// [] -> [ok, {enabled, auto, dayBytes, keep: [md4 hex], jobs: [{id, md4, root, name, size, mode
    ///   ("plain"|"sealed"|"original": the file itself, to videoOnly hosts), partSize, hosts, copies, state, created, uploaded, error?, auto?, why?,
    ///   doneAt?, manifest?, published?, withdrawn?, running?: [{volume, host}], volumes: [{name, size,
    ///   root?, digest?, refused?, links: [{host, url, at, fileId?, checkedAt?, offline?}]}]}]}]
    GetHosterUploads        = 1260,
    /// [md4 hex list, hosts ([] the prefs'), mode (-1 the prefs', 0 plain, 1 sealed; videoOnly hosts always get
    /// the file itself)] -> [ok, {ids}]
    StartHosterUpload       = 1261,
    /// [job id, action: pause|resume|retry|cancel|remove|deleteRemote] -> [ok]
    HosterUploadAction      = 1262,
    /// [md4 hex list, keep] -> [ok] — "Keep on hosters" marks (automatic uploads)
    SetHosterUploadKeep     = 1263,
    /// [] -> [ok, {ready, missing (no lockerup at the core), keep: [md4 hex], hosts: [{host, domains, login (api|web|none), maxSize, apiKey (takes an upload key), chunked (can upload in chunks), videoOnly (takes no packed volumes), manualOnly (as videoOnly ones: not for automatic uploads), account, chosen}]}]
    GetHosterUploadHosts    = 1264,

    // -- ed3k filters + rooms polish (batch 13): Ed3kFiltersBridge / Ed3kRoomsBridge. Failure as
    // their blocks above.
    /// [title, on: bool] -> [ok, {link}] — publish the own filter list as a set (filter-list
    /// §2), again on every change; on false stops (link "")
    PublishEd3kFilterOwn    = 1042,
    /// [root (hex, 64), on: bool] -> [ok] — "show anyway" (§3): a local choice for that file
    ShowEd3kFilterAnyway    = 1043,
    /// [room, member ID (hex, 32), on: bool] -> [ok] — mute a member locally (room.md §6);
    /// kept in rooms/joined.cbor, GetEd3kRooms rows list it in `muted`
    MuteEd3kRoomMember      = 1044,

    // -- ed3k sets and live (batch 12): followed sets (file-set.md §5.3) and live streams
    // (live.md), src/daemon/Ed3kSetsBridge.cpp. Set ids are numbers, roots and streams hex.
    // A set: {id, link ("" for a hidden one: a credential), title, author (key hex), hidden,
    // pinned, followed, policy (0 browse: new files unticked, 1 download: new files of the
    // filter), exts (the filter in use), extsByUser, authorExts (FileSet.exts, file-set.md §5.3),
    // dirByUser, seq / pendingSeq (-1 none), added, changed,
    // removed (paths of the pending version), dir, error, totalSize, members: [{path, root,
    // size, skipped, state (0 skipped, 1 waiting, 2 downloading, 3 complete, 4 failed,
    // 5 paused, 6 sealed: downloaded, waits for the key (batch 14)), done}], parts: [{author, seq, dir, name, files, size}]}. A stream: {id,
    // title, media, codecs, state (0 joining, 1 playing, 2 interrupted, 3 no peers, 4 ended),
    // neighbours, segments, bytes, viewers, url}. Failure: [false, {error: string (localized)}].
    /// [] -> [ok, {running, sets: [set]}]
    GetEd3kSets             = 1110,
    /// [link (ed3k:set), policy, exts ([ext]; null: the author's or the default), dir ("" default)] -> [ok, {id}]
    FollowEd3kSet           = 1111,
    /// [id] -> [ok] — the member files stay
    UnfollowEd3kSet         = 1112,
    /// [id, policy] -> [ok]
    SetEd3kSetPolicy        = 1113,
    /// [id, skipped: [path]] -> [ok] — members (or directories) left out
    SetEd3kSetSelection     = 1114,
    /// [id] -> [ok] — take the pending version, download what the selection wants
    ApplyEd3kSetVersion     = 1115,
    /// [id, author (key hex, "" every author)] -> [ok] — open parts (multi-author-set.md §3.5)
    DownloadEd3kSetParts    = 1116,
    /// [link (ed3k:live)] -> [ok, {id, url}]
    WatchEd3kLive           = 1117,
    /// [id] -> [ok]
    /// batch 15 (#5): [channel (hex id), delete: true] -> [ok] — a channel of ours deleted: ended
    /// if on air, its channel file withdrawn, dropped with its keys
    LeaveEd3kLive           = 1118,
    /// [] -> [ok, {running, streams: [stream]}]
    /// batch 15: + channels: [{channel, title, private, stream ("" off air), channelFile}] (ours);
    /// a broadcast row has channel too
    GetEd3kLive             = 1119,
    /// [link (ed3k:set)] -> [ok, {url}] — the set's website origin (name.md §6.2; "" while
    /// the website server does not listen)
    GetEd3kSetSite          = 1144,

    // -- ed3k paid subscriptions and live broadcasting (batch 13): subscription.md (buying
    // passes), live.md §4. src/daemon/Ed3kPaidBridge.cpp (paid), Ed3kSetsBridge.cpp
    // (broadcast; LeaveEd3kLive ends a broadcast, GetEd3kLive lists them with broadcast: true,
    // link, folder, error). A scope: 32 hex digits. A subscription: {scope, kind (1 channel,
    // 2 set, 3 hidden set), title, anon, state (0 no pass, 1 buying, 2 held, 3 refused,
    // 4 gave up, 5 anonymous warning waits), until (Unix s, 0 none), renewing, renewalEnded,
    // keys, newestEpoch, price, terms, payHost, period (s), devices, hasOffer}.
    /// [] -> [ok, {running, reports, subs: [subscription]}]
    GetEd3kPaid             = 1035,
    /// [scope, anon: bool] -> [ok, {payLink}] — open payLink in the browser; "" = the user must
    /// be told first (PushEd3kPaidAnonWarn, then ConfirmEd3kPaidAnon)
    /// batch 15 (#11): [scope, anon, renew: true] -> [ok, {payLink: ""}] — "Renew now": the pass
    /// held (a by-hand one too, §9.2 only when the user asks) polled at pass_url now
    BuyEd3kPass             = 1036,
    /// [scope] -> [ok, {payLink}] — the user was told the seller sees an address (§5.1);
    /// payLink of a purchase ("" for a renewal or resumed poll)
    ConfirmEd3kPaidAnon     = 1037,
    /// [on: bool] -> [ok] — share reports (§5.3)
    SetEd3kPassReports      = 1038,
    /// [folder, title, private: bool, playlist ("" = the newest .m3u8), codecs, comment, lang,
    /// kbps] -> [ok, {id, link}] (batch 14: the last three describe the channel file, §1.2)
    BroadcastEd3kLive       = 1039,

    // -- ed3k paid passes by hand (batch 14): subscription.md §9.3, §5.1, Ed3kPaidBridge.cpp.
    // A subscription (GetEd3kPaid) also has state 6 (a pass of several scopes waits for the
    // user's word), passScopes (scopes of that pass, else of the one held), scopesDeclined.
    // batch 15: state 7 (a pass held, not checked yet for this scope: its publisher or the
    // offer of an issuer-signed pass not known, §9.3), 8 (the pass fails for this scope: not
    // used there); byHand (a pass link or voucher: renewed only on BuyEd3kPass renew).
    /// [link] -> [ok, {scope, title, scopes, voucher: bool, waits: bool}] — an ed3k:pass link (a
    /// credential: never logged); waits: ask the user (scopes − 1 other subscriptions), then
    /// AnswerEd3kPaidScopes
    AddEd3kPassLink         = 1028,
    /// [scope, use: bool] -> [ok] — §5.1: the user's word on a pass of several scopes; no: kept unused
    AnswerEd3kPaidScopes    = 1029,

    // -- ed3k selling (batch 14): subscription.md §3, §4, §5, §9.3, Ed3kPaidSellerBridge.cpp.
    // Terms: {price, payUrl, passUrl, reportUrl, terms, freeAfter, devices, period (s),
    // seasonLength (epochs), passDays}; a key left out keeps its value. A sale: the terms and
    // {scope, kind (1 channel, 2 set), title, publisher, target (channel id / FileSet.id hex),
    // link, t0, epoch, seasonBase, seasonEpochs, offerIssued, planned, ownUntil, running,
    // issued: [{scopes, holder (hex), issued, until, voucher, note, link ("" for a voucher)}]}.
    // batch 15: private (a private channel, live.md §10: `link` carries `s`, a credential:
    // never logged, marked private in the GUI), stopped (#15: the offer has no price/URLs).
    /// [] -> [ok, {running, defaults: {terms}, sales: [sale]}]
    GetEd3kSelling          = 1033,
    /// [kind, target (1: stream id of a broadcast on air; 2: "" a new set, else its scope),
    /// title, {terms}] -> [ok, {scope, link}]
    /// batch 15: kind 2 target an own set's id (GetEd3kOwnSets): that set sold, its members
    /// sealed in its next version
    SellEd3k                = 1034,
    /// [scopes: [hex], holder (base32 or hex; "" = a voucher), until (Unix s), note] -> [ok, {link,
    /// voucher}] — the ed3k:pass link; a voucher's is a credential (§9.3): show it once, never log
    /// batch 15: + channelLinks: [the ed3k:live link with `s` of each private channel of the pass]
    IssueEd3kPass           = 1040,
    /// [action (1 new season after a leak, 2 new terms of scope, 3 the defaults), scope, {terms}] -> [ok]
    /// batch 15 (#15): action 4 stop selling scope (a newer offer without price, pay_url,
    /// pass_url; t0/period kept), 5 sell it again with its terms ({terms} unused)
    Ed3kSellControl         = 1041,
    /// batch 15: [scope] -> [ok, {link, private}] — the link of a sale; a private channel's
    /// carries `s` (a credential: never logged)
    GetEd3kSaleLink         = 1138,

    // -- My ed3k Sets (batch 15): the user's own sets, file-set.md §5, hidden-set.md,
    // subscription.md §8.2; src/daemon/Ed3kOwnSetsBridge.cpp. An id: FileSet.id, 32 hex digits.
    // A kind: 1 open, 2 hidden, 3 paid (a catalogue; published once sold: SellEd3k kind 2 with
    // target = the set id). A set: {id, title, folder ("" a list of files), files, size, seq (0
    // none yet), kind, published, building, scope (paid, "" not sold), sold, stopped, link (open
    // and paid only: a hidden set's link is a credential, GetEd3kOwnSetLink), error, key ("Node" /
    // "Anonymous", "" none yet), offerKey (hops.md §1: a version was refused for files under that
    // key; action 4 shares the set there after the user agreed, "" none), exts (file types
    // suggested to followers, file-set.md §5.3)}.
    // multi-author-set.md (2026-12-04): kind 4 a part of another's open set; a set also has open
    // ({dir, maxSize, maxFiles, issuers: [{key (base32), name, maxSize, maxFiles}], changes:
    // [{author (32 hex), banned, below, maxSize, maxFiles}]}; absent: no open parts), mounts:
    // [{path, link, maxSize, maxFiles}], coOwners: [base32, this node's first], coOwned (joined as
    // a co-owner), partOf (a part: the set's link), authorKey (a part: base32), certName.
    /// [] -> [ok, {running, sets: [set]}]
    GetEd3kOwnSets          = 1145,
    /// [folder ("" = files), files: [path], title, kind, exts: [ext]] -> [ok, {id, link}] — published at once
    /// (a paid one waits for SellEd3k); link "" for a hidden set
    /// kind 1: + field 5 {fixed: true} — one version for good, its link pins it; a set then has
    /// fixed, its link "" until published
    /// kind 4 (a part): + field 5 {link (the open set's), cert ("ed3kcert:…", "" none)}
    PublishEd3kOwnSet       = 1146,
    /// [action (1 publish a new version: folder scanned again, seq + 1; 2 unpublish; 3 retitle;
    /// 4 share under key: title = "Node" / "Anonymous"; 5 file types: [ext] in place of title),
    /// id, title (3, 4)] -> [ok]
    /// multi-author-set.md: 6 open parts: {open} (a map without dir: none); 7 co-owners: [base32
    /// keys of others] -> [ok, {invite}]; 8 add a mount: {path, link, maxSize, maxFiles}; 9 remove
    /// the mount at path (text); 10 a part's certificate (text, "" none); 11 [ok, {invite}] the
    /// co-owners' invitation ("ed3kgrant:…")
    Ed3kOwnSetControl       = 1147,
    /// [id] -> [ok, {link, hidden}] — a hidden set's carries `s` (a credential: never logged)
    GetEd3kOwnSetLink       = 1148,
    /// [[{h: MD4 (32 hex) or root (64 hex), n: name, s: size}], {ed2k: bool}?] -> [ok, {links: [text]}]
    /// — the ed3k:file link of each (Copy ed3k Links, ed3k Link tab); "" for a file without a root
    /// (yet). ed2k false: no ed2k= (default true). Ed3kBridge, ahead of the downloads' 1140-1149
    GetEd3kFileLinks        = 1149,

    // -- ed3k live polish (batch 14): live.md §1.2, §2.3, §4, Ed3kSetsBridge.cpp. A stream row
    // (GetEd3kLive) also has state 5 (§2.3: this viewer can't play its media/codecs; left) with
    // `error`; a broadcast row has skipped, resumed, channelFile (root hex, "" none).
    /// [root (hex, 64), size] -> [ok, {id, url}] or [ok, {pending: true}] — watch a channel file
    /// found by an ed3k channel search (SearchType::Ed3kLive); pending: it is fetched, the answer
    /// comes as PushEd3kLiveFileWatched. Failure (not playable here, refused): [false, {error}]
    WatchEd3kLiveFile       = 1045,
    /// [id, comment, lang, kbps] -> [ok] — a new description of a broadcast on air: a new channel
    /// file (later `created`), the old one withdrawn
    DescribeEd3kLive        = 1046,

    // -- ed3k hiding (batch 15, hops.md §1), Ed3kHideBridge.cpp. Status: GetEd3kStatus "hide"
    // {on, running, nodeId (8 hex), hops, paths, built, waitingForHops, anonFiles, hop, router,
    //  shares (false: nothing under the anonymous key can be found, hops.md §2.6)}
    /// [] -> [ok] — a new anonymous key (the GUI asked: queue places are lost, §1); the
    /// anonymous node restarts under it while hiding. PushEd3kHideChanged follows
    NewEd3kAnonKey          = 1047,
    /// [root (hex, 32 B) or the MD4 of a shared file (hex, 16 B), toAnon: bool] -> [ok, {key:
    /// "Node"|"Anonymous"}] — moves a shared file or a
    /// running ed3k download to the other key (the GUI asked first, §1 MUST): closed under one
    /// key, opened under the other. Failure: not shared/downloading over ed3k, already there,
    /// hiding off for toAnon
    MoveEd3kFileKey         = 1048,

    // -- Responses (Core -> GUI) ---------------------------------------------

    HandshakeOk          = 300,  ///< [version, motd, sessionToken, loading: bool, loadStage: string, pid, autoUpdate: bool, appVersion, updatesThisGui: bool, coreToken (GUI on this machine only, else empty)]
    Result               = 301,  ///< [success, data]
    Error                = 302,  ///< [code, message]
    /// [last: bool, bytes] — either way: a piece of a message above MaxPayloadSize. The pieces
    /// follow each other; joined they are the CBOR of the message. IpcConnection splits and joins.
    MessagePart          = 303,

    // -- Push Events (Core -> GUI, seqId=0) ----------------------------------

    /// {sessionSentBytes, sessionReceivedBytes, upWaiting, maxDownloadKb,
    /// usenetLimitKb, ed2kBudgetKb} — same keys and meaning as GetStats. Plus upReachable:
    /// waiting clients we could give a slot, only while the upload is far below its limit.
    PushStatsUpdate      = 400,
    PushDownloadUpdate   = 410,
    PushDownloadAdded    = 411,
    PushDownloadRemoved  = 412,
    /// [kind: NotifierEvent, text, (path)] — something the Notifications page offers a pop-up
    /// for. Never coalesced: each one is an event, not a state.
    PushNotifierEvent    = 413,
    PushServerState      = 420,
    PushServerMessage    = 421,  ///< [id, type: ServerMsgType, text: string] — one Server Info line
    PushSearchResult     = 430,
    PushGlobalSearchProgress = 431,  ///< [searchID, asked, total, running] — ED2K global UDP sweep
    /// [searchID, state: SearchRunState (0 queued, 1 running, 2 finished, 3 failed),
    ///  reason: string (queued: "waiting-for-server-connection" / "waiting-for-kad" /
    ///  "waiting-for-connection" / "waiting-for-previous-search"), error: string (failed),
    ///  type: SearchType (the network used once sent), keyword, primaryKeyword,
    ///  hasMore: bool — finished with a further page, see SearchMore].
    /// The StartSearch reply carries the same `state` and `reason`.
    PushSearchState      = 432,
    /// [loading: bool, stage: string] — the core started or finished reading its
    /// files. While loading, list requests are held and answered once it is over.
    PushCoreLoading      = 440,
    /// [] — the core is about to restart itself (REST API or another GUI asked).
    /// The connection drops; wait for it to come back instead of launching one.
    PushCoreRestarting   = 441,
    /// [version, reopened: bool] — the core installs an update and restarts
    /// (--autoupdate). reopened: a GUI of the core's own install, the updater starts it
    /// again; it quits without stopping the core. Others stay and reconnect.
    PushCoreUpdating     = 442,
    /// [stage: string] — the core is stopping and on this step: begin, ed3k, usenet,
    /// bt, ed2k, files. The IPC server goes last, so the connection's end is the core's.
    PushCoreStopping     = 443,
    /// One line as the GUI hands it on inside; the core sends PushLogBatch.
    PushLogMessage       = 450,  ///< [logId, category, severity: QtMsgType, message, timestamp: unix s]
    /// [entries: array of [logId, category, severity, message, timestamp]] — every
    /// line of one relay flush in a single frame, same entry shape as SyncLogs.
    PushLogBatch         = 451,
    /// [channels: int] — LogChannel bits the client does not follow that got new lines.
    /// Once per channel until its next SyncLogs.
    PushLogActivity      = 452,
    /// [rows: array] — rows of shared files that were added or changed, same shape as
    /// a GetSharedFiles row. Batched; a file is sent at most a few times a second.
    PushSharedFileUpdate = 460,
    PushSharedFileRemoved = 461,  ///< [hash] — no longer shared
    /// [count, percent, secondsLeft, failed, pausedVolumes] — files waiting for or in the
    /// hasher, how much of the run is done (100 once count is 0), time left (-1: not known
    /// yet), files given up on, network volumes waiting to come back; sent on change
    PushSharedHashing    = 462,
    PushUploadUpdate     = 470,
    PushKadUpdate        = 480,
    PushKadSearchesChanged = 481,
    PushKnownClientsChanged = 490,
    PushChatMessage       = 500,  ///< [senderHash, senderName, message]
    PushChatState         = 501,  ///< [friendHash (empty: unknown), ChatConnectProgress, addr: string, port] — dial progress
    PushChatCaptcha       = 502,  ///< [senderHash, senderName, pngBase64] — solve it to chat
    PushChatCaptchaResult = 503,  ///< [senderHash, solved: bool] — the peer's verdict
    PushFriendListChanged = 510,  ///< [] — friend list changed
    /// [hash, userName, frames: bytes[] (PNG)] — the answer to RequestSearchPreview;
    /// no frames means the peer had nothing to show or could not be reached.
    PushSearchPreview     = 521,
    PushClientSharedFiles = 520,  ///< [clientHash, userName, searchID, first: bool] — browse answer landed in that Search tab; first = of this request, bring it up
    PushPortMapStatus     = 530,  ///< [{status, statusText, method, methodText, externalAddress}]
    /// [] — the category list changed; re-fetch with GetCategories.
    /// Carries no payload on purpose: every consumer wants the whole list
    /// anyway, and a second GUI editing categories must not race a diff.
    PushCategoriesChanged = 540,

    // -- Indexer pushes (900-909) --------------------------------------------

    /// [searchId: int, [{...one result row...}]]
    /// Rows as each indexer answers, so a fast one is not held up by a slow one.
    PushIndexerResults     = 900,
    /// [searchId: int, done: int, total: int] — indexers answered, of how many.
    PushIndexerProgress    = 901,
    /// [searchId: int, error: string]
    /// Terminal, and **uncoalesced**: it is a transition, not a latest value.
    /// `error` summarises the indexers that failed and is often set alongside a
    /// perfectly good set of rows — one indexer being down is not a failed
    /// search.
    PushIndexerSearchDone  = 902,
    /// [{name, lastPolled, lastError, lastMatched, seenCount, itemCount, polling}]
    /// Coalesced on the feed name. A feed's whole point is that it acts while
    /// nobody is watching, so "last checked, this many matched, this error" is
    /// the only visibility there is.
    PushIndexerFeedStatus  = 903,

    // -- Usenet pushes (910-949) ---------------------------------------------
    //
    // Same reasoning as the 720 request block: a second network must not eat the
    // handful of push slots the ED2K core has left. 900-909 is reserved for the
    // shared indexer client.

    /// [{...one item, same shape as a GetUsenetQueue row...}]
    /// Per-item and coalesced on the item id, so a 10 000-article release cannot
    /// suppress pushes for a second NZB queued beside it.
    PushUsenetQueueItem   = 910,
    /// [id: string] — the item is gone; drop the row.
    PushUsenetItemRemoved = 911,
    /// [id: string, success: bool, message: string]
    /// Terminal outcome, broadcast **uncoalesced**: this is a transition, not a
    /// latest value, and a coalescing window would swallow it whole.
    PushUsenetItemFinished = 912,
    /// [{paused: bool}] — the engine-wide pause changed. Uncoalesced: a
    /// transition, and the tray and the toolbar both follow it.
    PushUsenetEngineState  = 913,

    // -- BitTorrent pushes (950-999) -------------------------------------------

    /// [{...one row, same shape as a GetTorrents row...}] — a new torrent.
    /// Uncoalesced: a transition.
    PushTorrentAdded       = 950,
    /// [{...one row...}] — coalesced on the id.
    PushTorrentUpdate      = 951,
    /// [id: string] — the torrent is gone; drop the row.
    PushTorrentRemoved     = 952,
    /// [{...GetBtStatus...}] — the engine started, stopped or changed its port.
    PushBtStatus           = 953,
    /// [id: string] — every wanted byte is there. Uncoalesced.
    PushTorrentFinished    = 954,
    /// [{jobId, percent}] — CreateTorrent hashing; one per percent. Uncoalesced.
    PushTorrentCreation    = 955,
    /// [{jobId, ok, cancelled, error, name, pieces, pieceSize, seedId?, seedError?}]
    /// — CreateTorrent ended; seedId: the torrent seeding now. Uncoalesced.
    PushTorrentCreated     = 956,

    // -- ed3k pushes (1050-1099; more in 1150-1199) -----------------------------------------------

    /// [{...GetEd3kStatus...}] — the node started or stopped, its contacts, address
    /// class or router duty changed. A state push: a slow reader keeps the last.
    PushEd3kStatus         = 1050,
    /// [] — the ed3k friend list, a name, an address or a request changed
    PushEd3kFriendsChanged = 1051,
    /// [node, name, text, id, edits (the message it changes, 0 none), retract] — a chat message to show once
    PushEd3kChatMessage    = 1052,
    /// [node, id] — the peer's node has the message (ChatAck)
    PushEd3kChatSent       = 1053,
    /// [node, id, why: ED3K_ASK_*, retryAfter: s]
    PushEd3kChatFailed     = 1054,
    /// [key, node, text, issued] — accept or decline (AnswerEd3kFriendRequest)
    PushEd3kFriendRequest  = 1055,
    /// [node, ChatConnectProgress] — a send waits for a look of the friend
    PushEd3kChatState      = 1056,
    /// [node, name, entry, isNew: bool] — the log (GetEd3kChatLog) grew or an entry changed; entry {}: cleared
    PushEd3kChatLog        = 1058,
    /// [{id, name, zone, label, links, how, howA, howB, howTitle, warnings: [{zone, how, howA,
    ///   howB}], ties: [zone], confirm, webDisagree, viaSite}] — show how it was resolved,
    /// ask when confirm or how is DNS-unverified, then OpenEd3kName. viaSite: typed in the
    /// browser (a readable host of the website server), sent only when it needs the yes
    PushEd3kNameResolved   = 1060,
    /// [{id, name, why: ED3K_NAME_WHY_*, ties: [zone]}]
    PushEd3kNameFailed     = 1061,
    /// [] — pins, petnames or followed name lists changed: GetEd3kNames
    PushEd3kNamesChanged   = 1062,
    /// [node, link] — a friend publishes a name list (§4.5): offer FollowEd3kNameList
    PushEd3kNameFriendList = 1063,
    /// [ask: int, host: string, url: string] — an ed3k:nodes link wants to add a node list
    /// source: ask the user (show host), answer with AnswerEd3kBootstrapAsk. Sent only
    /// while a GUI is connected; else the daemon refuses at once
    // -- ed3k stake (batch 12), see BurnEd3kStake
    /// [{...GetEd3kStakeClaims...}] — the claims of own burns changed (a state push)
    PushEd3kStakeClaims    = 1076,
    /// [{what (ED3K_CREDIT_TX_BURN_FOR_STAKE 3 / _CLAIM_STAKE 4), state (ED3K_CREDIT_STATE_*),
    ///   revert (ED3K_CREDIT_REVERT_*), tx (hash hex)}] — a stake transaction moved
    PushEd3kStakeTx        = 1077,
    // -- ed3k stake typed ids (batch 13), see ReadEd3kStakeClaim
    /// [{id, found (false: never made or paid), paid (not found: it was made), failed (the read
    ///   failed), to, amount (uint256 hex), readyAt, kept}] — show it; ClaimEd3kStake when found and ready
    PushEd3kStakeLookup    = 1078,
    /// [{configured, problem, balance (µ, -1 unknown), pending (µ earned, not settled), spent (µ
    ///   signed, not settled), pendingReceipts, coin, nextSettle (unix s, 0 none), settling,
    ///   viaRelay, earnRate (µ/h), cappedPeers, weekEnd (unix s), overdrawn, ledgerDown}] — the counters moved (at most 1/s);
    ///   the same keys are in GetEd3kStatus "credit"
    PushEd3kCredits        = 1071,
    PushEd3kBootstrapAsk   = 1080,
    /// [{...GetEd3kStatus "hide"...}] — hiding started or stopped, paths built or lost, or a
    /// file moved key (a state push): the status, Shared Files and ed3k transfers' Key column
    PushEd3kHideChanged    = 1081,
    /// [post] — a website posted (name.md §6.6): ask the user, answer with AnswerEd3kSitePost
    /// (post as GetEd3kSitePosts)
    PushEd3kSitePost       = 1082,

    // hoster links (1150-1159)
    /// [item] — added or changed; coalesced on the id
    PushHosterItem         = 1150,
    /// [id: int]
    PushHosterItemRemoved  = 1151,
    /// [item: int (0: none), puzzle: int, image: bytes, host, explain, timeout: s, page, user] — show
    /// the puzzle, answer with AnswerHosterPuzzle. page: no image but a captcha page for the browser,
    /// the answer is the response it shows; user: the login being checked. timeout 0: ended, close it
    PushHosterPuzzle       = 1152,
    /// [item: int, links: [{url, name, host, size, package, passwords, variants?, variant?}], container?: {token,
    ///  fileName, code, text}] — item is always 0 (a folder link's links replace it in the
    ///  core, no push). container: an OpenHosterContainer result; no links: it failed, code says why ("limit":
    ///  the DLC service refuses for a while, "invalid", "password", "noPlugin", "bad": the
    ///  resolver is too old, "unavailable", "io", "failed"), text the plugin's words.
    ///  container.grabbed: the links went to the Link Grabber (count), no dialog;
    ///  container.grab: a GrabLinks ask result
    PushHosterLinks        = 1153,
    /// [host, user, {valid, premium, expires, trafficLeft, error}]; error "login": a browser login waits
    /// ({login: URL, timeout: s}), "noLogin": no stored password. expiredAt (s, also in Ed3kStatus
    /// hoster.accounts): its premium ran out then and is not renewed yet
    PushHosterAccount      = 1154,
    /// [url, {status (Ed3kHosterJoin::LinkStatus: 1 online, 2 offline, 3 unknown), host, name,
    ///   size, account (0 none, 1 an account, 2 premium with traffic left), via (multi-hoster domain of a
    ///   premium 2, optional), proxy (true: ed3k proxies for the hoster in Kad, optional)}] — a
    ///   CheckHosterLinks result; sent again when a Kad lookup finds proxies of the hoster
    PushHosterLinkCheck    = 1159,

    // -- ed3k downloads (batch 12), see GetEd3kDownloads (1150-1154 were taken by the hoster links)
    /// [{...GetEd3kDownloads...}] — the ed3k download list changed (a state push, at most once a second)
    /// To a GUI: [{states: int}], it asks for the changes; states differs once a row came,
    /// went or changed its state
    PushEd3kDownloads      = 1180,

    // -- Link Grabber, see GetLinkGrabber
    /// [{packages: [package], links: [link], removedPackages: [id], removedLinks: [id],
    ///   crawling: int, all: bool (replace the whole list)}] — coalesced, at most every 200 ms
    PushLinkGrabber        = 1190,
    /// [{hosts: [...]} or {icons: {host: bytes}}] — see GetHosterAccountHosts, GetHosterFavicons
    PushHosterCatalog      = 1191,

    // -- ed3k filter lists (batch 12), see GetEd3kFilters
    /// [] — followed lists, their versions or the own verdicts changed (a state push)
    PushEd3kFiltersChanged = 1170,

    // -- ed3k rooms (batch 12), see GetEd3kRooms
    /// [] — the rooms, an info, a nick or a room's state changed (a state push): GetEd3kRooms
    PushEd3kRoomsChanged   = 1160,
    /// [room, {id, author, authorId, nick, moderator, sent, text, replyTo, media: {root, size,
    ///   type, name, width, height, state} (§2.6, only with media), edited, retracted}] — a post to show, new or changed
    PushEd3kRoomPost       = 1161,
    /// [room, ids: array] — posts dropped by a ban, or changes folded into their post
    PushEd3kRoomPostsRemoved = 1162,
    /// [room, member key, nick, left: bool, member id: hex, invites: bool (§2.7)]
    PushEd3kRoomPresence   = 1163,
    /// [room, kind (Ed3kRooms::Notice), value, flag: bool, who (node hex, member key base32, "")]
    PushEd3kRoomNotice     = 1164,
    /// [room, root, state (Ed3kRoomMedia::State)] — a post's media changed
    PushEd3kRoomMedia      = 1166,
    /// [] — rooms found or a search's state changed (a state push): GetEd3kRoomDirectory
    PushEd3kRoomDirectory  = 1168,

    // -- hoster proxy store, see GetProxyCache
    /// [{...GetProxyCache...}] — a blob was added, changed or removed (a state push)
    PushProxyCache         = 1167,
    // -- hoster uploads, see GetHosterUploads
    /// [{...GetHosterUploads...}] — jobs changed (a state push, coalesced)
    PushHosterUploads      = 1171,

    // -- My ed3k Sets (batch 15), see GetEd3kOwnSets
    /// [{...GetEd3kOwnSets...}] — own sets, their versions or sales changed (a state push)
    PushEd3kOwnSetsChanged = 1165,

    // -- ed3k sets and live (batch 12), see GetEd3kSets / GetEd3kLive
    /// [{...GetEd3kSets...}] — followed sets, versions or member states changed (a state push)
    PushEd3kSetsChanged    = 1155,
    /// [id, title, seq, added, changed, removed] — a new version of a set with policy browse
    PushEd3kSetVersion     = 1156,
    /// [{...GetEd3kLive...}] — a stream's state changed (a state push)
    PushEd3kLiveChanged    = 1157,
    /// [link] — the user opened a set that is no website (name.md §6.1): offer it for download
    PushEd3kSetOffer       = 1158,
    /// [root, name, set, title, [network], [{path, size, root, ed2k}]] — an ed3k download is in
    /// a torrent/post/hoster set with other files (ed3kJoinAskFiles): which to download too
    PushEd3kJoinFiles      = 1169,

    // -- ed3k paid subscriptions (batch 13), see GetEd3kPaid
    /// [{...GetEd3kPaid...}] — a subscription, offer or pass changed (a state push)
    PushEd3kPaidChanged    = 1064,
    /// [scope, title] — §5.1: tell the user the seller sees an address, then ConfirmEd3kPaidAnon
    PushEd3kPaidAnonWarn   = 1065,
    /// [scope, title, until] — a pass arrived (bought or renewed)
    PushEd3kPassArrived    = 1066,
    // -- ed3k paid passes by hand (batch 14), see AddEd3kPassLink
    /// [scope, title, others] — §5.1: a bought pass covers `others` more subscriptions: ask,
    /// then AnswerEd3kPaidScopes
    PushEd3kPaidScopesWarn = 1057,
    // -- ed3k selling (batch 14), see GetEd3kSelling
    /// [{...GetEd3kSelling...}] — a sale, offer, season or pass issued changed (a state push)
    PushEd3kSellingChanged = 1067,
    /// [scope, title, base] — a season began (planned, or after a leak)
    PushEd3kSeasonStarted  = 1068,
    // -- ed3k live polish (batch 14), see WatchEd3kLiveFile
    /// [root (hex), ok: bool, {id, url} | {error}] — a channel file fetched for a watch
    PushEd3kLiveFileWatched = 1070,
};

/// What SetCategoryStatus should do to every download in the category.
///
/// MFC drives the same five from its category tab's context menu with the
/// generic MP_PAUSE/MP_STOP/MP_CANCEL/MP_RESUME/MP_RESUMENEXT command ids
/// (srchybrid/TransferWnd.cpp:951-966). Named here because those are Windows
/// menu constants, and an IPC contract should not depend on a resource header.
enum class CategoryAction : int {
    Pause = 0,
    Resume = 1,
    Stop = 2,
    /// Deletes the part files. The GUI confirms first — MFC asks
    /// IDS_Q_CANCELDL — but the daemon does not second-guess the answer.
    Cancel = 3,
    /// Resume the single highest-ranked paused download in this category.
    ResumeNext = 4,
};

/// Outcome of an eNode Meta API request (the `status` key of a meta map).
enum class MetaStatus : int {
    Ok = 0,
    NoMetaApi,         ///< the row's server announced no Meta API
    AuthRequired,      ///< log in first (show the login dialog)
    AccountInactive,   ///< logged in, but registration steps are open
    NotFound,
    VerifyFailed,      ///< the bytes do not match the row's meta hash
    Unavailable,
    RateLimited,
    TooLarge,
    Error,
};

/// MetaStatus pending-step kinds mirror enode.meta.v1.StepKind; account states
/// mirror AccountState (1 pending, 2 active, 3 expired, 4 disabled).

// ---------------------------------------------------------------------------
// Framing constants
// ---------------------------------------------------------------------------

/// Size of the length prefix in bytes.
inline constexpr int FrameHeaderSize = 4;

/// Maximum allowed payload size (16 MiB).
inline constexpr uint32_t MaxPayloadSize = 16 * 1024 * 1024;

/// Largest message, sent as MessagePart frames above MaxPayloadSize (128 MiB): a list of
/// 30000 downloads is about 30 MB.
inline constexpr qint64 MaxMessageSize = 128LL * 1024 * 1024;

/// Bytes of the message in one MessagePart.
inline constexpr qint64 MessagePartSize = 4LL * 1024 * 1024;

/// Maximum number of hashes one GetEd2kLink request may carry. A hashset link for a
/// multi-GB file runs past 10 KB, and an oversized frame does not merely fail — it drops
/// the IPC connection (IpcConnection::onReadyRead) — so both ends clamp instead of
/// trusting how much the user selected.
inline constexpr int MaxEd2kLinkBatch = 1000;

/// ReadConfigFile/WriteConfigFile names: the only files they reach
namespace ConfigFileName {
inline constexpr const char* IpFilter = "ipfilter";       ///< <config>/ipfilter.dat (eD2K)
inline constexpr const char* BtIpFilter = "btIpfilter";   ///< <btState>/ipfilter.dat
inline constexpr const char* Preferences = "preferences"; ///< preferences.yml
inline constexpr const char* WebServices = "webservices"; ///< <config>/webservices.dat
} // namespace ConfigFileName

/// AddServer Error code: the address is LAN/loopback and filterLANIPs is on. Distinct
/// from a duplicate (Result false), so the GUI can tell the user instead of staying quiet.
inline constexpr int ErrServerLanFiltered = 422;

/// Subscribe mask bits. A group covers the row-update pushes of one list, which a
/// client only needs while that list is on screen: it refetches the whole list when
/// it shows it again. Every push outside a group always goes out — status, tray,
/// notifications, chat, log, and rare add/remove/finish events.
enum PushGroup : int {
    PushGroupTransfers = 1 << 0,  ///< downloads, uploads, known clients, ed3k downloads
    PushGroupShared    = 1 << 1,  ///< shared file rows
    PushGroupKad       = 1 << 2,  ///< Kad search list
    PushGroupTorrents  = 1 << 3,  ///< torrent rows
    PushGroupUsenet    = 1 << 4,  ///< Usenet queue rows
    PushGroupHoster    = 1 << 5,  ///< hoster proxy cache and upload jobs (whole lists)
    PushGroupAll       = 0xFFFF,  ///< default, and what older clients send
};

/// The group a push belongs to; 0 = not maskable, always sent.
[[nodiscard]] constexpr int pushGroupOf(IpcMsgType type)
{
    switch (type) {
    case IpcMsgType::PushDownloadUpdate:
    case IpcMsgType::PushUploadUpdate:
    case IpcMsgType::PushKnownClientsChanged:
    case IpcMsgType::PushEd3kDownloads:      return PushGroupTransfers;
    case IpcMsgType::PushSharedFileUpdate:
    case IpcMsgType::PushSharedFileRemoved:  return PushGroupShared;
    case IpcMsgType::PushKadSearchesChanged: return PushGroupKad;
    case IpcMsgType::PushTorrentUpdate:      return PushGroupTorrents;
    case IpcMsgType::PushUsenetQueueItem:    return PushGroupUsenet;
    case IpcMsgType::PushProxyCache:
    case IpcMsgType::PushHosterUploads:      return PushGroupHoster;
    default:                                 return 0;
    }
}

/// Unsent bytes towards one client above which state pushes are held back (1 MiB).
inline constexpr qint64 PushHoldBacklog = 1024 * 1024;

/// Unsent bytes above which a client counts as stuck and is dropped (256 MiB). Well
/// past MaxMessageSize, so one large reply on an idle connection never trips it.
inline constexpr qint64 MaxWriteBacklog = 2 * MaxMessageSize;

/// Largest message and unread backlog the core takes from a client (64 MiB).
inline constexpr qint64 MaxClientInput = 64LL * 1024 * 1024;

/// Sent with Error when a held request was dropped for a newer identical one, or
/// the core is too busy to hold more.
inline constexpr int ErrSuperseded = 503;

/// Default IPC TCP port.
inline constexpr uint16_t DefaultIpcPort = 4712;

/// Protocol version string.
inline constexpr const char* ProtocolVersion = "1.2";   // 1.1: TLS replaces AES-CBC; 1.2: PushGroupHoster

// ---------------------------------------------------------------------------
// Framing functions
// ---------------------------------------------------------------------------

/// Encode a CBOR payload into a length-prefixed frame.
/// Returns [4-byte big-endian length][payload].
[[nodiscard]] QByteArray encodeFrame(const QByteArray& cborPayload);

/// Convenience: encode a QCborArray directly into a frame.
[[nodiscard]] QByteArray encodeFrame(const QCborArray& message);

/// Status of a frame decode attempt.
enum class FrameDecodeStatus {
    Ok,            ///< A complete valid frame was decoded.
    Incomplete,    ///< Need more bytes from the peer.
    ProtocolError, ///< Frame framing or CBOR payload is invalid; disconnect peer.
};

/// Result of a frame decode attempt.
struct DecodeResult {
    QCborArray message;    ///< Decoded CBOR array.
    int bytesConsumed = 0; ///< Total bytes consumed (header + payload).
};

/// Full outcome of a frame decode attempt, distinguishing incomplete frames
/// from protocol errors so callers can disconnect immediately on bad input.
struct FrameDecodeOutcome {
    FrameDecodeStatus status = FrameDecodeStatus::Incomplete;
    DecodeResult result;
    QString error;
};

/// Decode one frame from the front of @p buffer, distinguishing incomplete data
/// from framing/CBOR protocol errors.
[[nodiscard]] FrameDecodeOutcome decodeFrame(const QByteArray& buffer);

/// Try to decode one frame from the front of @p buffer.
/// Returns std::nullopt if insufficient data or invalid framing.
/// On success, the caller should remove bytesConsumed from the buffer.
[[nodiscard]] std::optional<DecodeResult> tryDecodeFrame(const QByteArray& buffer);

} // namespace eMule::Ipc
