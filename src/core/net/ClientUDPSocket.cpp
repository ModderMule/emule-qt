#include "pch.h"
/// @file ClientUDPSocket.cpp
/// @brief Client-to-client UDP socket — replaces MFC CClientUDPSocket.

#include "net/ClientUDPSocket.h"
#include "net/BindAddress.h"
#include "net/ListenConflict.h"
#include "net/EncryptedDatagramSocket.h"
#include "net/IPv6SourcePin.h"
#include "net/natt/NatRendezvous.h"
#include "app/AppContext.h"
#include "client/ClientList.h"
#include "ipfilter/IPFilter.h"
#include "net/PortTestGate.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadPrefs.h"
#include "kademlia/KadRoutingZone.h"
#include "prefs/Preferences.h"
#include "stats/Statistics.h"
#include "transfer/UploadBandwidthThrottler.h"
#include "utils/Log.h"

#include <QHostAddress>
#include <QNetworkDatagram>
#include <QVarLengthArray>


#include <zlib.h>


namespace eMule {

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

static constexpr int kMaxClientUDPPacketSize = 6000;

// The OS default drops datagrams when several arrive in one burst (Kad answers).
static constexpr int kReceiveBufferSize = 512 * 1024;
static constexpr int kMinReceiveBufferSize = 64 * 1024;

// ---------------------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------------------

ClientUDPSocket::ClientUDPSocket(QObject* parent)
    : QObject(parent)
    , m_socket(QStringLiteral("client UDP"))
{
    m_elapsedTimer.start();
    QObject::connect(&m_socket, &UdpSocketSet::readyRead, this, &ClientUDPSocket::onReadyRead);
}

ClientUDPSocket::~ClientUDPSocket()
{
    if (auto* throttler = theApp.uploadBandwidthThrottler)
        throttler->removeFromAllQueues(static_cast<ThrottledControlSocket*>(this));
    m_socket.close();
}

// ---------------------------------------------------------------------------
// Create and bind
// ---------------------------------------------------------------------------

bool ClientUDPSocket::create()
{
    if (!m_socket.bind(0)) {
        logError(QStringLiteral("ClientUDPSocket: Failed to bind: %1").arg(m_socket.errorString()));
        return false;
    }
    m_port = m_socket.localPort();
    growReceiveBuffer();
    return true;
}

bool ClientUDPSocket::rebind(uint16 port)
{
    m_socket.close();
    if (BindAddress::listenAddresses() == QList{QHostAddress(QHostAddress::Any)}   // dual-stack
        && ipv4WildcardHeld(port, QAbstractSocket::UdpSocket)) {
        logError(QStringLiteral("ClientUDPSocket: port %1 is already used by another program (IPv4)")
                     .arg(port));
        return false;
    }
    if (!m_socket.bind(port)) {
        logError(QStringLiteral("ClientUDPSocket: Failed to rebind to port %1: %2")
                     .arg(port).arg(m_socket.errorString()));
        return false;
    }
    m_port = m_socket.localPort();
    growReceiveBuffer();
    return true;
}

bool ClientUDPSocket::syncAddresses(const QList<QHostAddress>& addresses)
{
    const bool changed = m_socket.sync(addresses);
    if (changed && m_socket.isBound())
        m_port = m_socket.localPort();
    return changed;
}

int ClientUDPSocket::receiveBufferSize()
{
    return m_socket.socketOption(QAbstractSocket::ReceiveBufferSizeSocketOption).toInt();
}

// ---------------------------------------------------------------------------
// Send packet
// ---------------------------------------------------------------------------

bool ClientUDPSocket::sendPacket(std::unique_ptr<Packet> packet, uint32 ip, uint16 port,
                                 bool encrypt, const uint8* targetHash, bool isKad,
                                 uint32 receiverVerifyKey)
{
    return sendPacket(std::move(packet), Endpoint::fromHostOrder(ip, port),
                      encrypt, targetHash, isKad, receiverVerifyKey);
}

bool ClientUDPSocket::sendPacket(std::unique_ptr<Packet> packet, const Endpoint& dest,
                                 bool encrypt, const uint8* targetHash, bool isKad,
                                 uint32 receiverVerifyKey)
{
    if (!packet || !hasRoute(dest, packet->prot, packet->opcode))
        return false;

    // MFC books per call site; the reask family is file-request overhead, also the
    // callback relayed through a Kad buddy (DownloadClient.cpp:1374, :1396).
    if (auto* stats = theApp.statistics) {
        if (packet->prot == OP_EMULEPROT && isReaskOpcode(packet->opcode))
            stats->addUpDataOverheadFileRequest(packet->size);
        else if (isKad)
            stats->addUpDataOverheadKad(packet->size);
        else
            stats->addUpDataOverheadOther(packet->size);
    }

    UDPPack pack;
    pack.packet = std::move(packet);
    pack.destination = dest;
    pack.encrypt = encrypt;
    pack.kad = isKad;
    pack.receiverVerifyKey = receiverVerifyKey;
    if (targetHash)
        std::memcpy(pack.targetHash.data(), targetHash, 16);
    return enqueue(std::move(pack));
}

bool ClientUDPSocket::sendServerPacket(std::unique_ptr<Packet> packet, const Endpoint& dest,
                                       uint32 serverKey)
{
    if (!packet || !hasRoute(dest, packet->prot, packet->opcode))
        return false;
    if (auto* stats = theApp.statistics)
        stats->addUpDataOverheadServer(packet->size);
    UDPPack pack;
    pack.packet = std::move(packet);
    pack.destination = dest;
    pack.serverKey = serverKey;
    return enqueue(std::move(pack));
}

bool ClientUDPSocket::sendRawDatagram(const QByteArray& data, const Endpoint& dest)
{
    if (data.isEmpty() || !hasRoute(dest, 0, 0))
        return false;
    if (auto* stats = theApp.statistics)
        stats->addUpDataOverheadServer(static_cast<uint32>(data.size()));
    auto packet = std::make_unique<Packet>(uint8{0}, static_cast<uint32>(data.size()), OP_EDONKEYPROT);
    std::memcpy(packet->pBuffer, data.constData(), static_cast<size_t>(data.size()));
    UDPPack pack;
    pack.packet = std::move(packet);
    pack.destination = dest;
    pack.raw = true;
    return enqueue(std::move(pack));
}

bool ClientUDPSocket::enqueue(UDPPack pack)
{
    // Purge expired packets from queue
    purgeExpiredPackets();
    pack.queueTime = static_cast<uint32>(m_elapsedTimer.elapsed());

    {
        std::lock_guard lock(m_sendLock);
        // A flood of requests we must answer cannot be allowed to queue without bound.
        if (m_controlQueue.size() >= kMaxQueuedPackets) {
            ++m_droppedQueueFull;
            return false;
        }
        m_controlQueue.push_back(std::move(pack));
    }

    if (auto* throttler = theApp.uploadBandwidthThrottler)
        throttler->queueForSendingControlPacket(this);

    return true;
}

// ---------------------------------------------------------------------------
// ThrottledControlSocket: bandwidth-limited send
// ---------------------------------------------------------------------------

bool ClientUDPSocket::hasControlQueue() const
{
    std::lock_guard lock(m_sendLock);
    return !m_controlQueue.empty();
}

SocketSentBytes ClientUDPSocket::sendControlData(uint32 maxNumberOfBytesToSend, uint32 /*minFragSize*/)
{
    // Called from the UploadBandwidthThrottler thread.
    // We must NOT call m_socket.writeDatagram() here — the QUdpSockets belong to
    // the main thread and Qt's QSocketNotifier is not thread-safe.
    // Instead, prepare datagrams and queue them for flushSendQueue() which
    // runs on the socket's owning thread.
    std::lock_guard lock(m_sendLock);

    SocketSentBytes result;
    result.success = true;

    while (!m_controlQueue.empty() && result.sentBytesControlPackets < maxNumberOfBytesToSend) {
        auto& pack = m_controlQueue.front();
        Packet* pkt = pack.packet.get();

        if (!pkt) {
            m_controlQueue.pop_front();
            continue;
        }

        if (pack.raw) {
            PreparedDatagram dg;
            dg.data = QByteArray(pkt->pBuffer, static_cast<qsizetype>(pkt->size));
            dg.destination = pack.destination;
            result.sentBytesControlPackets += pkt->size;
            m_sendReadyQueue.push_back(std::move(dg));
            m_controlQueue.pop_front();
            continue;
        }

        // Build raw UDP packet: 2-byte header + payload
        uint32 rawSize = 2 + pkt->size;
        static constexpr uint32 kMaxEncryptOverhead = 32;
        std::vector<uint8> buf(rawSize + kMaxEncryptOverhead, 0);

        uint32 offset = kMaxEncryptOverhead;
        buf[offset] = pkt->prot;
        buf[offset + 1] = pkt->opcode;
        if (pkt->pBuffer && pkt->size > 0)
            std::memcpy(buf.data() + offset + 2, pkt->pBuffer, pkt->size);

        if (pack.serverKey != 0) {
            const auto cryptOverhead = static_cast<uint32>(
                EncryptedDatagramSocket::encryptOverheadSize(false));
            const uint32 encryptedLen = EncryptedDatagramSocket::encryptSendServer(
                buf.data() + offset - cryptOverhead, rawSize, pack.serverKey);
            offset -= encryptedLen - rawSize;
            rawSize = encryptedLen;
        }
        // Encrypt if requested. The ED2K key mixes in OUR public IP, in the same
        // family as the destination (v6 key for a v6 peer, v4 key otherwise).
        else if (pack.encrypt) {
            const Address publicIP = pack.kad ? Address{} : keyIPFor(pack.destination);
            uint32 cryptOverhead = static_cast<uint32>(
                EncryptedDatagramSocket::encryptOverheadSize(pack.kad));

            // Sender verify key: derived from our secret plus the *destination*
            // address, so a peer that receives it can only have received it at that
            // address. It echoes the value back as the receiver key on its next
            // packet, which is what marks a Kad contact IP-verified.
            // MFC ClientUDPSocket.cpp:449 computes this for every Kad packet; we used
            // to send a literal 0, so no contact learned at runtime ever became
            // verified — and RoutingBin::getClosestTo only ever hands out verified
            // contacts, so routing answers could never carry anything beyond the
            // bootstrap set. Non-Kad packets carry no key, exactly as in MFC.
            const uint32 senderVerifyKey =
                (pack.kad && pack.destination.address().isIPv4())
                    ? kad::KadPrefs::getUDPVerifyKey(pack.destination.address().toUint32())
                    : 0u;

            uint32 encryptedLen = EncryptedDatagramSocket::encryptSendClient(
                buf.data() + offset - cryptOverhead, rawSize,
                pack.targetHash.data(), pack.kad,
                pack.receiverVerifyKey, senderVerifyKey, publicIP);

            uint32 actualStart = offset - (encryptedLen - rawSize);
            rawSize = encryptedLen;
            offset = actualStart;
        }

        PreparedDatagram dg;
        dg.data = QByteArray(reinterpret_cast<const char*>(buf.data() + offset),
                             static_cast<qsizetype>(rawSize));
        dg.destination = pack.destination;

        result.sentBytesControlPackets += rawSize;
        m_sendReadyQueue.push_back(std::move(dg));
        m_controlQueue.pop_front();
    }

    // Signal the main thread to flush the prepared datagrams.
    if (!m_sendReadyQueue.empty())
        QMetaObject::invokeMethod(this, &ClientUDPSocket::flushSendQueue, Qt::QueuedConnection);

    return result;
}

// ---------------------------------------------------------------------------
// flushSendQueue — runs on the socket's owning thread
// ---------------------------------------------------------------------------

void ClientUDPSocket::flushSendQueue()
{
    std::deque<PreparedDatagram> toSend;
    {
        std::lock_guard lock(m_sendLock);
        toSend.swap(m_sendReadyQueue);
    }

    for (auto& dg : toSend)
        writeDatagramNow(dg.data, dg.destination);
}

bool ClientUDPSocket::sendNattFrameNow(uint8 type, const uint8* payload, size_t len, const Endpoint& to,
                                       const uint8* cryptHash)
{
    if (!hasRoute(to, OP_UDPRESERVEDPROT2, type))
        return false;
    // header room: 8 bytes of obfuscation plus up to 15 of padding
    constexpr size_t kRoom = 8 + 15;
    QVarLengthArray<uint8, 2048> buf(static_cast<qsizetype>(kRoom + 2 + len));
    buf[kRoom] = OP_UDPRESERVEDPROT2;
    buf[kRoom + 1] = type;
    if (len > 0)
        std::memcpy(buf.data() + kRoom + 2, payload, len);

    const char* start = reinterpret_cast<const char*>(buf.data() + kRoom);
    auto size = static_cast<uint32>(2 + len);
    if (cryptHash) {
        const Address publicIP = keyIPFor(to);
        // random padding spreads the sizes; every receiver skips padLen & 0x0F bytes
        const auto pad = static_cast<uint8>(getRandomUInt16() & 0x0F);
        uint8* head = buf.data() + kRoom - 8 - pad;
        size = EncryptedDatagramSocket::encryptSendClient(head, size, cryptHash, false, 0, 0, publicIP, pad);
        start = reinterpret_cast<const char*>(head);
    }
    // QUIC datagrams carry file data the sockets above already count
    if (type != OP_NATT_FRAME_QUIC && theApp.statistics)
        theApp.statistics->addUpDataOverheadOther(size);
    return writeDatagramNow(QByteArray::fromRawData(start, static_cast<qsizetype>(size)), to);   // sent before it returns
}

// ---------------------------------------------------------------------------
// Receive datagrams
// ---------------------------------------------------------------------------

void ClientUDPSocket::onReadyRead()
{
    while (m_socket.hasPendingDatagrams()) {
        const QNetworkDatagram datagram = m_socket.receiveDatagram(kMaxClientUDPPacketSize);
        if (!datagram.isValid())
            continue;

        // MFC ClientUDPSocket.cpp:87-155 guards the whole dispatch. The handlers parse with
        // SafeMemFile, which throws on a short datagram, and every slot runs inline from
        // here — so one malformed packet from any sender used to terminate the daemon.
        // Debug level, as MFC logs it only when verbose: senders choose how often this fires.
        try {
            processDatagram(datagram);
        } catch (const std::exception& ex) {
            logDebug([&]() -> QString { return QStringLiteral("ClientUDPSocket: error processing datagram from %1:%2: %3")
                         .arg(datagram.senderAddress().toString()).arg(datagram.senderPort())
                         .arg(QLatin1String(ex.what())); });
        } catch (...) {
            logDebug([&]() -> QString { return QStringLiteral("ClientUDPSocket: unhandled exception processing datagram from %1:%2")
                         .arg(datagram.senderAddress().toString()).arg(datagram.senderPort()); });
        }
    }
}

void ClientUDPSocket::processDatagram(const QNetworkDatagram& datagram)
{
    QByteArray data = datagram.data();
    if (data.size() < 2)
        return;
    // Source port 0 = scanner or forged packet; every answer would go to port 0 (#164)
    if (datagram.senderPort() <= 0)
        return;

    // ed3k on the same port (§14.1): plain eD2K first bytes are never an ed3k salt; the rest
    // goes to ed3k's keyed check before the eD2K trial decryption
    if (m_foreign) {
        switch (static_cast<uint8>(data[0])) {
        case OP_EDONKEYPROT: case OP_KADEMLIAHEADER: case OP_KADEMLIAPACKEDPROT: case OP_EMULEPROT:
        case OP_PACKEDPROT: case OP_UDPRESERVEDPROT1: case OP_UDPRESERVEDPROT2:
            break;
        default:
            if (m_foreign(datagram))
                return;
        }
    }
    if (thePrefs.disableEd2k())
        return;   // eD2K hard off: ed3k above still gets its datagrams

    const Address senderAddress = Address::fromQHostAddress(datagram.senderAddress());
    const uint16 senderPort = static_cast<uint16>(datagram.senderPort());
    const Endpoint senderEP(senderAddress, senderPort);
    // Kad is IPv4-only: its handlers take a host-order uint32, which is 0 for a native
    // IPv6 sender. Such a datagram never reaches Kad.
    const bool kadCapableSender = senderAddress.isIPv4();
    const uint32 senderIPv4Host = kadCapableSender ? senderAddress.toUint32() : 0;

    // Address-typed: the filter now holds a per-family range table, so an IPv6 sender
    // is checked against the IPv6 ranges instead of passing unfiltered.
    if (auto* filter = theApp.ipFilter) {
        // a running port test lets its server through (#266)
        if (!PortTestGate::isExempt(senderAddress) && filter->isFiltered(senderAddress, thePrefs.ipFilterLevel())) {
            PortTestGate::noteFiltered(senderAddress, filter->lastHitDescription(), false);
            filter->logLastHit(u"client UDP packet");
            if (auto* stats = theApp.statistics)
                stats->addFilteredClient();
            return;
        }
    }
    if (auto* cl = theApp.clientList) {
        if (cl->isBannedClient(senderAddress))
            return;
    }

    auto* buf = reinterpret_cast<uint8*>(data.data());
    qsizetype bufLen = data.size();

    uint8 protoByte = buf[0];

    // NAT rendezvous: a server's 0xA7 notice or a PR_NAT frame arrives on this socket,
    // because that is where our NAT mapping points. Anything else goes on unchanged.
    // Not gated on the marker byte: an obfuscated 0xA7 only avoids 0xE3 in its first
    // byte, so about one in 85 starts with 0xC5/0xE4/0xE5. The server paths accept only
    // datagrams from the current server, or from a server a foreign callback asked.
    if (theApp.natRendezvous && theApp.natRendezvous->handleServerDatagram(senderEP, buf, bufLen))
        return;

    // logDebug(QStringLiteral("UDP recv %1 bytes from %2:%3 proto=0x%4")
    //     .arg(data.size()).arg(senderAddr.toString()).arg(senderPort)
    //     .arg(protoByte, 2, 16, QLatin1Char('0')));

    if (protoByte == OP_EMULEPROT) {
        // Unencrypted eMule client UDP packet
        uint8 opcode = buf[1];
        processPacket(buf + 2, static_cast<uint32>(bufLen - 2), opcode, senderEP);
    } else if ((protoByte == OP_KADEMLIAHEADER || protoByte == OP_KADEMLIAPACKEDPROT)
               && !kadCapableSender) {
        return;
    } else if (protoByte == OP_KADEMLIAHEADER) {
        // Uncompressed Kademlia packet — forward directly
        if (auto* stats = theApp.statistics)
            stats->addDownDataOverheadKad(static_cast<uint32>(bufLen));
        uint8 opcode = buf[1];
        emit kadPacketReceived(opcode, buf + 2,
                               static_cast<uint32>(bufLen - 2), senderEP,
                               false, 0, false);
    } else if (protoByte == OP_KADEMLIAPACKEDPROT) {
        // Compressed Kademlia packet — decompress before forwarding
        if (auto* stats = theApp.statistics)
            stats->addDownDataOverheadKad(static_cast<uint32>(bufLen));
        uint8 opcode = buf[1];
        QByteArray decompressed = decompressKadPayload(buf + 2, static_cast<int>(bufLen - 2));
        if (!decompressed.isEmpty()) {
            emit kadPacketReceived(opcode,
                                   reinterpret_cast<const uint8*>(decompressed.constData()),
                                   static_cast<uint32>(decompressed.size()),
                                   senderEP, false, 0, false);
        }
    } else if (protoByte == OP_UDPRESERVEDPROT1 || protoByte == OP_UDPRESERVEDPROT2) {
        // Reserved UDP protocol headers (0xA3 / 0xB2). Obfuscation-transparent
        // (see isProtocolHeader in EncryptedDatagramSocket.cpp), so they always
        // arrive in the clear. No payload semantics are defined yet — dispatch to
        // a named stub instead of dropping them silently.
        processReservedProtPacket(protoByte, buf + 2, static_cast<uint32>(bufLen - 2),
                                  buf[1], senderEP, false);
    } else {
        // May be encrypted — use our userHash and kadID for decryption
        auto userHash = thePrefs.userHash();
        const uint8* kadIDPtr = nullptr;
        uint32 kadRecvKey = 0;
        if (auto* kadPrefs = eMule::kad::Kademlia::getInstancePrefs(); kadPrefs && kadCapableSender) {
            // Use getData() (raw m_data bytes), NOT toByteArray() which
            // byte-swaps.  The wire format uses the raw uint32 representation,
            // so encryption keys must match that byte order.
            kadIDPtr = eMule::kad::RoutingZone::localKadId().getData();
            kadRecvKey = kadPrefs->getUDPVerifyKey(senderIPv4Host);
        }
        DecryptResult dr = EncryptedDatagramSocket::decryptReceivedClient(
            buf, static_cast<int>(bufLen), senderAddress, userHash.data(), kadIDPtr, kadRecvKey);
        // A punched peer keying with another IP of ours: it may answer with OP_NATT_ADDR_ECHO
        if (dr.undecodable && theApp.natRendezvous)
            theApp.natRendezvous->handleUndecodable(senderEP);

        if (dr.length > 1 && dr.data != nullptr) {
            uint8 innerProto = dr.data[0];
            uint8 opcode = dr.data[1];

            if (innerProto == OP_EMULEPROT) {
                processPacket(dr.data + 2, static_cast<uint32>(dr.length - 2),
                              opcode, senderEP);
            } else if (innerProto == OP_UDPRESERVEDPROT1 || innerProto == OP_UDPRESERVEDPROT2) {
                processReservedProtPacket(innerProto, dr.data + 2, static_cast<uint32>(dr.length - 2),
                                          opcode, senderEP, true);
            } else if ((innerProto == OP_KADEMLIAHEADER || innerProto == OP_KADEMLIAPACKEDPROT)
                       && !kadCapableSender) {
                return;
            } else if (innerProto == OP_KADEMLIAHEADER) {
                if (auto* stats = theApp.statistics)
                    stats->addDownDataOverheadKad(static_cast<uint32>(dr.length)); // decrypted, as MFC
                // The two keys are not interchangeable. The *receiver* key is the
                // one we minted for this peer's IP and handed to it earlier; seeing
                // it echoed back proves the peer really lives at that address. The
                // *sender* key is the peer's own key for us, which we keep and echo
                // back on our next packet. MFC ClientUDPSocket.cpp:121,137.
                const bool validKey = (dr.receiverVerifyKey != 0) &&
                    (dr.receiverVerifyKey == kad::KadPrefs::getUDPVerifyKey(senderIPv4Host));
                emit kadPacketReceived(opcode, dr.data + 2,
                                       static_cast<uint32>(dr.length - 2),
                                       senderEP,
                                       validKey, dr.senderVerifyKey,
                                       dr.receiverVerifyKey != 0);
            } else if (innerProto == OP_KADEMLIAPACKEDPROT) {
                if (auto* stats = theApp.statistics)
                    stats->addDownDataOverheadKad(static_cast<uint32>(dr.length)); // decrypted, as MFC
                const bool validKey = (dr.receiverVerifyKey != 0) &&
                    (dr.receiverVerifyKey == kad::KadPrefs::getUDPVerifyKey(senderIPv4Host));
                QByteArray decompressed = decompressKadPayload(dr.data + 2, dr.length - 2);
                if (!decompressed.isEmpty()) {
                    emit kadPacketReceived(opcode,
                                           reinterpret_cast<const uint8*>(decompressed.constData()),
                                           static_cast<uint32>(decompressed.size()),
                                           senderEP,
                                           validKey, dr.senderVerifyKey,
                                           dr.receiverVerifyKey != 0);
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Packet processing
// ---------------------------------------------------------------------------

bool ClientUDPSocket::processPacket(const uint8* packet, uint32 size, uint8 opcode,
                                    const Endpoint& senderEP)
{
    // MFC ClientUDPSocket.cpp:205-400 — the relayed callback request counts as Other
    if (auto* stats = theApp.statistics) {
        if (isReaskOpcode(opcode) && opcode != OP_REASKCALLBACKUDP)
            stats->addDownDataOverheadFileRequest(size);
        else
            stats->addDownDataOverheadOther(size);
    }

    switch (opcode) {
    case OP_REASKCALLBACKUDP:
        emit reaskCallbackReceived(senderEP, packet, size);
        break;

    case OP_REASKFILEPING:
        emit reaskFilePingReceived(senderEP, packet, size);
        break;

    case OP_REASKACK:
        emit reaskAckReceived(senderEP, packet, size);
        break;

    case OP_FILENOTFOUND:
        emit fileNotFoundReceived(senderEP);
        break;

    case OP_QUEUEFULL:
        emit queueFullReceived(senderEP);
        break;

    case OP_DIRECTCALLBACKREQ:
        emit directCallbackReceived(senderEP, packet, size);
        break;

    case OP_PORTTEST:
        if (size == 1 && packet[0] == 0x12)
            emit portTestReceived(senderEP);
        break;

    case OP_HOLEPUNCH:
    case OP_NATT_ENDPOINT_HINT:
    case OP_NATT_ADDR_ECHO:
        if (theApp.natRendezvous)
            theApp.natRendezvous->handlePeerPacket(opcode, packet, size, senderEP);
        break;

    default:
        logDebug([&]() -> QString { return QStringLiteral("ClientUDPSocket: Unknown opcode 0x%1 from %2")
                     .arg(opcode, 2, 16, QLatin1Char('0'))
                     .arg(senderEP.toString()); });
        break;
    }

    return true;
}

bool ClientUDPSocket::isReaskOpcode(uint8 opcode)
{
    switch (opcode) {
    case OP_REASKFILEPING:
    case OP_REASKACK:
    case OP_QUEUEFULL:
    case OP_FILENOTFOUND:
    case OP_REASKCALLBACKUDP:
        return true;
    default:
        return false;
    }
}

// ---------------------------------------------------------------------------
// Queue maintenance
// ---------------------------------------------------------------------------

void ClientUDPSocket::purgeExpiredPackets()
{
    std::lock_guard lock(m_sendLock);

    uint32 now = static_cast<uint32>(m_elapsedTimer.elapsed());

    // Queued in arrival order, so the expired ones are all at the front.
    while (!m_controlQueue.empty() && (now - m_controlQueue.front().queueTime) > UDPMAXQUEUETIME)
        m_controlQueue.pop_front();

    if (m_droppedQueueFull > 0 && now - m_lastQueueFullLog >= MIN2MS(1)) {
        logDebug([&]() -> QString { return QStringLiteral("Client UDP send queue full — dropped %1 packets")
                       .arg(m_droppedQueueFull); });
        m_droppedQueueFull = 0;
        m_lastQueueFullLog = now;
    }
}

// ---------------------------------------------------------------------------
// Decompression helper
// ---------------------------------------------------------------------------

QByteArray ClientUDPSocket::decompressKadPayload(const uint8* data, int len)
{
    if (len <= 0)
        return {};

    uLongf outSize = static_cast<uLongf>(len) * 10 + 300;
    constexpr uLongf kMaxDecompressed = kMaxKadDecompressed;

    QByteArray out;
    int result = Z_OK;
    for (;;) {
        out.resize(static_cast<qsizetype>(outSize));
        uLongf actualSize = outSize;
        result = uncompress(reinterpret_cast<Bytef*>(out.data()), &actualSize,
                            reinterpret_cast<const Bytef*>(data), static_cast<uLong>(len));
        if (result == Z_OK) {
            out.resize(static_cast<qsizetype>(actualSize));
            return out;
        }
        if (result != Z_BUF_ERROR || outSize >= kMaxDecompressed)
            break;
        // Last rung is the cap itself: MFC stops below it and rejects what would still fit.
        outSize = std::min(outSize * 2, kMaxDecompressed);
    }

    return {};
}

// ---------------------------------------------------------------------------
// Reserved UDP protocols (0xA3 / 0xB2) — receive-side dispatch stub
// ---------------------------------------------------------------------------

bool ClientUDPSocket::processReservedProtPacket(uint8 protByte, const uint8* packet, uint32 size,
                                                uint8 opcode, const Endpoint& senderEP, bool obfuscated)
{
    // QUIC NAT-T datagrams carry file data the socket above counts
    const bool quicData = protByte == OP_UDPRESERVEDPROT2 && opcode == OP_NATT_FRAME_QUIC;
    if (auto* stats = theApp.statistics; stats && !quicData)
        stats->addDownDataOverheadOther(size);

    // 0xB2: the byte after the header is a frame type (see OP_NATT_FRAME_*).
    if (protByte == OP_UDPRESERVEDPROT2 && theApp.natRendezvous) {
        theApp.natRendezvous->handleFrame(opcode, packet, size, senderEP, obfuscated);
        return true;
    }

    logDebug([&]() -> QString { return QStringLiteral("ClientUDPSocket: reserved UDP prot (0x%1) opcode 0x%2 size %3 "
                            "from %4 — no channel handler registered")
                 .arg(protByte, 2, 16, QLatin1Char('0'))
                 .arg(opcode, 2, 16, QLatin1Char('0'))
                 .arg(size)
                 .arg(senderEP.toString()); });
    return true;
}

void ClientUDPSocket::growReceiveBuffer()
{
    m_socket.setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, kReceiveBufferSize);
    const int got = receiveBufferSize();
    if (got < kMinReceiveBufferSize)
        logDebug([&]() -> QString { return QStringLiteral("ClientUDPSocket: receive buffer is only %1 bytes").arg(got); });
    else
        logDebug([&]() -> QString { return QStringLiteral("ClientUDPSocket: receive buffer %1 bytes").arg(got); });
}

// ---------------------------------------------------------------------------
// Per-peer key IP (ed2k-server#40)
// ---------------------------------------------------------------------------

void ClientUDPSocket::setKeyIPv4(const Address& peer, const Address& ourIP, natt::UdpKeyIpTable::Source src)
{
    m_keyIps.set(peer, ourIP, src, static_cast<uint64>(m_elapsedTimer.elapsed()));
}

Address ClientUDPSocket::keyIPFor(const Endpoint& to)
{
    if (to.address().isIPv6())
        return theApp.publicIPv6();
    if (const Address keyIP = m_keyIps.lookup(to.address(), static_cast<uint64>(m_elapsedTimer.elapsed()));
        !keyIP.isNull())
        return keyIP;
    return Address::fromNetworkOrder(theApp.publicIP());
}

// ---------------------------------------------------------------------------
// writeDatagramNow — one datagram out of the socket, owner thread
// ---------------------------------------------------------------------------

bool ClientUDPSocket::hasRoute(const Endpoint& to, uint8 prot, uint8 opcode)
{
    if (thePrefs.disableEd2k())
        return false;
    // Port 0 means "no UDP" on the wire (peer or Kad contact with UDP off); the OS refuses it (#164)
    if (to.port() != 0 && !to.address().isNull())
        return true;
    static LogRepeatGate gate;
    const QString key = QStringLiteral("%1/%2").arg(prot).arg(opcode);
    if (const QString line = gate.filter(key, QStringLiteral("ClientUDPSocket: dropped packet 0x%1/0x%2 to %3 — no UDP endpoint")
                                                  .arg(prot, 2, 16, QLatin1Char('0'))
                                                  .arg(opcode, 2, 16, QLatin1Char('0'))
                                                  .arg(to.toString()));
        !line.isEmpty())
        logDebug(line);
    return false;
}

bool ClientUDPSocket::writeDatagramNow(const QByteArray& data, const Endpoint& to)
{
    // Bound to one family: the other one has no route from this socket.
    if (!BindAddress::canReach(to.address()))
        return false;

    // An IPv6 datagram leaves from the pinned stable address: the receiver keys
    // obfuscation on the IP it observes, which must be the one we advertise.
    qint64 sent = 0;
    if (const Address source = IPv6SourcePin::sourceFor(to.address()); source.isNull()) {
        sent = m_socket.writeDatagram(data, to.address().toQHostAddress(), to.port());
    } else {
        QNetworkDatagram datagram(data, to.address().toQHostAddress(), to.port());
        datagram.setSender(source.toQHostAddress());
        sent = m_socket.writeDatagram(datagram);
    }
    if (sent < 0) {
        // Once a minute per error, a dead route fails every datagram (#139)
        static LogRepeatGate gate;
        const QString error = m_socket.sendErrorString();
        if (const QString line = gate.filter(error, QStringLiteral("UDP send failed to %1 — %2")
                                                        .arg(to.toString(), error));
            !line.isEmpty())
            logDebug(line);
        return false;
    }
    return true;
}

} // namespace eMule
