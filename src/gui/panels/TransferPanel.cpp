#include "pch.h"
/// @file TransferPanel.cpp
/// @brief Transfer tab panel — implementation.

#include "panels/TransferPanel.h"
#include "utils/Appearance.h"

#include "app/IpcClient.h"
#include "app/UiState.h"
#include "media/PreviewApps.h"
#include "dialogs/AddSourceDialog.h"
#include "utils/FileMissingNotice.h"
#include "utils/MassRenameAction.h"
#include "utils/MoveDownloadsAction.h"
#include "utils/LocateFilesAction.h"
#include "utils/Clipboard.h"
#include "utils/ClientSelection.h"
#include "utils/Opcodes.h"
#include "controls/AbstractListView.h"
#include "controls/SortableItems.h"
#include "controls/ClientListModel.h"
#include "controls/ForwardingListModel.h"
#include "controls/CategoryFilterProxy.h"
#include "controls/CategoryTabBar.h"
#include "controls/FilterEdit.h"
#include "controls/HighSpeedCreditsLabel.h"
#include "controls/StatusFilterBar.h"
#include "controls/DownloadInfoRows.h"
#include "controls/DownloadListModel.h"
#include "controls/DownloadProgressDelegate.h"
#include "controls/Ed3kDownloadRows.h"
#include "controls/TransferToolbar.h"
#include "controls/UploadStatusDelegate.h"
#include "dialogs/CategoryDialog.h"
#include "dialogs/ClientDetailDialog.h"
#include "dialogs/CollectionViewDialog.h"
#include "dialogs/DownloadInsightDialog.h"
#include "dialogs/Ed3kFolderDetailDialog.h"
#include "dialogs/FindInListDialog.h"
#include "dialogs/RenameFileDialog.h"
#include "utils/StatusBarNotifier.h"
#include "utils/Ed3kKeyMove.h"
#include "utils/CountryFlags.h"
#include "utils/Ed2kLinkImporter.h"
#include "utils/IpcFeedback.h"
#include "utils/ListActivation.h"
#include "utils/CreditDownloadMenu.h"
#include "utils/Ed3kLinkMenu.h"
#include "utils/MenuDump.h"
#include "utils/MenuUtils.h"
#include "utils/PanelPoller.h"
#include "utils/PreviewLauncher.h"
#include "utils/TorrentLinks.h"
#include "utils/ViewNavigation.h"
#include "utils/WebServices.h"

#include "IpcMessage.h"
#include "prefs/Preferences.h"
#include "protocol/ED2KLink.h"
#include "utils/Log.h"
#include "utils/OtherFunctions.h"
#include "app/SkinIcons.h"
#include "utils/ArgStr.h"

#include <QApplication>
#include <QCborArray>
#include <QCborMap>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QCursor>
#include <QDesktopServices>
#include <QFileInfo>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFont>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QItemSelectionModel>
#include <QFileDialog>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMimeData>
#include <QMessageBox>
#include <QProcess>
#include <QScrollBar>
#include <QSortFilterProxyModel>
#include <QSplitter>
#include <QPointer>
#include <QTabBar>
#include <QTimer>
#include <QToolBar>
#include <QTreeView>
#include <QUrl>
#include <QVBoxLayout>

