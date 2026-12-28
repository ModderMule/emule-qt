/// @file Ed3kSession.cpp
/// @brief The ed3k node (packmule) in the daemon — implementation.

#include "Ed3kSession.h"

#include "Ed3kDecline.h"
#include "Ed3kHttp.h"
#include "Ed3kPlumbing.h"
#include "Ed3kStore.h"

#include "app/AppConfig.h"
#include "net/Address.h"
#include "net/BindAddress.h"
#include "net/IPv6SourcePin.h"
#include "net/ProxySettings.h"
#include "net/SendBufferSizer.h"
#include "prefs/Preferences.h"
#include "utils/DebugUtils.h"
#include "utils/Log.h"
#include "utils/ArgStr.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QNetworkDatagram>
#include <QUdpSocket>

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <thread>
#include <utility>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

namespace {

// BAD blob at most once a minute (ffi.md "State slots", guide §5.4)
constexpr std::chrono::seconds kBadSaveEvery{60};
// rooms blob holds the room history (≤ 1,000 posts each): saved at most every 5 min on posts
constexpr std::chrono::minutes kRoomsSaveEvery{5};
// clock blob (ANON expires, live starts, hold nonce): a crash loses at most this; only written on change
constexpr std::chrono::minutes kClockSaveEvery{2};
// publish times of the own records: a crash stores at most this much again
constexpr std::chrono::minutes kPublishSaveEvery{10};
/// A room gateway's accounts and rooms, as packmule-node.
constexpr std::chrono::minutes kGatewaySaveEvery{10};
constexpr qint64 kRateWindowMs = 10000;   // downRate() history
// downRate() over the newest 4 s once they hold 4 blocks (256 KiB): a new peer shows within 5 s
constexpr qint64 kRateFastMs = 4000;
constexpr std::uint64_t kRateFastBytes = 4 * 256 * 1024;

const QString kBadFile = QStringLiteral("bad.dat");
const QString kKadFile = QStringLiteral("kad.dat");
const QString kKadStoreFile = QStringLiteral("kadstore.dat");   // records held for others (§10.3 "Restart")
const QString kSetsFile = QStringLiteral("sets.dat");
const QString kFriendFile = QStringLiteral("friend.dat");
const QString kFilterFile = QStringLiteral("filter.dat");
const QString kHopsFile = QStringLiteral("hops.dat");
const QString kAliasBanFile = QStringLiteral("aliasban.dat");   ///< publishers of false ALIAS claims
const QString kRoomsFile = QStringLiteral("rooms.dat");   // secret (generation keys): owner-only
const QString kGatewayFile = QStringLiteral("gateway.dat");   // secret (room keys k, delegations): owner-only
const QString kNamesFile = QStringLiteral("names.dat");
const QString kPaidFile = QStringLiteral("paid.dat");
// upload slots held at shutdown, offered again after a quick restart (packmule resume.rs)
const QString kSlotsFile = QStringLiteral("upload-slots.dat");
// last times signed under hidden keys (hops.md §1 Clock), before hiding starts
const QString kClockFile = QStringLiteral("clock.dat");
// when the own Kad records are stored again (packmule kad/publish_state.rs)
const QString kPublishFile = QStringLiteral("publish.dat");

// toAddress / toQHostAddress: moved to Ed3kPlumbing (shared with Ed3kLan)

QString hex(std::span<const std::uint8_t> bytes)
{
    return QString::fromLatin1(
        QByteArray(reinterpret_cast<const char*>(bytes.data()), qsizetype(bytes.size())).toHex());
}

/// "ip:port", IPv6 in brackets
QString endpointText(const ffi::Address& a)
{
    const QHostAddress ip = toQHostAddress(a);
    return a.isV4() ? QStringLiteral("%1:%2").arg(ip.toString()).arg(a.port)
                    : QStringLiteral("[%1]:%2").arg(ip.toString()).arg(a.port);
}

QString errorName(ffi::Error e)
{
    return QString::number(static_cast<int>(e));
}

std::span<const std::byte> spanOf(const QByteArray& b)
{
    return {reinterpret_cast<const std::byte*>(b.constData()), std::size_t(b.size())};
}

} // namespace

Ed3kSession::Ed3kSession(QObject* parent)
    : QObject(parent)
    , m_hide(std::make_unique<Ed3kHide>(*this))
{
    m_timer.setSingleShot(true);
    m_timer.setTimerType(Qt::PreciseTimer);
    connect(&m_timer, &QTimer::timeout, this, &Ed3kSession::onTimer);
    // the anonymous node's queue policy runs from its start (hops.md §1)
    connect(m_hide.get(), &Ed3kHide::started, this, &Ed3kSession::applyUploadSlots);
    // the engine's timer may sleep a minute when idle; the pin is looked at more often
    m_pinTimer.setInterval(5000);
    connect(&m_pinTimer, &QTimer::timeout, this, [this] {
        followIPv6Pin();
        followHostAddresses();
        followOpenProof();
        pump();
    });
    m_badSaveTimer.setSingleShot(true);
    connect(&m_badSaveTimer, &QTimer::timeout, this, [this] {
        if (m_engine && m_badDirty) {
            m_badDirty = false;
            saveSlot(ffi::State::BadBlocks, kBadFile);
        }
    });
    m_roomsSaveTimer.setSingleShot(true);
    connect(&m_roomsSaveTimer, &QTimer::timeout, this, [this] {
        if (m_engine)
            saveSlot(ffi::State::Rooms, kRoomsFile);
    });
    m_clockSaveTimer.setInterval(kClockSaveEvery);
    connect(&m_clockSaveTimer, &QTimer::timeout, this, [this] {
        if (m_engine)
            saveClock();
    });
    m_publishSaveTimer.setInterval(kPublishSaveEvery);
    connect(&m_publishSaveTimer, &QTimer::timeout, this, [this] {
        if (m_engine)
            saveSlot(ffi::State::Publish, kPublishFile);
    });
    m_gatewaySaveTimer.setInterval(kGatewaySaveEvery);
    connect(&m_gatewaySaveTimer, &QTimer::timeout, this, &Ed3kSession::saveGateway);
    // declined-records.md §2 "Shared lists": a fetched list goes to the engine at once
    m_declineUrls = std::make_unique<Ed3kDeclineUrls>();
    connect(m_declineUrls.get(), &Ed3kDeclineUrls::listsChanged, this, &Ed3kSession::applyDeclined);
}

Ed3kSession::~Ed3kSession()
{
    stop();
    if (m_kadStoreWritten.valid())
        m_kadStoreWritten.wait();   // before the process ends
}

