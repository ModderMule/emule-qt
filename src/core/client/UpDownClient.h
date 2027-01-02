#pragma once

/// @file UpDownClient.h
/// @brief Network peer representation — identity, state, handshake, transfer.
///
/// Ported from MFC CUpDownClient (srchybrid/UpDownClient.h).
/// Phase 1: identity, state management, Compare(), version detection.
/// Phase 2: hello handshake (OP_Hello/OP_HelloAnswer), eMule info exchange,
///          comment packet, and handshake helpers.
/// Phase 3: connection management, secure identity, chat, preview, firewall,
///          upload methods, download methods.

#include "client/BuddyRelayBudget.h"
#include "client/ClientAnalyzer.h"
#include "client/DeadSourceList.h"
#include "client/ClientStateDefs.h"
#include "client/ClientStructs.h"
#include "net/Address.h"
#include "utils/RowSerial.h"
#include "utils/Types.h"

#include <ctime>
#include <QCborArray>
#include <QImage>
#include <QObject>
#include <QString>
#include <QByteArray>

#include <array>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>
#include <utility>

namespace eMule::kad::callbackcrypt {
struct Fields;
}

namespace eMule {

// Forward declarations
class AICHHash;
class ClientCredits;
class ClientReqSocket;
class FruitlessSessionLedger;
class EMSocket;
class StreamTransport;
class Friend;
class KnownFile;
class PartFile;
struct Gap;
class AbstractFile;
class Packet;
class SafeMemFile;
class Tag;
enum class UTF8Mode : uint8;

// ---------------------------------------------------------------------------
// Supporting types
// ---------------------------------------------------------------------------

/// Build a comparable version number from major.minor.update.
/// Matches MFC MAKE_CLIENT_VERSION(mjr, min, upd).
constexpr uint32 makeClientVersion(uint32 major, uint32 minor, uint32 update)
{
    return ((major * 100 + minor) * 10 + update) * 100;
}

/// Inverse of the CT_EMULE_VERSION decode: makeClientVersion() value back to the
/// (major << 17) | (minor << 10) | (update << 7) bitfield, compat byte left 0.
constexpr uint32 emuleVersionBitfield(uint32 clientVersion)
{
    const uint32 major  = clientVersion / 100000;
    const uint32 minor  = (clientVersion / 1000) % 100;
    const uint32 update = (clientVersion / 100) % 10;
    return ((major & 0x7f) << 17) | ((minor & 0x7f) << 10) | ((update & 0x07) << 7);
}

/// Anti-leecher hit, the DLP subset of eMule Xtreme's BanLeecher categories
/// (srchybrid/UploadClient.cpp:1938-1958); values kept for comparison.
enum class LeecherCategory : uint8 {
    None = 0,
    Snafu = 2,      ///< suspect hello/info tag: ban
    ModSoft = 4,    ///< soft mod string: ban or reduce score
    Hard = 5,       ///< hard mod string / user name: ban
    Spammer = 7,    ///< DLP chat spam: ban
    UserSoft = 10,  ///< soft user name / name+hash+mod: ban or reduce score
    Md4Tag = 15,    ///< md4-like string in an unknown hello tag: ban or reduce score
    Userhash = 18,  ///< user hash list: ban
    FakeEmuleQt = 20, ///< "eMule Qt" modstring without MODMISC_HTTPCACHE: ban (own rule, no DLP list)
    GhostMod = 21,  ///< official eMule ≤ newest known, no modstring, unknown hello/info tags/bits: score cut only
};

// ---------------------------------------------------------------------------
// UpDownClient
// ---------------------------------------------------------------------------

class UpDownClient : public QObject {
    Q_OBJECT

public:
    // -- Construction / destruction ------------------------------------------

    explicit UpDownClient(QObject* parent = nullptr);

    /// Construct from a source: port, user ID, server address, ed2kID flag.
    /// Matches MFC CUpDownClient(CPartFile*, uint16, uint32, uint32, uint16, bool).
    UpDownClient(uint16 port, uint32 userId, uint32 serverIP,
                 uint16 serverPort, PartFile* reqFile = nullptr,
                 bool ed2kID = false, QObject* parent = nullptr);

    ~UpDownClient() override;

    // Non-copyable (QObject)
    UpDownClient(const UpDownClient&) = delete;
    UpDownClient& operator=(const UpDownClient&) = delete;

    // -- Identity getters / setters -----------------------------------------

    /// Names this object in a list: never used again, unlike its address or hash.
    [[nodiscard]] uint64 rowId() const { return m_rowId; }
    [[nodiscard]] const uint8* userHash() const { return m_userHash.data(); }
    void setUserHash(const uint8* hash);
    /// Kad `ip6` route (type 7): the next hello must present this hash, or the source
    /// is dropped and its address cached as failed (ipv6-spec §5.6.2). Cleared by a
    /// matching hello.
    void setKadRouteHash(const uint8* hash);
    [[nodiscard]] bool kadRouteUnverified() const { return m_kadRouteHash.has_value(); }
    /// Kad 3/5 record with `bpv`, or a source a pointer led to: a failed buddy callback
    /// asks the pointer at ~userHash for the current buddy (ipv6-spec §5.6.1).
    /// @p sourceIP = the record's FT_SOURCEIP, host order; 0 = no pointer route.
    void setKadPointerSource(uint32 sourceIP) { m_kadPointerSourceIP = sourceIP; }
    [[nodiscard]] uint32 kadPointerSource() const { return m_kadPointerSourceIP; }
    [[nodiscard]] bool hasValidHash() const;
    [[nodiscard]] int hashType() const;

    [[nodiscard]] const QString& userName() const { return m_username; }
    void setUserName(const QString& name) { m_username = name; }

    // Address-based accessors
    [[nodiscard]] const Address& userAddress() const    { return m_userAddress; }
    [[nodiscard]] const Address& connectAddress() const { return m_connectAddress; }
    [[nodiscard]] const Address& serverAddress() const  { return m_serverAddress; }
    [[nodiscard]] const Address& buddyAddress() const   { return m_buddyAddress; }

    void setUserAddress(const Address& a)    { m_userAddress = a; m_connectAddress = a; sourceIdentityChanged(); }
    void setConnectAddress(const Address& a) { m_connectAddress = a; }
    void setServerAddress(const Address& a)  { m_serverAddress = a; sourceIdentityChanged(); }
    void setBuddyAddress(const Address& a)   { m_buddyAddress = a; }

    // IPv6 — the peer's advertised public IPv6 (from CT_MOD_IP_V6 in hello / SX / Kad).
    // m_openIPv6 latches true once we learn a reachable IPv6, letting the connection
    // logic prefer IPv6 even for an IPv4-LowID peer.
    [[nodiscard]] const Address& userIPv6() const  { return m_userIPv6; }
    void setUserIPv6(const Address& a)             { m_userIPv6 = a; sourceIdentityChanged(); }
    /// The IPv6 the peer last said hello from, kept over a later IPv4 session. Unlike
    /// userIPv6() proven, and the peer knows us by our IPv6 there. aMule: HelloIPv6Alias.
    [[nodiscard]] const Address& helloIPv6() const { return m_helloIPv6; }
    void noteHelloAddress(const Address& peer);
    /// The peer advertised a reachable IPv6 and we have a public one: a direct v6 dial
    /// reaches it whatever its IPv4 ID (the confidence gate, not shouldAdvertisePublicIPv6()).
    [[nodiscard]] bool canDialIPv6() const;
    [[nodiscard]] const Address& buddyIPv6() const { return m_buddyIPv6; }
    void setBuddyIPv6(const Address& a)            { m_buddyIPv6 = a; }
    [[nodiscard]] bool openIPv6() const            { return m_openIPv6; }
    void setOpenIPv6(bool v)                       { m_openIPv6 = v; }
    [[nodiscard]] bool supportsIPv6() const        { return m_supportsIPv6; }
    [[nodiscard]] bool supportsExtendedXS() const  { return m_supportsExtendedXS; }
    void setSupportsExtendedXS(bool s)             { m_supportsExtendedXS = s; }
    /// Peer promises to skip ExtSX tags it does not know rather than discarding the whole
    /// answer, so it is safe to send it CT_EMULE_USERHASH / CT_EMULE_CONOPTS.
    [[nodiscard]] bool supportsExtSXSkipTags() const { return m_supportsExtSXSkipTags; }
    void setSupportsExtSXSkipTags(bool s)            { m_supportsExtSXSkipTags = s; }
    /// Peer understands OP_HTTPCACHE, so we may offer it a cached chunk instead of
    /// spending our upstream on it. Nothing is ever sent to a peer without this.
    [[nodiscard]] bool supportsHttpCache() const   { return m_supportsHttpCache; }
    void setSupportsHttpCache(bool s)              { m_supportsHttpCache = s; }
    /// Peer speaks the QUIC NAT-T transport (MODMISC_NATT_QUIC).
    [[nodiscard]] bool supportsNatTQuic() const    { return m_supportsNatTQuic; }
    void setSupportsNatTQuic(bool s)               { m_supportsNatTQuic = s; }
    /// As a Kad buddy, relays a callback's crypt fields (MODMISC_KADCALLBACK_CRYPT).
    [[nodiscard]] bool relaysKadCallbackCrypt() const { return m_relaysKadCallbackCrypt; }
    void setRelaysKadCallbackCrypt(bool s)            { m_relaysKadCallbackCrypt = s; }

    /// Our own public IPv6 changed — remember to tell this peer. Deliberately lazy: the
    /// packet goes out the next time we walk this client anyway (upload queue or source
    /// list), so a temporary-address rotation cannot fan a write out to every open socket
    /// at once. Mirrors the compatibility target's TrigReask/m_bSendIP pair.
    void markSendIPPending()                       { m_sendIPPending = true; }
    [[nodiscard]] bool sendIPPending() const       { return m_sendIPPending; }
    void flushPendingIPChange();

    /// Which family the traffic to this peer actually travels over — the live socket
    /// wins, since that is what carries the data; the addresses we would dial are the
    /// fallback. Distinct from supportsIPv6()/openIPv6(), which only say the peer *has*
    /// an IPv6 we could use. Used for upload-slot fairness and the per-IPv6 queue limit.
    [[nodiscard]] bool isIPv6Connection() const;

    /// How the live connection gets past this peer's LowID: a QUIC NAT-T stream, or IPv6
    /// (direct dial or the rendezvous handoff). None when not connected or not LowID.
    enum class NatRoute : uint8 { None, Quic, IPv6 };
    [[nodiscard]] NatRoute natRoute() const;

    [[nodiscard]] uint32 userIDHybrid() const { return m_userIDHybrid; }
    void setUserIDHybrid(uint32 id) { m_userIDHybrid = id; sourceIdentityChanged(); }
    [[nodiscard]] bool hasLowID() const;
    /// How the dead-source lists know this client (MFC CDeadSource ctor).
    [[nodiscard]] DeadSourceKey deadSourceKey() const;

    /// True when we can hand this peer an upload slot right now: it is High-ID (so we can
    /// dial it), it is reachable over IPv6 regardless of its IPv4 Low-ID, or it already
    /// holds a live connection.
    ///
    /// A Low-ID peer with no socket is reachable only through a server callback, a Kad
    /// callback or a buddy relay — none of which the slot allocator can drive
    /// synchronously, which is why MFC scores such a peer 0 rather than skipping it.
    /// MFC srchybrid/UploadQueue.cpp:131 and UploadClient.cpp:205.
    ///
    /// The IPv6 disjunct is ours: tryToConnect() dials a v6-reachable peer whose IPv4 side
    /// is Low-ID (see the address choice at the top of that function), so treating it as
    /// unreachable here would under-rate exactly the peers we *can* reach.
    ///
    /// Deliberately not the same test as QueuedClientRecord::isRestorable(), which asks
    /// whether a *persisted* peer has a server or Kad route worth reloading, nor as
    /// tryToConnect()'s Kad firewall-check bypass, which is about probes we initiate.
    [[nodiscard]] bool isReachableForSlot() const;
    /// A LowID peer isReachableForSlot() rejects but that we can ask to call us: direct
    /// UDP, its Kad buddy, our server (canDoCallback), or a NAT rendezvous. The routes
    /// tryToConnect() takes for it. Not MFC (emule-qt#150).
    [[nodiscard]] bool canCallBackForSlot() const;
    /// When our upload slot was given by callback; 0 = not one, or the peer called in.
    [[nodiscard]] uint64 callbackSlotSince() const { return m_callbackSlotSince; }
    void setCallbackSlotSince(uint64 tick) { m_callbackSlotSince = tick; }
    /// Direct UDP callback route usable: its UDP is open, our UDP listens, address known.
    [[nodiscard]] bool directUdpCallbackAvailable() const;
    /// Kad callback route usable: buddy ID valid, Kad connected, buddy address or a file.
    [[nodiscard]] bool kadCallbackAvailable() const;
    /// Both of us are LowID on our server, which offers the IPv6 callback, and our IPv6
    /// passed its dial-back (ST_IPV6_STATUS 0x07): OP_IPV6_CALLBACK_REQUEST can reach it.
    [[nodiscard]] bool ipv6CallbackAvailable() const;

    [[nodiscard]] uint16 userPort() const { return m_userPort; }
    void setUserPort(uint16 port) { m_userPort = port; sourceIdentityChanged(); }

    [[nodiscard]] uint16 serverPort() const { return m_serverPort; }
    void setServerPort(uint16 port) { m_serverPort = port; sourceIdentityChanged(); }

