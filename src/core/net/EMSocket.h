#pragma once

/// @file EMSocket.h
/// @brief Core eMule protocol socket with packet framing, queuing, and throttling.
///
/// Replaces MFC CEMSocket. Provides:
/// - ED2K packet framing (header parsing, reassembly across reads)
/// - Dual-priority packet queues (control + standard/file data)
/// - Integration with bandwidth throttler via ThrottledFileSocket
/// - Proxy support via QNetworkProxy

#include "net/Address.h"
#include "net/EncryptedStreamSocket.h"
#include "net/Packet.h"
#include "net/ProxySettings.h"
#include "net/SendBufferSizer.h"
#include "net/ThrottledSocket.h"

#include <QElapsedTimer>
#include <QNetworkProxy>

#include <atomic>
#include <deque>
#include <memory>
#include <optional>
#include <mutex>

namespace eMule {

// ---------------------------------------------------------------------------
// Queue entry for standard (file data) packets
// ---------------------------------------------------------------------------

struct StandardPacketQueueEntry {
    std::unique_ptr<Packet> packet;
    uint32 actualPayloadSize = 0;
};

// ---------------------------------------------------------------------------
// Connection states
// ---------------------------------------------------------------------------

enum class EMSState : uint8 {
    Disconnected = 0xFF,
    NotConnected = 0x00,
    Connected = 0x01
};

// ---------------------------------------------------------------------------
// EMSocket
// ---------------------------------------------------------------------------

/// Core eMule protocol socket.
///
/// Provides packet framing, dual-priority queuing, and bandwidth throttling
/// on top of the encrypted stream socket layer.
///
/// Subclasses must implement packetReceived() and onError().
class EMSocket : public EncryptedStreamSocket, public ThrottledFileSocket {
    Q_OBJECT

public:
    explicit EMSocket(QObject* parent = nullptr);
    ~EMSocket() override;

    // --- Packet sending ---

    /// Queue a packet for sending. Takes ownership.
    virtual void sendPacket(std::unique_ptr<Packet> packet, bool controlPacket = true,
                            uint32 actualPayloadSize = 0, bool forceImmediateSend = false);

    // --- Connection state ---

    [[nodiscard]] bool isConnected() const { return m_conState.load(std::memory_order_acquire) == EMSState::Connected; }
    [[nodiscard]] EMSState getConState() const { return m_conState.load(std::memory_order_acquire); }
    void setConState(EMSState val);

    /// The connect failed at our proxy, so it says nothing about the peer
    /// (MFC CEMSocket::GetProxyConnectFailed).
    [[nodiscard]] bool proxyConnectFailed() const { return m_proxyConnectFailed; }
    void setProxyConnectFailed(bool failed) { m_proxyConnectFailed = failed; }

    /// Whether this socket is in raw data mode (for HTTP subclass).
    [[nodiscard]] virtual bool isRawDataMode() const { return false; }

    // --- Timeouts ---

    [[nodiscard]] virtual uint32 getTimeOut() const { return m_timeOut; }
    virtual void setTimeOut(uint32 timeOut) { m_timeOut = timeOut; }

    // --- Download rate limiting ---

    void setDownloadLimit(uint32 limit);
    void disableDownloadLimit();
    /// Lifts the limit without re-entering the read path; a pass held back by it
    /// runs deferred (the capped Qt buffer may never re-emit readyRead by itself).
    void clearDownloadLimit();

    /// Cap on Qt's read buffer: when the download limit holds reads back, Qt stops
    /// reading from the kernel and the TCP window closes (MFC has no app buffer).
    /// Packets are assembled across passes, so larger ones still arrive.
    static constexpr qint64 kReadBufferCap = 512 * 1024;

    // --- Queue inspection ---

    void truncateQueues();
    /// Bytes this socket holds in RAM: send queues, Qt's buffers, a half-read packet.
    /// Owner thread only.
    [[nodiscard]] uint64 bufferedBytes() const;

    // --- Bandwidth statistics ---

    uint64 getSentBytesCompleteFileSinceLastCallAndReset();
    uint64 getSentBytesPartFileSinceLastCallAndReset();
    uint64 getSentBytesControlPacketSinceLastCallAndReset();
    uint32 getSentPayloadSinceLastCall(bool reset);

    /// Bytes past our send queue that MFC would still have counted as buffered: Qt's write
    /// buffer, plus whatever the kernel holds beyond MFC's 128 KiB SO_SNDBUF. Our 1 MiB
    /// buffer swallows several blocks of a slow slot at once. Any thread.
    [[nodiscard]] uint64 sendBacklogBeyondMfc() const;
    /// Every byte written but not yet known to have reached the peer: Qt's buffer plus
    /// the kernel queue (unacked on macOS/Windows, unsent+unacked on Linux). Any thread.
    [[nodiscard]] uint64 sendBacklog() const;

