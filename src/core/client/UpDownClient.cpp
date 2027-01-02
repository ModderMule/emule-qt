#include "pch.h"
/// @file UpDownClient.cpp
/// @brief UpDownClient implementation — identity, state, Compare, version, handshake,
///        connection management, secure identity, chat, preview, firewall.
///
/// Ported from MFC srchybrid/BaseClient.cpp + DownloadClient.cpp.

#include "client/UpDownClient.h"
#include "media/FrameGrabThread.h"
#include "client/ClientCensus.h"
#include "stats/RouteCensus.h"
#include "client/ClientCredits.h"
#include "client/ClientList.h"
#include "client/DeadSourceList.h"
#include "client/DlpLoader.h"
#include "app/AppContext.h"
#include "crypto/AICHHashSet.h"
#include "files/KnownFile.h"
#include "files/PartFile.h"
#include "httpcache/HttpCacheManager.h"
#include "files/SharedFileList.h"
#include "friends/Friend.h"
#include "friends/FriendList.h"
#include "ipfilter/IPFilter.h"
#include "kademlia/KadCallbackCrypt.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadFirewallTester.h"
#include "kademlia/KadIO.h"
#include "kademlia/KadLog.h"
#include "kademlia/KadPointerRoute.h"
#include "kademlia/KadPrefs.h"
#include "kademlia/KadRoutingZone.h"
#include "kademlia/KadSearch.h"
#include "kademlia/KadSearchManager.h"
#include "kademlia/KadUDPListener.h"
#include "net/ClientReqSocket.h"
#include "net/ClientUDPSocket.h"
#include "net/ListenSocket.h"
#include "net/Packet.h"
#include "net/natt/NatRendezvous.h"
#include "prefs/Preferences.h"
#include "protocol/Tag.h"
#include "search/SearchFile.h"
#include "search/SearchList.h"
#include "server/Server.h"
#include "server/ServerConnect.h"
#include "server/ServerList.h"
#include "net/PeerVetting.h"
#include "transfer/DownloadQueue.h"
#include "stats/Statistics.h"
#include "transfer/UploadQueue.h"
#include "utils/TimeUtils.h"

#include "utils/Exceptions.h"
#include "utils/Log.h"
#include "utils/ArgStr.h"

#include <QBuffer>
#include <QRegularExpression>
#include <QCoreApplication>
#include <QCborArray>
#include <QCborMap>
#include <QImage>
#include <QThreadPool>
#include <QTimer>
#include <QPointer>
#include <QImageReader>
#include <QRandomGenerator>

#include <algorithm>
#include <span>
#include <ctime>
#include <utility>




