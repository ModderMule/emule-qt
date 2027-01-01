#include "pch.h"
/// @file SharedFilesPanel.cpp
/// @brief Shared Files tab panel — implementation.

#include "panels/SharedFilesPanel.h"
#include "utils/Clipboard.h"
#include "utils/FileMissingNotice.h"
#include "utils/Appearance.h"
#include "utils/AsyncMessageBox.h"
#include "utils/SharedFilesFetch.h"
#include "utils/StringPool.h"
#include "utils/Ed3kKeyMove.h"

#include "app/IpcClient.h"
#include "app/UiState.h"
#include "app/SkinColors.h"
#include "controls/AbstractListView.h"
#include "controls/CategoryTabBar.h"
#include "controls/FilterEdit.h"
#include "controls/HashProgressBar.h"
#include "controls/TreeLoadSpinner.h"
#include "utils/DiskWaitWatch.h"
#include "controls/SharedFilesModel.h"
#include "controls/SharedPartsDelegate.h"
#include "controls/StatusFilterBar.h"
#include "dialogs/ArchivePreviewLoader.h"
#include "dialogs/ArchivePreviewPanel.h"
#include "dialogs/FileDetailDialog.h"
#include "dialogs/FindInListDialog.h"
#include "dialogs/MediaInfoPanel.h"
#include "dialogs/RenameFileDialog.h"
#include "utils/MassRenameAction.h"
#include "prefs/Preferences.h"
#include "utils/CountryFlags.h"
#include "utils/IpcFeedback.h"
#include "utils/ListActivation.h"
#include "utils/Log.h"
#include "utils/Ed3kLinkMenu.h"
#include "utils/MenuUtils.h"
#include "utils/PanelPoller.h"
#include "utils/PreviewLauncher.h"
#include "utils/FolderLister.h"
#include "utils/ShareCheck.h"
#include "utils/SharedDirState.h"
#include "utils/StatusBarNotifier.h"
#include "utils/StringUtils.h"
#include "utils/ViewNavigation.h"
#include "utils/MenuDump.h"
#include "utils/WebServices.h"
#include "dialogs/CollectionCreateDialog.h"
#include "dialogs/CollectionViewDialog.h"
#include "dialogs/Ed3kOwnSetDialog.h"
#ifdef EMULE_HAVE_HOSTER_UPLOAD
#include "dialogs/Ed3kHosterUploadDialog.h"
#endif
#ifdef EMULE_HAVE_BITTORRENT
#include "dialogs/TorrentCreatorDialog.h"
#endif
#include "panels/Ed3kOwnSetsView.h"
#include "panels/Ed3kProxyCacheView.h"
#include "panels/SharedHashingView.h"

#include "search/SearchParams.h"
#include "utils/Opcodes.h"
#include "utils/OtherFunctions.h"

#include "IpcMessage.h"
#include "app/SkinIcons.h"
#include "utils/ArgStr.h"

#include <QApplication>
#include <QCborArray>
#include <QGuiApplication>
#include <QHash>
#include <QCheckBox>
#include <QCborMap>
#include <QComboBox>
#include <QDesktopServices>
#include <QFileDialog>
#include <QDir>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDropEvent>
#include <QMimeData>
#include <QFileInfo>
#include <QFont>
#include <QFormLayout>
#include <QGroupBox>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QItemSelectionModel>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPixmap>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollBar>
#include <QSet>
#include <QScrollArea>
#include <QSplitter>
#include <QStackedWidget>
#include <QPointer>
#include <QTabWidget>
#include <QTextEdit>
#include <QTimer>
#include <QTreeView>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

namespace eMule {

using namespace Ipc;

namespace {

/// Custom role marking items that lazy-load filesystem children.
constexpr int kRoleFsItem = Qt::UserRole + 2;
/// Custom role marking the entries under "Shared Directories".
constexpr int kRoleSharedDirItem = Qt::UserRole + 3;
constexpr int kRolePath = Qt::UserRole + 1;
/// Marks the category sub-nodes: 1 a category's incoming folder, 2 its part files.
constexpr int kRoleCategoryNode = Qt::UserRole + 4;
/// Marks a UNC share root under "All Directories" (MFC m_aUNCshares)
constexpr int kRoleUncRoot = Qt::UserRole + 5;
/// A NAS under "All Directories" (its name): no folder, its mounted shares below (Finder)
constexpr int kRoleServer = Qt::UserRole + 6;

/// #124: a folder strictly below an incoming dir is shared by the core without being
/// on the list (SharedFileList::inShareTree); not the BT dir (#131)
bool inIncomingTree(const QString& path)
{
    const QString key = SharedDirState::dirKey(path);
    const QStringList roots = thePrefs.allIncomingDirs();
    for (const QString& root : roots) {
        const QString rootKey = SharedDirState::dirKey(root);
        if (!SharedDirState::isBelowKey(key, rootKey))
            continue;
        if (QStringView(key).mid(rootKey.size()).contains(u"/."))
            return false;   // hidden: not walked
        // the app's own folders below the root (with --config incoming is in the config dir)
        QStringList own = thePrefs.tempDirs();
        own << thePrefs.configDir() << thePrefs.usenetTempDir() << thePrefs.usenetWatchDir() << thePrefs.btWatchDir();
        for (const QString& dir : std::as_const(own)) {
            const QString k = SharedDirState::dirKey(dir);
            if (SharedDirState::isBelowKey(k, rootKey) && (key == k || SharedDirState::isBelowKey(key, k)))
                return false;
        }
        return true;
    }
    return false;
}

/// MFC GetFolderLabel (srchybrid/SharedDirsTreeCtrl.cpp:254): a top-level
/// folder says where it lives, "Name  (parent)"; a drive root is its path.
QString folderLabel(const QString& dir, bool topFolder)
{
    const QString clean = SharedDirState::cleanDir(dir);
    const QFileInfo info(clean);
    if (info.fileName().isEmpty())
        return QDir::toNativeSeparators(clean);
    QString label = info.fileName();
    if (topFolder)
        label += QStringLiteral("  (%1)").arg(QDir::toNativeSeparators(info.path()));
    return label;
}

/// The folder icon with an MFC image-list overlay drawn over it
/// (srchybrid/SharedDirsTreeCtrl.cpp:169-170). An empty path is the plain folder.
QIcon folderIcon(const QString& overlayPath = {})
{
    static QHash<QString, QIcon> cache;
    static quint64 skinSeen = 0;
    if (SkinIcons::instance().changedSince(skinSeen))
        cache.clear();
    if (const auto it = cache.constFind(overlayPath); it != cache.constEnd())
        return *it;

    const QIcon base = skinIcon(QStringLiteral(":/icons/FolderOpen.ico"));
    QIcon icon = base;
    if (!overlayPath.isEmpty()) {
        constexpr int kPx = 16;
        constexpr int kDpr = 2;
        QPixmap canvas(QSize(kPx, kPx) * kDpr);
        canvas.setDevicePixelRatio(kDpr);
        canvas.fill(Qt::transparent);
        {
            QPainter painter(&canvas);
            const QRect cell(0, 0, kPx, kPx);
            painter.drawPixmap(cell, base.pixmap(kPx, kPx));
            painter.drawPixmap(cell, skinIcon(overlayPath).pixmap(kPx, kPx));
        }
        icon = QIcon(canvas);
    }
    cache.insert(overlayPath, icon);
    return icon;
}

void setItemBold(QTreeWidgetItem* item, bool bold)
{
    QFont font = item->font(0);
    if (font.bold() == bold)
        return;
    font.setBold(bold);
    item->setFont(0, font);
}

/// MFC upload priority integer constants matching KnownFile.h
constexpr int PrVeryLow  = 4;
constexpr int PrLow      = 0;
constexpr int PrNormal   = 1;
constexpr int PrHigh     = 2;
constexpr int PrVeryHigh = 3;

/// Removals pushed within this time are applied together.
constexpr int kRemovalWindowMs = 100;

} // anonymous namespace

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

SharedFilesPanel::SharedFilesPanel(QWidget* parent)
    : QWidget(parent)
{
    setupUi();

    m_poller = new PanelPoller(this, [this] { onRefreshTimer(); });
}

SharedFilesPanel::~SharedFilesPanel() = default;

// ---------------------------------------------------------------------------
// IPC wiring
// ---------------------------------------------------------------------------

void SharedFilesPanel::setIpcClient(IpcClient* client)
{
    if (m_ipc)
        disconnect(m_ipc, nullptr, this, nullptr);
    m_ipc = client;
    m_ownSetsView->setIpcClient(client);
    m_proxyCacheView->setIpcClient(client);
    m_hashingView->setIpcClient(client);
    m_categoryTabBar->setIpcClient(client);
    if (client && MenuDump::level() > 0 && !findChild<QTimer*>(QStringLiteral("menuDump"))) {
        auto* dump = new QTimer(this);
        dump->setObjectName(QStringLiteral("menuDump"));
        connect(dump, &QTimer::timeout, this, &SharedFilesPanel::dumpEd3kMenus);
        dump->start(20'000);
    }
    // row-update pushes only while this list is on screen
    m_poller->setOnScreenHook(client ? client->pushGroupHold(Ipc::PushGroupShared) : nullptr);
    m_haveSnapshot = false;

    if (!m_ipc) {
        m_poller->setEnabled(false);
        m_model->clear();
        showFilesCount(0);
        m_hashProgress->reset();
        return;
    }

    // The list is fetched once and then kept current by pushes; the timer is only a
    // net under them, for the few things that have no push.
    m_poller->setInterval(kResyncMs);
    connect(m_ipc, &IpcClient::connected, this, [this]() {
        resetFilesystemTree();
        m_poller->setEnabled(true);
        m_categoryTabBar->requestCategories();
    });
    connect(m_ipc, &IpcClient::categoriesChanged, this, [this] { m_categoryTabBar->requestCategories(); });
    connect(m_ipc, &IpcClient::disconnected, this, [this]() {
        m_poller->setEnabled(false);
        m_haveSnapshot = false;
        m_model->clear();
        showFilesCount(0);
        m_hashProgress->reset();
        updateRetryFailedButton();
    });
    // a drive went away: its folders are marked now, not at the next recheck
    connect(m_ipc, &IpcClient::notifierEvent, this, [this](const IpcMessage& msg) {
        if (msg.fieldInt(0) == static_cast<qint64>(Ipc::NotifierEvent::DriveLost))
            checkFolderAccess();
    });
    connect(m_ipc, &IpcClient::sharedFileUpdated, this, &SharedFilesPanel::onSharedFilesPushed);
    // batch 15: a file moved key, or hiding moved: the ed3k Key column again
    connect(m_ipc, &IpcClient::ed3kHideChanged, this, [this] { requestSharedFiles(); });
    connect(m_ipc, &IpcClient::sharedFileRemoved, this, &SharedFilesPanel::onSharedFileRemovedPush);
    connect(m_ipc, &IpcClient::sharedHashingChanged, this, [this](int count, int percent, qint64 secondsLeft) {
        m_hashProgress->setProgress(count, percent, secondsLeft);
        updateHashingNode(count);
        updateRetryFailedButton();
        if (m_browseDir.isEmpty())   // a browsed folder has its own header
            showFilesCount(m_haveSnapshot ? m_model->fileCount() : 0);
    });

    m_poller->setEnabled(m_ipc->isConnected());
    if (m_ipc->isConnected())
        m_categoryTabBar->requestCategories();
}

QString SharedFilesPanel::dropSharePath(const QTreeWidgetItem* dragged, const QTreeWidgetItem* target) const
{
    if (!dragged || !target || !dragged->data(0, kRoleFsItem).toBool())
        return {};
    // only onto the shared side: the node itself or a folder listed under it
    if (target != m_sharedDirsItem && !target->data(0, kRoleSharedDirItem).toBool())
        return {};
    const QString path = dragged->data(0, kRolePath).toString();
    if (path.isEmpty() || SharedDirState::isSharedDir(thePrefs.sharedDirs(), path)
        || !thePrefs.isShareableDirectory(path))
        return {};
    return path;
}

void SharedFilesPanel::setStreamToken(const QString& token)
{
    m_streamToken = token;
    m_categoryTabBar->setStreamToken(token);   // Open Incoming Folder against a remote core
}

bool SharedFilesPanel::eventFilter(QObject* watched, QEvent* event)
{
    if (m_fileView && watched == m_fileView->viewport())
        return handleExternalShareDrop(event) || QWidget::eventFilter(watched, event);
    if (watched != m_folderTree->viewport())
        return QWidget::eventFilter(watched, event);

    switch (event->type()) {
    case QEvent::DragEnter:
    case QEvent::DragMove: {
        auto* drag = static_cast<QDragMoveEvent*>(event);
        const bool ok = drag->source() == m_folderTree
            && !dropSharePath(m_folderTree->currentItem(),
                              m_folderTree->itemAt(drag->position().toPoint())).isEmpty();
        // DragEnter is accepted for any drag of our own, or no DragMove would follow
        if (ok || (event->type() == QEvent::DragEnter && drag->source() == m_folderTree))
            drag->acceptProposedAction();
        else
            drag->ignore();
        return true;
    }
    case QEvent::Drop: {
        auto* drop = static_cast<QDropEvent*>(event);
        const QString path = drop->source() == m_folderTree
            ? dropSharePath(m_folderTree->currentItem(), m_folderTree->itemAt(drop->position().toPoint()))
            : QString();
        if (!path.isEmpty() && m_ipc && m_ipc->isConnected()) {
            QStringList dirs = thePrefs.sharedDirs();
            dirs.append(path);
            sendShareDirsUpdate(dirs);
            drop->acceptProposedAction();
        } else {
            drop->ignore();
        }
        return true;   // never let the tree move its own items
    }
    default:
        return QWidget::eventFilter(watched, event);
    }
}

void SharedFilesPanel::rebuildCategoryNodes(const QList<std::pair<QString, QString>>& categories)
{
    // MFC FilterTreeReloadTree (SharedDirsTreeCtrl.cpp:324-368)
    const SharedCategoryNodes nodes = sharedCategoryNodes(categories, thePrefs.incomingDir());

    // Keep the user on the node they were on, by what it filters
    QTreeWidgetItem* current = m_folderTree->currentItem();
    const bool onCategoryNode = current && current->data(0, kRoleCategoryNode).toInt() != 0;
    const int keptKind = onCategoryNode ? current->data(0, kRoleCategoryNode).toInt() : 0;
    const QString keptPath = onCategoryNode ? current->data(0, kRolePath).toString() : QString();
    QTreeWidgetItem* keptParent = onCategoryNode ? current->parent() : nullptr;

    const QSignalBlocker blocker(m_folderTree);
    qDeleteAll(m_incomingItem->takeChildren());
    qDeleteAll(m_incompleteItem->takeChildren());

    QTreeWidgetItem* reselect = nullptr;
    for (const QString& dir : nodes.incomingDirs) {
        // last known; checkFolderAccess() asks again below
        const bool accessible = !m_noAccessKeys.contains(SharedDirState::dirKey(dir));
        // MFC labels these as top folders too (SharedDirsTreeCtrl.cpp:341)
        auto* item = new QTreeWidgetItem(m_incomingItem, {folderLabel(dir, true)});
        item->setToolTip(0, QDir::toNativeSeparators(dir));
        item->setData(0, Qt::UserRole, static_cast<int>(SharedFilterType::SpecificDir));
        item->setData(0, kRolePath, dir);
        item->setData(0, kRoleCategoryNode, 1);
        // a folder that is gone gets MFC's warning overlay
        item->setIcon(0, folderIcon(accessible ? QString()
                                               : QStringLiteral(":/icons/NoAccessFolderOvl.ico")));
        if (keptKind == 1 && keptPath == dir)
            reselect = item;
    }
    m_incomingItem->sortChildren(0, Qt::AscendingOrder);
    for (const auto& [index, title] : nodes.incomplete) {
        auto* item = new QTreeWidgetItem(m_incompleteItem, {title.isEmpty() ? tr("All") : title});
        item->setData(0, Qt::UserRole, static_cast<int>(SharedFilterType::IncompleteCategory));
        item->setData(0, kRolePath, QString::number(index));
        item->setData(0, kRoleCategoryNode, 2);
        item->setIcon(0, skinIcon(QStringLiteral(":/icons/FolderOpen.ico")));
        if (keptKind == 2 && keptPath == QString::number(index))
            reselect = item;
    }
    if (onCategoryNode)
        m_folderTree->setCurrentItem(reselect ? reselect : keptParent);
    checkFolderAccess();
}

// ---------------------------------------------------------------------------
// Slots
// ---------------------------------------------------------------------------

void SharedFilesPanel::onRefreshTimer()
{
    requestSharedFiles();
    syncSharedDirState();
}

void SharedFilesPanel::onFolderSelectionChanged()
{
    auto items = m_folderTree->selectedItems();
    if (items.isEmpty())
        return;

    auto* item = items.first();

    // My ed3k Sets: its rows in place of the file list
    const bool ownSets = item == m_ownSetsItem;
    // Proxy cache: the hoster proxy's blobs, likewise
    const bool proxyCache = item == m_proxyCacheItem;
    // Hashing: the hash queue, likewise
    const bool hashing = item == m_hashingItem;
    showListPage(ownSets      ? static_cast<QWidget*>(m_ownSetsView)
                 : proxyCache ? static_cast<QWidget*>(m_proxyCacheView)
                 : hashing    ? static_cast<QWidget*>(m_hashingView)
                              : m_fileView);
    m_networkBar->setEnabled(!ownSets && !proxyCache && !hashing);   // filters the file list only
    if (hashing)
        return;   // the view polls while on screen
    if (ownSets) {
        m_ownSetsView->refresh();
        return;
    }
    if (proxyCache) {
        m_proxyCacheView->refresh();
        return;
    }

    // Determine filter type from item data
    const int filterType = item->data(0, Qt::UserRole).toInt();
    const QString path = item->data(0, Qt::UserRole + 1).toString();

    // A real directory under "All Directories" browses the filesystem: the list then
    // holds unshared files too, each with a checkbox. Everything else — including the
    // "All Directories" root itself, which carries no path — just filters the share.
    const bool browse = item->data(0, kRoleFsItem).toBool() && !path.isEmpty();
    m_browseDir = browse ? path : QString();
    m_model->setBrowseMode(browse);

    if (browse) {
        // The listing is the whole folder: drop the last node's filter (Incomplete,
        // a category, another dir), or it hides every browsed row
        m_proxy->setFolderFilter(SharedFilterType::AllShared, {}, false);
        m_networkCountTimer->start();
        requestBrowseDirectory(path);
        return;
    }

    // Both split the share at the main incoming dir
    const auto type = static_cast<SharedFilterType>(filterType);
    const bool byIncoming = type == SharedFilterType::Incoming || type == SharedFilterType::SharedDirs;
    m_proxy->setFolderFilter(type, byIncoming ? thePrefs.incomingDir() : path,
                             byIncoming);
    m_networkCountTimer->start();
    requestSharedFiles();
}

void SharedFilesPanel::onNetworkFilterChanged(int filter)
{
    const ViewSelection selection = saveSelection();
    m_proxy->setNetworkFilter(static_cast<SharedFilesSortProxy::NetworkFilter>(filter));
    theUiState.setSharedNetworkFilter(m_networkBar->current());
    restoreSelection(selection);
    onFileSelectionChanged();
}

void SharedFilesPanel::onFileSelectionChanged()
{
    if (m_restoringSelection)
        return;   // our own doing, and the tabs are refreshed once the restore completes

    updateStatsTab();
    updateContentTab();
    updateEd2kTab();
}

void SharedFilesPanel::onFileContextMenu(const QPoint& pos)
{
    // Act on the selection, not on the row under the cursor: Qt leaves a multi-selection
    // intact on a right-click, and right-clicking below the last row must still target it.
    const QStringList hashes = selectedHashes();
    const bool hasSel = !hashes.isEmpty();
    const bool singleSel = hashes.size() == 1;

    // Snapshot for building the menu only — every action captures hashes by value and
    // re-resolves through findByHash, because a refresh replaces the model's rows while
    // the menu (or a dialog it opened) is still up.
    const std::vector<const SharedFileRow*> sel = rowsForHashes(hashes);
    const SharedFileRow* single = (singleSel && !sel.empty()) ? sel.front() : nullptr;

    // A part file is an unfinished download: it cannot be unshared (MFC greys it,
    // srchybrid/SharedFilesCtrl.cpp:768-769); Delete cancels it after asking.
    QStringList completeHashes;
    for (const SharedFileRow* f : sel) {
        if (!f->isPartFile)
            completeHashes << f->hash;
    }

    const bool localConn = m_ipc && m_ipc->isLocalConnection();

    // Rebuild menu
    if (!m_contextMenu)
        m_contextMenu = new QMenu(this);
    else
        m_contextMenu->clear();

    // Open File — one complete file at a time. Against a remote core the file lives on
    // the daemon's host and travels over the web server, so this stays available there
    // as long as the stream token has arrived.
    {
        auto* act = showListKey(m_contextMenu->addAction(menuIcon("FileOpen.ico"), tr("&Open File"), this,
                                             [this, hashes]() { openSharedFile(hashes.value(0)); }), ListKey::Activate);
        const bool canOpen = singleSel && single && !single->isPartFile
                             && (localConn || !m_streamToken.isEmpty());
        act->setEnabled(canOpen);

        // MFC SetDefaultItem(bSingleCompleteFileSelected ? MP_OPEN : -1)
        // (srchybrid/SharedFilesCtrl.cpp:770) — bold only while it applies.
        setMenuDefaultAction(m_contextMenu, canOpen ? act : nullptr);
    }

    // Open Folder
    {
        auto* act = m_contextMenu->addAction(menuIcon("FolderOpen.ico"), tr("Open Folder"), this,
                                             [this, hashes]() {
            if (const SharedFileRow* f = m_model->findByHash(hashes.value(0)))
                whenLocalFile(this, f->filePath(), f->fileName,
                              [this, folder = f->path] { openLocal(this, folder); });
        });
        act->setEnabled(singleSel && single && !single->isPartFile && localConn);
    }

    m_contextMenu->addSeparator();

    // Rename
    {
        auto* act = showListKey(m_contextMenu->addAction(menuIcon("Rename.ico"), tr("Rename..."), this,
                                             &SharedFilesPanel::renameSelectedFile), ListKey::Rename);
        act->setEnabled(singleSel && single && !single->isPartFile);
    }

    // Mass Rename — advanced mode, as in MorphXT; part files only change their name
    if (thePrefs.showExtControls()) {
        auto* act = m_contextMenu->addAction(menuIcon("FileRename.ico"), tr("Mass Rename..."), this,
                                             [this, hashes]() {
            QList<MassRenameDialog::Item> items;
            for (const SharedFileRow* f : rowsForHashes(hashes))
                items.append({f->hash, f->fileName, f->isPartFile ? QString() : f->path});
            MassRenameAction::run(this, m_ipc, std::move(items), [this] { requestSharedFiles(); });
        });
        act->setEnabled(hasSel);
    }

    // Delete From Disk — unfinished files are cancelled downloads; the question says so
    {
        auto* act = showListKey(m_contextMenu->addAction(menuIcon("Delete.ico"), tr("Delete From Disk"), this,
                                             [this, hashes]() { sendDeleteFilesBatch(hashes); }), ListKey::Remove);
        act->setEnabled(hasSel);
    }

    // Unshare — acts on the complete files in the selection; part files stay put.
    // A file in the incoming directory cannot be unshared at all (the daemon refuses
    // it, MFC greys it: srchybrid/SharedFilesCtrl.cpp:1598), and neither can a browsed
    // row the daemon already told us is locked.
    {
        // shareToggleable carries the daemon's own shouldBeShared(..., mustBeShared)
        // answer in both modes, so this needs no guess about where incoming lives.
        const bool anyUnshareable = std::ranges::any_of(sel, [](const SharedFileRow* f) {
            return !f->isPartFile && f->shareToggleable;
        });
        auto* act = m_contextMenu->addAction(menuIcon("ListRemove.ico"), tr("Unshare"), this,
                                             [this, completeHashes]() {
            sendUnshareBatch(completeHashes);
        });
        act->setEnabled(!completeHashes.isEmpty() && anyUnshareable);
    }

    m_contextMenu->addSeparator();

    // Priority (Upload) submenu
    {
        auto* prioMenu = m_contextMenu->addMenu(menuIcon("FilePriority.ico"), tr("Priority (Upload)"));
        prioMenu->setEnabled(hasSel);
        if (hasSel) {
            // A mixed selection gets no check mark at all — MFC clears uPrioMenuItem the
            // same way (srchybrid/SharedFilesCtrl.cpp:735).
            auto addPrioAction = [&](const QString& text, int prio) {
                auto* act = prioMenu->addAction(text, this, [this, hashes, prio]() {
                    sendSetPriorityBatch(hashes, prio, false);
                });
                const bool allMatch = std::ranges::all_of(sel, [prio](const SharedFileRow* f) {
                    return !f->isAutoUpPriority && f->upPriority == prio;
                });
                if (allMatch)
                    act->setCheckable(true), act->setChecked(true);
            };
            addPrioAction(tr("Very Low"),  PrVeryLow);
            addPrioAction(tr("Low"),       PrLow);
            addPrioAction(tr("Normal"),    PrNormal);
            addPrioAction(tr("High"),      PrHigh);
            addPrioAction(tr("Release"),   PrVeryHigh);   // MFC IDS_PRIORELEASE
            prioMenu->addSeparator();
            auto* autoAct = prioMenu->addAction(tr("Auto"), this, [this, hashes]() {
                sendSetPriorityBatch(hashes, PrNormal, true);
            });
            if (std::ranges::all_of(sel, &SharedFileRow::isAutoUpPriority))
                autoAct->setCheckable(true), autoAct->setChecked(true);
        }
    }

    // Assign To Category — advanced mode only; shared files, part files too
    if (thePrefs.showExtControls()) {
        QStringList filed;   // a browsed file that is not shared has no hash
        for (const SharedFileRow* f : sel)
            if (!f->hash.isEmpty())
                filed << f->hash;
        m_categoryTabBar->addAssignMenu(m_contextMenu, [this, filed](int category) {
            sendSetCategoryBatch(filed, category);
        }, std::ranges::any_of(sel, [](const SharedFileRow* f) { return f->category > 0; }))
            ->setEnabled(!filed.isEmpty() && m_ipc && m_ipc->isConnected());
    }

    // PowerShare submenu — advanced mode only; complete eD2K and ed3k files
    if (thePrefs.showExtControls()) {
        auto* powerMenu = m_contextMenu->addMenu(menuIcon("Upload.ico"), tr("PowerShare"));
        powerMenu->setEnabled(!completeHashes.isEmpty());
        const auto addMode = [&](const QString& text, int mode) {
            auto* act = powerMenu->addAction(text, this, [this, completeHashes, mode] {
                sendPowerShareBatch(completeHashes, mode);
            });
            // A mixed selection gets no check mark, as the priorities above
            act->setCheckable(true);
            act->setChecked(hasSel && std::ranges::all_of(sel, [mode](const SharedFileRow* f) {
                return f->powerShareOverride == mode;
            }));
        };
        addMode(tr("Default (as in the options)"), kPowerShareDefault);
        addMode(tr("Off"), static_cast<int>(PowerShareMode::Off));
        addMode(tr("On"), static_cast<int>(PowerShareMode::On));
        addMode(tr("Automatic"), static_cast<int>(PowerShareMode::Auto));
    }

#ifdef EMULE_HAVE_HOSTER_UPLOAD
    // Upload to Hosters — complete files with an eD2K hash (docs/hoster-upload.local.md §6.7)
    {
        QStringList md4s;
        for (const SharedFileRow* f : sel)
            if (!f->isPartFile && !f->ed3kOnly)
                md4s << f->hash;
        Ed3kHosterUploadDialog::addMenu(m_contextMenu, m_ipc, this, md4s);
    }
#endif

    // My ed3k Folders: the selected files as one, beside "Create Torrent"; also without
    // extended controls (was: in the Collection submenu)
    if (thePrefs.ed3kEnabled()) {
        m_contextMenu->addAction(menuIcon("FolderOpen.ico"), tr("Share as ed3k Folder..."), this, [this, hashes]() {
            QStringList paths;
            for (const SharedFileRow* r : rowsForHashes(hashes))
                if (r && !r->isPartFile && !r->filePath().isEmpty())
                    paths << r->filePath();
            Ed3kOwnSetDialog::run(m_ipc, this, paths);
        })->setEnabled(hasSel && m_ipc && m_ipc->isConnected());
    }

    // Collection submenu — advanced mode only
    if (thePrefs.showExtControls()) {
        const bool isColl = singleSel && single && single->isCollection;
        const bool hasAuthorKey = isColl && single->hasCollectionAuthorKey;
        const QString hash = hasSel ? hashes.constFirst() : QString{};

        auto* collMenu = m_contextMenu->addMenu(menuIcon("SharedFilesList.ico"), tr("Collection"));

        // Create Collection...
        auto* createAct = collMenu->addAction(tr("Create Collection..."), this, [this, hashes]() {
            auto* dlg = new CollectionCreateDialog(m_ipc, hashes, this);
            dlg->setAttribute(Qt::WA_DeleteOnClose);
            dlg->show();
        });
        createAct->setEnabled(hasSel);
        createAct->setProperty("ed2kOnly", true);   // an eD2K collection

        collMenu->addSeparator();

        // Modify Collection...
        auto* modifyAct = collMenu->addAction(tr("Modify Collection..."), this, [this, hash]() {
            Ipc::IpcMessage msg(Ipc::IpcMsgType::GetCollectionInfo);
            msg.append(hash);
            m_ipc->sendRequest(std::move(msg), [this](const Ipc::IpcMessage& resp) {
                if (resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0))
                    return;
                const QCborMap data = resp.fieldMap(1);
                const QString name = data.value(QStringLiteral("name")).toString();
                const bool textFmt = data.value(QStringLiteral("textFormat")).toBool();
                const QCborArray filesArr = data.value(QStringLiteral("files")).toArray();

                QList<QVariantMap> files;
                for (const auto& v : filesArr) {
                    const QCborMap fm = v.toMap();
                    QVariantMap row;
                    row[QStringLiteral("hash")] = fm.value(QStringLiteral("hash")).toString();
                    row[QStringLiteral("fileName")] = fm.value(QStringLiteral("fileName")).toString();
                    row[QStringLiteral("fileSize")] = fm.value(QStringLiteral("fileSize")).toInteger();
                    files.append(row);
                }

                auto* dlg = new CollectionCreateDialog(m_ipc, {}, this);
                dlg->loadExistingCollection(name, files, textFmt);
                dlg->setAttribute(Qt::WA_DeleteOnClose);
                dlg->show();
            });
        });
        modifyAct->setEnabled(isColl);

        // View Collection...
        auto* viewAct = collMenu->addAction(tr("View Collection..."), this,
                                            [this, hash]() { CollectionViewDialog::showForFile(m_ipc, hash, this); });
        viewAct->setEnabled(isColl);

        // Search Author's Collections...
        // Like MFC's MP_SEARCHAUTHOR (srchybrid/SharedFilesCtrl.cpp:1013), this is just an
        // ordinary Kad keyword search on the author's public key, restricted to collection
        // files and captioned with the author's name.
        auto* searchAct = collMenu->addAction(tr("Search Author's Collections..."), this, [this, hash]() {
            if (!m_ipc || !m_ipc->isConnected())
                return;
            Ipc::IpcMessage msg(Ipc::IpcMsgType::GetCollectionInfo);
            msg.append(hash);
            QPointer<SharedFilesPanel> self(this);
            m_ipc->sendRequest(std::move(msg), [self](const Ipc::IpcMessage& resp) {
                if (!self)
                    return;
                if (!IpcFeedback::checkOrWarn(resp, self, tr("Search Author's Collections")))
                    return;

                const QCborMap data = resp.fieldMap(1);
                const QString authorKeyHex = data.value(QStringLiteral("authorKeyHex")).toString();
                if (authorKeyHex.isEmpty()) {
                    AsyncMessageBox::warning(self, tr("Search Author's Collections"),
                        tr("This collection carries no author key, so its author's other "
                           "collections cannot be looked up."));
                    return;
                }

                const QString authorName = data.value(QStringLiteral("authorName")).toString();
                emit self->searchRequested(authorKeyHex,
                                           QStringLiteral(ED2KFTSTR_EMULECOLLECTION),
                                           static_cast<int>(SearchType::Kademlia),
                                           stringLimit(authorName, 50));
            });
        });
        searchAct->setEnabled(hasAuthorKey);
    }

    m_contextMenu->addSeparator();

    // Details... / Comments... — several files open one combined sheet, as in MFC
    {
        auto* act = showListKey(m_contextMenu->addAction(menuIcon("FileInfo.ico"), tr("&Details..."), this,
                                             [this, hashes]() {
            fetchAndShowSharedFileDetails(hashes, FileDetailDialog::General);
        }), ListKey::Details);
        act->setEnabled(hasSel);
    }
    {
        auto* act = m_contextMenu->addAction(menuIcon("FileComments.ico"), tr("Comm&ents..."), this,
                                             [this, hashes]() {
            fetchAndShowSharedFileDetails(hashes, FileDetailDialog::Comments);
        });
        act->setEnabled(hasSel);
    }

    // MFC shows one of the two, picked by the hidden ShowCopyEd2kLinkCmd INI key
    // (SharedFilesCtrl.cpp:1332-1335); both here (issue #42)
    {
        auto* act = showListKey(m_contextMenu->addAction(menuIcon("eD2kLink.ico"), tr("Copy eD2K &Links"), this,
                                             [this, hashes]() { copyEd2kLinks(hashes); }), ListKey::Copy);
        act->setEnabled(hasSel);
        act->setProperty("ed2kOnly", true);
    }
    {
        auto* act = m_contextMenu->addAction(menuIcon("eD2kLink.ico"), tr("eD2K Links..."), this,
                                             [this, hashes]() {
            fetchAndShowSharedFileDetails(hashes, FileDetailDialog::Ed2kLink);
        });
        act->setEnabled(hasSel);
        act->setProperty("ed2kOnly", true);
    }
    // their ed3k:file counterparts (no MFC original), as in Transfers
    {
        QList<Ed3kLinkMenu::File> links;
        for (const SharedFileRow* f : sel)   // an ed3k-only file by its root (ed3k off too)
            links.append({f->fileId(), f->fileName, f->fileSize});
        // "ed3k Links..." is a tab of File Details, as "eD2K Links..." is
        Ed3kLinkMenu::addActions(m_contextMenu, this, m_ipc, links, [this, hashes] {
            fetchAndShowSharedFileDetails(hashes, FileDetailDialog::Ed3kLink);
        });
    }
    // batch 15, hops.md §1: move to the other ed3k key (asks first); all selected under one key
    {
        const QString key = sel.empty() ? QString() : sel.front()->ed3kKey;
        const bool same = !key.isEmpty()
                          && std::ranges::all_of(sel, [&key](const SharedFileRow* f) { return f->ed3kKey == key; });
        const bool toAnon = key != QLatin1String("Anonymous");
        auto* act = m_contextMenu->addAction(toAnon ? tr("Move to Anonymous ed3k Key...") : tr("Move to Node ed3k Key..."),
                                             this, [this, hashes, toAnon]() { moveEd3kKey(hashes, toAnon); });
        gateEd3kKeyMove(act, m_contextMenu, toAnon, m_ed3kKeyState, same);
    }

#ifdef EMULE_HAVE_BITTORRENT
    // Torrent Creator (#191): one complete file, or several complete files of one folder
    // as a torrent named after that folder
    if (thePrefs.btEnabled()) {
        QString root;
        QStringList only;
        bool oneFolder = !sel.empty();
        for (const SharedFileRow* f : sel) {
            const QFileInfo fi(f->filePath());
            if (f->isPartFile || f->filePath().isEmpty() || (!root.isEmpty() && fi.absolutePath() != root)) {
                oneFolder = false;
                break;
            }
            root = fi.absolutePath();
            only << fi.fileName();
        }
        auto* act = m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/Torrent.ico")), tr("Create Torrent..."),
                                             this, [this, root, only]() {
            if (only.size() == 1)
                TorrentCreatorDialog::run(m_ipc, this, QDir(root).filePath(only.constFirst()));
            else
                TorrentCreatorDialog::run(m_ipc, this, root, only);
        });
        act->setEnabled(oneFolder && m_ipc && m_ipc->isConnected());

        // #212: the torrents that have the selected files; the files stay
        addRemoveTorrentAction(m_contextMenu, torrentsOf(sel));
    }
#endif

