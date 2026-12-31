#include "pch.h"
/// @file NatRendezvous.cpp
/// @brief LowID<->LowID rendezvous hub: attempts, punch, IPv6 handoff.

#include "net/natt/NatRendezvous.h"

#include "app/AppContext.h"
#include "client/UpDownClient.h"
#include "files/PartFile.h"
#include "net/Packet.h"
#include "net/natt/DirectUdpNatPath.h"
#include "net/natt/Ed2kServerHolePunchPath.h"
#include "net/natt/EnodeNatPath.h"
#include "net/natt/ForeignCallbackPath.h"
#include "net/natt/KadBuddyNatPath.h"
#include "net/natt/LugdunumNatPath.h"
#include "stats/Statistics.h"
#include "utils/Log.h"
#include "utils/Opcodes.h"
#include "utils/OtherFunctions.h"
#include "utils/ArgStr.h"

#include <algorithm>
#include <cstring>

namespace eMule::natt {

namespace {

constexpr uint32 kHandoffBaseSize = 1 + 1 + 4 + 16 + 1 + 2;   // ver flags id hash opts tcp
constexpr uint32 kHandoffFullSize = kHandoffBaseSize + 16;    // + ipv6

bool sameHost(const Endpoint& ep, const Address& addr)
{
    return !ep.address().isNull() && ep.address() == addr;
}

// session NAT-T counters; no Statistics in unit tests
void countNatt(uint64 NattCounters::* field)
{
    if (auto* stats = theApp.statistics)
        ++(stats->nattSession().*field);
}

} // namespace

// ---------------------------------------------------------------------------
// PeerInfo / names
// ---------------------------------------------------------------------------

const char* pathName(PathKind kind) noexcept
{
    switch (kind) {
    case PathKind::Ed2kServer: return "ed2k-server";
    case PathKind::Lugdunum:   return "Lugdunum";
    case PathKind::EnodeNat:   return "PR_NAT";
    case PathKind::KadBuddy:   return "Kad buddy";
    case PathKind::ForeignCallback: return "ForeignCallback";
    case PathKind::DirectUdp:  return "direct UDP";
    }
    return "?";
}

const char* failReasonName(uint8 reason) noexcept
{
    switch (static_cast<FailReason>(reason)) {
    case FailReason::NoTransport:   return "no shared transport";
    case FailReason::Refused:       return "refused for now";
    case FailReason::UnknownTarget: return "buddy serves no such node";
    }
    return "unknown reason";
}

PeerInfo PeerInfo::fromClient(const UpDownClient& client)
{
    PeerInfo p;
    if (client.hasValidHash()) {
        std::memcpy(p.hash.data(), client.userHash(), 16);
        p.hashKnown = true;
    }
    p.clientID = client.userIDHybrid();
    p.serverAddress = client.serverAddress();
    p.serverPort = client.serverPort();
    const Address& ip = !client.userAddress().isNull() ? client.userAddress() : client.connectAddress();
    const uint16 udp = client.kadPort() != 0 ? client.kadPort() : client.udpPort();
    if (ip.isIPv4() && udp != 0)
        p.kadEndpoint = Endpoint(ip, udp);
    p.directUdp = client.supportsDirectUDPCallback() && client.supportsNatTQuic()
                  && p.kadEndpoint.port() != 0;
    p.directUdpCrypt = client.supportsCryptLayer();
    if (client.hasValidBuddyID() && !client.buddyAddress().isNull() && client.buddyPort() != 0) {
        p.buddyValid = true;
        p.buddyEndpoint = Endpoint(client.buddyAddress(), client.buddyPort());
        std::memcpy(p.buddyID.data(), client.buddyID(), 16);
    }
    if (const auto* file = client.reqFile())
        std::memcpy(p.fileHash.data(), file->fileHash(), 16);
    return p;
}

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

NatRendezvous::NatRendezvous(std::unique_ptr<NatEnv> env, QObject* parent)
    : QObject(parent)
    , m_env(std::move(env))
{
    // Order = preference when several paths can serve a peer (agreed in emule-qt#39):
    // the same-server paths first, then the peer's own server (foreign callback,
    // ed2k-server#40), the Kad buddy last. orderedPaths() moves PR_NAT ahead of Lugdunum
    // when it can serve the peer: eNode-go speaks both, and PR_NAT is faster and not
    // IPv4-only.
    m_paths.push_back(std::make_unique<Ed2kServerHolePunchPath>(*this));
    m_paths.push_back(std::make_unique<LugdunumNatPath>(*this));
    m_paths.push_back(std::make_unique<EnodeNatPath>(*this));
    m_paths.push_back(std::make_unique<ForeignCallbackPath>(*this));
    m_paths.push_back(std::make_unique<KadBuddyNatPath>(*this));
    m_paths.push_back(std::make_unique<DirectUdpNatPath>(*this));

    m_fastTimer.setInterval(100);
    connect(&m_fastTimer, &QTimer::timeout, this, &NatRendezvous::processFast);
}

NatRendezvous::~NatRendezvous() = default;

bool NatRendezvous::hasDataPath()
{
    return quicAvailable() || (theApp.natRendezvous ? theApp.natRendezvous->m_env->canDialIPv6()
                                                    : theApp.hasConfidentPublicIPv6());
}

bool NatRendezvous::quicAvailable()
{
    return theApp.natRendezvous && theApp.natRendezvous->m_env->quicAvailable();
}

bool NatRendezvous::hasDataPathNow() const
{
    return m_env->canDialIPv6() || m_env->quicAvailable();
}

void NatRendezvous::setPath(std::unique_ptr<NatPath> replacement)
{
    for (auto& p : m_paths) {
        if (p->kind() == replacement->kind()) {
            p = std::move(replacement);
            return;
        }
    }
    m_paths.push_back(std::move(replacement));
}

NatPath* NatRendezvous::path(PathKind kind) const
{
    for (const auto& p : m_paths) {
        if (p->kind() == kind)
            return p.get();
    }
    return nullptr;
}

QString NatRendezvous::peerKey(const PeerInfo& peer)
{
    if (peer.hashKnown)
        return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(peer.hash.data()), 16).toHex());
    // A foreign requester (ID 0, no hash) is known by its address alone.
    if (peer.clientID == 0 && !peer.kadEndpoint.address().isNull())
        return QStringLiteral("ep:%1").arg(peer.kadEndpoint.address().toString());
    // A LowID is per server, and two servers may share an IP.
    return QStringLiteral("id:%1:%2:%3").arg(argStr(peer.serverAddress.toString()), argStr(peer.serverPort),
                                             argStr(peer.clientID));
}