namespace eMule {

using namespace Ipc;

namespace {

/// DownloadRow::hash of an ed3k folder: this and its set's id
const QString kFolderHash = QStringLiteral("set|");

qint64 folderId(const QString& hash)
{
    return hash.mid(kFolderHash.size()).toLongLong();
}

/// A row of the download view: a source client, whatever level it is on
bool isSourceIndex(const QModelIndex& index)
{
    return index.isValid() && index.data(DownloadListModel::SourceRole).toBool();
}

/// A source row with a client to show: what Client Details walks over
bool isClientIndex(const QModelIndex& index)
{
    return isSourceIndex(index) && index.data(DownloadListModel::ClientRole).toBool();
}

/// A download's row, no ed3k folder: what Details walks over
bool isFileIndex(const QModelIndex& index)
{
    return index.isValid() && !isSourceIndex(index) && !index.siblingAtColumn(0).data(kFolderRowRole).toBool();
}

/// Preview of an unfinished archive shows what it holds (Archive Preview tab), never the
/// player: MFC CPartFile::PreviewFile runs archive recovery here. Network jobs have no Details.
bool previewsAsArchive(const DownloadRow* d)
{
    if (!d || d->isComplete() || d->isNetworkJob() || d->isFolder())
        return false;
    const QString type = getFileTypeByName(d->fileName);
    return type.compare(QLatin1StringView("Arc"), Qt::CaseInsensitive) == 0
        || type.compare(QLatin1StringView("Iso"), Qt::CaseInsensitive) == 0;
}

/// Cancel on this row deletes the finished file (DownloadQueue::cancelFile; ed3k: action 7)
bool cancelDeletesFile(const DownloadRow* d)
{
    return d && d->isComplete();
}

/// Cancel reads "Delete" once a selected row's file goes from disk (#197)
QString cancelActionText(const std::vector<const DownloadRow*>& rows)
{
    return std::ranges::any_of(rows, cancelDeletesFile) ? QObject::tr("Delete") : QObject::tr("&Cancel");
}

/// Any row with this fixed (non-auto) download priority — keeps a hidden menu entry visible
bool anyHasPrio(const std::vector<const DownloadRow*>& rows, QStringView prio)
{
    return std::ranges::any_of(rows, [prio](const DownloadRow* d) {
        return !d->isAutoDownPriority && d->priority == prio;
    });
}

/// Parse a CBOR map into a ClientRow — shared by uploads, download clients, known clients.
/// downloadSide: File column is the file we get from the peer (MFC DownloadClientsCtrl
/// GetRequestFile), not the one they ask from us (#90)
ClientRow parseClient(const QCborMap& m, bool downloadSide = false)
{
    ClientRow row;
    row.rowId           = m.value(QStringLiteral("rowId")).toInteger();
    row.userName        = m.value(QStringLiteral("userName")).toString();
    row.software        = m.value(QStringLiteral("software")).toString();
    row.userHash        = m.value(QStringLiteral("userHash")).toString();
    row.uploadState     = m.value(QStringLiteral("uploadState")).toString();
    row.uploadWait      = m.value(QStringLiteral("uploadWait")).toString();
    row.downloadState   = m.value(QStringLiteral("downloadState")).toString();
    row.transferredUp   = m.value(QStringLiteral("transferredUp")).toInteger();
    row.transferredDown = m.value(QStringLiteral("transferredDown")).toInteger();
    row.sessionUp       = m.value(QStringLiteral("sessionUp")).toInteger();
    row.upDatarate      = m.value(QStringLiteral("upDatarate")).toInteger();
    row.sessionDown     = m.value(QStringLiteral("sessionDown")).toInteger();
    row.downDatarate    = m.value(QStringLiteral("datarate")).toInteger();
    row.downloadedTotal = m.value(QStringLiteral("downloadedTotal")).toInteger();
    row.uploadedTotal   = m.value(QStringLiteral("uploadedTotal")).toInteger();
    row.askedCount      = m.value(QStringLiteral("askedCount")).toInteger();
    row.waitStartTime   = m.value(QStringLiteral("waitStartTime")).toInteger();
    row.partCount       = static_cast<int>(m.value(QStringLiteral("partCount")).toInteger());
    row.upPartCount     = static_cast<int>(m.value(QStringLiteral("upPartCount")).toInteger());
    row.availPartCount  = static_cast<int>(m.value(QStringLiteral("availPartCount")).toInteger());
    row.remoteQueueRank = static_cast<int>(m.value(QStringLiteral("remoteQueueRank")).toInteger());
    row.nextPosition    = static_cast<int>(m.value(QStringLiteral("nextPos")).toInteger());
    row.sourceFrom      = static_cast<int>(m.value(QStringLiteral("sourceFrom")).toInteger());
    row.ip              = static_cast<uint32_t>(m.value(QStringLiteral("ip")).toInteger());
    row.addr            = m.value(QStringLiteral("addr")).toString();
    row.cc              = m.value(QStringLiteral("cc")).toString();
    row.port            = static_cast<uint16_t>(m.value(QStringLiteral("port")).toInteger());
    row.isBanned        = m.value(QStringLiteral("isBanned")).toBool();
    row.softwareId      = static_cast<int>(m.value(QStringLiteral("softwareId")).toInteger(-1));
    row.hasCredit       = m.value(QStringLiteral("hasCredit")).toBool();
    row.isFriend        = m.value(QStringLiteral("isFriend")).toBool();
    row.isUrl           = m.value(QStringLiteral("isUrl")).toBool();
    row.noViewShared    = m.value(QStringLiteral("noViewSharedFiles")).toBool();
    row.buddy           = buddyRoleOf(m.value(QStringLiteral("buddy")).toString());
    // the clients of torrent/usenet/hoster jobs joined with ed3k (Downloading list)
    const QString network = m.value(QStringLiteral("network")).toString();
    if (network == QLatin1String("bt") || network == QLatin1String("usenet") || network == QLatin1String("hoster")) {
        row.network = network == QLatin1String("bt")       ? ClientNetwork::Bt
                      : network == QLatin1String("usenet") ? ClientNetwork::Usenet
                                                           : ClientNetwork::Hoster;
        row.noViewShared = true;
    }
    // #320: a candidate file of another network feeding a download
    if (network == QLatin1String("candidate")) {
        row.network = ClientNetwork::Candidate;
        row.noViewShared = true;
        row.candidate = candidateNetOf(m.value(QStringLiteral("candNet")).toString());
        row.candidateProven = m.value(QStringLiteral("candProven")).toBool();
        row.candidateSources = static_cast<int>(m.value(QStringLiteral("candSources")).toInteger(-1));
        if (row.candidate)
            row.software = transferNetsText({transferNetOf(*row.candidate)});
    }
    // ed3k upload queue rows (Ed3kUploadsBridge): no eD2K client behind them
    if (network == QLatin1String("ed3k")) {
        row.network = ClientNetwork::Ed3k;
        row.noViewShared = true;
        row.remoteQueueRank = static_cast<int>(m.value(QStringLiteral("queueRank")).toInteger());
        // the anonymous node's queue (hops.md §1): shown as anonymous, no address
        row.anonymous = m.value(QStringLiteral("key")).toString() == QLatin1String("Anonymous");
        row.ed3kJoin = m.value(QStringLiteral("join")).toString();
        row.ed3kProxy = m.value(QStringLiteral("proxy")).toBool();
        for (const auto& tag : m.value(QStringLiteral("joins")).toArray())
            row.ed3kJoins << tag.toString();
        if (row.anonymous)
            row.addr.clear();
        // GetClientDetails key (Ed3kUploadsBridge): a node ID is 32 hex like an eD2K user hash.
        // was: prefixed always; the Downloading list's rows carry the key already
        // ("ed3k:ed3k:..." found no client, Details showed nothing)
        if (!row.userHash.startsWith(QLatin1String("ed3k:")))
            row.userHash = (row.anonymous ? QStringLiteral("ed3k:anon:") : QStringLiteral("ed3k:")) + row.userHash;
    }

    // New fields for TODO columns
    row.uploadStartDelay = m.value(QStringLiteral("uploadStartDelay")).toInteger();
    row.uploadFilePriority = static_cast<int>(m.value(QStringLiteral("uploadFilePriority")).toInteger(-1));
    row.uploadFileAutoPriority = m.value(QStringLiteral("uploadFileAutoPriority")).toBool();
    row.uploadFileSize = m.value(QStringLiteral("uploadFileSize")).toInteger();
    if (row.network == ClientNetwork::Ed2k || row.network == ClientNetwork::Ed3k) {   // md4 / ed3k root
        row.uploadFileHash = m.value(QStringLiteral("uploadFileHash")).toString();
        row.uploadFilePath = m.value(QStringLiteral("uploadFilePath")).toString();
        row.uploadFilePartial = m.value(QStringLiteral("uploadFilePartial")).toBool();
    }
    row.uploadFileTransferred = m.value(QStringLiteral("uploadFileTransferred")).toInteger();
    row.uploadFileAllTimeTransferred =
        m.value(QStringLiteral("uploadFileAllTimeTransferred")).toInteger();
    if (const QCborValue v = m.value(QStringLiteral("scoreRatio")); !v.isUndefined())
        row.scoreRatio = v.toDouble();
    if (const QCborValue v = m.value(QStringLiteral("analyzerScore")); !v.isUndefined())
        row.analyzerScore = v.toDouble();
    row.analyzerReasons  = m.value(QStringLiteral("analyzerReasons")).toString();
    row.sources = PowerShareSources::fromCbor(m);
    row.isConnected      = m.value(QStringLiteral("isConnected")).toBool();
    row.remoteQueueFull  = m.value(QStringLiteral("remoteQueueFull")).toBool();
    row.kadPort          = static_cast<int>(m.value(QStringLiteral("kadPort")).toInteger());
    row.kadVersion       = static_cast<int>(m.value(QStringLiteral("kadVersion")).toInteger());
    row.reqFileSize      = m.value(QStringLiteral("reqFileSize")).toInteger();
    if (const QCborArray spm = m.value(QStringLiteral("sourcePartMap")).toArray(); !spm.isEmpty()) {
        row.partMap.resize(spm.size());
        for (qsizetype j = 0; j < spm.size(); ++j)
            row.partMap[j] = static_cast<char>(spm[j].toInteger(0));
    }

    // On Queue columns and the Obtained Parts bar
    row.queueRating        = m.value(QStringLiteral("queueRating")).toInteger();
    row.queueScore         = m.value(QStringLiteral("queueScore")).toInteger();
    row.lastUpRequestDelay = m.value(QStringLiteral("lastUpRequestDelay")).toInteger();
    row.hasLowID           = m.value(QStringLiteral("hasLowID")).toBool();
    row.natRoute           = m.value(QStringLiteral("natRoute")).toString();
    row.addNextConnect     = m.value(QStringLiteral("addNextConnect")).toBool();
    if (const QCborMap bar = m.value(QStringLiteral("upStatus")).toMap(); !bar.isEmpty()) {
        row.upStatus.fileSize = bar.value(QStringLiteral("fileSize")).toInteger();
        row.upStatus.partSize = bar.value(QStringLiteral("partSize")).toInteger();
        // Bit-packed on the wire, one bit per part
        const QByteArray packed = bar.value(QStringLiteral("parts")).toByteArray();
        row.upStatus.parts = QByteArray(row.upPartCount, '\0');
        for (int i = 0; i < row.upPartCount && i / 8 < packed.size(); ++i)
            row.upStatus.parts[i] = static_cast<char>((static_cast<uint8_t>(packed[i / 8]) >> (i % 8)) & 1);
        for (const auto& part : bar.value(QStringLiteral("next")).toArray())
            row.upStatus.nextParts.push_back(static_cast<int>(part.toInteger()));
        for (const auto& range : bar.value(QStringLiteral("sent")).toArray()) {
            const QCborArray pair = range.toArray();
            row.upStatus.sentRanges.emplace_back(pair.at(0).toInteger(), pair.at(1).toInteger());
        }
    }
    row.upStatus.greyed = m.value(QStringLiteral("upBarGreyed")).toBool();
    row.slotNumber = static_cast<int>(m.value(QStringLiteral("slot")).toInteger());

    // Upload lists: their requested file first; Downloading list: our requested file first
    const QString upName  = m.value(QStringLiteral("uploadFileName")).toString();
    const QString reqName = m.value(QStringLiteral("reqFileName")).toString();
    row.fileName = downloadSide ? reqName : upName;
    if (row.fileName.isEmpty())
        row.fileName = downloadSide ? upName : reqName;
    if (row.fileName.isEmpty())
        row.fileName = m.value(QStringLiteral("fileName")).toString();
    return row;
}

/// MFC priority integer constants matching PartFile.h
constexpr int PrVeryLow = 4;
constexpr int PrLow     = 0;
constexpr int PrNormal  = 1;
constexpr int PrHigh    = 2;
constexpr int PrVeryHigh = 3;


} // anonymous namespace

TransferPanel::TransferPanel(QWidget* parent)
    : QWidget(parent)
{
    setupUi();

    m_poller = new PanelPoller(this, [this] { onRefreshTimer(); });
}

TransferPanel::~TransferPanel() = default;

void TransferPanel::switchToSubTab(int index)
{
    if (index >= 0 && index < ClientViewCount)
        setBottomView(index);
}

void TransferPanel::switchToTopView(int index)
{
    if (index >= 0 && index <= ClientViewCount)
        setTopView(index);
}

void TransferPanel::setStreamToken(const QString& token)
{
    m_streamToken = token;
    // The tab bar needs it too: "Open Incoming Folder" against a remote core
    // goes through the web server's browse page.
    m_categoryTabBar->setStreamToken(token);
    updateOpenFileAction();
}

void TransferPanel::setIpcClient(IpcClient* client)
{
    m_ipc = client;
    // row-update pushes only while this list is on screen
    m_poller->setOnScreenHook(client ? client->pushGroupHold(Ipc::PushGroupTransfers) : nullptr);
    m_categoryTabBar->setIpcClient(client);
    if (client && MenuDump::level() > 0 && !findChild<QTimer*>(QStringLiteral("menuDump"))) {
        auto* dump = new QTimer(this);
        dump->setObjectName(QStringLiteral("menuDump"));
        connect(dump, &QTimer::timeout, this, &TransferPanel::dumpEd3kMenus);
        dump->start(20'000);
    }

    auto clearAll = [this] {
        m_ed2kRows.clear();
        m_ed3kRows.clear();
        m_knownRows.clear();
        m_downloadModel->clear();
        for (const auto& slot : m_clients)
            if (slot.model)
                slot.model->clear();
        m_forwardingModel->clear();
        m_queueCount = -1;
        m_queueReachable = -1;
        updateNetworkCounts();
        updateToolbarLabels();
    };

    if (!m_ipc) {
        m_poller->setEnabled(false);
        clearAll();
        return;
    }

    connect(m_ipc, &IpcClient::connected, this, [this]() {
        m_poller->setInterval(m_ipc->pollingInterval());
        m_poller->setEnabled(true);
        // Not on the poll timer: the list changes only when someone edits it,
        // and the tab bar has to exist before the first download arrives.
        m_categoryTabBar->requestCategories();
    });
    connect(m_ipc, &IpcClient::disconnected, this, [this, clearAll]() {
        m_poller->setEnabled(false);
        clearAll();
    });

    // Push events pull the next poll forward rather than issuing their own
    // refetch. PushDownloadUpdate alone fires once per source added or removed
    // on every download, and answering each one with a full list refetch — on
    // top of the poll that was going to fetch it anyway — is what made the
    // socket unusable for anything else during a busy transfer.
    auto nudge = [this](const IpcMessage&) { m_poller->nudge(); };
    connect(m_ipc, &IpcClient::downloadAdded,       this, nudge);
    connect(m_ipc, &IpcClient::downloadRemoved,     this, nudge);
    connect(m_ipc, &IpcClient::downloadUpdated,     this, nudge);
    connect(m_ipc, &IpcClient::uploadUpdated,       this, nudge);
    connect(m_ipc, &IpcClient::knownClientsChanged, this, nudge);
    // was: the whole ed3k list with its push; now its changes are asked for
    connect(m_ipc, &IpcClient::ed3kDownloadsChanged, this, [this] {
        if (m_poller->isPolling() && m_topView == TopView::Downloads)
            requestEd3kDownloads();
    });
    // batch 15: a download moved key, or hiding moved (the ed3k Key column)
    connect(m_ipc, &IpcClient::ed3kHideChanged, this, [this] { requestEd3kDownloads(); });

    // Another GUI — or this one's own edit — changed the list.
    connect(m_ipc, &IpcClient::categoriesChanged, this,
            [this](const IpcMessage&) { m_categoryTabBar->requestCategories(); });

    // "Clients on queue: N" sits under the bottom pane whichever list is showing, but
    // the count is all it needs. Taking it off the stats push — which the daemon
    // broadcasts about once a second anyway — is what lets the tick skip GetUploads
    // when neither queue list is up.
    connect(m_ipc, &IpcClient::statsUpdated, this, [this](const IpcMessage& msg) {
        const QCborValue waiting = msg.fieldMap(0).value(QStringLiteral("upWaiting"));
        if (waiting.isInteger()) {
            m_queueCount = static_cast<int>(waiting.toInteger());
            m_queueReachable = static_cast<int>(
                msg.fieldMap(0).value(QStringLiteral("upReachable")).toInteger(-1));
            updateToolbarLabels();
        }
    });

    if (m_ipc->isConnected()) {
        m_poller->setInterval(m_ipc->pollingInterval());
        m_poller->setEnabled(true);
    }
}

// ---------------------------------------------------------------------------
// Slots
// ---------------------------------------------------------------------------

void TransferPanel::onRefreshTimer()
{
    // Fetch only what is mounted. A list lives in at most one pane, so this is two
    // lists at most — one when the top pane is on Downloads. Everything skipped here
    // is expensive to skip for a hidden list: GetKnownClients serialises every client
    // the session has seen and GetDownloadClients walks every PartFile against every
    // one of its sources. applyViews() refreshes on a switch, so a list just switched
    // to is never left blank.
    const int topClient = (m_topView == TopView::Downloads)
                        ? -1 : m_topView - TopView::TopClientFirst;
    auto onScreen = [this, topClient](int clientView) {
        return clientView == topClient || clientView == m_bottomView;
    };

    if (m_topView == TopView::Downloads)
        requestDownloads();

    // One GetUploads reply fills both the Uploading and the On Queue list.
    if (onScreen(Uploading) || onScreen(OnQueue))
        requestUploads();
    if (onScreen(Downloading))
        requestDownloadClients();
    if (onScreen(Known))
        requestKnownClients();
    if (onScreen(Forwarding))
        requestForwarding();
}

void TransferPanel::onDownloadContextMenu(const QPoint& pos)
{
    // Check if the right-click is on a source (child) row — show client menu instead
    const QModelIndex proxyIdx = m_downloadView->indexAt(pos);
    if (proxyIdx.isValid()) {
        const QModelIndex catSrcIdx = m_categoryProxy->mapToSource(proxyIdx);
        const QModelIndex srcIdx = m_downloadProxy->mapToSource(catSrcIdx);
        if (m_downloadModel->isSourceRow(srcIdx)) {
            if (const auto* src = m_downloadModel->sourceAt(srcIdx))
                showSourceContextMenu(*src, m_downloadModel->hashOf(srcIdx),
                                      m_downloadView->viewport()->mapToGlobal(pos));
            return;
        }
    }

    // Collect all selected download hashes and rows
    QStringList allHashes = saveDownloadSelectionMulti();
    // one ed3k folder has its own entries; among others it stands for its files
    if (allHashes.size() > 1)
        allHashes = filesOf(allHashes);
    const auto selCount = allHashes.size();
    const bool hasSel = (selCount > 0);
    const bool singleSel = (selCount == 1);

    // For single-selection state checks, resolve the first selected download
    const DownloadRow* dl = nullptr;
    QString singleHash;
    if (singleSel) {
        singleHash = allHashes.first();
        for (int i = 0; i < m_downloadModel->downloadCount(); ++i) {
            if (m_downloadModel->hashAt(i) == singleHash) {
                dl = m_downloadModel->downloadAt(i);
                break;
            }
        }
    }

    // For multi-selection state checks, collect all selected download rows
    std::vector<const DownloadRow*> selectedDls;
    if (hasSel) {
        for (const QString& h : allHashes) {
            for (int i = 0; i < m_downloadModel->downloadCount(); ++i) {
                if (m_downloadModel->hashAt(i) == h) {
                    selectedDls.push_back(m_downloadModel->downloadAt(i));
                    break;
                }
            }
        }
    }

    // Rebuild menu each time to capture the current state
    if (!m_downloadMenu)
        m_downloadMenu = new QMenu(this);
    else
        m_downloadMenu->clear();


    // -- 1. Priority (Download) submenu --
    auto* prioMenu = m_downloadMenu->addMenu(menuIcon("FilePriority.ico"), tr("Priority (Download)"));
    prioMenu->setEnabled(hasSel);
    if (hasSel) {
        auto prioStr = [](int prio) -> QString {
            switch (prio) {
            case PrVeryLow:  return QStringLiteral("veryLow");
            case PrLow:      return QStringLiteral("low");
            case PrNormal:   return QStringLiteral("normal");
            case PrHigh:     return QStringLiteral("high");
            case PrVeryHigh: return QStringLiteral("veryHigh");
            default:         return {};
            }
        };
        auto allMatchPrio = [&](int prio) {
            const QString ps = prioStr(prio);
            return std::all_of(selectedDls.begin(), selectedDls.end(),
                [&](const DownloadRow* d) { return !d->isAutoDownPriority && d->priority == ps; });
        };
        auto allAuto = [&]() {
            return std::all_of(selectedDls.begin(), selectedDls.end(),
                [](const DownloadRow* d) { return d->isAutoDownPriority; });
        };
        auto addPrioAction = [&](const QString& text, int prio) {
            auto* act = prioMenu->addAction(text, this, [this, allHashes, prio]() {
                sendSetPriorityBatch(allHashes, prio, false);
            });
            if (allMatchPrio(prio))
                act->setCheckable(true), act->setChecked(true);
        };
        addPrioAction(tr("Low"),    PrLow);
        addPrioAction(tr("Normal"), PrNormal);
        addPrioAction(tr("High"),   PrHigh);
        prioMenu->addSeparator();
        // Very Low/High are not in MFC's menu: advanced mode, or while a file has one
        if (thePrefs.showExtControls() || anyHasPrio(selectedDls, u"veryLow"))
            addPrioAction(tr("Very Low"),  PrVeryLow);
        if (thePrefs.showExtControls() || anyHasPrio(selectedDls, u"veryHigh"))
            addPrioAction(tr("Very High"), PrVeryHigh);
        prioMenu->addSeparator();
        auto* autoAct = prioMenu->addAction(tr("Auto"), this, [this, allHashes]() {
            sendSetPriorityBatch(allHashes, PrNormal, true);
        });
        if (allAuto())
            autoAct->setCheckable(true), autoAct->setChecked(true);
    }

#ifdef EMULE_CREDIT_DOWNLOAD_MENU
    {
        QStringList unfinished;
        bool ed3k = false;
        for (const DownloadRow* d : selectedDls) {
            if (d->isComplete())
                continue;
            ed3k = ed3k || d->isEd3k();
            if (!d->isNetworkJob() && !d->isFolder())   // no root known here
                unfinished << d->hash;
        }
        CreditDownloadMenu::add(m_downloadMenu, this, m_ipc, unfinished, ed3k);
    }
#endif

    m_downloadMenu->addSeparator();

    // -- 2. Pause / Stop / Resume (batch — enabled if ANY selected supports the action) --
    {
        auto* pauseAct = m_downloadMenu->addAction(menuIcon("Pause.ico"), tr("&Pause"), this, [this, allHashes]() {
            sendDownloadActionBatch(allHashes, 0);
        });
        bool canPause = std::any_of(selectedDls.begin(), selectedDls.end(), [](const DownloadRow* d) {
            return !d->isPaused && !d->isStopped && d->status != QStringLiteral("complete");
        });
        pauseAct->setEnabled(hasSel && canPause);
        showListKey(pauseAct, ListKey::Pause);
    }
    {
        auto* stopAct = m_downloadMenu->addAction(menuIcon("Stop.ico"), tr("&Stop"), this, [this, allHashes]() {
            sendStopDownloadBatch(allHashes);
        });
        bool canStop = std::any_of(selectedDls.begin(), selectedDls.end(), [](const DownloadRow* d) {
            return !d->isStopped && d->status != QStringLiteral("complete");
        });
        stopAct->setEnabled(hasSel && canStop);
        showListKey(stopAct, ListKey::Stop);
    }
    {
        auto* resumeAct = m_downloadMenu->addAction(menuIcon("Start.ico"), tr("&Resume"), this, [this, allHashes]() {
            sendDownloadActionBatch(allHashes, 1);
        });
        bool canResume = std::any_of(selectedDls.begin(), selectedDls.end(), [](const DownloadRow* d) {
            return d->isPaused || d->isStopped || !d->missing.isEmpty() || d->status == QStringLiteral("error");
        });
        resumeAct->setEnabled(hasSel && canResume);
        showListKey(resumeAct, ListKey::Resume);
    }

    m_downloadMenu->addSeparator();

    // -- 3. Cancel / Delete (batch, with confirmation) --
    {
        auto* cancelAct = m_downloadMenu->addAction(menuIcon("Cancel.ico"), cancelActionText(selectedDls),
                                                    this, &TransferPanel::cancelSelectedDownloads);
        cancelAct->setEnabled(hasSel);
        // Del only clears a finished file from the list (removeSelectedDownloads)
        if (std::none_of(selectedDls.begin(), selectedDls.end(), [](const DownloadRow* d) { return d->isComplete(); }))
            showListKey(cancelAct, ListKey::Remove);
    }

    m_downloadMenu->addSeparator();

    // -- 4. Open File / Preview / Details / Comments --
    const bool ext = thePrefs.showExtControls();
    const bool anyUnfinished = std::any_of(selectedDls.begin(), selectedDls.end(),
        [](const DownloadRow* d) { return !d->isComplete(); });
    const bool allUnfinished = hasSel && std::all_of(selectedDls.begin(), selectedDls.end(),
        [](const DownloadRow* d) { return !d->isComplete(); });
    // Details and Comments open on the row the menu was asked for (or the first selected)
    const QString focusHash = singleSel ? singleHash : (hasSel ? allHashes.first() : QString{});

    const bool folder = dl && dl->isFolder();
    QAction* openAct = folder
        ? m_downloadMenu->addAction(menuIcon("FolderOpen.ico"), tr("Open Folder"), this,
                                    [this, singleHash]() { sendOpenFolder(singleHash); })
        : m_downloadMenu->addAction(menuIcon("FileOpen.ico"), tr("&Open File"), this,
                                    [this, singleHash]() { openDownload(singleHash); });
    openAct->setEnabled(singleSel && canOpenDownload(dl));
    showListKey(openAct, ListKey::Activate);

    // Open File and Preview are both needed, not the same:
    // - Open File: complete files. Local core: system default app; remote core: media plays
    //   in the player of Options over the stream
    // - Preview: unfinished media / archives, in the preview app or player. Grey once
    //   complete (isPreviewPossible, as MFC); the toolbar's Preview still plays those
    // Advanced mode: a Preview submenu with the per-file preview settings
    // (MFC DownloadListCtrl.cpp:1903-1913)
    const bool canPreview = singleSel && dl && (dl->isPreviewPossible || previewsAsArchive(dl));
    QMenu* previewHost = m_downloadMenu;
    if (ext)
        previewHost = m_downloadMenu->addMenu(menuIcon("Preview.ico"), tr("Pre&view"));
    {
        auto* act = previewHost->addAction(menuIcon("Preview.ico"), tr("Pre&view"), this,
                                           [this, singleHash]() { sendPreview(singleHash); });
        act->setEnabled(canPreview);
    }
    // "Preview with": every application of PreviewApps.dat (MFC GetAllMenuEntries)
    if (const PreviewApps& apps = previewApps(); apps.count() > 0) {
        auto* withMenu = previewHost->addMenu(tr("Preview with"));
        const bool enough = singleSel && dl && !folder && !dl->isComplete() && dl->completedSize >= 16 * 1024;
        for (int i = 0; i < apps.count(); ++i) {
            auto* act = withMenu->addAction(apps.apps().at(static_cast<size_t>(i)).title, this,
                [this, singleHash, i]() { previewWith(singleHash, i); });
            act->setEnabled(enough);
        }
        withMenu->setEnabled(singleSel);
    }
    if (ext) {
        const bool allPausing = hasSel && std::all_of(selectedDls.begin(), selectedDls.end(),
            [](const DownloadRow* d) { return d->pauseOnPreview; });
        auto* pauseAct = previewHost->addAction(tr("Pause when preview is possible"), this,
            [this, allHashes, allPausing]() { sendPreviewFlags(allHashes, -1, allPausing ? 0 : 1); });
        pauseAct->setCheckable(true);
        pauseAct->setChecked(allPausing);
        // ed3k downloads do not pause on preview
        pauseAct->setEnabled(std::any_of(selectedDls.begin(), selectedDls.end(),
            [](const DownloadRow* d) { return !d->isComplete() && !d->isEd3k(); }));

        // Pointless while the option does it for every file
        if (!thePrefs.previewPrio()) {
            const bool allPrio = hasSel && std::all_of(selectedDls.begin(), selectedDls.end(),
                [](const DownloadRow* d) { return d->previewPrio; });
            auto* prioAct = previewHost->addAction(tr("Increase priority for preview parts"), this,
                [this, allHashes, allPrio]() { sendPreviewFlags(allHashes, allPrio ? 0 : 1, -1); });
            prioAct->setCheckable(true);
            prioAct->setChecked(allPrio);
            prioAct->setEnabled(anyUnfinished);
        }
    }

    // Several files open one combined sheet (MFC DownloadListCtrl.cpp:2383-2400)
    QAction* detailsAct = m_downloadMenu->addAction(menuIcon("FileInfo.ico"), tr("&Details..."), this,
        [this, focusHash, allHashes]() {
            if (allHashes.size() > 1)
                fetchAndShowFileDetails(allHashes, FileDetailDialog::General);
            else
                showDownloadDetails(focusHash);
        });
    detailsAct->setEnabled(hasSel);
    showListKey(detailsAct, ListKey::Details);
    {
        auto* act = m_downloadMenu->addAction(menuIcon("Search.ico"), tr("Why Is This Slow?"), this,
                                              [this, singleHash]() { showInsight(singleHash); });
        act->setEnabled(singleSel && dl && !folder && !dl->isComplete());
    }
    {
        auto* act = m_downloadMenu->addAction(menuIcon("FileComments.ico"), tr("Comme&nts..."), this,
            [this, focusHash, allHashes]() {
                if (allHashes.size() > 1)
                    fetchAndShowFileDetails(allHashes, FileDetailDialog::Comments);
                else
                    showComments(focusHash);
            });
        act->setEnabled(hasSel);
    }

    // The bold entry is what a double click does (MFC DownloadListCtrl.cpp:997-1002)
    if (thePrefs.transferDoubleClick())
        setMenuDefaultAction(m_downloadMenu, openAct->isEnabled() ? openAct : nullptr);
    else
        setMenuDefaultAction(m_downloadMenu, detailsAct->isEnabled() ? detailsAct : nullptr);

    // Import parts from a file that has some of this download's data. MFC hides the
    // entry behind a Tweaks option; here it is an advanced-mode entry.
    if (ext) {
        const bool importing = singleSel && dl && dl->fileOp == 4;   // PartFileOp::ImportParts
        auto* act = m_downloadMenu->addAction(
            importing ? tr("Stop Import parts to file") : tr("Import parts to file..."), this,
            [this, singleHash, importing]() { importParts(singleHash, importing); });
        act->setEnabled(singleSel && dl && !dl->isComplete() && (importing || !dl->hashsetNeeded));

        // MorphXT MP_MASSRENAME: unfinished files change their name, finished ones on disk
        auto* renameAct = m_downloadMenu->addAction(menuIcon("FileRename.ico"), tr("Mass Rename..."), this,
            [this, allHashes]() {
                QList<MassRenameDialog::Item> items;
                for (const QString& hash : allHashes) {
                    if (const DownloadRow* d = m_downloadModel->findByHash(hash))
                        items.append(MassRenameDialog::Item{d->hash, d->fileName, {}});
                }
                QPointer<TransferPanel> self(this);
                MassRenameAction::run(this, m_ipc, std::move(items), [self] {
                    if (self)
                        self->requestDownloads();
                });
            });
        renameAct->setEnabled(hasSel);

        // #187: the unfinished data to another folder (out of disk space, mostly)
        auto* moveAct = m_downloadMenu->addAction(menuIcon("Folders.ico"), MoveDownloadsAction::menuText(), this,
                                                  [this, allHashes]() { moveDownloadsToFolder(allHashes); });
        moveAct->setEnabled(anyUnfinished && std::ranges::any_of(selectedDls, [](const DownloadRow* d) {
            return d->status != QLatin1String("completing") && d->fileOp == 0;
        }));
        // #224/#251: a folder with files of the downloads (eD2K and ed3k joins): copied from there
        m_downloadMenu->addAction(menuIcon("Folders.ico"), LocateFilesAction::menuText(), this, [this]() {
            QPointer<TransferPanel> self(this);
            LocateFilesAction::run(this, m_ipc, QString(), [self] {
                if (self)
                    self->requestDownloads();
            });
        });
    }

    m_downloadMenu->addSeparator();

    // -- 5. Clear Completed (greyed out when no completed downloads) --
    {
        bool hasCompleted = false;
        for (int i = 0; i < m_downloadModel->downloadCount(); ++i) {
            if (m_downloadModel->downloadAt(i)->status == QStringLiteral("complete")) {
                hasCompleted = true;
                break;
            }
        }
        auto* clearAct = m_downloadMenu->addAction(menuIcon("DeleteAll.ico"), tr("C&lear Completed"), this, [this]() {
            sendClearCompleted();
        });
        clearAct->setEnabled(hasCompleted);
    }

    // "Source Handling", advanced mode (MFC DownloadListCtrl.cpp:1925-1929, :1011-1015)
    if (ext) {
        auto* sourcesMenu = m_downloadMenu->addMenu(tr("Source Handling"));
        auto* addAct = sourcesMenu->addAction(tr("Add Sources..."), this,
            [this, singleHash]() { showAddSources(singleHash); });
        addAct->setEnabled(singleSel && dl && !dl->isComplete() && !dl->isStopped);
        auto* limitAct = sourcesMenu->addAction(tr("Source Limit..."), this,
            [this, allHashes]() { askSourceLimit(allHashes); });
        limitAct->setEnabled(allUnfinished);
        auto* swapAct = sourcesMenu->addAction(tr("Swap All A4AF Sources to This File"), this,
            [this, singleHash]() {
                if (!IpcFeedback::requireConnection(m_ipc, tr("cannot swap sources.")))
                    return;
                IpcMessage msg(IpcMsgType::SwapA4AFToFile);
                msg.append(singleHash);
                m_ipc->sendRequest(std::move(msg), [this](const IpcMessage& resp) {
                    if (resp.type() == IpcMsgType::Result && resp.fieldBool(0))
                        StatusBarNotifier::post(tr("%n A4AF source(s) swapped to this file.", nullptr,
                                                   static_cast<int>(resp.fieldInt(1))));
                    requestDownloads();
                });
            });
        swapAct->setEnabled(singleSel && dl && dl->a4afSrcCount > 0 && !dl->isComplete()
                            && !dl->isStopped);
        sourcesMenu->setEnabled(hasSel);
    }

    m_downloadMenu->addSeparator();

    // -- 6. Copy eD2K Links / eD2K Links... / Paste eD2K Links --
    // MFC shows one of the first two, picked by the hidden ShowCopyEd2kLinkCmd INI key
    // (DownloadListCtrl.cpp:1935-1938); both here (issue #42)
    {
        auto* act = m_downloadMenu->addAction(menuIcon("eD2kLink.ico"), tr("Copy eD2K &Links"), this, [this, allHashes]() {
            copyEd2kLinks(allHashes);
        });
        act->setEnabled(hasSel);
        showListKey(act, ListKey::Copy);
    }
    {
        auto* act = m_downloadMenu->addAction(menuIcon("eD2kLink.ico"), tr("eD2K Links..."), this, [this, allHashes]() {
            fetchAndShowFileDetails(allHashes, FileDetailDialog::Ed2kLink);
        });
        act->setEnabled(hasSel);
    }
    {
        // one entry for both networks: each link goes to its own handler
        auto* pasteAct = m_downloadMenu->addAction(menuIcon("eD2kLinkPaste.ico"), pasteLinksText());
        const QString clipText = QApplication::clipboard()->text().trimmed();
        // Everything importLinks() below can act on, which includes HTTP Cache
        // configuration links — those start no download, but pasting one here is a
        // legitimate way to apply it, and greying the entry hid that entirely.
        Ed2kLinkImporter::LinkKinds kinds;
        if (!thePrefs.disableEd2k())
            kinds |= Ed2kLinkImporter::LinkKind::File | Ed2kLinkImporter::LinkKind::HttpCache
                   | Ed2kLinkImporter::LinkKind::Other;
        if (thePrefs.ed3kEnabled())
            kinds |= Ed2kLinkImporter::LinkKind::Ed3k;
        const bool hasImportableLink = Ed2kLinkImporter::linkKindsIn(clipText) & kinds;
        pasteAct->setEnabled(hasImportableLink && m_ipc && m_ipc->isConnected());
        connect(pasteAct, &QAction::triggered, this, &TransferPanel::pasteDownloadLinks);
        showListKey(pasteAct, ListKey::Paste);
    }
    // was: a separate "Paste ed3k Links" (Ed3kLinkMenu::addPasteAction), now in the entry above
    // their ed3k:file counterparts (no MFC original): eD2K rows by their root once hashed
    {
        if (folder) {
            m_downloadMenu->addAction(menuIcon("eD2kLink.ico"), folderLinkText(), this,
                                      [this, singleHash]() { copyFolderLink(singleHash); });
        } else {
            QList<Ed3kLinkMenu::File> files;
            for (const DownloadRow* d : selectedDls)
                files.append({d->hash, d->fileName, d->fileSize});
            // "ed3k Links..." is a tab of File Details, as "eD2K Links..." is
            Ed3kLinkMenu::addActions(m_downloadMenu, this, m_ipc, files, [this, allHashes] {
                fetchAndShowFileDetails(allHashes, FileDetailDialog::Ed3kLink);
            });
        }
    }
    // was: "ed3k Sets..." here on every file; now a button of the ed3k Kad window (global)

    m_downloadMenu->addSeparator();

    // -- 7. Find / Search Related --
    {
        auto* findAct = m_downloadMenu->addAction(menuIcon("Search.ico"), tr("Find..."));
        connect(findAct, &QAction::triggered, this, &TransferPanel::showFindDialog);
        showListKey(findAct, ListKey::Find);
    }
    // Always there in advanced mode, for the whole selection; greyed unless the server
    // answers it (MFC DownloadListCtrl.cpp:1020, SearchResultsWnd.cpp:1658-1692).
    if (thePrefs.showExtControls()) {
        QStringList names;
        for (const DownloadRow* d : selectedDls)
            names << d->fileName;
        auto* act = m_downloadMenu->addAction(menuIcon("KadFileSearch.ico"), tr("Search Related Files"),
            this, [this, allHashes, names]() { searchRelated(allHashes, names); });
        // Without a server that answers it, one file can still be searched by name
        act->setEnabled(hasSel && (m_relatedSearchSupported || singleSel));
    }
    // Web Services submenu — external file lookup links from webservices.dat. Shown
    // greyed without exactly one file: less confusing than an entry that comes and goes.
    // Advanced mode only.
    if (thePrefs.showExtControls()) {
        auto* webMenu = m_downloadMenu->addMenu(menuIcon("Web.ico"), tr("&Web Services"));
        // an ed3k row: hash is its root, the eD2K hash unknown
        if (singleSel && dl && !dl->isNetworkJob() && !folder)
            WebServices::instance().populateFileMenu(webMenu, dl->isEd3k() ? QString() : dl->hash, dl->fileName,
                                                      static_cast<uint64_t>(dl->fileSize),
                                                      dl->isEd3k() ? dl->hash : QString());
        webMenu->setEnabled(!webMenu->isEmpty());
    }

    m_downloadMenu->addSeparator();

    // -- 8. Assign To Category (batch) --
    {
        auto* catMenu = m_downloadMenu->addMenu(menuIcon("Category.ico"), tr("Assign To Category"));
        // Index 0 is not a category to assign *to* — picking it takes the file
        // out of whatever category it is in, which is why MFC labels it
        // "(Unassign)" rather than "All" (srchybrid/DownloadListCtrl.cpp:1170).
        // "New..." first: make a category and file the selection in it (MFC MP_NEWCAT)
        catMenu->addAction(tr("New..."), this, [this, allHashes]() {
            m_categoryTabBar->addCategory(
                [this, allHashes](int index) { sendSetCategoryBatch(allHashes, index); });
        });
        auto* allAct = catMenu->addAction(tr("(Unassign)"), this, [this, allHashes]() {
            sendSetCategoryBatch(allHashes, 0);
        });
        // Nothing to take out when no selected file is in a category
        allAct->setEnabled(std::any_of(selectedDls.begin(), selectedDls.end(),
            [](const DownloadRow* d) { return d->category > 0; }));
        if (m_categoryTabBar->categories().size() > 1)
            catMenu->addSeparator();
        for (int i = 1; i < m_categoryTabBar->categories().size(); ++i) {
            catMenu->addAction(m_categoryTabBar->categoryTitle(i), this,
                [this, allHashes, i]() { sendSetCategoryBatch(allHashes, i); });
        }
        catMenu->setEnabled(hasSel);
    }

    // Only while the bar is closed (MFC DownloadListCtrl.cpp:1035-1039)
    if (!theUiState.showDownloadToolbar()) {
        m_downloadMenu->addSeparator();
        m_downloadMenu->addAction(tr("Show Toolbar"), this,
                                  [this] { setDownloadToolbarShown(true); });
    }

    // ed3k rows only: what the ed3k list does (Ed3kDownloadControl, open, preview, the
    // pages of Details, its NOTE comments); the eD2K-only entries (sources, eD2K links, ...) are off
    if (hasSel && std::all_of(selectedDls.begin(), selectedDls.end(), [](const DownloadRow* d) { return d && d->isEd3k(); })) {
        // "Preview" is the action or, in ext mode, its submenu (own entries gated above)
        const QSet<QString> ed3kActions{tr("Priority (Download)"), tr("&Pause"), tr("&Stop"), tr("&Resume"), tr("&Cancel"),
                                        tr("Delete"), tr("&Details..."), tr("Why Is This Slow?"), tr("Comme&nts..."),
                                        tr("&Open File"), tr("Pre&view"), tr("Preview with"), tr("C&lear Completed"),
                                        tr("Assign To Category"),
                                        pasteLinksText(), tr("Find..."), tr("Show Toolbar"),
                                        MoveDownloadsAction::menuText(), LocateFilesAction::menuText(), Ed3kLinkMenu::copyText(),
                                        Ed3kLinkMenu::showText(), tr("Mass Rename..."),
                                        tr("Source Handling"), tr("Search Related Files"), tr("&Web Services")};
        for (QAction* act : m_downloadMenu->actions())
#ifdef EMULE_CREDIT_DOWNLOAD_MENU
            if (act->text() != CreditDownloadMenu::menuText())   // gated above
#endif
            if (!act->isSeparator() && !ed3kActions.contains(act->text()))
                act->setEnabled(false);
        // Source Handling as eD2K's: Add Sources takes a URL (ws=), Source Limit, A4AF swap
        // related files: a search for the name, one file (the server's list needs MD4)
        for (QAction* act : m_downloadMenu->actions())
            if (act->text() == tr("Search Related Files"))
                act->setEnabled(singleSel);
        // single transfer mode rows: their own network acts (pause, resume, cancel, open);
        // priority and category only Usenet has; no ed3k root, link or key behind them
        if (std::ranges::any_of(selectedDls, &DownloadRow::isNetworkJob)) {
            const bool usenetOnly = std::ranges::all_of(selectedDls, [](const DownloadRow* d) {
                return d->ed3kNetwork == QLatin1String("usenet");
            });
            // was: Details and Preview off too; now the job's own network shows them
            QSet<QString> off{tr("Comme&nts..."), tr("Preview with"), MoveDownloadsAction::menuText(),
                              Ed3kLinkMenu::copyText(), Ed3kLinkMenu::showText(), tr("Mass Rename..."), tr("Source Handling"),
                              tr("Search Related Files"), tr("&Web Services")};
            if (!usenetOnly)
                off += {tr("Priority (Download)"), tr("Assign To Category")};
            for (QAction* act : m_downloadMenu->actions())
                if (!act->isSeparator() && off.contains(act->text()))
                    act->setEnabled(false);
            const bool oneJob = singleSel && dl && dl->isNetworkJob();
            detailsAct->setEnabled(oneJob);
            for (QAction* act : m_downloadMenu->actions())
                if (act->text() == tr("Pre&view")) {
                    // ext mode: the submenu's other entries are eD2K's
                    if (QMenu* sub = act->menu())
                        for (QAction* entry : sub->actions())
                            entry->setEnabled(entry->text() == tr("Pre&view") && oneJob && dl->completedSize > 0);
                    act->setEnabled(oneJob && dl->completedSize > 0);
                }
            if (const QStringList links = networkLinks(allHashes); !links.isEmpty())
                m_downloadMenu->addAction(menuIcon("Copy.ico"), tr("Copy Download Links"), this,
                                          [links] { eMule::Clipboard::setText(links.join(u'\n')); });
            m_downloadMenu->popup(m_downloadView->viewport()->mapToGlobal(pos));
            return;
        }
        // an ed3k folder: what acts on all its files (Ed3kDownloadsBridge controlFolder)
        if (folder) {
            const QSet<QString> on{tr("Priority (Download)"), tr("&Pause"), tr("&Resume"), tr("&Cancel"), tr("Delete"),
                                   tr("Open Folder"), tr("&Details..."), tr("C&lear Completed"), tr("Assign To Category"),
                                   folderLinkText(), pasteLinksText(), tr("Find..."), tr("Show Toolbar")};
            for (QAction* act : m_downloadMenu->actions())
                if (!act->isSeparator() && !on.contains(act->text()))
                    act->setEnabled(false);
            openAct->setEnabled(true);
            m_downloadMenu->popup(m_downloadView->viewport()->mapToGlobal(pos));
            return;
        }
        // batch 15, hops.md §1: a running download to the other key (asks first)
        const QString key = selectedDls.front()->ed3kKey;
        const bool same = !key.isEmpty() && std::ranges::all_of(selectedDls, [&key](const DownloadRow* d) {
            return d->ed3kKey == key && !d->isComplete();
        });
        const bool toAnon = key != QLatin1String("Anonymous");
        m_downloadMenu->addSeparator();
        QStringList roots;
        for (const DownloadRow* d : selectedDls)
            roots << d->hash;
        auto* move = m_downloadMenu->addAction(toAnon ? tr("Move to Anonymous ed3k Key...") : tr("Move to Node ed3k Key..."),
                                               this, [this, roots, toAnon] { moveEd3kKey(roots, toAnon); });
        gateEd3kKeyMove(move, m_downloadMenu, toAnon, m_ed3kKeyState, same && m_ipc && m_ipc->isConnected());
    }

    m_downloadMenu->popup(m_downloadView->viewport()->mapToGlobal(pos));
}

// ---------------------------------------------------------------------------
// UI setup
// ---------------------------------------------------------------------------

void TransferPanel::setupUi()
{
    // Create models first (needed by both panes)
    m_downloadModel = new DownloadListModel(this);

    clientSlot(Uploading).model   = new ClientListModel(ClientListMode::Uploading, this);
    clientSlot(Downloading).model = new ClientListModel(ClientListMode::Downloading, this);
    clientSlot(OnQueue).model     = new ClientListModel(ClientListMode::OnQueue, this);
    clientSlot(Known).model       = new ClientListModel(ClientListMode::KnownClients, this);

    m_forwardingModel = new ForwardingListModel(this);

    clientSlot(Uploading).icon   = ":/icons/Upload.ico";
    clientSlot(Downloading).icon = ":/icons/Download.ico";
    clientSlot(OnQueue).icon     = ":/icons/ClientsOnQueue.ico";
    clientSlot(Known).icon       = ":/icons/ClientsKnown.ico";
    clientSlot(Forwarding).icon  = ":/icons/Forwarding.ico";

    auto* mainLayout = new QHBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);

    // Left-side vertical action toolbar (MFC CToolbarWnd)
    m_actionToolbar = createActionToolbar();
    mainLayout->addWidget(m_actionToolbar);

    // Right side: splitter with downloads (top) and clients (bottom)
    m_vertSplitter = new QSplitter(Qt::Vertical, this);
    m_vertSplitter->setHandleWidth(4);
    m_vertSplitter->setChildrenCollapsible(false);
    useThemedSplitterHandles(m_vertSplitter);

    m_vertSplitter->addWidget(createDownloadsSection());
    m_vertSplitter->addWidget(createBottomPane());
    m_vertSplitter->setStretchFactor(0, 3);
    m_vertSplitter->setStretchFactor(1, 2);

    theUiState.bindTransferSplitter(m_vertSplitter);

    mainLayout->addWidget(m_vertSplitter, 1);
    reserveToolbarLabelWidths();

    // Restore both saved views. The top pane wins a clash, which also repairs a
    // bottomView written before the top pane could hold that list.
    const int savedTop = theUiState.transferTopView(TopView::Downloads);
    const int savedBottom = theUiState.transferBottomView(ClientView::Uploading);
    applyViews(savedTop, savedBottom, Pane::Top);

    // "Show additional toolbar on Transfers window"
    m_toolbar1->setButtonsVisible(thePrefs.showTransToolbar());
    m_toolbar2->setButtonsVisible(thePrefs.showTransToolbar());
}

QWidget* TransferPanel::createDownloadsSection()
{
    auto* widget = new QWidget;
    auto* layout = new QVBoxLayout(widget);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    // --- Header row: view switcher (left) + category tab bar (right) ---
    auto* headerRow = new QHBoxLayout;
    headerRow->setContentsMargins(0, 0, 0, 0);
    headerRow->setSpacing(2);

    // Same switcher widget and icons as the bottom pane, with the download list added
    // in front — MFC's m_btnWnd1 offers the download list on top of wnd2's four.
    m_toolbar1 = new TransferToolbar;
    m_toolbar1->addButton(skinIcon(QStringLiteral(":/icons/DownloadFiles.ico")), tr("Downloads"));
    for (int v = 0; v < ClientViewCount; ++v)
        m_toolbar1->addButton(skinIcon(QString::fromLatin1(clientSlot(v).icon)), clientViewName(v));

    connect(m_toolbar1, &TransferToolbar::buttonClicked, this, [this](int id) {
        setTopView(id);
    });
    connect(m_toolbar1, &TransferToolbar::cycleRequested, this, [this] {
        // Next list the top pane may show; applyViews() skips what is not available
        for (int step = 1; step <= ClientViewCount; ++step) {
            const int next = (m_topView + step) % (ClientViewCount + 1);
            const int client = next - TopView::TopClientFirst;
            if (next == TopView::Downloads || (client != m_bottomView && !isListDisabled(client))) {
                setTopView(next);
                break;
            }
        }
    });

    headerRow->addWidget(m_toolbar1, 1);

    // Category tab bar — right-aligned. The widget owns the list, the editing
    // and the shared half of its menu; what stays here is the part that is ED2K's
    // alone, hung off menuRequested().
    m_categoryTabBar = new CategoryTabBar;

    connect(m_categoryTabBar, &CategoryTabBar::currentCategoryChanged, this, [this](int cat) {
        static_cast<CategoryFilterProxy*>(m_categoryProxy)->setCategoryFilter(cat);
        updateStatusFilterCounts();   // counts are per tab
    });
    connect(m_categoryTabBar, &CategoryTabBar::downloadsDropped, this,
            [this](int category, const QStringList& hashes) { sendSetCategoryBatch(hashes, category); });
    connect(m_categoryTabBar, &CategoryTabBar::categoriesReloaded, this, [this] {
        m_downloadModel->setCategoryNames(m_categoryTabBar->categoryNames());
        static_cast<CategoryFilterProxy*>(m_categoryProxy)
            ->setCategories(m_categoryTabBar->categories());
        updateCategoryTabInfo();
    });
    connect(m_categoryTabBar, &CategoryTabBar::menuRequested, this,
            &TransferPanel::populateCategoryMenu);

    // #282: filter box beside the category tabs, "Show more controls" only
    m_textFilter = new FilterEdit(widget);
    m_textFilter->setFixedWidth(200);
    m_textFilter->setShown(thePrefs.showExtControls());
    m_allNetworksCheck = new QCheckBox(tr("Show all downloads"), widget);
    m_allNetworksCheck->setToolTip(tr("Also list torrents, Usenet and hoster downloads here. They stay in their own "
                                      "windows and run on as before."));
    m_allNetworksCheck->setChecked(theUiState.transfersAllNetworks());
    connect(m_allNetworksCheck, &QCheckBox::toggled, this, [this](bool on) {
        theUiState.setTransfersAllNetworks(on);
        requestEd3kDownloads();
    });
    updateAllNetworksCheck();
    headerRow->addWidget(m_allNetworksCheck);
    headerRow->addWidget(m_textFilter);
    headerRow->addWidget(m_categoryTabBar);
    layout->addLayout(headerRow);

    // Status filter row as the Torrents tab's; off by default (Display options)
    QStringList statusNames;
    for (int f = 0; f < CategoryFilterProxy::StatusFilterCount; ++f)
        statusNames << CategoryFilterProxy::statusFilterName(f);
    m_statusFilterBar = new StatusFilterBar(statusNames, theUiState.downloadStatusFilter(), widget);
    m_statusFilterBar->setRowOn(theUiState.showDownloadStatusFilter());   // before connect: no proxy yet
    connect(m_statusFilterBar, &StatusFilterBar::filterChanged, this, &TransferPanel::setStatusFilter);
    layout->addWidget(m_statusFilterBar);

    // Network filter row of the client lists; applyNetworkFilters() shows it
    QStringList networkNames;
    for (int f = 0; f < ClientFilterProxy::NetworkFilterCount; ++f)
        networkNames << ClientFilterProxy::networkFilterName(f);
    m_networkFilterBar = new StatusFilterBar(networkNames, 0, widget);
    m_networkFilterBar->setToolTip(tr("Clients by network. ed3k nodes of a file joined with a torrent or "
                                      "Usenet download are also listed there."));
    m_networkFilterBar->hide();
    connect(m_networkFilterBar, &StatusFilterBar::filterChanged, this, &TransferPanel::setNetworkFilter);
    layout->addWidget(m_networkFilterBar);

    // --- Download view (mounted while the top switcher is on Downloads) ---
    m_downloadProxy = new DownloadSortProxy(this);
    m_downloadProxy->setSourceModel(m_downloadModel);
    m_downloadProxy->setSortRole(Qt::UserRole);

    // Category filter proxy sits on top of download sort proxy. It reads the
    // category off the row through kCategoryRole, so it needs to know neither
    // the model under it nor how many proxies are in between.
    auto* catProxy = new CategoryFilterProxy(this);
    catProxy->setSourceModel(m_downloadProxy);
    catProxy->setSortRole(Qt::UserRole);
    catProxy->setStatusFilter(m_statusFilterBar->activeFilter());
    m_categoryProxy = catProxy;

    // Parented on the panel from the start: the top pane may open on a client list,
    // and an unparented view would be owned by nobody until it is first mounted.
    auto* downloadView = new ListTreeView(this);
    m_downloadView = downloadView;
    m_downloadView->setModel(m_categoryProxy);
    m_downloadView->setRootIsDecorated(true);
    m_downloadView->setAlternatingRowColors(true);
    m_downloadView->setSortingEnabled(true);
    m_downloadView->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_downloadView->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_downloadView->setUniformRowHeights(true);
    m_downloadView->setContextMenuPolicy(Qt::CustomContextMenu);
    m_downloadView->setExpandsOnDoubleClick(false); // we handle double-click ourselves
    // Drag the selection onto a category tab (MFC CTransferWnd::OnLvnBegindrag)
    m_downloadView->setDragEnabled(true);
    m_downloadView->setDragDropMode(QAbstractItemView::DragOnly);
    downloadView->setDragPayload([this]() -> QMimeData* {
        const QStringList hashes = saveDownloadSelectionMulti();
        if (hashes.isEmpty())
            return nullptr;
        auto* mime = new QMimeData;
        mime->setData(QLatin1String(CategoryTabBar::kDownloadsMime), hashes.join(QLatin1Char('\n')).toUtf8());
        return mime;
    });

    m_downloadView->setItemDelegateForColumn(
        DownloadListModel::ColProgress,
        new DownloadProgressDelegate(m_downloadView));
    // #261: several network icons in one cell
    m_downloadView->setItemDelegateForColumn(DownloadListModel::ColNetworks,
                                             new FlagDecorationDelegate(m_downloadView));

    connect(m_downloadView, &QTreeView::customContextMenuRequested,
            this, &TransferPanel::onDownloadContextMenu);
    connect(m_downloadView->selectionModel(), &QItemSelectionModel::selectionChanged,
            this, &TransferPanel::updateActionStates);

    // Double-click toggles expand/collapse for download rows
    connect(m_downloadView, &QTreeView::doubleClicked, this, [this](const QModelIndex& proxyIdx) {
        if (!proxyIdx.isValid())
            return;

        // If this is a source (child) row, open client details
        if (isSourceIndex(proxyIdx)) {
            const QModelIndex catSrcIdx = m_categoryProxy->mapToSource(proxyIdx);
            const QModelIndex srcIdx = m_downloadProxy->mapToSource(catSrcIdx);
            // #320: a candidate file has no client to show
            if (const auto* src = m_downloadModel->sourceAt(srcIdx); src && src->isClient()) {
                const QString parentHash = m_downloadModel->hashOf(srcIdx);
                fetchAndShowClientDetails(src->userHash,
                                          makeSourceWalker(parentHash, src->userHash));
            }
            return;
        }

        // Map through proxy chain to get the source model hash
        const QModelIndex catSrcIdx = m_categoryProxy->mapToSource(proxyIdx);
        const QModelIndex srcIdx = m_downloadProxy->mapToSource(catSrcIdx);
        const QString hash = m_downloadModel->hashOf(srcIdx);
        if (hash.isEmpty())
            return;

        // Completed download: default action is Open File — no expansion, since
        // sources are no longer allocated to it.
        // an ed3k folder opens and closes, complete or not
        const auto* dl = m_downloadModel->downloadOf(srcIdx);
        if (dl && dl->isComplete() && !dl->isFolder()) {
            openDownload(hash);
            return;
        }

        // "Download list double-click to expand" off: the sources open on a single
        // click (below) and a double click on the name opens the file's details
        // (MFC srchybrid/DownloadListCtrl.cpp:1830-1855).
        if (!thePrefs.transferDoubleClick()) {
            if (proxyIdx.column() == DownloadListModel::ColFileName)
                showDownloadDetails(hash);
            return;
        }
        toggleDownloadExpanded(proxyIdx, hash);
    });

    // MFC's one-click-activate style while that option is off
    connect(m_downloadView, &QTreeView::clicked, this, [this](const QModelIndex& proxyIdx) {
        if (thePrefs.transferDoubleClick() || !proxyIdx.isValid() || isSourceIndex(proxyIdx)
            || proxyIdx.column() == DownloadListModel::ColFileName
            || QGuiApplication::keyboardModifiers() != Qt::NoModifier)
            return;
        const QModelIndex srcIdx = m_downloadProxy->mapToSource(m_categoryProxy->mapToSource(proxyIdx));
        const auto* dl = m_downloadModel->downloadOf(srcIdx);
        if (dl && (!dl->isComplete() || dl->isFolder()))
            toggleDownloadExpanded(proxyIdx, dl->hash);
    });

    // MFC CDownloadListCtrl (srchybrid/DownloadListCtrl.cpp:1443 IDA_ENTER, :1420 and
    // :1545 MPG_ALTENTER): Enter opens a finished download and does nothing on a source
    // row — expanding is the double click's job, not Enter's — while Alt+Enter opens the
    // file sheet for a download row and the client sheet for a source row.
    ListKeyHandlers keys;
    keys.activate = [this](const QModelIndex& index) {
            if (isSourceIndex(index))
                return;
            const QModelIndex srcIdx = ViewNav::toSource(index);
            const auto* dl = m_downloadModel->downloadOf(srcIdx);
            if (dl && dl->isComplete())
                openDownload(m_downloadModel->hashOf(srcIdx));
        };
    keys.details = [this](const QModelIndex& index) {
            const QModelIndex srcIdx = ViewNav::toSource(index);
            if (!isSourceIndex(index)) {
                showDownloadDetails(m_downloadModel->hashOf(srcIdx));
                return;
            }
            // #320: a candidate file has no client to show
            if (const auto* src = m_downloadModel->sourceAt(srcIdx); src && src->isClient()) {
                const QString parentHash = m_downloadModel->hashOf(srcIdx);
                fetchAndShowClientDetails(src->userHash,
                                          makeSourceWalker(parentHash, src->userHash));
            }
        };
    // Del, F2, Ctrl+C/V, Ctrl+F/F3 and Alt+Left/Right (DownloadListCtrl.cpp:1224
    // OnCommand, TransferWnd.cpp:1153 expand keys). No MP_CUT on this list.
    keys.remove = [this] { removeSelectedDownloads(); };
    keys.rename = [this] { renameSelectedDownload(); };
    keys.renameAll = [this] { cleanupSelectedDownloadNames(); };   // Ctrl+F2
    keys.middleClick = keys.details;                               // TransferWnd.cpp:323-361
    keys.copy = [this] { copyEd2kLinks(saveDownloadSelectionMulti()); };
    keys.paste = [this] { pasteDownloadLinks(); };
    // no MFC keys: the toolbar's Pause / Stop / Resume on the selection
    keys.pause = [this] { sendDownloadActionBatch(saveDownloadSelectionMulti(), 0); };
    keys.stop = [this] { sendStopDownloadBatch(saveDownloadSelectionMulti()); };
    keys.resume = [this] { sendDownloadActionBatch(saveDownloadSelectionMulti(), 1); };
    keys.find = true;
    keys.expandKeys = true;
    keys.escapeDeselects = true;
    bindListKeys(m_downloadView, std::move(keys));

    // Track collapse via user interaction (clicking the arrow)
    connect(m_downloadView, &QTreeView::collapsed, this, [this](const QModelIndex& proxyIdx) {
        const QModelIndex catSrcIdx = m_categoryProxy->mapToSource(proxyIdx);
        const QModelIndex srcIdx = m_downloadProxy->mapToSource(catSrcIdx);
        const QString hash = m_downloadModel->hashOf(srcIdx);
        m_expandedDownloads.remove(hash);
    });

    // Track expand via user interaction (clicking the arrow)
    connect(m_downloadView, &QTreeView::expanded, this, [this](const QModelIndex& proxyIdx) {
        const QModelIndex catSrcIdx = m_categoryProxy->mapToSource(proxyIdx);
        const QModelIndex srcIdx = m_downloadProxy->mapToSource(catSrcIdx);
        const QString hash = m_downloadModel->hashOf(srcIdx);
        if (!hash.isEmpty() && !m_expandedDownloads.contains(hash)) {
            m_expandedDownloads.insert(hash);
            requestDownloadSources(hash);
        }
    });

    auto* header = m_downloadView->header();
    header->setStretchLastSection(true);
    header->setDefaultSectionSize(90);
    // Name, Size, Completed, Speed, Progress, Sources, Priority, Status,
    // Remaining, Last Seen Complete, Last Reception, Category, Added On, Country,
    // Fresh layout: Transferred sits after Size, where MFC has it
    if (!theUiState.hasHeaderState(QStringLiteral("downloads")))
        header->moveSection(DownloadListModel::ColTransferred, DownloadListModel::ColSize + 1);
    // #261: a layout saved before Networks existed (or none) gets it next to the name
    const bool placeNetworks = theUiState.headerStateSectionCount(QStringLiteral("downloads"))
                               <= DownloadListModel::ColNetworks;
    // Confidence, Transferred. Hidden by default as in MFC: Transferred, Last Seen
    // Complete, Last Reception, Category.
    downloadView->bindColumns(QStringLiteral("downloads"),
        // + ed3k Key (batch 15, hops.md §1), Part No. (#162), Networks (#261)
        {220, 65, 65, 65, 170 /* MFC DFLT_PARTSTATUS_COL_WIDTH */, 65, 70, 65, 80, 80, 80, 60, 120, 100, 100, 65, 80, 55, 60},
        {DownloadListModel::ColSeenComplete, DownloadListModel::ColLastReception,
         DownloadListModel::ColCategory, DownloadListModel::ColCountry,
         DownloadListModel::ColTransferred, DownloadListModel::ColPartNumber});
    if (placeNetworks)
        header->moveSection(header->visualIndex(DownloadListModel::ColNetworks),
                            header->visualIndex(DownloadListModel::ColFileName) + 1);
    // Part bar and network icons have no text
    m_textFilter->setIgnoredColumns({DownloadListModel::ColProgress, DownloadListModel::ColNetworks});
    m_textFilter->setHeader(header);
    connect(m_textFilter, &FilterEdit::filterChanged, catProxy, &CategoryFilterProxy::setTextFilter);
    // #162: Part No. exists only with "Show more controls"
    downloadView->setExtColumns({DownloadListModel::ColPartNumber}, thePrefs.showExtControls());
    // MFC DownloadListCtrl.cpp:1581-1613. Remaining has two values: time, then size.
    downloadView->setDescendingFirst({DownloadListModel::ColTransferred,
                                      DownloadListModel::ColCompleted, DownloadListModel::ColSpeed,
                                      DownloadListModel::ColProgress, DownloadListModel::ColSources});
    downloadView->setSortValueColumn(DownloadListModel::ColRemaining, [this](bool bySize) {
        m_downloadModel->setRemainingSortBySize(bySize);
        m_downloadProxy->invalidate();
    });
    // Sort history (Display option): set after the layout restore, whose sorts
    // would otherwise replace the saved tie-breakers; kept as the user sorts.
    m_downloadProxy->setSortHistory(theUiState.downloadSortHistoryKeys());
    m_downloadProxy->setSortHistoryEnabled(theUiState.downloadSortHistory());
    connect(downloadView->header(), &QHeaderView::sortIndicatorChanged, this, [this] {
        theUiState.setDownloadSortHistoryKeys(m_downloadProxy->sortHistory());
    }, Qt::QueuedConnection);
    CountryFlags::bindFlagColumn(downloadView);

    // Hidden until mounted, for the reason given in createClientView().
    downloadView->hide();

    // The view itself is mounted by applyViews() — this pane shows whichever list the
    // top switcher is on.
    m_topContent = new QVBoxLayout;
    m_topContent->setContentsMargins(0, 0, 0, 0);
    layout->addLayout(m_topContent, 1);

    return widget;
}

QWidget* TransferPanel::createBottomPane()
{
    auto* widget = new QWidget;
    auto* layout = new QVBoxLayout(widget);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    // Bottom toolbar header — the same four lists the top switcher offers, minus
    // Downloads, which the top pane keeps to itself.
    m_toolbar2 = new TransferToolbar;
    for (int v = 0; v < ClientViewCount; ++v)
        m_toolbar2->addButton(skinIcon(QString::fromLatin1(clientSlot(v).icon)), clientViewName(v));

    connect(m_toolbar2, &TransferToolbar::buttonClicked, this, [this](int id) {
        setBottomView(id);
    });
    connect(m_toolbar2, &TransferToolbar::cycleRequested, this, [this] {
        const int topClient = (m_topView == TopView::Downloads)
                            ? -1 : m_topView - TopView::TopClientFirst;
        for (int step = 1; step < ClientViewCount; ++step) {
            const int next = (m_bottomView + step) % ClientViewCount;
            if (next != topClient && !isListDisabled(next)) {
                setBottomView(next);
                break;
            }
        }
    });

    layout->addWidget(m_toolbar2);

    // Column widths follow ClientListModel::headerLabel() order. The keys carry a
    // "3" because the "2" generation was saved with a flat 100 px per column;
    // reusing them would let that stale layout override these defaults.
    clientSlot(Uploading).view = createClientView(
        clientSlot(Uploading).model, QStringLiteral("clientsUploading3"),
        // User Name, File, Speed, Transferred, Waited, Upload Time, Status, Obtained Parts, Country,
        // Shared List, Uploaded, Downloaded, Ratio, Session Ratio, Slot #, Software, Networks,
        // PowerShare's 5 source counts
        {150, 220, 70, 90, 80, 80, 90, 120, 100, 80, 90, 90, 50, 80, 50, 120, 60, 110, 110, 110, 90, 90},
        {2, 3, 4, 7, 10, 11, 12, 13});       // first click descending, MFC UploadListCtrl.cpp:286-292
    clientSlot(Downloading).view = createClientView(
        clientSlot(Downloading).model, QStringLiteral("clientsDownloading3"),
        // User Name, Software, File, Speed, Available Parts, Transferred, Transferred, Source Type,
        // Country
        {150, 90, 220, 70, 100, 90, 90, 100, 100},
        {1, 3, 4, 5, 6});    // DownloadClientsCtrl.cpp:257-264
    clientSlot(OnQueue).view = createClientView(
        clientSlot(OnQueue).model, QStringLiteral("clientsOnQueue3"),
        // User Name, File, File Priority, Rating, Score, Asked, Last Seen,
        // Entered Queue, Banned, Obtained Parts, Country, Shared List, Uploaded, Downloaded,
        // Ratio, Session Ratio, Software, Networks, Position, PowerShare's 5 source counts
        {150, 220, 80, 70, 60, 60, 100, 110, 60, 120, 100, 80, 90, 90, 50, 80, 120, 60, 60, 110, 110, 110, 90, 90},
        {2, 3, 4, 5, 8, 9, 12, 13, 14, 15}); // QueueListCtrl.cpp:292-300, + the 4 new ones
    // Obtained Parts is MFC's upload status bar (UploadListCtrl.cpp:165, QueueListCtrl.cpp:168)
    clientSlot(Uploading).view->setItemDelegateForColumn(
        7, new UploadStatusDelegate(false, clientSlot(Uploading).view));
    clientSlot(OnQueue).view->setItemDelegateForColumn(
        9, new UploadStatusDelegate(true, clientSlot(OnQueue).view));
    // Available Parts is the source's part bar (MFC DownloadClientsCtrl.cpp:150-155)
    clientSlot(Downloading).view->setItemDelegateForColumn(
        4, new SourcePartsDelegate(ClientListModel::PartMapRole, ClientListModel::FileSizeRole,
                                   clientSlot(Downloading).view));
    clientSlot(Known).view = createClientView(
        clientSlot(Known).model, QStringLiteral("clientsKnown3"),
        // User Name, Upload Status, Transferred, Download Status, Transferred Down,
        // Software, Connected, Hash, Country, Shared List, DL/UP Modifier, Client Analyzer
        {150, 100, 90, 100, 110, 90, 80, 240, 100, 80, 100, 100},
        {1, 2, 4, 5, 6, 10, 11});    // ClientListCtrl.cpp:233-240, + the 2 new ones
    // Several known clients at once, e.g. to unban them
    clientSlot(Known).view->setSelectionMode(QAbstractItemView::ExtendedSelection);

    // Context menu and double-click are wired per view, and a view keeps them when it
    // moves to the other pane.
    for (const auto& slot : m_clients) {
        QTreeView* view = slot.view;
        ClientListModel* model = slot.model;
        if (!model)
            continue;   // Forwarding

        connect(view, &QTreeView::customContextMenuRequested, this,
                [this, view, model](const QPoint& p) { onClientContextMenu(view, model, p); });

        const auto showDetails = [this, view, model](const QModelIndex& proxyIdx) {
            auto* proxy = qobject_cast<QSortFilterProxyModel*>(view->model());
            if (!proxy) return;
            const QModelIndex srcIdx = proxy->mapToSource(proxyIdx);
            const auto* client = model->clientAt(srcIdx.row());
            // was: ed3k upload queue rows skipped (no eD2K client); now their queue row's details.
            // BitTorrent peers, news servers, hosters: none
            if (client && !client->isOtherNetwork())
                fetchAndShowClientDetails(client->userHash,
                                          makeClientWalker(view, model, client->userHash));
        };
        connect(view, &QTreeView::doubleClicked, this, showDetails);

        // MFC maps Enter and Alt+Enter to the same command on every client list
        // (srchybrid/ClientListCtrl.cpp:387, UploadListCtrl.cpp:420,
        // QueueListCtrl.cpp:451, DownloadClientsCtrl.cpp:397).
        // Plus the general-purpose find (Ctrl+F / F3) every MFC client list enables.
        ListKeyHandlers keys;
        keys.activate = showDetails;
        keys.details = showDetails;
        keys.middleClick = showDetails;
        keys.find = true;
        keys.escapeDeselects = true;
        bindListKeys(view, std::move(keys));
    }

    createForwardingView();

    // The view itself is mounted by applyViews().
    m_bottomContent = new QVBoxLayout;
    m_bottomContent->setContentsMargins(0, 0, 0, 0);
    layout->addLayout(m_bottomContent, 1);

    // Bottom status label matching MFC: "Clients on queue:    N"
    m_queueLabel = new QLabel(tr("Clients on queue:   0"));
    m_queueLabel->setContentsMargins(4, 2, 4, 2);
    auto* statusRow = new QHBoxLayout;
    statusRow->setContentsMargins(0, 0, 0, 0);
    statusRow->addWidget(m_queueLabel, 1);
    m_creditsLabel = new HighSpeedCreditsLabel(widget);
    statusRow->addWidget(m_creditsLabel);
    layout->addLayout(statusRow);

    return widget;
}

void TransferPanel::setCreditStatus(const QCborMap& credit)
{
    m_creditsLabel->setCredit(credit);
}

void TransferPanel::setCreditCounters(const QCborMap& counters)
{
    m_creditsLabel->setCounters(counters);
}

bool TransferPanel::creditsShown() const
{
    return m_creditsLabel->isShown();
}

void TransferPanel::setDownloadToolbarShown(bool shown)
{
    theUiState.setShowDownloadToolbar(shown);
    m_actionToolbar->setVisible(shown && m_categoryTabBar->isVisibleTo(this));
}

QToolBar* TransferPanel::createActionToolbar()
{
    auto* toolbar = new QToolBar;
    toolbar->setOrientation(Qt::Vertical);
    toolbar->setIconSize(QSize(16, 16));
    toolbar->setToolButtonStyle(Qt::ToolButtonIconOnly);
    toolbar->setMovable(false);
    toolbar->setFixedWidth(24);

    // MFC CToolbarWnd: right-click, "Close Toolbar"; the download menu brings it back
    toolbar->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(toolbar, &QWidget::customContextMenuRequested, this, [this, toolbar](const QPoint& pos) {
        QMenu menu(this);
        menu.addAction(tr("Close Toolbar"), this, [this] { setDownloadToolbarShown(false); });
        menu.exec(toolbar->mapToGlobal(pos));
    });

    // Remove frame styling to match MFC narrow strip
    toolbar->setStyleSheet(QStringLiteral(
        "QToolBar { border: none; spacing: 1px; padding: 1px; }"
        "QToolButton { padding: 2px; }"));

    // Group 1: Priority / Pause / Stop / Resume / Cancel
    auto* actPriority = toolbar->addAction(
        skinIcon(QStringLiteral(":/icons/FilePriority.ico")), tr("Priority"));
    connect(actPriority, &QAction::triggered, this, &TransferPanel::showPriorityMenu);
    m_selectionActions.append(actPriority);

    m_actPause = toolbar->addAction(
        skinIcon(QStringLiteral(":/icons/Pause.ico")), tr("Pause"));
    connect(m_actPause, &QAction::triggered, this, [this]() {
        sendDownloadActionBatch(saveDownloadSelectionMulti(), 0);
    });

    m_actStop = toolbar->addAction(
        skinIcon(QStringLiteral(":/icons/Stop.ico")), tr("Stop"));
    connect(m_actStop, &QAction::triggered, this, [this]() {
        sendStopDownloadBatch(saveDownloadSelectionMulti());
    });

    m_actResume = toolbar->addAction(
        skinIcon(QStringLiteral(":/icons/Start.ico")), tr("Resume"));
    connect(m_actResume, &QAction::triggered, this, [this]() {
        sendDownloadActionBatch(saveDownloadSelectionMulti(), 1);
    });

    m_actCancel = toolbar->addAction(
        skinIcon(QStringLiteral(":/icons/Delete.ico")), tr("Cancel"));
    connect(m_actCancel, &QAction::triggered, this, &TransferPanel::cancelSelectedDownloads);

    toolbar->addSeparator();

    // Group 2: Open File / Open Folder / Preview / Details / Comments / eD2K Links
    m_actOpenFile = toolbar->addAction(
        skinIcon(QStringLiteral(":/icons/FileOpen.ico")), tr("Open File"));
    connect(m_actOpenFile, &QAction::triggered, this, [this]() {
        openDownload(singleSelectedDownload());
    });

    auto* actOpenFolder = toolbar->addAction(
        skinIcon(QStringLiteral(":/icons/FolderOpen.ico")), tr("Open Folder"));
    connect(actOpenFolder, &QAction::triggered, this, [this]() {
        sendOpenFolder(saveDownloadSelection());
    });
    m_selectionActions.append(actOpenFolder);

    auto* actPreview = toolbar->addAction(
        skinIcon(QStringLiteral(":/icons/Preview.ico")), tr("Preview"));
    connect(actPreview, &QAction::triggered, this, [this]() {
        sendPreview(saveDownloadSelection());
    });
    m_selectionActions.append(actPreview);

    auto* actDetails = toolbar->addAction(
        skinIcon(QStringLiteral(":/icons/FileInfo.ico")), tr("Details"));
    connect(actDetails, &QAction::triggered, this, [this]() {
        showDownloadDetails(saveDownloadSelection());
    });
    m_selectionActions.append(actDetails);

    auto* actComments = toolbar->addAction(
        skinIcon(QStringLiteral(":/icons/FileComments.ico")), tr("Comments"));
    connect(actComments, &QAction::triggered, this, [this]() {
        showComments(saveDownloadSelection());
    });
    m_selectionActions.append(actComments);

    auto* actEd2kLinks = toolbar->addAction(
        skinIcon(QStringLiteral(":/icons/eD2kLink.ico")), tr("eD2K Links"),
        this, [this]() {
            // Opens the link page, as MFC's toolbar MP_SHOWED2KLINK (DownloadListCtrl.cpp:2617)
            fetchAndShowFileDetails(saveDownloadSelectionMulti(), FileDetailDialog::Ed2kLink);
        });
    m_selectionActions.append(actEd2kLinks);

    toolbar->addSeparator();

    // Group 3: Assign To Category / Clear Completed / Search Related
    auto* actCategory = toolbar->addAction(
        skinIcon(QStringLiteral(":/icons/Category.ico")), tr("Assign To Category"));
    connect(actCategory, &QAction::triggered, this, [this]() {
        const QStringList hashes = saveDownloadSelectionMulti();
        if (hashes.isEmpty())
            return;
        // Show category popup at cursor
        QMenu catMenu(this);
        catMenu.addAction(tr("(Unassign)"), this,
                          [this, hashes]() { sendSetCategoryBatch(hashes, 0); });
        for (int i = 1; i < m_categoryTabBar->categories().size(); ++i) {
            catMenu.addAction(m_categoryTabBar->categoryTitle(i), this,
                              [this, hashes, i]() { sendSetCategoryBatch(hashes, i); });
        }
        catMenu.exec(QCursor::pos());
    });
    m_selectionActions.append(actCategory);

    // Clear Completed — greyed out when no completed downloads exist
    m_clearCompletedAction = toolbar->addAction(
        skinIcon(QStringLiteral(":/icons/DeleteAll.ico")), tr("Clear Completed"),
        this, [this]() { sendClearCompleted(); });
    m_clearCompletedAction->setEnabled(false);

    auto* actSearchRelated = toolbar->addAction(
        skinIcon(QStringLiteral(":/icons/KadFileSearch.ico")), tr("Search Related"));
    connect(actSearchRelated, &QAction::triggered, this, [this]() {
        QStringList names;
        const QStringList hashes = saveDownloadSelectionMulti();
        for (const QString& hash : hashes) {
            if (const auto* dl = m_downloadModel->findByHash(hash))
                names << dl->fileName;
        }
        if (hashes.size() == names.size())
            searchRelated(hashes, names);
    });
    m_selectionActions.append(actSearchRelated);

    toolbar->addSeparator();

    // Group 4: Find — NOT selection-dependent
    toolbar->addAction(
        skinIcon(QStringLiteral(":/icons/Search.ico")), tr("Find"),
        this, &TransferPanel::showFindDialog);

    // Start with all selection-dependent actions disabled (nothing selected)
    for (auto* act : m_selectionActions)
        act->setEnabled(false);
    m_actOpenFile->setEnabled(false);
    m_actPause->setEnabled(false);
    m_actStop->setEnabled(false);
    m_actResume->setEnabled(false);
    m_actCancel->setEnabled(false);

    return toolbar;
}

QTreeView* TransferPanel::createClientView(ClientListModel* model,
                                            const QString& headerKey,
                                            std::initializer_list<int> columnWidths,
                                            std::initializer_list<int> descendingFirst)
{
    auto* view = createListView(model, new ClientFilterProxy(this));
    auto* hdr = view->header();
    // #261: a layout saved before Networks existed (or none) gets it next to the name
    const int networks = model->networksColumn();
    const bool placeNetworks = networks >= 0 && theUiState.headerStateSectionCount(headerKey) <= networks;
    view->bindColumns(headerKey, columnWidths, model->defaultHiddenColumns());
    if (placeNetworks) {
        hdr->moveSection(hdr->visualIndex(networks), hdr->visualIndex(0) + 1);
        // On Queue's Position (after Networks) beside it
        if (model->mode() == ClientListMode::OnQueue)
            hdr->moveSection(hdr->visualIndex(networks + 1), hdr->visualIndex(networks) + 1);
    }
    if (networks >= 0)
        view->setItemDelegateForColumn(networks, new FlagDecorationDelegate(view));
    view->setExtColumns(model->extColumns(), thePrefs.showExtControls());
    view->setDescendingFirst(descendingFirst);
    return view;
}

ListTreeView* TransferPanel::createListView(QAbstractItemModel* model, SortValueProxy* proxy)
{
    proxy->setSourceModel(model);
    proxy->setSortRole(Qt::UserRole);

    // Parented on the panel: a view is unparented from its pane's layout whenever it
    // moves to the other one, and must stay owned in between.
    auto* view = new ListTreeView(this);
    view->setModel(proxy);
    view->setRootIsDecorated(false);
    view->setAlternatingRowColors(true);
    view->setSortingEnabled(true);
    view->setSelectionMode(QAbstractItemView::SingleSelection);
    view->setSelectionBehavior(QAbstractItemView::SelectRows);
    view->setUniformRowHeights(true);
    view->setContextMenuPolicy(Qt::CustomContextMenu);
    view->header()->setStretchLastSection(true);
    view->header()->setDefaultSectionSize(100);
    CountryFlags::bindFlagColumn(view);

    // A child widget that is in no layout is still shown with its parent, at its
    // default geometry — an unmounted list would float over the pane headers at the
    // top-left corner. A view is visible only while a pane holds it; attachView()
    // shows it again.
    view->hide();

    return view;
}

void TransferPanel::createForwardingView()
{
    auto* view = createListView(m_forwardingModel, new SortValueProxy(this));
    clientSlot(Forwarding).view = view;
    view->setRootIsDecorated(true);
    // User Name, Status, Paths, Streams, Speed, Forwarded, Forwarded for Us, Limit, Age,
    // Software, Country, Node ID
    view->bindColumns(QStringLiteral("clientsForwarding"), {220, 150, 60, 65, 80, 90, 110, 80, 80, 120, 100, 240},
                      {ForwardingListModel::ColCountry});
    view->setDescendingFirst({ForwardingListModel::ColPaths, ForwardingListModel::ColStreams,
                              ForwardingListModel::ColSpeed, ForwardingListModel::ColForwarded,
                              ForwardingListModel::ColForUs, ForwardingListModel::ColLimit,
                              ForwardingListModel::ColAge});

    auto* proxy = static_cast<QSortFilterProxyModel*>(view->model());
    const auto rowOf = [this, proxy](const QModelIndex& idx) {
        return m_forwardingModel->rowAt(proxy->mapToSource(idx));
    };
    connect(view, &QTreeView::expanded, this, [this, rowOf](const QModelIndex& idx) {
        if (const auto* r = rowOf(idx))
            m_expandedForwarding.insert(r->key);
    });
    connect(view, &QTreeView::collapsed, this, [this, rowOf](const QModelIndex& idx) {
        if (const auto* r = rowOf(idx))
            m_expandedForwarding.remove(r->key);
    });
    connect(view, &QTreeView::customContextMenuRequested, this, &TransferPanel::onForwardingContextMenu);
    // a path row acts for its neighbour
    const auto showDetails = [this, rowOf](const QModelIndex& idx) {
        if (const auto* r = rowOf(idx); r && !r->own && r->connected)
            fetchAndShowClientDetails(r->key);
    };
    view->setExpandsOnDoubleClick(false);
    connect(view, &QTreeView::doubleClicked, this, showDetails);
    ListKeyHandlers keys;
    keys.activate = showDetails;
    keys.details = showDetails;
    keys.middleClick = showDetails;
    keys.find = true;
    keys.escapeDeselects = true;
    bindListKeys(view, std::move(keys));
}

void TransferPanel::onForwardingContextMenu(const QPoint& pos)
{
    QTreeView* view = clientSlot(Forwarding).view;
    const auto* proxy = static_cast<const QSortFilterProxyModel*>(view->model());
    const ForwardRow* r = m_forwardingModel->rowAt(proxy->mapToSource(view->indexAt(pos)));
    QMenu menu(this);
    if (r && !r->own) {
        const QString key = r->key;
        const QString node = r->nodeId;
        auto* details = showListKey(menu.addAction(menuIcon("UserDetails.ico"), tr("&Details..."), this,
                                       [this, key] { fetchAndShowClientDetails(key); }), ListKey::Details);
        details->setEnabled(r->connected);
        setMenuDefaultAction(&menu, details);
        menu.addSeparator();
        menu.addAction(tr("Copy ed3k Node ID"), this, [node] { eMule::Clipboard::setText(node); });
        menu.addSeparator();
    }
    showListKey(menu.addAction(menuIcon("Search.ico"), tr("Find..."), this, [this, view] { showClientFindDialog(view); }), ListKey::Find);
    menu.exec(view->viewport()->mapToGlobal(pos));
}

// ---------------------------------------------------------------------------
// IPC data requests
// ---------------------------------------------------------------------------

void TransferPanel::requestEd3kDownloads()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    m_ipc->requestEd3kDownloads(this, m_ed3kRows.serial(), theUiState.transfersAllNetworks() && hasOtherNetworks(), [this](const IpcMessage& resp) {
        if (resp.type() == IpcMsgType::Result && resp.fieldBool(0))
            takeEd3kDownloads(resp.fieldMap(1));
    });
}