    [[nodiscard]] uint16 udpPort() const { return m_udpPort; }
    void setUDPPort(uint16 port) { m_udpPort = port; }
    [[nodiscard]] uint16 kadPort() const { return m_kadPort; }
    void setKadPort(uint16 port) { m_kadPort = port; sourceIdentityChanged(); }

    [[nodiscard]] uint16 buddyPort() const { return m_buddyPort; }
    void setBuddyPort(uint16 port) { m_buddyPort = port; }

    [[nodiscard]] const uint8* buddyID() const { return m_buddyID.data(); }
    /// @p relayable: known to be the ~KadID form (Kad, FINDBUDDY_REQ, or an ExtSX peer that
    /// relays only that form), so we may hand it on in ExtSX.
    void setBuddyID(const uint8* id, bool relayable = true);
    [[nodiscard]] bool hasValidBuddyID() const { return m_buddyIDValid; }
    [[nodiscard]] bool buddyIDRelayable() const { return m_buddyIDValid && m_buddyIDRelayable; }
    /// A relayable buddy ID plus a buddy endpoint: enough for a KADEMLIA_CALLBACK_REQ.
    [[nodiscard]] bool hasRelayableBuddyRoute() const;
    /// Fill route fields this client lacks (buddy, Kad/UDP ports, LowID address) from a
    /// duplicate learned by source exchange. Never overwrites what we already know.
    void adoptExchangedRoute(const UpDownClient& from);

    /// A hello handshake with this client completed at least once. Not reset on disconnect.
    [[nodiscard]] bool hasConnectedOnce() const { return m_connectedOnce; }
    void setConnectedOnce(bool v) { m_connectedOnce = v; }
    /// LowID source held back from dialling until our pending buddy claim ends.
    [[nodiscard]] bool heldForBuddyClaim() const { return m_heldForBuddyClaim; }
    void setHeldForBuddyClaim(bool v) { m_heldForBuddyClaim = v; }

    /// Our Kad UDP port as peers should dial it; 0 when Kad is not connected.
    /// MFC: external port once verified, else the internal one.
    [[nodiscard]] static uint16 ownAdvertisedKadPort();

    // Socket / credits / friend
    [[nodiscard]] EMSocket* socket() const { return m_socket; }
    void setSocket(EMSocket* s) { m_socket = s; }

    [[nodiscard]] ClientCredits* credits() const { return m_credits; }
    void setCredits(ClientCredits* c) { m_credits = c; }

    /// The friend entry this client is, or nullptr — the port's "is this peer a friend?"
    /// test, since there is no isFriend() (MFC's is `m_Friend != NULL`,
    /// srchybrid/UpdownClient.h:172).
    ///
    /// Validated against the friend list before being handed out, as MFC's GetFriend() does
    /// (srchybrid/BaseClient.cpp:2814-2819). Friend::setLinkedClient() keeps the pointer
    /// honest, so this is the second line of defence rather than the first.
    [[nodiscard]] Friend* friendPtr() const;

    /// Raw, unvalidated. Only Friend::setLinkedClient() and the destructor should call this;
    /// everything else goes through friendPtr().
    void setFriendPtr(Friend* f) { m_friend = f; }

    // -- State machine getters / setters ------------------------------------

    [[nodiscard]] ClientSoftware clientSoft() const { return m_clientSoft; }

    [[nodiscard]] UploadState uploadState() const { return m_uploadState; }
    void setUploadState(UploadState state);

    /// True while this peer is downloading *from us*, i.e. it holds an active upload slot.
    /// MFC CUpDownClient::IsDownloading() (srchybrid/UpdownClient.h:229).
    ///
    /// There is deliberately no method named isDownloading() on this class. MFC's carries the
    /// upload sense, so transcribing one of its guards verbatim compiles, reads correctly and
    /// inverts silently — which is exactly what happened once already. Splitting the two senses
    /// into names that cannot be confused turns that mistake into a compile error.
    ///
    /// Distinct from UploadQueue::isDownloading(const UpDownClient*), which is MFC's
    /// CUploadQueue::IsDownloading (UploadQueue.h:54) — uploading-*list* membership, and so also
    /// true for a client still in UploadState::Connecting.
    [[nodiscard]] bool isUploadingToPeer() const { return m_uploadState == UploadState::Uploading; }

    [[nodiscard]] DownloadState downloadState() const { return m_downloadState; }

    /// True while *we* are downloading from this peer. NOT the analogue of MFC's
    /// CUpDownClient::IsDownloading(), which means the opposite — see isUploadingToPeer().
    [[nodiscard]] bool isDownloadingFromPeer() const { return m_downloadState == DownloadState::Downloading; }
    [[nodiscard]] uint64 downStartTime() const { return m_downStartTime; }
    void setDownloadState(DownloadState state);

    [[nodiscard]] ChatState chatState() const { return m_chatState; }
    void setChatState(ChatState state) { m_chatState = state; }

    /// Text typed at an offline peer, held until the session comes up. It lives on the
    /// client rather than the Friend so it also covers a non-friend chat partner, and it
    /// is moved across explicitly when a friend swaps its client object.
    void setPendingChatMessage(const QString& message) { m_pendingChatMessage = message; }
    [[nodiscard]] QString takePendingChatMessage() { return std::exchange(m_pendingChatMessage, QString()); }
    [[nodiscard]] bool hasPendingChatMessage() const { return !m_pendingChatMessage.isEmpty(); }
    /// Send it if there is one and we can. Called once the chat session is established.
    void sendPendingChatMessage();

    /// Leave the chat: state and captcha back to None, and any text still parked for
    /// this peer is dropped rather than delivered later. MFC CChatSelector::EndSession
    /// (srchybrid/ChatSelector.cpp:464-490).
    void endChatSession();

    [[nodiscard]] KadState kadState() const { return m_kadState; }
    void setKadState(KadState state)
    {
        m_kadState = state;
        m_kadStateSince = std::time(nullptr);
        // Per-link buddy use starts over with each state
        m_buddyPingHeard = false;
        m_buddyLinkRelayed = false;
        m_callbackSenders.clear();
        if (state == KadState::None) {
            m_servedBuddy = false;
            m_buddyViaClaim = false;
        }
    }
    [[nodiscard]] std::time_t kadStateSince() const { return m_kadStateSince; }
    void setKadStateSince(std::time_t t) { m_kadStateSince = t; }

    [[nodiscard]] SecureIdentState secureIdentState() const { return m_secureIdentState; }
    void setSecureIdentState(SecureIdentState state) { m_secureIdentState = state; }

    [[nodiscard]] SourceFrom sourceFrom() const { return m_sourceFrom; }
    void setSourceFrom(SourceFrom src) { m_sourceFrom = src; }

    [[nodiscard]] ChatCaptchaState chatCaptchaState() const { return m_chatCaptchaState; }
    void setChatCaptchaState(ChatCaptchaState state) { m_chatCaptchaState = state; }
    void setSupportsCaptcha(bool v) { m_supportsCaptcha = v; }
    [[nodiscard]] bool supportsPreview() const { return m_supportsPreview; }
    void setSupportsPreview(bool v) { m_supportsPreview = v; }
    /// The text the peer has to send back while a challenge is out.
    [[nodiscard]] const QString& captchaChallenge() const { return m_captchaChallenge; }

    [[nodiscard]] ConnectingState connectingState() const { return m_connectingState; }
    void setConnectingState(ConnectingState state) { m_connectingState = state; }
    /// ed3k for this download source (ed3k §14.2). Pending with connectingState Ed3kHint
    /// waits for it; Failed then dials over eD2K, Preferred stays off eD2K.
    [[nodiscard]] Ed3kRoute ed3kRoute() const { return m_ed3kRoute; }
    void setEd3kRoute(Ed3kRoute route);
    /// A server callback for us failed or timed out: retry through the Kad buddy and mark
    /// the stored server/LowID stale (peer likely moved servers). True when a Kad callback
    /// went out. Not MFC: MFC never leaves the server path while on the same server.
    bool fallBackToKadCallback();
    /// The direct UDP callback of an upload slot timed out: ask over the next route (server,
    /// Kad buddy, NAT rendezvous). False when there is none. Not MFC; as aMule's upload queue.
    bool fallBackFromDirectCallback();
    /// Our OP_IPV6_CALLBACK_REQUEST for this source was refused (IPV6CB_REFUSED_* @p reason,
    /// 0 = timed out): skip it for this source for a while and try the next route now. False
    /// when no IPv6 callback was pending. Not MFC (ed2k-server#62).
    bool ipv6CallbackFailed(uint8 reason);

    [[nodiscard]] InfoPacketState infoPacketsReceived() const { return m_infoPacketsReceived; }
    void setInfoPacketsReceived(InfoPacketState state) { m_infoPacketsReceived = state; }

    // -- Protocol capability queries ----------------------------------------

    [[nodiscard]] bool isEmuleClient() const { return m_emuleProtocol || hashType() == static_cast<int>(ClientSoftware::eMule); }
    [[nodiscard]] bool extProtocolAvailable() const { return m_emuleProtocol; }
    [[nodiscard]] bool supportMultiPacket() const {
        return m_multiPacket && !m_testDisableMultiPacket;
    }
    [[nodiscard]] bool supportExtMultiPacket() const {
        return m_extMultiPacket && !m_testDisableMultiPacket;
    }
    [[nodiscard]] bool supportsLargeFiles() const { return m_supportsLargeFiles; }
    [[nodiscard]] bool supportsFileIdentifiers() const {
        return m_supportsFileIdent && !m_testDisableMultiPacket;
    }
    void setTestDisableMultiPacket(bool disable) { m_testDisableMultiPacket = disable; }
    /// How long a friend's browse request waits for the signature
    void setBrowseIdentWaitForTests(int ms) { m_browseIdentWaitMs = ms; }
    /// Peer understands OP_ASKSHAREDDIRS, i.e. its shares can be browsed per directory
    /// rather than as one flat list. Set from the hello for hybrids and eMule >= 0.28.
    [[nodiscard]] bool supportsSharedDirectories() const { return m_sharedDirectories; }
    void setSupportsSharedDirectories(bool v) { m_sharedDirectories = v; }
    [[nodiscard]] bool supportsUDP() const { return m_udpPort != 0 && m_udpVer != 0; }
    /// False for a peer that told us it does not let others browse its files.
    [[nodiscard]] bool viewSharedFilesSupport() const { return !m_noViewSharedFiles; }
    [[nodiscard]] bool supportsCryptLayer() const { return m_supportsCryptLayer; }
    [[nodiscard]] bool requestsCryptLayer() const { return m_requestsCryptLayer; }
    [[nodiscard]] bool requiresCryptLayer() const { return m_requiresCryptLayer; }
    /// True when this peer's obfuscation settings and ours cannot meet: it demands
    /// obfuscation we have switched off, or we demand it and the peer can't. MFC keeps
    /// the same test in TryToConnect (BaseClient.cpp:1300) and CheckAndAddSource
    /// (DownloadQueue.cpp:478), the latter also insisting on a user hash — the RC4 key
    /// seed — which is what @p requireHash adds.
    ///
    /// The flags are chained the way MFC's accessors are (requires implies requests
    /// implies supports); ours are raw members, and setConnectOptions() does not chain
    /// them either.
    [[nodiscard]] bool isCryptLayerIncompatible(bool requireHash) const;
    /// Our prefs require obfuscation (chained as MFC: supported + requested + required).
    [[nodiscard]] static bool weRequireCryptLayer();
    /// Same test on raw connect options (bit 0 supports, 1 requests, 2 requires), for a
    /// peer we have no client for yet, e.g. a Kad buddy offer.
    [[nodiscard]] static bool cryptOptionsIncompatible(uint8 connectOptions, bool hashMissing);
    /// A direct UDP callback needs a reachable Kad endpoint and a hash to address it
    /// with; without both the callback goes nowhere and we'd just stall on it.
    [[nodiscard]] bool supportsDirectUDPCallback() const
    {
        return m_directUDPCallback && hasValidHash() && m_kadPort != 0;
    }
    /// MFC CUpDownClient::SetDirectUDPCallbackSupport (used at
    /// srchybrid/ClientUDPSocket.cpp:391): a peer that just reached us *by* a direct
    /// callback cannot itself be direct-callbackable, so clear the flag rather than let a
    /// later dial attempt bounce off a route we know does not exist.
    void setDirectUDPCallbackSupport(bool v) { m_directUDPCallback = v; }
    [[nodiscard]] bool unicodeSupport() const { return m_unicodeSupport; }
    void setUnicodeSupport(bool v) { m_unicodeSupport = v; }

    [[nodiscard]] uint8 dataCompVer() const { return m_dataCompVer; }
    [[nodiscard]] uint8 udpVer() const { return m_udpVer; }
    /// Normally written only by hello parsing. The upload queue store sets it explicitly on
    /// a restored client: udpVer > 3 is what gates the part-status block in the OP_REASKACK
    /// reply (UploadQueue.cpp), i.e. whether a returning peer can see its queue rank again.
    void setUdpVer(uint8 v) { m_udpVer = v; }
    [[nodiscard]] uint8 sourceExchange1Ver() const { return m_sourceExchange1Ver; }
    void setSourceExchange1Ver(uint8 v) { m_sourceExchange1Ver = v; }
    [[nodiscard]] bool supportsSourceExchange2() const { return m_supportsSourceEx2; }
    void setSupportsSourceExchange2(bool s) { m_supportsSourceEx2 = s; }
    [[nodiscard]] uint8 extendedRequestsVer() const { return m_extendedRequestsVer; }
    /// Normally set by hello / EMULEINFO parsing. Explicit setter for the same reason
    /// setUdpVer() has one: it gates whether a peer's part status is parsed at all.
    void setExtendedRequestsVer(uint8 v) { m_extendedRequestsVer = v; }
    [[nodiscard]] uint8 acceptCommentVer() const { return m_acceptCommentVer; }
    [[nodiscard]] uint8 compatibleClient() const { return m_compatibleClient; }
    [[nodiscard]] uint8 kadVersion() const { return m_kadVersion; }
    void setKadVersion(uint8 v) { m_kadVersion = v; }
    [[nodiscard]] uint8 emuleVersion() const { return m_emuleVersion; }

