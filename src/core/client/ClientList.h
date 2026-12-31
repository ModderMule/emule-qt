#pragma once

/// @file ClientList.h
/// @brief Client list manager — tracks all connected/known peers.
///
/// Ported from MFC CClientList (srchybrid/ClientList.h).
/// Phase 1 covers add/remove/find and banned IP tracking.

#include "client/BuddyRelayBudget.h"
#include "client/DeadSourceList.h"
#include "client/FruitlessSessionLedger.h"
#include "client/RepeatChunkGuard.h"
#include "kademlia/KadCallbackCrypt.h"
#include "net/Address.h"
#include "utils/EntityList.h"
#include "utils/Types.h"

#include <QObject>

#include <array>
#include <cstdint>
#include <ctime>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace eMule::kad {
class Contact;
enum class IncomingRefusal : uint8;
}

namespace eMule {

class Server;

class ClientCredits;
class ClientReqSocket;
class UpDownClient;

/// Why we refuse to serve a buddy. Not refused while code is None (0).
struct BuddyRefusal {
    kad::IncomingRefusal code{};
    int32_t arg = 0;   ///< slots or minutes, per code
    QString text;      ///< for the log
    [[nodiscard]] bool refused() const { return code != kad::IncomingRefusal{}; }
};

/// Buddy connection state for Kademlia firewall traversal.
enum class BuddyStatus : uint8_t {
    None,        ///< No buddy
    Connecting,  ///< Buddy request in progress
    Connected    ///< Buddy is active
};

/// How our buddy was found. A claimed one is not near ~KadID, so no Kad search finds it again.
enum class BuddyOrigin : uint8_t {
    None,
    KadOffer,   ///< FINDBUDDY_RES: Kad search or a remembered buddy
    Claim       ///< ExtSX offer claimed over TCP (OP_BUDDYCLAIM)
};

class ClientList : public EntityList<UpDownClient> {
    Q_OBJECT

public:
    explicit ClientList(QObject* parent = nullptr);
    ~ClientList() override;

    // Non-copyable (QObject)
    ClientList(const ClientList&) = delete;
    ClientList& operator=(const ClientList&) = delete;

    // -- Incoming connection handling ----------------------------------------

    /// Handle a new incoming TCP connection from ListenSocket.
    /// Creates an UpDownClient and wires packet signals.
    void handleIncomingConnection(ClientReqSocket* socket);

    /// Find the client an inbound socket really belongs to, once its OP_HELLO has been
    /// parsed onto the throwaway @p newClient that handleIncomingConnection() created.
    /// Returns that already-known client, or nullptr when the peer is genuinely new (or
    /// when the merge is refused because the identity looks spoofed).
    ///
    /// When a survivor is found and @p sender is non-null, @p sender is re-homed onto the
    /// survivor and detached from @p newClient — this is what lets a LowID source that
    /// answers our OP_CALLBACKREQUEST resume its download instead of stranding a second,
    /// empty client object.
    ///
    /// Divergence from MFC CClientList::AttachToAlreadyKnown (srchybrid/ClientList.cpp:189):
    /// this never deletes @p newClient and never removes it from the list. MFC deletes it
    /// inline, which is not possible here because the only caller runs inside newClient's
    /// own signal handler. The caller owns the teardown; the split also keeps the matching
    /// logic unit-testable without any sockets.
    [[nodiscard]] UpDownClient* attachToAlreadyKnown(UpDownClient* newClient,
                                                     ClientReqSocket* sender);

    // -- Client management --------------------------------------------------

    void addClient(UpDownClient* client, bool skipDupTest = false);
    void removeClient(UpDownClient* client, const QString& reason = {});
    [[nodiscard]] bool isValidClient(const UpDownClient* client) const;
    [[nodiscard]] int clientCount() const;
    /// RAM of every known client object (estimate).
    [[nodiscard]] std::size_t memoryBytes() const;
    void deleteAll();

    // -- Find operations (linear scan, matching MFC) ------------------------

