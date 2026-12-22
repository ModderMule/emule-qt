#pragma once

/// @file KadUDPListener.h
/// @brief Kademlia UDP packet handler (ported from kademlia/net/KademliaUDPListener.h).
///
/// Handles all Kad UDP protocol messages. Uses a packetToSend signal for
/// decoupling from the actual UDP socket implementation.

#include "kademlia/KadIncomingLog.h"
#include "kademlia/KadOutboundGuard.h"
#include "kademlia/KadPacketTracking.h"
#include "kademlia/KadSearchDefs.h"
#include "kademlia/KadTypes.h"
#include "kademlia/KadUDPKey.h"
#include "kademlia/KadUInt128.h"
#include "utils/SafeFile.h"
#include "utils/Types.h"

#include <QByteArray>
#include <QObject>
#include <QString>

#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <unordered_map>

namespace eMule {
class HostResolver;
class Packet;
class UpDownClient;
}

namespace eMule::kad {

class Contact;
class KadClientSearcher;

/// Handles all Kademlia UDP protocol messages.
class KademliaUDPListener : public QObject, public PacketTracking {
    Q_OBJECT

public:
    explicit KademliaUDPListener(QObject* parent = nullptr);
    ~KademliaUDPListener() override;

    void bootstrap(const QString& host, uint16 udpPort);
    void bootstrap(uint32 ip, uint16 udpPort, uint8 kadVersion = 0,
                   const UInt128* cryptTargetID = nullptr);
    void firewalledCheck(uint32 ip, uint16 udpPort, const KadUDPKey& senderKey, uint8 kadVersion);
    void sendMyDetails(uint8 opcode, uint32 ip, uint16 udpPort, uint8 kadVersion,
                       const KadUDPKey& targetKey, const UInt128* cryptTargetID, bool requestAck);
    void sendPublishSourcePacket(Contact* contact, const UInt128& targetID,
                                 const UInt128& contactID, const TagList& tags);
    void sendNullPacket(uint8 opcode, uint32 ip, uint16 udpPort,
                        const KadUDPKey& targetKey, const UInt128* cryptTargetID);
    /// KADEMLIA_FINDBUDDY_REQ: BuddyID (~our Kad ID), our client hash, our TCP port,
    /// our connect options (not MFC, trailing byte as eMuleAI).
    /// Out-tracked, so the node's FINDBUDDY_RES is accepted. MFC Search.cpp:810-837.
    /// @p block: extension bytes, only for the refresh to our own buddy.
    void sendFindBuddyReq(uint32 ip, uint16 udpPort, const KadUDPKey& targetKey,
                          const UInt128* cryptTargetID, const QByteArray& block = {});
    /// getTickCount() of the last FINDBUDDY_REQ sent to @p ip, 0 = none lately. The
    /// buddy's flood check charges each one, a refresh included (emule-qt#281).
    [[nodiscard]] uint64 lastFindBuddyReqTick(uint32 ip) const;
    /// Sender key of the node's FINDBUDDY_RES: our receiver key for it when it is not
    /// in the routing table. Empty when none.
    [[nodiscard]] KadUDPKey buddyOfferKey(uint32 ip, uint16 udpPort) const;
    /// receiverKeySent: the peer echoed a non-zero receiver key, valid or not.
    void processPacket(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                       bool validReceiverKey, const KadUDPKey& senderKey,
                       bool receiverKeySent = false);
    void sendPacket(const uint8* data, uint32 len, uint32 destIP, uint16 destPort,
                    const KadUDPKey& targetKey, const UInt128* cryptTargetID);
    void sendPacket(const uint8* data, uint32 len, uint8 opcode, uint32 destIP,
                    uint16 destPort, const KadUDPKey& targetKey, const UInt128* cryptTargetID);
    void sendPacket(SafeMemFile& data, uint8 opcode, uint32 destIP, uint16 destPort,
                    const KadUDPKey& targetKey, const UInt128* cryptTargetID);

    /// Whether @p count requests of @p opcode to @p ip fit that IP's MFC flood budget now.
    /// Over it the receiver drops them; a 3-minute deficit bans our IP there for 2 h.
    [[nodiscard]] bool outboundAllowed(uint32 ip, uint8 opcode, OutboundGuard::Priority prio,
                                       uint32 count = 1) const;

    /// The wire packet for a packetToSend() payload ([opcode][payload]): zlib-packed
    /// when the payload exceeds 200 bytes and shrinks (MFC SendPacket).
    [[nodiscard]] static std::unique_ptr<Packet> buildWirePacket(const QByteArray& data);

    bool findNodeIDByIP(KadClientSearcher* requester, uint32 ip, uint16 tcpPort, uint16 udpPort);
    void expireClientSearch(const KadClientSearcher* expireImmediately = nullptr);

    /// Total number of HELLO_REQ packets sent since startup (monotonically increasing).
    [[nodiscard]] uint32_t totalHellosSent() const { return m_hellosSent.load(std::memory_order_relaxed); }

    /// Total number of HELLO_RES packets received since startup (monotonically increasing).
    [[nodiscard]] uint32_t totalHellosReceived() const { return m_hellosReceived.load(std::memory_order_relaxed); }

    /// Recent requests other nodes sent us (Kad window "Incoming Searches").
    [[nodiscard]] const IncomingLog& incomingLog() const { return m_incoming; }

    /// Decode a serialized search expression tree (the payload produced by
    /// SearchExpr::toBytes). Public because Search rebuilds its own expression
    /// from the blob it sent, to re-verify incoming results — MFC does the same
    /// (Search.cpp:1171-1175).
    [[nodiscard]] static std::unique_ptr<SearchTerm> createSearchExpressionTree(SafeMemFile& io, int level);

signals:
    void packetToSend(QByteArray data, uint32 destIP, uint16 destPort,
                      KadUDPKey targetKey, UInt128 cryptTargetID);

private:
    HostResolver* m_hostResolver = nullptr;   // created on first bootstrap-by-hostname

