#include "pch.h"
/// @file ClientListModel.cpp
/// @brief Table model for client lists — implementation.

#include "controls/ClientListModel.h"

#include "client/ClientStateDefs.h"
#include "prefs/Preferences.h"
#include "utils/AddressSortKey.h"
#include "utils/ClientIcons.h"
#include "utils/ClientStateText.h"
#include "utils/CountryFlags.h"
#include "utils/PriorityText.h"
#include "utils/StringUtils.h"

#include <QColor>

#include <array>
#include <climits>
#include <span>
#include <utility>

namespace eMule {

namespace {

/// Client lists leave a zero byte count / idle rate blank rather than "0 Bytes".
QString sizeCell(int64_t bytes)
{
    return bytes > 0 ? formatByteSize(bytes) : QString{};
}

QString rateCell(int64_t bytesPerSec)
{
    return bytesPerSec > 0 ? formatByteRate(bytesPerSec) : QString{};
}

/// The session figure, with the credit total in brackets when it is larger
/// (MFC DownloadClientsCtrl.cpp:187-198).
QString sessionWithTotal(int64_t session, int64_t total)
{
    if (total <= session)
        return sizeCell(session);
    return QStringLiteral("%1 (%2)").arg(formatByteSize(session), formatByteSize(total));
}

/// Elapsed milliseconds as MFC CastSecondsToHM shows them.
QString hmCell(int64_t ms)
{
    return formatSecondsHM(ms / 1000);
}

/// SourceFrom enum to display string.
///
/// The daemon sends the raw core value — CborSerializers.h pushes
/// static_cast<int>(client->sourceFrom()) — so these cases must track SourceFrom
/// (ClientStateDefs.h) exactly. This table used to start at "None" and was shifted one
/// position off the enum, mislabelling every source in the panel.
QString sourceFromStr(int sf)
{
    switch (sf) {
    case 0:  return QObject::tr("Server");        // SourceFrom::Server
    case 1:  return QObject::tr("Kad");           // SourceFrom::Kademlia
    case 2:  return QObject::tr("Source Exch.");  // SourceFrom::SourceExchange
    case 3:  return QObject::tr("Passive");       // SourceFrom::Passive
    case 4:  return QObject::tr("Link");          // SourceFrom::Link
    case 7:  return QObject::tr("SLS");           // SourceFrom::SLS (saved source list)
    case 8:  return QObject::tr("HTTP Cache");    // SourceFrom::HttpCache
    default: return QStringLiteral("?");
    }
}

// Column counts per mode (matching MFC screenshots), each +1 for MorphXT's Country
// and +1 for Shared List (report #11; appended so saved layouts still restore)
constexpr int UploadingColCount    = 10; // +Upload Time
constexpr int DownloadingColCount  = 10; // two Transfer columns
constexpr int OnQueueColCount      = 12; // File Pri, Rating, Score, Asked, Last Seen, Entered Queue, Banned, Obtained Parts
constexpr int KnownClientsColCount = 10; // +Connected

// columns after Shared List, in saved-layout order (appended only)
constexpr std::array kUploadingExtras{0, 1, 2, 3, 4, 5, 6, 10, 11, 12, 13, 14};   // ... Slot, Software, Networks, source counts
constexpr std::array kOnQueueExtras{0, 1, 2, 3, 5, 6, 7, 10, 11, 12, 13, 14};     // no Slot; + Position
constexpr std::array kKnownClientsExtras{8, 9};               // DL/UP Modifier, Client Analyzer

/// The networks of a client row's peer, as the Transfers Networks column draws them (#261):
/// an ed3k node also shows the network its file is joined with.
QList<TransferNet> clientNetworks(const ClientRow& c)
{
    switch (c.network) {
    case ClientNetwork::Ed2k:   return {TransferNet::Ed2k};
    case ClientNetwork::Bt:     return {TransferNet::Torrent};
    case ClientNetwork::Usenet: return {TransferNet::Usenet};
    case ClientNetwork::Hoster: return {TransferNet::Hoster};
    case ClientNetwork::Ed3k:   break;
    }
    QList<TransferNet> nets{c.anonymous ? TransferNet::Ed3kAnon : TransferNet::Ed3k};
    const auto add = [&nets](const QString& tag) {
        if (const auto joined = transferNetOf(ed3kJoinOf(tag)); joined && !nets.contains(*joined))
            nets << *joined;
    };
    add(c.ed3kJoin);
    for (const QString& tag : c.ed3kJoins)
        add(tag);
    if (c.ed3kProxy && !nets.contains(TransferNet::Hoster))
        nets << TransferNet::Hoster;
    return nets;
}

} // anonymous namespace

ClientListModel::ClientListModel(ClientListMode mode, QObject* parent)
    : AbstractTableModel<ClientRow>(parent)
    , m_mode(mode)
{
    connect(&m_resolver, &HostnameResolver::resolved, this, &ClientListModel::hostnameChanged);
}

bool ClientListModel::canResolveHostname(const ClientRow& client) const
{
    return hostnameCandidate(client) && HostnameResolver::isResolvable(client.addr)
        && !m_resolver.isKnown(client.addr);
}

void ClientListModel::setResolveHostnames(bool enabled)
{
    if (m_resolver.enabled() == enabled)
        return;
    m_resolver.setEnabled(enabled);
    refreshHostnames();
    emit headerDataChanged(Qt::Horizontal, peerIpColumn(), peerIpColumn());
    if (clientCount() > 0)
        emit dataChanged(index(0, peerIpColumn()), index(clientCount() - 1, peerIpColumn()),
                         {Qt::DisplayRole, Qt::ToolTipRole, Qt::UserRole});
}

std::vector<int> ClientListModel::extColumns() const
{
    std::vector<int> cols{sharedListColumn()};
    for (int i = 0; i < extraColumnCount(); ++i)
        if (const int kind = extraKind(i);   // Software, Networks, Position: always
            kind < ExtraSoftware || kind >= ExtraModifier)
            cols.push_back(baseColumnCount() + i);
    return cols;
}

std::vector<int> ClientListModel::defaultHiddenColumns() const
{
    std::vector<int> cols = extColumns();
    // Slot, DL/UP Modifier, Client Analyzer, Complete Sources (PowerShare) show with ext controls
    std::erase_if(cols, [this](int col) {
        const int kind = extraKind(col - baseColumnCount());
        return kind == ExtraSlot || kind == ExtraModifier || kind == ExtraAnalyzer
            || kind == ExtraCompleteEstimate;
    });
    cols.push_back(countryColumn());
    return cols;
}

int ClientListModel::networksColumn() const
{
    for (int i = 0; i < extraColumnCount(); ++i)
        if (extraKind(i) == ExtraNetworks)
            return baseColumnCount() + i;
    return -1;
}

int ClientListModel::columnCountValue() const
{
    return peerIpColumn() + 1;
}

QVariant ClientListModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() >= static_cast<int>(m_rows.size()))
        return {};

    const auto& c = m_rows[static_cast<size_t>(index.row())];
    if (index.column() == peerIpColumn()) {
        // These rows carry a service hostname, not a peer IP address.
        if (c.isUrl || c.network == ClientNetwork::Usenet || c.network == ClientNetwork::Hoster)
            return {};
        if (role == Qt::DisplayRole || role == Qt::ToolTipRole) {
            if (c.anonymous)
                return tr("Hidden");
            if (c.addr.isEmpty())
                return tr("Unknown");
            return role == Qt::DisplayRole ? m_resolver.endpointText(c.addr, c.port)
                                           : m_resolver.toolTip(c.addr, c.port);
        }
        if (role == Qt::UserRole)
            return c.anonymous ? QString() : m_resolver.displayText(c.addr, addressSortKey(c.addr, c.port));
        return {};
    }
    if (index.column() >= baseColumnCount())
        return extraData(c, index.column() - baseColumnCount(), role);

    // MFC's LVCFMT_RIGHT columns: UploadListCtrl.cpp:77-78, DownloadClientsCtrl.cpp:66-69,
    // ClientListCtrl.cpp:66,68. The queue list has none.
    if (role == Qt::TextAlignmentRole) {
        const int col = index.column();
        const bool right = (m_mode == ClientListMode::Uploading && (col == 2 || col == 3))
                        || (m_mode == ClientListMode::Downloading && (col == 3 || col == 5 || col == 6))
                        || (m_mode == ClientListMode::KnownClients && (col == 2 || col == 4));
        return right ? static_cast<int>(Qt::AlignRight | Qt::AlignVCenter) : static_cast<int>(Qt::AlignLeft | Qt::AlignVCenter);
    }

    const bool isCountry = index.column() == countryColumn();

    // ed3k upload queue rows: the place instead of a score
    if (c.network == ClientNetwork::Ed3k && role == Qt::DisplayRole) {
        // was: "name (ed3k)" / "anonymous (ed3k)"; now the Networks column (#261)
        if (index.column() == 0)
            return c.anonymous ? tr("anonymous") : clientNameText(c.userName);
        if (m_mode == ClientListMode::OnQueue && index.column() == 4)
            return c.remoteQueueRank > 0 ? tr("place %1").arg(c.remoteQueueRank) : QString();
        // was: sourceFrom -1 → "?"; the network instead, as BT/Usenet/Hoster rows
        if (m_mode == ClientListMode::Downloading && index.column() == 7)
            return c.isUrl ? QStringLiteral("HTTP") : QStringLiteral("ed3k");
    }
    if (c.network == ClientNetwork::Ed3k && role == Qt::UserRole && m_mode == ClientListMode::Downloading
        && index.column() == 7)
        return 100;   // after eD2K's source types, before the other networks (100 + Ed3kJoin)

    // BitTorrent peers, news servers, hosters of a job joined with ed3k: their network's icon,
    // its name as the source type
    const Ed3kJoin other = c.network == ClientNetwork::Bt       ? Ed3kJoin::Torrent
                           : c.network == ClientNetwork::Usenet ? Ed3kJoin::Usenet
                           : c.network == ClientNetwork::Hoster ? Ed3kJoin::Hoster
                                                                : Ed3kJoin::None;
    if (other != Ed3kJoin::None) {
        if (role == Qt::DecorationRole && index.column() == 0)
            return CountryFlags::withFlag(networkClientIcon(other), c.cc);
        if (role == Qt::ToolTipRole && index.column() == 0)
            return c.cc.isEmpty() ? networkName(other) : networkName(other) + u'\n' + CountryFlags::tooltip(c.cc);
        if (m_mode == ClientListMode::Downloading && index.column() == 7 && role == Qt::DisplayRole)
            return networkName(other);
        if (m_mode == ClientListMode::Downloading && index.column() == 7 && role == Qt::UserRole)
            return 100 + static_cast<int>(other);   // after eD2K's source types
        if (role == FileSizeRole)
            return QVariant::fromValue(qint64(0));
    }

    if (index.column() == sharedListColumn()) {
        if (c.isUrl || c.network != ClientNetwork::Ed2k)
            return {};   // HTTP source / ed3k node, no eD2K shared list
        if (role == Qt::DisplayRole)
            return c.noViewShared ? tr("No") : tr("Yes");
        if (role == Qt::UserRole)
            return c.noViewShared ? 0 : 1;
    }

    if (role == Qt::DisplayRole)
        return isCountry ? QVariant(CountryFlags::columnText(c.cc)) : displayData(c, index.column());

    if (role == Qt::UserRole)
        return isCountry ? QVariant(CountryFlags::sortKey(c.cc)) : sortData(c, index.column());

    if (role == UpStatusRole)
        return QVariant::fromValue(c.upStatus);

    if (role == PartMapRole)
        return c.partMap;

    // ed3k: 4 MiB pieces, not PARTSIZE slices: drawn as equal slices
    if (role == FileSizeRole)
        return QVariant::fromValue(c.network == ClientNetwork::Ed3k ? qint64(0) : qint64(c.reqFileSize));

    if (role == Qt::DecorationRole && index.column() == 0) {
        QIcon icon = c.network == ClientNetwork::Ed3k ? ed3kClientIcon(c.anonymous, ed3kJoinOf(c.ed3kJoin))
                                                      : clientSoftwareIcon(c.softwareId, c.hasCredit, c.isFriend);
        // hoster proxy: we fetch from the hoster for this node
        if (c.network == ClientNetwork::Ed3k && c.ed3kProxy)
            icon = iconPair(icon, networkClientIcon(Ed3kJoin::Hoster));
        return CountryFlags::withFlag(withBuddyIcon(icon, c.buddy), c.cc);
    }

    if (role == Qt::ToolTipRole && index.column() == 0 && c.network == ClientNetwork::Ed3k) {
        QString net = ed3kNetworkText(c.anonymous, ed3kJoinOf(c.ed3kJoin));
        if (c.ed3kProxy)
            net += u'\n' + tr("Hoster proxy: we fetch this file from its hoster for this node");
        if (c.buddy != BuddyRole::None)
            net += u'\n' + buddyText(c.buddy, true);
        return c.cc.isEmpty() ? net : net + u'\n' + CountryFlags::tooltip(c.cc);
    }
    if (role == Qt::ToolTipRole && index.column() == 0 && c.buddy != BuddyRole::None) {
        const QString text = buddyText(c.buddy, false);
        return c.cc.isEmpty() ? text : text + u'\n' + CountryFlags::tooltip(c.cc);
    }
    if (role == Qt::ToolTipRole && (index.column() == 0 || isCountry) && !c.cc.isEmpty())
        return CountryFlags::tooltip(c.cc);

    // Same teal the downloads list uses for an HTTP Cache source, so the two
    // halves of the feature read the same way. MFC gave PeerCache its own bar
    // for exactly this reason.
    if (role == Qt::ForegroundRole
        && c.sourceFrom == static_cast<int>(SourceFrom::HttpCache))
        return QColor(0x00, 0x99, 0x99);

    return {};
}