void TransferPanel::takeEd3kDownloads(const QCborMap& changes)
{
    // was: the rows built here, the bar one run from the start (now Ed3kDownloadRows: the blocks)
    if (m_ed3kRows.apply(changes, ed3kDownloadRows(changes)))
        applyDownloadRows();
}

void TransferPanel::applyDownloadRows()
{
    std::vector<DownloadRow> all = m_ed2kRows.rows();
    all.insert(all.end(), m_ed3kRows.rows().begin(), m_ed3kRows.rows().end());
    m_downloadModel->setDownloads(std::move(all));
    updateStatusFilterCounts();
}

QStringList TransferPanel::takeEd3kHashes(QStringList& hashes) const
{
    QStringList roots;
    for (auto it = hashes.begin(); it != hashes.end();) {
        if (const DownloadRow* d = m_downloadModel->findByHash(*it); d && d->isEd3k()) {
            roots << *it;
            it = hashes.erase(it);
        } else {
            ++it;
        }
    }
    return roots;
}

void TransferPanel::sendEd3kControl(const QStringList& roots, int action, qint64 value)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    QPointer<TransferPanel> self(this);
    for (const QString& root : roots)
        m_ipc->controlEd3kDownload(root, action, value, [self](const IpcMessage& reply) {
            if (!self)
                return;
            if (reply.type() == IpcMsgType::Result && !reply.fieldBool(0))
                StatusBarNotifier::post(reply.fieldMap(1).value(QStringLiteral("error")).toString(), 5000);
            self->requestEd3kDownloads();
        });
}