namespace eMule {

// ===========================================================================
// Construction / Destruction
// ===========================================================================

UpDownClient::UpDownClient(QObject* parent)
    : QObject(parent)
{
    init();
}

UpDownClient::UpDownClient(uint16 port, uint32 userId, uint32 serverIP,
                           uint16 serverPort, PartFile* reqFile,
                           bool ed2kID, QObject* parent)
    : QObject(parent)
    , m_reqFile(reqFile)
{
    init();

    m_userPort = port;

    // Convert ED2K user ID to hybrid format if needed
    m_userIDHybrid = (ed2kID && !isLowID(userId)) ? ntohl(userId) : userId;

    // For high-ID clients, set the connect IP
    if (!hasLowID())
        m_connectAddress = Address::fromNetworkOrder(ed2kID ? userId : ntohl(userId));

    m_serverAddress = Address::fromNetworkOrder(serverIP);
    m_serverPort = serverPort;
}

UpDownClient::~UpDownClient()
{
    // An AICH recovery request dies with us — hand the part to another source rather
    // than letting it sit unanswered for ever. MFC srchybrid/BaseClient.cpp:262-267.
    if (m_aichRequested) {
        m_aichRequested = false;
        AICHRecoveryHashSet::clientAICHRequestFailed(this);
    }

    // Break the friend link from this side, so the friend entry is not left pointing at a
    // destroyed client — and, since setLinkedClient() takes the slot flag back with it, so
    // the friend keeps its slot for when it reconnects. MFC srchybrid/BaseClient.cpp:269-273.
    if (Friend* f = friendPtr()) {
        // A dial in flight ends here; the report must not touch this client, which is
        // already inside its own destructor. MFC srchybrid/BaseClient.cpp:269-272.
        if (f->isTryingToConnect())
            f->updateFriendConnectionState(FriendConnectReport::Deleted);
        f->setLinkedClient(nullptr);
    }
    m_friend = nullptr;

    // Clear rate data
    m_averageUDR.clear();
    m_averageDDR.clear();
    m_upPartStatus.clear();
    m_partStatus.clear();

    // Clean up pending block requests
    clearDownloadBlockRequests();

    // Clean up upload block requests
    flushSendBlocks();

    // Clean up requested files list
    for (auto* req : m_requestedFiles)
        delete req;
    m_requestedFiles.clear();

    // Clean up waiting packets
    m_waitingPackets.clear();

    // Leave the file's source list. No swap: a client that is going away must not be
    // filed as a source of another file.
    if (m_reqFile) {
        m_reqFile->removeSource(this);
        m_reqFile = nullptr;
    }
    // Never leave this client in another file's A4AF list.
    removeFromAllOtherLists();

    // Remove from upload file
    if (m_uploadFile) {
        m_uploadFile->removeUploadingClient(this);
        m_uploadFile = nullptr;
    }

    // Do NOT delete socket — ownership is external
    m_socket = nullptr;
}

// ===========================================================================
// init() — matches MFC CUpDownClient::Init() (BaseClient.cpp:101-260)
// ===========================================================================

void UpDownClient::init()
{
    m_credits = nullptr;
    m_friend = nullptr;
    m_lastPartAsked = UINT16_MAX;
    m_addNextConnect = false;

    // If socket existed we would get peer IP here, but Phase 1 has no socket
    m_userAddress = Address();
    m_connectAddress = Address();

    m_serverAddress = Address();
    m_userIDHybrid = 0;
    m_userPort = 0;
    m_serverPort = 0;
    m_clientVersion = 0;

    m_emuleVersion = 0;
    m_dataCompVer = 0;
    m_emuleProtocol = false;
    m_isHybrid = false;

    m_username.clear();
    md4clr(m_userHash.data());
    m_udpPort = 0;
    m_kadPort = 0;

    m_udpVer = 0;
    m_sourceExchange1Ver = 0;
    m_acceptCommentVer = 0;
    m_extendedRequestsVer = 0;

    m_compatibleClient = 0;
    m_friendSlot = false;
    m_commentDirty = false;
    m_isMLDonkey = false;

    m_gplEvildoer = false;
    m_helloAnswerPending = false;
    m_infoPacketsReceived = InfoPacketState::None;
    m_supportSecIdent = 0;

    m_lastSignatureAddress = Address();
    m_lastSourceRequest = 0;
    m_lastSourceAnswer = 0;
    m_lastAskedForSources = 0;
    m_searchID = 0;
    m_fileListRequested = 0;

    m_fileRating = 0;
    m_messagesReceived = 0;
    m_messagesSent = 0;
    m_multiPacket = false;

    m_unicodeSupport = false;
    m_buddyPort = 0;

    m_kadVersion = 0;
    m_captchasSent = 0;

    m_buddyAddress = Address();
    setLastBuddyPingPongTime();   // first ping after one interval, as MFC BaseClient.cpp:166
    m_lastIncomingBuddyPing = getTickCount();   // first incoming ping taken after 3 min
    setBuddyID(nullptr);

    m_clientSoft = ClientSoftware::Unknown;
    m_chatState = ChatState::None;
    m_kadState = KadState::None;
    m_secureIdentState = SecureIdentState::Unavailable;
    m_uploadState = UploadState::None;
    m_downloadState = DownloadState::None;
    m_sourceFrom = SourceFrom::Server;
    m_chatCaptchaState = ChatCaptchaState::None;
    m_connectingState = ConnectingState::None;

    m_transferredUp = 0;
    m_uploadTime = 0;
    m_upTotalTime = 0;
    m_askedCount = 0;
    m_lastUpRequest = 0;
    m_curSessionUp = 0;
    m_curSessionDown = 0;
    m_curQueueSessionPayloadUp = 0;
    m_addedPayloadQueueSession = 0;
    m_upPartCount = 0;
    m_upCompleteSourcesCount = 0;
    md4clr(m_reqUpFileId.data());
    m_slotNumber = 0;
    m_collectionUploadSlot = false;

    m_downAskedCount = 0;
    m_transferredDown = 0;
    m_curSessionPayloadDown = 0;
    m_downStartTime = 0;
    m_downTotalTime = 0;
    m_lastBlockOffset = UINT64_MAX;
    m_lastBlockReceived = 0;
    m_totalUDPPackets = 0;
    m_failedUDPPackets = 0;
    m_remoteQueueRank = 0;

    m_remoteQueueFull = false;
    m_completeSource = false;
    m_partCount = 0;

    m_showDR = 0;
    m_reaskPending = false;
    m_udpPending = false;
    m_transferredDownMini = false;

    m_reqStart = 0;
    m_reqEnd = 0;
    m_urlStartPos = UINT64_MAX;

    m_upDatarate = 0;
    m_sumForAvgUpDataRate = 0;

    m_downDatarate = 0;
    m_downDataRateMS = 0;
    m_sumForAvgDownDataRate = 0;

    m_lastRefreshedDLDisplay = 0;
    m_lastRefreshedULDisplay = getTickCount();

    // Random update wait: 0..999ms
    static std::mt19937 rng{std::random_device{}()};
    std::uniform_int_distribution<uint32> dist(0, SEC2MS(1) - 1);
    m_randomUpdateWait = dist(rng);

    // Capability flags (all false/0 by default)
    m_hashsetRequestingMD4 = false;
    m_sharedDirectories = false;
    m_sentCancelTransfer = false;
    m_noViewSharedFiles = false;
    m_supportsPreview = false;
    m_previewReqPending = false;
    m_previewAnsPending = false;
    m_isSpammer = false;
    m_messageFiltered = false;
    m_peerCache = false;
    m_queueRankPending = false;
    m_unaskQueueRankRecv = 0;
    m_failedFileIdReqs = 0;
    m_needOurPublicIP = false;
    m_supportsAICH = 0;
    m_aichRequested = false;
    m_sentOutOfPartReqs = false;
    m_supportsLargeFiles = false;
    m_extMultiPacket = false;
    m_requestsCryptLayer = false;
    m_supportsCryptLayer = false;
    m_requiresCryptLayer = false;
    m_supportsSourceEx2 = false;
    m_supportsCaptcha = false;
    m_directUDPCallback = false;
    m_supportsFileIdent = false;
    m_hashsetRequestingAICH = false;

    m_lastSwapForSourceExchangeTick = 0;
    m_lastTriedToConnect = m_lastRefreshedULDisplay - MIN2MS(20);
    m_sourceExchangeSwapped = false;

    // Phase 3 new members
    m_uploadFile = nullptr;
}

// ===========================================================================
// Identity
// ===========================================================================

std::size_t UpDownClient::memoryBytes() const
{
    constexpr std::size_t kNode = 2 * sizeof(void*) + 16;
    constexpr std::size_t kInflate = 7 * 1024 + 32 * 1024;   // zlib inflate state + window
    const auto str = [](const QString& v) { return v.isEmpty() ? 0 : std::size_t(v.capacity()) * sizeof(QChar) + 32; };
    std::size_t n = sizeof(*this);
    for (const QString* v : {&m_username, &m_clientFilename, &m_fileComment, &m_leecherReason,
                             &m_dlpCheckedSoftware, &m_dlpCheckedName, &m_pendingChatMessage,
                             &m_clientSoftwareStr, &m_modVersion, &m_helloInfo, &m_captchaChallenge,
                             &m_captchaPendingMsg})
        n += str(*v);
    n += m_upPartStatus.capacity() + m_partStatus.capacity();
    n += m_abandonedBlocks.capacity() * sizeof(AbandonedBlock);
    n += (m_averageUDR.size() + m_averageDDR.size()) * sizeof(TransferredData);
    n += m_unconfirmedSends.size() * sizeof(UnconfirmedSend);
    for (const Pending_Block_Struct* b : m_pendingBlocks)
        n += kNode + sizeof(Pending_Block_Struct) + (b && b->zStream ? kInflate : 0);
    n += m_requestedFiles.size() * (kNode + sizeof(Requested_File_Struct));
    n += (m_otherRequests.size() + m_otherNoNeeded.size()) * kNode;
    n += m_dontSwap.size() * (kNode + sizeof(FileStamp));
    n += m_fileReaskTimes.size() * (kNode + 2 * sizeof(void*)) + m_fileReaskTimes.bucket_count() * sizeof(void*);
    n += (m_blockRequests.size() + m_doneBlocks.size()) * (kNode + sizeof(Requested_Block_Struct));
    for (const auto& p : m_waitingPackets)
        n += kNode + (p ? sizeof(Packet) + p->size : 0);
    return n;
}

void UpDownClient::setUserHash(const uint8* hash)
{
    if (hash)
        std::memcpy(m_userHash.data(), hash, 16);
    else
        md4clr(m_userHash.data());
    sourceIdentityChanged();
}

void UpDownClient::setKadRouteHash(const uint8* hash)
{
    if (!hash) {
        m_kadRouteHash.reset();
        return;
    }
    std::array<uint8, 16> h{};
    std::memcpy(h.data(), hash, 16);
    m_kadRouteHash = h;
}

void UpDownClient::sourceIdentityChanged()
{
    if (m_reqFile)
        m_reqFile->rekeySource(this);
}

bool UpDownClient::hasValidHash() const
{
    return !isnulmd4(m_userHash.data());
}

int UpDownClient::hashType() const
{
    // Matches MFC GetHashType() (BaseClient.cpp:1766-1775)
    if (m_userHash[5] == 13 && m_userHash[14] == 110)
        return static_cast<int>(ClientSoftware::OldEMule);
    if (m_userHash[5] == 14 && m_userHash[14] == 111)
        return static_cast<int>(ClientSoftware::eMule);
    if (m_userHash[5] == 'M' && m_userHash[14] == 'L')
        return static_cast<int>(ClientSoftware::MLDonkey);
    return static_cast<int>(ClientSoftware::Unknown);
}

bool UpDownClient::hasLowID() const
{
    return isLowID(m_userIDHybrid);
}

bool UpDownClient::canDialIPv6() const
{
    return m_openIPv6 && !m_userIPv6.isNull() && theApp.hasConfidentPublicIPv6();
}

void UpDownClient::noteHelloAddress(const Address& peer)
{
    if (peer.isIPv6())
        m_helloIPv6 = peer;
    else if (m_userAddress.isIPv4() && m_userAddress != peer)
        m_helloIPv6 = Address();   // moved: a new lease often brings a new IPv6 prefix too
    setUserAddress(peer);
}

DeadSourceKey UpDownClient::deadSourceKey() const
{
    DeadSourceKey key;
    if (hasLowID() && !m_userIPv6.isNull()) {
        key.ipv6 = m_userIPv6;
        key.port = m_userPort;
    } else if (!hasLowID() || !m_serverAddress.isNull()) {
        key.serverAddress = m_serverAddress;
        key.serverPort = hasLowID() ? m_serverPort : uint16{0};
        key.userID = m_userIDHybrid;
        key.port = m_userPort;
        key.kadPort = hasLowID() ? uint16{0} : m_kadPort;
    } else {
        // No ID to go by: the user hash (MFC: only for a peer with a buddy or direct
        // callback — the others cannot be dialled anyway).
        key.hash = m_userHash;
    }
    return key;
}

Friend* UpDownClient::friendPtr() const
{
    // MFC srchybrid/BaseClient.cpp:2814-2819.
    if (m_friend && theApp.friendList && !theApp.friendList->isValid(m_friend))
        return nullptr;
    return m_friend;
}

bool UpDownClient::isReachableForSlot() const
{
    // MFC srchybrid/UploadQueue.cpp:131 / UploadClient.cpp:205, plus the IPv6 disjunct this
    // port needs — see the note on the declaration.
    return !hasLowID()
        || m_connectAddress.isIPv6()
        || (m_socket && m_socket->isConnected());
}

bool UpDownClient::canCallBackForSlot() const
{
    if (isReachableForSlot())
        return false;
    // same order and tests as tryToConnect()'s callback prechecks
    return directUdpCallbackAvailable() || relayedCallbackAvailable();
}

bool UpDownClient::relayedCallbackAvailable() const
{
    if (kadCallbackAvailable())
        return true;
    if (ipv6CallbackAvailable())
        return true;
    if (theApp.serverConnect && theApp.serverConnect->isConnected()
        && theApp.serverConnect->isLocalServer(m_serverAddress.toNetworkUint32(), m_serverPort)
        && theApp.canDoCallback(this))
        return true;
    // HighID too: the foreign callback of the peer's own server
    return theApp.natRendezvous && theApp.natRendezvous->canStart(*this);
}

bool UpDownClient::directUdpCallbackAvailable() const
{
    return !m_skipDirectCallback && supportsDirectUDPCallback() && theApp.listeningUdpPort() != 0 && !m_connectAddress.isNull();
}

bool UpDownClient::isIPv6Connection() const
{
    // The live socket is authoritative: it is the link the data actually rides.
    // fromQHostAddress() normalizes IPv4-mapped (::ffff:a.b.c.d) peers back to plain
    // IPv4, so a dual-stack listener never misreports an IPv4 peer as v6.
    if (m_socket) {
        const Address peer = Address::fromQHostAddress(m_socket->peerAddress());
        if (!peer.isNull())
            return peer.isIPv6();
    }
    if (!m_connectAddress.isNull())
        return m_connectAddress.isIPv6();
    return m_userAddress.isIPv6();
}

UpDownClient::NatRoute UpDownClient::natRoute() const
{
    if (!m_socket || !m_socket->isConnected())
        return NatRoute::None;
    // A transport-backed socket rides a NAT-T stream; QUIC is the only one
    if (m_socket->hasTransport())
        return NatRoute::Quic;
    if (hasLowID() && isIPv6Connection())
        return NatRoute::IPv6;
    return NatRoute::None;
}

void UpDownClient::setBuddyID(const uint8* id, bool relayable)
{
    if (id) {
        std::memcpy(m_buddyID.data(), id, 16);
        m_buddyIDValid = !isnulmd4(id);
    } else {
        md4clr(m_buddyID.data());
        m_buddyIDValid = false;
    }
    m_buddyIDRelayable = m_buddyIDValid && relayable;
}

bool UpDownClient::hasRelayableBuddyRoute() const
{
    if (!buddyIDRelayable() || m_buddyPort == 0)
        return false;
    return (m_buddyAddress.isIPv4() && isGoodIP(m_buddyAddress))
           || (m_buddyIPv6.isIPv6() && m_buddyIPv6.isPublicIP());
}

void UpDownClient::adoptExchangedRoute(const UpDownClient& from)
{
    // A LowID only: a HighID is reached at its ID, the route fields mean nothing there
    if (!hasLowID() || !from.hasLowID())
        return;
    if (!m_buddyIDValid && from.m_buddyIDValid)
        setBuddyID(from.m_buddyID.data(), from.m_buddyIDRelayable);
    if (m_buddyAddress.isNull() && m_buddyPort == 0 && !from.m_buddyAddress.isNull()) {
        m_buddyAddress = from.m_buddyAddress;
        m_buddyPort = from.m_buddyPort;
    }
    if (m_buddyIPv6.isNull())
        m_buddyIPv6 = from.m_buddyIPv6;
    // Ports and address only while unconnected: a live socket knows better
    if (m_socket && m_socket->isConnected())
        return;
    if (m_connectAddress.isNull() && !from.m_connectAddress.isNull())
        m_connectAddress = from.m_connectAddress;
    if (m_kadPort == 0 && from.m_kadPort != 0) {
        m_kadPort = from.m_kadPort;
        m_directUDPCallback = m_directUDPCallback || from.m_directUDPCallback;
    }
    if (m_udpPort == 0)
        m_udpPort = from.m_udpPort;
}

uint16 UpDownClient::ownAdvertisedKadPort()
{
    auto* kadInst = kad::Kademlia::instance();
    if (!kadInst || !kadInst->isConnected())
        return 0;
    auto* kadPrefs = kad::Kademlia::getInstancePrefs();
    if (!kadPrefs)
        return 0;
    if (kadPrefs->externalKadPort() != 0 && kadPrefs->useExternKadPort()
        && kad::UDPFirewallTester::isVerified())
        return kadPrefs->externalKadPort();
    return kadPrefs->internKadPort();
}

void UpDownClient::setReqUpFileId(const uint8* id)
{
    if (id)
        std::memcpy(m_reqUpFileId.data(), id, 16);
    else
        md4clr(m_reqUpFileId.data());
}

// ===========================================================================
// State machine setters
// ===========================================================================

void UpDownClient::setUploadState(UploadState state)
{
    if (state != UploadState::Connecting)
        m_callbackSlotSince = 0;
    if (state != m_uploadState) {
        // Clear rate data when leaving Uploading
        if (m_uploadState == UploadState::Uploading) {
            if (m_uploadTime != 0)
                m_upTotalTime += getTickCount() - m_uploadTime;
            m_upDatarate = 0;
            m_sumForAvgUpDataRate = 0;
            m_averageUDR.clear();
            // a long slot is not silence
            if (m_credits)
                m_credits->setLastUpActivity(getTickCount());
        }
        if (state == UploadState::Uploading) {
            m_sentOutOfPartReqs = false;
            m_uploadTime = getTickCount();
        }

        m_uploadState = state;
        emit uploadStateChanged(state);
    }
}

void UpDownClient::setDownloadState(DownloadState state)
{
    // Control flow when leaving Downloading: clear rate data, reset socket
    // timeout, and clear the download rate limit via clearDownloadLimit()
    // (not disableDownloadLimit which re-enters onReadyRead).  This lets
    // the socket read the next file's control packets (multipacket answer,
    // hashset response) without being throttled by a stale limit.
    if (state != m_downloadState) {
        // The re-dial clock. MFC stamps it on entering Connecting and, for a Kad source
        // that hit the connection cap, rewinds it a full window so the source is retried
        // at once rather than being stuck for 20 minutes
        // (srchybrid/DownloadClient.cpp:615-623).
        if (state == DownloadState::Connecting)
            setLastTriedToConnectNow();
        else if (state == DownloadState::TooManyConnsKad)
            m_lastTriedToConnect = getTickCount() - MIN2MS(20);

        // MFC: Increase socket timeout to 4x when entering Downloading state
        // to give the uploader time to start sending data blocks
        if (state == DownloadState::Downloading && m_socket) {
            m_socket->setTimeOut(CONNECTION_TIMEOUT * 4);
        }

        // Track downloading sources on the PartFile (MFC DownloadClient.cpp:647-649)
        if (state == DownloadState::Downloading && m_reqFile)
            m_reqFile->addDownloadingSource(this);
        else if (m_downloadState == DownloadState::Downloading && m_reqFile)
            m_reqFile->removeDownloadingSource(this);

        // Clear rate data and reset socket timeout when leaving Downloading.
        // Also disable download rate limiting so the socket can read control
        // packets (e.g. multipacket answers) without being blocked by a stale
        // download limit from the previous file's transfer.
        if (m_downloadState == DownloadState::Downloading) {
            if (m_downStartTime != 0)
                m_downTotalTime += getTickCount() - m_downStartTime;

            // A session that carried a block's worth wipes the record of a bad one.
            if (sessionPayloadDown() >= EMBLOCKSIZE) {
                m_fruitlessSessionTick = 0;
                if (auto* ledger = fruitlessLedger())
                    ledger->noteProductiveSession(userHash());
                if (AnalyzerRecord* r = analyzerRecord())
                    r->addDlSession(false);
            }
            m_unmatchedPackets = 0;
            m_abandonedBlocks.clear();

            // Session statistics (srchybrid/DownloadClient.cpp:676-682): a session that
            // delivered something and did not end in an error was a successful one.
            if (theApp.downloadQueue) {
                const uint64 started = m_downStartTime;
                const uint64 now = getTickCount();
                theApp.downloadQueue->noteDownloadSession(
                    m_transferredDownMini && state != DownloadState::Error,
                    started && now > started ? static_cast<uint32>((now - started) / 1000) : 0);
            }
            m_transferredDownMini = false;

            // The session figures are per download session, not per client lifetime — this is
            // the mark MFC takes when the session ends (srchybrid/DownloadClient.cpp:674) and
            // it is what makes sessionDown() / sessionPayloadDown() mean anything.
            resetSessionDown();

            // The blocks this source held go back to the file for the others
            // (MFC srchybrid/DownloadClient.cpp:687). Without it they stayed reserved
            // until the source disconnected.
            clearDownloadBlockRequests();

            m_downDatarate = 0;
            m_downDataRateMS = 0;
            m_sumForAvgDownDataRate = 0;
            m_averageDDR.clear();
            if (m_socket) {
                m_socket->setTimeOut(CONNECTION_TIMEOUT);
                // Clear the download rate limit flag — use clearDownloadLimit()
                // not disableDownloadLimit() to avoid re-entrant onReadyRead()
                // during state transition.  The next readyRead will process
                // pending data without limit.
                m_socket->clearDownloadLimit();
            }
        }

        m_downloadState = state;

        // The peer answered the re-ask: the manual-swap grace is spent
        switch (state) {
        case DownloadState::OnQueue:
        case DownloadState::NoNeededParts:
        case DownloadState::ReqHashSet:
        case DownloadState::Downloading:
        case DownloadState::RemoteQueueFull:
            m_manualSwapGrace = false;
            break;
        default:
            break;
        }

        // A slot ends the wait: no rank, not full (MFC DownloadClient.cpp:702-706).
        if (state == DownloadState::Downloading) {
            if (isEmuleClient())
                setRemoteQueueFull(false);
            setRemoteQueueRank(0);
            m_askedCountDown = 0;
        }

        // MFC: record reask baseline on NNP entry so doubled reask timing works
        if (state == DownloadState::NoNeededParts)
            setLastAskedTime();

        emit downloadStateChanged(state);
    }
}

namespace {

uint32 averageRate(uint64 bytes, uint64 finishedMs, uint64 runningSince, bool running)
{
    uint64 ms = finishedMs;
    if (running && runningSince != 0)
        ms += getTickCount() - runningSince;
    return ms > 999 ? static_cast<uint32>(bytes / (ms / 1000)) : 0;
}

} // namespace

uint32 UpDownClient::avgUpDatarate() const
{
    return averageRate(m_transferredUp, m_upTotalTime, m_uploadTime,
                       m_uploadState == UploadState::Uploading);
}

uint32 UpDownClient::avgDownDatarate() const
{
    return averageRate(m_transferredDown, m_downTotalTime, m_downStartTime,
                       m_downloadState == DownloadState::Downloading);
}

uint32 UpDownClient::upDatarateRecent() const
{
    constexpr uint64 kWindowMs = 3000;
    if (m_averageUDR.size() < 2)
        return 0;
    const uint64 now = getTickCount();
    // window start: newest sample at least kWindowMs old, else the oldest; its bytes excluded
    uint64 sum = 0;
    auto it = m_averageUDR.rbegin();
    for (; std::next(it) != m_averageUDR.rend() && now - it->timestamp < kWindowMs; ++it)
        sum += it->dataLen;
    const uint64 elapsed = now - it->timestamp;
    if (elapsed < 500)
        return 0;
    return static_cast<uint32>(std::min<uint64>(sum * 1000 / elapsed, UINT32_MAX));
}

// ===========================================================================
// setConnectOptions — MFC BaseClient.cpp:2901-2907
// ===========================================================================

void UpDownClient::setConnectOptions(uint8 options, bool encryption, bool callback)
{
    m_supportsCryptLayer  = (options & 0x01) != 0 && encryption;
    m_requestsCryptLayer  = (options & 0x02) != 0 && encryption;
    m_requiresCryptLayer  = (options & 0x04) != 0 && encryption;
    m_directUDPCallback   = (options & 0x08) != 0 && callback;
}

void UpDownClient::applyCallbackCrypt(uint8 options, const uint8* userHash)
{
    if (!hasValidHash()) {
        setUserHash(userHash);
        setConnectOptions(options, true, false);
    } else if (md4equ(m_userHash.data(), userHash)) {
        setConnectOptions(options, true, false);
    } else {
        // Not the hash we know: which one is true is unknown, so no crypt flags at all.
        // MFC ServerSocket.cpp:553-556.
        setConnectOptions(0, false, false);
    }
}

// ===========================================================================
// clearHelloProperties — MFC BaseClient.cpp:310-337
// ===========================================================================

void UpDownClient::clearHelloProperties()
{
    m_udpPort = 0;
    m_udpVer = 0;
    m_dataCompVer = 0;
    m_emuleVersion = 0;
    m_sourceExchange1Ver = 0;
    m_acceptCommentVer = 0;
    m_extendedRequestsVer = 0;
    m_compatibleClient = 0;
    m_kadPort = 0;
    m_supportSecIdent = 0;
    m_supportsPreview = false;
    m_clientVersion = 0;
    m_sharedDirectories = false;
    m_multiPacket = false;
    m_peerCache = false;
    m_kadVersion = 0;
    m_supportsLargeFiles = false;
    m_extMultiPacket = false;
    m_requestsCryptLayer = false;
    m_supportsCryptLayer = false;
    m_requiresCryptLayer = false;
    m_supportsSourceEx2 = false;
    m_supportsCaptcha = false;
    m_directUDPCallback = false;
    m_supportsFileIdent = false;
    m_supportsIPv6 = false;
    m_openIPv6 = false;
    m_supportsNatTQuic = false;
    m_supportsExtendedXS = false;
    m_supportsExtSXSkipTags = false;
    m_supportsHttpCache = false;
    m_relaysKadCallbackCrypt = false;
    m_userIPv6 = Address{};
    m_buddyIPv6 = Address{};
    m_emuleQtVersion = 0;
    sourceIdentityChanged();
}

// ===========================================================================
// compare — MFC DownloadClient.cpp:124-173
// ===========================================================================

bool UpDownClient::compare(const UpDownClient* other, bool ignoreUserHash) const
{
    // Compare user hashes first if both valid
    if (!ignoreUserHash && hasValidHash() && other->hasValidHash())
        return md4equ(userHash(), other->userHash());

    if (hasLowID()) {
        // Firewalled client: check IP + port matches
        if (!m_userAddress.isNull() && m_userAddress == other->m_userAddress) {
            if (userPort() != 0 && userPort() == other->userPort())
                return true;
            if (kadPort() != 0 && kadPort() == other->kadPort())
                return true;
        }
        // Same low ID on same server
        if (userIDHybrid() != 0 && userIDHybrid() == other->userIDHybrid()
            && !m_serverAddress.isNull() && m_serverAddress == other->m_serverAddress
            && serverPort() != 0 && serverPort() == other->serverPort())
        {
            return true;
        }
        return false;
    }

    // High-ID client: check port (TCP or Kad) + IP/UserIDHybrid
    if ((userPort() != 0 && userPort() == other->userPort())
        || (kadPort() != 0 && kadPort() == other->kadPort()))
    {
        // MFC compares verified IPv4s here. A HighID peer reached over IPv6 has a v6
        // userAddress but keeps its v4 ID, so a family mismatch means "no verified IP on one
        // side" and falls through to the ID, as MFC does for an unset GetIP().
        if (!m_userAddress.isNull() && !other->m_userAddress.isNull()
            && m_userAddress.isIPv4() == other->m_userAddress.isIPv4())
        {
            if (m_userAddress == other->m_userAddress)
                return true;
        } else if (userIDHybrid() == other->userIDHybrid()) {
            return true;
        }
    }

    return false;
}

// ===========================================================================
// initClientSoftwareVersion — MFC BaseClient.cpp:1583-1764
// ===========================================================================

void UpDownClient::initClientSoftwareVersion()
{
    if (m_username.isEmpty()) {
        m_clientSoft = ClientSoftware::Unknown;
        m_clientSoftwareStr.clear();
        return;
    }

    const int iHashType = hashType();

    if (m_emuleProtocol || iHashType == static_cast<int>(ClientSoftware::eMule)) {
        QString softwareName;

        switch (m_compatibleClient) {
        case static_cast<uint8>(ClientSoftware::cDonkey):
            m_clientSoft = ClientSoftware::cDonkey;
            softwareName = QStringLiteral("cDonkey");
            break;
        case static_cast<uint8>(ClientSoftware::xMule):
            m_clientSoft = ClientSoftware::xMule;
            softwareName = QStringLiteral("xMule");
            break;
        case static_cast<uint8>(ClientSoftware::aMule):
            m_clientSoft = ClientSoftware::aMule;
            softwareName = QStringLiteral("aMule");
            break;
        case static_cast<uint8>(ClientSoftware::Shareaza):
        case 40:
            m_clientSoft = ClientSoftware::Shareaza;
            softwareName = QStringLiteral("Shareaza");
            break;
        case static_cast<uint8>(ClientSoftware::lphant):
            m_clientSoft = ClientSoftware::lphant;
            softwareName = QStringLiteral("lphant");
            break;
        default:
            if (m_isMLDonkey || m_compatibleClient == static_cast<uint8>(ClientSoftware::MLDonkey)) {
                m_clientSoft = ClientSoftware::MLDonkey;
                softwareName = QStringLiteral("MLdonkey");
            } else if (m_isHybrid) {
                m_clientSoft = ClientSoftware::eDonkeyHybrid;
                softwareName = QStringLiteral("eDonkeyHybrid");
            } else if (m_compatibleClient != 0) {
                m_clientSoft = ClientSoftware::xMule;  // means 'eMule Compatible'
                softwareName = QStringLiteral("eMule Compat");
            } else {
                m_clientSoft = ClientSoftware::eMule;
                softwareName = QStringLiteral("eMule");
            }
            break;
        }

        if (m_emuleVersion == 0) {
            m_clientVersion = makeClientVersion(0, 0, 0);
            m_clientSoftwareStr = softwareName;
        } else if (m_emuleVersion != 0x99) {
            const uint32 minVer = (m_emuleVersion >> 4) * 10 + (m_emuleVersion & 0x0f);
            m_clientVersion = makeClientVersion(0, minVer, 0);
            m_clientSoftwareStr = QStringLiteral("%1 v0.%2").arg(argStr(softwareName), argStr(minVer));
        } else {
            const uint32 majVer = (m_clientVersion >> 17) & 0x7f;
            const uint32 minVer = (m_clientVersion >> 10) & 0x7f;
            const uint32 upVer  = (m_clientVersion >> 7) & 0x07;
            m_clientVersion = makeClientVersion(majVer, minVer, upVer);

            if (m_clientSoft == ClientSoftware::eMule) {
                m_clientSoftwareStr = QStringLiteral("%1 v%2.%3%4")
                    .arg(argStr(softwareName), argStr(majVer), argStr(minVer),
                         argStr(QChar(u'a' + upVer)));
            } else if (m_clientSoft == ClientSoftware::aMule || upVer != 0) {
                m_clientSoftwareStr = QStringLiteral("%1 v%2.%3.%4")
                    .arg(argStr(softwareName), argStr(majVer), argStr(minVer), argStr(upVer));
            } else if (m_clientSoft == ClientSoftware::lphant) {
                m_clientSoftwareStr = QStringLiteral("%1 v%2.%3")
                    .arg(argStr(softwareName), argStr(majVer - 1), argFmt(minVer, 2, 10, QChar(u'0')));
            } else {
                m_clientSoftwareStr = QStringLiteral("%1 v%2.%3")
                    .arg(argStr(softwareName), argStr(majVer), argStr(minVer));
            }
        }
        return;
    }

    if (m_isHybrid) {
        m_clientSoft = ClientSoftware::eDonkeyHybrid;

        uint32 majVer, minVer, upVer;
        if (m_clientVersion > 100000) {
            const uint32 uMaj = m_clientVersion / 100000;
            majVer = uMaj - 1;
            minVer = (m_clientVersion - uMaj * 100000) / 100;
            upVer = m_clientVersion % 100;
        } else if (m_clientVersion >= 10100 && m_clientVersion <= 10309) {
            const uint32 uMaj = m_clientVersion / 10000;
            majVer = uMaj;
            minVer = (m_clientVersion - uMaj * 10000) / 100;
            upVer = m_clientVersion % 10;
        } else if (m_clientVersion > 10000) {
            const uint32 uMaj = m_clientVersion / 10000;
            majVer = uMaj - 1;
            minVer = (m_clientVersion - uMaj * 10000) / 10;
            upVer = m_clientVersion % 10;
        } else if (m_clientVersion >= 1000 && m_clientVersion < 1020) {
            const uint32 uMaj = m_clientVersion / 1000;
            majVer = uMaj;
            minVer = (m_clientVersion - uMaj * 1000) / 10;
            upVer = m_clientVersion % 10;
        } else if (m_clientVersion > 1000) {
            const uint32 uMaj = m_clientVersion / 1000;
            majVer = uMaj - 1;
            minVer = m_clientVersion - uMaj * 1000;
            upVer = 0;
        } else if (m_clientVersion > 100) {
            const uint32 uMin = m_clientVersion / 10;
            majVer = 0;
            minVer = uMin;
            upVer = m_clientVersion - uMin * 10;
        } else {
            majVer = 0;
            minVer = m_clientVersion;
            upVer = 0;
        }
        m_clientVersion = makeClientVersion(majVer, minVer, upVer);

        if (upVer)
            m_clientSoftwareStr = QStringLiteral("eDonkeyHybrid v%1.%2.%3").arg(majVer).arg(minVer).arg(upVer);
        else
            m_clientSoftwareStr = QStringLiteral("eDonkeyHybrid v%1.%2").arg(majVer).arg(minVer);
        return;
    }

    if (m_isMLDonkey || iHashType == static_cast<int>(ClientSoftware::MLDonkey)) {
        m_clientSoft = ClientSoftware::MLDonkey;
        const uint32 minVer = m_clientVersion;
        m_clientVersion = makeClientVersion(0, minVer, 0);
        m_clientSoftwareStr = QStringLiteral("MLdonkey v0.%1").arg(minVer);
        return;
    }

    if (iHashType == static_cast<int>(ClientSoftware::OldEMule)) {
        m_clientSoft = ClientSoftware::OldEMule;
        const uint32 minVer = m_clientVersion;
        m_clientVersion = makeClientVersion(0, minVer, 0);
        m_clientSoftwareStr = QStringLiteral("Old eMule v0.%1").arg(minVer);
        return;
    }

    m_clientSoft = ClientSoftware::eDonkey;
    const uint32 minVer = m_clientVersion;
    m_clientVersion = makeClientVersion(0, minVer, 0);
    m_clientSoftwareStr = QStringLiteral("eDonkey v0.%1").arg(minVer);
}

void UpDownClient::restoreClientSoftwareVersion(uint32 clientVersion, uint8 emuleVersion,
                                                uint8 compatibleClient)
{
    // Feed init the raw form it expects: the CT_EMULE_VERSION bitfield for 0x99, else the
    // bare minor that the eDonkey/MLdonkey/old eMule paths read (makeClientVersion(0, min, 0))
    m_clientVersion    = emuleVersion == 0x99 ? emuleVersionBitfield(clientVersion) : clientVersion / 1000;
    m_emuleVersion     = emuleVersion;
    m_compatibleClient = compatibleClient;

    // 0x99 means the peer sent CT_EMULE_VERSION, i.e. speaks the eMule protocol; only for the
    // label here, the next hello sets the real flag
    const bool savedEmuleProtocol = m_emuleProtocol;
    m_emuleProtocol |= emuleVersion == 0x99;
    initClientSoftwareVersion();
    m_emuleProtocol = savedEmuleProtocol;
}

// ===========================================================================
// Debug strings
// ===========================================================================

QString UpDownClient::dbgGetUploadState(UploadState state)
{
    static constexpr const char* names[] = {
        "Uploading", "OnUploadQueue", "Connecting", "Banned", "None"
    };
    const auto idx = static_cast<int>(state);
    if (idx >= 0 && idx < static_cast<int>(std::size(names)))
        return QString::fromLatin1(names[idx]);
    return QStringLiteral("*Unknown*");
}

QString UpDownClient::dbgGetDownloadState(DownloadState state)
{
    static constexpr const char* names[] = {
        "Downloading", "OnQueue", "Connected", "Connecting",
        "WaitCallback", "WaitCallbackKad", "ReqHashSet",
        "NoNeededParts", "TooManyConns", "TooManyConnsKad",
        "LowToLowIp", "Banned", "Error", "None", "RemoteQueueFull"
    };
    const auto idx = static_cast<int>(state);
    if (idx >= 0 && idx < static_cast<int>(std::size(names)))
        return QString::fromLatin1(names[idx]);
    return QStringLiteral("*Unknown*");
}

QString UpDownClient::dbgGetKadState(KadState state)
{
    static constexpr const char* names[] = {
        "None", "FwCheckQueued", "FwCheckConnecting", "FwCheckConnected",
        "BuddyQueued", "BuddyIncoming", "BuddyConnecting", "BuddyConnected",
        "QueuedFWCheckUDP", "FWCheckUDP", "FwCheckConnectingUDP", "BuddyClaiming"
    };
    const auto idx = static_cast<int>(state);
    if (idx >= 0 && idx < static_cast<int>(std::size(names)))
        return QString::fromLatin1(names[idx]);
    return QStringLiteral("*Unknown*");
}

QString UpDownClient::dbgGetFullClientSoftVer() const
{
    if (isEmuleQt())
        return displaySoftwareStr();
    if (m_modVersion.isEmpty())
        return m_clientSoftwareStr;
    return QStringLiteral("%1 [%2]").arg(m_clientSoftwareStr, m_modVersion);
}

QString UpDownClient::displaySoftwareStr() const
{
    if (!isEmuleQt())
        return m_clientSoftwareStr;
    return QStringLiteral("eMuleQt v%1.%2.%3")
        .arg(m_emuleQtVersion >> 16).arg((m_emuleQtVersion >> 8) & 0xFF).arg(m_emuleQtVersion & 0xFF);
}

uint32 UpDownClient::parseEmuleQtModVersion(const QString& modVersion)
{
    // Exactly what sendHelloTypePacket writes: "eMule Qt 0.7.33"
    static const QRegularExpression re(QStringLiteral("^eMule Qt (\\d{1,3})\\.(\\d{1,3})\\.(\\d{1,3})$"));
    const auto m = re.match(modVersion);
    if (!m.hasMatch())
        return 0;
    const uint32 maj = m.captured(1).toUInt(), mn = m.captured(2).toUInt(), pt = m.captured(3).toUInt();
    if (maj > 255 || mn > 255 || pt > 255 || (maj | mn | pt) == 0)
        return 0;
    return (maj << 16) | (mn << 8) | pt;
}

QString UpDownClient::kadBuddyInfo() const
{
    return QStringLiteral("%1:%2 (UDP %3) '%4' %5")
        .arg(ipstr(m_connectAddress))
        .arg(m_userPort)
        .arg(m_kadPort)
        .arg(userName(), dbgGetFullClientSoftVer());
}

QString UpDownClient::dbgGetClientInfo(bool formatIP) const
{
    if (hasLowID()) {
        if (!m_connectAddress.isNull()) {
            return QStringLiteral("%1@%2 (%3) '%4' (%5,%6/%7/%8)")
                .arg(argStr(userIDHybrid()),
                     argStr(ipstr(m_serverAddress)),
                     argStr(ipstr(m_connectAddress)),
                     argStr(userName()),
                     argStr(dbgGetFullClientSoftVer()),
                     argStr(dbgGetDownloadState()),
                     argStr(dbgGetUploadState()),
                     argStr(dbgGetKadState()));
        }
        return QStringLiteral("%1@%2 '%3' (%4,%5/%6/%7)")
            .arg(argStr(userIDHybrid()),
                 argStr(ipstr(m_serverAddress)),
                 argStr(userName()),
                 argStr(dbgGetFullClientSoftVer()),
                 argStr(dbgGetDownloadState()),
                 argStr(dbgGetUploadState()),
                 argStr(dbgGetKadState()));
    }

    Q_UNUSED(formatIP);
    return QStringLiteral("%1 '%2' (%3,%4/%5/%6)")
        .arg(argStr(ipstr(m_connectAddress)),
             argStr(userName()),
             argStr(dbgGetFullClientSoftVer()),
             argStr(dbgGetDownloadState()),
             argStr(dbgGetUploadState()),
             argStr(dbgGetKadState()));
}

QString UpDownClient::leecherLogInfo() const
{
    const Address& ip = m_connectAddress.isNull() ? m_userAddress : m_connectAddress;
    return QStringLiteral("'%1' %2, %3, hash %4")
        .arg(userName(), dbgGetFullClientSoftVer(), ipstr(ip),
             hasValidHash() ? md4str(m_userHash.data()) : QStringLiteral("-"));
}

// ===========================================================================
// Phase 2 — Hello Handshake & Mule Info Exchange
// Ported from MFC BaseClient.cpp lines 356-1090
// ===========================================================================

// Trailer value: MLDonkey writes 'M','L','D','K' at end of hello, read as LE uint32
static constexpr uint32 kMLDonkeyTrailer = 0x4B444C4Du; // "MLDK" as little-endian uint32

// ===========================================================================
// checkForGPLEvildoer — MFC BaseClient.cpp:2415-2428
// ===========================================================================

void UpDownClient::checkForGPLEvildoer()
{
    if (m_modVersion.isEmpty())
        return;

    const QString trimmed = m_modVersion.trimmed();
    if (trimmed.startsWith(QStringLiteral("LH"), Qt::CaseInsensitive)
        || trimmed.startsWith(QStringLiteral("LIO"), Qt::CaseInsensitive)
        || trimmed.startsWith(QStringLiteral("PLUS PLUS"), Qt::CaseInsensitive))
    {
        m_gplEvildoer = true;
    }
}

// ===========================================================================
// processHelloPacket — MFC BaseClient.cpp:340-355
// ===========================================================================

bool UpDownClient::processHelloPacket(const uint8* data, uint32 size)
{
    SafeMemFile file(data, size);
    file.readUInt8(); // discard userhash size byte (always 16)
    clearHelloProperties();
    return processHelloTypePacket(file);
}

// ===========================================================================
// processHelloAnswer — MFC BaseClient.cpp:674-693
// ===========================================================================

bool UpDownClient::processHelloAnswer(const uint8* data, uint32 size)
{
    SafeMemFile file(data, size);
    const bool isMule = processHelloTypePacket(file);
    m_helloAnswerPending = false;
    return isMule;
}

// ===========================================================================
// processHelloTypePacket — MFC BaseClient.cpp:356-673
// ===========================================================================

namespace {

bool dlpChecksWanted();

struct HelloTagSeen {
    uint32 id;
    bool isInt;
    uint32 value;
};

// Ghost mod: official-looking eMule with tags/bits its version never sent. Lists in specialdlp.
// info = OP_EMULEINFO tags, else hello tags.
QString checkGhostMod(std::span<const HelloTagSeen> tags, uint32 emuleVersion, bool info)
{
    if (!theApp.dlp || !dlpChecksWanted()
        || !(info ? theApp.dlp->hasOfficialInfoChecks() : theApp.dlp->hasOfficialChecks()))
        return {};
    for (const HelloTagSeen& t : tags) {
        if (const auto r = info ? theApp.dlp->checkOfficialInfoTag(t.id, emuleVersion)
                                : theApp.dlp->checkOfficialHelloTag(t.id, emuleVersion))
            return QStringLiteral("%1 0x%2").arg(*r).arg(t.id, 2, 16, QLatin1Char('0'));
        if (!t.isInt)
            continue;
        if (const auto r = info ? theApp.dlp->checkOfficialInfoBits(t.id, t.value, emuleVersion)
                                : theApp.dlp->checkOfficialHelloBits(t.id, t.value, emuleVersion))
            return QStringLiteral("%1 0x%2=0x%3").arg(argStr(*r), argFmt(t.id, 2, 16, QLatin1Char('0')), argFmt(t.value, 0, 16));
    }
    return {};
}

// No letter or digit = no modstring; a ghost mod may send " " to look modded
bool hasReadableModVersion(const QString& mod)
{
    return std::ranges::any_of(mod, [](QChar c) { return c.isLetterOrNumber(); });
}

} // namespace

bool UpDownClient::processHelloTypePacket(SafeMemFile& data)
{
    m_helloInfo.clear();
    // The hello rewrites hash, ID, ports and server — also when it throws half way.
    const auto rekey = qScopeGuard([this] { sourceIdentityChanged(); });

    // Reset hello-only properties
    m_isHybrid = false;
    m_isMLDonkey = false;
    m_noViewSharedFiles = false;
    m_unicodeSupport = false;

    // Read identity
    data.readHash16(m_userHash.data());
    // Not MFC: a Kad ip6 route promised this hash (ipv6-spec §5.6.2)
    if (m_kadRouteHash) {
        if (*m_kadRouteHash != m_userHash)
            throw ClientException("user hash differs from the Kad record of this IPv6 route", true);
        m_kadRouteHash.reset();
    }
    m_userIDHybrid = data.readUInt32();
    uint16 nUserPort = data.readUInt16();

    // Read tags
    const uint32 tagCount = readTagCount(data, kMaxWireTags);

    bool bIsMule = false;
    bool bPrTag = false;
    QString dlpTagReason;
    bool dlpMd4Tag = false;
    std::vector<HelloTagSeen> seenTags;   // not QVarLengthArray: its growth path trips MSVC C4702 in qnumeric.h
    seenTags.reserve(tagCount);
    uint32 rawEmuleVersion = 0;

    for (uint32 i = 0; i < tagCount; ++i) {
        Tag tag(data, true);
        seenTags.push_back({tag.nameId(), tag.isInt(), tag.isInt() ? static_cast<uint32>(tag.intValue()) : 0u});

        switch (tag.nameId()) {
        case CT_NAME:
            if (tag.isStr())
                setUserName(tag.strValue());
            break;

        case CT_VERSION:
            if (tag.isInt())
                m_clientVersion = tag.intValue();
            break;

        case CT_PORT:
            if (tag.isInt())
                nUserPort = static_cast<uint16>(tag.intValue());
            break;

        case CT_MOD_VERSION:
            if (tag.isStr())
                m_modVersion = tag.strValue();
            else if (tag.isInt())
                m_modVersion = QString::number(tag.intValue());
            checkForGPLEvildoer();
            break;

        case CT_EMULE_UDPPORTS:
            if (tag.isInt()) {
                m_kadPort = static_cast<uint16>((tag.intValue() >> 16) & 0xFFFF);
                m_udpPort = static_cast<uint16>(tag.intValue() & 0xFFFF);
            }
            break;

        case CT_EMULE_BUDDYUDP:
            if (tag.isInt())
                m_buddyPort = static_cast<uint16>(tag.intValue());
            break;

        case CT_EMULE_BUDDYIP:
            if (tag.isInt())
                m_buddyAddress = Address::fromNetworkOrder(tag.intValue());
            break;

        case CT_EMULE_MISCOPTIONS1:
            if (tag.isInt()) {
                const uint32 opts = tag.intValue();
                m_supportsAICH        = static_cast<uint8>((opts >> 29) & 0x07);
                m_unicodeSupport      = ((opts >> 28) & 0x01) != 0;
                m_udpVer              = static_cast<uint8>((opts >> 24) & 0x0F);
                m_dataCompVer         = static_cast<uint8>((opts >> 20) & 0x0F);
                m_supportSecIdent     = static_cast<uint8>((opts >> 16) & 0x0F);
                m_sourceExchange1Ver  = static_cast<uint8>((opts >> 12) & 0x0F);
                m_extendedRequestsVer = static_cast<uint8>((opts >>  8) & 0x0F);
                m_acceptCommentVer    = static_cast<uint8>((opts >>  4) & 0x0F);
                m_peerCache           = ((opts >> 3) & 0x01) != 0;
                m_noViewSharedFiles   = ((opts >> 2) & 0x01) != 0;
                m_multiPacket         = ((opts >> 1) & 0x01) != 0;
                m_supportsPreview     = ((opts >> 0) & 0x01) != 0;
            }
            break;

        case CT_EMULE_MISCOPTIONS2:
            if (tag.isInt()) {
                const uint32 opts = tag.intValue();
                m_kadVersion         = static_cast<uint8>((opts >> 0) & 0x0F);
                m_supportsLargeFiles = ((opts >>  4) & 0x01) != 0;
                m_extMultiPacket     = ((opts >>  5) & 0x01) != 0;
                // bit 6 reserved
                m_supportsCryptLayer = ((opts >>  7) & 0x01) != 0;
                m_requestsCryptLayer = ((opts >>  8) & 0x01) != 0;
                m_requiresCryptLayer = ((opts >>  9) & 0x01) != 0;
                m_supportsSourceEx2  = ((opts >> 10) & 0x01) != 0;
                m_supportsCaptcha    = ((opts >> 11) & 0x01) != 0;
                m_directUDPCallback  = ((opts >> 12) & 0x01) != 0;
                m_supportsFileIdent  = ((opts >> 13) & 0x01) != 0;

                // Enforce crypt dependency chain
                m_requestsCryptLayer &= m_supportsCryptLayer;
                m_requiresCryptLayer &= m_requestsCryptLayer;
            }
            break;

        case CT_EMULE_VERSION:
            if (tag.isInt()) {
                rawEmuleVersion = static_cast<uint32>(tag.intValue());
                m_compatibleClient = static_cast<uint8>((tag.intValue() >> 24) & 0xFF);
                m_clientVersion = tag.intValue() & 0x00FFFFFF;
                m_emuleVersion = 0x99;
                m_sharedDirectories = true;
                bIsMule = true;
            }
            break;

        case CT_MOD_MISCOPTIONS:
            if (tag.isInt()) {
                const uint32 opts = tag.intValue();
                m_supportsIPv6           = (opts & MODMISC_IPV6) != 0;
                m_supportsExtendedXS     = (opts & MODMISC_EXTXS) != 0;
                m_supportsExtSXSkipTags  = (opts & MODMISC_EXTXS_SKIPTAGS) != 0;
                m_supportsHttpCache      = (opts & MODMISC_HTTPCACHE) != 0;
                m_supportsNatTQuic       = (opts & MODMISC_NATT_QUIC) != 0;
                m_relaysKadCallbackCrypt = (opts & MODMISC_KADCALLBACK_CRYPT) != 0;
            }
            break;

        case CT_MOD_YOUR_IP:
            // A peer reports the IPv6 address it sees us coming from. A single claim is
            // unverifiable, so it is not adopted directly: it is fed to the corroboration
            // tracker, which makes it our public IPv6 only once enough distinct peers agree
            // (and only while no server has observed our egress). The IPv4 form is ignored
            // here — our public IPv4 comes from the server (OP_IDCHANGE) and Kad.
            if (tag.isHash()) {
                // Key the vote on the address we *observe* the peer at, never on its
                // self-declared user hash: a hash costs nothing to invent, so hash-keying
                // would let a single host cast the whole threshold on its own. Without a
                // socket there is no observed address, so the claim is unverifiable and
                // simply does not count.
                // Only IPv6 peers can observe our IPv6 egress, and key IPv6 voters by /64
                // prefix (peerKey()) so one subscriber cannot cast multiple votes from a /64.
                const Address peerAddr = m_socket ? Address::fromQHostAddress(m_socket->peerAddress())
                                                  : Address{};
                if (peerAddr.isIPv6()) {
                    theApp.recordPeerObservedIPv6(Address::fromIPv6Bytes(tag.hashValue()),
                                                  peerAddr.peerKey().toString().toUtf8());
                }
            }
            break;

        case CT_MOD_IP_V6:
            // Validate before latching m_openIPv6, matching the ExtSX ingest path. An
            // unvalidated fe80:: or ::1 here becomes the address tryToConnect() dials and
            // keeps an unreachable source alive in the SX candidate set. isPublicIP() is
            // lab-mode aware, so a test network still works (Address::setLabNetworkMode).
            if (tag.isHash()) {
                const Address advertised = Address::fromIPv6Bytes(tag.hashValue());
                if (advertised.isPublicIP()) {
                    m_userIPv6 = advertised;
                    m_openIPv6 = true;
                }
            }
            break;

        case CT_EMULE_SERVINGBUDDYIPV6:
            if (tag.isHash()) {
                const Address buddyV6 = Address::fromIPv6Bytes(tag.hashValue());
                if (buddyV6.isPublicIP())
                    m_buddyIPv6 = buddyV6;
            }
            break;

        default:
            // Check for string-named "pr" tag (eDonkeyHybrid marker)
            if (!tag.nameId() && tag.name() == QByteArrayLiteral("pr"))
                bPrTag = true;
            else
                processUnknownHelloTag(tag, dlpTagReason, dlpMd4Tag);
            break;
        }
    }

    m_userPort = nUserPort;

    // Read server info
    m_serverAddress = Address::fromNetworkOrder(data.readUInt32());
    m_serverPort = data.readUInt16();

    // Hybrid 0.40-1.2 and MLDonkey append one uint32. MFC reads it only when exactly that much
    // is left (BaseClient.cpp:565-586); any other trailer is ignored rather than over-read.
    if (data.length() - data.position() == 4) {
        const uint32 trailer = data.readUInt32();
        if (trailer == kMLDonkeyTrailer)
            m_isMLDonkey = true;
        else
            m_isHybrid = true;
    }

    // Extract peer IP from socket if available
    if (m_socket) {
        const auto addr = m_socket->peerAddress();
        if (!addr.isNull())
            noteHelloAddress(Address::fromQHostAddress(addr));
    }

    // Learn the peer's server only when the user asked for it, and at low priority —
    // MFC BaseClient.cpp:593-598.
    if (thePrefs.addServersFromClients() && theApp.serverList
        && !m_serverAddress.isNull() && m_serverPort != 0)
    {
        if (!theApp.serverList->findByIPTcp(m_serverAddress.toNetworkUint32(), m_serverPort)) {
            auto newServer = std::make_unique<Server>(m_serverAddress.toNetworkUint32(), m_serverPort);
            newServer->setName(newServer->address());
            newServer->setPreference(ServerPriority::Low);
            theApp.serverList->addServer(std::move(newServer));
        }
    }

    // Credits, and the ban on a changed user hash — MFC BaseClient.cpp:608-622. Without it a
    // peer presenting another client's hash simply inherits that client's credits.
    if (theApp.clientCredits) {
        ClientCredits* found = theApp.clientCredits->getCredit(m_userHash.data());
        if (!m_credits) {
            setCredits(found);
            // First hello on this object: check what this IP:port presented last time.
            if (theApp.clientList
                && !theApp.clientList->comparePriorUserhash(m_userAddress, m_userPort, found)) {
                ban(QStringLiteral("Userhash changed (Found in TrackedClientsList)"));
            }
        } else if (m_credits != found) {
            // Allowed, but the peer sits out the ban before the new hash counts.
            setCredits(found);
            ban(QStringLiteral("Userhash changed"));
        }
    }

    // Friend linking — MFC srchybrid/BaseClient.cpp:625-648.
    if (theApp.friendList) {
        Friend* cur = friendPtr();

        // The peer is answering with a different user hash than the friend we had linked, so
        // it is not that friend any more. Unlink first, which hands the slot back to the
        // friend entry instead of leaving it on a client that no longer earns it.
        if (cur && cur->hasUserhash() && !md4equ(cur->userHash().data(), m_userHash.data())) {
            if (cur->isTryingToConnect()) {
                // We dialled a friend and somebody else answered: the attempt failed, and
                // the friend gets a fresh client object carrying the hash we want.
                cur->updateFriendConnectionState(FriendConnectReport::UserHashFailed);
            } else {
                cur->setLinkedClient(nullptr);
            }
            cur = nullptr;
        }

        // Don't replace a friend matched only by address with one matched by hash: both
        // would fit this client, and swapping between them on every hello is worse than
        // keeping whichever we already had.
        // One we are dialling by address (chat, browse) is this peer, whatever port its hello names.
        if (!cur || cur->hasUserhash()
            || (!cur->isTryingToConnect() && m_fileListRequested == 0
                && (cur->lastUsedAddress() != m_connectAddress
                    || cur->lastUsedPort() != m_userPort)))
        {
            Friend* found = theApp.friendList->searchFriend(
                m_userHash.data(), m_userAddress.toNetworkUint32(), m_userPort);
            if (found) {
                // A friend matched by address alone learns the hash here, which is what
                // makes it findable in Kad later. MFC srchybrid/BaseClient.cpp:645-646.
                const bool learned = !found->hasUserhash() && hasValidHash();
                if (learned)
                    found->setUserHash(m_userHash.data());
                found->setLinkedClient(this);
                if (learned)
                    emit theApp.friendList->friendUpdated(found);
            } else {
                // Nothing matches, so whatever slot this instance is carrying is stale —
                // otherwise an unwanted client instance keeps a friend slot forever.
                if (cur)
                    cur->setLinkedClient(nullptr);
                m_friend = nullptr;
                setFriendSlot(false);
            }
        } else if (hasValidHash() && !theApp.friendList->searchFriend(m_userHash.data())) {
            // Added by address and linked before this hello: learn the hash here, MFC
            // srchybrid/BaseClient.cpp:648-650. Not if another entry has it: two entries
            // with one hash would both claim this client.
            cur->setUserHash(m_userHash.data());
            cur->setLinkedClient(this);   // a restored queue client has only friendPtr()
            emit theApp.friendList->friendUpdated(cur);   // the GUI keys the row by hash
        }
    }

    // High-ID conversion: if not low-ID, convert userIDHybrid to match userAddress.
    // IPv4 only — for an IPv6 peer toUint32() is 0, which would clobber the LowID the
    // peer was assigned; a v6 peer keeps the hybrid ID read from the hello above.
    if (m_userAddress.isIPv4()) {
        if (!hasLowID() || m_userIDHybrid == 0 || m_userIDHybrid == m_userAddress.toNetworkUint32())
            m_userIDHybrid = m_userAddress.toUint32();
    }

    // Set info packets received flag
    m_infoPacketsReceived |= InfoPacketState::EDonkeyProtPack;

    // MFC BaseClient.cpp:658-661: if CT_EMULE_VERSION was in the HELLO,
    // set both EMuleProtPack and emuleProtocol.  processMuleInfoPacket()
    // also sets EMuleProtPack (harmless |= idempotent).
    if (bIsMule) {
        m_emuleProtocol = true;
        m_infoPacketsReceived |= InfoPacketState::EMuleProtPack;
    }

    if (bPrTag)
        m_isHybrid = true;

    // eMuleQt: modstring + HTTP cache bit, which only eMuleQt sends (no own tag, see Opcodes.h)
    m_emuleQtVersion = bIsMule && m_supportsHttpCache ? parseEmuleQtModVersion(m_modVersion) : 0;

    initClientSoftwareVersion();

    // A hello on a TCP connection: the hash goes with a real address.
    if (theApp.clientCensus)
        theApp.clientCensus->noteSeen(m_userHash.data(), m_userAddress);
    if (theApp.routeCensus)
        theApp.routeCensus->note(isIPv6Connection() ? RouteCensus::Route::Ed2kIPv6 : RouteCensus::Route::Ed2kIPv4,
                                 m_userHash.data());

    if (m_isHybrid)
        m_sharedDirectories = true;

    // Version comes last in the hello, so the ghost mod check runs after the loop
    m_helloEmuleVersion = rawEmuleVersion;
    m_ghostModReason = bIsMule && !hasReadableModVersion(m_modVersion) && !m_isHybrid && !m_isMLDonkey
                           ? checkGhostMod(seenTags, rawEmuleVersion, false)
                           : QString();

    // Xtreme checks after the whole hello (srchybrid/BaseClient.cpp:1080-1162)
    runAntiLeecher(dlpTagReason, dlpMd4Tag);

    return bIsMule;
}

// ===========================================================================
// sendHelloPacket — MFC BaseClient.cpp:890-910
// ===========================================================================


namespace {

// Up overhead by packet kind — the mirror of the receive side in ClientReqSocket.cpp.
// MFC books at each call site; one table keeps the two directions in step.
void bookUpOverhead(const Packet& packet)
{
    auto* stats = theApp.statistics;
    if (!stats)
        return;

    if (packet.prot == OP_EDONKEYPROT) {
        switch (packet.opcode) {
        case OP_REQUESTFILENAME:
        case OP_SETREQFILEID:
        case OP_FILEREQANSNOFIL:
        case OP_REQFILENAMEANSWER:
        case OP_FILESTATUS:
        case OP_HASHSETREQUEST:
        case OP_HASHSETANSWER:
        case OP_STARTUPLOADREQ:
        case OP_ACCEPTUPLOADREQ:
        case OP_CANCELTRANSFER:
        case OP_OUTOFPARTREQS:
        case OP_REQUESTPARTS:
        case OP_QUEUERANK:
            stats->addUpDataOverheadFileRequest(packet.size);
            return;
        default:
            break;
        }
    } else if (packet.prot == OP_EMULEPROT) {
        switch (packet.opcode) {
        case OP_REQUESTSOURCES:
        case OP_ANSWERSOURCES:
        case OP_REQUESTSOURCES2:
        case OP_ANSWERSOURCES2:
            stats->addUpDataOverheadSourceExchange(packet.size);
            return;
        case OP_REQUESTPARTS_I64:
        case OP_QUEUERANKING:
        case OP_FILEDESC:
        case OP_AICHREQUEST:
        case OP_AICHANSWER:
        case OP_AICHFILEHASHREQ:
        case OP_AICHFILEHASHANS:
        case OP_HASHSETREQUEST2:
        case OP_HASHSETANSWER2:
        case OP_MULTIPACKET:
        case OP_MULTIPACKETANSWER:
        case OP_MULTIPACKET_EXT:
        case OP_MULTIPACKET_EXT2:
        case OP_MULTIPACKETANSWER_EXT2:
        case OP_REASKCALLBACKTCP:   // buddy relay, MFC ClientUDPSocket.cpp:220
            stats->addUpDataOverheadFileRequest(packet.size);
            return;
        default:
            break;
        }
    }
    stats->addUpDataOverheadOther(packet.size);
}

} // namespace

void UpDownClient::sendHelloPacket()
{
    if (!m_socket) {
        logDebug(QStringLiteral("sendHelloPacket: NO SOCKET, skipping"));
        return;
    }

    SafeMemFile data;
    data.writeUInt8(16); // userhash size
    sendHelloTypePacket(data);

    auto packet = std::make_unique<Packet>(data, OP_EDONKEYPROT, OP_HELLO);
    logDebug([&]() -> QString { return QStringLiteral("sendHelloPacket: sending OP_HELLO size=%1 to %2:%3")
                 .arg(packet->size).arg(m_socket->peerAddress().toString()).arg(m_socket->peerPort()); });
    bookUpOverhead(*packet);
    m_socket->sendPacket(std::move(packet));
    m_helloAnswerPending = true;
}

// ===========================================================================
// sendHelloAnswer — MFC BaseClient.cpp:1092-1108
// ===========================================================================

void UpDownClient::sendHelloAnswer()
{
    if (!m_socket)
        return;

    SafeMemFile data;
    sendHelloTypePacket(data);

    // Via sendPacket() so the answer lands in the overhead statistics, as MFC does
    // (BaseClient.cpp:902).
    auto packet = std::make_unique<Packet>(data, OP_EDONKEYPROT, OP_HELLOANSWER);
    sendPacket(std::move(packet));
    m_helloAnswerPending = false;

    if (thePrefs.verbose())
        logDebug([&]() -> QString { return QStringLiteral("sendHelloAnswer: sent OP_HELLOANSWER to %1:%2")
                     .arg(m_socket->peerAddress().toString())
                     .arg(m_socket->peerPort()); });
}

// ===========================================================================
// sendHelloTypePacket — MFC BaseClient.cpp:911-1052
// ===========================================================================

void UpDownClient::sendHelloTypePacket(SafeMemFile& data)
{
    // Write our user hash
    const auto hash = thePrefs.userHash();
    data.writeHash16(hash.data());

    // Write our client ID
    data.writeUInt32(theApp.getID());

    // Write our port
    data.writeUInt16(theApp.advertisedTcpPort());

    // Determine if we need buddy tags (Low-ID + have buddy for Kad callback)
    const bool sendBuddyTags = theApp.clientList && theApp.clientList->getBuddy()
                                && theApp.isFirewalled();
    UpDownClient* buddy = sendBuddyTags ? theApp.clientList->getBuddy() : nullptr;

    // IPv6 / extended-capability MOD tags (additive; a legacy peer skips unknown tags,
    // so only the exact count matters). CT_MOD_MISCOPTIONS is always sent; the address
    // tags are sent only when we actually have the value.
    const bool haveYourIP    = !m_userAddress.isNull();          // the peer's IP as we see it
    const Address ourIPv6    = theApp.publicIPv6();
    // The single advertise gate — shared with the Kad source publish and the server login.
    const bool haveIPv6      = theApp.shouldAdvertisePublicIPv6();
    const bool haveBuddyIPv6 = buddy && !buddy->userIPv6().isNull();

    const uint32 tagCount = (sendBuddyTags ? 9u : 7u)
                          + 1u                            // CT_MOD_MISCOPTIONS (always)
                          + (haveYourIP    ? 1u : 0u)     // CT_MOD_YOUR_IP
                          + (haveIPv6      ? 1u : 0u)     // CT_MOD_IP_V6
                          + (haveBuddyIPv6 ? 1u : 0u);    // CT_EMULE_SERVINGBUDDYIPV6
    data.writeUInt32(tagCount);

    // CT_NAME — our nickname
    Tag(CT_NAME, thePrefs.nick()).writeTagToFile(data, UTF8Mode::Raw);

    // CT_VERSION — eDonkey version
    Tag(CT_VERSION, static_cast<uint32>(EDONKEYVERSION)).writeTagToFile(data);

    // CT_EMULE_UDPPORTS — (kadPort << 16) | udpPort
    // MFC: Kad port is 0 when not connected; uses external port when connected + verified
    const uint16 kadPortVal = ownAdvertisedKadPort();
    const uint32 udpPorts = (static_cast<uint32>(kadPortVal) << 16) | theApp.advertisedUdpPort();
    Tag(CT_EMULE_UDPPORTS, udpPorts).writeTagToFile(data);

    // CT_EMULE_MISCOPTIONS1 — capability bits
    // MFC: NoViewShared = (CanSeeShares() == vsfaNobody), Preview = (CanSeeShares() != vsfaNobody)
    const bool noViewShared = (thePrefs.viewSharedFilesAccess() == 0); // 0 = nobody
    const bool supportPreview = (thePrefs.viewSharedFilesAccess() != 0);
    const uint32 miscOpts1 =
        (static_cast<uint32>(1) << 29) | // AICH version = 1
        (static_cast<uint32>(1) << 28) | // Unicode
        (static_cast<uint32>(4) << 24) | // UDP version
        (static_cast<uint32>(1) << 20) | // Data compression
        (static_cast<uint32>((theApp.clientCredits && theApp.clientCredits->cryptoAvailable()) ? 3 : 0) << 16) | // Secure ident (MFC: CryptoAvailable() ? 3 : 0)
        // MFC: deprecated - hardcode 4 (was SOURCEEXCHANGE2_VERSION), will be set back
        // to 3 with next release due to bug in earlier eMule versions.
        // Use SupportsSourceEx2 and new opcodes instead.
        (static_cast<uint32>(4) << 12) | // Source exchange
        (static_cast<uint32>(2) <<  8) | // Extended requests
        (static_cast<uint32>(1) <<  4) | // Comments
        (static_cast<uint32>(0) <<  3) | // Peer cache (not supported)
        (static_cast<uint32>(noViewShared ? 1 : 0) <<  2) | // No view shared (MFC: vsfaNobody)
        (static_cast<uint32>(1) <<  1) | // Multi packet
        (static_cast<uint32>(supportPreview ? 1 : 0) <<  0);  // Preview (MFC: != vsfaNobody)
    Tag(CT_EMULE_MISCOPTIONS1, miscOpts1).writeTagToFile(data);

    // CT_EMULE_MISCOPTIONS2 — more capability bits
    // MFC: DirectUDPCallback = Kad running && firewalled && !firewalled UDP && verified
    const bool directUDPCallback =
        kad::Kademlia::instance() && kad::Kademlia::instance()->isRunning()
        && theApp.isFirewalled()
        && kad::UDPFirewallTester::isOpenAndVerified();
    const uint32 miscOpts2 =
        (static_cast<uint32>(KADEMLIA_VERSION) << 0) | // Kad version
        (static_cast<uint32>(1) <<  4) | // Large files
        (static_cast<uint32>(1) <<  5) | // Ext multi packet
        // bit 6 reserved
        (static_cast<uint32>(thePrefs.cryptLayerSupported() ? 1 : 0) << 7) |
        (static_cast<uint32>(thePrefs.cryptLayerRequested() ? 1 : 0) << 8) |
        (static_cast<uint32>(thePrefs.cryptLayerRequired()  ? 1 : 0) << 9) |
        (static_cast<uint32>(1) << 10) | // Source exchange 2
        (static_cast<uint32>(1) << 11) | // Captcha
        (static_cast<uint32>(directUDPCallback ? 1 : 0) << 12) | // Direct UDP callback (MFC: conditional)
        (static_cast<uint32>(1) << 13);  // File identifiers
    Tag(CT_EMULE_MISCOPTIONS2, miscOpts2).writeTagToFile(data);

    // CT_EMULE_VERSION — (compatClient << 24) | (majVer << 17) | (minVer << 10) | (upVer << 7)
    // MFC: upper byte (m_byCompatibleClient) is 0 = standard eMule. Non-zero triggers
    // "eMule Compat" label in other clients' InitClientSoftwareVersion().
    const uint32 emuleVer =
        (static_cast<uint32>(0) << 24) |                          // compatible client = 0 (standard eMule)
        (static_cast<uint32>(SEND_EMULE_VERSION_MJR) << 17) |    // major
        (static_cast<uint32>(SEND_EMULE_VERSION_MIN) << 10) |    // minor
        (static_cast<uint32>(SEND_EMULE_VERSION_UPD) <<  7);     // update (0=a, 1=b, ...)
    Tag(CT_EMULE_VERSION, emuleVer).writeTagToFile(data);

    // CT_MOD_VERSION — identify ourselves as eMule Qt. 3rd parties read this form, keep it;
    // with MODMISC_HTTPCACHE below it is how eMuleQt peers tell each other apart.
    Tag(CT_MOD_VERSION, QStringLiteral("eMule Qt " EMULE_VERSION_STRING)).writeTagToFile(data);

    // CT_MOD_MISCOPTIONS — extended capability bitfield. We advertise IPv6, Extended
    // Source Exchange and HTTP Cache. ExtSX rides at source-exchange version 1: each
    // per-source record is a self-describing tag block, so it cannot desync a correct
    // tag-skipping reader. Both ends gate on this bit before using the tag-block format;
    // a legacy peer that lacks it gets the classic fixed-format SX2 records unchanged.
    //
    // MODMISC_HTTPCACHE is advertised unconditionally, the way MFC advertised its
    // PeerCache bit: it says "I can parse OP_HTTPCACHE", not "I have it switched on".
    // Whether we act on an offer is a local decision made in HttpCacheManager, and a
    // peer must be free to change that at runtime without re-handshaking.
    Tag(CT_MOD_MISCOPTIONS,
        static_cast<uint32>(MODMISC_IPV6 | MODMISC_EXTXS | MODMISC_EXTXS_SKIPTAGS
                            | MODMISC_HTTPCACHE | MODMISC_KADCALLBACK_CRYPT
                            | (natt::NatRendezvous::quicAvailable() ? MODMISC_NATT_QUIC : 0u)))
        .writeTagToFile(data);

    // CT_MOD_YOUR_IP — tell the peer the address we see it coming from, so it can learn
    // its own public IP. uint32 (network order) for IPv4, hash16 for IPv6.
    if (haveYourIP) {
        if (m_userAddress.isIPv6())
            Tag(CT_MOD_YOUR_IP, m_userAddress.ipv6Bytes().data()).writeTagToFile(data);
        else
            Tag(CT_MOD_YOUR_IP, m_userAddress.toNetworkUint32()).writeTagToFile(data);
    }

    // CT_MOD_IP_V6 — our public IPv6 as a 16-byte hash tag (only when we have one).
    if (haveIPv6)
        Tag(CT_MOD_IP_V6, ourIPv6.ipv6Bytes().data()).writeTagToFile(data);

    // CT_EMULE_BUDDYIP + CT_EMULE_BUDDYUDP — MFC: sent when firewalled with buddy
    if (sendBuddyTags) {
        Tag(CT_EMULE_BUDDYIP, buddy->connectAddress().toNetworkUint32()).writeTagToFile(data);
        Tag(CT_EMULE_BUDDYUDP, static_cast<uint32>(buddy->udpPort())).writeTagToFile(data);
    }

    // CT_EMULE_SERVINGBUDDYIPV6 — our serving buddy's public IPv6 (hash16), so a v6 peer
    // can reach us through the buddy over IPv6.
    if (haveBuddyIPv6)
        Tag(CT_EMULE_SERVINGBUDDYIPV6, buddy->userIPv6().ipv6Bytes().data()).writeTagToFile(data);

    // Write server info
    if (theApp.serverConnect && theApp.serverConnect->isConnected()) {
        if (auto* srv = theApp.serverConnect->currentServer()) {
            data.writeUInt32(srv->ipAddress().toNetworkUint32());
            data.writeUInt16(srv->port());
        } else {
            data.writeUInt32(0);
            data.writeUInt16(0);
        }
    } else {
        data.writeUInt32(0);
        data.writeUInt16(0);
    }
}

// ===========================================================================
// sendMuleInfoPacket — MFC BaseClient.cpp:695-732
// ===========================================================================

void UpDownClient::sendMuleInfoPacket(bool answer)
{
    if (!m_socket)
        return;

    SafeMemFile data;
    // eMule version byte: BCD of the minor version (0.50a sends 0x50, 0.70b sends 0x70).
    // MFC builds it by formatting the minor as decimal and re-reading it as hex
    // (Emule.cpp:1277). The major is always 0 and is not part of the encoding.
    data.writeUInt8(((SEND_EMULE_VERSION_MIN / 10) << 4) | (SEND_EMULE_VERSION_MIN % 10));
    data.writeUInt8(EMULE_PROTOCOL); // protocol version

    constexpr uint32 tagCount = 7;
    data.writeUInt32(tagCount);

    Tag(ET_COMPRESSION, static_cast<uint32>(1)).writeTagToFile(data);
    Tag(ET_UDPVER, static_cast<uint32>(4)).writeTagToFile(data);
    Tag(ET_UDPPORT, static_cast<uint32>(theApp.advertisedUdpPort())).writeTagToFile(data);
    Tag(ET_SOURCEEXCHANGE, static_cast<uint32>(3)).writeTagToFile(data); // MFC: hardcodes 3 (legacy compat); MISCOPTIONS1 uses version 4
    Tag(ET_COMMENTS, static_cast<uint32>(1)).writeTagToFile(data);
    Tag(ET_EXTENDEDREQUEST, static_cast<uint32>(2)).writeTagToFile(data);

    // ET_FEATURES — secure ident + preview bits
    // MFC: bits 0-1 = CryptoAvailable() (RSA key for secure ident), NOT cryptLayerSupported (transport obfuscation)
    // MFC: bit 7 = preview = (CanSeeShares() != vsfaNobody)
    const bool previewEnabled = (thePrefs.viewSharedFilesAccess() != 0);
    const uint32 features =
        (static_cast<uint32>((theApp.clientCredits && theApp.clientCredits->cryptoAvailable()) ? 3 : 0)) | // sec ident (bits 0-1)
        (static_cast<uint32>(previewEnabled ? 1 : 0) << 7); // preview (bit 7)
    Tag(ET_FEATURES, features).writeTagToFile(data);

    const uint8 opcode = answer ? OP_EMULEINFOANSWER : OP_EMULEINFO;
    auto packet = std::make_unique<Packet>(data, OP_EMULEPROT, opcode);
    bookUpOverhead(*packet);
    m_socket->sendPacket(std::move(packet));
}

// ===========================================================================
// processMuleInfoPacket — MFC BaseClient.cpp:734-887
// ===========================================================================

void UpDownClient::processMuleInfoPacket(const uint8* data, uint32 size)
{
    SafeMemFile file(data, size);

    // MFC: reset compatible client — stale value from Hello must not leak through
    m_compatibleClient = 0;

    const uint8 prevEmuleVersion = m_emuleVersion;
    m_emuleVersion = file.readUInt8();
    const uint8 protVersion = file.readUInt8();

    // Must be our protocol
    if (protVersion != EMULE_PROTOCOL)
        return;

    // MFC: version fixup — 0x2B is treated as 0x22
    if (m_emuleVersion == 0x2B)
        m_emuleVersion = 0x22;

    // Set implicit version-based capabilities for old clients (MFC exact logic)
    if (m_emuleVersion < 0x25 && m_emuleVersion > 0x22)
        m_udpVer = 1;
    if (m_emuleVersion < 0x25 && m_emuleVersion > 0x21)
        m_sourceExchange1Ver = 1;
    if (m_emuleVersion == 0x24)
        m_acceptCommentVer = 1;
    // MFC: >= 0x28 && !isMLDonkey → shared dirs
    if (m_emuleVersion >= 0x28 && !m_isMLDonkey)
        m_sharedDirectories = true;

    // Read tags
    const uint32 tagCount = readTagCount(file, kMaxWireTags);
    QString dlpTagReason;
    std::vector<HelloTagSeen> seenTags;
    seenTags.reserve(tagCount);

    for (uint32 i = 0; i < tagCount; ++i) {
        // Not UTF-8: MFC BaseClient.cpp:772 reads EMULEINFO tags as plain strings.
        Tag tag(file, false);
        seenTags.push_back({tag.nameId(), tag.isInt(), tag.isInt() ? static_cast<uint32>(tag.intValue()) : 0u});

        switch (tag.nameId()) {
        case ET_COMPRESSION:
            if (tag.isInt())
                m_dataCompVer = static_cast<uint8>(tag.intValue());
            break;

        case ET_UDPPORT:
            if (tag.isInt())
                m_udpPort = static_cast<uint16>(tag.intValue());
            break;

        case ET_UDPVER:
            if (tag.isInt())
                m_udpVer = static_cast<uint8>(tag.intValue());
            break;

        case ET_SOURCEEXCHANGE:
            if (tag.isInt())
                m_sourceExchange1Ver = static_cast<uint8>(tag.intValue());
            break;

        case ET_COMMENTS:
            if (tag.isInt())
                m_acceptCommentVer = static_cast<uint8>(tag.intValue());
            break;

        case ET_EXTENDEDREQUEST:
            if (tag.isInt())
                m_extendedRequestsVer = static_cast<uint8>(tag.intValue());
            break;

        case ET_COMPATIBLECLIENT:
            if (tag.isInt())
                m_compatibleClient = static_cast<uint8>(tag.intValue());
            break;

        case ET_FEATURES:
            if (tag.isInt()) {
                m_supportSecIdent = static_cast<uint8>(tag.intValue() & 0x03);
                m_supportsPreview = (tag.intValue() & 0x80) != 0;
            }
            break;

        case ET_MOD_VERSION:
            if (tag.isStr())
                m_modVersion = tag.strValue();
            else if (tag.isInt())
                m_modVersion = QString::number(tag.intValue());
            checkForGPLEvildoer();
            break;

        default:
            processUnknownInfoTag(tag, dlpTagReason);
            break;
        }
    }

    // If data compression is 0, zero out related capabilities
    if (m_dataCompVer == 0) {
        m_sourceExchange1Ver = 0;
        m_extendedRequestsVer = 0;
        m_acceptCommentVer = 0;
        m_udpPort = 0;
    }

    m_emuleProtocol = true;
    m_infoPacketsReceived |= InfoPacketState::EMuleProtPack;

    // Only re-parse version if Hello didn't already provide the full version
    // via CT_EMULE_VERSION (which sets m_emuleVersion=0x99). Re-parsing after
    // that would corrupt m_clientVersion, which was already converted from
    // the raw bitfield to makeClientVersion() decimal format.
    if (prevEmuleVersion != 0x99)
        initClientSoftwareVersion();

    // Ghost mod, as for the hello; the compatible client may come from either packet
    const uint32 infoVersion = m_helloEmuleVersion | (uint32(m_compatibleClient) << 24);
    m_ghostModInfoReason = !hasReadableModVersion(m_modVersion) && !m_isHybrid && !m_isMLDonkey
                               ? checkGhostMod(seenTags, infoVersion, true)
                               : QString();

    // Older clients send their mod string here (srchybrid/BaseClient.cpp:1499-1508)
    runAntiLeecher(dlpTagReason, false);
}

// ===========================================================================
// processMuleCommentPacket — MFC BaseClient.cpp:1054-1090 (simplified)
// ===========================================================================

void UpDownClient::processMuleCommentPacket(const uint8* data, uint32 size)
{
    SafeMemFile file(data, size);

    uint8 rating = file.readUInt8();

    QString comment;
    const uint32 commentLen = file.readUInt32();
    if (commentLen > 0) {
        const qint64 remaining = file.length() - file.position();
        if (remaining <= 0 || static_cast<qint64>(commentLen) > remaining)
            return;
        constexpr uint32 kMaxCommentWireBytes = 3u + static_cast<uint32>(MAXFILECOMMENTLEN) * 4u;
        if (commentLen > kMaxCommentWireBytes) {
            QByteArray raw(static_cast<qsizetype>(kMaxCommentWireBytes), Qt::Uninitialized);
            file.read(raw.data(), static_cast<qint64>(kMaxCommentWireBytes));
            // Capping raw bytes can split a trailing multi-byte UTF-8 codepoint, which would
            // fail stateless UTF-8 validation and fall back to Latin-1 mojibake. Trim up to 3
            // trailing bytes of an incomplete UTF-8 sequence before decoding.
            qsizetype trimmedLen = raw.size();
            qsizetype start = trimmedLen - 1;
            while (start > 0 && (trimmedLen - start) < 4
                   && (static_cast<uint8>(raw[start]) & 0xC0) == 0x80) {
                --start;
            }
            const auto lead = static_cast<uint8>(raw[start]);
            qsizetype expectedLen = 0;
            if ((lead & 0x80) == 0)
                expectedLen = 1;
            else if ((lead & 0xE0) == 0xC0)
                expectedLen = 2;
            else if ((lead & 0xF0) == 0xE0)
                expectedLen = 3;
            else if ((lead & 0xF8) == 0xF0)
                expectedLen = 4;
            if (expectedLen > 1 && (trimmedLen - start) < expectedLen)
                trimmedLen = start;
            raw.truncate(trimmedLen);
            SafeMemFile slice(raw);
            comment = slice.readString(true, static_cast<uint32>(trimmedLen));
        } else {
            comment = file.readString(true, commentLen);
        }
        if (comment.length() > MAXFILECOMMENTLEN)
            comment.truncate(MAXFILECOMMENTLEN);
    }
    if (thePrefs.wantsRatingDescLog()) {
        const QString fileName = m_reqFile ? m_reqFile->fileName() : QString();
        if (rating > 0)
            logDebug([&]() -> QString { return QStringLiteral("Rating for file '%1' received: %2").arg(argStr(fileName), argStr(rating)); });
        if (!comment.isEmpty())
            logDebug([&]() -> QString { return QStringLiteral("Description for file '%1' received: %2").arg(fileName, comment); });
    }

    // Spam filter, MFC BaseClient.cpp:1075-1091. The default list is the usual
    // link bait ("http://|www.|ftp." ...); a hit voids the whole submission,
    // rating included, because a peer advertising a URL is not rating the file.
    const QString filter = thePrefs.commentFilter();
    if (!comment.isEmpty() && !filter.isEmpty()) {
        const QString lower = comment.toLower();
        const QStringList terms = filter.split(QLatin1Char('|'), Qt::SkipEmptyParts);
        for (const QString& term : terms) {
            // The stored filter is already lower case; compare like for like.
            if (lower.contains(term)) {
                comment.clear();
                rating = 0;
                setSpammer(true);
                break;
            }
        }
    }

    // Only a surviving submission overwrites what this peer said before —
    // matching MFC, where a filtered comment leaves the earlier one standing
    // rather than silently erasing it.
    if (!comment.isEmpty() || rating > 0) {
        m_fileComment = comment;
        m_fileRating = rating;
        // The whole point of receiving this: fold it into the file's aggregate,
        // which is what the rating indicator draws. Without this call the value
        // was stored and never read by anything.
        if (m_reqFile)
            m_reqFile->updateFileRatingCommentAvail();
    }

    m_commentDirty = true;
}

// ===========================================================================
// sendPacket — helper
// ===========================================================================

bool UpDownClient::sendPacket(std::unique_ptr<Packet> packet, bool /*verifyConnection*/)
{
    if (!m_socket)
        return false;

    bookUpOverhead(*packet);
    m_socket->sendPacket(std::move(packet));
    return true;
}

// ===========================================================================
// checkHandshakeFinished
// ===========================================================================

void UpDownClient::setLastTriedToConnectNow()
{
    m_lastTriedToConnect = getTickCount();
}

bool UpDownClient::checkHandshakeFinished() const
{
    // MFC BaseClient.cpp:2403-2413: the only question is whether a HELLO of ours is still
    // waiting for its answer. The old test — both info packets seen — can never be true
    // for a pure eDonkey / MLDonkey / non-mule peer, which never sends the eMule one, so
    // such a peer was permanently "mid-handshake": never granted an upload slot in place,
    // never taken through onHandshakeCompleted() on an existing connection.
    // (MFC's IP_BOTH is a consumed edge, cleared inside InfoPacketsReceived(), and was
    // never meant as a lasting predicate; ours latches, which is what made it look usable.)
    return !m_helloAnswerPending;
}

// ===========================================================================
// Phase 3 — Connection Management
// Ported from MFC BaseClient.cpp lines 1238-1581
// ===========================================================================

// ===========================================================================
// tryToConnect — MFC BaseClient.cpp:1238-1478
// ===========================================================================

bool UpDownClient::tryToConnect(bool ignoreMaxCon, bool noCallbacks)
{
    if (m_connectingState != ConnectingState::None) {
        logDebug([&]() -> QString { return QStringLiteral("tryToConnect: already connecting (state=%1) for %2")
                     .arg(static_cast<int>(m_connectingState)).arg(userName()); });
        return true;
    }

    // Already connected — send file request directly for the new file.
    // This must be checked BEFORE the reask throttle: after doSwap() sets
    // state=None the source needs to re-request immediately, but the
    // throttle would block it for 1 minute.
    if (m_socket && m_socket->isConnected()) {
        if (thePrefs.logRawSocketPackets())
            logDebug([&]() -> QString { return QStringLiteral("tryToConnect: already connected, reqFile=%1 dlState=%2")
                         .arg(argStr(m_reqFile ? m_reqFile->fileName() : QStringLiteral("null")),
                              argStr(static_cast<int>(m_downloadState))); });
        // MFC BaseClient.cpp:1274-1282 runs the whole of ConnectionEstablished() here,
        // and its download-state switch (BaseClient.cpp:1541-1548) is what turns
        // DS_CONNECTING into a file request on the link we already hold. That switch is
        // in connectionEstablished(), which this branch must not call — the socket is
        // already up and a second hello would be spurious — so its three states are
        // handled inline. askForDownload() sets Connecting before calling here, so
        // without them a re-ask over an existing connection sends nothing at all.
        // DownloadState::None has no MFC counterpart and stays: it covers doSwap().
        if (m_reqFile && (m_downloadState == DownloadState::None
                          || m_downloadState == DownloadState::Connecting
                          || m_downloadState == DownloadState::WaitCallback
                          || m_downloadState == DownloadState::WaitCallbackKad)) {
            m_reaskPending = false;
            setDownloadState(DownloadState::Connected);
            sendFileRequest();
        }
        if (checkHandshakeFinished())
            onHandshakeCompleted();
        return true;
    }

    // Socket limit — MFC srchybrid/BaseClient.cpp:1290, including the override this used to
    // accept and ignore. Every caller that passes true has already committed to the
    // connection (an upload slot just allocated, a Kad probe, an answered callback), so
    // refusing them here loses the slot or the probe outright.
    // From here on a way out is a failed attempt: disconnected() reads this to drop the
    // source (MFC srchybrid/BaseClient.cpp:1285).
    m_connectingState = ConnectingState::Preconditions;

    if (thePrefs.disableEd2k()) {
        disconnected(QStringLiteral("eD2K is disabled"));
        return false;
    }
    if (!ignoreMaxCon && theApp.listenSocket && theApp.listenSocket->tooManySockets()) {
        logDebug(QStringLiteral("tryToConnect: too many sockets"));
        disconnected(QStringLiteral("Too many connections"));
        return false;
    }

    // Obfuscation settings that cannot meet — MFC BaseClient.cpp:1300-1308, which sits in
    // the same place and likewise refuses rather than trying plaintext. Every attempt
    // would fail at the handshake, so this is a connect saved, not one lost.
    if (isCryptLayerIncompatible(/*requireHash*/ false)) {
        disconnected(QStringLiteral("CryptLayer-Settings (Obfuscation) incompatible"));
        return false;
    }

    // The re-ask throttle that used to sit here has moved to askForDownload(), which is
    // where MFC keeps it (SetLastTriedToConnectTime, srchybrid/DownloadClient.cpp:186/193).
    // Here it applied to every caller, so an upload slot handed to a peer we had spoken to
    // in the last minute was silently never dialled — and addUpNextClient() then opened the
    // slot anyway.
    m_lastTriedToConnect = getTickCount();

    // Choose the address to dial when none is set yet. Prefer IPv6 for a peer that
    // advertised a reachable IPv6 and for which we have a public IPv6 — this bypasses
    // the IPv4 Low-ID restriction, since a v6-open peer accepts a direct inbound v6
    // connection even when its IPv4 side is firewalled. Otherwise fall back to the
    // High-ID → IPv4 derivation.
    // Note this is the *confidence* gate, not shouldAdvertisePublicIPv6(): dialling out over
    // v6 stays valid even when a server probed our inbound v6 and found it closed.
    // A LowID source whose IPv4 endpoint is already set (a Kad firewalled source, for
    // NAT-T) still gets the IPv6 dial: that IPv4 address only reaches it by callback.
    if (canDialIPv6() && (m_connectAddress.isNull() || (hasLowID() && !m_connectAddress.isIPv6()))) {
        if (!m_connectAddress.isNull())
            m_ipv4BeforeIPv6Dial = m_connectAddress;   // the IPv6 fallback goes back to it
        m_connectAddress = m_userIPv6;
    }
    else if (m_connectAddress.isNull() && !hasLowID())
        m_connectAddress = Address::fromHostOrder(m_userIDHybrid);

    // IP filter, on the address we are actually about to dial.  Received IPs are already
    // filtered where they enter (server sources, source exchange, Kad, incoming accepts),
    // but the list may have been reloaded since, so outgoing attempts are filtered too —
    // MFC BaseClient.cpp:1310-1330, which likewise resolves the target address first and
    // only then filters.  Address-typed, so an IPv6 target is checked against the v6
    // range table rather than skipped: it used to be gated on isIPv4(), which a v6-only
    // source fails, and running before the resolution above meant a v6-only source was
    // still null-addressed here and escaped the check either way.
    if (theApp.ipFilter && !m_connectAddress.isNull()
        && theApp.ipFilter->isFiltered(m_connectAddress, thePrefs.ipFilterLevel())) {
        if (thePrefs.logFilteredIPs()) {
            logDebug([&]() -> QString { return QStringLiteral("Refused to connect to filtered client (IP=%1) - IP filter (%2)")
                           .arg(ipstr(m_connectAddress), theApp.ipFilter->lastHitDescription()); });
        }
        if (theApp.statistics)
            theApp.statistics->addFilteredClient();
        disconnected(QStringLiteral("IPFilter"));   // drops it as a source, MFC :1318-1322
        return false;
    }

    // Checked again for safety: the address may have been banned since this source was added.
    // MFC BaseClient.cpp:1327-1336.
    if (theApp.clientList && !m_connectAddress.isNull()
        && theApp.clientList->isBannedClient(m_connectAddress)) {
        if (thePrefs.logBannedClients())
            logDebug([&]() -> QString { return QStringLiteral("Refused to connect to banned client %1 (IP=%2)")
                         .arg(userName(), ipstr(m_connectAddress)); });
        disconnected(QStringLiteral("Banned IP"));
        return false;
    }

    // Whether this peer takes the direct-TCP branch below. Computed once so the prechecks
    // and the branch itself cannot disagree — the branch mutates m_kadState on the way in.
    const bool dialDirectly = !hasLowID() || m_connectAddress.isIPv6()
                           || m_kadState == KadState::QueuedFwCheck
                           || m_kadState == KadState::QueuedFwCheckUDP;

    // ---- Immediate-fail prechecks for a peer we can only reach by callback ----
    // MFC BaseClient.cpp:1339-1372, previously not ported at all. Without them a peer with
    // no viable route was retried forever: every attempt walked all three callback branches,
    // fell out of the bottom and returned false, leaving the download state untouched so
    // nothing upstream ever learned the source was unreachable.
    //
    // Return value: MFC's TryToConnect returns true from these paths, but its bool means
    // "the client was not deleted" — it deletes on Disconnected() and this port never does,
    // leaving that to the ClientList reaper. The contract that survives the difference, and
    // the one every existing caller already assumes, is "did we start something": these
    // paths return false, which is also what lets addUpNextClient() decline to open a slot
    // it cannot use.
    if (!dialDirectly) {
        // The three routes, in the order the branches below try them.
        const bool directUdp = directUdpCallbackAvailable();
        const bool kadCallback = kadCallbackAvailable();
        const bool serverCallback = theApp.serverConnect
                                 && theApp.serverConnect->isLocalServer(
                                        m_serverAddress.toNetworkUint32(), m_serverPort);

        // The caller asked for a direct dial only — a Kad firewall check or a buddy request,
        // where a callback would answer a question we never asked.
        if (noCallbacks) {
            logDebug([&]() -> QString { return QStringLiteral("tryToConnect: callback wanted for a no-callback client %1")
                           .arg(userName()); });
            disconnected(QStringLiteral("LowID: no callback allowed"));
            return false;
        }

        // Both LowID on our server, and our IPv6 passed the server's dial-back: the server
        // tells the peer to dial our IPv6 (OP_IPV6_CALLBACK_REQUEST, ed2k-server#62). Tried
        // first: one server round trip, no punching. A refusal names the peer and goes on to
        // the routes below at once (ipv6CallbackFailed). Not MFC.
        if (ipv6CallbackAvailable() && getTickCount() >= m_ipv6CallbackSkipUntil) {
            SafeMemFile data;
            data.writeUInt32(m_userIDHybrid);
            auto packet = std::make_unique<Packet>(data, OP_EDONKEYPROT, OP_IPV6_CALLBACK_REQUEST);
            if (theApp.serverConnect->sendPacket(std::move(packet))) {
                m_connectingState = ConnectingState::ServerIPv6Callback;
                if (m_downloadState == DownloadState::Connecting)
                    setDownloadState(DownloadState::WaitCallback);
                if (theApp.clientList)
                    theApp.clientList->addConnectingClient(this);
                logDebug([&]() -> QString { return QStringLiteral("tryToConnect: IPv6 SERVER CALLBACK for lowID=%1")
                             .arg(m_userIDHybrid); });
                return true;
            }
        }

        // Both sides firewalled: no callback can work, as the peer would have to reach us.
        // A NAT rendezvous (server or Kad buddy introduces the two) can. Not MFC.
        if (theApp.isFirewalled() && theApp.natRendezvous && theApp.natRendezvous->canStart(*this)) {
            m_connectingState = ConnectingState::NatRendezvous;
            if (theApp.natRendezvous->start(*this)) {
                logDebug([&]() -> QString { return QStringLiteral("tryToConnect: NAT rendezvous for %1").arg(userName()); });
                return true;
            }
            m_connectingState = ConnectingState::Preconditions;
        }

        // HighID and no callback route: the peer's own server wakes it (foreign callback,
        // ed2k-server#40), we dial QUIC. Not MFC.
        if (!directUdp && !kadCallback && !serverCallback && !theApp.isFirewalled()
            && theApp.natRendezvous && theApp.natRendezvous->canStart(*this)) {
            m_connectingState = ConnectingState::NatRendezvous;
            if (theApp.natRendezvous->start(*this)) {
                logDebug([&]() -> QString { return QStringLiteral("tryToConnect: foreign callback for %1").arg(userName()); });
                return true;
            }
            m_connectingState = ConnectingState::Preconditions;
        }

        // No route at all — fail once instead of walking all three branches on every retry.
        if (!directUdp && !kadCallback && !serverCallback) {
            logDebug([&]() -> QString { return QStringLiteral("tryToConnect: no callback route available for %1")
                         .arg(userName()); });
            disconnected(QStringLiteral("LowID: no callback option available"));
            return false;
        }

        // Low-ID to Low-ID. MFC applies canDoCallback() to every Low-ID client
        // (srchybrid/BaseClient.cpp:1341); here it gates only the case the rule is actually
        // about — a relay through our server. Its two arms are "the callback must go via the
        // server, so we need a High ID there" and "the peer is on the same server we are, and
        // asking that server to call one of its own clients gets us banned". Neither premise
        // holds when we have our own direct-UDP or Kad-buddy route to the peer, and applying
        // it there would disable direct UDP callbacks outright whenever Kad happens to be
        // down — which is exactly the situation they exist for.
        //
        // Kept as a source rather than dropped, in the hope our own ID changes;
        // PartFile::process() revives it from this state.
        if (!directUdp && !kadCallback && !theApp.canDoCallback(this)) {
            logDebug([&]() -> QString { return QStringLiteral("tryToConnect: LowID->LowID, no callback route to %1")
                         .arg(userName()); });
            disconnected(QStringLiteral("LowID->LowID"));
            return false;
        }
    }

    // MFC BaseClient.cpp:1379 — track connecting client for 45s timeout
    if (theApp.clientList)
        theApp.clientList->addConnectingClient(this);

    // ---- Path 3: Normal outgoing TCP connection (high-ID clients) ----
    // MFC BaseClient.cpp:1383-1396. Also taken for an IPv6 target: a peer reachable
    // over IPv6 accepts a direct inbound connection regardless of its IPv4 Low-ID.
    if (dialDirectly) {
        // Transition Kad FW check states before connecting
        if (m_kadState == KadState::QueuedFwCheck)
            setKadState(KadState::ConnectingFwCheck);
        if (m_kadState == KadState::QueuedFwCheckUDP)
            setKadState(KadState::ConnectingFwCheckUDP);

        // Set download state so connectionEstablished() sends the file request.
        if (m_reqFile && m_downloadState == DownloadState::None)
            setDownloadState(DownloadState::Connecting);

        // Endpoint::toString() renders both families and brackets IPv6 ([addr]:port).
        // The old connectIP=0x%x field is gone on purpose: it came from toUint32(),
        // which is 0 for every IPv6 address — it printed 0.0.0.0 on exactly this branch.
        logDebug([&]() -> QString { return QStringLiteral("tryToConnect: DIRECT TCP to %1 (userIDHybrid=0x%2)")
                     .arg(Endpoint(m_connectAddress, m_userPort).toString())
                     .arg(m_userIDHybrid, 8, 16, QLatin1Char('0')); });

        m_connectingState = ConnectingState::DirectTCP;
        connect();
        return true;
    }

    // ---- Path 4: Direct Callback via UDP (firewalled but UDP open) ----
    // MFC BaseClient.cpp:1399-1413
    if (directUdpCallbackAvailable()) {
        m_connectingState = ConnectingState::DirectCallback;

        // Build connect options byte: MFC GetMyConnectOptions(true, false)
        // Bit 0: CryptLayer supported, Bit 1: CryptLayer requested,
        // Bit 2: CryptLayer required, Bit 3: Direct UDP callback (disabled for outgoing)
        const auto connectOpts = static_cast<uint8>(
            (static_cast<uint8>(thePrefs.cryptLayerSupported()) << 0) |
            (static_cast<uint8>(thePrefs.cryptLayerRequested()) << 1) |
            (static_cast<uint8>(thePrefs.cryptLayerRequired()) << 2));

        SafeMemFile data;
        data.writeUInt16(theApp.advertisedTcpPort());              // our TCP port
        data.writeHash16(thePrefs.userHash().data());  // our user hash
        data.writeUInt8(connectOpts);          // connection/crypto options

        auto packet = std::make_unique<Packet>(data, OP_EMULEPROT, OP_DIRECTCALLBACKREQ);
        if (theApp.clientUDP) {
            // Endpoint form: the uint32 overload takes host order, so passing
            // toNetworkUint32() there reversed the octets — and an IPv6 target
            // collapsed to 0 entirely.
            theApp.clientUDP->sendPacket(std::move(packet),
                                          Endpoint(m_connectAddress, m_kadPort),
                                          shouldReceiveCryptUDPPackets(),
                                          m_userHash.data(), false, 0);
        }

        logDebug([&]() -> QString { return QStringLiteral("tryToConnect: DIRECT CALLBACK via UDP to %1:%2")
                     .arg(argStr(m_connectAddress.toQHostAddress().toString()), argStr(m_kadPort)); });
        return true;
    }

    // ---- Paths 6 & 7: Server / Kad callback (firewalled, no direct UDP) ----
    // MFC BaseClient.cpp:1417-1418: set WaitCallback before callback attempts
    if (m_downloadState == DownloadState::Connecting)
        setDownloadState(DownloadState::WaitCallback);

    // Low-ID client — need callback via server
    if (hasLowID() && theApp.serverConnect && theApp.serverConnect->isConnected()) {
        // Check if the source is on the same server we're connected to. Not MFC: skipped
        // when this server/LowID already failed a callback and the buddy can take it.
        if (theApp.serverConnect->isLocalServer(m_serverAddress.toNetworkUint32(), m_serverPort)
            && !(serverCallbackKnownStale() && kadCallbackAvailable())) {
            // Send callback request via server
            SafeMemFile data;
            data.writeUInt32(m_userIDHybrid);
            auto packet = std::make_unique<Packet>(data, OP_EDONKEYPROT, OP_CALLBACKREQUEST);
            theApp.serverConnect->sendPacket(std::move(packet));
            m_connectingState = ConnectingState::ServerCallback;
            logDebug([&]() -> QString { return QStringLiteral("tryToConnect: SERVER CALLBACK for lowID=%1").arg(m_userIDHybrid); });
            return true;
        }
    }

    // Kademlia callback path — send KADEMLIA_CALLBACK_REQ via UDP to target's buddy.
    // Matches MFC BaseClient.cpp:1435-1449.
    if (kadCallbackAvailable()) {
        if (resolveBuddyAddress() && m_reqFile != nullptr) {
            sendKadCallback();
            return true;
        }
        // Buddy IP not in routing table — fall back to FindSource search
        // to locate the buddy on the DHT. Matches MFC BaseClient.cpp:1450-1471.
        if (m_reqFile != nullptr) {
            kad::UInt128 buddyKadId(m_buddyID.data());
            if (kad::Kademlia::instance()->getPrefs()->totalSource() > 0
                || kad::SearchManager::alreadySearchingFor(buddyKadId))
            {
                logDebug(QStringLiteral("tryToConnect: Buddy without known IP, FindSource lookup currently impossible"));
                return true;
            }
            auto* findSource = new kad::Search;
            findSource->setSearchType(kad::SearchType::FindSource);
            findSource->setTargetID(buddyKadId);
            // the payload we look for
            findSource->addFileID(kad::UInt128(m_reqFile->fileHash()));
            findSource->setGUIName(m_reqFile->fileName());
            if (kad::SearchManager::startSearch(findSource)) {
                m_connectingState = ConnectingState::KadCallback;
                setDownloadState(DownloadState::WaitCallbackKad);
                logDebug([&]() -> QString { return QStringLiteral("tryToConnect: started FindSource lookup for buddy of %1")
                             .arg(userName()); });
            } else {
                delete findSource;
            }
            return true;
        }
        logDebug([&]() -> QString { return QStringLiteral("tryToConnect: Kad buddy without known IP for %1").arg(userName()); });
        disconnected(QStringLiteral("LowID: buddy without known address"));
        return false;
    }

    logDebug([&]() -> QString { return QStringLiteral("tryToConnect: no viable connection path for %1 "
                            "(connectAddr=%2 lowID=%3 buddyValid=%4)")
                 .arg(argStr(userName()),
                      argStr(m_connectAddress.isNull() ? QStringLiteral("<none>")
                                                : Endpoint(m_connectAddress, m_userPort).toString()),
                      argStr(hasLowID()),
                      argStr(hasValidBuddyID())); });
    disconnected(QStringLiteral("No connection path"));
    return false;
}

// ===========================================================================
// fallBackToKadCallback — not MFC. A LowID that moved servers leaves a stale server/LowID
// with peers still on the old server; MFC keeps sending them dead OP_CALLBACKREQUESTs.
// ===========================================================================

bool UpDownClient::ipv6CallbackFailed(uint8 reason)
{
    if (m_connectingState != ConnectingState::ServerIPv6Callback)
        return false;

    // How long not to ask again for this source. The target not opted in (or gone, or us)
    // holds until it logs in again; a busy server or socket clears soon. 0: no dial came.
    uint64 holdMs = 60'000;
    switch (reason) {
    case IPV6CB_REFUSED_SELF:
    case IPV6CB_REFUSED_TARGET_GONE:
    case IPV6CB_REFUSED_NOT_OPTED_IN:
    case 0:
        holdMs = 30 * 60'000;
        break;
    default:
        break;
    }
    m_ipv6CallbackSkipUntil = getTickCount() + holdMs;
    logDebug([&]() -> QString { return QStringLiteral("IPv6 callback for %1 (lowID=%2) failed, reason %3: next route")
                 .arg(argStr(userName()), argStr(m_userIDHybrid), argStr(reason)); });

    if (theApp.clientList)
        theApp.clientList->removeConnectingClient(this);
    m_connectingState = ConnectingState::None;
    if (m_downloadState == DownloadState::WaitCallback)
        setDownloadState(DownloadState::Connecting);
    tryToConnect();
    return true;
}

bool UpDownClient::ipv6CallbackAvailable() const
{
    const ServerConnect* sc = theApp.serverConnect;
    if (!sc || !sc->isConnected() || !sc->isLowID() || !hasLowID())
        return false;
    const Server* server = sc->currentServer();
    constexpr uint8 verified = IPV6ST_HAVE | IPV6ST_REACHABLE | IPV6ST_PROBED;
    return server && server->ipv6CallbackOffered()
        && (theApp.publicIPv6Status() & verified) == verified
        && sc->isLocalServer(m_serverAddress.toNetworkUint32(), m_serverPort);
}

bool UpDownClient::fallBackToKadCallback()
{
    if (m_connectingState != ConnectingState::ServerCallback)
        return false;

    // Remember the failed record; later tries skip the server while it is unchanged
    m_staleCallbackServer = m_serverAddress;
    m_staleCallbackServerPort = m_serverPort;
    m_staleCallbackUserID = m_userIDHybrid;

    // Only a buddy with a known address; no FindSource lookup from here
    if (!kadCallbackAvailable() || m_reqFile == nullptr || !resolveBuddyAddress())
        return false;

    logDebug([&]() -> QString { return QStringLiteral("Server callback for %1 failed (lowID=%2), retrying via Kad buddy")
                 .arg(argStr(userName()), argStr(m_userIDHybrid)); });
    if (theApp.clientList) {
        // fresh connect timeout for the Kad attempt
        theApp.clientList->removeConnectingClient(this);
        theApp.clientList->addConnectingClient(this);
    }
    sendKadCallback();
    return true;
}

bool UpDownClient::fallBackFromDirectCallback()
{
    if (m_connectingState != ConnectingState::DirectCallback || m_callbackSlotSince == 0
        || !relayedCallbackAvailable())
        return false;

    logDebug([&]() -> QString { return QStringLiteral("Direct UDP callback for %1 not answered, trying the next route")
                 .arg(userName()); });
    if (theApp.clientList)
        theApp.clientList->removeConnectingClient(this);   // fresh timeout for the next one
    m_connectingState = ConnectingState::None;
    m_skipDirectCallback = true;
    tryToConnect(true);   // a refused dial ends in disconnected(), which frees the slot
    m_skipDirectCallback = false;
    return true;
}

// ===========================================================================
// connect — MFC BaseClient.cpp:1480-1497
// ===========================================================================

bool UpDownClient::connectOverTransport(std::shared_ptr<StreamTransport> transport)
{
    if (!transport)
        return false;
    if (m_socket && m_socket->isConnected()) {
        transport->close();
        return false;
    }
    if (m_socket)
        releaseSocket(/*destroy*/ true);
    m_connectAddress = transport->peerEndpoint().address();
    if (theApp.clientList)
        theApp.clientList->addConnectingClient(this);
    if (m_reqFile && (m_downloadState == DownloadState::None
                      || m_downloadState == DownloadState::LowToLowIP))
        setDownloadState(DownloadState::Connecting);
    logDebug([&]() -> QString { return QStringLiteral("connectOverTransport: %1 over NAT-T stream %2")
                 .arg(hasValidHash() ? md4str(userHash()) : QStringLiteral("(no hash yet)"),
                      transport->peerEndpoint().toString()); });
    m_connectingState = ConnectingState::DirectTCP;
    connect(std::move(transport));
    return true;
}

void UpDownClient::connect(std::shared_ptr<StreamTransport> transport)
{
    // Create a ClientReqSocket for this peer connection
    auto* reqSocket = new ClientReqSocket(this);
    if (!reqSocket->createSocket()) {
        logDebug([&]() -> QString { return QStringLiteral("connect: failed to create socket for %1").arg(userName()); });
        delete reqSocket;
        // Still connecting: the connect timeout cleans up (MFC BaseClient.cpp:1390)
        return;
    }

    setSocket(reqSocket);
    m_incomingConnection = false;   // we are dialling out

    // Register with ListenSocket for connection tracking; a dial counts against the
    // per-5-s limit (MFC CClientReqSocket::Create).
    if (theApp.listenSocket) {
        theApp.listenSocket->addSocket(reqSocket);
        theApp.listenSocket->addConnection();
    }

    // Connect socket signals
    QObject::connect(reqSocket, &ClientReqSocket::clientDisconnected,
                     this, [this, reqSocket](const QString& reason) {
        if (m_socket == reqSocket)   // a replaced socket must not tear down its successor
            disconnected(reason, true);
    });

    QObject::connect(reqSocket, &ClientReqSocket::extPacketReceived,
                     this, &UpDownClient::onExtPacketReceived);

    QObject::connect(reqSocket, &ClientReqSocket::packetForClient,
                     this, &UpDownClient::onPacketForClient);

    QObject::connect(reqSocket, &ClientReqSocket::helloReceived,
                     this, &UpDownClient::onHelloReceived);

    QObject::connect(reqSocket, &ClientReqSocket::fileRequestReceived,
                     this, &UpDownClient::onFileRequestReceived);

    QObject::connect(reqSocket, &ClientReqSocket::uploadRequestReceived,
                     this, &UpDownClient::onUploadRequestReceived);

    QObject::connect(reqSocket, &ClientReqSocket::socketConnected,
                     this, &UpDownClient::connectionEstablished);


    // Set up connection encryption if the peer supports/requests it and we have their hash.
    // MFC BaseClient.cpp:1487-1491.
    // MFC: IsCryptLayerEnabled() = cryptLayerSupported(), IsCryptLayerPreferred() = cryptLayerRequested()
    reqSocket->setObfuscationConfig(thePrefs.obfuscationConfig());
    bool encrypted = false;
    logDebug([&]() -> QString { return QStringLiteral("connect: encryption check — hasValidHash=%1 supportsCrypt=%2 prefCryptSupported=%3 requestsCrypt=%4 prefCryptRequested=%5")
                 .arg(hasValidHash()).arg(supportsCryptLayer()).arg(thePrefs.cryptLayerSupported())
                 .arg(requestsCryptLayer()).arg(thePrefs.cryptLayerRequested()); });
    if (hasValidHash()) {
        QString hashHex;
        for (int i = 0; i < 16; ++i)
            hashHex += QStringLiteral("%1").arg(userHash()[i], 2, 16, QLatin1Char('0'));
        logDebug([&]() -> QString { return QStringLiteral("connect: targetHash=%1").arg(hashHex); });
    }
    // Browse retry: peer closed our plain hello, its crypt flags are still unknown
    const bool browseRetry = std::exchange(m_browseObfuscatedDial, false)
                          && hasValidHash() && thePrefs.cryptLayerSupported();
    if (browseRetry
        || (hasValidHash() && supportsCryptLayer() && thePrefs.cryptLayerSupported()
            && (requestsCryptLayer() || thePrefs.cryptLayerRequested()))) {
        reqSocket->setConnectionEncryption(true, userHash(), false);
        encrypted = true;
    } else {
        // Explicitly mark the socket as plaintext so the send path
        // doesn't warn about an unknown encryption state.
        reqSocket->setConnectionEncryption(false, nullptr, false);
    }
    m_dialedPlain = !encrypted;

    if (transport) {
        // already connected end to end: the socket reads as connected and says so
        reqSocket->attachTransport(std::move(transport), /*announce*/ true);
        reqSocket->waitForOnConnect();
        m_connectingState = ConnectingState::DirectTCP;
        return;
    }

    // Configure proxy
    reqSocket->initProxySupport(thePrefs.proxySettings());

    // Initiate TCP connection. toQHostAddress() dials both families — an IPv6
    // m_connectAddress connects over IPv6, an IPv4 one exactly as before.
    const QHostAddress addr = m_connectAddress.toQHostAddress();
    logDebug([&]() -> QString { return QStringLiteral("connect: connectToHost(%1, %2) encrypted=%3 socketState=%4 fd=%5")
                 .arg(addr.toString()).arg(m_userPort)
                 .arg(encrypted)
                 .arg(static_cast<int>(reqSocket->state()))
                 .arg(reqSocket->socketDescriptor()); });

    reqSocket->connectToPeer(m_connectAddress, m_userPort);

    logDebug([&]() -> QString { return QStringLiteral("connect: after connectToHost — socketState=%1 fd=%2")
                 .arg(static_cast<int>(reqSocket->state()))
                 .arg(reqSocket->socketDescriptor()); });

    reqSocket->waitForOnConnect();

    m_connectingState = ConnectingState::DirectTCP;
}

// ===========================================================================
// wireIncomingSocket — production incoming connection handler
// ===========================================================================

void UpDownClient::wireIncomingSocket(ClientReqSocket* socket)
{
    setSocket(socket);
    socket->setClient(this);
    m_incomingConnection = true;

    QObject::connect(socket, &ClientReqSocket::clientDisconnected,
                     this, [this, socket](const QString& reason) {
        if (m_socket == socket)   // a replaced socket must not tear down its successor
            disconnected(reason, true);
    });

    QObject::connect(socket, &ClientReqSocket::helloReceived,
                     this, &UpDownClient::onHelloReceived);

    QObject::connect(socket, &ClientReqSocket::fileRequestReceived,
                     this, &UpDownClient::onFileRequestReceived);

    QObject::connect(socket, &ClientReqSocket::uploadRequestReceived,
                     this, &UpDownClient::onUploadRequestReceived);

    QObject::connect(socket, &ClientReqSocket::extPacketReceived,
                     this, &UpDownClient::onExtPacketReceived);

    QObject::connect(socket, &ClientReqSocket::packetForClient,
                     this, &UpDownClient::onPacketForClient);
}

// ===========================================================================
// connectionEstablished — MFC BaseClient.cpp:1499-1581
// ===========================================================================

void UpDownClient::connectionEstablished()
{
    logDebug([&]() -> QString { return QStringLiteral("connectionEstablished: peer=%1:%2 socket=%3")
                 .arg(argStr(m_socket ? m_socket->peerAddress().toString() : QStringLiteral("null")),
                      argStr(m_socket ? m_socket->peerPort() : 0),
                      argStr(m_socket ? QStringLiteral("valid") : QStringLiteral("null"))); });

    if (theApp.clientList)
        theApp.clientList->removeConnectingClient(this);

    m_connectingState = ConnectingState::None;

    // Send HELLO on outgoing connections if handshake not started
    logDebug([&]() -> QString { return QStringLiteral("connectionEstablished: handshakeFinished=%1 helloAnswerPending=%2 downloadState=%3")
                 .arg(checkHandshakeFinished()).arg(m_helloAnswerPending)
                 .arg(static_cast<int>(m_downloadState)); });
    // Only on an outgoing connection. On an accepted one the peer opened with OP_HELLO and
    // we have just answered it, so sending our own hello here would be a spurious extra
    // packet. MFC sends this from Connect() at dial time and relies on CEMSocket buffering
    // it; here the socketConnected signal is deliberately deferred past the RC4 handshake
    // (ClientReqSocket::onSocketConnected), which is the same moment in practice.
    if (!m_incomingConnection && !m_helloAnswerPending) {
        sendHelloPacket();
    }

    // Handle download state transitions including callback states.
    // Matches MFC BaseClient.cpp:1541-1548.
    if (m_downloadState == DownloadState::Connecting
        || m_downloadState == DownloadState::WaitCallback
        || m_downloadState == DownloadState::WaitCallbackKad)
    {
        m_reaskPending = false;                         // MFC BaseClient.cpp:1545
        if (m_helloAnswerPending) {
            // Outgoing: we sent OP_HELLO and owe the peer's OP_HELLOANSWER before we know
            // its extended-request version, so the request is built there instead.
            // The state stays as it is until then: MFC runs ConnectionEstablished() from
            // the hello answer (ListenSocket.cpp:229), so a peer that took the TCP
            // connection but has not answered still reads "Connecting", not "Asking".
            logDebug([&]() -> QString { return QStringLiteral("connectionEstablished: deferring file request until "
                                    "HELLO_ANSWER (downloadState=%1)")
                         .arg(static_cast<int>(m_downloadState)); });
            m_pendingFileRequest = true;
        } else {
            // Inbound (typically a LowID source answering our OP_CALLBACKREQUEST): its
            // OP_HELLO already carried everything, and no OP_HELLOANSWER will ever arrive
            // to release a deferred request. Send it now, as MFC does inline.
            logDebug([&]() -> QString { return QStringLiteral("connectionEstablished: sending file request inline "
                                    "(downloadState=%1)")
                         .arg(static_cast<int>(m_downloadState)); });
            setDownloadState(DownloadState::Connected);
            sendFileRequest();
        }
    }

    // Kademlia state handling
    switch (m_kadState) {
    case KadState::ConnectingFwCheck:
        setKadState(KadState::ConnectedFwCheck);
        {
            // MFC BaseClient.cpp — send ACK so the remote node knows its TCP port is reachable
            auto packet = std::make_unique<Packet>(OP_KAD_FWTCPCHECK_ACK, 0);
            packet->prot = OP_EMULEPROT;
            sendPacket(std::move(packet));
            kad::logKad(QStringLiteral("Kad: TCP firewall check of %1 connected, ACK sent")
                            .arg(ipstr(m_connectAddress)));
        }
        break;
    case KadState::QueuedBuddy:   // not MFC: a queued candidate that connected in first
    case KadState::ConnectingBuddy:
    case KadState::IncomingBuddy:
        setKadState(KadState::ConnectedBuddy);
        if (m_servedBuddy)
            kad::logKad(QStringLiteral("Kad: serving buddy %1").arg(kadBuddyInfo()));
        break;
    case KadState::ConnectingFwCheckUDP:
        kad::logKad(QStringLiteral("Kad: connected to %1 for the UDP firewall check, sending request").arg(argStr(userAddress().toString())));
        setKadState(KadState::FwCheckUDP);
        sendFirewallCheckUDPRequest();
        break;
    default:
        break;
    }

    // Chat session. While a friend attempt is carrying this connection the friend owns
    // the transition — it still has secure identification to wait for.
    // MFC srchybrid/BaseClient.cpp:1533-1539.
    if (m_chatState == ChatState::Connecting || m_chatState == ChatState::Chatting) {
        Friend* f = friendPtr();
        if (f && f->isTryingToConnect()) {
            f->updateFriendConnectionState(FriendConnectReport::Established);
            if (m_credits
                && m_credits->currentIdentState(m_connectAddress)
                       == IdentState::IdFailed)
            {
                f->updateFriendConnectionState(FriendConnectReport::SecureIdentFailed);
            }
        } else if (m_chatState == ChatState::Connecting) {
            setChatState(ChatState::Chatting);
            sendPendingChatMessage();
            emit chatStateChanged();
        }
    }
}

// ===========================================================================
// onHandshakeCompleted — MFC BaseClient.cpp:1550-1573
//
// See the declaration in UpDownClient.h for why these three blocks live here
// rather than in connectionEstablished().
// ===========================================================================

void UpDownClient::onHandshakeCompleted()
{
    // Packets queued by safeConnectAndSendPacket() while we were dialling. They go out
    // here, not in connectionEstablished(): on an outgoing connection that one runs at
    // TCP connect, and a peer drops whoever asks for something before saying hello.
    // MFC BaseClient.cpp:1575-1579 (its ConnectionEstablished runs after the hello).
    for (auto& packet : std::exchange(m_waitingPackets, {})) {
        if (m_socket) {
            bookUpOverhead(*packet);
            m_socket->sendPacket(std::move(packet));
        }
    }

    // (a) We owed this peer a file re-ask that askForDownload() delayed on one of its
    //     LowID paths, and it is now connected — send the request we held back.
    //     MFC BaseClient.cpp:1550-1556. The flag is cleared unconditionally, even when
    //     the inner guard rejects, so it cannot latch across the peer's next re-ask.
    //     (The in-flight *UDP* re-ask is a separate flag, m_udpPending, charged as a
    //     failure at the head of askForDownload().)
    if (m_reaskPending) {
        m_reaskPending = false;
        if (m_downloadState != DownloadState::None
            && m_downloadState != DownloadState::Downloading)
        {
            setDownloadState(DownloadState::Connected);
            sendFileRequest();
        }
    }

    // (b) The upload queue granted this client a slot and asked us to dial it; the
    //     handshake is now done, so activate the slot. MFC BaseClient.cpp:1558-1565.
    //     isDownloading() is an m_uploadingList membership test — without it we
    //     would promote clients that were never granted a slot at all.
    if (m_uploadState == UploadState::Connecting
        && theApp.uploadQueue && theApp.uploadQueue->isDownloading(this))
    {
        setUploadState(UploadState::Uploading);
        auto packet = std::make_unique<Packet>(OP_ACCEPTUPLOADREQ, 0);
        packet->prot = OP_EDONKEYPROT;
        sendPacket(std::move(packet));
    }
    // Not MFC (drops a sockless slot): a callback slot's socket, or one swapped in by
    // attachToAlreadyKnown, was never registered with the throttler at grant time
    if (theApp.uploadQueue)
        theApp.uploadQueue->attachUploadSocket(this);

    // (c) requestSharedFileList() armed the counter and dialled; send the request
    //     now. MFC BaseClient.cpp:1567-1573 — note the strict "== 1": once the peer
    //     answers with a directory list the counter becomes the directory count, and
    //     this must not re-fire. The counter is cleared by the answer handlers, not
    //     here, exactly as in MFC.
    if (m_fileListRequested == 1) {
        auto packet = std::make_unique<Packet>(
            m_sharedDirectories ? OP_ASKSHAREDDIRS : OP_ASKSHAREDFILES, 0);
        packet->prot = OP_EDONKEYPROT;
        sendPacket(std::move(packet));
    }

    // (d) not MFC: the hello gave the user hash a server source lacked; offer it to ed3k
    //     now (§14.2), eD2K goes on alongside. Else a queued source is re-asked over UDP
    //     and never reaches askForDownload()'s hint. A hard ed3k failure is retried here.
    offerEd3kAfterEd2k();
}

// ===========================================================================
// maybeBootstrapKadFromPeer — MFC ListenSocket.cpp:289-290
// ===========================================================================

void UpDownClient::maybeBootstrapKadFromPeer()
{
    // ed3k Kad first: its own checks (derived user hash, few contacts) are in the hook
    maybeSeedEd3kFromPeer();

    if (m_kadPort == 0 || m_kadVersion < KADEMLIA_VERSION2_47a)
        return;

    // KADEMLIA2_BOOTSTRAP_REQ goes out over UDPv4, and toUint32() is 0 for a v6
    // address — bootstrapping off an IPv6 peer would target 0.0.0.0.
    if (!m_userAddress.isIPv4())
        return;

    // Kademlia::bootstrap() already no-ops while connected and rate-limits itself to
    // one attempt per 10s, matching MFC CKademlia::Bootstrap — so calling it on every
    // qualifying hello is cheap. It wants host byte order, which toUint32() returns
    // (MFC does the same conversion with ntohl(GetIP())).
    if (auto* kadInst = kad::Kademlia::instance())
        kadInst->bootstrap(m_userAddress.toUint32(), m_kadPort);
}

// ===========================================================================
// releaseSocket
// ===========================================================================

void UpDownClient::releaseSocket(bool destroy)
{
    EMSocket* sock = m_socket;
    m_socket = nullptr;
    if (!sock)
        return;

    // Cut the wiring first: a dying socket must not report back, or its close would run
    // disconnected() again against whatever socket this client holds by then.
    QObject::disconnect(sock, nullptr, this, nullptr);

    auto* reqSocket = qobject_cast<ClientReqSocket*>(sock);
    if (!reqSocket)
        return;
    reqSocket->setClient(nullptr);   // checkTimeOut() reads it, and this client may go first
    if (destroy) {
        // safeDelete() does not unregister, and ListenSocket::process() would walk a
        // dangling pointer.
        if (theApp.listenSocket)
            theApp.listenSocket->removeSocket(reqSocket);
        reqSocket->safeDelete();
    }
}

// ===========================================================================
// disconnected — MFC BaseClient.cpp:1101-1233
// ===========================================================================

bool UpDownClient::disconnected(const QString& reason, bool fromSocket)
{
    logDebug([&]() -> QString { return QStringLiteral("Client disconnected: %1 reason: %2").arg(userName(), reason); });

    if (theApp.clientList)
        theApp.clientList->removeConnectingClient(this);

    // Read before it is cleared: a connect attempt that ended here never reached the peer.
    // A failure at our own proxy is not the peer's (MFC BaseClient.cpp:1185).
    const bool proxyFailed = m_socket && m_socket->proxyConnectFailed();
    const bool connectFailed = m_connectingState != ConnectingState::None && !proxyFailed;
    // Our direct IPv6 dial to a LowID source never got through: its v6 inbound is firewalled.
    // Forget the v6 route and reach it the LowID way (callback, NAT rendezvous). Not MFC.
    // Not for a Kad ip6 route that never said hello: it has no LowID route (§5.6.2)
    const bool kadRouteFailed = m_kadRouteHash.has_value() && isEd2kClient() && m_reqFile;
    const bool v6RouteFailed = !kadRouteFailed
                            && connectFailed && m_connectingState == ConnectingState::DirectTCP
                            && m_connectAddress.isIPv6() && hasLowID() && isEd2kClient()
                            && m_reqFile && m_downloadState == DownloadState::Connecting;
    const bool kadCallbackFailed = m_connectingState == ConnectingState::KadCallback
                                || m_downloadState == DownloadState::WaitCallbackKad;
    m_connectingState = ConnectingState::None;

    // Browse of a peer never met: it took the TCP dial, then closed our plain hello
    // unanswered. Likely requires obfuscation, so try once obfuscated. Not MFC.
    const bool retryBrowseObfuscated = m_fileListRequested == 1 && m_dialedPlain
        && !connectFailed && !proxyFailed && !m_incomingConnection
        && m_infoPacketsReceived == InfoPacketState::None
        && !m_supportsCryptLayer && hasValidHash() && thePrefs.cryptLayerSupported();
    // Kad callback dialled plain, its 0xAD came while the dial ran: the peer took the TCP
    // dial and closed the plain hello
    if (const auto crypt = std::exchange(m_callbackCryptRetry, nullptr);
        crypt && m_dialedPlain && !connectFailed && !proxyFailed && !m_incomingConnection
        && m_infoPacketsReceived == InfoPacketState::None && theApp.clientList) {
        // Queued, and by address: the socket is still being torn down, this client may be reaped
        QTimer::singleShot(0, theApp.clientList,
                           [target = m_connectAddress, port = m_userPort, fields = *crypt] {
            if (!theApp.clientList || vetKadCallbackTarget(target.toUint32(), port).isNull())
                return;
            kad::logKad(QStringLiteral("Kad: %1:%2 closed our plain dial, dialling again with its hash")
                            .arg(target.toString(), argStr(port)));
            dialKadCallbackRequester(target, port, &fields, true);
        });
    }
    m_dialedPlain = false;

    // The preview we were waiting for is not coming.
    if (m_previewReqPending) {
        m_previewReqPending = false;
        emit previewAnswerReceived(m_previewReqHash, {});
    }

    // Detach the socket so tryToConnect() can create a fresh one. One we did not get here from
    // is still live and is closed too — MFC BaseClient.cpp:1204-1208. Left wired, it kept
    // delivering packets and later ran this function again from its own close.
    noteUpSlotSocketGone();
    releaseSocket(/*destroy*/ !fromSocket);

    // A recovery request that was in flight is lost with the connection. Report it so
    // the part is asked of another source instead of stalling until this client is
    // reaped. MFC BaseClient.cpp:1134-1138.
    if (m_aichRequested) {
        m_aichRequested = false;
        AICHRecoveryHashSet::clientAICHRequestFailed(this);
    }

    // Reset handshake state so the next connection starts a fresh HELLO
    // exchange.  Without this, checkHandshakeFinished() returns true on
    // reconnect and connectionEstablished() never sends OP_HELLO.
    m_infoPacketsReceived = InfoPacketState::None;
    m_helloAnswerPending  = false;
    m_secIdentSent        = false;
    m_incomingConnection  = false;
    m_heldBrowseRequests.clear();
    m_browseIdentTimedOut = false;

    // Save session stats.
    // Connecting counts as well as Uploading: addUpNextClient() pushes the client onto
    // m_uploadingList on BOTH of its branches, so a client whose connect never completed
    // is still holding a slot. Clearing the state alone would leak it. MFC removes for
    // both states too (BaseClient.cpp:1118-1120).
    // A callback slot (#150) whose peer never called in goes back to waiting instead.
    const bool callbackRequeued = m_uploadState == UploadState::Connecting && theApp.uploadQueue
        && theApp.uploadQueue->requeueFailedCallback(this, QStringLiteral("Callback failed: ") + reason);
    if (!callbackRequeued
        && (m_uploadState == UploadState::Uploading || m_uploadState == UploadState::Connecting))
    {
        setUploadState(UploadState::None);
        if (theApp.uploadQueue)
            theApp.uploadQueue->removeFromUploadQueue(this, QStringLiteral("Disconnected: ") + reason);
    }
    m_upSlotInfoAtSocketGone.reset();   // not removed above: must not leak into a later slot

    // A hashset request that died with the connection goes back to the file, or no
    // other source is ever asked for it. MFC BaseClient.cpp:1143-1151.
    if (m_reqFile) {
        if (m_hashsetRequestingMD4)
            m_reqFile->setMD4HashsetNeeded(true);
        if (m_hashsetRequestingAICH)
            m_reqFile->setAICHPartHashsetNeeded(true);
    }
    m_hashsetRequestingMD4 = false;   // MFC BaseClient.cpp:1223-1224
    m_hashsetRequestingAICH = false;

    // A shared-file-list request died with the connection. Reset the counter, or
    // requestSharedFileList()'s "already in progress" refusal would latch forever.
    // MFC BaseClient.cpp:1152-1155.
    if (retryBrowseObfuscated) {
        logDebug([&]() -> QString { return QStringLiteral("Browse: %1 closed plain hello, retrying obfuscated")
                     .arg(dbgGetClientInfo()); });
        // Queued: the socket is still being torn down
        QTimer::singleShot(0, this, [this] {
            if (m_fileListRequested != 1 || m_socket)
                return;
            m_browseObfuscatedDial = true;
            tryToConnect(true);     // a refused dial lands in disconnected(), which reports it
            m_browseObfuscatedDial = false;
        });
    } else if (m_fileListRequested) {
        m_fileListRequested = 0;
        m_sharedDirsToAsk.clear();
        logStatusWarning(QStringLiteral("Failed to retrieve shared files from user %1")
                             .arg(statusName()));
    }

    // MFC BaseClient.cpp:1122-1192. A transfer that drops is still a good source: back on the
    // queue, where PartFile::process() re-asks it. A source waiting in the peer's queue or
    // with no needed parts is kept as it is. Dead, and no longer a source of anything:
    // one that never answered our file request, and one we could not reach at all.
    bool sourceDied = false;
    if (m_downloadState == DownloadState::Downloading) {
        noteDownloadSessionEndedByPeer();
        setDownloadState(DownloadState::OnQueue);
    } else {
        const bool unanswered = m_downloadState == DownloadState::Connected
                             || m_downloadState == DownloadState::ReqHashSet;
        // A download state that only exists during an attempt says the same as the
        // connecting state, for the callers that set one without the other.
        const bool unreachable = connectFailed
                              || (!proxyFailed
                                  && (m_downloadState == DownloadState::Connecting
                                      || m_downloadState == DownloadState::WaitCallback
                                      || m_downloadState == DownloadState::WaitCallbackKad))
                              || m_downloadState == DownloadState::Error;
        if (!isEd2kClient()) {
            // URL and HTTP Cache sources run their own retry and stay attached.
            if (unanswered || m_downloadState == DownloadState::Connecting)
                setDownloadState(DownloadState::None);
        } else if (v6RouteFailed) {
            logDebug([&]() -> QString { return QStringLiteral("IPv6 dial to LowID source %1 failed, trying its LowID route")
                         .arg(dbgGetClientInfo()); });
            m_openIPv6 = false;
            m_helloIPv6 = Address();   // no UDP re-ask there either
            // Back to the IPv4 endpoint a Kad source came with (NAT-T needs it); null
            // for the others, as before
            m_connectAddress = std::exchange(m_ipv4BeforeIPv6Dial, Address());
            setDownloadState(DownloadState::None);
            // Queued: the socket is still being torn down.
            QTimer::singleShot(0, this, [this] {
                if (m_reqFile && m_downloadState == DownloadState::None)
                    askForDownload();
            });
        } else if (unreachable && kadCallbackFailed && rerouteViaPointer()) {
            // Buddy gone: waits for the pointer's next candidate (ipv6-spec §5.6.1). Not MFC.
        } else if (unanswered && !unreachable && std::exchange(m_manualSwapGrace, false)) {
            // Manual A4AF swap re-asked over a link the peer then closed unanswered: kept,
            // PartFile::process() re-asks after MIN_REQUESTTIME. MFC drops it. Not MFC.
            if (thePrefs.wantsA4AFLog())
                logDebug([&]() -> QString { return QStringLiteral("Kept manually swapped source %1: link closed before the answer")
                             .arg(dbgGetClientInfo()); });
            setDownloadState(DownloadState::None);
        } else if ((unanswered || unreachable)
                   // a failed upload callback with no download side is not a dead source
                   && !(callbackRequeued && m_downloadState == DownloadState::None)) {
            sourceDied = unreachable;
            // No retry for this address from any record (ipv6-spec §5.6.2)
            if (kadRouteFailed && theApp.downloadQueue)
                theApp.downloadQueue->noteKadIPv6RouteFailed(m_userIPv6);
            dropAsDeadSource();
        }
    }

    // MFC's bDelete: is this client still needed for anything?
    bool unneeded = sourceDied;
    if (!sourceDied) {
        switch (m_downloadState) {
        case DownloadState::OnQueue:
        case DownloadState::TooManyConns:
        case DownloadState::NoNeededParts:
        case DownloadState::LowToLowIP:
            break;
        default:
            unneeded = m_uploadState != UploadState::OnUploadQueue;
        }
    }
    if (m_chatState != ChatState::None)
        unneeded = false;

    // Clear pending block requests on disconnect
    clearDownloadBlockRequests();

    // Reset chat state. A friend attempt may carry on from here — it can go looking for
    // the friend in Kad — so it decides what the session state becomes.
    // MFC srchybrid/BaseClient.cpp:1197-1200.
    if (Friend* f = friendPtr(); f && f->isTryingToConnect())
        f->updateFriendConnectionState(FriendConnectReport::Disconnected);
    else if (m_chatState == ChatState::Connecting)
        setChatState(ChatState::UnableToConnect);

    // Update friend's last-seen info
    if (m_friend) {
        m_friend->setLastUsedAddress(m_connectAddress);
        m_friend->setLastUsedPort(m_userPort);
        m_friend->setLastSeen(std::time(nullptr));
    }

    // GUI refresh
    emit updateDisplayedInfoRequested();

    m_sentCancelTransfer = false;

    // Handle Kad UDP firewall check cancellation/failure — MFC BaseClient.cpp:1109-1112
    if (m_kadState == KadState::QueuedFwCheckUDP
        || m_kadState == KadState::ConnectingFwCheckUDP) {
        kad::UDPFirewallTester::setUDPFWCheckResult(false, true, m_connectAddress.toUint32(), 0);
    } else if (m_kadState == KadState::FwCheckUDP) {
        kad::UDPFirewallTester::setUDPFWCheckResult(false, false, m_connectAddress.toUint32(), 0);
    } else if (m_kadState == KadState::ConnectedBuddy || m_kadState == KadState::ConnectingBuddy) {
        // MFC BaseClient.cpp:1113 warns for KS_CONNECTED_BUDDY; the failed dial is ours.
        kad::logKad(QStringLiteral("Kad: %1 link %2 closed (%3) after %4 s")
                        .arg(argStr(m_servedBuddy ? QStringLiteral("served buddy")
                             : m_kadState == KadState::ConnectingBuddy ? QStringLiteral("buddy candidate")
                                                                       : QStringLiteral("buddy")),
                             argStr(kadBuddyInfo()), argStr(reason),
                             argStr(std::time(nullptr) - m_kadStateSince)));
        if (m_kadState == KadState::ConnectingBuddy && !m_servedBuddy && theApp.clientList)
            theApp.clientList->noteFailedBuddyCandidate(*this);
        if (servedBuddyLinkWasSilent() && theApp.clientList)
            theApp.clientList->noteSilentServedBuddy(*this);
    } else if (m_kadState == KadState::ClaimingBuddy && theApp.clientList) {
        theApp.clientList->endBuddyClaim(*this, false, QStringLiteral("link closed (%1)").arg(reason));
    }
    // Dial to re-claim our lost buddy failed
    if (m_reclaimBuddyPort != 0) {
        m_reclaimBuddyPort = 0;
        if (theApp.clientList)
            theApp.clientList->noteFailedBuddyCandidate(*this);
    }
    setKadState(KadState::None);

    // Callers do not delete on this: ClientList::process() reaps a client nothing needs.
    return unneeded;
}

// ===========================================================================
// onSocketConnected — MFC BaseClient.cpp:2430-2439
// ===========================================================================

void UpDownClient::onSocketConnected(int errorCode)
{
    Q_UNUSED(errorCode);
    m_connectingState = ConnectingState::None;
}

// ===========================================================================
// Phase 3 — Protocol Utility
// ===========================================================================

// ===========================================================================
// resetFileStatusInfo
// ===========================================================================

void UpDownClient::resetFileStatusInfo()
{
    m_partStatus.clear();
    m_partCount = 0;
    m_completeSource = false;
    m_clientFilename.clear();
    // m_aichRequested deliberately survives, as in MFC (BaseClient.cpp:2040-2052): the
    // request is tracked globally, and clearing it here would orphan the entry and make
    // the answer look unrequested.
    m_hashsetRequestingMD4 = false;
    m_hashsetRequestingAICH = false;
    m_reqFileAICHHash.reset();   // MFC BaseClient.cpp:2050
    m_remoteQueueRank = 0;       // the rank was the old file's (MFC :2044)
}

// ===========================================================================
// infoPacketsReceived — called after handshake complete
// ===========================================================================

void UpDownClient::onInfoPacketsReceived()
{
    // ExtSX hands on LowIDs we have met (KnownFile::buildSrcInfoPacket)
    m_connectedOnce = true;

    // Not MFC: MFC sets the buddy only in ProcessKadList (ClientList.cpp:559-562). This is the
    // same rule a tick early, so never replaces a connected buddy. A served buddy (we relay
    // for it) is not our own buddy.
    if (m_kadState == KadState::ConnectedBuddy && !m_servedBuddy && theApp.clientList
        && theApp.clientList->buddyStatus() != BuddyStatus::Connected) {
        theApp.clientList->setBuddy(this, BuddyStatus::Connected);
    }

    // Our lost claimed buddy, dialled again: claim it on this link
    if (m_reclaimBuddyPort != 0 && theApp.clientList) {
        const uint16 kadPort = std::exchange(m_reclaimBuddyPort, 0);
        if (!theApp.clientList->takeBuddyOffer(*this, kadPort))
            kad::logKad(QStringLiteral("Kad: lost buddy %1 reached, no claim sent (buddy found "
                                       "meanwhile or no longer eligible)").arg(kadBuddyInfo()));
    }

    // Send SecureIdent state packet once per connection, only after BOTH
    // eDonkey and eMule info packets have been received.  MFC checks
    // GetInfoPacketsReceived() == IP_BOTH at every call site before calling
    // InfoPacketsReceived().  The m_secIdentSent flag still guards against
    // duplicate sends across the multiple call sites.
    // MFC tests GetInfoPacketsReceived() == IP_BOTH at each of its four call sites before
    // entering InfoPacketsReceived() (BaseClient.cpp:2029-2038). That test moved here when
    // checkHandshakeFinished() stopped meaning "both info packets seen". Unlike MFC we keep
    // the latch instead of consuming it back to None; m_secIdentSent is the duplicate guard.
    if ((m_infoPacketsReceived & InfoPacketState::Both) == InfoPacketState::Both &&
        m_supportSecIdent != 0 && m_credits && !m_secIdentSent) {
        m_secIdentSent = true;
        sendSecIdentStatePacket();
    }
    m_failedFileIdReqs = 0;
}

// ===========================================================================
// isBanned
// ===========================================================================

bool UpDownClient::isBanned() const
{
    // The ban is the 2 h entry in the IP list; the upload state only records that this
    // object earned one, and must not outlive it (MFC BaseClient.cpp:2054). With no
    // address there is no entry to expire, so the state is all there is.
    // Upload-only (anti-leecher) bans count: this gates the upload side.
    if (m_connectAddress.isNull() || !theApp.clientList)
        return m_uploadState == UploadState::Banned;
    return theApp.clientList->isUploadBannedClient(m_connectAddress);
}

bool UpDownClient::isFullyBanned() const
{
    if (m_connectAddress.isNull() || !theApp.clientList)
        return m_uploadState == UploadState::Banned && !m_uploadOnlyBan;
    return theApp.clientList->isBannedClient(m_connectAddress);
}

// ===========================================================================
// processEmuleQueueRank
// ===========================================================================

void UpDownClient::processEmuleQueueRank(const uint8* data, uint32 size)
{
    // MFC: strict 12-byte packet (uint16 rank + 10 bytes padding)
    if (size != 12)
        return;

    const uint16 rank = peekUInt16(data);
    setRemoteQueueFull(false);
    setRemoteQueueRank(rank, m_downloadState == DownloadState::OnQueue);
    checkQueueRankFlood();
}

// ===========================================================================
// processEdonkeyQueueRank
// ===========================================================================

void UpDownClient::processEdonkeyQueueRank(const uint8* data, uint32 size)
{
    if (size < 4)
        return;

    SafeMemFile file(data, size);
    const uint32 rank = file.readUInt32();
    setRemoteQueueRank(rank, m_downloadState == DownloadState::OnQueue);
    checkQueueRankFlood();
}

// ===========================================================================
// checkQueueRankFlood
// ===========================================================================

// A queue-rank packet we did not ask for. Three in a row without an intervening
// request is a flood (MFC DownloadClient.cpp:1997-2015). This used to only log — it
// now feeds the address-scoped two-strikes counter like the other detectors.
void UpDownClient::checkQueueRankFlood()
{
    if (m_queueRankPending) {
        // Solicited: this is the answer we were waiting for, so the streak resets.
        m_queueRankPending = false;
        m_unaskQueueRankRecv = 0;
        return;
    }

    // A client actively sending us data is exempt — its rank updates are part of a
    // legitimate transfer.
    if (m_downloadState == DownloadState::Downloading)
        return;

    if (m_unaskQueueRankRecv < 3)
        ++m_unaskQueueRankRecv;

    if (m_unaskQueueRankRecv == 3) {
        logDebug([&]() -> QString { return QStringLiteral("Queue rank flood detected from %1").arg(userName()); });
        registerBadRequest(QStringLiteral("QR flood"));
    }
}

// ===========================================================================
// requestSharedFileList
// ===========================================================================

void UpDownClient::requestSharedFileList()
{
    if (m_noViewSharedFiles) {
        logStatusWarning(QStringLiteral("User %1 does not allow viewing their shared files")
                             .arg(statusName()));
        return;
    }

    // MFC BaseClient.cpp:1783-1791. Arm the counter and connect; the request itself goes
    // out from onHandshakeCompleted() once the hello exchange is done. Sending it here
    // instead would mean giving up on every client we are not already connected to — and
    // would leave the counter at 0 at connect time, which is the value the whole
    // OP_ASKSHAREDDIRS answer chain keys off.
    if (m_fileListRequested != 0) {
        logStatusWarning(QStringLiteral("Requesting shared files from user %1 (%2) is already in progress")
                             .arg(argStr(statusName()), argStr(m_userIDHybrid)));
        return;
    }

    logStatusInfo(QStringLiteral("Requesting shared files from '%1'").arg(statusName()));
    m_fileListRequested = 1;
    m_sharedListShown = false;
    m_sharedDirsToAsk.clear();
    tryToConnect(true);
}

// ===========================================================================
// processSharedFileList
// ===========================================================================

void UpDownClient::processSharedFileList(const uint8* data, uint32 size, const QString& dir,
                                         bool directoryAnswer)
{
    if (m_fileListRequested <= 0) {
        logDebug([&]() -> QString { return QStringLiteral("processSharedFileList: unrequested response from %1").arg(userName()); });
        return;
    }

    // One answer, one count — flat list or directory, whatever its name
    // (MFC BaseClient.cpp:1795-1796).
    --m_fileListRequested;

    if (!data || size < 4 || !theApp.searchList)
        return;

    // Into the peer's own Search tab, not the current ED2K search (MFC BaseClient.cpp:1797)
    const uint32 fileCount = peekUInt32(data);
    uint32 searchID = 0;
    try {
        searchID = theApp.searchList->processClientSharedFiles(*this, data, size, dir);
    } catch (const std::exception& ex) {
        logDebug([&]() -> QString { return QStringLiteral("Malformed shared file list from %1: %2")
                       .arg(userName(), QString::fromUtf8(ex.what())); });
        searchID = m_searchID; // tab may exist already; show what did parse
    }
    if (searchID == 0)
        return;

    if (fileCount == 0 && !directoryAnswer)
        logStatusInfo(QStringLiteral("User %1 shares no files").arg(statusName()));

    emit sharedFileListReceived(
        QByteArray(reinterpret_cast<const char*>(m_userHash.data()), 16),
        userName(), searchID, !std::exchange(m_sharedListShown, true));
}

// ===========================================================================
// checkFailedFileIdReqs
// ===========================================================================

// MFC BaseClient.cpp:2538-2555. The hash matters: asking for a file we deliberately
// unshared, or one we are still downloading, is a legitimate miss and must not count —
// ignoring it (as this did) accumulated strikes against honest clients.
void UpDownClient::checkFailedFileIdReqs(const uint8* fileHash)
{
    if (fileHash) {
        if (theApp.sharedFileList && theApp.sharedFileList->isUnsharedFile(fileHash))
            return;
        if (theApp.downloadQueue && theApp.downloadQueue->fileByID(fileHash))
            return;
    }

    // Threshold 6, matching the reference. File-request floods are never exempt, not
    // even for a client we are downloading from.
    if (m_failedFileIdReqs < 6)
        ++m_failedFileIdReqs;

    if (m_failedFileIdReqs == 6) {
        logDebug([&]() -> QString { return QStringLiteral("FileReq flood detected from %1").arg(userName()); });
        registerBadRequest(QStringLiteral("FileReq flood"));
    }
}

// ===========================================================================
// sendPublicIPRequest
// ===========================================================================

void UpDownClient::sendPublicIPRequest()
{
    if (!m_socket)
        return;

    auto packet = std::make_unique<Packet>(OP_PUBLICIP_REQ, 0);
    packet->prot = OP_EMULEPROT;
    sendPacket(std::move(packet));
    m_needOurPublicIP = true;
}

// ===========================================================================
// processPublicIPAnswer
// ===========================================================================

void UpDownClient::processPublicIPAnswer(const uint8* data, uint32 size)
{
    if (size != 4)
        return;

    SafeMemFile file(data, size);
    const uint32 ip = file.readUInt32();

    // MFC: CUpDownClient::ProcessPublicIPAnswer() — BaseClient.cpp:3896. All three
    // guards matter: a peer is the least trustworthy public-IP source we have, and
    // this value feeds server UDP-key stamping, Kad key derivation and
    // EncryptedDatagramSocket. Without them any peer could dictate our public IP.
    if (!m_needOurPublicIP)
        return;  // unsolicited — we never asked this client

    m_needOurPublicIP = false;

    // theApp.publicIP() consults Kad first and the ED2K value second, so this one
    // check is what makes a peer answer the last resort of the three sources.
    if (theApp.publicIP() != 0 || isLowID(ip))
        return;

    theApp.setPublicIP(ip);  // expiry of stale server UDP keys happens in there
}

// ===========================================================================
// sendSharedDirectories
// ===========================================================================

void UpDownClient::sendSharedDirectories()
{
    if (!m_socket)
        return;

    // Pseudo names, never local paths (MFC BaseClient.cpp:2909-2931).
    std::vector<QString> dirs;
    if (theApp.sharedFileList) {
        dirs = theApp.sharedFileList->browseDirectoryNames();
        if (theApp.downloadQueue && theApp.downloadQueue->fileCount() > 0)
            dirs.push_back(QStringLiteral(OP_INCOMPLETE_SHARED_FILES));
        if (theApp.sharedFileList->hasSingleSharedFiles())
            dirs.push_back(QStringLiteral(OP_OTHER_SHARED_FILES));
    }

    SafeMemFile data;
    data.writeUInt32(static_cast<uint32>(dirs.size()));
    for (const auto& dir : dirs)
        data.writeString(dir, peerStringMode());

    auto packet = std::make_unique<Packet>(data, OP_EDONKEYPROT, OP_ASKSHAREDDIRSANS);
    sendPacket(std::move(packet));
}

// ===========================================================================
// safeConnectAndSendPacket
// ===========================================================================

bool UpDownClient::safeConnectAndSendPacket(std::unique_ptr<Packet> packet)
{
    if (!packet)
        return false;

    if (m_socket && m_socket->isConnected()) {
        // Connected but our hello is still unanswered: after the handshake.
        if (checkHandshakeFinished())
            sendPacket(std::move(packet));
        else
            m_waitingPackets.push_back(std::move(packet));
        return true;
    }

    // Queue packet for sending after connection
    m_waitingPackets.push_back(std::move(packet));
    return tryToConnect();
}

// ===========================================================================
// isObfuscatedConnectionEstablished
// ===========================================================================

bool UpDownClient::isObfuscatedConnectionEstablished() const
{
    if (m_socket && m_socket->isConnected())
        return m_socket->isObfuscating();
    return false;
}

// ===========================================================================
// isCryptLayerIncompatible
// ===========================================================================

bool UpDownClient::isCryptLayerIncompatible(bool requireHash) const
{
    const uint8 options = (m_supportsCryptLayer ? 0x01 : 0) | (m_requestsCryptLayer ? 0x02 : 0)
                        | (m_requiresCryptLayer ? 0x04 : 0);
    return cryptOptionsIncompatible(options, requireHash && !hasValidHash());
}

bool UpDownClient::weRequireCryptLayer()
{
    return thePrefs.cryptLayerSupported() && thePrefs.cryptLayerRequested()
        && thePrefs.cryptLayerRequired();
}

bool UpDownClient::cryptOptionsIncompatible(uint8 connectOptions, bool hashMissing)
{
    // MFC's accessors chain the flags (UpdownClient.h:208-210, Preferences.h:1388-1391).
    // Ours are raw bits and setConnectOptions() does not chain them, so do it here.
    const bool peerSupports = (connectOptions & 0x01) != 0;
    const bool peerRequires = (connectOptions & 0x07) == 0x07;
    const bool weRequire = weRequireCryptLayer();

    if (peerRequires && (!thePrefs.cryptLayerSupported() || hashMissing))
        return true;
    if (weRequire && (!peerSupports || hashMissing))
        return true;
    return false;
}

// ===========================================================================
// shouldReceiveCryptUDPPackets
// ===========================================================================

bool UpDownClient::shouldReceiveCryptUDPPackets() const
{
    // MFC BaseClient.cpp:2582. The Kad version this used to demand has nothing to do with
    // ed2k UDP obfuscation: an ed2k-only peer that asks for it was sent plaintext, which
    // it then drops — losing exactly the queue-rank refreshes the reask exists for.
    if (!thePrefs.cryptLayerSupported() || !m_supportsCryptLayer || !hasValidHash())
        return false;

    // MFC tests GetPublicIP() != 0, which is IPv4-only. A peer we reach over IPv6 is
    // keyed the same way and only needs us to know a public v6 address.
    const bool knowOwnAddress = theApp.publicIP() != 0
        || (m_connectAddress.isIPv6() && !theApp.publicIPv6().isNull());
    if (!knowOwnAddress)
        return false;

    return thePrefs.cryptLayerRequested() || m_requestsCryptLayer;
}

// ===========================================================================
// getUnicodeSupport
// ===========================================================================

uint8 UpDownClient::getUnicodeSupport() const
{
    return m_unicodeSupport ? 1 : 0;
}

// ===========================================================================
// downloadStateDisplayString
// ===========================================================================

QString UpDownClient::downloadStateDisplayString() const
{
    // downloaded over ed3k instead (ed3k §14.4), idle on eD2K
    if (m_ed3kRoute == Ed3kRoute::Preferred && m_downloadState == DownloadState::None)
        return QStringLiteral("ViaEd3k");
    return dbgGetDownloadState(m_downloadState);
}

// ===========================================================================
// uploadStateDisplayString
// ===========================================================================

// What the GUI maps to text (ClientStateText.h): the state, an upload slot split into
// Transferring / Standby by its position. uploadWait() is on top of that.
QString UpDownClient::uploadStateToken() const
{
    switch (m_uploadState) {
    case UploadState::OnUploadQueue: return QStringLiteral("OnQueue");
    case UploadState::Banned:        return QStringLiteral("Banned");
    case UploadState::Connecting:    return QStringLiteral("Connecting");
    case UploadState::Uploading:
        return theApp.uploadQueue
                   && m_slotNumber <= static_cast<uint32>(theApp.uploadQueue->maxActiveClientsShortTime())
            ? QStringLiteral("Transferring") : QStringLiteral("Standby");
    default:
        return {};
    }
}

UpDownClient::UpSlotWait UpDownClient::uploadWait() const
{
    // MFC shows IDS_US_STALLEDW4BR on GetPayloadInBuffer() == 0 (srchybrid/BaseClient.cpp:2496),
    // which flips on every block of a healthy slot. Sampled per process() tick instead.
    if (m_uploadState != UploadState::Uploading)
        return UpSlotWait::None;
    if (m_slotUnackedStuckMs >= kUnackedStuckMs)
        return UpSlotWait::Ack;
    if (m_slotNoRequestMs >= kWaitRequestShowMs)
        return UpSlotWait::Request;
    return UpSlotWait::None;
}

QString UpDownClient::uploadWaitToken() const
{
    switch (uploadWait()) {
    case UpSlotWait::Request: return QStringLiteral("Request");
    case UpSlotWait::Ack:     return QStringLiteral("Ack");
    case UpSlotWait::None:    break;
    }
    return {};
}

QString UpDownClient::uploadStateDisplayString() const
{
    // MFC CUpDownClient::GetUploadStateDisplayString (srchybrid/BaseClient.cpp:2480-2510).
    // The literals are MFC's own English resource strings, so the Uploads list reads the way
    // the reference screenshots do: IDS_ONQUEUE (emule.rc:2037), IDS_TRANSFERRING (:2038),
    // IDS_TRICKLING (:2700 — spelled "Standby", not "Trickling") and IDS_US_STALLEDW4BR
    // (:3623). Distinct from dbgGetUploadState(), which stays the debug spelling.
    switch (m_uploadState) {
    case UploadState::OnUploadQueue:
        return QCoreApplication::translate("UpDownClient", "On Queue");
    case UploadState::Banned:
        return QCoreApplication::translate("UpDownClient", "Banned");
    case UploadState::Connecting:
        return QCoreApplication::translate("UpDownClient", "Connecting");
    case UploadState::Uploading:
        // MFC shows this in advanced mode only
        if (thePrefs.showExtControls()) {
            switch (uploadWait()) {
            case UpSlotWait::Request:
                return QCoreApplication::translate("UpDownClient", "Stalled! Waiting for block request.");
            case UpSlotWait::Ack:
                return QCoreApplication::translate("UpDownClient", "Stalled! Waiting for acknowledgement.");
            case UpSlotWait::None:
                break;
            }
        }
        if (theApp.uploadQueue
            && m_slotNumber <= static_cast<uint32>(theApp.uploadQueue->maxActiveClientsShortTime()))
        {
            return QCoreApplication::translate("UpDownClient", "Transferring");
        }
        return QCoreApplication::translate("UpDownClient", "Standby");
    default:
        // MFC returns an empty string for US_NONE, and the known-clients list relies on it —
        // an idle peer shows a blank Upload Status cell rather than the word "None".
        return {};
    }
}

// ===========================================================================
// Phase 3 — Secure Identity
// Ported from MFC BaseClient.cpp lines 1820-2027
// ===========================================================================

// ===========================================================================
// sendPublicKeyPacket
// ===========================================================================

void UpDownClient::sendPublicKeyPacket()
{
    if (!m_credits || !m_socket)
        return;

    if (!theApp.clientCredits || !theApp.clientCredits->cryptoAvailable())
        return;

    // Send OUR public key (not the remote client's stored key)
    const uint8 keyLen = theApp.clientCredits->pubKeyLen();
    if (keyLen == 0)
        return;

    auto packet = std::make_unique<Packet>(OP_PUBLICKEY, 1 + keyLen);
    packet->prot = OP_EMULEPROT;
    packet->pBuffer[0] = static_cast<char>(keyLen);
    std::memcpy(packet->pBuffer + 1, theApp.clientCredits->publicKey(), keyLen);
    sendPacket(std::move(packet));

    if (thePrefs.logSecureIdent())
        logDebug([&]() -> QString { return QStringLiteral("sendPublicKeyPacket: keyLen=%1 to %2").arg(keyLen).arg(userName()); });

    m_secureIdentState = SecureIdentState::SignatureNeeded;
}

// ===========================================================================
// sendSignaturePacket
// ===========================================================================

void UpDownClient::sendSignaturePacket()
{
    if (!m_credits || !m_socket)
        return;

    if (!theApp.clientCredits || !theApp.clientCredits->cryptoAvailable())
        return;

    // MFC: bail out if we don't have the remote's public key yet —
    // will be called again from processPublicKeyPacket when it arrives
    if (m_credits->secIDKeyLen() == 0) {
        logDebug([&]() -> QString { return QStringLiteral("sendSignaturePacket: no remote public key yet for %1 — deferring").arg(userName()); });
        return;
    }

    // Signature requires a valid challenge from the peer
    if (m_credits->cryptRndChallengeFrom == 0) {
        logDebug([&]() -> QString { return QStringLiteral("sendSignaturePacket: no challenge available for %1").arg(userName()); });
        return;
    }

    // Determine signature version and IP challenge
    // MFC: v2 if bit 0 is NOT set. We will use v1 as default, except if only v2 is supported.
    const bool useV2 = !(m_supportSecIdent & 1);
    uint32 challengeIP = 0;
    uint8 chaIPKind = 0;  // V1 default: no IP binding (MFC: byChaIPKind = 0)

    if (useV2) {
        // MFC: when clientID is 0 or low-ID, use remote client's IP.
        // Also handles serverConnect == null (Kad-only mode).
        if (theApp.serverConnect && !theApp.serverConnect->isLowID()
            && theApp.serverConnect->clientID() != 0) {
            challengeIP = theApp.serverConnect->clientID();
            chaIPKind = kCryptCipLocalClient;
        } else {
            challengeIP = m_userAddress.toNetworkUint32();
            chaIPKind = kCryptCipRemoteClient;
        }
    }

    uint8 sig[200];
    uint8 sigLen = theApp.clientCredits->createSignature(
        m_credits, sig, sizeof(sig), challengeIP, chaIPKind);

    if (sigLen == 0) {
        logDebug([&]() -> QString { return QStringLiteral("sendSignaturePacket: signature creation failed for %1").arg(userName()); });
        return;
    }

    // Build OP_SIGNATURE packet: [sigLen:1][sigData:sigLen] + optional [ipKind:1] for v2
    // MFC: siglen + 1 + static_cast<int>(bUseV2)
    const uint32 packetSize = sigLen + 1 + static_cast<uint32>(useV2);
    auto packet = std::make_unique<Packet>(OP_SIGNATURE, packetSize, OP_EMULEPROT);
    packet->pBuffer[0] = static_cast<char>(sigLen);
    std::memcpy(packet->pBuffer + 1, sig, sigLen);

    if (useV2)
        packet->pBuffer[1 + sigLen] = static_cast<char>(chaIPKind);

    sendPacket(std::move(packet));
    m_secureIdentState = SecureIdentState::AllRequestsSend;
}

// ===========================================================================
// processPublicKeyPacket
// ===========================================================================

void UpDownClient::processPublicKeyPacket(const uint8* data, uint32 size)
{
    // Track before validating: MFC records the client on entry, so a peer cannot dodge
    // the per-address accounting by sending a malformed key.
    if (theApp.clientList)
        theApp.clientList->addTrackClient(this);

    // MFC: strict validation — keyLen must fill entire packet, size 10-250
    if (!m_socket || !m_credits || !data || size < 10 || size > 250 || data[0] != size - 1)
        return;

    if (!theApp.clientCredits || !theApp.clientCredits->cryptoAvailable())
        return;

    if (m_credits->setSecureIdent(data + 1, data[0])) {
        if (thePrefs.logSecureIdent())
            logDebug([&]() -> QString { return QStringLiteral("processPublicKeyPacket: stored %1-byte key from %2, state=%3")
                         .arg(argStr(data[0]), argStr(userName()), argStr(static_cast<int>(m_secureIdentState))); });
        // MFC: If we were waiting to send our signature (deferred because we
        // didn't have the remote's public key yet), send it now.
        if (m_secureIdentState == SecureIdentState::SignatureNeeded)
            sendSignaturePacket();
        else if (m_secureIdentState == SecureIdentState::KeyAndSigNeeded)
            logDebug(QStringLiteral("processPublicKeyPacket: invalid state IS_KEYANDSIGNEEDED"));
    } else {
        logDebug([&]() -> QString { return QStringLiteral("processPublicKeyPacket: setSecureIdent failed for %1 (keyLen=%2)")
                     .arg(argStr(userName()), argStr(data[0])); });
    }
}

// ===========================================================================
// processSignaturePacket
// ===========================================================================

void UpDownClient::processSignaturePacket(const uint8* data, uint32 size)
{
    // MFC: strict size validation
    if (!m_socket || !m_credits || !data || size > 250 || size < 10)
        return;

    // MFC: exact V1/V2 detection based on packet structure
    uint8 chaIPKind;
    if (data[0] == size - 1) {
        // V1: sigLen fills the rest of the packet
        chaIPKind = 0;
    } else if (data[0] == size - 2 && (m_supportSecIdent & 2) > 0) {
        // V2: sigLen + 1 byte for IP kind at end
        chaIPKind = data[size - 1];
    } else {
        return;
    }

    if (!theApp.clientCredits || !theApp.clientCredits->cryptoAvailable())
        return;

    // Prevent duplicate signatures from the same IP (MFC uses GetIP())
    if (m_lastSignatureAddress == m_userAddress) {
        logDebug([&]() -> QString { return QStringLiteral("processSignaturePacket: duplicate signature from %1").arg(userName()); });
        return;
    }

    // Must have their public key
    if (m_credits->secIDKeyLen() == 0) {
        logDebug([&]() -> QString { return QStringLiteral("processSignaturePacket: no public key stored for %1").arg(userName()); });
        return;
    }

    // Must have a valid challenge
    if (m_credits->cryptRndChallengeFor == 0) {
        logDebug([&]() -> QString { return QStringLiteral("processSignaturePacket: no challenge for %1").arg(userName()); });
        return;
    }

    m_lastSignatureAddress = m_userAddress;

    // Over a NAT-T stream a LowID peer signs the IPv4 it sees our UDP at, which may not
    // be our TCP address (ed2k-server#40).
    Address seenAs;
    if (natRoute() == NatRoute::Quic && m_userAddress.isIPv4() && theApp.clientUDP)
        seenAs = theApp.clientUDP->keyIPFor(Endpoint(m_userAddress, 0));
    bool verified = theApp.clientCredits->verifyIdent(m_credits, data + 1, data[0], m_userAddress, chaIPKind,
                                                      seenAs);
    if (verified && theApp.clientCensus)
        theApp.clientCensus->noteIdentified(m_userHash.data());
    if (thePrefs.logSecureIdent())
        logDebug([&]() -> QString { return QStringLiteral("processSignaturePacket: sigLen=%1 chaIPKind=%2 verified=%3 for %4")
                     .arg(data[0]).arg(chaIPKind).arg(verified).arg(userName()); });

    // A friend attempt waiting on authentication has been waiting for exactly this.
    // MFC srchybrid/BaseClient.cpp:1962-1972.
    if (Friend* f = friendPtr(); f && f->isTryingToConnect()) {
        f->updateFriendConnectionState(verified ? FriendConnectReport::UserHashVerified
                                                : FriendConnectReport::SecureIdentFailed);
    }

    answerHeldBrowseRequests();
}

// ===========================================================================
// sendSecIdentStatePacket
// ===========================================================================

void UpDownClient::sendSecIdentStatePacket()
{
    // MFC: SendSecIdentStatePacket() — BaseClient.cpp:1977-2006
    if (!m_socket || !extProtocolAvailable())
        return;
    if (!theApp.clientCredits || !theApp.clientCredits->cryptoAvailable())
        return;
    if (!m_credits)
        return;

    // MFC state logic: need key → KeyAndSigNeeded, need sig → SignatureNeeded,
    // already verified from this IP → skip entirely (don't send Unavailable).
    uint8 state;
    if (m_credits->secIDKeyLen() == 0) {
        state = static_cast<uint8>(SecureIdentState::KeyAndSigNeeded);
    } else if (m_lastSignatureAddress != m_userAddress) {
        state = static_cast<uint8>(SecureIdentState::SignatureNeeded);
    } else {
        // Already verified from this IP — MFC returns without sending.
        return;
    }

    SafeMemFile data;
    data.writeUInt8(state);

    // MFC always regenerates the challenge: dwRandom = rand() + 1
    // We must do the same to avoid stale challenges from previous connections.
    // Unpredictable: a seeded PRNG challenge could be precomputed by the peer
    m_credits->cryptRndChallengeFor = QRandomGenerator::system()->generate() | 1; // ensure non-zero
    data.writeUInt32(m_credits->cryptRndChallengeFor);

    auto packet = std::make_unique<Packet>(data, OP_EMULEPROT, OP_SECIDENTSTATE);
    sendPacket(std::move(packet));

    if (thePrefs.logSecureIdent())
        logDebug([&]() -> QString { return QStringLiteral("sendSecIdentStatePacket: state=%1 challenge=%2 to %3")
                     .arg(state).arg(m_credits->cryptRndChallengeFor).arg(userName()); });
}

// ===========================================================================
// processSecIdentStatePacket
// ===========================================================================

void UpDownClient::processSecIdentStatePacket(const uint8* data, uint32 size)
{
    // MFC: exact 5 bytes required
    if (size != 5)
        return;

    if (!m_credits)
        return;

    // Extract the 4-byte random challenge the remote wants us to sign
    m_credits->cryptRndChallengeFrom = peekUInt32(data + 1);

    if (thePrefs.logSecureIdent()) {
        logDebug([&]() -> QString { return QStringLiteral("processSecIdentStatePacket: state=%1 size=%2 credits=%3 challenge=%4")
                     .arg(data[0]).arg(size)
                     .arg(QLatin1StringView(m_credits ? "yes" : "null"))
                     .arg(m_credits->cryptRndChallengeFrom); });
    }

    // MFC state mapping: 0→Unavailable, 1→SignatureNeeded, 2→KeyAndSigNeeded
    switch (data[0]) {
    case 0:
        m_secureIdentState = SecureIdentState::Unavailable;
        break;
    case 1:
        m_secureIdentState = SecureIdentState::SignatureNeeded;
        sendSignaturePacket();  // may defer if remote key not yet available
        break;
    case 2:
        m_secureIdentState = SecureIdentState::KeyAndSigNeeded;
        sendPublicKeyPacket();
        sendSignaturePacket();  // may defer if remote key not yet available
        break;
    default:
        break;
    }
}

// ===========================================================================
// hasPassedSecureIdent
// ===========================================================================

bool UpDownClient::hasPassedSecureIdent(bool passIfUnavailable) const
{
    if (!m_credits) {
        return passIfUnavailable;
    }

    const Address& identAddr = !m_userAddress.isNull() ? m_userAddress : m_connectAddress;
    const IdentState state = m_credits->currentIdentState(identAddr);
    if (state == IdentState::Identified)
        return true;

    if (passIfUnavailable && state == IdentState::NotAvailable)
        return true;

    return false;
}

// ===========================================================================
// Phase 3 — Chat & Captcha
// Ported from MFC BaseClient.cpp lines 2625-2811
// ===========================================================================

// ===========================================================================
// processChatMessage
// ===========================================================================

void UpDownClient::processChatMessage(SafeMemFile& data, uint32 length)
{
    // MFC CUpDownClient::ProcessChatMessage (srchybrid/BaseClient.cpp:2625-2763)
    const bool isFriend = m_friend != nullptr;

    // msgSecure is stricter than MFC's option of that name, which only asks for a
    // user name (BaseClient.cpp:2628) — deliberate, see the default in Preferences.
    if ((thePrefs.msgOnlyFriends() && !isFriend)
        || (thePrefs.msgSecure() && !hasPassedSecureIdent(false))) {
        if (!m_messageFiltered)
            logDebug([&]() -> QString { return QStringLiteral("Filtered message from '%1'").arg(statusName()); });
        m_messageFiltered = true;
        return;
    }

    QByteArray raw(static_cast<qsizetype>(length), Qt::Uninitialized);
    data.read(raw.data(), length);
    QString message = QString::fromUtf8(raw);
    // The length cap may have cut a character in two
    while (message.endsWith(QChar::ReplacementCharacter))
        message.chop(1);
    if (message.isEmpty())
        return;

    if (checkDlpChatSpam(message))
        return;

    // Word filter
    const bool advSpamFilter = thePrefs.enableSpamFilter();
    const QStringList keywords = thePrefs.messageFilter().split(QLatin1Char('|'));
    for (const auto& keyword : keywords) {
        const QString trimmed = keyword.trimmed();
        if (trimmed.isEmpty() || !message.contains(trimmed, Qt::CaseInsensitive))
            continue;
        if (advSpamFilter && !isFriend && m_messagesSent == 0) {
            setSpammer(true);
            endChatSession();
        }
        logDebug([&]() -> QString { return QStringLiteral("Message from '%1' matched filter '%2'")
                     .arg(statusName(), trimmed); });
        return;
    }

    // Captcha: outranks the checks below — whoever solves it is no spam bot
    if (advSpamFilter && thePrefs.useChatCaptchas() && !isFriend
        && m_messagesSent == 0 && m_messagesReceived == 0
        && m_chatCaptchaState != ChatCaptchaState::CaptchaSolved)
    {
        if (m_chatCaptchaState != ChatCaptchaState::ChallengeSent) {
            sendCaptchaChallenge(message);
            return;
        }

        // The message after a challenge is the answer; anything before it is ignored
        const QString answer = message.trimmed().right(m_captchaChallenge.length());
        const bool solved = !m_captchaChallenge.isEmpty()
                         && answer.compare(m_captchaChallenge, Qt::CaseInsensitive) == 0;
        m_captchaChallenge.clear();

        auto result = std::make_unique<Packet>(OP_CHATCAPTCHARES, 1, OP_EMULEPROT, false);
        if (!solved) {
            m_chatCaptchaState = ChatCaptchaState::None;
            m_captchaPendingMsg.clear();
            result->pBuffer[0] = m_captchasSent < 3 ? 1 : 2;   // 2: no tries left
        } else {
            // Not persistent; from here on the message counter keeps the peer through
            m_chatCaptchaState = ChatCaptchaState::CaptchaSolved;
            message = std::exchange(m_captchaPendingMsg, QString());
            m_captchasSent = 0;
            result->pBuffer[0] = 0;
        }
        if (!safeConnectAndSendPacket(std::move(result)) || !solved)
            return;
    }

    if (advSpamFilter && !isFriend) {
        bool isSpam = m_isSpammer;
        if (!isSpam && m_messagesSent == 0) {
            // A link in a message we never answered, or four of them unanswered
            static const QStringList kUrlIndicators = QStringLiteral(
                "http:|www.|.de |.net |.com |.org |.to |.tk |.cc |.fr |ftp:|ed2k:|https:|ftp."
                "|.info|.biz|.uk|.eu|.es|.tv|.cn|.tw|.ws|.nu|.jp").split(QLatin1Char('|'));
            isSpam = m_messagesReceived > 3
                  || std::ranges::any_of(kUrlIndicators, [&message](const QString& token) {
                         return message.contains(token);
                     });
        }
        if (isSpam) {
            logDebug([&]() -> QString { return QStringLiteral("'%1' has been marked as spammer").arg(statusName()); });
            setSpammer(true);
            endChatSession();
            return;
        }
    }

    // Counted only when shown (MFC CChatSelector::ProcessMessage)
    incMessagesReceived();
    emit chatMessageReceived(m_username, message);
}

// ===========================================================================
// sendChatMessage
// ===========================================================================

void UpDownClient::sendPendingChatMessage()
{
    if (m_pendingChatMessage.isEmpty() || !m_socket || !m_socket->isConnected())
        return;
    sendChatMessage(takePendingChatMessage());
}

void UpDownClient::setSpammer(bool v)
{
    if (v)
        ban(QStringLiteral("Identified as Spammer"));
    else if (m_isSpammer && isBanned())
        unBan();
    m_isSpammer = v;
}

void UpDownClient::endChatSession()
{
    m_chatState = ChatState::None;
    m_chatCaptchaState = ChatCaptchaState::None;
    (void)takePendingChatMessage();
    emit chatStateChanged();
}

void UpDownClient::sendChatMessage(const QString& message)
{
    if (!m_socket || message.isEmpty())
        return;

    // MFC CChatSelector::SendText (srchybrid/ChatSelector.cpp:285-296)
    incMessagesSent();
    setSpammer(false);
    if (m_chatCaptchaState == ChatCaptchaState::CaptchaRecv)
        m_chatCaptchaState = ChatCaptchaState::SolutionSent;   // this message is the answer
    else if (m_chatCaptchaState != ChatCaptchaState::SolutionSent)
        m_chatCaptchaState = ChatCaptchaState::Accepting;      // a challenge may come back

    sendChatPacket(message);
}

// ===========================================================================
// processCaptchaRequest
// ===========================================================================

void UpDownClient::processCaptchaRequest(SafeMemFile& data)
{
    // Only as the reply to a message we just sent (MFC srchybrid/BaseClient.cpp:2765-2797);
    // otherwise any peer could push images at us.
    if (m_chatCaptchaState != ChatCaptchaState::Accepting) {
        logDebug([&]() -> QString { return QStringLiteral("Unrequested captcha from %1 ignored").arg(statusName()); });
        return;
    }

    try {
        // Tags, for future use
        for (uint32 i = data.readUInt8(); i > 0; --i)
            Tag tag(data, true);
    } catch (const FileException&) {
        logDebug([&]() -> QString { return QStringLiteral("Captcha from %1: bad tags").arg(statusName()); });
        return;
    }

    // A small captcha, not a wallpaper
    const qint64 imgSize = data.length() - data.position();
    if (imgSize <= 128 || imgSize >= 4096) {
        logDebug([&]() -> QString { return QStringLiteral("Captcha from %1: bad image size %2").arg(argStr(statusName()), argStr(imgSize)); });
        return;
    }
    QByteArray imgData(static_cast<qsizetype>(imgSize), Qt::Uninitialized);
    data.read(imgData.data(), static_cast<uint32>(imgSize));

    // The BMP header says how much memory a decode takes; check dims before decoding.
    QBuffer buffer(&imgData);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer, "BMP");
    const QSize dims = reader.size();
    if (!dims.isValid()
        || dims.height() <= 10 || dims.height() >= 50
        || dims.width() <= 10 || dims.width() >= 150) {
        logDebug([&]() -> QString { return QStringLiteral("Captcha from %1: refused image (%2x%3)")
                     .arg(argStr(statusName()), argStr(dims.width()), argStr(dims.height())); });
        return;
    }
    QImage captchaImg = reader.read();
    if (captchaImg.isNull()
        || captchaImg.height() <= 10 || captchaImg.height() >= 50
        || captchaImg.width() <= 10 || captchaImg.width() >= 150) {
        logDebug([&]() -> QString { return QStringLiteral("Captcha from %1: not a usable image").arg(statusName()); });
        return;
    }