    // Version fields — set by hello packet processing
    [[nodiscard]] uint32 clientVersion() const { return m_clientVersion; }
    void setEmuleVersion(uint8 v) { m_emuleVersion = v; }
    void setClientVersion(uint32 v) { m_clientVersion = v; }
    void setClientSoft(ClientSoftware s) { m_clientSoft = s; }
    void setCompatibleClient(uint8 v) { m_compatibleClient = v; }
    void setIsHybrid(bool v) { m_isHybrid = v; }
    void setIsMLDonkey(bool v) { m_isMLDonkey = v; }
    void setEmuleProtocol(bool v) { m_emuleProtocol = v; }

    /// Decode connect option bits from server callback or Kad.
    void setConnectOptions(uint8 options, bool encryption, bool callback);
    /// Crypt options + user hash a callback names for its requester (server 0x35 long form,
    /// Kad callback crypt fields). Another hash than the known one clears all crypt flags.
    void applyCallbackCrypt(uint8 options, const uint8* userHash);
    /// Crypt bits only (CONNECT_OPT_CRYPT_*); the callback bit stays as it is.
    void setCryptOptions(uint8 options)
    {
        m_supportsCryptLayer = (options & 0x01) != 0;
        m_requestsCryptLayer = (options & 0x02) != 0;
        m_requiresCryptLayer = (options & 0x04) != 0;
    }

    // -- Key methods (Phase 1, fully implemented) ---------------------------

    /// Detect client software type and build version string.
    /// Full port from MFC InitClientSoftwareVersion().
    void initClientSoftwareVersion();

    /// Rebuild the software string from a stored, already decoded clientVersion()
    /// (upload queue restore). initClientSoftwareVersion() alone would decode it twice.
    void restoreClientSoftwareVersion(uint32 clientVersion, uint8 emuleVersion, uint8 compatibleClient);

    /// Compare this client with another for duplicate detection.
    /// Full port from MFC CUpDownClient::Compare().
    [[nodiscard]] bool compare(const UpDownClient* other, bool ignoreUserHash = false) const;

    /// Reset protocol fields before processing a new hello packet.
    void clearHelloProperties();

    // -- Session tracking ---------------------------------------------------

    // m_curSessionUp / m_curSessionDown are BASELINE MARKERS, not counters: each holds the
    // running total as it stood when the session began, and the session figure is the
    // difference. MFC srchybrid/UpdownClient.h:254-263.
    //
    // Reading the marker back directly is the trap this port fell into — it compiles, it
    // looks like a counter, and it leaves sessionUp() at zero forever because nothing ever
    // writes m_curSessionUp. Anything that needs a running total wants transferredUp() /
    // transferredDown().

    [[nodiscard]] uint64 sessionUp() const { return m_transferredUp - m_curSessionUp; }
    void resetSessionUp()
    {
        m_curSessionUp = m_transferredUp;
        m_addedPayloadQueueSession = 0;
        m_curQueueSessionPayloadUp = 0;
        m_slotCarryMs = 0;
        m_slotCarryPayload = 0;
    }

    [[nodiscard]] uint64 sessionDown() const { return m_transferredDown - m_curSessionDown; }
    void resetSessionDown()
    {
        m_curSessionDown = m_transferredDown;
        m_curSessionPayloadDown = 0;
    }

    [[nodiscard]] uint64 sessionPayloadDown() const { return m_curSessionPayloadDown; }

    [[nodiscard]] uint64 queueSessionPayloadUp() const { return m_curQueueSessionPayloadUp; }
    void addQueueSessionPayloadUp(uint64 bytes) { m_curQueueSessionPayloadUp += bytes; }
    void resetQueueSessionPayloadUp() { m_curQueueSessionPayloadUp = 0; }

    /// Payload handed to the send buffers this slot session — MFC's
    /// GetQueueSessionUploadAdded() (srchybrid/UpdownClient.h:265).
    [[nodiscard]] uint64 queueSessionUploadAdded() const { return m_addedPayloadQueueSession; }
    void addQueueSessionUploadAdded(uint64 bytes) { m_addedPayloadQueueSession += bytes; }

    /// Payload sitting in the send buffers: queued minus actually sent. MFC subtracts the two
    /// unguarded (srchybrid/UpdownClient.h:266); the floor is kept here because the two
    /// counters advance on different ticks — the socket can report a flush before the queueing
    /// side has been credited — and an underflowed uint64 would read as multiple exabytes
    /// buffered, inverting every caller's test.
    [[nodiscard]] uint64 payloadInBuffer() const
    {
        return m_addedPayloadQueueSession > m_curQueueSessionPayloadUp
             ? m_addedPayloadQueueSession - m_curQueueSessionPayloadUp
             : 0;
    }

    /// Upload data held in RAM: queued on the socket plus read by the disk thread.
    [[nodiscard]] uint64 uploadBufferBytes() const { return payloadInBuffer() + m_blockReadBytesQueued; }
    /// RAM of this client object, its strings, part maps and block lists (estimate).
    [[nodiscard]] std::size_t memoryBytes() const;

    [[nodiscard]] uint64 transferredUp() const { return m_transferredUp; }
    [[nodiscard]] uint64 transferredDown() const { return m_transferredDown; }
    /// What it sent us of the file with eD2K hash @p fileHash this session (the Transfers
    /// row's Completed; transferredDown() counts all files, as Client Details shows). Not MFC.
    [[nodiscard]] uint64 fileDown(const uint8* fileHash) const;

    /// Average rates over the time spent in a slot with this client — transferred
    /// bytes / time spent Uploading or Downloading, the running slot included
    /// (MorphXT GetAvUpDatarate / GetAvDownDatarate). 0 below one second.
    [[nodiscard]] uint32 avgUpDatarate() const;
    [[nodiscard]] uint32 avgDownDatarate() const;

    // -- Chat / message counting --------------------------------------------

    [[nodiscard]] uint8 messagesReceived() const { return m_messagesReceived; }
    void incMessagesReceived() { if (m_messagesReceived < 255) ++m_messagesReceived; }

    [[nodiscard]] uint8 messagesSent() const { return m_messagesSent; }
    void incMessagesSent() { if (m_messagesSent < 255) ++m_messagesSent; }

    [[nodiscard]] bool isSpammer() const { return m_isSpammer; }
    /// Marking bans the peer; clearing lifts a ban that came from the mark
    /// (MFC CUpDownClient::SetSpammer).
    void setSpammer(bool v);

    [[nodiscard]] bool messageFiltered() const { return m_messageFiltered; }
    void setMessageFiltered(bool v) { m_messageFiltered = v; }

    // -- Upload tracking accessors ------------------------------------------

    [[nodiscard]] uint32 askedCount() const { return m_askedCount; }
    void setAskedCount(uint32 c) { m_askedCount = c; }
    void incAskedCount() { ++m_askedCount; }
    /// How often we asked this source for its file since it last gave us a slot
    /// (MFC GetAskedCountDown). askedCount() above is the other direction.
    [[nodiscard]] uint32 askedCountDown() const { return m_askedCountDown; }
    /// The files this source is also listed for (A4AF), for display.
    [[nodiscard]] const std::list<PartFile*>& otherRequests() const { return m_otherRequests; }

    [[nodiscard]] uint64 lastUpRequest() const { return m_lastUpRequest; }
    /// Also noted in the credits, see ClientCredits::setLastUpActivity().
    void setLastUpRequest(uint64 t);

    [[nodiscard]] uint32 slotNumber() const { return m_slotNumber; }
    void setSlotNumber(uint32 s) { m_slotNumber = s; }

    [[nodiscard]] const uint8* reqUpFileId() const { return m_reqUpFileId.data(); }
    void setReqUpFileId(const uint8* id);

    [[nodiscard]] uint32 upDatarate() const { return m_upDatarate; }
    /// Over the last 3 s, for per-file sums (upDatarate() is 10 s, for slot checks)
    [[nodiscard]] uint32 upDatarateRecent() const;

    [[nodiscard]] uint16 upPartCount() const { return m_upPartCount; }
    [[nodiscard]] const std::vector<uint8>& upPartStatus() const { return m_upPartStatus; }
    void setUpPartStatus(const std::vector<uint8>& status)
    {
        m_upPartStatus = status;
        m_upPartCount = static_cast<uint16>(status.size());
    }
    [[nodiscard]] uint16 upCompleteSourcesCount() const { return m_upCompleteSourcesCount; }
    void setUpCompleteSourcesCount(uint16 c) { m_upCompleteSourcesCount = c; }

    [[nodiscard]] bool collectionUploadSlot() const { return m_collectionUploadSlot; }
    void setCollectionUploadSlot(bool v) { m_collectionUploadSlot = v; }

    [[nodiscard]] uint32 getUpStartTimeDelay() const;

    /// Slot time and payload a resumed slot used before the restart (upload queue store).
    /// Set right after the grant; resetSessionUp() clears it with the next slot.
    void setSlotCarry(uint32 ms, uint64 payload)
    {
        m_slotCarryMs = ms;
        m_slotCarryPayload = payload;
    }
    [[nodiscard]] uint32 slotCarryMs() const { return m_slotCarryMs; }
    /// Slot age for the session limits: getUpStartTimeDelay() plus the carry. The slot's own
    /// age (stall checks, stats) stays getUpStartTimeDelay().
    [[nodiscard]] uint32 slotSessionAgeMs() const;
    /// queueSessionPayloadUp() plus the carry, for the session limits.
    [[nodiscard]] uint64 slotSessionPayloadUp() const { return m_curQueueSessionPayloadUp + m_slotCarryPayload; }

    // -- Download tracking accessors ----------------------------------------

    [[nodiscard]] PartFile* reqFile() const { return m_reqFile; }
    /// Blocks reserved in the file being left are given back to it first.
    void setReqFile(PartFile* f);

    [[nodiscard]] uint32 remoteQueueRank() const { return m_remoteQueueRank; }

    [[nodiscard]] bool remoteQueueFull() const { return m_remoteQueueFull; }
    void setRemoteQueueFull(bool v) { m_remoteQueueFull = v; }

    [[nodiscard]] bool completeSource() const { return m_completeSource; }
    [[nodiscard]] uint8 failedFileIdReqs() const { return m_failedFileIdReqs; }
    void setCompleteSource(bool v) { m_completeSource = v; }

    [[nodiscard]] uint16 partCount() const { return m_partCount; }
    [[nodiscard]] const QString& clientFilename() const { return m_clientFilename; }
    void setClientFilename(const QString& name) { m_clientFilename = name; }

    [[nodiscard]] uint32 downAskedCount() const { return m_downAskedCount; }
    void incDownAskedCount() { ++m_downAskedCount; }

    // -- Misc accessors -----------------------------------------------------

    /// MFC CUpDownClient::GetFriendSlot() (srchybrid/UploadClient.cpp:688-699) — not a plain
    /// getter: it reports false while crypto is available and the peer's identity is failed,
    /// needed or spoofed, so an impostor cannot keep a slot granted to the real friend.
    /// Every consumer of the flag reads it through here.
    [[nodiscard]] bool friendSlot() const;
    void setFriendSlot(bool v) { m_friendSlot = v; }

    [[nodiscard]] bool gplEvildoer() const { return m_gplEvildoer; }
    void setGPLEvildoer(bool v) { m_gplEvildoer = v; }

    /// specialdlp verdict, None when clean. Any hit cuts the queue score to a third.
    [[nodiscard]] LeecherCategory leecherCategory() const { return m_leecherCategory; }
    [[nodiscard]] const QString& leecherReason() const { return m_leecherReason; }

    // -- ClientAnalyzer (behaviour score, thePrefs.clientAnalyzer()) ----------
    /// Queue score factor in [0.01, 10]; 1 while switched off or without a hash.
    [[nodiscard]] float analyzerScore() const;
    /// The same factor, unset without a record; for display: no log line on a score band crossing.
    [[nodiscard]] std::optional<float> analyzerRecordScore() const;
    /// Why the analyzer score is low; empty if nothing or switched off.
    [[nodiscard]] QString analyzerReasons() const;
    /// It asked us for an upload (TCP or UDP reask); call before setLastUpRequest().
    void noteAnalyzerUploadRequest(uint64 now);
    /// An upload slot of it ended; @p delivered: something went out.
    void noteAnalyzerUploadSession(bool delivered);
    /// Failed upload sessions in a row: a slot only while it is connected.
    [[nodiscard]] bool analyzerWantsLiveSocket() const;
    /// It sent corrupt data: remembered for 60 days, banned on sight.
    void noteAnalyzerCorruptSender();

    [[nodiscard]] bool helloAnswerPending() const { return m_helloAnswerPending; }
    void setHelloAnswerPending(bool v) { m_helloAnswerPending = v; }