    // --- ThrottledFileSocket interface ---

    SocketSentBytes sendControlData(uint32 maxNumberOfBytesToSend, uint32 minFragSize) override;
    SocketSentBytes sendFileAndControlData(uint32 maxNumberOfBytesToSend, uint32 minFragSize) override;
    [[nodiscard]] bool hasControlQueue() const override;
    [[nodiscard]] uint64 getLastCalledSend() const override { return m_lastCalledSend; }
    [[nodiscard]] uint32 getNeededBytes(uint32 paceBytesPerSec = 0) override;
    [[nodiscard]] bool isBusyExtensiveCheck() override;
    [[nodiscard]] bool isBusyQuickCheck() const override;
    [[nodiscard]] bool isEnoughFileDataQueued(uint32 nMinFilePayloadBytes) const override;
    [[nodiscard]] bool hasQueues(bool onlyStandardPackets = false) const override;
    bool useBigSendBuffer(uint32 bytesPerSec = 0) override;

protected:
    void onNegotiationBytesQueued() override;

public:

    // --- Proxy ---

    void initProxySupport(const ProxySettings& settings);

    /// connectToHost() for eD2K peers and servers: an IPv6 connect leaves from the
    /// pinned stable address (IPv6SourcePin) unless privacy addressing or a proxy is on.
    void connectToPeer(const Address& addr, uint16 port);

    /// "ip:port" of the peer for the log. Kept from the dial or the connect: once the
    /// socket errors out Qt reports a null peer (was "peer=:0").
    [[nodiscard]] QString peerText() const;

    /// How many times the send-retry timer has fired on this socket. Exposed for
    /// tests and wakeup diagnostics: a socket that cannot send must back off rather
    /// than retry at a fixed 10 ms. Only touched on the socket's own thread.
    [[nodiscard]] uint64 sendRetryCount() const { return m_sendRetryCount; }

    /// True when the last read filled the whole request, so lifting the rate limit
    /// re-reads immediately (MFC's pendingOnReceive, srchybrid/EMSocket.cpp:297).
    /// Exposed for tests.
    [[nodiscard]] bool pendingOnReceive() const { return m_pendingOnReceive; }

protected:
    // --- Abstract methods (subclasses must implement) ---

    /// Process a complete incoming packet. Return false to stop processing.
    virtual bool packetReceived(Packet* packet) = 0;

    /// Handle socket errors.
    void onError(int errorCode) override = 0;

    /// Called when raw data is received in raw data mode.
    virtual void dataReceived(const uint8* data, uint32 size);

    /// Called after the throttler successfully writes data to the socket.
    /// Override in subclasses to reset timeout timers, etc.
    virtual void onSendProgress() {}

    /// Called after bytes were read from the socket, before any packet completes.
    /// MFC CClientReqSocket::OnReceive resets the timeout here (ListenSocket.cpp:1869).
    virtual void onReceiveProgress() {}

    uint32 m_timeOut = CONNECTION_TIMEOUT;
    std::atomic<EMSState> m_conState{EMSState::NotConnected};
    bool m_proxyConnectFailed = false;

    /// Set while onError() is called for a Qt socket error; the handler takes it.
    std::optional<QAbstractSocket::SocketError> m_socketErrorInFlight;
    mutable QString m_peerText;   ///< peerText()
    bool m_dialsPublicIPv6 = false;   ///< connectToPeer() target

private:
    // --- Internal send implementation ---
    SocketSentBytes send(uint32 maxNumberOfBytesToSend, uint32 minFragSize, bool onlyControlPackets);
    void scheduleRetryIfNeeded();
    void scheduleReadRearm();

    static uint32 getNextFragSize(uint32 current, uint32 minFragSize);

    void clearQueues();

    /// sendBacklog() minus @p kernelAllowance bytes of kernel queue.
    [[nodiscard]] uint64 sendBacklogPast(int64 kernelAllowance) const;

    // --- Slots ---
    void onReadyRead();

    /// One read/parse pass. @p peerShutdown mirrors MFC's `nErrorCode != WSAESHUTDOWN`
    /// checks in CEMSocket::OnReceive: once the peer has closed there is nothing left
    /// to pace, so the download rate limit stops applying and the buffer is drained
    /// rather than stranded behind a throttle that will never be lifted.
    void readIncoming(bool peerShutdown);
    void onBytesWritten(qint64 bytes);
    void onSocketError(QAbstractSocket::SocketError error);
    void onConnected();
    void onDisconnected();