    m_chatCaptchaState = ChatCaptchaState::CaptchaRecv;
    emit captchaRequestReceived(m_username, captchaImg);
}

// ===========================================================================
// processCaptchaReqRes
// ===========================================================================

void UpDownClient::processCaptchaReqRes(uint8 status)
{
    // Meaningful only while our answer is out (MFC srchybrid/BaseClient.cpp:2799-2811)
    const bool expected = m_chatCaptchaState == ChatCaptchaState::SolutionSent;
    m_chatCaptchaState = ChatCaptchaState::None;
    if (expected)
        emit captchaResultReceived(m_username, status == 0);
    else
        logDebug([&]() -> QString { return QStringLiteral("Unrequested captcha result from %1 ignored").arg(statusName()); });
}

// ===========================================================================
// Phase 3 — Preview
// Ported from MFC BaseClient.cpp lines 2059-2167
// ===========================================================================

// ===========================================================================
// sendPreviewRequest
// ===========================================================================

bool UpDownClient::sendPreviewRequest(const AbstractFile& file)
{
    // MFC BaseClient.cpp:2059-2071. Whether the peer can answer was settled when the
    // result was listed; a client made for this request has seen no hello yet.
    if (m_previewReqPending) {
        logStatusWarning(QStringLiteral("A preview from %1 is already being fetched").arg(userName()));
        return false;
    }
    m_previewReqPending = true;
    std::memcpy(m_previewReqHash.data(), file.fileHash(), 16);

    SafeMemFile data;
    data.writeHash16(file.fileHash());

    auto packet = std::make_unique<Packet>(data, OP_EMULEPROT, OP_REQUESTPREVIEW);
    if (!safeConnectAndSendPacket(std::move(packet)) && m_previewReqPending) {
        // No way to the peer. disconnected() may have reported it already.
        m_previewReqPending = false;
        emit previewAnswerReceived(m_previewReqHash, {});
        return false;
    }
    return true;
}