    /// True while this client's current socket was accepted rather than dialled.
    /// The inbound and outbound handshakes differ in ways connectionEstablished() and the
    /// OP_HELLO handler both have to know about: an accepted peer has already sent its
    /// hello (so we must not send one) and will never send us an OP_HELLOANSWER (so a
    /// deferred file request would never fire). Analogous to MFC's `bNewClient`
    /// (srchybrid/ListenSocket.cpp:237).
    [[nodiscard]] bool incomingConnection() const { return m_incomingConnection; }

    [[nodiscard]] bool addNextConnect() const { return m_addNextConnect; }
    void setAddNextConnect(bool v) { m_addNextConnect = v; }

    [[nodiscard]] uint16 lastPartAsked() const { return m_lastPartAsked; }
    void setLastPartAsked(uint16 p) { m_lastPartAsked = p; }

    [[nodiscard]] uint8 supportSecIdent() const { return m_supportSecIdent; }
    void setSupportSecIdent(uint8 v) { m_supportSecIdent = v; }

    [[nodiscard]] const QString& clientSoftwareStr() const { return m_clientSoftwareStr; }
    [[nodiscard]] const QString& modVersion() const { return m_modVersion; }
    void setModVersion(const QString& v) { m_modVersion = v; }

    /// eMuleQt peer: "eMule Qt x.y.z" modstring + MODMISC_HTTPCACHE in the hello. On the wire it
    /// stays eMule 0.70 (clientSoft() eMule) for 3rd parties; only lists/stats show it as eMuleQt.
    [[nodiscard]] bool isEmuleQt() const { return m_emuleQtVersion != 0; }
    /// maj<<16 | min<<8 | patch; 0 = not an eMuleQt
    [[nodiscard]] uint32 emuleQtVersion() const { return m_emuleQtVersion; }
    /// Software for lists/stats: "eMuleQt v0.7.33" for an eMuleQt, else clientSoftwareStr()
    [[nodiscard]] QString displaySoftwareStr() const;
    /// Packed version from an "eMule Qt 0.7.33" modstring; 0 for any other string
    [[nodiscard]] static uint32 parseEmuleQtModVersion(const QString& modVersion);

    [[nodiscard]] const QString& fileComment() const { return m_fileComment; }
    void setFileComment(const QString& c) { m_fileComment = c; }
    [[nodiscard]] uint8 fileRating() const { return m_fileRating; }
    void setFileRating(uint8 r) { m_fileRating = r; }
    [[nodiscard]] bool commentDirty() const { return m_commentDirty; }
    void setCommentDirty(bool v) { m_commentDirty = v; }

    [[nodiscard]] uint32 searchID() const { return m_searchID; }
    void setSearchID(uint32 id) { m_searchID = id; }

    [[nodiscard]] int fileListRequested() const { return m_fileListRequested; }
    void setFileListRequested(int v) { m_fileListRequested = v; }

    [[nodiscard]] uint16 showDR() const { return m_showDR; }
    void setShowDR(uint16 v) { m_showDR = v; }

    [[nodiscard]] bool sentCancelTransfer() const { return m_sentCancelTransfer; }

    [[nodiscard]] const std::vector<uint8>& partStatus() const { return m_partStatus; }

    // -- Source exchange timestamps -------------------------------------------

    [[nodiscard]] uint64 lastSourceRequestTime() const { return m_lastSourceRequest; }
    void setLastSourceRequestTime(uint64 t) { m_lastSourceRequest = t; }
    [[nodiscard]] uint64 lastSourceAnswerTime() const { return m_lastSourceAnswer; }
    void setLastSourceAnswerTime(uint64 t) { m_lastSourceAnswer = t; }
    [[nodiscard]] uint64 lastAskedForSourcesTime() const { return m_lastAskedForSources; }
    void setLastAskedForSourcesTime();

    // -- Debug strings ------------------------------------------------------

    [[nodiscard]] QString dbgGetClientInfo(bool formatIP = false) const;
    /// "ip:tcp (UDP p) 'name' soft" for Kad buddy log lines.
    [[nodiscard]] QString kadBuddyInfo() const;
    /// "'name' soft, ip, hash h" for the Leecher log tab.
    [[nodiscard]] QString leecherLogInfo() const;
    [[nodiscard]] QString dbgGetFullClientSoftVer() const;
    [[nodiscard]] static QString dbgGetUploadState(UploadState state);
    [[nodiscard]] static QString dbgGetDownloadState(DownloadState state);
    [[nodiscard]] static QString dbgGetKadState(KadState state);

    // Convenience overloads using current state
    [[nodiscard]] QString dbgGetUploadState() const { return dbgGetUploadState(m_uploadState); }
    [[nodiscard]] QString dbgGetDownloadState() const { return dbgGetDownloadState(m_downloadState); }
    [[nodiscard]] QString dbgGetKadState() const { return dbgGetKadState(m_kadState); }

    // -- Phase 2 — hello handshake ------------------------------------------

    /// Process an incoming OP_HELLO packet. Returns true if peer is eMule-compatible.
    bool processHelloPacket(const uint8* data, uint32 size);

    /// Process an incoming OP_HELLOANSWER packet. Returns true if peer is eMule-compatible.
    bool processHelloAnswer(const uint8* data, uint32 size);

    /// Send our OP_HELLO packet to the peer.
    virtual void sendHelloPacket();

    /// Send our OP_HELLOANSWER packet to the peer.
    void sendHelloAnswer();

    // -- Phase 2 — mule info exchange ---------------------------------------

    /// Send our eMule info packet. If answer=true, sends OP_EMULEINFOANSWER.
    void sendMuleInfoPacket(bool answer);

    /// Process an incoming eMule info packet.
    void processMuleInfoPacket(const uint8* data, uint32 size);

    /// Process an incoming file comment packet (OP_FILEDESC).
    void processMuleCommentPacket(const uint8* data, uint32 size);

    // -- Phase 2 — helpers --------------------------------------------------

    /// Send a packet via the client socket. Returns false if no socket.
    bool sendPacket(std::unique_ptr<Packet> packet, bool verifyConnection = false);

    /// True once the handshake is settled: MFC's !m_bHelloAnswerPending
    /// (srchybrid/BaseClient.cpp:2403).
    [[nodiscard]] bool checkHandshakeFinished() const;

    // -- Phase 3 — connection management ------------------------------------

    /// Reach this peer: a direct TCP dial when it is reachable, otherwise a callback.
    /// MFC CUpDownClient::TryToConnect (srchybrid/BaseClient.cpp:1238).
    ///
    /// @param ignoreMaxCon  push past the open-socket ceiling. MFC honours this
    ///                      (srchybrid/BaseClient.cpp:1290) and passes it from every caller
    ///                      that has already committed to the connection — an upload slot
    ///                      just allocated, a Kad probe, an answered callback.
    /// @param noCallbacks   direct TCP only; fail rather than degrade into a server or Kad
    ///                      callback. MFC's bNoCallbacks, passed true from the Kad
    ///                      firewall-check and buddy dials (srchybrid/ClientList.cpp:490,
    ///                      :535), where a callback would answer a question we did not ask.
    ///
    /// Note there is deliberately no re-ask throttle here, unlike the download path's
    /// askForDownload(): MFC's lives in AskForDownload and every other caller is urgent by
    /// construction. Having it here silently refused upload-slot dials, chat, and Kad.
    virtual bool tryToConnect(bool ignoreMaxCon = false, bool noCallbacks = false);
    virtual void connectionEstablished();

    /// The three post-hello actions from MFC's ConnectionEstablished
    /// (BaseClient.cpp:1550-1573): the pending re-ask, the upload-slot activation,
    /// and the deferred shared-file-list request.
    ///
    /// This is the other half of connectionEstablished(), split out because the two
    /// run at different moments in this port. MFC calls ConnectionEstablished() only
    /// once the hello exchange has happened (ListenSocket.cpp:229 for OP_HELLOANSWER,
    /// :280 for OP_HELLO, BaseClient.cpp:1278 for a socket that was already up),
    /// whereas connectionEstablished() here is wired to the socket's connected signal
    /// — it runs as soon as TCP is up, which is where it sends OP_HELLO. Running these
    /// three blocks there would put OP_ACCEPTUPLOADREQ and OP_ASKSHAREDFILES on the
    /// wire before our own hello, and would fire the file-list request a second time
    /// when the hello answer arrived. So this is invoked from MFC's three real trigger
    /// points instead.
    void onHandshakeCompleted();

    /// Bootstrap Kad off a peer that just told us its Kad port (MFC
    /// ListenSocket.cpp:289-290, :866, :1057). Must run AFTER the hello has been
    /// parsed — clearHelloProperties() zeroes m_kadPort and m_kadVersion.
    void maybeBootstrapKadFromPeer();

    virtual bool disconnected(const QString& reason, bool fromSocket = false);
    /// Detach m_socket: cut its signals and back-pointer, and with @p destroy also
    /// unregister and safeDelete() it. MFC BaseClient.cpp:1204-1208.
    void releaseSocket(bool destroy);
    /// Open the socket and dial m_connectAddress, or, with @p transport, run it over that
    /// stream (a QUIC NAT-T link) instead of TCP.
    void connect(std::shared_ptr<StreamTransport> transport = {});
    /// A NAT-T transport to this peer is up: carry the eD2K session over it.
    /// False when a socket is already connected (the transport is closed).
    bool connectOverTransport(std::shared_ptr<StreamTransport> transport);
    virtual void onSocketConnected(int errorCode);

    /// Wire signal connections for an incoming (already-accepted) socket.
    /// Mirrors the signal wiring in connect() but skips connectToHost/encryption.
    void wireIncomingSocket(ClientReqSocket* socket);

    // -- Phase 3 — protocol utility -----------------------------------------

    void requestSharedFileList();
    void processSharedFileList(const uint8* data, uint32 size, const QString& dir = {},
                               bool directoryAnswer = false);
    void processEmuleQueueRank(const uint8* data, uint32 size);
    void processEdonkeyQueueRank(const uint8* data, uint32 size);
    void checkQueueRankFlood();
    void resetFileStatusInfo();
    void onInfoPacketsReceived();
    /// Any ban, upload-only included: gates the upload queue and slots.
    [[nodiscard]] bool isBanned() const;
    /// Full ban only: also no download source. Anti-leecher bans are upload-only.
    [[nodiscard]] bool isFullyBanned() const;
    void checkFailedFileIdReqs(const uint8* fileHash);
    void sendPublicIPRequest();
    void processPublicIPAnswer(const uint8* data, uint32 size);
    /// OP_CHANGE_CLIENT_IP — the peer's new public IPv6, 16 raw bytes, no tag wrapper.
    /// Reachable from both protocol dispatchers; see the opcode comment in Opcodes.h.
    void processChangeClientIP(const uint8* data, uint32 size);
    /// A peer telling us it moved to another server, and what ID it got there.
    /// MFC ListenSocket.cpp:604.
    void processChangeClientID(const uint8* data, uint32 size);
    void sendSharedDirectories();
    bool safeConnectAndSendPacket(std::unique_ptr<Packet> packet);
    [[nodiscard]] bool isObfuscatedConnectionEstablished() const;
    [[nodiscard]] bool shouldReceiveCryptUDPPackets() const;
    [[nodiscard]] uint8 getUnicodeSupport() const;
    /// Virtual so a transport that is not plain ed2k can say so — HttpCacheClient
    /// appends its own marker, the way MFC's PeerCache appended " Cache".
    [[nodiscard]] virtual QString downloadStateDisplayString() const;
    [[nodiscard]] QString uploadStateDisplayString() const;
    /// The same as a token for the GUI, which owns the wording; see uploadWait().
    [[nodiscard]] QString uploadStateToken() const;
    /// Why a slot moves nothing, shown in place of Transferring/Standby.
    enum class UpSlotWait {
        None,
        Request,   ///< all sent data acked, no request open for kWaitRequestShowMs (MFC IDS_US_STALLEDW4BR)
        Ack        ///< sent data sat unacked for kUnackedStuckMs: not reaching the peer
    };
    [[nodiscard]] UpSlotWait uploadWait() const;
    /// uploadWait() as an IPC token: "", "Request" or "Ack".
    [[nodiscard]] QString uploadWaitToken() const;
    /// Debounce: a healthy peer asks for the next block within an RTT of the last one.
    static constexpr uint32 kWaitRequestShowMs = 3'000;

    // -- Phase 3 — secure identity ------------------------------------------

    void sendPublicKeyPacket();
    void sendSignaturePacket();
    void processPublicKeyPacket(const uint8* data, uint32 size);
    void processSignaturePacket(const uint8* data, uint32 size);
    void sendSecIdentStatePacket();
    void processSecIdentStatePacket(const uint8* data, uint32 size);
    [[nodiscard]] bool hasPassedSecureIdent(bool passIfUnavailable) const;

    // -- Phase 3 — chat -----------------------------------------------------

    void processChatMessage(SafeMemFile& data, uint32 length);
    void sendChatMessage(const QString& message);
    void processCaptchaRequest(SafeMemFile& data);
    void processCaptchaReqRes(uint8 status);

    // -- Phase 3 — preview --------------------------------------------------

    /// Ask the peer for preview frames of @p file, dialling if need be. False when a
    /// request is already pending or the peer cannot be reached.
    bool sendPreviewRequest(const AbstractFile& file);
    /// @p fileHash null = "no such file" (zero hash on the wire). @p pngFrames may be empty.
    void sendPreviewAnswer(const uint8* fileHash, const std::vector<QByteArray>& pngFrames);
    void processPreviewReq(const uint8* data, uint32 size);
    void processPreviewAnswer(const uint8* data, uint32 size);

