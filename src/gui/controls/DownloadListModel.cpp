#include "pch.h"
/// @file DownloadListModel.cpp
/// @brief Tree model for the downloads list — implementation.

#include "controls/DownloadListModel.h"
#include "controls/ChangedRows.h"
#include "controls/ConfidenceStyle.h"

#include "app/SkinIcons.h"
#include "client/ClientStateDefs.h"
#include "prefs/Preferences.h"

#include "utils/CandidateName.h"
#include "utils/ClientIcons.h"
#include "utils/ClientStateText.h"
#include "utils/CountryFlags.h"
#include "utils/Ed3kKeyText.h"
#include "utils/CompleteSourcesText.h"
#include "utils/FileTypeNames.h"
#include "utils/FileTypeText.h"
#include "utils/Opcodes.h"
#include "utils/OtherFunctions.h"
#include "utils/PriorityText.h"
#include "utils/RatingIcons.h"
#include "utils/SlowReasonText.h"
#include "utils/StringUtils.h"
#include "utils/ArgStr.h"

#include <QDir>
#include <QColor>
#include <QFont>
#include <QFileInfo>
#include <QDateTime>
#include <QLocale>

#include <algorithm>
#include <limits>
#include <map>
#include <utility>
#include "utils/DateTimeFormat.h"