QVariant ClientListModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation == Qt::Horizontal && role == Qt::ToolTipRole && section >= baseColumnCount()) {
        const int kind = extraKind(section - baseColumnCount());
        switch (kind) {
        case ExtraModifier:
            return tr("Credit modifier (1 to 10) from what the client uploaded to us; it multiplies its queue score.");
        case ExtraAnalyzer:
            return tr("Client Analyzer factor from the client's behaviour; it multiplies its queue score. "
                      "Empty while the Client Analyzer is off or has no record of the client.");
        default:
            if (const QString help = PowerShareSources::help(kind - ExtraCompleteEstimate); !help.isEmpty())
                return help;
            return {};
        }
    }
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return {};
    if (section == peerIpColumn())
        return m_resolver.enabled() ? tr("Hostname / IP") : tr("Peer IP");
    if (section == countryColumn())
        return tr("Country");
    if (section == sharedListColumn())
        return tr("Shared List");
    if (section < baseColumnCount())
        return headerLabel(section);
    switch (extraKind(section - baseColumnCount())) {
    case ExtraUploaded:     return tr("Uploaded");
    case ExtraDownloaded:   return tr("Downloaded");
    case ExtraRatio:        return tr("Ratio");
    case ExtraSessionRatio: return tr("Session Ratio");
    case ExtraSlot:         return tr("Slot #");
    case ExtraSoftware:     return tr("Software");
    case ExtraNetworks:     return tr("Networks");
    case ExtraPosition:     return tr("Position");
    case ExtraModifier:     return tr("DL/UP Modifier");    // as in Client Details
    case ExtraAnalyzer:     return tr("Client Analyzer");
    case ExtraCompleteEstimate:
    case ExtraLocalComplete:
    case ExtraServerComplete:
    case ExtraKadSources:
    case ExtraEd3kSources:
        return PowerShareSources::title(extraKind(section - baseColumnCount()) - ExtraCompleteEstimate);
    default:                return {};
    }
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