void TransferPanel::moveEd3kKey(const QStringList& roots, bool toAnon)
{
    if (!m_ipc || roots.isEmpty())
        return;
    // hops.md §1 MUST: ask before a file moves from one key to the other
    const QString text = toAnon
        ? tr("Download %n file(s) under the anonymous ed3k key from now on?\n\nThe sources are asked again "
             "through other nodes; queue places are lost.", nullptr, int(roots.size()))
        : tr("Download %n file(s) under the node ed3k key from now on?\n\nThe sources then see this node's "
             "address; queue places are lost.", nullptr, int(roots.size()));
    if (QMessageBox::question(this, tr("ed3k Key"), text, QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    // one refresh for the lot, not one per reply
    sendEd3kKeyMoves(m_ipc, this, roots, toAnon, [this](int moved, int failed, const QString& why) {
        if (failed > 0)
            StatusBarNotifier::post(failed == 1 ? why : tr("%n file(s) were not moved: %1", nullptr, failed).arg(why),
                                    5000);
        if (moved > 0)
            requestEd3kDownloads();
    });
}

void TransferPanel::requestDownloads()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    requestEd3kDownloads();
    IpcMessage req(IpcMsgType::GetDownloads);
    req.append(false);
    req.append(m_ed2kRows.serial());   // only what changed since
    m_ipc->sendPoll(this, std::move(req), [this](const IpcMessage& resp) {
        if (resp.type() != IpcMsgType::Result || !resp.fieldBool(0)) {
            m_ed2kRows.clear();
            m_ed3kRows.clear();
            m_downloadModel->clear();
            updateToolbarLabels();
            return;
        }

        const QCborMap reply = resp.fieldMap(1);
        const QCborArray arr = reply.value(QStringLiteral("rows")).toArray();
        std::vector<DownloadRow> rows;
        rows.reserve(static_cast<size_t>(arr.size()));

        for (const auto& val : arr) {
            const QCborMap m = val.toMap();
            DownloadRow row;
            row.hash              = m.value(QStringLiteral("hash")).toString();
            row.fileName          = m.value(QStringLiteral("fileName")).toString();
            row.fileSize          = m.value(QStringLiteral("fileSize")).toInteger();
            row.completedSize     = m.value(QStringLiteral("completedSize")).toInteger();
            row.percentCompleted  = m.value(QStringLiteral("percentCompleted")).toDouble();
            row.status            = m.value(QStringLiteral("status")).toString();
            row.missing           = m.value(QStringLiteral("missing")).toString();
            row.datarate          = m.value(QStringLiteral("datarate")).toInteger();
            row.sourceCount       = static_cast<int>(m.value(QStringLiteral("sourceCount")).toInteger());
            row.transferringSrcCount = static_cast<int>(m.value(QStringLiteral("transferringSrcCount")).toInteger());
            row.availableSrcCount = static_cast<int>(m.value(QStringLiteral("availableSrcCount")).toInteger());
            row.a4afSrcCount      = static_cast<int>(m.value(QStringLiteral("a4afSrcCount")).toInteger());
            row.jointSrcCount     = static_cast<int>(m.value(QStringLiteral("ed3kSources")).toInteger());
            row.jointA4afCount    = static_cast<int>(m.value(QStringLiteral("ed3kA4af")).toInteger());
            row.jointEd3k         = m.value(QStringLiteral("ed3kJoined")).toBool();
            row.ed3kAliasNets     = networkTags(m.value(QStringLiteral("ed3kNets")).toArray());
            row.candidates        = TransferCandidate::listOf(m.value(QStringLiteral("candidates")).toArray());   // #320
            row.priority          = m.value(QStringLiteral("downPriority")).toString();
            row.isAutoDownPriority = m.value(QStringLiteral("isAutoDownPriority")).toBool();
            row.isPaused          = m.value(QStringLiteral("isPaused")).toBool();
            row.isStopped         = m.value(QStringLiteral("isStopped")).toBool();
            row.fileOp            = static_cast<int>(m.value(QStringLiteral("fileOp")).toInteger());
            row.completionError   = static_cast<int>(m.value(QStringLiteral("completionError")).toInteger());
            row.completionPermille = static_cast<int>(m.value(QStringLiteral("completionPermille")).toInteger(-1));
            row.movePermille      = static_cast<int>(m.value(QStringLiteral("movePermille")).toInteger(-1));
            row.category          = m.value(QStringLiteral("category")).toInteger();
            row.lastSeenComplete  = m.value(QStringLiteral("lastSeenComplete")).toInteger();
            row.completeSourcesLo = static_cast<int>(m.value(QStringLiteral("completeSourcesLo")).toInteger());
            row.completeSourcesHi = static_cast<int>(m.value(QStringLiteral("completeSourcesHi")).toInteger());
            row.timeRemaining     = m.value(QStringLiteral("timeRemaining")).toInteger(-1);
            row.downTransferred   = m.value(QStringLiteral("downTransferred")).toInteger();
            row.privateMaxSources = static_cast<int>(m.value(QStringLiteral("privateMaxSources")).toInteger());
            row.previewPrio       = m.value(QStringLiteral("previewPrio")).toBool();
            row.pauseOnPreview    = m.value(QStringLiteral("pauseOnPreview")).toBool();
            row.hashsetNeeded     = m.value(QStringLiteral("hashsetNeeded")).toBool();
            row.lastReception     = m.value(QStringLiteral("lastReception")).toInteger();
            row.addedOn           = m.value(QStringLiteral("addedOn")).toInteger();
            row.partMetName       = m.value(QStringLiteral("partMetName")).toString();
            row.fileType          = m.value(QStringLiteral("fileType")).toString();
            row.requests          = m.value(QStringLiteral("requests")).toInteger();
            row.acceptedRequests  = m.value(QStringLiteral("acceptedReqs")).toInteger();
            row.upTransferred     = m.value(QStringLiteral("upTransferred")).toInteger();
            row.isPreviewPossible = m.value(QStringLiteral("isPreviewPossible")).toBool();
            row.hasComment        = m.value(QStringLiteral("hasComment")).toBool();
            row.userRating        = static_cast<int>(m.value(QStringLiteral("userRating")).toInteger());
            row.containerSuspect  = m.value(QStringLiteral("containerSuspect")).toBool();
            row.containerMislabelled = m.value(QStringLiteral("containerMislabelled")).toBool();
            row.containerExpected = m.value(QStringLiteral("containerExpected")).toString();
            row.containerActual   = m.value(QStringLiteral("containerActual")).toString();
            row.confidence        = m.value(QStringLiteral("confidence")).toString();
            row.fakeScore         = static_cast<int>(m.value(QStringLiteral("fakeScore")).toInteger());
            for (const auto& reason : m.value(QStringLiteral("fakeReasons")).toArray())
                row.fakeReasons.push_back(reason.toString());
            if (auto partArr = m.value(QStringLiteral("partMap")).toArray(); !partArr.isEmpty()) {
                row.partMap.resize(static_cast<qsizetype>(partArr.size()));
                for (qsizetype i = 0; i < partArr.size(); ++i)
                    row.partMap[static_cast<qsizetype>(i)] = static_cast<char>(partArr[i].toInteger(0));
            }
            if (const QCborValue gapsVal = m.value(QStringLiteral("gaps")); gapsVal.isArray()) {
                const auto readInts = [](const QCborArray& arr, auto& out) {
                    out.reserve(arr.size());
                    for (const auto& v : arr)
                        out.append(static_cast<typename std::decay_t<decltype(out)>::value_type>(v.toInteger()));
                };
                row.hasBarRanges = true;
                readInts(gapsVal.toArray(), row.gaps);
                readInts(m.value(QStringLiteral("pending")).toArray(), row.pending);
                readInts(m.value(QStringLiteral("partFreq")).toArray(), row.partFreq);
            }
            rows.push_back(std::move(row));
        }

        // Incremental update preserves selection, expansion, and scroll natively
        // m_downloadModel->setDownloads(std::move(rows));   (was: eD2K only; now with the ed3k rows)
        if (m_ed2kRows.apply(reply, std::move(rows)))
            applyDownloadRows();
        updateCategoryTabInfo();
        updateToolbarLabels();
        // No category rebuild here: the tabs only ever change when the list
        // itself does, and CategoryTabBar rebuilds on its own reload. Asking the
        // daemon on every poll would be a round trip per refresh.
        updateActionStates();
        updateClearCompletedState();

        // Completed downloads no longer have sources — stop tracking/fetching them.
        for (auto it = m_expandedDownloads.begin(); it != m_expandedDownloads.end();) {
            const auto* dl = m_downloadModel->findByHash(*it);
            if (dl && dl->isComplete() && !dl->isFolder())
                it = m_expandedDownloads.erase(it);
            else
                ++it;
        }

        // Refresh sources for expanded downloads
        for (const QString& expHash : m_expandedDownloads)
            requestDownloadSources(expHash);
    });
}

void TransferPanel::requestDownloadSources(const QString& hash)
{
    if (!m_ipc || !m_ipc->isConnected() || hash.isEmpty() || hash.startsWith(kFolderHash))
        return;

    IpcMessage req(IpcMsgType::GetDownloadSources);
    req.append(hash);
    req.append(true);   // a line per network and the lookup too
    m_ipc->sendPoll(this, std::move(req), [this, hash](const IpcMessage& resp) {
        if (resp.type() != IpcMsgType::Result || !resp.fieldBool(0))
            return;

        const QCborArray arr = resp.fieldArray(1);
        std::vector<SourceRow> sources;
        sources.reserve(static_cast<size_t>(arr.size()));

        for (const auto& val : arr) {
            const QCborMap m = val.toMap();
            if (m.contains(QStringLiteral("info"))) {
                if (auto info = downloadInfoRow(m))
                    sources.push_back(std::move(*info));
                continue;
            }
            SourceRow src;
            // A4AF sources are an advanced-mode row
            src.a4af = m.value(QStringLiteral("a4af")).toBool();
            if (src.a4af && !thePrefs.showExtControls())
                continue;
            src.noNeededHere     = m.value(QStringLiteral("noNeededHere")).toBool();
            src.swapSuspended    = m.value(QStringLiteral("swapSuspended")).toBool();
            src.swapBlockSecs    = m.value(QStringLiteral("swapBlockSecs")).toInteger(-1);
            src.swapBlockStamp   = m.value(QStringLiteral("swapBlockStamp")).toBool();
            src.hasOtherRequests = m.value(QStringLiteral("hasOtherRequests")).toBool();
            src.otherFileName    = m.value(QStringLiteral("reqFileName")).toString();
            src.kadPort          = static_cast<int>(m.value(QStringLiteral("kadPort")).toInteger());
            src.kadVersion       = static_cast<int>(m.value(QStringLiteral("kadVersion")).toInteger());
            src.userName        = m.value(QStringLiteral("userName")).toString();
            src.software        = m.value(QStringLiteral("software")).toString();
            src.downloadState   = m.value(QStringLiteral("downloadState")).toString();
            src.remoteQueueRank = m.value(QStringLiteral("remoteQueueRank")).toInteger();
            src.remoteQueueFull = m.value(QStringLiteral("remoteQueueFull")).toBool();
            src.transferredDown = m.value(QStringLiteral("transferredDown")).toInteger();
            src.fileDown        = m.value(QStringLiteral("fileDown")).toInteger(-1);
            src.sessionDown     = m.value(QStringLiteral("sessionDown")).toInteger();
            src.datarate        = m.value(QStringLiteral("datarate")).toInteger();
            src.availPartCount  = static_cast<int>(m.value(QStringLiteral("availPartCount")).toInteger());
            src.partCount       = static_cast<int>(m.value(QStringLiteral("partCount")).toInteger());
            src.sourceFrom      = static_cast<int>(m.value(QStringLiteral("sourceFrom")).toInteger());
            src.userHash        = m.value(QStringLiteral("userHash")).toString();
            src.ip              = m.value(QStringLiteral("ip")).toInteger();
            src.addr            = m.value(QStringLiteral("addr")).toString();
            src.cc              = m.value(QStringLiteral("cc")).toString();
            src.softwareId      = static_cast<int>(m.value(QStringLiteral("softwareId")).toInteger(-1));
            src.hasCredit       = m.value(QStringLiteral("hasCredit")).toBool();
            src.port            = m.value(QStringLiteral("port")).toInteger();
            src.isFriend        = m.value(QStringLiteral("isFriend")).toBool();
            src.clientVersion   = m.value(QStringLiteral("clientVersion")).toInteger();
            src.askedCountDown  = static_cast<int>(m.value(QStringLiteral("askedCountDown")).toInteger());
            src.serverAddr      = m.value(QStringLiteral("srcServerAddr")).toString();
            src.serverPort      = static_cast<int>(m.value(QStringLiteral("srcServerPort")).toInteger());
            src.nextReaskSecs   = m.value(QStringLiteral("nextReaskSecs")).toInteger(-1);
            src.clientFileName  = m.value(QStringLiteral("fileName")).toString();
            src.fileComment     = m.value(QStringLiteral("fileComment")).toString();
            src.fileRating      = static_cast<int>(m.value(QStringLiteral("fileRating")).toInteger());
            src.isUrl           = m.value(QStringLiteral("isUrl")).toBool();
            src.noViewShared    = m.value(QStringLiteral("noViewSharedFiles")).toBool();
            src.ed3k            = m.value(QStringLiteral("network")).toString() == QLatin1String("ed3k");
            src.ed3kAnon        = src.ed3k && m.value(QStringLiteral("key")).toString() == QLatin1String("Anonymous");
            src.ed3kJoin        = m.value(QStringLiteral("join")).toString();
            src.buddy           = buddyRoleOf(m.value(QStringLiteral("buddy")).toString());
            // #320: a candidate file of another network
            if (m.value(QStringLiteral("network")).toString() == QLatin1String("candidate")) {
                src.candidate = candidateNetOf(m.value(QStringLiteral("candNet")).toString());
                src.candidateProven = m.value(QStringLiteral("candProven")).toBool();
                src.candidateSources = static_cast<int>(m.value(QStringLiteral("candSources")).toInteger(-1));
                if (src.candidate)
                    src.software = transferNetsText({transferNetOf(*src.candidate)});
            }
            for (const auto& name : m.value(QStringLiteral("a4afFiles")).toArray())
                src.a4afFiles << name.toString();
            if (auto spm = m.value(QStringLiteral("sourcePartMap")).toArray(); !spm.isEmpty()) {
                src.partMap.resize(static_cast<qsizetype>(spm.size()));
                for (qsizetype j = 0; j < spm.size(); ++j)
                    src.partMap[static_cast<qsizetype>(j)] = static_cast<char>(spm[j].toInteger(0));
            }
            sources.push_back(std::move(src));
        }

        m_downloadModel->setSources(hash, std::move(sources));
    });
}

void TransferPanel::requestUploads()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    // the waiting rows only while On Queue shows: the count comes with the stats push
    const bool withWaiting = m_bottomView == OnQueue || m_topView == TopView::TopClientFirst + OnQueue;
    IpcMessage req(IpcMsgType::GetUploads);
    req.append(!withWaiting);
    m_ipc->sendPoll(this, std::move(req), [this, withWaiting](const IpcMessage& resp) {
        if (resp.type() != IpcMsgType::Result || !resp.fieldBool(0))
            return;

        const QCborMap result = resp.fieldMap(1);

        const QCborArray uploadingArr = result.value(QStringLiteral("uploading")).toArray();
        std::vector<ClientRow> uploadingRows;
        uploadingRows.reserve(static_cast<size_t>(uploadingArr.size()));

        const QCborArray waitingArr = result.value(QStringLiteral("waiting")).toArray();
        std::vector<ClientRow> waitingRows;
        waitingRows.reserve(static_cast<size_t>(waitingArr.size()));

        for (const auto& val : uploadingArr)
            uploadingRows.push_back(parseClient(val.toMap()));

        for (const auto& val : waitingArr)
            waitingRows.push_back(parseClient(val.toMap()));

        applyClients(Uploading, std::move(uploadingRows));
        if (withWaiting)
            applyClients(OnQueue, std::move(waitingRows));
        updateToolbarLabels();
    });
}

