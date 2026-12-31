#pragma once

/// @file ServerList.h
/// @brief ED2K server collection — modern C++23 replacement for MFC CServerList.
///
/// QObject-derived with Qt signals for decoupled notifications.
/// Replaces CTypedPtrList<CPtrList, CServer*> with std::vector<std::unique_ptr<Server>>.

#include "DeadServers.h"
#include "Server.h"
#include "UnlistedServers.h"
#include "utils/Types.h"

#include <QObject>
#include <QString>

#include <memory>
#include <vector>

namespace eMule {

/// Who put a server forward. Only the user's own add revives a known entry.
enum class ServerOrigin {
    Announced,   ///< OP_SERVERLIST, server.met merge, text import, a peer's hello
    Manual       ///< typed or pasted by the user
};

struct ServerListStats {
    uint32 total = 0;
    uint32 failed = 0;
    uint32 users = 0;
    uint32 files = 0;
    uint32 lowIDUsers = 0;
    uint32 totalUsers = 0;      ///< all servers, failed ones included
    uint32 totalFiles = 0;
    float occupation = 0.0f;    ///< % of the user limit, servers with a known limit only
    uint32 deleted = 0;         ///< servers removed this session
};

class ServerList : public QObject {
    Q_OBJECT

public:
    explicit ServerList(QObject* parent = nullptr);
    ~ServerList() override = default;

    // -- Persistence ------------------------------------------------------

    /// Start-up load from the config dir: server.met, then staticservers.dat.
    /// MFC: CServerList::Init(). Returns true when server.met loaded.
    bool init(const QString& configDir);

    /// Load servers from a server.met binary file. Returns true on success.
    bool loadServerMet(const QString& filePath);

    /// Save servers to a server.met binary file. Returns true on success.
    bool saveServerMet(const QString& filePath);
    /// The same without waiting for the disk (BackgroundFileWriter), for the periodic save.
    bool saveServerMetLater(const QString& filePath);

    /// Load/merge additional servers from a server.met file.
    bool addServerMetToList(const QString& filePath, bool merge);

    /// Load static servers from a text file (host:port,priority,name format).
    bool loadStaticServers(const QString& filePath);

    /// Save static servers to a text file.
    bool saveStaticServers(const QString& filePath) const;

    /// Import servers from a text file (ip:port lines or ed2k links).
    int addServersFromTextFile(const QString& filePath);

    // -- Add/Remove -------------------------------------------------------

    /// Add a server. Returns raw pointer if added, nullptr on duplicate/bad IP.
    /// Takes ownership of the server. A duplicate is revived (failed count cleared,
    /// re-enabled) only for a Manual origin: being listed by someone is no sign of life.
    /// An announced server removed as dead is refused while blocked; a Manual add lifts the block.
    Server* addServer(std::unique_ptr<Server> server,
                      ServerOrigin origin = ServerOrigin::Announced);

    /// Parse an OP_SERVERLIST (0x32) payload — uint8 count, [ip4 port2]*count —
    /// and add each as a Low-priority server (dedup/IP-validity via addServer).
    /// Port of the OP_SERVERLIST case in CServerSocket::ProcessPacket.
    void addServersFromPacket(const uint8* data, uint32 size);

    /// Remove a server by pointer. Returns true if removed.
    bool removeServer(const Server* server);

    /// Remove all servers.
    void removeAllServers();

    /// With removeDeadServers on, remove every disabled non-static server and block its
    /// addresses for deadServerBlockDays (#161). Returns count removed.
    int removeDeadServers();

    /// Removed-as-dead servers, refused when announced again.
    [[nodiscard]] DeadServers& deadServers() { return m_deadServers; }

    /// Does an unanswered stat ping count against the server? Only with fresh proof
    /// that our own line is up: a server connection or a recent Kad packet.
    [[nodiscard]] static bool statPingCounts(bool ed2kConnected, time_t lastKadContact, time_t now);

    /// Remove every resolved server the IP filter now blocks (after a filter load).
    /// No-op unless filterServerByIP is on. Returns count removed.
    /// Port of CServerListCtrl::RemoveAllFilteredServers().
    int removeFilteredServers();

    /// Remove every other entry sharing `except`'s address string and port —
    /// used after a dynIP server resolves so stale duplicates don't accumulate.
    /// Port of CServerList::RemoveDuplicatesByAddress().
    void removeDuplicatesByAddress(const Server* except);

    /// Remove every other entry sharing `except`'s IP and port. No-op for a null IP.
    /// Port of CServerList::RemoveDuplicatesByIP().
    void removeDuplicatesByIP(const Server* except);

    /// A dynIP name resolved: store @p ip on the list entry for @p dn:@p port and drop
    /// its IP twins. Returns the entry, or nullptr if it's not in the list.
    Server* applyResolvedIP(const QString& dn, uint16 port, const Address& ip);

