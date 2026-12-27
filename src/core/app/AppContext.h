#pragma once

/// @file AppContext.h
/// @brief Global application context — provides access to all manager services.
///
/// Follows the same pattern as `extern Preferences thePrefs`.
/// Each manager pointer is set during application startup and remains
/// valid for the lifetime of the process.

#include "utils/Types.h"
#include "utils/CorroborationTally.h"
#include "net/Address.h"
#include "portmap/PortMapTypes.h"

#include <QByteArray>
#include <QHostAddress>
#include <QList>
#include <QString>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace eMule {

/// Is our public IPv6 reachable inbound? Bound to the address it was proven for.
enum class IPv6Reachability : uint8 { Unknown = 0, Reachable = 1, Unreachable = 2 };

/// Where the reachability verdict came from.
enum class IPv6ProofSource : uint8 {
    None = 0,
    ServerProbe = 1,   ///< ST_IPV6_STATUS with IPV6ST_PROBED
    InboundPeer = 2,   ///< a peer outside our /64 reached us over IPv6 and said hello
    Pinhole = 3,       ///< UPnP IGD2 / PCP opened an IPv6 pinhole for our TCP port
    Assumed = 4,       ///< ipv6AssumeReachable pref, no proof
};

// Forward declarations
class ClientCreditsList;
class ClientList;
class ClientUDPSocket;
class DownloadQueue;
class ScheduleNetworkActions;
class FriendList;
class IPFilter;
class IP2Country;
class GeoIpUpdater;
class IpFilterUpdater;
class KnownFileList;
class ListenSocket;
class GlobalSearchScheduler;
class MetaSearchRunner;
class HttpCacheManager;
class SearchList;
class SeenFileIndex;
class ServerConnect;
class ServerList;
class SharedFileList;
class Statistics;
class StatsHistory;
class Scheduler;
class LastCommonRouteFinder;
class PartFileWriteThread;
class PartFileSizeLookup;
class PartFile;
class UpDownClient;
class PortMapper;
class ReachabilityWatch;
class UploadBandwidthThrottler;
class UpDownClient;
class UploadQueue;

class ClientAnalyzer;
class ClientCensus;
class RouteCensus;
class DlpLoader;
namespace kad { class KadNodeCensus; }
namespace natt { class NatRendezvous; }

struct AppContext {
    ClientList*      clientList     = nullptr;
    ClientCreditsList* clientCredits = nullptr;
    /// Behaviour records (clientanalyzer.met); used only while thePrefs.clientAnalyzer().
    ClientAnalyzer*  clientAnalyzer = nullptr;
    ClientUDPSocket* clientUDP      = nullptr;
    DownloadQueue*   downloadQueue  = nullptr;
    UploadQueue*     uploadQueue    = nullptr;
    HttpCacheManager* httpCache     = nullptr;
    SharedFileList*  sharedFileList = nullptr;
    KnownFileList*   knownFileList  = nullptr;
    IPFilter*        ipFilter       = nullptr;
    IP2Country*      ip2Country     = nullptr;
    GeoIpUpdater*    geoIpUpdater   = nullptr;
    IpFilterUpdater* ipFilterUpdater = nullptr;
    /// Torrents only, uploads only (daemon's BtUploadFilter); null without BitTorrent.
    IPFilter*        btIpFilter     = nullptr;
    IpFilterUpdater* btIpFilterUpdater = nullptr;
    ListenSocket*    listenSocket   = nullptr;
    FriendList*      friendList     = nullptr;
    ServerConnect*   serverConnect  = nullptr;
    ServerList*      serverList     = nullptr;
    SearchList*      searchList     = nullptr;
    SeenFileIndex*   seenFileIndex  = nullptr;
    kad::KadNodeCensus* kadNodeCensus = nullptr;
    ClientCensus*    clientCensus   = nullptr;
    RouteCensus*     routeCensus    = nullptr;
    /// specialdlp anti-leecher library; null in unit tests that do not set one.
    DlpLoader*       dlp            = nullptr;
    GlobalSearchScheduler* globalSearch = nullptr;
    /// Runs Usenet / torrent searches on a server's Meta API. Null: not offered.
    MetaSearchRunner* metaSearch = nullptr;
    Statistics*      statistics     = nullptr;
    StatsHistory*    statsHistory   = nullptr;
    UploadBandwidthThrottler* uploadBandwidthThrottler = nullptr;
    LastCommonRouteFinder* lastCommonRouteFinder = nullptr;
    Scheduler*   scheduler      = nullptr;
    /// The scheduler's Usenet / BitTorrent / ed3k actions (daemon). Null: those do nothing.
    ScheduleNetworkActions* scheduleNetworkActions = nullptr;
    PortMapper*  portMapper     = nullptr;
    /// #156 port-opened watch (CoreSession). Null in unit tests.
    ReachabilityWatch* reachabilityWatch = nullptr;
    /// Download writes and part hashing off the main thread. Null: PartFile does
    /// both inline (unit tests).
    PartFileWriteThread* partFileWriter = nullptr;
    /// Looks up the real size of downloads whose hashset proves theirs wrong. Null in
    /// unit tests: such a file just stays held.
    PartFileSizeLookup* partFileSizeLookup = nullptr;
    /// LowID<->LowID rendezvous (net/natt). Null in most unit tests.
    natt::NatRendezvous* natRendezvous = nullptr;