bool Ed3kSession::start(const Ed3kSettings& settings)
{
    if (m_engine)
        return true;
    m_clock.start();
    m_dir = eMule::ed3k::stateDir(settings.configDir);
    // the records held for others may be 100+ MiB: read beside the key, socket and engine setup
    m_kadStoreRead = std::async(std::launch::async, [path = filePath(kKadStoreFile), save = m_kadStoreSave] {
        if (save) {   // a restart: the last node's export, not the disk
            std::unique_lock lock(save->mutex);
            save->changed.wait(lock, [&] { return save->exported; });
            if (!save->bytes.isEmpty())
                return save->bytes;
        }
        return readBlob(path);
    });

    QString error;
    std::optional<Seed> seed = loadOrCreateKey(m_dir, &error);
    if (!seed) {
        logEd3kError(QStringLiteral("ed3k: key file: %1").arg(error));
        return false;
    }

    // the socket first: the engine is told its port. A shared one is bound and pinned by its
    // owner (eD2K UDP on the same port, §14.1)
    std::unique_ptr<UdpSocketSet> socket;
    std::uint16_t port = settings.udpPort;
    if (!settings.sharedSocket) {
        socket = std::make_unique<UdpSocketSet>(QStringLiteral("ed3k UDP"));
        // the bindAddress pref: a selected interface pins each socket (no default route
        // around it); a whole one binds each of its addresses (#190)
        const QHostAddress& bind = settings.bindAddress;
        const bool wildcard = bind == QHostAddress::Any || bind == QHostAddress::AnyIPv4 || bind == QHostAddress::AnyIPv6;
        const bool bound = wildcard && BindAddress::current().wholeInterface() ? socket->bind(settings.udpPort)
                                                                               : socket->bindTo({bind}, settings.udpPort);
        if (!bound) {
            logEd3kError(QStringLiteral("ed3k: cannot bind UDP port %1: %2").arg(settings.udpPort).arg(socket->errorString()));
            wipe(*seed);
            return false;
        }
        socket->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 2 * 1024 * 1024);
        port = socket->localPort();
    } else if (port == 0) {
        logEd3kError(QStringLiteral("ed3k: a shared socket needs its port"));
        wipe(*seed);
        return false;
    }

    ffi::Config cfg;
    cfg.seed = *seed;
    wipe(*seed);
    cfg.network = settings.network.toStdString();
    cfg.agent = QStringLiteral("eMuleQt %1").arg(kAppVersion).toStdString();
    // was: ToDo: nick from thePrefs (Hello.nick), once the GUI shows ed3k peers (done:
    // settings.nick, the daemon's thePrefs.nick())
    cfg.nick = settings.nick.toStdString();
    // the socket of each family; [::] / 0.0.0.0 for a wildcard bind
    const QHostAddress& bind = settings.bindAddress;
    // forceOpen on a wildcard: the public interface address, else no IPv4 endpoint (and no
    // own entry in an exported node list) until 3 sites reported one
    const QHostAddress open4 = settings.forceOpen ? publicIPv4() : QHostAddress();
    const ffi::Address any4 = open4.isNull() ? ffi::Address::v4(0, 0, 0, 0, port) : toAddress(open4, port);
    m_open4 = open4;
    if (bind == QHostAddress::Any) {
        // cfg.local4 = ffi::Address::v4(0, 0, 0, 0, port);
        cfg.local4 = any4;
        // was: ToDo: the stable IPv6 source address (IPv6SourcePin) instead of [::], socket-modes.md
        // §8.3 (done: advertised and sent from, followIPv6Pin; [::] while none applies)
        // cfg.local6 = ffi::Address{{}, port};
        m_ipv6Source = advertisedIPv6(bind, ipv6Pin());
        cfg.local6 = m_ipv6Source.isNull() ? ffi::Address{{}, port} : toAddress(m_ipv6Source, port);
    } else if (bind == QHostAddress::AnyIPv4) {
        // cfg.local4 = ffi::Address::v4(0, 0, 0, 0, port);
        cfg.local4 = any4;
    } else if (bind == QHostAddress::AnyIPv6) {
        m_ipv6Source = advertisedIPv6(bind, ipv6Pin());
        cfg.local6 = m_ipv6Source.isNull() ? ffi::Address{{}, port} : toAddress(m_ipv6Source, port);
    } else if (bind.protocol() == QAbstractSocket::IPv4Protocol) {
        cfg.local4 = toAddress(bind, port);
    } else {
        cfg.local6 = toAddress(bind, port);
    }
    cfg.forceOpen4 = settings.forceOpen;
    cfg.forceOpen6 = settings.forceOpen;
    cfg.index = settings.indexNode;
    // a named network is a test or rig of a few nodes: connected after 1 s, not 45 s
    cfg.smallNetS = settings.smallNetS ? settings.smallNetS : (settings.network.isEmpty() ? 0u : 1u);
    cfg.idleS = settings.idleS;
    cfg.storeMiB = settings.storeMiB;
    cfg.farEvict = settings.farEvict;
    cfg.linkFilesMax = settings.linkFilesMax;
    cfg.queueMax = settings.queueMax;
    // and stores need 1 contact, not 10
    cfg.storeMinContacts = settings.storeMinContacts ? settings.storeMinContacts : (settings.network.isEmpty() ? 0u : 1u);
    // was: ToDo: one pref per optional extension (cfg.extOff), socket-modes.md "extensions"
    // (done: pref ed3k.extOff → settings.extOff)
    cfg.extOff = settings.extOff;

    auto engine = ffi::Engine::create(cfg, now());
    cfg.seed.fill(0);
    wipe(std::span<std::uint8_t>{cfg.seed});
    if (!engine) {
        logEd3kError(QStringLiteral("ed3k: engine not created (error %1)").arg(errorName(engine.error())));
        return false;
    }
    m_engine = std::make_unique<ffi::Engine>(std::move(*engine));
    m_ownSocket = std::move(socket);
    m_socket = m_ownSocket ? m_ownSocket.get() : settings.sharedSocket.data();
    m_sendBufSizer = {};   // a new socket
    m_port = port;
    m_settings = settings;

    m_http = std::make_unique<Ed3kHttp>(
        Ed3kHttp::Answers{
            [this](std::uint64_t id, const ffi::Address& addr) {
                if (!m_engine)
                    return false;
                const auto ok = m_engine->httpResolved(now(), id, addr);
                pump();
                // Denied (or Stale): the request is over, no other address
                return ok.has_value();
            },
            [this](std::uint64_t id) {
                if (m_engine)
                    (void)m_engine->httpUnreachable(now(), id);
                pump();
            },
            [this](std::uint64_t id, std::uint16_t status, const QByteArray& headers, const QByteArray& body) {
                if (m_engine)
                    (void)m_engine->httpAnswer(now(), id, status,
                                               std::string_view(headers.constData(), std::size_t(headers.size())),
                                               spanOf(body));
                pump();
            },
            [this](std::uint64_t id) {
                if (m_engine)
                    (void)m_engine->httpFailed(now(), id);
                pump();
            },
            [this](std::uint64_t id, const QByteArray& body) {
                if (m_engine)
                    (void)m_engine->rpcAnswer(now(), id, spanOf(body));
                pump();
            },
            [this](std::uint64_t id) {
                if (m_engine)
                    (void)m_engine->rpcFailed(now(), id);
                pump();
            },
            [this](std::uint64_t id, std::uint64_t bytes) {
                if (!m_engine)
                    return;
                if (const auto source = m_engine->httpIoSource(id))
                    emit httpSourceBytes(*source, bytes);
            }},
        QStringLiteral("eMuleQt/%1").arg(kAppVersion));
    m_http->setProxy(toNetworkProxy(thePrefs.proxySettings()));
    // ed3k_rpc_endpoints is for ed3k_open engines only: the URL is picked here (startRpc)
    m_creditRpc = settings.creditRpc;
    m_chaintubeRpc = settings.chaintubeRpc;

    // was: ToDo: LAN discovery sockets of mode A (socket-modes.md "Implementer note (LAN
    // discovery)"); until then LAN is off, which ends its first round (bootstrap.md §1)
    // (done: Ed3kLan, pref ed3k.lan; off ends the first round at once as before)
    if (settings.lan && (extensions() & ED3K_EXT_LAN) != 0) {
        m_lan = std::make_unique<Ed3kLan>(*this, port, settings.lanHooks);
        if (!m_lan->start())
            m_lan.reset();
    }
    if (!m_lan)
        (void)m_engine->lanEnable(now(), false);
    // the state of the last run, before the first datagram
    loadState();
    applyRoomGateway();
    // was: ToDo: node list sources (bootstrap.md §3: bootstrapConfigure, the last
    // BootstrapStarted) and a pref for them (done: Ed3kBootstrap, pref ed3k.nodeLists)
    // was: ToDo: upload/download limits through BandwidthCoordinator (setLimits or grants,
    // noteBytesSentOutsideTheLoop), socket-modes.md "Mode A in eMuleQt" (done: setLimits()
    // from BandwidthCoordinator, which also reports traffic() to the throttler)
    applyLimits();
    applyEd2kCap();
    // was: ToDo: an upload queue and slots for ed3k (done: the engine's policy, eMule's score;
    // its slot count from BandwidthCoordinator, counted with eD2K's)
    applyUploadSlots();
    applyIndexLinks();
    // the URL lists' caches first: one apply with decline.txt
    m_declineUrls->setDir(m_dir);
    loadDeclineFile(true);
    m_declineUrls->start();
    m_logLevel = -1;
    applyLogLevel();
    // hiding (hops.md §1): after hops.dat (loadState), live from the prefs
    m_hide->attach();
    applyHide();

    if (m_ownSocket)
        connect(m_ownSocket.get(), &UdpSocketSet::readyRead, this, &Ed3kSession::onReadyRead);
    // the pin (v6) and host address moves (both families) under a wildcard; the open port
    // proof with any bind
    if (settings.sharedSocket || settings.bindAddress == QHostAddress::Any || settings.bindAddress == QHostAddress::AnyIPv4
        || settings.bindAddress == QHostAddress::AnyIPv6)
        m_pinTimer.start();
    m_clockSaved.clear();   // another profile dir may be in use
    m_clockSaveTimer.start();
    m_publishSaveTimer.start();
    pump();
    if (!m_engine)
        return false;

    logEd3k(QStringLiteral("ed3k node %1 started on UDP port %2%3").arg(nodeIdHex()).arg(m_port)
                .arg(m_ownSocket ? QString() : QStringLiteral(" (shared with eD2K)")));
    emit statusChanged();
    // datagrams that came before the connect
    if (m_ownSocket && m_ownSocket->hasPendingDatagrams())
        onReadyRead();
    return m_engine != nullptr;
}

void Ed3kSession::stop()
{
    if (!m_engine)
        return;
    m_timer.stop();
    m_badSaveTimer.stop();
    m_roomsSaveTimer.stop();
    m_clockSaveTimer.stop();
    m_publishSaveTimer.stop();
    m_gatewaySaveTimer.stop();
    m_pinTimer.stop();
    m_hostAddrsSeen = false;
    m_declineUrls->stop();
    m_declineWatch.disconnect(this);
    if (const QStringList watched = m_declineWatch.files() + m_declineWatch.directories(); !watched.isEmpty())
        m_declineWatch.removePaths(watched);
    saveState(true);
    emit aboutToStop();
    m_lan.reset();
    if (m_http)
        m_http->clear();
    m_http.reset();
    m_posted.clear();
    // the counters of this engine stay in traffic()
    const Ed3kTraffic t = traffic();
    m_trafficBase = t;
    if (m_ownSocket) {
        m_ownSocket->disconnect(this);
        m_ownSocket->close();
    }
    m_ownSocket.reset();
    m_socket.clear();
    saveKadStoreAndFree();   // was: m_engine.reset(), the store exported and written here
    m_gwServing = false;
    m_port = 0;
    m_endpoint4.clear();
    m_endpoint4Addr.reset();
    m_endpoint6.clear();
    for (QStringList* l : {&m_relays4, &m_relays6, &m_relayIds4, &m_relayIds6})
        l->clear();
    m_hide->detach();
    // on disk once stopped: else the writer's exit flush recreates a state dir removed
    // meanwhile (tst_Ed3kShared temp dirs left behind)
    flushBlobWritesOnStop(m_dir);
    logEd3k(QStringLiteral("ed3k node stopped"));
    emit statusChanged();
}

std::uint16_t Ed3kSession::udpPort() const
{
    return m_engine ? m_port : 0;
}

QList<QHostAddress> Ed3kSession::boundAddresses() const
{
    return m_engine && m_socket ? m_socket->boundAddresses() : QList<QHostAddress>();
}

std::optional<ffi::NodeId> Ed3kSession::nodeId() const
{
    if (!m_engine)
        return std::nullopt;
    auto id = m_engine->nodeId();
    if (!id)
        return std::nullopt;
    return *id;
}

QByteArray Ed3kSession::portTestProbe(std::uint64_t nonce)
{
    if (!m_engine)
        return {};
    auto datagram = m_engine->portTestProbe(now(), nonce);
    if (!datagram) {
        logEd3kWarning(QStringLiteral("ed3k: port test probe not made (error %1)").arg(errorName(datagram.error())));
        return {};
    }
    const auto bytes = datagram->bytes();
    return {reinterpret_cast<const char*>(bytes.data()), qsizetype(bytes.size())};
}