    // -- Phase 3 — firewall -------------------------------------------------

    void sendFirewallCheckUDPRequest();
    void processFirewallCheckUDPRequest(SafeMemFile& data);
    void processKadFwTcpCheckAck();
    /// Its count: only for a peer from outside that we asked, once.
    static void countKadFwTcpCheckAck(const Address& peer);

    // -- Phase 3 — HTTP Cache ------------------------------------------------

    /// Route one OP_HTTPCACHE packet to HttpCacheManager. Kept as a thin hop so
    /// UpDownClient stays free of cache state: the manager owns every decision,
    /// this only supplies "which peer said it".
    void processHttpCachePacket(const uint8* data, uint32 size);

    // -- Phase 3 — buddy / callback -----------------------------------------

    void processCallbackPacket(const uint8* data, uint32 size);
    void processReaskCallbackTCP(const uint8* data, uint32 size);
    void processBuddyPing();
    void processBuddyPong();
    /// OP_BUDDYCLAIM: claim (we serve) or its answer (we claimed). See ClientList::takeBuddyOffer.
    void processBuddyClaim(const uint8* data, uint32 size);
    /// Send OP_BUDDYCLAIM CLAIM with our buddy ID (~KadID). False without Kad prefs.
    bool sendBuddyClaim();
    [[nodiscard]] bool allowIncomingBuddyPingPong() const;
    [[nodiscard]] bool sendBuddyPingPong() const;
    void setLastBuddyPingPongTime();
    /// Not MFC (10 min): a NAT or VPN gateway that forgets idle TCP after 5 min cut the buddy
    /// link unnoticed (#388). Above the 3-min limit of every receiver; a stock buddy answers
    /// every fourth ping (16 min), inside ClientReqSocket::kBuddySilenceLimitMs.
    static constexpr uint64 kBuddyPingIntervalMs = 4 * 60 * 1000;
    /// The stamp is the next allowed time of our own ping. For tests.
    void setNextBuddyPingPongTime(uint64 tick) { m_lastBuddyPingPongTime = tick; }
    /// Tick of the last incoming ping we answered. For tests: a new client accepts none for 3 min.
    void setLastIncomingBuddyPingTime(uint64 tick) { m_lastIncomingBuddyPing = tick; }

    /// A firewalled node we relay for (we are its buddy), as opposed to
    /// ClientList::getBuddy(), the buddy we use ourselves. Cleared with the Kad state.
    [[nodiscard]] bool isServedBuddy() const { return m_servedBuddy; }
    void setServedBuddy(bool val) { m_servedBuddy = val; }
    /// Served buddy: source of its latest Kad UDP packet to us (FINDBUDDY_REQ or refresh).
    /// Per client, kept apart from the hello's Kad port, which a NAT does not keep.
    [[nodiscard]] const Address& servedUdpAddress() const { return m_servedUdpAddr; }
    [[nodiscard]] uint16 servedUdpPort() const { return m_servedUdpPort; }
    void setServedUdpSeen(const Address& addr, uint16 port) { m_servedUdpAddr = addr; m_servedUdpPort = port; }
    /// Served buddy: what its latest refresh carries for requesters (KadBuddyNatPath::servedBlock).
    [[nodiscard]] const QByteArray& servedBlock() const { return m_servedBlock; }
    void setServedBlock(const QByteArray& block) { m_servedBlock = block; }
    /// Charges `bytes` relayed to this served buddy; false (nothing charged) when they
    /// would pass the per-minute byte budget.
    [[nodiscard]] bool allowBuddyRelay(uint32 bytes);
    /// Served buddy: bytes relayed to it in its current minute.
    [[nodiscard]] uint32 buddyRelayBytesUsed() const;
    /// Served buddy: fewer than kCallbacksPerSenderPerMin KADEMLIA_CALLBACK_REQ from
    /// @p senderIp relayed to it this minute. noteCallbackRelayed() records one.
    /// Not MFC; aMule allows 1 (#1809).
    [[nodiscard]] bool callbackSenderUnderLimit(uint32 senderIp) const;
    void noteCallbackRelayed(uint32 senderIp);
    /// Served buddy that held its link for a while without one ping and nothing relayed:
    /// the slot did it no good (aMule #1809 run 7: re-links every few minutes).
    [[nodiscard]] bool servedBuddyLinkWasSilent() const;

    /// Our buddy came from an ExtSX offer claimed over TCP (OP_BUDDYCLAIM), not a Kad
    /// FINDBUDDY_RES. Cleared with the Kad state.
    [[nodiscard]] bool buddyViaClaim() const { return m_buddyViaClaim; }
    void setBuddyViaClaim(bool v) { m_buddyViaClaim = v; }
    /// Kad port of our lost claimed buddy: dialled to claim it again, sent once the hello
    /// is done. 0 = none. See ClientList::reclaimLostBuddy().
    [[nodiscard]] uint16 reclaimBuddyPort() const { return m_reclaimBuddyPort; }
    void setReclaimBuddyPort(uint16 port) { m_reclaimBuddyPort = port; }

    // -- Phase 3 — upload (UploadClient.cpp) --------------------------------

    /// The score a friend holding the friend slot gets, flat — MFC returns 0x0FFFFFFF
    /// (srchybrid/UploadClient.cpp:200) so every such client ties and outranks the queue.
    ///
    /// Scaled into this class's millisecond base rather than transcribed literally. MFC's
    /// constant is unreachable *in seconds*; here an ordinary Very-High-priority client at a
    /// 10x credit ratio passes 0x0FFFFFFF after a few hours of waiting, so the raw value
    /// would quietly stop being the guarantee it is in MFC. The IPC layer's /1000 renders
    /// this back as MFC's exact number in Client Details. (Spelled out rather than via
    /// SEC2MS, which would drag utils/Opcodes.h into this very widely included header.)
    static constexpr uint64 kFriendSlotScore = 0x0FFFFFFFull * 1000ull;
    /// Lane offset of queueScore(): above any normal score, below the friend slot.
    static constexpr uint64 kPowerShareLane = kFriendSlotScore / 2;
    /// Lane of a client that gave its slot to PowerShare: next in line, above PowerShare.
    static constexpr uint64 kPreemptedLane = kFriendSlotScore / 4 * 3;
    /// Score bonus for a file whose all-time upload is below this share of its size.
    static constexpr double kUnderServedRatio = 0.5;
    static constexpr double kUnderServedBonus = 50'000.0;   // 50 points as displayed

    /// Queue score — higher wins the next upload slot.
    ///
    /// 64-bit where MFC's is 32-bit, and deliberately so: MFC's base value is in *seconds*
    /// (srchybrid/UploadClient.cpp:225 divides by SEC2MS(1.0f)) while this one is in
    /// milliseconds, so the products run ~1000x hotter. Clamping them back into uint32 tied
    /// every client past ~6.6 h of waiting at UINT32_MAX, and slot selection silently
    /// degraded to insertion order.
    ///
    /// @param sysValue       drop a peer we cannot reach right now to 0 — see
    ///                       isReachableForSlot(). Pass it when comparing against a client
    ///                       that already holds a slot, never for plain queue ranking:
    ///                       MFC's findBestClientInQueue() equivalent uses score(false) and
    ///                       handles reachability itself, because a Low-ID peer must keep
    ///                       its rank while it waits for its own reconnect.
    /// @param isDownloading  MFC's sense — this peer is downloading *from us*, so pass
    ///                       isUploadingToPeer(), never isDownloadingFromPeer(). It selects a
    ///                       base value frozen at the moment the slot went live, so a client
    ///                       that already holds one cannot outgrow the queue behind it.
    /// @param onlyBaseValue  fixed base and no file priority, i.e. the credit ratio alone —
    ///                       MFC's "Rating" figure as opposed to its "Score".
    virtual uint64 score(bool sysValue = false, bool isDownloading = false,
                         bool onlyBaseValue = false) const;
    /// score(), with requesters of PowerShare files ranked ahead of all others. What slots
    /// are handed out by; score() is what is shown and what ends sessions.
    [[nodiscard]] uint64 queueScore(bool sysValue = false) const;
    /// It asks for a PowerShare file and is not punished as a leecher. A friend slot is a
    /// lane of its own.
    [[nodiscard]] bool inPowerShareLane() const;
    /// It lost its slot to a PowerShare client: top of the queue, and its next slot is
    /// not taken for PowerShare again. Over with that slot.
    [[nodiscard]] bool slotPreempted() const { return m_slotPreempted; }
    void setSlotPreempted(bool val) { m_slotPreempted = val; }
    [[nodiscard]] float getCombinedFilePrioAndCredit() const;
    bool processExtendedInfo(SafeMemFile& data, KnownFile* file);
    void setUploadFileID(KnownFile* newReqFile);
    void addReqBlock(Requested_Block_Struct* reqBlock);
    /// Hand pending block requests to the disk thread while the send buffer has room.
    void startBlockReads();
    void updateUploadingStatisticsData();
    void sendOutOfPartReqsAndAddToWaitingQueue();
    /// Tell the peer its slot is over, once per slot. False if it was told already.
    bool sendOutOfPartReqs();

    /// What an upload slot is doing, for the queue's dead-slot check.
    enum class UpSlotActivity {
        Busy,      ///< data is asked for and moving, the slot is still warming up,
                   ///< or it waits on our disk read (up to kDiskWaitMaxMs)
        Idle,      ///< the peer has asked for nothing: no request, nothing buffered or unacked, no read pending
        Stalled    ///< data is waiting to go out and none has for the whole rate window,
                   ///< or sent data has sat unacked for kUnackedStuckMs
    };
    /// @param slotAgeMs  getUpStartTimeDelay(); passed in so a test can pick it.
    [[nodiscard]] UpSlotActivity upSlotActivity(uint32 slotAgeMs) const;
    static constexpr uint32 kUpSlotWarmupMs = 30'000;
    /// Unacked bytes that have not gone down for this long are not reaching the peer
    /// (e.g. a PMTU black hole on its path, emule-qt#58).
    static constexpr uint32 kUnackedStuckMs = 120'000;
    /// A slot whose only lack is our own disk read stays Busy this long: a drive
    /// stalling is no fault of the peer's. Past it, a hung drive counts as stalled.
    static constexpr uint32 kDiskWaitMaxMs = 120'000;
    /// Sample the upload socket's unacked bytes; called per slot from UploadQueue::process().
    /// @p curTick is passed in so a test can move time.
    void noteSendBacklog(uint64 curTick);
    /// One line on how the slot went: requests asked/accepted/served, last request and
    /// block ages, buffered and unacked bytes. For the verbose slot-end log (emule-qt#58).
    [[nodiscard]] QString upSlotDebugInfo() const;
    /// Freeze upSlotDebugInfo() before the socket and rate are gone (disconnect path).
    void noteUpSlotSocketGone();
    void flushSendBlocks();
    /// Move a block whose data is ready from the request queue to the head of the done list.
    /// False when it is no longer pending (flushed with an ended slot).
    bool markBlockDone(const uint8* fileId, uint64 startOffset, uint64 endOffset);
    /// A queued read failed but may succeed again: hand the block back to startBlockReads().
    bool requeueBlockRead(const uint8* fileId, uint64 startOffset, uint64 endOffset);
    /// The block's packets were handed to the socket. It counts as delivered once the sent
    /// payload passes what was queued up to here. Feeds ClientList::repeatChunks.
    void noteBlockQueuedForSend(const uint8* fileId, uint64 fileSize, uint64 startOffset,
                                uint64 endOffset);
    void sendHashsetPacket(const uint8* data, uint32 size, bool fileIdentifiers);
    void sendRankingInfo();
    void sendCommentInfo(const KnownFile* file);
    void addRequestCount(const uint8* fileID);
    void unBan();
    /// durationMs 0 = CLIENTBANTIME (2 h). uploadOnly: no uploads, still a download source.
    void ban(const QString& reason = {}, uint64 durationMs = 0, bool uploadOnly = false);
    /// Record one abuse strike against this peer's ADDRESS and ban on the second.
    /// Shared by every flood detector; the counter survives this object's destruction,
    /// so reconnecting does not wipe a strike. See ClientList::trackBadRequest.
    void registerBadRequest(const QString& reason);
    [[nodiscard]] uint64 waitStartTime() const;
    [[nodiscard]] uint32 getWaitTimeDelay() const;
    void setWaitStartTime();
    /// Rebase this client's queue position onto the live tick clock — see
    /// ClientCredits::restoreWaitStartTime(). Upload queue store load path only.
    void restoreWaitStartTime(uint32 elapsedMs);
    void clearWaitStartTime();
    /// See ClientCredits::restartStaleWait(); call before setLastUpRequest().
    void restartStaleWait();
    [[nodiscard]] EMSocket* getFileUploadSocket() const;
    [[nodiscard]] bool isUpPartAvailable(uint32 part) const;
    [[nodiscard]] KnownFile* uploadFile() const { return m_uploadFile; }
    /// Blocks this peer has asked us to send whose data is not queued yet. Together with
    /// doneBlocks() it is everything requested this slot; HttpCacheManager reads both to
    /// learn which part the peer is actually pulling.
    [[nodiscard]] const std::list<Requested_Block_Struct*>& blockRequests() const
    {
        return m_blockRequests;
    }
    /// The last kMaxDoneBlocks blocks sent this slot, newest first.
    [[nodiscard]] const std::list<Requested_Block_Struct*>& doneBlocks() const
    {
        return m_doneBlocks;
    }
    /// Byte ranges sent this slot, merged and sorted; ends as in Requested_Block_Struct.
    /// Unlike doneBlocks() it is not capped, so the Obtained Parts bar keeps every sent block.
    [[nodiscard]] const std::vector<std::pair<uint64, uint64>>& sentRanges() const
    {
        return m_sentRanges;
    }