int ClientListModel::baseColumnCount() const
{
    switch (m_mode) {
    case ClientListMode::Uploading:    return UploadingColCount;
    case ClientListMode::Downloading:  return DownloadingColCount;
    case ClientListMode::OnQueue:      return OnQueueColCount;
    case ClientListMode::KnownClients: return KnownClientsColCount;
    }
    return 0;
}

int ClientListModel::extraColumnCount() const
{
    return int(extraKinds().size());
}

std::span<const int> ClientListModel::extraKinds() const
{
    switch (m_mode) {
    case ClientListMode::Uploading:    return kUploadingExtras;
    case ClientListMode::OnQueue:      return kOnQueueExtras;
    case ClientListMode::KnownClients: return kKnownClientsExtras;
    case ClientListMode::Downloading:  break;
    }
    return {};
}

int ClientListModel::extraKind(int extra) const
{
    const std::span<const int> kinds = extraKinds();
    return extra >= 0 && std::cmp_less(extra, kinds.size()) ? kinds[size_t(extra)] : -1;
}

QVariant ClientListModel::extraData(const ClientRow& c, int extraIndex, int role) const
{
    const int extra = extraKind(extraIndex);
    if (role == Qt::TextAlignmentRole)
        return static_cast<int>((extra == ExtraSoftware || extra == ExtraNetworks ? Qt::AlignLeft : Qt::AlignRight)
                                | Qt::AlignVCenter);

    // #261: the peer's network as icons; names in tooltip and sort
    if (extra == ExtraNetworks) {
        switch (role) {
        case Qt::DecorationRole: return transferNetsIcon(clientNetworks(c));
        case Qt::ToolTipRole:
        case Qt::UserRole:       return transferNetsText(clientNetworks(c));
        default:                 return {};
        }
    }
    // an estimate: each queue moves by the slots it holds (daemon mergedQueuePositions)
    if (extra == ExtraPosition && role == Qt::ToolTipRole)
        return tr("Estimated order over the eD2K and ed3k upload queues; 1 = next to get a slot");

    if (extra == ExtraAnalyzer && role == Qt::ToolTipRole)
        return c.analyzerReasons;   // why it is below 1
    // taken off Kad's and ed3k's count
    const int source = extra - ExtraCompleteEstimate;
    if (source >= 0 && role == Qt::ToolTipRole)
        return c.sources.tip(source);

    // Uploaded / Downloaded: the peer's credit totals, kept across restarts in clients.met.
    // Ratio columns: the upload file's bytes sent to anyone, per file size (eMuleAI).
    if (role == Qt::DisplayRole) {
        switch (extra) {
        case ExtraUploaded:     return sizeCell(c.uploadedTotal);
        case ExtraDownloaded:   return sizeCell(c.downloadedTotal);
        case ExtraRatio:        return formatShareRatio(c.uploadFileAllTimeTransferred, c.uploadFileSize);
        case ExtraSessionRatio: return formatShareRatio(c.uploadFileTransferred, c.uploadFileSize);
        case ExtraSlot:         return c.slotNumber > 0 ? QString::number(c.slotNumber) : QString{};
        case ExtraSoftware:     return c.software.isEmpty() ? tr("Unknown") : c.software;
        case ExtraPosition:     return c.nextPosition > 0 ? QString::number(c.nextPosition) : QString{};
        case ExtraModifier:     return c.scoreRatio ? QString::number(*c.scoreRatio, 'f', 1) : QString{};
        case ExtraAnalyzer:     return c.analyzerScore ? QString::number(*c.analyzerScore, 'f', 2) : QString{};
        default:                return source >= 0 ? c.sources.text(source) : QVariant{};
        }
    }
    if (role == Qt::UserRole) {
        switch (extra) {
        case ExtraUploaded:     return QVariant::fromValue(c.uploadedTotal);
        case ExtraDownloaded:   return QVariant::fromValue(c.downloadedTotal);
        case ExtraRatio:        return shareRatio(c.uploadFileAllTimeTransferred, c.uploadFileSize);
        case ExtraSessionRatio: return shareRatio(c.uploadFileTransferred, c.uploadFileSize);
        case ExtraSlot:         return c.slotNumber;
        case ExtraSoftware:     return c.software;
        case ExtraPosition:     return c.nextPosition > 0 ? c.nextPosition : INT_MAX;   // unknown last
        case ExtraModifier:     return c.scoreRatio.value_or(-1);
        case ExtraAnalyzer:     return c.analyzerScore.value_or(-1);
        default:                return source >= 0 ? c.sources.key(source) : QVariant{};
        }
    }
    return {};
}