    // The link the IRC nick menu's "Send this to friend" offers (MFC Irc_SetSendLink,
    // srchybrid/SharedFilesCtrl.cpp:787, :826-828). Advanced mode only, as in MFC (:1318).
    if (thePrefs.showExtControls()) {
        const QString link = single ? single->ed2kLink() : QString();
        auto* act = m_contextMenu->addAction(menuIcon("IRCClipboard.ico"), tr("Add To IRC Clipboard"),
                                             this, [this, link]() { emit ircSendLinkChosen(link); });
        act->setEnabled(m_ircConnected && !link.isEmpty());
    }

    // Find — searches the list itself, so it only needs the list to be non-empty
    {
        auto* act = showListKey(m_contextMenu->addAction(menuIcon("Search.ico"), tr("Find...")), ListKey::Find);
        connect(act, &QAction::triggered, this, &SharedFilesPanel::showFindDialog);
        act->setEnabled(m_proxy->rowCount() > 0);
    }

    // Web Services submenu — the macros describe one file (MFC greys it for a multi-selection).
    // Advanced mode only.
    if (thePrefs.showExtControls()) {
        auto* webMenu = m_contextMenu->addMenu(menuIcon("Web.ico"), tr("&Web Services"));
        if (single) {
            // ed3k-only: no eD2K hash, #hashid entries left out
            WebServices::instance().populateFileMenu(webMenu, single->ed3kOnly ? QString() : single->hash,
                                                      single->fileName, static_cast<uint64_t>(single->fileSize),
                                                      single->ed3kRoot);
        }
        if (webMenu->isEmpty())
            webMenu->setEnabled(false);
    }

    // an ed3k-only file (hashed while eD2K was disabled) has no eD2K hash or link
    if (std::ranges::any_of(sel, &SharedFileRow::ed3kOnly))
        for (QAction* a : m_contextMenu->findChildren<QAction*>())
            if (a->property("ed2kOnly").toBool())
                a->setEnabled(false);

    m_contextMenu->popup(m_fileView->viewport()->mapToGlobal(pos));
}

// ---------------------------------------------------------------------------
// UI setup
// ---------------------------------------------------------------------------

void SharedFilesPanel::setupUi()
{
    m_model = new SharedFilesModel(this);
    connect(m_model, &SharedFilesModel::shareToggleRequested,
            this, &SharedFilesPanel::sendSetFileShared);
    m_proxy = new SharedFilesSortProxy(this);
    m_proxy->setSourceModel(m_model);
    m_proxy->setSortRole(Qt::UserRole);

    auto* mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);

    // Vertical splitter: top (tree+files) / bottom (tabs)
    m_vertSplitter = new QSplitter(Qt::Vertical, this);
    m_vertSplitter->setHandleWidth(4);
    m_vertSplitter->setChildrenCollapsible(false);
    useThemedSplitterHandles(m_vertSplitter);

    m_vertSplitter->addWidget(createTopSection());
    m_vertSplitter->addWidget(createBottomTabs());
    m_vertSplitter->setStretchFactor(0, 3);
    m_vertSplitter->setStretchFactor(1, 1);

    theUiState.bindSharedVertSplitter(m_vertSplitter);

    mainLayout->addWidget(m_vertSplitter, 1);

    // the tree takes the first focus, not the filter box above it
    setTabOrder(m_folderTree, m_filterEdit);
}

