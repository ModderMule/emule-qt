#include "pch.h"
/// @file CoreInfo.cpp
/// @brief Status snapshots of the running core — implementation.

#include "app/CoreInfo.h"

#include "app/AppContext.h"
#include "client/ClientCensus.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "files/KnownFile.h"
#include "files/SharedFileList.h"
#include "geo/IP2Country.h"
#include "kademlia/KadContact.h"
#include "kademlia/KadFirewallTester.h"
#include "kademlia/KadIndexed.h"
#include "kademlia/KadNodeCensus.h"
#include "kademlia/KadPrefs.h"
#include "kademlia/KadRoutingZone.h"
#include "kademlia/KadSearchManager.h"
#include "kademlia/KadUDPListener.h"
#include "kademlia/Kademlia.h"
#include "net/Address.h"
#include "net/BindAddress.h"
#include "portmap/PortMapper.h"
#include "prefs/Preferences.h"
#include "server/Server.h"
#include "server/ServerConnect.h"
#include "server/ServerList.h"
#include "stats/Statistics.h"
#include "utils/OtherFunctions.h"
#include "utils/TimeUtils.h"

namespace eMule::ops {

void insertBindState(QCborMap& info)
{
    const BindAddress::Resolution r = BindAddress::current();
    info.insert(QStringLiteral("netBlocked"), r.state == BindAddress::State::Blocked);
    info.insert(QStringLiteral("netBlockReason"), r.reason);
    info.insert(QStringLiteral("boundInterface"),
                r.state == BindAddress::State::Bound ? r.name : QString());
    // connection checker (#115): internet down, eD2K/BT/Usenet held
    info.insert(QStringLiteral("offline"), theApp.connectionOffline);
    info.insert(QStringLiteral("offlineReason"), theApp.connectionOfflineReason);
    info.insert(QStringLiteral("offlineSince"), theApp.connectionOfflineSince);
}

void insertListenPorts(QCborMap& info)
{
    info.insert(QStringLiteral("listenTcpPort"), static_cast<qint64>(theApp.listeningTcpPort()));
    info.insert(QStringLiteral("listenUdpPort"), static_cast<qint64>(theApp.listeningUdpPort()));
}

void insertOwnCountries(QCborMap& info)
{
    info.insert(QStringLiteral("publicIPCC"),
                theApp.publicIP() != 0 ? countryCodeOf(QHostAddress(ipstr(theApp.publicIP()))) : QString());
    info.insert(QStringLiteral("publicIPv6CC"), countryCodeOf(theApp.publicIPv6()));
}

void insertEd2kCounts(QCborMap& info)
{
    // MFC skips failed servers: their counts are stale (ServerList.cpp GetUserFileStatus)
    ServerListStats st;
    if (theApp.serverList && theApp.serverConnect && theApp.serverConnect->isConnected())
        st = theApp.serverList->stats();
    info.insert(QStringLiteral("ed2kUsers"), static_cast<qint64>(st.users));
    info.insert(QStringLiteral("ed2kFiles"), static_cast<qint64>(st.files));
}

QCborMap networkInfo()
{
    QCborMap info;

    // -- Client section -------------------------------------------------------
    QCborMap client;
    client.insert(QStringLiteral("nick"), thePrefs.nick());
    const auto hash = thePrefs.userHash();
    client.insert(QStringLiteral("hash"), md4str(hash.data()));
    client.insert(QStringLiteral("tcpPort"), theApp.advertisedTcpPort());
    client.insert(QStringLiteral("udpPort"), theApp.advertisedUdpPort());
    insertBindState(client);
    info.insert(QStringLiteral("client"), client);

    // -- eD2K section ---------------------------------------------------------
    QCborMap ed2k;
    // ED2K-only: this feeds the "ed2k" section, reported separately from "kad" below.
    const bool ed2kConnected = theApp.serverConnect && theApp.serverConnect->isConnected();
    const bool ed2kConnecting = theApp.serverConnect && theApp.serverConnect->isConnecting();
    const bool ed2kFirewalled = theApp.isFirewalled();
    ed2k.insert(QStringLiteral("connected"), ed2kConnected);
    ed2k.insert(QStringLiteral("connecting"), ed2kConnecting);
    ed2k.insert(QStringLiteral("firewalled"), ed2kFirewalled);

    // Reported whether or not a server session exists: this comes from LocalIPv6 scanning the
    // local interfaces at startup, not from the server handshake. Gating it on ed2kConnected
    // would withhold it exactly when someone is diagnosing why they cannot connect. Empty when
    // the host has no usable public IPv6.
    ed2k.insert(QStringLiteral("publicIPv6"), theApp.publicIPv6().toString());
    // Server's ST_IPV6_STATUS verdict on that address (IPV6ST_* bits; 0 = no verdict).
    ed2k.insert(QStringLiteral("ipv6Status"), static_cast<qint64>(theApp.publicIPv6Status()));
    // Peer-gate verdict, kept across sessions: 0 unknown, 1 reachable, 2 unreachable;
    // proof source per IPv6ProofSource (0 none, 1 probe, 2 inbound, 3 pinhole, 4 assumed).
    ed2k.insert(QStringLiteral("ipv6Reachability"),
                static_cast<qint64>(theApp.ipv6Reachability()));
    ed2k.insert(QStringLiteral("ipv6ProofSource"), static_cast<qint64>(theApp.ipv6ProofSource()));
    // Dotted-quad form of publicIP, so callers that just need a literal (the port test URL) do
    // not each reimplement the ED2K byte order. Empty until a server tells us our IPv4.
    ed2k.insert(QStringLiteral("publicIPv4"),
                theApp.publicIP() != 0 ? ipstr(theApp.publicIP()) : QString());
    insertOwnCountries(ed2k);

    if (ed2kConnected && theApp.serverConnect) {
        ed2k.insert(QStringLiteral("clientID"),
                     static_cast<qint64>(theApp.serverConnect->clientID()));
        ed2k.insert(QStringLiteral("lowID"), theApp.serverConnect->isLowID());
        ed2k.insert(QStringLiteral("publicIP"),
                     static_cast<qint64>(theApp.publicIP()));

        // Working servers only, like the status bar (#167)
        QCborMap counts;
        insertEd2kCounts(counts);
        ed2k.insert(QStringLiteral("totalUsers"), counts.value(QStringLiteral("ed2kUsers")));
        ed2k.insert(QStringLiteral("totalFiles"), counts.value(QStringLiteral("ed2kFiles")));

        // Current server details
        const auto* srv = theApp.serverConnect->currentServer();
        if (srv) {
            QCborMap server;
            server.insert(QStringLiteral("name"), srv->name());
            server.insert(QStringLiteral("description"), srv->description());
            server.insert(QStringLiteral("address"), srv->address());
            server.insert(QStringLiteral("addr"), srv->ipAddress().toString());   // IPv6-capable
            server.insert(QStringLiteral("port"), srv->port());
            server.insert(QStringLiteral("version"), srv->version());
            server.insert(QStringLiteral("users"), static_cast<qint64>(srv->users()));
            server.insert(QStringLiteral("files"), static_cast<qint64>(srv->files()));
            server.insert(QStringLiteral("obfuscated"),
                          theApp.serverConnect->isConnectedObfuscated());
            server.insert(QStringLiteral("lowIDUsers"),
                          static_cast<qint64>(srv->lowIDUsers()));
            server.insert(QStringLiteral("ping"), static_cast<qint64>(srv->ping()));
            server.insert(QStringLiteral("softFiles"),
                          static_cast<qint64>(srv->softFiles()));
            server.insert(QStringLiteral("hardFiles"),
                          static_cast<qint64>(srv->hardFiles()));
            server.insert(QStringLiteral("tcpFlags"),
                          static_cast<qint64>(srv->tcpFlags()));
            server.insert(QStringLiteral("udpFlags"),
                          static_cast<qint64>(srv->udpFlags()));
            // The extended feature list (MFC NetworkInfoDlg.cpp:182-213), decided here:
            // TCP obfuscation needs the obfuscation port, which the flags do not carry.
            const uint32 tcp = srv->tcpFlags();
            const uint32 udp = srv->udpFlags();
            server.insert(QStringLiteral("features"), QCborMap{
                {QStringLiteral("tcpCompression"), (tcp & SrvTcpFlag::Compression) != 0},
                {QStringLiteral("shortTags"), (tcp & SrvTcpFlag::NewTags) != 0 || (udp & SrvUdpFlag::NewTags) != 0},
                {QStringLiteral("unicode"), (tcp & SrvTcpFlag::Unicode) != 0 || (udp & SrvUdpFlag::Unicode) != 0},
                {QStringLiteral("intTypeTags"), (tcp & SrvTcpFlag::TypeTagInteger) != 0},
                {QStringLiteral("udpSources"), (udp & SrvUdpFlag::ExtGetSources) != 0},
                {QStringLiteral("udpSources2"), (udp & SrvUdpFlag::ExtGetSources2) != 0},
                {QStringLiteral("udpFiles"), (udp & SrvUdpFlag::ExtGetFiles) != 0},
                {QStringLiteral("largeFiles"), srv->supportsLargeFilesTCP() || srv->supportsLargeFilesUDP()},
                {QStringLiteral("obfuscationUdp"), srv->supportsObfuscationUDP()},
                {QStringLiteral("obfuscationTcp"), srv->supportsObfuscationTCP()},
                // Not MFC: IPv6 and NAT callback extensions, as usable on this login
                {QStringLiteral("ipv6Tcp"), srv->supportsIPv6()},
                {QStringLiteral("ipv6Udp"), srv->supportsIPv6UDP()},
                {QStringLiteral("lowIdHolePunch"), srv->supportsLowIdHolePunch()},
                {QStringLiteral("lugdunumNat"), srv->supportsLugdunumNat()},
                {QStringLiteral("holePunchExtension"), srv->supportsHolePunchExtension()},
                {QStringLiteral("natRendezvous"), srv->supportsNatRendezvous()},
                {QStringLiteral("natWake"), srv->supportsNatWake()},
                {QStringLiteral("foreignCallback"), srv->supportsForeignCallbackUDP()}});
            ed2k.insert(QStringLiteral("server"), server);
        }
    }
    info.insert(QStringLiteral("ed2k"), ed2k);

    // -- Kad section ----------------------------------------------------------
    QCborMap kadInfo;
    auto* kad = kad::Kademlia::instance();
    const bool kadRunning = kad && kad->isRunning();
    const bool kadConnected = kad && kad->isConnected();
    const bool kadFirewalled = kad && kad->isFirewalled();

    kadInfo.insert(QStringLiteral("running"), kadRunning);
    kadInfo.insert(QStringLiteral("connected"), kadConnected);
    kadInfo.insert(QStringLiteral("firewalled"), kadFirewalled);
    kadInfo.insert(QStringLiteral("buddyMissing"), kad && kad->isBuddyMissing());

    if (kadConnected && kad) {
        kadInfo.insert(QStringLiteral("udpFirewalled"),
                       kad::UDPFirewallTester::isFirewalledUDP(true));
        kadInfo.insert(QStringLiteral("udpVerified"),
                       kad::UDPFirewallTester::isVerified());

        // Buddy (firewall traversal): 0 none, 1 connecting, 2 connected (BuddyStatus)
        if (theApp.clientList) {
            const BuddyStatus bs = theApp.clientList->buddyStatus();
            kadInfo.insert(QStringLiteral("buddyStatus"), static_cast<int>(bs));
            const UpDownClient* buddy = theApp.clientList->getBuddy();
            if (bs == BuddyStatus::Connected && buddy) {
                kadInfo.insert(QStringLiteral("buddyName"), buddy->userName());
                if (!buddy->userAddress().isNull())
                    kadInfo.insert(QStringLiteral("buddyAddress"), buddy->userAddress().toString());
                kadInfo.insert(QStringLiteral("buddyPort"), buddy->userPort());
            }
            // Firewalled nodes we relay for
            QCborArray served;
            const std::time_t now = std::time(nullptr);
            for (const UpDownClient* c : theApp.clientList->servedBuddies()) {
                served.append(QCborMap{
                    {QStringLiteral("address"), c->userAddress().toString()},
                    {QStringLiteral("port"), c->userPort()},
                    {QStringLiteral("name"), c->userName()},
                    {QStringLiteral("software"), c->displaySoftwareStr()},
                    {QStringLiteral("connectedSecs"),
                     static_cast<qint64>(std::max<std::time_t>(now - c->kadStateSince(), 0))}});
            }
            kadInfo.insert(QStringLiteral("buddiesServed"), served.size());
            kadInfo.insert(QStringLiteral("servedBuddies"), served);
            kadInfo.insert(QStringLiteral("buddiesServedMax"),
                           static_cast<int>(thePrefs.servedBuddyLimit()));
        }

        auto* prefs = kad->getPrefs();
        if (prefs) {
            kadInfo.insert(QStringLiteral("ip"),
                           static_cast<qint64>(prefs->ipAddress()));
            kadInfo.insert(QStringLiteral("ipCC"), countryCodeOf(QHostAddress(prefs->ipAddress())));
            kadInfo.insert(QStringLiteral("id"),
                           static_cast<qint64>(prefs->ipAddress()));
            kadInfo.insert(QStringLiteral("hash"),
                           prefs->kadId().toHexString());
            kadInfo.insert(QStringLiteral("internPort"), prefs->internKadPort());
            kadInfo.insert(QStringLiteral("externPort"),
                           prefs->useExternKadPort()
                               ? prefs->externalKadPort() : 0);
        }

        kadInfo.insert(QStringLiteral("lanMode"), kad->isRunningInLANMode());
        kadInfo.insert(QStringLiteral("users"),
                       static_cast<qint64>(kad->getKademliaUsers()));
        kadInfo.insert(QStringLiteral("usersExperimental"),
                       static_cast<qint64>(kad->getKademliaUsers(true)));
        kadInfo.insert(QStringLiteral("files"),
                       static_cast<qint64>(kad->getKademliaFiles()));

        auto* indexed = kad->getIndexed();
        if (indexed) {
            QCborMap idx;
            idx.insert(QStringLiteral("source"),
                       static_cast<qint64>(indexed->m_totalIndexSource));
            idx.insert(QStringLiteral("keyword"),
                       static_cast<qint64>(indexed->m_totalIndexKeyword));
            idx.insert(QStringLiteral("notes"),
                       static_cast<qint64>(indexed->m_totalIndexNotes));
            idx.insert(QStringLiteral("load"),
                       static_cast<qint64>(indexed->m_totalIndexLoad));
            kadInfo.insert(QStringLiteral("indexed"), idx);
        }
    }
    info.insert(QStringLiteral("kad"), kadInfo);

    // Port mapping — reported alongside the firewall state because they answer
    // the same user question, and because a Degraded mapping is precisely the
    // case where "port forwarded" and "still firewalled" are both true.
    QCborMap portMapInfo;
    if (theApp.portMapper != nullptr) {
        const PortMapper* mapper = theApp.portMapper;
        portMapInfo.insert(QStringLiteral("status"), static_cast<int>(mapper->status()));
        portMapInfo.insert(QStringLiteral("statusText"), portMapStatusName(mapper->status()));
        portMapInfo.insert(QStringLiteral("method"), static_cast<int>(mapper->activeMethod()));
        portMapInfo.insert(QStringLiteral("methodText"),
                           portMapMethodName(mapper->activeMethod()));
        portMapInfo.insert(QStringLiteral("externalAddress"),
                           mapper->externalAddress().toString());

        QCborArray mappings;
        for (const PortMapping& mapping : mapper->mappings()) {
            QCborMap entry;
            entry.insert(QStringLiteral("purpose"),
                         portMapPurposeName(mapping.request.purpose));
            entry.insert(QStringLiteral("protocol"),
                         mapping.request.protocol == PortMapProtocol::Udp
                             ? QStringLiteral("UDP") : QStringLiteral("TCP"));
            entry.insert(QStringLiteral("family"),
                         mapping.request.family == PortMapFamily::IPv6 ? 6 : 4);
            entry.insert(QStringLiteral("internalPort"), mapping.request.internalPort);
            entry.insert(QStringLiteral("externalPort"), mapping.externalPort);
            entry.insert(QStringLiteral("lifetime"),
                         static_cast<qint64>(mapping.lifetimeSecs));
            entry.insert(QStringLiteral("usable"), mapping.isUsable());
            mappings.append(entry);
        }
        portMapInfo.insert(QStringLiteral("mappings"), mappings);
    } else {
        portMapInfo.insert(QStringLiteral("status"),
                           static_cast<int>(PortMapStatus::Disabled));
        portMapInfo.insert(QStringLiteral("statusText"),
                           portMapStatusName(PortMapStatus::Disabled));
    }
    info.insert(QStringLiteral("portmap"), portMapInfo);

    // -- own shared files (eD2K; the daemon adds ed3k's) ------------------------
    if (auto* sf = theApp.sharedFileList) {
        qint64 published = 0;
        sf->forEachFile([&published](KnownFile* f) {
            if (f->publishedED2K() || f->lastPublishTimeKadSrc() > 0)
                ++published;
        });
        info.insert(QStringLiteral("shared"),
                    QCborMap{{QStringLiteral("ed2kTotal"), static_cast<qint64>(sf->getCount())},
                             {QStringLiteral("ed2kHashing"), static_cast<qint64>(sf->getHashingCount())},
                             {QStringLiteral("ed2kPublished"), published}});
    }

    return info;
}

QCborArray kadContacts()
{
    QCborArray contacts;
    auto* kad = kad::Kademlia::instance();
    if (kad && kad->isRunning()) {
        auto* zone = kad->getRoutingZone();
        if (zone) {
            kad::ContactArray allContacts;
            zone->getAllEntries(allContacts);
            for (const auto* c : allContacts) {
                QCborMap m;
                m.insert(QStringLiteral("clientId"), c->getClientID().toHexString());
                m.insert(QStringLiteral("distance"), c->getDistance().toBinaryString());
                m.insert(QStringLiteral("ip"), static_cast<qint64>(c->address().toUint32()));
                m.insert(QStringLiteral("addr"), c->address().toString());   // IPv6-capable form
                m.insert(QStringLiteral("cc"), countryCodeOf(c->address()));
                m.insert(QStringLiteral("udpPort"), c->getUDPPort());
                m.insert(QStringLiteral("tcpPort"), c->getTCPPort());
                m.insert(QStringLiteral("version"), c->getVersion());
                m.insert(QStringLiteral("type"), c->getType());
                // The contact icon (MFC KadContactListCtrl.cpp:117-124)
                m.insert(QStringLiteral("ipVerified"), c->isIpVerified());
                m.insert(QStringLiteral("bootstrap"), c->isBootstrapContact());
                contacts.append(m);
            }
        }
    }
    return contacts;
}

namespace {

/// A row of kadIncoming().
QCborMap incomingRow(const kad::IncomingRequest& r, uint64 now)
{
    const Address addr = Address::fromHostOrder(r.ip);
    return QCborMap{
        {QStringLiteral("id"), static_cast<qint64>(r.id)},
        {QStringLiteral("agoMs"), static_cast<qint64>(now - std::min(r.at, now))},
        {QStringLiteral("type"), static_cast<qint64>(r.type)},
        {QStringLiteral("target"), r.hasTarget ? r.target.toHexString() : QString()},
        {QStringLiteral("name"), r.name},
        {QStringLiteral("nameLookedUp"), r.nameLookedUp},
        {QStringLiteral("addr"), r.port != 0 ? QStringLiteral("%1:%2").arg(addr.toString()).arg(r.port)
                                             : addr.toString()},
        {QStringLiteral("cc"), countryCodeOf(addr)},
        {QStringLiteral("contacts"), r.contacts},
        {QStringLiteral("results"), r.results},
        {QStringLiteral("records"), r.records},
        {QStringLiteral("stored"), r.records >= 0 ? (r.answered ? r.records : 0) : -1},
        {QStringLiteral("load"), r.load},
        {QStringLiteral("answered"), r.answered},
        {QStringLiteral("refused"), static_cast<qint64>(r.refusal)},
        {QStringLiteral("refusedArg"), r.refusalArg},
    };
}

} // namespace

QCborArray kadIncoming()
{
    QCborArray out;
    auto* kad = kad::Kademlia::instance();
    auto* listener = kad && kad->isRunning() ? kad::Kademlia::getInstanceUDPListener() : nullptr;
    if (!listener)
        return out;
    const uint64 now = getTickCount();
    for (const auto& r : listener->incomingLog().snapshot())
        out.append(incomingRow(r, now));
    return out;
}

qint64 kadIncomingCount()
{
    auto* kad = kad::Kademlia::instance();
    auto* listener = kad && kad->isRunning() ? kad::Kademlia::getInstanceUDPListener() : nullptr;
    return listener ? qint64(listener->incomingLog().size()) : 0;
}

QCborMap kadIncomingGraph(quint64 id)
{
    auto* kad = kad::Kademlia::instance();
    auto* listener = kad && kad->isRunning() ? kad::Kademlia::getInstanceUDPListener() : nullptr;
    const auto r = listener ? listener->incomingLog().find(id) : std::nullopt;
    if (!r)
        return QCborMap{{QStringLiteral("found"), false}};
    QCborMap m = incomingRow(*r, getTickCount());
    m.insert(QStringLiteral("found"), true);
    m.insert(QStringLiteral("wanted"), r->wanted);
    m.insert(QStringLiteral("own"), QCborMap{{QStringLiteral("id"), r->own.toHexString()}});
    m.insert(QStringLiteral("asker"), QCborMap{
        {QStringLiteral("id"), r->hasAsker ? r->asker.toHexString() : QString()},
        {QStringLiteral("addr"), m.value(QStringLiteral("addr"))},
        {QStringLiteral("cc"), m.value(QStringLiteral("cc"))},
        {QStringLiteral("version"), r->hasAsker ? qint64(r->askerVersion) : qint64(-1)},
    });
    QCborArray handed;
    for (const auto& c : r->handed) {
        const Address addr = Address::fromHostOrder(c.ip);
        handed.append(QCborMap{
            {QStringLiteral("id"), c.id.toHexString()},
            {QStringLiteral("addr"), QStringLiteral("%1:%2").arg(addr.toString()).arg(c.port)},
            {QStringLiteral("cc"), countryCodeOf(addr)},
            {QStringLiteral("version"), qint64(c.version)},
        });
    }
    m.insert(QStringLiteral("handed"), handed);
    return m;
}

QCborMap kadStatus()
{
    QCborMap status;
    auto* kad = kad::Kademlia::instance();
    status.insert(QStringLiteral("running"), kad && kad->isRunning());
    status.insert(QStringLiteral("connected"), kad && kad->isConnected());
    status.insert(QStringLiteral("firewalled"), kad && kad->isFirewalled());
    status.insert(QStringLiteral("firewalledVerified"), kad && kad->isFirewalledVerified());
    status.insert(QStringLiteral("buddyMissing"), kad && kad->isBuddyMissing());

    if (kad && kad->isRunning()) {
        auto* zone = kad->getRoutingZone();
        if (zone) {
            kad::ContactArray allContacts;
            zone->getAllEntries(allContacts);
            status.insert(QStringLiteral("contactCount"),
                          static_cast<qint64>(allContacts.size()));
        }
        auto* udp = kad->getUDPListener();
        if (udp) {
            status.insert(QStringLiteral("hellosSent"),
                          static_cast<qint64>(udp->totalHellosSent()));
            status.insert(QStringLiteral("hellosReceived"),
                          static_cast<qint64>(udp->totalHellosReceived()));
        }
        status.insert(QStringLiteral("users"),
                      static_cast<qint64>(kad->getKademliaUsers()));
        status.insert(QStringLiteral("usersExperimental"),
                      static_cast<qint64>(kad->getKademliaUsers(true)));
        status.insert(QStringLiteral("files"),
                      static_cast<qint64>(kad->getKademliaFiles()));
    }
    if (kad && kad->isConnected()) {
        status.insert(QStringLiteral("udpFirewalled"),
                      kad::UDPFirewallTester::isFirewalledUDP(true));
        status.insert(QStringLiteral("udpVerified"),
                      kad::UDPFirewallTester::isVerified());
        auto* prefs = kad->getPrefs();
        if (prefs) {
            status.insert(QStringLiteral("ip"),
                          static_cast<qint64>(prefs->ipAddress()));
            status.insert(QStringLiteral("ipCC"), countryCodeOf(QHostAddress(prefs->ipAddress())));
            // ID is the IP in eD2K byte order (first octet in LSB)
            const uint32_t kadIp = prefs->ipAddress();
            const uint32_t ed2kId = ((kadIp & 0xFF) << 24) | ((kadIp & 0xFF00) << 8)
                                  | ((kadIp >> 8) & 0xFF00) | ((kadIp >> 24) & 0xFF);
            status.insert(QStringLiteral("id"),
                          static_cast<qint64>(ed2kId));
            status.insert(QStringLiteral("internPort"), prefs->internKadPort());
            status.insert(QStringLiteral("externPort"),
                          prefs->useExternKadPort()
                              ? prefs->externalKadPort() : 0);
        }
    }
    // status bar shows eD2K and Kad counts side by side
    insertEd2kCounts(status);
    return status;
}

namespace {

// [[cc, count]], most first; cc "" = unknown.
QCborArray countriesToCbor(const CountryCensus& census, CountryCensus::Scope scope)
{
    QCborArray out;
    for (const auto& country : census.countries(scope))
        out.append(QCborArray{country.cc, static_cast<qint64>(country.count)});
    return out;
}

} // namespace

QCborMap kadStats()
{
    QCborMap out;

    if (const auto* stats = theApp.statistics) {
        out.insert(QStringLiteral("session"), countersToCbor(stats->kadSession()));
        out.insert(QStringLiteral("cumulative"), countersToCbor(stats->cumulativeKad()));
    }

    QCborMap current;
    auto* kad = kad::Kademlia::instance();
    const bool running = kad && kad->isRunning();
    current.insert(QStringLiteral("running"), running);
    current.insert(QStringLiteral("connected"), kad && kad->isConnected());
    current.insert(QStringLiteral("firewalled"), kad && kad->isFirewalled());
    current.insert(QStringLiteral("udpFirewalled"),
                   kad && kad->isConnected() && kad::UDPFirewallTester::isFirewalledUDP(true));
    current.insert(QStringLiteral("lanMode"), running && kad->isRunningInLANMode());

    if (running) {
        qint64 verified = 0;
        qint64 bootstrap = 0;
        std::array<qint64, 5> byType{};
        QMap<int, qint64> byVersion;
        kad::ContactArray contacts;
        if (auto* zone = kad->getRoutingZone())
            zone->getAllEntries(contacts);
        for (const auto* c : contacts) {
            verified += c->isIpVerified() ? 1 : 0;
            bootstrap += c->isBootstrapContact() ? 1 : 0;
            ++byType[std::min<std::size_t>(c->getType(), byType.size() - 1)];
            ++byVersion[c->getVersion()];
        }
        current.insert(QStringLiteral("contacts"), static_cast<qint64>(contacts.size()));
        current.insert(QStringLiteral("verified"), verified);
        current.insert(QStringLiteral("bootstrap"), bootstrap);

        QCborArray types;
        for (const qint64 n : byType)
            types.append(n);
        current.insert(QStringLiteral("byType"), types);

        QCborArray versions;
        for (auto it = byVersion.cbegin(); it != byVersion.cend(); ++it)
            versions.append(QCborArray{it.key(), it.value()});
        current.insert(QStringLiteral("byVersion"), versions);

        current.insert(QStringLiteral("users"), static_cast<qint64>(kad->getKademliaUsers()));
        current.insert(QStringLiteral("files"), static_cast<qint64>(kad->getKademliaFiles()));
        if (const auto* indexed = kad->getIndexed()) {
            current.insert(QStringLiteral("indexedKeywords"),
                           static_cast<qint64>(indexed->m_totalIndexKeyword));
            current.insert(QStringLiteral("indexedSources"),
                           static_cast<qint64>(indexed->m_totalIndexSource));
            current.insert(QStringLiteral("indexedNotes"),
                           static_cast<qint64>(indexed->m_totalIndexNotes));
            current.insert(QStringLiteral("indexedLoad"),
                           static_cast<qint64>(indexed->m_totalIndexLoad));
        }
        current.insert(QStringLiteral("activeSearches"),
                       static_cast<qint64>(kad::SearchManager::getSearches().size()));
        if (const auto* safeKad = kad::Kademlia::getInstanceSafeKad()) {
            current.insert(QStringLiteral("safeKadTracked"),
                           static_cast<qint64>(safeKad->trackedCount()));
            current.insert(QStringLiteral("safeKadBanned"),
                           static_cast<qint64>(safeKad->bannedCount()));
        }
    }
    out.insert(QStringLiteral("current"), current);

    if (const auto* census = theApp.kadNodeCensus) {
        using Scope = CountryCensus::Scope;
        const auto scopeMap = [census](Scope scope) {
            QCborMap m;
            m.insert(QStringLiteral("contacted"), static_cast<qint64>(census->contacted(scope)));
            m.insert(QStringLiteral("listed"), static_cast<qint64>(census->listed(scope)));
            m.insert(QStringLiteral("countries"), countriesToCbor(*census, scope));
            return m;
        };
        QCborMap seen;
        seen.insert(QStringLiteral("session"), scopeMap(Scope::Session));
        seen.insert(QStringLiteral("cumulative"), scopeMap(Scope::Cumulative));
        out.insert(QStringLiteral("seen"), seen);
    }

    return out;
}

QCborMap clientStats()
{
    QCborMap out;
    if (const auto* census = theApp.clientCensus) {
        using Scope = CountryCensus::Scope;
        const auto scopeMap = [census](Scope scope) {
            QCborMap m;
            m.insert(QStringLiteral("seen"), static_cast<qint64>(census->seen(scope)));
            m.insert(QStringLiteral("identified"), static_cast<qint64>(census->identified(scope)));
            m.insert(QStringLiteral("countries"), countriesToCbor(*census, scope));
            return m;
        };
        QCborMap seen;
        seen.insert(QStringLiteral("session"), scopeMap(Scope::Session));
        seen.insert(QStringLiteral("cumulative"), scopeMap(Scope::Cumulative));
        out.insert(QStringLiteral("seen"), seen);
    }
    return out;
}

} // namespace eMule::ops