QVariant ClientListModel::displayData(const ClientRow& c, int column) const
{
    switch (m_mode) {
    case ClientListMode::Uploading:
        // MFC: User Name, File, Speed, Transferred, Waited, Upload Time, Status, Obtained Parts
        switch (column) {
        case 0: return clientNameText(c.userName);
        case 1: return c.fileName;
        case 2: return rateCell(c.upDatarate);
        // This slot's bytes, with the credit total in brackets as in the Downloading list.
        // Diverges on purpose (issue #51): MFC's UploadListCtrl.cpp:200-203 brackets the
        // slot's file payload instead, which reads as the same number twice.
        case 3: return sessionWithTotal(c.sessionUp, c.uploadedTotal);
        // MFC UploadListCtrl.cpp:205-213
        case 4: {
            const QString lowId = lowIdText(c);
            return lowId.isEmpty() ? hmCell(c.waitStartTime)
                                   : QStringLiteral("%1 (%2)").arg(hmCell(c.waitStartTime), lowId);
        }
        case 5: return hmCell(c.uploadStartDelay);
        case 6: return uploadStateText(c.uploadState, thePrefs.showExtControls() ? c.uploadWait : QString{});
        case 7: return {};   // UploadStatusDelegate draws the bar
        default: return {};
        }

    case ClientListMode::Downloading:
        // MFC: User Name, Software, File, Speed, Available Parts, Transferred Down, Transferred Up, Source Type
        switch (column) {
        case 0: return clientNameText(c.userName);
        case 1: return c.software;
        case 2: return c.fileName;
        case 3: return rateCell(c.downDatarate);
        case 4: return {};   // SourcePartsDelegate draws the bar
        case 5: return sessionWithTotal(c.sessionDown, c.downloadedTotal);
        case 6: return sessionWithTotal(c.sessionUp, c.uploadedTotal);
        case 7: return sourceFromStr(c.sourceFrom);
        default: return {};
        }

    case ClientListMode::OnQueue:
        // MFC: User Name, File, File Priority, Rating, Score, Asked, Last Seen, Entered Queue, Banned, Obtained Parts
        // (QueueListCtrl.cpp:185-260)
        switch (column) {
        case 0: return clientNameText(c.userName);
        case 1: return c.fileName;
        case 2: return c.uploadFilePriority >= 0
                     ? uploadPriorityText(c.uploadFilePriority, c.uploadFileAutoPriority) : QString{};
        case 3: return QString::number(c.queueRating);
        case 4: {
            if (c.hasLowID && c.addNextConnect)
                return QStringLiteral("%1 ****").arg(c.queueScore);
            const QString lowId = lowIdText(c);
            return lowId.isEmpty() ? QString::number(c.queueScore)
                                   : QStringLiteral("%1 (%2)").arg(QString::number(c.queueScore), lowId);
        }
        case 5: return QString::number(c.askedCount);
        case 6: return hmCell(c.lastUpRequestDelay);
        case 7: return hmCell(c.waitStartTime);
        case 8: return c.isBanned ? tr("Yes") : tr("No");
        case 9: return {};   // UploadStatusDelegate draws the bar
        default: return {};
        }

    case ClientListMode::KnownClients:
        // MFC: User Name, Upload Status, Transferred Up, Download Status, Transferred Down, Software, Connected, Hash
        // (ClientListCtrl.cpp:166-200); the two byte columns are the credit totals.
        switch (column) {
        case 0: return clientNameText(c.userName);
        case 1: return uploadStateText(c.uploadState, thePrefs.showExtControls() ? c.uploadWait : QString{});
        case 2: return sizeCell(c.uploadedTotal);
        case 3: return downloadStateText(c.downloadState, c.remoteQueueFull);
        case 4: return sizeCell(c.downloadedTotal);
        case 5: return c.software.isEmpty() ? tr("Unknown") : c.software;
        case 6: return c.isConnected ? tr("Yes") : tr("No");
        case 7: return c.network == ClientNetwork::Ed3k ? c.userHash.section(u':', -1) : c.userHash;   // node ID
        default: return {};
        }
    }

    return {};
}