QWidget* SharedFilesPanel::createTopSection()
{
    auto* widget = new QWidget;
    auto* layout = new QVBoxLayout(widget);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    // Header label
    auto* headerRow = new QHBoxLayout;
    headerRow->setContentsMargins(4, 0, 0, 0);
    headerRow->setSpacing(2);

    auto* icon = new QLabel;
    icon->setFixedSize(16, 16);
    icon->setScaledContents(true);
    setSkinPixmap(icon, QStringLiteral(":/icons/SharedFilesList.ico"));
    headerRow->addWidget(icon);

    m_headerLabel = new QLabel(tr("Shared Files (0)"));
    QFont bold = m_headerLabel->font();
    bold.setBold(true);
    m_headerLabel->setFont(bold);
    m_headerLabel->setFixedHeight(22);
    headerRow->addWidget(m_headerLabel);
    m_hashProgress = new HashProgressBar;
    headerRow->addWidget(m_hashProgress);
    // a sleeping or slow disk: the read runs on, the window says why nothing shows yet
    m_diskWait = new DiskWaitWatch(this);
    m_diskWaitLabel = new QLabel(tr("Waiting for disk..."));
    m_diskWaitLabel->setFixedHeight(22);
    m_diskWaitLabel->setContentsMargins(6, 0, 0, 0);
    m_diskWaitLabel->hide();
    headerRow->addWidget(m_diskWaitLabel);
    connect(m_diskWait, &DiskWaitWatch::waitingChanged, m_diskWaitLabel, &QWidget::setVisible);
    headerRow->addStretch(1);

    // Filter box as on Transfers / Torrents, for the list of the selected tree node. MFC has it
    // above the tree (emule.rc:417-430), always shown: so here without "Show more controls" too.
    m_filterEdit = new FilterEdit;
    m_filterEdit->setMinimumWidth(100);
    m_filterEdit->setMaximumWidth(200);
    m_filterEdit->setFixedHeight(22);
    headerRow->addWidget(m_filterEdit, 1);

    // Files by the network they came from
    QStringList networks;
    for (int f = 0; f < SharedFilesSortProxy::NetworkFilterCount; ++f)
        networks << SharedFilesSortProxy::networkFilterName(static_cast<SharedFilesSortProxy::NetworkFilter>(f));
    m_networkBar = new StatusFilterBar(networks, theUiState.sharedNetworkFilter());
    m_networkBar->layout()->setContentsMargins(0, 0, 0, 0);
    m_networkBar->setFixedHeight(22);
    m_networkBar->setRowOn(thePrefs.showExtControls());
    m_networkBar->setToolTip(tr("Files by the network they came from. \"eD2K + ed3k\" also holds "
                                "the files you shared yourself."));
    m_proxy->setNetworkFilter(static_cast<SharedFilesSortProxy::NetworkFilter>(m_networkBar->activeFilter()));
    connect(m_networkBar, &StatusFilterBar::filterChanged, this, &SharedFilesPanel::onNetworkFilterChanged);
    headerRow->addWidget(m_networkBar);

    // Files by category, "Show more controls" only. The list, its editing and the drop-down
    // are the other windows'.
    m_categoryTabBar = new CategoryTabBar;
    m_categoryTabBar->setViewFiltersShown(false);
    m_categoryTabBar->setVisible(thePrefs.showExtControls());
    m_categoryTabBar->setRowCounter([this](int category) { return m_proxy->rowsInCategory(category); });
    connect(m_categoryTabBar, &CategoryTabBar::currentCategoryChanged, this, [this](int category) {
        const ViewSelection selection = saveSelection();
        m_proxy->setCategoryFilter(thePrefs.showExtControls() ? category : 0);
        m_networkCountTimer->start();
        restoreSelection(selection);
        onFileSelectionChanged();
    });
    connect(m_categoryTabBar, &CategoryTabBar::categoriesReloaded, this, [this] {
        m_model->setCategoryNames(m_categoryTabBar->categoryNames());
        QList<std::pair<QString, QString>> nodes;
        for (const DownloadCategory& c : m_categoryTabBar->categories())
            nodes.append({c.title, c.incomingPath});
        rebuildCategoryNodes(nodes);
    });
    headerRow->addWidget(m_categoryTabBar);
    headerRow->addWidget(m_categoryTabBar->listButton());

    // whatever changes the listed rows: at most one recount per 200 ms
    m_networkCountTimer = new QTimer(this);
    m_networkCountTimer->setSingleShot(true);
    m_networkCountTimer->setInterval(200);
    connect(m_networkCountTimer, &QTimer::timeout, this, &SharedFilesPanel::updateNetworkCounts);
    // a gone folder (unmounted share, sleeping NAS) may come back: re-ask until none is gone
    m_accessRecheckTimer = new QTimer(this);
    m_accessRecheckTimer->setInterval(30'000);
    connect(m_accessRecheckTimer, &QTimer::timeout, this, [this] {
        if (isVisible())
            checkFolderAccess();
    });

    const auto recount = [this] {
        if (!m_networkCountTimer->isActive())
            m_networkCountTimer->start();
    };
    connect(m_model, &QAbstractItemModel::modelReset, this, recount);
    connect(m_model, &QAbstractItemModel::rowsInserted, this, recount);
    connect(m_model, &QAbstractItemModel::rowsRemoved, this, recount);
    connect(m_model, &QAbstractItemModel::dataChanged, this, recount);

    m_reloadButton = new QPushButton(tr("Reload"));
    m_reloadButton->setFlat(true);
    m_reloadButton->setFixedHeight(22);
#ifdef Q_OS_MACOS
    const QString modifierKey = QStringLiteral("\u2318");
#else
    const QString modifierKey = QStringLiteral("Ctrl");
#endif
    m_reloadButton->setToolTip(tr("Rescan the shared directories. Hold %1 to re-read the "
                                  "media information of all shared files instead.")
                                   .arg(modifierKey));
    // Ctrl+click re-reads the media tags instead (MFC OnBnClickedReloadSharedFiles)
    connect(m_reloadButton, &QPushButton::clicked, this, [this] {
        onReloadClicked(QGuiApplication::keyboardModifiers().testFlag(Qt::ControlModifier));
    });
    headerRow->addWidget(m_reloadButton);

    m_retryFailedButton = new QPushButton;
    m_retryFailedButton->setFlat(true);
    m_retryFailedButton->setFixedHeight(22);
    m_retryFailedButton->setToolTip(tr("Hash the files that could not be read again, e.g. after "
                                       "a network share or disk was away."));
    connect(m_retryFailedButton, &QPushButton::clicked, this, &SharedFilesPanel::onRetryFailedClicked);
    headerRow->addWidget(m_retryFailedButton);
    updateRetryFailedButton();

    layout->addLayout(headerRow);

    // Horizontal splitter: folder tree (left) + file list (right)
    m_horzSplitter = new QSplitter(Qt::Horizontal);
    m_horzSplitter->setHandleWidth(4);
    m_horzSplitter->setChildrenCollapsible(false);
    useThemedSplitterHandles(m_horzSplitter);

    // --- Folder tree ---
    auto* folderTree = new ListTreeWidget;
    m_folderTree = folderTree;
    // MFC's tree has no header
    m_folderTree->setHeaderHidden(true);
    m_folderTree->setIndentation(16);
    m_folderSpinner = new TreeLoadSpinner(m_folderTree);
    // MFC SharedDirsTreeCtrl.cpp:180: SharedDirsTv*, else SharedFilesLv*
    SkinColors::bind(m_folderTree, {QStringLiteral("SharedDirsTv"), QStringLiteral("SharedFilesLv")});

    // Build tree structure matching MFC
    m_allSharedItem = new QTreeWidgetItem(m_folderTree, {tr("All Shared Files")});
    m_allSharedItem->setData(0, Qt::UserRole, static_cast<int>(SharedFilterType::AllShared));
    m_allSharedItem->setIcon(0, skinIcon(QStringLiteral(":/icons/SharedFilesList.ico")));

    m_incomingItem = new QTreeWidgetItem(m_allSharedItem, {tr("Incoming Files")});
    m_incomingItem->setData(0, Qt::UserRole, static_cast<int>(SharedFilterType::Incoming));
    m_incomingItem->setIcon(0, skinIcon(QStringLiteral(":/icons/FolderOpen.ico")));

    m_incompleteItem = new QTreeWidgetItem(m_allSharedItem, {tr("Incomplete Files")});
    m_incompleteItem->setData(0, Qt::UserRole, static_cast<int>(SharedFilterType::Incomplete));
    m_incompleteItem->setIcon(0, skinIcon(QStringLiteral(":/icons/FolderOpen.ico")));

    m_sharedDirsItem = new QTreeWidgetItem(m_allSharedItem, {tr("Shared Directories")});
    m_sharedDirsItem->setData(0, Qt::UserRole, static_cast<int>(SharedFilterType::SharedDirs));
    m_sharedDirsItem->setIcon(0, skinIcon(QStringLiteral(":/icons/FolderOpen.ico")));

    // My ed3k Sets (batch 15): the user's own sets, listed in place of the files
    m_ownSetsItem = new QTreeWidgetItem(m_allSharedItem, {tr("My ed3k Folders")});
    m_ownSetsItem->setData(0, Qt::UserRole, static_cast<int>(SharedFilterType::AllShared));
    m_ownSetsItem->setIcon(0, skinIcon(QStringLiteral(":/icons/SharedFilesList.ico")));

    // Proxy cache (proxy.md §10.1): what the hoster proxy fetched for others; never shared files
    m_proxyCacheItem = new QTreeWidgetItem(m_allSharedItem, {tr("Proxy cache")});
    m_proxyCacheItem->setData(0, Qt::UserRole, static_cast<int>(SharedFilterType::AllShared));
    m_proxyCacheItem->setIcon(0, skinIcon(QStringLiteral(":/icons/Hoster.ico")));
    m_proxyCacheItem->setHidden(!thePrefs.hosterDownloadsOn());

    // Hashing: the files being hashed or queued for it, with progress per file
    m_hashingItem = new QTreeWidgetItem(m_allSharedItem, {tr("Hashing")});
    m_hashingItem->setData(0, Qt::UserRole, static_cast<int>(SharedFilterType::AllShared));
    m_hashingItem->setIcon(0, skinIcon(QStringLiteral(":/icons/StatsTime.ico")));

    m_allDirsItem = new QTreeWidgetItem(m_folderTree, {tr("All Directories")});
    m_allDirsItem->setData(0, Qt::UserRole, static_cast<int>(SharedFilterType::AllShared));
    m_allDirsItem->setData(0, kRoleFsItem, true);
    m_allDirsItem->setIcon(0, skinIcon(QStringLiteral(":/icons/HardDisk.ico")));

    m_allDirsItem->setChildIndicatorPolicy(QTreeWidgetItem::ShowIndicator);

    // Only expand the "All Shared Files" subtree, not "All Directories"
    m_allSharedItem->setExpanded(true);
    m_folderTree->setCurrentItem(m_allSharedItem);

    m_folderTree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_folderTree, &QTreeWidget::customContextMenuRequested,
            this, &SharedFilesPanel::onFolderContextMenu);
    connect(m_folderTree, &QTreeWidget::itemSelectionChanged,
            this, &SharedFilesPanel::onFolderSelectionChanged);

    // Drag a folder from "All Directories" onto "Shared Directories" (or a folder
    // listed there) to share it, without its subfolders — MFC OnTvnBeginDrag /
    // OnLButtonUp, SharedDirsTreeCtrl.cpp:1022-1132.
    m_folderTree->setDragEnabled(true);
    m_folderTree->setAcceptDrops(true);
    m_folderTree->setDragDropMode(QAbstractItemView::DragDrop);
    m_folderTree->setDefaultDropAction(Qt::CopyAction);
    m_folderTree->viewport()->installEventFilter(this);
    connect(m_folderTree, &QTreeWidget::itemExpanded,
            this, &SharedFilesPanel::onFolderItemExpanded);
    // Del unshares the folder (Unshare Directory); MFC's tree has no key of its own
    ListKeyHandlers treeKeys;
    treeKeys.remove = [this] { unshareCurrentFolder(); };
    bindListKeys(m_folderTree, std::move(treeKeys));

    m_horzSplitter->addWidget(m_folderTree);

    // --- File list view ---
    auto* rightWidget = new QWidget;
    auto* rightLayout = new QVBoxLayout(rightWidget);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    rightLayout->setSpacing(0);

    auto* fileView = new ListTreeView;
    m_fileView = fileView;
    m_fileView->setModel(m_proxy);
    m_fileView->setRootIsDecorated(false);
    m_fileView->setAlternatingRowColors(true);
    m_fileView->setSortingEnabled(true);
    // MFC's list is multi-select too (srchybrid/SharedFilesCtrl.cpp:262 asserts no LVS_SINGLESEL).
    m_fileView->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_fileView->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_fileView->setUniformRowHeights(true);
    m_fileView->setContextMenuPolicy(Qt::CustomContextMenu);

    connect(m_fileView, &QTreeView::customContextMenuRequested,
            this, &SharedFilesPanel::onFileContextMenu);

    // Files and folders dragged from the desktop get shared — MFC CShareDropTarget,
    // SharedFilesCtrl.cpp:1673-1760
    m_fileView->viewport()->setAcceptDrops(true);
    // and the selection onto a category tab, while those show
    m_fileView->setDragEnabled(true);
    fileView->setDragPayload([this] {
        return CategoryTabBar::rowsMime(m_categoryTabBar->isVisible() ? selectedHashes() : QStringList());
    });
    connect(m_categoryTabBar, &CategoryTabBar::downloadsDropped, this,
            [this](int category, const QStringList& hashes) { sendSetCategoryBatch(hashes, category); });
    m_fileView->viewport()->installEventFilter(this);

    // MFC CSharedFilesCtrl (srchybrid/SharedFilesCtrl.cpp:1269 OnNmDblClk, :871 IDA_ENTER,
    // :989 MPG_ALTENTER): a plain double click or Enter opens the file, and ALT with
    // either one opens the details sheet. openSharedFile() ignores a part file, which is
    // the original's `!file->IsPartFile()` guard.
    const auto openRow = [this](const QModelIndex& index) {
        openSharedFile(m_model->hashAt(ViewNav::toSource(index).row()));
    };
    const auto detailsForRow = [this](const QModelIndex& index) {
        fetchAndShowSharedFileDetails(m_model->hashAt(ViewNav::toSource(index).row()),
                                      FileDetailDialog::General);
    };
    connect(m_fileView, &QTreeView::doubleClicked, this,
            [openRow, detailsForRow](const QModelIndex& index) {
        if (!index.isValid())
            return;
        if (QGuiApplication::keyboardModifiers().testFlag(Qt::AltModifier))
            detailsForRow(index);
        else
            openRow(index);
    });
    // MFC CSharedFilesCtrl (SharedFilesCtrl.cpp:805 OnCommand, :1381 OnKeyDown): F2
    // renames, Del deletes from disk, Ctrl+C copies eD2K links, F5 reloads, Ctrl+F/F3 find.
    ListKeyHandlers keys;
    keys.activate = openRow;
    keys.details = detailsForRow;
    keys.rename = [this] { renameSelectedFile(); };
    keys.remove = [this] { deleteSelectedFiles(); };
    keys.copy = [this] {
        if (const QStringList hashes = selectedHashes(); !hashes.isEmpty())
            copyEd2kLinks(hashes);
    };
    keys.refresh = [this] { onReloadClicked(); };
    keys.find = true;
    // Space ticks or unticks every selected row while a directory is browsed
    // (MFC SharedFilesCtrl.cpp:1390-1405); Qt alone toggles only the current one.
    keys.toggle = [this] {
        if (!m_model->browseMode())
            return false;
        // The rows first, then the toggles: a toggle may refetch the list.
        QList<QPersistentModelIndex> rows;
        for (const QModelIndex& index : m_fileView->selectionModel()->selectedRows())
            rows.append(ViewNav::toSource(index).siblingAtColumn(SharedFilesModel::ColFileName));
        for (const QPersistentModelIndex& row : std::as_const(rows)) {
            if (!row.isValid())
                continue;
            const bool checked = row.data(Qt::CheckStateRole).toInt() == Qt::Checked;
            m_model->setData(row, checked ? Qt::Unchecked : Qt::Checked, Qt::CheckStateRole);
        }
        return true;
    };
    // Middle click opens the comments of the row under it (SharedFilesWnd.cpp:246-260)
    keys.middleClick = [this](const QModelIndex& index) {
        fetchAndShowSharedFileDetails(m_model->hashAt(ViewNav::toSource(index).row()),
                                      FileDetailDialog::Comments);
    };
    bindListKeys(m_fileView, std::move(keys));
    // Both signals are needed: ctrl+arrow moves the current row without changing the
    // selection, and ctrl-clicking a non-current row changes the selection without moving
    // the current row. The bottom tabs have to follow either one.
    connect(m_fileView->selectionModel(), &QItemSelectionModel::currentChanged,
            this, &SharedFilesPanel::onFileSelectionChanged);
    connect(m_fileView->selectionModel(), &QItemSelectionModel::selectionChanged,
            this, &SharedFilesPanel::onFileSelectionChanged);

    auto* header = m_fileView->header();
    header->setStretchLastSection(true);
    header->setDefaultSectionSize(90);
    // Fresh layout: MFC's order (srchybrid/SharedFilesCtrl.cpp:264-281) — File ID
    // after Priority, Accepted Requests after Requests, Folder before Complete Sources
    if (!theUiState.hasHeaderState(QStringLiteral("sharedfiles"))) {
        const auto place = [header](int column, int after) {
            header->moveSection(header->visualIndex(column), header->visualIndex(after) + 1);
        };
        place(SharedFilesModel::ColFileId, SharedFilesModel::ColPriority);
        place(SharedFilesModel::ColAccepted, SharedFilesModel::ColRequests);
        header->moveSection(header->visualIndex(SharedFilesModel::ColFolder),
                            header->visualIndex(SharedFilesModel::ColCompleteSources));
    }
    // File Name, Size, Type, Priority, Requests, Transferred, Shared Parts, Complete
    // Sources, Shared eD2K|Kad|ed3k, Folder, File ID, Accepted Requests, Artist, Album,
    // Title, Length, Bitrate, Codec, Ratio, Session Ratio, Last Request. Hidden by default as in MFC.
    fileView->bindColumns(QStringLiteral("sharedfiles"),
        // + ed3k Key (batch 15, shown by default: hops.md §1 MUST)
        {260, 65, 60, 60, 100, 120, 170, 60, 100, 260, 220, 100, 100, 100, 100, 50, 65, 50, 50, 80, 120, 80,
         // PowerShare's 5 source counts
         110, 110, 110, 90, 90,
         // Category
         100},
        {SharedFilesModel::ColFolder, SharedFilesModel::ColFileId, SharedFilesModel::ColAccepted,
         SharedFilesModel::ColArtist, SharedFilesModel::ColAlbum, SharedFilesModel::ColTitle,
         SharedFilesModel::ColLength, SharedFilesModel::ColBitrate, SharedFilesModel::ColCodec,
         SharedFilesModel::ColRatio, SharedFilesModel::ColSessionRatio,
         SharedFilesModel::ColLastRequest,
         // the estimate shows with ext controls, as in Uploading; what it comes from by the header menu
         SharedFilesModel::ColLocalComplete, SharedFilesModel::ColServerComplete,
         SharedFilesModel::ColKadSources, SharedFilesModel::ColEd3kSources});
    fileView->setExtColumns({SharedFilesModel::ColRatio, SharedFilesModel::ColSessionRatio,
                             SharedFilesModel::ColLastRequest, SharedFilesModel::ColCompleteEstimate,
                             SharedFilesModel::ColLocalComplete, SharedFilesModel::ColServerComplete,
                             SharedFilesModel::ColKadSources, SharedFilesModel::ColEd3kSources,
                             SharedFilesModel::ColCategory},
                            thePrefs.showExtControls());

    // MFC SharedFilesCtrl.cpp:1093-1134: the numeric columns start descending, and four
    // of them sort by a second value after both directions of the first — all-time
    // figures (the default) or this session's, published on Kad or on eD2K.
    fileView->setDescendingFirst({SharedFilesModel::ColPriority, SharedFilesModel::ColRequests,
                                  SharedFilesModel::ColAccepted, SharedFilesModel::ColTransferred,
                                  SharedFilesModel::ColCompleteSources,
                                  SharedFilesModel::ColSharedNetworks,
                                  SharedFilesModel::ColRatio, SharedFilesModel::ColSessionRatio,
                                  SharedFilesModel::ColLastRequest});
    for (const int column : {SharedFilesModel::ColRequests, SharedFilesModel::ColAccepted,
                             SharedFilesModel::ColTransferred}) {
        fileView->setSortValueColumn(column, [this, column](bool allTime) {
            m_proxy->setAltSort(column, !allTime);
        }, /*secondByDefault*/ true);
    }
    fileView->setSortValueColumn(SharedFilesModel::ColSharedNetworks, [this](bool kad) {
        m_proxy->setAltSort(SharedFilesModel::ColSharedNetworks, kad);
    });

    // The cell text of one column; Shared parts and Shared eD2K|Kad|ed3k have none
    // (MFC SharedFilesWnd.cpp:95-98)
    m_filterEdit->setIgnoredColumns({SharedFilesModel::ColSharedParts,
                                     SharedFilesModel::ColSharedNetworks});
    m_filterEdit->setHeader(header);
    connect(m_filterEdit, &FilterEdit::filterChanged, this, &SharedFilesPanel::applyTextFilter);

    m_fileView->setItemDelegateForColumn(SharedFilesModel::ColSharedParts,
                                          new SharedPartsDelegate(m_fileView));
    // Type icon + rating/container marks at full size, not squeezed into 16 px
    m_fileView->setItemDelegateForColumn(SharedFilesModel::ColFileName,
                                         new FlagDecorationDelegate(m_fileView));

    // rightLayout->addWidget(m_fileView, 1);   (was: the file list alone)
    // the file list, or the rows of My ed3k Sets while that node is selected
    m_listStack = new QStackedWidget;
    m_listStack->addWidget(m_fileView);
    m_ownSetsView = new Ed3kOwnSetsView;
    m_listStack->addWidget(m_ownSetsView);
    m_proxyCacheView = new Ed3kProxyCacheView;
    m_listStack->addWidget(m_proxyCacheView);
    m_hashingView = new SharedHashingView;
    m_listStack->addWidget(m_hashingView);
    connect(m_hashingView, &SharedHashingView::totalChanged, this,
            [this](qint64 total) { updateHashingNode(static_cast<int>(total)); });
    m_ownSetsFilter = new TreeTextFilter(m_ownSetsView->list());
    m_proxyCacheFilter = new TreeTextFilter(m_proxyCacheView->list());
    m_hashingFilter = new TreeTextFilter(m_hashingView->list());
    rightLayout->addWidget(m_listStack, 1);
    m_horzSplitter->addWidget(rightWidget);

    // Set default splitter proportions (tree ~25%, files ~75%)
    m_horzSplitter->setStretchFactor(0, 1);
    m_horzSplitter->setStretchFactor(1, 3);

    theUiState.bindSharedHorzSplitter(m_horzSplitter);

    layout->addWidget(m_horzSplitter, 1);
    return widget;
}

