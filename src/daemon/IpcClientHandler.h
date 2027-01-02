#pragma once

/// @file IpcClientHandler.h
/// @brief Per-connection IPC handler — dispatches requests to core.
///
/// Mirrors the WebServer handler pattern: receives IPC requests,
/// dispatches to the appropriate core manager via theApp, and sends responses.

#include "portmap/PortMapTypes.h"
#include "DeferredRequests.h"
#include "DownloadDelta.h"
#include "RowDelta.h"
#include "IpcConnection.h"
#include "IpcMessage.h"
#include "LogRelay.h"
#include "app/CoreOps.h"
#include "prefs/PreferenceSchema.h"
#include "utils/Types.h"

#include <QHash>
#include <QObject>
#include <QStringList>
#include <QTimer>

#include <memory>
#include <vector>

namespace eMule {

class Friend;
class PartFile;

namespace usenet {
// Forward-declared rather than included: the underlying type is fixed, so this is
// enough for a parameter, and daemon headers stay free of the Usenet module.
enum class UsenetAddOutcome : quint8;
enum class UsenetAddOrigin : quint8;
} // namespace usenet

class IpcClientHandler : public QObject {
    Q_OBJECT

public:
    explicit IpcClientHandler(QTcpSocket* socket, bool isLocal, QObject* parent = nullptr);
    ~IpcClientHandler() override;

    /// Send a message to this client.
    void sendMessage(const Ipc::IpcMessage& msg);

    /// Send a push. A state push is held back while this client is not reading.
    void sendPush(const Ipc::IpcMessage& msg);

    /// New log lines, cut to the channels this client follows (SyncLogs).
    void sendLogs(const std::vector<Ipc::LogEntry>& entries);

    /// Returns true if handshake has completed.
    [[nodiscard]] bool isHandshaked() const;
    /// PushGroup bits the client wants now (Subscribe).
    [[nodiscard]] int subscriptionMask() const { return m_subscriptionMask; }

    /// The core is stopping: requests are dropped unread, the objects they reach go away
    void stopReading() { m_stopped = true; }

    /// A paired phone over the ed3k tunnel (Ed3kTunnelBridge): remote, token required, no
    /// inner TLS (QUIC encrypts and pins the node key).
    /// @p node: its node id; login failures count per node, all come from loopback.
    void setTunnel(const QString& node)
    {
        m_isTunnel = true;
        m_peerKey = tunnelKey(node);
    }
    [[nodiscard]] static QString tunnelKey(const QString& node) { return QStringLiteral("ed3k:") + node; }
    [[nodiscard]] bool isTunnel() const { return m_isTunnel; }

    /// On this machine, not remote or a tunnel.
    [[nodiscard]] bool isLocal() const { return m_isLocal; }
    /// Who a remote client is for login failures and caps: its address, a tunnel's node.
    [[nodiscard]] QString peerKey() const { return m_peerKey; }

    /// A local GUI that named itself in the handshake (fields 2-4).
    [[nodiscard]] bool isLocalGui() const { return m_handshaked && m_isLocal && m_isGui; }
    /// A local GUI of this install: the auto-updater replaces it, waits for it and starts
    /// it again. Not one through `ssh -L` or from another folder.
    [[nodiscard]] bool isReopenableGui() const;
    /// The GUI's pid, 0 when not sent.
    [[nodiscard]] qint64 guiPid() const { return m_guiPid; }
    /// How to start the GUI again: [exe, args...]; empty when not sent.
    [[nodiscard]] QStringList guiRelaunch() const { return m_guiRelaunch; }

    /// The core has finished loading: answer what was held back, in arrival order.
    void replayDeferred();