QVariant ClientListModel::sortData(const ClientRow& c, int column) const
{
    switch (m_mode) {
    case ClientListMode::Uploading:
        switch (column) {
        case 0: return c.userName;
        case 1: return c.fileName;
        case 2: return QVariant::fromValue(c.upDatarate);
        case 3: return QVariant::fromValue(c.sessionUp);
        case 4: return QVariant::fromValue(c.waitStartTime);
        case 5: return QVariant::fromValue(c.uploadStartDelay);
        case 6: return uploadStateRank(c.uploadState);   // by state, as MFC
        case 7: return c.upPartCount;
        default: return {};
        }

    case ClientListMode::Downloading:
        switch (column) {
        case 0: return c.userName;
        case 1: return c.software;
        case 2: return c.fileName;
        case 3: return QVariant::fromValue(c.downDatarate);
        case 4: return c.availPartCount;
        case 5: return QVariant::fromValue(c.sessionDown);
        case 6: return QVariant::fromValue(c.sessionUp);
        case 7: return c.sourceFrom;
        default: return {};
        }

    case ClientListMode::OnQueue:
        switch (column) {
        case 0: return c.userName;
        case 1: return c.fileName;
        // MFC SortProc (QueueListCtrl.cpp:340-367): Very Low (4) ranks below Low; the two
        // times sort by timestamp, i.e. the longest ago first.
        case 2: return c.uploadFilePriority < 0 ? -2 : (c.uploadFilePriority == 4 ? -1 : c.uploadFilePriority);
        case 3: return QVariant::fromValue(c.queueRating);
        case 4: return QVariant::fromValue(c.queueScore);
        case 5: return QVariant::fromValue(c.askedCount);
        case 6: return QVariant::fromValue(-c.lastUpRequestDelay);
        case 7: return QVariant::fromValue(-c.waitStartTime);
        case 8: return c.isBanned ? 1 : 0;
        case 9: return c.upPartCount;
        default: return {};
        }

    case ClientListMode::KnownClients:
        switch (column) {
        case 0: return c.userName;
        case 1: return uploadStateRank(c.uploadState);
        case 2: return QVariant::fromValue(c.uploadedTotal);
        case 3: return c.downloadState;
        case 4: return QVariant::fromValue(c.downloadedTotal);
        case 5: return c.software;
        case 6: return c.isConnected ? 1 : 0;
        case 7: return c.userHash;
        default: return {};
        }
    }

    return {};
}