namespace eMule {

namespace {

/// Percent shown; 0 while its files are missing.
double shownPercent(const DownloadRow& d)
{
    return d.missing.isEmpty() ? d.percentCompleted : 0.0;
}

/// Ed3kCandidates looks after it: a lookup row, also without a source.
bool looksOnOtherNetworks(const DownloadRow& d)
{
    return thePrefs.ed3kEnabled() && thePrefs.ed3kCandidates() && !thePrefs.ed3kHide() && !d.isPaused && !d.isStopped
        && !d.isNetworkJob() && !d.isFolder() && d.fileSize >= static_cast<int64_t>(kCandidateMinSize);
}

/// Why nothing arrives, one line, from what the row tells; empty: it does, or it is not running.
QString slowText(const DownloadRow& d)
{
    const bool running = d.status == QLatin1String("ready") || d.status == QLatin1String("empty");
    if (!running || !d.missing.isEmpty() || d.isFolder() || d.ed3kWaitingHashes || d.transferringSrcCount > 0 || d.datarate > 0)
        return {};
    DownloadFacts f;
    f.sources = d.sourceCount + d.jointSrcCount;
    f.queued = std::min(d.availableSrcCount + d.jointSrcCount, f.sources);
    f.connecting = f.sources - f.queued;
    f.otherFile = d.a4afSrcCount + d.jointA4afCount;
    const auto found = diagnoseDownload(f);
    return found.empty() ? QString() : slowReasonText(found.front());
}

/// Gets an expand arrow: unfinished and with sources, loaded or not.
/// Completed downloads have no live sources. A4AF peers count: on ed3k every
/// peer of a file may be serving another one first (§12.5). Advanced-mode rows.
bool isExpandable(const DownloadRow& d)
{
    return !d.isComplete()
        && (looksOnOtherNetworks(d) || !d.sources.empty() || d.sourceCount > 0 || d.jointSrcCount > 0 || !d.candidates.isEmpty()
            || ((d.a4afSrcCount > 0 || d.jointA4afCount > 0) && thePrefs.showExtControls()));
}

/// MFC's Remaining cell, "<time> (<bytes left>)" for every unfinished file
/// (srchybrid/DownloadListCtrl.cpp:2062-2066); "?" stands for an unknown time.
QString remainingText(const DownloadRow& d)
{
    if (d.isComplete() || d.status == QLatin1String("completing") || !d.missing.isEmpty())
        return {};
    return formatRemaining(d.timeRemaining, d.fileSize - d.completedSize);
}

/// A list date, or @p unknown when there is none.
QString formatTimestamp(int64_t epoch, const QString& unknown)
{
    if (epoch <= 0)
        return unknown;
    return toDisplayString(QDateTime::fromSecsSinceEpoch(epoch));
}

/// MFC appends the complete-source range to Seen Complete, also after "Never"
/// (srchybrid/DownloadListCtrl.cpp:2068-2079).
QString completeSourcesSuffix(const DownloadRow& d)
{
    return QStringLiteral(" (%1)")
        .arg(completeSourcesText(d.completeSourcesLo, d.completeSourcesHi, true));
}

/// Map SourceFrom enum to display string.
///
/// The daemon sends the raw core value — CborSerializers.h pushes
/// static_cast<int>(client->sourceFrom()) — so these cases must track SourceFrom
/// (ClientStateDefs.h) exactly. This table used to start at "Local Server" and was shifted
/// one position off the enum, mislabelling every source in the panel.
QString sourceFromDisplay(int sourceFrom)
{
    switch (sourceFrom) {
    case 0:  return QObject::tr("eD2K Server");     // SourceFrom::Server
    case 1:  return QObject::tr("Kademlia");        // SourceFrom::Kademlia
    case 2:  return QObject::tr("Source Exchange"); // SourceFrom::SourceExchange
    case 3:  return QObject::tr("Passive");         // SourceFrom::Passive
    case 4:  return QObject::tr("Link");            // SourceFrom::Link
    case 7:  return QObject::tr("SLS");             // SourceFrom::SLS (saved source list)
    case 8:  return QObject::tr("HTTP Cache");      // SourceFrom::HttpCache
    default: return QObject::tr("Unknown");
    }
}

/// Rank for the Priority column, ascending with importance — the same direction
/// SharedFilesModel::priorityOrdinal() runs in.
///
/// The wire sends a name (JsonSerializers.h priorityToString), and by name the
/// column comes out auto, high, low, normal, veryHigh, veryLow, which is not an
/// order anyone asked for.
int downPriorityOrdinal(const QString& priority)
{
    if (priority == QLatin1String("veryLow"))  return 0;
    if (priority == QLatin1String("low"))      return 1;
    if (priority == QLatin1String("high"))     return 3;
    if (priority == QLatin1String("veryHigh")) return 4;
    return 2;   // normal, and auto, which the daemon resolves per file anyway
}

/// MFC's Sources column, `available[/total][+a4af] (transferring)`
/// (srchybrid/DownloadListCtrl.cpp:2019-2036). Available means on queue or downloading.
QString sourcesText(const DownloadRow& d)
{
    const bool paused = d.status == QLatin1String("paused");
    if ((paused && d.sourceCount == 0) || d.isComplete())
        return {};
    QString text = QString::number(d.availableSrcCount);
    if (d.sourceCount > d.availableSrcCount)
        text += QStringLiteral("/%1").arg(d.sourceCount);
    if (thePrefs.showExtControls() && d.a4afSrcCount > 0)
        text += QStringLiteral("+%1").arg(d.a4afSrcCount);
    if (d.transferringSrcCount > 0)
        text += QStringLiteral(" (%1)").arg(d.transferringSrcCount);
    // The file's own source limit (MFC DownloadListCtrl.cpp:2034-2035)
    if (thePrefs.showExtControls() && d.privateMaxSources > 0)
        text += QStringLiteral(" [%1]").arg(d.privateMaxSources);
    return text;
}

/// "001.part.met" → "001" (#162), the number the details' File Path ends in
QString partNumberText(const QString& partMetName)
{
    return partMetName.section(QLatin1Char('.'), 0, 0);
}

/// MFC's LVCFMT_RIGHT columns (DownloadListCtrl.cpp:125-130), for files and sources.
QVariant columnAlignment(int column)
{
    switch (column) {
    case DownloadListModel::ColSize:
    case DownloadListModel::ColTransferred:
    case DownloadListModel::ColCompleted:
    case DownloadListModel::ColSpeed:
    case DownloadListModel::ColSources:
    case DownloadListModel::ColPartNumber:
        return static_cast<int>(Qt::AlignRight | Qt::AlignVCenter);
    default:
        return static_cast<int>(Qt::AlignLeft | Qt::AlignVCenter);
    }
}

/// Map download state string to sort priority (lower = more important).
int downloadStateSortOrder(const QString& state)
{
    if (state == QLatin1String("Downloading"))       return 0;
    if (state == QLatin1String("OnQueue"))            return 1;
    if (state == QLatin1String("Connected"))          return 2;
    if (state == QLatin1String("Connecting"))         return 3;
    if (state == QLatin1String("ReqHashSet"))         return 4;
    if (state == QLatin1String("WaitCallback"))       return 5;
    if (state == QLatin1String("WaitCallbackKad"))    return 6;
    if (state == QLatin1String("ViaEd3k"))            return 3;
    if (state == QLatin1String("NoNeededParts"))      return 7;
    if (state == QLatin1String("RemoteQueueFull"))    return 8;
    if (state == QLatin1String("TooManyConns"))       return 9;
    if (state == QLatin1String("TooManyConnsKad"))    return 10;
    if (state == QLatin1String("LowToLowIp"))         return 11;
    if (state == QLatin1String("Banned"))             return 12;
    if (state == QLatin1String("Error"))              return 13;
    if (state == QLatin1String("None"))               return 14;
    return 15;
}

QList<TransferNet> ownNetworks(const DownloadRow& d);

/// #261: the networks a file row runs on — its own first, then the joined ones; #320: then
/// its candidate files' networks
QList<TransferNet> rowNetworks(const DownloadRow& d)
{
    QList<TransferNet> nets = ownNetworks(d);
    appendCandidateNets(nets, d.candidates);
    return nets;
}

QList<TransferNet> ownNetworks(const DownloadRow& d)
{
    const TransferNet ed3k = d.ed3kKey == QLatin1String("Anonymous") ? TransferNet::Ed3kAnon : TransferNet::Ed3k;
    QList<TransferNet> nets;
    if (!d.isEd3k()) {
        nets << TransferNet::Ed2k;
        if (d.jointEd3k) {
            nets << ed3k;
            appendNetworks(nets, d.ed3kAliasNets);   // jobs of other networks with the same file
        }
        return nets;
    }
    // single transfer mode: the job's own network, ed3k once joined
    if (d.isNetworkJob()) {
        if (const auto own = transferNetOf(ed3kJoinOf(d.ed3kNetwork)))
            nets << *own;
        if (d.ed3kJoined)
            nets << ed3k;
        appendNetworks(nets, d.ed3kAliasNets);
        return nets;
    }
    nets << ed3k;
    appendNetworks(nets, d.ed3kAliasNets);
    return nets;
}

} // anonymous namespace

QList<std::pair<QString, QString>> cleanupRenames(const std::vector<DownloadRow>& files,
                                                                const QString& cleanups)
{
    QList<std::pair<QString, QString>> renames;
    for (const DownloadRow& dl : files) {
        // only what is still a part file (MFC: IsPartFile())
        if (dl.isComplete() || dl.status == QLatin1String("completing"))
            continue;
        const QString cleaned = cleanupFilename(dl.fileName, cleanups);
        if (!cleaned.isEmpty() && cleaned != dl.fileName)
            renames.append({dl.hash, cleaned});
    }
    return renames;
}

QIcon sourceInfoIcon(const SourceRow& s)
{
    switch (s.info) {
    case SourceInfo::Network: return transferNetsIcon({s.infoNet});
    case SourceInfo::Lookup:  return skinIcon(QStringLiteral(":/icons/Search.ico"));
    case SourceInfo::Dropped: return s.candidate ? candidateClientIcon(*s.candidate, false) : QIcon();
    case SourceInfo::None:    break;
    }
    return {};
}

QString sourceTooltipText(const SourceRow& s, bool extended)
{
    if (s.info != SourceInfo::None)
        return s.infoTip;
    // MFC CDownloadListCtrl::OnLvnGetInfoTip, sources (DownloadListCtrl.cpp:2318-2372)
    // DownloadListModel::tr spelled out: lupdate files a call through a local lambda
    // under the namespace, where the lookup never finds it.
    if (s.isUrl)
        return QStringLiteral("URL: %1\n").arg(s.userName)
               + DownloadListModel::tr("Available parts: %1").arg(s.availPartCount);
    // #320: a candidate file, no client behind it
    if (s.candidate) {
        QString info = candidateText(*s.candidate, s.candidateProven) + u'\n' + s.userName;
        if (s.candidateSources >= 0)
            info += u'\n' + DownloadListModel::tr("Sources: %1").arg(s.candidateSources);
        return info;
    }

    QString info = DownloadListModel::tr("User Name: %1").arg(s.userName.isEmpty()
                                               ? QStringLiteral("(%1)").arg(DownloadListModel::tr("Unknown")) : s.userName);
    if (s.ed3k)
        info += u'\n' + ed3kNetworkText(s.ed3kAnon, ed3kJoinOf(s.ed3kJoin));
    if (s.buddy != BuddyRole::None)
        info += u'\n' + buddyText(s.buddy, s.ed3k);
    info += QStringLiteral("\n%1:%2:%3\n\n").arg(argStr(DownloadListModel::tr("Server")), argStr(s.serverAddr.isEmpty()
                                                        ? QStringLiteral("0.0.0.0") : s.serverAddr),
                     argStr(s.serverPort));
    // not while it is being dialled or is sending: there is no next re-ask then
    if (s.downloadState != QLatin1String("Connecting") && s.downloadState != QLatin1String("Downloading")
        && s.nextReaskSecs >= 0)
        info += QStringLiteral("%1:%2\n").arg(DownloadListModel::tr("Next re-ask"), formatSecondsHM(s.nextReaskSecs));
    info += DownloadListModel::tr("Asked: %1 times; Available parts: %2").arg(s.askedCountDown).arg(s.availPartCount);
    info += u'\n';

    if (!s.a4af) {
        info += QStringLiteral("\n%1 %2").arg(DownloadListModel::tr("Client's file name:"),
                                              s.clientFileName.isEmpty() ? QStringLiteral("-") : s.clientFileName);
        if (!s.fileComment.isEmpty())
            info += QStringLiteral("\n%1 %2").arg(DownloadListModel::tr("File comment:"), s.fileComment);
        if (s.fileRating > 0)
            info += QStringLiteral("\n%1:%2").arg(DownloadListModel::tr("Rating"), ratingText(s.fileRating));
    } else {
        info += u'\n' + DownloadListModel::tr("Asked for another file");
        if (!s.otherFileName.isEmpty())
            info += QStringLiteral(": %1").arg(s.otherFileName);
        // Why it is not moved here yet (not MFC)
        if (s.swapSuspended && s.swapBlockSecs >= 0)
            info += u'\n' + (s.swapBlockStamp
                ? DownloadListModel::tr("Swap blocked for %1: the client said it lacks this file")
                : DownloadListModel::tr("Swap blocked for %1: this file was asked recently"))
                    .arg(formatSecondsHM(s.swapBlockSecs));
    }

    if (extended && !s.a4afFiles.isEmpty()) {
        if (!s.a4af)
            info += u'\n';
        info += QStringLiteral("\n%1:").arg(DownloadListModel::tr("A4AF files"));
        info += s.a4afFiles.join(QStringLiteral("\n:"));
    }
    if (const QString country = CountryFlags::tooltip(s.cc); !country.isEmpty())
        info += u'\n' + DownloadListModel::tr("Country: %1").arg(country);
    return info;
}

/// Bold font for a transferring row when the option is on, else no override.
[[nodiscard]] static QVariant activeBoldFont(bool transferring)
{
    if (!transferring || !thePrefs.showActiveDownloadsBold())
        return {};
    QFont f;
    f.setBold(true);
    return f;
}

DownloadListModel::DownloadListModel(QObject* parent)
    : QAbstractItemModel(parent)
{
    const auto forget = [this] { m_sizesKnown = false; };
    connect(this, &QAbstractItemModel::rowsInserted, this, forget);
    connect(this, &QAbstractItemModel::rowsRemoved, this, forget);
    connect(this, &QAbstractItemModel::modelReset, this, forget);
}

QModelIndex DownloadListModel::index(int row, int column, const QModelIndex& parent) const
{
    if (!hasIndex(row, column, parent))
        return {};

    // Top-level rows carry internalId 0. A child row carries its parent's uid, not
    // its row: a row number goes stale when a download above leaves, and the view's
    // persistent child indexes (selection, current) then point into the wrong file.
    if (!parent.isValid())
        return createIndex(row, column, quintptr(0));

    // below a source: nothing
    if (const int number = numberOf(parent); number >= 0)
        return createIndex(row, column, m_downloads[static_cast<size_t>(number)].uid);
    return {};
}

QModelIndex DownloadListModel::parent(const QModelIndex& index) const
{
    if (!index.isValid())
        return {};

    const quintptr id = index.internalId();
    if (id == 0)
        return {}; // top-level row has no parent

    return indexAt(rowOfUid(id));
}

int DownloadListModel::rowCount(const QModelIndex& parent) const
{
    if (!parent.isValid())
        return static_cast<int>(level(0).size());

    // children hang below column 0 only, as the views and proxies expect
    const int number = parent.column() == 0 ? numberOf(parent) : -1;
    if (number < 0)
        return 0;   // a source
    const auto& dl = m_downloads[static_cast<size_t>(number)];
    if (dl.isFolder())
        return static_cast<int>(level(dl.uid).size());
    // Completed downloads have no live sources — not expandable
    return dl.isComplete() ? 0 : static_cast<int>(dl.sources.size());
}

int DownloadListModel::columnCount(const QModelIndex& /*parent*/) const
{
    return ColCount;
}

bool DownloadListModel::hasChildren(const QModelIndex& parent) const
{
    if (!parent.isValid())
        return !m_downloads.empty();

    const int number = parent.column() == 0 ? numberOf(parent) : -1;
    if (number < 0)
        return false;
    const auto& dl = m_downloads[static_cast<size_t>(number)];
    return dl.isFolder() ? !level(dl.uid).empty() : isExpandable(dl);
}

bool DownloadListModel::canFetchMore(const QModelIndex& parent) const
{
    // Sources load on expand. Saying so makes the sort/filter proxies trust
    // hasChildren() instead of counting the not-yet-loaded rows (issue #55).
    const int number = parent.column() == 0 ? numberOf(parent) : -1;
    if (number < 0)
        return false;
    const auto& dl = m_downloads[static_cast<size_t>(number)];
    return !dl.isFolder() && dl.sources.empty() && isExpandable(dl);
}

void DownloadListModel::fetchMore(const QModelIndex& /*parent*/)
{
    // TransferPanel requests the sources on QTreeView::expanded
}

Qt::ItemFlags DownloadListModel::flags(const QModelIndex& index) const
{
    Qt::ItemFlags f = QAbstractItemModel::flags(index);
    if (index.isValid() && !isSourceRow(index))
        f |= Qt::ItemIsDragEnabled;
    return f;
}

QVariant DownloadListModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid())
        return {};

    if (role == SourceRole)
        return isSourceRow(index);

    // --------------- Source (child) row ---------------
    if (isSourceRow(index)) {
        const int parentRow = rowOfUid(index.internalId());
        if (parentRow < 0)
            return {};
        const auto& dl = m_downloads[static_cast<size_t>(parentRow)];
        if (index.row() < 0 || index.row() >= static_cast<int>(dl.sources.size()))
            return {};
        const auto& s = dl.sources[static_cast<size_t>(index.row())];

        if (role == InfoRole)
            return int(s.info);
        if (role == ClientRole)
            return s.isClient();
        if (s.info != SourceInfo::None) {
            if (role == Qt::DisplayRole && index.column() == ColFileName)
                return s.userName;
            if (role == Qt::DisplayRole && index.column() == ColSize)
                return QString{};   // no "found by"
            if (role == Qt::DecorationRole)
                return index.column() == ColFileName ? QVariant(sourceInfoIcon(s)) : QVariant();
        }

        if (role == Qt::DisplayRole) {
            switch (index.column()) {
            case ColFileName:      return clientNameText(s.userName);
            // #320: a candidate file: its network
            case ColSize:          return s.candidate ? transferNetsText({transferNetOf(*s.candidate, s.candidateProven)}) : sourceFromDisplay(s.sourceFrom);
            // MFC shows the bytes received from this source in both columns; an
            // A4AF source shows neither that nor a speed (DownloadListCtrl.cpp:493-507).
            // Not MFC: both count this file only; Client Details keeps the session total.
            case ColCompleted:
            case ColTransferred:
                return !s.a4af && s.completedDown() > 0 ? formatByteSize(s.completedDown()) : QString{};
            case ColSpeed:         return !s.a4af && s.datarate > 0 ? formatByteRate(s.datarate) : QString{};
            case ColProgress:      return {};
            // MFC GetSourceItemDisplayText (DownloadListCtrl.cpp:510-519): software
            // under Sources, the queue rank under Priority.
            case ColSources:       return s.software;
            case ColPriority:
                if (s.downloadState != QLatin1String("OnQueue"))
                    return {};
                if (s.remoteQueueFull)
                    return tr("Queue Full");
                return s.remoteQueueRank > 0
                    ? QStringLiteral("QR: %1").arg(s.remoteQueueRank)
                    : QString{};
            case ColStatus:        return sourceStatusText(s);
            case ColRemaining:     return {};
            case ColSeenComplete:  return {};
            case ColLastReception: return {};
            case ColCategory:      return {};
            case ColAddedOn:       return {};
            case ColCountry:       return CountryFlags::columnText(s.cc);
            default: break;
            }
        }

        // Two icons, as MFC: how the source stands, then its software
        // (DownloadListCtrl.cpp:563-630).
        // #320: a candidate file: its state, then the candidate client icon
        if (s.candidate && role == Qt::DecorationRole && index.column() == ColFileName)
            return iconPair(sourceStateIcon(sourceStateIconKind(s.downloadState, false, false)),
                            candidateClientIcon(*s.candidate, s.candidateProven));
        if (role == Qt::DecorationRole && index.column() == ColFileName)
            return CountryFlags::withFlag(
                withBuddyIcon(iconPair(sourceStateIcon(sourceStateIconKind(s.downloadState, s.remoteQueueFull, s.a4af)),
                                       s.ed3k ? ed3kClientIcon(s.ed3kAnon, ed3kJoinOf(s.ed3kJoin))
                                              : clientSoftwareIcon(s.softwareId, s.hasCredit, s.isFriend)),
                              s.buddy),
                s.cc);

        if (role == Qt::TextAlignmentRole)
            return columnAlignment(index.column());

        if (role == Qt::UserRole) {
            switch (index.column()) {
            case ColFileName:      return s.userName;
            case ColSize:          return s.sourceFrom;
            case ColCompleted:     return QVariant::fromValue(s.completedDown());
            case ColTransferred:   return QVariant::fromValue(s.completedDown());
            case ColSpeed:         return QVariant::fromValue(s.datarate);
            // MFC Compare cases 5 and 6 (DownloadListCtrl.cpp:1788-1793): by parts on
            // offer; by software with eMule first, then by version.
            case ColProgress:      return s.availPartCount;
            case ColSources:
                return static_cast<qlonglong>(-qint64(s.softwareId)) * (qlonglong(1) << 32)
                       + static_cast<qlonglong>(s.clientVersion);
            case ColPriority: {
                // MFC Compare case 7 (DownloadListCtrl.cpp:1794-1807): transferring first, then QR
                if (s.downloadState == QLatin1String("Downloading"))
                    return qlonglong(0);
                if (s.downloadState != QLatin1String("OnQueue"))
                    return qlonglong(INT_MAX);
                if (s.remoteQueueFull)
                    return qlonglong(INT_MAX - 1);   // after the highest rank
                return s.remoteQueueRank > 0 ? static_cast<qlonglong>(s.remoteQueueRank) : qlonglong(INT_MAX);
            }
            case ColStatus:        return downloadStateSortOrder(s.downloadState);
            case ColCountry:       return CountryFlags::sortKey(s.cc);
            default:               return {};
            }
        }

        if (role == Qt::ToolTipRole)
            return sourceTooltipText(s, thePrefs.showExtControls());

        // MFC DrawItem: a source sending data is bold, an A4AF row too
        // while it sends for its other file (DownloadListCtrl.cpp:685-691)
        if (role == Qt::FontRole)
            return activeBoldFont(s.downloadState == QLatin1String("Downloading"));

        // A source fetching over HTTP Cache is not costing the uploader anything,
        // which is worth seeing at a glance — MFC gave PeerCache its own bar for
        // the same reason. Teal, distinct from the blue used for the connected
        // server and from the plain text of ordinary ed2k sources.
        if (role == Qt::ForegroundRole
            && s.sourceFrom == static_cast<int>(SourceFrom::HttpCache))
            return QColor(0x00, 0x99, 0x99);

        // An A4AF source draws the bare grey bar (MFC DrawStatusBar, onlygreyrect)
        if (role == PartMapRole && index.column() == ColProgress)
            return s.a4af ? QByteArray{} : s.partMap;

        if (role == PausedRole && index.column() == ColProgress)
            return false;

        if (role == A4afRole)
            return s.a4af;

        return {};
    }

    // --------------- Download row: top level, or a folder's member ---------------
    const int number = numberOf(index);
    if (number < 0)
        return {};

    const auto& d = m_downloads[static_cast<size_t>(number)];

    if (role == kFolderRowRole)
        return d.isFolder();

    if (role == Qt::TextAlignmentRole)
        return columnAlignment(index.column());

    if (role == Qt::FontRole)
        return activeBoldFont(d.transferringSrcCount > 0);

    // Column 0 carries the type icon and, when there is something to say, the
    // marks: a red exclamation for a file whose bytes contradict its name, and
    // eMule's comment/rating mark. MFC draws the same three in DrawFileItem
    // (srchybrid/DownloadListCtrl.cpp:400-411).
    if (role == Qt::DecorationRole && index.column() == ColFileName) {
        // No own-comment overlay: MFC's download list overlays are the secure and
        // obfuscated badges, not this one (srchybrid/DownloadListCtrl.cpp:202-205).
        // was: an ed3k/network badge here; now the Networks column (#261)
        if (d.isFolder())
            return skinIcon(QStringLiteral(":/icons/FolderOpen.ico"));
        return fileMarksIcon(d.fileType, containerMark(d.containerSuspect, d.containerMislabelled),
                             /*ownComment*/ false,
                             ratingMark(d.hasComment, d.userRating));
    }

    // #261: every network the file runs on, as icons; names in tooltip and sort
    if (index.column() == ColNetworks) {
        switch (role) {
        case Qt::DecorationRole: return transferNetsIcon(rowNetworks(d));
        case Qt::ToolTipRole:
            // #320: which candidate files, proven or under test
            if (!d.candidates.isEmpty())
                return QString(transferNetsText(rowNetworks(d)) + u'\n' + candidatesText(d.candidates));
            return transferNetsText(rowNetworks(d));
        case Qt::UserRole:       return transferNetsText(rowNetworks(d));
        default:                 break;
        }
    }

    if (role == Qt::DisplayRole) {
        switch (index.column()) {
        // was: "(ed3k)" / "(ed3k + BitTorrent)" suffixes; now the Networks column (#261)
        // a folder's member: with its subfolder
        case ColFileName:   return d.parentUid != 0 && !d.folderPath.isEmpty() ? d.folderPath : d.fileName;
        case ColSize:       return formatByteSize(d.fileSize);
        case ColCompleted:  return formatByteSize(d.completedSize);
        case ColSpeed:      return d.datarate > 0 ? formatByteRate(d.datarate) : QString{};
        case ColProgress:   // while completing: how far the final hash/copy is
            return QStringLiteral("%1%").arg(formatPercent(d.movePermille >= 0         ? d.movePermille / 10.0
                                                           : d.completionPermille >= 0 ? d.completionPermille / 10.0
                                                                                       : shownPercent(d)));
        case ColSources:    return sourcesText(d);
        // The wire token, not a label: the column read "veryHigh" / "Auto [normal]".
        case ColPriority:   return downloadPriorityText(d.priority, d.isAutoDownPriority);
        case ColStatus:     return statusText(d);
        case ColRemaining:
            return remainingText(d);
        case ColSeenComplete:
            return QString(formatTimestamp(d.lastSeenComplete, tr("Never")) + completeSourcesSuffix(d));
        case ColLastReception:
            return formatTimestamp(d.lastReception, tr("Never"));
        case ColCategory:
            // Uncategorised downloads show nothing, as in MFC — "All" is not a
            // category a file is *in*, it is the absence of one.
            if (d.category <= 0)
                return QString{};
            // The name, not the index. A download can name a category that has
            // since been removed, so the index is the fallback rather than the
            // display.
            return d.category < m_categoryNames.size()
                       ? m_categoryNames.at(static_cast<int>(d.category))
                       : QString::number(d.category);
        case ColAddedOn:
            return formatTimestamp(d.addedOn, QStringLiteral("?"));
        case ColConfidence:
            return confidenceText(d.confidence, d.fakeScore);
        case ColTransferred:
            return formatByteSize(d.downTransferred);
        case ColEd3kKey:
            return ed3kKeyText(d.ed3kKey);
        case ColPartNumber:
            return partNumberText(d.partMetName);
        default: break;
        }
    }

    if (role == Qt::ForegroundRole && index.column() == ColConfidence) {
        if (const QColor c = confidenceColor(d.confidence); c.isValid())
            return c;
    }

    if (role == Qt::ToolTipRole && d.isFolder())
        return tr("ed3k Folder:\t%1\nFiles:\t%2\nSize:\t%3\nCompleted:\t%4 (%5%)\nStatus:\t%6\nFolder:\t%7")
            .arg(argStr(d.fileName), argStr(d.folderFiles), argStr(formatByteSize(d.fileSize)),
                 argStr(formatByteSize(d.completedSize)), formatPercent(d.percentCompleted), argStr(statusText(d)),
                 argStr(d.ed3kPath));

    if (role == Qt::ToolTipRole) {
        // Shared with the shared-files list, which draws the same cell — see
        // fileMarksTooltip(). It says which of the two kinds of wrong this is:
        // "not the container it claims" and "we cannot name what it is" call for
        // different reactions, and the player page already tells them apart.
        const QString extra = fileMarksTooltip(d.fileName,
                                               containerMark(d.containerSuspect, d.containerMislabelled),
                                               d.containerActual, d.hasComment, d.userRating);

        QString tip = tr(
            "File Name:\t%1\n"
            "ED2K Hash:\t%2\n"
            "Size:\t%3")
            .arg(argStr(d.fileName), argStr(d.hash), argStr(formatByteSize(d.fileSize)));
        if (d.isNetworkJob())   // its "hash" is a job key
            tip.remove(QString(u'\n' + tip.section(u'\n', 1, 1)));
        // #275: Temp file name, MFC GetInfoSummary IDS_FD_MET; empty for ed3k rows
        if (!d.partMetName.isEmpty())
            tip += u'\n' + tr("part.met file:\t%1").arg(d.partMetName);
        tip += u'\n' + tr(
            "Completed:\t%1 (%2%)\n"
            "Type:\t%3\n"
            "Status:\t%4\n"
            "Priority:\t%5\n"
            "Sources:\t%6\n"
            "Requests:\t%7\n"
            "Accepted Requests:\t%8\n"
            "Uploaded:\t%9")
            .arg(argStr(formatByteSize(d.completedSize)),
                 formatPercent(d.percentCompleted),
                 argStr(fileTypeText(d.fileType, d.fileName)),
                 argStr(statusText(d)), argStr(downloadPriorityText(d.priority, d.isAutoDownPriority)),
                 argStr(sourcesText(d)),
                 argStr(d.requests), argStr(d.acceptedRequests),
                 argStr(formatByteSize(d.upTransferred)));
        if (d.isNetworkJob())
            tip += u'\n' + (d.networkMode ? tr("Network:\t%1 (single transfer mode)") : tr("Network:\t%1"))
                               .arg(networkName(ed3kJoinOf(d.ed3kNetwork)));
        if (const QString slow = slowText(d); !slow.isEmpty())
            tip += u'\n' + tr("Why slow:\t%1").arg(slow);
        // ed3k: the jobs here with the same root (alias.md); the row is in Transfers only
        if (!d.ed3kAliases.isEmpty())
            tip += u'\n' + tr("Also known as:") + QStringLiteral("\n  ") + d.ed3kAliases.join(QStringLiteral("\n  "));
        // hops.md §1: HTTP sources left out while hiding
        if (d.ed3kWebDropped > 0)
            tip += u'\n' + tr("HTTP sources:") + QStringLiteral("\n  ") + ed3kWebDroppedText(d.ed3kWebDropped);
        tip += extra;   // own paragraph, after all the fact lines
        // Only when there is something to say: a clean file needs no extra lines
        if (!d.fakeReasons.isEmpty())
            tip += QStringLiteral("\n\n") + confidenceTooltip(d.confidence, d.fakeScore, d.fakeReasons);
        return tip;
    }

    // Raw data for sorting
    if (role == Qt::UserRole) {
        switch (index.column()) {
        case ColFileName:   return d.parentUid != 0 && !d.folderPath.isEmpty() ? d.folderPath : d.fileName;
        case ColSize:       return QVariant::fromValue(d.fileSize);
        case ColCompleted:  return QVariant::fromValue(d.completedSize);
        case ColSpeed:      return QVariant::fromValue(d.datarate);
        case ColProgress:   return shownPercent(d);
        case ColSources:    return d.sourceCount;
        case ColPriority:   return downPriorityOrdinal(d.priority);
        case ColStatus:     return statusRank(d);
        // Unknown sorts as the longest (MFC DownloadListCtrl.cpp:1729-1752)
        case ColRemaining:
            if (m_remainingSortBySize)   // MFC's second value for this column
                return QVariant::fromValue(d.fileSize - d.completedSize);
            return QVariant::fromValue(d.timeRemaining >= 0 ? d.timeRemaining
                                                            : std::numeric_limits<int64_t>::max());
        case ColSeenComplete: return QVariant::fromValue(d.lastSeenComplete);
        case ColLastReception: return QVariant::fromValue(d.lastReception);
        case ColCategory:   return QVariant::fromValue(d.category);
        case ColAddedOn:    return QVariant::fromValue(d.addedOn);
        case ColConfidence: return confidenceSortKey(d.confidence, d.fakeScore);
        case ColTransferred: return QVariant::fromValue(d.downTransferred);
        case ColEd3kKey:    return d.ed3kKey;
        // numeric where it is one; an odd name sorts after all numbers
        case ColPartNumber: {
            bool ok = false;
            const qlonglong n = partNumberText(d.partMetName).toLongLong(&ok);
            return ok ? QVariant::fromValue(n) : QVariant::fromValue(std::numeric_limits<qlonglong>::max());
        }
        default: break;
        }
    }

    // Answered on every column, because CategoryFilterProxy asks column 0 and a
    // caller inspecting a selected cell may be on any of them.
    if (role == kCategoryRole)
        return static_cast<int>(d.category);

    // What a category's view filter asks about the file (MFC CheckShowItemInGivenCat)
    if (role == kCategoryFactsRole) {
        CategoryRowFacts facts;
        facts.category = static_cast<int>(d.category);
        facts.fileName = d.fileName;
        facts.unfinished = !d.isComplete() || !d.missing.isEmpty();
        facts.seenComplete = d.lastSeenComplete != 0;
        const bool running = d.status == QLatin1String("ready") || d.status == QLatin1String("empty");
        if (d.status == QLatin1String("error") || !d.missing.isEmpty())
            facts.state = CategoryRowFacts::Erroneous;
        else if (d.status == QLatin1String("paused") || d.isStopped)
            facts.state = CategoryRowFacts::Paused;
        else if (running)
            facts.state = d.transferringSrcCount > 0 && !d.ed3kWaitingHashes ? CategoryRowFacts::Transferring
                                                     : CategoryRowFacts::Waiting;
        return QVariant::fromValue(facts);
    }

    if (role == PartMapRole && index.column() == ColProgress)
        return d.partMap;

    if (role == PausedRole && index.column() == ColProgress)
        return d.isPaused || d.isStopped;

    if (role == CompletionPercentRole && index.column() == ColProgress && d.completionPermille >= 0)
        return d.completionPermille / 10.0;

    if (role == MovePercentRole && index.column() == ColProgress && d.movePermille >= 0)
        return d.movePermille / 10.0;

    if (role == BarDataRole && index.column() == ColProgress) {
        if (!d.hasBarRanges)
            return {};
        // its disk unplugged: all red, as a torrent's
        if (!d.missing.isEmpty() && d.fileSize > 0)
            return QVariant::fromValue(DownloadBarData{d.fileSize, {0, d.fileSize - 1}, {}, {}, {}, 0, {}});
        return QVariant::fromValue(DownloadBarData{d.fileSize, d.gaps, d.pending, d.partFreq,
                                                   d.partMap, d.partFreqUnit, d.unverified});
    }

    return {};
}

