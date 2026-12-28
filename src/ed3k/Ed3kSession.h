#pragma once

/// @file Ed3kSession.h
/// @brief The ed3k node (packmule) in the daemon: what DaemonApp owns.
///
/// Mode A of libs/packmule/docs/socket-modes.md: this object owns the UDP socket (its
/// own port, not the eD2K one), the clock and the one timer; the engine runs on the
/// daemon thread. Lives in eMule::Ed3k, which links eMule::Core; core never reaches in.
///
/// Threading and the pump (libs/packmule/docs/ffi.md "The loop"):
/// - Every call is on the thread of this object. The engine is not thread-safe.
/// - A datagram, the timer or a command enters the engine; then pump() drains
///   datagramOut (written at once, in order) and pollKeyedEvent until both are empty, and
///   re-arms the timer to nextTimeout().
/// - eventPolled() is emitted synchronously inside the pump. A slot may call engine
///   commands directly (they only queue work; the running pump picks it up) but must
///   not wait for anything; pump() from inside is a no-op that makes the pump loop once
///   more. Data in the event is owned by the event (ed3k.hpp copies everything).
/// - From outside the pump (a socket slot, a worker result): post() or a command and
///   then pump().

#include "Ed3kDecline.h"
#include "Ed3kDeclineUrls.h"
#include "Ed3kDriveReads.h"
#include "Ed3kFfi.h"
#include "Ed3kHide.h"
#include "Ed3kLan.h"
#include "net/SendBufferSizer.h"
#include "net/UdpSocketSet.h"

#include <QHash>
#include <QByteArray>
#include <QElapsedTimer>
#include <QFileSystemWatcher>
#include <QHostAddress>
#include <QNetworkDatagram>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <set>
#include <tuple>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>