QString NatRendezvous::buddyRouteKey(const PeerInfo& peer)
{
    return peer.buddyEndpoint.toString() + QLatin1Char('/')
        + QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(peer.buddyID.data()), 16).toHex());
}

// ---------------------------------------------------------------------------
// Client flow
// ---------------------------------------------------------------------------

bool NatRendezvous::hasFailed(const PeerInfo& peer) const
{
    return m_failedPeers.contains(peerKey(peer)) || retryInMs(peer) > 0;
}

uint64 NatRendezvous::retryInMs(const PeerInfo& peer) const
{
    const QString key = peerKey(peer);
    const auto it = m_retryLater.constFind(key);
    if (it == m_retryLater.cend() || m_failedPeers.contains(key))
        return 0;
    const uint64 waited = m_env->now() - *it;
    return waited < kRetryLaterMs ? kRetryLaterMs - waited : 0;
}

bool NatRendezvous::isActive(const PeerInfo& peer) const
{
    return findForPeer(peer) != nullptr;
}

bool NatRendezvous::mayKeepLowIdSource(const PeerInfo& peer) const
{
    if (!m_env->enabled() || !hasDataPathNow() || hasFailed(peer))
        return false;
    return std::ranges::any_of(m_paths, [&](const auto& p) { return pathAllowed(*p, peer) && p->canServe(peer); });
}

bool NatRendezvous::keepLowIdSource(const PeerInfo& peer)
{
    return theApp.natRendezvous && theApp.natRendezvous->mayKeepLowIdSource(peer);
}

bool NatRendezvous::canStart(const PeerInfo& peer) const
{
    if (isActive(peer))
        return true;
    if (m_attempts.size() >= kMaxAttempts)
        return false;
    return mayKeepLowIdSource(peer);
}

bool NatRendezvous::canStart(const UpDownClient& client) const
{
    return canStart(PeerInfo::fromClient(client));
}

NatRendezvous::RouteView NatRendezvous::routeView(const UpDownClient& client) const
{
    return routeView(PeerInfo::fromClient(client));
}

NatRendezvous::RouteView NatRendezvous::routeView(const PeerInfo& peer) const
{
    RouteView v;
    v.enabled = m_env->enabled();
    v.firewalled = m_env->firewalled();
    v.dataPath = hasDataPathNow();
    v.failed = hasFailed(peer);
    v.retryInMs = retryInMs(peer);
    v.active = isActive(peer);
    for (NatPath* p : orderedPaths(peer, false))
        v.paths.push_back(p->kind());
    return v;
}

bool NatRendezvous::start(UpDownClient& client)
{
    const PeerInfo peer = PeerInfo::fromClient(client);
    if (!start(peer))
        return false;
    if (Attempt* a = findForPeer(peer); a && a->role == Role::Requester)
        a->client = &client;
    return true;
}