    // What a preference or category save does, without a client to answer: the
    // REST API stores through the same code. What only the caller can do — tell
    // the other clients, restart the web server — comes back in the outcome.
    struct PrefApplyOutcome {
        bool saved = true;
        bool standbyChanged = false;
        bool categoriesChanged = false;
        PortApplyResult ports = PortApplyResult::Unchanged;
        BindApplyResult network = BindApplyResult::Unchanged;   ///< bindAddress change
        bool usenetChanged = false;   ///< a usenet* value moved: the session re-reads them
        bool btChanged = false;       ///< a bt* value moved: the BitTorrent engine re-reads them
        bool ed3kChanged = false;     ///< an ed3k* value moved: the ed3k node restarts or stops
    };
    static PrefApplyOutcome applyPreferenceChanges(const PrefChanges& changes);
    /// {saved, preferencesFile, ports, network, tcpPort, udpPort}: stored or not, and what
    /// became of a port change (PrefSaveNotice, PortChangeNotice)
    static void insertApplyResult(QCborMap& map, const PrefApplyOutcome& outcome);
    [[nodiscard]] static QCborArray categoryList();
    /// SearchFile::KnownType of each GetKnownTypes key, in order; 0 = unreadable key.
    /// @p folders receives the local folder of each.
    [[nodiscard]] static QList<int> knownTypesOf(const QStringList& keys, QStringList* folders = nullptr);
    /// Replaces the category list. An entry with `oldIndex` is an existing one.
    static ops::Status storeCategories(const QCborArray& incoming);

signals:
    /// Emitted when this client disconnects.
    void disconnected(eMule::IpcClientHandler* handler);

    /// The handshake reply is out: pushes reach this client from now on.
    void handshakeCompleted();

    /// Emitted when web server configuration has changed via SetPreferences.
    void webServerConfigChanged();

    /// The user asked for the web template to be re-read. Same forwarding route
    /// as webServerConfigChanged, but reloads in place instead of restarting.
    void webTemplateReloadRequested();

    /// The news-server list changed; the daemon should re-apply it to the
    /// connection pool. Same forwarding route as webServerConfigChanged.
    void usenetConfigChanged();

    /// A bt* preference moved; the BitTorrent engine re-reads them.
    void btConfigChanged();

    /// An ed3k* preference moved; the ed3k node re-reads them.
    void ed3kConfigChanged();

    /// preventStandby changed; the daemon re-evaluates its sleep hold now.
    void standbyConfigChanged();

    /// The indexer account list changed and the daemon should re-read it.
    void indexerConfigChanged();