int Ed3kSession::portTestSeen(std::uint64_t nonce)
{
    if (!m_engine)
        return 0;
    const auto seen = m_engine->portTestSeen(nonce);
    return seen ? int(*seen) : 0;
}

bool Ed3kSession::recheckReach()
{
    if (!m_engine)
        return false;
    if (auto ok = m_engine->recheckReach(now()); !ok) {
        logEd3kWarning(QStringLiteral("ed3k: firewall recheck not started (error %1)").arg(errorName(ok.error())));
        return false;
    }
    logEd3k(QStringLiteral("ed3k: firewall recheck, testing reachability again"));
    return true;
}

QString Ed3kSession::nodeIdHex() const
{
    const auto id = nodeId();
    return id ? hex(id->bytes) : QString();
}

std::set<ffi::Key32> Ed3kSession::bannedPublishers() const
{
    std::set<ffi::Key32> out;
    ffi::Buffer keys;
    if (!m_engine || ed3k_alias_banned(m_engine->raw(), keys.raw()) != ED3K_OK)
        return out;
    const auto bytes = keys.bytes();
    ffi::Key32 key{};
    for (std::size_t at = 0; at + key.size() <= bytes.size(); at += key.size()) {
        std::ranges::copy(bytes.subspan(at, key.size()), std::as_writable_bytes(std::span{key}).begin());
        out.insert(key);
    }
    return out;
}

std::uint64_t Ed3kSession::contactCount() const
{
    if (!m_engine)
        return 0;
    const auto s = m_engine->stats(now());
    return s ? s->contacts : 0;
}

Ed3kStatus Ed3kSession::status() const
{
    Ed3kStatus st;
    if (!m_engine)
        return st;
    st.running = true;
    st.udpPort = m_port;
    st.nodeId = nodeIdHex();
    if (const auto s = m_engine->stats(now())) {
        st.stats = *s;
        st.contacts = s->contacts;
        st.class4 = s->class4;
        st.class6 = s->class6;
        st.router = s->router != 0;
        st.kadOffline = s->kad_offline;
        st.natChecking = s->nat_checking;
        st.natUntested = s->nat_untested;
        st.kadConnected = s->kad_connected != 0;
    }
    st.hide = m_hide->status();
    st.endpoint4 = m_endpoint4;
    st.endpoint6 = m_endpoint6;
    st.relays4 = m_relays4;
    st.relays6 = m_relays6;
    st.relayIds4 = m_relayIds4;
    st.relayIds6 = m_relayIds6;
    if (const auto leaves = m_engine->relaysServed())
        for (const auto& l : *leaves)
            st.leavesServed.push_back({endpointText(ffi::Address::from(l.addr)), hex(l.id), l.hop != 0});
    if (const auto links = m_engine->indexLinks(now()))
        for (const auto& l : *links) {
            const auto text = [](const std::uint8_t (&b)[64]) {
                const auto n = std::find(std::begin(b), std::end(b), std::uint8_t{0}) - std::begin(b);
                return QString::fromUtf8(reinterpret_cast<const char*>(b), qsizetype(n));
            };
            st.indexLinks.push_back({endpointText(ffi::Address::from(l.node.addr)), hex(l.node.id), l.state,
                                     l.current != 0, l.tries, l.up_s, l.rtt_ms, text(l.agent), text(l.nick)});
        }
    if (const auto u = m_engine->kadUsers()) {
        st.usersByTable = u->by_table;
        st.usersByLookups = u->by_lookups;
        st.leafPct = u->leaf_pct;
        st.filesPerUser = u->files_per_user;
    }
    return st;
}

Ed3kBuddies Ed3kSession::buddies() const
{
    Ed3kBuddies b;
    if (!m_engine)
        return b;
    if (const auto leaves = m_engine->relaysServed())
        for (const auto& l : *leaves) {
            const auto addr = ffi::Address::from(l.addr);
            b.served.insert(hex(l.id), endpointText(addr));
            // one connection per family at most: two = both
            b.servedOver.insert(hex(l.id), l.conns > 1      ? quint8(Ed3kBuddies::kV4 | Ed3kBuddies::kV6)
                                           : addr.port == 0 ? quint8(0)
                                           : addr.isV4()    ? Ed3kBuddies::kV4
                                                            : Ed3kBuddies::kV6);
        }
    const auto add = [&b](const QStringList& ids, const QStringList& addrs) {
        for (qsizetype i = 0; i < ids.size(); ++i)
            b.ours.insert(ids.at(i), addrs.value(i));
    };
    add(m_relayIds6, m_relays6);
    add(m_relayIds4, m_relays4);
    return b;
}

Ed3kTraffic Ed3kSession::traffic() const
{
    Ed3kTraffic t = m_trafficBase;
    if (!m_engine)
        return t;
    if (const auto s = m_engine->stats(now())) {
        t.sent += s->wire_sent;
        t.recv += s->wire_recv;
        t.sentFile += s->sent_file;
        t.recvFile += s->recv_file;
    }
    return t;
}

void Ed3kSession::setStallTimeout(std::uint64_t secs)
{
    if (!m_engine)
        return;
    if (auto ok = m_engine->setStallTimeout(now(), secs); !ok)
        logEd3kWarning(QStringLiteral("ed3k: stall timeout not set (error %1)").arg(errorName(ok.error())));
    pump();
}

void Ed3kSession::setLimits(std::uint64_t upBytesPerSec, std::uint64_t downBytesPerSec)
{
    // the coordinator's tick also carries a changed LAN switch
    // the coordinator's tick also carries a changed eD2K switch (CAP_ED2K)
    if (m_engine && m_ed2kCap != wantEd2kCap()) {
        applyEd2kCap();
        pump();
    }
    // ... and a changed connection limit
    if (m_limits.up == upBytesPerSec && m_limits.down == downBytesPerSec && m_lanUnlimited == thePrefs.ed3kLanUnlimited()
        && m_maxConns == thePrefs.ed3kMaxConnections())
        return;
    m_limits = {upBytesPerSec, downBytesPerSec};
    applyLimits();
    pump();
}

bool Ed3kSession::addIndexLink(const QString& link)
{
    const QString trimmed = link.trimmed();
    const QByteArray text = trimmed.toUtf8();
    if (!ffi::parseNodeLink(std::string_view(text.constData(), std::size_t(text.size())))) {
        logEd3kDebug(QStringLiteral("ed3k: index node link of a server not usable: %1").arg(trimmed));
        return false;
    }
    if (m_indexLinks.contains(trimmed))
        return true;
    m_indexLinks.append(trimmed);
    logEd3k(QStringLiteral("ed3k: index node named by an eD2K server: %1%2")
                .arg(trimmed, m_autoIndex ? QString() : QStringLiteral(" (auto connect off)")));
    if (m_engine && m_autoIndex) {
        applyIndexLinks();
        pump();
    }
    return true;
}

bool Ed3kSession::removeIndexLink(const QString& link)
{
    const QString trimmed = link.trimmed();
    const QByteArray text = trimmed.toUtf8();
    if (!ffi::parseNodeLink(std::string_view(text.constData(), std::size_t(text.size()))))
        return false;
    const bool byUser = m_userIndexLink == trimmed;
    if (byUser)
        m_userIndexLink.clear();
    if (m_indexLinks.removeAll(trimmed) > 0 || byUser)
        logEd3k(QStringLiteral("ed3k: index node of a disconnected eD2K server dropped: %1").arg(trimmed));
    if (!m_engine)
        return true;
    dropIndexLink(trimmed, m_autoIndex);   // the next of the list only with auto connect
    pump();
    emit statusChanged();
    return true;
}

bool Ed3kSession::connectIndexLink(const QString& link)
{
    if (!m_engine)
        return false;
    const QString trimmed = link.trimmed();
    const QByteArray text = trimmed.toUtf8();
    const auto parsed = ffi::parseNodeLink(std::string_view(text.constData(), std::size_t(text.size())));
    if (!parsed || parsed->endpoints.empty())
        return false;
    // one index node at a time (§11), as with a new eD2K server
    for (const QString& old : QStringList(m_indexLinks) << m_userIndexLink)
        if (!old.isEmpty() && old != trimmed)
            dropIndexLink(old, false);
    if (const auto links = m_engine->indexLinks(now()))   // one of an opened node link
        for (const auto& l : *links)
            if (l.current != 0 && !std::ranges::equal(l.node.id, parsed->id.bytes))
                (void)m_engine->removeIndexNode(now(), ffi::NodeId{std::to_array(l.node.id)}, false);
    m_indexLinks.clear();
    m_userIndexLink = trimmed;
    logEd3k(QStringLiteral("ed3k: connecting to the index node of an eD2K server: %1").arg(trimmed));
    dialIndexLink(trimmed);
    pump();
    emit statusChanged();
    return true;
}

void Ed3kSession::setAutoIndexNodes(bool on)
{
    if (m_autoIndex == on)
        return;
    m_autoIndex = on;
    if (on && m_engine) {
        applyIndexLinks();
        pump();
    }
}

void Ed3kSession::setRoomGateway(bool on, std::uint32_t puzzleBits)
{
    if (m_roomGateway == on && m_gwPuzzleBits == puzzleBits)
        return;
    m_roomGateway = on;
    m_gwPuzzleBits = puzzleBits;
    if (!m_engine)
        return;
    applyRoomGateway();
    pump();
}

void Ed3kSession::setUploadSlots(std::uint32_t count)
{
    if (m_uploadSlots == count)
        return;
    m_uploadSlots = count;
    applyUploadSlots();
    pump();
}