namespace {

/// One PNG frame of at most 200 px for the image at @p path, empty when it cannot be
/// read or is too large to decode. Runs on a pool thread.
QByteArray renderPreviewFrame(const QString& path)
{
    static constexpr qint64 kMaxSourcePixels = 64ll * 1000 * 1000;

    QImageReader reader(path);
    const QSize dims = reader.size();
    if (!dims.isValid() || dims.isEmpty()
        || static_cast<qint64>(dims.width()) * dims.height() > kMaxSourcePixels)
        return {};
    if (dims.width() > 200 || dims.height() > 200)
        reader.setScaledSize(dims.scaled(200, 200, Qt::KeepAspectRatio));
    const QImage image = reader.read();
    if (image.isNull())
        return {};

    QByteArray png;
    QBuffer buffer(&png);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return png;
}

} // namespace

// ===========================================================================
// sendPreviewAnswer
// ===========================================================================

void UpDownClient::sendPreviewAnswer(const uint8* fileHash, const std::vector<QByteArray>& pngFrames)
{
    m_previewAnsPending = false;

    // MFC BaseClient.cpp:2073-2104: the hash of the file asked for, zero when unknown.
    // The requester finds its search entry by it.
    static constexpr uint8 kZeroHash[16] = {};
    SafeMemFile data;
    data.writeHash16(fileHash ? fileHash : kZeroHash);
    data.writeUInt8(static_cast<uint8>(pngFrames.size()));
    for (const QByteArray& frame : pngFrames) {
        data.writeUInt32(static_cast<uint32>(frame.size()));
        data.write(frame.constData(), frame.size());
    }

    // The frames take a while: reconnect if the peer left meanwhile
    // (MFC BaseClient.cpp:2109).
    safeConnectAndSendPacket(std::make_unique<Packet>(data, OP_EMULEPROT, OP_PREVIEWANSWER));
}

