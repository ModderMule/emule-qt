#pragma once

/// @file ClientListModel.h
/// @brief Table model for the client lists in the Transfer window bottom tabs.
///
/// A single model class serves all 4 tabs (Uploading, Downloading, On Queue,
/// Known Clients) by switching the column set based on the mode.

#include <QByteArray>
#include <QMetaType>
#include <QString>
#include <QStringList>

#include "AbstractTableModel.h"
#include "controls/SortableItems.h"
#include "utils/ClientIcons.h"
#include "utils/ClientIdentity.h"
#include "utils/PowerShareSources.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace eMule {

/// The Obtained Parts bar of one uploading or queued client (MFC DrawUpStatusBar).
struct UpStatusBar {
    int64_t fileSize = 0;                                 ///< 0 = nothing to draw
    int64_t partSize = 0;                                 ///< bytes per part; 0 = PARTSIZE (BT: piece length)
    QByteArray parts;                                     ///< one byte per part, non-zero = peer has it
    std::vector<int> nextParts;                           ///< whole parts about to be sent
    std::vector<std::pair<int64_t, int64_t>> sentRanges;  ///< inclusive byte ranges already sent
    bool greyed = false;                                  ///< slot past the active upload count

    [[nodiscard]] bool operator==(const UpStatusBar&) const = default;
};

/// Which bottom tab this model is configured for.
enum class ClientListMode {
    Uploading,
    Downloading,
    OnQueue,
    KnownClients
};

/// The network of a client row (GetUploads "network"; absent = eD2K). Bt, Usenet, Hoster:
/// the Downloading list's clients of torrent/usenet/hoster jobs joined with ed3k.
enum class ClientNetwork { Ed2k, Ed3k, Bt, Usenet, Hoster, Candidate };