void TransferPanel::requestDownloadClients()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    IpcMessage req(IpcMsgType::GetDownloadClients);
    m_ipc->sendPoll(this, std::move(req), [this](const IpcMessage& resp) {
        if (resp.type() != IpcMsgType::Result || !resp.fieldBool(0))
            return;

        const QCborArray arr = resp.fieldArray(1);
        std::vector<ClientRow> rows;
        rows.reserve(static_cast<size_t>(arr.size()));

        for (const auto& val : arr)
            rows.push_back(parseClient(val.toMap(), true));

        applyClients(Downloading, std::move(rows));
        updateToolbarLabels();
    });
}

void TransferPanel::requestKnownClients()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    IpcMessage req(IpcMsgType::GetKnownClients);
    req.append(m_knownRows.serial());   // only what changed since
    m_ipc->sendPoll(this, std::move(req), [this](const IpcMessage& resp) {
        if (resp.type() != IpcMsgType::Result || !resp.fieldBool(0))
            return;

        const QCborMap reply = resp.fieldMap(1);
        const QCborArray arr = reply.value(QStringLiteral("rows")).toArray();
        std::vector<ClientRow> rows;
        rows.reserve(static_cast<size_t>(arr.size()));

        for (const auto& val : arr)
            rows.push_back(parseClient(val.toMap()));

        if (m_knownRows.apply(reply, std::move(rows)))
            applyClients(Known, m_knownRows.rows());
        updateToolbarLabels();
    });
}

void TransferPanel::requestForwarding()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    m_ipc->sendPoll(this, IpcMessage(IpcMsgType::GetEd3kForwarding), [this](const IpcMessage& resp) {
        if (resp.type() != IpcMsgType::Result || !resp.fieldBool(0))
            return;
        QTreeView* view = clientSlot(Forwarding).view;
        const auto* proxy = static_cast<const QSortFilterProxyModel*>(view->model());
        const QModelIndex current = view->currentIndex();
        const ForwardRow* selected = current.isValid() && view->selectionModel()->isSelected(current)
            ? m_forwardingModel->rowAt(proxy->mapToSource(current)) : nullptr;
        const QString key = selected ? selected->key : QString();
        const int vScroll = view->verticalScrollBar()->value();
        const int hScroll = view->horizontalScrollBar()->value();
        const bool child = current.parent().isValid();

        bool reset = false;
        const auto watch = connect(m_forwardingModel, &QAbstractItemModel::modelReset, this, [&reset] { reset = true; });
        m_forwardingModel->setForwarding(resp.fieldMap(1));
        disconnect(watch);

        if (reset) {
            // a copy: expand() edits the set; a key gone stays known for when it returns
            const QSet<QString> expanded = m_expandedForwarding;
            for (const QString& k : expanded)
                if (const QModelIndex idx = m_forwardingModel->indexOfKey(k); idx.isValid())
                    view->expand(proxy->mapFromSource(idx));
            if (const QModelIndex idx = key.isEmpty() || child ? QModelIndex() : m_forwardingModel->indexOfKey(key);
                idx.isValid())
                view->selectionModel()->setCurrentIndex(proxy->mapFromSource(idx), QItemSelectionModel::ClearAndSelect
                                                                                       | QItemSelectionModel::Rows);
            view->verticalScrollBar()->setValue(vScroll);
            view->horizontalScrollBar()->setValue(hScroll);
        }
        updateToolbarLabels();
    });
}

void TransferPanel::applyClients(int clientView, std::vector<ClientRow> rows)
{
    // setClients() resets the model when it can't match rows by key, which drops the
    // view's selection and scroll position — both are keyed back on afterwards.
    // Both scroll directions: a background refresh must not move the view.
    const ClientSlot& slot = clientSlot(clientView);
    const int vScroll = slot.view->verticalScrollBar()->value();
    const int hScroll = slot.view->horizontalScrollBar()->value();
    const QStringList selected = ClientSelection::save(slot.view, slot.model);

    slot.model->setClients(std::move(rows));
    if (clientView == topClientView())
        updateNetworkCounts();

    ClientSelection::restore(slot.view, slot.model, selected);
    slot.view->verticalScrollBar()->setValue(vScroll);
    slot.view->horizontalScrollBar()->setValue(hScroll);
}

// ---------------------------------------------------------------------------
// Download actions
// ---------------------------------------------------------------------------

void TransferPanel::sendDownloadAction(const QString& hash, int action)
{
    if (!m_ipc || !m_ipc->isConnected() || hash.isEmpty())
        return;

    IpcMsgType msgType;
    switch (action) {
    case 0: msgType = IpcMsgType::PauseDownload;  break;
    case 1: msgType = IpcMsgType::ResumeDownload; break;
    case 2: msgType = IpcMsgType::CancelDownload; break;
    default: return;
    }

    IpcMessage msg(msgType);
    msg.append(hash);
    m_ipc->sendRequest(std::move(msg), [this](const IpcMessage&) {
        requestDownloads();
    });
}

void TransferPanel::sendDownloadActionBatch(const QStringList& hashesIn, int action)
{
    if (!m_ipc || !m_ipc->isConnected() || hashesIn.isEmpty())
        return;
    // ed3k rows: pause 0, resume 1, cancel 2 are the same actions there
    QStringList hashes = hashesIn;
    if (const QStringList roots = takeEd3kHashes(hashes); !roots.isEmpty())
        sendEd3kControl(roots, action);
    if (hashes.isEmpty())
        return;

    IpcMsgType msgType;
    switch (action) {
    case 0: msgType = IpcMsgType::PauseDownload;  break;
    case 1: msgType = IpcMsgType::ResumeDownload; break;
    case 2: msgType = IpcMsgType::CancelDownload; break;
    default: return;
    }

    // A refused row was silent: the list just stayed as it was (log + status bar now)
    QPointer<TransferPanel> self(this);
    const auto onEach = [self, action](const QString& hash, const IpcMessage& reply) {
        if (reply.type() == IpcMsgType::Result && reply.fieldBool(0))
            return;
        const DownloadRow* dl = self ? self->m_downloadModel->findByHash(hash) : nullptr;
        const QString why = reply.isValid() ? reply.fieldString(1) : tr("not connected");
        const QString name = dl ? dl->fileName : hash;
        const QString text = action == 2 ? tr("Could not cancel \"%1\": %2").arg(name, why)
                           : action == 1 ? tr("Could not resume \"%1\": %2").arg(name, why)
                                         : tr("Could not pause \"%1\": %2").arg(name, why);
        logWarning(text);
        StatusBarNotifier::post(text, 8000);
    };
    logDebug(QStringLiteral("Download action %1 for %2 file(s)").arg(action).arg(hashes.size()));
    m_ipc->sendBatchRequest(hashes, [msgType](const QString& hash) {
        IpcMessage msg(msgType);
        msg.append(hash);
        return msg;
    }, this, [this]() { requestDownloads(); }, onEach);
}

void TransferPanel::sendSetPriority(const QString& hash, int priority, bool isAuto)
{
    if (!m_ipc || !m_ipc->isConnected() || hash.isEmpty())
        return;

    IpcMessage msg(IpcMsgType::SetDownloadPriority);
    msg.append(hash);
    msg.append(static_cast<qint64>(priority));
    msg.append(isAuto);
    m_ipc->sendRequest(std::move(msg), [this](const IpcMessage&) {
        requestDownloads();
    });
}

void TransferPanel::sendSetPriorityBatch(const QStringList& hashesIn, int priority, bool isAuto)
{
    if (!m_ipc)
        return;
    // ed3k: no auto priority, normal stands in for it
    QStringList hashes = hashesIn;
    if (const QStringList roots = takeEd3kHashes(hashes); !roots.isEmpty())
        sendEd3kControl(roots, 3, isAuto ? PrNormal : priority);

    m_ipc->sendBatchRequest(hashes, [priority, isAuto](const QString& hash) {
        IpcMessage msg(IpcMsgType::SetDownloadPriority);
        msg.append(hash);
        msg.append(static_cast<qint64>(priority));
        msg.append(isAuto);
        return msg;
    }, this, [this]() { requestDownloads(); });
}

void TransferPanel::sendClearCompleted(const QStringList& hashesIn)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    // ed3k: every complete row (none named), or the named ones leave the list
    QStringList hashes = hashesIn;
    if (hashes.isEmpty())
        m_ipc->controlEd3kDownload({}, 5);
    else if (const QStringList roots = takeEd3kHashes(hashes); !roots.isEmpty()) {
        sendEd3kControl(roots, 2);
        if (hashes.isEmpty())
            return;
    }

    IpcMessage msg(IpcMsgType::ClearCompleted);
    if (!hashes.isEmpty())
        msg.append(QCborArray::fromStringList(hashes));
    m_ipc->sendRequest(std::move(msg), [this](const IpcMessage&) {
        requestDownloads();
    });
}

void TransferPanel::copyEd2kLink(const QString& hash)
{
    for (int i = 0; i < m_downloadModel->downloadCount(); ++i) {
        const auto* dl = m_downloadModel->downloadAt(i);
        if (dl && dl->hash == hash) {
            eMule::Clipboard::setText(
                ed2kFileLink(dl->fileName, static_cast<uint64>(dl->fileSize), dl->hash));
            return;
        }
    }
}

bool TransferPanel::hasOtherNetworks()
{
    return (thePrefs.btEnabled() && !thePrefs.btSingleTransferOn())
        || (thePrefs.usenetEnabled() && !thePrefs.usenetSingleTransferOn())
        || (thePrefs.hosterDownloadsOn() && !thePrefs.hosterSingleTransferOn());
}

void TransferPanel::updateAllNetworksCheck()
{
    m_allNetworksCheck->setVisible(hasOtherNetworks());
}

void TransferPanel::showInsight(const QString& hash)
{
    const DownloadRow* d = m_downloadModel->findByHash(hash);
    if (!d || d->isFolder() || !m_ipc || !m_ipc->isConnected())
        return;
    (new DownloadInsightDialog(m_ipc, hash, d->fileName, this))->show();
}

QStringList TransferPanel::networkLinks(const QStringList& hashes) const
{
    QStringList links;
    for (const QString& hash : hashes) {
        const DownloadRow* d = m_downloadModel->findByHash(hash);
        if (!d || !d->isNetworkJob() || d->networkLink.isEmpty())
            continue;
        links << (d->ed3kNetwork == QLatin1String("torrent") ? gui::torrentMagnetLink(d->networkLink, d->fileName)
                                                             : d->networkLink);
    }
    return links;
}

void TransferPanel::copyEd2kLinks(const QStringList& hashes)
{
    QStringList links = networkLinks(hashes);
    for (const QString& hash : hashes) {
        for (int i = 0; i < m_downloadModel->downloadCount(); ++i) {
            const auto* dl = m_downloadModel->downloadAt(i);
            if (dl && dl->hash == hash && !dl->isNetworkJob()) {
                links.append(ed2kFileLink(dl->fileName, static_cast<uint64>(dl->fileSize), dl->hash));
                break;
            }
        }
    }
    if (!links.isEmpty())
        eMule::Clipboard::setText(links.join(QLatin1Char('\n')));
}

void TransferPanel::sendStopDownload(const QString& hash)
{
    if (!m_ipc || !m_ipc->isConnected() || hash.isEmpty())
        return;
    IpcMessage msg(IpcMsgType::StopDownload);
    msg.append(hash);
    m_ipc->sendRequest(std::move(msg), [this](const IpcMessage&) {
        requestDownloads();
    });
}

void TransferPanel::sendStopDownloadBatch(const QStringList& hashesIn)
{
    if (!m_ipc)
        return;
    // ed3k has no stop: a pause keeps the part file all the same
    QStringList hashes = hashesIn;
    if (const QStringList roots = takeEd3kHashes(hashes); !roots.isEmpty())
        sendEd3kControl(roots, 0);

    m_ipc->sendBatchRequest(hashes, [](const QString& hash) {
        IpcMessage msg(IpcMsgType::StopDownload);
        msg.append(hash);
        return msg;
    }, this, [this]() { requestDownloads(); });
}

void TransferPanel::sendOpenFile(const QString& hash)
{
    if (!m_ipc || !m_ipc->isConnected() || hash.isEmpty())
        return;
    IpcMessage msg(IpcMsgType::OpenDownloadFile);
    msg.append(hash);
    // Not fire-and-forget: a refused open looked like a dead double click
    m_ipc->sendRequest(std::move(msg), [self = QPointer<TransferPanel>(this), name = fileNameOf(hash)](const IpcMessage& resp) {
        if (self && !showIfFileMissing(self, resp, name))
            IpcFeedback::checkOrWarn(resp, self, tr("Open File"));
    });
}

void TransferPanel::sendOpenFolder(const QString& hash)
{
    if (!m_ipc || !m_ipc->isConnected() || hash.isEmpty())
        return;
    // ed3k: the path is in the row; a local GUI opens it itself
    if (const DownloadRow* dl = m_downloadModel->findByHash(hash); dl && dl->isEd3k()) {
        if (m_ipc->isLocalConnection() && !dl->ed3kPath.isEmpty()) {
            if (requireLocalFile(this, dl->ed3kPath, dl->fileName))
                QDesktopServices::openUrl(QUrl::fromLocalFile(dl->isFolder() ? dl->ed3kPath
                                                                             : QFileInfo(dl->ed3kPath).absolutePath()));
        } else
            openIncomingFolder(m_ipc, m_streamToken);
        return;
    }

    // The daemon opens the folder on its own host. That is right only while its
    // host is this one -- otherwise it would pop a window on someone else's
    // desktop, and silently, since the reply is discarded.
    if (!m_ipc->isLocalConnection()) {
        openIncomingFolder(m_ipc, m_streamToken);
        return;
    }

    IpcMessage msg(IpcMsgType::OpenDownloadFolder);
    msg.append(hash);
    // file moved or deleted: told
    m_ipc->sendRequest(std::move(msg), [self = QPointer<TransferPanel>(this), name = fileNameOf(hash)](const IpcMessage& resp) {
        if (self)
            showIfFileMissing(self, resp, name);
    });
}

void TransferPanel::sendPreview(const QString& hash)
{
    // An application of PreviewApps.dat that lists the extension comes first
    // (MFC CPartFile::PreviewFile, srchybrid/PartFile.cpp:3497).
    if (const DownloadRow* dl = m_downloadModel->findByHash(hash)) {
        if (dl->isNetworkJob()) {   // no stream under its key: its network knows the file
            emit networkPreviewRequested(dl->ed3kNetwork, dl->networkId());
            return;
        }
        if (const int app = previewApps().appForFileName(dl->fileName); app >= 0) {
            previewWith(hash, app);
            return;
        }
        // an archive has nothing to play: what it holds (as torrents)
        if (previewsAsArchive(dl)) {
            fetchAndShowFileDetails(hash, FileDetailDialog::ArchivePreview);
            return;
        }
    }

    const QString url = streamUrl(hash);
    if (url.isEmpty()) {
        logWarning(tr("Preview not available — web server is not running or stream token not received."));
        return;
    }
    const QString name = fileNameOf(hash);
    whenStreamFound(this, url, name, [url, name] { launchPreview(url, name); });
}