namespace eMule::ed3k {

class Ed3kHttp;

/// A polled event as signal argument. Keeps the ~200-way ::ed3k::Event variant out of Qt's
/// metatype machinery: every connect() instantiated it, MSVC took 20-40 min per ed3k TU.
/// Converts both ways, so emit sites pass an Event and slots/lambdas take const Event&.
struct PolledEvent {
    PolledEvent(const ::ed3k::Event& e) : ev(&e) {}   // NOLINT(google-explicit-constructor)
    operator const ::ed3k::Event&() const { return *ev; }   // NOLINT(google-explicit-constructor)
    const ::ed3k::Event* ev;
};

/// What start() needs. The daemon fills it from thePrefs; tests set the rest.
struct Ed3kSettings {
    std::uint16_t udpPort = 0;   ///< 0 = any free port
    QString configDir;           ///< state goes to <configDir>/ed3k
    QHostAddress bindAddress{QHostAddress::Any};   ///< Any = dual stack
    QString network;             ///< empty = the public network; tests and EMULE_ED3K_NETWORK only; a secret
    bool forceOpen = false;      ///< operator/tests: address open, no NAT tests (§9.2 first nodes)
    bool indexNode = false;      ///< tests: an index node (§11), its Hello says INDEX
    std::uint32_t smallNetS = 0; ///< Kad of a few nodes connected this long after the first answer; 0 = default: 45 s, or 1 s on a named network
    std::uint32_t idleS = 0;       ///< tests: a silent connection ends after this; 0 = default (30 s)
    std::uint32_t storeMiB = 0;  ///< RAM for Kad records of others (pref ed3k.kadStoreMiB); 0 = default (128 MiB)
    std::uint32_t queueMax = 0;  ///< upload queue entries at most, then BUSY (pref queueSize, shared with eD2K); 0 = default (4096)
    std::uint32_t linkFilesMax = 0;   ///< files with hoster links handed out at most (pref ed3k.hoster.maxSharedLinkFiles); 0 = default (20000)
    bool farEvict = true;        ///< full Kad store: a Store evicts far out-of-zone records first (pref ed3k.kadFarEvict)
    /// The first start's kadStoreMiB for a machine with @p totalRam bytes (0 = unknown).
    [[nodiscard]] static constexpr int storeMiBFor(std::uint64_t totalRam)
    {
        return totalRam > (40ull << 30) ? 256 : 128;
    }
    /// contacts before a Kad store/publish runs (bootstrap.md §4.1); 0 = default: 10, or 1 on a
    /// named network (tests, live rigs of a few nodes)
    std::uint32_t storeMinContacts = 0;
    /// JSON-RPC endpoints (ed3k.creditRpc / ed3k.chaintubeRpc): operator 0 of a call is the
    /// first, n the n-th (as mode B, packmule_udp::http). Empty: calls answered failed.
    QStringList creditRpc;
    QStringList chaintubeRpc;
    QString nick;                ///< Hello.nick (thePrefs.nick())
    std::uint64_t extOff = 0;    ///< ED3K_EXT_* turned off (pref ed3k.extOff, extOffBits)
    /// LAN discovery: the daemon sets the pref ed3k.lan (default on); off here, so that tests
    /// of one machine do not find each other over the real LAN
    bool lan = false;
    Ed3kLan::Hooks lanHooks;     ///< tests: LAN interfaces and sends by hand
    /// non-null: the eD2K UDP socket bound to udpPort (§14.1); nothing is bound here and its
    /// owner hands in what is not eD2K (offerDatagram)
    QPointer<UdpSocketSet> sharedSocket;
};

/// What GetEd3kStatus shows (Ed3kBridge); all 0 / empty while not running.
struct Ed3kStatus {
    bool running = false;
    std::uint16_t udpPort = 0;
    QString nodeId;              ///< hex, public
    std::uint64_t contacts = 0;
    std::uint32_t class4 = 0;    ///< 0 unknown, 1 open, 2 cone, 3 symmetric
    std::uint32_t class6 = 0;
    bool router = false;
    ::ed3k::Stats stats{};       ///< the engine's counters (size 0 while not running)
    /// Kad's own network offline (Protocol.md §10 "Own network down"): bit 0 IPv4, bit 1 IPv6
    std::uint32_t kadOffline = 0;
    /// reach test without a verdict yet: bit 0 IPv4, bit 1 IPv6 (class 2/3 may still turn open)
    std::uint32_t natChecking = 0;
    /// verdict not open, but no test proved it (no prober / no 2nd site): bit 0 IPv4, bit 1 IPv6
    std::uint32_t natUntested = 0;
    /// Kad node lookups got enough answers: searches and publishing run (not just contacts > 0)
    bool kadConnected = false;
    Ed3kHideStatus hide;         ///< hiding (hops.md §1)
    /// public endpoint the engine adopted per family ("ip:port"); empty = none yet
    QString endpoint4;
    QString endpoint6;
    /// relays this node is reachable through (§9.4, the Kad buddy): "ip:port" per family
    QStringList relays4;
    QStringList relays6;
    /// node IDs (hex) of relays4 + relays6, same order
    QStringList relayIds4;
    QStringList relayIds6;
    /// leaves this node relays for (§9.4, eMule's "buddies served")
    struct Leaf {
        QString address;         ///< "ip:port" of the connection that reserved last
        QString nodeId;          ///< hex
        bool hop = false;        ///< last Relay.hop (hops.md §2.5)
    };
    QList<Leaf> leavesServed;
    /// index nodes this client names (§11, the eD2K server list), in list order
    struct IndexLink {
        QString address;
        QString nodeId;          ///< hex
        int state = 0;           ///< ED3K_INDEX_WAITING / _DIALLING / _CONNECTED / _LOST
        bool current = false;    ///< the one dialled or held
        std::uint32_t tries = 0;
        std::uint64_t upSecs = 0;
        std::uint32_t rttMs = 0; ///< 0 = none
        QString agent;           ///< Hello.agent while connected (the "server version")
        QString nick;            ///< Hello.nick (the "server name")
    };
    QList<IndexLink> indexLinks;
    /// eMule's Kad user estimates: routing table, closest node of lookups (0 = too few)
    std::uint64_t usersByTable = 0;
    std::uint64_t usersByLookups = 0;
    std::uint32_t leafPct = 0;   ///< leaves added in percent
    std::uint64_t filesPerUser = 0; ///< keyword targets held, 108..300
};

/// Relay partners of the node key (§9.4, eMule's buddies), node IDs in hex.
struct Ed3kBuddies {
    static constexpr quint8 kV4 = 1, kV6 = 2;
    QHash<QString, QString> served;   ///< nodes we relay for → "ip:port"
    QHash<QString, quint8> servedOver; ///< their reservation's connections: kV4 | kV6, 0 = unknown
    QHash<QString, QString> ours;     ///< relays we are reached through → "ip:port"
};

/// Datagram payload bytes since this object was made (wire_sent / wire_recv of ed3k_stats,
/// summed over restarts): what the limits count.
struct Ed3kTraffic {
    std::uint64_t sent = 0;
    std::uint64_t recv = 0;
    /// file block bytes only (sent_file / recv_file): what the rates show
    std::uint64_t sentFile = 0;
    std::uint64_t recvFile = 0;
};

class Ed3kSession : public QObject {
    Q_OBJECT

public:
    explicit Ed3kSession(QObject* parent = nullptr);
    ~Ed3kSession() override;