QWidget* SharedFilesPanel::createBottomTabs()
{
    m_bottomTabs = new QTabWidget;

    // Pages scroll below their size hint: a tab widget is as tall as its tallest
    // page, which would stop the splitter well above the tab bar (issue #31)
    auto scrolled = [](QWidget* page) -> QWidget* {
        auto* scroll = new QScrollArea;
        scroll->setWidget(page);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->viewport()->setAutoFillBackground(false);
        return scroll;
    };

    // --- Statistics tab (flat grid with percentage bars, matching MFC) ---
    auto* statsWidget = new QWidget;
    auto* grid = new QGridLayout(statsWidget);
    grid->setContentsMargins(8, 4, 8, 4);
    grid->setHorizontalSpacing(8);
    grid->setVerticalSpacing(2);

    // Column layout: [label 0] [value 1] [bar 2] [right-label 3] [right-value 4]

    // MFC uses yellow gradient bars with blue percentage text
    static const QString barStyle = QStringLiteral(
        "QProgressBar { border: 1px solid #999; background: #FFFFF0;"
        "  text-align: center; color: #1446FF; font-size: %1px; }"
        "QProgressBar::chunk { background: qlineargradient(x1:0,y1:0,x2:1,y2:0,"
        "  stop:0 #FFFFF0, stop:1 #FFFF00); }").arg(scaledPixelSize(10));

    auto makeBar = [&](QProgressBar*& bar) {
        bar = new QProgressBar;
        bar->setRange(0, 100);
        bar->setValue(0);
        bar->setTextVisible(true);
        bar->setFormat(QStringLiteral("%p%"));
        bar->setFixedHeight(scaledPixelSize(16));
        bar->setStyleSheet(barStyle);
    };

    int row = 0;

    // -- Current Session header --
    auto* sessionHeader = new QLabel(tr("Current Session"));
    QFont boldFont = sessionHeader->font();
    boldFont.setBold(true);
    sessionHeader->setFont(boldFont);
    grid->addWidget(sessionHeader, row, 0, 1, 3);

    // Right side labels: Popularity Rank
    grid->addWidget(new QLabel(tr("Popularity Rank:")), row, 3);
    m_statPopularity = new QLabel(QStringLiteral("-"));
    grid->addWidget(m_statPopularity, row, 4);
    ++row;

    // Session — Requests
    grid->addWidget(new QLabel(tr("  Requests:")), row, 0);
    m_statSessionRequests = new QLabel(QStringLiteral("0"));
    grid->addWidget(m_statSessionRequests, row, 1);
    makeBar(m_barSessionRequests);
    grid->addWidget(m_barSessionRequests, row, 2);

    // Right side: On Queue
    grid->addWidget(new QLabel(tr("On Queue:")), row, 3);
    m_statOnQueue = new QLabel(QStringLiteral("0"));
    grid->addWidget(m_statOnQueue, row, 4);
    ++row;

    // Session — Accepted Uploads
    grid->addWidget(new QLabel(tr("  Accepted Uploads:")), row, 0);
    m_statSessionAccepted = new QLabel(QStringLiteral("0"));
    grid->addWidget(m_statSessionAccepted, row, 1);
    makeBar(m_barSessionAccepted);
    grid->addWidget(m_barSessionAccepted, row, 2);

    // Right side: Uploading
    grid->addWidget(new QLabel(tr("Uploading:")), row, 3);
    m_statUploading = new QLabel(QStringLiteral("0"));
    grid->addWidget(m_statUploading, row, 4);
    ++row;

    // Session — Transferred
    grid->addWidget(new QLabel(tr("  Transferred:")), row, 0);
    m_statSessionTransferred = new QLabel(formatByteSize(0));
    grid->addWidget(m_statSessionTransferred, row, 1);
    makeBar(m_barSessionTransferred);
    grid->addWidget(m_barSessionTransferred, row, 2);
    ++row;

    // -- Total header --
    auto* totalHeader = new QLabel(tr("Total"));
    totalHeader->setFont(boldFont);
    grid->addWidget(totalHeader, row, 0, 1, 3);

    // Right side: Total Popularity Rank (matching MFC IDC_FS_POPULARITY2)
    grid->addWidget(new QLabel(tr("Popularity Rank:")), row, 3);
    m_statPopularity2 = new QLabel(QStringLiteral("-"));
    grid->addWidget(m_statPopularity2, row, 4);
    ++row;

    // Total — Requests
    grid->addWidget(new QLabel(tr("  Requests:")), row, 0);
    m_statTotalRequests = new QLabel(QStringLiteral("0"));
    grid->addWidget(m_statTotalRequests, row, 1);
    makeBar(m_barTotalRequests);
    grid->addWidget(m_barTotalRequests, row, 2);
    ++row;

    // Total — Accepted Uploads
    grid->addWidget(new QLabel(tr("  Accepted Uploads:")), row, 0);
    m_statTotalAccepted = new QLabel(QStringLiteral("0"));
    grid->addWidget(m_statTotalAccepted, row, 1);
    makeBar(m_barTotalAccepted);
    grid->addWidget(m_barTotalAccepted, row, 2);
    ++row;

    // Total — Transferred
    grid->addWidget(new QLabel(tr("  Transferred:")), row, 0);
    m_statTotalTransferred = new QLabel(formatByteSize(0));
    grid->addWidget(m_statTotalTransferred, row, 1);
    makeBar(m_barTotalTransferred);
    grid->addWidget(m_barTotalTransferred, row, 2);
    ++row;

    grid->setRowStretch(row, 1);
    grid->setColumnStretch(2, 1); // bars stretch
    grid->setColumnMinimumWidth(1, 60);

    m_bottomTabs->addTab(scrolled(statsWidget), skinIcon(QStringLiteral(":/icons/FileInfo.ico")),
                         tr("Statistics"));

    // --- Content tab (archive preview / media info) ---
    m_contentStack = new QStackedWidget;
    m_mediaInfoPanel = new MediaInfoPanel;
    m_archivePreview = new ArchivePreviewPanel;
    m_archiveLoader = new ArchivePreviewLoader(m_archivePreview, m_ipc);
    m_archiveLoader->setPassive();
    m_archiveLoader->setActivateOnShow();
    m_contentStack->addWidget(m_mediaInfoPanel);   // index 0
    m_contentStack->addWidget(m_archivePreview);   // index 1
    m_bottomTabs->addTab(scrolled(m_contentStack), skinIcon(QStringLiteral(":/icons/FileInfo.ico")),
                         tr("Content"));

    // --- eD2K Links tab (matching MFC CED2kLinkDlg layout) ---
    auto* ed2kWidget = new QWidget;
    auto* ed2kLayout = new QVBoxLayout(ed2kWidget);
    ed2kLayout->setContentsMargins(4, 4, 4, 4);

    // Link text area
    m_ed2kText = new QTextEdit;
    m_ed2kText->setReadOnly(true);
    m_ed2kText->setLineWrapMode(QTextEdit::NoWrap);
    ed2kLayout->addWidget(m_ed2kText, 1);

    // Basic Options group (MFC IDC_LD_BASICGROUP)
    m_ed2kBasicGroup = new QGroupBox(tr("Basic Options"));
    auto* basicLayout = new QHBoxLayout(m_ed2kBasicGroup);
    basicLayout->setContentsMargins(6, 2, 6, 2);
    m_ed2kSourceCheck = new QCheckBox(tr("Add Source"));
    m_ed2kSourceCheck->setEnabled(false); // requires public IP + not firewalled
    m_ed2kSourceCheck->setToolTip(tr("Not available (requires public IP and open firewall)"));
    basicLayout->addWidget(m_ed2kSourceCheck);
    basicLayout->addStretch(1);
    ed2kLayout->addWidget(m_ed2kBasicGroup);

    // Advanced Options group (MFC IDC_LD_ADVANCEDGROUP)
    m_ed2kAdvancedGroup = new QGroupBox(tr("Advanced Options"));
    auto* advLayout = new QHBoxLayout(m_ed2kAdvancedGroup);
    advLayout->setContentsMargins(6, 2, 6, 2);
    m_ed2kHtmlCheck = new QCheckBox(tr("Add HTML"));
    m_ed2kHashsetCheck = new QCheckBox(tr("Add Hashset"));
    m_ed2kHostnameCheck = new QCheckBox(tr("Hostname"));
    // Advanced mode only; read by the core from the file, so complete files only
    m_ed2kMediaInfoCheck = new QCheckBox(tr("Include Media Info"));
    m_ed2kMediaInfoCheck->setToolTip(tr("Add a line with resolution, codecs, length and bitrate "
                                        "under the HTML link of a complete file"));
    m_ed2kMediaInfoCheck->setEnabled(false);
    m_ed2kMediaInfoCheck->setVisible(thePrefs.showExtControls());
    advLayout->addWidget(m_ed2kHtmlCheck);
    advLayout->addWidget(m_ed2kHashsetCheck);
    advLayout->addWidget(m_ed2kHostnameCheck);
    advLayout->addWidget(m_ed2kMediaInfoCheck);
    advLayout->addStretch(1);
    ed2kLayout->addWidget(m_ed2kAdvancedGroup);

    // Copy button row
    auto* buttonRow = new QHBoxLayout;
    buttonRow->addStretch(1);
    m_copyButton = new QPushButton(tr("Copy"));
    connect(m_copyButton, &QPushButton::clicked, this, &SharedFilesPanel::copyEd2kLink);
    buttonRow->addWidget(m_copyButton);
    ed2kLayout->addLayout(buttonRow);

    // Connect checkboxes to link rebuild
    connect(m_ed2kHtmlCheck, &QCheckBox::toggled, this, &SharedFilesPanel::rebuildEd2kLink);
    connect(m_ed2kHashsetCheck, &QCheckBox::toggled, this, &SharedFilesPanel::rebuildEd2kLink);
    connect(m_ed2kHostnameCheck, &QCheckBox::toggled, this, &SharedFilesPanel::rebuildEd2kLink);
    connect(m_ed2kMediaInfoCheck, &QCheckBox::toggled, this, &SharedFilesPanel::rebuildEd2kLink);
    connect(m_ed2kHtmlCheck, &QCheckBox::toggled, m_ed2kMediaInfoCheck, &QWidget::setEnabled);

    // Enabled once the daemon reports it has something to advertise (a hostname or a
    // confirmed public IPv6) — see the GetEd2kLink reply in rebuildEd2kLink().
    m_ed2kHostnameCheck->setEnabled(false);
    m_ed2kHostnameCheck->setToolTip(
        tr("Requires a hostname configured in Preferences, or a public IPv6"));

    m_ed2kTabIndex = m_bottomTabs->addTab(scrolled(ed2kWidget),
                                          skinIcon(QStringLiteral(":/icons/eD2kLink.ico")),
                                          tr("eD2K Links"));

    // Links are only built while this tab is on screen, so build them when it comes up.
    connect(m_bottomTabs, &QTabWidget::currentChanged, this, [this](int index) {
        if (index == m_ed2kTabIndex)
            updateEd2kTab();
    });

    return m_bottomTabs;
}

// ---------------------------------------------------------------------------
// IPC requests
// ---------------------------------------------------------------------------

namespace {

/// The text of @p key, one buffer for all rows that have the same (folder, type, codec).
QString sharedText(const QCborMap& m, QLatin1StringView key)
{
    static StringPool pool;   // GUI thread only
    return pool.share(m.value(key).toString());
}

/// The networks a file came from, in a shared row and a browsed one.
void readOrigin(SharedFileRow& row, const QCborMap& m)
{
    for (const auto& t : m.value(QStringLiteral("torrents")).toArray()) {
        const QCborArray pair = t.toArray();
        row.rare.edit().torrents.append({pair.at(0).toString(), pair.at(1).toString()});
    }
    row.fromTorrent = m.value(QStringLiteral("torrent")).toBool();
    row.fromUsenet = m.value(QStringLiteral("usenet")).toBool();
    row.fromHoster = m.value(QStringLiteral("hoster")).toBool();
}

/// One row as the daemon sends it, in the list reply and in a push.
SharedFileRow sharedRowFromCbor(const QCborMap& m)
{
    SharedFileRow row;
    row.hash              = m.value(QStringLiteral("hash")).toString();
    row.fileName          = m.value(QStringLiteral("fileName")).toString();
    row.fileSize          = m.value(QStringLiteral("fileSize")).toInteger();
    row.fileType          = sharedText(m, QLatin1StringView("fileType"));
    row.hasComment        = m.value(QStringLiteral("hasComment")).toBool();
    row.ownComment        = m.value(QStringLiteral("ownComment")).toBool();
    row.userRating        = static_cast<int>(m.value(QStringLiteral("userRating")).toInteger());
    row.containerSuspect  = m.value(QStringLiteral("containerSuspect")).toBool();
    row.containerMislabelled = m.value(QStringLiteral("containerMislabelled")).toBool();
    if (row.containerSuspect)   // named in the tooltip of such a file only
        row.rare.edit().containerActual = sharedText(m, QLatin1StringView("containerActual"));
    row.upPriority        = static_cast<int>(m.value(QStringLiteral("upPriority")).toInteger());
    row.isAutoUpPriority  = m.value(QStringLiteral("isAutoUpPriority")).toBool();
    row.powerShareOverride = static_cast<int>(m.value(QStringLiteral("powerShareOverride")).toInteger(kPowerShareDefault));
    row.powerShared       = m.value(QStringLiteral("powerShared")).toBool();
    row.sources           = PowerShareSources::fromCbor(m);
    row.requests          = m.value(QStringLiteral("requests")).toInteger();
    row.acceptedUploads   = m.value(QStringLiteral("acceptedUploads")).toInteger();
    row.transferred       = m.value(QStringLiteral("transferred")).toInteger();
    row.allTimeRequests   = m.value(QStringLiteral("allTimeRequests")).toInteger();
    row.allTimeAccepted   = m.value(QStringLiteral("allTimeAccepted")).toInteger();
    row.allTimeTransferred = m.value(QStringLiteral("allTimeTransferred")).toInteger();
    row.lastRequested     = m.value(QStringLiteral("lastRequested")).toInteger();
    readOrigin(row, m);
    row.completeSources   = static_cast<int>(m.value(QStringLiteral("completeSources")).toInteger());
    row.completeSourcesLo = static_cast<int>(m.value(QStringLiteral("completeSourcesLo")).toInteger());
    row.completeSourcesHi = static_cast<int>(m.value(QStringLiteral("completeSourcesHi")).toInteger());
    if (QString v = sharedText(m, QLatin1StringView("artist")); !v.isEmpty())
        row.rare.edit().artist = std::move(v);
    if (QString v = sharedText(m, QLatin1StringView("album")); !v.isEmpty())
        row.rare.edit().album = std::move(v);
    if (QString v = sharedText(m, QLatin1StringView("title")); !v.isEmpty())
        row.rare.edit().title = std::move(v);
    row.length            = m.value(QStringLiteral("length")).toInteger();
    row.bitrate           = m.value(QStringLiteral("bitrate")).toInteger();
    row.codec             = sharedText(m, QLatin1StringView("codec"));
    row.publishedED2K     = m.value(QStringLiteral("publishedED2K")).toBool();
    row.kadPublished      = m.value(QStringLiteral("kadPublished")).toBool();
    row.ed3kPublished     = m.value(QStringLiteral("ed3kPublished")).toBool();
    row.ed3kKey           = sharedText(m, QLatin1StringView("ed3kKey"));   // batch 15
    row.path              = sharedText(m, QLatin1StringView("path"));
    row.setFilePath(m.value(QStringLiteral("filePath")).toString());   // after path and fileName
    row.shareToggleable   = m.value(QStringLiteral("canUnshare")).toBool();
    row.setEd2kLink(m.value(QStringLiteral("ed2kLink")).toString());
    row.isPartFile        = m.value(QStringLiteral("isPartFile")).toBool();
    row.ed3kOnly          = m.value(QStringLiteral("ed3kOnly")).toBool();
    row.ed3kRoot          = m.value(QStringLiteral("ed3kRoot")).toString();
    row.category          = static_cast<int>(m.value(QStringLiteral("category")).toInteger());
    row.uploadingClients  = static_cast<int>(m.value(QStringLiteral("uploadingClients")).toInteger());
    row.queuedClients     = static_cast<int>(m.value(QStringLiteral("queuedClients")).toInteger());
    row.partCount         = static_cast<int>(m.value(QStringLiteral("partCount")).toInteger());
    row.completedSize     = m.value(QStringLiteral("completedSize")).toInteger();

    // Parse per-part availability map
    const QCborArray partMapArr = m.value(QStringLiteral("sharePartMap")).toArray();
    if (!partMapArr.isEmpty()) {
        QByteArray pm;
        pm.reserve(static_cast<qsizetype>(partMapArr.size()));
        for (const auto& v : partMapArr)
            pm.append(static_cast<char>(v.toInteger()));
        row.rare.edit().sharePartMap = std::move(pm);
    }

    // Collection metadata
    row.isCollection           = m.value(QStringLiteral("isCollection")).toBool();
    row.hasCollectionAuthorKey = m.value(QStringLiteral("hasCollectionAuthorKey")).toBool();

    row.hasPartHashes  = m.value(QStringLiteral("hasPartHashes")).toBool();
    row.uploadDataRate = m.value(QStringLiteral("uploadDataRate")).toInteger();
    return row;
}

void appendSharedRows(std::vector<SharedFileRow>& rows, const QCborArray& arr)
{
    for (const auto& val : arr)
        rows.push_back(sharedRowFromCbor(val.toMap()));
}

std::vector<SharedFileRow> sharedRowsFromCbor(const QCborArray& arr)
{
    std::vector<SharedFileRow> rows;
    rows.reserve(static_cast<size_t>(arr.size()));
    appendSharedRows(rows, arr);
    return rows;
}

} // namespace

void SharedFilesPanel::requestSharedFiles()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    // The poller and every "refresh after an action" path lands here, so browse mode
    // has to be honoured from inside rather than at each call site.
    if (!m_browseDir.isEmpty()) {
        requestBrowseDirectory(m_browseDir);
        return;
    }

    // A newer request overtakes one still collecting its pages.
    const int fetchId = ++m_listFetchId;
    const auto rows = std::make_shared<std::vector<SharedFileRow>>();
    rows->reserve(static_cast<std::size_t>(m_model->fileCount()));
    fetchSharedFileRows(m_ipc, this, [rows](const QCborArray& page) { appendSharedRows(*rows, page); },
                        [this, fetchId, rows](bool ok) {
        if (fetchId != m_listFetchId)
            return;
        if (!ok) {
            // a dropped connection clears the list in its own handler; a refused
            // request leaves what is shown
            return;
        }
        // The reply raced a click on a folder to browse.
        if (!m_browseDir.isEmpty())
            return;

        applySharedRemovals();   // not on top of the newer list
        const ViewSelection selection = saveSelection();

        // Updated in place: the view keeps selection and scroll by itself. Only a
        // fallback to a reset (the first fill, or leaving a browsed directory) drops them.
        if (rows->capacity() - rows->size() > rows->size() / 8)
            rows->shrink_to_fit();   // the model keeps this vector
        if (m_model->setFiles(std::move(*rows)))
            restoreSelection(selection);
        m_haveSnapshot = true;
        // a big share less often: the whole list crosses the link each time
        m_poller->setInterval(static_cast<int>(std::clamp<qint64>(
            qint64(kResyncMs) * m_model->fileCount() / kResyncRows, kResyncMs, kMaxResyncMs)));
        afterSharedRowsChanged();
    }, [this, fetchId] { return fetchId == m_listFetchId; });   // overtaken: no more pages (report 99)
}

void SharedFilesPanel::onSharedFilesPushed(const IpcMessage& msg)
{
    // A browsed directory lists files, shared or not: ask for it again instead.
    if (!m_browseDir.isEmpty()) {
        m_poller->nudge();
        return;
    }
    // Before the first full list there is nothing to update; it will have these rows.
    if (!m_haveSnapshot)
        return;
    applySharedRemovals();   // in the order they came
    m_model->upsertFiles(sharedRowsFromCbor(msg.fieldArray(0)));
    afterSharedRowsChanged();
}

void SharedFilesPanel::onSharedFileRemovedPush(const IpcMessage& msg)
{
    if (!m_browseDir.isEmpty()) {
        m_poller->nudge();
        return;
    }
    if (!m_haveSnapshot)
        return;
    // One push per file: cancelling thousands renumbered and summed the list for each
    m_removedShared << msg.fieldString(0);
    if (m_removedShared.size() == 1)
        QTimer::singleShot(kRemovalWindowMs, this, &SharedFilesPanel::applySharedRemovals);
}

void SharedFilesPanel::applySharedRemovals()
{
    const QStringList removed = std::exchange(m_removedShared, {});
    if (removed.isEmpty() || !m_haveSnapshot || !m_browseDir.isEmpty())
        return;
    const ViewSelection selection = saveSelection();
    const auto result = m_model->removeFiles(removed);
    if (result == SharedFilesModel::Removal::None)
        return;
    if (result == SharedFilesModel::Removal::Reset)
        restoreSelection(selection);
    afterSharedRowsChanged();
}

void SharedFilesPanel::afterSharedRowsChanged()
{
    // The totals the percentage bars are measured against, over every listed file.
    m_totalRequests = m_totalAccepted = m_totalTransferred = 0;
    m_totalAllTimeRequests = m_totalAllTimeAccepted = m_totalAllTimeTransferred = 0;
    for (int i = 0; i < m_model->fileCount(); ++i) {
        const SharedFileRow* f = m_model->fileAt(i);
        m_totalRequests           += f->requests;
        m_totalAccepted           += f->acceptedUploads;
        m_totalTransferred        += f->transferred;
        m_totalAllTimeRequests    += f->allTimeRequests;
        m_totalAllTimeAccepted    += f->allTimeAccepted;
        m_totalAllTimeTransferred += f->allTimeTransferred;
    }

    showFilesCount(m_model->fileCount());
    updateStatsTab();
    updateContentTab();
    updateEd2kTab();
}