void TransferPanel::previewWith(const QString& hash, int appIndex)
{
    const PreviewApps& apps = previewApps();
    if (appIndex < 0 || appIndex >= apps.count() || !m_ipc || !m_ipc->isConnected())
        return;
    const PreviewApp app = apps.apps().at(static_cast<size_t>(appIndex));

    const auto failed = [this, app] {
        QMessageBox::warning(this, tr("Preview"),
                             tr("Failed to execute: %1 %2").arg(app.command, app.commandArgs));
    };

    // A core on another machine: its part file is not ours to open, so the
    // application gets the stream instead. Not every program opens a URL.
    if (!m_ipc->isLocalConnection()) {
        const QString url = streamUrl(hash);
        if (url.isEmpty()) {
            logWarning(tr("Preview not available — web server is not running or stream token not received."));
            return;
        }
        const QString name = fileNameOf(hash);
        whenStreamFound(this, url, name, [app, url, name, failed] {
            if (!launchPlayer(app.command, app.commandArgs, url, name))
                failed();
        });
        return;
    }

    // Local core: the part file itself, with what is still buffered written out
    // first (MFC ExecutePartFile).
    IpcMessage msg(IpcMsgType::FlushDownload);
    msg.append(hash);
    m_ipc->sendRequest(std::move(msg), [self = QPointer<TransferPanel>(this), app, failed,
                                        name = fileNameOf(hash)](const IpcMessage& resp) {
        if (!resp.isValid() || !resp.fieldBool(0))
            return;
        const QString path = resp.fieldString(1);
        // part file moved or deleted: told (no modal dialog inside an IPC reply)
        if (!QFileInfo::exists(path)) {
            if (self)
                showFileMissing(self, name);
            return;
        }
        if (!launchPlayer(app.command, app.commandArgs, path))
            QTimer::singleShot(0, qApp, failed);   // no modal dialog inside an IPC reply
    });
}

void TransferPanel::sendPreviewFlags(const QStringList& allHashes, int previewPrio, int pauseOnPreview)
{
    if (!m_ipc || !m_ipc->isConnected() || allHashes.isEmpty())
        return;
    // ed3k rows: preview parts first (Ed3kDownloadControl 6); no pause on preview there
    QStringList hashes = allHashes;
    if (const QStringList roots = takeEd3kHashes(hashes); !roots.isEmpty() && previewPrio >= 0)
        sendEd3kControl(roots, 6, previewPrio);
    if (hashes.isEmpty())
        return;
    IpcMessage msg(IpcMsgType::SetDownloadPreviewFlags);
    msg.append(QCborArray::fromStringList(hashes));
    msg.append(qint64(previewPrio));
    msg.append(qint64(pauseOnPreview));
    m_ipc->sendRequest(std::move(msg), [this](const IpcMessage&) { requestDownloads(); });
}

void TransferPanel::askSourceLimit(const QStringList& hashes)
{
    if (!m_ipc || !m_ipc->isConnected() || hashes.isEmpty())
        return;
    const DownloadRow* first = m_downloadModel->findByHash(hashes.first());
    bool ok = false;
    // MFC IDS_SETPFSLIMIT / IDS_SETPFSLIMITEXPLAINED
    const int limit = QInputDialog::getInt(
        this, tr("Source Limit..."),
        tr("Please enter the new source limit for the selected file(s)!\n"
           "(set to 0 to use global setting)"),
        first ? first->privateMaxSources : 0, 0, 65535, 1, &ok);
    if (!ok)
        return;
    IpcMessage msg(IpcMsgType::SetDownloadSourceLimit);
    msg.append(QCborArray::fromStringList(hashes));
    msg.append(qint64(limit));
    m_ipc->sendRequest(std::move(msg), [this](const IpcMessage&) { requestDownloads(); });
}

void TransferPanel::showAddSources(const QString& hash)
{
    const DownloadRow* dl = m_downloadModel->findByHash(hash);
    if (!dl || !m_ipc)
        return;

    auto* dialog = new AddSourceDialog(dl->fileName, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    if (dl->isEd3k())
        dialog->setUrlOnly();
    connect(dialog, &AddSourceDialog::sourceEntered, this,
            [this, hash](bool url, const QString& text, int port) {
        if (!IpcFeedback::requireConnection(m_ipc, tr("cannot add the source.")))
            return;
        IpcMessage msg(IpcMsgType::AddDownloadSource);
        msg.append(hash);
        msg.append(url);
        msg.append(text);
        msg.append(qint64(port));
        m_ipc->sendRequest(std::move(msg), [this, hash](const IpcMessage& resp) {
            // the core says why (a LAN address while LAN IPs are filtered, say)
            if (IpcFeedback::checkOrWarn(resp, this, tr("Add Sources"))
                && m_expandedDownloads.contains(hash))
                requestDownloadSources(hash);
        });
    });
    dialog->open();
}

void TransferPanel::importParts(const QString& hash, bool stop)
{
    if (!IpcFeedback::requireConnection(m_ipc, tr("cannot import parts.")))
        return;

    // The file is read by the core, so it has to be on the core's machine: picked
    // when that is this one, typed otherwise.
    QString path;
    if (!stop) {
        path = m_ipc->isLocalConnection()
            ? QFileDialog::getOpenFileName(this, tr("Import parts to file..."))
            : QInputDialog::getText(this, tr("Import parts to file..."),
                                    tr("Path of the file on the core's machine:"));
        if (path.isEmpty())
            return;
    }

    IpcMessage msg(IpcMsgType::ImportDownloadParts);
    msg.append(hash);
    msg.append(path);
    m_ipc->sendRequest(std::move(msg), [this](const IpcMessage& resp) {
        IpcFeedback::checkOrWarn(resp, this, tr("Import parts to file..."));
        requestDownloads();
    });
}

QString TransferPanel::streamUrl(const QString& hash) const
{
    if (!m_ipc || !m_ipc->isConnected() || hash.isEmpty() || m_streamToken.isEmpty())
        return {};

    // Streaming URL via the daemon's web server (backs preview and remote open).
    return daemonStreamUrl(m_ipc, hash, m_streamToken);
}

bool TransferPanel::canOpenDownload(const DownloadRow* dl) const
{
    if (!dl || !m_ipc)
        return false;
    if (dl->isFolder())
        return true;
    if (!dl->isComplete())
        return false;
    if (m_ipc->isLocalConnection())
        return true;
    // remote: a job has no stream; a collection comes over IPC, the rest over the web server
    return !dl->isNetworkJob()
        && (getED2KFileTypeID(dl->fileName) == ED2KFileType::EmuleCollection || !streamUrl(dl->hash).isEmpty());
}

void TransferPanel::openDownload(const QString& hash)
{
    if (hash.isEmpty())
        return;

    QString fileName;
    for (int i = 0; i < m_downloadModel->downloadCount(); ++i) {
        if (m_downloadModel->hashAt(i) == hash) {
            if (const auto* dl = m_downloadModel->downloadAt(i))
                fileName = dl->fileName;
            break;
        }
    }

    // ed3k: a local GUI opens the path itself; a remote one takes the ways below, the web
    // server and the collection viewer know the root too
    if (const DownloadRow* dl = m_downloadModel->findByHash(hash); dl && dl->isEd3k()) {
        if (dl->isFolder()) {
            sendOpenFolder(hash);
            return;
        }
        if (!dl->isComplete())
            return;
        const bool local = m_ipc && m_ipc->isLocalConnection();
        if (local && requireLocalFile(this, dl->ed3kPath, dl->fileName))
            QDesktopServices::openUrl(QUrl::fromLocalFile(dl->ed3kPath));
        if (local || dl->isNetworkJob())   // a job has no root: no stream under its key
            return;
    }

    // A finished collection opens in our viewer. MFC shell-opens it and gets the
    // same, since eMule registers itself for .emulecollection; elsewhere nothing would.
    const ED2KFileType ft = getED2KFileTypeID(fileName);
    if (ft == ED2KFileType::EmuleCollection) {
        CollectionViewDialog::showForFile(m_ipc, hash, this);
        return;
    }

    // Local core: the daemon opens the file on its own host, which is the same
    // machine as the GUI — nothing needs to travel over the network.
    if (m_ipc && m_ipc->isLocalConnection()) {
        sendOpenFile(hash);
        return;
    }

    // Remote core: the completed file lives on the daemon host, so open it over
    // HTTP through the web server (same channel Preview uses).
    const QString url = streamUrl(hash);
    if (url.isEmpty()) {
        logWarning(tr("Open File not available — web server is not running or stream token not received."));
        return;
    }

    // Media files stream into the configured player; everything else is handed
    // to the system default handler (browser download / associated app).
    const bool media = ft == ED2KFileType::Video || ft == ED2KFileType::Audio;
    whenStreamFound(this, url, fileName, [url, fileName, media] {
        if (media)
            launchPreview(url, fileName);
        else
            QDesktopServices::openUrl(QUrl(url));
    });
}

void TransferPanel::sendSetCategory(const QString& hash, int category)
{
    if (!m_ipc || !m_ipc->isConnected() || hash.isEmpty())
        return;
    IpcMessage msg(IpcMsgType::SetDownloadCategory);
    msg.append(hash);
    msg.append(static_cast<qint64>(category));
    m_ipc->sendRequest(std::move(msg), [this](const IpcMessage&) {
        requestDownloads();
    });
}

void TransferPanel::sendSetCategoryBatch(const QStringList& hashesIn, int category)
{
    if (!m_ipc)
        return;
    QStringList hashes = hashesIn;
    if (const QStringList roots = takeEd3kHashes(hashes); !roots.isEmpty())
        sendEd3kControl(roots, 4, category);

    m_ipc->sendBatchRequest(hashes, [category](const QString& hash) {
        IpcMessage msg(IpcMsgType::SetDownloadCategory);
        msg.append(hash);
        msg.append(static_cast<qint64>(category));
        return msg;
    }, this, [this]() { requestDownloads(); });
}

void TransferPanel::showDownloadDetails(const QString& hash)
{
    fetchAndShowFileDetails(hash, FileDetailDialog::General);
}

void TransferPanel::showComments(const QString& hash)
{
    fetchAndShowFileDetails(hash, FileDetailDialog::Comments);
}

void TransferPanel::fetchAndShowFileDetails(const QStringList& rows,
                                             FileDetailDialog::Tab tab)
{
    const QStringList hashes = rows.size() > 1 ? filesOf(rows) : rows;
    // One file gets the full sheet: link options, walker, comment posting
    if (hashes.size() == 1) {
        fetchAndShowFileDetails(hashes.constFirst(), tab);
        return;
    }
    if (!m_ipc || !m_ipc->isConnected() || hashes.isEmpty())
        return;
    if (std::ranges::any_of(hashes, [this](const QString& h) {
            const DownloadRow* d = m_downloadModel->findByHash(h);
            return d && d->isNetworkJob();
        }))
        return;

    // One request per file; the sheet opens when the last answer is in. A file that
    // went away meanwhile is left out.
    struct Pending {
        QList<QCborMap> files;
        qsizetype outstanding = 0;
    };
    auto pending = std::make_shared<Pending>();
    pending->outstanding = hashes.size();
    for (const QString& hash : hashes) {
        IpcMessage msg(IpcMsgType::GetDownloadDetails);
        msg.append(hash);
        m_ipc->sendRequest(std::move(msg), [this, tab, pending](const IpcMessage& resp) {
            if (resp.isValid() && resp.fieldBool(0))
                pending->files.append(resp.field(1).toMap());
            if (--pending->outstanding > 0 || pending->files.isEmpty())
                return;
            auto* dlg = new FileDetailDialog(pending->files, tab, this);
            dlg->setIpc(m_ipc);   // the ed3k Link tab
            connectCommentFilter(dlg, m_ipc);
            connectCommentPosting(dlg, m_ipc);   // one Apply for all (#123)
            QStringList shown;
            for (const QCborMap& f : pending->files)
                shown << f.value(QLatin1StringView("hash")).toString();
            connectDownloadDetailsRefresh(dlg, m_ipc, shown);
            dlg->show();
        });
    }
}

void TransferPanel::fetchAndShowFileDetails(const QString& hash,
                                             FileDetailDialog::Tab tab)
{
    if (!m_ipc || !m_ipc->isConnected() || hash.isEmpty())
        return;
    // was: no Details for these rows; their network has them, its window hidden or not
    if (const DownloadRow* d = m_downloadModel->findByHash(hash); d && d->isNetworkJob()) {
        // a hoster download has no Details of its own: its row there, else what feeds it
        if (d->ed3kNetwork == QLatin1String("hoster") && d->networkMode)
            showInsight(hash);
        else
            emit networkDetailsRequested(d->ed3kNetwork, d->networkId());
        return;
    } else if (d && d->isFolder()) {
        Ed3kFolderDetailDialog::open(this, m_ipc, folderId(hash));
        return;
    }
    IpcMessage msg(IpcMsgType::GetDownloadDetails);
    msg.append(hash);
    m_ipc->sendRequest(std::move(msg), [this, tab, hash](const IpcMessage& resp) {
        if (!resp.fieldBool(0))
            return;
        const QCborMap details = resp.field(1).toMap();
        auto* dlg = new FileDetailDialog(details, tab, this);
        dlg->setIpc(m_ipc);   // the Archive tab of an ed3k download
        connectEd2kLinkRequests(dlg, m_ipc);
        connectKadNotesSearch(dlg, m_ipc, IpcMsgType::GetDownloadDetails);
        connectCommentFilter(dlg, m_ipc);
        connectCommentPosting(dlg, m_ipc);
        dlg->setWalker(makeDownloadWalker(hash));
        connectDetailNavigation(dlg, m_ipc, IpcMsgType::GetDownloadDetails);
        connectDownloadDetailsRefresh(dlg, m_ipc, {hash});
        dlg->show();
    });
}

void TransferPanel::fetchAndShowClientDetails(const QString& clientHash, DetailWalker walker)
{
    showClientDetails(this, m_ipc, clientHash, std::move(walker));
}

void TransferPanel::searchRelated(const QStringList& hashes, const QStringList& names)
{
    if (hashes.isEmpty())
        return;

    // MFC asks the server what else the sharers of these files have, and offers
    // nothing where the server cannot answer. There the port falls back to what it
    // always did for one file: a search for its name without the extension.
    // ed3k rows (64 hex roots): the name below
    if (m_relatedSearchSupported && std::ranges::none_of(hashes, [](const QString& h) { return h.size() == 64; })) {
        emit relatedSearchRequested(hashes, names);
        return;
    }
    if (names.size() != 1)
        return;
    const QString& fileName = names.first();
    const qsizetype dotIdx = fileName.lastIndexOf(QLatin1Char('.'));
    emit searchRequested((dotIdx > 0) ? fileName.left(dotIdx) : fileName);
}

// ---------------------------------------------------------------------------
// Selection preservation
// ---------------------------------------------------------------------------

QString TransferPanel::saveDownloadSelection() const
{
    const auto sel = m_downloadView->selectionModel()->currentIndex();
    if (!sel.isValid())
        return {};

    // Map through category proxy → sort proxy → source model
    const QModelIndex catSrcIdx = m_categoryProxy->mapToSource(sel);
    const QModelIndex srcIdx = m_downloadProxy->mapToSource(catSrcIdx);

    // of a source (child) row: the parent download's hash
    return m_downloadModel->hashOf(srcIdx);
}

QStringList TransferPanel::saveDownloadSelectionMulti() const
{
    const auto selected = m_downloadView->selectionModel()->selectedRows(0);
    if (selected.isEmpty())
        return {};

    QSet<QString> seen;
    QStringList result;
    for (const QModelIndex& proxyIdx : selected) {
        const QModelIndex catSrcIdx = m_categoryProxy->mapToSource(proxyIdx);
        const QModelIndex srcIdx = m_downloadProxy->mapToSource(catSrcIdx);

        // Source (child) row → resolve to parent download hash
        const QString hash = m_downloadModel->hashOf(srcIdx);
        if (!hash.isEmpty() && !seen.contains(hash)) {
            seen.insert(hash);
            result.append(hash);
        }
    }
    // a folder's row acts on its files: not a second time by their own rows
    result.removeIf([&](const QString& hash) {
        const DownloadRow* dl = m_downloadModel->findByHash(hash);
        return dl && !dl->folderHash.isEmpty() && seen.contains(dl->folderHash);
    });
    return result;
}

QString TransferPanel::singleSelectedDownload() const
{
    QStringList hashes = saveDownloadSelectionMulti();
    if (hashes.size() > 1)
        hashes = filesOf(hashes);   // as the download menu counts them
    return hashes.size() == 1 ? hashes.first() : QString();
}

std::vector<const ClientRow*> TransferPanel::selectedClients(QTreeView* view, ClientListModel* model,
                                                             const QModelIndex& clicked) const
{
    std::vector<const ClientRow*> result;
    const auto* proxy = qobject_cast<const QSortFilterProxyModel*>(view->model());
    if (!proxy)
        return result;
    const auto add = [&](const QModelIndex& proxyIdx) {
        if (const auto* client = model->clientAt(proxy->mapToSource(proxyIdx).row());
            client && std::ranges::find(result, client) == result.end())
            result.push_back(client);
    };
    // A right click on an unselected row acts on that row alone, as in the download list
    if (clicked.isValid() && !view->selectionModel()->isRowSelected(clicked.row(), clicked.parent())) {
        add(clicked);
        return result;
    }
    for (const QModelIndex& idx : view->selectionModel()->selectedRows(0))
        add(idx);
    if (result.empty() && clicked.isValid())
        add(clicked);
    return result;
}

// ---------------------------------------------------------------------------
// View switching
// ---------------------------------------------------------------------------

void TransferPanel::setTopView(int topId)
{
    applyViews(topId, m_bottomView, Pane::Top);
}

void TransferPanel::setBottomView(int clientView)
{
    applyViews(m_topView, clientView, Pane::Bottom);
}

void TransferPanel::detachView(QVBoxLayout* layout, QTreeView*& slot, QTreeView* keep)
{
    if (!slot || slot == keep)
        return;

    // QLayout::removeWidget drops the layout item but leaves the parent alone, so the
    // outgoing view stays owned — and stays visible unless it is hidden by hand.
    layout->removeWidget(slot);
    slot->hide();
    slot = nullptr;
}

void TransferPanel::attachView(QVBoxLayout* layout, QTreeView*& slot, QTreeView* view)
{
    if (slot == view)
        return;

    layout->addWidget(view, 1); // reparents, which hides it again
    view->show();
    slot = view;
}

void TransferPanel::applyViews(int topId, int clientView, Pane priority)
{
    topId      = std::clamp(topId, 0, static_cast<int>(ClientViewCount));
    clientView = std::clamp(clientView, 0, static_cast<int>(ClientViewCount) - 1);

    // "Disable Known Clients list" / "Disable Queue list": a pane showing one moves
    // off it (MFC srchybrid/TransferWnd.cpp:1566-1586).
    if (topId != TopView::Downloads && isListDisabled(topId - TopView::TopClientFirst))
        topId = TopView::Downloads;
    if (isListDisabled(clientView)) {
        for (int v = 0; v < ClientViewCount; ++v) {
            if (!isListDisabled(v) && v != topId - TopView::TopClientFirst) {
                clientView = v;
                break;
            }
        }
    }

    // There is one view per list, so the two panes cannot both show it. Whichever
    // pane asked last keeps what it asked for and the other one moves: the bottom
    // pane falls to the first list still free, the top pane falls back to Downloads,
    // which no other pane can be holding.
    int topClient = (topId == TopView::Downloads) ? -1 : topId - TopView::TopClientFirst;
    if (topClient == clientView) {
        if (priority == Pane::Top) {
            for (int v = 0; v < ClientViewCount; ++v) {
                if (v != topClient) {
                    clientView = v;
                    break;
                }
            }
        } else {
            topId = TopView::Downloads;
            topClient = -1;
        }
    }

    // Both panes let go before either takes hold: a list moving from one pane to the
    // other must leave its old layout first, or it is reparented out from under a
    // live layout item.
    QTreeView* topWidget = (topClient < 0) ? m_downloadView : clientSlot(topClient).view;
    QTreeView* bottomWidget = clientSlot(clientView).view;
    detachView(m_topContent, m_topMounted, topWidget);
    detachView(m_bottomContent, m_bottomMounted, bottomWidget);
    attachView(m_topContent, m_topMounted, topWidget);
    attachView(m_bottomContent, m_bottomMounted, bottomWidget);

    m_topView = topId;
    m_bottomView = clientView;

    m_toolbar1->checkButton(topId);
    m_toolbar1->setLeadingIcon(skinIcon(QString::fromLatin1(
        topClient < 0 ? ":/icons/DownloadFiles.ico" : clientSlot(topClient).icon)));

    m_toolbar2->checkButton(clientView);
    m_toolbar2->setLeadingIcon(skinIcon(QString::fromLatin1(clientSlot(clientView).icon)));

    // Grey out the list the top pane is holding, as the MFC toolbar does for a list
    // that is not available. The clash was resolved above, so this never disables the
    // bottom pane's own checked button.
    for (int v = 0; v < ClientViewCount; ++v) {
        m_toolbar2->setButtonEnabled(v, v != topClient && !isListDisabled(v));
        m_toolbar1->setButtonEnabled(TopView::TopClientFirst + v, !isListDisabled(v));
    }
    m_toolbar1->setButtonShown(TopView::TopClientFirst + int(Forwarding), thePrefs.showExtControls());
    m_toolbar2->setButtonShown(Forwarding, thePrefs.showExtControls());

    // Both belong to the download list and mean nothing while it is off screen.
    const bool showingDownloads = (topId == TopView::Downloads);
    m_categoryTabBar->setVisible(showingDownloads);
    m_statusFilterBar->setVisible(showingDownloads && theUiState.showDownloadStatusFilter());
    m_textFilter->setVisible(showingDownloads && thePrefs.showExtControls());   // keeps its text
    updateStatusFilterCounts();   // skipped while hidden
    applyNetworkFilters();
    // hidden, as MFC does (TransferWnd.cpp:1408), and only shown when not closed
    m_actionToolbar->setVisible(showingDownloads && theUiState.showDownloadToolbar());

    theUiState.setTransferViews(topId, clientView);

    updateToolbarLabels();

    // The poll only fetches the lists that are showing, so a list just switched to
    // holds whatever it had when it was last visible — refill it now.
    if (m_poller)
        m_poller->refreshNow();
}

void TransferPanel::updateActionStates()
{
    const QStringList hashes = saveDownloadSelectionMulti();
    const bool hasSelection = !hashes.isEmpty();

    // Generic selection-dependent actions (priority, open file, details, etc.)
    for (auto* act : m_selectionActions)
        act->setEnabled(hasSelection);

    // State-dependent actions: collect selected download rows
    std::vector<const DownloadRow*> selectedDls;
    if (hasSelection) {
        for (const QString& h : hashes) {
            for (int i = 0; i < m_downloadModel->downloadCount(); ++i) {
                if (m_downloadModel->hashAt(i) == h) {
                    selectedDls.push_back(m_downloadModel->downloadAt(i));
                    break;
                }
            }
        }
    }

    const bool canPause = std::any_of(selectedDls.begin(), selectedDls.end(), [](const DownloadRow* d) {
        return !d->isPaused && !d->isStopped && d->status != QStringLiteral("complete");
    });
    const bool canStop = std::any_of(selectedDls.begin(), selectedDls.end(), [](const DownloadRow* d) {
        return !d->isStopped && d->status != QStringLiteral("complete");
    });
    const bool canResume = std::any_of(selectedDls.begin(), selectedDls.end(), [](const DownloadRow* d) {
        return d->isPaused || d->isStopped || !d->missing.isEmpty() || d->status == QStringLiteral("error");   // completion error, unplugged disk: MFC CanResumeFile
    });

    m_actPause->setEnabled(hasSelection && canPause);
    m_actStop->setEnabled(hasSelection && canStop);
    m_actResume->setEnabled(hasSelection && canResume);
    m_actCancel->setEnabled(hasSelection);
    m_actCancel->setText(cancelActionText(selectedDls));
    updateOpenFileAction();
}

void TransferPanel::updateOpenFileAction()
{
    if (m_actOpenFile)
        m_actOpenFile->setEnabled(canOpenDownload(m_downloadModel->findByHash(singleSelectedDownload())));
}

QString TransferPanel::clientViewName(int clientView)
{
    switch (clientView) {
    case Uploading:   return tr("Uploading");
    case Downloading: return tr("Downloading");
    case OnQueue:     return tr("On Queue");
    case Known:       return tr("Known Clients");
    case Forwarding:  return tr("Forwarding (ed3k)");
    default:          return {};
    }
}

QString TransferPanel::clientLabelText(int clientView) const
{
    return clientLabelText(clientView, clientViewCount(clientView));
}

int TransferPanel::clientViewCount(int clientView) const
{
    const ClientListModel* model = clientSlot(clientView).model;
    return model ? model->clientCount() : m_forwardingModel->neighbourCount();
}

QString TransferPanel::clientLabelText(int clientView, int n)
{
    switch (clientView) {
    case Uploading:   return tr("Uploading (%1)").arg(n);
    case Downloading: return tr("Downloading (%1)").arg(n);
    case OnQueue:     return tr("On Queue (%1)").arg(n);
    case Known:       return tr("Known Clients (%1)").arg(n);
    case Forwarding:  return tr("Forwarding (%1)").arg(n);
    default:          return {};
    }
}

void TransferPanel::reserveToolbarLabelWidths()
{
    // Four digits of count; a longer one just widens the label
    constexpr int kSampleCount = 8888;
    QStringList texts;
    for (int v = 0; v < ClientViewCount; ++v)
        texts.append(clientLabelText(v, kSampleCount));
    m_toolbar2->reserveLabelWidth(texts);
    texts.append(tr("Downloads (%1)").arg(kSampleCount));
    m_toolbar1->reserveLabelWidth(texts);
}

void TransferPanel::updateToolbarLabels()
{
    m_toolbar1->setLabelText(m_topView == TopView::Downloads
        ? tr("Downloads (%1)").arg(m_downloadModel->fileCount())
        : clientLabelText(m_topView - TopView::TopClientFirst));

    m_toolbar2->setLabelText(clientLabelText(m_bottomView));

    // The count rides along with the stats push, so this label stays live even when
    // neither queue list is on screen and GetUploads is not being issued at all. The
    // model's own count stands in until the first push lands.
    const int waiting = m_queueCount >= 0 ? m_queueCount : clientSlot(OnQueue).model->clientCount();
    QString status = queueLabelText(waiting, m_queueReachable);
    if (m_bottomView == Forwarding || m_topView - TopView::TopClientFirst == Forwarding)
        status += QStringLiteral("      ") + m_forwardingModel->summary();
    m_queueLabel->setText(status);
    m_queueLabel->setToolTip(waiting > 0 && m_queueReachable >= 0
        ? tr("The upload is far below its limit. Reachable clients are those we can connect to, or ask to "
             "connect to us, when a slot is free. The others get a slot when they contact us again.\n"
             "With no reachable client waiting, the speed depends only on what the clients already "
             "uploading take.")
        : QString());
}

QString TransferPanel::queueLabelText(int waiting, int reachable)
{
    const QString text = tr("Clients on queue:   %1").arg(waiting);
    return waiting > 0 && reachable >= 0 ? text + u' ' + tr("(%1 reachable)").arg(reachable) : text;
}

// ---------------------------------------------------------------------------
// Categories
// ---------------------------------------------------------------------------

void TransferPanel::populateCategoryMenu(QMenu* menu, int index)
{
    if (!menu)
        return;

    const bool isAll = index == 0;
    const auto& categories = m_categoryTabBar->categories();

    m_categoryTabBar->addViewFilterMenu(menu, index);
    menu->addSeparator();

    // Priority for the category — MFC's own submenu, and the value it edits is
    // the a4af priority that decides which paused file resumes first, not the
    // download priority of the files in it. ED2K only: Usenet has no a4af.
    if (!isAll && index < categories.size()) {
        auto* prioMenu = menu->addMenu(tr("Priority"));
        const std::array<std::pair<int, QString>, 3> prios{
            {{PrLow, tr("Low")}, {PrNormal, tr("Normal")}, {PrHigh, tr("High")}}};
        for (const auto& [value, label] : prios) {
            const int prioValue = value;
            auto* act = prioMenu->addAction(label, this, [this, index, prioValue] {
                auto edited = m_categoryTabBar->categories();
                edited[index].prio = static_cast<quint8>(prioValue);
                m_categoryTabBar->applyCategories(edited);
            });
            act->setCheckable(true);
            act->setChecked(categories.at(index).prio == value);
        }
        menu->addSeparator();
    }

    menu->addAction(menuIcon("Pause.ico"), tr("&Pause"), this,
                    [this, index] { sendCategoryStatus(index, Ipc::CategoryAction::Pause); });
    menu->addAction(menuIcon("Stop.ico"), tr("&Stop"), this,
                    [this, index] { sendCategoryStatus(index, Ipc::CategoryAction::Stop); });
    menu->addAction(menuIcon("Start.ico"), tr("&Resume"), this,
                    [this, index] { sendCategoryStatus(index, Ipc::CategoryAction::Resume); });
    menu->addAction(menuIcon("Delete.ico"), tr("&Cancel"), this, [this, index] {
        // MFC asks first (IDS_Q_CANCELDL) and so does this: the action deletes
        // every part file in the category, and there is no undo.
        if (QMessageBox::question(
                this, tr("Cancel"),
                tr("Are you sure you want to cancel every download in \"%1\"?")
                    .arg(m_categoryTabBar->categoryTitle(index)))
            == QMessageBox::Yes)
        {
            sendCategoryStatus(index, Ipc::CategoryAction::Cancel);
        }
    });
    // Advanced mode only
    if (thePrefs.showExtControls()) {
        menu->addAction(tr("Resume next file"), this, [this, index] {
            sendCategoryStatus(index, Ipc::CategoryAction::ResumeNext);
        });
    }

    // MFC MP_DOWNLOAD_ALPHABETICAL: advanced mode, never for "All"
    if (!isAll && index < categories.size() && thePrefs.showExtControls()) {
        auto* act = menu->addAction(tr("Download In Alphabetical Order"), this, [this, index] {
            auto edited = m_categoryTabBar->categories();
            edited[index].downloadInAlphabeticalOrder = !edited[index].downloadInAlphabeticalOrder;
            m_categoryTabBar->applyCategories(edited);
        });
        act->setCheckable(true);
        act->setChecked(categories.at(index).downloadInAlphabeticalOrder);
    }
}

bool TransferPanel::isListDisabled(int clientView)
{
    return (clientView == Known && thePrefs.disableKnownClientList())
        || (clientView == OnQueue && thePrefs.disableQueueList())
        || (clientView == Forwarding && !thePrefs.showExtControls());
}

void TransferPanel::applyExtColumns()
{
    if (!thePrefs.showExtControls())
        m_textFilter->setShown(false);   // drops the filter too; applyViews() shows it again
    // Shared List, ratio and Part No. columns follow "Show more controls"
    if (auto* view = dynamic_cast<ListTreeView*>(m_downloadView))
        view->applyExtColumns(thePrefs.showExtControls());
    for (const auto& slot : m_clients) {
        if (auto* view = slot.model ? dynamic_cast<ListTreeView*>(slot.view) : nullptr)
            view->applyExtColumns(thePrefs.showExtControls());
    }
    // the Forwarding list comes and goes with them
    applyViews(m_topView, m_bottomView, Pane::Top);
}

void TransferPanel::applyDisplayOptions()
{
    m_statusFilterBar->setRowOn(theUiState.showDownloadStatusFilter());
    updateAllNetworksCheck();
    m_downloadProxy->setSortHistoryEnabled(theUiState.downloadSortHistory());
    const bool buttons = thePrefs.showTransToolbar();
    m_toolbar1->setButtonsVisible(buttons);
    m_toolbar2->setButtonsVisible(buttons);
    // applyExtColumns() below applies the views: a list may have been disabled
    updateCategoryTabInfo();
    m_categoryTabBar->applyDisplayOptions();   // the active tab may turn bold

    applyExtColumns();

    // A4AF source rows follow advanced mode
    for (const QString& hash : std::as_const(m_expandedDownloads))
        requestDownloadSources(hash);
    m_downloadView->viewport()->update();
}

void TransferPanel::toggleDownloadExpanded(const QModelIndex& proxyIdx, const QString& hash)
{
    const QModelIndex row = proxyIdx.siblingAtColumn(0);
    if (m_downloadView->isExpanded(row)) {
        m_downloadView->collapse(row);
        m_expandedDownloads.remove(hash);
    } else {
        m_expandedDownloads.insert(hash);
        requestDownloadSources(hash);
        m_downloadView->expand(row);
    }
}

void TransferPanel::updateCategoryTabInfo()
{
    // MFC UpdateCatTabTitles (srchybrid/TransferWnd.cpp:1072-1083): the files of the
    // tab that are receiving, of all it shows.
    if (!thePrefs.showCatTabInfos()) {
        m_categoryTabBar->setTabInfo({});
        return;
    }
    const auto* proxy = static_cast<const CategoryFilterProxy*>(m_categoryProxy);
    QStringList info;
    const int count = static_cast<int>(m_categoryTabBar->categories().size());
    for (int cat = 0; cat < count; ++cat) {
        const int transferring = proxy->rowsShownIn(cat, [](const CategoryRowFacts& row) {
            return row.state == CategoryRowFacts::Transferring;
        });
        info << QStringLiteral("%1/%2").arg(transferring).arg(proxy->rowsShownIn(cat));
    }
    m_categoryTabBar->setTabInfo(info);
}

void TransferPanel::updateStatusFilterCounts()
{
    if (!m_statusFilterBar->isHidden())
        m_statusFilterBar->setCounts(static_cast<const CategoryFilterProxy*>(m_categoryProxy)->statusCounts());
}

void TransferPanel::setStatusFilter(int filter)
{
    static_cast<CategoryFilterProxy*>(m_categoryProxy)->setStatusFilter(
        std::clamp(filter, 0, int(CategoryFilterProxy::StatusFilterCount) - 1));
    theUiState.setDownloadStatusFilter(m_statusFilterBar->current());
    updateStatusFilterCounts();
    updateActionStates();
}

void TransferPanel::applyNetworkFilters()
{
    const int top = topClientView();
    int networks = 0;
    for (int f = 1; f < ClientFilterProxy::NetworkFilterCount; ++f) {
        const bool available = networkFilterAvailable(f);
        networks += available;
        m_networkFilterBar->setButtonShown(f, available);
    }
    // one network: nothing to tell apart
    const bool shown = thePrefs.showExtControls() && networks > 1 && top >= 0 && clientSlot(top).model;
    for (int v = 0; v < ClientViewCount; ++v) {
        auto* proxy = networkProxy(clientSlot(v));
        if (!proxy)
            continue;
        // the bottom pane has no row: all clients
        const int saved = v == top && shown ? theUiState.transferNetworkFilter(v) : 0;
        const int filter = networkFilterAvailable(saved) ? saved : 0;
        proxy->setNetworkFilter(filter);
        if (v == top)
            m_networkFilterBar->setCurrent(filter);
    }
    m_networkFilterBar->setVisible(shown);
    updateNetworkCounts();
}

void TransferPanel::updateNetworkCounts()
{
    if (m_networkFilterBar->isHidden() || topClientView() < 0)
        return;
    if (const auto* proxy = networkProxy(clientSlot(topClientView())))
        m_networkFilterBar->setCounts(proxy->networkCounts());
}

void TransferPanel::setNetworkFilter(int filter)
{
    const int top = topClientView();
    auto* proxy = top < 0 ? nullptr : networkProxy(clientSlot(top));
    if (!proxy)
        return;
    proxy->setNetworkFilter(filter);
    theUiState.setTransferNetworkFilter(top, filter);
}

ClientFilterProxy* TransferPanel::networkProxy(const ClientSlot& slot)
{
    return slot.model && slot.view ? qobject_cast<ClientFilterProxy*>(slot.view->model()) : nullptr;
}

bool TransferPanel::networkFilterAvailable(int filter)
{
    switch (filter) {
    case ClientFilterProxy::AllNetworks:    return true;
    case ClientFilterProxy::Ed2kClients:    return !thePrefs.disableEd2k();
    case ClientFilterProxy::Ed3kClients:    return thePrefs.ed3kEnabled();
    // no pref of their own: the joins run with the ed3k node
#ifdef EMULE_HAVE_BITTORRENT
    case ClientFilterProxy::TorrentClients: return thePrefs.ed3kEnabled() && thePrefs.btEnabled();
#endif
    case ClientFilterProxy::UsenetClients:  return thePrefs.ed3kEnabled() && thePrefs.usenetEnabled();
    default:                                return false;
    }
}

void TransferPanel::sendCategoryStatus(int index, Ipc::CategoryAction action)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    IpcMessage msg(IpcMsgType::SetCategoryStatus);
    msg.append(static_cast<qint64>(index));
    msg.append(static_cast<qint64>(action));
    m_ipc->sendRequest(msg, [](const IpcMessage&) {});
}