    /// Key file, engine, saved state, socket. false: not started (logged).
    bool start(const Ed3kSettings& settings);
    /// Saves the state and frees the engine. Idempotent.
    void stop();

    [[nodiscard]] bool isRunning() const { return m_engine != nullptr; }
    /// The bound UDP port; 0 when not running.
    [[nodiscard]] std::uint16_t udpPort() const;
    /// The addresses that port is bound on; empty when not running.
    [[nodiscard]] QList<QHostAddress> boundAddresses() const;
    /// A datagram from the shared socket (settings().sharedSocket): true = ed3k took it.
    /// A filtered sender's is false: the owner drops it (its own filter check).
    bool offerDatagram(const QNetworkDatagram& d);
    /// Its own socket of a whole selected interface follows @p addresses (#190); a shared
    /// one follows its owner.
    void syncAddresses(const QList<QHostAddress>& addresses);
    /// The app's IP filter (#177): true = no datagram from or to that address, on the node's
    /// socket and LAN discovery. ed3k relays forward signalling only (Protocol §9.4), so file
    /// data always comes straight from the peer's address. Survives stop/start.
    void setPeerFilter(std::function<bool(const QHostAddress&)> filter) { m_peerFilter = std::move(filter); }
    [[nodiscard]] bool peerFiltered(const QHostAddress& addr) const { return m_peerFilter && m_peerFilter(addr); }
    /// Whether something outside ed3k proves that others reach this public IPv4 endpoint: eD2K
    /// Kad's UDP firewall check. Asked every 5 s, only while ed3k runs on eD2K's socket
    /// (settings().sharedSocket). Survives stop/start.
    void setOpenProof(std::function<bool(const QHostAddress&, quint16)> proof) { m_openProof = std::move(proof); }
    /// Datagrams dropped by the peer filter since construction (in and out)
    [[nodiscard]] std::uint64_t filteredDatagrams() const { return m_filtered; }
    /// The node ID in hex (public); empty when not running.
    [[nodiscard]] QString nodeIdHex() const;
    [[nodiscard]] std::optional<::ed3k::NodeId> nodeId() const;
    /// Contacts of the Kad routing table; 0 when not running.
    [[nodiscard]] std::uint64_t contactCount() const;
    /// Publishers of false ALIAS claims, ignored for good (alias.md §3); empty when not running.
    [[nodiscard]] std::set<::ed3k::Key32> bannedPublishers() const;
    /// Running, port, node, contacts, address class, router and the engine's counters.
    [[nodiscard]] Ed3kStatus status() const;
    /// The relay partners now.
    [[nodiscard]] Ed3kBuddies buddies() const;
    /// Bytes on the wire so far (see Ed3kTraffic).
    [[nodiscard]] Ed3kTraffic traffic() const;