QVariant ClientListModel::headerLabel(int column) const
{
    switch (m_mode) {
    case ClientListMode::Uploading:
        switch (column) {
        case 0: return tr("User Name");
        case 1: return tr("File");
        case 2: return tr("Speed");
        case 3: return tr("Transferred");
        case 4: return tr("Waited");
        case 5: return tr("Upload Time");
        case 6: return tr("Status");
        case 7: return tr("Obtained Parts");
        default: return {};
        }

    case ClientListMode::Downloading:
        switch (column) {
        case 0: return tr("User Name");
        case 1: return tr("Software");
        case 2: return tr("File");
        case 3: return tr("Speed");
        case 4: return tr("Available Parts");
        case 5: return tr("Transferred Down");
        case 6: return tr("Transferred Up");
        case 7: return tr("Source Type");
        default: return {};
        }

    case ClientListMode::OnQueue:
        switch (column) {
        case 0: return tr("User Name");
        case 1: return tr("File");
        case 2: return tr("File Priority");
        case 3: return tr("Rating");
        case 4: return tr("Score");
        case 5: return tr("Asked");
        case 6: return tr("Last Seen");
        case 7: return tr("Entered Queue");
        case 8: return tr("Banned");
        case 9: return tr("Obtained Parts");
        default: return {};
        }

    case ClientListMode::KnownClients:
        switch (column) {
        case 0: return tr("User Name");
        case 1: return tr("Upload Status");
        case 2: return tr("Transferred Up");
        case 3: return tr("Download Status");
        case 4: return tr("Transferred Down");
        case 5: return tr("Software");
        case 6: return tr("Connected");
        case 7: return tr("Hash");
        default: return {};
        }
    }

    return {};
}