void SharedFilesPanel::showListPage(QWidget* page)
{
    if (page == m_listStack->currentWidget())
        return;
    m_filterColumns.insert(m_listStack->currentWidget(), m_filterEdit->filterColumn());
    m_listStack->setCurrentWidget(page);

    const QTreeView* view = m_fileView;
    QList<int> noText{SharedFilesModel::ColSharedParts, SharedFilesModel::ColSharedNetworks};
    if (page == m_ownSetsView) {
        view = m_ownSetsView->list();
        noText.clear();
    } else if (page == m_proxyCacheView) {
        view = m_proxyCacheView->list();
        noText.clear();
    } else if (page == m_hashingView) {
        view = m_hashingView->list();
        noText = {SharedHashingView::kNetworksColumn};
    }
    m_filterEdit->setIgnoredColumns(noText);
    m_filterEdit->setHeader(view->header(), m_filterColumns.value(page, 0));
    // the text may be the same as before, this list has not seen it yet
    applyTextFilter(FilterEdit::tokens(m_filterEdit->text()), m_filterEdit->filterColumn());
}

void SharedFilesPanel::applyTextFilter(const QStringList& tokens, int column)
{
    const QWidget* page = m_listStack->currentWidget();
    if (page == m_ownSetsView) {
        m_ownSetsFilter->set(tokens, column);
    } else if (page == m_proxyCacheView) {
        m_proxyCacheFilter->set(tokens, column);
    } else if (page == m_hashingView) {
        m_hashingFilter->set(tokens, column);
    } else {
        m_proxy->setTextFilter(tokens, column);
        m_networkCountTimer->start();
    }
}

void SharedFilesPanel::updateNetworkCounts()
{
    m_networkBar->setCounts(m_proxy->networkCounts());
}

void SharedFilesPanel::showFilesCount(int files)
{
    const int hashing = m_ipc ? m_ipc->sharedHashingCount() : 0;
    const bool paused = m_ipc && m_ipc->sharedHashPausedVolumes() > 0;
    if (hashing > 0 && paused)
        m_headerLabel->setText(tr("Shared Files (%1, Hashing %2, paused)").arg(argStr(files), argStr(hashing)));
    else if (hashing > 0)
        m_headerLabel->setText(tr("Shared Files (%1, Hashing %2)").arg(argStr(files), argStr(hashing)));
    else
        m_headerLabel->setText(tr("Shared Files (%1)").arg(files));
    m_headerLabel->setToolTip(paused ? tr("A network share failed a read: hashing there waits for it "
                                          "to come back")
                                     : QString());
}

void SharedFilesPanel::requestBrowseDirectory(const QString& dirPath)
{
    if (!m_ipc || !m_ipc->isConnected() || dirPath.isEmpty())
        return;

    IpcMessage req(IpcMsgType::BrowseDirectory);
    req.append(dirPath);
    // the core lists the folder: a sleeping disk shows as a wait in the header
    m_diskWait->begin();
    const int seq = m_ipc->sendRequest(std::move(req), [this, dirPath](const IpcMessage& resp) {
        m_diskWait->end();
        // The user may have clicked another folder while this was in flight.
        if (m_browseDir != dirPath)
            return;

        if (resp.type() != IpcMsgType::Result || !resp.fieldBool(0)) {
            m_model->clear();
            showFilesCount(0);
            return;
        }

        const ViewSelection selection = saveSelection();
        const QCborArray arr = resp.fieldArray(1);

        std::vector<SharedFileRow> rows;
        rows.reserve(static_cast<size_t>(arr.size()));
        int sharedCount = 0;

        for (const auto& val : arr) {
            const QCborMap m = val.toMap();
            SharedFileRow row;
            row.fileName        = m.value(QStringLiteral("name")).toString();
            row.fileSize        = m.value(QStringLiteral("size")).toInteger();
            row.hash            = m.value(QStringLiteral("hash")).toString();
            row.shareChecked    = m.value(QStringLiteral("shared")).toBool();
            row.shareToggleable = m.value(QStringLiteral("canToggle")).toBool();
            row.containerSuspect  = m.value(QStringLiteral("containerSuspect")).toBool();
            row.containerMislabelled = m.value(QStringLiteral("containerMislabelled")).toBool();
            if (row.containerSuspect)
                row.rare.edit().containerActual = m.value(QStringLiteral("containerActual")).toString();
            row.path            = dirPath;
            row.setFilePath(m.value(QStringLiteral("path")).toString());   // after path and fileName
            row.category        = static_cast<int>(m.value(QStringLiteral("category")).toInteger());
            readOrigin(row, m);
            if (row.shareChecked)
                ++sharedCount;

            // A browsed row carries only what the directory listing knows. Anything the
            // share tracks — priority, request counts, part map — stays at its default
            // until the file is actually shared and GetSharedFiles fills it in.
            rows.push_back(std::move(row));
        }

        m_haveSnapshot = false;   // the list now holds a directory, not the share
        m_model->resetFiles(std::move(rows));
        m_headerLabel->setText(tr("%1 (%2 of %3 shared)")
                                   .arg(argStr(QDir(dirPath).dirName().isEmpty() ? dirPath
                                                                          : QDir(dirPath).dirName()),
                                        argStr(sharedCount),
                                        argStr(m_model->fileCount())));
        restoreSelection(selection);
        updateStatsTab();
        updateContentTab();
        updateEd2kTab();
    });
    if (seq < 0)
        m_diskWait->end();   // not sent: no answer comes
}

void SharedFilesPanel::sendSetFileShared(const QString& filePath, bool shared)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    IpcMessage req(IpcMsgType::SetFileShared);
    req.append(filePath);
    req.append(shared);
    m_ipc->sendRequest(std::move(req), [this, shared](const IpcMessage& resp) {
        if (!resp.isValid())
            return;   // connection dropped: the refetch below could not run either
        if (resp.type() != IpcMsgType::Result || !resp.fieldBool(0)) {
            StatusBarNotifier::post(shared ? tr("Could not share that file")
                                           : tr("Could not unshare that file"));
        }
        // Refetch either way: on success to pick the new state up, on failure to put
        // the checkbox back where it was.
        requestSharedFiles();
        syncSharedDirState();   // a single shared file bolds its folder
    });
}

void SharedFilesPanel::sendSetPriorityBatch(const QStringList& hashes, int priority, bool isAuto)
{
    if (!m_ipc)
        return;

    m_ipc->sendBatchRequest(hashes, [priority, isAuto](const QString& hash) {
        IpcMessage msg(IpcMsgType::SetSharedFilePriority);
        msg.append(hash);
        msg.append(static_cast<qint64>(priority));
        msg.append(isAuto);
        return msg;
    }, this, [this]() { requestSharedFiles(); });
}

void SharedFilesPanel::sendPowerShareBatch(const QStringList& hashes, int mode)
{
    if (!m_ipc)
        return;

    m_ipc->sendBatchRequest(hashes, [mode](const QString& hash) {
        IpcMessage msg(IpcMsgType::SetPowerShareMode);
        msg.append(hash);
        msg.append(static_cast<qint64>(mode));
        return msg;
    }, this, [this]() { requestSharedFiles(); });
}

void SharedFilesPanel::sendSetCategoryBatch(const QStringList& hashes, int category)
{
    if (!m_ipc)
        return;

    m_ipc->sendBatchRequest(hashes, [category](const QString& hash) {
        IpcMessage msg(IpcMsgType::SetSharedFileCategory);
        msg.append(hash);
        msg.append(static_cast<qint64>(category));
        return msg;
    }, this, [this] {
        if (m_browseDir.isEmpty())
            requestSharedFiles();
        else
            requestBrowseDirectory(m_browseDir);
    });
}

void SharedFilesPanel::sendDeleteFilesBatch(const QStringList& hashes)
{
    if (hashes.isEmpty() || !m_ipc || !m_ipc->isConnected())
        return;

    // Unfinished files are downloads: deleting one cancels it (its .part goes)
    QStringList complete;
    QStringList partial;
    for (const QString& hash : hashes) {
        const SharedFileRow* f = m_model->findByHash(hash);
        (f && f->isPartFile ? partial : complete) << hash;
    }

    const SharedFileRow* first = m_model->findByHash(hashes.value(0));
    QString question = (hashes.size() == 1)
        ? tr("Are you sure you want to permanently delete \"%1\" from disk?")
              .arg(first ? first->fileName : hashes.constFirst())
        : tr("Are you sure you want to permanently delete %n selected file(s) from disk?",
             nullptr, static_cast<int>(hashes.size()));
    if (!partial.isEmpty())
        question += QStringLiteral("\n\n") + tr("%n unfinished download(s) will be cancelled.", nullptr,
                                     static_cast<int>(partial.size()));

    if (QMessageBox::warning(this,
                             hashes.size() == 1 ? tr("Delete File") : tr("Delete Files"),
                             question, QMessageBox::Yes | QMessageBox::No,
                             QMessageBox::No) != QMessageBox::Yes)
        return;

    logInfo(tr("Deleting %n shared file(s) from disk", nullptr, static_cast<int>(hashes.size())));

    // Failures were silent: name them in the log and the status bar
    QPointer<SharedFilesPanel> self(this);
    const auto onEach = [self](const QString& hash, const IpcMessage& reply) {
        if (reply.type() == IpcMsgType::Result && reply.fieldBool(0))
            return;
        const SharedFileRow* f = self ? self->m_model->findByHash(hash) : nullptr;
        const QString why = reply.isValid() ? reply.fieldString(1) : tr("not connected");
        const QString text = tr("Could not delete \"%1\": %2").arg(f ? f->fileName : hash, why);
        logWarning(text);
        StatusBarNotifier::post(text, 8000);
    };
    const auto build = [](IpcMsgType type) {
        return [type](const QString& hash) {
            IpcMessage msg(type);
            msg.append(hash);
            return msg;
        };
    };
    if (!complete.isEmpty())
        m_ipc->sendBatchRequest(complete, build(IpcMsgType::DeleteSharedFile), this,
                                [this]() { requestSharedFiles(); }, onEach);
    if (!partial.isEmpty())
        m_ipc->sendBatchRequest(partial, build(IpcMsgType::CancelDownload), this,
                                [this]() { requestSharedFiles(); }, onEach);
}

void SharedFilesPanel::sendUnshareBatch(const QStringList& hashes)
{
    if (hashes.isEmpty() || !m_ipc || !m_ipc->isConnected())
        return;

    const SharedFileRow* first = m_model->findByHash(hashes.value(0));
    const QString question = (hashes.size() == 1)
        ? tr("Remove \"%1\" from the shared files list?\n\nThe file will remain on disk.")
              .arg(first ? first->fileName : hashes.constFirst())
        : tr("Remove %n selected file(s) from the shared files list?\n\n"
             "The files will remain on disk.", nullptr, static_cast<int>(hashes.size()));

    if (QMessageBox::question(this,
                              hashes.size() == 1 ? tr("Unshare File") : tr("Unshare Files"),
                              question, QMessageBox::Yes | QMessageBox::No,
                              QMessageBox::No) != QMessageBox::Yes)
        return;

    m_ipc->sendBatchRequest(hashes, [](const QString& hash) {
        IpcMessage msg(IpcMsgType::UnshareFile);
        msg.append(hash);
        return msg;
    }, this, [this]() { requestSharedFiles(); });
}

// ---------------------------------------------------------------------------
// Stats / eD2K tab updates
// ---------------------------------------------------------------------------

void SharedFilesPanel::updateStatsTab()
{
    auto clearBars = [this]() {
        m_barSessionRequests->setValue(0);
        m_barSessionAccepted->setValue(0);
        m_barSessionTransferred->setValue(0);
        m_barTotalRequests->setValue(0);
        m_barTotalAccepted->setValue(0);
        m_barTotalTransferred->setValue(0);
    };

    // The anchor row, not the whole selection: a popularity rank or a percentage bar
    // summed over several files would mean nothing.
    const SharedFileRow* f = currentFile();
    if (!f) {
        m_statSessionRequests->setText(QStringLiteral("0"));
        m_statSessionAccepted->setText(QStringLiteral("0"));
        m_statSessionTransferred->setText(formatByteSize(0));
        m_statTotalRequests->setText(QStringLiteral("0"));
        m_statTotalAccepted->setText(QStringLiteral("0"));
        m_statTotalTransferred->setText(formatByteSize(0));
        m_statPopularity->setText(QStringLiteral("-"));
        m_statPopularity2->setText(QStringLiteral("-"));
        m_statOnQueue->setText(QStringLiteral("0"));
        m_statUploading->setText(formatByteRate(0));
        clearBars();
        return;
    }

    m_statSessionRequests->setText(QString::number(f->requests));
    m_statSessionAccepted->setText(QString::number(f->acceptedUploads));
    m_statSessionTransferred->setText(formatByteSize(f->transferred));
    m_statTotalRequests->setText(QString::number(f->allTimeRequests));
    m_statTotalAccepted->setText(QString::number(f->allTimeAccepted));
    m_statTotalTransferred->setText(formatByteSize(f->allTimeTransferred));

    // Popularity rank: file's position among all shared files sorted by request count
    const int sessionRank = computePopularityRank(f->requests, &SharedFileRow::requests);
    const int totalRank = computePopularityRank(f->allTimeRequests, &SharedFileRow::allTimeRequests);
    m_statPopularity->setText(sessionRank > 0 ? QString::number(sessionRank) : QStringLiteral("-"));
    m_statPopularity2->setText(totalRank > 0 ? QString::number(totalRank) : QStringLiteral("-"));

    m_statOnQueue->setText(QString::number(f->queuedClients));
    m_statUploading->setText(formatByteRate(f->uploadDataRate));

    // Compute percentage bars using cached aggregate totals
    auto pct = [](int64_t part, int64_t total) -> int {
        return (total > 0) ? static_cast<int>(100 * part / total) : 0;
    };

    m_barSessionRequests->setValue(pct(f->requests, m_totalRequests));
    m_barSessionAccepted->setValue(pct(f->acceptedUploads, m_totalAccepted));
    m_barSessionTransferred->setValue(pct(f->transferred, m_totalTransferred));
    m_barTotalRequests->setValue(pct(f->allTimeRequests, m_totalAllTimeRequests));
    m_barTotalAccepted->setValue(pct(f->allTimeAccepted, m_totalAllTimeAccepted));
    m_barTotalTransferred->setValue(pct(f->allTimeTransferred, m_totalAllTimeTransferred));
}

void SharedFilesPanel::updateEd2kTab()
{
    const QStringList hashes = selectedHashes();
    if (hashes.isEmpty()) {
        m_ed2kText->clear();
        m_ed2kHashsetCheck->setEnabled(false);
        m_ed2kLastHashes.clear();
        return;
    }

    // A hashset can be offered as soon as any selected file carries one; the daemon
    // simply leaves it out of the links that have none.
    const auto rows = rowsForHashes(hashes);
    const bool anyHashset = std::ranges::any_of(rows, [](const SharedFileRow* f) {
        return f->hasPartHashes;
    });
    m_ed2kHashsetCheck->setEnabled(anyHashset);
    if (!anyHashset)
        m_ed2kHashsetCheck->setChecked(false);

    rebuildEd2kLink();
}

void SharedFilesPanel::rebuildEd2kLink()
{
    const QStringList hashes = selectedHashes();
    if (hashes.isEmpty()) {
        m_ed2kText->clear();
        m_ed2kLastHashes.clear();
        return;
    }

    if (!m_ipc || !m_ipc->isConnected()) {
        // Last known basic links, straight from the model.
        QStringList basic;
        for (const SharedFileRow* f : rowsForHashes(hashes)) {
            if (!f->ed2kLink().isEmpty())
                basic << f->ed2kLink();
        }
        m_ed2kText->setPlainText(basic.join(QLatin1Char('\n')));
        m_ed2kLastHashes.clear();
        return;
    }

    const int flags = (m_ed2kHashsetCheck->isChecked()  ? 1 : 0)
                    | (m_ed2kHostnameCheck->isChecked() ? 2 : 0)
                    | (m_ed2kHtmlCheck->isChecked()     ? 4 : 0)
                    | (mediaInfoWanted()                ? 8 : 0);

    // This runs on every poll. Nothing changed means nothing to ask for — MFC's
    // CED2kLinkDlg::UpdateLink skips the same way.
    if (flags == m_ed2kLastFlags && hashes == m_ed2kLastHashes)
        return;

    // Building links for a selection nobody is looking at would be pure socket traffic.
    if (m_ed2kTabIndex >= 0 && m_bottomTabs->currentIndex() != m_ed2kTabIndex)
        return;

    m_ed2kLastHashes = hashes;
    m_ed2kLastFlags = flags;

    // Bumped here and nowhere else — the clipboard action shares requestEd2kLinks() and
    // must not void a tab refresh that is still in flight.
    const int generation = ++m_ed2kLinkGeneration;

    requestEd2kLinks(hashes, flags & 1, flags & 2, flags & 4, flags & 8,
        [this, generation](const QStringList& links, bool hintAvailable) {
            // Drop a stale reply: the selection or a checkbox may have changed since.
            if (generation != m_ed2kLinkGeneration)
                return;
            if (links.isEmpty())
                return;   // nothing resolved — keep the last good text

            // Plain text even in HTML mode: "Add HTML" is there so the user can copy the
            // <a href=…> source, exactly as MFC's CED2kLinkDlg shows it in a CEdit.
            m_ed2kText->setPlainText(links.join(QLatin1Char('\n')));

            // A source hint is offerable when the daemon has something to advertise —
            // an IPv6-only advertise included, which the old "hostname contains a dot"
            // test could never enable.
            m_ed2kHostnameCheck->setEnabled(hintAvailable);
            m_ed2kHostnameCheck->setToolTip(hintAvailable
                ? tr("Add your hostname or public IPv6 as a source")
                : tr("Requires a hostname configured in Preferences, or a public IPv6"));
            if (!hintAvailable && m_ed2kHostnameCheck->isChecked())
                m_ed2kHostnameCheck->setChecked(false);   // re-triggers this request
        });
}

bool SharedFilesPanel::mediaInfoWanted() const
{
    return thePrefs.showExtControls() && m_ed2kHtmlCheck && m_ed2kHtmlCheck->isChecked()
        && m_ed2kMediaInfoCheck && m_ed2kMediaInfoCheck->isChecked();
}

void SharedFilesPanel::requestEd2kLinks(
    const QStringList& hashes, bool hashset, bool sourceHint, bool html, bool mediaInfo,
    std::function<void(const QStringList& links, bool hintAvailable)> apply)
{
    if (hashes.isEmpty() || !m_ipc || !m_ipc->isConnected())
        return;

    const int count = std::min<int>(static_cast<int>(hashes.size()), Ipc::MaxEd2kLinkBatch);
    if (count < hashes.size()) {
        StatusBarNotifier::post(tr("Showing eD2K links for the first %1 of %2 selected files.")
                                    .arg(count).arg(hashes.size()));
    }

    QCborArray hashArray;
    for (int i = 0; i < count; ++i)
        hashArray.append(hashes.at(i));

    // The daemon builds the links: the grammar lives in ED2KFileLink::toLink(), and only
    // the core knows what may be advertised (our public IPv6 is runtime state).
    IpcMessage req(IpcMsgType::GetEd2kLink);
    req.append(hashArray);
    req.append(hashset);
    req.append(sourceHint);
    req.append(html);
    req.append(mediaInfo);

    m_ipc->sendRequest(std::move(req), [apply = std::move(apply)](const IpcMessage& resp) {
        if (resp.type() != IpcMsgType::Result || !resp.fieldBool(0))
            return;

        const QCborArray result = resp.fieldArray(1);
        QStringList links;
        for (const auto& value : result.at(0).toArray()) {
            // Empty means the daemon no longer knows that hash — skip it rather than
            // printing a blank line.
            if (const QString link = value.toString(); !link.isEmpty())
                links << link;
        }
        apply(links, result.at(1).toBool());
    });
}

// ---------------------------------------------------------------------------
// Content tab — archive preview or media info
// ---------------------------------------------------------------------------

bool SharedFilesPanel::isArchiveFile(const QString& fileType, const QString& fileName)
{
    if (isListableArchive(fileName))
        return true;
    // the core's word for a name that tells nothing; not for a .dmg, .par2, ... we cannot list
    return getED2KFileTypeID(fileName) == ED2KFileType::Any
        && (fileType == QLatin1String("Arc") || fileType == QLatin1String("Iso"));
}