    /// The category list changed. IpcServer turns this into a
    /// PushCategoriesChanged broadcast, so a second GUI — and the tab bar of
    /// the one that made the edit — refetch instead of drifting.
    void categoriesChanged();

private slots:
    void onMessageReceived(const Ipc::IpcMessage& msg);
    void onConnectionLost();

private:
    // Request handlers
    void handleHandshake(const Ipc::IpcMessage& msg);
    void handleGetDownloads(const Ipc::IpcMessage& msg);
    void handleGetDownload(const Ipc::IpcMessage& msg);
    void handleGetMediaInfo(const Ipc::IpcMessage& msg);
    void handlePauseDownload(const Ipc::IpcMessage& msg);
    void handleResumeDownload(const Ipc::IpcMessage& msg);
    void handleCancelDownload(const Ipc::IpcMessage& msg);
    void handleGetUploads(const Ipc::IpcMessage& msg);
    void handleGetDownloadClients(const Ipc::IpcMessage& msg);
    void handleGetKnownClients(const Ipc::IpcMessage& msg);
    void handleSetDownloadPriority(const Ipc::IpcMessage& msg);
    void handleClearCompleted(const Ipc::IpcMessage& msg);
    void handleRenameDownload(const Ipc::IpcMessage& msg);
    void handleRenameFiles(const Ipc::IpcMessage& msg);
    void handleMoveDownloads(const Ipc::IpcMessage& msg);
    void handleGetDownloadSources(const Ipc::IpcMessage& msg);
    void handleGetDownloadInsight(const Ipc::IpcMessage& msg);
    void handleGetServers(const Ipc::IpcMessage& msg);
    void handleRemoveServer(const Ipc::IpcMessage& msg);
    void handleRemoveAllServers(const Ipc::IpcMessage& msg);
    void handleSetServerPriority(const Ipc::IpcMessage& msg);
    void handleSetServerStatic(const Ipc::IpcMessage& msg);
    void handleAddServer(const Ipc::IpcMessage& msg);
    void handleSetServerOrder(const Ipc::IpcMessage& msg);
    void handleSetServerEnabled(const Ipc::IpcMessage& msg);
    void handleGetConnection(const Ipc::IpcMessage& msg);
    void handleConnectToServer(const Ipc::IpcMessage& msg);
    void handleDisconnectFromServer(const Ipc::IpcMessage& msg);
    void handleStartSearch(const Ipc::IpcMessage& msg);
    void handleGetSearchResults(const Ipc::IpcMessage& msg);
    void handleStopSearch(const Ipc::IpcMessage& msg);
    void handleSearchMore(const Ipc::IpcMessage& msg);
    void handleRemoveSearch(const Ipc::IpcMessage& msg);
    void handleRemoveSearchResult(const Ipc::IpcMessage& msg);
    void handleClearAllSearches(const Ipc::IpcMessage& msg);
    void handleDownloadSearchFile(const Ipc::IpcMessage& msg);
    void handleGetKnownTypes(const Ipc::IpcMessage& msg);
    void handleFindSimilarFiles(const Ipc::IpcMessage& msg);
    void handleGetSharedFiles(const Ipc::IpcMessage& msg);
    void handleSetSharedFilePriority(const Ipc::IpcMessage& msg);
    void handleSetPowerShareMode(const Ipc::IpcMessage& msg);
    void handleSetSharedFileCategory(const Ipc::IpcMessage& msg);
    void handleReloadSharedFiles(const Ipc::IpcMessage& msg);
    void handleRetryFailedHashes(const Ipc::IpcMessage& msg);
    void handleGetHashingFiles(const Ipc::IpcMessage& msg);
    void handleRehashAllSharedFiles(const Ipc::IpcMessage& msg);
    void handleMigrateEd2kCompat(const Ipc::IpcMessage& msg);
    void handleGetEd2kLink(const Ipc::IpcMessage& msg);
    void handleGetFriends(const Ipc::IpcMessage& msg);
    void handleAddFriend(const Ipc::IpcMessage& msg);
    void handleRemoveFriend(const Ipc::IpcMessage& msg);
    void handleSendChatMessage(const Ipc::IpcMessage& msg);
    void handleSendFriendMessage(const Ipc::IpcMessage& msg);
    void handleSetFriendSlot(const Ipc::IpcMessage& msg);
    void handleRenameFriend(const Ipc::IpcMessage& msg);
    void handleEndChatSession(const Ipc::IpcMessage& msg);
    void handleUnbanClient(const Ipc::IpcMessage& msg);
    void handleAddDownloadSource(const Ipc::IpcMessage& msg);
    void handleSetDownloadSourceLimit(const Ipc::IpcMessage& msg);
    void handleSwapA4AFToFile(const Ipc::IpcMessage& msg);
    void handleUpdateIpFilterNow(const Ipc::IpcMessage& msg);
    void handleGetIPFilter(const Ipc::IpcMessage& msg);
    void handleRemoveIPFilters(const Ipc::IpcMessage& msg);
    void handleAppendIPFilter(const Ipc::IpcMessage& msg);
    void handleSaveIPFilter(const Ipc::IpcMessage& msg);
    void handleReleaseIPFilter(const Ipc::IpcMessage& msg);
    void handleSetDownloadPreviewFlags(const Ipc::IpcMessage& msg);
    void handleImportDownloadParts(const Ipc::IpcMessage& msg);
    void handleFlushDownload(const Ipc::IpcMessage& msg);
    void handleGetStats(const Ipc::IpcMessage& msg);
    void handleGetSpeedHistory(const Ipc::IpcMessage& msg);
    void handleGetStatsHistory(const Ipc::IpcMessage& msg);
    void handleGetPreferences(const Ipc::IpcMessage& msg);
    void handleSetPreferences(const Ipc::IpcMessage& msg);
    void handleReloadPreferences(const Ipc::IpcMessage& msg);
    void handleReadConfigFile(const Ipc::IpcMessage& msg);
    void handleWriteConfigFile(const Ipc::IpcMessage& msg);
    /// Tells the daemon what a preference apply moved (engines, web server, standby).
    void emitPrefOutcome(const PrefApplyOutcome& outcome);
    void handleSubscribe(const Ipc::IpcMessage& msg);
    void handleGetKadContacts(const Ipc::IpcMessage& msg);
    void handleGetKadStatus(const Ipc::IpcMessage& msg);
    void handleGetKadStats(const Ipc::IpcMessage& msg);
    void handleGetClientStats(const Ipc::IpcMessage& msg);
    void handleBootstrapKad(const Ipc::IpcMessage& msg);
    /// BtBridge::resumeConnected(), applied to the engine
    void resumeBt();
    void handleImportKadNodes(const Ipc::IpcMessage& msg);
    void handleDisconnectKad(const Ipc::IpcMessage& msg);
    void handleGetKadSearches(const Ipc::IpcMessage& msg);
    void handleGetKadIncoming(const Ipc::IpcMessage& msg);
    void handleGetKadIncomingGraph(const Ipc::IpcMessage& msg);
    void handleGetKadLookupHistory(const Ipc::IpcMessage& msg);
    void handleGetNetworkInfo(const Ipc::IpcMessage& msg);
    void handleTestPorts(const Ipc::IpcMessage& msg);
    void handleGetNetworkInterfaces(const Ipc::IpcMessage& msg);
    void handleRecheckFirewall(const Ipc::IpcMessage& msg);
    void handleSyncLogs(const Ipc::IpcMessage& msg);
    void handleShutdown(const Ipc::IpcMessage& msg);
    void handleReloadIPFilter(const Ipc::IpcMessage& msg);
    void handleGetSchedules(const Ipc::IpcMessage& msg);
    void handleSaveSchedules(const Ipc::IpcMessage& msg);
    void handleScanImportFolder(const Ipc::IpcMessage& msg);
    void handleGetConvertJobs(const Ipc::IpcMessage& msg);
    void handleFindLegacyProfiles(const Ipc::IpcMessage& msg);
    void handleImportLegacyProfile(const Ipc::IpcMessage& msg);
    void handleBackupConfig(const Ipc::IpcMessage& msg);
    void handleInspectConfigBackup(const Ipc::IpcMessage& msg);
    void handleRestoreConfig(const Ipc::IpcMessage& msg);
    void handleGetRestoreResult(const Ipc::IpcMessage& msg);
    void handleRemoveConvertJob(const Ipc::IpcMessage& msg);
    void handleRetryConvertJob(const Ipc::IpcMessage& msg);
    void handleStopDownload(const Ipc::IpcMessage& msg);
    void handleOpenDownloadFile(const Ipc::IpcMessage& msg);
    void handleOpenDownloadFolder(const Ipc::IpcMessage& msg);
    void handleMarkSearchSpam(const Ipc::IpcMessage& msg);
    void handleResetStats(const Ipc::IpcMessage& msg);
    void handleReloadWebTemplate(const Ipc::IpcMessage& msg);
    void handleGetGeoIpStatus(const Ipc::IpcMessage& msg);
    void handleUpdateGeoIpDatabase(const Ipc::IpcMessage& msg);
    void handleLookupHostCountries(const Ipc::IpcMessage& msg);
    void handleRestoreStats(const Ipc::IpcMessage& msg);