    [[nodiscard]] UpDownClient* findByIP(uint32 ip) const;
    [[nodiscard]] UpDownClient* findByIP(uint32 ip, uint16 port) const;
    /// Find by user address + TCP port, for either family. Prefer this over the uint32
    /// findByIP(): that one projects through toNetworkUint32(), which is 0 for every
    /// IPv6 address, so an IPv6 peer both fails to match itself and falsely matches any
    /// client that has no user address yet. A null @p addr never matches.
    [[nodiscard]] UpDownClient* findByAddress(const Address& addr, uint16 port) const;
    [[nodiscard]] UpDownClient* findByConnIP(uint32 ip, uint16 port) const;
    /// Find by connect address alone, for either family. This is the identity the ban
    /// list is keyed on (UpDownClient::ban() stores m_connectAddress, isBanned() reads it),
    /// so corruption attribution uses it too and the three cannot disagree. A null
    /// @p addr never matches.
    [[nodiscard]] UpDownClient* findByConnAddress(const Address& addr) const;
    [[nodiscard]] UpDownClient* findByUserHash(const uint8* hash,
                                                uint32 ip = 0, uint16 port = 0) const;
    /// Find by UpDownClient::rowId(): the only name of a client that has no user hash yet.
    [[nodiscard]] UpDownClient* findByRowId(uint64 rowId) const;
    /// Find by UDP endpoint. Address-typed on purpose: the previous uint32 form was
    /// byte-order ambiguous (it compared network order while every caller passed the
    /// host-order value out of an Endpoint, so it never matched) and could not
    /// represent an IPv6 peer at all. Do not reintroduce a uint32 overload.
    [[nodiscard]] UpDownClient* findByEndpoint_UDP(const Address& addr, uint16 udpPort) const;
    /// A LowID names a peer only together with the server that issued it: with
    /// @p serverPort set, a server on the same IP but another port does not match.
    [[nodiscard]] UpDownClient* findByServerID(uint32 serverIP, uint32 ed2kUserID,
                                               uint16 serverPort = 0) const;
    [[nodiscard]] UpDownClient* findByUserID_KadPort(uint32 clientID, uint16 kadPort) const;
    [[nodiscard]] UpDownClient* findByIP_KadPort(uint32 ip, uint16 kadPort) const;

    // -- Buddy management (Kademlia) ----------------------------------------

    /// Drive every client with a non-None KadState: buddy and firewall-check transitions,
    /// the buddy keep-alive, and buddy loss. MFC CClientList::ProcessKadList's half of
    /// CClientList::Process (srchybrid/ClientList.cpp:470-620).
    ///
    /// Called from process(); public so the transitions are directly assertable.
    void processKadList();

    [[nodiscard]] UpDownClient* getBuddy() const { return m_buddy; }
    [[nodiscard]] BuddyStatus buddyStatus() const { return m_buddyStatus; }
    /// Origin of the connected buddy, None without one.
    [[nodiscard]] BuddyOrigin buddyOrigin() const { return m_buddyOrigin; }
    void setBuddy(UpDownClient* buddy, BuddyStatus status);

    // Served buddies: the firewalled nodes we relay for while we are open. Not MFC, which
    // serves one and keeps it in m_pBuddy; getBuddy() here is only the buddy we use.
    // See docs/protocol/kad-buddy-search.md.

    /// Connected served buddies, oldest first.
    [[nodiscard]] std::vector<UpDownClient*> servedBuddies() const;
    [[nodiscard]] int servedBuddyCount() const;
    /// Most pending claims kept; a further one releases the oldest.
    static constexpr int kMaxPendingBuddyClaims = 64;
    /// Nodes we answered with FINDBUDDY_RES that have not connected yet.
    [[nodiscard]] int pendingBuddyClaims() const;
    /// Combined relay budget: kBuddyRelayBytesPerMin for each served-buddy slot
    /// (Preferences::servedBuddyLimit()), whether filled or not.
    [[nodiscard]] uint64 servedRelayBudget() const;
    /// Bytes relayed to all served buddies in their current minutes.
    [[nodiscard]] uint64 servedRelayBytesUsed() const;
    /// Under half of servedRelayBudget() used: a sender may pass kCallbacksPerSenderPerMin.
    [[nodiscard]] bool servedRelayBelowHalf() const;
    /// The connected served buddy with this BuddyID, or nullptr.
    [[nodiscard]] UpDownClient* findServedBuddy(const uint8* buddyID) const;
    /// Connected below Preferences::servedBuddyLimit(). Pending claims take no slot.
    [[nodiscard]] bool canServeAnotherBuddy() const;
    /// Our Kad UDP port if we would accept a KADEMLIA_FINDBUDDY_REQ from @p requester right
    /// now (LowID, runs Kad, has no buddy; we are open, verified and have a slot), else 0.
    /// Sent as CT_MOD_BUDDY_OFFER in ExtSX answers.
    [[nodiscard]] uint16 buddyOfferPort(const UpDownClient& requester) const;

