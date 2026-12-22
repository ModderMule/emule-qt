#include "pch.h"
/// @file EMSocket.cpp
/// @brief Core eMule protocol socket implementation.

#include "net/EMSocket.h"
#include "app/AppContext.h"
#include "net/Address.h"
#include "net/BindAddress.h"
#include "net/InterfacePin.h"
#include "net/IPv6SourcePin.h"
#include "prefs/Preferences.h"
#include "transfer/UploadBandwidthThrottler.h"
#include "utils/Log.h"
#include "utils/TimeUtils.h"
#include "utils/ArgStr.h"

#include <QScopeGuard>
#include <QTimer>

#include <algorithm>


#ifdef Q_OS_WIN
#include <winsock2.h>
#include <cstddef>
#else
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <poll.h>
#ifdef Q_OS_LINUX
#include <linux/sockios.h>
#endif
#include <cerrno>
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#ifdef Q_OS_WIN
namespace {
// SIO_TCP_INFO / TCP_INFO_v0 from mstcpip.h (Windows 10 1703+). Qt targets plain
// Windows 10, which hides them, so they are spelled out here.
constexpr DWORD kSioTcpInfo = _WSAIORW(IOC_VENDOR, 39);
struct WinTcpInfoV0 {
    int State;
    ULONG Mss;
    ULONG64 ConnectionTimeMs;
    BOOLEAN TimestampsEnabled;
    ULONG RttUs;
    ULONG MinRttUs;
    ULONG BytesInFlight;
    ULONG Cwnd;
    ULONG SndWnd;
    ULONG RcvWnd;
    ULONG RcvBuf;
    ULONG64 BytesOut;
    ULONG64 BytesIn;
    ULONG BytesReordered;
    ULONG BytesRetrans;
    ULONG FastRetrans;
    ULONG DupAcksIn;
    ULONG TimeoutEpisodes;
    UCHAR SynRetrans;
};
static_assert(offsetof(WinTcpInfoV0, BytesOut) == 48 && sizeof(WinTcpInfoV0) == 88);
} // namespace
#endif

namespace eMule {

namespace {

/// Maximum read buffer size (~2MB, matching original).
constexpr std::size_t kMaxReadBuffer = 2'000'000;

/// First allocation for an incoming packet body.
constexpr uint32 kInitialPacketAlloc = 64 * 1024;

// One read buffer for every socket, as MFC's `static char GlobalReadBuffer[2000000]`
// inside CEMSocket::OnReceive (srchybrid/EMSocket.cpp:256-259). A buffer per socket
// costs hundreds of MB with hundreds of peers. thread_local rather than a plain
// static: sockets all live on the main thread, but the usenet workers are threads
// too, and TLS is only paid by a thread that actually reads.
thread_local std::vector<char> g_readBuffer;
thread_local bool g_readBufferInUse = false;

/// Hands out the shared buffer, or a throwaway one to a nested read pass.
///
/// Nesting is rare but real: ClientReqSocket::disconnect() flushes from inside
/// packetReceived(), i.e. from inside the parse loop, and a synchronous
/// RemoteHostClosedError out of that write re-enters readIncoming() through
/// onSocketError()'s drain. The nested pass must still make progress — the drain
/// breaks out of its loop when a pass consumes nothing, and the tail would be lost.
/// It does still overwrite the socket's own m_pendingHeader, exactly as it did when
/// every socket owned a buffer; what it can no longer do is corrupt another socket's
/// pass. (m_pendingPacket is safe: the parse loop moves ownership out before it
/// dispatches, or a nested pass would deliver that packet twice and then free it.)
class ReadBufferLease {
public:
    ReadBufferLease()
    {
        if (g_readBufferInUse) {
            m_fallback = std::make_unique_for_overwrite<char[]>(kMaxReadBuffer);
            m_data = m_fallback.get();
            return;
        }
        if (g_readBuffer.size() != kMaxReadBuffer)
            g_readBuffer.resize(kMaxReadBuffer);
        g_readBufferInUse = true;
        m_owner = true;
        m_data = g_readBuffer.data();
    }

    ~ReadBufferLease()
    {
        if (m_owner)
            g_readBufferInUse = false;
    }

    ReadBufferLease(const ReadBufferLease&) = delete;
    ReadBufferLease& operator=(const ReadBufferLease&) = delete;