    // The only two handlers that answer after their call returns: both wait on a
    // /v1/info round trip. See the QPointer note in the implementation.
    void handleProbeHttpCacheServer(const Ipc::IpcMessage& msg);
    void handleApplyHttpCacheConfig(const Ipc::IpcMessage& msg);
    void handleRenameSharedFile(const Ipc::IpcMessage& msg);
    void handleDeleteSharedFile(const Ipc::IpcMessage& msg);
    void handleUnshareFile(const Ipc::IpcMessage& msg);
    void handleSetFileShared(const Ipc::IpcMessage& msg);
    void handleBrowseDirectory(const Ipc::IpcMessage& msg);
    void handleListFolders(const Ipc::IpcMessage& msg);
    void handleCheckFolders(const Ipc::IpcMessage& msg);
    void handleScanShareFolders(const Ipc::IpcMessage& msg);
    void handleListenIpcAddress(const Ipc::IpcMessage& msg);
    void handleGetSharedDirState(const Ipc::IpcMessage& msg);

    // Download categories (268-270)
    void handleGetCategories(const Ipc::IpcMessage& msg);
    void handleSetCategories(const Ipc::IpcMessage& msg);
    void handleSetCategoryStatus(const Ipc::IpcMessage& msg);

    // Indexers (700-719) — the shared newznab/torznab client
    void handleGetIndexers(const Ipc::IpcMessage& msg);
    void handleSetIndexers(const Ipc::IpcMessage& msg);
    void handleTestIndexer(const Ipc::IpcMessage& msg);
    void handleGetIndexerCaps(const Ipc::IpcMessage& msg);
    void handleStartIndexerSearch(const Ipc::IpcMessage& msg);
    void handleStopIndexerSearch(const Ipc::IpcMessage& msg);
    void handleRemoveIndexerSearch(const Ipc::IpcMessage& msg);
    void handleGrabIndexerResult(const Ipc::IpcMessage& msg);
    void handleGetIndexerFeeds(const Ipc::IpcMessage& msg);
    void handleSetIndexerFeeds(const Ipc::IpcMessage& msg);
    void handlePollIndexerFeedNow(const Ipc::IpcMessage& msg);
    void handleShowIndexerFeed(const Ipc::IpcMessage& msg);
    void handleGetArrFeedStatus(const Ipc::IpcMessage& msg);
    void handlePollArrWanted(const Ipc::IpcMessage& msg);
    void handleInspectIndexerResult(const Ipc::IpcMessage& msg);

