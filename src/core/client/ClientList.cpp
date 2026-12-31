#include "pch.h"
/// @file ClientList.cpp
/// @brief Client list manager implementation — Phase 1.
///
/// Ported from MFC CClientList (srchybrid/ClientList.cpp).

#include "client/ClientList.h"
#include "client/ClientCredits.h"
#include "client/UpDownClient.h"
#include "ipfilter/IPFilter.h"
#include "stats/Statistics.h"
#include "app/AppContext.h"
#include "prefs/Preferences.h"
#include "utils/Log.h"
#include "utils/OtherFunctions.h"
#include "net/ClientReqSocket.h"
#include "net/ListenSocket.h"
#include "net/natt/KadBuddyNatPath.h"
#include "server/Server.h"
#include "server/ServerList.h"
#include "kademlia/KadFirewallTester.h"
#include "kademlia/KadBuddyStore.h"
#include "kademlia/KadIncomingLog.h"
#include "kademlia/KadLog.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadPrefs.h"
#include "transfer/DownloadQueue.h"
#include "transfer/UploadQueue.h"
#include "utils/TimeUtils.h"
#include "utils/ArgStr.h"

#include <algorithm>
#include <cstring>
#include <unordered_set>



namespace eMule {

namespace {
/// How long a peer may claim us as its buddy without connecting. A pending claim holds no
/// slot (as MFC), this is cleanup; a real firewalled node dials within seconds.
constexpr std::time_t kIncomingBuddyTimeoutSecs = 5 * 60;

/// Whether @p client's server ID was issued by @p server. A LowID is only unique per
/// server, so with two server sessions the same number names two different peers. A null
/// @p server matches any; so does a source whose server is unknown. Sources from an IPv6
/// session carry no IPv4 server address (cf. ServerConnect::isLocalServer).
bool sourceOfServer(const UpDownClient& client, const Server* server)
{
    if (!server || client.serverPort() == 0)
        return true;
    if (client.serverPort() != server->port())
        return false;
    return client.serverAddress().isNull() || server->hasAddress(client.serverAddress());
}
} // namespace

// ===========================================================================
// Construction / Destruction
// ===========================================================================

ClientList::ClientList(QObject* parent)
    : EntityList<UpDownClient>(parent)
    , m_lastBanCleanUp(getTickCount())
{
    globalDeadSourceList.init(true);
}

ClientList::~ClientList() = default;

// ===========================================================================
// Client management
// ===========================================================================

void ClientList::addClient(UpDownClient* client, bool skipDupTest)
{
    // EntityList::addEntity: null-check -> pointer dup-check -> append ->
    // onEntityAdded() (emits clientAdded). Matches MFC list.Find() semantics.
    addEntity(client, skipDupTest);
}

void ClientList::removeClient(UpDownClient* client, const QString& reason)
{
    if (!client)
        return;
    // Detach from every queue before the object goes — MFC ClientList.cpp:167-179.
    if (contains(client)) {
        if (theApp.uploadQueue) {
            theApp.uploadQueue->removeFromUploadQueue(
                client, QStringLiteral("ClientList::removeClient: ") + reason);
            theApp.uploadQueue->removeFromWaitingQueue(client);
        }
        if (theApp.downloadQueue)
            theApp.downloadQueue->removeSource(client);
        // EntityList::removeEntity: find -> erase -> onEntityRemoved() (emits clientRemoved).
        removeEntity(client);
    }
    // MFC RemoveFromKadList: next processKadList() sees the loss and re-arms the search
    if (m_buddy == client)
        m_buddy = nullptr;
    removeConnectingClient(client);
}

bool ClientList::isValidClient(const UpDownClient* client) const
{
    return contains(client);
}

int ClientList::clientCount() const
{
    return count();
}

std::size_t ClientList::memoryBytes() const
{
    std::size_t n = 0;
    for (const auto* client : m_items)
        n += client->memoryBytes();
    return n;
}

void ClientList::deleteAll()
{
    m_items.clear();
}

// ===========================================================================
// Incoming connection handling
// ===========================================================================

void ClientList::handleIncomingConnection(ClientReqSocket* socket)
{
    auto* client = new UpDownClient(this);
    client->wireIncomingSocket(socket);
    addClient(client);
}

UpDownClient* ClientList::attachToAlreadyKnown(UpDownClient* newClient, ClientReqSocket* sender)
{
    if (!newClient)
        return nullptr;

    // MFC's two-priority scan: remember the first user-hash match, but let an address match
    // win outright and stop the search (srchybrid/ClientList.cpp:193-203).
    //
    // Divergence: newClient is skipped. MFC's throwaway is not in the list yet at this point
    // (it calls AddClient only when no match is found), which is why MFC needs its
    // "found_client == tocheck" early-return. Ours is added by handleIncomingConnection the
    // moment the socket is accepted, so an unguarded scan would always match itself on
    // address and never reach the real client. Skipping self reproduces MFC's self-match
    // outcome ("nothing to merge") and, unlike MFC's, does not depend on list order.
    UpDownClient* found = nullptr;
    for (auto* candidate : m_items) {
        if (candidate == newClient)
            continue;
        if (!found && newClient->compare(candidate, /*ignoreUserHash*/ false))
            found = candidate;                       // matching user hash
        if (newClient->compare(candidate, /*ignoreUserHash*/ true)) {
            found = candidate;                       // matching address — wins
            break;
        }
    }

    if (!found)
        return nullptr;

    if (sender) {
        if (auto* oldSocket = qobject_cast<ClientReqSocket*>(found->socket())) {
            if (oldSocket->isConnected()
                && (found->userAddress() != newClient->userAddress()
                    || found->userPort() != newClient->userPort()))
            {
                // The known client is live on a different address, so one of the two is
                // lying about its user hash. MFC ClientList.cpp:213-226.
                if (found->credits()
                    && found->credits()->currentIdentState(found->userAddress())
                           == IdentState::Identified)
                {
                    // found is cryptographically identified, so the newcomer is the bad guy.
                    if (thePrefs.logBannedClients()) {
                        logLeecher(QStringLiteral("Clients: %1 (%2), Ban reason: Userhash invalid")
                                       .arg(newClient->userName(),
                                            ipstr(newClient->connectAddress())));
                    }
                    newClient->ban(QStringLiteral("Userhash invalid"));
                } else if (thePrefs.logBannedClients()) {
                    logLeecher(QStringLiteral("Found matching client, to a currently connected "
                                              "client: %1 (%2) and %3 (%4)")
                                   .arg(newClient->userName(), ipstr(newClient->connectAddress()),
                                        found->userName(), ipstr(found->connectAddress())));
                }
                return nullptr;
            }

            // The known client's socket is stale — drop it before taking the new one. MFC
            // clears the socket's back-pointer here (`socket->client = NULL`); releaseSocket()
            // also cuts the signals, or a clientDisconnected from the close would reach
            // `found` and null out the socket we are about to give it.
            found->releaseSocket(/*destroy*/ true);
        }

        // Re-home the socket. Disconnecting during the very emission that got us here is
        // safe in Qt — the running slot completes, later signals go to `found` instead.
        QObject::disconnect(sender, nullptr, newClient, nullptr);
        newClient->setSocket(nullptr);
        found->wireIncomingSocket(sender);
    }

    return found;
}

// ===========================================================================
// Find operations (linear scan, matching MFC)
// ===========================================================================

UpDownClient* ClientList::findByIP(uint32 ip) const
{
    for (auto* c : m_items) {
        if (c->userAddress().toNetworkUint32() == ip)
            return c;
    }
    return nullptr;
}

UpDownClient* ClientList::findByIP(uint32 ip, uint16 port) const
{
    for (auto* c : m_items) {
        if (c->userAddress().toNetworkUint32() == ip && c->userPort() == port)
            return c;
    }
    return nullptr;
}

UpDownClient* ClientList::findByAddress(const Address& addr, uint16 port) const
{
    if (addr.isNull())
        return nullptr;
    for (auto* c : m_items) {
        if (c->userAddress() == addr && c->userPort() == port)
            return c;
    }
    return nullptr;
}

UpDownClient* ClientList::findByConnIP(uint32 ip, uint16 port) const
{
    for (auto* c : m_items) {
        if (c->connectAddress().toNetworkUint32() == ip && c->userPort() == port)
            return c;
    }
    return nullptr;
}

UpDownClient* ClientList::findByConnAddress(const Address& addr) const
{
    if (addr.isNull())
        return nullptr;
    for (auto* c : m_items) {
        if (c->connectAddress() == addr)
            return c;
    }
    return nullptr;
}

UpDownClient* ClientList::findByUserHash(const uint8* hash, uint32 ip, uint16 port) const
{
    // Two-pass: prefer exact match (hash+IP+port), fallback to hash-only
    UpDownClient* hashOnlyMatch = nullptr;

    for (auto* c : m_items) {
        if (md4equ(c->userHash(), hash)) {
            if (ip != 0 && port != 0
                && c->userAddress().toNetworkUint32() == ip && c->userPort() == port)
            {
                return c;  // exact match
            }
            if (!hashOnlyMatch)
                hashOnlyMatch = c;
        }
    }

    return hashOnlyMatch;
}

UpDownClient* ClientList::findByRowId(uint64 rowId) const
{
    const auto it = std::ranges::find(m_items, rowId, &UpDownClient::rowId);
    return it != m_items.end() ? *it : nullptr;
}

UpDownClient* ClientList::findByEndpoint_UDP(const Address& addr, uint16 udpPort) const
{
    if (addr.isNull())
        return nullptr;
    for (auto* c : m_items) {
        if (c->userAddress() == addr && c->udpPort() == udpPort)
            return c;
    }
    return nullptr;
}

UpDownClient* ClientList::findByServerID(uint32 serverIP, uint32 ed2kUserID, uint16 serverPort) const
{
    // Convert ED2K user ID to hybrid format (matches MFC ntohl conversion)
    const uint32 hybridID = ntohl(ed2kUserID);

    for (auto* c : m_items) {
        if (c->serverAddress().toNetworkUint32() == serverIP && c->userIDHybrid() == hybridID
            && (serverPort == 0 || c->serverPort() == 0 || c->serverPort() == serverPort))
            return c;
    }
    return nullptr;
}

UpDownClient* ClientList::findByUserID_KadPort(uint32 clientID, uint16 kadPort) const
{
    for (auto* c : m_items) {
        if (c->userIDHybrid() == clientID && c->kadPort() == kadPort)
            return c;
    }
    return nullptr;
}

UpDownClient* ClientList::findByIP_KadPort(uint32 ip, uint16 kadPort) const
{
    for (auto* c : m_items) {
        if (c->userAddress().toNetworkUint32() == ip && c->kadPort() == kadPort)
            return c;
    }
    return nullptr;
}

// ===========================================================================
// Buddy management (Kademlia)
// ===========================================================================

void ClientList::setBuddy(UpDownClient* buddy, BuddyStatus status)
{
    const std::time_t now = std::time(nullptr);
    const auto originName = [](BuddyOrigin o) {
        return o == BuddyOrigin::Claim ? QStringLiteral("ExtSX claim") : QStringLiteral("Kad offer");
    };
    const BuddyOrigin lostOrigin = m_buddyOrigin;
    if (status == BuddyStatus::Connected && buddy
        && (m_buddyStatus != BuddyStatus::Connected || m_buddy != buddy)) {
        m_buddyOrigin = buddy->buddyViaClaim() ? BuddyOrigin::Claim : BuddyOrigin::KadOffer;
        m_buddyInfo = buddy->kadBuddyInfo();
        m_buddySince = now;
        m_buddyEndpoint = {buddy->connectAddress(), buddy->userPort(), buddy->kadPort(), {}};
        std::copy_n(buddy->userHash(), 16, m_buddyEndpoint.userHash.begin());
        m_lostClaimBuddy.reset();
        kad::logKad(QStringLiteral("Kad: buddy set — %1 (%2)")
                        .arg(m_buddyInfo, originName(m_buddyOrigin)));
        if (auto* store = kad::Kademlia::buddyStore())
            store->noteConnected(buddy->connectAddress().toUint32(), buddy->userPort(), now);
    } else if (status == BuddyStatus::None) {
        if (m_buddyStatus == BuddyStatus::Connected)
            kad::logKad(QStringLiteral("Kad: buddy lost — %1 (%2), held %3 s")
                            .arg(argStr(m_buddyInfo), argStr(originName(lostOrigin)), argStr(now - m_buddySince)));
        else if (m_buddyStatus == BuddyStatus::Connecting)
            kad::logKad(QStringLiteral("Kad: no buddy candidate left"));
        m_buddyOrigin = BuddyOrigin::None;
    }

    // Losing our buddy while firewalled — instantly re-trigger buddy search. Not MFC
    // (ClientList.cpp:578-585 tests theApp.IsFirewalled() && IsFirewalledUDP(true)): the same
    // Kad-only gate as the search start in Kademlia::process.
    if (status == BuddyStatus::None && (m_buddyStatus != BuddyStatus::None || m_buddy)) {
        if (auto* kadInst = kad::Kademlia::instance()) {
            if (kadInst->isRunning() && kadInst->isFirewalled()
                && !kad::UDPFirewallTester::isOpenAndVerified())
            {
                if (auto* prefs = kad::Kademlia::getInstancePrefs())
                    prefs->setFindBuddy(true);
                // A claimed buddy is not near ~KadID: no search finds it, so claim it again
                if (m_buddyStatus == BuddyStatus::Connected && lostOrigin == BuddyOrigin::Claim)
                    m_lostClaimBuddy = m_buddyEndpoint;
            }
        }
    }

    m_buddy = buddy;
    m_buddyStatus = status;
}

UpDownClient* ClientList::requestTCP(uint32 ip, uint16 tcpPort, uint16 udpPort,
                                     const uint8* userHash, uint8 connectOptions)
{
    // MFC ClientList.cpp:662-692.
    const Address addr = Address::fromHostOrder(ip);
    if (theApp.isOwnTcpPort(tcpPort) && addr == Address::fromNetworkOrder(theApp.publicIP()))
        return nullptr;

    UpDownClient* client = findByConnIP(qToBigEndian(ip), tcpPort);
    if (client) {
        if (client->kadState() != KadState::None)
            return nullptr;
        // An existing socket would report an open port whatever its real state.
        if (client->socket())
            return nullptr;
    } else {
        // IP in the userId slot, as every Kad-originated client: 0 there reads as LowID.
        client = new UpDownClient(tcpPort, ip, 0, 0, nullptr);
        client->setConnectAddress(addr);
        addClient(client);
    }

    client->setKadPort(udpPort);
    client->setKadState(KadState::QueuedFwCheck);
    if (userHash && !isnulmd4(userHash)) {
        client->setUserHash(userHash);
        client->setConnectOptions(connectOptions, true, false);
    }
    return client;
}

BuddyRefusal ClientList::incomingBuddy(uint32 ip, uint16 tcpPort, uint16 udpPort,
                                       const uint8* clientID, const uint8* buddyID)
{
    // MFC ClientList.cpp:721-747, which serves one buddy. Here: while slots are free.
    // As MFC only connected buddies take a slot, a claim reserves nothing.
    const Address addr = Address::fromHostOrder(ip);
    if (BuddyRefusal why = buddyServeRefusal(addr, tcpPort); why.refused()) {
        kad::logKad(QStringLiteral("Kad: buddy claim from %1 refused — %2").arg(ipstr(addr), why.text));
        return why;
    }

    // A client we already know is refused (MFC: "It could cause conflicts"). The request is
    // one unverified UDP packet: accepting it would let anyone knowing an IP:port overwrite
    // that client's user hash and make it a served buddy. Also IncomingBuddy only turns
    // ConnectedBuddy in connectionEstablished(), which an open link never runs again.
    // A connected LowID claims over TCP instead: acceptBuddyClaim().
    if (findByConnIP(qToBigEndian(ip), tcpPort)) {
        kad::logKad(QStringLiteral("Kad: buddy claim from %1:%2 refused — already a known client")
                        .arg(ipstr(addr)).arg(tcpPort));
        return {kad::IncomingRefusal::KnownClient, 0, QStringLiteral("already a known client")};
    }

    // The request is one unverified UDP packet: bound the claims, oldest goes first.
    // Refusing instead would let spoofed requests lock real nodes out.
    if (pendingBuddyClaims() >= kMaxPendingBuddyClaims) {
        UpDownClient* oldest = nullptr;
        for (auto* other : m_items) {
            if (other->kadState() == KadState::IncomingBuddy
                && (!oldest || other->kadStateSince() < oldest->kadStateSince()))
                oldest = other;
        }
        if (oldest)
            oldest->setKadState(KadState::None);
    }

    // Create a new client for the incoming buddy. Same reason as requestBuddy() for putting
    // the IP in the userId slot: an IncomingBuddy that we have to dial back must not look
    // Low-ID to tryToConnect().
    auto* client = new UpDownClient(tcpPort, ip, 0, 0, nullptr);
    client->setConnectAddress(Address::fromHostOrder(ip));
    client->setKadPort(udpPort);
    client->setServedUdpSeen(addr, udpPort);
    client->setUserHash(clientID);
    client->setKadState(KadState::IncomingBuddy);
    client->setServedBuddy(true);
    client->setBuddyID(buddyID);

    addClient(client);
    kad::logKad(QStringLiteral("Kad: buddy claim from %1:%2 accepted (%3/%4 served)")
                    .arg(argStr(ipstr(Address::fromHostOrder(ip))), argStr(tcpPort),
                         argStr(servedBuddyCount()), argStr(thePrefs.servedBuddyLimit())));

    // No status change: MFC leaves m_nBuddyStatus alone here (srchybrid/ClientList.cpp:735-746)
    // and lets the client become ConnectedBuddy when its connection completes. Claiming
    // Connecting for an inbound request would block a genuine outgoing attempt behind a peer
    // that may never connect.
    return {};
}

UpDownClient* ClientList::refreshServedBuddy(uint32 ip, uint16 udpPort, const uint8* clientID,
                                             std::span<const uint8> block)
{
    // Repeat FINDBUDDY_REQ from a node we already serve: only its UDP mapping moves.
    // Caller checked the receiver key, so the IP is the sender's. Same IP as the first
    // request (or its TCP link when it claimed over TCP), same user hash.
    const Address addr = Address::fromHostOrder(ip);
    for (auto* client : m_items) {
        if (!client->isServedBuddy() || !client->hasValidHash()
            || std::memcmp(client->userHash(), clientID, 16) != 0)
            continue;
        const KadState st = client->kadState();
        if (st != KadState::IncomingBuddy && st != KadState::ConnectedBuddy)
            continue;
        const Address& known = client->servedUdpPort() != 0 ? client->servedUdpAddress()
                                                             : client->connectAddress();
        if (known != addr)
            continue;
        if (client->servedUdpPort() != udpPort)
            kad::logKad(QStringLiteral("Kad: served buddy %1 UDP port %2 -> %3")
                            .arg(argStr(ipstr(addr)), argStr(client->servedUdpPort()), argStr(udpPort)));
        client->setServedUdpSeen(addr, udpPort);
        client->setServedBlock(natt::KadBuddyNatPath::servedBlock(block.data(), static_cast<uint32>(block.size())));
        return client;
    }
    return nullptr;
}

bool ClientList::takeBuddyOffer(UpDownClient& offerer, uint16 kadPort)
{
    // We: on Kad, firewalled without proven UDP callback, no buddy, no claim in flight
    auto* kadInst = kad::Kademlia::instance();
    if (!kadInst || !kadInst->isRunning() || !kadInst->isFirewalled()
        || kad::UDPFirewallTester::isOpenAndVerified()
        || m_buddyStatus == BuddyStatus::Connected || buddyClaimPending())
        return false;

    // The offerer: open, idle in Kad terms, connected right now, not failed lately
    const Address addr = offerer.connectAddress();
    if (offerer.hasLowID() || !addr.isIPv4() || offerer.kadState() != KadState::None
        || !offerer.socket() || !offerer.socket()->isConnected()
        || isFailedBuddyCandidate(addr.toUint32()) || isBannedClient(addr))
        return false;

    offerer.setKadPort(kadPort);
    if (!offerer.sendBuddyClaim())
        return false;
    offerer.setKadState(KadState::ClaimingBuddy);
    if (m_buddyStatus == BuddyStatus::None)
        m_buddyStatus = BuddyStatus::Connecting;
    kad::logKad(QStringLiteral("Kad: claiming buddy offer of %1").arg(offerer.kadBuddyInfo()));
    return true;
}

uint8 ClientList::acceptBuddyClaim(UpDownClient& claimer, const uint8* buddyID)
{
    const Address addr = claimer.connectAddress();
    const BuddyRefusal why = buddyServeRefusal(addr, claimer.userPort());
    uint8 reason = 0;
    QString text = why.text;
    if (why.refused()) {
        // A silent last link has no slot for now
        reason = canServeAnotherBuddy() && silentBuddyCoolOffLeft(addr) == 0
                     ? BUDDYCLAIM_REFUSE_DUP : BUDDYCLAIM_REFUSE_BUSY;
    } else if (buddyOfferPort(claimer) == 0 || claimer.kadState() != KadState::None
               || claimer.kadVersion() == 0) {
        // The offer's gates again (they may have changed since), plus a free Kad state
        reason = BUDDYCLAIM_REFUSE_STATE;
        text = QStringLiteral("not eligible (%1)").arg(claimer.dbgGetKadState());
    } else if (std::ranges::any_of(m_items, [&](const UpDownClient* c) {
                   return c != &claimer && c->isServedBuddy() && md4equ(c->buddyID(), buddyID)
                          && (c->kadState() == KadState::IncomingBuddy
                              || c->kadState() == KadState::ConnectedBuddy);
               })) {
        reason = BUDDYCLAIM_REFUSE_DUP;
        text = QStringLiteral("buddy ID already served");
    }
    if (reason != 0) {
        kad::logKad(QStringLiteral("Kad: TCP buddy claim from %1 refused — %2")
                        .arg(ipstr(addr), text));
        return reason;
    }

    // The link is up and the hello is done: straight to ConnectedBuddy
    claimer.setServedBuddy(true);
    claimer.setBuddyID(buddyID);
    claimer.setKadState(KadState::ConnectedBuddy);
    kad::logKad(QStringLiteral("Kad: serving buddy %1 (TCP claim, %2/%3 served)")
                    .arg(claimer.kadBuddyInfo()).arg(servedBuddyCount())
                    .arg(thePrefs.servedBuddyLimit()));
    return 0;
}

void ClientList::endBuddyClaim(UpDownClient& offerer, bool accepted, const QString& why)
{
    if (accepted) {
        offerer.setKadState(KadState::ConnectedBuddy);
        offerer.setBuddyViaClaim(true);
        // Now, not on the next processKadList pass: the held sources dial right below
        setBuddy(&offerer, BuddyStatus::Connected);
    } else {
        kad::logKad(QStringLiteral("Kad: buddy claim at %1 failed — %2")
                        .arg(offerer.kadBuddyInfo(), why));
        noteFailedBuddyCandidate(offerer);
        offerer.setKadState(KadState::None);
        // processKadList puts m_buddyStatus back to None and re-arms the Kad search
    }
    releaseBuddyHeldSources();
}

bool ClientList::buddyClaimPending() const
{
    return std::ranges::any_of(m_items, [](const UpDownClient* c) {
        return c->kadState() == KadState::ClaimingBuddy;
    });
}

void ClientList::holdForBuddyClaim(UpDownClient& source)
{
    source.setHeldForBuddyClaim(true);
    m_haveHeldSources = true;
}

void ClientList::releaseBuddyHeldSources()
{
    if (!m_haveHeldSources)
        return;
    m_haveHeldSources = false;
    // A copy: askForDownload() dials and may swap files, which can touch the lists
    std::vector<UpDownClient*> held;
    std::ranges::copy_if(m_items, std::back_inserter(held), &UpDownClient::heldForBuddyClaim);
    int dialled = 0;
    for (auto* client : held) {
        if (!isValidClient(client) || !client->heldForBuddyClaim())
            continue;
        client->setHeldForBuddyClaim(false);
        if (client->reqFile() && client->downloadState() == DownloadState::None
            && client->askForDownload())
            ++dialled;
    }
    if (dialled > 0)
        kad::logKad(QStringLiteral("Kad: %1 held LowID source(s) dialled after buddy claim")
                        .arg(dialled));
}

std::vector<UpDownClient*> ClientList::servedBuddies() const
{
    std::vector<UpDownClient*> served;
    for (auto* client : m_items) {
        if (client->isServedBuddy() && client->kadState() == KadState::ConnectedBuddy)
            served.push_back(client);
    }
    std::ranges::stable_sort(served, {}, &UpDownClient::kadStateSince);
    return served;
}

int ClientList::servedBuddyCount() const
{
    return static_cast<int>(std::ranges::count_if(m_items, [](const UpDownClient* c) {
        return c->isServedBuddy() && c->kadState() == KadState::ConnectedBuddy;
    }));
}

int ClientList::pendingBuddyClaims() const
{
    return static_cast<int>(std::ranges::count_if(m_items, [](const UpDownClient* c) {
        return c->kadState() == KadState::IncomingBuddy;
    }));
}

uint64 ClientList::servedRelayBudget() const
{
    return uint64{kBuddyRelayBytesPerMin} * std::max<uint64>(1, thePrefs.servedBuddyLimit());
}

uint64 ClientList::servedRelayBytesUsed() const
{
    uint64 used = 0;
    for (const auto* client : m_items) {
        if (client->isServedBuddy() && client->kadState() == KadState::ConnectedBuddy)
            used += client->buddyRelayBytesUsed();
    }
    return used;
}

bool ClientList::servedRelayBelowHalf() const
{
    return servedRelayBytesUsed() < servedRelayBudget() / 2;
}

UpDownClient* ClientList::findServedBuddy(const uint8* buddyID) const
{
    if (!buddyID)
        return nullptr;
    for (auto* client : m_items) {
        if (client->isServedBuddy() && client->kadState() == KadState::ConnectedBuddy
            && client->socket() && client->socket()->isConnected()
            && md4equ(buddyID, client->buddyID()))
            return client;
    }
    return nullptr;
}

bool ClientList::canServeAnotherBuddy() const
{
    // Using a buddy ourselves means we are firewalled and no relay.
    if (m_buddyStatus == BuddyStatus::Connected)
        return false;
    // Pending claims don't count: MFC KademliaUDPListener.cpp:1693 checks Connected only.
    return servedBuddyCount() < static_cast<int>(thePrefs.servedBuddyLimit());
}

uint16 ClientList::buddyOfferPort(const UpDownClient& requester) const
{
    // Requester side: firewalled, on Kad, no buddy advertised in its hello, not ours already
    if (!requester.hasLowID() || requester.kadPort() == 0 || requester.isServedBuddy()
        || !requester.buddyAddress().isNull() || !requester.buddyIPv6().isNull())
        return 0;
    // Our side: the same gates process_KADEMLIA_FINDBUDDY_REQ applies
    auto* prefs = kad::Kademlia::getInstancePrefs();
    if (!prefs || prefs->firewalled() || kad::UDPFirewallTester::isFirewalledUDP(true)
        || !kad::UDPFirewallTester::isVerified() || !canServeAnotherBuddy()
        || silentBuddyCoolOffLeft(requester.connectAddress()) > 0)
        return 0;
    return UpDownClient::ownAdvertisedKadPort();
}

void ClientList::noteFailedBuddyCandidate(const UpDownClient& candidate)
{
    // Not a failure of the node when Kad itself stopped
    const auto* kadInst = kad::Kademlia::instance();
    const uint32 ip = candidate.connectAddress().toUint32();
    kad::logKad(QStringLiteral("Kad: buddy candidate %1 failed").arg(candidate.kadBuddyInfo()));
    if (ip == 0 || !kadInst || !kadInst->isRunning())
        return;
    m_failedBuddyCandidates[ip] = std::time(nullptr);
    kad::logKad(QStringLiteral("Kad: not asking %1 again for %2 min")
                    .arg(ipstr(candidate.connectAddress())).arg(kFailedBuddyBlockSecs / 60));
}

void ClientList::noteSilentServedBuddy(const UpDownClient& served)
{
    const Address addr = served.connectAddress();
    if (addr.isNull())
        return;
    const std::time_t now = std::time(nullptr);
    std::erase_if(m_silentServedBuddies, [now](const auto& e) {
        return now - e.second >= kSilentBuddyCoolOffSecs;
    });
    m_silentServedBuddies[addr] = now;
    kad::logKad(QStringLiteral("Kad: served buddy %1 silent on its link (no ping, nothing relayed), "
                               "not served for %2 min")
                    .arg(served.kadBuddyInfo()).arg(kSilentBuddyCoolOffSecs / 60));
}

std::time_t ClientList::silentBuddyCoolOffLeft(const Address& addr) const
{
    const auto it = m_silentServedBuddies.find(addr);
    if (it == m_silentServedBuddies.end())
        return 0;
    return std::max<std::time_t>(0, it->second + kSilentBuddyCoolOffSecs - std::time(nullptr));
}

bool ClientList::isFailedBuddyCandidate(uint32 ip) const
{
    const auto it = m_failedBuddyCandidates.find(ip);
    return it != m_failedBuddyCandidates.end()
           && std::time(nullptr) - it->second < kFailedBuddyBlockSecs;
}

void ClientList::requestBuddy(uint32 ip, uint16 tcpPort, uint16 udpPort,
                               const uint8* clientID, uint8 connectOptions)
{
    // Already have a connected buddy — skip.
    // Matches MFC ClientList.cpp:694-719.
    if (m_buddyStatus == BuddyStatus::Connected)
        return;

    // Not ourselves, and not a node we are running a firewall check with
    // (MFC ClientList.cpp:697-703). A banned address is no relay either.
    const Address addr = Address::fromHostOrder(ip);
    if (theApp.isOwnTcpPort(tcpPort) && addr == Address::fromNetworkOrder(theApp.publicIP()))
        return;
    if (isKadFirewallCheckIP(addr.toNetworkUint32()) || isBannedClient(addr))
        return;
    if (isFailedBuddyCandidate(ip)) {
        kad::logKad(QStringLiteral("Kad: buddy offer from %1 ignored — failed within the last hour")
                        .arg(ipstr(addr)));
        return;
    }
    // Not MFC (aMule): a dial our crypt settings or the node's would refuse is no buddy,
    // and would only mark the node failed for an hour. Kad 1 offers carry no options.
    if (UpDownClient::cryptOptionsIncompatible(connectOptions, /*hashMissing*/ false)) {
        kad::logKad(QStringLiteral("Kad: buddy offer from %1 ignored — obfuscation settings don't match")
                        .arg(ipstr(addr)));
        return;
    }

    // Find existing client by IP+port, or create a new one.
    //
    // The contact's IP goes in the ctor's userId slot (host order, so ed2kID stays false),
    // exactly as MFC does — `new CUpDownClient(NULL, contact->GetTCPPort(),
    // contact->GetIPAddress(), 0, 0, false)` (srchybrid/ClientList.cpp:706). Passing 0 left
    // m_userIDHybrid at 0, i.e. hasLowID() true; QueuedBuddy is not one of tryToConnect()'s
    // Low-ID bypasses, so the dial fell through to the callback branches, found no route and
    // returned false — an outgoing buddy could never be established at all, and
    // m_buddyStatus stuck at Connecting forever. A Kad contact always has a routable IP.
    auto* client = findByConnIP(qToBigEndian(ip), tcpPort);   // network order
    if (!client) {
        client = new UpDownClient(tcpPort, ip, 0, 0, nullptr);
        client->setConnectAddress(Address::fromHostOrder(ip));
        addClient(client);
    }

    // Already busy with this client in some other Kad exchange — don't disturb it.
    // MFC srchybrid/ClientList.cpp:709-710.
    if (client->kadState() != KadState::None)
        return;

    client->setKadPort(udpPort);
    client->setUserHash(clientID);
    client->setConnectOptions(connectOptions, true, false);

    // Not MFC: dial every offer at once. MFC queues them and dials one at a time
    // (ClientList.cpp:530-538), so a dead candidate held the next for up to 160 s, by when
    // the offering node may have let its claim go (aMule: 2 min). The first to connect
    // becomes our buddy; processKadList() lets the others go. A failed dial is noted in
    // UpDownClient::disconnected(), and processKadList() sets the status back to None
    // once no candidate is left.
    kad::logKad(QStringLiteral("Kad: dialling buddy candidate %1").arg(client->kadBuddyInfo()));
    client->setKadState(KadState::ConnectingBuddy);
    if (m_buddyStatus == BuddyStatus::None)
        m_buddyStatus = BuddyStatus::Connecting;
    client->tryToConnect(true, /*noCallbacks*/ true);
}

// ===========================================================================
// Kademlia UDP firewall check — MFC ClientList.cpp:767-784
// ===========================================================================

bool ClientList::doRequestFirewallCheckUDP(const kad::Contact& contact)
{
    // Skip if we already know this IP — the result would be biased
    if (findByIP(contact.address().toNetworkUint32()))
        return false;

    // Create a temporary client for the TCP connection. The contact's IP goes in the userId
    // slot so hasLowID() reports the truth; QueuedFwCheckUDP is separately allowed past
    // tryToConnect()'s Low-ID gate, but relying on that bypass to reach a plainly routable
    // peer is what hid the identical bug in requestBuddy().
    auto* client = new UpDownClient(contact.getTCPPort(),
                                    contact.address().toUint32(), 0, 0, nullptr);
    client->setConnectAddress(contact.address());
    client->setKadVersion(contact.getVersion());
    client->setKadPort(contact.getUDPPort());
    client->setKadState(KadState::QueuedFwCheckUDP);

    // Propagate crypto info from the Kad contact so the TCP connection can be encrypted.
    // NOTE: The client hash (ED2K user hash) is usually unavailable here because FW check
    // contacts come from KADEMLIA2_RES responses which only carry basic info (KadID, IP,
    // ports, version) — no tags, no FT_USER_COUNT hash.  The hash is only exchanged in
    // HELLO_REQ/RES packets, but FW check contacts are deliberately never HELLO'd (they
    // must remain un-contacted for the test to be valid).
    // MFC has the same limitation (ClientList.cpp:773-776) and never sets the hash
    // here at all.  We improve on MFC by using the hash when it happens to be available,
    // but in practice most UDP FW check TCP connections will be unencrypted.
    client->setConnectOptions(contact.connectOptions(), true, false);
    uint8 hashBytes[16];
    contact.clientHash().toByteArray(hashBytes);
    if (!isnulmd4(hashBytes))
        client->setUserHash(hashBytes);

    // processKadList() drives the QueuedFwCheckUDP dial from here, matching MFC
    // (srchybrid/ClientList.cpp:780-781, which only adds to the Kad list).
    addClient(client);
    return true;
}

void ClientList::addKadFirewallRequest(uint32 ipNet)
{
    const uint64 now = getTickCount();
    m_kadFirewallRequests.push_front({ipNet, now, false});
    // Drop entries older than the 180 s window (oldest live at the back).
    while (!m_kadFirewallRequests.empty()
           && now >= m_kadFirewallRequests.back().inserted + SEC2MS(180))
        m_kadFirewallRequests.pop_back();
}

bool ClientList::isKadFirewallCheckIP(uint32 ipNet) const
{
    const uint64 now = getTickCount();
    // Newest first: once we reach an expired entry, all older ones are expired too.
    for (const auto& request : m_kadFirewallRequests) {
        if (now >= request.inserted + SEC2MS(180))
            break;
        if (request.ipNet == ipNet)
            return true;
    }
    return false;
}

bool ClientList::takeKadFirewallAck(uint32 ipNet)
{
    const uint64 now = getTickCount();
    bool asked = false;
    for (auto& request : m_kadFirewallRequests) {
        if (now >= request.inserted + SEC2MS(180))
            break;
        if (request.ipNet != ipNet)
            continue;
        // One address is one witness, however often it was asked or answers.
        if (request.acked)
            return false;
        asked = true;
    }
    if (!asked)
        return false;
    for (auto& request : m_kadFirewallRequests) {
        if (request.ipNet == ipNet)
            request.acked = true;
    }
    return true;
}

void ClientList::resetKadFirewallAcks()
{
    for (auto& request : m_kadFirewallRequests)
        request.acked = false;
}

// ===========================================================================
// Iteration
// ===========================================================================

void ClientList::forEachClient(const std::function<void(UpDownClient*)>& callback) const
{
    for (auto* client : m_items)
        callback(client);
}

int ClientList::disconnectFilteredClients()
{
    const IPFilter* filter = theApp.ipFilter;
    if (!filter || filter->isEmpty())
        return 0;
    const uint32 level = thePrefs.ipFilterLevel();
    std::vector<UpDownClient*> cut;
    for (UpDownClient* client : m_items) {
        if (!client->socket())
            continue;
        const Address& addr = client->userAddress().isNull() ? client->connectAddress() : client->userAddress();
        if (!addr.isNull() && filter->isFiltered(addr, level))
            cut.push_back(client);
    }
    // disconnected() may delete the client: collected first
    for (UpDownClient* client : cut) {
        if (thePrefs.logFilteredIPs())
            logDebug([&]() -> QString { return QStringLiteral("Disconnected filtered client %1 - IP filter").arg(client->userName()); });
        client->disconnected(QStringLiteral("IPFilter"));
    }
    if (theApp.statistics)
        for (std::size_t i = 0; i < cut.size(); ++i)
            theApp.statistics->addFilteredClient();
    return static_cast<int>(cut.size());
}

void ClientList::processA4AFClients() const
{
    // A copy: a swap never deletes a client, but leave nothing to chance here
    for (UpDownClient* client : std::vector<UpDownClient*>(m_items)) {
        const DownloadState state = client->downloadState();
        if (state != DownloadState::Downloading && state != DownloadState::Connected
            && client->hasOtherFiles())
            client->swapToAnotherFile(QStringLiteral("Periodic A4AF check"),
                                      false, false, false, nullptr, true, false);
    }
}

// ===========================================================================
// Periodic cleanup — matches MFC CClientList::Process()
// ===========================================================================

void ClientList::process()
{
    cleanUpBannedList();
    cleanUpTrackedList();
    repeatChunks.prune();
    processConnectingClients();
    processKadList();

    // Remove clients that serve no purpose — matches MFC CClientList::Process()
    for (auto it = m_items.begin(); it != m_items.end(); ) {
        auto* client = *it;

        // Keep clients that are still useful
        if (client->socket()
            || client->downloadState() != DownloadState::None
            // A ban that ran out holds nothing — MFC ClientList.cpp:803.
            || (client->uploadState() != UploadState::None
                && !(client->uploadState() == UploadState::Banned && !client->isBanned()))
            || client->reqFile() != nullptr
            || client->kadState() != KadState::None
            || client == m_buddy
            || client->friendPtr() != nullptr
            || (client->chatState() != ChatState::None
                && client->chatState() != ChatState::UnableToConnect))
        {
            ++it;
            continue;
        }

        // Also keep if on upload waiting queue
        if (theApp.uploadQueue && theApp.uploadQueue->isOnUploadQueue(client)) {
            ++it;
            continue;
        }

        it = m_items.erase(it);
        emit clientRemoved(client);
        client->deleteLater();
    }
}

// ===========================================================================
// processKadList — MFC CClientList::Process, Kad half (srchybrid/ClientList.cpp:470-620)
// ===========================================================================

void ClientList::processKadList()
{
    auto* kadInst = kad::Kademlia::instance();
    const bool kadRunning = kadInst && kadInst->isRunning();

    // What this pass observed, so buddy loss is detected from the list itself rather than
    // from whichever call site happened to clear m_buddy last.
    BuddyStatus seen = BuddyStatus::None;

    // TCP firewalled, no proven direct UDP callback: we look for a buddy and cannot be one.
    const bool needsOwnBuddy = kadRunning && kadInst->isFirewalled()
                               && !kad::UDPFirewallTester::isOpenAndVerified();
    int servedSeen = 0;
    // One served buddy per IP; oldest first, so a second one from that IP is released.
    std::unordered_set<uint32> servedIPs;

    // A copy: the transitions below dial, disconnect and re-enter the queue, any of which
    // can add or remove clients. MFC iterates a dedicated m_KadList; here the Kad clients
    // are simply the ones carrying a state, which keeps a second list from drifting out of
    // sync with m_items.
    std::vector<UpDownClient*> snapshot;
    std::ranges::copy_if(m_items, std::back_inserter(snapshot),
                         [](const UpDownClient* c) { return c->kadState() != KadState::None; });
    // Oldest Kad state first, so a lowered limit drops the newest served buddies.
    std::ranges::stable_sort(snapshot, {}, &UpDownClient::kadStateSince);

    for (auto* client : snapshot) {
        if (!isValidClient(client))
            continue;
        if (client->kadState() == KadState::None)
            continue;

        // Kad stopped — drop every pending Kad interaction. MFC ClientList.cpp:481-485.
        if (!kadRunning) {
            client->setKadState(KadState::None);
            continue;
        }

        switch (client->kadState()) {
        case KadState::QueuedFwCheck:
        case KadState::QueuedFwCheckUDP:
            // Somebody asked us to verify their TCP port. Direct dial only — a callback
            // would prove nothing about the port under test.
            client->tryToConnect(true, /*noCallbacks*/ true);
            break;

        case KadState::ConnectingFwCheck:
        case KadState::ConnectedFwCheck:
        case KadState::FwCheckUDP:
        case KadState::ConnectingFwCheckUDP:
            // Waiting on a result. The ConnectedFwCheck acknowledgement is sent from
            // connectionEstablished() the moment the socket comes up, so unlike MFC there
            // is nothing to do for it here.
            break;

        case KadState::IncomingBuddy:
            // A firewalled peer wants us as its buddy; it becomes ConnectedBuddy when its
            // connection completes. A claim that never connects is let go, as is every
            // claim once we need a buddy ourselves.
            if (needsOwnBuddy || m_buddyStatus == BuddyStatus::Connected
                || std::time(nullptr) - client->kadStateSince() > kIncomingBuddyTimeoutSecs)
                client->setKadState(KadState::None);
            break;

        case KadState::ClaimingBuddy:
            // OP_BUDDYCLAIM sent over an open link; the answer arrives in processBuddyClaim()
            if (m_buddyStatus == BuddyStatus::Connected)
                client->setKadState(KadState::None);
            else if (std::time(nullptr) - client->kadStateSince() > kBuddyClaimTimeoutSecs)
                endBuddyClaim(*client, false, QStringLiteral("no answer"));
            else if (seen != BuddyStatus::Connected)
                seen = BuddyStatus::Connecting;
            break;

        case KadState::ConnectingBuddy:
            // requestBuddy() dials every offer at once (not MFC); once one connected the
            // rest are let go, and an open link then closes on the normal idle timeout.
            if (m_buddyStatus == BuddyStatus::Connected)
                client->setKadState(KadState::None);
            else if (seen != BuddyStatus::Connected)
                seen = BuddyStatus::Connecting;
            break;

        case KadState::ConnectedBuddy:
            if (client->isServedBuddy()) {
                // We relay for this one; m_buddy is not involved and the peer pings.
                // Dropped when we can no longer relay, when it opened its port (MFC
                // ClientList.cpp:618-622), or when the limit was lowered (newest first).
                const char* why = needsOwnBuddy               ? "we need a buddy ourselves"
                                  : !kadInst->isConnected()   ? "Kad not connected"
                                  : !client->hasLowID()       ? "it is no longer LowID"
                                  : !servedIPs.insert(client->connectAddress().toUint32()).second
                                                              ? "IP already served"
                                  : ++servedSeen > static_cast<int>(thePrefs.servedBuddyLimit())
                                                              ? "over the served-buddy limit"
                                                              : nullptr;
                if (why) {
                    kad::logKad(QStringLiteral("Kad: stop serving buddy %1 — %2")
                                    .arg(client->kadBuddyInfo(), QLatin1StringView(why)));
                    client->setKadState(KadState::None);
                }
                break;
            }
            // Not MFC: candidates are dialled at once, so a second one can connect too
            if (m_buddyStatus == BuddyStatus::Connected && m_buddy && m_buddy != client) {
                kad::logKad(QStringLiteral("Kad: buddy candidate %1 released — buddy already set")
                                .arg(client->kadBuddyInfo()));
                client->setKadState(KadState::None);
                break;
            }
            seen = BuddyStatus::Connected;
            if (m_buddyStatus != BuddyStatus::Connected)
                setBuddy(client, BuddyStatus::Connected);
            // The keep-alive. sendBuddyPingPong() is the schedule check its own comment says
            // "the caller ClientList::processKadList sends the actual OP_BUDDYPING" — this
            // is that caller, which until now did not exist, leaving an established buddy
            // link with nothing holding it open. MFC ClientList.cpp:564-569.
            if (m_buddy == client && theApp.isFirewalled() && client->sendBuddyPingPong()) {
                kad::logKad(QStringLiteral("Kad: BUDDYPING → %1").arg(ipstr(client->connectAddress())));
                auto packet = std::make_unique<Packet>(OP_BUDDYPING, 0);
                packet->prot = OP_EMULEPROT;
                client->sendPacket(std::move(packet));
                client->setLastBuddyPingPongTime();
                // Not MFC: UDP twin of the ping, from the Kad socket (natt-rendezvous.md)
                if (kadInst)
                    kadInst->sendBuddyRefresh(*client, false);
            }
            break;

        default:
            client->setKadState(KadState::None);
            break;
        }
    }

    // Never had a buddy, or just lost one. setBuddy() re-arms the Kad buddy search.
    if (seen == BuddyStatus::None && (m_buddyStatus != BuddyStatus::None || m_buddy))
        setBuddy(nullptr, BuddyStatus::None);

    reclaimLostBuddy(needsOwnBuddy);

    // A claim that ended some other way (Kad stopped, buddy found elsewhere) frees its holds
    if (m_haveHeldSources && !buddyClaimPending())
        releaseBuddyHeldSources();

    if (!m_buddy || !kadRunning)
        return;

    // MFC srchybrid/ClientList.cpp:594-623. Cleared up on the next pass.
    if (!kadInst->isConnected()) {
        // Kad lost its contacts: the buddy link is of no use either way.
        m_buddy->setKadState(KadState::None);
    } else if (!kadInst->isFirewalled() || kad::UDPFirewallTester::isOpenAndVerified()) {
        // We are reachable (TCP confirmed or UDP open and verified), so we need no buddy.
        // A HighID buddy is the open node we used while firewalled: drop it.
        if (!m_buddy->hasLowID() && m_buddy->kadState() == KadState::ConnectedBuddy) {
            kad::logKad(QStringLiteral("Kad: dropping buddy %1 — we are open (%2 verified)")
                            .arg(m_buddy->kadBuddyInfo(),
                                 kadInst->isFirewalled() ? QStringLiteral("UDP") : QStringLiteral("TCP")));
            m_buddy->setKadState(KadState::None);
        }
    }
}

// ===========================================================================
// Connecting client timeout — MFC CClientList (srchybrid/ClientList.cpp:865-901)
// ===========================================================================

void ClientList::addConnectingClient(UpDownClient* client)
{
    // Don't add duplicates
    for (const auto& cc : m_connectingClients) {
        if (cc.client == client)
            return;
    }
    m_connectingClients.push_back({client, getTickCount()});
}

void ClientList::removeConnectingClient(const UpDownClient* client)
{
    std::erase_if(m_connectingClients, [client](const ConnectingClient& cc) {
        return cc.client == client;
    });
}

void ClientList::processConnectingClients()
{
    // Time out clients that have been connecting for > 45 seconds.
    // Matches MFC ProcessConnectingClientsList() (srchybrid/ClientList.cpp:877-891).
    // Collected first: the Kad fallback re-adds to m_connectingClients.
    const uint64 curTick = getTickCount();
    std::vector<UpDownClient*> timedOut;
    std::erase_if(m_connectingClients, [&](const ConnectingClient& cc) {
        if (curTick < cc.insertedTick + 45000u)
            return false;
        timedOut.push_back(cc.client);
        return true;
    });
    for (auto* client : timedOut) {
        if (!isValidClient(client))
            continue;
        // Not MFC: no IPv6 callback came back (the target could not dial us): the next route.
        if (client->ipv6CallbackFailed(0))
            continue;
        // Not MFC: a server callback that never came back may be a LowID that moved
        // servers; its Kad buddy still reaches it.
        if (client->fallBackToKadCallback())
            continue;
        // Not MFC: an upload slot's direct UDP callback got no answer: server, Kad buddy.
        if (client->fallBackFromDirectCallback())
            continue;
        client->disconnected(QStringLiteral("Connection try timeout"));
    }
}

void ClientList::serverCallbackRefused(uint32 targetID, uint8 reason, const Server* server)
{
    // The 5-byte form names the target, so several requests may be pending at once.
    // It answers either request (ed2k-server#62, #63): the source's state says which.
    // The ID is the answering server's: the same LowID on another server is someone else.
    std::vector<UpDownClient*> refused;
    for (const auto& cc : m_connectingClients) {
        if (!isValidClient(cc.client) || cc.client->userIDHybrid() != targetID
            || !sourceOfServer(*cc.client, server))
            continue;
        const ConnectingState state = cc.client->connectingState();
        if (state == ConnectingState::ServerIPv6Callback || state == ConnectingState::ServerCallback)
            refused.push_back(cc.client);
    }
    // Collected first: the fallback re-adds to m_connectingClients.
    for (auto* client : refused) {
        if (client->ipv6CallbackFailed(reason))
            continue;
        // A classic callback: the Kad buddy, else the attempt ends now, not at the
        // 45-second timeout. Not MFC (it ignores OP_CALLBACK_FAIL).
        if (client->fallBackToKadCallback())
            continue;
        client->disconnected(QStringLiteral("Server callback refused, reason %1").arg(reason));
    }
}

void ClientList::serverCallbackFailed(const Server* server)
{
    // The empty OP_CALLBACK_FAIL carries no ID; only attributable with exactly one request
    // pending at the answering server. (The 5-byte form does: serverCallbackRefused.)
    // With more, each pending one falls back on its own timeout instead.
    UpDownClient* pending = nullptr;
    for (const auto& cc : m_connectingClients) {
        if (!isValidClient(cc.client)
            || cc.client->connectingState() != ConnectingState::ServerCallback
            || !sourceOfServer(*cc.client, server))
            continue;
        if (pending)
            return;
        pending = cc.client;
    }
    // No buddy route: left to the normal timeout, harmless if the guess was wrong
    if (pending)
        pending->fallBackToKadCallback();
}

// ===========================================================================
// Banned clients
// ===========================================================================

void ClientList::addBannedClient(const Address& addr, uint64 durationMs, bool uploadOnly)
{
    if (addr.isNull()) return;
    const uint64 now = getTickCount();
    const uint64 until = now + (durationMs ? durationMs : CLIENTBANTIME);
    const auto [it, inserted] = m_bannedList.try_emplace(addr.peerKey());   // IPv6: the whole /64
    BanEntry& entry = it->second;
    if (inserted || now >= entry.until)
        entry.uploadOnly = uploadOnly;   // new or expired: take the new kind
    else
        entry.uploadOnly = entry.uploadOnly && uploadOnly;   // full ban wins
    entry.until = std::max(entry.until, until);
}

bool ClientList::isBannedClient(const Address& addr) const
{
    if (addr.isNull()) return false;
    auto it = m_bannedList.find(addr.peerKey());
    if (it == m_bannedList.end() || it->second.uploadOnly)
        return false;
    return getTickCount() < it->second.until;
}

bool ClientList::isUploadBannedClient(const Address& addr) const
{
    if (addr.isNull()) return false;
    auto it = m_bannedList.find(addr.peerKey());
    if (it == m_bannedList.end())
        return false;
    return getTickCount() < it->second.until;
}

void ClientList::removeBannedClient(const Address& addr)
{
    m_bannedList.erase(addr.peerKey());
}

void ClientList::noteHandshakeFailure(const Address& addr)
{
    if (addr.isNull() || isBannedClient(addr))
        return;
    // A server probes our port when we log in; that must never cost it the callback path.
    if (theApp.serverList && theApp.serverList->isServerAddress(addr))
        return;

    const uint64 now = getTickCount();
    HandshakeFailures& entry = m_handshakeFailures[addr.peerKey()];
    if (entry.count == 0 || now - entry.windowStart >= HANDSHAKEFAIL_WINDOW) {
        entry.windowStart = now;
        entry.count = 0;
    }
    if (++entry.count < HANDSHAKEFAIL_BAN_COUNT)
        return;

    m_handshakeFailures.erase(addr.peerKey());
    addBannedClient(addr);
    if (thePrefs.logBannedClients()) {
        logLeecher(QStringLiteral("Banned %1: %2 connections dropped before a hello")
                       .arg(ipstr(addr)).arg(HANDSHAKEFAIL_BAN_COUNT));
    }
}

int ClientList::bannedCount() const
{
    return static_cast<int>(m_bannedList.size());
}

void ClientList::removeAllBannedClients()
{
    m_bannedList.clear();
}

// ===========================================================================
// Tracked clients — MFC CClientList::m_trackedClientsMap
// ===========================================================================

void ClientList::addTrackClient(const UpDownClient* client)
{
    if (!client)
        return;
    const Address& addr = client->userAddress();
    if (addr.isNull())
        return;

    auto& record = m_trackedClients[addr];
    // Refresh the whole record, not just the matching port: MFC keeps an address alive
    // as long as any client behind it is active.
    record.inserted = getTickCount();

    const uint16 port = client->userPort();
    for (auto& item : record.items) {
        if (item.port == port) {
            item.credits = client->credits();
            return;
        }
    }
    record.items.push_back({port, client->credits()});
}

int ClientList::clientsFromIP(const Address& addr) const
{
    if (addr.isNull())
        return 0;
    auto it = m_trackedClients.find(addr);
    return it == m_trackedClients.end() ? 0 : static_cast<int>(it->second.items.size());
}

bool ClientList::comparePriorUserhash(const Address& addr, uint16 port,
                                      const ClientCredits* credits) const
{
    auto it = m_trackedClients.find(addr);
    if (it == m_trackedClients.end())
        return true;   // never seen — nothing to contradict
    for (const auto& item : it->second.items) {
        if (item.port == port)
            return item.credits == credits;
    }
    return true;
}

void ClientList::trackBadRequest(const UpDownClient* client, int increaseCounter)
{
    if (!client)
        return;
    const Address& addr = client->userAddress();
    if (addr.isNull())
        return;

    auto& record = m_trackedClients[addr];
    record.inserted = getTickCount();

    // Saturate at 0 rather than wrapping: callers pass a negative delta to reset the
    // counter, and an unsigned underflow there would read back as a huge strike count.
    if (increaseCounter < 0) {
        const auto decrease = static_cast<uint32>(-increaseCounter);
        record.badRequests = (record.badRequests > decrease) ? record.badRequests - decrease : 0;
    } else {
        record.badRequests += static_cast<uint32>(increaseCounter);
    }
}

uint32 ClientList::badRequests(const UpDownClient* client) const
{
    if (!client)
        return 0;
    auto it = m_trackedClients.find(client->userAddress());
    return it == m_trackedClients.end() ? 0 : it->second.badRequests;
}

int ClientList::trackedCount() const
{
    return static_cast<int>(m_trackedClients.size());
}

void ClientList::removeAllTrackedClients()
{
    m_trackedClients.clear();
}

// ===========================================================================
// Direct UDP callback rate limit — MFC ClientList.cpp:904-921
// ===========================================================================

void ClientList::addTrackCallbackRequests(const Address& addr)
{
    const uint64 curTick = getTickCount();
    m_directCallbackRequests[addr.peerKey()] = curTick;

    std::erase_if(m_directCallbackRequests, [curTick](const auto& entry) {
        return curTick >= entry.second + SEC2MS(180);
    });
}

bool ClientList::allowCallbackRequest(const Address& addr) const
{
    const auto it = m_directCallbackRequests.find(addr.peerKey());
    if (it == m_directCallbackRequests.end())
        return true;
    return getTickCount() >= it->second + SEC2MS(180);
}

bool ClientList::allowRelayRequest(const Address& relay, const uint8* buddyID, RelayRequest kind,
                                   uint32 reaskSize)
{
    return m_relayBudget.tryCharge(relay, buddyID, kind, reaskSize, getTickCount());
}

// ===========================================================================
// Private helpers
// ===========================================================================

void ClientList::cleanUpBannedList()
{
    const auto now = getTickCount();
    if (now - m_lastBanCleanUp < CLIENTBANTIME)
        return;

    m_lastBanCleanUp = now;
    std::erase_if(m_bannedList, [now](const auto& pair) {
        return now >= pair.second.until;
    });

    const uint64 now64 = getTickCount();
    std::erase_if(m_handshakeFailures, [now64](const auto& pair) {
        return now64 - pair.second.windowStart >= HANDSHAKEFAIL_WINDOW;
    });

    const std::time_t nowSecs = std::time(nullptr);
    std::erase_if(m_failedBuddyCandidates, [nowSecs](const auto& pair) {
        return nowSecs - pair.second >= kFailedBuddyBlockSecs;
    });
}

void ClientList::cleanUpTrackedList()
{
    const auto now = getTickCount();
    if (now - m_lastTrackedCleanUp < TRACKED_CLEANUP_TIME)
        return;

    m_lastTrackedCleanUp = now;
    std::erase_if(m_trackedClients, [now](const auto& pair) {
        return now >= pair.second.inserted + KEEPTRACK_TIME;
    });
}

// ===========================================================================
// buddyServeRefusal (private)
// ===========================================================================

BuddyRefusal ClientList::buddyServeRefusal(const Address& addr, uint16 tcpPort) const
{
    using enum kad::IncomingRefusal;
    if (!canServeAnotherBuddy()) {
        if (m_buddyStatus == BuddyStatus::Connected)
            return {OwnBuddy, 0, QStringLiteral("we use a buddy ourselves")};
        const auto limit = static_cast<int32_t>(thePrefs.servedBuddyLimit());
        return {SlotsFull, limit, QStringLiteral("all %1 slots taken").arg(limit)};
    }

    // Not ourselves, and not a node we are running a firewall check with
    // (MFC ClientList.cpp:724-730).
    if (theApp.isOwnTcpPort(tcpPort) && addr == Address::fromNetworkOrder(theApp.publicIP()))
        return {Ourselves, 0, QStringLiteral("ourselves")};
    if (isKadFirewallCheckIP(addr.toNetworkUint32()))
        return {FirewallCheck, 0, QStringLiteral("firewall check running with it")};

    if (const std::time_t left = silentBuddyCoolOffLeft(addr); left > 0) {
        const auto minutes = static_cast<int32_t>((left + 59) / 60);
        return {SilentCoolOff, minutes,
                QStringLiteral("its last link was silent, %1 min cool-off left").arg(minutes)};
    }

    // One served buddy per IP, pending or connected. The TCP link proves the IP, so this
    // bounds what one host takes from us; a subnet rule would refuse carrier NAT neighbours.
    for (const auto* other : m_items) {
        if (other->isServedBuddy() && other->connectAddress() == addr
            && (other->kadState() == KadState::IncomingBuddy
                || other->kadState() == KadState::ConnectedBuddy))
            return {IpServed, 0, QStringLiteral("IP already served")};
    }
    return {};
}

void ClientList::reclaimLostBuddy(bool needsOwnBuddy)
{
    if (!m_lostClaimBuddy)
        return;
    // One try, on the pass after the loss
    const BuddyEndpoint target = *std::exchange(m_lostClaimBuddy, std::nullopt);
    if (!needsOwnBuddy || m_buddyStatus == BuddyStatus::Connected || buddyClaimPending()
        || !kad::Kademlia::maySearchBuddy() || !target.addr.isIPv4() || target.kadPort == 0)
        return;
    if (isFailedBuddyCandidate(target.addr.toUint32()) || isBannedClient(target.addr))
        return;

    auto* client = findByConnIP(target.addr.toNetworkUint32(), target.tcpPort);
    if (!client) {
        client = new UpDownClient(target.tcpPort, target.addr.toUint32(), 0, 0, nullptr);
        client->setConnectAddress(target.addr);
        client->setUserHash(target.userHash.data());
        addClient(client);
    }
    if (client->kadState() != KadState::None)
        return;

    // Still connected (lost by Kad state, not by the link): claim at once
    if (client->socket() && client->socket()->isConnected() && client->checkHandshakeFinished()) {
        kad::logKad(QStringLiteral("Kad: claiming lost buddy %1 again on its open link")
                        .arg(client->kadBuddyInfo()));
        takeBuddyOffer(*client, target.kadPort);
        return;
    }
    kad::logKad(QStringLiteral("Kad: dialling lost buddy %1 to claim it again")
                    .arg(client->kadBuddyInfo()));
    client->setReclaimBuddyPort(target.kadPort);
    client->tryToConnect(true, /*noCallbacks*/ true);
}

} // namespace eMule