    /// A PROBE to this node itself for a port test from outside (ed3k_port_test_probe);
    /// empty when not running.
    [[nodiscard]] QByteArray portTestProbe(std::uint64_t nonce);
    /// Families a PROBE of that nonce arrived over: bit 0 IPv4, bit 1 IPv6.
    [[nodiscard]] int portTestSeen(std::uint64_t nonce);
    /// Reach tests of both families now (ed3k_recheck_reach); false when not running.
    bool recheckReach();

    /// Upload/download limits in bytes/s, 0 = none (ed3k_set_limits; others are raised to
    /// its 16 KiB/s floor). Kept across restarts; set by BandwidthCoordinator.
    void setLimits(std::uint64_t upBytesPerSec, std::uint64_t downBytesPerSec);
    [[nodiscard]] ::ed3k::Limits limits() const { return m_limits; }
    /// A silent source is given up after @p secs, 0 = 20 s; until stop(). Tests shorten it.
    void setStallTimeout(std::uint64_t secs);

    /// Slots of the engine's upload queue policy (ed3k_queue_auto, on from start): 0 = from
    /// the upload limit. Kept across restarts; set by BandwidthCoordinator.
    void setUploadSlots(std::uint32_t count);
    /// Percent of the slots PowerShare files take at most while others wait. Kept across restarts.
    void setPowerShareSlots(std::uint32_t percent);
    /// The connected eD2K server's index node (ST_ED3K, ed3k §11), an ed3k:node link: kept across
    /// restarts, each once. false: not a valid ed3k:node link.
    bool addIndexLink(const QString& link);
    /// The session to the server of @p link ended: the link is forgotten and its index node
    /// taken off the engine's list, its connection closed; no restart. A later ST_ED3K of
    /// the server adds it again. false: no valid link.
    bool removeIndexLink(const QString& link);
    /// The user picked the index node of a listed eD2K server as second connection: dialled
    /// whatever setAutoIndexNodes says, the index node connected or dialled before is dropped.
    /// Kept across restarts until removeIndexLink, or until auto connect has the link of a
    /// newly connected server. false: not running, or no valid link with an address.
    bool connectIndexLink(const QString& link);
    /// pref ed3kAutoIndexNode: hand addIndexLink's links to the engine, which dials them
    /// (default off: only kept). Off again keeps a connection already made.
    void setAutoIndexNodes(bool on);
    [[nodiscard]] bool autoIndexNodes() const { return m_autoIndex; }
    /// pref ed3kRoomGateway: serve as a room gateway (gateway.md), phones' rooms are held here.
    /// Live, kept across restarts of the node; off drops the accounts and gateway.dat.
    /// @p puzzleBits: what a new account solves once (§1.1), 0 = nothing; a change keeps the accounts.
    void setRoomGateway(bool on, std::uint32_t puzzleBits);
    /// The engine serves as a gateway now (off when rooms are switched off in ed3k.extOff).
    [[nodiscard]] bool servesRooms() const { return m_engine && m_gwServing; }
    /// The policy's slots, holders and waiting entries; nullopt while not running.
    [[nodiscard]] std::optional<::ed3k::QueueStats> uploadQueueStats();

