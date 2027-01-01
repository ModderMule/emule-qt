#pragma once

/// @file Kademlia.h
/// @brief Main Kademlia DHT engine (ported from kademlia/kademlia/Kademlia.h).
///
/// Non-static QObject-based class owned by the application. Uses QTimer for
/// periodic processing instead of being called from an external timer.

#include "httpcache/HttpCacheOffer.h"
#include "kademlia/KadBuddyStore.h"
#include "kademlia/KadFastKad.h"
#include "kademlia/KadNetworkWatch.h"
#include "kademlia/KadSafeKad.h"
#include "kademlia/KadTypes.h"
#include "kademlia/KadUDPKey.h"
#include "kademlia/KadUInt128.h"
#include "utils/Types.h"

#include <QObject>
#include <QString>
#include <QTimer>

#include <chrono>
#include <cstdint>
#include <ctime>
#include <functional>
#include <list>
#include <set>
#include <vector>

namespace eMule {
class ClientList;
class IPFilter;
class UpDownClient;
} // namespace eMule

class tst_Kademlia;

namespace eMule::kad {

class Indexed;
class KadClientSearcher;
class KadPrefs;
class KademliaUDPListener;
class RoutingZone;

/// Outcome of a firewall re-check request, so callers can tell the user why
/// nothing happened instead of silently doing nothing.
enum class RecheckFirewallResult {
    Started,        ///< A new firewall check was started.
    NotRunning,     ///< Kad is not running.
    LanMode,        ///< LAN mode with skipFirewalledChecksInLanMode — checks are disabled.
    AlreadyRunning, ///< A NodeFwCheckUDP lookup is still in flight.
};

/// Main Kademlia DHT engine.
class Kademlia : public QObject {
    Q_OBJECT

public:
    explicit Kademlia(QObject* parent = nullptr);
    ~Kademlia() override;

    Kademlia(const Kademlia&) = delete;
    Kademlia& operator=(const Kademlia&) = delete;

    void start();
    void start(KadPrefs* prefs);
    void stop();

    [[nodiscard]] KadPrefs* getPrefs() const { return m_prefs; }
    [[nodiscard]] RoutingZone* getRoutingZone() const { return m_routingZone; }
    [[nodiscard]] KademliaUDPListener* getUDPListener() const { return m_udpListener; }
    [[nodiscard]] Indexed* getIndexed() const { return m_indexed; }

    [[nodiscard]] bool isRunning() const { return m_running; }
    [[nodiscard]] bool isConnected() const;
    /// True when Kad is connected AND has received enough responses for searches to be useful.
    [[nodiscard]] bool isKadReady() const;
    [[nodiscard]] bool isFirewalled() const;
    /// Not MFC: served node keepalive. Repeats our FINDBUDDY_REQ to @p buddy so it sees
    /// our current outside UDP port (NAT-T endpoint hint) and the mapping stays open.
    /// @p onDemand: for a relayed OP_RENDEZVOUS, else the OP_BUDDYPING one. Either way
    /// never within kBuddyRefreshGapMs of the last FINDBUDDY_REQ to that IP: the buddy's
    /// flood check allows one per 30 s and charges dropped ones too (emule-qt#281).
    void sendBuddyRefresh(const UpDownClient& buddy, bool onDemand);
    static constexpr uint64 kBuddyRefreshGapMs = 45'000;
    /// Firewalled and the TCP check finished: not just the default while rechecking.
    [[nodiscard]] bool isFirewalledVerified() const;
    /// Proven firewalled, no direct UDP callback and no buddy: nobody reaches us through Kad.
    /// False until the first check ends; a recheck does not reset it.
    [[nodiscard]] bool isBuddyMissing() const;
    /// Starts a firewall re-check. At most one NodeFwCheckUDP lookup may run at
    /// a time: while one is in flight only the TCP part runs (AlreadyRunning).
    /// A TCP recheck younger than kFwRecheckHold keeps its counts.
    [[nodiscard]] RecheckFirewallResult recheckFirewalled();

