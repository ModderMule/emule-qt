#include "pch.h"
/// @file PreferenceSchema.cpp
/// @brief Preference metadata table — implementation.

#include "prefs/PreferenceSchema.h"

#include "prefs/Preferences.h"

#include <QCborArray>
#include <QCborMap>

#include <cmath>

namespace eMule {

namespace {

using Kind = PrefSpec::Kind;

[[nodiscard]] PrefSpec flag(const char* key, const char* description)
{
    PrefSpec s;
    s.key = QString::fromLatin1(key);
    s.kind = Kind::Bool;
    s.description = QString::fromUtf8(description);
    return s;
}

[[nodiscard]] PrefSpec number(const char* key, double lo, double hi, const char* unit,
                              const char* description)
{
    PrefSpec s;
    s.key = QString::fromLatin1(key);
    s.kind = Kind::Int;
    s.min = lo;
    s.max = hi;
    s.unit = QString::fromLatin1(unit);
    s.description = QString::fromUtf8(description);
    return s;
}

[[nodiscard]] PrefSpec text(const char* key, double maxLength, const char* description)
{
    PrefSpec s;
    s.key = QString::fromLatin1(key);
    s.kind = Kind::String;
    s.max = maxLength;
    s.description = QString::fromUtf8(description);
    return s;
}

// Space-separated URLs; GUI and web API send them as an array
[[nodiscard]] PrefSpec urlList(PrefSpec s)
{
    s.urlList = true;
    return s;
}

[[nodiscard]] PrefSpec restart(PrefSpec s) { s.restartRequired = true; return s; }
[[nodiscard]] PrefSpec advanced(PrefSpec s) { s.advanced = true; return s; }
[[nodiscard]] PrefSpec readOnly(PrefSpec s) { s.writable = false; return s; }

[[nodiscard]] QList<PrefSpec> buildSchema()
{
    constexpr double kMaxU32 = 4294967295.0;
    QList<PrefSpec> t;
    // names the rows added since the last call's section, then opens the next one
    QString current;
    qsizetype first = 0;
    const auto section = [&t, &current, &first](const char* name) {
        for (; first < t.size(); ++first)
            t[first].section = current;
        current = QString::fromLatin1(name);
    };

    // --- Identity and ports ---
    section("identity");
    PrefSpec nick = text("nick", 50, "User name shown to other clients.");
    nick.min = 1;
    t << nick;
    // Rebound at once when nothing is connected, else at the next start
    t << restart(number("port", 1, 65535, "", "TCP port for client connections. Must be "
                        "reachable from outside for a HighID. Moves at once while nothing is "
                        "connected, otherwise at the next start."));
    t << restart(number("udpPort", 0, 65535, "", "UDP port for Kad and client UDP. 0 disables "
                        "UDP. Moves at once while nothing is connected, otherwise at the next "
                        "start; switching UDP on or off always needs a restart."));
    t << restart(flag("randomizePortsAtStart", "Pick new listen ports from randomPortMin..randomPortMax "
                      "at every start: TCP, UDP unless it is off, and BitTorrent when it is on."));
    t << restart(number("randomPortMin", 1024, 65535, "", "Lowest port randomizePortsAtStart picks."));
    t << restart(number("randomPortMax", 1024, 65535, "", "Highest port randomizePortsAtStart picks."));
    t << advanced(flag("connectionChecker", "Hold eD2K, BitTorrent and Usenet while the internet "
                       "connection is down. Kad keeps running and tells when it is back."));
    t << advanced(text("connectionCheckerUrl", 2048, "Web address checked to confirm Kad's offline "
                       "verdict, and the only check while Kad is off. Empty = Kad only."));
    t << text("bindAddress", 255, "Network interface, IP address or subnet all P2P traffic is bound "
              "to. Empty = any. A change closes every connection and reconnects on the new "
              "interface at once, no restart. While the selected interface is missing nothing "
              "connects.");
    t << flag("versionCheckEnabled", "Check for a new eMuleQt version every versionCheckDays days.");
    t << number("versionCheckDays", 1, 14, "days", "How often the new version check runs; with "
                "--autoupdate also how often the core updates itself.");

    // --- Speed and connection limits ---
    section("connection");
    t << number("maxUpload", 0, kMaxU32, "KiB/s", "Upload limit. 0 = unlimited.");
    t << number("maxDownload", 0, kMaxU32, "KiB/s", "Download limit. 0 = unlimited.");
    t << flag("altSpeed", "Alternative speed (turtle): the two limits below replace the upload and "
              "download limits and any schedule while on.");
    t << number("altSpeedUp", 0, kMaxU32, "KiB/s", "Turtle upload limit. 0 = unlimited.");
    t << number("altSpeedDown", 0, kMaxU32, "KiB/s", "Turtle download limit. 0 = unlimited.");
    t << flag("globalLimitUsenet", "The global download limit holds Usenet too. Off: only usenetMaxDownloadKb does.");
    t << flag("globalLimitBt", "The global limits hold BitTorrent too. Off: only btMaxDownloadKb and btMaxUploadKb do.");
    t << flag("globalLimitHoster", "The global limits hold hoster downloads and uploads too. Off: only their own "
              "limits do.");
    t << readOnly(number("inForceUpload", 0, kMaxU32, "KiB/s", "Upload limit in force now (turtle, "
                         "schedule applied). 0 = unlimited."));
    t << readOnly(number("inForceDownload", 0, kMaxU32, "KiB/s", "Download limit in force now. 0 = unlimited."));
    t << number("maxConnections", 1, 65535, "", "Maximum simultaneous connections.");
    t << number("maxSourcesPerFile", 1, 5000, "", "Hard limit of sources kept per download.");
    t << advanced(number("maxConsPerFive", 1, 50, "", "New connections allowed per 5 seconds."));
    t << advanced(number("maxHalfConnections", 1, 100, "", "Half-open connections allowed at once."));
    t << advanced(number("maxServedBuddies", 0, Preferences::kMaxServedBuddiesLimit, "",
                         "Firewalled Kad nodes served as buddy at once while this node is "
                         "reachable. 0 = auto by upload capacity: 4 below 4 Mbit/s (488 KiB/s), 8 "
                         "below 20 Mbit/s or unknown, 16 below 100, 32 below 500, 64 below 1000, "
                         "else 128. "
                         "In effect capped at a tenth of maxConnections."));
    t << number("queueSize", 2000, 50000, "", "Upload queue length in clients.");
    t << number("uploadSlotTargetRate", 0, Preferences::kMaxUploadSlotTargetRate, "KiB/s",
                "Target rate per upload slot; fewer slots at a higher rate. 0 = automatic, else 12 or more "
                "(Options slider up to 384, 1024 from a 500 Mbit/s upload line).");
    t << flag("uploadUnderfillSlots", "Open extra upload slots, up to twice the normal count, while the "
              "upload limit is not reached because the peers take too little.");
    t << number("powerShareMode", 0, 2, "", "PowerShare for shared files without a mode of their own: their "
                "requesters go ahead of the normal upload queue. 0 = off, 1 = on, 2 = automatic.");
    t << number("powerShareOnSources", 1, 500, "", "Automatic PowerShare starts at this many complete sources or fewer.");
    t << number("powerShareOffSources", 2, 1000, "", "Automatic PowerShare ends at this many complete sources or more.");
    t << number("powerShareStopCopies", 0, 1000, "", "Automatic PowerShare ends after this many copies uploaded. 0 = never.");
    t << text("powerShareKeywords", 2048, "Comma separated. Not empty: automatic PowerShare only for files with at least "
              "one of them in the name.");
    t << number("powerShareSlotPercent", 10, 100, "%", "Most upload slots PowerShare takes while others wait; one slot "
                "always stays for them.");

    // --- Networks ---
    section("networks");
    t << flag("networkED2K", "Use the eD2K server network. Gates the automatic connect at start only.");
    t << flag("disableEd2k", "Not recommended. Close the eD2K TCP and server UDP ports (the client UDP port too "
              "unless ed3k shares it), drop every eD2K packet and never connect to eD2K servers, "
              "Kad or eD2K peers; open connections close at once.");
    t << flag("kadEnabled", "Use the Kad network. Gates the automatic start only.");
    t << flag("autoConnect", "Connect to the enabled networks when the core starts.");
    t << flag("reconnect", "Reconnect after the server connection is lost.");
    t << flag("enableUPnP", "Ask the router to forward the ports (UPnP, NAT-PMP, PCP).");
    t << advanced(flag("filterLANIPs", "Ignore servers and clients with private (LAN) addresses."));

    // --- Servers ---
    section("servers");
    t << flag("safeServerConnect", "Try one server at a time instead of several in parallel.");
    t << flag("natTraversal", "Let two Low ID clients find each other through a server or Kad buddy.");
    t << flag("natDialUnlistedServers", "NAT callback: also use a source's server that is not in the server list (pinged once first, never added).");
    t << flag("autoConnectStaticOnly", "Connect automatically to static servers only.");
    t << flag("useServerPriorities", "Prefer servers with a higher priority when connecting.");
    t << flag("addServersFromServer", "Add servers announced by the connected server.");
    t << flag("addServersFromClients", "Add servers announced by other clients.");
    t << number("deadServerRetries", 1, 99, "", "Failed connection attempts before a server is "
                "disabled.");
    t << flag("removeDeadServers", "Remove a disabled dead server from the list; it is kept out "
              "for deadServerBlockDays.");
    t << flag("autoUpdateServerList", "Fetch the server list from serverListURLs at start.");
    t << urlList(text("serverListURLs", 16384, "server.met URLs separated by spaces, tried in order. "
                                                "Empty = built-in defaults."));
    t << text("nodesDatURL", 2048, "URL of a Kad nodes.dat file the Kad window offers for a "
              "bootstrap. Empty = built-in default.");
    t << flag("smartLowIdCheck", "Retry another server when one assigns a LowID.");
    t << flag("reachabilityWatch", "While LowID or Kad firewalled, recheck after 2, 10, 30 and 60 min "
              "and when a peer reaches us; get a HighID without going offline.");
    t << flag("serverPreferIPv6", "Reconnect to a dual-stack server over IPv6 when IPv4 gives a LowID.");
    t << flag("manualServerHighPriority", "Give manually added servers high priority.");

    // --- Downloads ---
    section("downloads");
    t << flag("addNewFilesPaused", "Add new downloads in the paused state.");
    t << flag("autoDownloadPriority", "New downloads get automatic priority.");
    t << flag("autoSharedFilesPriority", "New shared files get automatic upload priority.");
    t << flag("transferFullChunks", "Upload whole chunks to one client before switching.");
    t << flag("previewPrio", "Download the first and last part first so a preview is possible.");
    t << flag("downloadSeeking", "Preview of an unfinished download (eD2K, ed3k): a seek "
        "in the player fetches the parts there first and waits for them. BitTorrent, Usenet and "
        "hoster previews always do.");
    t << flag("previewSkipsGaps", "With downloadSeeking on: while no source sends, a player passes the "
        "missing parts of an eD2K or ed3k download instead of waiting in them. Not in a web browser.");
    t << flag("startNextPausedFile", "Start the next paused download when one completes.");
    t << flag("startNextPausedFileSameCat", "Prefer the same category when starting the next "
              "paused download.");
    t << flag("rememberDownloadedFiles", "Remember completed files so search results can mark them.");
    t << flag("rememberCancelledFiles", "Remember cancelled files so search results can mark them.");
    t << flag("autoRenameToMajorityName", "Rename a download once to the name most of its sources use "
              "(at least 5 sources and 60%; never after a manual rename or for a suspected fake).");
    t << flag("watchSharedDirs", "Pick up files added to shared folders as they appear (OS file watcher).");
    t << number("sharedDirsPollMinutes", 0, 1440, "min", "How often shared folders on a network share "
                "(NAS), which the OS cannot watch, are checked for changes. 0 = never.");
    t << flag("seenFileIndex", "Keep a local index of files seen in search results.");
    t << flag("archiveRecursiveExtract", "Unpack archives found inside an unpacked archive too "
              "(Usenet and hoster downloads).");
    t << flag("useSaveLoadSources", "Save the sources of rare files and reload them at start.");
    // runs a program: not set over REST/MCP
    t << readOnly(flag("completionCommandEnabled", "Run completionCommand when a download completes."));
    t << readOnly(text("completionCommand", 4096, "Program and arguments run for a finished download; %N name, %P network, "
                       "%L category, %F content path, %R root path, %D save path, %C files, %Z bytes, %K ID, %T tracker or "
                       "host, %I and %J info hashes, %M comment."));
    t << readOnly(number("completionCommandNetworks", 0, 31, "", "Networks it runs for, added up: 1 eD2K, 2 ed3k, "
                         "4 BitTorrent, 8 Usenet, 16 hoster."));
    t << text("incomingDir", 4096, "Directory completed downloads are moved to. Created when missing.");

    // --- Disk ---
    section("disk");
    t << flag("checkDiskspace", "Pause downloads when free disk space runs low.");
    t << number("minFreeDiskSpace", 0, 1e15, "bytes", "Free space to keep on the download volume.");

    // --- Security ---
    section("security");
    t << readOnly(flag("cryptLayerSupported", "Protocol obfuscation is supported. Most peers "
                       "require it."));
    t << flag("cryptLayerRequested", "Ask for obfuscated connections when the peer supports them.");
    t << flag("cryptLayerRequired", "Accept obfuscated connections only.");
    t << advanced(number("cryptTCPPaddingLength", 0, Preferences::kMaxCryptTCPPadding, "bytes",
                         "Most random filler bytes in the obfuscation handshake of a client TCP "
                         "connection. Not the encryption strength."));
    t << flag("natTraversalStrictObfuscation", "NAT traversal: never send unobfuscated QUIC datagrams.");
    // Keys are loaded at start only, as in MFC
    t << restart(flag("useSecureIdent", "Use secure user identification. Takes effect at the next "
                      "start."));
    t << flag("antiLeecher", "Check peers against the specialdlp anti-leecher rules.");
    t << number("antiLeecherLevel", 0, 2, "", "Anti-leecher level: 0 = lite (soft hits only reduce the "
                "queue score), 1 = strict (soft hits are banned too), 2 = strict + Chinese VeryCD/easyMule mods.");
    t << flag("clientAnalyzer", "Score peers by their behaviour (reasks, source exchange, spam, faked file status, failed sessions, transfer balance); the score multiplies the credit ratio in the upload queue.");
    t << flag("ipFilterEnabled", "Use the eD2K IP filter (ipfilter.dat). Off: the list is not loaded.");
    t << flag("filterServerByIP", "Apply the IP filter to servers too.");
    t << number("ipFilterLevel", 0, 255, "", "IP filter entries with a level below this are blocked.");
    t << flag("ipFilterAutoUpdate", "Check the IP filter update URL every ipFilterUpdateDays days; an unchanged list is not downloaded again.");
    t << number("ipFilterUpdateDays", 1, 365, "days", "How often the IP filter is checked automatically.");
    t << number("viewSharedFilesAccess", 0, 2, "", "Who may browse the shared files: 0 = nobody, "
                "1 = friends that prove their user hash (needs useSecureIdent), 2 = everybody.");
    t << flag("enableSearchResultFilter", "Hide search results rated as spam.");
    t << flag("msgOnlyFriends", "Accept chat messages from friends only.");
    t << flag("chatRoomPrivateMessages", "Members of ed3k rooms may invite you to a private chat.");
    t << flag("enableSpamFilter", "Filter chat spam.");

    // --- Upload ---
    section("upload");
    t << flag("useCreditSystem", "Reward clients that uploaded to us with a better queue position.");
    t << flag("rememberUploadQueue", "Keep the upload queue and the automatic PowerShare state of the files across a restart.");
    t << flag("dynUpEnabled", "Adjust the upload limit to the measured line latency.");

    // --- Usenet ---
    section("usenet");
    t << flag("usenetEnabled", "Enable the Usenet download engine.");
    t << flag("usenetSingleTransfer", "Single transfer mode (ed3k only): no Usenet window; downloads joined with "
                                      "ed3k show in Transfers, the others are paused. Needs ed3k.");
    t << flag("usenetPaused", "Pause all Usenet downloads.");
    t << flag("usenetDirect", "Usenet server connections skip the bound network interface (e.g. a VPN) and "
                              "leave directly. The news server sees this computer's own address. P2P stays "
                              "on the bound interface.");
    t << flag("usenetPar2Repair", "Repair damaged Usenet downloads with PAR2.");
    t << flag("usenetUnpack", "Unpack archives after a Usenet download.");
    t << flag("usenetCleanupAfterUnpack", "Delete archives and PAR2 files after a good unpack.");
    t << flag("usenetAutoAddPaused", "Add automatically grabbed releases paused.");
    t << flag("usenetMetaSelectedFileOnly", "A search result row for one file of an NZB downloads only that file.");
    t << text("usenetDownloadDir", 4096, "Folder finished Usenet downloads are saved to. Empty = the "
              "incoming folder. A category's own folder wins. Shared like incoming unless usenetShareFiles is off.");
    t << flag("usenetShareFiles", "Share finished Usenet downloads on eD2K/Kad (and ed3k). Off keeps them out, also ones already done.");
    t << number("usenetDownloadSharePercent", 1, 99, "%", "Share of the download limit Usenet may "
                "use while eD2K is downloading too.");
    t << number("usenetMaxDownloadKb", 0, kMaxU32, "KiB/s", "Usenet download limit. 0 = unlimited.");
    t << flag("usenetDeobfuscateNames", "Rename an obfuscated release (random file names, no PAR2 "
              "names) to its job name.");
    t << number("usenetPropagationDelayMinutes", 0, 1440, "min", "Wait this long after a release "
                "was posted before downloading it. 0 = off.");
    t << flag("usenetRetryOtherNzb", "When a job from an indexer fails, grab another NZB of the "
              "same release.");
    t << number("usenetEpisodeDupes", 0, 2, "", "Same TV episode already queued or downloaded: "
                "0 = allow, 1 = refuse, 2 = add paused. PROPER/REPACK releases pass.");

    // --- BitTorrent ---
    section("bittorrent");
    t << flag("btEnabled", "Enable the BitTorrent engine.");
    t << flag("btSingleTransfer", "Single transfer mode (ed3k only): no Torrents window; torrents joined with "
                                  "ed3k show in Transfers, the others are paused. Needs ed3k.");
    t << flag("btPeersInTransfers", "Show BitTorrent peers of torrents joined with ed3k in the Transfers "
                                    "client lists. Always on in single transfer mode.");
    t << number("btListenPort", 1, 65535, "", "TCP and UDP port for BitTorrent peers.");
    t << text("btDownloadDir", 4096, "Folder torrents are saved to. Empty = the incoming folder.");
    t << text("btWatchDir", 4096, "Folder watched for .torrent files: each one dropped there is added. "
              "Empty = none.");
    t << number("btMaxDownloadKb", 0, kMaxU32, "KiB/s", "BitTorrent download limit. 0 = unlimited.");
    t << number("btMaxUploadKb", 0, kMaxU32, "KiB/s", "BitTorrent upload limit. 0 = unlimited.");
    t << flag("btStopAfterMetadata", "Stop new torrents once their file list is known, to pick files first.");
    t << number("btShareMode", 0, 2, "", "Finished torrents shared on eD2K/Kad (and ed3k): 0 = none (also "
                "kept out inside incoming), 1 = public only (no private tracker (ALT) or I2P torrents), 2 = all.");
    t << flag("btMetaSelectedFileOnly", "A search result row for one file of a torrent downloads only that file.");
    t << flag("btDht", "Find BitTorrent peers through the DHT.");
    t << flag("btLsd", "Find BitTorrent peers on the local network (local service discovery).");
    t << flag("btPex", "Exchange BitTorrent peers with connected peers (PEX).");
    t << flag("btAnnounceToAll", "Announce to every tracker and tier. Off = the first working tracker per tier.");
    t << number("btEncryption", 0, 2, "", "BitTorrent encryption: 0 = enabled (preferred), "
                "1 = forced, 2 = disabled.");
    t << number("btMaxActiveDownloads", 1, 100, "", "Torrents downloading at the same time.");
    t << number("btMaxActiveSeeds", 0, 100, "", "Torrents seeding at the same time.");
    t << number("btSeedRatioPercent", 0, Preferences::kMaxBtSeedRatioPercent, "%", "Stop seeding "
                "at this share ratio, in percent (100 = 1.0). 0 = no limit.");
    t << number("btSeedTimeLimitMinutes", 0, Preferences::kMaxBtSeedTimeLimitMinutes, "min",
                "Stop seeding after this many minutes. 0 = no limit.");
    t << number("btSeedMinSeeds", 0, Preferences::kMaxBtSeedMinSeeds, "",
                "Stop seeding once the swarm has this many other seeds (tracker scrape). 0 = no limit.");
    t << number("btDownloadSharePercent", 1, 99, "%", "Share of the download limit BitTorrent "
                "keeps while eD2K and Usenet download too. Idle bandwidth is borrowed in full.");
    t << number("btUploadSharePercent", 1, 99, "%", "Share of the upload limit BitTorrent keeps "
                "while eD2K uploads too. Idle bandwidth is borrowed in full.");
    t << number("btMaxConnections", 2, Preferences::kMaxBtConnections, "",
                "BitTorrent peer connections, all torrents together.");
    t << number("btMaxConnectionsPerTorrent", 2, Preferences::kMaxBtConnections, "",
                "BitTorrent peer connections per torrent.");
    t << number("btMaxUploads", 0, Preferences::kMaxBtConnections, "",
                "BitTorrent upload slots (unchoked peers), all torrents together. 0 = no limit.");
    t << number("btMaxUploadsPerTorrent", 0, Preferences::kMaxBtConnections, "",
                "BitTorrent upload slots (unchoked peers) per torrent. 0 = no limit.");
    t << flag("btAntiLeech", "Stop uploading for a day to torrent peers that take much more than the progress they report. "
              "They stay connected.");
    t << flag("btBanLeecherClients", "No upload to known torrent leecher clients (peer ID, client name).");
    t << flag("btAntiLeechSkipPrivate", "Private tracker torrents (ALT): none of these checks, btIpFilter included.");
    t << flag("btIpFilter", "No upload to torrent peers in the list of btIpFilterUrl. Torrents only.");
    t << text("btIpFilterUrl", 2048, "Address of the torrent IP filter list. Empty = the default list.");
    t << flag("btIpFilterAutoUpdate", "Check btIpFilterUrl every btIpFilterUpdateDays days.");
    t << number("btIpFilterUpdateDays", 1, Preferences::kMaxBtIpFilterUpdateDays, "days",
                "How often the torrent IP filter is checked automatically.");
    t << flag("btPortMapping", "Map the BitTorrent port with UPnP/NAT-PMP (needs port mapping on).");
    t << number("btI2pMode", 0, 2, "", "I2P for BitTorrent: 0 = off, 1 = bundled i2pd router, "
                "2 = external router (SAM bridge at btI2pHost:btI2pPort).");
    t << text("btI2pHost", 255, "SAM bridge host of the external I2P router.");
    t << number("btI2pPort", 1, 65535, "", "SAM bridge port of the external I2P router.");
    t << flag("btI2pMixed", "Mixed mode: I2P torrents also use clearnet peers, DHT and trackers (less "
              "anonymous); clearnet torrents get the I2P trackers too.");
    t << flag("btI2pOnlyNew", "Add new torrents as I2P only.");
    t << flag("btI2pEd3kJoin", "I2P torrents may join ed3k too (their info hash goes out over ed3k).");
    t << number("btI2pTunnelLength", 1, 7, "", "Hops per I2P tunnel. More = more anonymous, slower.");
    t << number("btI2pTunnelQuantity", 1, 16, "", "I2P tunnels each way.");
    t << urlList(text("btPublicTrackers", 16384, "Public trackers offered by the Torrent Creator, separated by spaces."));
    t << urlList(text("btDefaultTrackers", 16384, "Trackers added to new public torrents (not private, not I2P), "
              "separated by spaces. Magnets get them once their metadata shows they are public."));
    t << urlList(text("btI2pTrackers", 16384, "I2P trackers added to I2P torrents (and to all torrents in mixed "
              "mode), separated by spaces."));
    t << advanced(number("btI2pRouterPort", 1, 65535, "", "TCP and UDP port of the bundled I2P router."));
    t << advanced(number("btI2pShare", 0, 100, "%", "Share of the bundled I2P router's bandwidth "
                         "used for other routers' tunnels."));
    t << flag("btI2pBrowserProxy", "The bundled I2P router serves an HTTP proxy for browsing .i2p sites "
              "(on 127.0.0.1 unless preferences.yml sets browserProxyAddress).");
    t << advanced(number("btI2pBrowserProxyPort", 1, 65535, "", "Port of the bundled I2P router's browser proxy."));
    t << flag("btI2pStatusPage", "The bundled I2P router serves its status page (i2pd webconsole) on the "
              "browser proxy's address.");
    t << advanced(number("btI2pStatusPagePort", 1, 65535, "", "Port of the bundled I2P router's status page."));

    // --- ed3k (packmule) ---
    section("ed3k");
    t << flag("ed3kEnabled", "Enable the ed3k node (packmule).");
    t << number("ed3kUdpPort", 1, 65535, "", "UDP port of the ed3k node. Equal to the eD2K UDP port: one shared socket (ed3k Protocol.md §14.1).");
    // ed3kShareFiles: YAML only (ed3k.shareFiles), no GUI/REST
    t << advanced(number("ed3kHashRamMiB", 0, Preferences::kMaxEd3kHashRamMiB, "MiB",
                         "RAM for the block hashes of shared files; idle ones over it are read from disk "
                         "again when needed. 0 = auto (2 % of RAM, 64-512 MiB)."));
    t << advanced(number("ed3kKadStoreMiB", 0, Preferences::kMaxEd3kKadStoreMiB, "MiB",
                         "RAM for the Kad records this node stores for other nodes; over it new ones are "
                         "refused (BUSY). 0 = chosen at the next node start: 256 MiB with more than 40 GiB of RAM, "
                         "else 128. Applies at the next node start."));
    t << advanced(flag("ed3kKadFarEvict", "When the Kad record store is full, a new store first evicts records of targets "
                                          "far outside this node's zone (left behind by an IP change), furthest first. "
                                          "Applies at the next node start."));
    t << flag("ed3kRoomHistoryStore", "Keep the recent posts of ed3k rooms on disk, shown again after a restart.");
    t << advanced(number("ed3kRoomHistoryMax", Preferences::kMinEd3kRoomHistoryMax, Preferences::kMaxEd3kRoomHistoryMax, "",
                         "Posts kept per ed3k room, in memory and on disk."));
    t << advanced(number("ed3kHashCacheLowRamPercent", 0, 100, "%",
                         "Free RAM below this share: only block hashes in use stay in RAM. 0 = off."));
    t << flag("ed3kJointDownloads", "eD2K downloads also fetch from ed3k peers (found by the ed2k hash); a source with a derived user hash is asked over ed3k first.");
    t << flag("ed3kCandidates", "Downloads short of sources also take bytes from files of other networks with the same size and a like name "
                                "(a guess, checked by the download's own hash; not while hiding). Shows the file name to the searched networks.");
    t << flag("ed3kShareUsenetPosts", "Share Usenet posts over ed3k too. Off: the files are still shared, but "
                                      "not their article lists, post sets or nzb records (usenet.md §6).");
    t << flag("ed3kArchiveContents", "Publish what archives unpacked here hold, so others can see and pick their files "
                                     "before downloading (hoster.md §6.1).");
    t << advanced(flag("ed3kLanUnlimited", "ed3k peers on the LAN are not held to the upload and download limits."));
    t << advanced(flag("ed3kRoomGateway", "Hold ed3k chat rooms for phones that use this node as their room gateway "
                                          "(needs a node others can reach). Default off."));
    t << advanced(number("ed3kRoomGatewayPuzzleBits", 0, Preferences::kMaxEd3kGatewayPuzzleBits, "bits",
                         "Puzzle a new account solves once at this room gateway, against spam. 10 = about half a minute "
                         "on a fast computer, each bit more doubles it. 0 = none."));
    t << flag("ed3kOwnSetsWatch", "Watch the folders of own ed3k sets: a change publishes a new version of the set.");
    t << advanced(flag("ed3kAnonEd2k", "While hiding: eD2K joint downloads go under the anonymous key. eD2K peers still see this address."));
    t << advanced(flag("ed3kAnonTorrent", "While hiding: torrent files on ed3k go under the anonymous key. The swarm still sees this address."));
    t << advanced(flag("ed3kAnonUsenet", "While hiding: Usenet files on ed3k go under the anonymous key. Only the provider sees what was downloaded."));
    t << advanced(flag("ed3kAnonHoster", "While hiding: hoster files on ed3k go under the anonymous key. Only the hoster sees what was downloaded."));
    t << advanced(flag("ed3kJoinAskFiles", "An ed3k download found in a torrent, Usenet post or hoster set: ask which other files of the set to download too."));
    t << advanced(flag("ed3kJoinPremiumHostersOnly", "An ed3k download takes hoster links of its sets only at hosters with a premium or multi-hoster account."));
    t << advanced(text("ed3kCreditRpc", 4096, "JSON-RPC endpoints of the credit ledger (https URLs, separated by "
                                              "spaces; operator n = the n-th). Empty = off."));
    t << advanced(text("ed3kChaintubeRpc", 4096, "JSON-RPC endpoints of the chaintube chain (https URLs, or http to "
                                                 "a node on this machine, separated by spaces). Empty = off."));
    t << advanced(text("ed3kExtOff", 1024, "Optional ed3k extensions turned off (names of their documents, e.g. "
                                           "lan-discovery chat, separated by spaces). Restarts the node."));
    t << flag("ed3kLan", "Find ed3k nodes in the local network (LAN discovery). Default off. Restarts the node.");
    t << advanced(flag("ed3kForceOpen", "Declare the ed3k node reachable (no NAT tests): a network's first routers, "
                                        "seed nodes only. Restarts the node."));
    t << advanced(flag("ed3kKadOpenProof", "eD2K Kad's open UDP port also counts as open for ed3k, when both share "
                                           "the port and the public IPv4 endpoint. Default on."));
    t << flag("ed3kAutoIndexNode", "Connect to the ed3k index node an eD2K server names. Default off.");
    t << flag("ed3kHide", "Hide this node (ed3k hops.md §1): new ed3k searches, downloads and shares go under the "
                          "anonymous key, through paths of other nodes. Files keep the key they have.");
    t << number("ed3kBrowseAccess", 0, 2, "", "Who may browse the files shared over ed3k: 0 = nobody, "
                "1 = friends, 2 = everybody.");
    t << flag("ed3kBrowseAnon", "The ed3k file list also names files shared under the anonymous key. Whoever may "
              "browse then learns that they are this node's. Default off.");
    t << number("ed3kHops", 0, 3, "", "Hops of every path while hiding (0 = deniable, not hidden; 1 = a relay that sees "
                                      "everything, not anonymity). Forwarding for others is always on while hiding.");
    t << number("ed3kHopShare", 1, 100, "%", "Share of the upload limit given to the paths of others.");
    t << flag("ed3kForward", "Forward traffic for other hiding nodes also while this node is not hidden. Default on.");
    t << advanced(number("ed3kReportProxyType", 0, 5, "", "Proxy for share reports under the anonymous key (0 = off: "
                                                          "none sent; 3 = SOCKS5, 5 = HTTP). They never go directly."));
    t << advanced(text("ed3kReportProxyHost", 255, "Host of the proxy for share reports under the anonymous key."));
    t << advanced(number("ed3kReportProxyPort", 0, 65535, "", "Port of the proxy for share reports under the anonymous key."));
    t << advanced(number("ed3kSitePort", 1, 65535, "", "TCP port of the local ed3k website server (loopback only). "
                                                      "Part of every site's address: a change loses what sites stored."));
    // media server (chaintube.md §5.6): opt-in, loopback only unless other addresses are set
    t << flag("ed3kMediaEnabled", "Serve ed3k sets by path over HTTP to the web players of the sites named in "
                                  "ed3kMediaOrigins (a chaintube host). Default off.");
    t << advanced(number("ed3kMediaPort", 1, 65535, "", "TCP port of the ed3k media server."));
    // bind and token: not over REST/MCP (a remote change opens the server; the token is a secret, not in the schema)
    t << readOnly(advanced(text("ed3kMediaBind", 1024, "Addresses the media server listens on, separated by spaces. Default "
                                              "127.0.0.1 ::1; other addresses make it a public host.")));
    t << text("ed3kMediaOrigins", 4096, "Sites the media server serves, separated by spaces: https://site.example, "
                                        "site.example (http and https) or *.site.example (its subdomains).");
    t << advanced(text("ed3kMediaHostNames", 1024, "Host names the media server answers to besides its addresses and "
                                                   "localhost, separated by spaces (a public host behind a name)."));
    t << advanced(number("ed3kMediaFetch", 0, 2, "", "Who may make the media server fetch a set it does not hold: "
                                                     "0 = nobody, 1 = the sites above and local players, 2 = anyone."));
    t << advanced(number("ed3kMediaCacheMB", 64, 16777216, "MiB", "Disk cache of the sets fetched for the media server."));
    t << advanced(text("ed3kNodeLists", 8192, "Node list sources for the first ed3k contact (ed3k:nodes?url=...&key=... "
                                              "links, separated by spaces). Empty: the list of emule-qt.org."));
    t << flag("ed3kNodeListAuto", "Fetch ed3k node lists from the sources automatically when too few nodes answer.");
    t << number("ed3kNodeListMaxAgeDays", 0, 3650, "days", "Refuse fetched or opened ed3k node lists older than this; "
                                                          "0 = no limit. The shipped list has none.");
    t << number("ed3kMaxConnections", 0, 65535, "connections", "Open ed3k connections at most; one more closes the "
                                                               "one idle the longest. 0 = no limit.");
    t << number("ed3kMaxSourcesPerFile", 0, 65535, "sources", "Sources per ed3k download at most, queued ones and "
                                                             "those waiting for another download included. 0 = no limit.");
    t << flag("ed3kSeedFromEd2k", "Seed ed3k Kad from eD2K peers that also speak ed3k while it has few contacts.");
    // credits (credit.md): default = the public ledger; the uploader's side has no switch
    t << advanced(text("ed3kCreditChainId", 20, "Chain ID of the credit ledger of the network (decimal). 0 = none."));
    t << advanced(text("ed3kCreditContract", 42, "Address of the credit ledger contract (0x + 40 hex digits)."));
    t << advanced(number("ed3kCreditQuorum", 1, 16, "", "Ledger endpoints that must agree on a read they act on (§7.3)."));
    t << advanced(number("ed3kCreditBidMaxPrice", 0, 9.0e15, "", "Highest price (µ credits per MiB) bid for a priority slot per "
                                                                 "download. 0 = sign receipts only, never pay."));
    t << advanced(number("ed3kCreditSellFloor", double(Ed3kCreditPrefs::kSellFloorMin), 9.0e15, "", "Lowest bid (µ credits per MiB) taken for a priority slot."));
    t << advanced(number("ed3kCreditSellSlots", 0, 1000, "", "Upload slots the priority lane counts. 0 = the upload queue's."));
    t << flag("ed3kCreditAutoBid", "Autostart highspeed download: bid the credit factor on every download once the "
                                   "balance reaches the threshold, until about 20 credits are left.");
    t << number("ed3kCreditAutoFactor", 2.0, 50.0, "", "Credit factor of the autostart: credits per MiB bid at most.");
    t << number("ed3kCreditAutoThreshold", 200, 9.0e9, "", "Credit balance that starts the autostart.");
    // chaintube chain (chaintube.md §4.2): no defaults; endpoints in ed3kChaintubeRpc
    t << advanced(text("ed3kChainId", 20, "Chain ID of the chaintube chain of the network (decimal). 0 = none: no chain reads."));
    t << advanced(text("ed3kChainContent", 42, "Address of the chaintube content contract (0x + 40 hex digits)."));
    t << advanced(text("ed3kChainComment", 42, "Address of the chaintube comment contract (0x + 40 hex digits)."));
    t << advanced(text("ed3kChainVote", 42, "Address of the chaintube vote contract (0x + 40 hex digits)."));
    t << advanced(text("ed3kChainForwarder", 42, "Address of the forwarder of requests a site sends (0x + 40 hex "
                                                 "digits). Empty = none."));
    // hoster links (hoster.md): downloads on by default, vouched links published by default (§4.1).
    // ed3kHosterAccounts, ed3kHosterSolvers and ed3kHosterDebrid are lists of {host, user, password}: not in the schema,
    // never sent with a password
    t << flag("ed3kHosterEnabled", "Allow downloads from file hosters: the resolver may open hoster pages, wait out "
                                   "their timers, show their puzzles and use the accounts given (hoster.md §3).");
    t << flag("ed3kHosterSingleTransfer", "Single transfer mode (ed3k only): no Hoster window; hoster downloads "
                                          "show in Transfers.");
    t << readOnly(advanced(text("ed3kHosterJava", 1024, "Path of the java program the hoster resolver runs on. Empty = find one.")));
    t << advanced(flag("ed3kHosterAutoJava", "Download a Java runtime into the eMuleQt folder when none is found."));
    t << number("ed3kHosterMaxStreams", 1, 16, "", "Hoster downloads at once (one per hoster and account in any case).");
    t << number("ed3kHosterMaxPerHoster", 0, 16, "", "Hoster downloads at once per hoster, so one hoster cannot take all; "
                                                     "0 = off (only the limit over all hosters).");
    t << number("ed3kHosterDownloadMaxRate", 0, 4194304, "KiB/s", "Download speed cap for all hoster downloads on top of "
                                                                 "the bandwidth split; 0 = none.");
    t << number("ed3kHosterDownloadRateShare", 1, 99, "%", "Share of the download limit kept for hoster downloads while "
                                                          "eD2K, Usenet and BitTorrent download too; idle line is borrowed.");
    t << flag("ed3kHosterSolversEnabled", "Send hoster puzzles to the captcha solver services given first.");
    t << flag("ed3kHosterLocalOcr", "Read image puzzles with the local OCR before asking the user (builds with "
                                   "EMULE_LOCAL_OCR only).");
    t << flag("ed3kHosterDebridEnabled", "Download links of hosters without an own premium account through the "
                                         "multi-hoster accounts given (Real-Debrid, AllDebrid, ...).");
    t << flag("ed3kHosterPuzzles", "Show image puzzles of hosters; off = skip links that ask for one.");
    t << flag("ed3kHosterPublishLinks", "Publish hoster links: once a link is vouched for, its ALIAS record is published, "
                                        "it goes with the source record and to downloaders (hoster.md §4.1). This can expose "
                                        "a file its uploader meant to keep private. Off = links are held back.");
    t << flag("ed3kHosterGenericHttp", "Download plain http/https links that no hoster plugin takes as a web file "
                                      "(JDownloader's DirectHTTP). Never to a loopback or private address; such "
                                      "links are never published.");
    t << flag("ed3kHosterDirect", "Hoster downloads, link checks and logins (the JDownloader resolver) skip the bound network "
                                 "interface (e.g. a VPN) and leave directly, like JDownloader. The hoster sees "
                                 "this computer's own address. P2P stays on the bound interface.");
    t << flag("ed3kHosterFromPeers", "Use hoster links that peers and Kad name for a download.");
    t << flag("ed3kHosterFindOnEd3k", "Look hoster links and folder links up on ed3k: a known file also comes from ed3k "
                                      "users. Unfinished downloads are looked up again every hour. Off: no lookup is sent, "
                                      "and files bought from credit proxies are not proven by such records.");
    t << flag("ed3kHosterExtract", "Unpack finished hoster archives into incoming/<package>/ and share the files. "
                                   "The archives stay in Temp.");
    t << flag("ed3kHosterShareFiles", "Share finished hoster downloads (and what their archives held) on eD2K/Kad "
                                     "(and ed3k). Off: never shared there, also inside incoming.");
    t << flag("ed3kHosterDeleteArchives", "Delete hoster archives after a good unpack (only with ed3kHosterExtract).");
    t << advanced(flag("ed3kHosterKeepWritesAtStop", "At shutdown, hoster block writes still queued land on disk "
                                                     "and count, instead of being dropped and downloaded again. "
                                                     "Exit waits for the disk."));
    t << flag("ed3kHosterClipboard", "The GUI watches the clipboard for http/https hoster links.");
    t << flag("ed3kHosterLinkGrabber", "Hoster links collect in the Link Grabber (crawled, checked, editable) before downloading.");
    t << flag("ed3kHosterGrabAll", "Click'n'Load, Add Links and DLC files go to the Link Grabber too; search results never do.");
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    // hoster uploads (docs/hoster-upload.local.md §6.7); ed3kHosterUploadHosts/AutoCategories are lists: not here
    t << flag("ed3kHosterUploadEnabled", "Allow uploads of shared files to file hosters (lockerup).");
    t << number("ed3kHosterUploadPartSize", 10, 4096, "MiB", "Volume size of uploaded archives, the same for every hoster.");
    t << number("ed3kHosterUploadMode", 0, 1, "", "0 = plain archive any unpacker opens, 1 = sealed volumes (ed3k clients only).");
    // the archiver runs a program: not set over REST/MCP, like ed3kHosterJava
    t << readOnly(number("ed3kHosterUploadArchiver", 0, 1, "", "0 = built-in zip, 1 = external archive tool (ed3kHosterUploadArchiverCommand)."));
    t << readOnly(advanced(text("ed3kHosterUploadArchiverCommand", 2048, "External archiver command; {in} {out} {dir} {name} {part} {partMB} "
                                                                          "{password}. A token holding {password} is dropped without one.")));
    t << text("ed3kHosterUploadPassword", 256, "Archive password; public: it is published with the PACKED record.");
    t << number("ed3kHosterUploadCopies", 1, 8, "", "Hosters each volume goes to.");
    t << number("ed3kHosterUploadMaxParallel", 1, 8, "", "Uploads at once.");
    t << number("ed3kHosterUploadMaxRate", 0, 4194304, "KiB/s", "Upload speed cap for hosters on top of the bandwidth split; 0 = none.");
    t << number("ed3kHosterUploadRateShare", 1, 100, "%", "Share of the upload limit kept for hoster uploads while eD2K, ed3k and BitTorrent upload too; idle line is borrowed.");
    t << number("ed3kHosterUploadDayCap", 0, 1048576, "GiB", "Uploaded to hosters per day at most; 0 = no cap.");
    t << flag("ed3kHosterUploadKeepVolumes", "Keep the uploaded volumes shared (sealed volumes are always kept).");
    t << flag("ed3kHosterUploadReupload", "Upload a volume again when its own link went offline.");
    t << flag("ed3kHosterUploadWithdraw", "Withdraw the links of a file that is no longer shared.");
    t << flag("ed3kHosterUploadDirect", "Hoster uploads skip the bound network interface (e.g. a VPN) and leave "
                                       "directly. The hoster sees this computer's own address.");
    t << flag("ed3kHosterUploadPlainHttp", "Upload to unencrypted http:// servers when a hoster names one; off = https only.");
    t << flag("ed3kHosterUploadAuto", "Upload files automatically by the rules below.");
    t << flag("ed3kHosterUploadAutoChosen", "Automatic: files marked Keep on hosters.");
    t << flag("ed3kHosterUploadAutoPopular", "Automatic: often requested files with few complete sources.");
    t << number("ed3kHosterUploadAutoMinRequests", 1, 1048576, "", "Popular: requests within ed3kHosterUploadAutoDays.");
    t << number("ed3kHosterUploadAutoDays", 1, 90, "days", "Popular: the window the requests are counted in.");
    t << number("ed3kHosterUploadAutoMaxSources", 0, 65536, "", "Popular: complete sources at most.");
    t << number("ed3kHosterUploadAutoMinSize", 0, 4194304, "MiB", "Automatic: smallest file.");
    t << number("ed3kHosterUploadAutoMaxSize", 0, 16384, "GiB", "Automatic: largest file; 0 = no limit.");
    t << number("ed3kHosterUploadAutoMinAge", 0, 8760, "hours", "Automatic: shared at least this long.");
    t << text("ed3kHosterUploadAutoExclude", 2048, "Automatic: names never uploaded, wildcards by ';'.");
    t << number("ed3kHosterUploadAutoMaxJobs", 1, 1000, "", "Automatic uploads started per day at most.");
#endif
    // hoster proxy (proxy.md §10.1); per-account proxy fields ride in ed3kHosterAccounts
    t << advanced(number("ed3kHosterProxyCache", 0, 9.0e15, "bytes", "Size cap of the hoster proxy's blob store. "
                                                                      "0 = no cache: a blob goes once nothing pins it."));
    t << flag("ed3kHosterProxyCacheSeed", "Seed whole blobs of the hoster proxy store as ordinary ed3k sources "
                                          "(proxy.md §10.1): same liability as any shared file.");
    t << advanced(number("ed3kHosterProxyFloor", double(Ed3kHosterPrefs::kProxyPriceMin), 9.0e15, "", "Lowest bid (µ credits per MiB) for a hoster proxy turn."));
    t << advanced(number("ed3kHosterProxyMaxSize", 0, 9.0e15, "bytes", "Largest file fetched for others from a hoster "
                                                                        "that can't resume. 0 = no limit."));
    t << advanced(text("ed3kHosterProxyCacheDir", 1024, "Folder of the hoster proxy's blob store. Empty = HosterProxy in the first temp folder."));
    t << number("ed3kHosterProxyBuy", 0, 2, "", "Proxy download: hoster files through other users' proxies (paid with credits): 0 off, "
                "1 per download by hand, 2 by itself for hosters without a premium account of your own.");
    t << advanced(number("ed3kHosterProxyBuyMaxPrice", double(Ed3kHosterPrefs::kProxyPriceMin), 9.0e15, "", "Highest bid (µ credits per MiB) for a hoster proxy turn."));
    t << advanced(number("ed3kHosterProxyBuyRootlessCap", 0, 9.0e15, "bytes", "Largest file downloaded from a single hoster proxy "
                         "with nothing to compare it with. 0 = no limit."));
    t << advanced(number("ed3kHosterProxyBuyDayCap", 0, 9.0e15, "", "Most µ credits paid to hoster proxies per day. 0 = no limit."));
    t << flag("ed3kHosterProxyBuySamples", "Compare a few pieces between hoster proxies of different networks. "
                                          "Only for files without a known ed3k root.");
    t << advanced(text("ed3kHosterProxyDeny", 4096, "Names and links the hoster proxy never fetches for others: wildcards "
                                                    "separated by ;"));
    t << flag("ed3kHosterAutoUpdate", "Fetch newer hoster resolver plugins (resolver.zip) from the update manifest; swapped in while the resolver is idle.");

    // --- Logging ---
    section("logging");
    t << flag("verbose", "Write verbose (debug) log lines.");
    t << advanced(flag("btVerboseLog", "Log BitTorrent details (Torrent Verbose tab)."));
    t << advanced(flag("btPeerConnectLog", "With btVerboseLog: log peer connect failures and disconnects."));
    t << advanced(flag("hosterVerboseLog", "Log hoster resolver details (Hoster Verbose tab)."));
    t << advanced(flag("usenetVerboseLog", "Log Usenet details (Usenet tab)."));
    t << advanced(flag("sharedFilesVerboseLog", "Log hashing and duplicates of shared files (Verbose tab)."));
    t << advanced(flag("ussVerboseLog", "Log Upload SpeedSense route trace and pings (Verbose tab)."));
    t << advanced(flag("ed3kVerboseLog", "Log ed3k node details (ed3k Verbose tab)."));
    t << flag("logToDiskCore", "Write the core log to a file.");
    t << advanced(flag("logMemoryUsage", "With verbose: log every 10 minutes what the core's memory is used for."));
    t << advanced(flag("logWebServer", "Log web server requests."));

    // --- Web server (shown; changing the API's own access is left to the GUI) ---
    section("webserver");
    t << readOnly(flag("webServerEnabled", "The template web interface is enabled."));
    t << readOnly(flag("ipcUPnP", "The GUI/phone port (IPC) is mapped by UPnP when the core listens "
                       "beyond this computer. Set by a GUI or the phone app only."));
    t << readOnly(text("ipcListenAddress", 255, "Address the GUI/phone port listens on (ipc.listenAddress)."));
    t << readOnly(flag("webServerRestApiEnabled", "The REST API is enabled."));
    t << readOnly(flag("webServerMcpEnabled", "The MCP endpoint is enabled."));
    t << readOnly(flag("webServerMcpReadOnly", "MCP offers read-only tools only."));
    t << readOnly(flag("webServerWebsitePlayground", "The API playground on emule-qt.org may call "
                       "the REST API from a browser."));
    t << readOnly(number("webServerPort", 1, 65535, "", "Port of the web server."));
    t << readOnly(text("webServerListenAddress", 255, "Address the web server listens on. Empty = "
                       "all interfaces."));
    t << readOnly(flag("arrApiEnabled", "Sonarr/Radarr bridge: qBittorrent API (/api/v2) and Torznab "
                       "(/torznab/api) on the web server port, key = the REST API key."));
    t << number("arrWantedPollMinutes", 0, 1440, "min", "Minutes between polls of the Sonarr/Radarr "
                "Wanted lists for the synthetic Torznab RSS. 0 = no feed.");
    t << number("arrSearchWaitSeconds", 5, 90, "s", "How long a Torznab search waits for eD2K/Kad results.");
    t << flag("indexerEnhanceFeed", "Sonarr/Radarr feed: add IMDb ids, offer a file's other names, put the "
              "movie year behind the title.");
    t << flag("indexerFeedFileLinks", "RSS address feeds take ed2k and ed3k file links too.");
    t << advanced(flag("gluetunEnabled", "Take the VPN's forwarded port from the Gluetun control server."));
    t << advanced(text("gluetunUrl", 2048, "Gluetun control server, e.g. http://127.0.0.1:8000."));
    t << advanced(text("gluetunPortTarget", 4, "Which port follows Gluetun's forwarded port: "
                       "ed2k (TCP and UDP) or bt."));
    section("");   // closes the last one
    return t;
}

} // namespace

const QList<PrefSpec>& preferenceSchema()
{
    static const QList<PrefSpec> schema = buildSchema();
    return schema;
}

const PrefSpec* findPreferenceSpec(QStringView key)
{
    for (const PrefSpec& spec : preferenceSchema()) {
        if (spec.key == key)
            return &spec;
    }
    return nullptr;
}

QJsonArray preferenceSchemaJson()
{
    const Preferences defaults;
    const QCborMap defaultValues = defaults.toIpcMap();

    QJsonArray rows;
    for (const PrefSpec& spec : preferenceSchema()) {
        QJsonObject row{
            {QStringLiteral("key"), spec.key},
            {QStringLiteral("kind"), spec.kind == Kind::Bool ? QStringLiteral("boolean")
                                   : spec.kind == Kind::Int ? QStringLiteral("integer")
                                                            : QStringLiteral("string")},
            {QStringLiteral("description"), spec.description},
            {QStringLiteral("section"), spec.section},
            {QStringLiteral("restartRequired"), spec.restartRequired},
            {QStringLiteral("advanced"), spec.advanced},
            {QStringLiteral("writable"), spec.writable},
        };
        if (spec.min)
            row.insert(spec.kind == Kind::String ? QStringLiteral("minLength") : QStringLiteral("min"),
                       *spec.min);
        if (spec.max)
            row.insert(spec.kind == Kind::String ? QStringLiteral("maxLength") : QStringLiteral("max"),
                       *spec.max);
        if (!spec.unit.isEmpty())
            row.insert(QStringLiteral("unit"), spec.unit);
        // nick defaults to a generated value; not a default worth advertising
        if (spec.key != QLatin1StringView("nick"))
            row.insert(QStringLiteral("default"), defaultValues.value(spec.key).toJsonValue());
        rows.append(row);
    }
    return rows;
}

QJsonObject preferenceValues(const Preferences& prefs)
{
    const QCborMap all = prefs.toIpcMap();
    QJsonObject values;
    for (const PrefSpec& spec : preferenceSchema())
        values.insert(spec.key, all.value(spec.key).toJsonValue());
    return values;
}

QString preferenceProblem(const PrefSpec& spec, const QCborValue& value)
{
    switch (spec.kind) {
    case Kind::Bool:
        if (!value.isBool())
            return QStringLiteral("'%1' must be true or false").arg(spec.key);
        break;
    case Kind::Int: {
        const bool integral = value.isInteger()
            || (value.isDouble() && value.toDouble() == std::floor(value.toDouble()));
        if (!integral)
            return QStringLiteral("'%1' must be an integer").arg(spec.key);
        const double v = value.isInteger() ? double(value.toInteger()) : value.toDouble();
        if ((spec.min && v < *spec.min) || (spec.max && v > *spec.max))
            return QStringLiteral("'%1' must be between %2 and %3")
                .arg(spec.key)
                .arg(spec.min.value_or(0), 0, 'f', 0)
                .arg(spec.max.value_or(0), 0, 'f', 0);
        break;
    }
    case Kind::String: {
        if (spec.urlList && value.isArray()) {
            for (const auto& v : value.toArray())
                if (!v.isString())
                    return QStringLiteral("'%1' must be a list of strings").arg(spec.key);
        } else if (!value.isString()) {
            return QStringLiteral("'%1' must be a string").arg(spec.key);
        }
        const auto length = static_cast<double>(spec.urlList
            ? Preferences::rpcUrlList(value).join(QLatin1Char(' ')).size()
            : value.toString().trimmed().size());
        if ((spec.min && length < *spec.min) || (spec.max && length > *spec.max))
            return QStringLiteral("'%1' must be %2 to %3 characters long")
                .arg(spec.key)
                .arg(spec.min.value_or(0), 0, 'f', 0)
                .arg(spec.max.value_or(0), 0, 'f', 0);
        break;
    }
    }
    return {};
}

QString checkPreferencePatch(const QJsonObject& body, PrefChanges& out)
{
    out.clear();
    for (auto it = body.begin(); it != body.end(); ++it) {
        const PrefSpec* spec = findPreferenceSpec(it.key());
        if (!spec)
            return QStringLiteral("Unknown preference: %1").arg(it.key());
        if (!spec->writable)
            return QStringLiteral("Read-only preference: %1").arg(it.key());

        QCborValue value = QCborValue::fromJsonValue(it.value());
        if (spec->kind == Kind::String && value.isString())
            value = value.toString().trimmed();
        if (const QString problem = preferenceProblem(*spec, value); !problem.isEmpty())
            return problem;
        if (it.key() == QLatin1StringView("btDefaultTrackers"))
            if (const QString bad = Preferences::badAnnounceUrl(Preferences::rpcUrlList(value)); !bad.isEmpty())
                return QStringLiteral("Not an announce URL: %1").arg(bad);
        if (it.key() == QLatin1StringView("serverListURLs"))
            if (const QString bad = Preferences::badWebUrl(Preferences::rpcUrlList(value)); !bad.isEmpty())
                return QStringLiteral("Not an http or https URL: %1").arg(bad);
        // JSON numbers arrive as doubles; the setters read integers
        if (spec->kind == Kind::Int && value.isDouble())
            value = static_cast<qint64>(value.toDouble());
        out.append({it.key(), value});
    }
    return {};
}

} // namespace eMule