void SharedFilesPanel::updateContentTab()
{
    const SharedFileRow* f = currentFile();

    // Both panels restart a background scan on every setFile(), and this runs on every
    // poll — so do nothing at all while the shown file has not changed.
    // A download has no path of its own in the list; its hash stands in for it.
    const QString path = !f ? QString{}
                       : f->isPartFile ? QStringLiteral("part:") + f->hash.toString() : f->filePath();
    if (path == m_shownContentPath)
        return;
    m_shownContentPath = path;

    if (!f) {
        m_archiveLoader->setSubject({}, {});
        m_archivePreview->clear();
        m_mediaInfoPanel->clear();
        m_contentStack->setCurrentIndex(0);
        return;
    }

    if (isArchiveFile(f->fileType, f->fileName)) {
        m_contentStack->setCurrentIndex(1);
        m_mediaInfoPanel->clear();
        m_archiveLoader->setIpc(m_ipc);
        m_archiveLoader->setSubject(QStringLiteral("ed2k"), f->hash);
        const auto viaCore = [this, size = static_cast<uint64_t>(f->fileSize)] {
            m_archivePreview->setFile({}, size);
            if (m_archivePreview->isVisible())
                m_archiveLoader->activate();
        };
        const auto here = [this, filePath = f->filePath(), size = static_cast<uint64_t>(f->fileSize)] {
            m_archiveLoader->noteScanned();
            m_archivePreview->setFile(filePath, size);
            m_archivePreview->setAutoScan(thePrefs.autoArchivePreviewStart());   // else: its Update button
        };
        // a download's .part and its missing ranges, files not on this disk: the core's to tell
        if (m_ipc && (f->isPartFile || m_archiveLoader->remoteDisk())) {
            viaCore();
            return;
        }
        if (!m_ipc) {
            here();
            return;
        }
        // is it on this disk? Asked on a worker: a sleeping disk must not hold the click
        m_archivePreview->setFile({}, static_cast<uint64_t>(f->fileSize));
        FolderLister::pathStates(nullptr, {f->filePath()}, this,
            [this, path, viaCore, here](bool, const QList<PathState>& states) {
                if (m_shownContentPath != path)
                    return;   // another file was picked meanwhile
                if (!states.isEmpty() && states.constFirst() == PathState::File)
                    here();
                else
                    viaCore();
            });
    } else {
        m_contentStack->setCurrentIndex(0);
        m_mediaInfoPanel->setFile(f->filePath(), f->fileSize);
        m_archiveLoader->setSubject({}, {});
        m_archivePreview->clear();
    }
}

// ---------------------------------------------------------------------------
// Priority menu
// ---------------------------------------------------------------------------

void SharedFilesPanel::onRetryFailedClicked()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    m_retryFailedButton->setEnabled(false);   // until the next hashing push
    m_ipc->sendRequest(IpcMessage(IpcMsgType::RetryFailedHashes), [](const IpcMessage&) {});
}

void SharedFilesPanel::updateRetryFailedButton()
{
    const int failed = m_ipc && m_ipc->isConnected() ? m_ipc->sharedHashFailedCount() : 0;
    m_retryFailedButton->setText(tr("Retry Failed (%1)").arg(failed));
    m_retryFailedButton->setVisible(failed > 0);
    m_retryFailedButton->setEnabled(true);
}

void SharedFilesPanel::onReloadClicked(bool rebuildMetaData)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    IpcMessage msg(IpcMsgType::ReloadSharedFiles);
    if (rebuildMetaData)
        msg.append(true);
    m_ipc->sendRequest(std::move(msg), [this](const IpcMessage&) {
        requestSharedFiles();
        syncSharedDirState();
    });
}

void SharedFilesPanel::showPriorityMenu()
{
    // Called from context menu, already handled inline
}

// ---------------------------------------------------------------------------
// Find dialog
// ---------------------------------------------------------------------------

void SharedFilesPanel::showFindDialog()
{
    showFindInListDialog(this, m_fileView);
}

// ---------------------------------------------------------------------------
// Clipboard / eD2K link
// ---------------------------------------------------------------------------

void SharedFilesPanel::copyEd2kLink()
{
    const QString text = m_ed2kText->toPlainText();
    if (!text.isEmpty())
        eMule::Clipboard::setText(text);
}

void SharedFilesPanel::copyEd2kLinks(const QStringList& hashes)
{
    if (hashes.isEmpty())
        return;

    // Ask for the links rather than copying whatever the eD2K tab happens to hold: that
    // text is stale whenever another bottom tab is showing. The checkboxes still apply —
    // the user set them, visibly.
    requestEd2kLinks(hashes,
                     m_ed2kHashsetCheck->isChecked(),
                     m_ed2kHostnameCheck->isChecked(),
                     m_ed2kHtmlCheck->isChecked(),
                     mediaInfoWanted(),
        [](const QStringList& links, bool) {
            if (!links.isEmpty())
                eMule::Clipboard::setText(links.join(QLatin1Char('\n')));
        });
}

const SharedFileRow* SharedFilesPanel::currentFile() const
{
    const QModelIndex proxyIdx = m_fileView->selectionModel()->currentIndex();
    if (!proxyIdx.isValid())
        return nullptr;
    const QModelIndex srcIdx = m_proxy->mapToSource(proxyIdx);
    return m_model->fileAt(srcIdx.row());
}

int SharedFilesPanel::computePopularityRank(int64_t value,
                                             int64_t (SharedFileRow::*field)) const
{
    if (value <= 0)
        return 0; // no rank when no requests
    int rank = 1;
    const int count = m_model->fileCount();
    for (int i = 0; i < count; ++i) {
        const auto* row = m_model->fileAt(i);
        if (row && row->*field > value)
            ++rank;
    }
    return rank;
}

// ---------------------------------------------------------------------------
// Selection save/restore
// ---------------------------------------------------------------------------

QStringList SharedFilesPanel::selectedHashes() const
{
    auto rows = m_fileView->selectionModel()->selectedRows(0);

    // Selection order is the order rows were clicked; the user thinks in list order, and so
    // do the link lists and the batch confirmations.
    std::ranges::sort(rows, {}, &QModelIndex::row);

    QStringList hashes;
    hashes.reserve(rows.size());
    // was: hashes.contains(hash): Select All on 44000 files froze the GUI (report 100)
    QSet<QString> seen;
    seen.reserve(rows.size());
    for (const QModelIndex& proxyIdx : rows) {
        const QString hash = m_model->hashAt(m_proxy->mapToSource(proxyIdx).row());
        if (!hash.isEmpty() && !seen.contains(hash)) {
            seen.insert(hash);
            hashes.append(hash);
        }
    }
    return hashes;
}

std::vector<const SharedFileRow*> SharedFilesPanel::rowsForHashes(const QStringList& hashes) const
{
    std::vector<const SharedFileRow*> rows;
    rows.reserve(static_cast<size_t>(hashes.size()));
    for (const QString& hash : hashes) {
        if (const SharedFileRow* row = m_model->findByHash(hash))
            rows.push_back(row);
    }
    return rows;
}

ViewSelection SharedFilesPanel::saveSelection() const
{
    return captureViewSelection(m_fileView, [this](int row) { return hashAtViewRow(row); });
}

void SharedFilesPanel::restoreSelection(const ViewSelection& state)
{
    m_restoringSelection = true;
    restoreViewSelection(m_fileView, state, [this](int row) { return hashAtViewRow(row); });
    m_restoringSelection = false;
}

QString SharedFilesPanel::hashAtViewRow(int viewRow) const
{
    return m_model->hashAt(m_proxy->mapToSource(m_proxy->index(viewRow, 0)).row());
}

// ---------------------------------------------------------------------------
// Folder tree context menu
// ---------------------------------------------------------------------------

void SharedFilesPanel::onFolderContextMenu(const QPoint& pos)
{
    auto* item = m_folderTree->itemAt(pos);
    if (!item)
        return;

    // Every node that stands for a set of shared files gets the file menu
    // (MFC m_SharedFilesMenu); only unshared filesystem folders get the share one.
    if (item == m_allSharedItem || item == m_incomingItem || item == m_incompleteItem
        || item == m_sharedDirsItem || item->data(0, kRoleSharedDirItem).toBool()
        || item->data(0, kRoleCategoryNode).toInt() != 0) {
        m_folderTree->setCurrentItem(item);   // the list shows what the menu acts on
        showSharedDirMenu(item, m_folderTree->viewport()->mapToGlobal(pos));
        return;
    }

    // My ed3k Sets (batch 15)
    if (item == m_ownSetsItem) {
        m_folderTree->setCurrentItem(item);
        QMenu menu(this);
        menu.addAction(tr("Create ed3k Folder..."), this, [this] { Ed3kOwnSetDialog::run(m_ipc, this, {}); })
            ->setEnabled(m_ipc && m_ipc->isConnected());
        menu.addAction(tr("Publish New Version..."), this, [this] { m_ownSetsView->choosePublishNewVersion(this); })
            ->setEnabled(m_ipc && m_ipc->isConnected());
        m_ownSetsView->addPanelActions(&menu, this);
        menu.exec(m_folderTree->viewport()->mapToGlobal(pos));
        return;
    }

    if (!item->data(0, kRoleFsItem).toBool())
        return;

#ifdef Q_OS_WIN
    const bool coreWindows = m_coreWindows || (m_ipc && m_ipc->isLocalConnection());
#else
    const bool coreWindows = m_coreWindows;
#endif
    if (item == m_allDirsItem && coreWindows) {
        // a network folder no drive letter reaches: shared, it shows as a root
        QMenu menu(this);
        menu.addAction(tr("Add UNC Share..."), this, [this] {
            const QString path = FolderLister::askUncShare(this);
            if (path.isEmpty() || !m_ipc || !m_ipc->isConnected() || !thePrefs.isShareableDirectory(path))
                return;
            auto dirs = thePrefs.sharedDirs();
            if (!SharedDirState::isSharedDir(dirs, path))
                dirs.append(path);
            sendShareDirsUpdate(dirs, {}, [this] {
                if (m_allDirsItem->childCount() == 0)
                    populateFilesystemChildren(m_allDirsItem);
                m_allDirsItem->setExpanded(true);
            });
        })->setEnabled(m_ipc && m_ipc->isConnected());
        menu.exec(m_folderTree->viewport()->mapToGlobal(pos));
        return;
    }

    const QString path = item->data(0, kRolePath).toString();
    if (path.isEmpty())
        return;

    QMenu menu(this);

    // Open Folder (local only)
    auto* openAct = menu.addAction(skinIcon(QStringLiteral(":/icons/FolderOpen.ico")),
                                    tr("Open Folder"), this, [this, path]() {
        openLocal(this, path);
    });
    openAct->setEnabled(m_ipc && m_ipc->isLocalConnection());

    menu.addSeparator();

    // Enablement as MFC (srchybrid/SharedDirsTreeCtrl.cpp:525-528)
    const auto dirs = thePrefs.sharedDirs();
    const bool isShared = SharedDirState::isSharedDir(dirs, path);
    const bool hasSharedSub = SharedDirState::hasSharedSubdir(dirs, path);
    const bool shareable = thePrefs.isShareableDirectory(path);
    // shared with its subfolders by the core already (#124)
    const bool inTree = inIncomingTree(path);

    // Share Directory
    auto* shareAct = menu.addAction(tr("Share Directory"), this, [this, path]() {
        if (!m_ipc || !m_ipc->isConnected())
            return;
        auto dirs = thePrefs.sharedDirs();
        if (!SharedDirState::isSharedDir(dirs, path))
            dirs.append(path);
        sendShareDirsUpdate(dirs);
    });
    shareAct->setEnabled(!isShared && !inTree && shareable);

    // Share with Subdirectories
    auto* shareSubAct = menu.addAction(tr("Share with Subdirectories"), this, [this, path]() {
        if (!m_ipc || !m_ipc->isConnected())
            return;
        // the core's disk walked where it is (IPC ListFolders for a remote one)
        FolderLister::tree(m_ipc, path, this, [this, path](const QStringList& tree) {
            QStringList refused = thePrefs.tempDirs();
            refused << thePrefs.configDir() << thePrefs.incomingDir();
            // new subfolders too from now on, unless the walk was cut: the core would add the rest
            sendShareDirsUpdate(SharedDirState::withTree(thePrefs.sharedDirs(), tree, refused),
                                tree.size() < kFolderTreeCap ? QStringList{path} : QStringList{});
        });
    });
    // Incoming is shared on its own and refused as a list entry, but its subfolders
    // (torrent / Usenet download folders) can still go on the list (#124) — unless
    // the incoming tree shares them anyway
    const bool isIncoming = SharedDirState::dirKey(path) == SharedDirState::dirKey(thePrefs.incomingDir());
    const bool treeCovers = inTree || isIncoming;
    // without subfolders too: later ones are shared
    shareSubAct->setEnabled((shareable || isIncoming) && !treeCovers);

    menu.addSeparator();

    // Unshare Directory
    auto* unshareAct = showListKey(menu.addAction(tr("Unshare Directory"), this, [this, path]() {
        if (!m_ipc || !m_ipc->isConnected())
            return;
        sendShareDirsUpdate(SharedDirState::withoutDir(thePrefs.sharedDirs(), path, false));
    }), ListKey::Remove);
    unshareAct->setEnabled(isShared);

    // Unshare with Subdirectories — off the list, so a shared folder that is gone
    // from disk goes too
    auto* unshareSubAct = menu.addAction(tr("Unshare with Subdirectories"), this, [this, path]() {
        if (!m_ipc || !m_ipc->isConnected())
            return;
        sendShareDirsUpdate(SharedDirState::withoutDir(thePrefs.sharedDirs(), path, true));
    });
    unshareSubAct->setEnabled(isShared || hasSharedSub);

    // My ed3k Folders: every file below the folder as one
    addShareEd3kFolderAction(&menu, path);
#ifdef EMULE_HAVE_BITTORRENT
    // Torrent Creator (#191): the whole folder
    if (thePrefs.btEnabled()) {
        menu.addAction(skinIcon(QStringLiteral(":/icons/Torrent.ico")), tr("Create Torrent..."), this,
                       [this, path] { TorrentCreatorDialog::run(m_ipc, this, path); })
            ->setEnabled(m_ipc && m_ipc->isConnected());
        addRemoveTorrentAction(&menu, torrentsOf(rowsUnder(path)));
    }
#endif

    menu.exec(m_folderTree->viewport()->mapToGlobal(pos));
}

// ---------------------------------------------------------------------------
// Shared file details (IPC fetch + dialog)
// ---------------------------------------------------------------------------

void SharedFilesPanel::fetchAndShowSharedFileDetails(const QStringList& hashes, int tab)
{
    if (hashes.size() == 1) {
        fetchAndShowSharedFileDetails(hashes.constFirst(), tab);
        return;
    }
    if (!m_ipc || !m_ipc->isConnected() || hashes.isEmpty())
        return;

    struct Pending {
        QList<QCborMap> files;
        qsizetype outstanding = 0;
    };
    auto pending = std::make_shared<Pending>();
    pending->outstanding = hashes.size();
    for (const QString& hash : hashes) {
        IpcMessage msg(IpcMsgType::GetSharedFileDetails);
        msg.append(hash);
        m_ipc->sendRequest(std::move(msg), [this, tab, pending](const IpcMessage& resp) {
            if (resp.isValid() && resp.fieldBool(0))
                pending->files.append(resp.field(1).toMap());
            if (--pending->outstanding > 0 || pending->files.isEmpty())
                return;
            auto* dlg = new FileDetailDialog(pending->files,
                                             static_cast<FileDetailDialog::Tab>(tab), this);
            dlg->setIpc(m_ipc);   // the ed3k Link tab
            connectCommentFilter(dlg, m_ipc);
            connectCommentPosting(dlg, m_ipc);   // one Apply for all (#123)
            dlg->show();
        });
    }
}

void SharedFilesPanel::fetchAndShowSharedFileDetails(const QString& hash, int tab)
{
    if (!m_ipc || !m_ipc->isConnected() || hash.isEmpty())
        return;
    IpcMessage msg(IpcMsgType::GetSharedFileDetails);
    msg.append(hash);
    m_ipc->sendRequest(std::move(msg), [this, tab, hash](const IpcMessage& resp) {
        if (!resp.fieldBool(0))
            return;
        const QCborMap details = resp.field(1).toMap();
        auto* dlg = new FileDetailDialog(details,
                                          static_cast<FileDetailDialog::Tab>(tab), this);
        connectEd2kLinkRequests(dlg, m_ipc);
        connectKadNotesSearch(dlg, m_ipc, IpcMsgType::GetSharedFileDetails);
        connectCommentFilter(dlg, m_ipc);
        connectCommentPosting(dlg, m_ipc);
        dlg->setIpc(m_ipc);
        dlg->setWalker(makeSharedFileWalker(hash));
        connectDetailNavigation(dlg, m_ipc, IpcMsgType::GetSharedFileDetails);
        dlg->show();
    });
}

void SharedFilesPanel::openSharedFile(const QString& hash)
{
    const SharedFileRow* file = m_model->findByHash(hash);
    if (!file)
        return;

    // A collection opens in the collection viewer rather than in whatever the system
    // has registered for .emulecollection — MFC branches the same way inside OpenFile()
    // (srchybrid/SharedFilesCtrl.cpp:1260-1265).
    if (file->isCollection) {
        CollectionViewDialog::showForFile(m_ipc, hash, this);
        return;
    }

    // A part file has no playable data at a path the shell could take, so the original
    // simply ignores it here (:1281). Preview is the feature for those.
    if (file->isPartFile)
        return;

    // Local core: the daemon's host is this host, so the recorded path is ours to open.
    if (m_ipc && m_ipc->isLocalConnection()) {
        whenLocalFile(this, file->filePath(), file->fileName,
                      [this, path = file->filePath()] { openLocal(this, path); });
        return;
    }

    // Remote core: the bytes are on the daemon's machine and only reachable over its web
    // server, the same channel Preview uses.
    const QString url = daemonStreamUrl(m_ipc, hash, m_streamToken);
    if (url.isEmpty()) {
        logWarning(tr("Open File not available — web server is not running or stream token not received."));
        return;
    }

    // Media streams into the configured player; anything else goes to the system
    // default handler, which for an http URL means the browser downloads it.
    const ED2KFileType fileType = getED2KFileTypeID(file->fileName);
    const bool media = fileType == ED2KFileType::Video || fileType == ED2KFileType::Audio;
    whenStreamFound(this, url, file->fileName, [url, name = file->fileName, media] {
        if (media)
            launchPreview(url, name);
        else
            QDesktopServices::openUrl(QUrl(url));
    });
}

QModelIndex SharedFilesPanel::fileIndexFor(const QString& hash) const
{
    if (hash.isEmpty())
        return {};
    for (int row = 0; row < m_model->fileCount(); ++row)
        if (m_model->hashAt(row) == hash)
            return ViewNav::fromSource(m_fileView, m_model->index(row, 0));
    return {};
}

DetailWalker SharedFilesPanel::makeSharedFileWalker(const QString& hash)
{
    // Anchored on the hash, not a row: rows move when the list changes, and a reset
    // tick and UiState::guardSelectionOnReset() clears the current index with it.
    auto anchor = std::make_shared<QString>(hash);

    DetailWalker walker;
    walker.step = [this, anchor](int delta) -> QString {
        const QModelIndex to = ViewNav::step(m_fileView, fileIndexFor(*anchor), delta);
        if (!to.isValid())
            return {};
        *anchor = m_model->hashAt(ViewNav::toSource(to).row());
        return *anchor;
    };
    walker.canStep = [this, anchor](int delta) {
        return ViewNav::peekStep(m_fileView, fileIndexFor(*anchor), delta).isValid();
    };
    return walker;
}

// ---------------------------------------------------------------------------
// Folder share helpers
// ---------------------------------------------------------------------------

void SharedFilesPanel::sendShareDirsUpdate(const QStringList& dirs, const QStringList& recursive,
                                           std::function<void()> then)
{
    // as a change to the list shown: the core may have added new subfolders since
    const SharedDirsEdit edit{.dirs = dirs, .base = thePrefs.sharedDirs(), .recursive = recursive, .unshared = {}};
    const SharedDirState::DirIndex before(*edit.base);
    QStringList added = dirs;
    added.removeIf([&before](const QString& d) { return before.contains(d); });
    ShareCheck::confirm(m_ipc, this, added, [this, edit, then = std::move(then)](bool go) {
        if (go && m_ipc && m_ipc->isConnected())
            applyShareDirsEdit(edit);
        if (then)
            then();
    });
}

void SharedFilesPanel::applyShareDirsEdit(const SharedDirsEdit& edit)
{
    thePrefs.editSharedDirs(edit);
    IpcMessage req(IpcMsgType::SetPreferences);
    req.append(QStringLiteral("sharedDirsEdit"));
    req.append(edit.toCbor());
    ++m_dirStateFetchId;   // a reply still on its way describes the old list
    refreshSharedDirs();
    m_ipc->sendRequest(std::move(req), [this](const IpcMessage&) {
        requestSharedFiles();
        syncSharedDirState();   // what the daemon kept, in case it differs
    });
}

// ---------------------------------------------------------------------------
// Filesystem tree lazy-loading
// ---------------------------------------------------------------------------

void SharedFilesPanel::onFolderItemExpanded(QTreeWidgetItem* item)
{
    if (!item->data(0, kRoleFsItem).toBool())
        return;

    // MFC re-reads on every expand (SharedDirsTreeCtrl OnTvnItemexpanding): folders made
    // on disk since show up. Open subfolders below keep their state, so re-read them too.
    QList<QTreeWidgetItem*> pending{item};
    while (!pending.isEmpty()) {
        QTreeWidgetItem* cur = pending.takeLast();
        populateFilesystemChildren(cur);
        for (int i = 0; i < cur->childCount(); ++i)
            if (cur->child(i)->isExpanded())
                pending.append(cur->child(i));
    }
}