    [[nodiscard]] uint32 getKademliaUsers(bool newMethod = false) const;
    [[nodiscard]] uint32 getKademliaFiles() const;
    [[nodiscard]] uint32 getTotalStoreKey() const;
    [[nodiscard]] uint32 getTotalStoreSrc() const;
    [[nodiscard]] uint32 getTotalStoreNotes() const;
    [[nodiscard]] uint32 getTotalFile() const;
    [[nodiscard]] bool getPublish() const;
    [[nodiscard]] uint32 getIPAddress() const;
    /// getIPAddress() once confirmed this session, else 0: what may key client UDP (#314)
    [[nodiscard]] uint32 getConfirmedIPAddress() const;

    void bootstrap(uint32 ip, uint16 port);
    void bootstrap(const QString& host, uint16 port);
    void processPacket(const uint8* data, uint32 len, uint32 ip, uint16 port,
                       bool validReceiverKey, const KadUDPKey& senderKey,
                       bool receiverKeySent = false);

    void addEvent(RoutingZone* zone);
    void removeEvent(RoutingZone* zone);

    void storeClosestDistance(const UInt128& distance);

    /// Own network down detection, not MFC (KadNetworkWatch). @p ip host order.
    void notePacketReceived(uint32 ip);
    void noteRequestSent(uint32 ip);
    /// Kad's external IP changed: every contact rechecked soon.
    void onAddressChanged();
    [[nodiscard]] bool isNetworkOffline() const { return m_netWatch.isOffline(); }
    /// Kad got a counted packet this run (NetworkWatch::hasEvidence()).
    [[nodiscard]] bool hasNetworkEvidence() const { return m_netWatch.hasEvidence(); }

    [[nodiscard]] bool isRunningInLANMode() const;
    [[nodiscard]] static bool shouldSkipFirewallChecks();
    /// Whether a buddy is worth looking for. Under "require obfuscation" a relayed
    /// OP_CALLBACK can't be answered (no user hash → no RC4 key), only a NAT-T rendezvous
    /// can, so search then only with NAT-T on and a data path for it (QUIC or IPv6
    /// handoff). MFC skips under "require"; aMule #2729.
    [[nodiscard]] static bool maySearchBuddy();

    /// Walk target of a buddy search: ~kadId for the first one (MFC), a random
    /// ID once @p searchesWithoutBuddy searches went by without a buddy.
    [[nodiscard]] static UInt128 buddySearchTarget(const UInt128& kadId,
                                                   uint32 searchesWithoutBuddy);

    bool findNodeIDByIP(KadClientSearcher& requester, uint32 ip, uint16 tcpPort, uint16 udpPort);
    bool findIPByNodeID(KadClientSearcher& requester, const uint8* nodeID);
    void cancelClientSearch(const KadClientSearcher& requester);

    static void setIPFilter(eMule::IPFilter* filter);
    static eMule::IPFilter* getIPFilter() { return s_ipFilter; }

    static void setClientList(eMule::ClientList* list) { s_clientList = list; }
    static eMule::ClientList* getClientList() { return s_clientList; }

