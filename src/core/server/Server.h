#pragma once

/// @file Server.h
/// @brief ED2K server data entity — modern C++23 replacement for MFC CServer.
///
/// Pure data entity with no GUI or theApp coupling. Replaces CServer from
/// the original Server.h with scoped enums, QString, and on-demand IP
/// formatting via eMule::ipstr().

#include "net/Address.h"
#include "server/ForeignIPv6.h"
#include "utils/SafeFile.h"
#include "utils/Types.h"

#include <QString>

#include <array>
#include <optional>

namespace eMule {

// ---------------------------------------------------------------------------
// Server priority enum (replaces SRV_PR_* defines)
// ---------------------------------------------------------------------------

enum class ServerPriority : uint32 {
    Normal = 0,
    High   = 1,
    Low    = 2
};

// ---------------------------------------------------------------------------
// Server TCP/UDP flag constants (replaces SRV_TCPFLG_* / SRV_UDPFLG_*)
// ---------------------------------------------------------------------------

namespace SrvTcpFlag {
    inline constexpr uint32 Compression     = 0x00000001;
    inline constexpr uint32 NewTags         = 0x00000008;
    inline constexpr uint32 Unicode         = 0x00000010;
    inline constexpr uint32 RelatedSearch   = 0x00000040;
    inline constexpr uint32 TypeTagInteger  = 0x00000080;
    inline constexpr uint32 LargeFiles      = 0x00000100;
    inline constexpr uint32 TcpObfuscation  = 0x00000400;
    inline constexpr uint32 LugdunumNat     = 0x00001000;   // Lugdunum NAT callback (needs 24-byte OP_IDCHANGE too)
    inline constexpr uint32 Ipv6            = 0x00004000;   // server speaks the IPv6 extension
    inline constexpr uint32 Ipv6Update      = 0x00008000;   // ed2k-server/eNode-go: OP_IPV6_UPDATE 0x63 accepted
    // 0x10000 = eNode-go meta search, 0x80000 = enodemeta FlagServerSearch (reserved, never sent)
    inline constexpr uint32 LowIdHolePunch  = 0x00020000;   // ed2k-server LowID hole punch (0x60-0x62, 0x9F)
    inline constexpr uint32 NatRendezvous   = 0x00040000;   // eNode-go PR_NAT rendezvous (UDP 0xF1)
    inline constexpr uint32 HolePunchExtension = 0x00100000; // ed2k-server 0.9.85 hole-punch extension (ed2k-server#39)
    inline constexpr uint32 NatWake         = 0x00200000;   // eNode-go PR_NAT wake-up (TCP OP_NAT_WAKE 0x46)
    inline constexpr uint32 Ipv6Probe       = 0x00400000;   // ed2k-server/eNode-go: our IPv6 is dialled back before it is published
    inline constexpr uint32 FirewallRecheck = 0x00800000;   // eNode-go: OP_RECHECKFIREWALL 0x27 re-tests our port mid-session (#156)
}

namespace SrvUdpFlag {
    inline constexpr uint32 ExtGetSources   = 0x00000001;
    inline constexpr uint32 ExtGetFiles     = 0x00000002;
    inline constexpr uint32 NewTags         = 0x00000008;
    inline constexpr uint32 Unicode         = 0x00000010;
    inline constexpr uint32 ExtGetSources2  = 0x00000020;
    inline constexpr uint32 LargeFiles      = 0x00000100;
    inline constexpr uint32 UdpObfuscation  = 0x00000200;
    inline constexpr uint32 TcpObfuscation  = 0x00000400;
    inline constexpr uint32 Ipv6            = 0x00004000;   // server speaks the IPv6 extension (UDP)
    // 0x40000 was eNode-go's cross-server PR_NAT, retired (ed2k-server#40); 0x400000 unused
    inline constexpr uint32 ForeignCallback = 0x00100000;   // takes 0xA6 from clients logged in elsewhere; same value as TCP HolePunchExtension (ed2k-server#40)
    inline constexpr uint32 NatWake         = 0x00200000;   // eNode-go: PR_NAT TCP wake-up
}

// ---------------------------------------------------------------------------
// Server — ED2K server data entity
// ---------------------------------------------------------------------------

class Tag;

class Server {
public:
    /// Construct from IP (network byte order) and port.
    Server(uint32 ip, uint16 port);