void SharedFilesPanel::populateFilesystemChildren(QTreeWidgetItem* parentItem)
{
    const QString parentPath = parentItem == m_allDirsItem ? QString()
                                                           : parentItem->data(0, Qt::UserRole + 1).toString();
    if (parentItem != m_allDirsItem && parentPath.isEmpty())
        return;
    if (m_ipc && m_fsTreeCore.isEmpty())
        m_fsTreeCore = QStringLiteral("%1:%2").arg(argStr(m_ipc->daemonHost()), argStr(m_ipc->daemonPort()));

    // the core's disk: asked over IPC when it runs on another host. Symlinked folders
    // listed like MFC; the tree loads lazily, so a loop costs nothing.
    const QPersistentModelIndex spun(TreeLoadSpinner::indexOf(m_folderTree, parentItem));
    m_folderSpinner->setLoading(spun, true);
    FolderLister::list(m_ipc, parentPath, this,
                       [this, parentPath, spun](bool ok, const QList<FolderEntry>& rows, const QString&) {
        m_folderSpinner->setLoading(spun, false);
        QTreeWidgetItem* item = findFilesystemItem(parentPath);
        if (!item || !ok)
            return;   // gone; a failed ask keeps what is loaded
        mergeFilesystemChildren(item, rows);
        if (item != m_allDirsItem)
            item->setChildIndicatorPolicy(rows.isEmpty() ? QTreeWidgetItem::DontShowIndicator
                                                         : QTreeWidgetItem::ShowIndicator);
        if (item == m_allDirsItem) {
            m_coreWindows = std::ranges::any_of(rows, [](const FolderEntry& e) { return isDriveRoot(e.path); });
            syncUncRoots();
        }
    });
}

void SharedFilesPanel::syncUncRoots()
{
    if (m_allDirsItem->childCount() == 0)
        return;   // the drives bring them when listed
    const QStringList roots = uncShareRoots(thePrefs.sharedDirs());
    QSet<QString> wanted;
    for (const QString& r : roots)
        wanted.insert(SharedDirState::dirKey(r));
    QSet<QString> present;
    for (int i = m_allDirsItem->childCount(); --i >= 0;) {
        QTreeWidgetItem* child = m_allDirsItem->child(i);
        if (!child->data(0, kRoleUncRoot).toBool())
            continue;
        const QString key = SharedDirState::dirKey(child->data(0, kRolePath).toString());
        if (wanted.contains(key))
            present.insert(key);
        else
            delete m_allDirsItem->takeChild(i);   // nothing shared there any more
    }
    for (const QString& r : roots) {
        if (present.contains(SharedDirState::dirKey(r)))
            continue;
        addFilesystemChild(m_allDirsItem, r, uncLabel(r), true);
        QTreeWidgetItem* added = m_allDirsItem->child(m_allDirsItem->childCount() - 1);
        added->setData(0, kRoleUncRoot, true);
        added->setToolTip(0, uncLabel(r));
    }
}

void SharedFilesPanel::addFilesystemChild(QTreeWidgetItem* parent,
                                          const QString& path,
                                          const QString& displayName,
                                          bool hasSubfolders,
                                          int index)
{
    auto* item = new QTreeWidgetItem({displayName});
    if (index < 0 || index > parent->childCount())
        parent->addChild(item);
    else
        parent->insertChild(index, item);
    item->setData(0, Qt::UserRole, static_cast<int>(SharedFilterType::SpecificDir));
    item->setData(0, Qt::UserRole + 1, path);
    item->setData(0, kRoleFsItem, true);
    applyShareState(item);

    if (hasSubfolders)
        item->setChildIndicatorPolicy(QTreeWidgetItem::ShowIndicator);
}

QTreeWidgetItem* SharedFilesPanel::findFilesystemItem(const QString& path) const
{
    if (path.isEmpty())
        return m_allDirsItem;
    const QString key = SharedDirState::dirKey(path);
    QList<QTreeWidgetItem*> pending{m_allDirsItem};
    while (!pending.isEmpty()) {
        QTreeWidgetItem* item = pending.takeLast();
        for (int i = 0; i < item->childCount(); ++i) {
            QTreeWidgetItem* child = item->child(i);
            if (!child->data(0, kRoleServer).toString().isEmpty()) {
                pending.append(child);
                continue;
            }
            const QString childKey = SharedDirState::dirKey(child->data(0, Qt::UserRole + 1).toString());
            if (childKey == key)
                return child;
            if (SharedDirState::isBelowKey(key, childKey))
                pending.append(child);
        }
    }
    return nullptr;
}

void SharedFilesPanel::resetFilesystemTree()
{
    const QString core = m_ipc ? QStringLiteral("%1:%2").arg(argStr(m_ipc->daemonHost()), argStr(m_ipc->daemonPort()))
                               : QString();
    if (core == m_fsTreeCore)
        return;
    m_fsTreeCore.clear();
    if (m_allDirsItem->childCount() == 0)
        return;
    for (QTreeWidgetItem* c = m_folderTree->currentItem(); c; c = c->parent())
        if (c == m_allDirsItem) {
            m_folderTree->setCurrentItem(m_allSharedItem);
            break;
        }
    m_allDirsItem->setExpanded(false);
    qDeleteAll(m_allDirsItem->takeChildren());
}

// ---------------------------------------------------------------------------
// Share marks in the folder tree
// ---------------------------------------------------------------------------

void SharedFilesPanel::setProxyCacheVisible(bool visible)
{
    if (!m_proxyCacheItem || m_proxyCacheItem->isHidden() == !visible)
        return;
    if (!visible && m_folderTree->currentItem() == m_proxyCacheItem)
        m_folderTree->setCurrentItem(m_allSharedItem);
    m_proxyCacheItem->setHidden(!visible);
}

void SharedFilesPanel::applyDisplayOptions()
{
    if (auto* view = dynamic_cast<ListTreeView*>(m_fileView))
        view->applyExtColumns(thePrefs.showExtControls());
    m_networkBar->setRowOn(thePrefs.showExtControls());   // off: all files
    m_categoryTabBar->setVisible(thePrefs.showExtControls());
    m_categoryTabBar->applyDisplayOptions();
    m_proxy->setCategoryFilter(thePrefs.showExtControls() ? m_categoryTabBar->currentCategory() : 0);
    if (m_ed2kMediaInfoCheck)
        m_ed2kMediaInfoCheck->setVisible(thePrefs.showExtControls());
}

void SharedFilesPanel::refreshSharedDirs()
{
    syncUncRoots();
    // Only what is loaded: an unexpanded folder gets its marks when it is filled.
    QList<QTreeWidgetItem*> pending{m_allDirsItem};
    while (!pending.isEmpty()) {
        QTreeWidgetItem* item = pending.takeLast();
        for (int i = 0; i < item->childCount(); ++i) {
            applyShareState(item->child(i));
            pending.append(item->child(i));
        }
    }
    rebuildSharedDirsNode();
}

void SharedFilesPanel::syncSharedDirState()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    const int fetchId = ++m_dirStateFetchId;
    m_ipc->sendRequest(IpcMessage(IpcMsgType::GetSharedDirState),
                       [this, fetchId](const IpcMessage& resp) {
        // Dropped connection, or overtaken by a newer request or a local change
        if (fetchId != m_dirStateFetchId || !resp.isValid()
            || resp.type() != IpcMsgType::Result || !resp.fieldBool(0))
            return;

        const QCborMap state = resp.fieldMap(1);
        QStringList shared;
        for (const auto& v : state.value(QStringLiteral("sharedDirs")).toArray())
            shared.append(v.toString());
        QStringList single;
        for (const auto& v : state.value(QStringLiteral("singleSharedDirs")).toArray())
            single.append(v.toString());

        QStringList recursive;
        for (const auto& v : state.value(QStringLiteral("sharedDirsRecursive")).toArray())
            recursive.append(v.toString());

        if (shared == thePrefs.sharedDirs() && single == m_singleSharedDirs
            && recursive == thePrefs.sharedDirsRecursive())
            return;
        thePrefs.setSharedDirs(shared);
        thePrefs.setSharedDirsRecursive(recursive);
        m_singleSharedDirs = single;
        refreshSharedDirs();
    });
}

void SharedFilesPanel::applyShareState(QTreeWidgetItem* item)
{
    const auto& listed = m_sharedIndex.of(thePrefs.sharedDirs());
    const auto& single = m_singleIndex.of(m_singleSharedDirs);
    const QString path = item->data(0, kRolePath).toString();
    if (!item->data(0, kRoleServer).toString().isEmpty()) {
        // a NAS is bold when a share of it is or holds something shared
        bool bold = false;
        for (int i = 0; i < item->childCount() && !bold; ++i) {
            const QString share = item->child(i)->data(0, kRolePath).toString();
            bold = listed.contains(share) || listed.hasBelow(share) || single.contains(share) || single.hasBelow(share);
        }
        setItemBold(item, bold);
        return;
    }
    if (path.isEmpty())
        return;

    // MFC: an overlay on the shared folder itself, bold on it and on every folder
    // above something shared (srchybrid/SharedDirsTreeCtrl.cpp:727, :743).
    const bool shared = listed.contains(path) || inIncomingTree(path);
    item->setIcon(0, folderIcon(shared ? QStringLiteral(":/icons/SharedFolderOvl.ico")
                                       : QString()));
    setItemBold(item, shared || listed.hasBelow(path) || single.contains(path) || single.hasBelow(path));
}

void SharedFilesPanel::rebuildSharedDirsNode()
{
    QStringList dirs = thePrefs.sharedDirs();
    dirs.removeAll(QString());
    std::ranges::sort(dirs, [](const QString& a, const QString& b) {
        return a.compare(b, Qt::CaseInsensitive) < 0;
    });

    // Nothing to do on the periodic sync unless the list moved
    QStringList shown;
    QList<QTreeWidgetItem*> pending{m_sharedDirsItem};
    while (!pending.isEmpty()) {
        QTreeWidgetItem* item = pending.takeLast();
        for (int i = 0; i < item->childCount(); ++i) {
            shown.append(item->child(i)->data(0, kRolePath).toString());
            pending.append(item->child(i));
        }
    }
    std::ranges::sort(shown, [](const QString& a, const QString& b) {
        return a.compare(b, Qt::CaseInsensitive) < 0;
    });
    if (shown == dirs) {
        updateSharedDirTips();
        return;
    }

    // The selection survives by path; a folder that left the share falls back to
    // the node itself.
    QTreeWidgetItem* current = m_folderTree->currentItem();
    const bool hadSelection = current && current->data(0, kRoleSharedDirItem).toBool();
    const QString selectedKey =
        hadSelection ? SharedDirState::dirKey(current->data(0, kRolePath).toString())
                     : QString();
    QSet<QString> expandedKeys;
    pending = {m_sharedDirsItem};
    while (!pending.isEmpty()) {
        QTreeWidgetItem* item = pending.takeLast();
        for (int i = 0; i < item->childCount(); ++i) {
            QTreeWidgetItem* child = item->child(i);
            if (child->isExpanded())
                expandedKeys.insert(SharedDirState::dirKey(child->data(0, kRolePath).toString()));
            pending.append(child);
        }
    }
    const bool wasEmpty = m_sharedDirsItem->childCount() == 0;

    // Silent: deleting the current item would otherwise re-filter the list mid-rebuild
    const bool wasBlocked = m_folderTree->blockSignals(true);
    qDeleteAll(m_sharedDirsItem->takeChildren());

    // Nested under the nearest shared folder above, as MFC's FilterTreeAddSubDirectories
    // (:277). Sorted, so a parent is always created before what goes under it.
    const auto parents = SharedDirState::nearestSharedParents(dirs);
    QHash<QString, QTreeWidgetItem*> items;
    QSet<QString> seenKeys;
    QTreeWidgetItem* reselect = nullptr;
    for (const QString& dir : dirs) {
        const QString key = SharedDirState::dirKey(dir);
        if (seenKeys.contains(key))
            continue;   // the same folder listed twice, e.g. with a trailing separator
        seenKeys.insert(key);
        const QString parentDir = parents.value(dir);
        QTreeWidgetItem* parentItem = items.value(parentDir, m_sharedDirsItem);

        auto* item = new QTreeWidgetItem(parentItem, {folderLabel(dir, parentItem == m_sharedDirsItem)});
        item->setData(0, Qt::UserRole, static_cast<int>(SharedFilterType::SpecificDir));
        item->setData(0, kRolePath, dir);
        item->setData(0, kRoleSharedDirItem, true);
        // last known; checkFolderAccess() asks the core's disk again below
        const bool missing = m_noAccessKeys.contains(key);
        item->setIcon(0, folderIcon(missing ? QStringLiteral(":/icons/NoAccessFolderOvl.ico")
                                            : QString()));
        items.insert(dir, item);

        if (hadSelection && key == selectedKey)
            reselect = item;
    }
    for (QTreeWidgetItem* item : std::as_const(items))
        if (expandedKeys.contains(SharedDirState::dirKey(item->data(0, kRolePath).toString())))
            item->setExpanded(true);
    if (wasEmpty && m_sharedDirsItem->childCount() > 0)
        m_sharedDirsItem->setExpanded(true);

    if (hadSelection)
        m_folderTree->setCurrentItem(reselect ? reselect : m_sharedDirsItem);
    m_folderTree->blockSignals(wasBlocked);
    // The list was showing a folder that is no longer shared
    if (hadSelection && !reselect)
        onFolderSelectionChanged();
    updateSharedDirTips();
    checkFolderAccess();
}

QString SharedFilesPanel::folderTip(const QString& path) const
{
    QString tip = QDir::toNativeSeparators(SharedDirState::cleanDir(path));
    const QString key = SharedDirState::dirKey(path);
    if (m_offlineKeys.contains(key))
        tip += u'\n' + tr("The drive is not available");
    else if (m_noAccessKeys.contains(key))
        tip += u'\n' + tr("The folder is not available");
    return tip;
}

void SharedFilesPanel::updateSharedDirTips()
{
    const SharedDirState::DirIndex recursive(thePrefs.sharedDirsRecursive());
    QList<QTreeWidgetItem*> pending{m_sharedDirsItem};
    while (!pending.isEmpty()) {
        QTreeWidgetItem* item = pending.takeLast();
        for (int i = 0; i < item->childCount(); ++i) {
            QTreeWidgetItem* child = item->child(i);
            const QString path = child->data(0, kRolePath).toString();
            QString tip = folderTip(path);
            if (recursive.contains(path))
                tip += u'\n' + tr("New subfolders are shared automatically");
            child->setToolTip(0, tip);
            pending.append(child);
        }
    }
}

void SharedFilesPanel::checkFolderAccess()
{
    QStringList paths;
    QList<QTreeWidgetItem*> pending{m_sharedDirsItem, m_incomingItem};
    while (!pending.isEmpty()) {
        QTreeWidgetItem* item = pending.takeLast();
        if (!item)
            continue;
        for (int i = 0; i < item->childCount(); ++i) {
            QTreeWidgetItem* child = item->child(i);
            if (const QString path = child->data(0, kRolePath).toString(); !path.isEmpty())
                paths.append(path);
            pending.append(child);
        }
    }
    if (const QString incoming = thePrefs.incomingDir(); !incoming.isEmpty())
        paths.append(incoming);   // the Incoming node itself
    paths.removeDuplicates();
    if (paths.isEmpty()) {
        if (m_accessRecheckTimer)
            m_accessRecheckTimer->stop();
        return;
    }
    // a stat of a sleeping disk blocks for seconds: never here, and only the newest counts
    const quint64 check = ++m_accessCheck;
    FolderLister::pathStates(m_ipc, paths, this, [this, check, paths](bool ok, const QList<PathState>& states) {
        if (!ok || check != m_accessCheck)
            return;
        m_noAccessKeys.clear();
        m_offlineKeys.clear();
        for (qsizetype i = 0; i < paths.size(); ++i) {
            if (states.at(i) == PathState::Folder)
                continue;
            m_noAccessKeys.insert(SharedDirState::dirKey(paths.at(i)));
            if (states.at(i) == PathState::Offline)
                m_offlineKeys.insert(SharedDirState::dirKey(paths.at(i)));
        }
        applyFolderAccess();
        if (!m_accessRecheckTimer)
            return;
        if (m_noAccessKeys.isEmpty())
            m_accessRecheckTimer->stop();
        else if (!m_accessRecheckTimer->isActive())
            m_accessRecheckTimer->start();
    });
}

void SharedFilesPanel::applyFolderAccess()
{
    const QVariant grey = m_folderTree->palette().brush(QPalette::Disabled, QPalette::Text);
    const auto markAs = [&grey](QTreeWidgetItem* item, bool missing) {
        // MFC's warning overlay on a folder that is gone
        item->setIcon(0, folderIcon(missing ? QStringLiteral(":/icons/NoAccessFolderOvl.ico") : QString()));
        item->setData(0, Qt::ForegroundRole, missing ? grey : QVariant());
    };
    const auto mark = [this, &markAs](QTreeWidgetItem* item) {
        markAs(item, m_noAccessKeys.contains(SharedDirState::dirKey(item->data(0, kRolePath).toString())));
    };
    QList<QTreeWidgetItem*> pending{m_sharedDirsItem};
    while (!pending.isEmpty()) {
        QTreeWidgetItem* item = pending.takeLast();
        for (int i = 0; item && i < item->childCount(); ++i) {
            mark(item->child(i));
            pending.append(item->child(i));
        }
    }
    updateSharedDirTips();
    if (!m_incomingItem)
        return;
    for (int i = 0; i < m_incomingItem->childCount(); ++i) {
        mark(m_incomingItem->child(i));
        m_incomingItem->child(i)->setToolTip(0, folderTip(m_incomingItem->child(i)->data(0, kRolePath).toString()));
    }
    const bool gone = m_noAccessKeys.contains(SharedDirState::dirKey(thePrefs.incomingDir()));
    markAs(m_incomingItem, gone);
    m_incomingItem->setToolTip(0, gone ? folderTip(thePrefs.incomingDir()) : QString());
}

QStringList SharedFilesPanel::listedHashes() const
{
    QStringList hashes;
    const QAbstractItemModel* shown = m_fileView->model();
    for (int row = 0; row < shown->rowCount(); ++row) {
        const QString hash = m_model->hashAt(ViewNav::toSource(shown->index(row, 0)).row());
        if (!hash.isEmpty())
            hashes << hash;
    }
    return hashes;
}

void SharedFilesPanel::showSharedDirMenu(QTreeWidgetItem* item, const QPoint& globalPos)
{
    // MFC m_SharedFilesMenu (SharedDirsTreeCtrl.cpp:401-435, enabled at :456-521). Its
    // file commands act on every file the list shows for the node, not on a selection.
    const bool isDirNode = item->data(0, kRoleSharedDirItem).toBool();
    const bool isRoot = (item == m_sharedDirsItem);
    // A category's part files are a set narrow enough for Delete and Comment
    // (MFC bWideRangeSelection: m_nCatFilter == -1 && m_eItemType != SDI_NO).
    const int categoryNode = item->data(0, kRoleCategoryNode).toInt();
    const bool wideNode = !isDirNode && categoryNode != 2;
    QString path;
    if (isDirNode || categoryNode == 1)
        path = item->data(0, kRolePath).toString();
    else if (categoryNode == 2)
        path = thePrefs.tempDirs().value(0);
    else if (item == m_incomingItem)
        path = thePrefs.incomingDir();
    else if (item == m_incompleteItem)
        path = thePrefs.tempDirs().value(0);
    const bool connected = m_ipc && m_ipc->isConnected();

    const QStringList hashes = listedHashes();
    QList<const SharedFileRow*> files;
    for (const QString& hash : hashes) {
        if (const SharedFileRow* f = m_model->findByHash(hash))
            files << f;
    }
    const bool allComplete = std::ranges::none_of(files, &SharedFileRow::isPartFile);
    const auto state = SharedDirState::fileSetMenuState(static_cast<int>(files.size()), allComplete,
                                                        wideNode, !path.isEmpty());

    QMenu menu(this);

    auto* openAct = menu.addAction(skinIcon(QStringLiteral(":/icons/FolderOpen.ico")),
                                   tr("Open Folder"), this, [this, path]() {
        openLocal(this, path);
    });
    openAct->setEnabled(state.openFolder && m_ipc && m_ipc->isLocalConnection());
    menu.addAction(menuIcon("Delete.ico"), tr("Delete From Disk"), this, [this, hashes] {
        sendDeleteFilesBatch(hashes);
    })->setEnabled(connected && state.remove);

    menu.addSeparator();
    {
        auto* prioMenu = menu.addMenu(menuIcon("FilePriority.ico"), tr("Priority (Upload)"));
        prioMenu->setEnabled(connected && state.priority);
        // A mixed set gets no check mark (MFC clears uPrioMenuItem)
        const auto addPrio = [&](const QString& text, int prio, bool isAuto) {
            auto* act = prioMenu->addAction(text, this, [this, hashes, prio, isAuto] {
                sendSetPriorityBatch(hashes, prio, isAuto);
            });
            const bool allMatch = !files.isEmpty()
                && std::ranges::all_of(files, [prio, isAuto](const SharedFileRow* f) {
                       return isAuto ? f->isAutoUpPriority
                                     : !f->isAutoUpPriority && f->upPriority == prio;
                   });
            if (allMatch) {
                act->setCheckable(true);
                act->setChecked(true);
            }
        };
        addPrio(tr("Very Low"), PrVeryLow, false);
        addPrio(tr("Low"), PrLow, false);
        addPrio(tr("Normal"), PrNormal, false);
        addPrio(tr("High"), PrHigh, false);
        addPrio(tr("Release"), PrVeryHigh, false);
        addPrio(tr("Auto"), PrNormal, true);
    }

    menu.addSeparator();
    menu.addAction(menuIcon("FileInfo.ico"), tr("&Details..."), this, [this, hashes] {
        fetchAndShowSharedFileDetails(hashes, FileDetailDialog::General);
    })->setEnabled(connected && state.details);
    menu.addAction(menuIcon("FileComments.ico"), tr("Comm&ents..."), this, [this, hashes] {
        fetchAndShowSharedFileDetails(hashes, FileDetailDialog::Comments);
    })->setEnabled(connected && state.comment);
    menu.addAction(menuIcon("eD2kLink.ico"), tr("Copy eD2K &Links"), this, [this, hashes] {
        copyEd2kLinks(hashes);
    })->setEnabled(connected && state.link);
    menu.addAction(menuIcon("eD2kLink.ico"), tr("eD2K Links..."), this, [this, hashes] {
        fetchAndShowSharedFileDetails(hashes, FileDetailDialog::Ed2kLink);
    })->setEnabled(connected && state.link);
    {
        QList<Ed3kLinkMenu::File> links;
        if (state.link)
            for (const SharedFileRow* f : files)
                links.append({f->fileId(), f->fileName, f->fileSize});
        Ed3kLinkMenu::addActions(&menu, this, m_ipc, links, [this, hashes] {
            fetchAndShowSharedFileDetails(hashes, FileDetailDialog::Ed3kLink);
        });
    }

    menu.addSeparator();

    auto* unshareAct = showListKey(menu.addAction(tr("Unshare Directory"), this, [this, path]() {
        if (!m_ipc || !m_ipc->isConnected())
            return;
        sendShareDirsUpdate(SharedDirState::withoutDir(thePrefs.sharedDirs(), path, false));
    }), ListKey::Remove);
    unshareAct->setEnabled(connected && isDirNode);

    // On the node itself this unshares everything (MFC RemoveAllSharedDirectories,
    // srchybrid/SharedDirsTreeCtrl.cpp:934)
    auto* unshareSubAct = menu.addAction(tr("Unshare with Subdirectories"), this,
                                         [this, path, isRoot]() {
        if (!m_ipc || !m_ipc->isConnected())
            return;
        sendShareDirsUpdate(isRoot ? QStringList()
                                   : SharedDirState::withoutDir(thePrefs.sharedDirs(), path, true));
    });
    unshareSubAct->setEnabled(connected && (isRoot ? item->childCount() > 0 : isDirNode));

    // My ed3k Folders: a real folder as one (shared dir, Incoming, a category's incoming
    // folder); not the incomplete nodes, whose files are part files
    if (isDirNode || item == m_incomingItem || categoryNode == 1)
        addShareEd3kFolderAction(&menu, path);
#ifdef EMULE_HAVE_BITTORRENT
    // #191/#212: a shared folder as one torrent; the torrents of the listed files, files kept
    if (thePrefs.btEnabled()) {
        menu.addSeparator();
        if (isDirNode && !path.isEmpty())
            menu.addAction(skinIcon(QStringLiteral(":/icons/Torrent.ico")), tr("Create Torrent..."), this,
                           [this, path] { TorrentCreatorDialog::run(m_ipc, this, path); })
                ->setEnabled(connected);
        addRemoveTorrentAction(&menu, torrentsOf({files.cbegin(), files.cend()}));
    }
#endif

    menu.exec(globalPos);
}