QVariant DownloadListModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return {};

    switch (section) {
    case ColFileName:   return tr("File Name");
    case ColSize:       return tr("Size");
    case ColCompleted:  return tr("Completed");
    case ColSpeed:      return tr("Speed");
    case ColProgress:   return tr("Progress");
    case ColSources:    return tr("Sources");
    case ColPriority:   return tr("Priority");
    case ColStatus:     return tr("Status");
    case ColRemaining:      return tr("Remaining");
    case ColSeenComplete:   return tr("Seen Complete");
    case ColCountry:        return tr("Country");
    case ColLastReception:  return tr("Last reception");
    case ColCategory:       return tr("Category");
    case ColAddedOn:        return tr("Added On");
    case ColConfidence:     return tr("Confidence");
    case ColTransferred:    return tr("Transferred");
    case ColEd3kKey:        return tr("ed3k Key");
    case ColPartNumber:     return tr("Part No.");
    case ColNetworks:       return tr("Networks");
    default:                return {};
    }
}

void DownloadListModel::setDownloads(std::vector<DownloadRow> incoming)
{
    // Incremental update: avoids beginResetModel()/endResetModel() so that
    // the view's selection, expansion, and scroll state are preserved.

    // 1. Build lookup of incoming hashes
    QHash<QString, size_t> incomingByHash;
    incomingByHash.reserve(static_cast<qsizetype>(incoming.size()));
    for (size_t i = 0; i < incoming.size(); ++i)
        incomingByHash.insert(incoming[i].hash, i);

    // an ed3k folder's members go below its row, when that is there
    const auto folderOf = [&](const DownloadRow& r) {
        return r.folderHash.isEmpty() || !incomingByHash.contains(r.folderHash) ? QString() : r.folderHash;
    };

    // 2. Remove departed downloads, and those now below another row (added again below)
    const auto left = [&](const DownloadRow& r) {
        const auto it = incomingByHash.constFind(r.hash);
        if (it == incomingByHash.cend())
            return true;
        const int parentNumber = r.parentUid != 0 ? rowOfUid(r.parentUid) : -1;
        return folderOf(incoming[it.value()])
               != (parentNumber < 0 ? QString() : m_downloads[static_cast<size_t>(parentNumber)].hash);
    };
    // members before their folders; a folder that goes takes the rest of its rows along
    std::vector<quintptr> folders;
    for (const auto& [uid, rows] : m_levels)
        if (uid != 0)
            folders.push_back(uid);
    for (const quintptr uid : folders) {
        const auto& folder = m_downloads[static_cast<size_t>(rowOfUid(uid))];
        const bool all = !incomingByHash.contains(folder.hash);
        removeFromLevel(uid, [&](const DownloadRow& r) { return all || left(r); });
    }
    removeFromLevel(0, left);

    // 3. Update surviving rows in-place (preserve existing sources)
    bool expandableFlipped = false;
    std::unordered_map<quintptr, ChangedRows> changed;   // per level
    const auto rowIn = [](const std::vector<quintptr>& uids, quintptr uid) {
        return static_cast<int>(std::ranges::lower_bound(uids, uid) - uids.begin());
    };
    QSet<QString> existingHashes;
    existingHashes.reserve(static_cast<qsizetype>(m_downloads.size()));
    for (size_t i = 0; i < m_downloads.size(); ++i) {
        auto& existing = m_downloads[i];
        existingHashes.insert(existing.hash);
        if (auto it = incomingByHash.constFind(existing.hash); it != incomingByHash.cend()) {
            auto& fresh = incoming[it.value()];
            if (fresh.isComplete()) {
                // Download just completed (or is complete): drop its source children
                // so the view collapses cleanly and the expand arrow disappears.
                if (!existing.sources.empty()) {
                    beginRemoveRows(indexAt(static_cast<int>(i)), 0,
                                    static_cast<int>(existing.sources.size()) - 1);
                    existing.sources.clear();
                    endRemoveRows();
                }
                // fresh.sources is already empty from the daemon snapshot
            }
            const bool wasExpandable = isExpandable(existing);
            fresh.uid = existing.uid;
            fresh.parentUid = existing.parentUid;
            std::vector<SourceRow> kept = std::exchange(existing.sources, {}); // preserve child rows
            if (existing != fresh) {
                changed[existing.parentUid].add(rowIn(level(existing.parentUid), existing.uid));
                existing = std::move(fresh);
            }
            existing.sources = std::move(kept);
            expandableFlipped |= wasExpandable != isExpandable(existing);
        }
    }
    // was: all rows, twice per poll (eD2K reply, ed3k reply)
    for (auto& [uid, rows] : changed) {
        const QModelIndex parentIdx = uid == 0 ? QModelIndex() : indexAt(rowOfUid(uid));
        rows.flush([&](int first, int last) {
            emit dataChanged(index(first, 0, parentIdx), index(last, ColCount - 1, parentIdx));
        });
    }
    // QTreeView caches each row's arrow at layout time; dataChanged does not redo it
    if (expandableFlipped) {
        emit layoutAboutToBeChanged();
        emit layoutChanged();
    }

    // 4. Append new downloads in one batch per level, the folders' own rows first
    std::vector<DownloadRow> toInsert;
    std::map<QString, std::vector<DownloadRow>> members;
    for (auto& row : incoming) {
        if (row.hash.isEmpty() || existingHashes.contains(row.hash))
            continue;
        if (const QString folder = folderOf(row); folder.isEmpty())
            toInsert.push_back(std::move(row));
        else
            members[folder].push_back(std::move(row));
    }
    appendToLevel(0, std::move(toInsert));
    for (auto& [folder, rows] : members)
        if (const DownloadRow* parentRow = findByHash(folder))
            appendToLevel(parentRow->uid, std::move(rows));
}