    // -- Phase 3 — download (DownloadClient.cpp) ----------------------------

    virtual bool askForDownload();
    virtual void sendFileRequest();
    void sendStartupLoadReq();
    void processFileInfo(SafeMemFile& data, PartFile* file);
    void processFileStatus(bool udpPacket, SafeMemFile& data, PartFile* file);
    void processHashSet(const uint8* data, uint32 size, bool fileIdentifiers);
    void processAcceptUpload();
    bool addRequestForAnotherFile(PartFile* file);
    void clearDownloadBlockRequests();
    /// @p maxPending: most blocks asked and not yet in; -1 = 3 × @p blockCount
    void createBlockRequests(int blockCount, int maxPending = -1);
    virtual void sendBlockRequests();
    virtual void processBlockPacket(const uint8* data, uint32 size,
                                    bool packed, bool i64Offsets);
    void processBlockPacketWithValidation(const uint8* data, uint32 size,
                                          bool packed, bool i64Offsets);
    virtual void sendCancelTransfer();
    /// Inflate one compressed-part packet into *unzipped, growing it up to what the
    /// requested block can still hold. Public for tests.
    int unzip(Pending_Block_Struct* block, const uint8* zipped, uint32 lenZipped,
              uint8** unzipped, uint32* lenUnzipped, int recursion = 0);
    void startDownload();
    void sendHashSetRequest();
    [[nodiscard]] uint32 calculateDownloadRate();
    [[nodiscard]] uint32 downDatarate() const { return m_downDatarate; }
    /// Normally measured by calculateDownloadRate(); settable for tests.
    void setDownDatarate(uint32 bytesPerSec) { m_downDatarate = bytesPerSec; }
    virtual void checkDownloadTimeout();

    /// Call before leaving Downloading because the *peer* ended the session (out of
    /// part requests, silence, a drop, junk). One that carried less than a block is a
    /// failed session; the second within kFruitlessWindowMs starts a pause during
    /// which the source is not asked and an accept is turned down. Sessions we end
    /// ourselves never count. No ban, no dead-listing.
    /// With a valid user hash the record is kept in ClientList::fruitlessSessions, so
    /// it survives a reconnect and a second pause becomes a quarantine.
    void noteDownloadSessionEndedByPeer();
    [[nodiscard]] bool isDownloadCoolingDown() const;
    /// Milliseconds the source is still held back, 0 if it may be asked.
    [[nodiscard]] uint64 downloadCooldownLeft(uint64 curTick) const;
    static constexpr uint32 kFruitlessWindowMs = 5 * 60 * 1000;
    static constexpr uint32 kDownloadCooldownMs = 3 * 60 * 1000;
    /// Block packets that match nothing we asked for, within kUnmatchedWindowMs,
    /// before the transfer is cancelled.
    static constexpr uint32 kMaxUnmatchedPackets = 32;
    static constexpr uint32 kUnmatchedWindowMs = 15 * 1000;
    [[nodiscard]] uint16 availablePartCount() const;
    [[nodiscard]] bool isPartAvailable(uint32 part) const;
    void setRemoteQueueRank(uint32 rank, bool updateDisplay = false);
    /// A TCP file re-ask we owe this peer but deliberately delayed — MFC's
    /// m_bReaskPending. Set only by askForDownload()'s two LowID paths (it is already on
    /// our upload queue, or neither side can call the other); consumed by
    /// connectionEstablished() / onHandshakeCompleted(), which then send the request.
    [[nodiscard]] bool reaskPending() const { return m_reaskPending; }
    void setReaskPending(bool v) { m_reaskPending = v; }
    /// A UDP file re-ask datagram is in flight — MFC's m_bUDPPending / UDPPacketPending().
    /// A distinct flag from reaskPending(): sharing one made udpReaskForDownload()
    /// early-return forever on a source that askForDownload() had merely delayed.
    [[nodiscard]] bool udpPacketPending() const { return m_udpPending; }
    void setUdpPacketPending(bool v) { m_udpPending = v; }
    void udpReaskACK(uint16 newQR);
    void udpReaskFNF();
    void udpReaskQueueFull();
    void udpReaskForDownload();
    [[nodiscard]] bool isSourceRequestAllowed() const;
    [[nodiscard]] bool isSourceRequestAllowed(PartFile* partFile,
                                              bool sourceExchangeCheck = false) const;
    [[nodiscard]] bool isValidSource() const;
    bool swapToAnotherFile(const QString& reason, bool ignoreNoNeeded,
                           bool ignoreSuspensions, bool removeCompletely,
                           PartFile* toFile = nullptr, bool allowSame = true,
                           bool isAboutToAsk = false);
    void dontSwapTo(PartFile* file);
    /// Drop per-file swap/reask stamps of a file leaving the queue (address may be reused)
    void forgetPartFile(const PartFile* file);
    void removeFileFromOtherLists(PartFile* file);
    /// Drop every A4AF link, on this side and on each file's.
    void removeFromAllOtherLists();
    [[nodiscard]] std::size_t otherRequestCount() const { return m_otherRequests.size(); }
    /// Asked for another file too, wanted or not (either A4AF list).
    [[nodiscard]] bool hasOtherFiles() const { return !m_otherRequests.empty() || !m_otherNoNeeded.empty(); }
    /// This file is one we asked the peer for and it had nothing we need (A4AF row text).
    [[nodiscard]] bool isInNoNeededList(const PartFile* file) const;
    [[nodiscard]] bool isSwapSuspended(const PartFile* file,
                                       bool allowShortReaskTime = false,
                                       bool fileIsNNP = false) const;
    /// How long a swap to @p file still waits, ms (0: free). @p byStamp: the "don't swap"
    /// stamp outlasts the re-ask window (A4AF row tooltip).
    [[nodiscard]] uint64 swapBlockLeft(const PartFile* file, bool allowShortReaskTime,
                                       bool fileIsNNP, bool* byStamp = nullptr) const;
    /// A manual A4AF swap: the first re-ask on the new file survives the peer closing
    /// the connection unanswered (disconnected()). Not MFC.
    void grantManualSwapGrace() { m_manualSwapGrace = true; }
    [[nodiscard]] uint32 timeUntilReask() const;
    /// @param allowShortReaskTime use MIN_REQUESTTIME instead of FILEREASKTIME, as MFC
    ///        does for a source we hold no conversation with.
    /// @param useGivenNNP, givenNNP the caller knows whether @p file is a no-needed-parts
    ///        file for this source (it is being judged before it is in either list)
    [[nodiscard]] uint32 timeUntilReask(const PartFile* file, bool allowShortReaskTime = false,
                                        bool useGivenNNP = false, bool givenNNP = false) const;
    /// Tick of the last connect attempt — MFC's GetLastTriedToConnectTime(). Seeded to
    /// 20 minutes in the past by the constructor, so a brand-new source is dialable.
    [[nodiscard]] uint64 lastTriedToConnect() const { return m_lastTriedToConnect; }
    /// MFC SetLastTriedToConnectTime() — stamps the 20-minute re-dial window.
    void setLastTriedToConnectNow();
    [[nodiscard]] uint64 lastAskedTime(const PartFile* file = nullptr) const;
    void setLastAskedTime();
    void updateDisplayedInfo(bool force = false);

    // -- Source exchange -------------------------------------------------------

    void processRequestSources(const uint8* data, uint32 size);   // v1
    void processAnswerSources(const uint8* data, uint32 size);    // v1
    void processRequestSources2(const uint8* data, uint32 size);  // v2
    void processAnswerSources2(const uint8* data, uint32 size);   // v2

    // AICH
    /// Bit 0 of the hello's 3-bit AICH field is "supports AICH"; the other two are
    /// version bits, so `> 0` also accepted peers that had only set those.
    /// MFC srchybrid/UpdownClient.h:396.
    [[nodiscard]] bool isSupportingAICH() const { return (m_supportsAICH & 0x01) != 0; }
    [[nodiscard]] const AICHHash* reqFileAICHHash() const;
    /// Remember the AICH root hash this peer reports for the file it is downloading.
    /// MFC SetReqFileAICHHash().
    void setReqFileAICHHash(const AICHHash& hash);
    /// Forget it again. MFC SetReqFileAICHHash(NULL), used when its recovery answer
    /// failed so the next draw cannot land on the same peer.
    void clearReqFileAICHHash();
    [[nodiscard]] bool isAICHReqPending() const { return m_aichRequested; }
    void setAICHReqPending(bool pending) { m_aichRequested = pending; }
    void sendAICHRequest(PartFile* forFile, uint16 part);
    void processAICHAnswer(const uint8* data, uint32 size);
    void processAICHRequest(const uint8* data, uint32 size);
    /// Take in the AICH root hash this peer reports for @p file. Exactly one of @p data
    /// (read 20 bytes from it) and @p aichHash is given; a null @p file means read the
    /// file hash from @p data first. MFC DownloadClient.cpp:2140.
    void processAICHFileHash(SafeMemFile* data, PartFile* file, const AICHHash* aichHash);

    [[nodiscard]] virtual bool isEd2kClient() const { return true; }
    [[nodiscard]] bool isUrlClient() const { return !isEd2kClient(); }

    [[nodiscard]] const std::list<Pending_Block_Struct*>& pendingBlocks() const { return m_pendingBlocks; }
    [[nodiscard]] uint64 lastBlockOffset() const { return m_lastBlockOffset; }

signals:
    void uploadStateChanged(UploadState newState);
    void downloadStateChanged(DownloadState newState);
    void chatMessageReceived(const QString& fromUser, const QString& message);
    /// A shared-file answer landed in the peer's search tab @p searchID; @p first:
    /// the first one of this request (one answer comes per directory).
    void sharedFileListReceived(const QByteArray& userHash,
                                const QString& userName,
                                uint32 searchID, bool first);
    void captchaRequestReceived(const QString& fromUser, const QImage& captchaImage);
    /// The peer's verdict on the captcha answer we sent.
    void captchaResultReceived(const QString& fromUser, bool solved);
    /// The answer to sendPreviewRequest(); @p images is empty when the peer had
    /// nothing to show or went away first.
    void previewAnswerReceived(const std::array<uint8, 16>& fileHash,
                               const std::vector<QImage>& images);
    void chatStateChanged();
    void updateDisplayedInfoRequested();

private slots:
    void onExtPacketReceived(const uint8* data, uint32 size, uint8 opcode);
    void onPacketForClient(const uint8* data, uint32 size, uint8 opcode, uint8 protocol);
    void onHelloReceived(const uint8* data, uint32 size, uint8 opcode);
    void onFileRequestReceived(const uint8* data, uint32 size, uint8 opcode);
    void onUploadRequestReceived(const uint8* data, uint32 size);

protected:
    void accumulateDownBytes(uint32 bytes) { m_downDataRateMS += bytes; }
    /// file bytes sent since the last call: upDatarate() / upDatarateRecent() samples
    void addUpRateSample(uint32 sentBytesFile, uint64 curTick);
    /// Credit payload bytes that did not arrive as ed2k block packets — the HTTP
    /// paths write into the part file themselves, so processBlockPacket's own
    /// accounting never runs for them.
    void addPayloadDown(uint64 bytes);
    /// Books @p bytes to m_reqFile's fileDown().
    void addFileDown(uint64 bytes);

    // -- HTTP sources (MFC CUrlClient, CUpDownClient::ProcessHttpBlockPacket) ---
    /// A web server holds the whole file: mark every part available.
    void markAsCompleteHttpSource(const PartFile* file);
    /// Reserve up to a part's worth of blocks and merge the contiguous run into one
    /// inclusive byte range; the rest is given back. False when nothing is needed.
    /// A complete server gets the largest free gap instead (PartFile::getNextHttpRange).
    bool reserveHttpRange(uint64& start, uint64& end);
    static constexpr uint64 kHttpRangeSecs = 60;      // one range lasts about this long
    static constexpr uint64 kHttpRangeMaxParts = 16;  // ~148 MB per request at most
    /// Write body bytes that belong at file offset @p pos into the reserved blocks.
    /// Returns the bytes consumed; fewer than @p size means no block wanted the rest.
    uint32 writeHttpData(uint64 pos, const uint8* data, uint32 size);

private:
    /// ed3k Kad seed hook for a peer with a valid hash (bootstrap.md §1 source 4).
    void maybeSeedEd3kFromPeer();
    /// ed3k §14.2: offer an Untried source's user hash to ed3k. @p wait: eD2K dial waits.
    /// True: an ed3k attempt runs (route Pending).
    bool offerEd3kHint(bool wait);
    /// eD2K reached the peer (hello / UDP re-ask answer): a hard ed3k failure older than
    /// ED3K_RETRY_AFTER is tried again, then the hint is offered (eD2K goes on alongside).
    void offerEd3kAfterEd2k();
    /// Fill a missing buddy address from the Kad routing table. True when one is known.
    bool resolveBuddyAddress();
    /// Send KADEMLIA_CALLBACK_REQ to the known buddy. Needs a buddy address and m_reqFile.
    void sendKadCallback();
    void sendKadCallbackCrypt(const kad::callbackcrypt::Fields& ours);
    /// Kad callback crypt fields (kademlia/KadCallbackCrypt.h), target side
    void processKadCallbackCrypt(const Address& requester, const uint8* control, uint32 size);
    /// OP_CALLBACK / 0xAD requester address: vetted, never ourselves. Null when refused.
    [[nodiscard]] static Address vetKadCallbackTarget(uint32 ipHost, uint16 tcpPort);
    static void dialKadCallbackRequester(const Address& target, uint16 tcpPort,
                                         const kad::callbackcrypt::Fields* fields, bool redial);
    /// canCallBackForSlot() without the direct UDP route.
    [[nodiscard]] bool relayedCallbackAvailable() const;
    /// Stored server/LowID already failed a server callback (see fallBackToKadCallback).
    [[nodiscard]] bool serverCallbackKnownStale() const;
    /// Buddy callback failed: wait in WaitCallbackKad for the next pointer candidate.
    /// False if the pointer route has none to give.
    bool rerouteViaPointer();
    /// @p buddyIP network order, 0 = no candidate left.
    void onPointerResolved(const std::array<uint8, 16>& fileHash, uint32 buddyIP,
                           uint16 buddyPort, const std::array<uint8, 16>& buddyID);
    /// Dead after an attempt: dead list, out of the file's sources.
    void dropAsDeadSource();