    /// Construct from an address of either family and a port. Prefer this over the
    /// uint32 form: it carries no byte-order ambiguity and can hold an IPv6.
    Server(const Address& addr, uint16 port);

    /// Deserialize from a server.met stream (reads ip, port, tagCount, tags).
    explicit Server(FileDataIO& data, bool optUTF8 = true);

    /// Copy constructor.
    Server(const Server& other);

    Server& operator=(const Server&) = delete;
    ~Server() = default;

    /// Build from a user- or file-supplied address string, without ever doing DNS.
    /// An IPv4/IPv6 literal (brackets optional) becomes the address; anything else is
    /// kept as a dynIP hostname and resolved at connect time. Returns nullptr when
    /// @p host is empty. Mirrors MFC CServer(uint16, LPCTSTR) — srchybrid/Server.cpp:66.
    [[nodiscard]] static std::unique_ptr<Server> fromAddressString(const QString& host,
                                                                   uint16 port);

    // -- Network ----------------------------------------------------------

    /// Primary address: the IPv4 when known, else the IPv6. The server.met header
    /// value and the MFC-compatible identity.
    [[nodiscard]] const Address& ipAddress() const { return m_address; }
    void setIpAddress(const Address& addr)  { m_address = addr; }

    // A dual-stack server keeps its IPv6 next to the IPv4 primary (one list row).
    [[nodiscard]] Address ipv4Address() const   { return m_address.isIPv4() ? m_address : Address(); }
    [[nodiscard]] Address ipv6Address() const   { return m_address.isIPv6() ? m_address : m_addressV6; }
    [[nodiscard]] bool hasBothFamilies() const  { return !m_addressV6.isNull(); }

    /// True when @p addr is either of this server's addresses.
    [[nodiscard]] bool hasAddress(const Address& addr) const
    {
        return !addr.isNull() && (addr == m_address || addr == m_addressV6);
    }

    /// Add an address of either family without losing the other one: an IPv4
    /// becomes the primary (the IPv6 moves aside), an IPv6 joins an IPv4 primary.
    /// Same-family addresses replace. Returns false for a null address or a dynIP server.
    bool addAddress(const Address& addr);

    /// Address to dial: the preferred family when both are known, else the primary.
    [[nodiscard]] const Address& dialAddress(bool preferIPv6) const;

    /// The address of the other family than @p current, or null when there is none.
    [[nodiscard]] Address otherFamilyAddress(const Address& current) const;

    [[nodiscard]] uint16  port() const      { return m_port; }
    void setPort(uint16 port)               { m_port = port; }

    [[nodiscard]] const QString& dynIP() const  { return m_dynIP; }
    [[nodiscard]] bool hasDynIP() const         { return !m_dynIP.isEmpty(); }
    void setDynIP(const QString& dynIP)         { m_dynIP = dynIP; }

    /// Returns dynIP if set, otherwise formatted numeric IP. Never bracketed — this is
    /// the dedup key used by ServerList::findByAddress()/isDuplicate().
    [[nodiscard]] QString address() const;

    /// "host:port", or "[2001:db8::1]:port" for an IPv6 literal — the round-trippable
    /// endpoint form used by staticservers.dat and anything parsing with parseHostPort().
    [[nodiscard]] QString addressWithPort() const;

    /// address(), bracketed for an IPv6 literal — for "%1:%2" texts that must stay
    /// translatable with a separate port.
    [[nodiscard]] QString bracketedAddress() const;

    // -- Metadata ---------------------------------------------------------

    [[nodiscard]] const QString& name() const           { return m_name; }
    void setName(const QString& name)                   { m_name = name; }

    [[nodiscard]] const QString& description() const    { return m_description; }
    void setDescription(const QString& desc)            { m_description = desc; }

    [[nodiscard]] const QString& version() const        { return m_version; }
    void setVersion(const QString& ver)                 { m_version = ver; }

    [[nodiscard]] ServerPriority preference() const     { return m_preference; }
    void setPreference(ServerPriority pref)             { m_preference = pref; }

    [[nodiscard]] bool isStaticMember() const           { return m_staticMember; }
    void setStaticMember(bool s)                        { m_staticMember = s; }

    // -- eNode Meta API (OP_SERVERIDENT; kept in server.met as string-named tags) --