    /// Callback type for Kad keyword search results.
    /// Parameters: searchID, fileHash (16 bytes), name, size, type, sources,
    ///   completeSources, and the imported media/format metadata tags
    ///   (FT_MEDIA_*, TAG_FILEFORMAT, …) attached to the result, and the
    ///   answering node's address (host order).
    using KadKeywordResultCallback = std::function<void(uint32 searchID,
        const uint8* fileHash, const QString& name, uint64 size,
        const QString& type, uint32 sources, uint32 completeSources,
        const TagList& metaTags, uint32 fromIP)>;
    /// One source found through a Kad file lookup.
    ///
    /// A struct rather than the positional parameter list this used to be: at thirteen
    /// arguments of near-identical type the call site was unreadable and a
    /// transposition would have compiled silently. The 16-byte arrays are owned by the
    /// caller and valid only for the duration of the callback.
    struct KadSourceResult {
        uint32 searchID = 0;
        const uint8* fileHash = nullptr;      ///< 16 bytes — the search target
        uint32 ip = 0;
        uint16 tcpPort = 0;
        uint16 udpPort = 0;
        uint32 buddyIP = 0;                   ///< FT_SERVERIP — **network** order,
                                              ///< unlike ip above (see KadSearch.h)
        uint16 buddyPort = 0;
        uint8 buddyCrypt = 0;
        uint8 sourceType = 0;                 ///< 1, 3, 4, 5, 6 or 7
        const uint8* buddyHash = nullptr;     ///< 16 bytes
        const uint8* clientHash = nullptr;    ///< 16 bytes — the ED2K user hash
        const uint8* sourceIPv6 = nullptr;    ///< 16 bytes, or nullptr
        const uint8* buddyIPv6 = nullptr;     ///< 16 bytes, or nullptr
        uint8 natt = 0;                       ///< TAG_NATT bits (KADNATT_*), 0 if absent
        uint8 pointerVersion = 0;             ///< `bpv` on 3/5/7 (ipv6-spec §5.6.1), 0 if absent

        /// HTTP Cache chunks this source advertised for the file, empty for every
        /// client that does not publish them. Carried here because one result is both
        /// a source and a chunk carrier — the descriptors ride the source record.
        std::vector<eMule::HttpCacheOffer> httpCacheChunks;
    };

    /// Callback type for Kad source results (file sources found via DHT).
    using KadSourceResultCallback = std::function<void(const KadSourceResult& result)>;
    /// Callback type for Kad notes results.
    using KadNotesResultCallback = std::function<void(uint32 searchID,
        const uint8* fileHash, const uint8* publisherId, const QString& name,
        uint8 rating, const QString& comment)>;

    static void setKadKeywordResultCallback(KadKeywordResultCallback cb) { s_keywordResultCb = std::move(cb); }
    static void setKadSourceResultCallback(KadSourceResultCallback cb) { s_sourceResultCb = std::move(cb); }
    static void setKadNotesResultCallback(KadNotesResultCallback cb) { s_notesResultCb = std::move(cb); }
    static const KadKeywordResultCallback& kadKeywordResultCallback() { return s_keywordResultCb; }
    static const KadSourceResultCallback& kadSourceResultCallback() { return s_sourceResultCb; }
    static const KadNotesResultCallback& kadNotesResultCallback() { return s_notesResultCb; }

    static ContactList s_bootstrapList;

    static Kademlia* instance() { return s_instance; }
    static KadPrefs* getInstancePrefs() { return s_instance ? s_instance->m_prefs : nullptr; }
    static RoutingZone* getInstanceRoutingZone() { return s_instance ? s_instance->m_routingZone : nullptr; }
    static KademliaUDPListener* getInstanceUDPListener() { return s_instance ? s_instance->m_udpListener : nullptr; }
    static Indexed* getInstanceIndexed() { return s_instance ? s_instance->m_indexed : nullptr; }
    static SafeKad* getInstanceSafeKad() { return s_instance ? &s_instance->m_safeKad : nullptr; }
    static FastKad* getInstanceFastKad() { return s_instance ? &s_instance->m_fastKad : nullptr; }
    /// Remembered buddy nodes; nullptr while Kad is not running.
    static BuddyStore* buddyStore() { return s_instance && s_instance->m_running ? &s_instance->m_buddyStore : nullptr; }

signals:
    void started();
    void stopped();
    void connected();
    /// No contact for KADEMLIADISCONNECTDELAY. Kad keeps running and reconnects by itself.
    void disconnected();
    void firewallStatusChanged(bool firewalled);
    /// TCP went from firewalled to open: fresh acks. firewallStatusChanged() also fires on
    /// a UDP change and then repeats an old TCP verdict.
    void tcpPortOpened();
    void statsUpdated(uint32 users, uint32 files);
    void searchesChanged();
    /// Own network down / back (KadNetworkWatch). false also on stop() while offline.
    void networkOfflineChanged(bool offline);

private:
    friend class ::tst_Kademlia;   // firewall check without the process clock