    /// Hash, address, ID or a port changed: the download we are a source of files us
    /// under them, so it has to hear. Every writer of those members ends here.
    void sourceIdentityChanged();
    /// The cross-connection record, or null without a valid hash / a client list.
    [[nodiscard]] FruitlessSessionLedger* fruitlessLedger() const;
    /// User name, or address:port when the peer has not said hello yet.
    [[nodiscard]] QString statusName() const;
    void init();

    // -- Phase 2 — hello/muleInfo internals ---------------------------------
    bool processHelloTypePacket(SafeMemFile& data);
    void sendHelloTypePacket(SafeMemFile& data);
    void checkForGPLEvildoer();

    // -- Anti-leecher (specialdlp, eMule Xtreme DLP port) --------------------
    /// An unknown hello tag; first suspect tag wins. Xtreme ProcessUnknownHelloTag.
    void processUnknownHelloTag(const Tag& tag, QString& reason, bool& md4Found) const;
    /// An unknown emule-info tag. Xtreme ProcessUnknownInfoTag.
    void processUnknownInfoTag(const Tag& tag, QString& reason) const;
    /// After a hello / emule-info: tag verdicts first, then testLeecher().
    void runAntiLeecher(const QString& tagReason, bool md4Tag);
    /// Mod string, user hash and user name checks. Xtreme TestLeecher.
    void testLeecher();
    /// True when the first chat message of a non-friend is DLP spam (peer then banned).
    bool checkDlpChatSpam(const QString& message);
    void banLeecher(const QString& reason, LeecherCategory category);
    void clearLeecher();

    // -- ClientAnalyzer -------------------------------------------------------
    /// The record to change, nullptr while switched off or without a hash. The stored one
    /// once the identity is proven (or the peer cannot prove it), else a session copy, so
    /// a hash thief cannot spoil the owner's record (ClientAnalyzer CTempCAList).
    AnalyzerRecord* analyzerRecord();
    [[nodiscard]] const AnalyzerRecord* analyzerRecordView() const;
    /// We download from it: on its queue or in a slot.
    [[nodiscard]] bool analyzerHasSomethingForUs() const;
    /// Sets or clears a sticky flag, logs a change.
    void analyzerFlag(uint32 flag, bool set, const QString& detail = {});
    /// Counts a chat spam; logs it when no DLP ban does.
    void noteAnalyzerSpam(const QString& reason);
    /// Complete source asking for the same file, or a complete part status in its request.
    void checkAnalyzerFileFaker();
    /// After a hello: a corrupt data sender of the last 60 days is banned.
    void checkAnalyzerCorruptSender();

    // -- Phase 3 — shared file browse handlers --------------------------------
    void processAskSharedFiles();
    void processAskSharedDirs();
    void processAskSharedFilesDir(const uint8* data, uint32 size);

    /// May this peer see our shared files (list and previews)? Friends only: it must also
    /// prove its hash, or anyone sending a friend's hash could look. Not MFC.
    enum class BrowseRight : uint8 { Denied, Allowed, Pending };
    [[nodiscard]] BrowseRight browseRight() const;
    /// Keep a request that came before the peer's signature; answered by answerHeldBrowseRequests().
    void holdBrowseRequest(uint8 opcode, const uint8* data, uint32 size);
    void answerHeldBrowseRequests();
    void processSharedDirsAnswer(const uint8* data, uint32 size);
    void processSharedFilesDirAnswer(const uint8* data, uint32 size);
    void writeOfferedFile(SafeMemFile& out, KnownFile& file) const;
    void requestHashSetOrUploadSlot(PartFile* file);
    /// Strings go out in the peer's encoding (MFC GetUnicodeSupport()).
    [[nodiscard]] UTF8Mode peerStringMode() const;
    void processSharedDenied();

    // -- Phase 3 — upload-side packet handlers --------------------------------
    void processRequestParts(const uint8* data, uint32 size, bool i64Offsets);
    void processSetReqFileID(const uint8* data, uint32 size);
    void processRequestFileName(const uint8* data, uint32 size);
    void processMultiPacketExt2(const uint8* data, uint32 size);
    void processMultiPacketLegacy(const uint8* data, uint32 size, bool hasFileSize);
    void processMultiPacketAnswer(const uint8* data, uint32 size);
    void processMultiPacketAnswerLegacy(const uint8* data, uint32 size);

    /// Rate-limit and answer a source request, whatever opcode carried it: the standalone
    /// OP_REQUESTSOURCES/OP_REQUESTSOURCES2, or the same two as multipacket sub-opcodes.
    /// MFC ListenSocket.cpp:996-1028 served all of them from one code path; keeping one
    /// here is what stops the standalone and bundled forms from drifting apart.
    void answerSourceRequest(KnownFile* file, uint8 requestedVersion, uint16 requestedOptions);

    /// Part status + complete-source count after the hash of a UDP reask, gated on the
    /// peer's UDP version. MFC DownloadClient.cpp:1361-1369.
    void writeReaskFileInfo(SafeMemFile& data) const;

    // Helpers for upload-side file lookup
    KnownFile* findUploadFile(const uint8* fileHash) const;
    void sendFileNotFound(const uint8* fileHash);
    void sendFileStatus(const uint8* fileHash, KnownFile* file);

    /// Answer a standalone OP_AICHFILEHASHREQ with our AICH root hash for that file.
    /// MFC ListenSocket.cpp:1545.
    void processAICHFileHashRequest(const uint8* data, uint32 size);
    /// Consider a peer that just asked us for @p file as a source for it, when it is a
    /// multi-part download of ours with room left. MFC's CheckAndAddKnownSource sites.
    void maybeAddAsPassiveSource(KnownFile* file);
    /// Answer an OP_AICHREQUEST with real recovery data when we can. False means the
    /// caller owes the peer the empty "cannot serve" answer.
    /// True: the answer follows once a worker has read the set (a refusal if it cannot).
    bool canServeAICHRecovery(const uint8* fileHash, uint16 part, const AICHHash& masterHash);
    /// The 16-byte hash alone: "asked, cannot serve".
    void sendAICHRefusal(const uint8* fileHash);
    static constexpr int kMaxAICHAnswersPending = 4;
    static constexpr int kMaxAICHAnswersQueued = 64;   ///< of all peers, also those gone since
    int m_aichAnswersPending = 0;

    // -- Phase 3 — private helpers ------------------------------------------
    int filePrioAsNumber() const;
    void clearPendingBlockRequest(const Pending_Block_Struct* pending);
    /// A player waits (PartFile::playerWindow): blocks reserved but never asked, outside
    /// @p window, go back to the file
    void dropUnsentBlocksOutside(const Gap& window);
    bool doSwap(PartFile* swapTo, bool removeCompletely, const QString& reason);
    bool swapToRightFile(PartFile* swapTo, PartFile* curFile, bool ignoreSuspensions,
                         bool swapToIsNNP, bool curFileIsNNP,
                         bool& wasSkippedDueToSrcExch,
                         bool aggressiveSwapping = false);
    bool recentlySwappedForSourceExchange() const;
    void setSwapForSourceExchangeTick();

    [[nodiscard]] bool expectsSourcesFor(const PartFile* file) const;

    // Chat helpers
    void sendChatPacket(const QString& message);
    void sendCaptchaChallenge(const QString& message);
    [[nodiscard]] static QString generateCaptchaText();
    [[nodiscard]] static QImage generateCaptchaImage(const QString& text);

    // -----------------------------------------------------------------------
    // Member variables (~180+, mapped from MFC CUpDownClient)
    // -----------------------------------------------------------------------

    // -- Identity -----------------------------------------------------------
    std::array<uint8, 16> m_userHash{};
    std::optional<std::array<uint8, 16>> m_kadRouteHash;   ///< setKadRouteHash()
    uint32 m_kadPointerSourceIP = 0;                        ///< setKadPointerSource()
    Ed3kRoute m_ed3kRoute = Ed3kRoute::Untried;
    uint64 m_ed3kFailedAt = 0;   ///< tick of a hard ed3k failure; 0: none / no derived hash
    QString m_username;
    uint32 m_userIDHybrid = 0;
    Address m_connectAddress;
    Address m_ipv4BeforeIPv6Dial;   ///< a LowID source's IPv4 endpoint while we try its IPv6
    Address m_userAddress;
    uint16 m_userPort = 0;
    Address m_serverAddress;
    uint16 m_serverPort = 0;
    uint16 m_udpPort = 0;
    uint16 m_kadPort = 0;
    Address m_servedUdpAddr;         // served buddy: last seen UDP source
    uint16 m_servedUdpPort = 0;
    QByteArray m_servedBlock;
    Address m_buddyAddress;
    uint16 m_buddyPort = 0;
    std::array<uint8, 16> m_buddyID{};
    bool m_buddyIDValid = false;
    bool m_buddyIDRelayable = false;
    bool m_connectedOnce = false;
    bool m_heldForBuddyClaim = false;
    Address m_userIPv6;              // peer's advertised public IPv6
    Address m_helloIPv6;             // IPv6 of the peer's last hello over IPv6
    Address m_buddyIPv6;             // serving buddy's public IPv6

    // -- Protocol version ---------------------------------------------------
    uint32 m_clientVersion = 0;
    uint8 m_emuleVersion = 0;
    uint8 m_dataCompVer = 0;
    uint8 m_udpVer = 0;
    uint8 m_sourceExchange1Ver = 0;
    uint8 m_extendedRequestsVer = 0;
    uint8 m_acceptCommentVer = 0;
    uint8 m_compatibleClient = 0;
    uint8 m_kadVersion = 0;
    bool m_emuleProtocol = false;
    bool m_isHybrid = false;
    bool m_isMLDonkey = false;
    bool m_multiPacket = false;
    bool m_unicodeSupport = false;

    // -- State machines -----------------------------------------------------
    ClientSoftware m_clientSoft = ClientSoftware::Unknown;
    UploadState m_uploadState = UploadState::None;
    uint64 m_callbackSlotSince = 0;      // Connecting by callback since; see callbackSlotSince()
    bool m_skipDirectCallback = false;   // set during fallBackFromDirectCallback()'s dial
    DownloadState m_downloadState = DownloadState::None;
    ChatState m_chatState = ChatState::None;
    KadState m_kadState = KadState::None;
    std::time_t m_kadStateSince = 0;
    SecureIdentState m_secureIdentState = SecureIdentState::Unavailable;
    SourceFrom m_sourceFrom = SourceFrom::Server;
    ChatCaptchaState m_chatCaptchaState = ChatCaptchaState::None;
    ConnectingState m_connectingState = ConnectingState::None;
    // Server, port and LowID of the last failed server callback; while unchanged the
    // server path is skipped in favour of the Kad buddy.
    Address m_staleCallbackServer;
    uint16 m_staleCallbackServerPort = 0;
    uint32 m_staleCallbackUserID = 0;
    // No OP_IPV6_CALLBACK_REQUEST for this source before this tick (a refusal or timeout).
    uint64 m_ipv6CallbackSkipUntil = 0;
    InfoPacketState m_infoPacketsReceived = InfoPacketState::None;

    // -- Upload tracking ----------------------------------------------------
    uint64 m_transferredUp = 0;
    uint64 m_curSessionUp = 0;
    uint64 m_curQueueSessionPayloadUp = 0;
    uint64 m_addedPayloadQueueSession = 0;
    uint32 m_slotCarryMs = 0;          ///< setSlotCarry()
    uint64 m_slotCarryPayload = 0;
    uint64 m_uploadTime = 0;
    uint64 m_upTotalTime = 0;      ///< ms in finished Uploading sessions
    uint64 m_lastUpRequest = 0;
    uint32 m_askedCount = 0;
    uint32 m_askedCountDown = 0;
    uint32 m_slotNumber = 0;
    std::array<uint8, 16> m_reqUpFileId{};   // upload side only; downloads ask with m_reqFile's hash
    std::vector<uint8> m_upPartStatus;
    uint16 m_upPartCount = 0;
    uint16 m_upCompleteSourcesCount = 0;
    uint32 m_upDatarate = 0;
    uint64 m_sumForAvgUpDataRate = 0;
    std::deque<TransferredData> m_averageUDR;
    bool m_collectionUploadSlot = false;