    [[nodiscard]] const QString& metaApiUrl() const     { return m_metaApiUrl; }
    [[nodiscard]] const QString& metaApiPin() const     { return m_metaApiPin; }
    [[nodiscard]] bool hasMetaApi() const               { return !m_metaApiUrl.isEmpty(); }
    void setMetaApi(const QString& url, const QString& pin)
    {
        if (url != m_metaApiUrl)
            m_metaNetworks = 0;   // another service: what it searches is unknown again
        m_metaApiUrl = url;
        m_metaApiPin = pin;
    }
    void clearMetaApi()                                 { setMetaApi({}, {}); }
    /// An http(s) URL with a host: the only shape a Meta API base URL may have.
    [[nodiscard]] static bool isMetaApiUrl(const QString& url);

    /// Networks MetaApi.Search answers there, one bit per MetaNetwork value
    /// (Caps.networks). 0 = not asked yet; bit 0 alone = asked, searches nothing.
    [[nodiscard]] uint32 metaNetworks() const           { return m_metaNetworks; }
    void setMetaNetworks(uint32 mask)                   { m_metaNetworks = mask; }
    /// Known to search @p network, or not asked yet.
    [[nodiscard]] bool mayServeMetaNetwork(uint32 network) const
    {
        return hasMetaApi() && (m_metaNetworks == 0 || (m_metaNetworks & (1u << network)) != 0);
    }

    /// The ed3k index node this server names (ST_ED3K, an ed3k:node link); saved in server.met.
    [[nodiscard]] const QString& ed3kLink() const       { return m_ed3kLink; }
    void setEd3kLink(const QString& link)               { m_ed3kLink = link; }

    // -- Stats ------------------------------------------------------------

    [[nodiscard]] uint32 files() const          { return m_files; }
    void setFiles(uint32 f)                     { m_files = f; }

    [[nodiscard]] uint32 users() const          { return m_users; }
    void setUsers(uint32 u)                     { m_users = u; }

    [[nodiscard]] uint32 maxUsers() const       { return m_maxUsers; }
    void setMaxUsers(uint32 m)                  { m_maxUsers = m; }

    [[nodiscard]] uint32 softFiles() const      { return m_softFiles; }
    void setSoftFiles(uint32 sf)                { m_softFiles = sf; }

    [[nodiscard]] uint32 hardFiles() const      { return m_hardFiles; }
    void setHardFiles(uint32 hf)                { m_hardFiles = hf; }

    [[nodiscard]] uint32 lowIDUsers() const     { return m_lowIDUsers; }
    void setLowIDUsers(uint32 lo)               { m_lowIDUsers = lo; }

    [[nodiscard]] uint32 ping() const           { return m_ping; }
    void setPing(uint32 p)                      { m_ping = p; }

    [[nodiscard]] uint32 failedCount() const    { return m_failedCount; }
    void setFailedCount(uint32 c)               { m_failedCount = c; }
    void incFailedCount()                       { ++m_failedCount; }
    /// A sign of life: clears the count and a disabled mark with it.
    void resetFailedCount()                     { m_failedCount = 0; m_disabled = false; }

    /// Failed too often: kept in the list, but nothing dials or asks it by itself.
    [[nodiscard]] bool isDisabled() const       { return m_disabled; }
    void setDisabled(bool d)                    { m_disabled = d; }

    /// Not worth asking: disabled, or at the dead-server threshold (0 = no threshold).
    [[nodiscard]] bool isDeadFor(uint32 deadServerRetries) const
    {
        return m_disabled || (deadServerRetries > 0 && m_failedCount >= deadServerRetries);
    }

    /// Count one failure; at the threshold a non-static server is disabled.
    /// @return true when this call disabled it.
    bool noteFailure(uint32 deadServerRetries)
    {
        ++m_failedCount;
        if (m_disabled || m_staticMember || deadServerRetries == 0
            || m_failedCount < deadServerRetries)
            return false;
        m_disabled = true;
        return true;
    }

    /// Not MFC: a server that refused our login (banned, full) is left out of
    /// auto-connect until this tick (getTickCount ms, 0 = not held). Session only.
    [[nodiscard]] uint64 autoConnectHoldUntil() const   { return m_autoConnectHoldUntil; }
    void setAutoConnectHoldUntil(uint64 tick)           { m_autoConnectHoldUntil = tick; }

    // -- Timing -----------------------------------------------------------