    /// Set once the core starts tearing down (MFC theApp.IsClosing()).
    bool closing = false;

    /// CoreSession is still reading known.met, the shares and the part files: the
    /// lists are incomplete and no P2P socket is open yet.
    bool loading = false;

    /// Internet connection down (ConnectionChecker, not MFC): eD2K, BitTorrent and
    /// Usenet hold; Kad keeps running to see it come back. Set by CoreSession.
    bool connectionOffline = false;
    QString connectionOfflineReason;   ///< empty while online
    qint64 connectionOfflineSince = 0; ///< epoch s, 0 while online

    /// MFC CommitAndClose policy (srchybrid/OtherFunctions.cpp:313): force a saved file
    /// to disk when commitFiles is 2, or 1 while shutting down.
    [[nodiscard]] bool commitFilesNow() const;

    /// The ID we announce in a hello: our Kad IP when Kad is open, else the server ID,
    /// else 1 when Kad is connected but firewalled, else 0.
    [[nodiscard]] uint32 getID() const;

    /// Returns our server-assigned client ID (0 if not connected).
    [[nodiscard]] uint32 ed2kClientID() const;

    /// Returns true when connected to any network — an ED2K server *or* Kad.
    /// Mirrors MFC CemuleApp::IsConnected() (emule.cpp:1122).
    /// Callers that specifically mean "connected to an ED2K server" (GUI status
    /// indicators, the Connect button, connection-lost notifications) must use
    /// serverConnect->isConnected() directly instead.
    [[nodiscard]] bool isConnected() const;

    /// isConnected() or ed3k has contacts. Gates Save/Load Sources: saved sources are only
    /// loaded and dialled once some network is up.
    [[nodiscard]] bool isConnectedAnyNetwork() const;

    /// Returns true when we are firewalled on all connected networks (ed2k + Kad).
    [[nodiscard]] bool isFirewalled() const;

    /// Whether we can get a callback through to this peer at all.
    /// MFC CemuleApp::CanDoCallback (srchybrid/Emule.cpp:1187-1203).
    ///
    /// The Low-ID-to-Low-ID rule: with Kad unavailable a callback has to go through our
    /// server, which only works if we ourselves have a High ID; and when we are Low-ID on a
    /// server, asking that same server to call back one of its own clients breaks the
    /// protocol and gets us banned.
    [[nodiscard]] bool canDoCallback(const UpDownClient* client) const;

    /// Our public IP in ED2K byte order (first octet in the LSB), 0 if unknown.
    ///
    /// Priority is Kad -> ED2K session -> server-corroborated. Kad's IP wins whenever
    /// it has one because KadPrefs::reportIPAddress() only commits a value confirmed by
    /// two different nodes, whereas a single server's claim is one unverified
    /// assertion. Pass @p ignoreKadIP to skip the Kad source — callers that must agree
    /// with what a *specific* server sees need that.
    ///
    /// MFC: CemuleApp::GetPublicIP() — Emule.cpp:1542. Note the priority there is
    /// the other way round: the stored ED2K value wins and Kad is only a fallback,
    /// and it has no third tier at all.
    [[nodiscard]] uint32 publicIP(bool ignoreKadIP = false) const;