    /// Give @p entry its missing other-family address and absorb the twin row that
    /// holds it (same port). Refused when the twin's ident hash differs or the twin
    /// pairs @p addr with another address. Returns @p entry.
    Server* attachAddress(Server* entry, const Address& addr);

    /// Emit serverUpdated(server) so views refresh after an in-place mutation.
    void notifyServerUpdated(Server* server) { emit serverUpdated(server); }

    // -- Lookups ----------------------------------------------------------

    [[nodiscard]] Server* findByIPTcp(uint32 ip, uint16 port) const;
    /// Same lookup for an address of either family. findByIPTcp() delegates here;
    /// an IPv6 server can only be found this way (its uint32 form is 0).
    [[nodiscard]] Server* findByIPTcp(const Address& addr, uint16 port) const;
    /// Is @p addr an address of any listed server, whatever the port?
    [[nodiscard]] bool isServerAddress(const Address& addr) const;
    [[nodiscard]] Server* findByIPUdp(uint32 ip, uint16 udpPort, bool obfuscationPorts = true) const;
    /// Same lookup for an address of either family. findByIPUdp(uint32) delegates here;
    /// prefer this form when the caller has an Endpoint, or an IPv6 server's reply
    /// would be attributed to whichever entry happens to have a null address.
    [[nodiscard]] Server* findByIPUdp(const Address& addr, uint16 udpPort,
                                      bool obfuscationPorts = true) const;
    [[nodiscard]] Server* findByAddress(const QString& address, uint16 port) const;
    /// Server a status reply from @p addr:@p udpPort belongs to: listed, else unlisted.
    [[nodiscard]] Server* findStatServer(const Address& addr, uint16 udpPort) const;
    /// Stable within one daemon run; survives the Server copy a ServerSocket holds.
    [[nodiscard]] Server* findById(uint32 serverId) const;

    /// IP-only lookup (ignores port). Port of CServerList::GetServerByIP().
    [[nodiscard]] Server* getServerByIP(uint32 ip) const;

    /// The server after `last` in list order, or nullptr past the tail (or when
    /// `last` is no longer present). Unlike nextStatServer() this does NOT wrap, so
    /// a rotation over it terminates after one pass. Port of GetSuccServer().
    /// Passing nullptr returns the first server.
    [[nodiscard]] Server* getSuccServer(const Server* last) const;

    /// Move a server to the bottom of the list (used by the GUI multi-connect flow
    /// to deprioritize full servers). Port of CServerList::MoveServerDown().
    void moveServerDown(const Server* server);

    /// Reorder the list to the GUI-supplied (ip, port) sequence; any server not in
    /// `order` keeps its relative position appended at the tail. This is the
    /// daemon-side of the user-sorted-server-list feature (#24) — persisted via
    /// saveServerMet, which writes m_servers in order.
    void applyUserOrder(const std::vector<std::pair<Address, uint16>>& order);

    // -- Iteration --------------------------------------------------------

    [[nodiscard]] size_t serverCount() const { return m_servers.size(); }
    [[nodiscard]] Server* serverAt(size_t index) const;
    [[nodiscard]] const std::vector<std::unique_ptr<Server>>& servers() const { return m_servers; }

    // -- Iterators ---------------------------------------------------------

    /// Next server of the current connect pass; nullptr once the list is through.
    /// Does not wrap — setServerPosition() starts a new pass.
    [[nodiscard]] Server* nextServer(bool tryObfuscated = false);
    /// The two below are round-robin.
    [[nodiscard]] Server* nextSearchServer();
    [[nodiscard]] Server* nextStatServer();

    void setServerPosition(size_t pos);
    void resetSearchServerPos() { m_searchServerPos = 0; }
    void resetStatServerPos()   { m_statServerPos = 0; }

    // -- UDP server status (OP_GLOBSERVSTATREQ / OP_GLOBSERVSTATRES) -------

    /// Send an OP_GLOBSERVSTATREQ ping to the next due server in the list.
    /// Rate-limited by the caller; each server is re-pinged at most every
    /// UDPSERVSTATREASKTIME. Port of CServerList::ServerStats().
    void serverStats();

    /// Make @p server the next stat-ping target (fresh UDP key and obfuscation ports).
    /// No-op while a crypt ping to it is still unanswered.
    void requestStatPing(const Server& server);

    /// Servers outside the list, probed for a foreign NAT callback.
    [[nodiscard]] UnlistedServers& unlisted() { return m_unlisted; }

    /// One obfuscated status ping to a source's server that is not in the list.
    /// nullptr when listed, pinged before this session, over the cap or crypt off.
    Server* pingUnlisted(const Address& addr, uint16 tcpPort, uint64 nowMs);