    [[nodiscard]] uint32 lastPingedTime() const         { return m_lastPingedTime; }
    void setLastPingedTime(uint32 t)                    { m_lastPingedTime = t; }

    [[nodiscard]] uint32 realLastPingedTime() const     { return m_realLastPingedTime; }
    void setRealLastPingedTime(uint32 t)                { m_realLastPingedTime = t; }

    [[nodiscard]] uint32 lastPinged() const             { return m_lastPinged; }
    void setLastPinged(uint32 lp)                       { m_lastPinged = lp; }

    [[nodiscard]] uint32 lastDescPingedCount() const    { return m_lastDescPingedCount; }
    void setLastDescPingedCount(bool reset);

    [[nodiscard]] uint32 challenge() const              { return m_challenge; }
    void setChallenge(uint32 c)                         { m_challenge = c; }

    [[nodiscard]] uint32 descReqChallenge() const       { return m_descReqChallenge; }
    void setDescReqChallenge(uint32 c)                  { m_descReqChallenge = c; }

    // -- Flags ------------------------------------------------------------

    [[nodiscard]] uint32 tcpFlags() const       { return m_tcpFlags; }
    void setTCPFlags(uint32 f)                  { m_tcpFlags = f; }

    [[nodiscard]] uint32 udpFlags() const       { return m_udpFlags; }
    void setUDPFlags(uint32 f)                  { m_udpFlags = f; }

    // -- Crypto -----------------------------------------------------------

    [[nodiscard]] uint16 obfuscationPortTCP() const     { return m_obfuscationPortTCP; }
    void setObfuscationPortTCP(uint16 p)                { m_obfuscationPortTCP = p; }

    [[nodiscard]] uint16 obfuscationPortUDP() const     { return m_obfuscationPortUDP; }
    void setObfuscationPortUDP(uint16 p)                { m_obfuscationPortUDP = p; }

    /// eNode-go PR_NAT UDP port from ST_NAT_PORT (OP_SERVERIDENT, never saved;
    /// 0 = not announced).
    [[nodiscard]] uint16 natPort() const                { return m_natPort; }
    void setNatPort(uint16 p)                           { m_natPort = p; }

    /// Length of the last OP_IDCHANGE payload (runtime only). Lugdunum sends 24 bytes
    /// when it took our NAT login bit.
    [[nodiscard]] uint32 idChangeLength() const         { return m_idChangeLength; }
    void setIdChangeLength(uint32 len)                  { m_idChangeLength = len; }

    /// UDP obfuscation key, but only while our public IP still matches the one
    /// the key was issued for — the key is bound to that IP, so a server will
    /// silently drop packets obfuscated with a stale one. Returns 0 otherwise
    /// so callers fall back to plaintext on the standard UDP port.
    /// MFC: CServer::GetServerKeyUDP() — Server.cpp:322.
    [[nodiscard]] uint32 serverKeyUDP() const;

    /// The stored key regardless of IP validity — for persistence and expiry
    /// checks only, never for deciding whether to obfuscate.
    /// MFC: GetServerKeyUDP(bForce = true).
    [[nodiscard]] uint32 serverKeyUDPRaw() const        { return m_serverKeyUDP; }

    /// Stamps the key with our current public IP, as MFC does.
    /// MFC: CServer::SetServerKeyUDP() — Server.cpp:329.
    void setServerKeyUDP(uint32 key);

    /// NAT-T: a key received since @p sessionStartMs (epoch ms) while nothing contradicts
    /// it; an older one never counts (serverKeyUDP() when the login time is unknown). The server derived it from the address our UDP
    /// reached it from, and while the TCP session lives that address is unchanged, also
    /// when our public IP became unknown (Kad gone; ed2k-server never reports a LowID's).
    [[nodiscard]] uint32 sessionKeyUDP(qint64 sessionStartMs) const;

    [[nodiscard]] uint32 serverKeyUDPIP() const         { return m_serverKeyUDPIP; }
    void setServerKeyUDPIP(uint32 ip)                   { m_serverKeyUDPIP = ip; }

    [[nodiscard]] bool cryptPingReplyPending() const    { return m_cryptPingReplyPending; }
    void setCryptPingReplyPending(bool v)               { m_cryptPingReplyPending = v; }

    [[nodiscard]] bool triedCrypt() const               { return m_triedCryptOnce; }
    void setTriedCrypt(bool v)                          { m_triedCryptOnce = v; }