void DownloadListModel::setSources(const QString& hash, std::vector<SourceRow> incoming)
{
    for (int i = 0; i < static_cast<int>(m_downloads.size()); ++i) {
        if (m_downloads[static_cast<size_t>(i)].hash != hash)
            continue;

        auto& dl = m_downloads[static_cast<size_t>(i)];

        // Completed downloads have no live sources and report 0 child rows;
        // never insert children under them (would desync the view's row count).
        if (dl.isComplete())
            return;

        const QModelIndex parentIdx = indexAt(i);

        // Incremental update keyed by userHash — preserves selection & scroll.

        // 1. Build lookup of incoming sources by userHash
        QHash<QString, size_t> incomingByHash;
        incomingByHash.reserve(static_cast<qsizetype>(incoming.size()));
        for (size_t j = 0; j < incoming.size(); ++j)
            incomingByHash.insert(incoming[j].userHash, j);

        // 2. Remove departed sources, bottom-up and a run at a time
        const auto left = [&](int j) { return !incomingByHash.contains(dl.sources[static_cast<size_t>(j)].userHash); };
        for (int last = static_cast<int>(dl.sources.size()) - 1; last >= 0; --last) {
            if (!left(last))
                continue;
            int first = last;
            while (first > 0 && left(first - 1))
                --first;
            beginRemoveRows(parentIdx, first, last);
            dl.sources.erase(dl.sources.begin() + first, dl.sources.begin() + last + 1);
            endRemoveRows();
            last = first;
        }

        // 3. Update surviving sources in-place
        ChangedRows changed;
        QSet<QString> existingHashes;
        existingHashes.reserve(static_cast<qsizetype>(dl.sources.size()));
        for (size_t j = 0; j < dl.sources.size(); ++j) {
            existingHashes.insert(dl.sources[j].userHash);
            const auto it = incomingByHash.constFind(dl.sources[j].userHash);
            if (it == incomingByHash.cend() || dl.sources[j] == incoming[it.value()])
                continue;
            dl.sources[j] = std::move(incoming[it.value()]);
            changed.add(static_cast<int>(j));
        }
        changed.flush([&](int first, int last) {
            emit dataChanged(index(first, 0, parentIdx), index(last, ColCount - 1, parentIdx));
        });

        // 4. Append new sources in one batch
        std::vector<SourceRow> toInsert;
        for (auto& src : incoming) {
            if (!src.userHash.isEmpty() && !existingHashes.contains(src.userHash))
                toInsert.push_back(std::move(src));
        }
        if (!toInsert.empty()) {
            const int first = static_cast<int>(dl.sources.size());
            const int last  = first + static_cast<int>(toInsert.size()) - 1;
            beginInsertRows(parentIdx, first, last);
            for (auto& s : toInsert)
                dl.sources.push_back(std::move(s));
            endInsertRows();
        }
        return;
    }
}