    // --- Download partial packet state ---
    uint32 m_pendingPacketSize = 0;
    /// Bytes allocated for m_pendingPacket->pBuffer; grows as data arrives.
    uint32 m_pendingPacketCap = 0;
    std::unique_ptr<Packet> m_pendingPacket;

    // Download partial header
    std::size_t m_pendingHeaderSize = 0;
    char m_pendingHeader[kPacketHeaderSize]{};

    // Download rate limiting
    bool m_downloadLimitEnable = false;
    bool m_pendingOnReceive = false;
    uint32 m_downloadLimit = 0;

    // Upload / send state
    char* m_sendBuffer = nullptr;
    uint32 m_sendBufferLen = 0;
    uint32 m_sent = 0;

    std::deque<std::unique_ptr<Packet>> m_controlQueue;
    std::deque<StandardPacketQueueEntry> m_standardQueue;
    // Payload bytes waiting in each queue; guarded by m_sendLock like the queues.
    uint64 m_controlQueueBytes = 0;
    uint64 m_standardQueueBytes = 0;
    bool m_queueOverflow = false;
    mutable std::mutex m_sendLock;

    // A peer that stops reading must not make us buffer its answers without bound.
    static constexpr size_t kMaxControlPackets = 1024;
    static constexpr uint64 kMaxControlBytes = 8ull * 1024 * 1024;
    static constexpr size_t kMaxStandardPackets = 2048;
    static constexpr uint64 kMaxStandardBytes = 16ull * 1024 * 1024;

    // Statistics
    std::atomic<uint64> m_sentBytesCompleteFile{0};
    std::atomic<uint64> m_sentBytesPartFile{0};
    std::atomic<uint64> m_sentBytesControlPacket{0};
    // getTickCount() stamps. The first is read by the throttler thread without the lock.
    std::atomic<uint64> m_lastCalledSend{0};
    uint64 m_lastSent = 0;
    uint64 m_lastFinishedStandard = 0;
    std::atomic<uint32> m_actualPayloadSizeSent{0};
    /// Every byte handed to the OS, either path. Windows backlog = this minus acked.
    std::atomic<uint64> m_bytesToKernel{0};
    uint32 m_actualPayloadSize = 0;
    bool m_currentPacketIsControl = false;
    bool m_currentPackageIsFromPartFile = false;
    bool m_accelerateUpload = false;
    /// Qt's write buffer is over kBusyThreshold (owner-thread sends).
    std::atomic<bool> m_busy{false};
    std::atomic<bool> m_controlSendQueued{false};   ///< a timer for queued control packets is pending
    /// A send on the throttler thread would have blocked (MFC m_bBusy). Cleared by
    /// the next successful one, or by the busy checks once the socket is writable.
    mutable std::atomic<bool> m_rawBusy{false};
    [[nodiscard]] bool rawBusyNow() const;
    bool m_useBigSendBuffers = false;
    /// Send buffer grows with the slot's rate, never shrinks.
    SendBufferSizer m_sendBufSizer;
    bool m_retryScheduled = false;

    /// One deferred onReadyRead() at a time. onReadyRead() consumes at most
    /// kMaxReadBuffer per pass and Qt only re-emits readyRead when *new* data
    /// arrives, so a pass that leaves bytes behind must re-arm itself or they
    /// are stranded until the peer sends again — see scheduleReadRearm().
    bool m_readRearmScheduled = false;

    /// Backoff for the send-retry chain. send() drains nothing while the encryption
    /// layer is not ready, so a fixed 10 ms re-arm polls at 100 Hz forever on a socket
    /// whose handshake never completes. Doubling up to kRetryMaxMs caps that at 1 Hz.
    static constexpr int kRetryBaseMs = 10;
    static constexpr int kRetryMaxMs = 1000;
    int m_retryDelayMs = kRetryBaseMs;
    uint64 m_sendRetryCount = 0;

    /// Cached value of bytesToWrite() for thread-safe congestion detection.
    /// Qt's write() buffers internally unlike MFC Winsock, so we use buffer
    /// pressure as a proxy for socket busyness.
    std::atomic<qint64> m_cachedBytesToWrite{0};

    /// Threshold above which the socket is considered congested: the SO_SNDBUF
    /// floor useBigSendBuffer() asks for. 1 MiB is the port's own value (MFC
    /// 128 KiB) — deliberate, with the 3 s / 5 s pacing in getNeededBytes()
    /// (stretched on a capped line).
    static constexpr qint64 kBusyThreshold = SendBufferSizer::kStep;

};

} // namespace eMule