// ===========================================================================
// processPreviewReq
// ===========================================================================

void UpDownClient::processPreviewReq(const uint8* data, uint32 size)
{
    // MFC BaseClient.cpp:2117-2118: one answer at a time, and only for those who may
    // see our files at all. Checked first: who may not ask gets no reaction.
    const BrowseRight right = browseRight();
    if (right == BrowseRight::Pending)
        holdBrowseRequest(OP_REQUESTPREVIEW, data, size);
    if (right != BrowseRight::Allowed)
        return;
    if (!data || size < 16)
        throw FileException("OP_REQUESTPREVIEW: wrong packet size");   // MFC :2114
    if (m_previewAnsPending)
        return;
    m_previewAnsPending = true;

    KnownFile* file = theApp.sharedFileList ? theApp.sharedFileList->getFileByID(data) : nullptr;
    if (!file) {
        sendPreviewAnswer(nullptr, {});
        return;
    }

    std::array<uint8, 16> hash{};
    std::memcpy(hash.data(), file->fileHash(), 16);
    QString path = file->filePath();
    const ED2KFileType type = getED2KFileTypeID(file->fileName());
    if (file->isPartFile()) {
        // A download in progress: video only, and only once its head is there
        // (MFC PartFile.cpp:4991-5001).
        auto* partFile = static_cast<PartFile*>(file);
        const PartFileStatus status = partFile->status();
        const bool grabbable = type == ED2KFileType::Video
            && (status == PartFileStatus::Ready || status == PartFileStatus::Paused)
            && partFile->partCount() >= 2 && partFile->isComplete(0);
        path = grabbable ? partFile->dataFilePath() : QString();
    }
    if (path.isEmpty() || (type != ED2KFileType::Image && type != ED2KFileType::Video)) {
        sendPreviewAnswer(hash.data(), {});
        return;
    }

    if (type == ED2KFileType::Video) {
        // Four frames from 15 s on, 450 px wide, reduced colours (MFC BaseClient.cpp:2125).
        // A decoder per request; more than two at once get an empty answer.
        static int s_grabsRunning = 0;
        if (s_grabsRunning >= 2) {
            sendPreviewAnswer(hash.data(), {});
            return;
        }
        ++s_grabsRunning;
        auto* grabber = new FrameGrabThread(qApp);
        QPointer<UpDownClient> self(this);
        const auto finish = [self, hash, grabber](const std::vector<QImage>& images) {
            --s_grabsRunning;
            grabber->deleteLater();
            if (!self)
                return;
            std::vector<QByteArray> frames;
            for (const QImage& image : images) {
                QByteArray png;
                QBuffer buffer(&png);
                buffer.open(QIODevice::WriteOnly);
                if (image.save(&buffer, "PNG"))
                    frames.push_back(std::move(png));
            }
            self->sendPreviewAnswer(hash.data(), frames);
        };
        QObject::connect(grabber, &FrameGrabThread::finished, qApp,
                [finish](const FrameGrabResult& result) { finish(result.frames); });
        QObject::connect(grabber, &FrameGrabThread::error, qApp, [finish](const QString&) { finish({}); });
        FrameGrabRequest request;
        request.filePath = path;
        request.frameCount = 4;
        request.startTimeSec = 15.0;
        request.reduceColor = true;
        request.maxWidth = 450;
        grabber->requestGrab(std::move(request));
        return;
    }

    // Decoding and encoding stay off the main thread: a large image takes long enough
    // to stall every socket.
    QPointer<UpDownClient> self(this);
    QThreadPool::globalInstance()->start([self, hash, path] {
        std::vector<QByteArray> frames;
        if (QByteArray png = renderPreviewFrame(path); !png.isEmpty())
            frames.push_back(std::move(png));
        QMetaObject::invokeMethod(qApp, [self, hash, frames = std::move(frames)] {
            if (self)
                self->sendPreviewAnswer(hash.data(), frames);
        }, Qt::QueuedConnection);
    });
}

// ===========================================================================
// processPreviewAnswer
// ===========================================================================