void DownloadListModel::clear()
{
    beginResetModel();
    m_downloads.clear();
    m_levels.clear();
    endResetModel();
}

QString DownloadListModel::hashAt(int row) const
{
    if (row >= 0 && row < static_cast<int>(m_downloads.size()))
        return m_downloads[static_cast<size_t>(row)].hash;
    return {};
}

const DownloadRow* DownloadListModel::downloadAt(int row) const
{
    if (row >= 0 && row < static_cast<int>(m_downloads.size()))
        return &m_downloads[static_cast<size_t>(row)];
    return nullptr;
}

int DownloadListModel::fileCount() const
{
    return static_cast<int>(std::ranges::count_if(m_downloads, [](const DownloadRow& r) { return !r.isFolder(); }));
}

QModelIndex DownloadListModel::indexAt(int row) const
{
    if (row < 0 || row >= static_cast<int>(m_downloads.size()))
        return {};
    const auto& d = m_downloads[static_cast<size_t>(row)];
    const auto& uids = level(d.parentUid);
    const auto it = std::ranges::lower_bound(uids, d.uid);
    return it != uids.end() && *it == d.uid ? createIndex(static_cast<int>(it - uids.begin()), 0, d.parentUid) : QModelIndex();
}

const DownloadRow* DownloadListModel::downloadOf(const QModelIndex& index) const
{
    if (!index.isValid())
        return nullptr;
    return downloadAt(isSourceRow(index) ? rowOfUid(index.internalId()) : numberOf(index));
}