    /// The IPv6 dial that followed failed: keep the IPv4 LowID.
    [[nodiscard]] bool ipv6SwitchFailed() const         { return m_ipv6SwitchFailed; }
    void setIPv6SwitchFailed(bool v)                    { m_ipv6SwitchFailed = v; }
    /// OP_IPV6_UPDATE (0x63) accepted on this connection.
    [[nodiscard]] bool supportsIPv6Update() const       { return (m_tcpFlags & SrvTcpFlag::Ipv6Update) != 0; }
    /// The IPv6 this connection's server holds from us: login CT_MOD_IP_V6 or the last
    /// OP_IPV6_UPDATE (null: none). Transient, per connection.
    [[nodiscard]] const Address& ipv6Told() const       { return m_ipv6Told; }
    void setIPv6Told(const Address& a)                  { m_ipv6Told = a; m_ipv6Repeated = false; }
    /// The one re-dial request after a failed probe of ipv6Told() was sent.
    [[nodiscard]] bool ipv6Repeated() const             { return m_ipv6Repeated; }
    void setIPv6Repeated()                              { m_ipv6Repeated = true; }

    // -- Identity ---------------------------------------------------------

    [[nodiscard]] uint32 serverId() const               { return m_serverId; }

    /// Server hash from OP_SERVERIDENT (runtime only). Guards dual-stack merges.
    [[nodiscard]] bool hasServerHash() const            { return m_hasServerHash; }
    [[nodiscard]] const std::array<uint8, 16>& serverHash() const { return m_serverHash; }
    void setServerHash(const uint8* hash);

    /// ed2k-server 0.9.87 ST_NATT_TOKEN from OP_SERVERIDENT: appended to each 0x9F, which the
    /// server then believes from any address. eNode-go: a handover login sends it back to take
    /// this session over without a gap. New on every login: runtime only, the session's own
    /// copy of the server holds it.
    [[nodiscard]] bool hasNatToken() const              { return m_hasNatToken; }
    [[nodiscard]] const std::array<uint8, 16>& natToken() const { return m_natToken; }
    void setNatToken(const uint8* token);
    /// ed2k-server 0.9.88 ST_NATT_PROOF: 0x9F carries an HMAC proof of the token, not the token.
    [[nodiscard]] bool natProof() const                 { return m_natProof; }
    void setNatProof(bool on)                           { m_natProof = on; }
    /// ed2k-server#69 ST_NATT_IPV6 bit 0x01: where this session's IPv6 proof 0x9F goes, the
    /// server's own IPv6 from the same ident. Null = not offered.
    [[nodiscard]] const Address& nattIPv6() const       { return m_nattIPv6; }
    void setNattIPv6(const Address& ipv6)               { m_nattIPv6 = ipv6; }

    /// Foreign NAT callback over IPv6 (ed2k-server#70). List entry only: not copied to a session.
    [[nodiscard]] ForeignIPv6& foreignIPv6()             { return m_foreignIPv6; }
    [[nodiscard]] const ForeignIPv6& foreignIPv6() const { return m_foreignIPv6; }

    /// OFFERFILES v1: the publishing limits the server advertised to this connection in its
    /// post-login OP_SERVERIDENT. Runtime only, on the session's own copy of the server.
    struct OfferFilesV1 {
        uint32 softFiles = 0;       ///< ST_SOFTFILES: distinct files the connection may have indexed
        uint32 hardFiles = 0;       ///< ST_HARDFILES: every packet declares fewer records
        uint32 batchMax = 0;        ///< most records in one OP_OFFERFILES
        uint32 minIntervalMs = 0;   ///< least time between two OP_OFFERFILES
    };
    /// The advertisement, or nothing for a legacy server (or one whose advertisement was
    /// missing, partial, duplicated, wrongly typed or invalid).
    [[nodiscard]] const std::optional<OfferFilesV1>& offerFilesV1() const { return m_offerFilesV1; }
    /// Kept once set: one advertisement per connection, and a later OP_SERVERIDENT, valid
    /// or not, changes nothing.
    void setOfferFilesV1(const OfferFilesV1& v1)
    {
        if (!m_offerFilesV1)
            m_offerFilesV1 = v1;
    }
    /// The all-or-nothing rule: soft > 0, batch_max > 0, interval > 0 and hard > batch_max.
    [[nodiscard]] static bool isValidOfferFilesV1(const OfferFilesV1& v1)
    {
        return v1.softFiles > 0 && v1.batchMax > 0 && v1.minIntervalMs > 0
               && v1.hardFiles > v1.batchMax;
    }
    /// The first OP_SERVERIDENT of this connection has arrived. OFFERFILES waits for it (up
    /// to a few seconds) so a v1 advertisement is known before the first batch.
    /// ST_IPV6_CALLBACK bit 0 in this connection's last OP_SERVERIDENT: the server takes
    /// OP_IPV6_CALLBACK_REQUEST / _OPTIN (ed2k-server#62). Cleared by a refusal that holds
    /// until the next ident (reason 1-3). Runtime only, per connection.
    [[nodiscard]] bool ipv6CallbackOffered() const      { return m_ipv6CallbackOffered; }
    void setIPv6CallbackOffered(bool on)                { m_ipv6CallbackOffered = on; }
    [[nodiscard]] bool identReceived() const            { return m_identReceived; }
    void setIdentReceived()                             { m_identReceived = true; }