    // Usenet (720-799)
    void handleGetNewsServers(const Ipc::IpcMessage& msg);
    void handleGetUsenetStats(const Ipc::IpcMessage& msg);
    void handleSetNewsServers(const Ipc::IpcMessage& msg);
    void handleTestNewsServer(const Ipc::IpcMessage& msg);
    void handleSetNewsServerUsage(const Ipc::IpcMessage& msg);
    void handleGetUsenetQueue(const Ipc::IpcMessage& msg);
    void handleAddNzb(const Ipc::IpcMessage& msg);
    void handleAddNzbUrl(const Ipc::IpcMessage& msg);
    void handleCheckUsenetItem(const Ipc::IpcMessage& msg);
    void handleGetUsenetKnownTypes(const Ipc::IpcMessage& msg);
    void handleGetUsenetItemDetails(const Ipc::IpcMessage& msg);

    /// Reply for every NZB intake path: the item id or the refusal sentence, plus
    /// a UsenetAddOutcome int so the GUI can tell an "already downloaded" it may
    /// ask about from a failure it may not. Also where an IPC add is counted for
    /// the statistics, as @p origin.
    void sendAddNzbResult(int seqId, const QString& itemId, const QString& error,
                          usenet::UsenetAddOutcome outcome, usenet::UsenetAddOrigin origin);
    /// The same reply without counting, for adds UsenetBridge already counted.
    void replyAddNzb(int seqId, const QString& itemId, const QString& error,
                     usenet::UsenetAddOutcome outcome);
    void handleRemoveUsenetItem(const Ipc::IpcMessage& msg);
    void handlePauseUsenetItem(const Ipc::IpcMessage& msg);
    void handleResumeUsenetItem(const Ipc::IpcMessage& msg);
    void handleSetUsenetItemPriority(const Ipc::IpcMessage& msg);
    void handleSetUsenetItemCategory(const Ipc::IpcMessage& msg);
    void handleSetUsenetCategoryStatus(const Ipc::IpcMessage& msg);
    void handleSetUsenetPaused(const Ipc::IpcMessage& msg);
    void handleSetUsenetFilesSkipped(const Ipc::IpcMessage& msg);
    void handleInspectNzb(const Ipc::IpcMessage& msg);
    void handleClearUsenetCompleted(const Ipc::IpcMessage& msg);
    void handleFetchNzbImages(const Ipc::IpcMessage& msg);
    void handleFetchNzbNfo(const Ipc::IpcMessage& msg);
    void handleLookupArchiveContents(const Ipc::IpcMessage& msg);
    void handleDownloadArchiveEntries(const Ipc::IpcMessage& msg);
    void handleSetArchiveEntries(const Ipc::IpcMessage& msg);
    void handleTakeArchiveFromDisk(const Ipc::IpcMessage& msg);
    void handleLocateLocalCopies(const Ipc::IpcMessage& msg);