QString DownloadListModel::hashOf(const QModelIndex& index) const
{
    const DownloadRow* d = downloadOf(index);
    return d ? d->hash : QString();
}

std::vector<const DownloadRow*> DownloadListModel::membersOf(const QString& folderHash) const
{
    std::vector<const DownloadRow*> out;
    if (const DownloadRow* folder = findByHash(folderHash); folder && folder->isFolder())
        for (const quintptr uid : level(folder->uid))
            out.push_back(downloadAt(rowOfUid(uid)));
    return out;
}

void DownloadListModel::setCategoryNames(QStringList names)
{
    if (m_categoryNames == names)
        return;

    m_categoryNames = std::move(names);

    // Only the one column changed, and only its text: a reset here would
    // destroy the view's selection for a rename.
    for (const auto& [uid, rows] : m_levels) {
        if (rows.empty())
            continue;
        const QModelIndex parentIdx = uid == 0 ? QModelIndex() : indexAt(rowOfUid(uid));
        emit dataChanged(index(0, ColCategory, parentIdx), index(static_cast<int>(rows.size()) - 1, ColCategory, parentIdx),
                         {Qt::DisplayRole});
    }
}

bool DownloadListModel::isSourceRow(const QModelIndex& index) const
{
    if (!index.isValid() || index.internalId() == 0)
        return false;
    const DownloadRow* above = downloadAt(rowOfUid(index.internalId()));
    return above && !above->isFolder();
}