bool NatRendezvous::start(const PeerInfo& peer)
{
    if (isActive(peer))
        return true;
    if (!canStart(peer))
        return false;

    const uint64 now = m_env->now();
    for (NatPath* p : orderedPaths(peer)) {
        auto a = std::make_unique<Attempt>();
        a->id = m_nextId++;
        a->role = Role::Requester;
        a->path = p->kind();
        a->peer = peer;
        a->startKey = peerKey(peer);
        a->startedMs = now;
        a->deadlineMs = now + kAttemptTimeoutMs;
        a->triedPaths = static_cast<uint8>(1u << static_cast<unsigned>(p->kind()));
        if (!p->request(*a))
            continue;
        logDebug([&]() -> QString { return QStringLiteral("NAT-T: rendezvous #%1 via %2 for %3")
                     .arg(argStr(a->id), QLatin1StringView(pathName(a->path)), argStr(peerKey(peer))); });
        m_attempts.push_back(std::move(a));
        countNatt(&NattCounters::requests);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Attempts
// ---------------------------------------------------------------------------

Attempt* NatRendezvous::findAttempt(const std::function<bool(const Attempt&)>& pred) const
{
    for (const auto& a : m_attempts) {
        if (!a->finished && pred(*a))
            return a.get();
    }
    return nullptr;
}

std::vector<Attempt*> NatRendezvous::findAll(const std::function<bool(const Attempt&)>& pred) const
{
    std::vector<Attempt*> out;
    for (const auto& a : m_attempts) {
        if (!a->finished && pred(*a))
            out.push_back(a.get());
    }
    return out;
}

Attempt* NatRendezvous::findForPeer(const PeerInfo& peer) const
{
    return findAttempt([&](const Attempt& a) {
        if (peer.hashKnown && a.peer.hashKnown)
            return a.peer.hash == peer.hash;
        return peer.clientID != 0 && a.peer.clientID == peer.clientID
            && a.peer.serverAddress == peer.serverAddress
            && (a.peer.serverPort == 0 || peer.serverPort == 0 || a.peer.serverPort == peer.serverPort);
    });
}

std::vector<const Attempt*> NatRendezvous::attempts() const
{
    std::vector<const Attempt*> out;
    for (const auto& a : m_attempts)
        out.push_back(a.get());
    return out;
}

NatRendezvous::NoticeRefusal NatRendezvous::noticeAllowed(const PeerInfo& peer, const Address& from)
{
    const uint64 now = m_env->now();
    if (auto it = m_recentDone.constFind(peerKey(peer));
        it != m_recentDone.cend() && now - *it < kRepeatNoticeMs)
        return NoticeRefusal::Repeat;
    if (auto it = m_noticeFailed.constFind(peerKey(peer));
        it != m_noticeFailed.cend() && now - *it < kNoticeRetryMs)
        return NoticeRefusal::Limit;
    const QString ipKey = from.toString();
    if (auto it = m_noticeByIp.constFind(ipKey);
        it != m_noticeByIp.cend() && now - *it < kNoticePerIpMs)
        return NoticeRefusal::Limit;
    m_noticeByIp.insert(ipKey, now);
    return NoticeRefusal::None;
}

Attempt* NatRendezvous::acceptNotice(PathKind kind, const PeerInfo& peer, const Endpoint& peerUdp,
                                     uint16 peerTcpPort, NoticeRefusal* refusal)
{
    NoticeRefusal dummy = NoticeRefusal::None;
    NoticeRefusal& why = refusal ? *refusal : dummy;
    why = NoticeRefusal::None;
    if (!m_env->enabled()) {
        why = NoticeRefusal::Disabled;
        return nullptr;
    }
    if (Attempt* existing = findForPeer(peer)) {
        endpointKnown(*existing, peerUdp, peerTcpPort);
        return existing;
    }
    if (peerUdp.port() == 0 || !udpAllowed(peerUdp.address())) {
        logDebug([&]() -> QString { return QStringLiteral("NAT-T: %1 notice for %2 dropped (endpoint %3)")
                     .arg(QLatin1StringView(pathName(kind)), peerKey(peer), peerUdp.toString()); });
        why = NoticeRefusal::Endpoint;
        return nullptr;
    }
    why = m_attempts.size() >= kMaxAttempts ? NoticeRefusal::Limit : noticeAllowed(peer, peerUdp.address());
    if (why != NoticeRefusal::None)
        return nullptr;

    const uint64 now = m_env->now();
    auto a = std::make_unique<Attempt>();
    a->id = m_nextId++;
    a->role = Role::Target;
    a->path = kind;
    a->peer = peer;
    a->startKey = peerKey(peer);
    a->startedMs = now;
    a->deadlineMs = now + kAttemptTimeoutMs;
    Attempt* raw = a.get();
    m_attempts.push_back(std::move(a));
    countNatt(&NattCounters::answers);
    logDebug([&]() -> QString { return QStringLiteral("NAT-T: %1 notice #%2: %3 at %4")
                 .arg(QLatin1StringView(pathName(kind)), argStr(raw->id),
                      argStr(peerKey(peer)), argStr(peerUdp.toString())); });
    endpointKnown(*raw, peerUdp, peerTcpPort);
    return raw;
}

void NatRendezvous::endpointKnown(Attempt& a, const Endpoint& udp, uint16 tcpPort)
{
    if (a.finished)
        return;
    if (udp.port() == 0 || !udpAllowed(udp.address())) {
        fail(a, QStringLiteral("bad peer endpoint %1").arg(udp.toString()));
        return;
    }
    if (tcpPort != 0)
        a.peerTcpPort = tcpPort;
    if (udp.address().isIPv6())
        a.peerUdp6 = udp;
    a.peerUdp = udp;
    a.refused = false;   // a later request got through

    const uint64 now = m_env->now();
    if (a.state == Attempt::State::Requested)
        a.state = Attempt::State::Punching;
    a.punchUntilMs = now + kPunchWindowMs;
    a.deadlineMs = std::max(a.deadlineMs, now + kPunchWindowMs + kRequesterDialDelay);
    sendPunch(a);
    if (!a.peerHandoffSeen)
        sendHandoff(a, false);
    if (m_env->quicAvailable())
        m_env->armQuic(a);

    if (!a.endpointReported) {
        a.endpointReported = true;
        countNatt(&NattCounters::punches);
        logDebug([&]() -> QString { return QStringLiteral("NAT-T: #%1 peer endpoint %2 (%3)")
                     .arg(argStr(a.id), argStr(udp.toString()), QLatin1StringView(pathName(a.path))); });
        emit peerEndpointReady(a.peer.hash, udp, a.role);
    }
}

void NatRendezvous::addPeerUdp6(Attempt& a, const Endpoint& udp6)
{
    if (a.finished || a.state == Attempt::State::Requested || !udp6.address().isIPv6()
        || udp6.port() == 0 || a.peerUdp6 == udp6 || m_env->ourPublicIPv6().isNull()
        || !isGoodIP(udp6.address()) || !m_env->admit(udp6.address()))
        return;
    a.peerUdp6 = udp6;
    logDebug([&]() -> QString { return QStringLiteral("NAT-T: #%1 peer IPv6 endpoint %2")
                 .arg(argStr(a.id), argStr(udp6.toString())); });
    m_env->sendPeerUdp(std::make_unique<Packet>(OP_HOLEPUNCH, 0, OP_EMULEPROT), udp6,
                       peerCryptHash(a, true));
    if (!a.peerHandoffSeen)
        sendHandoff(a, false);
    if (m_env->quicAvailable())
        m_env->armQuic(a);
}

void NatRendezvous::switchToUdp6(Attempt& a, const Endpoint& udp6)
{
    if (a.peerUdp6 == udp6)
        return;   // a repeat: the dial may be out
    addPeerUdp6(a, udp6);
    if (a.peerUdp6 != udp6)
        return;
    const uint64 now = m_env->now();
    a.punchUntilMs = now + kPunchWindowMs;
    a.deadlineMs = std::max(a.deadlineMs, now + kPunchWindowMs + kRequesterDialDelay);
    redialQuic(a);
}

void NatRendezvous::addHintedUdp6(Attempt& a, const Endpoint& udp6)
{
    // not peerUdp6: a dead or wrong hint would take the one QUIC dial from a working IPv4
    // path, and shut out a handoff from another IPv6 source of the peer
    if (a.finished || a.role != Role::Requester || !a.offeredUdp6 || a.peerHandoffSeen
        || a.peerUdp6.port() != 0 || a.hintedUdp6.size() >= kMaxHintedUdp6
        || std::ranges::find(a.hintedUdp6, udp6) != a.hintedUdp6.end()
        || !udp6.address().isIPv6() || udp6.port() == 0
        || !isGoodIP(udp6.address()) || !m_env->admit(udp6.address()))
        return;
    a.hintedUdp6.push_back(udp6);
    logDebug([&]() -> QString { return QStringLiteral("NAT-T: #%1 punching hinted IPv6 endpoint %2")
                 .arg(argStr(a.id), argStr(udp6.toString())); });
    m_env->sendPeerUdp(std::make_unique<Packet>(OP_HOLEPUNCH, 0, OP_EMULEPROT), udp6,
                       peerCryptHash(a, true));
}

void NatRendezvous::fail(Attempt& a, const QString& why)
{
    if (a.finished)
        return;
    a.finished = true;
    a.state = Attempt::State::Failed;
    logDebug([&]() -> QString { return QStringLiteral("NAT-T: #%1 %2 failed: %3")
                 .arg(argStr(a.id), argStr(peerKey(a.peer)), argStr(why)); });
    const uint64 now = m_env->now();
    remember(m_recentDone, a, now);
    if (a.role == Role::Requester) {
        // a limit or a gone buddy may pass later; anything else: not again this session
        remember(a.refused || a.retryLater ? m_retryLater : m_failedPeers, a, now);
        m_env->attemptFailed(a);
    } else {
        remember(m_noticeFailed, a, now);
    }
    countNatt(a.role == Role::Requester ? &NattCounters::requestsFailed : &NattCounters::answersFailed);
    emit attemptFinished(a.id, false);
}

void NatRendezvous::failOrNext(Attempt& a, const QString& why)
{
    if (!tryNextPath(a, why))
        fail(a, why);
}

void NatRendezvous::finish(Attempt& a, bool connected)
{
    if (a.finished)
        return;
    a.finished = true;
    remember(m_recentDone, a, m_env->now());
    logDebug([&]() -> QString { return QStringLiteral("NAT-T: #%1 %2 connected").arg(argStr(a.id), argStr(peerKey(a.peer))); });
    const bool req = a.role == Role::Requester;
    countNatt(connected ? (req ? &NattCounters::requestsOk : &NattCounters::answersOk)
                        : (req ? &NattCounters::requestsFailed : &NattCounters::answersFailed));
    emit attemptFinished(a.id, connected);
}

void NatRendezvous::removeFinished()
{
    std::erase_if(m_attempts, [](const auto& a) { return a->finished; });
}

// ---------------------------------------------------------------------------
// Tick
// ---------------------------------------------------------------------------

void NatRendezvous::process()
{
    for (const auto& p : m_paths)
        p->tick();
    processFast();   // also without an event loop (tests)

    const uint64 now = m_env->now();
    m_failureSent.removeIf([now](const auto& it) { return now - it.value() >= kFailurePerIpMs; });
    m_retryLater.removeIf([now](const auto& it) { return now - it.value() >= kRetryLaterMs; });
    m_deadBuddyRoutes.removeIf([now](const auto& it) { return now - it.value() >= kRetryLaterMs; });
    // Index loop: paths may add attempts while we run.
    for (size_t i = 0; i < m_attempts.size(); ++i) {
        Attempt& a = *m_attempts[i];
        if (a.finished)
            continue;
        if (now >= a.deadlineMs) {
            if (!tryNextPath(a, QStringLiteral("timed out")))
                fail(a, QStringLiteral("timeout"));
            continue;
        }
        if (NatPath* p = path(a.path))
            p->repeat(a);
        if (a.finished || a.state == Attempt::State::Requested)
            continue;

        if (now < a.punchUntilMs && now - a.lastPunchMs >= kPunchIntervalMs)
            sendPunch(a);
        if (!a.peerHandoffSeen && now - a.lastHandoffMs >= kHandoffIntervalMs)
            sendHandoff(a, false);
        evaluateDial(a);
        if (!a.finished && m_env->peerConnected(a))
            finish(a, true);
    }
    removeFinished();

    // Rate-cap bookkeeping only needs the recent past.
    for (auto it = m_noticeByIp.begin(); it != m_noticeByIp.end();)
        it = (now - *it >= kNoticePerIpMs) ? m_noticeByIp.erase(it) : std::next(it);
    for (auto it = m_noticeFailed.begin(); it != m_noticeFailed.end();)
        it = (now - *it >= kNoticeRetryMs) ? m_noticeFailed.erase(it) : std::next(it);
    for (auto it = m_recentDone.begin(); it != m_recentDone.end();)
        it = (now - *it >= kRepeatNoticeMs) ? m_recentDone.erase(it) : std::next(it);
}

void NatRendezvous::processFast()
{
    bool wanted = false;
    for (const auto& p : m_paths)
        wanted = p->fastTick() || wanted;
    if (!wanted)
        m_fastTimer.stop();
}

void NatRendezvous::wantFastTick()
{
    if (!m_fastTimer.isActive())
        m_fastTimer.start();
}

bool NatRendezvous::udpAllowed(const Address& addr) const
{
    // our UDP bypasses the proxy: over IPv6 it would show the address nobody was told
    return m_env->admit(addr) && !(addr.isIPv6() && m_env->proxied());
}

bool NatRendezvous::applyPeerCrypt(Attempt& a, uint8 cryptOptions)
{
    a.peer.cryptOptions = cryptOptions;
    a.peer.cryptKnown = true;
    if (cryptCompatible(m_env->ourConnectOptions(), cryptOptions))
        return true;
    fail(a, QStringLiteral("crypt mismatch (peer 0x%1)").arg(cryptOptions, 0, 16));
    return false;
}

// ---------------------------------------------------------------------------
// Punch + handoff
// ---------------------------------------------------------------------------

const uint8* NatRendezvous::peerCryptHash(const Attempt& a, bool plainWhenUnknown) const
{
    // An unverified hash (foreign wake) is only good as a key, until the peer's own arrives.
    const uint8* hash = a.peer.hashKnown        ? a.peer.hash.data()
                        : a.peer.cryptHashKnown ? a.peer.cryptHash.data()
                                                : nullptr;
    if (!hash)
        return nullptr;
    // Crypt bits from the server: obfuscate from the first packet iff the peer can read it.
    if (a.peer.cryptKnown)
        return (a.peer.cryptOptions & CONNECT_OPT_CRYPT_SUPPORTED) ? hash : nullptr;
    return plainWhenUnknown ? nullptr : hash;
}

void NatRendezvous::sendPunch(Attempt& a)
{
    a.lastPunchMs = m_env->now();
    m_env->sendPeerUdp(std::make_unique<Packet>(OP_HOLEPUNCH, 0, OP_EMULEPROT), a.peerUdp,
                       peerCryptHash(a, true));
    // keep the IPv6 mapping open for QUIC when a later endpoint replaced it
    if (a.peerUdp6.port() != 0 && a.peerUdp6 != a.peerUdp)
        m_env->sendPeerUdp(std::make_unique<Packet>(OP_HOLEPUNCH, 0, OP_EMULEPROT), a.peerUdp6,
                           peerCryptHash(a, true));
    // hinted ones only until the peer's real endpoint is known
    if (a.peerUdp6.port() == 0 && !a.peerHandoffSeen) {
        for (const Endpoint& hinted : a.hintedUdp6)
            m_env->sendPeerUdp(std::make_unique<Packet>(OP_HOLEPUNCH, 0, OP_EMULEPROT), hinted,
                               peerCryptHash(a, true));
    }
}

void NatRendezvous::sendHandoff(Attempt& a, bool answer)
{
    a.lastHandoffMs = m_env->now();
    const Address v6 = m_env->ourPublicIPv6();
    const bool withV6 = v6.isIPv6();
    auto packet = std::make_unique<Packet>(OP_NATT_FRAME_IPV6HANDOFF,
                                           withV6 ? kHandoffFullSize : kHandoffBaseSize,
                                           OP_UDPRESERVEDPROT2);
    auto* out = reinterpret_cast<uint8*>(packet->pBuffer);
    out[0] = kHandoffVersion;
    out[1] = static_cast<uint8>((withV6 ? kHandoffHasIPv6 : 0) | (answer ? kHandoffAnswer : 0) | kHandoffCaps);
    pokeUInt32(out + 2, m_env->ourClientID());
    const Hash16 hash = m_env->ourHash();
    std::memcpy(out + 6, hash.data(), 16);
    out[22] = static_cast<uint8>(m_env->ourConnectOptions() | (m_env->quicAvailable() ? CONNECT_OPT_NATT_QUIC : 0));
    pokeUInt16(out + 23, m_env->ourTcpPort());
    if (withV6)
        std::memcpy(out + 25, v6.ipv6Bytes().data(), 16);
    // also over IPv6 when known: the IPv4 punch may never open (symmetric NAT)
    if (a.peerUdp6.port() != 0 && a.peerUdp6 != a.peerUdp)
        m_env->sendPeerUdp(std::make_unique<Packet>(*packet), a.peerUdp6, peerCryptHash(a, false));
    m_env->sendPeerUdp(std::move(packet), a.peerUdp, peerCryptHash(a, false));
}

void NatRendezvous::evaluateDial(Attempt& a)
{
    if (a.finished || a.awaitingInfo)
        return;
    // a peer whose handoff says no QUIC: TCP/IPv6 or nothing
    const bool quic = m_env->quicAvailable() && !a.peerNoQuic;
    const bool v6Both = a.peerHandoffSeen && !a.peerIPv6.isNull() && m_env->canDialIPv6();
    // A punched IPv6 UDP endpoint (PR_NAT SYNC_IPV6) passes stateful IPv6 firewalls,
    // a TCP/IPv6 connect may not: QUIC first, TCP/IPv6 as the fallback.
    if (quic && a.peerUdp6.port() != 0) {
        evaluateQuicDial(a, QuicDialMode::First);
        if (v6Both && !a.finished)
            evaluateTcpDial(a, true);
        return;
    }
    if (!v6Both) {
        if (quic) {
            evaluateQuicDial(a, QuicDialMode::Only);
            return;
        }
        if (a.peerHandoffSeen)
            fail(a, a.peerNoQuic ? QStringLiteral("no shared transport (peer has no QUIC, no IPv6 on one side)")
                                 : QStringLiteral("no IPv6 on one side"));
        return;   // a peer without the handoff: the timeout ends it
    }
    evaluateTcpDial(a, false);
    if (quic && !a.finished)
        evaluateQuicDial(a, QuicDialMode::AfterTcp);
}

void NatRendezvous::evaluateTcpDial(Attempt& a, bool fallback)
{
    if (a.dialed)
        return;
    // behind a proxy we named no IPv6: the peer cannot dial us, whatever its role
    if (m_env->proxied()) {
        if (!m_env->peerConnected(a))
            dial(a);
        return;
    }
    // A 30-byte 0x61 names the dialer (ed2k-server#39); both sides of such a pair obey it.
    if (a.serverRole == 1)
        return;
    const uint64 now = m_env->now();
    // ed2k-server#40: after a foreign callback the requester dials. The woken target waits
    // and dials only late, for a requester whose own dial cannot reach it.
    if (a.foreignWake && a.role == Role::Target) {
        if (a.dialAtMs == 0)
            a.dialAtMs = now + kForeignTargetDialFallbackMs;
        else if (now >= a.dialAtMs && !m_env->peerConnected(a))
            dial(a);
        return;
    }
    const bool foreignRequester = a.role == Role::Requester && a.path == PathKind::ForeignCallback;
    if (!fallback && (a.role == Role::Target || a.serverRole == 0 || foreignRequester)) {
        dial(a);
        return;
    }
    if (a.dialAtMs == 0)
        a.dialAtMs = now + kRequesterDialDelay;
    else if (now >= a.dialAtMs && !m_env->peerConnected(a))
        dial(a);
}

void NatRendezvous::evaluateQuicDial(Attempt& a, QuicDialMode mode)
{
    if (a.quicDialed)
        return;
    // only once the punch has started: the peer's endpoint is known
    if (a.state == Attempt::State::Requested || a.peerUdp.port() == 0)
        return;
    // the downloader dials (both peer stacks expect that); a 30-byte 0x61 may say otherwise
    bool weDial = a.role == Role::Requester;
    // Woken with requester ID 0 (ed2k-server#40): punch and wait to be dialled. We have no
    // hash to obfuscate with, and the requester only takes Initials once its 0xA7 came.
    if (a.foreignWake && a.role == Role::Target)
        return;
    if (a.serverRole == 0)
        weDial = true;
    else if (a.serverRole == 1)
        weDial = false;
    const uint64 now = m_env->now();
    if (a.quicDialAtMs == 0) {
        uint64 delay = 0;
        switch (mode) {
        case QuicDialMode::AfterTcp:
            delay = weDial ? kQuicAfterTcpMs : kQuicAfterTcpTargetMs;
            break;
        case QuicDialMode::First:
            delay = weDial ? kQuicDialDelayMs : kQuicTargetFallbackMs;
            break;
        case QuicDialMode::Only:
            delay = !weDial ? kQuicTargetFallbackMs
                  : (m_env->ourPublicIPv6().isNull() || a.peerSentNoAddress) ? kQuicDialDelayMs
                                                                             : kQuicDialDelayV6Ms;
            break;
        }
        a.quicDialAtMs = now + delay;
        return;
    }
    if (now >= a.quicDialAtMs && !m_env->peerConnected(a) && !m_env->quicActive(a))
        dialQuic(a);
}

void NatRendezvous::dialQuic(Attempt& a)
{
    a.quicDialed = true;
    a.state = Attempt::State::Dialed;
    logDebug([&]() -> QString { return QStringLiteral("NAT-T: #%1 QUIC dialing %2").arg(argStr(a.id), argStr(a.quicEndpoint().toString())); });
    m_env->dialPeerQuic(a);
}

void NatRendezvous::redialQuic(Attempt& a)
{
    a.quicDialed = false;
    a.quicDialAtMs = 0;
}

void NatRendezvous::dial(Attempt& a)
{
    a.dialed = true;
    a.state = Attempt::State::Dialed;
    logDebug([&]() -> QString { return QStringLiteral("NAT-T: #%1 dialing [%2]:%3")
                 .arg(argStr(a.id), argStr(a.peerIPv6.toString()), argStr(a.peerTcpPort)); });
    m_env->dialPeer(a, a.peerIPv6);
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

bool NatRendezvous::handleServerTcp(uint8 opcode, const QByteArray& payload)
{
    if (!m_env->enabled())
        return false;
    return std::ranges::any_of(m_paths, [&](const auto& p) { return p->handleServerTcp(opcode, payload); });
}

bool NatRendezvous::handleServerDatagram(const Endpoint& from, const uint8* data, qsizetype len)
{
    if (!m_env->enabled() || len < 2)
        return false;
    return std::ranges::any_of(m_paths, [&](const auto& p) { return p->handleServerUdp(from, data, len); });
}

void NatRendezvous::handlePeerPacket(uint8 opcode, const uint8* data, uint32 size, const Endpoint& from)
{
    if (!m_env->enabled())
        return;
    for (const auto& p : m_paths) {
        if (p->handlePeerPacket(opcode, data, size, from))
            return;
    }
    if (opcode == OP_HOLEPUNCH)
        handleHolePunch(from);
    else if (opcode == OP_NATT_ADDR_ECHO)
        handleAddrEcho(data, size, from);
}

void NatRendezvous::handleFrame(uint8 frameType, const uint8* data, uint32 size, const Endpoint& from,
                                bool obfuscated)
{
    if (!m_env->enabled())
        return;
    if (frameType == OP_NATT_FRAME_IPV6HANDOFF) {
        handleHandoff(data, size, from);
        return;
    }
    if (frameType == OP_NATT_FRAME_FAILED) {
        handleFailure(data, size, from);
        return;
    }
    m_env->handleQuicFrame(frameType, data, size, from, obfuscated);
}

void NatRendezvous::handleUndecodable(const Endpoint& from)
{
    if (!m_env->enabled() || !from.address().isIPv4())
        return;
    Attempt* a = punchingFrom(from);
    if (!a || a->echoSent)
        return;
    a->echoSent = true;
    // Obfuscated only: a fixed-layout plain datagram is an easy DPI signature. The peer can
    // decode it, since we key with our IP and that is the source it sees.
    const uint8* crypt = peerCryptHash(*a, false);
    if (!crypt) {
        logDebug([&]() -> QString { return QStringLiteral("NAT-T: #%1 undecodable datagram from %2, no hash for an echo")
                     .arg(argStr(a->id), argStr(from.toString())); });
        return;
    }
    auto packet = std::make_unique<Packet>(OP_NATT_ADDR_ECHO, kAddrEchoSize, OP_EMULEPROT);
    auto* out = reinterpret_cast<uint8*>(packet->pBuffer);
    pokeUInt32(out, from.address().toNetworkUint32());
    pokeUInt16(out + 4, from.port());
    m_env->sendPeerUdp(std::move(packet), from, crypt);
    logDebug([&]() -> QString { return QStringLiteral("NAT-T: #%1 undecodable datagram, echoed %2")
                 .arg(argStr(a->id), argStr(from.toString())); });
}

void NatRendezvous::handleBuddyRelay(const Endpoint& requester, const uint8* data, uint32 size,
                                     const UpDownClient& served)
{
    if (!m_env->enabled())
        return;
    if (auto* kad = dynamic_cast<KadBuddyNatPath*>(path(PathKind::KadBuddy)))
        kad->onBuddyRelay(requester, data, size, KadBuddyNatPath::ServedPeer::fromClient(served));
}

void NatRendezvous::handleServedRefresh(const UpDownClient& served)
{
    if (!m_env->enabled())
        return;
    if (auto* kad = dynamic_cast<KadBuddyNatPath*>(path(PathKind::KadBuddy)))
        kad->onServedRefresh(KadBuddyNatPath::ServedPeer::fromClient(served));
}

QByteArray NatRendezvous::ownServedBlock() const
{
    return m_env->enabled() ? KadBuddyNatPath::extUdp6(KadBuddyNatPath::kExtServedUdp6, m_env->ourUdp6())
                            : QByteArray();
}

bool NatRendezvous::handleRendezvousFromBuddy(const Endpoint& requester, const uint8* data, uint32 size)
{
    if (!m_env->enabled())
        return false;
    if (auto* kad = dynamic_cast<KadBuddyNatPath*>(path(PathKind::KadBuddy)))
        return kad->onRendezvous(requester, data, size);
    return false;
}

void NatRendezvous::handleHolePunch(const Endpoint& from)
{
    Attempt* a = findAttempt([&](const Attempt& x) {
        return sameHost(x.peerUdp, from.address()) || sameHost(x.peerUdp6, from.address())
            || sameHost(x.peer.kadEndpoint, from.address());
    });
    if (!a)
        return;
    if (a->state == Attempt::State::Requested) {
        endpointKnown(*a, from);
        return;
    }
    // Its firewall lets us in now and may have dropped our handoffs before: one more at once,
    // the repeats go on. Once: a forged punch must not aim frames at the endpoint (aMule).
    if (from == a->peerUdp6 && !a->peerHandoffSeen && !a->punchAnswered) {
        a->punchAnswered = true;
        sendHandoff(*a, false);
    }
    // The datagram's source is the mapping that actually works.
    if (sameHost(a->peerUdp, from.address()) && a->peerUdp.port() != from.port()) {
        logDebug([&]() -> QString { return QStringLiteral("NAT-T: #%1 peer port %2 -> %3")
                     .arg(argStr(a->id), argStr(a->peerUdp.port()), argStr(from.port())); });
        a->peerUdp = from;
        if (m_env->quicAvailable())
            m_env->armQuic(*a);
    }
}

void NatRendezvous::handleHandoff(const uint8* data, uint32 size, const Endpoint& from)
{
    if (size < kHandoffBaseSize || data[0] < kHandoffVersion)
        return;
    const uint8 flags = data[1];
    const uint32 clientID = peekUInt32(data + 2);
    Hash16 hash{};
    std::memcpy(hash.data(), data + 6, 16);
    const uint16 tcpPort = peekUInt16(data + 23);

    // Only for an attempt we started or accepted, and only from its peer.
    Attempt* a = findAttempt([&](const Attempt& x) {
        const bool fromPeer = sameHost(x.peerUdp, from.address()) || sameHost(x.peerUdp6, from.address())
                           || sameHost(x.peer.kadEndpoint, from.address());
        // we sent our IPv6 UDP endpoint in a Kad rendezvous: the target answers there
        // from an address we never saw, so its hash must match
        const bool offered = x.offeredUdp6 && from.address().isIPv6() && x.peerUdp6.port() == 0
                          && x.peer.hashKnown;
        return (fromPeer || offered) && (!x.peer.hashKnown || x.peer.hash == hash);
    });
    if (!a) {
        // A late repeat for an attempt that just ended is expected; anything else is noise.
        const QString key = QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(hash.data()), 16).toHex());
        if (!m_recentDone.contains(key))
            logDebug([&]() -> QString { return QStringLiteral("NAT-T: unsolicited handoff from %1 dropped").arg(from.toString()); });
        return;
    }
    if (a->state == Attempt::State::Requested)
        endpointKnown(*a, from, tcpPort);
    if (a->finished)
        return;

    if (!a->peer.hashKnown) {
        a->peer.hash = hash;
        a->peer.hashKnown = true;
    }
    if (a->peer.clientID == 0)
        a->peer.clientID = clientID;
    if (tcpPort != 0)
        a->peerTcpPort = tcpPort;
    if (sameHost(a->peerUdp, from.address()))
        a->peerUdp = from;
    if (sameHost(a->peerUdp6, from.address()))
        a->peerUdp6 = from;
    a->peerHandoffSeen = true;
    // older handoffs carry crypt bits only: a missing QUIC bit counts only with the caps flag
    a->peerNoQuic = (flags & kHandoffCaps) && !(data[22] & CONNECT_OPT_NATT_QUIC);
    if (from.address().isIPv6() && a->peerUdp6.port() == 0) {
        addPeerUdp6(*a, from);
        // the QUIC dial went to IPv4 before we knew this path: it gets its own (an aMule
        // source never dials)
        if (a->quicDialed && a->peerUdp6.port() != 0)
            redialQuic(*a);
    }

    a->peerIPv6 = Address();
    a->peerSentNoAddress = true;
    if ((flags & kHandoffHasIPv6) && size >= kHandoffFullSize) {
        const Address v6 = Address::fromIPv6Bytes(data + 25);
        if (v6.isIPv6() && isGoodIP(v6) && m_env->admit(v6)) {
            a->peerIPv6 = v6;
            a->peerSentNoAddress = false;
        }
    }
    if (!(flags & kHandoffAnswer))
        sendHandoff(*a, true);
    evaluateDial(*a);
}

bool NatRendezvous::acceptDirectUdp(const uint8* peerHash, const Endpoint& from, uint16 tcpPort,
                                    uint8 connectOptions)
{
    if (!m_env->enabled() || !m_env->quicAvailable() || !m_env->firewalled())
        return false;
    PeerInfo peer;
    std::memcpy(peer.hash.data(), peerHash, 16);
    peer.hashKnown = true;
    peer.kadEndpoint = from;
    peer.cryptOptions = static_cast<uint8>(connectOptions & 0x07);
    peer.cryptKnown = true;
    if (!cryptCompatible(m_env->ourConnectOptions(), peer.cryptOptions))
        return false;
    NoticeRefusal why = NoticeRefusal::None;
    if (acceptNotice(PathKind::DirectUdp, peer, from, tcpPort, &why))
        return true;
    if (why == NoticeRefusal::Limit)
        refuseDirectUdp(peerHash, from, connectOptions);
    return false;
}

void NatRendezvous::refuseDirectUdp(const uint8* peerHash, const Endpoint& from, uint8 connectOptions)
{
    // only what we would serve otherwise (acceptDirectUdp)
    if (!m_env->enabled() || !m_env->quicAvailable() || !m_env->firewalled())
        return;
    const Hash16 ours = m_env->ourHash();
    sendFailure(from, ours.data(), FailReason::Refused,
                (connectOptions & CONNECT_OPT_CRYPT_SUPPORTED) ? peerHash : nullptr);
}

void NatRendezvous::handleBuddyRelayRefused(const Endpoint& requester, const uint8* data, uint32 size,
                                            FailReason reason)
{
    if (!m_env->enabled())
        return;
    if (auto* kad = dynamic_cast<KadBuddyNatPath*>(path(PathKind::KadBuddy)))
        kad->onRelayRefused(requester, data, size, reason);
}

void NatRendezvous::sendFailure(const Endpoint& to, const uint8* id, FailReason reason, const uint8* cryptHash)
{
    if (!m_env->enabled() || to.port() == 0 || !m_env->admit(to.address()))
        return;
    // a request's source can be forged: at most one frame per address every 3 s
    const uint64 now = m_env->now();
    const QString key = to.address().toString();
    if (auto it = m_failureSent.constFind(key); it != m_failureSent.cend() && now - *it < kFailurePerIpMs)
        return;
    m_failureSent.insert(key, now);
    auto packet = std::make_unique<Packet>(OP_NATT_FRAME_FAILED, kFailureSize, OP_UDPRESERVEDPROT2);
    auto* out = reinterpret_cast<uint8*>(packet->pBuffer);
    std::memcpy(out, id, 16);
    out[16] = static_cast<uint8>(reason);
    m_env->sendPeerUdp(std::move(packet), to, cryptHash);
    logDebug([&]() -> QString { return QStringLiteral("NAT-T: failure frame (%1) to %2")
                 .arg(QLatin1StringView(failReasonName(static_cast<uint8>(reason))), to.toString()); });
}

// ---------------------------------------------------------------------------
// Path choice
// ---------------------------------------------------------------------------

std::vector<NatPath*> NatRendezvous::orderedPaths(const PeerInfo& peer, bool probe) const
{
    std::vector<NatPath*> out;
    for (const auto& p : m_paths) {
        if (pathAllowed(*p, peer) && (probe ? p->canServe(peer) : p->canServeKnown(peer)))
            out.push_back(p.get());
    }
    // PR_NAT ahead of Lugdunum when both can serve: only an eNode-go server offers both.
    const auto lug = std::ranges::find_if(out, [](NatPath* p) { return p->kind() == PathKind::Lugdunum; });
    const auto enode = std::ranges::find_if(out, [](NatPath* p) { return p->kind() == PathKind::EnodeNat; });
    if (lug != out.end() && enode != out.end() && enode > lug)
        std::rotate(lug, enode, enode + 1);
    return out;
}

bool NatRendezvous::tryNextPath(Attempt& a, const QString& why)
{
    // Only a path that never answered is worth replacing; once an endpoint is known the
    // data path failed, and another introduction would not change that. Except after a
    // foreign callback: its answer says nothing about the punch, and the Kad buddy may
    // bring the two together over IPv6.
    if (a.role != Role::Requester)
        return false;
    const bool deadPunch = a.state != Attempt::State::Requested;
    if (deadPunch && (a.path != PathKind::ForeignCallback || a.peerHandoffSeen || m_env->peerConnected(a)))
        return false;
    const uint64 now = m_env->now();
    for (NatPath* p : orderedPaths(a.peer)) {
        const auto bit = static_cast<uint8>(1u << static_cast<unsigned>(p->kind()));
        if (a.triedPaths & bit)
            continue;
        a.triedPaths |= bit;
        const PathKind previous = a.path;
        if (deadPunch)
            forgetEndpoint(a);
        a.path = p->kind();
        a.requestCount = 0;
        a.lastRequestMs = 0;
        a.firstRequestMs = 0;
        a.lastRequest6Ms = 0;
        a.request6Count = 0;
        a.connAck = 0;
        a.deadlineMs = now + kAttemptTimeoutMs;
        if (!p->request(a))
            continue;
        a.refused = false;      // the new path has its own outcome
        a.retryLater = false;
        logDebug([&]() -> QString { return QStringLiteral("NAT-T: #%1 %2: %3, trying %4")
                     .arg(argStr(a.id),
                          QLatin1StringView(pathName(previous)), argStr(why), QLatin1StringView(pathName(a.path))); });
        return true;
    }
    return false;
}

void NatRendezvous::forgetEndpoint(Attempt& a)
{
    a.state = Attempt::State::Requested;
    a.peerUdp = {};
    a.peerUdp6 = {};
    a.punchUntilMs = 0;
    a.dialed = false;
    a.dialAtMs = 0;
    redialQuic(a);
    a.endpointReported = false;
    a.punchAnswered = false;
    a.echoSent = false;
}

void NatRendezvous::handleAddrEcho(const uint8* data, uint32 size, const Endpoint& from)
{
    if (size < kAddrEchoSize)
        return;
    Attempt* a = punchingFrom(from);
    if (!a)
        return;
    const Address ip = Address::fromNetworkOrder(peekUInt32(data));
    if (!ip.isIPv4() || !ip.isPublicIP() || ip == a->echoKeyIP)
        return;
    a->echoKeyIP = ip;
    // Toward this peer only, never our public IP. Same as our public IP: back to that.
    const bool other = ip != Address::fromNetworkOrder(m_env->ourPublicIPv4());
    m_env->setPeerKeyIPv4(from.address(), other ? ip : Address{}, true);
    logDebug([&]() -> QString { return QStringLiteral("NAT-T: #%1 peer %2 sees our UDP on %3%4")
                 .arg(argStr(a->id), argStr(from.toString()), argStr(ip.toString()),
                                 argStr(other ? QStringLiteral(", keying with it") : QString())); });
    // What we sent so far was undecodable: again with the new key
    sendPunch(*a);
    if (!a->peerHandoffSeen)
        sendHandoff(*a, false);
}

void NatRendezvous::handleFailure(const uint8* data, uint32 size, const Endpoint& from)
{
    // surplus bytes are read past: the payload may grow
    if (size < kFailureSize || std::all_of(data, data + 16, [](uint8 b) { return b == 0; }))
        return;
    const uint8 reason = data[16];
    // A requester attempt still waiting: from the buddy we sent the 0xA0 to, naming its
    // buddy ID, or from the target's address, naming its user hash.
    bool fromBuddy = false;
    Attempt* a = findAttempt([&](const Attempt& x) {
        if (x.role != Role::Requester || x.peerHandoffSeen
            || (x.path != PathKind::KadBuddy && x.path != PathKind::DirectUdp)
            || m_env->peerConnected(x) || m_env->quicActive(x))
            return false;
        if (x.path == PathKind::KadBuddy && x.peer.buddyValid && x.peer.buddyEndpoint == from
            && std::memcmp(x.peer.buddyID.data(), data, 16) == 0) {
            fromBuddy = true;
            return true;
        }
        return x.peer.hashKnown && std::memcmp(x.peer.hash.data(), data, 16) == 0
            && (sameHost(x.peer.kadEndpoint, from.address()) || sameHost(x.peerUdp, from.address()));
    });
    if (!a) {
        const uint64 now = m_env->now();
        if (m_lastFailureDropLogMs == 0 || now - m_lastFailureDropLogMs >= kFailureDropLogMs) {
            m_lastFailureDropLogMs = now;
            logDebug([&]() -> QString { return QStringLiteral("NAT-T: failure frame from %1 for no attempt dropped")
                         .arg(from.toString()); });
        }
        return;
    }
    const QString why = QStringLiteral("%1 says %2").arg(fromBuddy ? QStringLiteral("buddy") : QStringLiteral("peer"),
                                                         QLatin1StringView(failReasonName(reason)));
    if (reason == static_cast<uint8>(FailReason::Refused)) {
        a->refused = true;
        // its limits free up as their windows move: each repeat of ours may pass
        if (a->path == PathKind::KadBuddy && a->state == Attempt::State::Requested
            && a->requestCount < KadBuddyNatPath::kMaxRequests) {
            logDebug([&]() -> QString { return QStringLiteral("NAT-T: #%1 %2, repeating").arg(argStr(a->id), why); });
            return;
        }
    } else if (reason != static_cast<uint8>(FailReason::NoTransport)) {
        a->retryLater = true;   // gone buddy, or a reason we do not know
        // as aMule: the step ends; here also every other source behind that buddy route
        if (fromBuddy && reason == static_cast<uint8>(FailReason::UnknownTarget))
            m_deadBuddyRoutes.insert(buddyRouteKey(a->peer), m_env->now());
    }
    failOrNext(*a, why);
}

Attempt* NatRendezvous::punchingFrom(const Endpoint& from) const
{
    const uint64 now = m_env->now();
    return findAttempt([&](const Attempt& x) {
        return !x.finished && now < x.punchUntilMs && sameHost(x.peerUdp, from.address());
    });
}

void NatRendezvous::remember(QHash<QString, uint64>& map, const Attempt& a, uint64 now)
{
    // Under the key it started with too: a source without a hash is looked up by ID later.
    map.insert(peerKey(a.peer), now);
    if (!a.startKey.isEmpty())
        map.insert(a.startKey, now);
}

bool NatRendezvous::pathAllowed(const NatPath& path, const PeerInfo& peer) const
{
    if (path.kind() == PathKind::KadBuddy && peer.buddyValid) {
        const auto dead = m_deadBuddyRoutes.constFind(buddyRouteKey(peer));
        if (dead != m_deadBuddyRoutes.cend() && m_env->now() - *dead < kRetryLaterMs)
            return false;
    }
    // HighID: direct UDP, server and Kad callbacks reach the peer; only a peer of another
    // server needs its server's foreign callback (it wakes the peer, we dial QUIC)
    return m_env->firewalled() || path.kind() == PathKind::ForeignCallback;
}

} // namespace eMule::natt