    /// Records this node won't hold (§10.3 Declining): answered DECLINED from now on, matching
    /// records held are dropped. Kept for a restart; decline.txt in stateDir() replaces it on
    /// every change of the file.
    void setDeclined(DeclineList list);
    // was: [[nodiscard]] const DeclineList& declined() const { return m_decline; }
    /// The lists in force: decline.txt (or setDeclined), the URL lists' caches and the roots of
    /// listed MD4s known here (setDeclineRootsOf). What joins, downloads and search check.
    [[nodiscard]] const DeclineList& declined() const { return m_applied; }
    /// decline.txt (or setDeclined) alone.
    [[nodiscard]] const DeclineList& ownDeclined() const { return m_decline; }
    /// decline.txt read again now (the watcher does so too, a moment later); not running: no-op.
    void reloadDeclineFile();
    /// Held records the last list change dropped.
    [[nodiscard]] std::uint64_t declineDropped() const { return m_declineDropped; }
    /// pref ed3k.declineUrls (declined-records.md §2 "Shared lists"): fetched while running,
    /// cached beside decline.txt, merged into declined(). Empty: none.
    void setDeclineUrls(const QStringList& urls);
    [[nodiscard]] Ed3kDeclineUrls& declineUrls() { return *m_declineUrls; }
    [[nodiscard]] const Ed3kDeclineUrls& declineUrls() const { return *m_declineUrls; }
    /// Roots known here of a list's eD2K hashes (Ed3kShared): added to the roots handed to the
    /// engine, which then refuses their uploads too. Asked at every apply.
    using DeclineRootsOf = std::function<std::vector<::ed3k::Root>(const DeclineList& list)>;
    void setDeclineRootsOf(DeclineRootsOf fn) { m_declineRootsOf = std::move(fn); }
    /// The lists applied again soon (one apply for many calls): a root of a listed MD4 became
    /// known. Not running: no-op.
    void refreshDeclined();

    /// The JSON-RPC endpoints of a class (see Ed3kSettings); calls out keep their URL.
    void setRpcEndpoints(::ed3k::RpcClass cls, const QStringList& urls);

    /// What the running node was started with (extOff, lan, bind address ...).
    [[nodiscard]] const Ed3kSettings& settings() const { return m_settings; }
    /// LAN discovery while it runs, else nullptr.
    [[nodiscard]] Ed3kLan* lan() { return m_lan.get(); }
    /// The extensions in force (ED3K_EXT_*); 0 when not running.
    [[nodiscard]] std::uint64_t extensions() const;
    /// The IPv6 address advertised as local6 and sent from to global peers (socket-modes.md
    /// §8.3); null: [::], the system picks.
    [[nodiscard]] QHostAddress ipv6Source() const { return m_ipv6Source; }

    /// Folder of the key and state files.
    [[nodiscard]] QString stateDir() const { return m_dir; }

    /// The engine while running, else nullptr. Only on this thread; pump() after commands
    /// called from outside the pump.
    [[nodiscard]] ::ed3k::Engine* engine() { return m_engine.get(); }
    /// The time to pass to engine commands.
    [[nodiscard]] ::ed3k::Now now() const;
    /// Workers for file reads, per drive (not behind hashing in the global pool).
    [[nodiscard]] Ed3kDriveReads& reads() { return m_reads; }
    /// Those of the drive of @p path.
    // was: readPool(), 2 threads for all drives
    [[nodiscard]] QThreadPool& readPool(const QString& path) { return m_reads.pool(path); }

    /// Runs @p cmd on the engine and pumps; inside the pump it runs after the current
    /// event. Dropped when not running.
    void post(std::function<void(::ed3k::Engine&, ::ed3k::Now)> cmd);
    /// Drains the engine (see the file comment). Inside the pump: loops once more.
    void pump();
    /// Saves ED3K_STATE_PAID now (after paidAnonConfirm, subscription.md §5.1).
    void savePaidState();

    /// Hiding (hops.md §1): the anonymous node and the key of each file. Lives as long as this.
    [[nodiscard]] Ed3kHide& hide() { return *m_hide; }
    [[nodiscard]] const Ed3kHide& hide() const { return *m_hide; }
    /// The hiding prefs; applied live (no restart).
    void setHideSettings(const Ed3kHideSettings& settings) { m_hide->setSettings(settings); }
    /// Which node had the event being dispatched (valid inside eventPolled / keyedEventPolled).
    [[nodiscard]] ::ed3k::KeyKind eventKey() const { return m_eventKey; }