    // -- Aux --------------------------------------------------------------

    [[nodiscard]] const QString& auxPortsList() const   { return m_auxPortsList; }
    void setAuxPortsList(const QString& ap)             { m_auxPortsList = ap; }

    // -- Capability flag queries ------------------------------------------

    [[nodiscard]] bool supportsZlib() const             { return (m_tcpFlags & SrvTcpFlag::Compression) != 0; }
    [[nodiscard]] bool supportsNewTags() const          { return (m_tcpFlags & SrvTcpFlag::NewTags) != 0; }
    [[nodiscard]] bool supportsUnicode() const          { return (m_tcpFlags & SrvTcpFlag::Unicode) != 0; }
    [[nodiscard]] bool supportsRelatedSearch() const    { return (m_tcpFlags & SrvTcpFlag::RelatedSearch) != 0; }
    [[nodiscard]] bool supportsLargeFilesTCP() const    { return (m_tcpFlags & SrvTcpFlag::LargeFiles) != 0; }
    [[nodiscard]] bool supportsLargeFilesUDP() const    { return (m_udpFlags & SrvUdpFlag::LargeFiles) != 0; }
    [[nodiscard]] bool supportsObfuscationUDP() const   { return (m_udpFlags & SrvUdpFlag::UdpObfuscation) != 0; }
    [[nodiscard]] bool supportsGetSourcesObfuscation() const { return (m_tcpFlags & SrvTcpFlag::TcpObfuscation) != 0; }
    [[nodiscard]] bool supportsObfuscationTCP() const   { return m_obfuscationPortTCP != 0 && (supportsObfuscationUDP() || supportsGetSourcesObfuscation()); }
    [[nodiscard]] bool supportsIPv6() const             { return (m_tcpFlags & SrvTcpFlag::Ipv6) != 0; }
    [[nodiscard]] bool supportsIPv6UDP() const          { return (m_udpFlags & SrvUdpFlag::Ipv6) != 0; }
    [[nodiscard]] bool supportsLowIdHolePunch() const   { return (m_tcpFlags & SrvTcpFlag::LowIdHolePunch) != 0; }
    /// Flag alone is not enough: eserver also sends a 24-byte OP_IDCHANGE.
    [[nodiscard]] bool supportsLugdunumNat() const      { return (m_tcpFlags & SrvTcpFlag::LugdunumNat) != 0 && m_idChangeLength >= 24; }
    [[nodiscard]] bool supportsNatRendezvous() const    { return (m_tcpFlags & SrvTcpFlag::NatRendezvous) != 0; }
    /// From the status ping: wakes its LowIDs for a requester logged in elsewhere.
    [[nodiscard]] bool supportsForeignCallbackUDP() const { return (m_udpFlags & SrvUdpFlag::ForeignCallback) != 0; }
    /// The server wakes us over TCP for PR_NAT, so we keep no standing registration.
    /// Only when our login carried SRVCAP_NAT_WAKE: without it the server never wakes us.
    [[nodiscard]] bool supportsNatWake() const
    {
        // SRVCAP_NAT_WAKE has the same value as the server flag.
        return (m_tcpFlags & SrvTcpFlag::NatWake) != 0 && (m_loginCaps & SrvTcpFlag::NatWake) != 0;
    }
    /// The CT_SERVER_FLAGS we sent at login on this connection (transient, never saved).
    [[nodiscard]] uint32 loginCaps() const              { return m_loginCaps; }
    void setLoginCaps(uint32 caps)                      { m_loginCaps = caps; }
    /// Extension pairs only: the 24-byte OP_IDCHANGE proves our 0x1000, and we send
    /// 0x100000 only with it.
    [[nodiscard]] bool supportsHolePunchExtension() const
    {
        return (m_tcpFlags & SrvTcpFlag::HolePunchExtension) != 0 && supportsLowIdHolePunch() && supportsLugdunumNat();
    }