    /// The port others must dial to reach us: the external port of an active router
    /// mapping when it differs from the one we listen on, else the listening port.
    /// Hello, server login, Kad and links all take it from here.
    /// The ports our sockets are bound to, as published by CoreSession; the preference
    /// until then. They differ while a port change waits for a restart, and for port 0.
    /// UDP is 0 when client UDP is off.
    [[nodiscard]] uint16 listeningTcpPort() const;
    [[nodiscard]] uint16 listeningUdpPort() const;
    void setListeningPorts(uint16 tcp, uint16 udp);
    void clearListeningPorts();

    [[nodiscard]] uint16 advertisedTcpPort() const;
    [[nodiscard]] uint16 advertisedUdpPort() const;
    /// The router-mapped external TCP port, 0 without a usable mapping.
    [[nodiscard]] uint16 mappedTcpPort() const;
    /// @p port is one a peer could know us by (listening or advertised).
    [[nodiscard]] bool isOwnTcpPort(uint16 port) const;

    /// Records an ED2K-derived public IP (HighID, server-reported IP, or a peer's
    /// OP_PUBLICIP answer). Pass 0 to clear it on server disconnect.
    /// MFC: CemuleApp::SetPublicIP() — Emule.cpp:1548.
    void setPublicIP(uint32 ip);

    /// The raw ED2K-session slot, with neither the Kad source nor the corroborated tier
    /// layered on. Callers that *feed* this slot, or that save and restore it, must read
    /// it here: going through publicIP() would let a lower tier's value be written back
    /// as if a server had told us, and the tier below could then never be superseded.
    /// Same reason publicIPv6Override()/publicIPv6Local() exist beside publicIPv6().
    [[nodiscard]] uint32 ed2kSessionIP() const noexcept { return m_publicIP; }

    /// Re-checks server UDP keys after something *other* than setPublicIP()
    /// changed our effective public IP — in practice, Kad learning a new one.
    /// MFC has no equivalent because Kad never outranks the stored value there.
    void onEffectivePublicIPChanged(uint32 newIP);

    /// Lowest public-IPv4 tier: the address a server observed us on, from the trailing
    /// field of a challenge-bound OP_GLOBSERVSTATRES (§ ServerList::processStatusResponse).
    /// @p serverKey must be the *sending server's* address — one host, one vote. Adopted
    /// once ipv4PublicServerConfirmThreshold distinct servers agree inside the window, and
    /// even then only consulted while neither Kad nor an ED2K session knows our address.
    ///
    /// There is deliberately no "must be assigned to a local interface" guard here, the way
    /// the IPv6 tiers have one: behind NAT our public IPv4 is by definition *not* on any
    /// local interface, so such a check would reject every legitimate value. What stands in
    /// its place is the challenge binding at the call site, the distinct-server threshold,
    /// and the validation ladder in ServerList.
    void recordServerObservedIP(const Address& candidate, const Address& serverKey,
                                const QString& serverLabel = {});
    /// The corroborated address in ED2K byte order, 0 until the threshold has been met.
    /// Sticky — replaced by a better-backed candidate, never dropped by vote expiry alone,
    /// because stat pings re-ask a given server at most every UDPSERVSTATREASKTIME.
    [[nodiscard]] uint32 serverCorroboratedIP() const;
    /// Forget the corroborated address and every vote behind it.
    void clearServerCorroboratedIP();

    /// Our public IPv6, chosen by descending confidence:
    ///   1. server-observed egress (CT_MOD_YOUR_IP in OP_SERVERIDENT, IPv6 session only),
    ///   2. operator override (publicIPv6Override pref),
    ///   3. peer-corroborated (>= threshold distinct peers agree within the window),
    ///   4. auto-selected local interface address.
    /// A *reflected* address (tier 1 or 3) is only ever adopted when it is actually assigned
    /// to one of our interfaces — see isLocalIPv6(). Transient state, not persisted.
    [[nodiscard]] Address publicIPv6() const;

    /// Tier 2: the operator's explicit pin. Set by LocalIPv6::updatePublicIPv6() once the
    /// publicIPv6Override literal has been confirmed present on a local interface.
    void setPublicIPv6Override(const Address& addr);
    /// Tier 4: the auto-selected stable interface address.
    void setPublicIPv6Local(const Address& addr);
    /// Raw tier slots — callers detecting a change in *their own* tier must compare against
    /// these, never against the tiered publicIPv6().
    [[nodiscard]] Address publicIPv6Override() const { return m_publicIPv6Override; }
    [[nodiscard]] Address publicIPv6Local() const { return m_publicIPv6Local; }

    /// True when publicIPv6() yields a genuine global-unicast address.
    [[nodiscard]] bool hasConfidentPublicIPv6() const;