void Ed3kSession::setPowerShareSlots(std::uint32_t percent)
{
    if (m_powerShareSlots == percent)
        return;
    m_powerShareSlots = percent;
    applyUploadSlots();
}

std::uint64_t Ed3kSession::extensions() const
{
    if (!m_engine)
        return 0;
    const auto bits = m_engine->extensions();
    return bits ? *bits : 0;
}

std::optional<ffi::QueueStats> Ed3kSession::uploadQueueStats()
{
    if (!m_engine)
        return std::nullopt;
    auto s = m_engine->queueStats();
    if (!s)
        return std::nullopt;
    // hops.md §1: the anonymous node's queue too; both take slots from the one upload limit
    if (m_hide->hiding())
        if (auto a = m_engine->queueStats(ffi::KeyKind::Anon)) {
            s->slotCount = std::max(s->slotCount, a->slotCount);
            s->holders += a->holders;
            s->waiting += a->waiting;
        }
    return *s;
}

void Ed3kSession::setRpcEndpoints(ffi::RpcClass cls, const QStringList& urls)
{
    (cls == ffi::RpcClass::Credit ? m_creditRpc : m_chaintubeRpc) = urls;
}

ffi::Now Ed3kSession::now() const
{
    // +1: mono 0 never reaches the core
    const auto mono = m_clock.isValid() ? std::uint64_t(m_clock.nsecsElapsed() / 1000) : 0;
    return ffi::Now{mono + 1, std::uint64_t(QDateTime::currentSecsSinceEpoch())};
}

void Ed3kSession::post(std::function<void(ffi::Engine&, ffi::Now)> cmd)
{
    if (!m_engine || !cmd)
        return;
    if (m_pumping) {
        m_posted.push_back(std::move(cmd));
        m_pumpAgain = true;
        return;
    }
    cmd(*m_engine, now());
    pump();
}

void Ed3kSession::savePaidState()
{
    if (m_engine)
        saveSlot(ffi::State::Paid, kPaidFile);
}

void Ed3kSession::pump()
{
    if (!m_engine)
        return;
    if (m_pumping) {
        m_pumpAgain = true;   // a slot called a command: loop once more
        return;
    }
    m_pumping = true;
    std::array<std::byte, 1500> buf{};
    do {
        m_pumpAgain = false;
        for (bool busy = true; busy && m_engine;) {
            busy = false;
            for (;;) {
                auto d = m_engine->datagramOut(now(), buf);
                if (!d) {
                    die(d.error());
                    break;
                }
                if (!*d)
                    break;
                busy = true;
                const auto& dg = **d;
                // at once and in this order: control before data (socket-modes.md "Priority")
                writeDatagram(reinterpret_cast<const char*>(buf.data()), qint64(dg.len), dg.to);
            }
            while (m_engine) {
                // was: auto ev = m_engine->pollEvent(); (drops which node had it)
                auto ev = m_engine->pollKeyedEvent();
                if (!ev) {
                    die(ev.error());
                    break;
                }
                if (!*ev)
                    break;
                busy = true;
                dispatch((*ev)->event, (*ev)->key);
            }
            while (m_engine && !m_posted.empty()) {
                auto cmds = std::move(m_posted);
                m_posted.clear();
                for (auto& cmd : cmds)
                    if (m_engine)
                        cmd(*m_engine, now());
                busy = true;
            }
        }
    } while (m_pumpAgain && m_engine);
    m_pumping = false;
    // LAN discovery's datagrams of whatever ran (Ed3kLan::datagramIn pumps again)
    if (m_lan && m_engine)
        m_lan->drain();
    armTimer();
}

namespace {

/// Down to 7/8 of @p cap, the ones seen longest ago first: one pass for many adds, not per add.
template <class Map>
void evictOldest(Map& map, std::size_t cap)
{
    if (map.size() <= cap)
        return;
    std::vector<qint64> seen;
    seen.reserve(map.size());
    for (const auto& [key, v] : map)
        seen.push_back(v.lastSeen);
    std::size_t drop = map.size() - (cap - cap / 8);
    const auto nth = seen.begin() + std::ptrdiff_t(drop - 1);
    std::ranges::nth_element(seen, nth);
    const qint64 last = *nth;
    // the older ones first, then of the same ms only as many as are left
    drop -= std::erase_if(map, [last](const auto& kv) { return kv.second.lastSeen < last; });
    std::erase_if(map, [last, &drop](const auto& kv) { return drop > 0 && kv.second.lastSeen == last && drop-- > 0; });
}

} // namespace

void Ed3kSession::addPeerBytes(::ed3k::KeyKind key, const ::ed3k::NodeId& node, std::uint64_t up, std::uint64_t down)
{
    constexpr std::size_t kMaxPeerBytesEntries = 4096;
    constexpr qint64 kPeerStatsStaleMs = 60LL * 60 * 1000;

    if (!m_rateClock.isValid())
        m_rateClock.start();
    const qint64 now = m_rateClock.elapsed();

    PeerBytesEntry& entry = m_peerBytes[{key, node}];
    entry.bytes.up += up;
    entry.bytes.down += down;
    entry.lastSeen = now;

    if (m_peerBytes.size() > kMaxPeerBytesEntries) {
        std::erase_if(m_peerBytes, [&](const auto& kv) {
            return now - kv.second.lastSeen > kPeerStatsStaleMs;
        });
        evictOldest(m_peerBytes, kMaxPeerBytesEntries);
    }

    if (down == 0)
        return;
    // drop peers gone quiet, at most once a second
    if (now - m_recentPruned >= 1000) {
        m_recentPruned = now;
        std::erase_if(m_recentDown, [&](const auto& kv) {
            return kv.second.blocks.empty() || now - kv.second.blocks.back().first > kRateWindowMs;
        });
    }
    // an hour's staleness: once a minute is enough
    if (now - m_statsPruned >= 60'000) {
        m_statsPruned = now;
        std::erase_if(m_peerBytes, [&](const auto& kv) {
            return now - kv.second.lastSeen > kPeerStatsStaleMs;
        });
        std::erase_if(m_peerFileDown, [&](const auto& kv) {
            return now - kv.second.lastSeen > kPeerStatsStaleMs;
        });
    }
    RecentDown& r = m_recentDown[{key, node}];
    while (!r.blocks.empty() && now - r.blocks.front().first > kRateWindowMs)
        r.blocks.pop_front();
    if (r.blocks.empty())
        r.since = now;
    r.blocks.emplace_back(now, down);
}

std::uint64_t Ed3kSession::downRate(::ed3k::KeyKind key, const ::ed3k::NodeId& node) const
{
    const auto it = m_recentDown.find({key, node});
    if (it == m_recentDown.end() || !m_rateClock.isValid())
        return 0;
    const qint64 now = m_rateClock.elapsed();
    std::uint64_t sum = 0;
    std::uint64_t fast = 0;
    for (const auto& [at, bytes] : it->second.blocks) {
        if (now - at <= kRateWindowMs)
            sum += bytes;
        if (now - at <= kRateFastMs)
            fast += bytes;
    }
    if (sum == 0)
        return 0;
    // a fresh burst: over its age, not the whole window (no slow ramp-up); 1 s floor
    const qint64 age = now - it->second.since;
    if (fast >= kRateFastBytes && age > kRateFastMs)
        return fast * 1000 / std::uint64_t(kRateFastMs);
    const qint64 span = std::clamp<qint64>(age, 1000, kRateWindowMs);
    return sum * 1000 / std::uint64_t(span);
}

Ed3kSession::PeerBytes Ed3kSession::peerBytes(::ed3k::KeyKind key, const ::ed3k::NodeId& node) const
{
    const auto it = m_peerBytes.find({key, node});
    return it == m_peerBytes.end() ? PeerBytes{} : it->second.bytes;
}

void Ed3kSession::addPeerFileDown(::ed3k::KeyKind key, const ::ed3k::NodeId& node, const ::ed3k::Root& root, std::uint64_t down)
{
    constexpr std::size_t kMaxPeerFileDownEntries = 8192;
    constexpr qint64 kPeerStatsStaleMs = 60LL * 60 * 1000;

    if (!m_rateClock.isValid())
        m_rateClock.start();
    const qint64 now = m_rateClock.elapsed();

    PeerFileDownEntry& entry = m_peerFileDown[{key, node, root}];
    entry.down += down;
    entry.lastSeen = now;

    if (m_peerFileDown.size() > kMaxPeerFileDownEntries) {
        std::erase_if(m_peerFileDown, [&](const auto& kv) {
            return now - kv.second.lastSeen > kPeerStatsStaleMs;
        });
        evictOldest(m_peerFileDown, kMaxPeerFileDownEntries);
    }
}