void UpDownClient::processPreviewAnswer(const uint8* data, uint32 size)
{
    if (!m_previewReqPending)
        return;
    m_previewReqPending = false;

    if (!data || size < 17) // 16 hash + 1 count minimum
        return;

    SafeMemFile file(data, size);
    std::array<uint8, 16> fileHash{};
    file.readHash16(fileHash.data());

    // An answer for a file we did not ask about is no answer. A peer that does not
    // know the file sends a zero hash.
    const uint8 frameCount = file.readUInt8();
    const bool ours = fileHash == m_previewReqHash;
    if (frameCount == 0 || !ours) {
        logDebug([&]() -> QString { return QStringLiteral("processPreviewAnswer: remote sent %1")
                     .arg(ours ? QStringLiteral("0 frames") : QStringLiteral("another file")); });
        emit previewAnswerReceived(m_previewReqHash, {});
        return;
    }

    // Stock sends four frames of 450 px. More, or bigger, is not a preview.
    static constexpr uint8 kMaxFrames = 8;
    static constexpr int kMaxFrameEdge = 2048;

    std::vector<QImage> previewImages;
    for (uint8 i = 0; i < std::min(frameCount, kMaxFrames); ++i) {
        const uint32 imgSize = file.readUInt32();
        if (imgSize == 0 || imgSize > static_cast<uint64>(file.length() - file.position())) {
            logDebug([&]() -> QString { return QStringLiteral("processPreviewAnswer: frame %1 size exceeds packet").arg(i); });
            break;
        }

        QByteArray imgData(static_cast<qsizetype>(imgSize), Qt::Uninitialized);
        file.read(imgData.data(), imgSize);

        // The header says how much memory a decode takes; ask before decoding.
        QBuffer buffer(&imgData);
        buffer.open(QIODevice::ReadOnly);
        QImageReader reader(&buffer, "png");
        const QSize dims = reader.size();
        if (!dims.isValid() || dims.width() > kMaxFrameEdge || dims.height() > kMaxFrameEdge) {
            logDebug([&]() -> QString { return QStringLiteral("processPreviewAnswer: frame %1 refused (%2x%3)")
                         .arg(i).arg(dims.width()).arg(dims.height()); });
            continue;
        }
        if (QImage image = reader.read(); !image.isNull())
            previewImages.push_back(std::move(image));
        else
            logDebug([&]() -> QString { return QStringLiteral("processPreviewAnswer: failed to decode frame %1").arg(i); });
    }

    emit previewAnswerReceived(fileHash, previewImages);
}

// ===========================================================================
// Phase 3 — Firewall
// Ported from MFC BaseClient.cpp lines 2837-2907
// ===========================================================================

// ===========================================================================
// sendFirewallCheckUDPRequest
// ===========================================================================

void UpDownClient::sendFirewallCheckUDPRequest()
{
    // MFC BaseClient.cpp:2837-2858
    if (m_kadState != KadState::FwCheckUDP) {
        logDebug([&]() -> QString { return QStringLiteral("sendFirewallCheckUDPRequest: wrong state %1, expected FwCheckUDP")
                     .arg(static_cast<int>(m_kadState)); });
        return;
    }

    if (!kad::Kademlia::instance() || !kad::Kademlia::instance()->isRunning()) {
        logDebug(QStringLiteral("sendFirewallCheckUDPRequest: Kad not running, aborting"));
        setKadState(KadState::None);
        return;
    }

    // Cancel if the client has other active connections or insufficient Kad version
    if (m_uploadState != UploadState::None || m_downloadState != DownloadState::None
        || m_chatState != ChatState::None
        || m_kadVersion <= KADEMLIA_VERSION5_48a || kadPort() == 0)
    {
        logDebug([&]() -> QString { return QStringLiteral("sendFirewallCheckUDPRequest: cancelled — upState=%1 downState=%2 "
                                "chatState=%3 kadVer=%4 kadPort=%5")
                     .arg(static_cast<int>(m_uploadState))
                     .arg(static_cast<int>(m_downloadState))
                     .arg(static_cast<int>(m_chatState))
                     .arg(m_kadVersion).arg(kadPort()); });
        kad::UDPFirewallTester::setUDPFWCheckResult(false, true, m_connectAddress.toUint32(), 0);
        setKadState(KadState::None);
        return;
    }

    auto* kadPrefs = kad::Kademlia::getInstancePrefs();
    if (!kadPrefs) {
        logDebug(QStringLiteral("sendFirewallCheckUDPRequest: no KadPrefs, aborting"));
        setKadState(KadState::None);
        return;
    }

    const uint16 internPort = kadPrefs->internKadPort();
    const uint16 externPort = kadPrefs->externalKadPort();
    //const uint32 verifyKey = kad::KadPrefs::getUDPVerifyKey(m_connectAddress.toNetworkUint32()); // NBO
    const uint32 verifyKey = kad::KadPrefs::getUDPVerifyKey(m_connectAddress.toUint32()); // HBO, m_connectAddress is stored in NBO but getUDPVerifyKey() expects HBO

    SafeMemFile data;
    data.writeUInt16(internPort);
    data.writeUInt16(externPort);
    data.writeUInt32(verifyKey);

    logDebug([&]() -> QString { return QStringLiteral("sendFirewallCheckUDPRequest: sending OP_FWCHECKUDPREQ "
                            "internPort=%1 externPort=%2 verifyKey=0x%3 to %4")
                 .arg(internPort).arg(externPort)
                 .arg(verifyKey, 8, 16, QLatin1Char('0'))
                 .arg(userName()); });

    auto packet = std::make_unique<Packet>(data, OP_EMULEPROT, OP_FWCHECKUDPREQ);
    safeConnectAndSendPacket(std::move(packet));
}

// ===========================================================================
// processFirewallCheckUDPRequest
// ===========================================================================

void UpDownClient::processFirewallCheckUDPRequest(SafeMemFile& data)
{
    // MFC BaseClient.cpp:2860-2899
    auto* kadInstance = kad::Kademlia::instance();
    if (!kadInstance || !kadInstance->isRunning() || !kadInstance->getUDPListener()) {
        logDebug(QStringLiteral("processFirewallCheckUDPRequest: Kad not running, ignoring"));
        return;
    }

    // If we already know this client, the result might be biased
    const bool errorAlreadyKnown =
        m_uploadState != UploadState::None
        || m_downloadState != DownloadState::None
        || m_chatState != ChatState::None
        || (kad::Kademlia::getInstanceRoutingZone()
            && kad::Kademlia::getInstanceRoutingZone()->getContact(m_connectAddress.toUint32(), 0, false) != nullptr);

    const uint16 remoteInternPort = data.readUInt16();
    const uint16 remoteExternPort = data.readUInt16();
    const uint32 senderKey = data.readUInt32();

    if (remoteInternPort == 0) {
        logDebug(QStringLiteral("processFirewallCheckUDPRequest: intern port == 0"));
        return;
    }

    if (senderKey == 0)
        logDebug(QStringLiteral("processFirewallCheckUDPRequest: sender key == 0"));

    auto* udpListener = kadInstance->getUDPListener();

    // Send test packet to internal port
    SafeMemFile testPacket1;
    testPacket1.writeUInt8(static_cast<uint8>(errorAlreadyKnown ? 1 : 0));
    testPacket1.writeUInt16(remoteInternPort);
    udpListener->sendPacket(testPacket1, KADEMLIA2_FIREWALLUDP, m_connectAddress.toUint32(),
                            remoteInternPort,
                            kad::KadUDPKey(senderKey, theApp.publicIP()), nullptr);

    // If external port differs, test that too (PAT router scenario)
    if (remoteExternPort != 0 && remoteExternPort != remoteInternPort) {
        SafeMemFile testPacket2;
        testPacket2.writeUInt8(static_cast<uint8>(errorAlreadyKnown ? 1 : 0));
        testPacket2.writeUInt16(remoteExternPort);
        udpListener->sendPacket(testPacket2, KADEMLIA2_FIREWALLUDP, m_connectAddress.toUint32(),
                                remoteExternPort,
                                kad::KadUDPKey(senderKey, theApp.publicIP()), nullptr);
    }

    logDebug([&]() -> QString { return QStringLiteral("Answered UDP firewall check request from %1").arg(dbgGetClientInfo()); });
}

// ===========================================================================
// processKadFwTcpCheckAck — MFC ListenSocket.cpp:1672-1681
// ===========================================================================

// ===========================================================================
// processHttpCachePacket — hand OP_HTTPCACHE to the manager
// ===========================================================================

void UpDownClient::processHttpCachePacket(const uint8* data, uint32 size)
{
    // Deliberately no policy here. Whether we act on an offer depends on
    // preferences, the download queue, the IP filter and how many fetches are
    // already running — all of which the manager owns and none of which belongs
    // on a per-peer object.
    if (theApp.httpCache)
        theApp.httpCache->handlePacket(this, data, size);
}

void UpDownClient::processKadFwTcpCheckAck()
{
    // Only count the ACK from an IP we actually asked to firewall-check us — otherwise a
    // spoofed ACK could falsely clear our firewalled state. The firewall-check connection
    // carries no HELLO, so userAddress() may still be unset; use the socket peer IP, which
    // is MFC's client->GetIP(). MFC: CListenSocket OP_KAD_FWTCPCHECK_ACK ->
    // IsKadFirewallCheckIP (srchybrid/ListenSocket.cpp:1676).
    const auto* socket = qobject_cast<const ClientReqSocket*>(m_socket);
    // Not MFC: over a link we dialed or punched (NAT-T) it says nothing about our port
    if (!socket || !socket->isIncoming() || socket->hasTransport()) {
        logDebug([&]() -> QString {
            return QStringLiteral("OP_KAD_FWTCPCHECK_ACK over a link the peer did not open: %1").arg(dbgGetClientInfo());
        });
        return;
    }
    countKadFwTcpCheckAck(Address::fromQHostAddress(socket->peerAddress()));
}

void UpDownClient::countKadFwTcpCheckAck(const Address& peer)
{
    // Not MFC: a node on our LAN got to us without the router
    if (!theApp.isOutsideIPv4(peer)) {
        logDebug([&]() -> QString {
            return QStringLiteral("OP_KAD_FWTCPCHECK_ACK from %1 is not from outside").arg(peer.toString());
        });
        return;
    }
    const uint32 peerIpNet = peer.toNetworkUint32();
    if (theApp.clientList && !theApp.clientList->takeKadFirewallAck(peerIpNet)) {
        // Debug like MFC: a CGNAT peer's TCP IP often differs from its Kad UDP IP,
        // and a second ACK from one IP is refused too (one witness per address)
        logDebug([&]() -> QString {
            return QStringLiteral("Unrequested or repeated OP_KAD_FWTCPCHECK_ACK from %1").arg(peer.toString());
        });
        return;
    }
    if (auto* prefs = kad::Kademlia::getInstancePrefs())
        prefs->incFirewalled();
    kad::logKad(QStringLiteral("Kad: TCP firewall ACK from %1 counted")
                    .arg(ipstr(Address::fromNetworkOrder(peerIpNet))));
}

// ===========================================================================
// processCallbackPacket — MFC ListenSocket.cpp OP_CALLBACK (lines 1365-1400)
//
// Received from our Kad buddy via TCP. The buddy forwards a callback
// request from a firewalled client that wants to download from us.
// Packet: <check 16><fileid 16><ip 4><tcp 2>[<crypt options 1><user hash 16><tail>]
// The crypt fields (amule#2922) let us dial obfuscated; through a buddy that drops them
// they come in a 0xAD reask instead (kademlia/KadCallbackCrypt.h).
// ===========================================================================

void UpDownClient::processCallbackPacket(const uint8* data, uint32 size)
{
    // Minimum: 16 (check) + 16 (fileid) + 4 (IP) + 2 (port) = 38 bytes
    if (!data || size < 38)
        return;

    auto* kadInst = kad::Kademlia::instance();
    if (!kadInst || !kadInst->isRunning())
        return;

    SafeMemFile file(data, size);

    // Read the check hash and verify it matches our Kad ID XOR'd with 0xFF..FF
    kad::UInt128 check = kad::io::readUInt128(file);
    kad::UInt128 flipped(true); // all bits set (0xFF...)
    check.xorWith(flipped);

    auto* kadPrefs = kad::Kademlia::getInstancePrefs();
    if (!kadPrefs || check != kadPrefs->kadId())
        return;

    // Only our buddy relays callbacks. The check value is our Kad ID inverted and the
    // file is one we share — both public — so without this anyone could make us dial out.
    if (!theApp.clientList || theApp.clientList->getBuddy() != this
        || theApp.clientList->buddyStatus() != BuddyStatus::Connected)
    {
        logDebug([&]() -> QString { return QStringLiteral("OP_CALLBACK from %1, which is not our buddy").arg(dbgGetClientInfo()); });
        return;
    }

    // Read the file ID the requester wants
    kad::UInt128 fileId = kad::io::readUInt128(file);
    uint8 fileidMD4[16];
    fileId.toByteArray(fileidMD4);

    // A file we share or download, else a failed request (MFC ListenSocket.cpp:1382-1386)
    const bool shared = theApp.sharedFileList && theApp.sharedFileList->getFileByID(fileidMD4);
    if (!shared && !(theApp.downloadQueue && theApp.downloadQueue->fileByID(fileidMD4))) {
        checkFailedFileIdReqs(fileidMD4);
        return;
    }

    // Read the requester's IP and TCP port
    const uint32 ip = file.readUInt32();
    const uint16 tcp = file.readUInt16();

    // The target comes from the packet: vet it like any other peer address, never
    // ourselves, and at most one dial per address per rate window.
    const Address target = vetKadCallbackTarget(ip, tcp);
    if (target.isNull() || !theApp.clientList->allowCallbackRequest(target))
    {
        logDebug([&]() -> QString { return QStringLiteral("OP_CALLBACK: refused target %1:%2")
                     .arg(argStr(Address::fromHostOrder(ip).toString()), argStr(tcp)); });
        return;
    }

    // Not MFC: the requester's crypt fields, in the packet or from its 0xAD reask
    namespace cc = kad::callbackcrypt;
    auto& pending = theApp.clientList->kadCallbackPending();
    const uint64 now = getTickCount();
    std::optional<cc::Fields> fields = cc::parseCallback(data, size);
    if (!fields)
        fields = pending.takeFields(ip, tcp, now);

    cc::DialFacts facts;
    facts.haveFields = fields.has_value();
    facts.weRequire = weRequireCryptLayer();
    facts.buddyRelays = m_relaysKadCallbackCrypt;
    const UpDownClient* known = theApp.clientList->findByConnIP(ntohl(ip), tcp);
    facts.knownClientDials = known && known->hasValidHash() && !known->isCryptLayerIncompatible(true);

    switch (cc::decide(facts)) {
    case cc::Dial::WithHash:
        dialKadCallbackRequester(target, tcp, &*fields, false);
        break;
    case cc::Dial::Plain:
        pending.notePlain(ip, tcp, now);
        dialKadCallbackRequester(target, tcp, nullptr, false);
        break;
    case cc::Dial::Wait:
        pending.wait(ip, tcp, now);
        kad::logKad(QStringLiteral("Kad: callback for %1:%2 names no hash and we require obfuscation, "
                                   "waiting for its 0xAD").arg(target.toString(), argStr(tcp)));
        break;
    case cc::Dial::None:
        kad::logKad(QStringLiteral("Kad: callback for %1:%2 not dialled, it names no hash and we "
                                   "require obfuscation").arg(target.toString(), argStr(tcp)));
        break;
    }
}

// ===========================================================================
// processReaskCallbackTCP — MFC ListenSocket.cpp OP_REASKCALLBACKTCP (1433-1519)
//
// Received from our Kad buddy via TCP. The buddy forwards a UDP file
// reask from a firewalled client. We respond with OP_REASKACK,
// OP_QUEUEFULL, or OP_FILENOTFOUND back via UDP to the requester.
// Packet: <ip 4><port 2><filehash 16>[...]
//     or: <0xFFFFFFFF 4><ipv6 16><port 2><filehash 16>[...]
//
// The 0xFFFFFFFF form is the compatibility target's IPv6 relay (its ClientUDPSocket writer
// and ListenSocket reader). 255.255.255.255 is never a real requester, so the sentinel is
// unambiguous. Without this branch a v6 relay was read as destIP=255.255.255.255 with the
// first 16 address bytes consumed as the file hash — silent corruption, not a miss.
// ===========================================================================

void UpDownClient::processReaskCallbackTCP(const uint8* data, uint32 size)
{
    if (!data || size < 22) // 4 (IP) + 2 (port) + 16 (hash) minimum
        return;

    // Verify the sender is our buddy
    UpDownClient* buddy = nullptr;
    if (theApp.clientList)
        buddy = theApp.clientList->getBuddy();

    if (buddy != this) {
        logDebug([&]() -> QString { return QStringLiteral("processReaskCallbackTCP: received from non-buddy %1").arg(userName()); });
        return;
    }

    SafeMemFile dataIn(data, size);

    // The IP field is an ED2K wire address: network byte order. Wrap it as an Endpoint
    // once here — sendPacket's uint32 overload takes HOST order, so passing destIP to it
    // directly reversed the octets and sent every reply to a bogus address.
    const uint32 destIP = dataIn.readUInt32();

    Address destAddr;
    if (destIP == IPV6_SOURCE_SENTINEL) {
        // IPv6 form: 16 raw address bytes follow, then the port. Needs 4+16+2+16 bytes.
        if (size < 38)
            return;
        uint8 destIPv6[16];
        dataIn.readHash16(destIPv6);
        destAddr = Address::fromIPv6Bytes(destIPv6);
    } else {
        destAddr = Address::fromNetworkOrder(destIP);
    }

    const uint16 destPort = dataIn.readUInt16();
    const Endpoint destEP(destAddr, destPort);

    uint8 reqFileHash[16];
    dataIn.readHash16(reqFileHash);

    // A zero file hash means an embedded opcode follows (compatibility target's NAT
    // rendezvous, OP_RENDEZVOUS). A stock buddy relays it unchanged. Dispatch before
    // vetting destAddr: KadBuddyNatPath::onRendezvous legitimately handles a LAN outer
    // IPv4 paired with a public IPv4 tail or IPv6 extension and vets the resolved
    // endpoints itself.
    if (std::all_of(reqFileHash, reqFileHash + 16, [](uint8 b) { return b == 0; })) {
        const auto pos = static_cast<uint32>(dataIn.position());
        if (size > pos && data[pos] == OP_RENDEZVOUS && theApp.natRendezvous) {
            // Let the buddy see our current UDP port; it re-hints when it moved
            if (auto* kadInst = kad::Kademlia::instance())
                kadInst->sendBuddyRefresh(*this, true);
            theApp.natRendezvous->handleRendezvousFromBuddy(destEP, data + pos + 1, size - pos - 1);
        } else if (size > pos && data[pos] == OP_KADCALLBACK_CRYPT) {
            processKadCallbackCrypt(destAddr, data + pos - 16, size - (pos - 16));
        }
        return;
    }

    const bool allowLan = !thePrefs.filterLANIPs();
    if (destPort == 0 || !isGoodIP(destAddr, allowLan))
        return;
    if (theApp.ipFilter && theApp.ipFilter->isFiltered(destAddr, thePrefs.ipFilterLevel())) {
        theApp.ipFilter->logLastHit(u"OP_REASKCALLBACKTCP");
        return;
    }

    // Identical to a direct OP_REASKFILEPING from here on, only relayed by our buddy —
    // MFC duplicates the whole block (ListenSocket.cpp:1453-1510 vs
    // ClientUDPSocket.cpp:226-308); we answer both through one path. dataIn is left
    // positioned after the hash, which is where the extended info starts.
    if (theApp.uploadQueue)
        theApp.uploadQueue->answerReask(destEP, dataIn, reqFileHash);
}

// ===========================================================================
// processBuddyPing — MFC ListenSocket.cpp OP_BUDDYPING (1401-1418)
//
// Our Kad buddy pings us to keep the connection alive. We verify the
// sender is our buddy or a node we serve, check rate limiting, and reply
// with OP_BUDDYPONG.
// ===========================================================================

void UpDownClient::processBuddyPing()
{
    UpDownClient* buddy = nullptr;
    if (theApp.clientList)
        buddy = theApp.clientList->getBuddy();

    // The firewalled side pings, so on an open node the sender is a served buddy.
    const bool served = m_servedBuddy && m_kadState == KadState::ConnectedBuddy;
    if (served)
        m_buddyPingHeard = true;   // even one too early: the link is in use

    // Verify: sender must be a buddy, with valid Kad version, not too frequent
    if ((buddy != this && !served) || m_kadVersion == 0 || !allowIncomingBuddyPingPong()) {
        kad::logKad(QStringLiteral("Kad: BUDDYPING from %1 ignored — %2")
                        .arg(ipstr(m_connectAddress),
                             buddy != this && !served ? QStringLiteral("not a buddy")
                             : m_kadVersion == 0      ? QStringLiteral("no Kad version")
                                                      : QStringLiteral("too early")));
        return;
    }

    kad::logKad(QStringLiteral("Kad: BUDDYPING from %1, sending BUDDYPONG").arg(ipstr(m_connectAddress)));
    auto packet = std::make_unique<Packet>(OP_BUDDYPONG, 0, OP_EMULEPROT);
    sendPacket(std::move(packet));
    // Not MFC: MFC stamps the shared field here, so a stock peer's next 10-min ping lands before
    // its 13-min allowance and every second ping goes unanswered. Our own schedule is untouched.
    m_lastIncomingBuddyPing = getTickCount();
}

// ===========================================================================
// processBuddyPong — MFC ListenSocket.cpp OP_BUDDYPONG (1419-1432)
//
// Our Kad buddy responds to our ping. Just update the timestamp to
// keep the socket timeout from firing.
// ===========================================================================

void UpDownClient::processBuddyPong()
{
    UpDownClient* buddy = nullptr;
    if (theApp.clientList)
        buddy = theApp.clientList->getBuddy();

    if (buddy != this || m_kadVersion == 0)
        return;

    kad::logKad(QStringLiteral("Kad: BUDDYPONG from %1").arg(ipstr(m_connectAddress)));
    setLastBuddyPingPongTime();
}

// ===========================================================================
// OP_BUDDYCLAIM — not MFC. A firewalled LowID that got our ExtSX buddy offer claims us over
// this open link; TCP proved the IP and the hello the user hash, so unlike FINDBUDDY_REQ
// the known client is adopted in place. See docs/protocol/extxs-buddy-route.md.
// ===========================================================================

bool UpDownClient::sendBuddyClaim()
{
    auto* prefs = kad::Kademlia::getInstancePrefs();
    if (!prefs)
        return false;
    // ~KadID in ToByteArray form, the same value FINDBUDDY_REQ carries
    kad::UInt128 buddyID(true);
    buddyID.xorWith(prefs->kadId());
    uint8 id[16];
    buddyID.toByteArray(id);

    SafeMemFile data;
    data.writeUInt8(BUDDYCLAIM_CLAIM);
    data.writeHash16(id);
    sendPacket(std::make_unique<Packet>(data, OP_EMULEPROT, OP_BUDDYCLAIM));
    return true;
}

void UpDownClient::processBuddyClaim(const uint8* data, uint32 size)
{
    if (size < 1 || !theApp.clientList)
        return;
    const uint8 subop = data[0];

    if (subop == BUDDYCLAIM_CLAIM) {
        // Needs the hello for user hash, LowID state and Kad port
        if (size < 17 || !checkHandshakeFinished()) {
            kad::logKad(QStringLiteral("Kad: TCP buddy claim from %1 ignored — %2")
                            .arg(ipstr(m_connectAddress),
                                 size < 17 ? QStringLiteral("short") : QStringLiteral("before hello")));
            return;
        }
        const uint8 reason = theApp.clientList->acceptBuddyClaim(*this, data + 1);
        SafeMemFile answer;
        answer.writeUInt8(reason == 0 ? BUDDYCLAIM_ACCEPT : BUDDYCLAIM_REFUSE);
        if (reason != 0)
            answer.writeUInt8(reason);
        sendPacket(std::make_unique<Packet>(answer, OP_EMULEPROT, OP_BUDDYCLAIM));
        return;
    }

    // An answer counts only while our claim at this peer is open
    if (m_kadState != KadState::ClaimingBuddy) {
        kad::logKad(QStringLiteral("Kad: unsolicited buddy claim answer from %1")
                        .arg(ipstr(m_connectAddress)));
        return;
    }
    if (subop == BUDDYCLAIM_ACCEPT) {
        kad::logKad(QStringLiteral("Kad: buddy claim accepted by %1").arg(kadBuddyInfo()));
        theApp.clientList->endBuddyClaim(*this, true, {});
    } else {
        const int reason = (subop == BUDDYCLAIM_REFUSE && size >= 2) ? data[1] : -1;
        theApp.clientList->endBuddyClaim(*this, false,
                                         QStringLiteral("refused (%1)").arg(reason));
    }
}

// ===========================================================================
// Buddy ping/pong scheduling — MFC srchybrid/UpdownClient.h:180-182
//
// m_lastBuddyPingPongTime holds the *next allowed* time of our own ping (buddyPingMinutes).
// Not MFC: incoming pings have their own field and a plain 3-min flood limit. MFC checks
// "13 min after the last ping or pong" off the shared field, which answers only every second
// 10-min ping — too close to a 25-min silence limit (ClientReqSocket::kBuddySilenceLimitMs).
// ===========================================================================

bool UpDownClient::allowIncomingBuddyPingPong() const
{
    return getTickCount() >= m_lastIncomingBuddyPing + MIN2MS(3);
}

// ===========================================================================
// sendBuddyPingPong — MFC BaseClient.cpp SendBuddyPingPong
//
// Whether the keep-alive is due. ClientList::processKadList() sends the actual
// OP_BUDDYPING.
// ===========================================================================

bool UpDownClient::sendBuddyPingPong() const
{
    return getTickCount() >= m_lastBuddyPingPongTime;
}

void UpDownClient::setLastBuddyPingPongTime()
{
    m_lastBuddyPingPongTime = getTickCount() + MIN2MS(thePrefs.buddyPingMinutes());
}

// Not MFC: with several served buddies the relay load is bounded per buddy.
bool UpDownClient::allowBuddyRelay(uint32 bytes)
{
    const uint64 now = getTickCount();
    if (now - m_buddyRelayWindowStart >= MIN2MS(1)) {
        m_buddyRelayWindowStart = now;
        m_buddyRelayBytes = 0;
    }
    if (bytes > kBuddyRelayBytesPerMin - m_buddyRelayBytes)
        return false;
    m_buddyRelayBytes += bytes;
    m_buddyLinkRelayed = true;
    return true;
}

uint32 UpDownClient::buddyRelayBytesUsed() const
{
    return getTickCount() - m_buddyRelayWindowStart >= MIN2MS(1) ? 0 : m_buddyRelayBytes;
}

bool UpDownClient::callbackSenderUnderLimit(uint32 senderIp) const
{
    return m_callbackSenders.isOpen(senderIp, getTickCount(), kCallbacksPerSenderPerMin);
}

void UpDownClient::noteCallbackRelayed(uint32 senderIp)
{
    m_callbackSenders.pass(senderIp, getTickCount());
}

bool UpDownClient::servedBuddyLinkWasSilent() const
{
    // Kad v0 never pings; under 15 min a stock 10-min pinger may not have pinged yet
    return m_servedBuddy && m_kadState == KadState::ConnectedBuddy && m_kadVersion > 0
           && !m_buddyPingHeard && !m_buddyLinkRelayed
           && std::time(nullptr) - m_kadStateSince >= ClientList::kSilentBuddyMinLinkSecs;
}

// ===========================================================================
// onExtPacketReceived — dispatch eMule extended protocol packets
// MFC ListenSocket.cpp ProcessExtPacket
// ===========================================================================

void UpDownClient::onExtPacketReceived(const uint8* data, uint32 size, uint8 opcode)
{
    switch (opcode) {
    case OP_EMULEINFO:
        processMuleInfoPacket(data, size);
        sendMuleInfoPacket(true); // answer=true → OP_EMULEINFOANSWER
        onInfoPacketsReceived();
        break;

    case OP_EMULEINFOANSWER:
        processMuleInfoPacket(data, size);
        onInfoPacketsReceived();
        break;

    case OP_COMPRESSEDPART:
        processBlockPacketWithValidation(data, size, true, false);
        break;

    case OP_COMPRESSEDPART_I64:
        processBlockPacketWithValidation(data, size, true, true);
        break;

    case OP_SENDINGPART_I64:
        processBlockPacketWithValidation(data, size, false, true);
        break;

    case OP_REQUESTPARTS_I64:
        processRequestParts(data, size, true);
        break;

    case OP_QUEUERANKING:
        processEmuleQueueRank(data, size);
        break;

    case OP_FILEDESC:
        processMuleCommentPacket(data, size);
        break;

    case OP_REQUESTSOURCES:
    case OP_REQUESTSOURCES2:
        if (thePrefs.wantsSourceExchangeLog())
            logDebug([&]() -> QString { return QStringLiteral("SXRecv: Client source request; %1").arg(userName()); });
        if (opcode == OP_REQUESTSOURCES)
            processRequestSources(data, size);
        else
            processRequestSources2(data, size);
        break;

    case OP_ANSWERSOURCES:
        processAnswerSources(data, size);
        break;

    case OP_ANSWERSOURCES2:
        processAnswerSources2(data, size);
        break;

    case OP_PUBLICKEY:
        processPublicKeyPacket(data, size);
        break;

    case OP_SIGNATURE:
        processSignaturePacket(data, size);
        break;

    case OP_SECIDENTSTATE:
        processSecIdentStatePacket(data, size);
        break;

    case OP_REQUESTPREVIEW:
        processPreviewReq(data, size);
        break;

    case OP_PREVIEWANSWER:
        processPreviewAnswer(data, size);
        break;

    case OP_PUBLICIP_REQ: {
        // Tell the peer the address we see it at (MFC srchybrid/ListenSocket.cpp:1336).
        // The answer is 4 bytes, so an IPv6 peer gets none.
        const Address& seen = m_connectAddress.isNull() ? m_userAddress : m_connectAddress;
        if (!seen.isIPv4())
            break;
        auto packet = std::make_unique<Packet>(OP_PUBLICIP_ANSWER, 4, OP_EMULEPROT);
        pokeUInt32(packet->pBuffer, seen.toNetworkUint32());
        sendPacket(std::move(packet));
        break;
    }

    case OP_PUBLICIP_ANSWER:
        processPublicIPAnswer(data, size);
        break;

    case OP_CHANGE_CLIENT_IP:
        // Accepted here too, defensively. The compatibility target sends it under
        // OP_EDONKEYPROT (see onPacketForClient), which is the path that actually fires.
        processChangeClientIP(data, size);
        break;

    case OP_AICHREQUEST:
        processAICHRequest(data, size);
        break;

    case OP_AICHANSWER:
        processAICHAnswer(data, size);
        break;

    case OP_AICHFILEHASHREQ:
        processAICHFileHashRequest(data, size);
        break;

    case OP_AICHFILEHASHANS: {
        // Normally bundled in a multipacket answer; MFC handles the standalone form too
        // (ListenSocket.cpp:1534), and it is the form we send to a non-multipacket peer.
        SafeMemFile io(data, size);
        processAICHFileHash(&io, nullptr, nullptr);
        break;
    }

    case OP_CALLBACK:
        processCallbackPacket(data, size);
        break;

    case OP_REASKCALLBACKTCP:
        processReaskCallbackTCP(data, size);
        break;

    case OP_BUDDYPING:
        processBuddyPing();
        break;

    case OP_BUDDYPONG:
        processBuddyPong();
        break;

    case OP_CHATCAPTCHAREQ: {
        SafeMemFile io(data, size);
        processCaptchaRequest(io);
        break;
    }

    case OP_CHATCAPTCHARES:
        if (size >= 1)
            processCaptchaReqRes(data[0]);
        break;

    case OP_FWCHECKUDPREQ: {
        SafeMemFile io(data, size);
        processFirewallCheckUDPRequest(io);
        break;
    }

    case OP_KAD_FWTCPCHECK_ACK:
        processKadFwTcpCheckAck();
        break;

    case OP_HTTPCACHE:
        processHttpCachePacket(data, size);
        break;

    case OP_BUDDYCLAIM:
        processBuddyClaim(data, size);
        break;

    case OP_MULTIPACKET:
        processMultiPacketLegacy(data, size, false);
        break;

    case OP_MULTIPACKET_EXT:
        processMultiPacketLegacy(data, size, true);
        break;

    case OP_MULTIPACKET_EXT2:
        processMultiPacketExt2(data, size);
        break;

    case OP_MULTIPACKETANSWER:
        processMultiPacketAnswerLegacy(data, size);
        break;

    case OP_MULTIPACKETANSWER_EXT2:
        processMultiPacketAnswer(data, size);
        break;

    case OP_HASHSETREQUEST2:
        sendHashsetPacket(data, size, true);
        break;

    case OP_HASHSETANSWER2:
        processHashSet(data, size, true);
        break;

    default:
        logDebug([&]() -> QString { return QStringLiteral("onExtPacketReceived: unhandled opcode 0x%1 from %2").arg(opcode, 0, 16).arg(userName()); });
        break;
    }
}

// ===========================================================================
// onPacketForClient — dispatch standard ED2K protocol packets
// MFC ListenSocket.cpp ProcessPacket
// ===========================================================================

void UpDownClient::onPacketForClient(const uint8* data, uint32 size, uint8 opcode, uint8 protocol)
{
    Q_UNUSED(protocol);

    switch (opcode) {
    case OP_SENDINGPART:
        processBlockPacketWithValidation(data, size, false, false);
        break;

    case OP_ACCEPTUPLOADREQ:
        processAcceptUpload();
        break;

    case OP_CANCELTRANSFER:
        // Remote client cancelled the transfer — remove from upload queue
        if (theApp.uploadQueue)
            theApp.uploadQueue->removeFromUploadQueue(this, QStringLiteral("Remote client cancelled transfer"));
        break;

    case OP_OUTOFPARTREQS:
        // Only ends a running transfer (MFC ListenSocket.cpp:601); in any other state it
        // would let a peer rewrite our view of it.
        if (m_downloadState == DownloadState::Downloading) {
            noteDownloadSessionEndedByPeer();
            setDownloadState(DownloadState::OnQueue);
        }
        break;

    case OP_REQUESTPARTS:
        processRequestParts(data, size, false);
        break;

    case OP_QUEUERANK:
        processEdonkeyQueueRank(data, size);
        break;

    case OP_END_OF_DOWNLOAD:
        // Only for the file it is being served (MFC srchybrid/ListenSocket.cpp:553)
        if (size >= 16 && md4equ(m_reqUpFileId.data(), data)) {
            if (theApp.uploadQueue)
                theApp.uploadQueue->removeFromUploadQueue(this, QStringLiteral("Remote client ended transfer"));
        } else if (size >= 16) {
            checkFailedFileIdReqs(data);
        }
        break;

    case OP_CHANGE_CLIENT_ID:
        processChangeClientID(data, size);
        break;

    case OP_CHANGE_CLIENT_IP:
        // The IPv6 counterpart of OP_CHANGE_CLIENT_ID, and it arrives on the same
        // protocol byte: the compatibility target builds it with Packet(opcode, size),
        // whose protocol argument defaults to OP_EDONKEYPROT. We used to accept it only
        // under OP_EMULEPROT and therefore never saw a single one.
        processChangeClientIP(data, size);
        break;

    case OP_CHANGE_SLOT:
        // Slot change notification — no action needed
        break;

    case OP_ASKSHAREDFILES:
        processAskSharedFiles();
        break;

    case OP_ASKSHAREDFILESANSWER:
        processSharedFileList(data, size);
        break;

    case OP_ASKSHAREDDIRS:
        processAskSharedDirs();
        break;

    case OP_ASKSHAREDFILESDIR:
        processAskSharedFilesDir(data, size);
        break;

    case OP_ASKSHAREDDIRSANS:
        processSharedDirsAnswer(data, size);
        break;

    case OP_ASKSHAREDFILESDIRANS:
        processSharedFilesDirAnswer(data, size);
        break;

    case OP_ASKSHAREDDENIEDANS:
        processSharedDenied();
        break;

    case OP_MESSAGE: {
        // MFC srchybrid/ListenSocket.cpp:643-664
        if (size < 2)
            throw FileException("OP_MESSAGE: invalid message packet");
        SafeMemFile io(data, size);
        const uint32 length = io.readUInt16();
        if (length + 2 != size)
            throw FileException("OP_MESSAGE: invalid message packet");
        processChatMessage(io, std::min<uint32>(length, MAX_CLIENT_MSG_LEN));
        break;
    }

    default:
        logDebug([&]() -> QString { return QStringLiteral("onPacketForClient: unhandled opcode 0x%1 from %2").arg(opcode, 0, 16).arg(userName()); });
        break;
    }
}

// ===========================================================================
// onHelloReceived — dispatch hello/helloAnswer packets
// ===========================================================================