    /// File bytes moved with a peer since the daemon started, per key (our node, anonymous node).
    struct PeerBytes {
        std::uint64_t up = 0;     ///< sent to it (finished turns; the running one is in the queue row)
        std::uint64_t down = 0;   ///< verified blocks from it
    };
    void addPeerBytes(::ed3k::KeyKind key, const ::ed3k::NodeId& node, std::uint64_t up, std::uint64_t down);
    [[nodiscard]] PeerBytes peerBytes(::ed3k::KeyKind key, const ::ed3k::NodeId& node) const;
    /// Verified blocks of @p root from a peer (the Transfers row's Completed; peerBytes: all files).
    void addPeerFileDown(::ed3k::KeyKind key, const ::ed3k::NodeId& node, const ::ed3k::Root& root, std::uint64_t down);
    [[nodiscard]] std::uint64_t peerFileDown(::ed3k::KeyKind key, const ::ed3k::NodeId& node, const ::ed3k::Root& root) const;
    /// Download speed from a peer in B/s: verified blocks over the last 10 s (blocks are 256 KiB, a 1 s count flickers).
    [[nodiscard]] std::uint64_t downRate(::ed3k::KeyKind key, const ::ed3k::NodeId& node) const;

signals:
    /// Running, port, contacts, address class changed.
    void statusChanged();
    /// stop(): the engine is still there, for what is to be saved from it.
    void aboutToStop();
    /// Each polled event, synchronously inside the pump. Set *handled when the slot
    /// answered an event that needs an answer (WantBlock ...); else the session answers
    /// it with a failure so the core does not wait.
    void eventPolled(const eMule::ed3k::PolledEvent& event, bool* handled);
    /// Every polled event with the node that had it (KeyKind::Anon: the anonymous node), before
    /// eventPolled. eventPolled gets the node key's events only: a slot that does not know the
    /// anonymous key never takes its events for the node key's (hops.md §1).
    void keyedEventPolled(const eMule::ed3k::PolledEvent& event, ::ed3k::KeyKind key, bool* handled);
    /// declined() changed and went to the engine: joins withdraw or publish again, search
    /// rows are judged again.
    void declinedChanged();
    /// Body bytes an HTTP source's request just received (live rate; its fetch ends with
    /// the whole body later).
    void httpSourceBytes(std::uint64_t source, std::uint64_t bytes);

private:
    void onReadyRead();
    void onTimer();
    void dispatch(::ed3k::Event& ev, ::ed3k::KeyKind key);
    /// Starts or stops the anonymous node as the prefs say (after applyLogLevel and on a change).
    void applyHide();
    /// RpcRequest to the configured endpoint; false: none for its class and operator.
    bool startRpc(const ::ed3k::event::RpcRequest& r);
    void applyLimits();
    /// CAP_ED2K in the Hello: set while eD2K is not switched off (Extended option).
    void applyEd2kCap();
    [[nodiscard]] static bool wantEd2kCap();
    /// SO_SNDBUF of the socket with the upload limit (SendBufferSizer); never shrinks
    void growSendBuffer();
    void applyUploadSlots();
    /// addIndexLink's links to the engine (at start)
    void applyIndexLinks();
    /// m_roomGateway to the engine (at start after loadState, and on a change)
    void applyRoomGateway();
    /// The accounts and the rooms held for them, with the rooms' posts.
    void saveGateway();
    /// @p link to the engine, which dials it when no other is dialled or held
    void dialIndexLink(const QString& link);
    /// @p link off the engine's list, its connection closed; the next one only with @p dialNext
    void dropIndexLink(const QString& link, bool dialNext);
    /// m_decline to the engine
    void applyDeclined();
    /// decline.txt read again: at start (@p force), on a change; watched from start to stop
    void loadDeclineFile(bool force);
    /// Time and size of decline.txt; -1: none.
    [[nodiscard]] std::pair<qint64, qint64> declineStamp() const;
    std::pair<qint64, qint64> m_declineStamp{-1, -1};   ///< when last read
    qint64 m_statsPruned = 0;   ///< m_peerBytes and m_peerFileDown, m_rateClock ms
    /// packmule's log level from the filter rules of emule.ed3k / emule.ed3k.kad (verbose
    /// when either lets debug lines through); set when it changed.
    void applyLogLevel();
    /// A line of packmule (event::Log) into emule.ed3k or emule.ed3k.kad.
    static void logEngineLine(const ::ed3k::event::Log& line);
    /// Default answer for an event nobody answered.
    void answerUnhandled(const ::ed3k::Event& ev);
    void loadState();
    void saveState(bool all);
    void saveSlot(::ed3k::State slot, const QString& file);
    /// stop(): the engine goes to a worker, which exports kadstore.dat (up to the store cap),
    /// frees it and writes the file; start() takes the bytes from memory, ~Ed3kSession waits.
    void saveKadStoreAndFree();
    void saveClock();   ///< clock.dat when its blob changed (timer + stop)
    void saveFriends();
    /// An exported state of the engine (filter, hops) into @p file; nothing when empty.
    void saveExport(const ::ed3k::Result<::ed3k::Buffer>& blob, const QString& file);
    /// The stable IPv6 source moved (IPv6SourcePin): local6 again.
    void followIPv6Pin();
    /// Host address changes under a wildcard socket (Wi-Fi to mobile): the engine tests again
    /// and catches up (ed3k_local_net_changed); with forceOpen the new public IPv4 is set.
    void followHostAddresses();
    /// setOpenProof()'s answer for the IPv4 endpoint to the engine (ed3k_set_proven_open).
    void followOpenProof();
    void writeDatagram(const char* data, qint64 len, const ::ed3k::Address& to);
    /// ED3K_ERR_DEAD: the engine is gone; ed3k off until the next start.
    void die(::ed3k::Error error);
    void armTimer();
    [[nodiscard]] QString filePath(const QString& name) const;