    // eNode meta search (750-754) — IpcClientHandlerMeta.cpp
    void handleFetchMetaFile(const Ipc::IpcMessage& msg);
    void handleDownloadMetaResult(const Ipc::IpcMessage& msg);
    void handleGetMetaAuthStatus(const Ipc::IpcMessage& msg);
    void handleMetaLogin(const Ipc::IpcMessage& msg);
    void handleMetaLogout(const Ipc::IpcMessage& msg);
    void handleSetUsenetItemPassword(const Ipc::IpcMessage& msg);
    void handleListUsenetArchiveEntries(const Ipc::IpcMessage& msg);
    void handleSetDownloadCategory(const Ipc::IpcMessage& msg);
    void handleGetDownloadDetails(const Ipc::IpcMessage& msg);
    void handlePreviewDownload(const Ipc::IpcMessage& msg);
    void handleRequestClientSharedFiles(const Ipc::IpcMessage& msg);
    void handleRequestSearchPreview(const Ipc::IpcMessage& msg);
    void handleGetClientDetails(const Ipc::IpcMessage& msg);
    void handleGetSharedFileDetails(const Ipc::IpcMessage& msg);
    /// Replies @p details plus sizeOnDisk and, with @p readMedia, the media info read from
    /// @p path on a worker thread; @p size: the whole file's.
    void sendWithMediaInfo(int seqId, const QCborMap& details, const QString& path, uint64 size, bool readMedia);
    void handleGetSearchResultDetails(const Ipc::IpcMessage& msg);
    void handleGetServerState(const Ipc::IpcMessage& msg);
    void handleGetServerMessages(const Ipc::IpcMessage& msg);
    void handleSearchKadNotes(const Ipc::IpcMessage& msg);
    void handleSetFileComment(const Ipc::IpcMessage& msg);
    void handleGetCollectionInfo(const Ipc::IpcMessage& msg);
    void handleSaveCollection(const Ipc::IpcMessage& msg);
    void handleGetKnownFiles(const Ipc::IpcMessage& msg);

    /// Reject @p msg when Kad cannot serve it, using the same wording as the Kad branch of
    /// handleStartSearch so every rejection reads alike in the GUI.
    /// @param requireConnected  true demands a live Kad connection, false only that Kad runs.
    /// @return true when the caller must return without doing any work.
    /// For the details maps: "Search Kad" is offered only while Kad is connected.
    [[nodiscard]] static bool kadIsConnected();
    bool rejectIfKadUnavailable(const Ipc::IpcMessage& msg, bool requireConnected);