    // Packet handlers
    bool addContact_KADEMLIA2(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                              uint8* outVersion, const KadUDPKey& udpKey, bool& ipVerified,
                              bool update, bool fromHelloReq, bool* outRequestsACK,
                              UInt128* outContactID);
    void sendLegacyChallenge(uint32 ip, uint16 udpPort, const UInt128& contactID);
    /// True if ip:udpPort is our own Kad endpoint, as far as we know our address.
    [[nodiscard]] bool isOwnKadAddress(uint32 ip, uint16 udpPort) const;
    /// HELLO_REQ to an unverified contact; its HELLO_RES (or legacy challenge) verifies it.
    void sendVerifyHello(const UInt128& contactID, uint32 ip, uint16 udpPort, uint8 version);
    /// Logs whether the current request echoed our key for its IP (audit 9c).
    /// For requests that trust the source IP; see kad-publish-udp-key.md.
    void logReceiverKey(const char* request) const;

    void process_KADEMLIA2_BOOTSTRAP_REQ(uint32 ip, uint16 udpPort, const KadUDPKey& senderKey);
    void process_KADEMLIA2_BOOTSTRAP_RES(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                          const KadUDPKey& senderKey, bool validReceiverKey);
    void process_KADEMLIA2_HELLO_REQ(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                      const KadUDPKey& senderKey, bool validReceiverKey);
    void process_KADEMLIA2_HELLO_RES(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                      const KadUDPKey& senderKey, bool validReceiverKey);
    void process_KADEMLIA2_HELLO_RES_ACK(const uint8* data, uint32 len, uint32 ip, uint16 udpPort, bool validReceiverKey);
    void process_KADEMLIA2_REQ(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                const KadUDPKey& senderKey);
    void process_KADEMLIA2_RES(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                const KadUDPKey& senderKey);
    void process_KADEMLIA2_SEARCH_KEY_REQ(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                           const KadUDPKey& senderKey);
    void process_KADEMLIA2_SEARCH_SOURCE_REQ(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                              const KadUDPKey& senderKey);
    void process_KADEMLIA2_SEARCH_RES(const uint8* data, uint32 len, const KadUDPKey& senderKey,
                                       uint32 ip, uint16 udpPort);
    void process_KADEMLIA2_PUBLISH_KEY_REQ(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                            const KadUDPKey& senderKey);
    void process_KADEMLIA2_PUBLISH_SOURCE_REQ(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                               const KadUDPKey& senderKey);
    void process_KADEMLIA2_PUBLISH_RES(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                        const KadUDPKey& senderKey);
    void process_KADEMLIA2_SEARCH_NOTES_REQ(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                             const KadUDPKey& senderKey);
    void process_KADEMLIA2_PUBLISH_NOTES_REQ(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                              const KadUDPKey& senderKey);
    static void propagateLanCryptoInfo(eMule::UpDownClient* client, const Contact* contact);
    void process_KADEMLIA_FIREWALLED_REQ(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                          const KadUDPKey& senderKey);
    void process_KADEMLIA_FIREWALLED2_REQ(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                           const KadUDPKey& senderKey);
    void process_KADEMLIA_FIREWALLED_RES(const uint8* data, uint32 len, uint32 ip,
                                          const KadUDPKey& senderKey);
    void process_KADEMLIA_FIREWALLED_ACK_RES(uint32 len, uint32 ip);
    void process_KADEMLIA_FINDBUDDY_REQ(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                         const KadUDPKey& senderKey);
    void process_KADEMLIA_FINDBUDDY_RES(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                         const KadUDPKey& senderKey);
    void process_KADEMLIA_CALLBACK_REQ(const uint8* data, uint32 len, uint32 ip,
                                        const KadUDPKey& senderKey);
    void process_KADEMLIA2_PING(uint32 ip, uint16 udpPort, const KadUDPKey& senderKey);
    void process_KADEMLIA2_PONG(const uint8* data, uint32 len, uint32 ip, uint16 udpPort,
                                 const KadUDPKey& senderKey);
    void process_KADEMLIA2_FIREWALLUDP(const uint8* data, uint32 len, uint32 ip,
                                        const KadUDPKey& senderKey);

    struct FetchNodeIDRequest {
        uint32 ip = 0;
        uint32 tcpPort = 0;
        uint32 expire = 0;
        KadClientSearcher* requester = nullptr;
    };
    std::list<FetchNodeIDRequest> m_fetchNodeIDRequests;
    // Receiver key state of the packet in processPacket(), for logReceiverKey()
    bool m_rxKeyValid = false;
    bool m_rxKeySent = false;
    bool m_rxEncrypted = false;
    std::atomic<uint32_t> m_hellosSent{0};      ///< HELLO_REQ packets sent (monotonically increasing).
    std::atomic<uint32_t> m_hellosReceived{0};  ///< HELLO_RES packets received (monotonically increasing).
    IncomingLog m_incoming;
    OutboundGuard m_outGuard;              ///< every request we send, per destination IP
    uint64 m_lastOutGuardCleanup = 0;      ///< getTickCount() ms
    std::unordered_map<uint32, uint64> m_findBuddyReqSent;     ///< IP → getTickCount()
    std::unordered_map<uint64, KadUDPKey> m_buddyOfferKeys;    ///< (IP << 16 | port) → key

    void chargeOutbound(uint32 destIP, uint8 opcode);
};

} // namespace eMule::kad