const SourceRow* DownloadListModel::sourceAt(const QModelIndex& index) const
{
    if (!isSourceRow(index))
        return nullptr;
    const int parentRow = rowOfUid(index.internalId());
    if (parentRow < 0)
        return nullptr;
    const auto& srcs = m_downloads[static_cast<size_t>(parentRow)].sources;
    if (index.row() < 0 || index.row() >= static_cast<int>(srcs.size()))
        return nullptr;
    return &srcs[static_cast<size_t>(index.row())];
}

bool DownloadListModel::containsHash(const QString& hexHash) const
{
    return std::any_of(m_downloads.begin(), m_downloads.end(),
        [&](const DownloadRow& r) { return sameHash(r.hash, hexHash); });
}

const DownloadRow* DownloadListModel::findByHash(const QString& hexHash) const
{
    auto it = std::find_if(m_downloads.begin(), m_downloads.end(),
        [&](const DownloadRow& r) { return sameHash(r.hash, hexHash); });
    return (it != m_downloads.end()) ? &(*it) : nullptr;
}

// ---------------------------------------------------------------------------
// Status column — MFC CPartFile::getPartfileStatus / getPartfileStatusRank
// ---------------------------------------------------------------------------

namespace {

/// PartFileOp ordinals, mirroring src/core/files/PartFile.h.
enum : int { OpNone = 0, OpHashing = 1, OpCopying = 2, OpUncompressing = 3, OpImportParts = 4, OpMoving = 5 };

} // namespace

QString DownloadListModel::candidateTarget(CandidateNet net, int64_t size, const QString& name, const QString& md4) const
{
    if (size < static_cast<int64_t>(kCandidateMinSize))
        return {};
    if (!m_sizesKnown) {
        m_uidsBySize.clear();
        for (const DownloadRow& d : m_downloads)
            m_uidsBySize.insert(d.fileSize, d.uid);
        m_sizesKnown = true;
    }
    for (auto it = m_uidsBySize.constFind(size); it != m_uidsBySize.cend() && it.key() == size; ++it) {
        const int number = rowOfUid(it.value());
        const DownloadRow* d = number >= 0 ? &m_downloads[static_cast<size_t>(number)] : nullptr;
        if (!d || d->isComplete() || d->isPaused || d->isStopped || d->isFolder())
            continue;
        // which networks a download takes: Ed3kCandidates::wanted()
        const bool torrent = d->ed3kNetwork == QLatin1String("torrent");
        const bool takes = net == CandidateNet::Ed3k ? !d->isEd3k() && (md4.isEmpty() || md4.compare(d->hash, Qt::CaseInsensitive) == 0)
                         : net == CandidateNet::Ed2k ? d->isEd3k() && (!d->isNetworkJob() || torrent)
                                                     : !d->isNetworkJob();
        if (takes && candidateNameMatches(d->fileName, name))
            return d->fileName;
    }
    return {};
}

QString DownloadListModel::statusText(const DownloadRow& d) const
{
    // an ed3k folder taken before its list of files was found
    if (d.folderList == 1)
        return tr("Searching for file list…");
    if (d.folderList == 2)
        return tr("File list not found yet");
    if (!d.missing.isEmpty())
        return tr("Files missing: %1 is not available").arg(QDir::toNativeSeparators(d.missing));
    if (d.fileOp == OpImportParts)
        return tr("Importing part");
    if (d.fileOp == OpMoving)
        return tr("Moving");

    if (d.status == QLatin1String("hashing") || d.status == QLatin1String("waitingforhash"))
        return tr("Hashing");

    if (d.status == QLatin1String("completing")) {
        // MFC appends the operation, so "Completing" alone never hides a long copy.
        switch (d.fileOp) {
        case OpHashing:       return tr("Completing (%1)").arg(tr("Hashing"));
        case OpCopying:       return tr("Completing (%1)").arg(tr("Copying"));
        case OpUncompressing: return tr("Completing (%1)").arg(tr("Uncompressing"));
        default:              return tr("Completing");
        }
    }

    if (d.status == QLatin1String("complete"))
        return tr("Complete");

    if (d.status == QLatin1String("paused")) {
        // single transfer mode pauses what is not joined with ed3k (SingleTransfer::enforce)
        if (d.isNetworkJob() && d.networkMode && !d.ed3kJoined)
            return tr("Paused (not joined with ed3k)");
        return d.isStopped ? tr("Stopped") : tr("Paused");
    }

    if (d.status == QLatin1String("insufficient"))
        return tr("Insufficient disk space");

    if (d.status == QLatin1String("error"))
        switch (d.completionError) {
        case 0:  return tr("Error");
        case 2:  return tr("Insufficient disk space");
        case 3:  return tr("Error (%1)").arg(tr("file name too long"));
        case 4:  return tr("Error (%1)").arg(tr("cannot write to folder"));
        case 5:  return tr("Error (%1)").arg(tr("cannot read file"));
        default: return tr("Error (%1)").arg(tr("could not complete"));
        }

    if (d.ed3kWaitingHashes)
        return tr("Waiting for hashes");

    // Ready and Empty both land here: what the user cares about is not which of the
    // two the core latched, but whether anything is actually arriving.
    return d.transferringSrcCount > 0 ? tr("Downloading") : tr("Waiting");
}

int DownloadListModel::statusRank(const DownloadRow& d)
{
    if (!d.missing.isEmpty())
        return 8;   // as an error
    if (d.status == QLatin1String("hashing") || d.status == QLatin1String("waitingforhash"))
        return 7;
    if (d.status == QLatin1String("completing"))
        return 1;
    if (d.status == QLatin1String("complete"))
        return 0;
    if (d.status == QLatin1String("paused"))
        return d.isStopped ? 6 : 5;
    if (d.status == QLatin1String("insufficient"))
        return 4;
    if (d.status == QLatin1String("error"))
        return 8;
    return d.transferringSrcCount > 0 && !d.ed3kWaitingHashes ? 2 : 3;
}