    [[nodiscard]] char* data() const { return m_data; }
    [[nodiscard]] static constexpr std::size_t size() { return kMaxReadBuffer; }

private:
    std::unique_ptr<char[]> m_fallback;
    char* m_data = nullptr;
    bool m_owner = false;
};

} // anonymous namespace

// ---------------------------------------------------------------------------
// Constructor / Destructor
// ---------------------------------------------------------------------------

EMSocket::EMSocket(QObject* parent)
    : EncryptedStreamSocket(parent)
{
    // All three from the global tick: the throttler compares them with its own
    // (MFC stamps both sides from timeGetTime()).
    const uint64 now = getTickCount();
    m_lastCalledSend = now;
    m_lastSent = now - SEC2MS(1);

    // Bounded, or a throttled/unsolicited sender grows it without limit
    setReadBufferSize(kReadBufferCap);

    connect(this, &QTcpSocket::readyRead, this, &EMSocket::onReadyRead);
    connect(this, &QTcpSocket::connected, this, &EMSocket::onConnected);
    connect(this, &QTcpSocket::disconnected, this, &EMSocket::onDisconnected);
    connect(this, &QTcpSocket::bytesWritten, this, &EMSocket::onBytesWritten);
    connect(this, &QAbstractSocket::errorOccurred, this, &EMSocket::onSocketError);
}

EMSocket::~EMSocket()
{
    // Remove from bandwidth throttler before destruction to prevent dangling
    // pointer access from the throttler thread (SIGSEGV in runInternal).
    if (auto* throttler = theApp.uploadBandwidthThrottler)
        throttler->removeFromAllQueues(this);

    // Disconnect all signals BEFORE destroying m_sendLock.
    // QAbstractSocket::~QAbstractSocket() calls disconnectFromHost() which emits
    // the 'disconnected' signal. Our onDisconnected() slot locks m_sendLock via
    // setConState(). If the mutex is already destroyed, this crashes with EINVAL.
    disconnect(this, nullptr, this, nullptr);

    {
        std::lock_guard lock(m_sendLock);
        m_conState.store(EMSState::Disconnected, std::memory_order_release);
    }
    clearQueues();
}

// ---------------------------------------------------------------------------
// Connection state
// ---------------------------------------------------------------------------

void EMSocket::setConState(EMSState val)
{
    std::lock_guard lock(m_sendLock);
    m_conState.store(val, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// Slots
// ---------------------------------------------------------------------------

void EMSocket::onConnected()
{
    // NAT-T dials IPv6 peers only through a proxy known to have IPv6
    if (m_dialsPublicIPv6 && (proxy().type() == QNetworkProxy::Socks5Proxy || proxy().type() == QNetworkProxy::HttpProxy))
        noteProxyReachedIPv6(thePrefs.proxySettings());
    logDebug([&]() -> QString { return QStringLiteral("EMSocket::onConnected — peer=%1 fd=%2")
                 .arg(argStr(Endpoint(Address::fromQHostAddress(peerAddress()), peerPort()).toString()),
                      argStr(socketDescriptor())); });
    m_conState.store(EMSState::Connected, std::memory_order_release);
    onSocketConnected(); // trigger encryption handshake if needed
}

void EMSocket::onDisconnected()
{
    setConState(EMSState::Disconnected);
    clearQueues();
}

void EMSocket::onSocketError(QAbstractSocket::SocketError socketError)
{
    // The usual close and timeout are told once, by the owner's disconnect line
    if (error() != QAbstractSocket::RemoteHostClosedError && error() != QAbstractSocket::SocketTimeoutError)
        logDebug([&]() -> QString { return QStringLiteral("EMSocket: %1 with %2 (error %3, cryptState=%4, %5 bytes unread)")
                     .arg(errorString(), peerText()).arg(static_cast<int>(error()))
                     .arg(static_cast<int>(m_streamCryptState)).arg(bytesAvailable()); });
    switch (error()) {
    case QAbstractSocket::ProxyAuthenticationRequiredError:
    case QAbstractSocket::ProxyConnectionRefusedError:
    case QAbstractSocket::ProxyConnectionClosedError:
    case QAbstractSocket::ProxyConnectionTimeoutError:
    case QAbstractSocket::ProxyNotFoundError:
    case QAbstractSocket::ProxyProtocolError:
        m_proxyConnectFailed = true;
        break;
    default:
        break;
    }
    // MFC's OnClose reads remaining buffered data before closing.
    // When the remote closes (RemoteHostClosedError), there may still be
    // data in Qt's read buffer that we need to process first.
    //
    // Drained here and now, in a loop, rather than through scheduleReadRearm():
    // onError() below can destroy the socket, and a deferred pass would then
    // never run. One onReadyRead() consumes at most kMaxReadBuffer, so a single
    // call silently discards anything past 2 MB.
    if (error() == QAbstractSocket::RemoteHostClosedError) {
        if (qint64 avail = bytesAvailable(); avail > 0)
            logDebug([&]() -> QString { return QStringLiteral("EMSocket::onSocketError — RemoteHostClosedError with %1 bytes still available, processing")
                         .arg(avail); });
        while (bytesAvailable() > 0
               && m_conState.load(std::memory_order_acquire) != EMSState::Disconnected) {
            const qint64 before = bytesAvailable();
            readIncoming(true);
            // A pass that consumed nothing — a rejected header, a decrypt that
            // yielded nothing — will not consume anything next time round either.
            if (bytesAvailable() >= before)
                break;
        }
    }
    // onError()'s int is shared with protocol error codes; this says it is a socket error.
    m_socketErrorInFlight = socketError;
    onError(static_cast<int>(error()));
}

void EMSocket::onBytesWritten(qint64 bytes)
{
    // Qt flushed this much of its buffer to the OS
    if (bytes > 0)
        m_bytesToKernel.fetch_add(static_cast<uint64>(bytes), std::memory_order_relaxed);

    const bool wasBusy = m_busy.load(std::memory_order_relaxed);
    const qint64 backlogBefore = m_cachedBytesToWrite.load(std::memory_order_relaxed);
    const qint64 backlog = bytesToWrite();
    m_cachedBytesToWrite.store(backlog, std::memory_order_relaxed);
    const bool busy = backlog >= kBusyThreshold;
    m_busy.store(busy, std::memory_order_relaxed);

    // Wake the throttler when the socket turns available: no longer busy, or the
    // backlog it was holding its direct sends for is gone (only if it has file
    // data waiting — else every control packet would wake it).
    bool wake = wasBusy && !busy;
    if (!wake && backlogBefore > 0 && backlog == 0) {
        std::lock_guard lock(m_sendLock);
        wake = !m_standardQueue.empty() || (m_sendBuffer != nullptr && !m_currentPacketIsControl);
    }
    if (wake && theApp.uploadBandwidthThrottler)
        theApp.uploadBandwidthThrottler->socketAvailable();
}

void EMSocket::onNegotiationBytesQueued()
{
    // bytesToWrite() is the owner thread's to call
    if (QThread::currentThread() == thread())
        m_cachedBytesToWrite.store(bytesToWrite(), std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Packet framing — OnReceive equivalent
// ---------------------------------------------------------------------------

void EMSocket::onReadyRead()
{
    readIncoming(false);
}

void EMSocket::readIncoming(bool peerShutdown)
{
    if (m_conState.load(std::memory_order_acquire) == EMSState::Disconnected)
        return;

    m_conState.store(EMSState::Connected, std::memory_order_release);

    // Check download rate limit
    if (m_downloadLimitEnable && m_downloadLimit == 0 && !peerShutdown) {
        m_pendingOnReceive = true;
        return;
    }

    // The buffer is shared between all sockets, so it is borrowed for the length of
    // this pass only; nothing may point into it once readIncoming() returns.
    const ReadBufferLease buffer;

    // Calculate max bytes to read
    std::size_t readMax = buffer.size() - m_pendingHeaderSize;
    if (m_downloadLimitEnable && readMax > m_downloadLimit && !peerShutdown)
        readMax = m_downloadLimit;

    // Read from the encrypted stream
    qint64 bytesAvailable = this->bytesAvailable();
    if (bytesAvailable <= 0)
        return;

    if (thePrefs.logRawSocketPackets())
        logDebug([&]() -> QString { return QStringLiteral("EMSocket::onReadyRead — %1 bytes available from %2:%3 cryptState=%4")
                     .arg(bytesAvailable).arg(peerAddress().toString()).arg(peerPort())
                     .arg(static_cast<int>(m_streamCryptState)); });

    qint64 toRead = std::min(static_cast<qint64>(readMax), bytesAvailable);
    qint64 ret = read(buffer.data() + m_pendingHeaderSize, toRead);

    // MFC sets this inside Receive() (srchybrid/EncryptedStreamSocket.cpp:230), before
    // the error check, and compares against the *requested* length — readMax, not the
    // clamped toRead. A buffered QIODevice returns min(requested, buffered), so
    // ret == toRead would be true on every read and pendingOnReceive would never clear.
    m_fullReceive = (ret == static_cast<qint64>(readMax));

    if (ret <= 0 || m_conState.load(std::memory_order_acquire) == EMSState::Disconnected)
        return;
    onReceiveProgress();

    // Process through encryption layer
    bool wasReady = isEncryptionLayerReady();
    int decryptedLen = processReceivedData(buffer.data() + m_pendingHeaderSize, static_cast<int>(ret));

    // If encryption layer just became ready, flush any queued control packets.
    // This handles the case where sendPacket() queued packets during connection
    // setup but the QTimer fired before the encryption handshake completed.
    if (!wasReady && isEncryptionLayerReady()) {
        if (thePrefs.logRawSocketPackets())
            logDebug([&]() -> QString { return QStringLiteral("EMSocket::onReadyRead — encryption just became ready for %1:%2")
                         .arg(peerAddress().toString()).arg(peerPort()); });
        std::lock_guard lock(m_sendLock);
        bool hasQueued = !m_controlQueue.empty() || m_sendBuffer != nullptr;
        if (thePrefs.logRawSocketPackets())
            logDebug([&]() -> QString { return QStringLiteral("EMSocket::onReadyRead — controlQueue=%1 sendBuffer=%2")
                         .arg(m_controlQueue.size()).arg(m_sendBuffer != nullptr); });
        if (hasQueued) {
            QTimer::singleShot(0, this, [this] {
                if (m_conState.load(std::memory_order_acquire) == EMSState::Connected && isEncryptionLayerReady()) {
                    auto result = send(1024 * 64, 0, true);
                    if (thePrefs.logRawSocketPackets())
                        logDebug([&]() -> QString { return QStringLiteral("EMSocket::onReadyRead — post-enc flush: ctrl=%1 std=%2 success=%3 peer=%4:%5")
                                     .arg(result.sentBytesControlPackets).arg(result.sentBytesStandardPackets)
                                     .arg(result.success).arg(peerAddress().toString()).arg(peerPort()); });
                    // scheduleRetryIfNeeded() deliberately does not re-arm at full rate
                    // while encryption is pending, so this flush owns restarting the
                    // chain — otherwise a control packet that hits EAGAIN right here
                    // would never be retried.
                    scheduleRetryIfNeeded();
                }
            });
        }
    } else if (!wasReady && !isEncryptionLayerReady()) {
        if (thePrefs.logRawSocketPackets())
            logDebug([&]() -> QString { return QStringLiteral("EMSocket::onReadyRead — encryption NOT ready yet after processReceivedData for %1:%2")
                         .arg(peerAddress().toString()).arg(peerPort()); });
    }

    // Update download rate limit
    if (m_downloadLimitEnable)
        m_downloadLimit -= static_cast<uint32>(getRealReceivedBytes());

    m_pendingOnReceive = m_fullReceive;

    if (decryptedLen == 0) {
        // Obfuscation negotiation eats a read and yields no payload, but the
        // first real packet is often already buffered right behind it.
        scheduleReadRearm();
        return;
    }

    ret = decryptedLen;

    // Prepend any partial header from previous read
    if (m_pendingHeaderSize > 0) {
        std::memcpy(buffer.data(), m_pendingHeader, m_pendingHeaderSize);
        ret += static_cast<qint64>(m_pendingHeaderSize);
        m_pendingHeaderSize = 0;
    }

    if (isRawDataMode()) {
        dataReceived(reinterpret_cast<const uint8*>(buffer.data()), static_cast<uint32>(ret));
        scheduleReadRearm();
        return;
    }

    // Parse packets from the buffer
    const char* rptr = buffer.data();
    const char* rend = buffer.data() + ret;

    try {
        while (rend >= rptr + static_cast<ptrdiff_t>(kPacketHeaderSize)
               || (m_pendingPacket && rend > rptr)) {

            if (!m_pendingPacket) {
                // Check protocol byte
                const auto* hdr = reinterpret_cast<const HeaderStruct*>(rptr);
                switch (hdr->eDonkeyID) {
                case OP_EDONKEYPROT:
                case OP_PACKEDPROT:
                case OP_EMULEPROT:
                    break;
                default: {
                    // Debug: dump first bytes for diagnosis
                    logDebug([&]() -> QString {
                        const int dumpLen = std::min(static_cast<int>(rend - rptr), 32);
                        QString hex;
                        for (int i = 0; i < dumpLen; ++i)
                            hex += QStringLiteral("%1 ").arg(static_cast<uint8>(rptr[i]), 2, 16, QLatin1Char('0'));
                        return QStringLiteral("EMSocket: kErrWrongHeader — first %1 bytes: %2 (peer %3:%4)")
                            .arg(dumpLen).arg(hex)
                            .arg(peerAddress().toString()).arg(peerPort());
                    });
                    onError(kErrWrongHeader);
                    return;
                }
                }

                // Check for oversized packets (2MB limit)
                if (hdr->packetLength - 1 > kMaxReadBuffer) {
                    onError(kErrTooBig);
                    return;
                }

                m_pendingPacket = std::make_unique<Packet>(const_cast<char*>(rptr));
                rptr += kPacketHeaderSize;
                // Header length is the peer's word: allocate up front only up to
                // kInitialPacketAlloc, grow as the bytes actually arrive.
                m_pendingPacketCap = std::min(m_pendingPacket->size + 1, kInitialPacketAlloc);
                m_pendingPacket->pBuffer = new char[m_pendingPacketCap];
                m_pendingPacketSize = 0;
            }

            // Copy available data into the pending packet
            uint32 toCopy = std::min(m_pendingPacket->size - m_pendingPacketSize,
                                     static_cast<uint32>(rend - rptr));
            if (m_pendingPacketSize + toCopy > m_pendingPacketCap) {
                const uint32 full = m_pendingPacket->size + 1;
                const uint32 cap = std::min(full, std::max(m_pendingPacketSize + toCopy,
                                                           m_pendingPacketCap * 2));
                char* grown = new char[cap];
                std::memcpy(grown, m_pendingPacket->pBuffer, m_pendingPacketSize);
                delete[] m_pendingPacket->pBuffer;
                m_pendingPacket->pBuffer = grown;
                m_pendingPacketCap = cap;
            }
            std::memcpy(&m_pendingPacket->pBuffer[m_pendingPacketSize], rptr, toCopy);
            m_pendingPacketSize += toCopy;
            rptr += toCopy;

            // Check if packet is complete
            if (m_pendingPacket->size == m_pendingPacketSize) {
                // Ownership moves out before dispatch. A handler can re-enter the read
                // path (ClientReqSocket::disconnect() flushes, and a synchronous write
                // error drains through readIncoming); leaving the member set would let
                // that nested pass deliver this packet a second time and then free it
                // underneath us. Held in a local, so it outlives the call either way.
                std::unique_ptr<Packet> complete = std::move(m_pendingPacket);
                m_pendingPacketSize = 0;

                if (!packetReceived(complete.get()))
                    return;
            }
        }
    } catch (const std::exception& ex) {
        logDebug([&]() -> QString { return QStringLiteral("EMSocket::onReadyRead — exception in packet processing: %1 (peer %2:%3)")
                       .arg(QLatin1String(ex.what()),
                            argStr(peerAddress().toString()), argStr(peerPort())); });
        m_pendingPacket.reset();
        m_pendingPacketSize = 0;
        onError(kErrWrongHeader);
        return;
    } catch (...) {
        logDebug([&]() -> QString { return QStringLiteral("EMSocket::onReadyRead — unhandled exception in packet processing (peer %1:%2)")
                       .arg(peerAddress().toString()).arg(peerPort()); });
        m_pendingPacket.reset();
        m_pendingPacketSize = 0;
        onError(kErrWrongHeader);
        return;
    }

    // Save any leftover bytes (partial header) for next read
    if (rptr < rend) {
        m_pendingHeaderSize = static_cast<std::size_t>(rend - rptr);
        std::memcpy(m_pendingHeader, rptr, m_pendingHeaderSize);
    }

    scheduleReadRearm();
}

// ---------------------------------------------------------------------------
// Download rate limiting
// ---------------------------------------------------------------------------

void EMSocket::setDownloadLimit(uint32 limit)
{
    m_downloadLimit = limit;
    m_downloadLimitEnable = true;

    if (limit > 0 && m_pendingOnReceive)
        onReadyRead();
}

void EMSocket::disableDownloadLimit()
{
    m_downloadLimitEnable = false;
    if (m_pendingOnReceive)
        onReadyRead();
}

void EMSocket::clearDownloadLimit()
{
    m_downloadLimitEnable = false;
    if (m_pendingOnReceive)
        scheduleReadRearm();
}

// ---------------------------------------------------------------------------
// Packet sending
// ---------------------------------------------------------------------------

void EMSocket::sendPacket(std::unique_ptr<Packet> packet, bool controlPacket,
                          uint32 actualPayloadSize, bool forceImmediateSend)
{
    if (m_conState.load(std::memory_order_acquire) == EMSState::Disconnected) {
        if (thePrefs.logRawSocketPackets())
            logDebug([&]() -> QString { return QStringLiteral("EMSocket::sendPacket — DROPPED (disconnected) opcode=0x%1")
                         .arg(packet ? packet->opcode : 0, 2, 16, QLatin1Char('0')); });
        return;
    }

    uint8 opcode = packet ? packet->opcode : 0;
    uint32 pktSize = packet ? packet->size : 0;
    if (thePrefs.logRawSocketPackets())
        logDebug([&]() -> QString { return QStringLiteral("EMSocket::sendPacket — opcode=0x%1 size=%2 ctrl=%3 force=%4 conState=%5 peer=%6:%7")
                     .arg(opcode, 2, 16, QLatin1Char('0')).arg(pktSize).arg(controlPacket)
                     .arg(forceImmediateSend).arg(static_cast<int>(m_conState.load(std::memory_order_relaxed)))
                     .arg(peerAddress().toString()).arg(peerPort()); });

    bool wakeThrottler = false;
    {
        std::lock_guard lock(m_sendLock);
        // An empty queue takes anything, so one large legitimate answer always goes out.
        const auto fits = [pktSize](size_t packets, uint64 bytes, size_t maxPackets, uint64 maxBytes) {
            return packets == 0 || (packets < maxPackets && bytes + pktSize <= maxBytes);
        };
        if (m_queueOverflow) {
            return;
        } else if (controlPacket
                       ? !fits(m_controlQueue.size(), m_controlQueueBytes, kMaxControlPackets, kMaxControlBytes)
                       : !fits(m_standardQueue.size(), m_standardQueueBytes, kMaxStandardPackets, kMaxStandardBytes)) {
            m_queueOverflow = true;
            // Close from the event loop: callers keep using the socket after sendPacket().
            QMetaObject::invokeMethod(this, [this] {
                if (m_conState.load(std::memory_order_acquire) != EMSState::Disconnected) {
                    logDebug([&]() -> QString { return QStringLiteral("EMSocket: send queue overflow — closing %1")
                                 .arg(peerAddress().toString()); });
                    onError(kErrSendQueueOverflow);
                }
            }, Qt::QueuedConnection);
            return;
        } else if (controlPacket) {
            m_controlQueueBytes += pktSize;
            m_controlQueue.push_back(std::move(packet));
        } else {
            m_standardQueueBytes += pktSize;
            bool first = (m_sendBuffer == nullptr || m_currentPacketIsControl) && m_standardQueue.empty();
            m_standardQueue.push_back({std::move(packet), actualPayloadSize});
            if (first) {
                m_lastFinishedStandard = getTickCount();
                m_accelerateUpload = true;
            }
            wakeThrottler = true;
        }
    }

    // Wake the throttler AFTER releasing m_sendLock to avoid contention
    // with the throttler's send() which also acquires m_sendLock.
    if (wakeThrottler && theApp.uploadBandwidthThrottler)
        theApp.uploadBandwidthThrottler->newUploadDataAvailable();

    if (forceImmediateSend) {
        if (thePrefs.logRawSocketPackets())
            logDebug(QStringLiteral("EMSocket::sendPacket — forceImmediateSend, calling send() now"));
        send(1024, 0, true);
        scheduleRetryIfNeeded();
    } else if (controlPacket) {
        // Schedule send on the socket's thread via QTimer; one for all packets queued by then.
        if (m_controlSendQueued.exchange(true))
            return;
        QTimer::singleShot(0, this, [this] {
            m_controlSendQueued = false;
            if (m_conState.load(std::memory_order_acquire) == EMSState::Connected) {
                send(1024 * 64, 0, true);
                scheduleRetryIfNeeded();
            }
        });
    }
}

// ---------------------------------------------------------------------------
// ThrottledFileSocket implementation
// ---------------------------------------------------------------------------

SocketSentBytes EMSocket::sendControlData(uint32 maxNumberOfBytesToSend, uint32 minFragSize)
{
    return send(maxNumberOfBytesToSend, minFragSize, true);
}

SocketSentBytes EMSocket::sendFileAndControlData(uint32 maxNumberOfBytesToSend, uint32 minFragSize)
{
    return send(maxNumberOfBytesToSend, minFragSize, false);
}

// ---------------------------------------------------------------------------
// Send implementation
// ---------------------------------------------------------------------------

SocketSentBytes EMSocket::send(uint32 maxNumberOfBytesToSend, uint32 minFragSize, bool onlyControlPackets)
{
    SocketSentBytes ret{0, 0, true};

    std::lock_guard lock(m_sendLock);
    if (m_conState.load(std::memory_order_relaxed) != EMSState::Connected || !isEncryptionLayerReady())
        return ret;

    const bool ownerThread = QThread::currentThread() == thread();
    // What the owner thread sends never passes the throttler: report it, so it is
    // in the upload rate and off the budget (MFC charges every control packet).
    const auto report = qScopeGuard([&] {
        const uint32 total = ret.sentBytesControlPackets + ret.sentBytesStandardPackets;
        if (ownerThread && total > 0 && theApp.uploadBandwidthThrottler)
            theApp.uploadBandwidthThrottler->noteBytesSentOutsideTheLoop(total);
    });

    if (minFragSize < 1)
        minFragSize = 1;

    maxNumberOfBytesToSend = getNextFragSize(maxNumberOfBytesToSend, minFragSize);
    const uint64 calledSend = getTickCount();
    m_lastCalledSend = calledSend;
    bool wasLongTimeSinceSend = (calledSend >= m_lastSent + SEC2MS(1));

    uint32 sentBytes = 0;
    while (sentBytes < maxNumberOfBytesToSend
        && ret.success
        && (m_sendBuffer != nullptr || !m_controlQueue.empty() || (!m_standardQueue.empty() && !onlyControlPackets))
        && (!onlyControlPackets
            || (m_sendBuffer != nullptr && m_currentPacketIsControl)
            || (sentBytes > 0 && sentBytes % minFragSize != 0)
            || (m_sendBuffer == nullptr && !m_controlQueue.empty())
            // Drain a partially-sent standard packet when control packets
            // are waiting — otherwise control packets are blocked behind
            // the send buffer until wasLongTimeSinceSend (>1s).
            || (m_sendBuffer != nullptr && !m_currentPacketIsControl && !m_controlQueue.empty())))
    {
        // Get the next packet to send if needed
        if (m_sendBuffer == nullptr) {
            Packet* curPacket = nullptr;
            m_currentPacketIsControl = !m_controlQueue.empty();

            if (m_currentPacketIsControl) {
                curPacket = m_controlQueue.front().release();
                m_controlQueue.pop_front();
                m_controlQueueBytes -= std::min<uint64>(m_controlQueueBytes, curPacket ? curPacket->size : 0);
            } else {
                if (m_standardQueue.empty()) {
                    return ret;
                }
                auto& entry = m_standardQueue.front();
                curPacket = entry.packet.release();
                m_actualPayloadSize = entry.actualPayloadSize;
                m_currentPackageIsFromPartFile = curPacket->isFromPF();
                m_standardQueue.pop_front();
                m_standardQueueBytes -= std::min<uint64>(m_standardQueueBytes, curPacket ? curPacket->size : 0);
            }

            m_sendBufferLen = curPacket->getRealPacketSize();
            m_sendBuffer = curPacket->detachPacket();
            m_sent = 0;
            delete curPacket;

            // Encrypt the data
            cryptPrepareSendData(reinterpret_cast<uint8*>(m_sendBuffer), m_sendBufferLen);

            // Flush DH delayed response before first payload write
            flushPendingNegotiationData();

            // Debug: dump first 16 bytes AFTER encryption
            if (thePrefs.logRawSocketPackets()) {
                int dumpLen = std::min(static_cast<int>(m_sendBufferLen), 16);
                QString hex;
                for (int i = 0; i < dumpLen; ++i)
                    hex += QStringLiteral("%1 ").arg(static_cast<uint8>(m_sendBuffer[i]), 2, 16, QLatin1Char('0'));
                logDebug([&]() -> QString { return QStringLiteral("EMSocket::send — ENCRYPTED first %1 bytes: [%2] cryptState=%3 peer=%4:%5")
                             .arg(dumpLen).arg(hex.trimmed())
                             .arg(static_cast<int>(m_streamCryptState))
                             .arg(peerAddress().toString()).arg(peerPort()); });
            }
        }

        // Must drain a standard send buffer blocking queued control packets?
        const bool drainForControl = (onlyControlPackets && m_sendBuffer != nullptr
                                      && !m_currentPacketIsControl && !m_controlQueue.empty());

        // Send as much as allowed
        while (m_sent < m_sendBufferLen
            && sentBytes < maxNumberOfBytesToSend
            && (!onlyControlPackets || m_currentPacketIsControl
                || drainForControl
                || (wasLongTimeSinceSend && sentBytes < minFragSize)
                || sentBytes % minFragSize != 0)
            && ret.success)
        {
            uint32 toSend = m_sendBufferLen - m_sent;
            if (!onlyControlPackets || m_currentPacketIsControl) {
                if (toSend > maxNumberOfBytesToSend - sentBytes)
                    toSend = maxNumberOfBytesToSend - sentBytes;
            } else if (drainForControl) {
                // Drain the blocking standard packet so control packets can follow
                if (toSend > maxNumberOfBytesToSend - sentBytes)
                    toSend = maxNumberOfBytesToSend - sentBytes;
            } else if (wasLongTimeSinceSend && minFragSize > sentBytes) {
                if (toSend > minFragSize - sentBytes)
                    toSend = minFragSize - sentBytes;
            } else {
                uint32 nextFrag = getNextFragSize(sentBytes, minFragSize);
                if (nextFrag >= sentBytes && toSend > nextFrag - sentBytes)
                    toSend = nextFrag - sentBytes;
            }

            m_lastSent = getTickCount();

            // Use native ::send() when called from the throttler's background
            // thread (Qt's write() is not thread-safe from non-owner threads).
            // Use Qt's write() when called from the socket's owning thread to
            // preserve Qt's event notification system (readyRead on the peer).
            qint64 result;
            const auto t = !ownerThread ? transportSnapshot() : nullptr;
            if (t) {
                // One queue for both threads: no ordering to protect
                result = t->write(m_sendBuffer + m_sent, toSend);
                if (result == 0) {
                    m_rawBusy.store(true, std::memory_order_relaxed);
                    return ret;
                }
                if (result < 0) {
                    ret.success = false;
                    return ret;
                }
                m_rawBusy.store(false, std::memory_order_relaxed);
                m_bytesToKernel.fetch_add(static_cast<uint64>(result), std::memory_order_relaxed);
            } else if (!ownerThread) {
                // Background thread (throttler) — bypass Qt's write buffer
                auto fd = socketDescriptor();
                if (fd == -1) {
                    m_busy = true;
                    return ret;
                }
                // Bytes the owner thread left in Qt's buffer are earlier in the
                // stream than these: they must reach the kernel first, or the peer
                // gets the stream cut up (and an obfuscated one never recovers).
                if (m_cachedBytesToWrite.load(std::memory_order_relaxed) > 0)
                    return ret;
#ifdef Q_OS_WIN
                result = ::send(static_cast<SOCKET>(fd), m_sendBuffer + m_sent, static_cast<int>(toSend), 0);
#else
                result = ::send(static_cast<int>(fd), m_sendBuffer + m_sent, toSend, MSG_NOSIGNAL);
#endif
                if (result <= 0) {
#ifdef Q_OS_WIN
                    int err = WSAGetLastError();
                    if (err == WSAEWOULDBLOCK) {
#else
                    int err = errno;
                    if (err == EAGAIN || err == EWOULDBLOCK) {
#endif
                        m_rawBusy.store(true, std::memory_order_relaxed);   // MFC :648-655
                        return ret;
                    }
                    ret.success = false;
                    return ret;
                }
                m_rawBusy.store(false, std::memory_order_relaxed);
                m_bytesToKernel.fetch_add(static_cast<uint64>(result), std::memory_order_relaxed);
            } else {
                // Owner thread — use Qt's write() for proper event handling
                result = write(m_sendBuffer + m_sent, toSend);
                if (result <= 0) {
                    m_busy = true;
                    return ret;
                }
            }

            // Only call Qt's bytesToWrite() from the owning thread — it's not
            // thread-safe and accessing it from the throttler thread can corrupt
            // Qt's internal socket state (breaking QSocketNotifier events).
            if (ownerThread) {
                m_cachedBytesToWrite.store(bytesToWrite(), std::memory_order_relaxed);
                m_busy = (m_cachedBytesToWrite.load(std::memory_order_relaxed) >= kBusyThreshold);
            }
            auto written = static_cast<uint32>(result);

            m_sent += written;
            sentBytes += written;
            onSendProgress();

            if (!m_currentPacketIsControl) {
                ret.sentBytesStandardPackets += written;
                if (m_currentPackageIsFromPartFile)
                    m_sentBytesPartFile.fetch_add(written, std::memory_order_relaxed);
                else
                    m_sentBytesCompleteFile.fetch_add(written, std::memory_order_relaxed);
            } else {
                ret.sentBytesControlPackets += written;
                m_sentBytesControlPacket.fetch_add(written, std::memory_order_relaxed);
            }
        }

        if (m_sent == m_sendBufferLen) {
            delete[] m_sendBuffer;
            m_sendBuffer = nullptr;
            m_sendBufferLen = 0;

            if (!m_currentPacketIsControl) {
                m_actualPayloadSizeSent.fetch_add(m_actualPayloadSize, std::memory_order_relaxed);
                m_actualPayloadSize = 0;
                m_lastFinishedStandard = getTickCount();
                m_accelerateUpload = false;
            }
            m_sent = 0;
        }
    }

    return ret;
}

// ---------------------------------------------------------------------------
// scheduleRetryIfNeeded — retry sending when ::send() hit EAGAIN
//
// With native ::send() we bypass Qt's write buffer and write notifier.
// When the kernel socket buffer is full, ::send() returns EAGAIN and the
// data stays in m_sendBuffer.  Without this retry, that data is stuck
// forever — especially control packets sent via QTimer::singleShot which
// fire only once.  This replaces Qt's automatic write-notifier retry.
// ---------------------------------------------------------------------------

void EMSocket::scheduleRetryIfNeeded()
{
    if (m_retryScheduled || m_conState.load(std::memory_order_acquire) != EMSState::Connected)
        return;

    bool hasPending;
    {
        std::lock_guard lock(m_sendLock);
        hasPending = (m_sendBuffer != nullptr) || !m_controlQueue.empty();
    }

    if (!hasPending) {
        m_retryDelayMs = kRetryBaseMs;
        return;
    }

    // send() early-returns while the encryption layer is not ready, draining nothing,
    // so a flat 10 ms chain would poll at 100 Hz indefinitely on a socket whose
    // handshake never completes. Handshake completion is delivered by the flush hook
    // in onReadyRead(); back off here instead of polling, so a socket wedged for any
    // other reason still gets a 1 Hz retry rather than 100 Hz.
    const int delay = isEncryptionLayerReady() ? kRetryBaseMs : m_retryDelayMs;

    m_retryScheduled = true;
    QTimer::singleShot(delay, this, [this] {
        m_retryScheduled = false;
        ++m_sendRetryCount;
        if (m_conState.load(std::memory_order_acquire) != EMSState::Connected) {
            m_retryDelayMs = kRetryBaseMs;
            return;
        }
        if (isEncryptionLayerReady()) {
            m_retryDelayMs = kRetryBaseMs;
            // Only retry control packets — standard (file data) packets
            // are sent by the UploadBandwidthThrottler on its own thread.
            send(1024 * 64, 0, true);
        } else {
            m_retryDelayMs = std::min(m_retryDelayMs * 2, kRetryMaxMs);
        }
        scheduleRetryIfNeeded();
    });
}

// ---------------------------------------------------------------------------
// scheduleReadRearm — finish reading what is already buffered
//
// onReadyRead() reads at most kMaxReadBuffer per pass, mirroring MFC's single
// Receive() per OnReceive.  That is correct under Winsock, which re-posts
// FD_READ on every recv() that does not empty the buffer; Qt has no equivalent
// and emits readyRead only when *new* data arrives.  So a pass that leaves
// bytes behind must re-arm itself, or they sit there until the peer sends
// again — and when the peer has finished sending, that is never.  The symptom
// is a transfer that stalls for exactly the peer's keep-alive timeout and then
// completes off the RemoteHostClosedError drain in onSocketError().
//
// A deferred pass rather than a loop: draining megabytes inline would starve
// every other socket on the event loop, and packetReceived() can tear this
// socket down mid-parse (see the re-entrancy comments in UpDownClient.cpp).
// singleShot with `this` as context dies with the object.
// ---------------------------------------------------------------------------

void EMSocket::scheduleReadRearm()
{
    if (m_readRearmScheduled
        || m_conState.load(std::memory_order_acquire) == EMSState::Disconnected
        || bytesAvailable() <= 0)
        return;

    m_readRearmScheduled = true;
    QTimer::singleShot(0, this, [this] {
        m_readRearmScheduled = false;
        if (m_conState.load(std::memory_order_acquire) != EMSState::Disconnected)
            onReadyRead();
    });
}

uint32 EMSocket::getNextFragSize(uint32 current, uint32 minFragSize)
{
    return (std::min(static_cast<uint32>(INT32_MAX), current + minFragSize - 1) / minFragSize) * minFragSize;
}

// ---------------------------------------------------------------------------
// Queue management
// ---------------------------------------------------------------------------

void EMSocket::clearQueues()
{
    {
        std::lock_guard lock(m_sendLock);
        m_controlQueue.clear();
        m_standardQueue.clear();
        m_controlQueueBytes = 0;
        m_standardQueueBytes = 0;

        delete[] m_sendBuffer;
        m_sendBuffer = nullptr;
        m_sendBufferLen = 0;
        m_sent = 0;
    }

    m_downloadLimit = 0;
    m_downloadLimitEnable = false;
    m_pendingOnReceive = false;
    m_pendingHeaderSize = 0;
    m_pendingPacket.reset();
    m_pendingPacketSize = 0;
    m_pendingPacketCap = 0;
}

void EMSocket::truncateQueues()
{
    std::lock_guard lock(m_sendLock);
    m_standardQueue.clear();
    m_standardQueueBytes = 0;
}

uint64 EMSocket::bufferedBytes() const
{
    uint64 n = negotiationBufferBytes();
    n += static_cast<uint64>(std::max<qint64>(0, bytesToWrite()));
    n += static_cast<uint64>(std::max<qint64>(0, bytesAvailable()));
    if (m_pendingPacket)
        n += m_pendingPacketCap;
    std::lock_guard lock(m_sendLock);
    n += m_controlQueueBytes + m_standardQueueBytes;
    if (m_sendBuffer)
        n += m_sendBufferLen;
    return n;
}

// ---------------------------------------------------------------------------
// Statistics
// ---------------------------------------------------------------------------

uint64 EMSocket::getSentBytesCompleteFileSinceLastCallAndReset()
{
    return m_sentBytesCompleteFile.exchange(0, std::memory_order_relaxed);
}

uint64 EMSocket::getSentBytesPartFileSinceLastCallAndReset()
{
    return m_sentBytesPartFile.exchange(0, std::memory_order_relaxed);
}

uint64 EMSocket::getSentBytesControlPacketSinceLastCallAndReset()
{
    return m_sentBytesControlPacket.exchange(0, std::memory_order_relaxed);
}

uint32 EMSocket::getSentPayloadSinceLastCall(bool reset)
{
    if (reset)
        return m_actualPayloadSizeSent.exchange(0, std::memory_order_relaxed);
    return m_actualPayloadSizeSent.load(std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// GetNeededBytes
// ---------------------------------------------------------------------------

uint32 EMSocket::getNeededBytes(uint32 paceBytesPerSec)
{
    std::lock_guard lock(m_sendLock);
    if (m_conState.load(std::memory_order_relaxed) == EMSState::Disconnected)
        return 0;

    bool isControl = (m_sendBuffer == nullptr) || m_currentPacketIsControl;
    if (isControl && m_standardQueue.empty())
        return 0;

    if (!isControl && !m_controlQueue.empty())
        m_accelerateUpload = true;

    const uint64 now = getTickCount();
    const auto timeSinceLastFinished = static_cast<uint32>(now - m_lastFinishedStandard);
    const auto timeSinceLastSend = static_cast<uint32>(now - m_lastCalledSend);
    // MFC paces a packet over 45 s / 90 s. 3 s / 5 s is the port's own value since
    // the send-loop rework (reason not recorded); kept by decision, 2026-10-09.
    uint32 timeTotal = SEC2MS(m_accelerateUpload ? 3 : 5);
    uint64 sizeLeft, sizeTotal;

    if (!isControl) {
        sizeLeft = m_sendBufferLen - m_sent;
        sizeTotal = m_sendBufferLen;
    } else {
        const auto& front = m_standardQueue.front();
        if (!front.packet)
            return 0;
        sizeLeft = sizeTotal = front.packet->getRealPacketSize();
    }

    // Capped line: 32 KB per 5 s is 6.5 KB/s per slot, above a low limit with 3-4
    // slots (report 25). Stretch to the slot's share, at most MFC's 45 s / 90 s.
    if (paceBytesPerSec > 0) {
        const uint64 paced = sizeTotal * 1000 / paceBytesPerSec;
        const uint32 mfcTotal = SEC2MS(m_accelerateUpload ? 45 : 90);
        timeTotal = static_cast<uint32>(std::clamp<uint64>(paced, timeTotal, mfcTotal));
    }

    if (timeSinceLastFinished >= timeTotal)
        return static_cast<uint32>(sizeLeft);

    uint32 timeLeft = timeTotal - timeSinceLastFinished;
    if (static_cast<uint64>(timeLeft) * sizeTotal >= static_cast<uint64>(timeTotal) * sizeLeft)
        return (timeSinceLastSend >= SEC2MS(20)) ? 1 : 0;

    uint64 decval = static_cast<uint64>(timeLeft) * sizeTotal / timeTotal;
    if (decval == 0)
        return static_cast<uint32>(sizeLeft);
    if (decval < sizeLeft)
        return static_cast<uint32>(sizeLeft - decval + 1);
    return 1;
}

// ---------------------------------------------------------------------------
// Busy checks
// ---------------------------------------------------------------------------

bool EMSocket::isBusyExtensiveCheck()
{
    return m_busy.load(std::memory_order_relaxed) || rawBusyNow();
}

bool EMSocket::isBusyQuickCheck() const
{
    return m_busy.load(std::memory_order_relaxed) || rawBusyNow();
}

// A blocked direct send has no notifier of its own (Qt watches the descriptor for
// its buffer only), so whoever asks looks: MFC's IsBusyExtensiveCheck does the
// same with an overlapped send (EMSocket.cpp:1129-1149).
bool EMSocket::rawBusyNow() const
{
    if (!m_rawBusy.load(std::memory_order_relaxed))
        return false;
    if (const auto t = transportSnapshot()) {
        const bool blocked = t->blocksWrite();
        if (!blocked)
            m_rawBusy.store(false, std::memory_order_relaxed);
        return blocked;
    }
    const auto fd = socketDescriptor();
    if (fd == -1)
        return true;
#ifdef Q_OS_WIN
    WSAPOLLFD probe{static_cast<SOCKET>(fd), POLLWRNORM, 0};
    const bool writable = WSAPoll(&probe, 1, 0) > 0 && (probe.revents & POLLWRNORM);
#else
    pollfd probe{static_cast<int>(fd), POLLOUT, 0};
    const bool writable = ::poll(&probe, 1, 0) > 0 && (probe.revents & POLLOUT);
#endif
    if (writable)
        m_rawBusy.store(false, std::memory_order_relaxed);
    return !writable;
}

uint64 EMSocket::sendBacklogBeyondMfc() const
{
    // MFC UseBigSendBuffer, srchybrid/EMSocket.cpp:1106
    return sendBacklogPast(128 * 1024);
}

uint64 EMSocket::sendBacklog() const
{
    return sendBacklogPast(0);
}

bool EMSocket::hasQueues(bool onlyStandardPackets) const
{
    std::lock_guard lock(m_sendLock);
    return m_sendBuffer != nullptr
        || !m_standardQueue.empty()
        || (!m_controlQueue.empty() && !onlyStandardPackets);
}

bool EMSocket::hasControlQueue() const
{
    // Takes m_sendLock, matching sendControlData() — the throttler calls both from
    // its own thread while holding its m_sendMutex, so the order is unchanged.
    std::lock_guard lock(m_sendLock);
    return m_sendBuffer != nullptr || !m_controlQueue.empty();
}

bool EMSocket::isEnoughFileDataQueued(uint32 nMinFilePayloadBytes) const
{
    std::lock_guard lock(m_sendLock);
    for (const auto& entry : m_standardQueue) {
        if (entry.actualPayloadSize > nMinFilePayloadBytes)
            return true;
        nMinFilePayloadBytes -= entry.actualPayloadSize;
    }
    return false;
}

bool EMSocket::useBigSendBuffer(uint32 bytesPerSec)
{
    // 1 MiB floor (MFC 128 KiB, see kBusyThreshold), then 2 s of the slot's rate:
    // a fast, distant peer drains more than 1 MiB per RTT
    const qint64 want = SendBufferSizer::wantFor(bytesPerSec);
    if (!m_sendBufSizer.needs(want))
        return m_useBigSendBuffers;

    if (const auto t = transportSnapshot()) {
        const qint64 got = t->setSendBufferLimit(want);
        m_sendBufSizer.noteResult(want, got);
        m_useBigSendBuffers = got >= kBusyThreshold;
        return m_useBigSendBuffers;
    }

    const auto fd = socketDescriptor();
    if (fd == -1)
        return m_useBigSendBuffers;
    // the kernel may give less than asked (MFC :1112-1116)
    constexpr qint64 mfcBigSize = 128 * 1024;
    if (m_sendBufSizer.grow(fd, want) >= mfcBigSize)
        m_useBigSendBuffers = true;
    return m_useBigSendBuffers;
}

// ---------------------------------------------------------------------------
// Proxy support
// ---------------------------------------------------------------------------

void EMSocket::initProxySupport(const ProxySettings& settings)
{
    // Off leaves the socket on DefaultProxy, as eD2K sockets always have been.
    const QNetworkProxy proxy = toNetworkProxy(settings);
    if (proxy.type() != QNetworkProxy::NoProxy)
        setProxy(proxy);
}

QString EMSocket::peerText() const
{
    if (const QHostAddress live = peerAddress(); !live.isNull())
        m_peerText = Endpoint(Address::fromQHostAddress(live), peerPort()).toString();
    return m_peerText.isEmpty() ? QStringLiteral("unknown peer") : m_peerText;
}

void EMSocket::connectToPeer(const Address& addr, uint16 port)
{
    m_peerText = Endpoint(addr, port).toString();
    m_dialsPublicIPv6 = addr.isIPv6() && addr.isPublicIP();
    if (BindAddress::isConfigured()) {
        // A proxied socket connects to the proxy, which the user chose as the route;
        // Qt cannot bind one anyway.
        const bool proxied = thePrefs.proxySettings().useProxy;
        const auto bindTo = BindAddress::sourceFor(addr);
        QString why;
        if (!bindTo) {
            why = BindAddress::outboundAllowed()
                ? QStringLiteral("destination is not reachable from the bind address")
                : QStringLiteral("the selected network interface is not available");
        } else if (!proxied && state() == QAbstractSocket::UnconnectedState) {
            // A whole interface still sends IPv6 from the stable address.
            QHostAddress from = *bindTo;
            if (from == QHostAddress(QHostAddress::AnyIPv6)) {
                if (const Address pinned = IPv6SourcePin::sourceFor(addr); !pinned.isNull())
                    from = pinned.toQHostAddress();
            }
            if (!bind(from, 0))
                why = QStringLiteral("cannot bind to the configured bind address");
            else if (!InterfacePin::pin(socketDescriptor()))
                why = QStringLiteral("cannot pin the socket to the selected network interface");
        }
        if (!why.isEmpty()) {
            // Never dial from another interface. Reported like any failed connect, but
            // queued: callers wire their handlers up right after this call.
            QMetaObject::invokeMethod(this, [this, why] {
                setSocketError(QAbstractSocket::NetworkError);
                setErrorString(why);
                emit errorOccurred(QAbstractSocket::NetworkError);
            }, Qt::QueuedConnection);
            return;
        }
    } else {
        IPv6SourcePin::bindForConnect(*this, addr);
    }
    connectToHost(addr.toQHostAddress(), port);
}

// ---------------------------------------------------------------------------
// Raw data mode default
// ---------------------------------------------------------------------------

void EMSocket::dataReceived(const uint8* /*data*/, uint32 /*size*/)
{
    // Default: do nothing. Subclasses override for HTTP mode.
}

// ---------------------------------------------------------------------------
// sendBacklogPast
// ---------------------------------------------------------------------------

uint64 EMSocket::sendBacklogPast(int64 kernelAllowance) const
{
    int64 kernel = 0;
    if (const auto t = transportSnapshot()) {
        // unacked bytes stand in for the kernel queue; Qt's buffer is unused
        return static_cast<uint64>(std::max<int64>(t->pendingSend() - kernelAllowance, 0));
    }
    if (const auto fd = socketDescriptor(); fd != -1) {
        int queued = 0;
#if defined(Q_OS_DARWIN)
        socklen_t len = sizeof(queued);
        if (getsockopt(static_cast<int>(fd), SOL_SOCKET, SO_NWRITE, &queued, &len) == 0)
            kernel = queued;
#elif defined(Q_OS_LINUX)
        if (::ioctl(static_cast<int>(fd), SIOCOUTQ, &queued) == 0)
            kernel = queued;
#elif defined(Q_OS_WIN)
        // No unsent-bytes query on Windows: handed over minus acked, which is what
        // SO_NWRITE gives on macOS. Acked = sent - retransmitted - in flight.
        DWORD version = 0;
        WinTcpInfoV0 info{};
        DWORD got = 0;
        if (WSAIoctl(static_cast<SOCKET>(fd), kSioTcpInfo, &version, sizeof(version),
                     &info, sizeof(info), &got, nullptr, nullptr) == 0
            && got >= offsetof(WinTcpInfoV0, FastRetrans))
        {
            const int64 acked = static_cast<int64>(info.BytesOut) - info.BytesRetrans - info.BytesInFlight;
            kernel = static_cast<int64>(m_bytesToKernel.load(std::memory_order_relaxed)) - acked;
        }
        (void)queued;
#endif
    }
    const int64 qtBuffered = m_cachedBytesToWrite.load(std::memory_order_relaxed);
    return static_cast<uint64>(std::max<int64>(qtBuffered, 0) + std::max<int64>(kernel - kernelAllowance, 0));
}

} // namespace eMule