void TransferPanel::showPriorityMenu()
{
    const QStringList hashes = saveDownloadSelectionMulti();
    if (hashes.isEmpty())
        return;

    // Collect selected download rows for check-mark logic
    std::vector<const DownloadRow*> selectedDls;
    for (const QString& h : hashes) {
        for (int i = 0; i < m_downloadModel->downloadCount(); ++i) {
            if (m_downloadModel->hashAt(i) == h) {
                selectedDls.push_back(m_downloadModel->downloadAt(i));
                break;
            }
        }
    }
    if (selectedDls.empty())
        return;

    auto prioStr = [](int prio) -> QString {
        switch (prio) {
        case PrVeryLow:  return QStringLiteral("veryLow");
        case PrLow:      return QStringLiteral("low");
        case PrNormal:   return QStringLiteral("normal");
        case PrHigh:     return QStringLiteral("high");
        case PrVeryHigh: return QStringLiteral("veryHigh");
        default:         return {};
        }
    };

    // Only show check marks when all selected items share the same priority
    auto allMatchPrio = [&](int prio) {
        const QString ps = prioStr(prio);
        return std::all_of(selectedDls.begin(), selectedDls.end(),
            [&](const DownloadRow* d) { return !d->isAutoDownPriority && d->priority == ps; });
    };
    auto allAuto = [&]() {
        return std::all_of(selectedDls.begin(), selectedDls.end(),
            [](const DownloadRow* d) { return d->isAutoDownPriority; });
    };

    QMenu menu(this);
    auto addPrioAction = [&](const QString& text, int prio) {
        auto* act = menu.addAction(text, this, [this, hashes, prio]() {
            sendSetPriorityBatch(hashes, prio, false);
        });
        if (allMatchPrio(prio))
            act->setCheckable(true), act->setChecked(true);
    };

    addPrioAction(tr("Low"),    PrLow);
    addPrioAction(tr("Normal"), PrNormal);
    addPrioAction(tr("High"),   PrHigh);
    menu.addSeparator();
    // Very Low/High: advanced mode, or while a file has one
    if (thePrefs.showExtControls() || anyHasPrio(selectedDls, u"veryLow"))
        addPrioAction(tr("Very Low"),  PrVeryLow);
    if (thePrefs.showExtControls() || anyHasPrio(selectedDls, u"veryHigh"))
        addPrioAction(tr("Very High"), PrVeryHigh);
    menu.addSeparator();
    {
        auto* autoAct = menu.addAction(tr("Auto"), this, [this, hashes]() {
            sendSetPriorityBatch(hashes, PrNormal, true);
        });
        if (allAuto())
            autoAct->setCheckable(true), autoAct->setChecked(true);
    }

    // Show below the priority button in the action toolbar
    menu.exec(QCursor::pos());
}

void TransferPanel::showFindDialog()
{
    showFindInListDialog(this, m_downloadView);
}

void TransferPanel::onClientContextMenu(QTreeView* view, ClientListModel* model,
                                         const QPoint& pos)
{
    // Resolve the clicked row through the view's proxy model
    const ClientRow* client = nullptr;
    const QModelIndex proxyIdx = view->indexAt(pos);
    if (proxyIdx.isValid()) {
        auto* proxy = qobject_cast<QSortFilterProxyModel*>(view->model());
        if (proxy) {
            const QModelIndex srcIdx = proxy->mapToSource(proxyIdx);
            client = model->clientAt(srcIdx.row());
        }
    }

    // A BitTorrent peer, news server or hoster of a joined job: nothing to act on but Find
    if (client && client->isOtherNetwork()) {
        QMenu otherMenu(this);
        if (!client->addr.isEmpty()) {
            const QString addr = client->port > 0 && client->network != ClientNetwork::Hoster
                ? (client->addr.contains(u':') ? QStringLiteral("[%1]:%2") : QStringLiteral("%1:%2"))
                      .arg(client->addr).arg(client->port)
                : client->addr;
            otherMenu.addAction(menuIcon("Copy.ico"), tr("Copy Address"), this, [addr]() { eMule::Clipboard::setText(addr); });
            otherMenu.addSeparator();
        }
        showListKey(otherMenu.addAction(menuIcon("Search.ico"), tr("Find..."), this, [this, view]() { showClientFindDialog(view); }), ListKey::Find);
        otherMenu.exec(view->viewport()->mapToGlobal(pos));
        return;
    }

    // An ed3k upload queue row: a node, not an eD2K client, so none of the eD2K actions
    // (friends, chat, shared files, ban); details of its queue row, its node ID and Find
    if (client && client->network == ClientNetwork::Ed3k) {
        QMenu ed3kMenu(this);
        const QString key = client->userHash;
        auto* detailsAct = showListKey(ed3kMenu.addAction(menuIcon("UserDetails.ico"), tr("&Details..."), this,
            [this, view, model, key]() { fetchAndShowClientDetails(key, makeClientWalker(view, model, key)); }), ListKey::Details);
        setMenuDefaultAction(&ed3kMenu, detailsAct);
        ed3kMenu.addSeparator();
        addUploadFileActions(ed3kMenu, model, client);   // its own separator after
        const QString node = key.section(QLatin1Char(':'), -1);   // key without "ed3k:[anon:]"
        ed3kMenu.addAction(tr("Copy ed3k Node ID"), this, [node]() { eMule::Clipboard::setText(node); });
        ed3kMenu.addSeparator();
        showListKey(ed3kMenu.addAction(menuIcon("Search.ico"), tr("Find..."), this, [this, view]() { showClientFindDialog(view); }), ListKey::Find);
        ed3kMenu.exec(view->viewport()->mapToGlobal(pos));
        return;
    }

    QMenu menu(this);


    // 1. Details...
    if (client) {
        const QString clientHash = client->userHash;
        auto* detailsAct = showListKey(menu.addAction(menuIcon("UserDetails.ico"), tr("&Details..."), this,
            [this, view, model, clientHash]() {
                fetchAndShowClientDetails(clientHash, makeClientWalker(view, model, clientHash));
            }), ListKey::Details);
        detailsAct->setEnabled(true);
        // MFC ClientMenu.SetDefaultItem(MP_DETAIL) (srchybrid/ClientListCtrl.cpp:346).
        setMenuDefaultAction(&menu, detailsAct);
    }

    addUploadFileActions(menu, model, client);

    // Known Clients takes several rows; the others act on one
    auto targets = (model->mode() == ClientListMode::KnownClients)
        ? selectedClients(view, model, proxyIdx)
        : (client ? std::vector<const ClientRow*>{client} : std::vector<const ClientRow*>{});

    // ed3k relay partners among several Known Clients rows: no eD2K client behind them
    std::erase_if(targets, [](const ClientRow* c) { return c->network != ClientNetwork::Ed2k; });

    // 2. Add To Friends
    auto* addFriendAct = menu.addAction(menuIcon("UserAdd.ico"), tr("&Add To Friends"));
    QList<IpcMessage> friendMsgs;
    for (const ClientRow* c : targets) {
        if (c->isFriend)
            continue;
        IpcMessage msg(IpcMsgType::AddFriend);
        msg.append(c->userHash);
        msg.append(c->userName);
        msg.append(static_cast<qint64>(c->ip));
        msg.append(static_cast<qint64>(c->port));
        msg.append(c->addr);   // IPv6-capable form; ip is 0 for an IPv6 peer
        friendMsgs << std::move(msg);
    }
    addFriendAct->setEnabled(!friendMsgs.isEmpty());
    if (!friendMsgs.isEmpty()) {
        connect(addFriendAct, &QAction::triggered, this, [this, friendMsgs]() {
            if (!m_ipc || !m_ipc->isConnected())
                return;
            for (IpcMessage msg : friendMsgs)
                m_ipc->sendRequest(std::move(msg));
        });
    }

    // 3. Send Message
    auto* sendMsgAct = menu.addAction(menuIcon("UserMessage.ico"), tr("Send &Message"));
    sendMsgAct->setEnabled(client != nullptr);
    if (client) {
        const QString clientHash = client->userHash;
        const QString clientName = client->userName;
        connect(sendMsgAct, &QAction::triggered, this, [this, clientHash, clientName]() {
            emit chatRequested(clientHash, clientName);
        });
    }

    // 4. View Shared Files: greyed unless the peer allows it (MFC ClientListCtrl.cpp:350)
    auto* viewSharedAct = menu.addAction(menuIcon("UserFiles.ico"), tr("&View Shared Files"));
    const bool canViewShared = client && !client->isUrl && !client->noViewShared;
    viewSharedAct->setEnabled(canViewShared);
    if (canViewShared) {
        const QString clientHash = client->userHash;
        connect(viewSharedAct, &QAction::triggered, this, [this, clientHash]() {
            // Outcome (tab, refusal, failure) comes back as a push and a status log line
            if (!IpcFeedback::requireConnection(m_ipc, tr("cannot view shared files.")))
                return;
            IpcMessage msg(IpcMsgType::RequestClientSharedFiles);
            msg.append(clientHash);
            m_ipc->sendRequest(std::move(msg));
        });
    }

    // Unban: queue list, advanced mode (MFC QueueListCtrl.cpp:412-413); also on Known
    // Clients, for every selected banned client
    const bool unbanList = model->mode() == ClientListMode::OnQueue
                        || model->mode() == ClientListMode::KnownClients;
    if (unbanList && thePrefs.showExtControls()) {
        auto* unbanAct = menu.addAction(tr("Unban"));
        QStringList banned;
        for (const ClientRow* c : targets)
            if (c->isBanned)
                banned << c->userHash;
        unbanAct->setEnabled(!banned.isEmpty());
        if (!banned.isEmpty()) {
            const bool knownList = model->mode() == ClientListMode::KnownClients;
            connect(unbanAct, &QAction::triggered, this, [this, banned, knownList]() {
                if (!m_ipc || !m_ipc->isConnected())
                    return;
                for (const QString& hash : banned) {
                    IpcMessage msg(IpcMsgType::UnbanClient);
                    msg.append(hash);
                    m_ipc->sendRequest(std::move(msg));
                }
                if (knownList)
                    requestKnownClients();
                else
                    requestUploads();
            });
        }
    }

    if (client)
        addBootstrapAction(menu, client->addr, client->kadPort, client->kadVersion);
    else
        addBootstrapAction(menu, {}, 0, 0);

    menu.addSeparator();

    // 5. Find...
    showListKey(menu.addAction(menuIcon("Search.ico"), tr("Find..."), this, [this, view]() {
        showClientFindDialog(view);
    }), ListKey::Find);

    menu.exec(view->viewport()->mapToGlobal(pos));
}