    /// A Kad node asked us to test its TCP port. Returns the client queued for the
    /// dial, or nullptr when the request is refused (ourselves, or a client that is
    /// already in a Kad state or connected). @p ip host order. MFC RequestTCP.
    UpDownClient* requestTCP(uint32 ip, uint16 tcpPort, uint16 udpPort,
                             const uint8* userHash, uint8 connectOptions);

    // Buddy claim over an open TCP link (OP_BUDDYCLAIM), answering an ExtSX buddy offer.
    // See docs/protocol/extxs-buddy-route.md.

    /// The claim gets no answer within this long: the offerer counts as failed.
    static constexpr std::time_t kBuddyClaimTimeoutSecs = 30;
    /// We (firewalled, no buddy) got CT_MOD_BUDDY_OFFER from @p offerer over its open link.
    /// Sends OP_BUDDYCLAIM and returns true when a claim started.
    bool takeBuddyOffer(UpDownClient& offerer, uint16 kadPort);
    /// A connected LowID claims us as its buddy. 0 = accepted (now a served ConnectedBuddy),
    /// else a BUDDYCLAIM_REFUSE_* reason.
    [[nodiscard]] uint8 acceptBuddyClaim(UpDownClient& claimer, const uint8* buddyID);
    /// Our claim at @p offerer ended: accepted makes it our buddy. Either way the held sources
    /// are dialled at once. The caller leaves the Kad state alone on failure only if it
    /// clears it itself (disconnect).
    void endBuddyClaim(UpDownClient& offerer, bool accepted, const QString& why);
    /// One of our claims is waiting for its answer.
    [[nodiscard]] bool buddyClaimPending() const;
    /// Mark a LowID source to wait for the pending claim (UpDownClient::heldForBuddyClaim).
    void holdForBuddyClaim(UpDownClient& source);
    /// Clear every hold and ask each released source for its download right away.
    void releaseBuddyHeldSources();

    /// Called when a remote node wants to become our buddy.
    /// Accepted when the result is not refused().
    /// Matches MFC CClientList::IncomingBuddy (srchybrid/ClientList.cpp:721).
    BuddyRefusal incomingBuddy(uint32 ip, uint16 tcpPort, uint16 udpPort,
                       const uint8* clientID, const uint8* buddyID);

    /// Not MFC: a repeat FINDBUDDY_REQ with a valid receiver key from a node we serve
    /// (same IP, same user hash) refreshes its UDP endpoint (UpDownClient::servedUdpPort).
    /// The served client, or nullptr when the request is not a refresh.
    /// @p block: the extension bytes after the request, kept for the hints to requesters.
    UpDownClient* refreshServedBuddy(uint32 ip, uint16 udpPort, const uint8* clientID,
                                     std::span<const uint8> block = {});

    /// Initiate a buddy request to a remote node found via Kad.
    /// Matches MFC CClientList::RequestBuddy (srchybrid/ClientList.cpp:694).
    void requestBuddy(uint32 ip, uint16 tcpPort, uint16 udpPort,
                      const uint8* clientID, uint8 connectOptions);

    /// Not MFC: a buddy candidate we could not connect to is not dialled or asked again
    /// for this long. A buddy that connected and later went silent does not count.
    static constexpr std::time_t kFailedBuddyBlockSecs = 60 * 60;
    /// True while @p ip (host order) failed as buddy candidate within kFailedBuddyBlockSecs.
    [[nodiscard]] bool isFailedBuddyCandidate(uint32 ip) const;
    /// A candidate's dial or handshake failed: skip its IP for kFailedBuddyBlockSecs.
    /// Not counted while Kad is stopped.
    void noteFailedBuddyCandidate(const UpDownClient& candidate);