    /// Move every category folder that lived inside @p oldIncomingDir along
    /// with it, after the global incoming directory changed. Without this a
    /// user who relocates their downloads finds their categories still writing
    /// into the old tree.
    /// Renumber every feed's download category after the list changed.
    static void remapFeedCategories(const QHash<uint32, uint32>& oldToNew);

    /// @return true when a category folder was moved.
    static bool rebaseCategoryDirs(const QString& oldIncomingDir);

    /// Cancel one download: remember the hash if asked to, stop it, take it out
    /// of the queue and out of the two lists that hold non-owning references to
    /// it, then free it. Shared by CancelDownload and by cancelling a whole
    /// category, because getting this teardown order wrong dangles a pointer in
    /// KnownFileList and crashes the next known.met save.
    void cancelDownloadFile(PartFile* pf);
    /// Result(true) or Error(code, message).
    void sendStatus(const Ipc::IpcMessage& msg, const ops::Status& st);

    // Preference application helpers (split to avoid MSVC C1061 nesting limit)
    static bool applyPreferenceA(const QString& key, const QCborValue& val);
    static bool applyPreferenceNotify(const QString& key, const QCborValue& val);
    static bool applyPreferenceB(const QString& key, const QCborValue& val);
    static bool applyPreferenceC(const QString& key, const QCborValue& val);
    static bool applyPreferenceBt(const QString& key, const QCborValue& val);
    static bool applyPreferenceEd3k(const QString& key, const QCborValue& val);

    /// eD2K friend by hash, else by addr + port (friend added by IP). @p bad: neither key usable.
    [[nodiscard]] static Friend* friendOf(const QString& hash, const QString& addr, int port, bool* bad);
    /// GetIPFilter's answer: the ranges as the dialog lists them.
    void sendIPFilterList(int seqId);

    std::unique_ptr<Ipc::IpcConnection> m_connection;
    bool m_isLocal = true;
    bool m_isTunnel = false;
    QString m_peerKey;   ///< peerKey()
    bool m_handshaked = false;
    bool m_stopped = false;   ///< stopReading()
    bool m_isGui = false;
    bool m_ipFilterHeld = false;   ///< IP Filter dialog open (GetIPFilter hold)
    qint64 m_guiPid = 0;
    QStringList m_guiRelaunch;
    static constexpr qint64 kPreHandshakeInput = 256 * 1024;
    static constexpr int kPreHandshakeMessages = 64;
    static constexpr int kHandshakeTimeoutMs = 30'000;
    static constexpr int kHandshakeWaitsMax = 4;   ///< more timeouts while its input waits here
    int m_handshakeWaits = 0;
    QTimer m_handshakeTimer;
    /// Requests that arrived while theApp.loading and need the file lists.
    Ipc::DeferredRequests m_deferred;
    /// Replayed read seqId -> older identical reads that get a copy of its reply
    QHash<int, std::vector<int>> m_sharedReplies;
    /// NZB downloads this connection has in flight. Bounded so a paste of a
    /// thousand lines cannot turn the daemon into a port scanner — that, rather
    /// than any single fetch, is what makes an operator-supplied URL worth
    /// capping.
    int m_nzbUrlFetchesInFlight = 0;
    static constexpr int kMaxNzbUrlFetches = 4;

    DownloadDelta m_downloadDelta;   ///< GetDownloads with a serial
    RowDelta<QString> m_ed3kDownloadsDelta;   ///< GetEd3kDownloads with a serial
    RowDelta<qint64> m_knownClientsDelta;     ///< GetKnownClients with a serial
    RowDelta<QString> m_usenetDelta;          ///< GetUsenetQueue with a serial
    RowDelta<QString> m_torrentsDelta;        ///< GetTorrents with a serial
    int m_subscriptionMask = Ipc::PushGroupAll;   ///< until the client subscribes
    Ipc::LogFeed m_logFeed;
};

} // namespace eMule
