#include "pch.h"
/// @file ClientReqSocket.cpp
/// @brief Peer-to-peer TCP socket — replaces MFC CClientReqSocket.

#include "net/ClientReqSocket.h"
#include "client/ClientList.h"
#include "app/AppContext.h"
#include "client/UpDownClient.h"
#include "kademlia/KadLog.h"
#include "net/ListenSocket.h"
#include "prefs/Preferences.h"
#include "stats/Statistics.h"
#include "utils/Log.h"
#include "utils/SafeFile.h"
#include "utils/ArgStr.h"

#include <stdexcept>


namespace eMule {

namespace {

/// Ceiling on the inflated size of an incoming OP_PACKEDPROT packet.
///
/// MFC's client-side call takes the 50 KB default (`srchybrid/Packets.h:64`,
/// `ListenSocket.cpp:1805`); its server path passes 250 KB. We use 250 KB on both, matching
/// ServerSocket.cpp. The cap only bounds the inflate output buffer, so a wider one can accept
/// more packets and never fewer — and a mod that packs a large OP_HASHSETANSWER2 for a
/// multi-GB file would otherwise be dropped with no way to tell why.
constexpr uint32 kMaxDecompressedClientPacket = 250000;

} // anonymous namespace

// ---------------------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------------------

ClientReqSocket::ClientReqSocket(UpDownClient* client, QObject* parent)
    : EMSocket(parent)
    , m_client(client)
{
    m_elapsedTimer.start();
    m_timeoutTimer = static_cast<uint32>(m_elapsedTimer.elapsed());
    m_lastReceivedTimer = m_timeoutTimer;

    connect(this, &QAbstractSocket::connected, this, &ClientReqSocket::onSocketConnected);
    connect(this, &QAbstractSocket::disconnected, this, &ClientReqSocket::onSocketDisconnected);
    connect(this, &QAbstractSocket::errorOccurred, this, &ClientReqSocket::onSocketError);
}

ClientReqSocket::~ClientReqSocket()
{
    setPeerSocketState(PeerSocketState::Other);   // gives its half-open place back
    m_client = nullptr;
}

// ---------------------------------------------------------------------------
// Client association
// ---------------------------------------------------------------------------

void ClientReqSocket::setClient(UpDownClient* client)
{
    m_client = client;
}

// ---------------------------------------------------------------------------
// Connection management
// ---------------------------------------------------------------------------

void ClientReqSocket::disconnect(const QString& reason)
{
    if (m_deleteThis)
        return;

    logDebug([&]() -> QString { return QStringLiteral("Disconnecting %1: %2").arg(peerText(), reason); });

    // Accepted, then gone without a hello: garbage, a failed handshake or a bare
    // connect-and-drop. Counted per address before the socket loses its peer.
    if (m_incoming && !m_helloSeen && !m_portTestSeen && theApp.clientList)
        theApp.clientList->noteHandshakeFailure(Address::fromQHostAddress(peerAddress()));

    emit clientDisconnected(reason);

    setPeerSocketState(PeerSocketState::Other);

    // Remove from ListenSocket tracking immediately
    if (theApp.listenSocket)
        theApp.listenSocket->removeSocket(this);

    m_deleteThis = true;
    // Push any bytes still sitting in Qt's write buffer to the OS before we tear
    // the socket down. close()/deleteLater() would otherwise discard a just-queued
    // packet — this is what made the UDP port test falsely report "closed": the
    // OP_PORTTEST confirmation reply (queued right before disconnect) was dropped,
    // so the port-test server never received it. flush() hands the pending bytes
    // to the kernel, which still delivers them across the graceful close. Mirrors
    // eMule draining the send side before disconnecting (CEMSocket::Safe_Delete).
    flush();
    close();
    deleteLater();
}

void ClientReqSocket::waitForOnConnect()
{
    setPeerSocketState(PeerSocketState::Half);
}

void ClientReqSocket::resetTimeOutTimer()
{
    m_timeoutTimer = static_cast<uint32>(m_elapsedTimer.elapsed());
}

bool ClientReqSocket::checkTimeOut()
{
    uint32 now = static_cast<uint32>(m_elapsedTimer.elapsed());
    uint32 elapsed = now - m_timeoutTimer;
    uint32 timeout = getTimeOut();

    if (m_socketState == PeerSocketState::Half) {
        // Give connecting sockets 4x timeout
        timeout *= 4;
    } else if (m_client) {
        // MFC ListenSocket.cpp:139-147. An else-if chain, so exactly one extension applies.
        //
        // Note isUploadingToPeer(), not isDownloadingFromPeer(): MFC's IsDownloading() is the
        // upload state, and this branch is about *our* send side stalling.
        //
        // The download direction is deliberately absent, because MFC covers it elsewhere:
        // entering DS_DOWNLOADING raises the socket's base timeout to CONNECTION_TIMEOUT * 4
        // (srchybrid/DownloadClient.cpp:653), which this port already does in
        // UpDownClient::setDownloadState(). A branch here as well would stack a second
        // extension on top of that one.
        if (m_client->kadState() == KadState::ConnectedBuddy) {
            // Not MFC: a ping-capable buddy must also be heard from. Kad v0 peers do not
            // answer pings, so they keep the plain idle rule.
            if (m_client->kadVersion() > 0 && msSinceLastReceived() > kBuddySilenceLimitMs) {
                kad::logKad(QStringLiteral("Kad: buddy %1 silent for %2 s, dropping")
                                .arg(m_client->kadBuddyInfo())
                                .arg(msSinceLastReceived() / 1000));
                return true;
            }
            timeout += MIN2MS(15);
        } else if (m_client->isUploadingToPeer()
                   && m_client->getUpStartTimeDelay() < 4 * CONNECTION_TIMEOUT) {
            // TCP flow control might need more time to begin throttling for slow peers.
            timeout += 4 * CONNECTION_TIMEOUT;
        } else if (m_client->chatState() != ChatState::None) {
            // Don't drop somebody in the middle of a conversation.
            timeout += CONNECTION_TIMEOUT;
        }
    }

    return elapsed > timeout;
}

uint32 ClientReqSocket::msSinceLastReceived() const
{
    return static_cast<uint32>(m_elapsedTimer.elapsed()) - m_lastReceivedTimer;
}

void ClientReqSocket::setLastReceivedAgo(uint32 ms)
{
    m_lastReceivedTimer = static_cast<uint32>(m_elapsedTimer.elapsed()) - ms;   // wraps on purpose
}

void ClientReqSocket::safeDelete()
{
    setPeerSocketState(PeerSocketState::Other);
    m_deleteThis = true;
    m_deleteTimer = static_cast<uint32>(m_elapsedTimer.elapsed());
    close();
    deleteLater();
}

bool ClientReqSocket::createSocket()
{
    // Socket is already created by QTcpSocket constructor
    return true;
}

// ---------------------------------------------------------------------------
// Packet sending override
// ---------------------------------------------------------------------------

void ClientReqSocket::sendPacket(std::unique_ptr<Packet> packet, bool controlPacket,
                                 uint32 actualPayloadSize, bool forceImmediateSend)
{
    resetTimeOutTimer();
    EMSocket::sendPacket(std::move(packet), controlPacket, actualPayloadSize, forceImmediateSend);
}

// ---------------------------------------------------------------------------
// Packet processing
// ---------------------------------------------------------------------------

bool ClientReqSocket::packetReceived(Packet* packet)
{
    if (m_deleteThis)
        return false;
    if (thePrefs.disableEd2k()) {
        disconnect(QStringLiteral("eD2K is disabled"));
        return false;
    }

    if (thePrefs.logRawSocketPackets())
        logDebug([&]() -> QString { return QStringLiteral("ClientReqSocket::packetReceived — proto=0x%1 opcode=0x%2 size=%3 peer=%4:%5")
                     .arg(packet->prot, 2, 16, QLatin1Char('0'))
                     .arg(packet->opcode, 2, 16, QLatin1Char('0'))
                     .arg(packet->size)
                     .arg(peerAddress().toString()).arg(peerPort()); });
    resetTimeOutTimer();
    m_lastReceivedTimer = m_timeoutTimer;

    // The size that crossed the wire, read before unPackPacket() rewrites packet->size.
    // MFC keeps the same value as uRawSize (ListenSocket.cpp:1790) for one reason: overhead
    // statistics must meter what arrived, not what zlib produced.
    const uint32 rawSize = packet->size;
    const uint8 opcode = packet->opcode;
    uint8 protocol = packet->prot;

    try {
        if (protocol == OP_PACKEDPROT) {
            // MFC ListenSocket.cpp:1804-1809 — unpack, then fall through to the OP_EMULEPROT
            // case. On failure it logs and breaks out of the switch: the packet is dropped
            // but the connection survives, which is what returning true here means. Returning
            // false would make EMSocket::onReadyRead abandon the rest of the read buffer and
            // discard the leftover partial header with it (EMSocket.cpp:284-285, :299-302),
            // desyncing the stream over a single bad packet.
            if (!packet->unPackPacket(kMaxDecompressedClientPacket)) {
                logDebug([&]() -> QString { return QStringLiteral("ClientReqSocket::packetReceived — failed to "
                                          "decompress packed packet (opcode=0x%1 size=%2 "
                                          "peer=%3:%4)")
                               .arg(opcode, 2, 16, QLatin1Char('0'))
                               .arg(rawSize)
                               .arg(peerAddress().toString()).arg(peerPort()); });
                return true;
            }
            // unPackPacket rewrites prot to OP_EMULEPROT (Packet.cpp:186), so a packed packet
            // always lands in the extended dispatch — even when it carries an eDonkey opcode.
            // Same in MFC, which is why the fallthrough works there.
            protocol = packet->prot;
        }

        // Read only after the unpack: pBuffer and size both move.
        const auto* data = reinterpret_cast<const uint8*>(packet->pBuffer);
        const uint32 size = packet->size;

        // After the unpack, because unPackPacket rewrites prot — MFC gates the
        // unpacked packet too, by falling through into the OP_EMULEPROT case.
        if (!checkHelloFirst(protocol, opcode, rawSize))
            return false;

        if (protocol == OP_EDONKEYPROT) {
            return processPacket(data, size, opcode);
        } else if (protocol == OP_EMULEPROT) {
            return processExtPacket(data, size, opcode, rawSize);
        }
    } catch (const FileException& ex) {
        // MFC ListenSocket.cpp:1859-1865: a packet we cannot parse ends the connection. The
        // stream past it cannot be trusted, and the rest of the read buffer is dropped anyway.
        logDebug([&]() -> QString { return QStringLiteral("ClientReqSocket::packetReceived — malformed packet: %1 "
                                  "(proto=0x%2 opcode=0x%3 wireSize=%4 peer=%5:%6)")
                       .arg(QLatin1String(ex.what()),
                            argFmt(protocol, 2, 16, QLatin1Char('0')),
                            argFmt(opcode, 2, 16, QLatin1Char('0')),
                            argStr(rawSize),
                            argStr(peerAddress().toString()), argStr(peerPort())); });
        disconnect(QStringLiteral("Error while processing packet: %1").arg(QLatin1String(ex.what())));
        return false;
    } catch (const std::exception& ex) {
        logDebug([&]() -> QString { return QStringLiteral("ClientReqSocket::packetReceived — exception: %1 "
                                  "(proto=0x%2 opcode=0x%3 wireSize=%4)")
                       .arg(QLatin1String(ex.what()),
                            argFmt(protocol, 2, 16, QLatin1Char('0')),
                            argFmt(opcode, 2, 16, QLatin1Char('0')),
                            argStr(rawSize)); });
        disconnect(QStringLiteral("Error while processing packet: %1").arg(QLatin1String(ex.what())));
        return false;
    } catch (...) {
        // MFC ListenSocket.cpp:1836 — a non-std throw must not reach the Qt event loop.
        logDebug([&]() -> QString { return QStringLiteral("ClientReqSocket::packetReceived — unhandled exception "
                                  "(proto=0x%1 opcode=0x%2 wireSize=%3)")
                       .arg(protocol, 2, 16, QLatin1Char('0'))
                       .arg(opcode, 2, 16, QLatin1Char('0'))
                       .arg(rawSize); });
        disconnect(QStringLiteral("Unhandled exception"));
        return false;
    }

    // MFC ListenSocket.cpp:1822-1829 — a protocol byte we do not know means the stream
    // is not what it claims to be; charge it, fail the download and drop the peer.
    if (auto* stats = theApp.statistics)
        stats->addDownDataOverheadOther(rawSize);
    logDebug([&]() -> QString { return QStringLiteral("ClientReqSocket: Unknown protocol 0x%1 from %2:%3")
                   .arg(protocol, 2, 16, QLatin1Char('0'))
                   .arg(peerAddress().toString()).arg(peerPort()); });
    if (m_client)
        m_client->setDownloadState(DownloadState::Error);
    disconnect(QStringLiteral("Unknown protocol"));
    return false;
}

// ---------------------------------------------------------------------------
// checkHelloFirst — MFC's two pre-handshake gates (ListenSocket.cpp:1793-1819)
//
// MFC keys them on the client object, which it only creates inside the OP_HELLO
// case, so "no client" means "has not said hello". Here a blank client is attached
// when the connection is accepted, so the socket carries the state instead.
// ---------------------------------------------------------------------------

bool ClientReqSocket::checkHelloFirst(uint8 protocol, uint8 opcode, uint32 rawSize)
{
    if (protocol == OP_EDONKEYPROT) {
        if (opcode == OP_HELLO) {
            // First hello on an inbound IPv6 socket: a peer got through to us, so our
            // IPv6 is reachable (AppContext filters out our own /64). NAT-T links are
            // punched, not accepted — they prove nothing.
            if (m_incoming && !m_helloSeen && !hasTransport()) {
                const Address peer = Address::fromQHostAddress(peerAddress());
                theApp.noteInboundIPv6Peer(peer);
                theApp.noteInboundIPv4Peer(peer);   // #156: LowID, but a peer got in
            }
            m_helloSeen = true;
            return true;
        }

        if (!m_incoming || m_helloSeen) {
            // MFC ListenSocket.cpp:1796-1797: the umbrella nudge every non-hello
            // eD2K opcode gets. It is the reason MFC's individual call sites are
            // redundant; ours only had the individual ones.
            if (m_client && opcode != OP_HELLOANSWER)
                (void)m_client->checkHandshakeFinished();
            return true;
        }
    } else if (protocol == OP_EMULEPROT) {
        // The port test is the one exchange that legitimately reaches a socket which
        // never said hello (MFC ListenSocket.cpp:1810-1817).
        if (opcode == OP_PORTTEST)
            m_portTestSeen = true;
        if (opcode == OP_PORTTEST || !m_incoming || m_helloSeen)
            return true;
    } else {
        return true;   // unknown protocol: the caller disconnects
    }

    if (auto* stats = theApp.statistics)
        stats->addDownDataOverheadOther(rawSize);
    logDebug([&]() -> QString { return QStringLiteral("ClientReqSocket: peer %1:%2 sent proto=0x%3 opcode=0x%4 "
                              "before saying hello")
                   .arg(peerAddress().toString()).arg(peerPort())
                   .arg(protocol, 2, 16, QLatin1Char('0'))
                   .arg(opcode, 2, 16, QLatin1Char('0')); });
    // disconnect() sets m_deleteThis before it flushes, which is what keeps a nested
    // send out of packetReceived() — nothing may be sent after this point.
    disconnect(QStringLiteral("Asks for something without saying hello"));
    return false;
}

bool ClientReqSocket::processPacket(const uint8* packet, uint32 size, uint8 opcode)
{
    auto* stats = theApp.statistics;

    switch (opcode) {
    case OP_HELLO:
    case OP_HELLOANSWER:
        if (stats) stats->addDownDataOverheadOther(size);
        emit helloReceived(packet, size, opcode);
        break;

    case OP_REQUESTFILENAME:
    case OP_SETREQFILEID:
    case OP_FILEREQANSNOFIL:
    case OP_REQFILENAMEANSWER:
    case OP_FILESTATUS:
    case OP_HASHSETREQUEST:
    case OP_HASHSETANSWER:
        if (stats) stats->addDownDataOverheadFileRequest(size);
        emit fileRequestReceived(packet, size, opcode);
        break;

    case OP_STARTUPLOADREQ:
        if (stats) stats->addDownDataOverheadFileRequest(size);
        emit uploadRequestReceived(packet, size);
        break;

    // File data — only count the 24-byte header (16 hash + 4 start + 4 end)
    case OP_SENDINGPART:
        if (stats) stats->addDownDataOverheadFileRequest(24);
        emit packetForClient(packet, size, opcode, OP_EDONKEYPROT);
        break;

    // File transfer control
    case OP_ACCEPTUPLOADREQ:
    case OP_CANCELTRANSFER:
    case OP_OUTOFPARTREQS:
    case OP_REQUESTPARTS:
    case OP_QUEUERANK:
    case OP_CHANGE_SLOT:
        if (stats) stats->addDownDataOverheadFileRequest(size);
        emit packetForClient(packet, size, opcode, OP_EDONKEYPROT);
        break;

    // Other protocol control
    case OP_CHANGE_CLIENT_ID:
    // OP_CHANGE_CLIENT_IP is the IPv6 counterpart and travels on this protocol byte too —
    // the compatibility target sends it with Packet(opcode, size), which defaults to
    // OP_EDONKEYPROT. It is also still accepted under OP_EMULEPROT in processExtPacket.
    case OP_CHANGE_CLIENT_IP:
    case OP_ASKSHAREDFILES:
    case OP_ASKSHAREDFILESANSWER:
    case OP_ASKSHAREDDIRS:
    case OP_ASKSHAREDFILESDIR:
    case OP_ASKSHAREDDIRSANS:
    case OP_ASKSHAREDFILESDIRANS:
    case OP_ASKSHAREDDENIEDANS:
    case OP_MESSAGE:
    case OP_END_OF_DOWNLOAD:
        if (stats) stats->addDownDataOverheadOther(size);
        emit packetForClient(packet, size, opcode, OP_EDONKEYPROT);
        break;

    default:
        logDebug([&]() -> QString { return QStringLiteral("ClientReqSocket: Unknown ED2K opcode 0x%1, size %2")
                     .arg(opcode, 2, 16, QLatin1Char('0'))
                     .arg(size); });
        break;
    }

    return true;
}

bool ClientReqSocket::processExtPacket(const uint8* packet, uint32 size, uint8 opcode,
                                       uint32 rawSize)
{
    auto* stats = theApp.statistics;

    // Overhead is metered against rawSize, not size: for an OP_PACKEDPROT packet only the
    // compressed bytes crossed the wire, and charging the inflated size would overstate the
    // download overhead by whatever zlib saved us. MFC does the same (ListenSocket.cpp:1820
    // hands ProcessExtPacket both, and the stats calls take uRawSize). The three block-data
    // cases below stay on their fixed header sizes — the rest of those packets is payload,
    // not overhead.
    switch (opcode) {
    // File data — header-only overhead
    case OP_COMPRESSEDPART:
        if (stats) stats->addDownDataOverheadFileRequest(24);
        emit extPacketReceived(packet, size, opcode);
        break;
    case OP_COMPRESSEDPART_I64:
        if (stats) stats->addDownDataOverheadFileRequest(28);
        emit extPacketReceived(packet, size, opcode);
        break;
    case OP_SENDINGPART_I64:
        if (stats) stats->addDownDataOverheadFileRequest(32);
        emit extPacketReceived(packet, size, opcode);
        break;

    // Source exchange
    case OP_REQUESTSOURCES:
    case OP_ANSWERSOURCES:
    case OP_REQUESTSOURCES2:
    case OP_ANSWERSOURCES2:
        if (stats) stats->addDownDataOverheadSourceExchange(rawSize);
        emit extPacketReceived(packet, size, opcode);
        break;

    // File request control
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
        if (stats) stats->addDownDataOverheadFileRequest(rawSize);
        emit extPacketReceived(packet, size, opcode);
        break;

    // Other protocol control
    case OP_EMULEINFO:
    case OP_EMULEINFOANSWER:
    case OP_PUBLICKEY:
    case OP_SIGNATURE:
    case OP_SECIDENTSTATE:
    case OP_REQUESTPREVIEW:
    case OP_PREVIEWANSWER:
    case OP_PUBLICIP_REQ:
    case OP_PUBLICIP_ANSWER:
    case OP_CHANGE_CLIENT_IP:
    case OP_CALLBACK:
    case OP_BUDDYPING:
    case OP_BUDDYPONG:
    case OP_BUDDYCLAIM:   // not MFC: ExtSX buddy claim, see docs/protocol/extxs-buddy-route.md
    case OP_CHATCAPTCHAREQ:
    case OP_CHATCAPTCHARES:
    case OP_FWCHECKUDPREQ:
    case OP_KAD_FWTCPCHECK_ACK:
    case OP_HTTPCACHE:
        if (stats) stats->addDownDataOverheadOther(rawSize);
        emit extPacketReceived(packet, size, opcode);
        break;

    case OP_REASKCALLBACKTCP:   // MFC ListenSocket.cpp:1435
        if (stats) stats->addDownDataOverheadFileRequest(rawSize);
        emit extPacketReceived(packet, size, opcode);
        break;

    case OP_PORTTEST:
        // Port test probe from porttest.emule-project.net — mark this socket
        // so the UDP handler can later find it for the final reply.
        m_portTestCon = true;
        {
            auto reply = std::make_unique<Packet>(OP_PORTTEST, 1);
            reply->pBuffer[0] = 0x12;
            sendPacket(std::move(reply), true, 0, true);
        }
        break;

    default:
        logDebug([&]() -> QString { return QStringLiteral("ClientReqSocket: Unknown eMule opcode 0x%1, size %2")
                     .arg(opcode, 2, 16, QLatin1Char('0'))
                     .arg(size); });
        break;
    }

    return true;
}

// ---------------------------------------------------------------------------
// Socket state
// ---------------------------------------------------------------------------

void ClientReqSocket::setPeerSocketState(PeerSocketState val)
{
    if (val == m_socketState)
        return;
    // Counted on the listener that saw the socket enter the state, so the pair of
    // calls always balances.
    if (m_socketState == PeerSocketState::Other)
        m_countedBy = theApp.listenSocket;
    if (m_countedBy)
        m_countedBy->noteSocketState(m_socketState, val);
    m_socketState = val;
}

// ---------------------------------------------------------------------------
// Error handling
// ---------------------------------------------------------------------------

void ClientReqSocket::onError(int errorCode)
{
    // The int is a Qt socket error or one of ours (EncryptedStreamSocket.h): words, not a number
    QString reason;
    if (std::exchange(m_socketErrorInFlight, std::nullopt))
        reason = errorString();
    else if (errorCode == kErrWrongHeader)
        reason = QStringLiteral("bad packet header");
    else if (errorCode == kErrTooBig)
        reason = QStringLiteral("packet too big");
    else if (errorCode == kErrSendQueueOverflow)
        reason = QStringLiteral("send queue overflow");
    else
        reason = QStringLiteral("protocol error %1").arg(errorCode);
    disconnect(reason);
}

// ---------------------------------------------------------------------------
// Socket event handlers
// ---------------------------------------------------------------------------

void ClientReqSocket::onSocketConnected()
{
    logDebug([&]() -> QString { return QStringLiteral("ClientReqSocket::onSocketConnected — peer=%1:%2 fd=%3")
                 .arg(peerAddress().toString()).arg(peerPort()).arg(socketDescriptor()); });

    // The TCP connect is done, whatever the handshake still does: no longer half-open
    setPeerSocketState(PeerSocketState::Complete);

    // If the encryption handshake is in progress, defer the connection
    // notification until onEncryptionHandshakeComplete().  Emitting now would
    // cause the upper layer to send OP_HELLO before the RC4 layer is ready.
    if (isNegotiating()) {
        logDebug(QStringLiteral("ClientReqSocket::onSocketConnected — deferring, crypto handshake in progress"));
        return;
    }
    emitSocketConnected();
}

void ClientReqSocket::onEncryptionHandshakeComplete()
{
    logDebug([&]() -> QString { return QStringLiteral("ClientReqSocket::onEncryptionHandshakeComplete — peer=%1:%2")
                 .arg(peerAddress().toString()).arg(peerPort()); });
    emitSocketConnected();
}

void ClientReqSocket::emitSocketConnected()
{
    setPeerSocketState(PeerSocketState::Complete);
    resetTimeOutTimer();
    m_lastReceivedTimer = m_timeoutTimer;   // a fresh link starts with a clean liveness record
    emit socketConnected();
}

void ClientReqSocket::onSocketDisconnected()
{
    if (!m_deleteThis)
        disconnect(QStringLiteral("Remote disconnected"));
}

void ClientReqSocket::onSocketError(QAbstractSocket::SocketError error)
{
    // Usually onError() got there first (m_deleteThis); else the same words
    if (m_deleteThis)
        return;
    disconnect(QStringLiteral("%1 (socket error %2)").arg(errorString()).arg(static_cast<int>(error)));
}

// ---------------------------------------------------------------------------
// Debug info
// ---------------------------------------------------------------------------

QString ClientReqSocket::debugClientInfo() const
{
    QString info = peerText();

    if (m_client)
        info += QStringLiteral(" [client attached]");
    else
        info += QStringLiteral(" [no client]");

    return info;
}

} // namespace eMule