    /// Not MFC: a served buddy that held its link this long with no ping and nothing relayed
    /// (UpDownClient::servedBuddyLinkWasSilent) is not served again for kSilentBuddyCoolOffSecs.
    static constexpr std::time_t kSilentBuddyMinLinkSecs = 15 * 60;
    static constexpr std::time_t kSilentBuddyCoolOffSecs = 30 * 60;
    /// The served buddy's link ended silent: refuse its IP for kSilentBuddyCoolOffSecs.
    void noteSilentServedBuddy(const UpDownClient& served);
    /// Seconds of cool-off left for @p addr, 0 = none.
    [[nodiscard]] std::time_t silentBuddyCoolOffLeft(const Address& addr) const;

    /// Create a temporary client to request a UDP firewall check via TCP.
    /// Matches MFC CClientList::DoRequestFirewallCheckUDP (srchybrid/ClientList.cpp:767).
    bool doRequestFirewallCheckUDP(const kad::Contact& contact);

    /// Record an IP we asked to firewall-check us, so EncryptedStreamSocket accepts its
    /// unencrypted callback under require-encryption (and so a firewall-check ACK is only
    /// counted from a requested IP). `ipNet` is network order; entries expire after 180 s.
    /// Matches MFC CClientList::AddKadFirewallRequest (srchybrid/ClientList.cpp:844).
    void addKadFirewallRequest(uint32 ipNet);
    /// True if `ipNet` (network order) is a still-live Kad firewall-check request.
    /// Matches MFC CClientList::IsKadFirewallCheckIP (srchybrid/ClientList.cpp:852).
    [[nodiscard]] bool isKadFirewallCheckIP(uint32 ipNet) const;
    /// A firewall-check ACK from `ipNet` counts: it was asked and has not acked yet.
    [[nodiscard]] bool takeKadFirewallAck(uint32 ipNet);
    /// A new recheck counts from zero: nodes that vouched in the last one may again.
    void resetKadFirewallAcks();

    // -- Connecting client timeout (MFC CClientList::ProcessConnectingClientsList) --

    /// Track a client that just started a connection attempt.
    /// 45-second timeout ensures sources in WaitCallback/Connecting states
    /// don't stay stuck forever. Matches MFC srchybrid/ClientList.cpp:865-901.
    void addConnectingClient(UpDownClient* client);
    void removeConnectingClient(const UpDownClient* client);
    void processConnectingClients();
    /// Server answered an empty OP_CALLBACK_FAIL: Kad fallback for the pending server callback.
    /// @p server is the server that answered: only callbacks asked of it are its to fail
    /// (null: any, for a caller with a single server).
    void serverCallbackFailed(const Server* server = nullptr);
    /// Server refused our OP_IPV6_CALLBACK_REQUEST or OP_CALLBACKREQUEST for @p targetID
    /// (5-byte OP_CALLBACK_FAIL, IPV6CB_REFUSED_* @p reason): that source goes on to its
    /// next route at once. LowIDs are per server, so @p targetID only names a source of
    /// @p server (null: any).
    void serverCallbackRefused(uint32 targetID, uint8 reason, const Server* server = nullptr);

    // -- Banned clients -----------------------------------------------------

    /// Iterate over all known clients.
    void forEachClient(const std::function<void(UpDownClient*)>& callback) const;

    /// Offer every idle source with other files its best one (MFC ProcessA4AFClients).
    void processA4AFClients() const;
    /// Cuts connected clients the IP filter blocks now (a list reloaded or edited, #177):
    /// accept and connect check the filter, an open connection was never asked again.
    /// The number cut.
    int disconnectFilteredClients();

    /// Periodic cleanup — removes idle clients that serve no purpose.
    /// Called every ~1s from CoreSession::onTimer().
    /// Matches MFC CClientList::Process() (srchybrid/ClientList.cpp).
    void process();