std::uint64_t Ed3kSession::peerFileDown(::ed3k::KeyKind key, const ::ed3k::NodeId& node, const ::ed3k::Root& root) const
{
    const auto it = m_peerFileDown.find({key, node, root});
    return it == m_peerFileDown.end() ? 0 : it->second.down;
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void Ed3kSession::onReadyRead()
{
    while (m_engine && m_ownSocket && m_ownSocket->hasPendingDatagrams()) {   // drain fully, then pump once
        const QNetworkDatagram d = m_ownSocket->receiveDatagram();
        if (!d.isValid())
            break;
        if (peerFiltered(d.senderAddress())) {
            ++m_filtered;
            continue;
        }
        const QByteArray data = d.data();
        const auto ours = m_engine->datagramIn(now(), toAddress(d.senderAddress(), std::uint16_t(d.senderPort())),
                                               spanOf(data));
        if (!ours) {
            if (ours.error() == ffi::Error::Dead) {
                die(ours.error());
                return;
            }
            continue;
        }
        if (!*ours)
            ++m_notOurs;   // not ed3k: its own socket, so dropped
    }
    pump();
}

void Ed3kSession::syncAddresses(const QList<QHostAddress>& addresses)
{
    if (m_engine && m_ownSocket)
        m_ownSocket->sync(addresses);   // no-op unless it follows the interface
}

bool Ed3kSession::offerDatagram(const QNetworkDatagram& d)
{
    if (!m_engine || m_ownSocket)
        return false;
    // the owner (ClientUDPSocket) drops it with its own filter check and counts it
    if (peerFiltered(d.senderAddress()))
        return false;
    const QByteArray data = d.data();
    const auto ours = m_engine->datagramIn(now(), toAddress(d.senderAddress(), std::uint16_t(d.senderPort())), spanOf(data));
    if (!ours) {
        if (ours.error() == ffi::Error::Dead)
            die(ours.error());
        return false;
    }
    if (!*ours)
        return false;   // eD2K's
    // one pump for a burst: the owner drains its socket first
    if (!m_pumpQueued) {
        m_pumpQueued = true;
        QMetaObject::invokeMethod(this, [this] {
            m_pumpQueued = false;
            if (m_engine)
                pump();
        }, Qt::QueuedConnection);
    }
    return true;
}

void Ed3kSession::onTimer()
{
    if (!m_engine)
        return;
    if (auto ok = m_engine->timeout(now()); !ok && ok.error() == ffi::Error::Dead) {
        die(ok.error());
        return;
    }
    applyLogLevel();   // the filter rules may have changed (verbose, kadVerboseLog)
    followIPv6Pin();
    pump();
}

void Ed3kSession::dispatch(ffi::Event& ev, ffi::KeyKind key)
{
    namespace e = ffi::event;
    m_eventKey = key;
    if (const auto* s = std::get_if<e::StateChanged>(&ev)) {
        switch (s->slot) {
        case ffi::State::BadBlocks:
            // at most once a minute
            m_badDirty = true;
            if (!m_badSaveTimer.isActive())
                m_badSaveTimer.start(kBadSaveEvery);
            break;
        case ffi::State::KadContacts:
            saveSlot(ffi::State::KadContacts, kKadFile);
            emit statusChanged();
            break;
        case ffi::State::SetGrants:
            saveSlot(ffi::State::SetGrants, kSetsFile);
            break;
        case ffi::State::Rooms:
            m_roomsSaveTimer.stop();
            saveSlot(ffi::State::Rooms, kRoomsFile);
            break;
        case ffi::State::Names:
            saveSlot(ffi::State::Names, kNamesFile);
            break;
        case ffi::State::Paid:
            saveSlot(ffi::State::Paid, kPaidFile);
            break;
        case ffi::State::Gateway:
        case ffi::State::GwRooms:
        case ffi::State::KadStore:
        case ffi::State::Mail:
        case ffi::State::Service:
        case ffi::State::Bridge:
        case ffi::State::Slots:
        case ffi::State::Clock:
        case ffi::State::Publish:
            break;   // not saved on change (KadStore: own timer; Mail/Service/Bridge: unused here; Slots/Clock: with saveState)
        }
    } else if (std::holds_alternative<e::RoomPost>(ev)) {
        // held posts are in the rooms blob: a crash loses at most kRoomsSaveEvery of history
        if (!m_roomsSaveTimer.isActive())
            m_roomsSaveTimer.start(kRoomsSaveEvery);
    } else if (std::holds_alternative<e::FriendChanged>(ev)) {
        saveFriends();
    } else if (std::holds_alternative<e::FilterChanged>(ev)) {
        saveExport(m_engine->filterExportState(), kFilterFile);
    } else if (std::holds_alternative<e::AliasBanned>(ev)) {
        saveExport(m_engine->aliasBannedExport(), kAliasBanFile);
    } else if (const auto* h = std::get_if<e::HttpRequest>(&ev)) {
        // the Proxy page as it is now: a change needs no node restart (report 34)
        m_http->setProxy(toNetworkProxy(thePrefs.proxySettings()));
        m_http->setReportProxy(m_hide->settings().reportProxy);
        // an anonymous download's HTTP source comes with via ANON_REPORT_PROXY (http-source.md §3.2)
        m_http->start(*h);
        return;
    } else if (const auto* c = std::get_if<e::IoCancel>(&ev)) {
        m_http->cancel(c->id);   // HTTP and RPC ids alike
        return;
    } else if (const auto* rpc = std::get_if<e::RpcRequest>(&ev)) {
        if (startRpc(*rpc))
            return;   // else a slot may answer it, or answerUnhandled fails it
    } else if (const auto* l = std::get_if<e::Log>(&ev)) {
        logEngineLine(*l);
        return;
    } else if (const auto* b = std::get_if<e::KadBootstrapped>(&ev)) {
        logEd3kKad(QStringLiteral("ed3k: Kad bootstrap (IPv%1): %2 contacts").arg(b->family).arg(b->contacts));
        emit statusChanged();
    } else if (std::get_if<e::KadStored>(&ev) || std::get_if<e::SourcesPublished>(&ev)
               || std::get_if<e::KeywordsPublished>(&ev)) {
        // packmule logs these itself ("lookup N store … done", "sources published …",
        // "keyword published …"): a line here only repeated it
    } else if (const auto* n = std::get_if<e::NatClass>(&ev)) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: IPv%1 class %2").arg(n->family).arg(n->natClass); });
        emit statusChanged();
    } else if (const auto* ep = std::get_if<e::Endpoint>(&ev)) {
        const QString text = ep->endpoint ? endpointText(*ep->endpoint) : QString();
        (ep->family == 6 ? m_endpoint6 : m_endpoint4) = text;
        if (ep->family != 6)
            m_endpoint4Addr = ep->endpoint;
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: IPv%1 endpoint %2").arg(ep->family)
                            .arg(text.isEmpty() ? QStringLiteral("none") : text); });
        emit statusChanged();
    } else if (const auto* rl = std::get_if<e::Relays>(&ev)) {
        // §9.4: what a Kad buddy is to a firewalled eD2K client
        const auto fill = [](const std::vector<ffi::Node>& nodes, QStringList& addrs, QStringList& ids) {
            addrs.clear();
            ids.clear();
            for (const ffi::Node& n : nodes) {
                addrs << endpointText(n.addr);
                ids << hex(n.id.bytes);
            }
        };
        fill(rl->relays4, m_relays4, m_relayIds4);
        fill(rl->relays6, m_relays6, m_relayIds6);
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: relays IPv4 [%1] IPv6 [%2]")
                            .arg(m_relays4.join(u' '), m_relays6.join(u' ')); });
        emit statusChanged();
    } else if (const auto* r = std::get_if<e::Router>(&ev)) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: router %1").arg(r->on ? 1 : 0); });
        emit statusChanged();
    } else if (const auto* ko = std::get_if<e::KadOffline>(&ev)) {
        // Protocol.md §10 "Own network down": no store, no answer from Kad of that family
        // regular ed3k log: the contact table is frozen while offline
        if (ko->offline)
            logEd3kWarning(QStringLiteral("ed3k: IPv%1 network seems offline (no answers, several sites "
                                          "failed) — Kad contacts kept, not evicted").arg(ko->family));
        else
            logEd3k(QStringLiteral("ed3k: IPv%1 network online again — checking Kad contacts").arg(ko->family));
        emit statusChanged();
    } else if (std::holds_alternative<e::HopsPathBuilt>(ev) || std::holds_alternative<e::HopsPathFailed>(ev)
               || std::holds_alternative<e::HopsPathClosed>(ev)) {
        m_hide->onEvent(ev);
    }

    bool handled = false;
    emit keyedEventPolled(ev, key, &handled);
    // a slot of eventPolled knows the node key only (hops.md §1: never mixed up)
    if (key == ffi::KeyKind::Node)
        emit eventPolled(ev, &handled);
    m_eventKey = ffi::KeyKind::Node;
    if (!handled && m_engine)
        answerUnhandled(ev);
}

bool Ed3kSession::startRpc(const ffi::event::RpcRequest& r)
{
    const QStringList& urls = r.endpointClass == ED3K_RPC_CREDIT      ? m_creditRpc
                              : r.endpointClass == ED3K_RPC_CHAINTUBE ? m_chaintubeRpc
                                                                      : QStringList{};
    // operator 0: any (the first); n: the n-th (packmule_udp HttpConfig::endpoint)
    const qsizetype index = r.op == 0 ? 0 : qsizetype(r.op) - 1;
    if (!m_http || index >= urls.size())
        return false;
    const QByteArray body(reinterpret_cast<const char*>(r.body.data()), qsizetype(r.body.size()));
    m_http->setProxy(toNetworkProxy(thePrefs.proxySettings()));
    m_http->startRpc(r.id, urls.at(index), body);
    return true;
}

void Ed3kSession::applyLimits()
{
    if (!m_engine)
        return;
    // was: raised to 16 KiB/s here; 0 = none, the engine raises others to 1 KiB/s and ties the
    // download to a low upload (Protocol.md §12 ratio)
    const ffi::Limits l{m_limits.up, m_limits.down};
    if (auto ok = m_engine->setLimits(now(), l); !ok)
        logEd3kWarning(QStringLiteral("ed3k: limits not set (error %1)").arg(errorName(ok.error())));
    // was: packmule's default, LAN peers outside the limits; now they hold as for eD2K
    m_lanUnlimited = thePrefs.ed3kLanUnlimited();
    if (auto ok = m_engine->setLanUnlimited(now(), m_lanUnlimited); !ok)
        logEd3kWarning(QStringLiteral("ed3k: LAN limit switch not set (error %1)").arg(errorName(ok.error())));
    // open connections at most: one more closes an idle one (packmule); 0 = no limit
    m_maxConns = thePrefs.ed3kMaxConnections();
    if (auto ok = m_engine->setMaxConns(now(), std::uint32_t(m_maxConns)); !ok)
        logEd3kWarning(QStringLiteral("ed3k: connection limit not set (error %1)").arg(errorName(ok.error())));
    growSendBuffer();
}

bool Ed3kSession::wantEd2kCap()
{
    return !thePrefs.disableEd2k();
}