    // -- Download tracking --------------------------------------------------
    PartFile* m_reqFile = nullptr;
    uint64 m_transferredDown = 0;
    std::map<std::array<uint8, 16>, uint64> m_fileDown;   ///< by eD2K file hash, fileDown()
    uint64 m_curSessionDown = 0;
    uint64 m_curSessionPayloadDown = 0;
    uint64 m_lastBlockOffset = UINT64_MAX;
    uint64 m_downStartTime = 0;
    uint64 m_downTotalTime = 0;    ///< ms in finished Downloading sessions
    uint64 m_lastBlockReceived = 0;
    uint32 m_downAskedCount = 0;
    uint32 m_remoteQueueRank = 0;
    uint32 m_downDatarate = 0;
    uint32 m_downDataRateMS = 0;
    uint64 m_sumForAvgDownDataRate = 0;
    std::deque<TransferredData> m_averageDDR;
    std::vector<uint8> m_partStatus;
    uint16 m_partCount = 0;
    bool m_remoteQueueFull = false;
    bool m_completeSource = false;
    bool m_reaskPending = false;
    bool m_udpPending = false;
    bool m_transferredDownMini = false;
    uint64 m_fruitlessSessionTick = 0;   // 0: no failed session on record
    uint64 m_downloadCooldownUntil = 0;
    uint32 m_unmatchedPackets = 0;
    uint64 m_unmatchedWindowStart = 0;
    /// Blocks we stopped waiting for while the peer may still be sending them (the
    /// loser of an endgame race); their packets are not the peer's fault.
    struct AbandonedBlock {
        uint64 start = 0;
        uint64 end = 0;
        uint64 tick = 0;
    };
    std::vector<AbandonedBlock> m_abandonedBlocks;
    /// File data of the live socket into the TCP / QUIC statistics.
    void countFileData(uint64 bytes, bool upload);
    /// True when @p offset lies in a block given up in the last kUnmatchedWindowMs.
    [[nodiscard]] bool isInAbandonedBlock(uint64 offset);
    uint32 m_totalUDPPackets = 0;
    uint32 m_failedUDPPackets = 0;
    QString m_clientFilename;

    // -- Capability flags (converted from MFC bitfields) --------------------
    bool m_hashsetRequestingMD4 = false;
    bool m_sharedDirectories = false;
    bool m_sentCancelTransfer = false;
    bool m_noViewSharedFiles = false;
    bool m_supportsPreview = false;
    bool m_previewReqPending = false;
    bool m_previewAnsPending = false;
    std::array<uint8, 16> m_previewReqHash{};   // file of the pending request
    bool m_isSpammer = false;
    bool m_messageFiltered = false;
    bool m_peerCache = false;
    bool m_queueRankPending = false;
    bool m_needOurPublicIP = false;
    bool m_aichRequested = false;
    bool m_sentOutOfPartReqs = false;
    bool m_slotPreempted = false;
    bool m_supportsLargeFiles = false;
    bool m_extMultiPacket = false;
    bool m_requestsCryptLayer = false;
    bool m_supportsCryptLayer = false;
    bool m_requiresCryptLayer = false;
    bool m_supportsSourceEx2 = false;
    bool m_supportsCaptcha = false;
    bool m_directUDPCallback = false;
    bool m_supportsFileIdent = false;
    bool m_countedTcp = false;          // in RouteCensus as transferred with, per transport
    bool m_countedQuic = false;
    bool m_supportsIPv6 = false;        // peer set CT_MOD_MISCOPTIONS bit 2
    bool m_openIPv6 = false;            // peer has a reachable public IPv6
    bool m_supportsExtendedXS = false;  // peer set CT_MOD_MISCOPTIONS bit 0
    bool m_supportsExtSXSkipTags = false; // peer set CT_MOD_MISCOPTIONS bit 5
    bool m_supportsHttpCache = false;   // peer set CT_MOD_MISCOPTIONS bit 10
    bool m_supportsNatTQuic = false;    // peer set CT_MOD_MISCOPTIONS bit 4
    bool m_relaysKadCallbackCrypt = false; // peer set CT_MOD_MISCOPTIONS bit 12
    bool m_sendIPPending = false;       // owe this peer an OP_CHANGE_CLIENT_IP
    bool m_hashsetRequestingAICH = false;
    bool m_testDisableMultiPacket = false;

    // -- Multi-bit fields (from MFC bitfields > 1 bit) ----------------------
    uint8 m_unaskQueueRankRecv = 0;    // was :2
    uint8 m_failedFileIdReqs = 0;       // was :4
    uint8 m_supportsAICH = 0;           // was :3

    // -- Pointers -----------------------------------------------------------
    EMSocket* m_socket = nullptr;
    ClientCredits* m_credits = nullptr;
    /// The AICH root hash *this peer* reports for m_reqFile — MFC's m_pReqFileAICHHash.
    /// Not our own: comparing the file's hash against itself, which is what the port did,
    /// made every AICH-capable source look like it agreed with us.
    std::unique_ptr<AICHHash> m_reqFileAICHHash;
    Friend* m_friend = nullptr;

    // -- Timestamps ---------------------------------------------------------
    Address m_lastSignatureAddress;
    uint64 m_lastSourceRequest = 0;
    uint64 m_lastSourceAnswer = 0;
    uint64 m_lastAskedForSources = 0;
    uint64 m_lastBuddyPingPongTime = 0;   ///< next time we may ping
    uint64 m_lastIncomingBuddyPing = 0;   ///< last incoming ping answered; own 3-min limit
    bool m_servedBuddy = false;
    uint64 m_buddyRelayWindowStart = 0;
    uint32 m_buddyRelayBytes = 0;
    MinuteGate<uint32> m_callbackSenders;  ///< served: callback senders of the last minute
    bool m_buddyPingHeard = false;         ///< served: pinged on this link
    bool m_buddyLinkRelayed = false;       ///< served: something relayed on this link
    bool m_buddyViaClaim = false;
    uint16 m_reclaimBuddyPort = 0;
    uint64 m_lastRefreshedDLDisplay = 0;
    uint64 m_lastRefreshedULDisplay = 0;
    uint32 m_randomUpdateWait = 0;
    uint64 m_lastTriedToConnect = 0;
    uint64 m_lastSwapForSourceExchangeTick = 0;

    // -- Chat / Comment -----------------------------------------------------
    QString m_fileComment;
    uint8 m_fileRating = 0;
    uint8 m_messagesReceived = 0;
    uint8 m_messagesSent = 0;
    uint8 m_captchasSent = 0;

    // -- URL download -------------------------------------------------------
    uint64 m_reqStart = 0;
    uint64 m_reqEnd = 0;
    uint64 m_urlStartPos = UINT64_MAX;

    /// Ask the next queued shared directory, keeping kSharedDirsInFlight out.
    void askNextSharedDirs();

    // -- Misc ---------------------------------------------------------------
    uint32 m_searchID = 0;
    int m_fileListRequested = 0;
    bool m_sharedListShown = false;         // this request's first answer was announced
    /// Directories of an OP_ASKSHAREDDIRSANS not asked yet: asked a few at a
    /// time as answers come, so a long list floods neither side
    std::deque<QString> m_sharedDirsToAsk;
    /// Browse and preview requests (opcode, payload) waiting for the peer's signature
    std::vector<std::pair<uint8, QByteArray>> m_heldBrowseRequests;
    bool m_browseIdentTimedOut = false;     // no signature in time on this connection
    int m_browseIdentWaitMs = 15'000;
    bool m_dialedPlain = false;             // last outgoing dial had no obfuscation
    bool m_browseObfuscatedDial = false;    // next dial: obfuscated browse retry
    /// 0xAD fields of a requester that takes no plain link, while our plain dial to it is
    /// unanswered: dialled again with them once it closes. Not MFC.
    std::unique_ptr<kad::callbackcrypt::Fields> m_callbackCryptRetry;
    uint8 m_supportSecIdent = 0;
    bool m_friendSlot = false;
    bool m_commentDirty = false;
    bool m_gplEvildoer = false;
    LeecherCategory m_leecherCategory = LeecherCategory::None;
    bool m_uploadOnlyBan = false;   ///< last ban() was upload-only; for isFullyBanned() w/o address
    QString m_leecherReason;
    std::unique_ptr<AnalyzerRecord> m_analyzerSession;   ///< until the identity is proven
    mutable bool m_analyzerPenalized = false;   ///< score band last logged, per session
    QString m_dlpCheckedSoftware;   ///< software + mod last checked; recheck on change
    QString m_dlpCheckedName;       ///< user name last checked; recheck on change
    QString m_ghostModReason;       ///< from the last hello; empty = clean
    QString m_ghostModInfoReason;   ///< from the last OP_EMULEINFO; empty = clean
    uint32 m_helloEmuleVersion = 0; ///< raw CT_EMULE_VERSION of the last hello, 0 if none
    bool m_helloAnswerPending = false;
    bool m_pendingFileRequest = false;
    bool m_incomingConnection = false;
    /// An OP_HELLO was parsed on this object: later ones never merge it into a known client
    bool m_helloSeen = false;
    bool m_addNextConnect = false;
    bool m_sourceExchangeSwapped = false;
    bool m_secIdentSent = false;
    QString m_pendingChatMessage;
    uint16 m_lastPartAsked = UINT16_MAX;
    uint16 m_showDR = 0;
    QString m_clientSoftwareStr;
    QString m_modVersion;
    const uint64 m_rowId = RowSerial::next();
    uint32 m_emuleQtVersion = 0;    // see isEmuleQt(), 0 = not an eMuleQt
    QString m_helloInfo;
    QString m_captchaChallenge;
    QString m_captchaPendingMsg;

    // -- Phase 3 — new member variables -------------------------------------

    // Download block management
    std::list<Pending_Block_Struct*> m_pendingBlocks;

    // Upload file request tracking
    std::list<Requested_File_Struct*> m_requestedFiles;

    // A4AF (Ask for Another File) lists
    std::list<PartFile*> m_otherRequests;
    std::list<PartFile*> m_otherNoNeeded;

    // Swap suspension tracking
    struct FileStamp { PartFile* file = nullptr; uint64 timestamp = 0; };
    std::list<FileStamp> m_dontSwap;
    bool m_manualSwapGrace = false;   ///< grantManualSwapGrace()

    // Per-file reask times
    std::unordered_map<const PartFile*, uint64> m_fileReaskTimes;

    // Packets queued before connection established
    std::list<std::unique_ptr<Packet>> m_waitingPackets;

    // Upload file pointer (typed)
    KnownFile* m_uploadFile = nullptr;

    // Upload block queue
    std::list<Requested_Block_Struct*> m_blockRequests;
    std::list<Requested_Block_Struct*> m_doneBlocks;
    std::vector<std::pair<uint64, uint64>> m_sentRanges;  // all of m_doneBlocks ever, merged
    std::array<uint8, 16> m_sentRangesFileId{};           // file m_sentRanges belongs to
    uint64 m_blockReadBytesQueued = 0;      // bytes of m_blockRequests the disk thread holds
    uint64 m_readWaitSinceTick = 0;         // reads out, none back since; 0: none out
    // Slot diagnostics for upSlotDebugInfo(); reset by flushSendBlocks()
    uint32 m_slotBlocksAsked = 0;           // block requests received while Uploading
    uint32 m_slotBlocksAccepted = 0;        // ... that were queued (not dup or dropped)
    uint32 m_slotBlocksServed = 0;          // blocks whose packets went to the socket
    uint64 m_slotLastRequestTick = 0;
    uint64 m_slotLastServedTick = 0;
    uint64 m_slotLastBacklog = 0;           // unacked bytes at the last noteSendBacklog()
    uint64 m_slotAckProgressTick = 0;       // last time unacked went down or was 0
    uint32 m_slotUnackedStuckMs = 0;        // time since then, while unacked > 0
    uint64 m_slotNoRequestSinceTick = 0;    // all acked, nothing asked or queued since; 0: busy
    uint64 m_slotNoRequestMs = 0;           // time since then, as of the last noteSendBacklog()
    std::optional<QString> m_upSlotInfoAtSocketGone;   // upSlotDebugInfo() before the socket went
    // Blocks on the socket not yet sent in full, oldest first. sentMark is
    // m_addedPayloadQueueSession right after the block was queued.
    struct UnconfirmedSend {
        std::array<uint8, 16> fileId{};
        uint64 fileSize = 0;
        uint64 start = 0;
        uint64 end = 0;
        uint64 sentMark = 0;
    };
    std::deque<UnconfirmedSend> m_unconfirmedSends;
    static constexpr size_t kMaxUnconfirmedSends = 256;
    /// Credit blocks the socket has sent in full to ClientList::repeatChunks.
    void confirmSentBlocks();
    /// Merge a sent block into m_sentRanges; a block of another file starts over.
    void noteSentRange(const Requested_Block_Struct& block);
    /// The peer asks for a part it already got from us kMaxDeliveries times in full.
    [[nodiscard]] bool isRepeatChunkRequest(const Requested_Block_Struct& block) const;
    static constexpr size_t kMaxPendingBlockRequests = 1024;
    // Not MFC, which keeps every block of the slot and walks them all per request.
    // A duplicate request can only repeat a block still in flight; peers keep at most
    // some 24 of those, and anything older is a real re-download.
    static constexpr size_t kMaxDoneBlocks = 64;
    static constexpr uint64 kMaxUploadBufferBytes = 8ull * 1024 * 1024;
    // MFC UploadDiskIOThread.cpp:42 — above this a slot buffers five blocks, not one.
    static constexpr uint32 BIGBUFFER_MINDATARATE = 75 * 1024;
};

} // namespace eMule