void UpDownClient::onHelloReceived(const uint8* data, uint32 size, uint8 opcode)
{
    SafeMemFile io(data, size);

    if (opcode == OP_HELLO) {
        if (thePrefs.verbose())
            logDebug([&]() -> QString { return QStringLiteral("onHelloReceived: OP_HELLO from %1:%2")
                         .arg(argStr(m_socket ? m_socket->peerAddress().toString() : QStringLiteral("?")),
                              argStr(m_socket ? m_socket->peerPort() : 0)); });
        // OP_HELLO has a 1-byte hash-size prefix (always 16) before the
        // user hash — must be consumed before processHelloTypePacket,
        // matching processHelloPacket() (MFC BaseClient.cpp:340-355).
        io.readUInt8();
        clearHelloProperties();
        const bool isMule = processHelloTypePacket(io);
        // Merge only on the first hello. MFC re-runs AttachToAlreadyKnown, but a listed client
        // matches itself there; ours skips self, so a repeat hello (other hash) could retire a
        // queued client.
        const bool firstHello = !m_helloSeen;
        m_helloSeen = true;

        // The peer has now identified itself, so this throwaway can finally be matched
        // against clients we already know — in particular a LowID source sitting in
        // WaitCallback because we asked it, via server or Kad, to dial us.
        // MFC ListenSocket.cpp:262-266.
        if (firstHello && m_incomingConnection && theApp.clientList) {
            auto* sender = qobject_cast<ClientReqSocket*>(m_socket);
            if (auto* known = theApp.clientList->attachToAlreadyKnown(this, sender)) {
                known->m_helloSeen = true;
                // The socket now belongs to `known`. Re-parse the hello onto it (MFC
                // re-runs ProcessHelloPacket on the survivor) and let it finish the
                // handshake in our place.
                SafeMemFile again(data, size);
                again.readUInt8();
                known->clearHelloProperties();
                const bool knownIsMule = known->processHelloTypePacket(again);
                if (known->hashType() == static_cast<int>(ClientSoftware::eMule) && !knownIsMule)
                    known->sendMuleInfoPacket(false);
                known->sendHelloAnswer();
                known->connectionEstablished();
                known->onHandshakeCompleted();
                known->onInfoPacketsReceived();
                known->maybeBootstrapKadFromPeer();

                // `this` is now socket-less and redundant. deleteLater() is what makes it
                // safe to retire an object from inside its own signal handler; nothing
                // below may touch `this`.
                theApp.clientList->removeClient(this);
                deleteLater();
                return;
            }
        }

        // Pre-0.42 eMules open with a plain eD2K hello and expect an unsolicited
        // OP_EMULEINFO to learn our capabilities. MFC ListenSocket.cpp:274-275 sends it
        // BEFORE the hello answer. hashType() rather than isEmuleClient(): the latter is
        // also true when m_emuleProtocol is set, which processHelloTypePacket() does for a
        // mule hello — that would defeat the !isMule half of the guard and get us flagged
        // by anti-leech modules, as documented on the OP_HELLOANSWER path below.
        if (hashType() == static_cast<int>(ClientSoftware::eMule) && !isMule)
            sendMuleInfoPacket(false);

        sendHelloAnswer();
        connectionEstablished();   // MFC ListenSocket.cpp:279 — also runs for inbound peers
        onHandshakeCompleted();    // MFC folds this into ConnectionEstablished; see its decl
        onInfoPacketsReceived();
        maybeBootstrapKadFromPeer();   // MFC ListenSocket.cpp:289-290
    } else if (opcode == OP_HELLOANSWER) {
        if (thePrefs.verbose())
            logDebug([&]() -> QString { return QStringLiteral("onHelloReceived: OP_HELLOANSWER from %1:%2")
                         .arg(argStr(m_socket ? m_socket->peerAddress().toString() : QStringLiteral("?")),
                              argStr(m_socket ? m_socket->peerPort() : 0)); });
        m_helloAnswerPending = false;
        (void)processHelloTypePacket(io);   // its tags are read for their side effects

        // Deferred file request goes out first, so the remote processes it with
        // ExtendedRequestsVersion=0 — MFC's packet order, where file requests leave
        // ConnectionEstablished ahead of the hello answer.
        if (m_pendingFileRequest) {
            m_pendingFileRequest = false;
            logDebug(QStringLiteral("onHelloReceived: sending deferred file request after HELLO_ANSWER"));
            // Only an attempt still waiting for this answer; a swap or a drop in
            // between has already moved the state on.
            if (m_downloadState == DownloadState::Connecting
                || m_downloadState == DownloadState::WaitCallback
                || m_downloadState == DownloadState::WaitCallbackKad)
                setDownloadState(DownloadState::Connected);
            sendFileRequest();
        }

        // No OP_EMULEINFO here. MFC sends it from exactly one place — the inbound
        // OP_HELLO path, for an SO_EMULE peer (srchybrid/ListenSocket.cpp:275), which we
        // match above; its OP_HELLOANSWER handler (:214-232) sends nothing. Sending it
        // unprompted was also the riskier half: a mule peer's ProcessMuleInfoPacket
        // overwrites the 0x99 "version came from hello" marker with our legacy version
        // byte, which anti-leech modules read as a forged eMule version and ban us for.
        onInfoPacketsReceived();
        // MFC ListenSocket.cpp:229 calls ConnectionEstablished() here, AFTER
        // InfoPacketsReceived() — the reverse of the OP_HELLO ordering above. This is the
        // point at which an outgoing connection's handshake is actually complete.
        onHandshakeCompleted();
        // not in MFC (no eD2K Kad bootstrap here): outgoing connections, i.e. download
        // sources, are most eMuleQt peers met; ed3k seeds need them too
        maybeSeedEd3kFromPeer();
    }
}

// ===========================================================================
// onFileRequestReceived — dispatch file info/status/hashset packets
// ===========================================================================

void UpDownClient::onFileRequestReceived(const uint8* data, uint32 size, uint8 opcode)
{
    switch (opcode) {
    case OP_SETREQFILEID:
        processSetReqFileID(data, size);
        break;

    case OP_REQUESTFILENAME:
        processRequestFileName(data, size);
        break;

    case OP_REQFILENAMEANSWER: {
        // Answer to our file name request (download side)
        // Payload: [16-byte fileHash] [filename string...]
        // processFileInfo() asks for the slot of a single-part file itself; for the
        // others processFileStatus() does once OP_FILESTATUS arrives.
        SafeMemFile io(data, size);
        uint8 fileHash[16];
        io.readHash16(fileHash);
        if (!theApp.downloadQueue || !theApp.downloadQueue->fileByID(fileHash))
            checkFailedFileIdReqs(fileHash);   // MFC ListenSocket.cpp:455
        if (m_reqFile && md4equ(fileHash, m_reqFile->fileHash()))
            processFileInfo(io, m_reqFile);
        break;
    }

    case OP_FILEREQANSNOFIL: {
        // MFC ListenSocket.cpp:421-443
        if (size != 16)
            throw FileException("OP_FILEREQANSNOFIL: wrong packet size");
        PartFile* file = theApp.downloadQueue ? theApp.downloadQueue->fileByID(data) : nullptr;
        if (!file) {
            checkFailedFileIdReqs(data);
            break;
        }
        file->deadSourceList().addDeadSource(deadSourceKey(), hasLowID());
        // It may still have another file we want: try that before dropping it.
        switch (m_downloadState) {
        case DownloadState::Connected:
        case DownloadState::OnQueue:
        case DownloadState::NoNeededParts:
            dontSwapTo(file);
            if (!swapToAnotherFile(QStringLiteral("Source says it doesn't have the file"),
                                   true, true, true, nullptr, false, false))
                theApp.downloadQueue->removeSource(this);
            break;
        default:
            break;
        }
        break;
    }

    case OP_FILESTATUS: {
        // Payload: [16-byte fileHash] [2-byte partCount] [bitmap...]
        SafeMemFile io(data, size);
        uint8 fileHash[16];
        io.readHash16(fileHash);
        if (!theApp.downloadQueue || !theApp.downloadQueue->fileByID(fileHash))
            checkFailedFileIdReqs(fileHash);   // MFC ListenSocket.cpp:470
        // Verify this is for the file we requested
        if (m_reqFile && md4equ(fileHash, m_reqFile->fileHash())) {
            processFileStatus(false, io, m_reqFile);
            logDebug([&]() -> QString { return QStringLiteral("OP_FILESTATUS: partCount=%1 completeSource=%2 downloadState=%3 from %4")
                         .arg(m_partCount).arg(m_completeSource)
                         .arg(static_cast<int>(m_downloadState)).arg(userName()); });
        }
        break;
    }

    case OP_HASHSETREQUEST:
        sendHashsetPacket(data, size, false);
        break;

    case OP_HASHSETANSWER:
        processHashSet(data, size, false);
        break;

    default:
        break;
    }
}

// ===========================================================================
// onUploadRequestReceived — handle OP_STARTUPLOADREQ
// ===========================================================================

void UpDownClient::onUploadRequestReceived(const uint8* data, uint32 size)
{
    // MFC ListenSocket.cpp:480-493: exactly a file hash
    if (size != 16)
        return;

    // MFC's one hard handshake gate in the TCP dispatch (srchybrid/ListenSocket.cpp:480):
    // a slot request that arrives while our own HELLO is still unanswered is dropped.
    if (!checkHandshakeFinished())
        return;

    // The packet contains the requested file hash (16 bytes)
    KnownFile* file = findUploadFile(data);

    if (file) {
        setUploadFileID(file);
        if (theApp.uploadQueue)
            theApp.uploadQueue->addClientToQueue(this);
    } else {
        // MFC answers nothing here, it only counts the miss
        logDebug([&]() -> QString { return QStringLiteral("onUploadRequestReceived: file not found for %1")
                     .arg(userName()); });
        checkFailedFileIdReqs(data);
    }
}

// ===========================================================================
// Private helpers
// ===========================================================================

// ===========================================================================
// sendChatPacket — one OP_MESSAGE, no session bookkeeping
// ===========================================================================

void UpDownClient::sendChatPacket(const QString& message)
{
    SafeMemFile data;
    const QByteArray utf8 = message.toUtf8();
    data.writeUInt16(static_cast<uint16>(utf8.size()));
    data.write(utf8.constData(), utf8.size());

    auto packet = std::make_unique<Packet>(data, OP_EDONKEYPROT, OP_MESSAGE);
    safeConnectAndSendPacket(std::move(packet));
}

// ===========================================================================
// sendCaptchaChallenge — hold @p message back until the peer proves it can read
// ===========================================================================

void UpDownClient::sendCaptchaChallenge(const QString& message)
{
    if (!m_supportsCaptcha) {
        // Told once; its messages are dropped either way
        if (m_captchasSent < 1) {
            ++m_captchasSent;
            sendChatPacket(QStringLiteral(
                "In order to avoid spam messages, this user requires you to solve a captcha "
                "before you can send a message to him. However your client does not support "
                "captchas, so you will not be able to chat with this user."));
        }
        return;
    }
    if (m_captchasSent >= 3)   // no more than 3 tries
        return;

    const QString text = generateCaptchaText();
    QByteArray bmp;
    {
        QBuffer buffer(&bmp);
        buffer.open(QIODevice::WriteOnly);
        if (!generateCaptchaImage(text).save(&buffer, "BMP"))
            bmp.clear();
    }
    if (bmp.isEmpty()) {
        logError(QStringLiteral("Failed to create the captcha for %1").arg(statusName()));
        return;
    }

    SafeMemFile data;
    data.writeUInt8(0);   // no tags, for future use
    data.write(bmp.constData(), bmp.size());

    m_captchaPendingMsg = message;
    m_captchaChallenge = text;
    m_chatCaptchaState = ChatCaptchaState::ChallengeSent;
    ++m_captchasSent;

    auto packet = std::make_unique<Packet>(data, OP_EMULEPROT, OP_CHATCAPTCHAREQ);
    safeConnectAndSendPacket(std::move(packet));
}

// ===========================================================================
// Captcha text and image
// ===========================================================================