void Ed3kSession::applyEd2kCap()
{
    if (!m_engine)
        return;
    // Protocol.md §2 CAP_ED2K: this client also speaks eD2K, while its eD2K side runs
    m_ed2kCap = wantEd2kCap();
    if (auto ok = m_engine->setEd2k(now(), m_ed2kCap); !ok)
        logEd3kWarning(QStringLiteral("ed3k: eD2K capability not set (error %1)").arg(errorName(ok.error())));
}

void Ed3kSession::applyRoomGateway()
{
    if (!m_engine)
        return;
    if (!m_roomGateway) {
        m_gatewaySaveTimer.stop();
        if (m_gwServing) {
            if (auto ok = m_engine->gwStop(now()); !ok)
                logEd3kWarning(QStringLiteral("ed3k: room gateway not stopped (error %1)").arg(errorName(ok.error())));
            else
                logEd3k(QStringLiteral("ed3k: no longer a room gateway"));
            m_gwServing = false;
        }
        // the accounts are gone, so are the room keys held for them
        if (QFile::exists(filePath(kGatewayFile)))
            removeBlobLater(filePath(kGatewayFile));
        return;
    }
    if (m_gwServing && m_gwServedBits == m_gwPuzzleBits)
        return;
    ed3k_gw_config cfg{};   // 0 = the default of each
    cfg.puzzle_bits = m_gwPuzzleBits ? m_gwPuzzleBits : ED3K_GW_NO_PUZZLE;
    // serving already: takes the new config, accounts and rooms stay
    if (auto ok = m_engine->gwServe(now(), &cfg); !ok) {
        logEd3kWarning(ok.error() == ffi::Error::Unsupported
                           ? QStringLiteral("ed3k: not a room gateway: the room extension is off (ed3k.extOff)")
                           : QStringLiteral("ed3k: room gateway not started (error %1)").arg(errorName(ok.error())));
        return;
    }
    m_gwServedBits = m_gwPuzzleBits;
    if (std::exchange(m_gwServing, true))
        return;
    // the accounts of the last run; the rooms' posts came with rooms.dat (loadState)
    if (QByteArray blob = readBlob(filePath(kGatewayFile)); !blob.isEmpty()) {
        if (auto ok = m_engine->statePut(now(), ffi::State::Gateway, spanOf(blob)); !ok)
            logEd3kWarning(QStringLiteral("ed3k: %1 dropped (error %2)").arg(kGatewayFile, errorName(ok.error())));
        wipe(blob);
    }
    m_gatewaySaveTimer.start();
    logEd3k(QStringLiteral("ed3k: serving as a room gateway for phones"));
}

void Ed3kSession::applyIndexLinks()
{
    if (!m_engine)
        return;
    // the connected server's takes over from the one the user picked
    if (m_autoIndex && !m_indexLinks.isEmpty() && !m_userIndexLink.isEmpty()) {
        if (!m_indexLinks.contains(m_userIndexLink))
            dropIndexLink(m_userIndexLink, false);
        m_userIndexLink.clear();
    }
    if (!m_userIndexLink.isEmpty())
        dialIndexLink(m_userIndexLink);
    if (!m_autoIndex)
        return;
    for (const QString& link : std::as_const(m_indexLinks))
        dialIndexLink(link);
}

void Ed3kSession::dialIndexLink(const QString& link)
{
    const QByteArray text = link.toUtf8();
    const auto parsed = ffi::parseNodeLink(std::string_view(text.constData(), std::size_t(text.size())));
    if (!m_engine || !parsed || parsed->endpoints.empty())
        return;
    // its IPv4 endpoint first, else the link's first
    const auto v4 = std::ranges::find_if(parsed->endpoints, [](const ffi::Address& a) { return a.isV4(); });
    const ffi::Address& ep = v4 != parsed->endpoints.end() ? *v4 : parsed->endpoints.front();
    // packmule keeps one entry per node ID: repeats only refresh the address
    if (auto ok = m_engine->addIndexNode(ffi::Node{parsed->id, ep}); !ok)
        logEd3kWarning(QStringLiteral("ed3k: index node not added (error %1)").arg(errorName(ok.error())));
}

void Ed3kSession::dropIndexLink(const QString& link, bool dialNext)
{
    const QByteArray text = link.toUtf8();
    const auto parsed = ffi::parseNodeLink(std::string_view(text.constData(), std::size_t(text.size())));
    if (!m_engine || !parsed)
        return;
    // NOT_FOUND: never dialled (auto connect off)
    if (auto ok = m_engine->removeIndexNode(now(), parsed->id, dialNext); !ok && ok.error() != ffi::Error::NotFound)
        logEd3kWarning(QStringLiteral("ed3k: index node not removed (error %1)").arg(errorName(ok.error())));
}

void Ed3kSession::setDeclined(DeclineList list)
{
    m_decline = std::move(list);
    applyDeclined();
}

void Ed3kSession::setDeclineUrls(const QStringList& urls)
{
    m_declineUrls->setUrls(urls);   // listsChanged applies
}

void Ed3kSession::refreshDeclined()
{
    if (!m_engine || m_declineRefresh)
        return;
    m_declineRefresh = true;
    QTimer::singleShot(0, this, [this] {
        m_declineRefresh = false;
        applyDeclined();
    });
}

void Ed3kSession::applyDeclined()
{
    // decline.txt, the URL lists, then the roots known here of listed MD4s (§2 "Other
    // networks' hashes": the engine refuses their uploads too); the user's list stays as it is
    DeclineList all = m_decline;
    all.merge(m_declineUrls->merged());
    if (m_declineRootsOf) {
        DeclineList known;
        known.roots = m_declineRootsOf(all);
        all.merge(known);
    }
    const bool changed = all != m_applied;
    m_applied = std::move(all);
    if (!m_engine)
        return;
    // was: const QByteArray keywords = m_decline.keywords.join(QLatin1Char('\n')).toUtf8();
    // was: const auto dropped = m_engine->kadDecline(m_decline.roots, std::string_view(keywords.constData(), std::size_t(keywords.size())));
    // every list: roots, eD2K hashes, publisher keys, kinds, keywords
    // was: const auto dropped = m_engine->kadDeclineLists(m_decline.toFfi());
    const auto dropped = m_engine->kadDeclineLists(m_applied.toFfi());
    if (!dropped) {
        logEd3kWarning(QStringLiteral("ed3k: decline list not set (error %1)").arg(errorName(dropped.error())));
        return;
    }
    m_declineDropped = *dropped;
    if (!m_decline.invalid.isEmpty())
        logEd3kWarning(QStringLiteral("ed3k: %1 line(s) of %2 skipped: %3")
                           .arg(argStr(m_decline.invalid.size()), QString::fromLatin1(kDeclineFile), argStr(m_decline.invalid.join(QStringLiteral("; ")))));
    if (!m_applied.isEmpty() || *dropped > 0)
        logEd3k(QStringLiteral("ed3k: declining %1 root(s), %2 eD2K hash(es), %3 publisher key(s), %4 kind(s), %5 keyword(s); "
                               "%6 held record(s) dropped")
                    .arg(argStr(m_applied.roots.size()), argStr(m_applied.ed2k.size()), argStr(m_applied.keys.size()),
                         argStr(m_applied.kinds.size()), argStr(m_applied.keywords.size()), argStr(*dropped)));
    // joins withdraw or publish again, search rows judged again
    if (changed)
        emit declinedChanged();
}

void Ed3kSession::reloadDeclineFile()
{
    if (m_engine)
        loadDeclineFile(false);
}

void Ed3kSession::loadDeclineFile(bool force)
{
    const QString path = filePath(QString::fromLatin1(kDeclineFile));
    // the dir catches a file created or written by rename; the file one in place
    if (m_declineWatch.directories().isEmpty()) {
        m_declineWatch.addPath(m_dir);
        connect(&m_declineWatch, &QFileSystemWatcher::directoryChanged, this, [this] {
            // every state save changes the dir: read only when the file is another one
            if (declineStamp() != m_declineStamp)
                loadDeclineFile(false);
        });
        connect(&m_declineWatch, &QFileSystemWatcher::fileChanged, this, [this] { loadDeclineFile(false); });
    }
    m_declineStamp = declineStamp();   // before the read: a write meanwhile is seen next time
    std::optional<DeclineList> file;
    if (QFileInfo::exists(path)) {
        if (!m_declineWatch.files().contains(path))
            m_declineWatch.addPath(path);
        file = loadDeclineList(path);
    }
    // the dir changes with every state save: only a changed file goes to the engine
    // was: const auto same = [](const std::optional<DeclineList>& a, const std::optional<DeclineList>& b) {
    // was:     return a.has_value() == b.has_value()
    // was:            && (!a || (a->keywords == b->keywords && std::ranges::equal(a->roots, b->roots)));
    // was: };
    // was: if (!force && same(file, m_declineFile))
    if (!force && file == m_declineFile)
        return;
    m_declineFile = file;
    // no file: what setDeclined gave stays
    if (file)
        m_decline = std::move(*file);
    applyDeclined();
}

std::pair<qint64, qint64> Ed3kSession::declineStamp() const
{
    const QFileInfo fi(filePath(QString::fromLatin1(kDeclineFile)));
    return fi.exists() ? std::pair{fi.lastModified().toMSecsSinceEpoch(), fi.size()} : std::pair<qint64, qint64>{-1, -1};
}

void Ed3kSession::applyUploadSlots()
{
    if (!m_engine)
        return;
    if (auto ok = m_engine->queueAuto(now(), true, m_uploadSlots); !ok)
        logEd3kWarning(QStringLiteral("ed3k: upload queue not set (error %1)").arg(errorName(ok.error())));
    (void)m_engine->powerShareSlots(m_powerShareSlots);   // both nodes
    // the anonymous node's queue with the full limit too (both count from one upload limit)
    if (m_hide->hiding())
        if (auto ok = m_engine->queueAuto(now(), true, m_uploadSlots, ffi::KeyKind::Anon); !ok)
            logEd3kWarning(QStringLiteral("ed3k: anonymous upload queue not set (error %1)").arg(errorName(ok.error())));
}