/// Row data for one client displayed in any of the 4 bottom tabs.
struct ClientRow : ClientIdentity {
    QString userName;
    QString software;
    QString fileName;
    QString uploadState;        ///< token, see uploadStateText()
    QString uploadWait;         ///< UpDownClient::uploadWaitToken(): "", "Request", "Ack"
    QString downloadState;
    int64_t transferredUp = 0;
    int64_t transferredDown = 0;
    int64_t sessionUp = 0;
    int64_t sessionDown = 0;
    int64_t askedCount = 0;
    int64_t waitStartTime = 0;  // elapsed wait time in ms (computed daemon-side)
    int partCount = 0;
    int availPartCount = 0;
    int remoteQueueRank = 0;
    int nextPosition = 0;       ///< On Queue: estimated order over eD2K + ed3k (GetUploads nextPos), 0 = none
    int sourceFrom = 0;
    int softwareId = -1;
    uint32_t ip = 0;     ///< eD2K byte order; 0 for an IPv6 peer — prefer addr.
    QString  addr;       ///< Literal address, both families. Empty when unknown.
    QString  cc;         ///< ISO country code from the daemon's GeoLite2 lookup.
    uint16_t port = 0;
    bool isBanned = false;
    bool hasCredit = false;
    bool isFriend = false;
    bool isUrl = false;            ///< HTTP source, not an eD2K client
    ClientNetwork network = ClientNetwork::Ed2k;   ///< ed3k: a node of the ed3k upload queue, no eD2K actions
    /// Bt, Usenet, Hoster, Candidate: not a peer of eD2K or ed3k, no actions but Find
    [[nodiscard]] bool isOtherNetwork() const { return network >= ClientNetwork::Bt; }
    bool anonymous = false;     ///< ed3k: the anonymous node's queue (hops.md §1), no address
    BuddyRole buddy = BuddyRole::None;   ///< Kad buddy / ed3k relay link: second icon
    QString ed3kJoin;           ///< ed3k: "torrent"/"usenet"/"hoster" join of the file, else empty
    bool ed3kProxy = false;     ///< ed3k upload of a hoster proxy stream (hoster icon second)
    bool ed3kNoCredits = false; ///< ... that waits: the buyer's credits are too low for our price
    std::optional<CandidateNet> candidate;   ///< Candidate: a candidate file of that network (#320)
    bool candidateProven = false;
    int candidateSources = -1;  ///< Candidate: its own network's sources; -1: not known
    QStringList ed3kJoins;      ///< ed3k, Known Clients: joins of all the node's files
    bool noViewShared = false;     ///< peer refuses "View Shared Files"
    int64_t upDatarate = 0;       // bytes/sec upload rate
    int64_t downDatarate = 0;     // bytes/sec download rate
    int64_t downloadedTotal = 0;  // credit totals across sessions (0 = no credits)
    int64_t uploadedTotal = 0;
    int64_t uploadStartDelay = 0;  // ms since upload started (0 = not uploading)
    int uploadFilePriority = -1;   // up priority of the upload file (-1 = unknown)
    bool uploadFileAutoPriority = false;
    QString uploadFileHash;        ///< eD2K upload file (md4 hex), empty = none
    QString uploadFilePath;        ///< complete upload file on the core's host, empty for a part file
    bool uploadFilePartial = false;
    int64_t uploadFileSize = 0;               // upload file, for the Ratio columns (0 = none)
    int64_t uploadFileTransferred = 0;        // its bytes sent this session, to anyone
    int64_t uploadFileAllTimeTransferred = 0; // ... and across restarts
    int upPartCount = 0;           // parts client has (upload context, PARTSIZE chunks)
    bool isConnected = false;      // has active socket connection
    int64_t queueRating = 0;       // MFC GetScore(false, false, true)
    int64_t queueScore = 0;        // MFC GetScore(false)
    std::optional<double> scoreRatio;     ///< Known Clients: credit modifier; unset = no credits
    std::optional<double> analyzerScore;  ///< Known Clients: Client Analyzer factor; unset = off or no record
    QString analyzerReasons;              ///< why it is low
    PowerShareSources sources;       ///< of the requested file
    int64_t lastUpRequestDelay = 0;  // ms since the last upload request
    bool hasLowID = false;
    QString natRoute;              // "quic" | "ipv6" when the live link goes around the LowID
    bool addNextConnect = false;   // LowID peer owed the next free slot
    int slotNumber = 0;            // upload slot # (MorphXT), 0 = none
    bool remoteQueueFull = false;
    int kadPort = 0;
    int kadVersion = 0;
    int64_t reqFileSize = 0;       // size of the file we ask this peer for
    QByteArray partMap;            // as SourceRow::partMap, for the Available Parts bar
    UpStatusBar upStatus;

    [[nodiscard]] bool operator==(const ClientRow&) const = default;
};

/// Table model backing the client list tree views in the Transfer panel.
class ClientListModel : public AbstractTableModel<ClientRow> {
    Q_OBJECT

public:
    /// The row's UpStatusBar, for UploadStatusDelegate.
    static constexpr int UpStatusRole = Qt::UserRole + 1;
    /// Per-part source map and file size, for SourcePartsDelegate.
    static constexpr int PartMapRole  = Qt::UserRole + 2;
    static constexpr int FileSizeRole = Qt::UserRole + 3;
    /// bool: the row has Client Details, what their Prev/Next walks over
    static constexpr int DetailsRole = Qt::UserRole + 4;

    explicit ClientListModel(ClientListMode mode, QObject* parent = nullptr);