    /// Peer-facing gate for our own IPv6 (hello CT_MOD_IP_V6, OP_CHANGE_CLIENT_IP, Kad
    /// source publish, s6= links): confident in the address *and* it is proven reachable
    /// inbound (server probe, inbound peer, pinhole, or the ipv6AssumeReachable pref).
    /// Fails closed: no proof, no advertising.
    [[nodiscard]] bool shouldAdvertisePublicIPv6() const;

    /// Server-facing gate (login CT_MOD_IP_V6): confidence only. The server needs the
    /// unverified address to probe it.
    [[nodiscard]] bool shouldAdvertisePublicIPv6ToServer() const { return hasConfidentPublicIPv6(); }

    /// Reachability of the current publicIPv6(). Unknown when the verdict was for another
    /// address. Unknown + ipv6AssumeReachable pref reads as Reachable.
    [[nodiscard]] IPv6Reachability ipv6Reachability() const;
    [[nodiscard]] IPv6ProofSource ipv6ProofSource() const;

    /// An incoming connection from @p peer completed its hello over IPv6. Proves we are
    /// reachable unless the peer sits in one of our own /64s (LAN, no router in between).
    void noteInboundIPv6Peer(const Address& peer);
    /// Same over IPv4 (#156): a peer from outside dialed us directly, so our port is open.
    void noteInboundIPv4Peer(const Address& peer);
    /// @p peer reaches us only through the internet: public IPv4, not our own public IP
    /// (NAT loopback) and not in a subnet we are attached to.
    [[nodiscard]] bool isOutsideIPv4(const Address& peer) const;
    /// A UPnP/PCP IPv6 pinhole for our eD2K TCP port for @p internal was opened (ok) or lost.
    void noteIPv6Pinhole(const Address& internal, bool ok);
    /// Forget the reachability verdict (tests, network change).
    void clearIPv6Reachability() { setIPv6Reachability(IPv6Reachability::Unknown, IPv6ProofSource::None); }

    /// Called once whenever the address returned by publicIPv6() actually changes — after
    /// tier resolution, so a lower tier moving while a higher one wins is silent. CoreSession
    /// installs it to queue OP_CHANGE_CLIENT_IP for connected peers. A std::function hook
    /// rather than a Qt signal keeps AppContext a plain struct with no moc dependency.
    std::function<void(const Address& effective)> onPublicIPv6Changed;
    /// An IPv6 pinhole opened for our current address. CoreSession installs it to ask the
    /// server for one more probe after a failed one (OP_IPV6_UPDATE repeat).
    std::function<void()> onIPv6PinholeOpened;

    /// The bind selection preference was edited: re-resolve and reopen. Set by CoreSession.
    /// Returns whether it reopened and what became of a port change it picked up.
    std::function<BindApplyReport()> onBindSelectionChanged;
    /// Networks went down (true) / came back (false) with the bound interface; for the
    /// parts outside the session (Usenet, IRC, state pushes).
    std::function<void(bool suspended)> onNetworkSuspended;
    /// The listen sockets followed the bound interface's addresses (#190); every watchdog
    /// pass while an interface is selected, @p changed when they differ from the last.
    std::function<void(const QList<QHostAddress>& addresses, bool changed)> onListenAddresses;
    /// connectionOffline changed: the daemon holds BitTorrent and Usenet and pushes state.
    std::function<void(bool offline)> onConnectionOfflineChanged;
    /// A port preference was saved: rebind when idle. Set by CoreSession.
    std::function<PortApplyResult()> applyListenPorts;
    /// disableEd2k was saved: close or reconnect eD2K. Set by CoreSession.
    std::function<void()> applyEd2kDisabled;
    /// The GUI's first start wizard closed (or its GUI went away): do the deferred
    /// auto-connect. No-op without a hold. Set by CoreSession.
    std::function<void()> releaseConnectHold;
    /// eD2K UDP is about to bind this port: an ed3k node on its own socket there lets go
    /// first (it comes back on the shared socket, §14.1). Set by the daemon.
    std::function<void(uint16 port)> yieldEd3kUdpPort;