QString ClientListModel::lowIdText(const ClientRow& c)
{
    QString route;
    if (c.natRoute == QLatin1String("quic"))
        route = tr("QUIC");
    else if (c.natRoute == QLatin1String("ipv6"))
        route = tr("IPv6");
    if (!c.hasLowID)
        return route;
    return route.isEmpty() ? tr("Low ID") : tr("Low ID, %1").arg(route);
}

// ---------------------------------------------------------------------------
// private: hostnames
// ---------------------------------------------------------------------------

bool ClientListModel::hostnameCandidate(const ClientRow& client)
{
    return !client.anonymous && !client.isUrl
        && client.network != ClientNetwork::Usenet && client.network != ClientNetwork::Hoster;
}

void ClientListModel::refreshHostnames()
{
    // Results stay while listed, failures too: no lookup again on every poll
    QSet<QString> listed;
    QStringList candidates;
    for (const auto& client : m_rows) {
        listed.insert(client.addr);
        if (hostnameCandidate(client))
            candidates.append(client.addr);
    }
    m_resolver.sync(listed, candidates);
}

void ClientListModel::hostnameChanged(const QString& address)
{
    // Polling may reorder or remove peers while DNS is in flight
    for (int row = 0; row < clientCount(); ++row) {
        if (m_rows[size_t(row)].addr == address)
            emit dataChanged(index(row, peerIpColumn()), index(row, peerIpColumn()),
                             {Qt::DisplayRole, Qt::ToolTipRole, Qt::UserRole});
    }
}