void Ed3kSession::applyHide()
{
    m_hide->apply();
}

void Ed3kSession::applyLogLevel()
{
    if (!m_engine)
        return;
    const bool verbose = lcEmuleEd3k().isDebugEnabled() || lcEmuleEd3kKad().isDebugEnabled();
    const auto level = verbose ? ffi::LogLevel::Verbose : ffi::LogLevel::Info;
    if (m_logLevel == int(level))
        return;
    if (m_engine->logLevel(level))
        m_logLevel = int(level);
}

void Ed3kSession::logEngineLine(const ffi::event::Log& line)
{
    const QString text = QStringLiteral("ed3k: ") + QString::fromStdString(line.text);
    const bool verbose = line.level == ffi::LogLevel::Verbose;
    if (line.area == ffi::LogArea::Kad)
        verbose ? logEd3kKadDebug(text) : logEd3kKad(text);
    else
        verbose ? logEd3kDebug(text) : logEd3k(text);
}

void Ed3kSession::answerUnhandled(const ffi::Event& ev)
{
    namespace e = ffi::event;
    const ffi::Now t = now();
    if (const auto* w = std::get_if<e::WantBlock>(&ev)) {
        // was: ToDo: serve eMule shared files over ed3k (done: Ed3kShared); here only roots nobody serves
        (void)m_engine->blockFail(t, w->id);
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: block %1 refused, root not shared").arg(w->id); });
    } else if (const auto* v = std::get_if<e::VerifyBlock>(&ev)) {
        (void)m_engine->blockFail(t, v->id);
    } else if (const auto* wh = std::get_if<e::WantHashes>(&ev)) {
        (void)m_engine->hashesFail(t, wh->id);
    } else if (const auto* r = std::get_if<e::RpcRequest>(&ev)) {
        // was: ToDo: chain RPC endpoints (credit, chaintube) (done: ed3k.creditRpc /
        // ed3k.chaintubeRpc, startRpc); here none is configured for its class and operator
        (void)m_engine->rpcFailed(t, r->id);
    } else if (const auto* a = std::get_if<e::BootstrapAsk>(&ev)) {
        // was: ToDo: ask the user (GUI) before a node list from a link is used (done:
        // Ed3kBootstrap asks through the GUI); here nobody took the ask: refused
        (void)m_engine->bootstrapAnswer(t, a->ask, false);
    } else if (const auto* u = std::get_if<e::UnpackRead>(&ev)) {
        (void)m_engine->unpackReadFailed(t, u->id);
    } else if (const auto* k = std::get_if<e::UnpackAsk>(&ev)) {
        (void)m_engine->unpackEnd(t, k->id, ED3K_UNPACK_UNSUPPORTED);
    } else if (const auto* l = std::get_if<e::LinkResolve>(&ev)) {
        // hoster.md §3: no resolver took the ask (none built in, or the hoster join stopped)
        (void)m_engine->linkAnswer(t, l->link, ED3K_RESOLVER_NO_RESOLVER);
    }
    // ToDo: downloads: events only logged for now (was: GUI/IPC status, done:
    // Ed3kBridge GetEd3kStatus/PushEd3kStatus; was: chat, friends, done: Ed3kFriends)
}

void Ed3kSession::loadState()
{
    const ffi::Now t = now();
    const auto putBlob = [&](ffi::State slot, const QString& file, QByteArray blob) {
        if (blob.isEmpty())
            return false;
        const auto ok = m_engine->statePut(t, slot, spanOf(blob));
        wipe(blob);   // the rooms' slot holds keys
        if (!ok) {
            // a blob that does not parse is dropped, never a reason not to start
            logEd3kWarning(QStringLiteral("ed3k: %1 dropped (error %2)").arg(file, errorName(ok.error())));
            return false;
        }
        return true;
    };
    const auto put = [&](ffi::State slot, const QString& file) { return putBlob(slot, file, readBlob(filePath(file))); };
    put(ffi::State::BadBlocks, kBadFile);
    put(ffi::State::SetGrants, kSetsFile);
    put(ffi::State::Rooms, kRoomsFile);
    put(ffi::State::Names, kNamesFile);
    put(ffi::State::Paid, kPaidFile);
    put(ffi::State::Clock, kClockFile);
    put(ffi::State::Publish, kPublishFile);   // before anything is shared
    // "Remember the upload queue" covers the slots of both networks
    if (thePrefs.rememberUploadQueue())
        put(ffi::State::Slots, kSlotsFile);
    // was: put(ffi::State::KadStore, kKadStoreFile), read here on the main thread
    putBlob(ffi::State::KadStore, kKadStoreFile,
            m_kadStoreRead.valid() ? m_kadStoreRead.get() : readBlob(filePath(kKadStoreFile)));
    QByteArray friends = readBlob(filePath(kFriendFile));
    if (!friends.isEmpty()) {
        if (auto ok = m_engine->friendImportState(t, spanOf(friends)); !ok && ok.error() != ffi::Error::Unsupported)
            logEd3kWarning(QStringLiteral("ed3k: %1 dropped (error %2)").arg(kFriendFile, errorName(ok.error())));
        wipe(friends);
    }
    // the filter lists' state and the entry hops (hops.md) of the last run
    if (const QByteArray filter = readBlob(filePath(kFilterFile)); !filter.isEmpty())
        if (auto ok = m_engine->filterImportState(t, spanOf(filter)); !ok && ok.error() != ffi::Error::Unsupported)
            logEd3kWarning(QStringLiteral("ed3k: %1 dropped (error %2)").arg(kFilterFile, errorName(ok.error())));
    if (const QByteArray hops = readBlob(filePath(kHopsFile)); !hops.isEmpty())
        if (auto ok = m_engine->hopsImportState(spanOf(hops)); !ok && ok.error() != ffi::Error::Unsupported)
            logEd3kWarning(QStringLiteral("ed3k: %1 dropped (error %2)").arg(kHopsFile, errorName(ok.error())));
    // alias.md §3: whose claim proved false is ignored from then on, over a restart too
    if (const QByteArray banned = readBlob(filePath(kAliasBanFile)); !banned.isEmpty())
        if (auto ok = m_engine->aliasBannedImport(spanOf(banned)); !ok)
            logEd3kWarning(QStringLiteral("ed3k: %1 dropped (error %2)").arg(kAliasBanFile, errorName(ok.error())));
    // the KAD blob counts as loaded; without one the contacts are loaded all the same
    if (!put(ffi::State::KadContacts, kKadFile))
        (void)m_engine->contactsLoaded(t);
}

void Ed3kSession::saveState(bool all)
{
    if (!m_engine)
        return;
    if (all || m_badDirty) {
        m_badDirty = false;
        saveSlot(ffi::State::BadBlocks, kBadFile);
    }
    if (!all)
        return;
    // an empty table does not replace the contacts of an earlier run
    if (contactCount() > 0)
        saveSlot(ffi::State::KadContacts, kKadFile);
    saveSlot(ffi::State::SetGrants, kSetsFile);
    saveSlot(ffi::State::Rooms, kRoomsFile);
    if (m_gwServing)
        saveSlot(ffi::State::Gateway, kGatewayFile);
    saveSlot(ffi::State::Names, kNamesFile);
    saveSlot(ffi::State::Paid, kPaidFile);
    // was: saveSlot(ffi::State::Clock, kClockFile);
    saveClock();
    saveSlot(ffi::State::Publish, kPublishFile);
    if (thePrefs.rememberUploadQueue())
        saveSlot(ffi::State::Slots, kSlotsFile);
    // was: saveSlot(ffi::State::KadStore, kKadStoreFile): up to 128 MiB on the main thread
    // (now stop(): saveKadStoreAndFree)
    saveFriends();
    // was: ToDo: filter and hops state (filterExportState, hopsExportState) once used (done:
    // filter.dat also on FilterChanged, hops.dat; loaded in loadState)
    saveExport(m_engine->filterExportState(), kFilterFile);
    saveExport(m_engine->hopsExportState(), kHopsFile);
    if (!bannedPublishers().empty())   // also saved on AliasBanned; none: no file
        saveExport(m_engine->aliasBannedExport(), kAliasBanFile);
}

void Ed3kSession::saveSlot(ffi::State slot, const QString& file)
{
    auto blob = m_engine->stateGet(now(), slot);
    if (!blob && blob.error() == ffi::Error::Unsupported)
        return;   // its extension is off
    if (!blob) {
        logEd3kWarning(QStringLiteral("ed3k: state %1 not read (error %2)").arg(file, errorName(blob.error())));
        return;
    }
    if (blob->empty())
        return;
    writeBlobLater(filePath(file), blob->bytes());
}

void Ed3kSession::saveKadStoreAndFree()
{
    // the records held for others, so they are not lost to the network until republished
    auto save = std::make_shared<KadStoreSave>();
    m_kadStoreSave = save;
    // one thread at a time may use an engine: from here on that is the worker
    m_kadStoreWritten = std::async(
        std::launch::async,
        [save, engine = std::move(m_engine), t = now(), path = filePath(kKadStoreFile),
         before = std::move(m_kadStoreWritten)]() mutable {
            QByteArray data;
            {
                auto blob = engine->stateGet(t, ffi::State::KadStore);
                engine.reset();
                if (blob) {
                    const auto bytes = blob->bytes();
                    data = QByteArray(reinterpret_cast<const char*>(bytes.data()), qsizetype(bytes.size()));
                } else if (blob.error() != ffi::Error::Unsupported) {
                    logEd3kWarning(QStringLiteral("ed3k: state %1 not read (error %2)").arg(kKadStoreFile, errorName(blob.error())));
                }
            }
            {
                std::lock_guard lock(save->mutex);
                save->bytes = data;
                save->exported = true;
            }
            save->changed.notify_all();
            if (before.valid())
                before.wait();   // an older one must not land last
            // folder gone meanwhile (a test's): not made again. Windows: a scanner may hold the file
            for (int tries = 0; !data.isEmpty() && tries < 4 && QFileInfo::exists(QFileInfo(path).absolutePath()); ++tries) {
                if (tries > 0)
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                if (writeBlob(path, spanOf(data)))
                    break;
            }
            std::lock_guard lock(save->mutex);
            save->bytes.clear();
        });
}