    /// Ban for durationMs, 0 = CLIENTBANTIME. Never shortens a longer ban already running.
    /// uploadOnly: refused uploads only, still a download source (anti-leecher bans).
    /// A full ban on the same address wins over an upload-only one.
    void addBannedClient(const Address& addr, uint64 durationMs = 0, bool uploadOnly = false);
    /// Full ban: no connections, no source. Upload-only bans don't count.
    [[nodiscard]] bool isBannedClient(const Address& addr) const;
    /// Any ban, upload-only included: no upload queue, no upload slot.
    [[nodiscard]] bool isUploadBannedClient(const Address& addr) const;
    void removeBannedClient(const Address& addr);

    /// An inbound connection from @p addr ended before it said hello. Enough of them
    /// inside HANDSHAKEFAIL_WINDOW ban the address.
    void noteHandshakeFailure(const Address& addr);

    [[nodiscard]] int bannedCount() const;
    void removeAllBannedClients();

    // -- Tracked clients ----------------------------------------------------
    // MFC CClientList::m_trackedClientsMap. Keeps a few attributes of clients that
    // have already consumed or abused an upload slot for KEEPTRACK_TIME, so the limits
    // below survive the UpDownClient object being destroyed — a leecher must not be
    // able to reset its record just by reconnecting.

    /// Record this client's (address, TCP port, credits) and refresh the address's TTL.
    /// Re-recording the same port updates it in place rather than growing the list.
    void addTrackClient(const UpDownClient* client);

    /// Number of DISTINCT TCP ports seen from this address inside the TTL window.
    /// Note this is not "clients currently queued" — a peer that reconnects from a
    /// fresh source port counts again.
    [[nodiscard]] int clientsFromIP(const Address& addr) const;

    /// False when a prior client at this address:port carried different credits, i.e.
    /// the user hash behind the endpoint changed. True when unknown or unchanged.
    [[nodiscard]] bool comparePriorUserhash(const Address& addr, uint16 port,
                                            const ClientCredits* credits) const;

    /// Per-address strike counter behind the two-strikes ban (see
    /// UpDownClient::registerBadRequest). Negative deltas are used to reset it.
    void trackBadRequest(const UpDownClient* client, int increaseCounter);
    [[nodiscard]] uint32 badRequests(const UpDownClient* client) const;

    [[nodiscard]] int trackedCount() const;
    void removeAllTrackedClients();

    // -- Direct UDP callback rate limit -------------------------------------
    // MFC CClientList::listDirectCallbackRequests (srchybrid/ClientList.cpp:904-921). A
    // direct callback makes us open an outgoing TCP connection on a peer's say-so, so one
    // address gets at most one every 3 minutes.

    /// Record that we accepted a direct callback request from this address, and drop
    /// entries older than the window.
    void addTrackCallbackRequests(const Address& addr);

    /// Whether a direct callback request from this address may be answered right now.
    [[nodiscard]] bool allowCallbackRequest(const Address& addr) const;

    // -- Buddy relay requests we send ---------------------------------------
    /// Whether a request to `relay` for the node with `buddyID` may be sent now; counts
    /// it if so. `reaskSize`: the OP_REASKCALLBACKUDP size, for a reask only. Mirrors the
    /// relay's limits, which drop without an answer. Not MFC.
    [[nodiscard]] bool allowRelayRequest(const Address& relay, const uint8* buddyID,
                                         RelayRequest kind, uint32 reaskSize = 0);

    // -- Kad callback crypt fields (kademlia/KadCallbackCrypt.h) ------------
    /// Target: requesters whose 0xAD or OP_CALLBACK came without the other yet.
    [[nodiscard]] kad::callbackcrypt::Pending& kadCallbackPending() { return m_kadCallbackPending; }
    /// Requester: targets we sent a 0xAD, whose OP_FILENOTFOUND keeps the source.
    [[nodiscard]] kad::callbackcrypt::SentReasks& kadCallbackSent() { return m_kadCallbackSent; }

    // -- Public member (matches MFC pattern) --------------------------------

