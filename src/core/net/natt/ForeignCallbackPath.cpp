#include "pch.h"
/// @file ForeignCallbackPath.cpp
/// @brief Foreign callback: 0xA6 with our ID 0 to the source's server, 0xA7 back.

#include "net/natt/ForeignCallbackPath.h"

#include "net/natt/NatEnv.h"
#include "net/natt/NatRendezvous.h"
#include "server/Server.h"
#include "utils/Opcodes.h"
#include "utils/OtherFunctions.h"
#include "utils/ArgStr.h"

namespace eMule::natt {

bool ForeignCallbackPath::foreignPeer(const PeerInfo& peer) const
{
    // Callback-capable targets get an odd LowID (see LugdunumNatPath::canServe).
    if (peer.clientID == 0 || !isLowID(peer.clientID) || (peer.clientID & 1) == 0)
        return false;
    if (!peer.serverAddress.isIPv4() || peer.serverPort == 0 || peerOnOurServer(peer))
        return false;
    const Server* cur = env().currentServer();
    return !(cur && cur->port() == peer.serverPort && cur->hasAddress(peer.serverAddress));
}

bool ForeignCallbackPath::canServe(const PeerInfo& peer) const
{
    // Probing here is what "a source of an active download" means: sources come in
    // through keepLowIdSource / tryToConnect, both of which ask canServe.
    return serves(peer, true);
}

bool ForeignCallbackPath::canServeKnown(const PeerInfo& peer) const
{
    return serves(peer, false);
}

std::optional<LugdunumNatPath::RequestRoute> ForeignCallbackPath::requestRoute(const Attempt& attempt)
{
    const ForeignServer fs = env().foreignServer(attempt.peer.serverAddress, attempt.peer.serverPort, true);
    if (fs.state != ForeignServer::State::Ready)
        return std::nullopt;   // status ping still out
    if (fs.crypt.key == 0 || fs.crypt.port == 0) {
        refreshKey(attempt);
        return std::nullopt;
    }
    return RequestRoute{Endpoint(fs.ipv4, fs.crypt.port), fs.crypt.key, 0};
}

void ForeignCallbackPath::refreshKey(const Attempt& attempt)
{
    env().refreshForeignServerKey(attempt.peer.serverAddress, attempt.peer.serverPort);
}

void ForeignCallbackPath::repeat(Attempt& attempt)
{
    if (attempt.role != Role::Requester)
        return;
    if (attempt.firstRequestMs == 0 && attempt.requestCount > 0)
        attempt.firstRequestMs = attempt.lastRequestMs;
    repeatIPv6(attempt);
    if (attempt.state != Attempt::State::Requested)
        return;
    const ForeignServer fs = env().foreignServer(attempt.peer.serverAddress, attempt.peer.serverPort, false);
    if (fs.state == ForeignServer::State::No) {
        hub().failOrNext(attempt, QStringLiteral("server %1:%2 has no foreign callback")
                                      .arg(argStr(attempt.peer.serverAddress.toString()), argStr(attempt.peer.serverPort)));
        return;
    }
    if (repeatDue(attempt, kRepeatMs, kMaxForeignRequests))
        sendRequest(attempt);
}

std::optional<uint32> ForeignCallbackPath::noticeKey(const Endpoint& from) const
{
    // Only from a server one of our foreign requests went to, read with its key.
    const Attempt* a = hub().findAttempt([&](const Attempt& x) {
        return asked(x, from.address());
    });
    if (!a)
        return std::nullopt;
    if (from.address().isIPv6()) {
        const auto v6 = env().foreignServerIPv6(a->peer.serverAddress, a->peer.serverPort, false);
        return v6 ? std::optional(v6->key) : std::nullopt;
    }
    return env().foreignServer(a->peer.serverAddress, a->peer.serverPort, false).crypt.key;
}

void ForeignCallbackPath::onNotice(const Endpoint& from, const uint8* data, uint32 size)
{
    const auto n = parseNotice(env(), data, size);
    if (!n) {
        log(QStringLiteral("short 0xA7 (%1 bytes) from %2").arg(size).arg(from.toString()));
        return;
    }
    log(QStringLiteral("0xA7 from %1: id %2 at %3 flags 0x%4")
            .arg(argStr(from.toString()), argStr(n->peer.clientID),
                 argStr((n->udp6.port() != 0 ? n->udp6 : n->udp).toString()),
                 argFmt(n->flags, 2, 16, QLatin1Char('0'))));
    Attempt* mine = hub().findAttempt([&](const Attempt& a) {
        return a.peer.clientID == n->peer.clientID && asked(a, from.address());
    });
    if (!mine) {
        log(QStringLiteral("0xA7 for no request of ours dropped"));
        return;
    }
    if (from.address().isIPv6())
        onIPv6Answer(*mine, *n);
    else
        onAnswer(*mine, *n);
}

bool ForeignCallbackPath::serves(const PeerInfo& peer, bool probe) const
{
    // The server takes only an obfuscated 0xA6: its key is what proves our address.
    if (env().ourUdpPort() == 0 || !(env().ourConnectOptions() & CONNECT_OPT_CRYPT_SUPPORTED)
        || !foreignPeer(peer))
        return false;
    const ForeignServer fs = env().foreignServer(peer.serverAddress, peer.serverPort, probe);
    return fs.state != ForeignServer::State::No;
}

void ForeignCallbackPath::repeatIPv6(Attempt& attempt)
{
    // LowID only: a HighID's target reaches it over IPv4. A handoff means the IPv4 punch works.
    if (attempt.firstRequestMs == 0 || !env().firewalled() || env().ourPublicIPv6().isNull()
        || attempt.peerHandoffSeen || attempt.peerUdp6.port() != 0 || env().peerConnected(attempt))
        return;
    // from the first IPv4 request on, so that the key is there when this one is due
    const auto v6 = env().foreignServerIPv6(attempt.peer.serverAddress, attempt.peer.serverPort, true);
    const uint64 now = env().now();
    if (!v6 || now - attempt.firstRequestMs < kIPv6DelayMs || attempt.request6Count >= kMaxForeignRequests
        || (attempt.request6Count > 0 && now - attempt.lastRequest6Ms < kRepeatMs))
        return;
    attempt.lastRequest6Ms = now;
    ++attempt.request6Count;
    log(QStringLiteral("#%1 no IPv4 connection, asking %2 over IPv6")
            .arg(argStr(attempt.id), argStr(v6->to.toString())));
    sendRequestTo(attempt, RequestRoute{v6->to, v6->key, 0});
}

bool ForeignCallbackPath::asked(const Attempt& attempt, const Address& from) const
{
    if (attempt.path != kind() || attempt.role != Role::Requester)
        return false;
    if (!from.isIPv6())
        return attempt.peer.serverAddress == from;
    if (attempt.request6Count == 0)
        return false;
    const auto v6 = env().foreignServerIPv6(attempt.peer.serverAddress, attempt.peer.serverPort, false);
    return v6 && v6->to.address() == from;
}

void ForeignCallbackPath::onIPv6Answer(Attempt& attempt, const CallbackNotice& notice)
{
    // the LowID may have gone to another client since we learned the source
    if (notice.peer.hashKnown && attempt.peer.hashKnown && notice.peer.hash != attempt.peer.hash) {
        log(QStringLiteral("0xA7 over IPv6 names another client, dropped"));
        return;
    }
    // unlike a bad IPv4 answer this must not end the attempt: IPv4 may still make it
    if (attempt.peerHandoffSeen || env().peerConnected(attempt) || !notice.udp6.address().isIPv6()
        || notice.udp6.port() == 0 || !isGoodIP(notice.udp6.address()) || !hub().udpAllowed(notice.udp6.address()))
        return;
    CallbackNotice n = notice;
    n.udp = notice.udp6;
    if (attempt.state == Attempt::State::Requested) {
        onAnswer(attempt, n);
        return;
    }
    if (!attempt.peer.hashKnown && n.peer.hashKnown) {
        attempt.peer.hash = n.peer.hash;
        attempt.peer.hashKnown = true;
    }
    if (!attempt.peer.cryptKnown) {
        attempt.peer.cryptOptions = n.peer.cryptOptions;
        attempt.peer.cryptKnown = true;
    }
    hub().switchToUdp6(attempt, n.udp);
}

} // namespace eMule::natt