void TransferPanel::showSourceContextMenu(const SourceRow& src, const QString& parentHash,
                                          const QPoint& globalPos)
{
    // a network's sum or the lookup: what it says, and the diagnosis
    if (src.info == SourceInfo::Network || src.info == SourceInfo::Lookup) {
        QMenu infoMenu(this);
        infoMenu.addAction(menuIcon("FileInfo.ico"), tr("Why Is This Slow?"), this, [this, parentHash] { showInsight(parentHash); });
        infoMenu.exec(globalPos);
        return;
    }
    // #320: a candidate file of another network: no client behind it, only its name
    if (src.candidate) {
        QMenu candMenu(this);
        const QString name = src.userName;
        candMenu.addAction(menuIcon("Copy.ico"), tr("Copy File Name"), this, [name]() { eMule::Clipboard::setText(name); });
        candMenu.exec(globalPos);
        return;
    }
    // an ed3k source: a node, none of the eD2K client actions (as the ed3k upload rows)
    if (src.ed3k) {
        QMenu ed3kMenu(this);
        // its HTTP (ws=) source: the URL only, no node behind it
        if (src.isUrl) {
            const QString url = src.userName;
            ed3kMenu.addAction(menuIcon("eD2kLink.ico"), tr("Copy URL"), this, [url]() { eMule::Clipboard::setText(url); });
            ed3kMenu.exec(globalPos);
            return;
        }
        const QString key = src.userHash;
        auto* detailsAct = showListKey(ed3kMenu.addAction(menuIcon("UserDetails.ico"), tr("&Details..."), this,
            [this, key, parentHash]() { fetchAndShowClientDetails(key, makeSourceWalker(parentHash, key)); }), ListKey::Details);
        setMenuDefaultAction(&ed3kMenu, detailsAct);
        ed3kMenu.addSeparator();
        const QString node = key.section(QLatin1Char(':'), -1);   // key without "ed3k:[anon:]"
        ed3kMenu.addAction(tr("Copy ed3k Node ID"), this, [node]() { eMule::Clipboard::setText(node); });
        ed3kMenu.exec(globalPos);
        return;
    }

    QMenu menu(this);


    // 1. Details...
    {
        const QString srcHash = src.userHash;
        auto* detailsAct = showListKey(menu.addAction(menuIcon("UserDetails.ico"), tr("&Details..."), this,
            [this, srcHash, parentHash]() {
                fetchAndShowClientDetails(srcHash, makeSourceWalker(parentHash, srcHash));
            }), ListKey::Details);
        // MFC ClientMenu.SetDefaultItem(MP_DETAIL) (srchybrid/DownloadListCtrl.cpp:1064).
        setMenuDefaultAction(&menu, detailsAct);
    }

    // 2. Add To Friends
    auto* addFriendAct = menu.addAction(menuIcon("UserAdd.ico"), tr("&Add To Friends"));
    addFriendAct->setEnabled(!src.isFriend);
    if (!src.isFriend) {
        const QString hash = src.userHash;
        const QString name = src.userName;
        const auto ip   = src.ip;
        const QString addr = src.addr;
        const auto port = src.port;
        connect(addFriendAct, &QAction::triggered, this, [this, hash, name, ip, addr, port]() {
            if (!m_ipc || !m_ipc->isConnected())
                return;
            IpcMessage msg(IpcMsgType::AddFriend);
            msg.append(hash);
            msg.append(name);
            msg.append(static_cast<qint64>(ip));
            msg.append(static_cast<qint64>(port));
            msg.append(addr);   // IPv6-capable form; ip is 0 for an IPv6 peer
            m_ipc->sendRequest(std::move(msg));
        });
    }

    // 3. Send Message
    {
        const QString clientHash = src.userHash;
        const QString clientName = src.userName;
        menu.addAction(menuIcon("UserMessage.ico"), tr("Send &Message"), this,
                       [this, clientHash, clientName]() { emit chatRequested(clientHash, clientName); });
    }

    // 4. View Shared Files: greyed unless the peer allows it (MFC DownloadListCtrl.cpp:1068)
    {
        const QString clientHash = src.userHash;
        auto* viewSharedAct = menu.addAction(menuIcon("UserFiles.ico"), tr("&View Shared Files"), this, [this, clientHash]() {
            if (!IpcFeedback::requireConnection(m_ipc, tr("cannot view shared files.")))
                return;
            IpcMessage msg(IpcMsgType::RequestClientSharedFiles);
            msg.append(clientHash);
            m_ipc->sendRequest(std::move(msg));
        });
        viewSharedAct->setEnabled(!src.isUrl && !src.noViewShared);
    }

    addBootstrapAction(menu, src.addr, src.kadPort, src.kadVersion);

    menu.addSeparator();

    // 5. Find...
    showListKey(menu.addAction(menuIcon("Search.ico"), tr("Find..."), this, [this]() {
        showClientFindDialog(m_downloadView);
    }), ListKey::Find);

    menu.exec(globalPos);
}

void TransferPanel::setKadStatus(bool running, bool connected)
{
    m_kadRunning = running;
    m_kadConnected = connected;
}

void TransferPanel::addBootstrapAction(QMenu& menu, const QString& addr, int kadPort, int kadVersion)
{
    // MFC offers it only while Kad runs without a connection, for a client that speaks
    // a Kad we can bootstrap from (srchybrid/UploadListCtrl.cpp:390-391).
    // Advanced mode only
    if (!m_kadRunning || m_kadConnected || !thePrefs.showExtControls())
        return;
    auto* act = menu.addAction(tr("Bootstrap"));
    act->setEnabled(!addr.isEmpty() && kadPort != 0 && kadVersion >= KADEMLIA_VERSION2_47a);
    connect(act, &QAction::triggered, this, [this, addr, kadPort]() {
        if (!m_ipc || !m_ipc->isConnected())
            return;
        IpcMessage msg(IpcMsgType::BootstrapKad);
        msg.append(addr);
        msg.append(qint64(kadPort));
        m_ipc->sendRequest(std::move(msg));
    });
}

void TransferPanel::showClientFindDialog(QTreeView* view)
{
    showFindInListDialog(this, view);
}

void TransferPanel::updateClearCompletedState()
{
    if (!m_clearCompletedAction)
        return;

    bool hasCompleted = false;
    for (int i = 0; i < m_downloadModel->downloadCount(); ++i) {
        if (m_downloadModel->downloadAt(i)->status == QStringLiteral("complete")) {
            hasCompleted = true;
            break;
        }
    }
    m_clearCompletedAction->setEnabled(hasCompleted);
}

// ---------------------------------------------------------------------------
// Detail-dialog Prev/Next walkers
// ---------------------------------------------------------------------------

QModelIndex TransferPanel::downloadIndexFor(const QString& fileHash) const
{
    if (fileHash.isEmpty())
        return {};
    for (int row = 0; row < m_downloadModel->downloadCount(); ++row)
        if (m_downloadModel->hashAt(row) == fileHash)
            return ViewNav::fromSource(m_downloadView, m_downloadModel->indexAt(row));
    return {};
}

QModelIndex TransferPanel::sourceIndexFor(const QString& fileHash,
                                          const QString& userHash) const
{
    if (fileHash.isEmpty() || userHash.isEmpty())
        return {};

    for (int row = 0; row < m_downloadModel->downloadCount(); ++row) {
        if (m_downloadModel->hashAt(row) != fileHash)
            continue;
        const QModelIndex parent = m_downloadModel->indexAt(row);
        for (int child = 0; child < m_downloadModel->rowCount(parent); ++child) {
            const QModelIndex childIdx = m_downloadModel->index(child, 0, parent);
            const auto* src = m_downloadModel->sourceAt(childIdx);
            if (src && src->userHash == userHash)
                return ViewNav::fromSource(m_downloadView, childIdx);
        }
        return {};
    }
    return {};
}

QModelIndex TransferPanel::clientIndexFor(const QTreeView* view,
                                          const ClientListModel* model,
                                          const QString& userHash) const
{
    if (!view || !model || userHash.isEmpty())
        return {};
    for (int row = 0; row < model->clientCount(); ++row) {
        const auto* client = model->clientAt(row);
        if (client && client->userHash == userHash)
            return ViewNav::fromSource(view, model->index(row, 0));
    }
    return {};
}

DetailWalker TransferPanel::makeDownloadWalker(const QString& fileHash)
{
    // Shared anchor: the walker advances it on the click so a second Next before
    // the daemon has answered still makes progress.
    auto anchor = std::make_shared<QString>(fileHash);

    DetailWalker walker;
    walker.step = [this, anchor](int delta) -> QString {
        const QModelIndex to = ViewNav::step(m_downloadView, downloadIndexFor(*anchor),
                                             delta, &isFileIndex);
        if (!to.isValid())
            return {};
        *anchor = m_downloadModel->hashOf(ViewNav::toSource(to));
        return *anchor;
    };
    walker.canStep = [this, anchor](int delta) {
        return ViewNav::peekStep(m_downloadView, downloadIndexFor(*anchor),
                                 delta, &isFileIndex).isValid();
    };
    return walker;
}

DetailWalker TransferPanel::makeSourceWalker(const QString& parentHash,
                                             const QString& userHash)
{
    // A user hash alone is ambiguous — the same peer is a source of several
    // downloads — so the anchor is the (download, source) pair.
    auto anchor = std::make_shared<std::pair<QString, QString>>(parentHash, userHash);

    DetailWalker walker;
    walker.step = [this, anchor](int delta) -> QString {
        const QModelIndex from = sourceIndexFor(anchor->first, anchor->second);
        const QModelIndex to = ViewNav::step(m_downloadView, from, delta, &isClientIndex);
        if (!to.isValid())
            return {};

        // isChild lets the walk cross into the next expanded download's sources,
        // matching CDownloadListListCtrlItemWalk over MFC's flat list.
        const QModelIndex srcIdx = ViewNav::toSource(to);
        const auto* row = m_downloadModel->sourceAt(srcIdx);
        if (!row)
            return {};
        anchor->first  = m_downloadModel->hashOf(srcIdx);
        anchor->second = row->userHash;
        return row->userHash;
    };
    walker.canStep = [this, anchor](int delta) {
        return ViewNav::peekStep(m_downloadView, sourceIndexFor(anchor->first, anchor->second),
                                 delta, &isClientIndex).isValid();
    };
    return walker;
}

DetailWalker TransferPanel::makeClientWalker(QTreeView* view, ClientListModel* model,
                                             const QString& userHash)
{
    auto anchor = std::make_shared<QString>(userHash);

    DetailWalker walker;
    walker.step = [this, view, model, anchor](int delta) -> QString {
        const QModelIndex to = ViewNav::step(view, clientIndexFor(view, model, *anchor), delta);
        if (!to.isValid())
            return {};
        const auto* row = model->clientAt(ViewNav::toSource(to).row());
        if (!row)
            return {};
        *anchor = row->userHash;
        return *anchor;
    };
    walker.canStep = [this, view, model, anchor](int delta) {
        return ViewNav::peekStep(view, clientIndexFor(view, model, *anchor), delta).isValid();
    };
    return walker;
}

// ---------------------------------------------------------------------------
// Download list commands — context menu, toolbar and list keys
// ---------------------------------------------------------------------------

void TransferPanel::cancelSelectedDownloads()
{
    const QStringList hashes = saveDownloadSelectionMulti();
    if (hashes.isEmpty())
        return;
    // #197: a completed eD2K file is deleted from disk (MFC MP_CANCEL); say so
    QStringList deleted;
    for (const QString& hash : hashes) {
        if (const DownloadRow* dl = m_downloadModel->findByHash(hash); cancelDeletesFile(dl))
            deleted << dl->fileName;
    }
    const auto toCancel = static_cast<int>(hashes.size() - deleted.size());
    QString title;
    QString question;
    if (deleted.isEmpty()) {
        title = hashes.size() == 1 ? tr("Cancel Download") : tr("Cancel Downloads");
        if (hashes.size() == 1) {
            const DownloadRow* dl = m_downloadModel->findByHash(hashes.first());
            question = dl && dl->isFolder()
                ? tr("Cancel the ed3k folder \"%1\"? Its files that are complete stay on disk.").arg(dl->fileName)
                : tr("Cancel download \"%1\"?").arg(dl ? dl->fileName : hashes.first());
        } else {
            question = tr("Cancel %1 selected downloads?").arg(hashes.size());
        }
    } else {
        title = deleted.size() == 1 ? tr("Delete File") : tr("Delete Files");
        question = deleted.size() == 1
            ? tr("Delete \"%1\" from disk?").arg(deleted.first())
            : tr("Delete %1 completed files from disk?").arg(deleted.size());
        if (toCancel > 0)
            question += u'\n' + tr("%1 unfinished download(s) will be cancelled too.").arg(toCancel);
    }
    if (QMessageBox::question(this, title, question, QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    // ed3k: 7 deletes a complete file like eD2K's cancel (2 only drops the row)
    QStringList ed2k = hashes;
    if (const QStringList roots = takeEd3kHashes(ed2k); !roots.isEmpty())
        sendEd3kControl(roots, 7);
    sendDownloadActionBatch(ed2k, 2);
}

void TransferPanel::removeSelectedDownloads()
{
    // MFC MPG_DELETE (DownloadListCtrl.cpp:1262): a completed file only leaves the
    // list, a completing one is left alone, anything else is cancelled — after the
    // usual question, which is skipped when nothing is being cancelled.
    const QModelIndex current = m_downloadView->currentIndex();
    if (isSourceIndex(current))
        return;   // source row: no command on it

    QStringList toCancel;
    QStringList completed;
    for (const QString& hash : saveDownloadSelectionMulti()) {
        const DownloadRow* dl = m_downloadModel->findByHash(hash);
        if (!dl || dl->status == QLatin1String("completing"))
            continue;
        (dl->isComplete() ? completed : toCancel) << hash;
    }
    if (!toCancel.isEmpty()) {
        const QString question = (toCancel.size() == 1)
            ? tr("Cancel download \"%1\"?").arg(m_downloadModel->findByHash(toCancel.first())->fileName)
            : tr("Cancel %1 selected downloads?").arg(toCancel.size());
        if (QMessageBox::question(this, tr("Cancel Downloads"), question,
                                  QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
            != QMessageBox::Yes)
            return;
        sendDownloadActionBatch(toCancel, 2);
    }
    // a finished torrent, Usenet or hoster download has one entry: it leaves its own window too
    QStringList shared;
    for (const QString& hash : std::as_const(completed))
        if (const DownloadRow* dl = m_downloadModel->findByHash(hash); dl && dl->isNetworkJob() && !dl->networkMode)
            shared << dl->fileName;
    if (!shared.isEmpty()
        && QMessageBox::question(this, tr("Remove Downloads"),
                                 tr("Remove %n finished download(s) from their own window too? A torrent stops seeding. "
                                    "The files stay on disk.", nullptr, int(shared.size())),
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
            != QMessageBox::Yes)
        return;
    if (!completed.isEmpty())
        sendClearCompleted(completed);
}

QStringList TransferPanel::categoryNames() const
{
    return m_categoryTabBar ? m_categoryTabBar->categoryNames() : QStringList();
}

std::function<void(std::function<void(int, const QStringList&)>)> TransferPanel::newCategoryFn() const
{
    return m_categoryTabBar ? m_categoryTabBar->newCategoryFn() : nullptr;
}

void TransferPanel::cleanupSelectedDownloadNames()
{
    const QStringList hashes = saveDownloadSelectionMulti();
    if (hashes.isEmpty() || !m_ipc || !m_ipc->isConnected())
        return;
    if (QMessageBox::question(this, tr("Rename"),
            tr("Do you want to cleanup the file names of the selected files?"),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        return;

    std::vector<DownloadRow> files;
    for (const QString& hash : hashes) {
        if (const DownloadRow* dl = m_downloadModel->findByHash(hash))
            files.push_back(*dl);
    }
    const auto renames = cleanupRenames(files, thePrefs.filenameCleanups());
    QPointer<TransferPanel> self(this);
    for (const auto& [hash, name] : renames) {
        IpcMessage msg(IpcMsgType::RenameDownload);
        msg.append(hash);
        msg.append(name);
        const bool last = hash == renames.constLast().first;
        m_ipc->sendRequest(std::move(msg), [self, last](const IpcMessage& resp) {
            if (self && IpcFeedback::checkOrWarn(resp, self, tr("Rename")) && last)
                self->requestDownloads();
        });
    }
}

void TransferPanel::renameSelectedDownload()
{
    // MFC MPG_F2 (DownloadListCtrl.cpp:1394-1404): one unfinished file is renamed;
    // several selected (or Ctrl held) is the file-name cleanup.
    const QStringList hashes = saveDownloadSelectionMulti();
    if (hashes.size() > 1) {
        cleanupSelectedDownloadNames();
        return;
    }
    if (hashes.size() != 1 || !m_ipc || !m_ipc->isConnected())
        return;
    const DownloadRow* dl = m_downloadModel->findByHash(hashes.first());
    if (!dl || dl->isComplete() || dl->status == QLatin1String("completing")) {
        QApplication::beep();
        return;
    }

    const auto name = RenameFileDialog::ask(this, dl->fileName);
    if (!name)
        return;

    IpcMessage msg(IpcMsgType::RenameDownload);
    msg.append(hashes.first());
    msg.append(*name);
    QPointer<TransferPanel> self(this);
    m_ipc->sendRequest(std::move(msg), [self](const IpcMessage& resp) {
        if (!self)
            return;
        if (IpcFeedback::checkOrWarn(resp, self, tr("Rename")))
            self->requestDownloads();
    });
}

void TransferPanel::pasteDownloadLinks()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    // Manual: pasting is the confirmation, and a completed or cancelled file is left
    // alone so it can be re-downloaded on purpose. eD2K and ed3k links alike.
    // into the shown category tab, MFC PasteClipboard(curTab) (DownloadListCtrl.cpp:1231)
    Ed2kLinkImporter::importLinks(QApplication::clipboard()->text().trimmed(), m_ipc, this,
                                  Ed2kLinkImporter::Source::Manual,
                                  Ed2kLinkImporter::Prompt::Silent, {}, {},
                                  m_categoryTabBar ? m_categoryTabBar->currentCategory() : 0);
}

QString TransferPanel::pasteLinksText()
{
    if (!thePrefs.ed3kEnabled())
        return tr("Paste eD2K Links");
    return thePrefs.disableEd2k() ? tr("Paste ed3k Links") : tr("Paste eD2K/ed3k Links");
}

void TransferPanel::moveDownloadsToFolder(QStringList hashes)
{
    QHash<QString, QString> names;
    for (const QString& h : std::as_const(hashes))
        if (const DownloadRow* d = m_downloadModel->findByHash(h))
            names.insert(h, d->fileName);
    const QStringList roots = takeEd3kHashes(hashes);   // what is left is eD2K
    QPointer<TransferPanel> self(this);
    MoveDownloadsAction::run(this, m_ipc,
                             {{MoveDownloadsAction::Network::Ed2k, hashes}, {MoveDownloadsAction::Network::Ed3k, roots}},
                             names, {}, [self] {
                                 if (!self)
                                     return;
                                 self->requestDownloads();
                                 self->requestEd3kDownloads();
                             });
}


QStringList TransferPanel::filesOf(const QStringList& hashes) const
{
    QStringList files;
    for (const QString& hash : hashes) {
        if (!hash.startsWith(kFolderHash)) {
            files << hash;
            continue;
        }
        for (const DownloadRow* member : m_downloadModel->membersOf(hash))
            files << member->hash;
    }
    return files;
}

QString TransferPanel::folderLinkText()
{
    return tr("Copy ed3k Folder Link");
}

void TransferPanel::copyFolderLink(const QString& hash)
{
    if (!m_ipc)
        return;
    m_ipc->requestEd3kSet(folderId(hash), [self = QPointer<TransferPanel>(this)](const IpcMessage& resp) {
        if (IpcFeedback::checkOrWarn(resp, self, folderLinkText()))
            eMule::Clipboard::setText(resp.fieldMap(1).value(QStringLiteral("link")).toString());
    });
}

void TransferPanel::dumpEd3kMenus()
{
    // dev aid (EMULE_DUMP_ED3K_MENUS): each ed3k download's menu in the log; 2 acts once
    static bool acted = false;
    for (int i = 0; i < m_downloadModel->downloadCount(); ++i) {
        const DownloadRow* d = m_downloadModel->downloadAt(i);
        if (!d || !d->isEd3k() || d->isNetworkJob() || d->isFolder())
            continue;
        const QString name = d->fileName;
        const int limit = d->privateMaxSources;
        const QModelIndex idx = m_categoryProxy->mapFromSource(m_downloadProxy->mapFromSource(m_downloadModel->indexAt(i)));
        if (!idx.isValid())
            continue;
        m_downloadView->selectionModel()->select(idx, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        onDownloadContextMenu(QPoint(-1, -1));
        m_downloadMenu->hide();
        logInfo(QStringLiteral("ed3k menu Transfers %1 a4af=%2 limit=%3: %4")
                    .arg(argStr(name), argStr(d->a4afSrcCount), argStr(limit), argStr(MenuDump::text(m_downloadMenu))));
        if (MenuDump::level() < 2 || acted)
            continue;
        acted = true;
        if (QAction* swap = MenuDump::find(m_downloadMenu, tr("Swap All A4AF Sources to This File")); swap && swap->isEnabled()) {
            logInfo(QStringLiteral("ed3k menu Transfers %1: Swap A4AF").arg(name));
            swap->trigger();
        }
        if (QAction* act = MenuDump::find(m_downloadMenu, tr("Source Limit...")); act && act->isEnabled()) {
            // the dialog's own spin box, then OK: 70000 is kept at its maximum
            const int want = limit == 0 ? 70000 : 0;
            QTimer::singleShot(500, this, [want] {
                if (auto* dlg = qobject_cast<QInputDialog*>(QApplication::activeModalWidget())) {
                    dlg->setIntValue(want);
                    logInfo(QStringLiteral("ed3k menu Source Limit dialog: entered %1, shows %2").arg(want).arg(dlg->intValue()));
                    dlg->accept();
                }
            });
            act->trigger();
        }
        return;   // d is stale after the dialog's event loop
    }
}

QString TransferPanel::fileNameOf(const QString& hash) const
{
    const DownloadRow* dl = m_downloadModel->findByHash(hash);
    return dl ? dl->fileName : QString{};
}

void TransferPanel::addUploadFileActions(QMenu& menu, const ClientListModel* model, const ClientRow* client)
{
    // Uploading / On Queue, ext controls: the upload file's Preview, and Open File once complete
    const bool uploadList = model->mode() == ClientListMode::Uploading
                         || model->mode() == ClientListMode::OnQueue;
    if (!uploadList || !thePrefs.showExtControls())
        return;
    const bool hasFile = client && !client->uploadFileHash.isEmpty();
    const QString hash = hasFile ? client->uploadFileHash : QString();
    const QString name = hasFile ? client->fileName : QString();
    const QString path = hasFile ? client->uploadFilePath : QString();
    // both for a complete file: local core opens it in the system app, Preview in the
    // preview app / player; see the download menu
    auto* previewAct = menu.addAction(menuIcon("Preview.ico"), tr("Pre&view"), this,
                                      [this, hash, name, path]() { previewUploadFile(hash, name, path); });
    previewAct->setEnabled(hasFile);
    if (hasFile && !client->uploadFilePartial) {
        auto* openAct = menu.addAction(menuIcon("FileOpen.ico"), tr("&Open File"), this,
                                       [this, hash, name, path]() { openUploadFile(hash, name, path); });
        // remote core: over the web server, collections over IPC
        openAct->setEnabled(m_ipc && (m_ipc->isLocalConnection() || !streamUrl(hash).isEmpty()
                                      || getED2KFileTypeID(name) == ED2KFileType::EmuleCollection));
    }
    menu.addSeparator();
}

void TransferPanel::previewUploadFile(const QString& hash, const QString& name, const QString& path)
{
    // still downloading: as the download's Preview (preview apps, archives)
    if (m_downloadModel->findByHash(hash)) {
        sendPreview(hash);
        return;
    }
    // complete, local core: a preview app of PreviewApps.dat gets the file itself
    if (const int app = previewApps().appForFileName(name);
        app >= 0 && m_ipc && m_ipc->isLocalConnection() && !path.isEmpty()) {
        if (!requireLocalFile(this, path, name))
            return;
        const PreviewApp a = previewApps().apps().at(static_cast<size_t>(app));
        if (!launchPlayer(a.command, a.commandArgs, path))
            QMessageBox::warning(this, tr("Preview"), tr("Failed to execute: %1 %2").arg(a.command, a.commandArgs));
        return;
    }
    const QString url = streamUrl(hash);
    if (url.isEmpty()) {
        logWarning(tr("Preview not available — web server is not running or stream token not received."));
        return;
    }
    whenStreamFound(this, url, name, [url, name] { launchPreview(url, name); });
}

void TransferPanel::openUploadFile(const QString& hash, const QString& name, const QString& path)
{
    if (getED2KFileTypeID(name) == ED2KFileType::EmuleCollection) {
        // local core: the file itself; remote: the core reads it (md4 or ed3k root)
        if (m_ipc && m_ipc->isLocalConnection() && !path.isEmpty()) {
            if (requireLocalFile(this, path, name))
                CollectionViewDialog::showForPath(m_ipc, path, this);
        } else {
            CollectionViewDialog::showForFile(m_ipc, hash, this);
        }
        return;
    }
    // local core: its path is ours to open
    if (m_ipc && m_ipc->isLocalConnection()) {
        if (requireLocalFile(this, path, name))
            QDesktopServices::openUrl(QUrl::fromLocalFile(path));
        return;
    }
    // remote core: over its web server, media into the player
    const QString url = streamUrl(hash);
    if (url.isEmpty()) {
        logWarning(tr("Open File not available — web server is not running or stream token not received."));
        return;
    }
    const ED2KFileType ft = getED2KFileTypeID(name);
    const bool media = ft == ED2KFileType::Video || ft == ED2KFileType::Audio;
    whenStreamFound(this, url, name, [url, name, media] {
        if (media)
            launchPreview(url, name);
        else
            QDesktopServices::openUrl(QUrl(url));
    });
}

} // namespace eMule