    std::unique_ptr<::ed3k::Engine> m_engine;
    std::unique_ptr<UdpSocketSet> m_ownSocket;   ///< null on a shared socket
    QPointer<UdpSocketSet> m_socket;             ///< own or shared
    std::unique_ptr<Ed3kHttp> m_http;
    std::unique_ptr<Ed3kLan> m_lan;
    Ed3kSettings m_settings;
    QList<QHostAddress> m_hostAddrs4;   ///< followHostAddresses(): last seen, per family
    QList<QHostAddress> m_hostAddrs6;
    bool m_hostAddrsSeen = false;
    /// kadstore.dat (up to the store cap) read on a worker while start() goes on; loadState takes it
    std::future<QByteArray> m_kadStoreRead;
    /// A stopped node's Kad store on its way to the disk
    struct KadStoreSave {
        std::mutex mutex;
        std::condition_variable changed;
        bool exported = false;   ///< bytes are in (empty: nothing held)
        QByteArray bytes;        ///< until written
    };
    std::shared_ptr<KadStoreSave> m_kadStoreSave;   ///< the last one
    std::future<void> m_kadStoreWritten;            ///< the last one and those before it
    QHostAddress m_open4;   ///< forceOpen: the public IPv4 set as local4; null: 0.0.0.0
    QHostAddress m_ipv6Source;   ///< advertised as local6 and sent from; null: the system's
    QTimer m_timer;
    QTimer m_badSaveTimer;
    QTimer m_roomsSaveTimer;   ///< rooms blob after posts (held history)
    QTimer m_publishSaveTimer;   ///< publish.dat every kPublishSaveEvery
    QTimer m_clockSaveTimer;   ///< clock.dat every kClockSaveEvery (a crash keeps the times)
    QByteArray m_clockSaved;   ///< clock blob last written
    QTimer m_pinTimer;   ///< looks at IPv6SourcePin (LocalIPv6 moves it on a rescan)
    Ed3kDriveReads m_reads;
    QElapsedTimer m_clock;
    QString m_dir;
    DeclineList m_decline;
    std::uint64_t m_declineDropped = 0;
    std::optional<DeclineList> m_declineFile;   ///< decline.txt as last read; nullopt: none
    DeclineList m_applied;   ///< declined(): m_decline, the URL lists, roots of listed MD4s
    std::unique_ptr<Ed3kDeclineUrls> m_declineUrls;
    DeclineRootsOf m_declineRootsOf;
    bool m_declineRefresh = false;   ///< refreshDeclined() queued
    QFileSystemWatcher m_declineWatch;   ///< decline.txt and m_dir (a file written anew)
    std::uint16_t m_port = 0;
    /// ED3K_EV_ENDPOINT per family, for status()
    QString m_endpoint4;
    QString m_endpoint6;
    /// ED3K_EV_RELAYS, for status(): "ip:port" and node ID hex per family
    QStringList m_relays4, m_relays6, m_relayIds4, m_relayIds6;
    /// ST_ED3K links of eD2K servers (addIndexLink), in arrival order
    QStringList m_indexLinks;
    QString m_userIndexLink;      ///< connectIndexLink, empty = none
    bool m_autoIndex = false;     ///< setAutoIndexNodes
    bool m_roomGateway = false;   ///< setRoomGateway
    std::uint32_t m_gwPuzzleBits = 0;   ///< its puzzle, 0 = none
    bool m_gwServing = false;     ///< the engine took it
    std::uint32_t m_gwServedBits = 0;   ///< the puzzle it took
    QTimer m_gatewaySaveTimer;    ///< saveGateway while serving
    bool m_pumping = false;
    bool m_pumpQueued = false;   ///< a pump after offered datagrams is on its way
    bool m_pumpAgain = false;
    bool m_badDirty = false;
    std::vector<std::function<void(::ed3k::Engine&, ::ed3k::Now)>> m_posted;
    std::uint64_t m_notOurs = 0;
    std::function<bool(const QHostAddress&)> m_peerFilter;
    std::function<bool(const QHostAddress&, quint16)> m_openProof;
    std::optional<::ed3k::Address> m_endpoint4Addr;   ///< m_endpoint4 as an address
    std::uint64_t m_filtered = 0;
    QStringList m_creditRpc;
    QStringList m_chaintubeRpc;
    ::ed3k::Limits m_limits{};
    bool m_lanUnlimited = true;   ///< last told to the engine (thePrefs.ed3kLanUnlimited)
    int m_maxConns = 0;           ///< last told to the engine (thePrefs.ed3kMaxConnections)
    bool m_ed2kCap = false;   ///< CAP_ED2K last told to the engine
    eMule::SendBufferSizer m_sendBufSizer;
    std::uint32_t m_uploadSlots = 0;
    std::uint32_t m_powerShareSlots = 75;
    int m_logLevel = -1;   ///< ed3k::LogLevel set on this engine; -1 = none yet
    Ed3kTraffic m_trafficBase;   ///< of the engines before this one
    std::unique_ptr<Ed3kHide> m_hide;
    ::ed3k::KeyKind m_eventKey = ::ed3k::KeyKind::Node;
    struct PeerBytesEntry {
        PeerBytes bytes;
        qint64 lastSeen = 0;
    };
    struct PeerFileDownEntry {
        std::uint64_t down = 0;
        qint64 lastSeen = 0;
    };
    std::map<std::pair<::ed3k::KeyKind, ::ed3k::NodeId>, PeerBytesEntry> m_peerBytes;
    std::map<std::tuple<::ed3k::KeyKind, ::ed3k::NodeId, ::ed3k::Root>, PeerFileDownEntry> m_peerFileDown;
    /// downRate(): recent blocks per peer, and when its burst began
    struct RecentDown {
        std::deque<std::pair<qint64, std::uint64_t>> blocks;   ///< ms since start, bytes
        qint64 since = 0;
    };
    std::map<std::pair<::ed3k::KeyKind, ::ed3k::NodeId>, RecentDown> m_recentDown;
    QElapsedTimer m_rateClock;
    qint64 m_recentPruned = 0;
};

} // namespace eMule::ed3k
