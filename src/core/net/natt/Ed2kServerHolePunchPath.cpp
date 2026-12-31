#include "pch.h"
/// @file Ed2kServerHolePunchPath.cpp
/// @brief ed2k-server LowID hole punch: 0x60/0x61/0x62 + 0x9F keepalive, and the
///        0x100000 extension (0x37 wake-up, 0x9F burst, 30-byte 0x61).

#include "net/natt/Ed2kServerHolePunchPath.h"

#include "net/natt/LugdunumNatPath.h"

#include "net/Packet.h"
#include "net/natt/NatEnv.h"
#include "net/natt/NatRendezvous.h"
#include "server/Server.h"
#include "utils/Opcodes.h"
#include "utils/OtherFunctions.h"
#include "utils/ArgStr.h"

#include <QMessageAuthenticationCode>

#include <cstring>

namespace eMule::natt {

bool Ed2kServerHolePunchPath::canServe(const PeerInfo& peer) const
{
    const Server* server = env().currentServer();
    // An IPv6 session has no IPv4 endpoint to hand out (0x62 reason 5), unless our token
    // 0x9F goes to the server's IPv4 (ed2k-server 0.9.87) or it pairs over IPv6 too (#69).
    // No ID parity test: an even LowID only lacks 0x1000, it may still have sent its UDP
    // port (0xF9) and be punchable. The server says no with 0x62 reason 4 (emule-qt#245).
    return server && server->supportsLowIdHolePunch() && env().ourUdpPort() != 0
        && (!keepaliveAddress(*server).isNull() || !keepaliveAddressIPv6(*server).isNull())
        && peerOnOurServer(peer);
}

bool Ed2kServerHolePunchPath::request(Attempt& attempt)
{
    sendRequest(attempt);
    return true;
}

void Ed2kServerHolePunchPath::repeat(Attempt& attempt)
{
    // Woken by 0x37 and no 0x61 followed: it came from a plain 0xA6 (Lugdunum-only
    // requester), so answer it Lugdunum's way with the reciprocal 0xA6. A foreign
    // requester (ID 0) has no ID to name: its server sends it our endpoint, we punch on.
    if (attempt.role == Role::Target && attempt.awaitingInfo && env().now() >= attempt.infoDeadlineMs) {
        attempt.awaitingInfo = false;
        if (attempt.foreignWake) {
            log(QStringLiteral("#%1: no 0x61 after a foreign 0x37, punching on").arg(attempt.id));
            return;
        }
        if (NatPath* lugdunum = hub().path(PathKind::Lugdunum)) {
            log(QStringLiteral("#%1: no 0x61 after 0x37, answering with 0xA6").arg(attempt.id));
            attempt.path = PathKind::Lugdunum;
            attempt.requestCount = 0;
            attempt.lastRequestMs = 0;
            lugdunum->request(attempt);
        }
        return;
    }
    // The server re-sends 0x61 itself; re-ask only when nothing came back.
    if (attempt.role == Role::Requester && attempt.state == Attempt::State::Requested
        && repeatDue(attempt, kRepeatMs, kMaxRequests))
        sendRequest(attempt);
}

void Ed2kServerHolePunchPath::sendRequest(Attempt& attempt)
{
    // Extension: a fresh 0x9F with each 0x60, so the 0x37 carries our current port.
    if (extensionActive())
        sendKeepalive(*env().currentServer());
    auto packet = std::make_unique<Packet>(OP_LOWID_HOLEPUNCH_REQUEST, 6, OP_EDONKEYPROT);
    auto* out = reinterpret_cast<uint8*>(packet->pBuffer);
    pokeUInt32(out, attempt.peer.clientID);
    pokeUInt16(out + 4, env().ourUdpPort());
    attempt.lastRequestMs = env().now();
    ++attempt.requestCount;
    if (!env().sendServerTcp(std::move(packet)))
        log(QStringLiteral("0x60 not sent (no server session)"));
}

void Ed2kServerHolePunchPath::tick()
{
    const Server* server = env().currentServer();
    if (!server || !server->supportsLowIdHolePunch() || !env().enabled() || env().ourUdpPort() == 0) {
        m_session = {};
        m_sessionID = 0;
        m_sentObfuscated = false;
        m_hadToken = false;
        return;
    }
    const Endpoint session(env().serverSessionAddress(), server->port());
    const bool fresh = session != m_session || env().ourClientID() != m_sessionID;
    if (fresh) {
        m_session = session;
        m_sessionID = env().ourClientID();
        m_sentObfuscated = false;
        m_splitAddress = false;
        // A key from an earlier session does not count: fetch one for this session.
        if (server->supportsHolePunchExtension() && session.address().isIPv4() && env().serverUdpCrypt().key == 0)
            env().refreshServerKey();
    }
    // The ident's token arrived after login: the proof counts from any address, send now
    const bool tokenArrived = server->hasNatToken() && !m_hadToken;
    m_hadToken = server->hasNatToken();
    if (fresh || tokenArrived)
        m_lastKeepalive6Ms = 0;
    else
        sendKeepaliveIPv6(*server);
    if (!fresh && !tokenArrived && env().now() - m_lastKeepaliveMs < kKeepaliveMs)
        return;
    // Carrier NAT with one public IPv4 for TCP and another for UDP: the server drops
    // every 0x9F from an address other than the session's (ed2k-server#40), so the
    // periodic one is wasted. The ones with 0x60 and after 0x37 still go out.
    // A token 0x9F counts from any address: never paused.
    const bool split = !server->hasNatToken() && addressSplit();
    if (split != m_splitAddress) {
        m_splitAddress = split;
        if (split)
            log(QStringLiteral("0x9F keepalive paused: server sees TCP from %1, Kad sees UDP from %2")
                    .arg(Address::fromNetworkOrder(env().serverSeenIPv4()).toString(),
                         Address::fromNetworkOrder(env().udpSeenIPv4()).toString()));
        else
            log(QStringLiteral("0x9F keepalive resumed: TCP and UDP addresses agree"));
    }
    if (split)
        m_lastKeepaliveMs = env().now();       // look again in 60 s
    else
        sendKeepalive(*server);
}

bool Ed2kServerHolePunchPath::fastTick()
{
    const Server* server = env().currentServer();
    const auto pending = hub().findAll([&](const Attempt& a) {
        return a.path == kind() && a.role == Role::Target && a.burstLeft > 0;
    });
    if (!server)
        return false;
    const uint64 now = env().now();
    bool more = false;
    for (Attempt* a : pending) {
        const uint64 due = a->burstStartMs + (kBurstCount - a->burstLeft) * kBurstStepMs;
        if (now >= due) {
            sendKeepalive(*server, a->foreignWake);
            --a->burstLeft;
        }
        more = more || a->burstLeft > 0;
    }
    return more;
}

QByteArray Ed2kServerHolePunchPath::proofMac(const std::array<uint8, 16>& token, const Hash16& hash, uint32 counter)
{
    QByteArray msg(reinterpret_cast<const char*>(hash.data()), 16);
    uint8 le[4];
    pokeUInt32(le, counter);
    msg.append(reinterpret_cast<const char*>(le), 4);
    const QByteArray key(reinterpret_cast<const char*>(token.data()), static_cast<qsizetype>(token.size()));
    return QMessageAuthenticationCode::hash(msg, key, QCryptographicHash::Sha256).left(16);
}

bool Ed2kServerHolePunchPath::sendKeepalive(const Server& server, bool foreignWake)
{
    m_lastKeepaliveMs = env().now();
    // Background re-login to this server out: ed2k-server replaces the session and its token
    // as soon as it takes the login, so our proof would count as bad. The new session sends.
    if (env().serverReloginPending()) {
        log(QStringLiteral("0x9F held: re-login to this server pending"));
        return false;
    }
    // From the client UDP socket. Extension servers take it server-key obfuscated
    // (IPv4 only), as does the burst after a foreign 0x37 (only ed2k-server sends one);
    // the others get it plain, to the server's UDP port (TCP + 4). Plain also while we
    // hold no valid key (a LowID on ed2k-server may not know its IP): the server takes
    // plain ones until it has read an obfuscated one.
    // With the session token (ed2k-server 0.9.87) it always goes plain: the server reads
    // a plain token 0x9F from any address, also after obfuscated ones, while the key is
    // bound to the address our stat ping left from. Behind a VPN or carrier NAT that
    // picks a new exit per flow the two differ and no obfuscated one decodes
    // (ed2k-server#40). An IPv6 session sends it to the server's IPv4: that hands peers
    // our IPv4 endpoint.
    const bool token = server.hasNatToken();
    const Address session = env().serverSessionAddress();
    const Address v4 = keepaliveAddress(server);
    const Address address = v4.isNull() ? session : v4;
    const ServerUdpCrypt crypt = env().serverUdpCrypt();
    const bool obfuscate = !token && (server.supportsHolePunchExtension() || foreignWake) && session.isIPv4()
        && crypt.key != 0 && crypt.port != 0 && (env().ourConnectOptions() & CONNECT_OPT_CRYPT_SUPPORTED);
    if (!obfuscate && !token && m_sentObfuscated) {
        // The server ignores plain ones now; they would not refresh our port.
        env().refreshServerKey();
        log(QStringLiteral("0x9F skipped: no server key"));
        return false;
    }
    if (token && server.natProof()) {
        sendProof(server, address);
        return true;
    }
    // <user hash 16>[<token 16>]
    const uint32 size = token ? 32 : 16;
    auto packet = std::make_unique<Packet>(OP_SERVER_NATT_KEEPALIVE, size, OP_EDONKEYPROT);
    const Hash16 hash = env().ourHash();
    std::memcpy(packet->pBuffer, hash.data(), 16);
    if (token) {
        std::memcpy(packet->pBuffer + 16, server.natToken().data(), 16);
    }
    if (obfuscate) {
        m_sentObfuscated = true;
        env().sendServerUdp(std::move(packet), Endpoint(address, crypt.port), crypt.key);
    } else {
        env().sendServerUdp(std::move(packet), Endpoint(address, static_cast<uint16>(server.port() + 4)), 0);
    }
    return true;
}

void Ed2kServerHolePunchPath::sendKeepaliveIPv6(const Server& server)
{
    const uint64 now = env().now();
    // Without an IPv4 address the normal 0x9F goes over IPv6 already.
    if (keepaliveAddress(server).isNull() || now - m_lastKeepaliveMs < kIPv6GapMs
        || (m_lastKeepalive6Ms != 0 && now - m_lastKeepalive6Ms < kKeepaliveMs) || env().serverReloginPending())
        return;
    const Address to = keepaliveAddressIPv6(server);
    if (to.isNull())
        return;
    m_lastKeepalive6Ms = now;
    sendProof(server, to);
}

void Ed2kServerHolePunchPath::sendProof(const Server& server, const Address& to)
{
    // <user hash 16><counter 4><mac 16>
    auto packet = std::make_unique<Packet>(OP_SERVER_NATT_KEEPALIVE, 36, OP_EDONKEYPROT);
    const Hash16 hash = env().ourHash();
    const uint32 counter = ++m_proofCounter;
    std::memcpy(packet->pBuffer, hash.data(), 16);
    pokeUInt32(packet->pBuffer + 16, counter);
    std::memcpy(packet->pBuffer + 20, proofMac(server.natToken(), hash, counter).constData(), 16);
    env().sendServerUdp(std::move(packet), Endpoint(to, static_cast<uint16>(server.port() + 4)), 0);
}

Address Ed2kServerHolePunchPath::keepaliveAddressIPv6(const Server& server) const
{
    const Address& v6 = server.nattIPv6();
    // The server named it itself: filtered like a peer's.
    if (!v6.isIPv6() || !server.natProof() || env().ourPublicIPv6().isNull() || !env().admit(v6))
        return {};
    return v6;
}

Address Ed2kServerHolePunchPath::keepaliveAddress(const Server& server) const
{
    const Address session = env().serverSessionAddress();
    if (session.isIPv4())
        return session;
    return server.hasNatToken() ? server.otherFamilyAddress(session) : Address();
}

bool Ed2kServerHolePunchPath::addressSplit() const
{
    if (!env().serverSessionAddress().isIPv4())
        return false;
    const uint32 tcp = env().serverSeenIPv4();
    const uint32 udp = env().udpSeenIPv4();
    return tcp != 0 && udp != 0 && tcp != udp;
}

bool Ed2kServerHolePunchPath::extensionActive() const
{
    const Server* server = env().currentServer();
    return server && server->supportsHolePunchExtension() && env().enabled() && env().ourUdpPort() != 0;
}

bool Ed2kServerHolePunchPath::handleServerTcp(uint8 opcode, const QByteArray& payload)
{
    const auto* data = reinterpret_cast<const uint8*>(payload.constData());
    const auto size = static_cast<uint32>(payload.size());
    if (opcode == OP_LOWID_HOLEPUNCH_INFO) {
        onInfo(data, size);
        return true;
    }
    if (opcode == OP_LOWID_HOLEPUNCH_FAIL) {
        onFail(data, size);
        return true;
    }
    // Ahead of LugdunumNatPath: on an extension server a 0x37 is our wake-up call, and
    // so is one naming requester ID 0 (foreign callback) on any server.
    if (opcode == OP_NAT_CALLBACKREQUESTED
        && (extensionActive() || (size >= LugdunumNatPath::kNoticeSize && peekUInt32(data + 6) == 0))) {
        onCallbackNotice(data, size);
        return true;
    }
    return false;
}

void Ed2kServerHolePunchPath::onInfo(const uint8* data, uint32 size)
{
    if (size < kInfoMinSize) {
        log(QStringLiteral("short 0x61 (%1 bytes)").arg(size));
        return;
    }
    const Endpoint udp4(Address::fromNetworkOrder(peekUInt32(data)), peekUInt16(data + 6));
    const Endpoint udp6 = size >= kInfoIPv6Size
        ? Endpoint(Address::fromIPv6Bytes(data + 36), peekUInt16(data + 52)) : Endpoint();
    // No IPv4 endpoint: the pair meets over IPv6 only
    const bool only6 = udp6.port() != 0 && (peekUInt32(data) == 0 || udp4.port() == 0);
    const Endpoint udp = only6 ? udp6 : udp4;
    const uint16 tcpPort = peekUInt16(data + 4);
    Hash16 hash{};
    std::memcpy(hash.data(), data + 8, 16);
    const uint8 role = data[24];
    // Fields may be appended later, never inserted: read peer_id only when present.
    const uint32 peerID = size >= kInfoIdSize ? peekUInt32(data + 25) : 0;
    // Extension pair: the peer's crypt bits, and the role byte is binding for both.
    const bool extended = size >= kInfoCryptSize;
    const auto peerCrypt = static_cast<uint8>(extended ? (data[29] & 0x07) : 0);
    // Our UDP as the server saw it: key IP toward this peer, set before the first punch
    if (size >= kInfoOwnSize && udp.address().isIPv4()) {
        const Address own = Address::fromNetworkOrder(peekUInt32(data + 30));
        if (own.isIPv4() && own.isPublicIP()) {
            const bool other = own != Address::fromNetworkOrder(env().ourPublicIPv4());
            env().setPeerKeyIPv4(udp.address(), other ? own : Address{}, false);
            if (other)
                log(QStringLiteral("0x61: server sees our UDP on %1, keying with it toward %2")
                        .arg(own.toString(), udp.address().toString()));
        }
    }
    log(QStringLiteral("0x61 peer %1 tcp %2 id %3 role %4%5")
            .arg(argStr(udp.toString()), argStr(tcpPort), argStr(peerID), argStr(role),
                 argStr(extended ? QStringLiteral(" crypt 0x%1").arg(peerCrypt, 0, 16) : QString())));

    if (peerID == kForeignPeerId) {
        onForeignInfo(hash, udp, tcpPort, peerCrypt);
        return;
    }

    const Server* server = env().currentServer();
    PeerInfo peer;
    peer.hash = hash;
    peer.hashKnown = true;
    peer.clientID = peerID;
    if (server) {
        peer.serverAddress = server->ipAddress();
        peer.serverPort = server->port();
    }
    if (extended) {
        peer.cryptOptions = peerCrypt;
        peer.cryptKnown = true;
    }
    const auto apply = [&](Attempt& a) {
        a.peer.hash = hash;
        a.peer.hashKnown = true;
        a.awaitingInfo = false;
        if (extended) {
            a.serverRole = role == 0 ? 0 : 1;
            if (!hub().applyPeerCrypt(a, peerCrypt))
                return;
        }
        hub().endpointKnown(a, udp, tcpPort);
        if (udp6.port() != 0 && !only6)
            hub().addPeerUdp6(a, udp6);
    };

    // Woken by 0x37 (extension): the 0x61 that releases us names the requester's ID.
    // A foreign requester's 0x37 had none: match its address.
    if (Attempt* woken = hub().findAttempt([&](const Attempt& a) {
            return a.path == kind() && a.role == Role::Target && a.awaitingInfo
                && (attemptForServerID(a, peerID) || (a.peer.hashKnown && a.peer.hash == hash)
                    || (a.foreignWake && a.peerUdp.address() == udp.address()));
        })) {
        apply(*woken);
        return;
    }

    // Our own request: matched by the target ID the server echoes (0.9.84+), else by hash,
    // else the single request still waiting.
    Attempt* mine = hub().findAttempt([&](const Attempt& a) {
        if (a.path != kind() || a.role != Role::Requester)
            return false;
        if (peerID != 0)
            return attemptForServerID(a, peerID);
        return a.peer.hashKnown && a.peer.hash == hash;
    });
    if (!mine && peerID == 0) {
        const auto waiting = hub().findAll([&](const Attempt& a) {
            return a.path == kind() && a.role == Role::Requester && a.state == Attempt::State::Requested;
        });
        if (waiting.size() == 1)
            mine = waiting.front();
    }
    if (mine) {
        apply(*mine);
        return;
    }
    if (extended && !cryptCompatible(env().ourConnectOptions(), peerCrypt)) {
        log(QStringLiteral("0x61 dropped: crypt mismatch"));
        return;
    }
    if (Attempt* a = hub().acceptNotice(kind(), peer, udp, tcpPort)) {
        if (extended)
            a->serverRole = role == 0 ? 0 : 1;
        if (udp6.port() != 0 && !only6)
            hub().addPeerUdp6(*a, udp6);
    }
}

void Ed2kServerHolePunchPath::onForeignInfo(const Hash16& hash, const Endpoint& udp, uint16 tcpPort,
                                            uint8 peerCrypt)
{
    // As a 0x37 naming requester ID 0: the hash is the requester's own claim, so it keys our
    // punches and nothing else, and the attempt is known by its address.
    if (Attempt* same = hub().findAttempt([&](const Attempt& x) {
            return x.foreignWake && x.peerUdp.address() == udp.address();
        })) {
        hub().endpointKnown(*same, udp, tcpPort);
        return;
    }
    if (!cryptCompatible(env().ourConnectOptions(), peerCrypt)) {
        log(QStringLiteral("foreign 0x61 dropped: crypt mismatch"));
        return;
    }
    PeerInfo peer;
    if (const Server* server = env().currentServer()) {
        peer.serverAddress = server->ipAddress();
        peer.serverPort = server->port();
    }
    peer.kadEndpoint = udp;   // keys the attempt by address (NatRendezvous::peerKey)
    peer.cryptHash = hash;
    peer.cryptHashKnown = true;
    peer.cryptOptions = peerCrypt;
    peer.cryptKnown = true;
    if (Attempt* a = hub().acceptNotice(kind(), peer, udp, tcpPort)) {
        a->foreignWake = true;
        a->serverRole = 1;    // the requester dials
    }
}

void Ed2kServerHolePunchPath::onFail(const uint8* data, uint32 size)
{
    if (size < 5)
        return;
    const uint32 target = peekUInt32(data);
    const uint8 reason = data[4];
    // A refusal only rules out this server's punch: Lugdunum, Kad buddy or direct UDP
    // may still reach the peer.
    if (Attempt* a = hub().findAttempt([&](const Attempt& x) {
            return x.path == kind() && x.role == Role::Requester && attemptForServerID(x, target);
        }))
        hub().failOrNext(*a, QStringLiteral("server refused (0x62 reason %1)").arg(reason));
}

void Ed2kServerHolePunchPath::onCallbackNotice(const uint8* data, uint32 size)
{
    const auto n = LugdunumNatPath::parseNotice(env(), data, size);
    if (!n) {
        log(QStringLiteral("short 0x37 (%1 bytes)").arg(size));
        return;
    }
    PeerInfo peer = n->peer;
    const bool foreign = peer.clientID == 0;
    if (!foreign && peer.clientID == ourID())
        return;
    log(QStringLiteral("0x37: id %1 at %2 flags 0x%3")
            .arg(argStr(peer.clientID), argStr(n->udp.toString()), argFmt(n->flags, 2, 16, QLatin1Char('0'))));
    if (foreign) {
        // Logged in elsewhere: crypt bits only when it sent them. A hash (eNode-go#4) is the
        // requester's own claim: it keys our punches, but the attempt stays keyed by address,
        // so a made-up hash cannot join or redirect an attempt for that hash's real owner.
        peer.kadEndpoint = n->udp;   // keys the attempt by address (NatRendezvous::peerKey)
        peer.cryptKnown = (n->flags & 0x07) != 0;
        if (peer.hashKnown) {
            peer.cryptHash = peer.hash;
            peer.cryptHashKnown = true;
            peer.hash = {};
            peer.hashKnown = false;
        }
        // The requester re-sends its 0xA6: a repeat 0x37 refreshes the port and, once the
        // last burst is done, bursts 0x9F again. The server answers each batch only after
        // a 0x9F (or with a port it already knows, none on eNode-go without our keepalives).
        if (Attempt* same = hub().findAttempt([&](const Attempt& x) {
                return x.foreignWake && x.peerUdp.address() == n->udp.address();
            })) {
            hub().endpointKnown(*same, n->udp);
            if (same->path == kind() && same->role == Role::Target && same->burstLeft == 0) {
                same->burstLeft = kBurstCount;
                same->burstStartMs = env().now();
                if (fastTick())
                    hub().wantFastTick();
            }
            return;
        }
    }
    if (peer.cryptKnown && !cryptCompatible(env().ourConnectOptions(), peer.cryptOptions)) {
        log(QStringLiteral("0x37 dropped: crypt mismatch"));
        return;
    }
    const bool known = !foreign && hub().findForPeer(peer) != nullptr;
    // Punching starts at once, towards the requester's freshest port.
    Attempt* a = hub().acceptNotice(kind(), peer, n->udp, 0);
    if (!a || known || a->role != Role::Target)
        return;
    a->foreignWake = foreign;
    // 0x9F at 0, 0.5 and 1 s releases the 0x61 with our fresh port; dial only as it says.
    a->awaitingInfo = true;
    a->infoDeadlineMs = env().now() + kInfoWaitMs;
    a->burstLeft = kBurstCount;
    a->burstStartMs = env().now();
    if (fastTick())
        hub().wantFastTick();
}

} // namespace eMule::natt