// ---------------------------------------------------------------------------
// File list commands — context menu and list keys
// ---------------------------------------------------------------------------

void SharedFilesPanel::renameSelectedFile()
{
    const QStringList hashes = selectedHashes();
    const SharedFileRow* f = hashes.size() == 1 ? m_model->findByHash(hashes.first()) : nullptr;
    if (!f || !m_ipc || !m_ipc->isConnected())
        return;
    if (f->isPartFile) {
        QApplication::beep();   // MFC MessageBeep: a part file is renamed on the download list
        return;
    }
    const QString hash = f->hash.toString();
    const QString oldName = f->fileName;
    const auto newName = RenameFileDialog::ask(this, oldName);
    if (!newName)
        return;
    IpcMessage msg(IpcMsgType::RenameSharedFile);
    msg.append(hash);
    msg.append(*newName);
    m_ipc->sendRequest(std::move(msg), [this](const IpcMessage&) {
        requestSharedFiles();
    });
}

void SharedFilesPanel::deleteSelectedFiles()
{
    // MFC skips part files here (SharedFilesCtrl.cpp:936), silently — the key looked
    // broken. Here they are cancelled, after the question in sendDeleteFilesBatch().
    sendDeleteFilesBatch(selectedHashes());
}

void SharedFilesPanel::moveEd3kKey(const QStringList& hashes, bool toAnon)
{
    if (!m_ipc || hashes.isEmpty())
        return;
    // hops.md §1 MUST: ask before a file moves from one key to the other
    const QString text = toAnon
        ? tr("Share %n file(s) under the anonymous ed3k key from now on?\n\nThey are unpublished under the node "
             "key first; what the network stored of them there runs out. Other nodes may still remember that "
             "this node had them.", nullptr, int(hashes.size()))
        : tr("Share %n file(s) under the node ed3k key from now on?\n\nThey are then published with this "
             "node's address: anyone can see that this node shares them.", nullptr, int(hashes.size()));
    if (QMessageBox::question(this, tr("ed3k Key"), text, QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    // one refresh for the lot: a reply each was a full list fetch each (report 99)
    sendEd3kKeyMoves(m_ipc, this, hashes, toAnon, [this](int moved, int failed, const QString& why) {
        if (moved > 0)
            requestSharedFiles();
        if (failed == 0)
            return;
        AsyncMessageBox::warning(this, tr("ed3k Key"),
                                 failed == 1 ? tr("The file was not moved: %1").arg(why)
                                             : tr("%n file(s) were not moved: %1", nullptr, failed).arg(why));
    });
}

// ---------------------------------------------------------------------------
// Desktop drops on the file list — MFC CShareDropTarget (SharedFilesCtrl.cpp:1673-1760)
// ---------------------------------------------------------------------------

bool SharedFilesPanel::acceptsExternalShareDrop(const QDropEvent* event) const
{
    // a drag of our own carries a source; the dropped paths must be the core's disk
    if (event->source() || !event->mimeData()->hasUrls() || !m_ipc
        || !m_ipc->isConnected() || !m_ipc->isLocalConnection())
        return false;
    const QList<QUrl> urls = event->mimeData()->urls();
    return std::ranges::any_of(urls, [](const QUrl& u) { return u.isLocalFile(); });
}

bool SharedFilesPanel::handleExternalShareDrop(QEvent* event)
{
    switch (event->type()) {
    case QEvent::DragEnter:
    case QEvent::DragMove: {
        auto* drag = static_cast<QDragMoveEvent*>(event);
        if (!acceptsExternalShareDrop(drag))
            return false;   // not ours: the main window may still take a .torrent / .nzb
        drag->setDropAction(Qt::CopyAction);
        drag->accept();
        return true;
    }
    case QEvent::Drop: {
        auto* drop = static_cast<QDropEvent*>(event);
        if (!acceptsExternalShareDrop(drop))
            return false;
        drop->setDropAction(Qt::CopyAction);
        drop->accept();
        // not inside the drop: the drag source waits for it
        QTimer::singleShot(0, this, [this, urls = drop->mimeData()->urls()] { shareDroppedPaths(urls); });
        return true;
    }
    default:
        return false;
    }
}

void SharedFilesPanel::shareDroppedPaths(const QList<QUrl>& urls)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    const QStringList sharedDirs = thePrefs.sharedDirs();
    QStringList files;
    QStringList dirs;
    int skipped = 0;
    bool singleDirectory = true;   // all files in one folder, which is this one
    QString singleDir;

    // Quick pre-check as MFC; the core checks again when sharing
    for (const QUrl& url : urls) {
        if (!url.isLocalFile())
            continue;
        const QFileInfo fi(url.toLocalFile());
        const QString path = QDir::cleanPath(fi.absoluteFilePath());
        if (!fi.exists()) {
            logWarning(tr("Drag&Drop'ed shared file not found (%1)").arg(QDir::toNativeSeparators(path)));
            ++skipped;
            continue;
        }
        if (fi.isDir()) {
            if (!thePrefs.isShareableDirectory(path) || SharedDirState::isSharedDir(sharedDirs, path)
                || SharedDirState::isSharedDir(dirs, path)) {
                logInfo(tr("Drag&Drop'ed shared folder ignored (%1)").arg(QDir::toNativeSeparators(path)));
                ++skipped;
                continue;
            }
            dirs << path;
            continue;
        }
        const auto size = static_cast<quint64>(fi.size());
        if (!fi.isFile() || size == 0 || size > MAX_EMULE_FILE_SIZE) {
            logInfo(tr("Drag&Drop'ed shared file ignored (%1)").arg(QDir::toNativeSeparators(path)));
            ++skipped;
            continue;
        }
        files << path;
        const QString dir = fi.absolutePath();
        if (singleDir.isEmpty())
            singleDir = dir;
        else if (SharedDirState::dirKey(singleDir) != SharedDirState::dirKey(dir))
            singleDirectory = false;
    }

    if (skipped > 0)
        StatusBarNotifier::post(tr("%n dropped item(s) cannot be shared", nullptr, skipped));
    if (files.isEmpty() && dirs.isEmpty())
        return;

    const auto shareFiles = [this, files] {
        if (files.isEmpty() || !m_ipc || !m_ipc->isConnected())
            return;
        auto failed = std::make_shared<int>(0);
        m_ipc->sendBatchRequest(files, [](const QString& path) {
            IpcMessage req(IpcMsgType::SetFileShared);
            req.append(path);
            req.append(true);
            return req;
        }, this, [this, failed] {
            if (*failed > 0)
                StatusBarNotifier::post(tr("Could not share %n dropped file(s)", nullptr, *failed));
            requestSharedFiles();
            syncSharedDirState();   // a single shared file bolds its folder
        }, [failed](const QString& path, const IpcMessage& reply) {
            if (reply.type() != IpcMsgType::Result || !reply.fieldBool(0)) {
                ++*failed;
                logWarning(tr("Could not share dropped file (%1)").arg(QDir::toNativeSeparators(path)));
            }
        });
    };
    // Folders first: they make single entries for files inside them unneeded (IPC keeps order)
    if (dirs.isEmpty())
        shareFiles();
    else
        sendShareDirsUpdate(sharedDirs + dirs, {}, shareFiles);

    // Show where the drop went, as MFC
    QTreeWidgetItem* show = m_allSharedItem;
    if (!files.isEmpty() && dirs.isEmpty() && singleDirectory) {
        // the folder in "All Directories" when loaded; MFC expands to it
        if (QTreeWidgetItem* fsItem = findFilesystemItem(singleDir); fsItem && fsItem != m_allDirsItem)
            show = fsItem;
    } else if (files.isEmpty()) {
        show = m_sharedDirsItem;
        if (dirs.size() == 1) {
            const QString key = SharedDirState::dirKey(dirs.constFirst());
            QList<QTreeWidgetItem*> pending{m_sharedDirsItem};
            while (!pending.isEmpty()) {
                QTreeWidgetItem* item = pending.takeLast();
                for (int i = 0; i < item->childCount(); ++i) {
                    QTreeWidgetItem* child = item->child(i);
                    if (SharedDirState::dirKey(child->data(0, kRolePath).toString()) == key)
                        show = child;
                    pending.append(child);
                }
            }
        }
    }
    for (QTreeWidgetItem* p = show->parent(); p; p = p->parent())
        p->setExpanded(true);
    m_folderTree->setCurrentItem(show);
    m_folderTree->scrollToItem(show);
}


void SharedFilesPanel::dumpEd3kMenus()
{
    // dev aid (EMULE_DUMP_ED3K_MENUS): the menu of each shared file with an ed3k root
    for (int i = 0; i < m_proxy->rowCount(); ++i) {
        const QModelIndex idx = m_proxy->index(i, 0);
        const SharedFileRow* f = m_model->fileAt(m_proxy->mapToSource(idx).row());
        if (!f || f->ed3kRoot.isEmpty())
            continue;
        m_fileView->selectionModel()->select(idx, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        onFileContextMenu(QPoint(-1, -1));
        m_contextMenu->hide();
        logInfo(QStringLiteral("ed3k menu Shared %1%2: %3")
                    .arg(f->fileName, f->ed3kOnly ? QStringLiteral(" (ed3k only)") : QString(), MenuDump::text(m_contextMenu)));
    }
}

void SharedFilesPanel::removeTorrentsKeepFiles(const QList<QPair<QString, QString>>& torrents)
{
#ifdef EMULE_HAVE_BITTORRENT
    if (torrents.isEmpty() || !IpcFeedback::requireConnection(m_ipc, tr("Remove Torrent")))
        return;
    QStringList names;
    for (const auto& t : torrents)
        names.append(t.second);
    const QString text = torrents.size() == 1
                             ? tr("Remove the torrent \"%1\"? Its files stay on disk and shared.").arg(names.constFirst())
                             : tr("Remove these %n torrent(s)? Their files stay on disk and shared.\n\n%1", nullptr,
                                  int(torrents.size()))
                                   .arg(names.join(u'\n'));
    if (QMessageBox::question(this, tr("Remove Torrent"), text, QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    for (const auto& t : torrents) {
        IpcMessage msg(IpcMsgType::RemoveTorrent);
        msg.append(t.first);
        msg.append(false);   // keep the files
        m_ipc->sendRequest(std::move(msg));
    }
#else
    Q_UNUSED(torrents)
#endif
}

/// "Remove Torrent(s) (Keep Files)..." for @p torrents, greyed when none (#212).
void SharedFilesPanel::addShareEd3kFolderAction(QMenu* menu, const QString& path)
{
    if (path.isEmpty() || !thePrefs.ed3kEnabled())
        return;
    menu->addSeparator();
    menu->addAction(menuIcon("FolderOpen.ico"), tr("Share as ed3k Folder..."), this,
                    [this, path] { Ed3kOwnSetDialog::run(m_ipc, this, {}, path); })
        ->setEnabled(m_ipc && m_ipc->isConnected());
}

void SharedFilesPanel::addRemoveTorrentAction(QMenu* menu, const QList<QPair<QString, QString>>& torrents)
{
    auto* act = menu->addAction(
        torrents.size() == 1 ? tr("Remove Torrent \"%1\" (Keep Files)...").arg(torrents.constFirst().second)
                             : tr("Remove Torrents (Keep Files)..."),
        this, [this, torrents]() { removeTorrentsKeepFiles(torrents); });
    act->setEnabled(!torrents.isEmpty() && m_ipc && m_ipc->isConnected());
    act->setToolTip(tr("Removes the torrent from the Torrents list and stops seeding it. "
                       "The files stay on disk and in Shared Files."));
}

/// The torrents (id, name) that cover any of @p rows, each once.
QList<QPair<QString, QString>> SharedFilesPanel::torrentsOf(const std::vector<const SharedFileRow*>& rows)
{
    QList<QPair<QString, QString>> out;
    for (const SharedFileRow* f : rows)
        for (const auto& t : f->rare->torrents)
            if (!out.contains(t))
                out.append(t);
    return out;
}

/// Every shared file in @p dir or below it.
std::vector<const SharedFileRow*> SharedFilesPanel::rowsUnder(const QString& dir) const
{
    std::vector<const SharedFileRow*> out;
    if (dir.isEmpty())
        return out;
    const QString key = SharedDirState::dirKey(QDir::fromNativeSeparators(dir));
    for (int r = 0; r < m_model->fileCount(); ++r)
        if (const SharedFileRow* f = m_model->fileAt(r);
            f && SharedDirState::isBelowKey(SharedDirState::dirKey(QDir::fromNativeSeparators(f->filePath())), key))
            out.push_back(f);
    return out;
}

void SharedFilesPanel::mergeFilesystemChildren(QTreeWidgetItem* parent, const QList<FolderEntry>& allRows)
{
    // the drives: NAS shares go under a node of their server like Finder's Locations
    QList<FolderEntry> rows;
    QList<std::pair<QString, QList<FolderEntry>>> servers;
    for (const FolderEntry& e : allRows) {
        if (e.server.isEmpty() || parent != m_allDirsItem) {
            rows.append(e);
            continue;
        }
        auto it = std::ranges::find_if(servers, [&e](const auto& s) {
            return s.first.compare(e.server, Qt::CaseInsensitive) == 0;
        });
        if (it == servers.end()) {
            servers.append({e.server, {}});
            it = servers.end() - 1;
        }
        it->second.append(e);
    }
    if (parent == m_allDirsItem)
        mergeServerNodes(servers);

    QSet<QString> wanted;
    for (const FolderEntry& e : rows)
        wanted.insert(SharedDirState::dirKey(e.path));

    // drop folders gone from disk; UNC roots and servers are synced on their own
    for (int i = parent->childCount(); --i >= 0;) {
        QTreeWidgetItem* child = parent->child(i);
        if (child->data(0, kRoleUncRoot).toBool() || !child->data(0, kRoleServer).toString().isEmpty()
            || wanted.contains(SharedDirState::dirKey(child->data(0, kRolePath).toString())))
            continue;
        for (QTreeWidgetItem* c = m_folderTree->currentItem(); c; c = c->parent())
            if (c == child) {
                m_folderTree->setCurrentItem(parent);
                break;
            }
        delete parent->takeChild(i);
    }

    // kept rows stay in listing order, so a new one goes in where the walk stands
    QHash<QString, QTreeWidgetItem*> present;
    for (int i = 0; i < parent->childCount(); ++i)
        if (QTreeWidgetItem* child = parent->child(i);
            !child->data(0, kRoleUncRoot).toBool() && child->data(0, kRoleServer).toString().isEmpty())
            present.insert(SharedDirState::dirKey(child->data(0, kRolePath).toString()), child);
    int at = 0;
    for (const FolderEntry& e : rows) {
        if (QTreeWidgetItem* child = present.value(SharedDirState::dirKey(e.path))) {
            child->setText(0, e.label);
            if (e.hasSubfolders)
                child->setChildIndicatorPolicy(QTreeWidgetItem::ShowIndicator);
            else if (child->childCount() == 0)
                child->setChildIndicatorPolicy(QTreeWidgetItem::DontShowIndicator);
            at = parent->indexOfChild(child) + 1;
            continue;
        }
        addFilesystemChild(parent, e.path, e.label, e.hasSubfolders, at++);
    }
}

void SharedFilesPanel::mergeServerNodes(const QList<std::pair<QString, QList<FolderEntry>>>& servers)
{
    QHash<QString, QTreeWidgetItem*> present;
    for (int i = m_allDirsItem->childCount(); --i >= 0;) {
        QTreeWidgetItem* child = m_allDirsItem->child(i);
        const QString name = child->data(0, kRoleServer).toString();
        if (name.isEmpty())
            continue;
        const bool wanted = std::ranges::any_of(servers, [&name](const auto& s) {
            return s.first.compare(name, Qt::CaseInsensitive) == 0;
        });
        if (wanted) {
            present.insert(name.toCaseFolded(), child);
            continue;
        }
        for (QTreeWidgetItem* c = m_folderTree->currentItem(); c; c = c->parent())
            if (c == child) {
                m_folderTree->setCurrentItem(m_allDirsItem);
                break;
            }
        delete m_allDirsItem->takeChild(i);   // unmounted
    }
    for (const auto& [name, shares] : servers) {
        QTreeWidgetItem* item = present.value(name.toCaseFolded());
        if (!item) {
            // after the drives, before the UNC roots
            int at = m_allDirsItem->childCount();
            while (at > 0 && m_allDirsItem->child(at - 1)->data(0, kRoleUncRoot).toBool())
                --at;
            item = new QTreeWidgetItem({name});
            m_allDirsItem->insertChild(at, item);
            item->setData(0, Qt::UserRole, static_cast<int>(SharedFilterType::AllShared));
            item->setData(0, kRoleServer, name);
            item->setIcon(0, QApplication::style()->standardIcon(QStyle::SP_ComputerIcon));
            item->setToolTip(0, name);
            item->setChildIndicatorPolicy(QTreeWidgetItem::ShowIndicator);
        }
        mergeFilesystemChildren(item, shares);
        for (int i = 0; i < item->childCount(); ++i)
            item->child(i)->setIcon(0, QApplication::style()->standardIcon(QStyle::SP_DriveNetIcon));
        applyShareState(item);
    }
}

void SharedFilesPanel::updateHashingNode(int count)
{
    if (m_hashingItem)
        m_hashingItem->setText(0, count > 0 ? tr("Hashing (%1)").arg(count) : tr("Hashing"));
}

void SharedFilesPanel::unshareCurrentFolder()
{
    // as the folder menus' Unshare Directory: a shared dir node, or a shared filesystem folder
    const QTreeWidgetItem* item = m_folderTree->currentItem();
    if (!item || !m_ipc || !m_ipc->isConnected())
        return;
    const QString path = item->data(0, kRolePath).toString();
    const bool dirNode = item->data(0, kRoleSharedDirItem).toBool();
    const bool fsItem = item->data(0, kRoleFsItem).toBool() && item != m_allDirsItem;
    if (path.isEmpty() || (!dirNode && !fsItem))
        return;
    const QStringList dirs = thePrefs.sharedDirs();
    if (!SharedDirState::isSharedDir(dirs, path))
        return;
    sendShareDirsUpdate(SharedDirState::withoutDir(dirs, path, false));
}

} // namespace eMule