    [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    [[nodiscard]] QVariant headerData(int section, Qt::Orientation orientation,
                                      int role = Qt::DisplayRole) const override;

    /// Replace all clients with a new snapshot.
    /// Keyed in place, no reset (a reset swallows a double click across a refresh).
    void setClients(std::vector<ClientRow> clients)
    {
        syncRows(std::move(clients), [](const ClientRow& r) -> QString {
            if (r.rowId != 0)
                return r.rowKey();
            return r.userHash + u'|' + r.addr + u':' + QString::number(r.port);
        });
    }

    [[nodiscard]] int clientCount() const { return count(); }
    [[nodiscard]] ClientListMode mode() const { return m_mode; }

    /// The Country column, the one before Shared List.
    [[nodiscard]] int countryColumn() const { return baseColumnCount() - 2; }
    /// Shared List: does the peer allow "View Shared Files". Shown only with
    /// "Show more controls".
    [[nodiscard]] int sharedListColumn() const { return baseColumnCount() - 1; }
    /// Columns that exist only with "Show more controls".
    [[nodiscard]] std::vector<int> extColumns() const;
    /// Columns hidden on a fresh layout.
    [[nodiscard]] std::vector<int> defaultHiddenColumns() const;
    /// Networks column (Uploading, On Queue), -1 in the other modes.
    [[nodiscard]] int networksColumn() const;
    [[nodiscard]] const ClientRow* clientAt(int row) const { return rowAt(row); }

protected:
    [[nodiscard]] int columnCountValue() const override;

private:
    /// Uploading and On Queue append Uploaded, Downloaded, Ratio, Session Ratio
    /// after Shared List, so saved layouts keep their indices. Uploading adds Slot.
    /// Then Software (MorphXT's client software column), shown without ext controls.
    /// Then Networks (#261 icons), and On Queue's Position: the estimated order over both
    /// networks' queues, and PowerShare's source counts of the requested file. Known Clients has only the two score factors of Client Details.
    enum ExtraColumn { ExtraUploaded = 0, ExtraDownloaded, ExtraRatio, ExtraSessionRatio, ExtraSlot, ExtraSoftware,
                       ExtraNetworks, ExtraPosition, ExtraModifier, ExtraAnalyzer,
                       // in PowerShareSources' order
                       ExtraCompleteEstimate, ExtraLocalComplete, ExtraServerComplete, ExtraKadSources,
                       ExtraEd3kSources };

    /// Columns up to and including Shared List.
    [[nodiscard]] int baseColumnCount() const;
    /// Columns after Shared List in this mode.
    [[nodiscard]] int extraColumnCount() const;
    /// The ExtraColumns of this mode, in column order.
    [[nodiscard]] std::span<const int> extraKinds() const;
    /// The ExtraColumn at offset @p extra after Shared List (On Queue has no Slot,
    /// Uploading no Position).
    [[nodiscard]] int extraKind(int extra) const;
    [[nodiscard]] QVariant extraData(const ClientRow& c, int extra, int role) const;
    [[nodiscard]] QVariant displayData(const ClientRow& c, int column) const;
    [[nodiscard]] QVariant sortData(const ClientRow& c, int column) const;
    [[nodiscard]] QVariant headerLabel(int column) const;
    /// "Low ID", plus the NAT-T route of the live link ("Low ID, QUIC")
    [[nodiscard]] static QString lowIdText(const ClientRow& c);

    ClientListMode m_mode;
};

/// Sort proxy of a client list, with the network filter of the row above the top list.
class ClientFilterProxy : public SortValueProxy {
    Q_OBJECT

public:
    /// Persisted in UiState: append only.
    enum NetworkFilter : int { AllNetworks = 0, Ed2kClients, Ed3kClients, TorrentClients, UsenetClients,
                               NetworkFilterCount };

    using SortValueProxy::SortValueProxy;

    void setNetworkFilter(int filter);
    [[nodiscard]] int networkFilter() const { return m_network; }
    /// Networks column rules: an ed3k node of a torrent/usenet join counts for both.
    [[nodiscard]] static bool matchesNetwork(const ClientRow& row, int filter);
    /// Rows per filter, whatever filter is set.
    [[nodiscard]] std::array<int, NetworkFilterCount> networkCounts() const;
    /// Localized button text, without the count.
    [[nodiscard]] static QString networkFilterName(int filter);

protected:
    [[nodiscard]] bool filterAcceptsRow(int sourceRow, const QModelIndex& sourceParent) const override;

private:
    int m_network = AllNetworks;
};

} // namespace eMule

Q_DECLARE_METATYPE(eMule::UpStatusBar)