namespace {

constexpr char kCaptchaChars[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
constexpr int kCaptchaCharCount = sizeof(kCaptchaChars) - 1;

// 5x7 glyphs, one row per byte, in kCaptchaChars order. Drawn by hand because the
// daemon is a QCoreApplication: anything touching QFont aborts there.
constexpr uint8 kCaptchaGlyphs[kCaptchaCharCount][7] = {
    { 0b01110, 0b10001, 0b10001, 0b11111, 0b10001, 0b10001, 0b10001 },  // A
    { 0b11110, 0b10001, 0b10001, 0b11110, 0b10001, 0b10001, 0b11110 },  // B
    { 0b01110, 0b10001, 0b10000, 0b10000, 0b10000, 0b10001, 0b01110 },  // C
    { 0b11110, 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b11110 },  // D
    { 0b11111, 0b10000, 0b10000, 0b11110, 0b10000, 0b10000, 0b11111 },  // E
    { 0b11111, 0b10000, 0b10000, 0b11110, 0b10000, 0b10000, 0b10000 },  // F
    { 0b01110, 0b10001, 0b10000, 0b10111, 0b10001, 0b10001, 0b01111 },  // G
    { 0b10001, 0b10001, 0b10001, 0b11111, 0b10001, 0b10001, 0b10001 },  // H
    { 0b00111, 0b00010, 0b00010, 0b00010, 0b00010, 0b10010, 0b01100 },  // J
    { 0b10001, 0b10010, 0b10100, 0b11000, 0b10100, 0b10010, 0b10001 },  // K
    { 0b10000, 0b10000, 0b10000, 0b10000, 0b10000, 0b10000, 0b11111 },  // L
    { 0b10001, 0b11011, 0b10101, 0b10101, 0b10001, 0b10001, 0b10001 },  // M
    { 0b10001, 0b11001, 0b10101, 0b10011, 0b10001, 0b10001, 0b10001 },  // N
    { 0b11110, 0b10001, 0b10001, 0b11110, 0b10000, 0b10000, 0b10000 },  // P
    { 0b01110, 0b10001, 0b10001, 0b10001, 0b10101, 0b10010, 0b01101 },  // Q
    { 0b11110, 0b10001, 0b10001, 0b11110, 0b10100, 0b10010, 0b10001 },  // R
    { 0b01111, 0b10000, 0b10000, 0b01110, 0b00001, 0b00001, 0b11110 },  // S
    { 0b11111, 0b00100, 0b00100, 0b00100, 0b00100, 0b00100, 0b00100 },  // T
    { 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b01110 },  // U
    { 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b01010, 0b00100 },  // V
    { 0b10001, 0b10001, 0b10001, 0b10101, 0b10101, 0b10101, 0b01010 },  // W
    { 0b10001, 0b10001, 0b01010, 0b00100, 0b01010, 0b10001, 0b10001 },  // X
    { 0b10001, 0b10001, 0b01010, 0b00100, 0b00100, 0b00100, 0b00100 },  // Y
    { 0b11111, 0b00001, 0b00010, 0b00100, 0b01000, 0b10000, 0b11111 },  // Z
    { 0b01110, 0b10001, 0b00001, 0b00010, 0b00100, 0b01000, 0b11111 },  // 2
    { 0b11110, 0b00001, 0b00001, 0b01110, 0b00001, 0b00001, 0b11110 },  // 3
    { 0b00010, 0b00110, 0b01010, 0b10010, 0b11111, 0b00010, 0b00010 },  // 4
    { 0b11111, 0b10000, 0b11110, 0b00001, 0b00001, 0b10001, 0b01110 },  // 5
    { 0b00110, 0b01000, 0b10000, 0b11110, 0b10001, 0b10001, 0b01110 },  // 6
    { 0b11111, 0b00001, 0b00010, 0b00100, 0b01000, 0b01000, 0b01000 },  // 7
    { 0b01110, 0b10001, 0b10001, 0b01110, 0b10001, 0b10001, 0b01110 },  // 8
    { 0b01110, 0b10001, 0b10001, 0b01111, 0b00001, 0b00010, 0b01100 },  // 9
};

} // namespace

QString UpDownClient::generateCaptchaText()
{
    QString text;
    text.reserve(4);
    auto* rng = QRandomGenerator::global();
    for (int i = 0; i < 4; ++i)
        text.append(QChar::fromLatin1(kCaptchaChars[rng->bounded(kCaptchaCharCount)]));
    return text;
}

// MFC's shape (srchybrid/CaptchaGenerator.cpp): 32 px for the first letter, 18 for each
// further one, 48 high, two colours — under 1 KB as a BMP, which is what the receiving
// side's size check expects.
QImage UpDownClient::generateCaptchaImage(const QString& text)
{
    constexpr int kLetter = 32;
    constexpr int kCrowded = 18;
    constexpr int kHeight = 48;
    const int width = kLetter + static_cast<int>(text.length()) * kCrowded;

    QImage canvas(width, kHeight, QImage::Format_RGB32);
    if (canvas.isNull())
        return {};
    canvas.fill(Qt::white);

    auto* rng = QRandomGenerator::global();
    for (qsizetype i = 0; i < text.length(); ++i) {
        const char* at = std::strchr(kCaptchaChars, text.at(i).toLatin1());
        if (!at || *at == '\0')
            continue;
        const uint8* glyph = kCaptchaGlyphs[at - kCaptchaChars];

        // Each letter gets its own size, tilt and place
        const double scale = 2.6 + rng->bounded(6) / 10.0;
        const double angle = (rng->bounded(37) - 18) * 3.14159265358979 / 180.0;
        const double cosA = std::cos(angle);
        const double sinA = std::sin(angle);
        const int cx = kLetter / 2 + 4 + static_cast<int>(i) * (kCrowded + 2) + rng->bounded(4);
        const int cy = kHeight / 2 + rng->bounded(7) - 3;

        constexpr int kReach = 22;
        for (int y = std::max(0, cy - kReach); y < std::min(kHeight, cy + kReach); ++y) {
            for (int x = std::max(0, cx - kReach); x < std::min(width, cx + kReach); ++x) {
                // Back into the glyph's own grid
                const double dx = x - cx;
                const double dy = y - cy;
                const int col = static_cast<int>(std::floor((dx * cosA + dy * sinA) / scale + 2.5));
                const int row = static_cast<int>(std::floor((dy * cosA - dx * sinA) / scale + 3.5));
                if (col >= 0 && col < 5 && row >= 0 && row < 7 && (glyph[row] >> (4 - col)) & 1)
                    canvas.setPixel(x, y, qRgb(0, 0, 0));
            }
        }
    }

    // Speckle, so the letters are not clean shapes
    for (int i = 0; i < width * kHeight / 60; ++i)
        canvas.setPixel(rng->bounded(width), rng->bounded(kHeight),
                        rng->bounded(2) ? qRgb(0, 0, 0) : qRgb(255, 255, 255));

    return canvas.convertToFormat(QImage::Format_Mono, Qt::ThresholdDither);
}

// ===========================================================================
// setLastAskedForSourcesTime
// ===========================================================================

void UpDownClient::setLastAskedForSourcesTime()
{
    m_lastAskedForSources = getTickCount();
    // Our asks for files that are not rare: answers are expected (XS exploit check)
    if (m_reqFile && m_reqFile->sourceCount() > static_cast<int>(AnalyzerRecord::kRareFile)) {
        if (AnalyzerRecord* r = analyzerRecord(); r && r->incXsAsks() && thePrefs.logBannedClients())
            logLeecher(QStringLiteral("[CA] Reached XS exploiter level: %1 asks, %2 answers; %3")
                           .arg(r->xsAsks).arg(r->xsAnswers).arg(leecherLogInfo()));
    }
}

// ===========================================================================
// processRequestSources — handle OP_REQUESTSOURCES v1 (peer requests sources)
// MFC ListenSocket.cpp OP_REQUESTSOURCES case
// ===========================================================================

void UpDownClient::processRequestSources(const uint8* data, uint32 size)
{
    if (!data || size < 16)
        return;

    SafeMemFile io(data, size);
    uint8 fileHash[16];
    io.readHash16(fileHash);

    // Look up in shared files first, then download queue
    KnownFile* file = nullptr;
    if (theApp.sharedFileList)
        file = theApp.sharedFileList->getFileByID(fileHash);
    if (!file && theApp.downloadQueue)
        file = theApp.downloadQueue->fileByID(fileHash);

    if (!file) {
        checkFailedFileIdReqs(fileHash);   // MFC ListenSocket.cpp:1243
        return;
    }

    // Some clients skip the OP_REQUESTFILENAME / OP_SETREQFILEID preamble and ask for
    // sources straight away, so the upload file has to be set from here or the answer is
    // filtered against whatever file was last in context. MFC ListenSocket.cpp:1213-1220.
    // The bundled multipacket form deliberately does not repeat this — its header already
    // set the file.
    setUploadFileID(file);

    // SX1 carries no version byte, so a requested version of 0 is what the shared gate
    // sees; it then falls back to the version the peer announced at handshake.
    answerSourceRequest(file, 0, 0);
}

// ===========================================================================
// processAnswerSources — handle OP_ANSWERSOURCES v1 (peer sends us sources)
// MFC ListenSocket.cpp OP_ANSWERSOURCES case
// ===========================================================================

void UpDownClient::processAnswerSources(const uint8* data, uint32 size)
{
    if (!data || size < 16)
        return;

    SafeMemFile io(data, size);
    uint8 fileHash[16];
    io.readHash16(fileHash);

    if (!theApp.downloadQueue)
        return;

    auto* file = theApp.downloadQueue->fileByID(fileHash);
    if (!file) {
        checkFailedFileIdReqs(fileHash);
        return;
    }
    if (!expectsSourcesFor(file)) {
        logDebug([&]() -> QString { return QStringLiteral("Unrequested source answer from %1 dropped").arg(statusName()); });
        return;
    }

    m_lastSourceAnswer = getTickCount();
    file->setLastAnsweredTime();
    if (AnalyzerRecord* r = analyzerRecord(); r && r->incXsAnswers() && thePrefs.logBannedClients())
        logLeecher(QStringLiteral("[CA] No longer XS exploiter: %1 asks, %2 answers; %3")
                       .arg(r->xsAsks).arg(r->xsAnswers).arg(leecherLogInfo()));

    file->addClientSources(io, m_sourceExchange1Ver, /*isSX2*/ false, this);
}

// ===========================================================================
// processRequestSources2 — handle OP_REQUESTSOURCES2 (peer requests sources)
// ===========================================================================

void UpDownClient::processRequestSources2(const uint8* data, uint32 size)
{
    if (!data || size < 19) // 1 byte version + 2 bytes options + 16 bytes hash
        return;

    SafeMemFile io(data, size);
    const uint8 version = io.readUInt8();
    const uint16 options = io.readUInt16();

    uint8 fileHash[16];
    io.readHash16(fileHash);

    // Look up in shared files first, then download queue
    KnownFile* file = nullptr;
    if (theApp.sharedFileList)
        file = theApp.sharedFileList->getFileByID(fileHash);
    if (!file && theApp.downloadQueue)
        file = theApp.downloadQueue->fileByID(fileHash);

    if (!file) {
        logDebug(QStringLiteral("processRequestSources2: file not found"));
        checkFailedFileIdReqs(fileHash);   // MFC ListenSocket.cpp:1243
        return;
    }

    setUploadFileID(file);   // see processRequestSources()

    answerSourceRequest(file, version, options);
}

// ===========================================================================
// processAnswerSources2 — handle OP_ANSWERSOURCES2 (peer sends us sources)
// ===========================================================================

void UpDownClient::processAnswerSources2(const uint8* data, uint32 size)
{
    if (!data || size < 17) // 1 byte version + 16 bytes hash
        return;

    SafeMemFile io(data, size);
    const uint8 version = io.readUInt8();

    uint8 fileHash[16];
    io.readHash16(fileHash);

    if (!theApp.downloadQueue)
        return;

    auto* file = theApp.downloadQueue->fileByID(fileHash);
    if (!file) {
        checkFailedFileIdReqs(fileHash);
        return;
    }
    if (!expectsSourcesFor(file)) {
        logDebug([&]() -> QString { return QStringLiteral("Unrequested source answer from %1 dropped").arg(statusName()); });
        return;
    }

    m_lastSourceAnswer = getTickCount();
    file->setLastAnsweredTime();
    if (AnalyzerRecord* r = analyzerRecord(); r && r->incXsAnswers() && thePrefs.logBannedClients())
        logLeecher(QStringLiteral("[CA] No longer XS exploiter: %1 asks, %2 answers; %3")
                       .arg(r->xsAsks).arg(r->xsAnswers).arg(leecherLogInfo()));

    file->addClientSources(io, version, /*isSX2*/ true, this);
}

// ===========================================================================
// answerSourceRequest — private; shared by every opcode that asks for sources
// MFC ListenSocket.cpp:996-1028
// ===========================================================================

void UpDownClient::answerSourceRequest(KnownFile* file, uint8 requestedVersion,
                                       uint16 requestedOptions)
{
    if (!file)
        return;

    // "Although this shouldn't happen, it's just in case for any Mods that mess with
    // version numbers" — MFC ListenSocket.cpp:1003. A peer that announced only SX1 v1
    // and sent no requested version gets nothing.
    if (requestedVersion == 0 && m_sourceExchange1Ver <= 1)
        return;

    // MFC ListenSocket.cpp:1004-1015, kept expression-for-expression: the latency
    // allowance is added to the elapsed time rather than subtracted from the interval,
    // and the rare-file shortcut applies to part files only.
    const uint64 timePassed =
        getTickCount() - m_lastSourceRequest + CONNECTION_LATENCY;
    const bool neverAskedBefore = (m_lastSourceRequest == 0);
    const bool rareFile = file->isPartFile()
                          && static_cast<PartFile*>(file)->sourceCount() <= RARE_FILE;

    if (!((rareFile && (neverAskedBefore || timePassed > SOURCECLIENTREASKS))
          || neverAskedBefore
          || timePassed > SOURCECLIENTREASKS * MINCOMMONPENALTY))
    {
        // asked again too soon
        if (AnalyzerRecord* r = analyzerRecord(); r && r->incFastXs() && thePrefs.logBannedClients())
            logLeecher(QStringLiteral("[CA] Reached XS spammer level: %1 too fast source requests; %2")
                           .arg(r->fastXsAsks).arg(leecherLogInfo()));
        return;
    }
    if (AnalyzerRecord* r = analyzerRecord())
        r->decFastXs();

    m_lastSourceRequest = getTickCount();

    // ToDo: MFC meters this as AddUpDataOverheadSourceExchange; our sendPacket already
    // books it as "other" overhead, so categorising it here would double-count.
    auto packet = file->createSrcInfoPacket(this, requestedVersion, requestedOptions);
    if (packet)
        sendPacket(std::move(packet));
}

// ===========================================================================
// browseRight — who may see our shared files
// ===========================================================================

UpDownClient::BrowseRight UpDownClient::browseRight() const
{
    const int access = thePrefs.viewSharedFilesAccess();
    if (access == 2)
        return BrowseRight::Allowed;
    if (access != 1 || !friendPtr())
        return BrowseRight::Denied;

    // MFC asks the friend list alone (ListenSocket.cpp:673), which matches a hash anyone can send
    if (hasPassedSecureIdent(false))
        return BrowseRight::Allowed;
    const bool canProve = m_supportSecIdent != 0 && m_credits
        && theApp.clientCredits && theApp.clientCredits->cryptoAvailable();
    // m_lastSignatureAddress is set by any signature, a bad one too
    if (!canProve || m_browseIdentTimedOut || m_lastSignatureAddress == m_userAddress) {
        logDebug([&]() -> QString { return QStringLiteral("Friend %1 is not securely identified: may not see the shared files")
                     .arg(statusName()); });
        return BrowseRight::Denied;
    }
    return BrowseRight::Pending;
}

void UpDownClient::holdBrowseRequest(uint8 opcode, const uint8* data, uint32 size)
{
    // A peer asks right after the hello, its signature is still on the way
    static constexpr std::size_t kMaxHeld = 8;
    static constexpr uint32 kMaxHeldSize = 4096;
    if (m_heldBrowseRequests.size() >= kMaxHeld || size > kMaxHeldSize)
        return;
    m_heldBrowseRequests.emplace_back(opcode, data ? QByteArray(reinterpret_cast<const char*>(data), size) : QByteArray());
    if (m_heldBrowseRequests.size() > 1)
        return;
    QTimer::singleShot(m_browseIdentWaitMs, this, [this, socket = QPointer(m_socket)] {
        if (m_heldBrowseRequests.empty() || !socket || socket != m_socket)
            return;   // answered, or another connection
        m_browseIdentTimedOut = true;
        answerHeldBrowseRequests();
    });
}

void UpDownClient::answerHeldBrowseRequests()
{
    for (const auto& [opcode, payload] : std::exchange(m_heldBrowseRequests, {})) {
        const auto* data = reinterpret_cast<const uint8*>(payload.constData());
        const auto size = static_cast<uint32>(payload.size());
        switch (opcode) {
        case OP_ASKSHAREDFILES:    processAskSharedFiles(); break;
        case OP_ASKSHAREDDIRS:     processAskSharedDirs(); break;
        case OP_ASKSHAREDFILESDIR: processAskSharedFilesDir(data, size); break;
        case OP_REQUESTPREVIEW:    processPreviewReq(data, size); break;
        default: break;
        }
    }
}

// ===========================================================================
// processAskSharedFiles — respond to OP_ASKSHAREDFILES
// ===========================================================================

void UpDownClient::processAskSharedFiles()
{
    const BrowseRight right = browseRight();
    if (right == BrowseRight::Pending) {
        holdBrowseRequest(OP_ASKSHAREDFILES, nullptr, 0);
        return;
    }
    const bool allowed = right == BrowseRight::Allowed;

    if (!allowed) {
        // An empty list, not the denial opcode: a client old enough to send this
        // request may not know it (MFC ListenSocket.cpp:672-694).
        logDebug([&]() -> QString { return QStringLiteral("User %1 (%2) requested your shared files list -> denied")
                     .arg(argStr(statusName()), argStr(m_userIDHybrid)); });
        SafeMemFile empty;
        empty.writeUInt32(0);
        sendPacket(std::make_unique<Packet>(empty, OP_EDONKEYPROT, OP_ASKSHAREDFILESANSWER));
        return;
    }

    if (!theApp.sharedFileList)
        return;

    // MFC IDS_REQ_SHAREDFILES, to the status bar too (ListenSocket.cpp:678)
    logStatusInfo(QStringLiteral("User %1 (%2) requested your shared files list -> accepted")
                      .arg(argStr(statusName()), argStr(m_userIDHybrid)));

    // Collect shared files, skipping large files if peer doesn't support them
    const bool largePeer = supportsLargeFiles();
    std::vector<KnownFile*> files;
    theApp.sharedFileList->forEachFile([&](KnownFile* file) {
        if (!file->isLargeFile() || largePeer)
            files.push_back(file);
    });

    SafeMemFile response;
    response.writeUInt32(static_cast<uint32>(files.size()));

    for (KnownFile* file : files)
        writeOfferedFile(response, *file);

    auto packet = std::make_unique<Packet>(response, OP_EDONKEYPROT, OP_ASKSHAREDFILESANSWER);
    sendPacket(std::move(packet));

    logDebug([&]() -> QString { return QStringLiteral("Sent %1 shared files to %2").arg(argStr(files.size()), argStr(userName())); });
}

// ===========================================================================
// processAskSharedDirs — respond to OP_ASKSHAREDDIRS
// ===========================================================================

void UpDownClient::processAskSharedDirs()
{
    const BrowseRight right = browseRight();
    if (right == BrowseRight::Pending) {
        holdBrowseRequest(OP_ASKSHAREDDIRS, nullptr, 0);
        return;
    }
    const bool allowed = right == BrowseRight::Allowed;

    if (!allowed) {
        logDebug([&]() -> QString { return QStringLiteral("User %1 (%2) requested your list of shared directories -> denied")
                     .arg(argStr(statusName()), argStr(m_userIDHybrid)); });
        auto packet = std::make_unique<Packet>(OP_ASKSHAREDDENIEDANS, 0);
        packet->prot = OP_EDONKEYPROT;
        sendPacket(std::move(packet));
        return;
    }

    // MFC IDS_SHAREDREQ1 (ListenSocket.cpp:710)
    logStatusInfo(QStringLiteral("User %1 (%2) requested your list of shared directories -> accepted")
                      .arg(argStr(statusName()), argStr(m_userIDHybrid)));
    sendSharedDirectories();
}

// ===========================================================================
// processAskSharedFilesDir — respond to OP_ASKSHAREDFILESDIR
// ===========================================================================

void UpDownClient::processAskSharedFilesDir(const uint8* data, uint32 size)
{
    const BrowseRight right = browseRight();
    if (right == BrowseRight::Pending) {
        holdBrowseRequest(OP_ASKSHAREDFILESDIR, data, size);
        return;
    }
    const bool allowed = right == BrowseRight::Allowed;

    // Read first: both log lines name the directory (MFC ListenSocket.cpp:727-729)
    QString reqDir;
    if (data && size > 0) {
        SafeMemFile io(data, size);
        reqDir = io.readString(m_unicodeSupport);
    }

    if (!allowed) {
        logDebug([&]() -> QString { return QStringLiteral("User %1 (%2) requested your list of shared files for directory '%3' -> denied")
                     .arg(argStr(statusName()), argStr(m_userIDHybrid), argStr(reqDir)); });
        auto packet = std::make_unique<Packet>(OP_ASKSHAREDDENIEDANS, 0);
        packet->prot = OP_EDONKEYPROT;
        sendPacket(std::move(packet));
        return;
    }

    if (!data || size == 0 || !theApp.sharedFileList)
        return;

    // MFC IDS_SHAREDREQ2 (ListenSocket.cpp:731)
    logStatusInfo(QStringLiteral("User %1 (%2) requested your list of shared files for directory '%3' -> accepted")
                      .arg(argStr(statusName()), argStr(m_userIDHybrid), argStr(reqDir)));

    // The name is one we handed out, or one of the two fixed ones
    // (MFC ListenSocket.cpp:736-763).
    const bool largePeer = supportsLargeFiles();
    std::vector<KnownFile*> matchedFiles;
    if (reqDir == QLatin1StringView(OP_INCOMPLETE_SHARED_FILES)) {
        if (theApp.downloadQueue) {
            for (PartFile* partFile : theApp.downloadQueue->files())
                if (partFile->status(true) == PartFileStatus::Ready)
                    matchedFiles.push_back(partFile);
        }
    } else if (reqDir == QLatin1StringView(OP_OTHER_SHARED_FILES)) {
        matchedFiles = theApp.sharedFileList->singleSharedFilesForBrowse();
    } else if (const QString dir = theApp.sharedFileList->dirNameByPseudo(reqDir); !dir.isEmpty()) {
        matchedFiles = theApp.sharedFileList->filesInDirectory(dir);
        std::erase_if(matchedFiles, [](const KnownFile* file) { return file->isPartFile(); });
    } else {
        logDebug([&]() -> QString { return QStringLiteral("View shared files: no directory behind \"%1\" — sending an empty list")
                     .arg(reqDir); });
    }
    if (!largePeer)
        std::erase_if(matchedFiles, [](const KnownFile* file) { return file->isLargeFile(); });

    // the name goes back as it came
    SafeMemFile response;
    response.writeString(reqDir, peerStringMode());
    response.writeUInt32(static_cast<uint32>(matchedFiles.size()));

    for (KnownFile* file : matchedFiles)
        writeOfferedFile(response, *file);

    auto packet = std::make_unique<Packet>(response, OP_EDONKEYPROT, OP_ASKSHAREDFILESDIRANS);
    sendPacket(std::move(packet));
}

// ===========================================================================
// writeOfferedFile — one file record for a browsing client
// ===========================================================================

UTF8Mode UpDownClient::peerStringMode() const
{
    return m_unicodeSupport ? UTF8Mode::Raw : UTF8Mode::None;
}

// MFC CSharedFileList::CreateOfferedFilePacket with pClient (SharedFileList.cpp:919-1071).
void UpDownClient::writeOfferedFile(SafeMemFile& out, KnownFile& file) const
{
    // No address unless we can be reached at it.
    uint32 clientID = 0;
    uint16 clientPort = 0;
    if (theApp.isConnected() && !theApp.isFirewalled()) {
        clientID = theApp.getID();
        clientPort = theApp.advertisedTcpPort();
    }
    out.writeHash16(file.fileHash());
    out.writeUInt32(clientID);
    out.writeUInt16(clientPort);

    const uint32 emuleVersion = isEmuleClient() ? std::max(m_clientVersion, uint32{1}) : 0;
    const std::vector<Tag> tags = SharedFileList::offeredTagsForClient(file, emuleVersion);
    out.writeUInt32(static_cast<uint32>(tags.size()));
    const bool newTags = emuleVersion >= makeClientVersion(0, 42, 7);
    for (const Tag& tag : tags) {
        if (newTags)
            tag.writeNewEd2kTag(out, peerStringMode());
        else
            tag.writeTagToFile(out, peerStringMode());
    }
}

// ===========================================================================
// processSharedDirsAnswer — handle OP_ASKSHAREDDIRSANS
// ===========================================================================

void UpDownClient::processSharedDirsAnswer(const uint8* data, uint32 size)
{
    if (m_fileListRequested != 1) {
        // MFC IDS_SHAREDANSW2 (ListenSocket.cpp:812)
        logStatusInfo(QStringLiteral("User %1 (%2) sent unrequested list of shared directories - ignored")
                          .arg(argStr(statusName()), argStr(m_userIDHybrid)));
        return;
    }

    if (!data || size < 4)
        return;

    SafeMemFile io(data, size);
    const uint32 dirCount = io.readUInt32();

    if (dirCount == 0) {
        m_fileListRequested = 0;
        logStatusInfo(QStringLiteral("User %1 shares no files").arg(statusName()));
        return;
    }

    // Each directory entry requires at least a 2-byte length prefix: a count the
    // packet can't hold is a lie
    const qint64 remaining = io.length() - io.position();
    if (remaining < 2 || static_cast<qint64>(dirCount) > remaining / 2) {
        m_fileListRequested = 0;
        logDebug([&]() -> QString { return QStringLiteral("processSharedDirsAnswer: invalid dirCount %1 for %2 bytes")
                     .arg(dirCount).arg(remaining); });
        return;
    }

    // All directories are listed (the packet bounds them), but asked a few at a
    // time as answers come: one OP_ASKSHAREDFILESDIR per directory at once
    // flooded both sides. Beyond kMaxSharedDirs the rest is left out.
    constexpr uint32 kMaxSharedDirs = 65536;
    const uint32 kept = std::min(dirCount, kMaxSharedDirs);
    m_sharedDirsToAsk.clear();
    for (uint32 i = 0; i < kept; ++i) {
        QString dirName = io.readString(m_unicodeSupport);
        // MFC IDS_SHAREDANSW (ListenSocket.cpp:798)
        logStatusInfo(QStringLiteral("User %1 (%2) shares directory '%3'")
                          .arg(argStr(statusName()), argStr(m_userIDHybrid), argStr(dirName)));
        m_sharedDirsToAsk.push_back(std::move(dirName));
    }
    if (kept < dirCount)
        logStatusWarning(QStringLiteral("User %1 (%2) shares %3 directories, only the first %4 are listed")
                             .arg(argStr(statusName()), argStr(m_userIDHybrid))
                             .arg(dirCount).arg(kept));
    m_fileListRequested = static_cast<int>(kept);
    askNextSharedDirs();
}

// ===========================================================================
// processSharedFilesDirAnswer — handle OP_ASKSHAREDFILESDIRANS
// ===========================================================================

void UpDownClient::processSharedFilesDirAnswer(const uint8* data, uint32 size)
{
    if (!data || size < 4)
        return;

    SafeMemFile io(data, size);
    const QString dirName = io.readString(m_unicodeSupport);

    // MFC ListenSocket.cpp:824-831: IDS_SHAREDANSW3, IDS_SHAREDINFO1, IDS_SHAREDINFO2
    if (m_fileListRequested <= 0) {
        logStatusInfo(QStringLiteral("User %1 (%2) sent unrequested list of shared files for directory '%3' - ignored")
                          .arg(argStr(statusName()), argStr(m_userIDHybrid), argStr(dirName)));
        return;
    }
    logStatusInfo(QStringLiteral("User %1 (%2) sent list of shared files for directory '%3'")
                      .arg(argStr(statusName()), argStr(m_userIDHybrid), argStr(dirName)));

    // The rest is the file list; processSharedFileList() counts the answer.
    const auto pos = static_cast<uint32>(io.position());
    processSharedFileList(data + pos, size - pos, dirName, true);
    askNextSharedDirs();   // one answered, the next one out
    if (m_fileListRequested == 0)
        logStatusInfo(QStringLiteral("User %1 (%2) finished sending lists of shared files")
                          .arg(argStr(statusName()), argStr(m_userIDHybrid)));
}

// ===========================================================================
// processSharedDenied — handle OP_ASKSHAREDDENIEDANS
// ===========================================================================

void UpDownClient::processSharedDenied()
{
    // Ends this request only (MFC ListenSocket.cpp:833-839): the peer may allow
    // it later, e.g. once we are its friend.
    m_fileListRequested = 0;
    m_sharedDirsToAsk.clear();
    logStatusWarning(QStringLiteral("User %1 (%2) denied access to list of shared directories/files")
                         .arg(argStr(statusName()), argStr(m_userIDHybrid)));
}

// ===========================================================================
// processChangeClientIP — handle OP_CHANGE_CLIENT_IP
// ===========================================================================

void UpDownClient::flushPendingIPChange()
{
    if (!m_sendIPPending)
        return;

    // Clear unconditionally. If the peer cannot be told now it is either gone or not
    // IPv6-capable, and re-queueing would leave the flag set forever.
    m_sendIPPending = false;

    if (!m_supportsIPv6 || !m_socket || !m_socket->isConnected())
        return;

    // The advertise gate, not the confidence gate: if the server probed our address and
    // found it unreachable we must not push it to peers either.
    if (!theApp.shouldAdvertisePublicIPv6())
        return;

    const Address ourIPv6 = theApp.publicIPv6();
    if (!ourIPv6.isIPv6())
        return;

    auto packet = std::make_unique<Packet>(OP_CHANGE_CLIENT_IP, 16, OP_EDONKEYPROT);
    std::memcpy(packet->pBuffer, ourIPv6.ipv6Bytes().data(), 16);
    sendPacket(std::move(packet));

    logDebug([&]() -> QString { return QStringLiteral("OP_CHANGE_CLIENT_IP to %1: our IPv6 is now %2")
                 .arg(userName(), ourIPv6.toString()); });
}

void UpDownClient::processChangeClientIP(const uint8* data, uint32 size)
{
    // Payload is 16 raw IPv6 bytes, network order, with no tag wrapper. Anything shorter
    // is not a truncated address we can use, it is a different packet.
    if (!data || size < 16)
        return;

    const Address announced = Address::fromIPv6Bytes(data);
    if (!announced.isPublicIP()) {
        logDebug([&]() -> QString { return QStringLiteral("OP_CHANGE_CLIENT_IP from %1: ignoring non-public address %2")
                     .arg(userName(), announced.toString()); });
        return;
    }

    m_userIPv6 = announced;
    m_openIPv6 = true;
    sourceIdentityChanged();

    // Only re-point the dial address if we were already going to use IPv6 for this peer;
    // an IPv4 connection in progress must not be redirected mid-flight.
    if (m_connectAddress.isIPv6())
        m_connectAddress = m_userIPv6;

    logDebug([&]() -> QString { return QStringLiteral("OP_CHANGE_CLIENT_IP from %1: new IPv6 %2")
                 .arg(userName(), announced.toString()); });
}

// ===========================================================================
// processAICHFileHashRequest — MFC ListenSocket.cpp:1545-1571
// ===========================================================================

void UpDownClient::processAICHFileHashRequest(const uint8* data, uint32 size)
{
    SafeMemFile io(data, size);
    uint8 fileHash[16];
    io.readHash16(fileHash);

    KnownFile* file = findUploadFile(fileHash);
    if (!file) {
        checkFailedFileIdReqs(fileHash);
        return;
    }

    // A peer with file identifiers gets the AICH hash inside the identifier instead.
    if (!isSupportingAICH() || !file->fileIdentifier().hasAICHHash())
        return;

    SafeMemFile dataOut;
    dataOut.writeHash16(fileHash);
    file->fileIdentifier().getAICHHash().write(dataOut);

    auto packet = std::make_unique<Packet>(dataOut, OP_EMULEPROT, OP_AICHFILEHASHANS);
    sendPacket(std::move(packet));
}

// ===========================================================================
// processChangeClientID — MFC ListenSocket.cpp:604-636
// ===========================================================================

void UpDownClient::processChangeClientID(const uint8* data, uint32 size)
{
    SafeMemFile io(data, size);
    const uint32 newUserID = io.readUInt32();      // ed2k ID, wire order
    const uint32 newServerIP = io.readUInt32();    // network order

    Server* newServer = theApp.serverList
        ? theApp.serverList->getServerByIP(newServerIP)
        : nullptr;

    if (isLowID(newUserID)) {
        // A Low ID is only meaningful together with the server that issued it, so an
        // unknown server means we cannot use the ID either.
        if (!newServer)
            return;
        setUserIDHybrid(newUserID);
        setServerAddress(Address::fromNetworkOrder(newServerIP));
        setServerPort(newServer->port());
    } else if (Address::fromNetworkOrder(newUserID) == m_userAddress) {
        // A High ID is the peer's own IPv4 — believe it only if it is the address we are
        // actually talking to. m_userIDHybrid keeps High IDs in host order.
        setUserIDHybrid(ntohl(newUserID));
        if (newServer) {
            setServerAddress(Address::fromNetworkOrder(newServerIP));
            setServerPort(newServer->port());
        }
    } else {
        logDebug([&]() -> QString { return QStringLiteral("OP_CHANGE_CLIENT_ID from %1: unknown contents (id=%2)")
                     .arg(userName(), ipstr(newUserID)); });
    }
}

// ===========================================================================
// statusName — who a user-facing log line talks about
// ===========================================================================

QString UpDownClient::statusName() const
{
    // A peer we never shook hands with has no name yet; the address still tells them apart
    if (!m_username.isEmpty())
        return m_username;
    return QStringLiteral("%1:%2").arg(m_userAddress.toString()).arg(m_userPort);
}

// ===========================================================================
// expectsSourcesFor — is a source answer for this file one we asked for?
// ===========================================================================

bool UpDownClient::expectsSourcesFor(const PartFile* file) const
{
    // Never asked this client for sources: nothing to answer
    if (m_lastAskedForSources == 0)
        return false;
    // We ask for m_reqFile; an A4AF swap may have moved it since
    return file == m_reqFile
        || std::ranges::find(m_otherRequests, file) != m_otherRequests.end()
        || std::ranges::find(m_otherNoNeeded, file) != m_otherNoNeeded.end();
}

// ===========================================================================
// Anti-leecher — eMule Xtreme DLP port (srchybrid/BaseClient.cpp:4316-4800,
// UploadClient.cpp:1937-2011). Rules live in the specialdlp library (DlpLoader).
// The ClientAnalyzer reuses the verdicts as its nick/mod thief flag, so the checks run
// for either switch; only the DLP switch bans or cuts the score to a third.
// ===========================================================================

namespace {

bool dlpChecksWanted()
{
    return thePrefs.antiLeecher() || thePrefs.clientAnalyzer();
}

} // namespace

void UpDownClient::processUnknownHelloTag(const Tag& tag, QString& reason, bool& md4Found) const
{
    if (!reason.isEmpty() || !theApp.dlp || !dlpChecksWanted())
        return;
    if (const auto snafu = theApp.dlp->checkHelloTag(tag.nameId())) {
        reason = QStringLiteral("Suspect Hello-Tag: %1").arg(*snafu);
        return;
    }
    // Leecher communities hide an md4 string in a private tag
    if (theApp.dlp->isLoaded() && tag.isStr() && tag.strValue().length() >= 32)
        md4Found = true;
}

void UpDownClient::processUnknownInfoTag(const Tag& tag, QString& reason) const
{
    if (!reason.isEmpty() || !theApp.dlp || !dlpChecksWanted())
        return;
    if (const auto snafu = theApp.dlp->checkInfoTag(tag.nameId()))
        reason = QStringLiteral("Suspect eMuleInfo-Tag: %1").arg(*snafu);
}

void UpDownClient::runAntiLeecher(const QString& tagReason, bool md4Tag)
{
    checkAnalyzerCorruptSender();

    if (!dlpChecksWanted()) {
        // Switched off: soft verdicts no longer apply. Bans run out on their own.
        if (m_leecherCategory != LeecherCategory::None)
            clearLeecher();
        return;
    }

    // Own rule, needs no DLP list: every real eMuleQt sends MODMISC_HTTPCACHE
    // (since v0.4.0, older ones are not cared for). Bans in every DLP mode.
    if (!m_supportsHttpCache && parseEmuleQtModVersion(m_modVersion) != 0) {
        banLeecher(QStringLiteral("Fake eMule Qt modstring"), LeecherCategory::FakeEmuleQt);
        return;
    }
    if (m_leecherCategory == LeecherCategory::FakeEmuleQt) {
        clearLeecher();
        m_dlpCheckedSoftware.clear();
        m_dlpCheckedName.clear();
    }

    if (!theApp.dlp || !theApp.dlp->isLoaded()) {
        if (m_leecherCategory != LeecherCategory::None)
            clearLeecher();
        return;
    }

    if (!tagReason.isEmpty()) {
        banLeecher(tagReason, LeecherCategory::Snafu);
        return;
    }
    if (md4Tag) {
        banLeecher(QStringLiteral("md4-string in opcode"), LeecherCategory::Md4Tag);
        return;
    }
    // A good hello now: drop the md4 verdict and look at everything again
    if (m_leecherCategory == LeecherCategory::Md4Tag) {
        clearLeecher();
        m_dlpCheckedSoftware.clear();
        m_dlpCheckedName.clear();
    }

    testLeecher();

    // Ghost mod: score cut only, below every other verdict
    const QString& ghostReason = !m_ghostModReason.isEmpty() ? m_ghostModReason : m_ghostModInfoReason;
    if (!ghostReason.isEmpty()) {
        if (m_leecherCategory == LeecherCategory::None)
            banLeecher(ghostReason, LeecherCategory::GhostMod);
    } else if (m_leecherCategory == LeecherCategory::GhostMod) {
        clearLeecher();
    }
}

void UpDownClient::testLeecher()
{
    DlpLoader& dlp = *theApp.dlp;

    // Mod string, again only when software or mod changed
    const QString software = m_clientSoftwareStr + QLatin1Char('|') + m_modVersion;
    if (m_dlpCheckedSoftware.isEmpty() || m_dlpCheckedSoftware != software) {
        m_dlpCheckedSoftware = software;
        if (const auto reason = dlp.checkModstringHard(m_modVersion, m_clientSoftwareStr)) {
            banLeecher(*reason, LeecherCategory::Hard);
            return;
        }
        if (const auto reason = dlp.checkModstringSoft(m_modVersion, m_clientSoftwareStr)) {
            banLeecher(*reason, LeecherCategory::ModSoft);
            return;
        }
        if (m_leecherCategory == LeecherCategory::ModSoft) {
            clearLeecher();             // a good mod now
            m_dlpCheckedName.clear();
        }
    }

    if (hasValidHash() && dlp.checkUserhash(m_userHash.data())) {
        banLeecher(QStringLiteral("*AJ*"), LeecherCategory::Userhash);
        return;
    }

    // User name, again only when it changed; Xtreme order: name+hash+mod, soft, hard
    if (m_leecherCategory != LeecherCategory::ModSoft && !m_username.isEmpty()
        && m_dlpCheckedName != m_username)
    {
        m_dlpCheckedName = m_username;
        if (hasValidHash()) {
            if (const auto reason = dlp.checkNameHashMod(m_username, md4str(m_userHash.data()), m_modVersion)) {
                banLeecher(*reason, LeecherCategory::UserSoft);
                return;
            }
        }
        if (const auto reason = dlp.checkUsernameSoft(m_username)) {
            banLeecher(*reason, LeecherCategory::UserSoft);
            return;
        }
        if (const auto reason = dlp.checkUsernameHard(m_username)) {
            banLeecher(*reason, LeecherCategory::Hard);
            return;
        }
        if (m_leecherCategory == LeecherCategory::UserSoft)
            clearLeecher();
    }
}

bool UpDownClient::checkDlpChatSpam(const QString& message)
{
    // Xtreme: the first message of a non-friend only (srchybrid/BaseClient.cpp:3929-3945)
    if (m_messagesReceived != 0 || m_friend != nullptr || !dlpChecksWanted() || !theApp.dlp)
        return false;
    const auto reason = theApp.dlp->checkMessageSpam(message);
    if (!reason)
        return false;
    if (!thePrefs.antiLeecher()) {
        // Analyzer only: counted, the message still shows
        noteAnalyzerSpam(*reason);
        return false;
    }
    endChatSession();
    banLeecher(*reason, LeecherCategory::Spammer);
    return true;
}

void UpDownClient::banLeecher(const QString& reason, LeecherCategory category)
{
    // ClientAnalyzer: chat spam counts, every other verdict is the nick/mod thief flag
    if (category == LeecherCategory::Spammer) {
        noteAnalyzerSpam(reason);
    } else {
        analyzerFlag(AnalyzerRecord::kFlagDlp, true, reason);
    }
    if (!thePrefs.antiLeecher()) {
        // Analyzer only: the verdict is kept for a later clear, no ban, no third
        m_leecherCategory = category;
        m_leecherReason = reason;
        return;
    }

    const bool soft = category == LeecherCategory::ModSoft || category == LeecherCategory::UserSoft
                   || category == LeecherCategory::Md4Tag;
    const bool reduceScore = category == LeecherCategory::GhostMod || (soft && thePrefs.antiLeecherSoftReduceScore());

    if (m_leecherCategory != category) {
        m_leecherCategory = category;
        m_leecherReason = reason;
        // A ban logs its own line in ban()
        if (reduceScore && thePrefs.logBannedClients())
            logLeecher(QStringLiteral("Reduced score: [DLP] %1; %2").arg(reason, leecherLogInfo()));
    }
    // Not MFC/Xtreme: a leecher loses uploads only and stays a download source.
    // Chat spam is no upload matter, so that one stays a full ban.
    if (!reduceScore)
        ban(QStringLiteral("[DLP] ") + reason, 0, category != LeecherCategory::Spammer);
}

void UpDownClient::clearLeecher()
{
    analyzerFlag(AnalyzerRecord::kFlagDlp, false);   // held 2 h after the last hit
    if (thePrefs.antiLeecher() && thePrefs.logBannedClients())
        logLeecher(QStringLiteral("No longer flagged: [DLP] %1; %2").arg(m_leecherReason, leecherLogInfo()));
    m_leecherCategory = LeecherCategory::None;
    m_leecherReason.clear();
}

// ===========================================================================
// ClientAnalyzer — WiZaRd's behaviour score (eMuleFuture AntiLeech/ClientAnalyzer.cpp).
// Its own nick tags and mod string lists are not ported: the DLP verdicts above set
// kFlagDlp. The 6-failed-downloads ban is left to FruitlessSessionLedger, which already
// pauses and quarantines such peers; the analyzer only scores those sessions.
// ===========================================================================

namespace {

QString analyzerFlagName(uint32 flag)
{
    switch (flag) {
    case AnalyzerRecord::kFlagDlp:         return QStringLiteral("DLP verdict");
    case AnalyzerRecord::kFlagFileFaker:   return QStringLiteral("file faker");
    case AnalyzerRecord::kFlagUdpFnfFaker: return QStringLiteral("UDP FNF faker");
    default:                               return QStringLiteral("flag %1").arg(flag);
    }
}

} // namespace

float UpDownClient::analyzerScore() const
{
    const AnalyzerRecord* r = analyzerRecordView();
    if (!r)
        return 1.0f;
    const bool forUs = analyzerHasSomethingForUs();
    const uint32 reaskTime = ClientAnalyzer::reaskTimeFor(m_clientSoft);
    const float s = r->score(forUs, reaskTime);

    // Band crossings only: the balance moves with every chunk, a line per change would flood
    const bool penalized = m_analyzerPenalized ? s < AnalyzerRecord::kRecoveredAbove
                                               : s < AnalyzerRecord::kPenalizedBelow;
    if (penalized != m_analyzerPenalized) {
        m_analyzerPenalized = penalized;
        if (thePrefs.logBannedClients()) {
            const QString why = penalized ? r->reasons(forUs, reaskTime) : QString();
            logLeecher(QStringLiteral("[CA] Score %1 (%2)%3; %4")
                           .arg(s, 0, 'f', 2)
                           .arg(penalized ? QStringLiteral("penalized") : QStringLiteral("back to normal"),
                                why.isEmpty() ? QString() : QStringLiteral(": ") + why,
                                leecherLogInfo()));
        }
    }
    return s;
}

std::optional<float> UpDownClient::analyzerRecordScore() const
{
    const AnalyzerRecord* r = analyzerRecordView();
    if (!r)
        return std::nullopt;
    return r->score(analyzerHasSomethingForUs(), ClientAnalyzer::reaskTimeFor(m_clientSoft));
}

QString UpDownClient::analyzerReasons() const
{
    const AnalyzerRecord* r = analyzerRecordView();
    return r ? r->reasons(analyzerHasSomethingForUs(), ClientAnalyzer::reaskTimeFor(m_clientSoft)) : QString();
}

void UpDownClient::noteAnalyzerUploadRequest(uint64 now)
{
    AnalyzerRecord* r = analyzerRecord();
    if (!r)
        return;
    // A reask only while it waits: the first ask has no interval
    if (m_uploadState == UploadState::OnUploadQueue && m_lastUpRequest != 0 && now > m_lastUpRequest) {
        const uint32 reaskTime = ClientAnalyzer::reaskTimeFor(m_clientSoft);
        const auto interval = static_cast<uint32>(std::min<uint64>(now - m_lastUpRequest, UINT32_MAX));
        if (r->noteReask(interval, reaskTime) && thePrefs.logBannedClients())
            logLeecher(QStringLiteral("[CA] Fast reask: %1 reasks @ %2 s avg; %3")
                           .arg(r->reasks).arg(r->avgReaskMs / 1000).arg(leecherLogInfo()));
    }
    checkAnalyzerFileFaker();
}

void UpDownClient::noteAnalyzerUploadSession(bool delivered)
{
    if (AnalyzerRecord* r = analyzerRecord(); r && r->addUlSession(!delivered) && thePrefs.logBannedClients())
        logLeecher(QStringLiteral("[CA] %1 empty upload sessions in a row, slot only while connected; %2")
                       .arg(r->badUlSessions).arg(leecherLogInfo()));
}

bool UpDownClient::analyzerWantsLiveSocket() const
{
    const AnalyzerRecord* r = analyzerRecordView();
    return r && r->wantsLiveSocket();
}

void UpDownClient::noteAnalyzerCorruptSender()
{
    // Proven identity only: a borrowed hash must not get its owner banned for 60 days
    if (thePrefs.clientAnalyzer() && theApp.clientAnalyzer && hasValidHash() && hasPassedSecureIdent(true)
        && theApp.clientAnalyzer->addCorruptSender(m_userHash.data()) && thePrefs.logBannedClients())
        logLeecher(QStringLiteral("[CA] Remembered as corrupt data sender for 60 days; %1").arg(leecherLogInfo()));
}

AnalyzerRecord* UpDownClient::analyzerRecord()
{
    if (!thePrefs.clientAnalyzer() || !theApp.clientAnalyzer || !hasValidHash())
        return nullptr;
    ClientAnalyzer& ca = *theApp.clientAnalyzer;

    // A copy made for another hash is void
    if (m_analyzerSession && !md4equ(m_analyzerSession->key.data(), m_userHash.data()))
        m_analyzerSession.reset();

    if (hasPassedSecureIdent(true)) {
        bool created = false;
        AnalyzerRecord& stored = ca.record(m_userHash.data(), &created);
        if (m_analyzerSession) {
            // Proven now: what it did meanwhile becomes the record
            const uint32 seen = stored.lastSeen;
            stored = *m_analyzerSession;
            stored.lastSeen = seen;
            m_analyzerSession.reset();
        } else if (created && m_credits) {
            ClientAnalyzer::seedFromCredits(stored, *m_credits);
        }
        return &stored;
    }

    if (!m_analyzerSession) {
        m_analyzerSession = std::make_unique<AnalyzerRecord>(ca.snapshot(m_userHash.data()));
        if (m_credits)
            ClientAnalyzer::seedFromCredits(*m_analyzerSession, *m_credits);
    }
    return m_analyzerSession.get();
}

const AnalyzerRecord* UpDownClient::analyzerRecordView() const
{
    if (!thePrefs.clientAnalyzer() || !theApp.clientAnalyzer || !hasValidHash())
        return nullptr;
    if (m_analyzerSession && md4equ(m_analyzerSession->key.data(), m_userHash.data()))
        return m_analyzerSession.get();
    return hasPassedSecureIdent(true) ? theApp.clientAnalyzer->find(m_userHash.data()) : nullptr;
}

bool UpDownClient::analyzerHasSomethingForUs() const
{
    return m_reqFile != nullptr
        && (m_downloadState == DownloadState::Downloading || m_downloadState == DownloadState::OnQueue);
}

void UpDownClient::analyzerFlag(uint32 flag, bool set, const QString& detail)
{
    AnalyzerRecord* r = analyzerRecord();
    if (!r)
        return;
    const auto now = static_cast<int64>(std::time(nullptr));
    const bool changed = set ? r->setFlag(flag, now) : r->clearFlag(flag, now);
    if (changed && thePrefs.logBannedClients()) {
        logLeecher(QStringLiteral("[CA] %1 %2%3; %4")
                       .arg(set ? QStringLiteral("Marked as") : QStringLiteral("Cleared from"),
                            analyzerFlagName(flag),
                            detail.isEmpty() ? QString() : QStringLiteral(" - ") + detail,
                            leecherLogInfo()));
    }
}

void UpDownClient::noteAnalyzerSpam(const QString& reason)
{
    AnalyzerRecord* r = analyzerRecord();
    if (!r)
        return;
    r->addSpam();
    // Analyzer only: banLeecher() logs nothing then
    if (!thePrefs.antiLeecher() && thePrefs.logBannedClients())
        logLeecher(QStringLiteral("[CA] Chat spam #%1 - %2; %3").arg(r->spams).arg(reason, leecherLogInfo()));
}

void UpDownClient::checkAnalyzerFileFaker()
{
    if (!thePrefs.clientAnalyzer())
        return;
    // It is a complete source for our download and asks us for that same file
    const bool completeAsker = m_completeSource && m_reqFile
        && md4equ(m_reqFile->fileHash(), m_reqUpFileId.data());
    // Its own part status for the file it asks for is complete
    const bool completeStatus = m_upPartCount > 0
        && std::ranges::all_of(m_upPartStatus, [](uint8 part) { return part != 0; });
    if (completeAsker)
        analyzerFlag(AnalyzerRecord::kFlagFileFaker, true, QStringLiteral("complete source asks for the same file"));
    else if (completeStatus)
        analyzerFlag(AnalyzerRecord::kFlagFileFaker, true, QStringLiteral("asks for a file it reports complete"));
    else
        analyzerFlag(AnalyzerRecord::kFlagFileFaker, false);
}

void UpDownClient::checkAnalyzerCorruptSender()
{
    if (!thePrefs.clientAnalyzer() || !theApp.clientAnalyzer || !hasValidHash() || isFullyBanned())
        return;
    if (theApp.clientAnalyzer->isCorruptSender(m_userHash.data()))
        ban(QStringLiteral("[CA] Sent corrupt data within the last 60 days"));
}

// ===========================================================================
// Kad callback helpers — MFC BaseClient.cpp:1435-1449, split out of tryToConnect
// ===========================================================================

bool UpDownClient::kadCallbackAvailable() const
{
    return hasValidBuddyID() && kad::Kademlia::instance()
        && kad::Kademlia::instance()->isConnected()
        && ((!m_buddyAddress.isNull() && m_buddyPort != 0) || m_reqFile != nullptr);
}

bool UpDownClient::resolveBuddyAddress()
{
    if (!m_buddyAddress.isNull() && m_buddyPort != 0)
        return true;
    // Try to find buddy IP from Kad routing table if we don't have it
    kad::UInt128 buddyKadId(m_buddyID.data());
    if (auto* zone = kad::Kademlia::getInstanceRoutingZone()) {
        if (auto* contact = zone->getContact(buddyKadId)) {
            m_buddyAddress = contact->address();
            m_buddyPort = contact->getUDPPort();
            logDebug([&]() -> QString { return QStringLiteral("tryToConnect: found buddy IP from Kad routing table: %1:%2")
                         .arg(argStr(m_buddyAddress.toQHostAddress().toString()), argStr(m_buddyPort)); });
        }
    }
    return !m_buddyAddress.isNull() && m_buddyPort != 0;
}

void UpDownClient::sendKadCallback()
{
    // Not MFC (amule#2922): our crypt options + user hash, so the target can dial obfuscated
    namespace cc = kad::callbackcrypt;
    cc::Fields ours;
    if (auto* kadPrefs = kad::Kademlia::getInstancePrefs())
        ours.cryptOptions = kadPrefs->myConnectOptions(true, false);
    ours.userHash = thePrefs.userHash();
    // A buddy without bit 12 drops them from the 0x52; every buddy forwards the 0xAD reask as
    // read. Sent first so it mostly arrives before the OP_CALLBACK. Only when a side requires
    // obfuscation: else the plain dial works anyway.
    const bool peerRequires = m_supportsCryptLayer && m_requestsCryptLayer && m_requiresCryptLayer;
    if (weRequireCryptLayer() || peerRequires)
        sendKadCallbackCrypt(ours);

    SafeMemFile data;
    kad::UInt128 buddyKadId(m_buddyID.data());
    kad::io::writeUInt128(data, buddyKadId);
    kad::UInt128 fileId(m_reqFile->fileHash());
    kad::io::writeUInt128(data, fileId);
    data.writeUInt16(theApp.advertisedTcpPort());
    data.writeUInt32(0);   // eMuleAI's IP hint slot
    data.writeUInt8(ours.cryptOptions);
    data.writeHash16(ours.userHash.data());

    auto packet = std::make_unique<Packet>(data, OP_KADEMLIAHEADER, KADEMLIA_CALLBACK_REQ);
    m_connectingState = ConnectingState::KadCallback;
    // Not MFC: over the relay's limits the request would be dropped unanswered, so
    // it is not sent. The attempt then ends by the callback timeout, as a drop does.
    const bool send = !theApp.clientList
        || theApp.clientList->allowRelayRequest(m_buddyAddress, m_buddyID.data(),
                                                RelayRequest::KadCallback);
    // MFC FIXME: We don't know which kad version the buddy has, so we need to send unencrypted
    // Ideally the buddy's Kad UDP key came with the source answer and is used here: unkeyed, the relay can't verify our IP
    if (send && theApp.clientUDP)
        theApp.clientUDP->sendPacket(std::move(packet),
                                     Endpoint(m_buddyAddress, m_buddyPort),
                                     false, nullptr, true, 0);
    setDownloadState(DownloadState::WaitCallbackKad);
    kad::logKad(QStringLiteral("Kad: callback request via buddy %1:%2%3")
                    .arg(argStr(m_buddyAddress.toQHostAddress().toString()), argStr(m_buddyPort),
                         argStr(send ? QString() : QStringLiteral(" — not sent, relay limit"))));
}

bool UpDownClient::serverCallbackKnownStale() const
{
    return m_staleCallbackUserID != 0 && m_staleCallbackUserID == m_userIDHybrid
        && m_staleCallbackServerPort == m_serverPort
        && m_staleCallbackServer == m_serverAddress;
}

// ===========================================================================
// Pointer route after a failed buddy callback — ipv6-spec §5.6.1, not MFC
// ===========================================================================

bool UpDownClient::rerouteViaPointer()
{
    // The callback ends in a dial to us: useless while we are firewalled
    if (m_kadPointerSourceIP == 0 || !m_reqFile || !hasValidHash() || !isEd2kClient()
        || theApp.isFirewalled())
        return false;
    std::array<uint8, 16> fileHash{};
    std::memcpy(fileHash.data(), m_reqFile->fileHash(), 16);
    const kad::PointerRoute::BuddyEndpoint failed{
        m_buddyAddress.isNull() ? uint32{0} : m_buddyAddress.toNetworkUint32(), m_buddyPort};
    QPointer<UpDownClient> self(this);
    const bool waiting = kad::PointerRoute::reroute(
        kad::UInt128(m_userHash.data()), m_kadPointerSourceIP, fileHash, failed,
        [self, fileHash](std::optional<kad::Search::PointerHit> hit) {
            if (!self)
                return;
            const uint32 ip = hit ? hit->buddyIP : 0;
            const uint16 port = hit ? hit->buddyPort : uint16{0};
            const std::array<uint8, 16> id = hit ? hit->buddyHash : std::array<uint8, 16>{};
            // Queued: may arrive inside disconnected()
            QTimer::singleShot(0, self.data(), [self, fileHash, ip, port, id] {
                if (self)
                    self->onPointerResolved(fileHash, ip, port, id);
            });
        });
    if (!waiting)
        return false;
    setDownloadState(DownloadState::WaitCallbackKad);
    logDebug([&]() -> QString { return QStringLiteral("Kad callback to %1 failed, asking its buddy pointer")
                 .arg(dbgGetClientInfo()); });
    return true;
}

void UpDownClient::onPointerResolved(const std::array<uint8, 16>& fileHash, uint32 buddyIP,
                                     uint16 buddyPort, const std::array<uint8, 16>& buddyID)
{
    // Still the attempt that asked: same file, nothing else started meanwhile
    if (!m_reqFile || std::memcmp(m_reqFile->fileHash(), fileHash.data(), 16) != 0
        || m_downloadState != DownloadState::WaitCallbackKad
        || m_connectingState != ConnectingState::None)
        return;
    if (buddyIP != 0) {
        setBuddyID(buddyID.data());
        setBuddyAddress(Address::fromNetworkOrder(buddyIP));
        setBuddyPort(buddyPort);
    }
    if (buddyIP == 0 || !kadCallbackAvailable()) {
        dropAsDeadSource();
        return;
    }
    logDebug([&]() -> QString { return QStringLiteral("Kad callback to %1 via pointer buddy %2:%3")
                 .arg(dbgGetClientInfo(), ipstr(buddyIP)).arg(buddyPort); });
    if (theApp.clientList)
        theApp.clientList->addConnectingClient(this);   // connect timeout for this attempt
    sendKadCallback();
}

void UpDownClient::dropAsDeadSource()
{
    if (theApp.clientList)
        theApp.clientList->globalDeadSourceList.addDeadSource(deadSourceKey(), hasLowID());
    // Leaves the file's source list; the ClientList reaper takes the client
    // once nothing else holds it. Without this a long download fills up with
    // dead peers until maxSourcesPerFile refuses every new one.
    if (theApp.downloadQueue && m_downloadState != DownloadState::None)
        theApp.downloadQueue->removeSource(this);
    else
        setDownloadState(DownloadState::None);
}

// ===========================================================================
// maybeSeedEd3kFromPeer — ed3k Kad seed (bootstrap.md §1 source 4)
// ===========================================================================

void UpDownClient::maybeSeedEd3kFromPeer()
{
    if (theApp.ed3kKadSeed && hasValidHash())
        theApp.ed3kKadSeed(*this);
}

// ===========================================================================
// askNextSharedDirs — pace OP_ASKSHAREDFILESDIR
// ===========================================================================

void UpDownClient::askNextSharedDirs()
{
    // m_fileListRequested counts answers still due: the queued ones plus those out
    constexpr int kSharedDirsInFlight = 32;
    if (m_fileListRequested <= 0) {
        m_sharedDirsToAsk.clear();
        return;
    }
    while (!m_sharedDirsToAsk.empty()
           && m_fileListRequested - static_cast<int>(m_sharedDirsToAsk.size()) < kSharedDirsInFlight) {
        SafeMemFile reqData;
        reqData.writeString(m_sharedDirsToAsk.front(), peerStringMode());
        m_sharedDirsToAsk.pop_front();
        sendPacket(std::make_unique<Packet>(reqData, OP_EDONKEYPROT, OP_ASKSHAREDFILESDIR));
    }
}

// ===========================================================================
// Kad callback crypt fields (amule#2922) — target side, not MFC
// ===========================================================================

Address UpDownClient::vetKadCallbackTarget(uint32 ipHost, uint16 tcpPort)
{
    const Address target = vetPeerAddress(Address::fromHostOrder(ipHost), theApp.ipFilter,
                                          theApp.clientList);
    if (target.isNull() || tcpPort == 0
        || (theApp.isOwnTcpPort(tcpPort) && target == Address::fromNetworkOrder(theApp.publicIP())))
        return {};
    return target;
}

void UpDownClient::dialKadCallbackRequester(const Address& target, uint16 tcpPort,
                                            const kad::callbackcrypt::Fields* fields, bool redial)
{
    // A redial answers the callback that was just dialled plain, within its rate window
    if (!redial && !theApp.clientList->allowCallbackRequest(target))
        return;
    theApp.clientList->addTrackCallbackRequests(target);

    UpDownClient* callback = theApp.clientList->findByConnIP(target.toNetworkUint32(), tcpPort);
    if (!callback) {
        // The address goes in the userId slot (MFC ListenSocket.cpp:1392): with 0 there
        // the client reads as LowID and is never dialled.
        callback = new UpDownClient(tcpPort, target.toUint32(), 0, 0, nullptr);
        callback->setConnectAddress(target);
        theApp.clientList->addClient(callback);
    }
    if (fields)
        callback->applyCallbackCrypt(fields->cryptOptions, fields->userHash.data());
    callback->tryToConnect(true);
}

// A 0xAD our buddy forwarded: @p control starts at its zero file hash. @p requester is the
// address the buddy saw; OP_CALLBACK carries IPv4 only, so only that can match.
void UpDownClient::processKadCallbackCrypt(const Address& requester, const uint8* control, uint32 size)
{
    namespace cc = kad::callbackcrypt;
    // A buddy with bit 12 relays the fields in OP_CALLBACK itself
    if (m_relaysKadCallbackCrypt || !requester.isIPv4() || !theApp.clientList)
        return;
    const auto reask = cc::parseReask(control, size);
    if (!reask) {
        kad::logKad(QStringLiteral("Kad: malformed 0xAD from %1 dropped").arg(requester.toString()));
        return;
    }
    // The check OP_CALLBACK makes: a file we share or download
    const uint8* file = reask->fileHash.data();
    if (!(theApp.sharedFileList && theApp.sharedFileList->getFileByID(file))
        && !(theApp.downloadQueue && theApp.downloadQueue->fileByID(file)))
        return;

    const uint32 ip = requester.toUint32();
    const uint16 tcp = reask->tcpPort;
    const QString who = QStringLiteral("%1:%2").arg(requester.toString(), argStr(tcp));
    switch (theApp.clientList->kadCallbackPending().noteReask(ip, tcp, reask->fields, getTickCount())) {
    case cc::ReaskAction::Keep:
        kad::logKad(QStringLiteral("Kad: 0xAD from %1, its crypt fields wait for its callback").arg(who));
        break;
    case cc::ReaskAction::DialWaiting:
        if (const Address target = vetKadCallbackTarget(ip, tcp); !target.isNull()) {
            kad::logKad(QStringLiteral("Kad: 0xAD from %1, dialling the callback that waited").arg(who));
            dialKadCallbackRequester(target, tcp, &reask->fields, false);
        }
        break;
    case cc::ReaskAction::DialAgain: {
        UpDownClient* answered = theApp.clientList->findByConnIP(requester.toNetworkUint32(), tcp);
        if (answered && (answered->m_connectingState == ConnectingState::DirectTCP
                         || (answered->socket() && answered->socket()->isConnected()))) {
            // The plain dial still runs. One that requires obfuscation closes it: dial again then
            if (answered->m_dialedPlain && answered->m_infoPacketsReceived == InfoPacketState::None
                && (reask->fields.cryptOptions & CONNECT_OPT_CRYPT_REQUIRED)
                && thePrefs.cryptLayerSupported())
                answered->m_callbackCryptRetry = std::make_unique<cc::Fields>(reask->fields);
            break;
        }
        if (const Address target = vetKadCallbackTarget(ip, tcp); !target.isNull()) {
            kad::logKad(QStringLiteral("Kad: 0xAD from %1, dialling its callback again with its hash").arg(who));
            dialKadCallbackRequester(target, tcp, &reask->fields, true);
        }
        break;
    }
    }
}

// Requester side: the 0xAD reask through the target's buddy. IPv4 only: the target matches it
// with the OP_CALLBACK by the address its buddy saw, and that carries IPv4 only.
void UpDownClient::sendKadCallbackCrypt(const kad::callbackcrypt::Fields& ours)
{
    if (!m_buddyAddress.isIPv4() || !m_reqFile || !theApp.clientUDP)
        return;
    const std::vector<uint8> body = kad::callbackcrypt::buildReask(
        m_buddyID.data(), ours, m_reqFile->fileHash(), theApp.advertisedTcpPort());
    if (theApp.clientList
        && !theApp.clientList->allowRelayRequest(m_buddyAddress, m_buddyID.data(),
                                                 RelayRequest::ReaskCallback,
                                                 static_cast<uint32>(body.size())))
        return;
    SafeMemFile data;
    data.write(body.data(), static_cast<qint64>(body.size()));
    auto packet = std::make_unique<Packet>(data, OP_EMULEPROT, OP_REASKCALLBACKUDP);
    // Unencrypted, as the plain reask through a buddy (MFC FIXME: buddy's Kad version unknown)
    theApp.clientUDP->sendPacket(std::move(packet), Endpoint(m_buddyAddress, m_buddyPort),
                                 false, nullptr, true, 0);
    // A target without the extension answers OP_FILENOTFOUND: that keeps the source. Its
    // Kad record address until its hello, then the one it connects from.
    if (theApp.clientList) {
        auto& sent = theApp.clientList->kadCallbackSent();
        const uint64 now = getTickCount();
        sent.note(m_connectAddress.toUint32(), now);
        sent.note(m_userAddress.toUint32(), now);
    }
    kad::logKad(QStringLiteral("Kad: 0xAD crypt fields via buddy %1:%2")
                    .arg(m_buddyAddress.toString(), argStr(m_buddyPort)));
}

} // namespace eMule