    DeadSourceList globalDeadSourceList;
    FruitlessSessionLedger fruitlessSessions;
    RepeatChunkGuard repeatChunks;

signals:
    void clientAdded(UpDownClient* client);
    void clientRemoved(UpDownClient* client);

private:
    /// Shared gates for a node claiming us as buddy: slot free, not ourselves, not under a
    /// firewall check, IP not served yet. Not refused() when it passes.
    [[nodiscard]] BuddyRefusal buddyServeRefusal(const Address& addr, uint16 tcpPort) const;
    /// Our claimed buddy was lost while we still need one: dial it and claim it again, once.
    /// A Kad search cannot find it (not near ~KadID); the search runs alongside.
    void reclaimLostBuddy(bool needsOwnBuddy);
    void cleanUpBannedList();
    void cleanUpTrackedList();

    // EntityList hooks — emit the list's signals on add/remove.
    void onEntityAdded(UpDownClient* client) override { emit clientAdded(client); }
    void onEntityRemoved(UpDownClient* client) override { emit clientRemoved(client); }

    struct ConnectingClient {
        UpDownClient* client;
        uint64 insertedTick;
    };

    /// One record per tracked address. `items` grows per distinct TCP port; `inserted`
    /// is refreshed for the whole record on any touch, so an address stays alive as
    /// long as *any* client behind it is active.
    struct TrackedClient {
        struct PortAndCredits {
            uint16 port = 0;
            const ClientCredits* credits = nullptr;
        };
        std::vector<PortAndCredits> items;
        uint64 inserted = 0;
        uint32 badRequests = 0;
    };

    std::vector<ConnectingClient> m_connectingClients;
    /// Address -> tick of the most recent accepted direct callback request.
    /// A map rather than MFC's list: it only ever asks about the newest entry per address,
    /// and the pruning walk stays proportional to the number of distinct addresses.
    std::unordered_map<Address, uint64> m_directCallbackRequests;
    BuddyRelayBudget m_relayBudget;
    kad::callbackcrypt::Pending m_kadCallbackPending;
    kad::callbackcrypt::SentReasks m_kadCallbackSent;

    struct BanEntry {
        uint64 until = 0;        ///< tick the ban ends
        bool uploadOnly = false; ///< refuse uploads only, keep as download source
    };
    std::unordered_map<Address, BanEntry> m_bannedList;
    std::unordered_map<Address, TrackedClient> m_trackedClients;
    struct HandshakeFailures {
        uint64 windowStart = 0;
        uint32 count = 0;
    };
    std::unordered_map<Address, HandshakeFailures> m_handshakeFailures;
    uint64 m_lastBanCleanUp = 0;
    uint64 m_lastTrackedCleanUp = 0;
    // Kad firewall-check requests (MFC listFirewallCheckRequests): newest at front,
    // Purged in addKadFirewallRequest; the query never removes.
    struct KadFirewallRequest {
        uint32 ipNet = 0;
        uint64 inserted = 0;
        bool acked = false;
    };
    std::deque<KadFirewallRequest> m_kadFirewallRequests;
    UpDownClient* m_buddy = nullptr;
    BuddyStatus m_buddyStatus = BuddyStatus::None;
    BuddyOrigin m_buddyOrigin = BuddyOrigin::None;
    // For the Kad log: m_buddy may be gone by the time it is reported lost.
    QString m_buddyInfo;
    std::time_t m_buddySince = 0;
    // Endpoint of the connected buddy, kept for a re-claim (m_buddy may be gone by then)
    struct BuddyEndpoint {
        Address addr;
        uint16 tcpPort = 0;
        uint16 kadPort = 0;
        std::array<uint8, 16> userHash{};
    };
    BuddyEndpoint m_buddyEndpoint;
    std::optional<BuddyEndpoint> m_lostClaimBuddy;   // waiting for reclaimLostBuddy()
    // served IP -> when its silent link ended
    std::map<Address, std::time_t> m_silentServedBuddies;
    // host-order IP -> when its failed dial was noted
    std::unordered_map<uint32, std::time_t> m_failedBuddyCandidates;
    // Some source waits for a buddy claim (UpDownClient::heldForBuddyClaim)
    bool m_haveHeldSources = false;
};

} // namespace eMule