    /// Check if we hold a valid UDP key for the given client IP. The stored IP
    /// must itself be known: a key stamped before we learned our public IP
    /// (m_serverKeyUDPIP == 0) is not usable, and must not be treated as valid
    /// just because clientIP happens to be 0 too.
    /// MFC: the condition inside CServer::GetServerKeyUDP() — Server.cpp:323.
    [[nodiscard]] bool hasValidUDPKey(uint32 clientIP) const
    {
        return m_serverKeyUDP != 0 && m_serverKeyUDPIP != 0 && m_serverKeyUDPIP == clientIP;
    }

    // -- Serialization ----------------------------------------------------

    /// Apply a deserialized tag to the appropriate server property.
    void addTagFromFile(const Tag& tag);

    /// Write all non-default server properties as tags to the file.
    /// Returns the number of tags written.
    uint32 writeTags(FileDataIO& file) const;

private:
    // Identity
    uint32  m_serverId = 0;

    // Network
    Address m_address;
    Address m_addressV6;        // set only while m_address is the IPv4
    uint16  m_port = 0;
    QString m_dynIP;

    // Metadata
    QString m_name;
    QString m_description;
    QString m_version;
    ServerPriority m_preference = ServerPriority::Normal;
    bool    m_staticMember = false;

    // Stats
    uint32  m_files = 0;
    uint32  m_users = 0;
    uint32  m_maxUsers = 0;
    uint32  m_softFiles = 0;
    uint32  m_hardFiles = 0;
    uint32  m_lowIDUsers = 0;
    uint32  m_ping = 0;
    uint32  m_failedCount = 0;
    bool    m_disabled = false;
    uint64  m_autoConnectHoldUntil = 0;

    // Timing
    uint32  m_lastPingedTime = 0;
    uint32  m_realLastPingedTime = 0;
    uint32  m_lastPinged = 0;
    uint32  m_lastDescPingedCount = 0;
    uint32  m_challenge = 0;
    uint32  m_descReqChallenge = 0;

    // Flags
    uint32  m_tcpFlags = 0;
    uint32  m_udpFlags = 0;

    // Crypto
    uint16  m_obfuscationPortTCP = 0;
    uint16  m_obfuscationPortUDP = 0;
    uint16  m_natPort = 0;
    uint32  m_idChangeLength = 0;
    uint32  m_loginCaps = 0;          // transient, never saved
    uint32  m_serverKeyUDP = 0;
    uint32  m_serverKeyUDPIP = 0;
    qint64  m_serverKeyUDPAtMs = 0;   // transient: when setServerKeyUDP() ran
    bool    m_cryptPingReplyPending = false;
    bool    m_triedCryptOnce = false;
    bool    m_ipv6SwitchFailed = false;    // transient, never saved
    bool    m_ipv6Repeated = false;        // transient, never saved
    Address m_ipv6Told;                    // transient, never saved

    // Aux
    QString m_auxPortsList;

    // Ident hash
    std::array<uint8, 16> m_serverHash{};
    bool    m_hasServerHash = false;
    std::array<uint8, 16> m_natToken{};   // transient, never saved
    bool    m_hasNatToken = false;
    bool    m_natProof = false;           // transient, never saved
    Address m_nattIPv6;                   // transient, never saved
    ForeignIPv6 m_foreignIPv6;            // transient, never saved
    std::optional<OfferFilesV1> m_offerFilesV1;   // transient, never saved
    bool    m_identReceived = false;      // transient, never saved
    bool    m_ipv6CallbackOffered = false; // transient, never saved

    // eNode Meta API
    QString m_metaApiUrl;
    QString m_metaApiPin;
    uint32  m_metaNetworks = 0;
    QString m_ed3kLink;
};

} // namespace eMule