void ClientFilterProxy::setNetworkFilter(int filter)
{
    if (filter == m_network)
        return;
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    beginFilterChange();
    m_network = filter;
    endFilterChange();
#else
    m_network = filter;
    invalidateFilter();
#endif
}

bool ClientFilterProxy::matchesNetwork(const ClientRow& row, int filter)
{
    switch (filter) {
    case Ed2kClients:    return row.network == ClientNetwork::Ed2k;
    case Ed3kClients:    return row.network == ClientNetwork::Ed3k;
    case TorrentClients: return clientNetworks(row).contains(TransferNet::Torrent);
    case UsenetClients:  return clientNetworks(row).contains(TransferNet::Usenet);
    default:             return true;
    }
}

std::array<int, ClientFilterProxy::NetworkFilterCount> ClientFilterProxy::networkCounts() const
{
    std::array<int, NetworkFilterCount> counts{};
    const auto* model = qobject_cast<const ClientListModel*>(sourceModel());
    for (int i = 0; model && i < model->clientCount(); ++i)
        for (int f = 0; f < NetworkFilterCount; ++f)
            if (matchesNetwork(*model->clientAt(i), f))
                ++counts[static_cast<std::size_t>(f)];
    return counts;
}

QString ClientFilterProxy::networkFilterName(int filter)
{
    switch (filter) {
    case Ed2kClients:    return QStringLiteral("eD2K");
    case Ed3kClients:    return QStringLiteral("ed3k");
    case TorrentClients: return tr("Torrent");
    case UsenetClients:  return tr("Usenet");
    default:             return tr("All");
    }
}

bool ClientFilterProxy::filterAcceptsRow(int sourceRow, const QModelIndex& /*sourceParent*/) const
{
    if (m_network == AllNetworks)
        return true;
    const auto* model = qobject_cast<const ClientListModel*>(sourceModel());
    const ClientRow* row = model ? model->clientAt(sourceRow) : nullptr;
    return !row || matchesNetwork(*row, m_network);
}

} // namespace eMule
