#pragma once

/// @file CoreNotifierBridge.h
/// @brief Connects core Qt signals to IPC push events.
///
/// Listens to signals from DownloadQueue, ServerConnect, Statistics,
/// SearchList, SharedFileList, and UploadQueue, then broadcasts
/// corresponding IPC push messages to all connected GUI clients.

#include "files/HashProgress.h"
#include "files/KnownFileList.h"
#include "portmap/PortMapTypes.h"
#include "search/SearchQueue.h"
#include "server/ServerMsgType.h"
#include "friends/FriendConnectProgress.h"

#include <QCborArray>

#include <array>
#include <vector>
#include <QImage>
#include <QObject>
#include <QTimer>
#include <QString>

#include <deque>
#include <unordered_set>

namespace eMule {

namespace Ipc {
class IpcMessage;
class PushCoalescer;
enum class NotifierEvent : int;
}

class IpcServer;
class PartFile;
class SearchFile;
class SmtpClient;
class UpDownClient;
class Friend;

class CoreNotifierBridge : public QObject {
    Q_OBJECT

public:
    explicit CoreNotifierBridge(IpcServer* ipcServer, QObject* parent = nullptr);
    ~CoreNotifierBridge() override;

    /// Connect all available core signals to push event handlers.
    void connectAll();

    /// One buffered Server Info line. The monotonic @c id lets a reconnecting GUI
    /// ask for only what it has not already displayed, the same way SyncLogs does.
    struct ServerMessage {
        qint64 id = 0;
        ServerMsgType type = ServerMsgType::Info;
        QString text;
    };

    /// Backlog of Server Info lines, oldest first, so a GUI that (re)connects to an
    /// already-running daemon can repopulate its pane. The reference keeps the pane
    /// for the whole application lifetime; here the daemon outlives the GUI, so the
    /// history has to live on this side of the IPC boundary.
    [[nodiscard]] static const std::deque<ServerMessage>& serverMessageHistory();

    /// The bound interface went away or came back: push the connection snapshot
    /// (it carries the blocked state) without the "connection lost" mail.
    void pushNetworkState();

    /// The row of shared file @p fileHash (16 B MD4) changed: pushed with the next batch.
    void onSharedFileChanged(const QByteArray& fileHash);

private slots:
    // DownloadQueue signals
    void onDownloadAdded(eMule::PartFile* file);
    void onDownloadRemoved(eMule::PartFile* file);
    void onDownloadCompleted(eMule::PartFile* file);

    // ServerConnect signals
    void onServerStateChanged();
    bool broadcastServerState();
    void onServerMessage(eMule::ServerMsgType type, const QString& text);

    // Statistics signals
    void onStatsUpdated();

    // SearchList signals
    void onSearchResultAdded(eMule::SearchFile* file);
    void onSearchStateChanged(const eMule::SearchStatus& status);

    // GlobalSearchScheduler signals
    void onGlobalSearchProgress(uint32 searchID, uint32 asked, uint32 total, bool running);

    // SharedFileList signals
    void onSharedFileRemoved(eMule::KnownFile* file);
    void flushSharedFiles();

    // UploadQueue signals
    void onUploadChanged();

    // Download source signals
    void onDownloadSourcesChanged();

    // Known clients signals
    void onKnownClientsChanged();

    // Kademlia signals
    void onKadStateChanged();
    void onKadSearchesChanged();

    // FriendList signals
    void onFriendListChanged();

    // Chat signals
    void onChatMessageReceived(const QString& fromUser, const QString& message);
    void onCaptchaRequestReceived(const QString& fromUser, const QImage& captchaImage);
    void onCaptchaResultReceived(const QString& fromUser, bool solved);
    void onFriendConnectionProgress(eMule::Friend* f, eMule::ChatConnectProgress step);
    void onFriendConnectingResult(eMule::Friend* f, bool success);

    // Client shared files signals
    void onClientSharedFilesReceived(const QByteArray& userHash,
                                     const QString& userName,
                                     uint32 searchID, bool first);
    void onPreviewAnswerReceived(const std::array<uint8, 16>& fileHash,
                                 const std::vector<QImage>& images);

public slots:
    /// Fed by CoreSession::portMapStatusChanged (wired in DaemonApp).
    void onPortMapStatusChanged(eMule::PortMapStatus status);
    /// A listen port did not open: an urgent event (CoreSession::portBindFailed).
    void onPortBindFailed(int port);
    /// An ed3k file of the anonymous key is shared on @p networks too: an urgent event.
    void onEd3kAnonExposed(const QString& name, const QString& networks, int more);
    /// A download of a declined root (decline.txt) was added paused: an urgent event.
    void onEd3kDeclinedAdded(const QString& name);
    /// A drive with @p folders of ours went away: an urgent event, once per loss.
    void onDriveLost(const QString& drive, const QStringList& folders);
    void onDriveBack(const QString& drive);

private:
    /// Full Kad state snapshot. Built at send time rather than at signal time, so a
    /// coalesced push reports where Kad ended up rather than where it started.
    [[nodiscard]] static Ipc::IpcMessage buildKadUpdate();

    void connectClientChatSignal(eMule::UpDownClient* client);
    void connectClientSharedFilesSignal(eMule::UpDownClient* client);
    void sendEmailNotification(const QString& subject, const QString& body);
    /// Tell every GUI, and mail it when the matching option asks for that.
    void raiseNotifierEvent(Ipc::NotifierEvent kind, const QString& text,
                            const QCborValue& extra = {});
    /// One "Download added" pop-up for the names gathered since the first one
    void flushAddedNames();
    void watchDiskSpace(PartFile* file);

    IpcServer* m_ipcServer;
    /// Bind failures and lost drives nobody was connected to see; the first client gets them.
    QList<Ipc::IpcMessage> m_heldEvents;
    /// Names of downloads added inside the current batch window (capped), and
    /// how many were added in all
    QStringList m_addedNames;
    qint64 m_addedCount = 0;
    QTimer m_addedNamesTimer;
    SmtpClient* m_smtp = nullptr;

    /// Caps how often each push type is broadcast. Several core signals fire once
    /// per *item* — per search result, per download source, per file visited by a
    /// shared-directory scan — and a client that refetches a list on each one is
    /// quadratic in the item count. Owned as a child so its timers stop before the
    /// core objects its builders read.
    Ipc::PushCoalescer* m_pushes = nullptr;

    /// Shared files whose row has to go out again. Sent in batches by
    /// flushSharedFiles(); the file is looked up by hash then, so one that left
    /// meanwhile is simply skipped.
    std::unordered_set<MD4Key> m_dirtySharedFiles;
    MD4Key m_lastSharedRemoved{};   // a download leaving the queue unshares itself first
    QTimer m_sharedFlushTimer;
    QTimer m_sharedRatesTimer;
    /// Last PushSharedHashing {count, percent, seconds, failed, paused}; count -1 = send again
    std::array<qint64, 5> m_sharedHashingSent{-1, 0, 0, 0, 0};
    HashEtaEstimator m_hashEta;
};

} // namespace eMule