    void process();
    void countSessionStats();
    uint32 calculateKadUsersNew() const;
    /// Send FINDBUDDY_REQ straight to remembered nodes due for an ask. Not MFC.
    /// @p ignoreReask: ask all, as on connect after a firewalled session.
    void askRememberedBuddies(time_t now, bool ignoreReask = false);
    /// Record this session's firewall verdict once a check gave a final answer.
    void updateSessionVerdict();
    /// Emit firewallStatusChanged when the TCP/UDP firewall or the buddy state changed.
    void notifyFirewallStateChange();
    /// Went offline: undo contact aging since the silence began.
    void enterOffline(time_t now);
    /// Recheck every contact and refresh every zone within kCatchUpSpread.
    void startCatchUp(time_t now, const QString& why);
    /// HELLO_REQ to a few random contacts so their HELLO_RES carry FIREWALLED_REQs. Not MFC.
    void probeFirewall(time_t now);
    /// @p keepOpen: a TCP verdict already open keeps its counts.
    RecheckFirewallResult runFirewallCheck(bool keepOpen);
    /// Run the firewall recheck within kFwRecheckAfterWake (sleep, network back, IP change).
    void scheduleFirewallRecheck(time_t now);

    KadPrefs* m_prefs = nullptr;
    RoutingZone* m_routingZone = nullptr;
    KademliaUDPListener* m_udpListener = nullptr;
    Indexed* m_indexed = nullptr;
    QTimer* m_processTimer = nullptr;

    std::set<RoutingZone*> m_zoneEvents;
    time_t m_nextSearchJumpStart = 0;
    time_t m_nextSelfLookup = 0;
    time_t m_nextFirewallCheck = 0;
    time_t m_tcpRecheckStart = 0;   ///< last TCP recheck reset (setRecheckIP)
    bool m_firstFwCheck = true;     ///< the check after connect has not run yet
    time_t m_nextFwProbe = 0;
    uint32 m_fwProbeRounds = 0;     ///< probe rounds left for the running TCP recheck
    time_t m_nextFindBuddy = 0;
    uint32 m_buddySearchesWithoutBuddy = 0;
    BuddyStore m_buddyStore;
    QString m_buddyStorePath;   ///< empty: memory only
    BuddyStore::SessionVerdict m_sessionVerdict = BuddyStore::SessionVerdict::Unknown;
    bool m_askBuddiesOnConnect = false;   ///< last session firewalled: ask on connect
    time_t m_statusUpdate = 0;
    time_t m_bigTimer = 0;
    time_t m_consolidate = 0;
    time_t m_externPortLookup = 0;
    time_t m_bootstrap = 0;
    time_t m_lanModeCheck = 0;
    NetworkWatch m_netWatch;
    time_t m_lastProcess = 0;    ///< 0 = no tick yet; a late tick shows sleep
    time_t m_catchUpUntil = 0;   ///< small timers run at kCatchUpSmallTimer until then
    std::chrono::steady_clock::time_point m_statsTick{};  ///< last connected tick, {} = not connected
    bool m_running = false;
    bool m_lanMode = false;
    bool m_bootstrapping = false;
    bool m_wasConnected = false;
    static constexpr uint8 kFirewallStateUnknown = 0xFF;
    uint8 m_lastFirewallState = kFirewallStateUnknown;   ///< bits: tcpFW, udpFW, udpVerified, tcpVerified, buddyMissing
    bool m_ownsPrefs = false;
    std::list<uint32> m_statsEstUsersProbes;

    SafeKad m_safeKad;
    FastKad m_fastKad;

    static Kademlia* s_instance;
    static eMule::IPFilter* s_ipFilter;
    static eMule::ClientList* s_clientList;
    static KadKeywordResultCallback s_keywordResultCb;
    static KadSourceResultCallback s_sourceResultCb;
    static KadNotesResultCallback s_notesResultCb;
};

} // namespace eMule::kad