QString DownloadListModel::sourceStatusText(const SourceRow& s) const
{
    if (s.info != SourceInfo::None)
        return s.infoStatus;
    // #320: a candidate file: proven or under test
    if (s.candidate)
        return s.candidateProven ? tr("Candidate, proven") : tr("Candidate, under test");
    // MFC GetSourceItemDisplayText, case 8 (srchybrid/DownloadListCtrl.cpp:520-547)
    const bool ext = thePrefs.showExtControls();
    QString text;
    if (!s.a4af) {
        text = downloadStateText(s.downloadState, s.remoteQueueFull);
        if (!text.isEmpty() && s.sourceFrom == static_cast<int>(SourceFrom::HttpCache))
            text += QStringLiteral(" (%1)").arg(tr("HTTP Cache"));
    } else {
        text = tr("Asked for another file");
        if (ext) {
            QString detail;
            if (s.noNeededHere)
                detail = downloadStateText(QStringLiteral("NoNeededParts"), false);
            else if (s.downloadState == QLatin1String("Downloading"))
                detail = downloadStateText(s.downloadState, false);
            else if (s.swapSuspended)
                detail = tr("Swap blocked");
            if (!detail.isEmpty())
                text += QStringLiteral(" (%1)").arg(detail);
            if (!s.otherFileName.isEmpty())
                text += QStringLiteral(": \"%1\"").arg(s.otherFileName);
        }
    }
    if (ext && s.hasOtherRequests)
        text += u'*';
    return text;
}

int DownloadListModel::rowOfUid(quintptr uid) const
{
    const auto it = std::ranges::lower_bound(m_downloads, uid, {}, &DownloadRow::uid);
    return it != m_downloads.end() && it->uid == uid ? static_cast<int>(it - m_downloads.begin()) : -1;
}

int DownloadListModel::numberOf(const QModelIndex& index) const
{
    if (!index.isValid() || isSourceRow(index))
        return -1;
    const auto& uids = level(index.internalId());
    return index.row() < static_cast<int>(uids.size()) ? rowOfUid(uids[static_cast<size_t>(index.row())]) : -1;
}

const std::vector<quintptr>& DownloadListModel::level(quintptr parentUid) const
{
    static const std::vector<quintptr> none;
    const auto it = m_levels.find(parentUid);
    return it != m_levels.end() ? it->second : none;
}

void DownloadListModel::removeFromLevel(quintptr parentUid, const std::function<bool(const DownloadRow&)>& gone)
{
    const auto it = m_levels.find(parentUid);
    if (it == m_levels.end())
        return;
    auto& uids = it->second;
    const auto goes = [&](int row) { return gone(m_downloads[static_cast<size_t>(rowOfUid(uids[static_cast<size_t>(row)]))]); };
    for (int last = static_cast<int>(uids.size()) - 1; last >= 0; --last) {
        if (!goes(last))
            continue;
        int first = last;
        while (first > 0 && goes(first - 1))
            --first;
        const quintptr from = uids[static_cast<size_t>(first)];
        const quintptr to = uids[static_cast<size_t>(last)];
        beginRemoveRows(parentUid == 0 ? QModelIndex() : indexAt(rowOfUid(parentUid)), first, last);
        uids.erase(uids.begin() + first, uids.begin() + last + 1);
        // other levels' rows may lie between them
        const auto begin = m_downloads.begin() + rowOfUid(from);
        m_downloads.erase(std::remove_if(begin, m_downloads.end(),
                                         [&](const DownloadRow& r) { return r.uid <= to && r.parentUid == parentUid; }),
                          m_downloads.end());
        endRemoveRows();
        last = first;
    }
    if (uids.empty())
        m_levels.erase(it);
}

void DownloadListModel::appendToLevel(quintptr parentUid, std::vector<DownloadRow> rows)
{
    if (rows.empty())
        return;
    auto& uids = m_levels[parentUid];
    const int first = static_cast<int>(uids.size());
    beginInsertRows(parentUid == 0 ? QModelIndex() : indexAt(rowOfUid(parentUid)), first,
                    first + static_cast<int>(rows.size()) - 1);
    for (auto& r : rows) {
        r.uid = m_nextUid++;
        r.parentUid = parentUid;
        uids.push_back(r.uid);
        m_downloads.push_back(std::move(r));
    }
    endInsertRows();
}

// ---------------------------------------------------------------------------
// DownloadSortProxy
// ---------------------------------------------------------------------------

void DownloadSortProxy::setSortHistoryEnabled(bool on)
{
    if (on == m_historyEnabled)
        return;
    m_historyEnabled = on;
    if (sortColumn() >= 0 && !m_tieBreakers.isEmpty())
        invalidate();
}

void DownloadSortProxy::setSortHistory(const QList<SortKey>& tieBreakers)
{
    m_tieBreakers.clear();
    for (const SortKey& key : tieBreakers) {
        if (m_tieBreakers.size() >= kMaxTieBreakers)
            break;
        const bool taken = std::ranges::any_of(m_tieBreakers, [&key](const SortKey& k) {
            return k.first == key.first;
        });
        if (key.first >= 0 && key.first != sortColumn() && !taken)
            m_tieBreakers.append(key);
    }
    if (m_historyEnabled && sortColumn() >= 0)
        invalidate();
}

void DownloadSortProxy::sort(int column, Qt::SortOrder order)
{
    // A new column: the one sorted so far becomes the newest tie-breaker (MFC
    // UpdateSortHistory); its own column again only flips the order.
    if (column >= 0 && sortColumn() >= 0 && column != sortColumn()) {
        m_tieBreakers.removeIf([column, prev = sortColumn()](const SortKey& k) {
            return k.first == column || k.first == prev;
        });
        m_tieBreakers.prepend({sortColumn(), sortOrder()});
        if (m_tieBreakers.size() > kMaxTieBreakers)
            m_tieBreakers.resize(kMaxTieBreakers);
    }
    SortValueProxy::sort(column, order);
}

bool DownloadSortProxy::lessThan(const QModelIndex& left, const QModelIndex& right) const
{
    if (primaryLess(left, right))
        return true;
    if (!m_historyEnabled || m_tieBreakers.isEmpty() || primaryLess(right, left))
        return false;

    // A tie: each older column decides in turn, in its own order
    for (const SortKey& key : m_tieBreakers) {
        if (key.first == left.column())
            continue;
        if (keyLess(left, right, key))
            return true;
        if (keyLess(right, left, key))
            return false;
    }
    return false;
}

bool DownloadSortProxy::primaryLess(const QModelIndex& left, const QModelIndex& right) const
{
    // Sources asking another file stay below the available ones, whatever the order
    // (MFC SortProc, srchybrid/DownloadListCtrl.cpp:1636-1637).
    if (left.parent().isValid() && right.parent().isValid()) {
        // the rows that are no source on top, whatever the order (a folder's members: no info)
        const int leftInfo = left.data(DownloadListModel::InfoRole).isValid() ? left.data(DownloadListModel::InfoRole).toInt() : 0;
        const int rightInfo = right.data(DownloadListModel::InfoRole).isValid() ? right.data(DownloadListModel::InfoRole).toInt() : 0;
        if (leftInfo != rightInfo)
            return (sortOrder() == Qt::AscendingOrder) ? leftInfo < rightInfo : rightInfo < leftInfo;
        const bool leftA4af = left.data(DownloadListModel::A4afRole).toBool();
        const bool rightA4af = right.data(DownloadListModel::A4afRole).toBool();
        if (leftA4af != rightA4af)
            return (sortOrder() == Qt::AscendingOrder) ? rightA4af : leftA4af;
    }
    return SortValueProxy::lessThan(left, right);
}

bool DownloadSortProxy::keyLess(const QModelIndex& left, const QModelIndex& right,
                                const SortKey& key) const
{
    // Qt swaps the arguments for a descending primary, so a differing order swaps them back
    const QModelIndex l = left.siblingAtColumn(key.first);
    const QModelIndex r = right.siblingAtColumn(key.first);
    return key.second == sortOrder() ? SortValueProxy::lessThan(l, r)
                                     : SortValueProxy::lessThan(r, l);
}

bool DownloadRow::canPauseOnPreview() const
{
    if (isComplete() || isEd3k())
        return false;
    // the type catches an Ogg film, which is Audio by name (#96)
    return pauseOnPreview || isPreviewableName(fileName) || fileType == QLatin1StringView(ED2KFTSTR_VIDEO);
}

} // namespace eMule