    /// eD2K compat (ed3k Protocol.md §14.2): asked before a download source is dialled or
    /// asked again. @p wait: the eD2K dial would wait for the ed3k attempt. Started: the
    /// client hears back via setEd3kRoute(); NoHint: no derived user hash, never ed3k.
    enum class Ed3kHint : uint8 { Off, NoHint, Started };
    std::function<Ed3kHint(UpDownClient& client, bool wait)> ed3kHint;
    /// A peer's hello arrived (ed3k bootstrap.md §1 source 4): a derived user hash seeds
    /// ed3k Kad while it has few contacts. Set by the daemon.
    std::function<void(UpDownClient& client)> ed3kKadSeed;
    /// The connected server's ed3k index node (ST_ED3K, ed3k §11): an ed3k:node link. Never
    /// one of a server we are not logged in to. Set by the daemon.
    std::function<void(const QString& link)> ed3kIndexLink;
    /// The session to that server ended, or the user disconnected it: its index node is
    /// dropped from ed3k, no restart.
    std::function<void(const QString& link)> ed3kIndexDrop;
    /// The user wants the index node of a listed server beside the eD2K session; it replaces
    /// the one connected. False: ed3k not running or the link not usable. Set by the daemon.
    std::function<bool(const QString& link)> ed3kIndexConnect;
    /// eD2K part @p part of @p file passed (true) or failed its MD4 hash (§14.4 pair trust).
    std::function<void(PartFile& file, uint32 part, bool ok)> partVerdict;
    /// Bytes/s ed3k brings into @p file (joint download, §14.4): PartFile::shownDatarate().
    std::function<uint32(const PartFile& file)> jointDatarate;
    /// The eD2K peer waits or holds a slot here on ed3k, or this client there, and file @p fileHash is shared on ed3k
    /// (§14.4: a dual peer is served over ed3k only). Matched by derived user hash @p hash
    /// (null: none valid); without one, by a public address in @p addrs queued on ed3k for
    /// the same file.
    std::function<bool(const uint8* hash, const uint8* fileHash, std::span<const Address> addrs)> isEd3kUploadPeer;
    /// ed3k runs and has Kad contacts. Set by the daemon; null: ed3k counts as offline.
    std::function<bool()> ed3kConnected;
    /// Searches the NOTE records of the ed3k file @p root (32 B, Protocol.md §10.7): found
    /// notes go to SearchList::addNotes under root[0..16). False: not started. Set by the daemon.
    std::function<bool(const QByteArray& root)> ed3kSearchNotes;

    /// Tier 1: the egress IPv6 a server observed us on (CT_MOD_YOUR_IP in OP_SERVERIDENT).
    /// Callers must only pass this for a session that actually connected over IPv6; the
    /// address is rejected unless it is global-unicast *and* held on a local interface.
    void setPublicIPv6Observed(const Address& addr, const QString& serverLabel = {});
    void clearPublicIPv6Observed();

    /// Server's ST_IPV6_STATUS verdict on our advertised IPv6 (IPV6ST_* bits; 0 = unknown).
    /// Covers v4 *and* v6 sessions: eNode-go dial-back-probes whichever family we arrived on,
    /// so a v6 session behind a stateful firewall reads HAVE|PROBED. A PROBED verdict feeds
    /// ipv6Reachability(); an unprobed one (trust default) proves nothing. Logs changes.
    void setPublicIPv6Status(uint8 status);
    /// Raw bits from the current server session (reset on disconnect; display only).
    [[nodiscard]] uint8 publicIPv6Status() const { return m_publicIPv6Status; }
    /// True when our current address was probed and found unreachable — kept across
    /// server disconnects until the address changes or new proof arrives.
    [[nodiscard]] bool publicIPv6ProbedUnreachable() const;

    /// Tier 3: record that the peer at @p peerKey observed us at @p candidate (a peer's
    /// client-to-client CT_MOD_YOUR_IP). @p peerKey must be the peer's *observed* remote
    /// address, not its self-declared user hash — one host is one vote. Adopts a candidate
    /// once >= threshold distinct peers confirm it inside the window.
    void recordPeerObservedIPv6(const Address& candidate, const QByteArray& peerKey);
    /// The current peer-corroborated address (null until it meets the threshold).
    [[nodiscard]] Address peerCorroboratedIPv6() const
    {
        return m_ipv6PeerVotes.adopted().value_or(Address{});
    }