void Ed3kSession::saveGateway()
{
    if (!m_engine || !m_gwServing)
        return;
    saveSlot(ffi::State::Rooms, kRoomsFile);
    saveSlot(ffi::State::Gateway, kGatewayFile);
}

void Ed3kSession::saveClock()
{
    auto blob = m_engine->stateGet(now(), ffi::State::Clock);
    if (!blob) {
        if (blob.error() != ffi::Error::Unsupported)
            logEd3kWarning(QStringLiteral("ed3k: state %1 not read (error %2)").arg(kClockFile, errorName(blob.error())));
        return;
    }
    if (blob->empty())
        return;
    const auto bytes = blob->bytes();
    QByteArray data(reinterpret_cast<const char*>(bytes.data()), qsizetype(bytes.size()));
    if (data == m_clockSaved)
        return;   // unchanged since the last write
    writeBlobLater(filePath(kClockFile), bytes);
    m_clockSaved = std::move(data);
}

void Ed3kSession::saveFriends()
{
    auto blob = m_engine->friendExportState();
    if (!blob || blob->empty())
        return;
    writeBlobLater(filePath(kFriendFile), blob->bytes());
}

void Ed3kSession::saveExport(const ffi::Result<ffi::Buffer>& blob, const QString& file)
{
    // Unsupported: the extension is off; empty: nothing to keep (an old file stays)
    if (!blob || blob->empty())
        return;
    writeBlobLater(filePath(file), blob->bytes());
}

void Ed3kSession::followIPv6Pin()
{
    if (!m_engine)
        return;
    const QHostAddress& bind = m_settings.bindAddress;
    if (bind != QHostAddress::Any && bind != QHostAddress::AnyIPv6)
        return;
    const QHostAddress pin = advertisedIPv6(bind, ipv6Pin());
    if (pin == m_ipv6Source)
        return;
    m_ipv6Source = pin;
    const ffi::Address local = pin.isNull() ? ffi::Address{{}, m_port} : toAddress(pin, m_port);
    if (auto ok = m_engine->setLocalAddr(now(), 6, local); !ok)
        logEd3kWarning(QStringLiteral("ed3k: IPv6 address not set (error %1)").arg(errorName(ok.error())));
    else
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: IPv6 source %1").arg(pin.isNull() ? QStringLiteral("[::]") : pin.toString()); });
}

void Ed3kSession::followHostAddresses()
{
    if (!m_engine)
        return;
    const QHostAddress& bind = m_settings.bindAddress;
    const bool any4 = bind == QHostAddress::Any || bind == QHostAddress::AnyIPv4;
    const bool any6 = bind == QHostAddress::Any || bind == QHostAddress::AnyIPv6;
    const auto addrs4 = any4 ? hostAddresses(QAbstractSocket::IPv4Protocol) : QList<QHostAddress>{};
    const auto addrs6 = any6 ? hostAddresses(QAbstractSocket::IPv6Protocol) : QList<QHostAddress>{};
    const bool seen = m_hostAddrsSeen;
    const bool changed4 = addrs4 != m_hostAddrs4;
    const bool changed6 = addrs6 != m_hostAddrs6;
    m_hostAddrs4 = addrs4;
    m_hostAddrs6 = addrs6;
    m_hostAddrsSeen = true;
    if (!seen)
        return;   // the first look is the start's addresses
    // none left: the offline watch covers a lost network, the next address is a change
    if (changed4 && !addrs4.isEmpty()) {
        // forceOpen: the public IPv4 moved or is gone; gone → 0.0.0.0, else the engine claims
        // open at an address it no longer has
        const QHostAddress open4 = m_settings.forceOpen ? publicIPv4() : QHostAddress();
        const bool moved = m_settings.forceOpen && open4 != m_open4;
        m_open4 = open4;
        const auto ok = !moved ? m_engine->localNetChanged(now(), 4)
                               : m_engine->setLocalAddr(now(), 4, open4.isNull() ? ffi::Address::v4(0, 0, 0, 0, m_port)
                                                                                 : toAddress(open4, m_port));
        if (!ok)
            logEd3kWarning(QStringLiteral("ed3k: IPv4 address change not taken (error %1)").arg(errorName(ok.error())));
        else
            logEd3k(QStringLiteral("ed3k: host IPv4 addresses changed, testing reachability again"));
    }
    // a pinned v6 source is followed by followIPv6Pin
    if (changed6 && !addrs6.isEmpty() && m_ipv6Source.isNull()) {
        if (auto ok = m_engine->localNetChanged(now(), 6); !ok)
            logEd3kWarning(QStringLiteral("ed3k: IPv6 address change not taken (error %1)").arg(errorName(ok.error())));
        else
            logEd3k(QStringLiteral("ed3k: host IPv6 addresses changed, testing reachability again"));
    }
}

void Ed3kSession::followOpenProof()
{
    if (!m_engine || !m_openProof)
        return;
    // told every time: the engine drops it when the endpoint changes, the same value is nothing
    const bool open = m_settings.sharedSocket && m_endpoint4Addr
                      && m_openProof(toQHostAddress(*m_endpoint4Addr), m_endpoint4Addr->port);
    if (auto ok = m_engine->setProvenOpen(now(), 4, open); !ok)
        logEd3kWarning(QStringLiteral("ed3k: open port proof not taken (error %1)").arg(errorName(ok.error())));
}

void Ed3kSession::writeDatagram(const char* data, qint64 len, const ffi::Address& to)
{
    if (!m_socket)
        return;   // the shared socket went with the eD2K core
    const QHostAddress ip = toQHostAddress(to);
    // nothing to a filtered address: the engine sees a lost datagram
    if (peerFiltered(ip)) {
        ++m_filtered;
        return;
    }
    // §8.3: global IPv6 peers see the address advertised; loopback, link-local and
    // unique-local ones get the system's source
    if (!m_ipv6Source.isNull() && !to.isV4() && Address::fromQHostAddress(ip).isPublicIP()) {
        QNetworkDatagram dg(QByteArray(data, qsizetype(len)), ip, to.port);
        dg.setSender(m_ipv6Source);
        if (m_socket->writeDatagram(dg) >= 0)
            return;
        // the address went away: unpinned this once, the timer looks again
    }
    m_socket->writeDatagram(data, len, ip, to.port);
}

void Ed3kSession::growSendBuffer()
{
    if (!m_socket)
        return;
    // one socket carries every ed3k slot: 2 s of the whole upload limit; none = the cap
    const qint64 want = m_limits.up == 0 ? SendBufferSizer::kMax : SendBufferSizer::wantFor(m_limits.up);
    if (!m_sendBufSizer.needs(want))
        return;
    const QList<qintptr> fds = m_socket->socketDescriptors();
    if (fds.isEmpty())
        return;
    const qint64 got = m_sendBufSizer.grow(fds.front(), want);
    // the other addresses' sockets (#190)
    if (fds.size() > 1)
        m_socket->setSocketOption(QAbstractSocket::SendBufferSizeSocketOption, int(want));
    if (m_sendBufSizer.done() && got < want)
        logEd3kDebug([&] {
            return QStringLiteral("ed3k: UDP send buffer %1 KiB of %2 KiB asked (system cap)").arg(got / 1024).arg(want / 1024);
        });
}

void Ed3kSession::die(ffi::Error error)
{
    if (!m_engine)
        return;
    logEd3kError(QStringLiteral("ed3k: the engine stopped (error %1); ed3k is off until restarted").arg(errorName(error)));
    m_timer.stop();
    m_badSaveTimer.stop();
    m_roomsSaveTimer.stop();
    m_clockSaveTimer.stop();
    m_publishSaveTimer.stop();
    m_gatewaySaveTimer.stop();
    m_pinTimer.stop();
    if (m_http)
        m_http->clear();
    m_posted.clear();
    if (m_ownSocket)
        m_ownSocket->disconnect(this);
    // its sockets may be in a call up the stack: freed later
    if (m_lan) {
        m_lan->detach();
        m_lan.release()->deleteLater();
    }
    // the socket and HTTP client may be in a call up the stack: freed later
    if (m_ownSocket)
        m_ownSocket.release()->deleteLater();
    m_socket.clear();
    if (m_http)
        m_http.release()->deleteLater();
    m_trafficBase = traffic();   // if the dead engine still reads
    m_engine.reset();
    m_gwServing = false;
    m_port = 0;
    m_endpoint4.clear();
    m_endpoint4Addr.reset();
    m_endpoint6.clear();
    for (QStringList* l : {&m_relays4, &m_relays6, &m_relayIds4, &m_relayIds6})
        l->clear();
    m_hide->detach();
    emit statusChanged();
}

void Ed3kSession::armTimer()
{
    if (!m_engine) {
        m_timer.stop();
        return;
    }
    const auto at = m_engine->nextTimeout();
    if (!at) {
        m_timer.stop();
        return;
    }
    const std::uint64_t mono = now().monoUs;
    const std::uint64_t waitUs = *at > mono ? *at - mono : 0;
    const std::uint64_t ms = std::min<std::uint64_t>((waitUs + 999) / 1000, std::numeric_limits<int>::max());
    m_timer.start(int(ms));
}

QString Ed3kSession::filePath(const QString& name) const
{
    return QDir(m_dir).filePath(name);
}

} // namespace eMule::ed3k