    /// The way into listed @p server for a foreign NAT callback over IPv6, or nullptr while
    /// it has none. @p prepare asks for what is missing: its description, then a key for our
    /// /64 (paced by ForeignIPv6).
    const ForeignIPv6* foreignIPv6(Server& server, const Address& ourIPv6, bool prepare, uint64 nowMs);

    /// A datagram on the server socket that answers our ping for such a key. True = consumed;
    /// else @p data is untouched.
    bool handleForeignIPv6Reply(const Endpoint& from, const uint8* data, qsizetype len);

    /// Periodic tick: persist server.met to `metPath` 30 s after the first unsaved
    /// change (add/remove/update), else every 17 minutes (MFC CServerList::Process()),
    /// so list state survives a kill/crash, not just a clean shutdown.
    /// Also removes dead servers (removeDeadServers()).
    void process(const QString& metPath);

    /// Unsaved changes pending? Set by the list's own change signals.
    [[nodiscard]] bool isDirty() const { return m_dirty; }

    /// Parse an OP_GLOBSERVSTATRES (0x97) reply and update the matching server.
    /// Port of the OP_GLOBSERVSTATRES case in CUDPSocket::ProcessPacket.
    void processStatusResponse(const uint8* data, uint32 size, const Endpoint& from);

    /// Parse an OP_SERVER_DESC_RES (0xA3) reply and refresh the matching server's
    /// name/description/version/dynIP. Port of the OP_SERVER_DESC_RES case in
    /// CUDPSocket::ProcessPacket.
    void processDescResponse(const uint8* data, uint32 size, const Endpoint& from);

    // -- Aggregate stats --------------------------------------------------

    [[nodiscard]] ServerListStats stats() const;

    // -- Sorting ----------------------------------------------------------

    void sortByPreference();

    /// The servers in the order auto-connect dials them, without touching the list:
    /// High, Normal, Low when @p usePriorities, list order within a tier; disabled
    /// ones left out, and non-static ones when @p staticOnly.
    [[nodiscard]] std::vector<Server*> autoConnectOrder(bool usePriorities, bool staticOnly) const;

    // -- Crypto key management --------------------------------------------

    void checkForExpiredUDPKeys(uint32 currentClientIP);

    // -- IP validation ----------------------------------------------------

    [[nodiscard]] static bool isGoodServerIP(const Server& server);
    [[nodiscard]] static bool isGoodServerIP(const Address& ip);

    /// True if filterServerByIP is on and @p ip is blocked by the IP filter. Logs a hit
    /// as "IPFilter(<context>): Filtered server ..." (MFC wording) when logFilteredIPs.
    [[nodiscard]] static bool isFilteredServerIP(const Address& ip, QStringView context,
                                                 const QString& serverName);

    /// Post-DNS check of MFC's UDP path: a LAN/invalid IP (unless it's the connected
    /// server's) or an IP-filtered one. Logs the hit like isFilteredServerIP().
    [[nodiscard]] static bool isRejectedResolvedIP(const Address& ip, QStringView context,
                                                   const QString& serverName);

signals:
    void serverAdded(Server* server);
    void serverAboutToBeRemoved(const Server* server);
    void serverUpdated(Server* server);
    void listReloaded();
    void listSaved();

private:
    std::vector<std::unique_ptr<Server>> m_servers;
    size_t m_serverPos = 0;
    size_t m_searchServerPos = 0;
    size_t m_statServerPos = 0;
    uint32 m_deletedServerCount = 0;
    uint32 m_lastServerMetSave = 0;   ///< epoch-secs of last periodic save (#28)
    uint32 m_dirtySince = 0;          ///< epoch-secs of first unsaved change
    bool m_dirty = false;
    UnlistedServers m_unlisted;
    DeadServers m_deadServers;

    [[nodiscard]] bool isDuplicate(const Server& server) const;
    void adjustPositionsAfterRemoval(size_t removedIndex);
    void markDirty();

    /// Obfuscated OP_GLOBSERVSTATREQ to port + 12: a raw random challenge, which keys the reply.
    void sendCryptPing(Server& target);
    /// The raw bytes of such a ping: @p challenge and 0-15 random ones.
    [[nodiscard]] static std::vector<uint8> cryptPingBytes(uint32& challenge);

    /// OP_SERVER_DESC_REQ; the challenge tells the tagged answer from the old one.
    static void sendDescRequest(Server& server);

    /// Validate the IPv4 a server reflected back at us in the trailing field of a
    /// challenge-matched OP_GLOBSERVSTATRES and, if it survives, cast one vote for it.
    /// @p raw is the wire value (ed2k ID convention, first octet in the LSB).
    static void noteObservedIPv4(const Server& server, const Endpoint& from, uint32 raw);
};

} // namespace eMule