    /// The global-unicast IPv6 addresses currently assigned to our interfaces. Refreshed
    /// from LocalIPv6::scanLocalIPv6() at startup and on every server connect; injectable
    /// so tests need no real interfaces.
    void setLocalIPv6Addresses(std::vector<Address> addrs);
    /// True when @p addr is one of those addresses. Empty set => false (fail closed): with
    /// no local global v6 there is nothing legitimate to advertise anyway.
    [[nodiscard]] bool isLocalIPv6(const Address& addr) const;

private:
    /// ED2K-derived public IP only; publicIP() layers the Kad source on top.
    /// Deliberately not persisted — it is session state, as in MFC.
    uint32 m_publicIP = 0;

    /// Emits one logInfo line whenever the *effective* (tiered) IPv6 changes, naming the
    /// tier it now comes from. Every setter funnels through this so the transition is
    /// logged once, from one place, instead of per-caller.
    void noteEffectiveIPv6Change();
    /// Human-readable name of the tier publicIPv6() currently resolves to.
    [[nodiscard]] QString publicIPv6SourceLabel() const;
    /// Record a reachability verdict for the current publicIPv6(), then noteIPv6GateChange().
    void setIPv6Reachability(IPv6Reachability r, IPv6ProofSource src);
    /// Log a peer-gate flip; on open, fire onPublicIPv6Changed so connected peers learn it.
    void noteIPv6GateChange();
    /// Kad source records carry the advertised IPv6 (TAG_IPV6): when it changes, every file
    /// is due for a source publish again (aMule ShouldRepublishKadSources; not MFC).
    void noteKadSourceIPv6();
    /// Distinct peers required before a candidate is adopted (>= 1).
    [[nodiscard]] std::size_t peerConfirmThreshold() const;
    /// Distinct servers required before a corroborated IPv4 is adopted (>= 1).
    [[nodiscard]] std::size_t serverConfirmThreshold() const;
    /// Expire out-of-window votes and re-elect the server-corroborated IPv4, firing the
    /// UDP-key sweep if that changed the address publicIP() resolves to. Returns the
    /// winning candidate's distinct-server count.
    std::size_t recomputeServerCorroboratedIP();
    /// Expire out-of-window reports and re-elect m_publicIPv6PeerTop, logging any change.
    /// Returns the winning candidate's distinct-peer count. Shared by recordPeerObservedIPv6()
    /// and setLocalIPv6Addresses(), which must not diverge in how they elect.
    std::size_t recomputePeerCorroboratedIPv6();

    /// Auto-selected interface public IPv6 (tier 4); transient, not persisted.
    Address m_publicIPv6Local;
    /// Operator-pinned public IPv6 (tier 2), already confirmed locally assigned.
    Address m_publicIPv6Override;
    /// Server-observed egress IPv6 (tier 1); cleared on server disconnect.
    Address m_publicIPv6Server;
    /// Server's ST_IPV6_STATUS bits for our advertised v6 (0 = unknown).
    uint8 m_publicIPv6Status = 0;
    /// Reachability verdict and the address it holds for (not cleared on disconnect).
    IPv6Reachability m_ipv6Reach = IPv6Reachability::Unknown;
    IPv6ProofSource m_ipv6ReachSource = IPv6ProofSource::None;
    Address m_ipv6ReachAddr;
    /// Last peer-gate state seen by noteIPv6GateChange().
    bool m_ipv6GateOpen = false;
    std::optional<uint16> m_listenTcpPort;
    std::optional<uint16> m_listenUdpPort;
    /// Last effective address reported by noteEffectiveIPv6Change().
    Address m_publicIPv6Announced;

    /// Peer-corroboration (tier 3): a candidate v6 is adopted once the number of distinct
    /// fresh peers claiming it reaches the configured threshold. Reelect mode — peer hellos
    /// arrive continuously, so an address that stops being re-confirmed is genuinely stale.
    CorroborationTally<Address, QByteArray> m_ipv6PeerVotes{CorroborationMode::Reelect};

    /// Server-corroborated public IPv4 (lowest tier). Sticky — see recordServerObservedIP().
    CorroborationTally<Address, Address> m_ipv4ServerVotes{CorroborationMode::Sticky};

    /// Throttle for peer-reported addresses we reject as not locally assigned. Kept as a
    /// single address + tick rather than a set: a hostile peer can name unlimited distinct
    /// addresses, and per-candidate state would grow without bound.
    Address m_ipv6LastRejected;
    qint64  m_ipv6LastRejectTick = 0;

    /// Global-unicast IPv6 addresses held on our interfaces (see setLocalIPv6Addresses()).
    std::vector<Address> m_localIPv6;
};

extern AppContext theApp;

} // namespace eMule
