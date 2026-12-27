#include "pch.h"
/// @file AppContext.cpp
/// @brief Global application context definition.

#include "app/AppContext.h"
#include "net/ReachabilityWatch.h"
#include "client/UpDownClient.h"
#include "kademlia/Kademlia.h"
#include "net/BindAddress.h"
#include "net/OwnAddress.h"
#include "portmap/PortMapper.h"
#include "prefs/Preferences.h"
#include "server/ServerConnect.h"
#include "server/ServerList.h"
#include "files/SharedFileList.h"
#include "utils/Log.h"
#include "utils/OtherFunctions.h"
#include "utils/TimeUtils.h"
#include "utils/ArgStr.h"

#include <QStringList>
#include <algorithm>

#ifdef Q_OS_WIN
#include <winsock2.h>
#else
#include <arpa/inet.h>
#endif

namespace eMule {

AppContext theApp;

uint32 AppContext::getID() const
{
    // MFC CemuleApp::GetID() — Emule.cpp:1132-1139. Kad's IP is first-octet-in-MSB.
    auto* kadInst = kad::Kademlia::instance();
    const bool kadConnected = kadInst && kadInst->isConnected();
    if (kadConnected && !kadInst->isFirewalled())
        return htonl(kadInst->getIPAddress());
    if (serverConnect && serverConnect->isConnected())
        return serverConnect->clientID();
    // 1 reads as LowID on the far side; 0 would read as HighID.
    return kadConnected ? 1 : 0;
}

uint32 AppContext::ed2kClientID() const
{
    if (serverConnect && serverConnect->isConnected())
        return serverConnect->clientID();
    return 0;
}

bool AppContext::commitFilesNow() const
{
    const int mode = thePrefs.commitFiles();
    return mode >= 2 || (mode >= 1 && closing);
}

bool AppContext::isConnected() const
{
    // MFC: CemuleApp::IsConnected() — Emule.cpp:1122
    // Connected to *any* network: ED2K server or Kad.
    if (serverConnect && serverConnect->isConnected())
        return true;

    auto* kadInst = kad::Kademlia::instance();
    return kadInst && kadInst->isConnected();
}

bool AppContext::isConnectedAnyNetwork() const
{
    // ed2k/Kad first: the ed3k check asks the engine for its stats
    return isConnected() || (ed3kConnected && ed3kConnected());
}

bool AppContext::isFirewalled() const
{
    // MFC: CemuleApp::IsFirewalled() — Emule.cpp:1176
    // Not firewalled if we have an ed2k High ID
    if (serverConnect && serverConnect->isConnected() && !serverConnect->isLowID())
        return false;

    // Not firewalled if Kad says we're open
    auto* kadInst = kad::Kademlia::instance();
    if (kadInst && kadInst->isConnected() && !kadInst->isFirewalled())
        return false;

    return true;
}

bool AppContext::canDoCallback(const UpDownClient* client) const
{
    // MFC srchybrid/Emule.cpp:1187-1203.
    const bool ed2k = serverConnect && serverConnect->isConnected();
    const bool eLow = serverConnect && serverConnect->isLowID();

    auto* kadInst = kad::Kademlia::instance();
    if (!kadInst || !kadInst->isConnected() || kadInst->isFirewalled()) {
        // No Kad route, so the callback must go via our server — which requires a High ID.
        return ed2k && !eLow;
    }

    // Kad is connected and open. The one remaining trap is a Low-ID server connection:
    // if the peer sits on the same server we do, a callback request would break the
    // protocol and get us banned, so refuse that pairing specifically.
    if (ed2k && eLow && client) {
        return !serverConnect->isLocalServer(client->serverAddress().toNetworkUint32(),
                                             client->serverPort());
    }
    return true;
}

namespace {

/// External port of a usable mapping, 0 otherwise.
uint16 mappedPort(const PortMapper* mapper, PortMapPurpose purpose, PortMapProtocol protocol)
{
    if (!mapper || mapper->status() != PortMapStatus::Mapped)
        return 0;
    return mapper->externalPort(purpose, protocol);
}

} // namespace

uint16 AppContext::mappedTcpPort() const
{
    return mappedPort(portMapper, PortMapPurpose::Ed2kTcp, PortMapProtocol::Tcp);
}

uint16 AppContext::listeningTcpPort() const
{
    return m_listenTcpPort.value_or(thePrefs.port());
}

uint16 AppContext::listeningUdpPort() const
{
    return m_listenUdpPort.value_or(thePrefs.udpPort());
}

void AppContext::setListeningPorts(uint16 tcp, uint16 udp)
{
    m_listenTcpPort = tcp;
    m_listenUdpPort = udp;
}

void AppContext::clearListeningPorts()
{
    m_listenTcpPort.reset();
    m_listenUdpPort.reset();
}

uint16 AppContext::advertisedTcpPort() const
{
    const uint16 mapped = mappedTcpPort();
    return mapped != 0 ? mapped : listeningTcpPort();
}

uint16 AppContext::advertisedUdpPort() const
{
    // No UDP socket, nothing to advertise — whatever the router still maps
    if (listeningUdpPort() == 0)
        return 0;
    const uint16 mapped = mappedPort(portMapper, PortMapPurpose::Ed2kClientUdp,
                                     PortMapProtocol::Udp);
    return mapped != 0 ? mapped : listeningUdpPort();
}

bool AppContext::isOwnTcpPort(uint16 port) const
{
    return port == listeningTcpPort() || port == advertisedTcpPort();
}

uint32 AppContext::publicIP(bool ignoreKadIP) const
{
    // MFC: CemuleApp::GetPublicIP() — Emule.cpp:1542, with the priority inverted:
    // Kad outranks the ED2K value here. KadPrefs::reportIPAddress() only commits an
    // address two different nodes agreed on, while a server's claim is one
    // unverified assertion from a single host. The address saved in preferencesKad.dat
    // counts only once a node of this session reports it again (#314).
    if (!ignoreKadIP) {
        // Kad holds IPs with the first octet in the MSB; ED2K wants it in the LSB.
        // Same direction as the ipFilter calls in KadRoutingZone.cpp.
        auto* kadInst = kad::Kademlia::instance();
        if (kadInst && kadInst->isConnected() && kadInst->getConfirmedIPAddress() != 0)
            return htonl(kadInst->getConfirmedIPAddress());
    }
    if (m_publicIP != 0)
        return m_publicIP;

    // Lowest tier — several servers independently reflected the same address back at us.
    // Only reachable when neither Kad nor an ED2K session knows our address, which is
    // exactly the state where this function used to return 0.
    return serverCorroboratedIP();
}

void AppContext::setPublicIP(uint32 ip)
{
    // MFC: CemuleApp::SetPublicIP() — Emule.cpp:1548.
    if (ip != 0) {
        // MFC logs this same disagreement (Emule.cpp:1557). Under our Kad-first
        // priority it is more than a curiosity: the server issues its UDP key for
        // the IP *it* sees us on, so if these two ever diverge, the key is stamped
        // and validated against Kad's view and can never match. This log is how
        // that shows up.
        auto* kadInst = kad::Kademlia::instance();
        if (kadInst && kadInst->isConnected() && kadInst->getConfirmedIPAddress() != 0) {
            const uint32 kadIP = htonl(kadInst->getConfirmedIPAddress());
            if (kadIP != ip)
                logDebug([&]() -> QString { return QStringLiteral("Public IP reported by Kad (%1) differs from the "
                                        "ED2K-reported one (%2); Kad's takes precedence")
                             .arg(ipstr(kadIP), ipstr(ip)); });
        }
    }

    // Server UDP keys are bound to the IP they were issued for, so a real change
    // invalidates every one of them and those servers must be re-pinged.
    // Compares the stored value, not publicIP(): against the Kad-backed getter
    // this check would never fire while Kad is supplying the effective IP.
    const uint32 oldIP = m_publicIP;
    const uint32 effectiveBefore = publicIP();
    m_publicIP = ip;
    if (ip != 0 && ip != oldIP && serverList) {
        serverList->checkForExpiredUDPKeys(publicIP());
    } else if (ip == 0 && oldIP != 0 && serverList) {
        // Clearing the session value on disconnect used to mean "we no longer know our
        // address", so there was nothing to re-key against. Now a corroborated tier may
        // sit underneath and supply a *different* one, which kills every key stamped for
        // oldIP. With no corroborated address this stays a no-op, as before.
        const uint32 effectiveAfter = publicIP();
        if (effectiveAfter != 0 && effectiveAfter != effectiveBefore)
            serverList->checkForExpiredUDPKeys(effectiveAfter);
    }
}

void AppContext::onEffectivePublicIPChanged(uint32 newIP)
{
    // Kad outranks m_publicIP, so a change to *its* address changes our effective
    // IP and kills every server UDP key — with no call to setPublicIP() to notice.
    // Without this hook the Kad-first priority silently reintroduces stale keys.
    if (newIP != 0 && serverList)
        serverList->checkForExpiredUDPKeys(publicIP());
}

uint32 AppContext::serverCorroboratedIP() const
{
    return m_ipv4ServerVotes.adopted().value_or(Address{}).toNetworkUint32();
}

void AppContext::clearServerCorroboratedIP()
{
    if (m_ipv4ServerVotes.adopted().has_value())
        logDebug(QStringLiteral("Public IPv4: dropping the server-corroborated address"));
    m_ipv4ServerVotes.clear();
}

void AppContext::recordServerObservedIP(const Address& candidate, const Address& serverKey,
                                        const QString& serverLabel)
{
    // Validation lives in ServerList::processStatusResponse, which has the packet context
    // needed to say *why* a value was refused. Guard the invariants this class depends on.
    if (!candidate.isIPv4() || !candidate.isPublicIP() || serverKey.isNull())
        return;

    const QString who = serverLabel.isEmpty() ? serverKey.toString() : serverLabel;

    m_ipv4ServerVotes.record(candidate, serverKey,
                             static_cast<std::int64_t>(getTickCount()));

    const std::size_t bestCount = recomputeServerCorroboratedIP();
    const std::size_t threshold = serverConfirmThreshold();
    logDebug([&]() -> QString { return QStringLiteral("Public IPv4: server %1 observes us at %2 (%3 server(s) agree, %4 needed)")
                 .arg(argStr(who), argStr(candidate.toString()),
                      argStr(m_ipv4ServerVotes.voterCount(candidate)),
                      argStr(threshold)); });

    // Note once per candidate when a server's view disagrees with the address we are
    // actually using. This is the CGNAT / multi-homed-egress signal: on such a host no
    // candidate ever reaches the threshold and this line is the only way to see why.
    const uint32 chosen = publicIP();
    if (chosen != 0 && chosen != candidate.toNetworkUint32()
        && m_ipv4ServerVotes.markWarnedOnce(candidate)) {
        logDebug([&]() -> QString { return QStringLiteral("Public IPv4: a server reports our address as %1, which differs "
                                "from our chosen %2 (%3 server(s) agree; need %4 to adopt)")
                     .arg(candidate.toString(), ipstr(chosen))
                     .arg(bestCount).arg(threshold); });
    }
}

namespace {

/// A value is only usable as our own public IPv6 if it is genuinely global-unicast.
/// Lab mode (filterLANIPs off) widens that, but link-local reaches no peer even there.
[[nodiscard]] bool isUsablePublicIPv6(const Address& a)
{
    return a.isIPv6() && a.isPublicIP() && !a.isIPv6LinkLocal();
}

} // namespace

Address AppContext::publicIPv6() const
{
    // Bound to an IPv4 address: no socket of ours speaks IPv6, so advertise none.
    if (BindAddress::isIPv4Only())
        return Address{};

    // Descending confidence. The server sees our actual egress, so it outranks even the
    // operator's pin; the pin in turn outranks what peers claim, which outranks a guess
    // made purely from the interface list.
    if (isUsablePublicIPv6(m_publicIPv6Server))
        return m_publicIPv6Server;
    if (isUsablePublicIPv6(m_publicIPv6Override))
        return m_publicIPv6Override;
    if (isUsablePublicIPv6(peerCorroboratedIPv6()))
        return peerCorroboratedIPv6();
    if (isUsablePublicIPv6(m_publicIPv6Local))
        return m_publicIPv6Local;
    return Address{};
}

QString AppContext::publicIPv6SourceLabel() const
{
    if (isUsablePublicIPv6(m_publicIPv6Server))
        return QStringLiteral("server-observed");
    if (isUsablePublicIPv6(m_publicIPv6Override))
        return QStringLiteral("operator override");
    if (const Address top = peerCorroboratedIPv6(); isUsablePublicIPv6(top)) {
        return QStringLiteral("peer-corroborated, %1 peer(s)")
            .arg(m_ipv6PeerVotes.voterCount(top));
    }
    if (isUsablePublicIPv6(m_publicIPv6Local))
        return QStringLiteral("local interface");
    return QStringLiteral("none");
}

void AppContext::noteEffectiveIPv6Change()
{
    const Address effective = publicIPv6();
    if (effective == m_publicIPv6Announced)
        return;

    const Address previous = m_publicIPv6Announced;
    m_publicIPv6Announced = effective;

    // Reachability is proven per address: a new one starts unproven. Re-sync the gate
    // silently — onPublicIPv6Changed below already tells connected peers.
    if (m_ipv6Reach != IPv6Reachability::Unknown && !(m_ipv6ReachAddr == effective)) {
        logDebug([&]() -> QString { return QStringLiteral("IPv6: reachability verdict for %1 dropped (address changed)")
                     .arg(m_ipv6ReachAddr.toString()); });
        m_ipv6Reach = IPv6Reachability::Unknown;
        m_ipv6ReachSource = IPv6ProofSource::None;
        m_ipv6ReachAddr = Address{};
    }
    m_ipv6GateOpen = shouldAdvertisePublicIPv6();

    if (effective.isNull()) {
        logInfo(QStringLiteral("IPv6: no public address available — was %1")
                    .arg(previous.toString()));
    } else {
        logInfo(QStringLiteral("IPv6: now advertising %1 (source: %2)%3")
                    .arg(effective.toString(), publicIPv6SourceLabel(),
                         previous.isNull() ? QString()
                                           : QStringLiteral(", was %1").arg(previous.toString())));
    }

    noteKadSourceIPv6();

    // Notify last, so an observer sees the new address already published. Fires for the
    // null case too — peers that were told an address deserve to learn it is gone.
    if (onPublicIPv6Changed)
        onPublicIPv6Changed(effective);
}

void AppContext::setPublicIPv6Override(const Address& addr)
{
    if (addr == m_publicIPv6Override)
        return;
    m_publicIPv6Override = addr;
    noteEffectiveIPv6Change();
}

void AppContext::setPublicIPv6Local(const Address& addr)
{
    if (addr == m_publicIPv6Local)
        return;
    m_publicIPv6Local = addr;
    noteEffectiveIPv6Change();
}

void AppContext::setLocalIPv6Addresses(std::vector<Address> addrs)
{
    // the refresh runs every few minutes: a line at the first and when the set changed
    static bool s_logged = false;
    const bool changed = !std::exchange(s_logged, true) || addrs != m_localIPv6;
    m_localIPv6 = std::move(addrs);

    QStringList names;
    names.reserve(static_cast<qsizetype>(m_localIPv6.size()));
    for (const Address& a : m_localIPv6)
        names.append(a.toString());
    if (changed)
        logDebug([&]() -> QString { return QStringLiteral("IPv6: local interface set changed: %1 global address(es)%2")
                 .arg(m_localIPv6.size())
                 .arg(names.isEmpty() ? QString()
                                      : QStringLiteral(" (%1)").arg(names.join(QStringLiteral(", ")))); });

    // An address we no longer hold cannot still be our egress — drop reflections that the
    // refreshed interface list no longer backs (prefix renumber, interface down).
    if (!m_publicIPv6Server.isNull() && !isLocalIPv6(m_publicIPv6Server)) {
        logInfo(QStringLiteral("IPv6: server-observed %1 is no longer assigned to any local "
                               "interface — dropping it")
                    .arg(m_publicIPv6Server.toString()));
        m_publicIPv6Server = Address{};
    }

    // Discard the *votes* too, not just the adopted value: leaving them in place would let
    // an address we no longer hold keep winning the "most distinct peers" comparison and
    // suppress a genuine new candidate until the window expired. The per-candidate warn
    // latch dies with the entry, so no separate cleanup is needed.
    m_ipv6PeerVotes.eraseCandidatesIf([this](const Address& cand, std::size_t peers) {
        if (isLocalIPv6(cand))
            return false;
        logDebug([&]() -> QString { return QStringLiteral("IPv6: discarding %1 peer report(s) for %2 — no longer assigned "
                                "to any local interface")
                     .arg(peers).arg(cand.toString()); });
        return true;
    });

    recomputePeerCorroboratedIPv6();
    noteEffectiveIPv6Change();
}

bool AppContext::isLocalIPv6(const Address& addr) const
{
    if (!addr.isIPv6())
        return false;
    return std::find(m_localIPv6.begin(), m_localIPv6.end(), addr) != m_localIPv6.end();
}

std::size_t AppContext::peerConfirmThreshold() const
{
    const uint32 thr = thePrefs.ipv6PublicPeerConfirmThreshold();
    // A 0 threshold would defeat corroboration entirely — never single-peer adopt.
    return thr < 1 ? 1u : static_cast<std::size_t>(thr);
}

std::size_t AppContext::serverConfirmThreshold() const
{
    const uint32 thr = thePrefs.ipv4PublicServerConfirmThreshold();
    // A 0 threshold would defeat corroboration entirely — never single-server adopt.
    return thr < 1 ? 1u : static_cast<std::size_t>(thr);
}

std::size_t AppContext::recomputeServerCorroboratedIP()
{
    const auto now = static_cast<std::int64_t>(getTickCount());
    const auto windowMs =
        static_cast<std::int64_t>(thePrefs.ipv4PublicServerConfirmWindowSecs()) * 1000;

    // Bracket the election with the *effective* address: while Kad or an ED2K session
    // outranks this tier, adopting changes nothing observable and must stay silent.
    const uint32 before = publicIP();
    const auto out = m_ipv4ServerVotes.recompute(now, serverConfirmThreshold(), windowMs);
    if (out.adoptedChanged) {
        const uint32 after = publicIP();
        if (after != before) {
            logInfo(QStringLiteral("Public IPv4: now %1 (source: server-corroborated, "
                                   "%2 server(s))%3")
                        .arg(argStr(after != 0 ? ipstr(after) : QStringLiteral("unknown")),
                             argStr(out.bestCount),
                             argStr(before != 0 ? QStringLiteral(", was %1").arg(ipstr(before))
                                         : QString())));
            // Every server UDP key is stamped with the address it was issued for, so a
            // change to the effective one kills them all. Same path Kad uses.
            onEffectivePublicIPChanged(after);
        }
    }
    return out.bestCount;
}

std::size_t AppContext::recomputePeerCorroboratedIPv6()
{
    const auto now = static_cast<std::int64_t>(getTickCount());
    const auto windowMs =
        static_cast<std::int64_t>(thePrefs.ipv6PublicPeerConfirmWindowSecs()) * 1000;

    const auto out = m_ipv6PeerVotes.recompute(now, peerConfirmThreshold(), windowMs);
    if (out.adoptedChanged)
        noteEffectiveIPv6Change();
    return out.bestCount;
}

bool AppContext::hasConfidentPublicIPv6() const
{
    return isUsablePublicIPv6(publicIPv6());
}

void AppContext::setPublicIPv6Observed(const Address& addr, const QString& serverLabel)
{
    const QString who = serverLabel.isEmpty() ? QStringLiteral("server") : serverLabel;

    if (!isUsablePublicIPv6(addr)) {
        logDebug([&]() -> QString { return QStringLiteral("IPv6: ignoring egress %1 reported by %2 — not a global-unicast "
                                "IPv6 address")
                     .arg(addr.toString(), who); });
        return;
    }

    // A reflected address we do not actually hold cannot receive traffic for us. Advertising
    // it would kill inbound IPv6 and diverge our v6 UDP obfuscation keys, so keep whatever we
    // already chose. A NAT66 / prefix-translating router legitimately lands here — the log
    // says so explicitly rather than silently degrading.
    if (!isLocalIPv6(addr)) {
        // every login repeats it: once an hour per address, the rest in the verbose log
        static LogRepeatGate gate(3'600'000);
        const QString line = QStringLiteral("IPv6: %1 reports our egress as %2, which is NOT assigned to any "
                                            "local interface — ignoring, keeping %3")
                                 .arg(who, addr.toString(),
                                      publicIPv6().isNull() ? QStringLiteral("none") : publicIPv6().toString());
        if (const QString shown = gate.filter(addr.toString(), line); !shown.isEmpty())
            logInfo(shown);
        else
            logDebug(line);
        return;
    }

    if (addr == m_publicIPv6Server)
        return;

    m_publicIPv6Server = addr;
    logDebug([&]() -> QString { return QStringLiteral("IPv6: %1 observed our egress as %2 on an IPv6 session — accepted "
                            "(held locally)")
                 .arg(who, addr.toString()); });
    noteEffectiveIPv6Change();
}

void AppContext::clearPublicIPv6Observed()
{
    // Only the raw session bits go: the reachability verdict outlives the session, so a
    // firewalled address is not re-advertised to peers between servers.
    m_publicIPv6Status = 0;
    if (m_publicIPv6Server.isNull())
        return;
    logDebug([&]() -> QString { return QStringLiteral("IPv6: dropping server-observed egress %1 (session ended)")
                 .arg(m_publicIPv6Server.toString()); });
    m_publicIPv6Server = Address{};
    noteEffectiveIPv6Change();
}

void AppContext::setPublicIPv6Status(uint8 status)
{
    // A real dial-back is proof either way; a trust default (REACHABLE without PROBED)
    // proves nothing and leaves the verdict alone.
    if (status & IPV6ST_PROBED) {
        const auto r = (status & IPV6ST_REACHABLE) ? IPv6Reachability::Reachable
                                                   : IPv6Reachability::Unreachable;
        if (r != m_ipv6Reach || m_ipv6ReachSource != IPv6ProofSource::ServerProbe
            || !(m_ipv6ReachAddr == publicIPv6()))
            setIPv6Reachability(r, IPv6ProofSource::ServerProbe);
    }

    if (status == m_publicIPv6Status)
        return;
    m_publicIPv6Status = status;

    const Address ours = publicIPv6();
    const QString endpoint = ours.isNull() ? QStringLiteral("our IPv6")
                                           : Endpoint(ours, listeningTcpPort()).toString();
    if (publicIPv6ProbedUnreachable()) {
        logWarning(QStringLiteral("IPv6: server could not reach %1 inbound — firewalled, not "
                                  "advertising our IPv6 to peers")
                       .arg(endpoint));
    } else if ((status & IPV6ST_PROBED) && (status & IPV6ST_REACHABLE)) {
        logInfo(QStringLiteral("IPv6: server verified %1 is reachable inbound").arg(endpoint));
    } else if (status & IPV6ST_REACHABLE) {
        logDebug([&]() -> QString { return QStringLiteral("IPv6: server assumes %1 is reachable (not tested)").arg(endpoint); });
    }
}

bool AppContext::publicIPv6ProbedUnreachable() const
{
    // Only a server probe yields Unreachable; sticky until the address changes.
    return ipv6Reachability() == IPv6Reachability::Unreachable;
}

bool AppContext::shouldAdvertisePublicIPv6() const
{
    return hasConfidentPublicIPv6() && ipv6Reachability() == IPv6Reachability::Reachable;
}

IPv6Reachability AppContext::ipv6Reachability() const
{
    const Address cur = publicIPv6();
    if (cur.isNull())
        return IPv6Reachability::Unknown;
    if (m_ipv6Reach != IPv6Reachability::Unknown && m_ipv6ReachAddr == cur)
        return m_ipv6Reach;
    return thePrefs.ipv6AssumeReachable() ? IPv6Reachability::Reachable
                                          : IPv6Reachability::Unknown;
}

IPv6ProofSource AppContext::ipv6ProofSource() const
{
    const Address cur = publicIPv6();
    if (cur.isNull())
        return IPv6ProofSource::None;
    if (m_ipv6Reach != IPv6Reachability::Unknown && m_ipv6ReachAddr == cur)
        return m_ipv6ReachSource;
    return thePrefs.ipv6AssumeReachable() ? IPv6ProofSource::Assumed : IPv6ProofSource::None;
}

void AppContext::noteInboundIPv6Peer(const Address& peer)
{
    if (!peer.isIPv6() || !peer.isPublicIP())
        return;
    const Address cur = publicIPv6();
    if (cur.isNull())
        return;

    // Same /64 as one of ours: LAN traffic, never crossed the router's firewall. Lab mode
    // treats the private rig as the internet, where a shared prefix is normal.
    if (!Address::labNetworkMode()) {
        const auto samePrefix = [&peer](const Address& ours) {
            return ours.isIPv6()
                && std::equal(ours.ipv6Bytes().begin(), ours.ipv6Bytes().begin() + 8,
                              peer.ipv6Bytes().begin());
        };
        if (samePrefix(cur) || std::ranges::any_of(m_localIPv6, samePrefix))
            return;
    }

    if (m_ipv6Reach == IPv6Reachability::Reachable && m_ipv6ReachAddr == cur
        && m_ipv6ReachSource != IPv6ProofSource::Pinhole)
        return;

    logInfo(QStringLiteral("IPv6: inbound connection from %1 — %2 is reachable")
                .arg(peer.toString(), cur.toString()));
    setIPv6Reachability(IPv6Reachability::Reachable, IPv6ProofSource::InboundPeer);
}

void AppContext::noteInboundIPv4Peer(const Address& peer)
{
    if (!isOutsideIPv4(peer))
        return;
    // the server's own login test is not a peer
    if (serverConnect && serverConnect->awaitingTestFromIP(peer.toNetworkUint32()))
        return;
    const QString why = QStringLiteral("inbound connection from %1").arg(peer.toString());
    // smart-LowID choice + late port after a network change; works without the watch pref
    if (serverConnect)
        serverConnect->notePortReachable(why);
    // Idea: recheck a firewalled Kad here with the watch pref off too, else a stale verdict
    // stands up to 1 h. Discarded for now to avoid overhead.
    if (reachabilityWatch)
        reachabilityWatch->onReachable(why);
}

bool AppContext::isOutsideIPv4(const Address& peer) const
{
    return peer.isIPv4() && peer.isPublicIP()
        && peer.toNetworkUint32() != publicIP()
        && !OwnAddress::isOnLink(peer.toQHostAddress());
}

void AppContext::noteIPv6Pinhole(const Address& internal, bool ok)
{
    const Address cur = publicIPv6();
    if (!ok) {
        if (m_ipv6ReachSource == IPv6ProofSource::Pinhole
            && m_ipv6Reach == IPv6Reachability::Reachable) {
            logInfo(QStringLiteral("IPv6: pinhole for %1 lost — reachability unknown")
                        .arg(m_ipv6ReachAddr.toString()));
            setIPv6Reachability(IPv6Reachability::Unknown, IPv6ProofSource::None);
        }
        return;
    }
    if (cur.isNull() || !(internal == cur))
        return;
    // Before the early return below: a failed server probe is exactly when the server
    // should dial again
    if (onIPv6PinholeOpened)
        onIPv6PinholeOpened();
    if (m_ipv6ReachAddr == cur) {
        // Any proof already held wins: a probe that failed despite the pinhole means the
        // pinhole doesn't work; any Reachable verdict needs no second source.
        if (m_ipv6Reach != IPv6Reachability::Unknown)
            return;
    }
    logInfo(QStringLiteral("IPv6: pinhole opened for %1 — treating it as reachable")
                .arg(cur.toString()));
    setIPv6Reachability(IPv6Reachability::Reachable, IPv6ProofSource::Pinhole);
}

void AppContext::setIPv6Reachability(IPv6Reachability r, IPv6ProofSource src)
{
    m_ipv6Reach = r;
    m_ipv6ReachSource = r == IPv6Reachability::Unknown ? IPv6ProofSource::None : src;
    m_ipv6ReachAddr = r == IPv6Reachability::Unknown ? Address{} : publicIPv6();
    noteIPv6GateChange();
}

void AppContext::noteIPv6GateChange()
{
    const bool open = shouldAdvertisePublicIPv6();
    if (open == m_ipv6GateOpen)
        return;
    m_ipv6GateOpen = open;
    noteKadSourceIPv6();
    const Address cur = publicIPv6();
    if (open) {
        logInfo(QStringLiteral("IPv6: %1 proven reachable — now advertising it to peers")
                    .arg(cur.toString()));
        if (onPublicIPv6Changed)
            onPublicIPv6Changed(cur);
    } else {
        logInfo(QStringLiteral("IPv6: %1 not proven reachable — no longer advertising it to "
                               "peers")
                    .arg(cur.isNull() ? QStringLiteral("our IPv6") : cur.toString()));
    }
}

void AppContext::noteKadSourceIPv6()
{
    const Address published = shouldAdvertisePublicIPv6() ? publicIPv6() : Address{};
    if (sharedFileList)   // compares with what the records name, over a restart too
        sharedFileList->noteKadSourceIPv6(published, std::time(nullptr));
}

void AppContext::recordPeerObservedIPv6(const Address& candidate, const QByteArray& peerKey)
{
    // Only a genuine global-unicast address can be ours; a peer claiming anything else is
    // noise. Peer corroboration is the weakest confident tier and is used only while no
    // server has observed our egress and no operator pin exists (see publicIPv6()).
    if (!isUsablePublicIPv6(candidate) || peerKey.isEmpty())
        return;

    // Peers are unauthenticated, so corroboration alone must never be able to make us
    // advertise a foreign address. Requiring the candidate to be one we actually hold bounds
    // the damage to "picks the wrong one of our own addresses", which is exactly what this
    // tier exists to disambiguate.
    if (!isLocalIPv6(candidate)) {
        // Throttled by address *and* time — a hostile peer can name unlimited distinct
        // addresses, so this must not accumulate per-candidate state.
        const qint64 tick = static_cast<qint64>(getTickCount());
        if (!(candidate == m_ipv6LastRejected) || tick - m_ipv6LastRejectTick > 60 * 1000) {
            m_ipv6LastRejected = candidate;
            m_ipv6LastRejectTick = tick;
            logDebug([&]() -> QString { return QStringLiteral("IPv6: rejecting peer-reported %1 — not assigned to any "
                                    "local interface")
                         .arg(candidate.toString()); });
        }
        return;
    }

    const auto now = static_cast<std::int64_t>(getTickCount());
    m_ipv6PeerVotes.record(candidate, peerKey, now);

    const std::size_t bestCount = recomputePeerCorroboratedIPv6();
    const std::size_t threshold = peerConfirmThreshold();

    const std::size_t candCount = m_ipv6PeerVotes.voterCount(candidate);
    logDebug([&]() -> QString { return QStringLiteral("IPv6: peer %1 reports our IPv6 as %2 (%3/%4 distinct peers)")
                 .arg(QString::fromUtf8(peerKey), candidate.toString())
                 .arg(candCount).arg(threshold); });

    // Note once per distinct candidate when a peer reports an address that differs from the
    // one we currently present. Bounded: only locally-held addresses reach this point, and
    // the latch is erased with its vote entry when the window expires. markWarnedOnce()
    // mutates, so it stays last in the chain — the latch must only be set when the two
    // conditions before it hold.
    const Address chosen = publicIPv6();
    if (!chosen.isNull() && !(candidate == chosen) && m_ipv6PeerVotes.markWarnedOnce(candidate)) {
        logDebug([&]() -> QString { return QStringLiteral("IPv6: a peer reports our public IPv6 as %1, which differs from "
                                "our chosen %2 (%3 peer(s) agree; need %4 to adopt)")
                     .arg(candidate.toString(), chosen.toString())
                     .arg(bestCount).arg(threshold); });
    }
}

} // namespace eMule
