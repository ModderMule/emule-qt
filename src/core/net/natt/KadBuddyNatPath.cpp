#include "pch.h"
/// @file KadBuddyNatPath.cpp
/// @brief Kad buddy rendezvous: envelope, endpoint hint, target unwrap.

#include "net/natt/KadBuddyNatPath.h"

#include "client/UpDownClient.h"
#include "net/Packet.h"
#include "net/natt/NatEnv.h"
#include "net/natt/NatRendezvous.h"
#include "utils/Opcodes.h"
#include "utils/OtherFunctions.h"

#include <algorithm>
#include <cstring>

namespace eMule::natt {

namespace {

constexpr uint8 kTransportHintNone = 0;
constexpr uint8 kTransportHintQuic = 2;

bool isZeroHash(const uint8* p)
{
    return std::all_of(p, p + 16, [](uint8 b) { return b == 0; });
}

/// visit(type, value, len) per element. False when one runs past the end or a lone byte is
/// left: that voids the whole block, what was visited too.
template <typename Visitor>
bool walkBlock(const uint8* data, uint32 size, Visitor visit)
{
    uint32 pos = 0;
    while (pos < size) {
        if (size - pos < 2)
            return false;
        const uint8 type = data[pos];
        const uint8 len = data[pos + 1];
        pos += 2;
        if (len > size - pos)
            return false;
        visit(type, data + pos, len);
        pos += len;
    }
    return true;
}

/// The elements of a block without type @p skip, as received; empty when the block is bad.
QByteArray elementsWithout(uint8 skip, const uint8* data, uint32 size)
{
    QByteArray out;
    const bool ok = walkBlock(data, size, [&](uint8 type, const uint8* value, uint8 len) {
        if (type != skip)
            out.append(reinterpret_cast<const char*>(value - 2), 2 + len);
    });
    return ok ? out : QByteArray();
}

} // namespace

KadBuddyNatPath::ServedPeer KadBuddyNatPath::ServedPeer::fromClient(const UpDownClient& client)
{
    ServedPeer s;
    if (client.hasValidHash())
        std::memcpy(s.hash.data(), client.userHash(), 16);
    // The source of its latest Kad packet to us (per client, never per IP): a NAT keeps
    // the outside port across destinations, not the inside one. Kad port as fallback.
    if (client.servedUdpPort() != 0 && client.servedUdpAddress().isIPv4()) {
        s.udp = Endpoint(client.servedUdpAddress(), client.servedUdpPort());
    } else {
        const uint16 port = client.kadPort() != 0 ? client.kadPort() : client.udpPort();
        if (client.userAddress().isIPv4() && port != 0)
            s.udp = Endpoint(client.userAddress(), port);
    }
    s.connectOptions = static_cast<uint8>(
        (client.supportsCryptLayer() ? CONNECT_OPT_CRYPT_SUPPORTED : 0)
        | (client.requestsCryptLayer() ? CONNECT_OPT_CRYPT_REQUESTED : 0)
        | (client.requiresCryptLayer() ? CONNECT_OPT_CRYPT_REQUIRED : 0));
    s.block = client.servedBlock();
    return s;
}

bool KadBuddyNatPath::canServe(const PeerInfo& peer) const
{
    return peer.hashKnown && peer.buddyValid && peer.buddyEndpoint.address().isIPv4()
        && peer.buddyEndpoint.port() != 0 && env().kadConnected() && env().ourUdpPort() != 0;
}

bool KadBuddyNatPath::request(Attempt& attempt)
{
    // Open our mapping towards the target before its punch arrives.
    const Endpoint& target = attempt.peer.kadEndpoint;
    if (target.port() != 0 && env().admit(target.address())) {
        for (int i = 0; i < kInitialPunches; ++i)
            env().sendPeerUdp(std::make_unique<Packet>(OP_HOLEPUNCH, 0, OP_EMULEPROT), target, nullptr);
    }
    sendEnvelope(attempt);
    return true;
}

void KadBuddyNatPath::repeat(Attempt& attempt)
{
    if (attempt.role == Role::Requester && attempt.state == Attempt::State::Requested
        && repeatDue(attempt, kRepeatMs, kMaxRequests))
        sendEnvelope(attempt);
}

void KadBuddyNatPath::sendEnvelope(Attempt& attempt)
{
    // Always the full 73 bytes (zeros = unknown): stock parsers read up to the hint byte,
    // so the extension block after it is safe from them.
    QByteArray block = extUdp6(kExtUdp6, env().ourUdp6());
    if (!block.isEmpty())
        attempt.offeredUdp6 = true;
    block.append(static_cast<char>(kExtReadsHintBlock)).append('\0');
    auto packet = std::make_unique<Packet>(OP_REASKCALLBACKUDP,
                                           kEnvelopeSize + kEnvelopeTailSize + static_cast<uint32>(block.size()),
                                           OP_EMULEPROT);
    auto* out = reinterpret_cast<uint8*>(packet->pBuffer);
    std::memcpy(out, attempt.peer.buddyID.data(), 16);
    std::memset(out + 16, 0, 16);              // zero file hash: embedded opcode follows
    out[32] = OP_RENDEZVOUS;
    const Hash16 ours = env().ourHash();
    std::memcpy(out + 33, ours.data(), 16);
    // transports in the opts too (eMuleAI): served nodes reading only the bits see QUIC, tail or not
    uint8 opts = env().ourConnectOptions() | CONNECT_OPT_NATT_ENDPOINT_HINT;
    if (env().quicAvailable())
        opts |= CONNECT_OPT_NATT_QUIC;
    out[49] = opts;
    std::memcpy(out + 50, attempt.peer.fileHash.data(), 16);
    const uint32 publicIP = env().ourPublicIPv4();
    pokeUInt32(out + 66, publicIP);            // self-reported; the buddy prefers what it sees
    pokeUInt16(out + 70, publicIP != 0 ? env().ourUdpPort() : uint16{0});
    out[72] = env().quicAvailable() ? kTransportHintQuic : kTransportHintNone;
    std::memcpy(out + 73, block.constData(), static_cast<size_t>(block.size()));
    attempt.lastRequestMs = env().now();
    ++attempt.requestCount;
    // Plain, like the stock reask via buddy: we do not know the buddy's Kad version.
    env().sendPeerUdp(std::move(packet), attempt.peer.buddyEndpoint, nullptr);
}

bool KadBuddyNatPath::handlePeerPacket(uint8 opcode, const uint8* data, uint32 size, const Endpoint& from)
{
    if (opcode != OP_NATT_ENDPOINT_HINT)
        return false;
    onEndpointHint(data, size, from);
    return true;
}

void KadBuddyNatPath::onEndpointHint(const uint8* data, uint32 size, const Endpoint& from)
{
    if (size < kHintSize || data[0] != kHintVersion)
        return;
    Hash16 target{};
    std::memcpy(target.data(), data + 1, 16);
    const uint8* buddyID = data + 17;
    const Endpoint udp(Address::fromNetworkOrder(peekUInt32(data + 49)), peekUInt16(data + 53));

    // Only from the target's own serving buddy, naming the buddy ID we sent to.
    Attempt* a = hub().findAttempt([&](const Attempt& x) {
        return x.path == kind() && x.role == Role::Requester && x.peer.hash == target
            && x.peer.buddyEndpoint == from
            && std::memcmp(x.peer.buddyID.data(), buddyID, 16) == 0;
    });
    if (!a) {
        log(QStringLiteral("endpoint hint from %1 dropped").arg(from.toString()));
        return;
    }
    log(QStringLiteral("endpoint hint: target at %1").arg(udp.toString()));
    hub().endpointKnown(*a, udp);
    // the served node's IPv6 endpoint: our punch opens our firewall for its handoff
    if (const Endpoint udp6 = parseExtUdp6(data + kHintSize, size - kHintSize, kExtServedUdp6); udp6.port() != 0)
        hub().addHintedUdp6(*a, udp6);
}

void KadBuddyNatPath::onBuddyRelay(const Endpoint& requester, const uint8* data, uint32 size,
                                   const ServedPeer& served)
{
    if (!isRendezvousEnvelope(data, size))
        return;
    if (!(data[49] & CONNECT_OPT_NATT_ENDPOINT_HINT) || served.udp.port() == 0
        || !env().admit(requester.address()))
        return;

    SentHint h;
    h.requester = requester;
    h.servedHash = served.hash;
    std::memcpy(h.buddyID.data(), data, 16);       // buddy ID as the requester sent it
    std::memcpy(h.fileHash.data(), data + 50, 16);
    h.udp = served.udp;
    constexpr uint32 kBlockAt = kEnvelopeSize + kEnvelopeTailSize;
    if (size > kBlockAt) {
        bool reads = false;
        const bool ok = walkBlock(data + kBlockAt, size - kBlockAt,
                                  [&](uint8 type, const uint8*, uint8) { reads |= type == kExtReadsHintBlock; });
        h.readsBlock = ok && reads;
        h.hasUdp6 = parseExtUdp6(data + kBlockAt, size - kBlockAt).port() != 0;
    }
    h.block = hintBlock(served.block, h);
    h.atMs = env().now();
    sendHint(h, served.connectOptions);
    env().sendPeerUdp(std::make_unique<Packet>(OP_HOLEPUNCH, 0, OP_EMULEPROT), requester, nullptr);
    log(QStringLiteral("hint for served client sent to %1").arg(requester.toString()));

    // Kept for a refresh the served node sends on this rendezvous (natt-rendezvous.md)
    pruneHints();
    std::erase_if(m_sentHints, [&](const SentHint& x) {
        return x.requester == requester && x.servedHash == served.hash;
    });
    m_sentHints.push_back(h);
}

void KadBuddyNatPath::onRelayRefused(const Endpoint& requester, const uint8* data, uint32 size,
                                     FailReason reason)
{
    // a stock reask has no failure frame; its requester waits as before
    if (!isRendezvousEnvelope(data, size))
        return;
    noteRefused(requester, reason);
    // as aMule: still a failure frame (at most one per address every 3 s), so the requester stops waiting
    // keyed with the requester's hash (data + 33) when its options take obfuscation
    hub().sendFailure(requester, data, reason, (data[49] & CONNECT_OPT_CRYPT_SUPPORTED) ? data + 33 : nullptr);
}

void KadBuddyNatPath::onServedRefresh(const ServedPeer& served)
{
    pruneHints();
    if (served.udp.port() == 0)
        return;
    for (SentHint& h : m_sentHints) {
        if (h.servedHash != served.hash)
            continue;
        const QByteArray block = hintBlock(served.block, h);
        if (h.udp == served.udp && h.block == block)
            continue;
        if (!env().admit(h.requester.address()))
            continue;
        log(QStringLiteral("served client %1 -> %2, %3 block bytes, hint again to %4")
                .arg(h.udp.toString(), served.udp.toString()).arg(block.size()).arg(h.requester.toString()));
        h.udp = served.udp;
        h.block = block;
        sendHint(h, served.connectOptions);
    }
}

void KadBuddyNatPath::tick()
{
    pruneHints();
}

bool KadBuddyNatPath::onRendezvous(const Endpoint& requester, const uint8* data, uint32 size)
{
    if (size < kRendezvousMin)
        return false;
    PeerInfo peer;
    std::memcpy(peer.hash.data(), data, 16);
    peer.hashKnown = true;
    std::memcpy(peer.fileHash.data(), data + 17, 16);

    // The endpoint the buddy saw wins; the self-reported tail is only a fallback.
    Endpoint udp = requester;
    if (size >= kRendezvousMin + 6 && (!isGoodIP(udp.address()) || udp.port() == 0)) {
        const Endpoint hinted(Address::fromNetworkOrder(peekUInt32(data + 33)), peekUInt16(data + 37));
        if (isGoodIP(hinted.address()) && hinted.port() != 0)
            udp = hinted;
    }
    const Endpoint udp6 = size > kRendezvousFull
        ? parseExtUdp6(data + kRendezvousFull, size - kRendezvousFull) : Endpoint();
    const bool haveUdp6 = udp6.port() != 0 && env().ourPublicIPv6().isIPv6();
    log(QStringLiteral("rendezvous from %1%2").arg(udp.toString(),
        udp6.port() != 0 ? QStringLiteral(" / %1").arg(udp6.toString()) : QString()));

    // where a failure frame goes, keyed with the requester's hash when it takes obfuscation
    const bool v4Usable = isGoodIP(udp.address()) && udp.port() != 0;
    const Endpoint answerTo = v4Usable ? udp : (haveUdp6 ? udp6 : Endpoint());
    const uint8* answerCrypt = (data[16] & CONNECT_OPT_CRYPT_SUPPORTED) ? peer.hash.data() : nullptr;
    const Hash16 ours = env().ourHash();

    // A data path needs QUIC on both sides (the opts bit, or an older eMule Qt's tail hint)
    // or TCP/IPv6 via the 0x11 handoff: only an eMule Qt requester sends the 0x01 block, and
    // only with an IPv6 of its own. An eMuleAI buddy forwards without checking.
    const bool requesterQuic = (data[16] & CONNECT_OPT_NATT_QUIC)
        || (size >= kRendezvousFull && data[kRendezvousFull - 1] == kTransportHintQuic);
    if (!(env().quicAvailable() && requesterQuic) && !haveUdp6) {
        log(QStringLiteral("rendezvous from %1 dropped: no shared transport").arg(udp.toString()));
        hub().sendFailure(answerTo, ours.data(), FailReason::NoTransport, answerCrypt);
        return false;
    }

    NatRendezvous::NoticeRefusal why = NatRendezvous::NoticeRefusal::None;
    Attempt* a = hub().acceptNotice(kind(), peer, udp, 0, &why);
    // no usable IPv4 endpoint: the IPv6 one alone still works
    if (!a && haveUdp6 && !v4Usable)
        a = hub().acceptNotice(kind(), peer, udp6, 0, &why);
    if (a && haveUdp6)
        hub().addPeerUdp6(*a, udp6);
    if (!a && why == NatRendezvous::NoticeRefusal::Limit)
        hub().sendFailure(answerTo, ours.data(), FailReason::Refused, answerCrypt);
    return a != nullptr;
}

Endpoint KadBuddyNatPath::parseExtUdp6(const uint8* data, uint32 size, uint8 wanted)
{
    Endpoint found;
    const bool ok = walkBlock(data, size, [&](uint8 type, const uint8* value, uint8 len) {
        // a longer value may grow later: read our 18 bytes
        if (type != wanted || len < kExtUdp6Size || found.port() != 0)
            return;
        const Address addr = Address::fromIPv6Bytes(value);
        const uint16 port = peekUInt16(value + 16);
        if (addr.isIPv6() && isGoodIP(addr) && port != 0)
            found = Endpoint(addr, port);
    });
    return ok ? found : Endpoint();
}

QByteArray KadBuddyNatPath::extUdp6(uint8 type, const Endpoint& udp6)
{
    if (!udp6.address().isIPv6() || udp6.port() == 0)
        return {};
    QByteArray out(2 + kExtUdp6Size, '\0');
    auto* p = reinterpret_cast<uint8*>(out.data());
    p[0] = type;
    p[1] = kExtUdp6Size;
    std::memcpy(p + 2, udp6.address().ipv6Bytes().data(), 16);
    pokeUInt16(p + 18, udp6.port());
    return out;
}

QByteArray KadBuddyNatPath::servedBlock(const uint8* data, uint32 size)
{
    QByteArray out = extUdp6(kExtServedUdp6, parseExtUdp6(data, size, kExtServedUdp6));
    if (size <= kMaxServedBlock)
        out.append(elementsWithout(kExtServedUdp6, data, size));
    return out;
}

QByteArray KadBuddyNatPath::hintBlock(const QByteArray& served, const SentHint& reader)
{
    if (!reader.readsBlock || served.isEmpty())
        return {};
    return reader.hasUdp6 ? served
                          : elementsWithout(kExtServedUdp6, reinterpret_cast<const uint8*>(served.constData()),
                                            static_cast<uint32>(served.size()));
}

bool KadBuddyNatPath::isRendezvousEnvelope(const uint8* data, uint32 size)
{
    return size >= kEnvelopeSize && isZeroHash(data + 16) && data[32] == OP_RENDEZVOUS;
}

void KadBuddyNatPath::sendHint(const SentHint& h, uint8 connectOptions)
{
    auto hint = std::make_unique<Packet>(OP_NATT_ENDPOINT_HINT,
                                         kHintSize + static_cast<uint32>(h.block.size()), OP_EMULEPROT);
    auto* out = reinterpret_cast<uint8*>(hint->pBuffer);
    out[0] = kHintVersion;
    std::memcpy(out + 1, h.servedHash.data(), 16);
    std::memcpy(out + 17, h.buddyID.data(), 16);
    std::memcpy(out + 33, h.fileHash.data(), 16);
    pokeUInt32(out + 49, h.udp.address().toNetworkUint32());
    pokeUInt16(out + 53, h.udp.port());
    out[55] = connectOptions;
    if (!h.block.isEmpty())
        std::memcpy(out + kHintSize, h.block.constData(), static_cast<size_t>(h.block.size()));
    env().sendPeerUdp(std::move(hint), h.requester, nullptr);
}

void KadBuddyNatPath::pruneHints()
{
    const uint64 now = env().now();
    std::erase_if(m_sentHints, [now](const SentHint& h) { return now - h.atMs > kRehintMs; });
}

void KadBuddyNatPath::noteRefused(const Endpoint& requester, FailReason reason)
{
    const uint64 now = env().now();
    if (m_refusedSinceMs != 0 && now - m_refusedSinceMs < kRefusedLogMs) {
        ++m_refusedCount;
        if (m_refusedFrom.size() < 64)
            m_refusedFrom.insert(requester.address().toString());
        return;
    }
    if (m_refusedCount > 0)
        log(QStringLiteral("%1 more rendezvous request(s) not relayed in the last %2 s, from %3 address(es)")
                .arg(m_refusedCount).arg((now - m_refusedSinceMs) / 1000).arg(m_refusedFrom.size()));
    log(QStringLiteral("rendezvous from %1 not relayed: %2 (a stale source record names us as buddy; "
                       "repeats summed up per minute)")
            .arg(requester.toString(), QLatin1StringView(failReasonName(static_cast<uint8>(reason)))));
    m_refusedSinceMs = now;
    m_refusedCount = 0;
    m_refusedFrom.clear();
}

} // namespace eMule::natt
