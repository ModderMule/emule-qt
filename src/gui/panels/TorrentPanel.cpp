#include "pch.h"
/// @file TorrentPanel.cpp
/// @brief The Torrents tab — implementation.

#include "panels/TorrentPanel.h"
#include "utils/Appearance.h"

#include "app/IpcClient.h"
#include "app/UiState.h"
#include "controls/AbstractListView.h"
#include "controls/ActionSidebar.h"
#include "controls/CategoryTabBar.h"
#include "controls/SortableItems.h"
#include "controls/FilterEdit.h"
#include "controls/StatusFilterBar.h"
#include "controls/TorrentFilterProxy.h"
#include "controls/RowReply.h"
#include "controls/TorrentListModel.h"
#include "controls/TorrentFilesView.h"
#include "controls/TorrentListsPane.h"
#include "controls/TorrentOptionsForm.h"
#include "controls/TorrentProgressDelegate.h"
#include "dialogs/AddTorrentDialog.h"
#include "dialogs/EditTrackersDialog.h"
#include "dialogs/RenameFileDialog.h"
#include "dialogs/TorrentCreatorDialog.h"
#include "dialogs/TorrentOptionsDialog.h"
#include "dialogs/TorrentDetailsDialog.h"
#include "media/PreviewApps.h"
#include "prefs/Preferences.h"
#include "utils/Clipboard.h"
#include "utils/FileDialogs.h"
#include "utils/FileMissingNotice.h"
#include "utils/CountryFlags.h"
#include "utils/Ed3kFolderFile.h"
#include "utils/LinkDrop.h"
#include "utils/IpcFeedback.h"
#include "utils/ListActivation.h"
#include "utils/Log.h"
#include "utils/MenuUtils.h"
#include "utils/LocateFilesAction.h"
#include "utils/MoveDownloadsAction.h"
#include "utils/PreviewLauncher.h"
#include "utils/PanelPoller.h"
#include "utils/StatusBarNotifier.h"
#include "utils/StringUtils.h"
#include "utils/TorrentAdd.h"
#include "utils/TorrentLinks.h"
#include "utils/ViewNavigation.h"
#include "utils/ArgStr.h"

#include <QAction>
#include <QTimer>
#include <QCborArray>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QDir>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QPointer>
#include <QPushButton>
#include <QSaveFile>
#include <QSplitter>
#include <QStandardPaths>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <utility>
#include <memory>

namespace eMule {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

/// The rows ride pushes; the poll covers the ed3k sources and expanded files, which have none.
constexpr int kSafetyPollMs = 2000;

} // namespace

TorrentPanel::TorrentPanel(QWidget* parent)
    : QWidget(parent)
{
    setupUi();
    m_poller = new PanelPoller(this, [this] { refresh(); });
}

TorrentPanel::~TorrentPanel() = default;

// ---------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------

void TorrentPanel::setStreamToken(const QString& token)
{
    m_streamToken = token;
    m_categoryTabBar->setStreamToken(token);
}

void TorrentPanel::setIpcClient(IpcClient* ipc)
{
    m_ipc = ipc;
    // row-update pushes only while this list is on screen
    m_poller->setOnScreenHook(ipc ? ipc->pushGroupHold(Ipc::PushGroupTorrents) : nullptr);
    m_pane->setIpcClient(ipc);
    m_categoryTabBar->setIpcClient(ipc);
    if (!m_ipc)
        return;

    // the list is shared with Transfers and Usenet: edited there, relabelled here
    connect(m_ipc, &IpcClient::categoriesChanged, this, [this] { m_categoryTabBar->requestCategories(); });

    auto enable = [this] {
        // was: pollingInterval(), the whole list twice a second next to the pushes
        m_poller->setInterval(std::max(m_ipc->pollingInterval(), kSafetyPollMs));
        m_poller->setEnabled(true);
        requestStatus();
        // here, not beside: before the handshake requestCategories() asks nothing
        m_categoryTabBar->requestCategories();
    };
    connect(m_ipc, &IpcClient::connected, this, enable);   // reconnects too
    if (m_ipc->isConnected())
        enable();

    connect(m_ipc, &IpcClient::disconnected, this, [this] {
        m_poller->setEnabled(false);
        m_model->clear();
        m_serial = 0;
        m_status = {};
        m_statusKnown = false;
        updateSummary();
        updateActions();
    });

    // Rows ride the pushes; the poll only catches what a push missed
    auto upsert = [this](const IpcMessage& msg) {
        const QCborMap row = msg.fieldMap(0);
        if (!row.isEmpty())
            m_model->upsertRow(torrentRowFromCbor(row));
        updateSummary();
        updateActions();
    };
    connect(m_ipc, &IpcClient::torrentAdded, this, upsert);
    connect(m_ipc, &IpcClient::torrentUpdated, this, upsert);
    connect(m_ipc, &IpcClient::torrentRemoved, this, [this](const IpcMessage& msg) {
        m_model->removeRow(msg.fieldString(0));
        updateSummary();
        updateActions();
    });
    connect(m_ipc, &IpcClient::torrentFinished, this, [this](const IpcMessage& msg) {
        const TorrentRow* row = m_model->findById(msg.fieldString(0));
        StatusBarNotifier::post(tr("Torrent download completed: %1")
                                    .arg(row ? row->name : msg.fieldString(0)),
                                6000);
        m_poller->nudge();
    });
    connect(m_ipc, &IpcClient::btStatusChanged, this, [this](const IpcMessage& msg) {
        applyStatus(msg.fieldMap(0));
        m_poller->nudge();
    });
}

void TorrentPanel::addTorrentFiles(const QStringList& paths, bool askKnown)
{
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, tr("Add Torrent"), tr("Not connected to the eMule core."));
        return;
    }
    QList<gui::KnownTorrentItem> items;
    for (const QString& path : paths) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            QMessageBox::warning(this, tr("Add Torrent"),
                                 tr("Cannot read %1.").arg(QFileInfo(path).fileName()));
            continue;
        }
        // The bytes travel: the daemon may be on another machine
        items.append({{}, file.readAll(), QFileInfo(path).fileName()});
    }
    const auto send = [self = QPointer<TorrentPanel>(this), items](const QList<qsizetype>& keep) {
        if (!self)
            return;
        for (const qsizetype i : keep)
            self->addTorrentData(items.at(i).title, items.at(i).data);
    };
    if (!askKnown) {
        QList<qsizetype> all;
        for (qsizetype i = 0; i < items.size(); ++i)
            all << i;
        send(all);
        return;
    }
    gui::confirmKnownTorrents(m_ipc, this, tr("Add Torrent"), items, send);
}

void TorrentPanel::addTorrentData(const QString& name, const QByteArray& torrent, const QList<int>& wantedFiles)
{
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, tr("Add Torrent"), tr("Not connected to the eMule core."));
        return;
    }
    gui::sendTorrentAdd(m_ipc, this, name,
                        gui::torrentFileRequest(torrent, {}, false, std::nullopt, std::nullopt, wantedFiles),
                        [this](bool added) {
                            if (added)
                                m_poller->refreshNow();
                        });
}

void TorrentPanel::addMagnets(const QStringList& magnets, bool askKnown)
{
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, tr("Add Torrent"), tr("Not connected to the eMule core."));
        return;
    }
    const auto send = [self = QPointer<TorrentPanel>(this), magnets](const QList<qsizetype>& keep) {
        if (!self || !self->m_ipc)
            return;
        for (const qsizetype i : keep) {
            const QString& uri = magnets.at(i);
            gui::sendTorrentAdd(self->m_ipc, self, gui::magnetDisplayName(uri),
                                gui::magnetRequest(uri, {}, false), [self](bool added) {
                                    if (added && self)
                                        self->m_poller->refreshNow();
                                });
        }
    };
    if (!askKnown) {
        QList<qsizetype> all;
        for (qsizetype i = 0; i < magnets.size(); ++i)
            all << i;
        send(all);
        return;
    }
    QList<gui::KnownTorrentItem> items;
    for (const QString& uri : magnets)
        items.append({uri, {}, gui::magnetDisplayName(uri)});
    gui::confirmKnownTorrents(m_ipc, this, tr("Add Torrent"), items, send);
}

void TorrentPanel::promptAddMagnets(const QStringList& prefill)
{
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, tr("Add Magnet Links"), tr("Not connected to the eMule core."));
        return;
    }
    AddTorrentDialog dlg(m_ipc, AddTorrentDialog::Mode::Magnets, prefill, this, categoryChoices(),
                         m_categoryTabBar->newCategoryFn(), currentCategory());
    if (dlg.exec() == QDialog::Accepted)
        m_poller->refreshNow();
}

void TorrentPanel::promptAddTorrentFiles()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, tr("Add Torrent Files"), tr("Not connected to the eMule core."));
        return;
    }
    const QStringList paths = FileDialogs::openFiles(
        this, QStringLiteral("torrentAdd"), tr("Add Torrent Files"),
        tr("Torrent files (*.torrent);;All files (*)"));
    promptAddTorrentPaths(paths);
}

void TorrentPanel::promptAddTorrentPaths(const QStringList& paths)
{
    if (paths.isEmpty())
        return;
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, tr("Add Torrent Files"), tr("Not connected to the eMule core."));
        return;
    }
    AddTorrentDialog dlg(m_ipc, AddTorrentDialog::Mode::Files, paths, this, categoryChoices(),
                         m_categoryTabBar->newCategoryFn(), currentCategory());
    if (dlg.exec() == QDialog::Accepted)
        m_poller->refreshNow();
}

void TorrentPanel::promptAddTorrentData(const QString& name, const QByteArray& torrentBytes)
{
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, tr("Add Torrent Files"), tr("Not connected to the eMule core."));
        return;
    }
    // the dialog reads paths: a temp copy while it is up
    QTemporaryDir dir;
    QString base = QFileInfo(name).fileName();
    if (!base.endsWith(QStringLiteral(".torrent"), Qt::CaseInsensitive))
        base += QStringLiteral(".torrent");
    QFile f(dir.filePath(base));
    if (!dir.isValid() || !f.open(QIODevice::WriteOnly) || f.write(torrentBytes) != torrentBytes.size()) {
        QMessageBox::warning(this, tr("Add Torrent Files"), tr("Cannot read %1.").arg(base));
        return;
    }
    f.close();
    AddTorrentDialog dlg(m_ipc, AddTorrentDialog::Mode::Files, {f.fileName()}, this, categoryChoices(),
                         m_categoryTabBar->newCategoryFn(), currentCategory());
    if (dlg.exec() == QDialog::Accepted)
        m_poller->refreshNow();
}

void TorrentPanel::queueAddTorrentPaths(const QStringList& paths)
{
    const bool scheduled = !m_queuedPaths.isEmpty();
    for (const QString& p : paths)
        if (!m_queuedPaths.contains(p))
            m_queuedPaths << p;
    if (scheduled || m_queuedPaths.isEmpty())
        return;
    QTimer::singleShot(150, this, [this] { promptAddTorrentPaths(std::exchange(m_queuedPaths, {})); });
}

bool TorrentPanel::acceptTorrentDrop(const QMimeData* mime)
{
    const QStringList files = gui::torrentDropFiles(mime);
    if (files.isEmpty())
        return false;
    // after the drop returns: no modal dialog inside the drag (the source waits)
    queueAddTorrentPaths(files);
    return true;
}

void TorrentPanel::switchToSubTab(int tab)
{
    if (m_proxy->rowCount() == 0) {
        m_pendingSubTab = tab;
        return;
    }
    m_view->setCurrentIndex(m_proxy->index(0, 0));
    if (tab >= TorrentListsPane::TabPeers && tab <= TorrentListsPane::TabFiles) {
        m_pane->tabs()->setCurrentIndex(tab);
        return;
    }
    const QString id = m_model->idAt(m_proxy->mapToSource(m_proxy->index(0, 0)).row());
    showDetails(id);
    if (m_detailsDialog)
        m_detailsDialog->tabs()->setCurrentIndex(std::clamp(tab - 3, 0, int(TorrentDetailsDialog::TabOptions)));
}

bool TorrentPanel::engineRunning() const
{
    return m_status.value(QStringLiteral("running")).toBool();
}

void TorrentPanel::applyDisplayOptions()
{
    m_filterBar->setRowOn(theUiState.showTorrentStatusFilter());
    m_textFilter->setShown(thePrefs.showExtControls());
    updateConnectAction();
    m_categoryTabBar->applyDisplayOptions();   // the active tab may turn bold
    updateSummary();   // DHT v4/v6 split follows ext controls, the tab info its option
    m_pane->filesTree()->viewport()->update();   // bars or text
    m_pane->refresh();
}

void TorrentPanel::dragEnterEvent(QDragEnterEvent* event)
{
    if (takesDrop(event->mimeData()))
        event->acceptProposedAction();
}

void TorrentPanel::dragMoveEvent(QDragMoveEvent* event)
{
    if (takesDrop(event->mimeData()))
        event->acceptProposedAction();
}

void TorrentPanel::dropEvent(QDropEvent* event)
{
    // .torrent files are added; other files and folders open the Torrent Creator
    if (acceptTorrentDrop(event->mimeData()) || TorrentCreatorDialog::runFromDrop(m_ipc, this, event->mimeData()))
        event->acceptProposedAction();
}


// ---------------------------------------------------------------------------
// Private — construction
// ---------------------------------------------------------------------------

void TorrentPanel::setupUi()
{
    // sidebar left of everything, as on Transfers
    auto* outer = new QHBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    createSidebar();
    outer->addWidget(m_sidebar);
    auto* layout = new QVBoxLayout;
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    outer->addLayout(layout, 1);

    // Context menu only
    m_editTrackersAction = new QAction(menuIcon("Server.ico"), tr("Edit Trackers…"), this);
    connect(m_editTrackersAction, &QAction::triggered, this, &TorrentPanel::onEditTrackers);
    m_optionsAction = new QAction(menuIcon("Preferences.ico"), tr("Options…"), this);
    connect(m_optionsAction, &QAction::triggered, this, &TorrentPanel::onEditOptions);
    m_moveAction = new QAction(menuIcon("Folders.ico"), MoveDownloadsAction::menuText(), this);
    connect(m_moveAction, &QAction::triggered, this, &TorrentPanel::onMoveToFolder);
    m_renameAction = new QAction(menuIcon("FileRename.ico"), tr("Rename…"), this);
    connect(m_renameAction, &QAction::triggered, this, &TorrentPanel::onRename);
    m_locateAction = new QAction(menuIcon("Folders.ico"), LocateFilesAction::menuText(), this);
    connect(m_locateAction, &QAction::triggered, this, [this] {
        const TorrentRow* first = currentRow();
        QPointer<TorrentPanel> self(this);
        LocateFilesAction::runTorrents(this, m_ipc, selectedIds(), first ? first->savePath : QString(), [self] {
            if (self)
                self->m_poller->refreshNow();
        });
    });
    m_saveTorrentAction = new QAction(menuIcon("Torrent.ico"), tr("Save Torrent File…"), this);
    connect(m_saveTorrentAction, &QAction::triggered, this, &TorrentPanel::onSaveTorrentFiles);
    m_pasteMagnetAction = new QAction(menuIcon("eD2kLinkPaste.ico"), tr("Paste Magnet Links"), this);
    connect(m_pasteMagnetAction, &QAction::triggered, this, &TorrentPanel::onPasteMagnets);

    auto* toolRow = new QHBoxLayout;
    toolRow->setContentsMargins(0, 0, 0, 0);
    toolRow->setSpacing(2);
    toolRow->addWidget(createFilterBar());
    toolRow->addStretch(1);
    // #282: filter box, "Show more controls" only
    m_textFilter = new FilterEdit(this);
    m_textFilter->setFixedWidth(200);
    m_textFilter->setShown(thePrefs.showExtControls());
    toolRow->addWidget(m_textFilter);
    // category tabs right of it, as on Transfers and Usenet
    m_categoryTabBar = new CategoryTabBar;
    toolRow->addWidget(m_categoryTabBar);
    toolRow->addWidget(m_categoryTabBar->listButton());
    m_categoryTabBar->setRowCounter([this](int cat) { return m_proxy->rowsShownIn(cat); });
    layout->addLayout(toolRow);

    m_splitter = new QSplitter(Qt::Vertical, this);
    m_splitter->setHandleWidth(4);
    m_splitter->setChildrenCollapsible(false);
    useThemedSplitterHandles(m_splitter);

    auto* view = new ListTreeView(m_splitter);
    m_view = view;
    m_model = new TorrentListModel(this);
    m_proxy = new TorrentFilterProxy(this);
    m_proxy->setSourceModel(m_model);
    m_proxy->setFilter(static_cast<TorrentFilterProxy::Filter>(m_filterBar->activeFilter()));
    m_proxy->setSortRole(Qt::UserRole);   // raw values, not "1.40 GB"
    m_proxy->setDynamicSortFilter(true);

    m_view->setModel(m_proxy);

    connect(m_categoryTabBar, &CategoryTabBar::currentCategoryChanged, this, [this](int cat) {
        m_proxy->setCategoryFilter(cat);
        updateSummary();   // the state counts are per tab
        onSelectionChanged();
    });
    connect(m_categoryTabBar, &CategoryTabBar::categoriesReloaded, this, [this] {
        m_model->setCategoryNames(m_categoryTabBar->categoryNames());
        m_proxy->setCategories(m_categoryTabBar->categories());
        updateSummary();
    });
    connect(m_categoryTabBar, &CategoryTabBar::menuRequested, this, &TorrentPanel::populateCategoryMenu);
    connect(m_categoryTabBar, &CategoryTabBar::downloadsDropped, this,
            [this](int category, const QStringList& ids) { sendSetCategory(ids, category); });
    // drag the selection onto a category tab (MFC CTransferWnd::OnLvnBegindrag)
    m_view->setDragEnabled(true);
    view->setDragPayload([this] { return CategoryTabBar::rowsMime(selectedIds()); });

    m_textFilter->setIgnoredColumns({TorrentListModel::ColNetworks});   // icons only
    m_textFilter->setHeader(m_view->header());
    connect(m_textFilter, &FilterEdit::filterChanged, this, [this](const QStringList& tokens, int column) {
        m_proxy->setTextFilter(tokens, column);
        updateSummary();
        onSelectionChanged();
    });
    m_view->setItemDelegateForColumn(TorrentListModel::ColProgress,
                                     new TorrentProgressDelegate(m_view));
    // #261: several network icons in one cell
    m_view->setItemDelegateForColumn(TorrentListModel::ColNetworks, new FlagDecorationDelegate(m_view));
    m_view->setRootIsDecorated(true);   // multi-file torrents list their files
    m_view->setUniformRowHeights(true);
    m_view->setAlternatingRowColors(true);
    m_view->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_view->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_view->setSortingEnabled(true);
    m_view->setContextMenuPolicy(Qt::CustomContextMenu);
    m_view->setEditTriggers(QAbstractItemView::NoEditTriggers);

    view->setDescendingFirst({TorrentListModel::ColSize, TorrentListModel::ColDone,
                              TorrentListModel::ColProgress, TorrentListModel::ColDownSpeed,
                              TorrentListModel::ColUpSpeed, TorrentListModel::ColSeeds,
                              TorrentListModel::ColPeers, TorrentListModel::ColRatio,
                              TorrentListModel::ColAdded, TorrentListModel::ColUploaded,
                              TorrentListModel::ColSessionUploaded, TorrentListModel::ColDownloaded});
    // #261: a layout saved before Networks existed (or none) gets it next to the name
    const bool placeNetworks = theUiState.headerStateSectionCount(QStringLiteral("torrentList"))
                               <= TorrentListModel::ColNetworks;
    // After setModel(): a header without sections cannot take a restore
    view->bindColumns(QStringLiteral("torrentList"),
                      {260, 80, 80, 150, 110, 80, 80, 75, 75, 50, 90, 120, 90, 90, 90, 60, 90, 200},
                      {TorrentListModel::ColUploaded, TorrentListModel::ColSessionUploaded,
                       TorrentListModel::ColDownloaded});
    if (placeNetworks) {
        auto* hdr = view->header();
        hdr->moveSection(hdr->visualIndex(TorrentListModel::ColNetworks), hdr->visualIndex(TorrentListModel::ColName) + 1);
    }

    connect(m_model, &TorrentListModel::filesWanted, this, &TorrentPanel::fetchFiles);
    connect(m_view, &QTreeView::expanded, this, [this](const QModelIndex& index) {
        if (index.parent().isValid())
            return;   // a folder in a torrent
        const QString id = m_model->idOf(m_proxy->mapToSource(index));
        if (id.isEmpty())
            return;
        m_expanded.insert(id);
        if (m_model->hasFiles(id))
            fetchFiles(id);   // was loaded before: refresh now, not on the next tick
    });
    connect(m_view, &QTreeView::collapsed, this, [this](const QModelIndex& index) {
        if (!index.parent().isValid())
            m_expanded.remove(m_model->idOf(m_proxy->mapToSource(index)));
    });
    connect(m_view, &QWidget::customContextMenuRequested, this, &TorrentPanel::onContextMenu);
    connect(m_view->selectionModel(), &QItemSelectionModel::selectionChanged, this,
            &TorrentPanel::onSelectionChanged);
    connect(m_view->selectionModel(), &QItemSelectionModel::currentChanged, this,
            &TorrentPanel::onSelectionChanged);

    // Double click / Enter / Alt+Enter: Details, as on the MFC download list
    auto details = [this](const QModelIndex& index) {
        if (!index.isValid())
            return;
        if (index.parent().isValid())
            return;   // a folder or file row: expand/collapse only
        const QString id = m_model->idOf(m_proxy->mapToSource(index));
        if (!id.isEmpty())
            showDetails(id);
    };
    connect(m_view, &QTreeView::doubleClicked, this, details);
    ListKeyHandlers keys;
    keys.activate = details;
    keys.details = details;
    keys.remove = [this] { onRemove(); };
    keys.copy = [this] { onCopyMagnet(); };
    keys.paste = [this] { onPasteMagnets(); };
    keys.pause = [this] { sendForSelection(IpcMsgType::PauseTorrent); };
    keys.resume = [this] { sendForSelection(IpcMsgType::ResumeTorrent); };
    keys.find = true;
    keys.expandKeys = true;   // multi-file torrents hold their files
    keys.escapeDeselects = true;
    bindListKeys(m_view, std::move(keys));
    m_sidebar->addFind(m_view);
    m_connectAction = m_sidebar->addConnect(tr("Connect DHT and Trackers"));
    connect(m_connectAction, &QAction::triggered, this, &TorrentPanel::onConnectToggle);

    m_pane = new TorrentListsPane(m_splitter);
    connect(m_pane, &TorrentListsPane::previewRequested, this, &TorrentPanel::previewTorrentFile);
    connect(m_pane, &TorrentListsPane::openFolderRequested, this, &TorrentPanel::openFolderOf);
    m_splitter->addWidget(m_view);
    m_splitter->addWidget(m_pane);
    m_splitter->setStretchFactor(0, 3);
    m_splitter->setStretchFactor(1, 2);
    theUiState.bindTorrentSplitter(m_splitter);
    layout->addWidget(m_splitter, 1);

    // Status line: engine state, and the way to Options when it is off
    auto* statusRow = new QHBoxLayout;
    statusRow->setContentsMargins(6, 2, 6, 2);
    m_summary = new QLabel(this);
    statusRow->addWidget(m_summary, 1);
    m_optionsButton = new QPushButton(menuIcon("Preferences.ico"), tr("BitTorrent Options…"), this);
    m_optionsButton->setVisible(false);
    connect(m_optionsButton, &QPushButton::clicked, this, &TorrentPanel::optionsRequested);
    statusRow->addWidget(m_optionsButton);
    layout->addLayout(statusRow);

    setAcceptDrops(true);
    updateActions();
    updateSummary();
}

// ---------------------------------------------------------------------------
// Private — data
// ---------------------------------------------------------------------------

void TorrentPanel::refresh()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    IpcMessage req(IpcMsgType::GetTorrents);
    req.append(m_serial);
    m_ipc->sendPoll(this, std::move(req), [this](const IpcMessage& resp) {
        if (!resp.isValid() || !resp.fieldBool(0))
            return;
        m_serial = applyRowReply(*m_model, resp.fieldMap(1), torrentRowFromCbor);
        for (auto it = m_expanded.begin(); it != m_expanded.end();) {
            if (!m_model->findById(*it)) {
                it = m_expanded.erase(it);
                continue;
            }
            fetchFiles(*it);
            ++it;
        }
        updateSummary();
        onSelectionChanged();
        if (m_pendingSubTab >= 0 && m_proxy->rowCount() > 0)
            switchToSubTab(std::exchange(m_pendingSubTab, -1));
    });
    // Start/stop is pushed, DHT size is not: refresh it with the list
    requestStatus();
}

void TorrentPanel::requestStatus()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    m_ipc->sendPoll(this, IpcMessage(IpcMsgType::GetBtStatus), [this](const IpcMessage& resp) {
        if (resp.isValid() && resp.fieldBool(0))
            applyStatus(resp.fieldMap(1));
    });
}

void TorrentPanel::applyStatus(const QCborMap& status)
{
    m_status = status;
    m_statusKnown = true;
    updateSummary();
    updateActions();
}

QStringList TorrentPanel::selectedIds() const
{
    QStringList ids;
    QSet<QString> seen;   // a long selection: no search of the list per row
    // a file row stands for its torrent; a torrent with its files selected counts once
    for (const QModelIndex& index : m_view->selectionModel()->selectedRows()) {
        const QString id = m_model->idOf(m_proxy->mapToSource(index));
        if (!id.isEmpty() && !seen.contains(id)) {
            seen.insert(id);
            ids << id;
        }
    }
    return ids;
}

const TorrentRow* TorrentPanel::currentRow() const
{
    const QStringList ids = selectedIds();
    return ids.isEmpty() ? nullptr : m_model->findById(ids.first());
}

// ---------------------------------------------------------------------------
// Private — actions
// ---------------------------------------------------------------------------

void TorrentPanel::onContextMenu(const QPoint& pos)
{
    const QStringList ids = selectedIds();

    QMenu menu(this);
    bool fileRows = false;
    for (const QModelIndex& index : m_view->selectionModel()->selectedRows())
        fileRows = fileRows || index.parent().isValid();   // a folder: every file in it
    if (fileRows) {
        // Same levels as the Files tab
        QMenu* prio = menu.addMenu(tr("Priority"));
        for (const int level : {0, 1, 4, 6, 7}) {
            const char* icon = level == 0  ? "Cancel.ico"
                               : level < 4 ? "PriorityLow.ico"
                               : level > 4 ? "PriorityHigh.ico"
                                           : "PriorityNormal.ico";
            prio->addAction(menuIcon(icon), torrentFilePriorityName(level), this,
                            [this, level] { setFilePriority(level); });
        }
        prio->setEnabled(engineRunning());
        menu.addSeparator();
    }
    if (!ids.isEmpty()) {
        menu.addAction(m_pauseAction);
        menu.addAction(m_resumeAction);
        menu.addSeparator();
        menu.addAction(m_recheckAction);
        menu.addAction(m_reannounceAction);
        menu.addAction(m_editTrackersAction);
        menu.addAction(m_optionsAction);
        m_categoryTabBar->addAssignMenu(&menu, [this, ids](int category) { sendSetCategory(ids, category); })
            ->setEnabled(engineRunning());
        menu.addSeparator();
        if (thePrefs.showExtControls()) {
            menu.addAction(m_moveAction);     // #187
            menu.addAction(m_renameAction);   // #367
        }
        menu.addAction(m_locateAction);     // #224
        menu.addAction(m_openFolderAction);
        menu.addAction(m_previewAction);
        menu.addAction(m_copyMagnetAction);
        menu.addAction(m_saveTorrentAction);   // #196
        menu.addAction(m_detailsAction);
        setMenuDefaultAction(&menu, m_detailsAction);
        menu.addSeparator();
        menu.addAction(m_removeAction);
        menu.addSeparator();
    }
    menu.addAction(m_addFileAction);
    menu.addAction(m_addMagnetAction);
    // Read at open time, like Paste eD2K Links
    m_pasteMagnetAction->setEnabled(
        engineRunning() && !gui::bitTorrentMagnetsIn(QApplication::clipboard()->text()).isEmpty());
    menu.addAction(m_pasteMagnetAction);
    m_sidebar->addShowAction(&menu);
    showListKey(m_pauseAction, ListKey::Pause);
    showListKey(m_resumeAction, ListKey::Resume);
    showListKey(m_copyMagnetAction, ListKey::Copy);
    showListKey(m_detailsAction, ListKey::Details);
    showListKey(m_removeAction, ListKey::Remove);
    showListKey(m_pasteMagnetAction, ListKey::Paste);
    menu.exec(m_view->viewport()->mapToGlobal(pos));
}

void TorrentPanel::sendForSelection(IpcMsgType type)
{
    sendForIds(selectedIds(), type);
}

void TorrentPanel::onRemove()
{
    const QStringList ids = selectedIds();
    if (ids.isEmpty() || !m_ipc || !m_ipc->isConnected())
        return;

    const TorrentRow* first = m_model->findById(ids.first());
    QMessageBox box(QMessageBox::Question, tr("Remove Torrents"),
                    ids.size() == 1 && first
                        ? tr("Remove \"%1\" from the list?").arg(first->name)
                        : tr("Remove %n torrent(s) from the list?", nullptr, int(ids.size())),
                    QMessageBox::Yes | QMessageBox::No, this);
    box.setDefaultButton(QMessageBox::No);
    auto* deleteFiles = new QCheckBox(tr("Also delete the downloaded files"), &box);
    box.setCheckBox(deleteFiles);
    if (box.exec() != QMessageBox::Yes)
        return;

    const bool del = deleteFiles->isChecked();
    for (const QString& id : ids) {
        IpcMessage msg(IpcMsgType::RemoveTorrent);
        msg.append(id);
        msg.append(del);
        m_ipc->sendRequest(std::move(msg));
    }
    m_poller->refreshNow();
}

void TorrentPanel::onMoveToFolder()
{
    const QStringList ids = selectedIds();
    QHash<QString, QString> names;
    for (const QString& id : ids)
        if (const TorrentRow* row = m_model->findById(id))
            names.insert(id, row->name);
    const TorrentRow* first = currentRow();
    QPointer<TorrentPanel> self(this);
    MoveDownloadsAction::run(this, m_ipc, {{MoveDownloadsAction::Network::BitTorrent, ids}}, names,
                             first ? first->savePath : QString(), [self] {
                                 if (self)
                                     self->m_poller->refreshNow();
                             });
}

void TorrentPanel::onRename()
{
    const QStringList ids = selectedIds();
    const TorrentRow* row = ids.size() == 1 ? m_model->findById(ids.first()) : nullptr;
    if (!row || !IpcFeedback::requireConnection(m_ipc, tr("Rename")))
        return;
    QPointer<TorrentPanel> self(this);
    const auto name = RenameFileDialog::ask(this, row->name, tr("Folder or file name on disk:"));
    if (!name || !self || !m_ipc)
        return;
    IpcMessage msg(IpcMsgType::RenameTorrent);
    msg.append(ids.first());
    msg.append(*name);
    m_ipc->sendRequest(std::move(msg), [self](const IpcMessage& resp) {
        if (self && IpcFeedback::checkOrWarn(resp, self, tr("Rename")))
            self->m_poller->refreshNow();
    });
}

void TorrentPanel::onOpenFolder()
{
    const QModelIndexList rows = m_view->selectionModel()->selectedRows();
    if (rows.isEmpty())
        return;
    // a file or folder row: the folder it is in, or itself
    const QModelIndex src = m_proxy->mapToSource(rows.first());
    openFolderOf(m_model->idOf(src), m_model->folderOf(src));
}

void TorrentPanel::openFolderOf(const QString& id, const QString& folder)
{
    const TorrentRow* row = m_model->findById(id);
    if (!row || row->savePath.isEmpty())
        return;

    // savePath is on the core's disk: only a local core can open it here
    if (!m_ipc || !m_ipc->isLocalConnection()) {
        StatusBarNotifier::post(tr("Saved on the core's machine: %1").arg(row->savePath), 6000);
        return;
    }
    // A multi-file torrent lives in a folder named after it
    const QString inner = QDir(row->savePath).filePath(row->name);
    // the subfolder asked for, else the nearest one above it that is there
    QStringList folders;
    const QString base = QDir::cleanPath(row->savePath);
    const QString below = base.endsWith(u'/') ? base : base + u'/';
    for (QString dir = QDir::cleanPath(below + folder); dir.size() > below.size() && dir.startsWith(below);
         dir.truncate(dir.lastIndexOf(u'/')))
        folders << dir;
    if (row->numFiles > 1 && !folders.contains(inner))
        folders << inner;
    folders << row->savePath;
    // bytes written once: the file (or the folder of a multi-file one) is there, else moved or deleted
    whenLocalFile(this, row->done > 0 ? inner : row->savePath, row->name, [this, folders] {
        findLocalFile(this, folders, [this](const QString& found) {
            if (!found.isEmpty())
                openLocal(this, found);
        });
    });
}

void TorrentPanel::onPreview()
{
    const QStringList ids = selectedIds();
    if (ids.size() != 1)
        return;
    // a file row: that file; the torrent: the core picks its largest
    for (const QModelIndex& index : m_view->selectionModel()->selectedRows()) {
        if (const TorrentFileRow* file = m_model->fileAt(m_proxy->mapToSource(index))) {
            previewTorrentFile(ids.first(), file->index, file->path.section(QLatin1Char('/'), -1));
            return;
        }
    }
    previewTorrent(ids.first());
}

void TorrentPanel::previewTorrent(const QString& id)
{
    // the core picks the file
    if (!m_ipc || !m_ipc->isConnected())
        return;
    IpcMessage req(IpcMsgType::GetTorrentFilePreview);
    req.append(id);
    req.append(qint64(-1));
    req.append(false);
    m_ipc->sendRequest(std::move(req), [self = QPointer(this), id](const IpcMessage& resp) {
        if (!self || !IpcFeedback::checkOrWarn(resp, self, tr("Preview")))
            return;
        const QCborMap file = resp.fieldMap(1);
        self->previewTorrentFile(id, int(file.value(QStringLiteral("index")).toInteger(-1)),
                                 file.value(QStringLiteral("name")).toString());
    });
}

void TorrentPanel::previewTorrentFile(const QString& id, int fileIndex, const QString& name)
{
    if (id.isEmpty())
        return;
    // an archive has nothing to play: what it holds, unless an application of
    // PreviewApps.dat takes it (as eD2K and ed3k downloads)
    if (fileIndex >= 0 && TorrentDetailsDialog::isArchive(name) && previewApps().appForFileName(name) < 0) {
        showDetails(id);
        if (m_detailsDialog)
            m_detailsDialog->showArchivePreview(fileIndex);
        return;
    }
    const QString url = daemonTorrentStreamUrl(m_ipc, id, fileIndex, m_streamToken);
    if (url.isEmpty()) {
        logWarning(tr("Preview not available — web server is not running or stream token not received."));
        return;
    }
    whenStreamFound(this, url, name, [self = QPointer<TorrentPanel>(this), url, name] {
        if (self)
            playStreamUrl(self, url, name);
    });
}

void TorrentPanel::onEditTrackers()
{
    const QStringList ids = selectedIds();
    if (ids.isEmpty() || !m_ipc || !m_ipc->isConnected())
        return;
    IpcMessage req(IpcMsgType::GetTorrentTrackerUrls);
    req.append(QCborArray::fromStringList(ids));
    m_ipc->sendRequest(std::move(req), [this, ids](const IpcMessage& resp) {
        if (!resp.isValid())
            return;
        if (resp.type() == IpcMsgType::Error || !resp.fieldBool(0)) {
            StatusBarNotifier::post(tr("Could not read the trackers."));
            return;
        }
        const QCborMap lists = resp.fieldMap(1);
        QStringList found;
        QList<QStringList> urls;
        for (const QString& id : ids) {
            if (!lists.contains(id))
                continue;   // removed meanwhile
            found << id;
            QStringList l;
            for (const auto& v : lists.value(id).toArray())
                l << v.toString();
            urls << l;
        }
        if (!found.isEmpty())
            // not inside the reply: the dialog runs its own event loop
            QMetaObject::invokeMethod(this, [this, found, urls] { editTrackers(found, urls); },
                                      Qt::QueuedConnection);
    });
}

void TorrentPanel::editTrackers(const QStringList& ids, const QList<QStringList>& urls)
{
    EditTrackersDialog dlg(urls, this);
    if (dlg.exec() != QDialog::Accepted || !m_ipc || !m_ipc->isConnected())
        return;
    const EditTrackersDialog::Edit edit = dlg.edit();
    if (edit.isEmpty())
        return;
    IpcMessage msg(IpcMsgType::EditTorrentTrackers);
    msg.append(QCborArray::fromStringList(ids));
    msg.append(QCborArray::fromStringList(edit.add));
    msg.append(QCborArray::fromStringList(edit.remove));
    msg.append(edit.exact);
    m_ipc->sendRequest(std::move(msg), [this](const IpcMessage& r) {
        if (!r.isValid())
            return;
        if (r.type() == IpcMsgType::Error || !r.fieldBool(0)) {
            StatusBarNotifier::post(tr("Could not change the trackers."));
            return;
        }
        const int changed = int(r.field(1).toInteger());
        StatusBarNotifier::post(tr("Trackers changed on %n torrent(s).", nullptr, changed), 4000);
        m_pane->refresh();
    });
}

void TorrentPanel::onEditOptions()
{
    const QStringList ids = selectedIds();
    if (ids.isEmpty() || !m_ipc || !m_ipc->isConnected())
        return;
    IpcMessage req(IpcMsgType::GetTorrentOptionsMany);
    req.append(QCborArray::fromStringList(ids));
    m_ipc->sendRequest(std::move(req), [this, ids](const IpcMessage& resp) {
        if (!resp.isValid())
            return;
        if (resp.type() == IpcMsgType::Error || !resp.fieldBool(0)) {
            StatusBarNotifier::post(tr("Could not read the torrent options."));
            return;
        }
        const QCborMap all = resp.fieldMap(1);
        QStringList found;
        QList<QCborMap> options;
        for (const QString& id : ids) {
            if (!all.contains(id))
                continue;   // removed meanwhile
            found << id;
            options << all.value(id).toMap();
        }
        if (!found.isEmpty())
            // not inside the reply: the dialog runs its own event loop
            QMetaObject::invokeMethod(this, [this, found, options] { editOptions(found, options); },
                                      Qt::QueuedConnection);
    });
}

void TorrentPanel::editOptions(const QStringList& ids, const QList<QCborMap>& options)
{
    TorrentOptionsDialog dlg(options, this);
    if (dlg.exec() != QDialog::Accepted || !m_ipc || !m_ipc->isConnected())
        return;
    const QCborMap edited = dlg.changedOptions();
    if (dlg.form()->takeI2pRouterWarning())
        logStatusError(tr("I2P is off: torrents set to use I2P get no I2P peers until the router is switched on in "
                          "Options > BitTorrent > I2P."));
    if (edited.isEmpty())
        return;
    IpcMessage msg(IpcMsgType::SetTorrentOptionsMany);
    msg.append(QCborArray::fromStringList(ids));
    msg.append(edited);
    m_ipc->sendRequest(std::move(msg), [](const IpcMessage& r) {
        if (!r.isValid())
            return;
        if (r.type() == IpcMsgType::Error || !r.fieldBool(0)) {
            StatusBarNotifier::post(tr("Could not change the torrent options."));
            return;
        }
        const int changed = int(r.field(1).toInteger());
        StatusBarNotifier::post(tr("Options changed on %n torrent(s).", nullptr, changed), 4000);
    });
}

void TorrentPanel::onCopyMagnet()
{
    QStringList links;
    for (const QString& id : selectedIds()) {
        const TorrentRow* row = m_model->findById(id);
        if (!row)
            continue;
        const QString link = gui::torrentMagnetLink(row->hashV1, row->name);
        if (!link.isEmpty())
            links << link;
    }
    if (links.isEmpty()) {
        StatusBarNotifier::post(tr("No magnet link: v2-only torrents have no v1 info hash."), 5000);
        return;
    }
    eMule::Clipboard::setText(links.join(QLatin1Char('\n')));
    StatusBarNotifier::post(tr("Copied %n magnet link(s).", nullptr, int(links.size())), 3000);
}

void TorrentPanel::onSaveTorrentFiles()
{
    // #196: ExportTorrent per torrent with metadata; one asks a file name, several a folder.
    // #316: copy id + name out first: the modal dialog spins the event loop, a list
    // refresh reallocates the model rows and a kept TorrentRow* dangles
    const auto fileName = [](const TorrentRow& row) {
        QString name = row.name.isEmpty() ? (row.hashV1.isEmpty() ? row.hashV2 : row.hashV1) : row.name;
        static const QString bad = QStringLiteral("\\/:*?\"<>|");
        for (QChar& c : name)
            if (bad.contains(c) || c.unicode() < 0x20)
                c = u'_';
        return name + QStringLiteral(".torrent");
    };
    QList<std::pair<QString, QString>> picked;   // id, file name
    for (const QString& id : selectedIds())
        if (const TorrentRow* row = m_model->findById(id); row && row->hasMetadata)
            picked.append({row->id, fileName(*row)});
    if (picked.isEmpty() || !IpcFeedback::requireConnection(m_ipc, tr("Save Torrent File")))
        return;
    // "torrentSave" is shared with Search › Save Torrent File
    QList<std::pair<QString, QString>> targets;   // id, path
    if (picked.size() == 1) {
        const QString path = FileDialogs::saveFile(
            this, QStringLiteral("torrentSave"), tr("Save Torrent File"), picked.first().second,
            tr("Torrent files (*.torrent)"));
        if (path.isEmpty())
            return;
        targets.append({picked.first().first, path});
    } else {
        const QString dir = FileDialogs::folder(this, QStringLiteral("torrentSave"), tr("Save Torrent Files To"), {},
                                                QStandardPaths::writableLocation(QStandardPaths::DownloadLocation));
        if (dir.isEmpty())
            return;
        for (const auto& [id, name] : picked)
            targets.append({id, QDir(dir).filePath(name)});
    }

    const bool one = targets.size() == 1;
    for (const auto& [id, path] : targets) {
        IpcMessage req(IpcMsgType::ExportTorrent);
        req.append(id);
        m_ipc->sendRequest(std::move(req), [self = QPointer<TorrentPanel>(this), path, one](const IpcMessage& resp) {
            if (!self)
                return;
            if (one ? !IpcFeedback::checkOrWarn(resp, self, tr("Save Torrent File")) : !resp.fieldBool(0)) {
                if (!one && resp.isValid())
                    StatusBarNotifier::post(tr("Could not save %1: %2")
                                                .arg(QDir::toNativeSeparators(path), resp.fieldString(1)), 5000);
                return;
            }
            const QByteArray data = resp.fieldMap(1).value(QStringLiteral("data")).toByteArray();
            QSaveFile file(path);
            if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit()) {
                StatusBarNotifier::post(tr("Could not write %1: %2")
                                            .arg(QDir::toNativeSeparators(path), file.errorString()), 5000);
                return;
            }
            StatusBarNotifier::post(tr("Saved %1").arg(QDir::toNativeSeparators(path)), 3000);
        });
    }
}

void TorrentPanel::onPasteMagnets()
{
    // No dialog: pasting is the confirmation, into the default folder, as for eD2K links
    const QStringList magnets = gui::bitTorrentMagnetsIn(QApplication::clipboard()->text());
    if (!magnets.isEmpty() && engineRunning())
        addMagnets(magnets);
}

void TorrentPanel::showDetails(const QString& id)
{
    if (id.isEmpty())
        return;
    if (m_detailsDialog) {
        // one inspector, as in Transmission: it follows the torrent asked for
        m_detailsDialog->setTorrentId(id);
        m_detailsDialog->setWalker(makeWalker(id));
        m_detailsDialog->raise();
        m_detailsDialog->activateWindow();
        return;
    }
    auto* dialog = new TorrentDetailsDialog(m_ipc, m_model, id, this);
    dialog->setWalker(makeWalker(id));
    m_detailsDialog = dialog;
    connect(dialog, &TorrentDetailsDialog::previewRequested, this, &TorrentPanel::previewTorrentFile);
    connect(dialog, &TorrentDetailsDialog::openFolderRequested, this, &TorrentPanel::openFolderOf);
    connect(dialog, &TorrentDetailsDialog::filesChanged, this, [this] {
        m_pane->refresh();
        m_poller->refreshNow();
    });
    // opened from Transfers: the list this dialog reads is polled only while the panel shows
    if (!isVisible())
        refresh();
    auto* timer = new QTimer(dialog);
    connect(timer, &QTimer::timeout, this, [this] {
        if (!isVisible())
            refresh();
    });
    timer->start(2000);
    dialog->show();
    dialog->raise();
    dialog->activateWindow();
}

DetailWalker TorrentPanel::makeWalker(const QString& id)
{
    // Anchored by id: the model merges rows on each poll, an index would go stale
    auto anchor = std::make_shared<QString>(id);
    auto indexOf = [this](const QString& key) -> QModelIndex {
        const int row = m_model->rowOf(key);
        return row < 0 ? QModelIndex{} : ViewNav::fromSource(m_view, m_model->index(row, 0));
    };
    DetailWalker walker;
    walker.step = [this, anchor, indexOf](int delta) -> QString {
        const QModelIndex to = ViewNav::step(m_view, indexOf(*anchor), delta, &ViewNav::isTopLevel);
        if (!to.isValid())
            return {};
        *anchor = m_model->idAt(ViewNav::toSource(to).row());
        return *anchor;
    };
    walker.canStep = [this, anchor, indexOf](int delta) {
        return ViewNav::peekStep(m_view, indexOf(*anchor), delta, &ViewNav::isTopLevel).isValid();
    };
    return walker;
}

void TorrentPanel::createSidebar()
{
    auto* bar = m_sidebar = new ActionSidebar(QStringLiteral("torrents"), this);
    m_addFileAction = bar->add("ListAdd.ico", tr("Add Torrent…"), this, &TorrentPanel::promptAddTorrentFiles);
    m_addMagnetAction = bar->add("DirectDownload.ico", tr("Add Magnet Link…"));
    // Queued, also in the Tools menu: see UsenetPanel's Add NZB from URL
    connect(m_addMagnetAction, &QAction::triggered, this, [this] { promptAddMagnets(); }, Qt::QueuedConnection);
    bar->addSeparator();
    m_pauseAction = bar->add("Pause.ico", tr("&Pause"), this, [this] { sendForSelection(IpcMsgType::PauseTorrent); });
    m_resumeAction = bar->add("Start.ico", tr("&Resume"), this, [this] { sendForSelection(IpcMsgType::ResumeTorrent); });
    m_removeAction = bar->add("ListRemove.ico", tr("Remove…"), this, &TorrentPanel::onRemove);
    bar->addSeparator();
    m_openFolderAction = bar->add("FolderOpen.ico", tr("Open Folder"), this, &TorrentPanel::onOpenFolder);
    m_previewAction = bar->add("Preview.ico", tr("Pre&view"), this, &TorrentPanel::onPreview);
    m_detailsAction = bar->add("FileInfo.ico", tr("Details…"), this, [this] {
        const QStringList ids = selectedIds();
        if (!ids.isEmpty())
            showDetails(ids.first());
    });
    m_copyMagnetAction = bar->add("Copy.ico", tr("Copy Magnet Link"), this, &TorrentPanel::onCopyMagnet);
    bar->addSeparator();
    m_categoryAction = bar->add("Category.ico", CategoryTabBar::assignMenuText(), this, [this] {
        if (const QStringList ids = selectedIds(); !ids.isEmpty())
            m_categoryTabBar->popupAssignMenu([this, ids](int category) { sendSetCategory(ids, category); });
    });
    m_recheckAction = bar->add("HardDisk.ico", tr("Force Recheck"), this,
                               [this] { sendForSelection(IpcMsgType::RecheckTorrent); });
    m_reannounceAction = bar->add("ServersUpdate.ico", tr("Force Reannounce"), this,
                                  [this] { sendForSelection(IpcMsgType::ReannounceTorrent); });
}

void TorrentPanel::onConnectToggle()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    IpcMessage msg(IpcMsgType::SetBtConnected);
    msg.append(!m_status.value(QStringLiteral("connected")).toBool(true));
    msg.append(true);   // off stays off when eD2K, Kad or ed3k connect
    m_ipc->sendRequest(std::move(msg), [self = QPointer<TorrentPanel>(this)](const IpcMessage&) {
        if (self)
            self->requestStatus();
    });
}

void TorrentPanel::updateConnectAction()
{
    const bool on = engineRunning() && m_status.value(QStringLiteral("connected")).toBool(true);
    m_sidebar->setConnectState(on ? ActionSidebar::ConnectState::Disconnect : ActionSidebar::ConnectState::Connect,
                               on ? tr("Disconnect DHT and Trackers") : tr("Connect DHT and Trackers"));
    m_connectAction->setEnabled(engineRunning() && m_ipc && m_ipc->isConnected());
    m_sidebar->applyExtControls();   // the core's prefs come after the bar was built
}

QWidget* TorrentPanel::createFilterBar()
{
    QStringList names;
    for (int f = 0; f < TorrentFilterProxy::FilterCount; ++f)
        names << TorrentFilterProxy::filterName(static_cast<TorrentFilterProxy::Filter>(f));
    m_filterBar = new StatusFilterBar(names, theUiState.torrentFilter(), this);
    m_filterBar->setRowOn(theUiState.showTorrentStatusFilter());   // before connect: no proxy yet
    connect(m_filterBar, &StatusFilterBar::filterChanged, this, &TorrentPanel::setFilter);
    return m_filterBar;
}

void TorrentPanel::setFilter(int filter)
{
    m_proxy->setFilter(static_cast<TorrentFilterProxy::Filter>(
        std::clamp(filter, 0, int(TorrentFilterProxy::FilterCount) - 1)));
    theUiState.setTorrentFilter(m_filterBar->current());
    updateSummary();
    onSelectionChanged();
}

void TorrentPanel::updateFilterCounts()
{
    std::array<int, TorrentFilterProxy::FilterCount> counts{};
    for (int i = 0; i < m_model->count(); ++i) {
        const TorrentRow* r = m_model->rowAt(i);
        // the selected category tab's torrents only
        if (!r || !m_proxy->inCategory(*r))
            continue;
        for (int f = 0; f < TorrentFilterProxy::FilterCount; ++f)
            if (TorrentFilterProxy::matches(*r, static_cast<TorrentFilterProxy::Filter>(f)))
                ++counts[static_cast<std::size_t>(f)];
    }
    m_filterBar->setCounts(counts);
}

void TorrentPanel::onSelectionChanged()
{
    updateActions();
    // the pane follows the current row; with several selected and none current, the first
    QString id;
    const QModelIndex current = m_view->selectionModel()->currentIndex();
    if (current.isValid() && m_view->selectionModel()->isRowSelected(current.row(), current.parent()))
        id = m_model->idOf(m_proxy->mapToSource(current));
    if (id.isEmpty()) {
        const QStringList ids = selectedIds();
        id = ids.isEmpty() ? QString() : ids.first();
    }
    m_pane->setTorrentId(id);
}

void TorrentPanel::updateActions()
{
    const QStringList ids = selectedIds();
    const bool any = !ids.isEmpty();
    const bool running = engineRunning();
    const bool connected = m_ipc && m_ipc->isConnected();

    bool canPause = false;
    bool canResume = false;
    bool hasMagnet = false;
    bool hasMetadata = false;
    for (const QString& id : ids) {
        const TorrentRow* row = m_model->findById(id);
        if (!row)
            continue;
        (row->paused ? canResume : canPause) = true;
        hasMagnet = hasMagnet || !row->hashV1.isEmpty();
        hasMetadata = hasMetadata || row->hasMetadata;
    }

    m_addFileAction->setEnabled(connected);
    m_addMagnetAction->setEnabled(connected);
    m_pauseAction->setEnabled(running && canPause);
    m_resumeAction->setEnabled(running && canResume);
    m_removeAction->setEnabled(running && any);
    m_recheckAction->setEnabled(running && any);
    m_reannounceAction->setEnabled(running && any);
    m_editTrackersAction->setEnabled(running && any);
    m_optionsAction->setEnabled(running && any);
    m_moveAction->setEnabled(running && any);
    m_locateAction->setEnabled(running && any);
    m_openFolderAction->setEnabled(any);
    const TorrentRow* one = ids.size() == 1 ? m_model->findById(ids.first()) : nullptr;
    // a folder has nothing of its own to play
    const bool folder = std::ranges::any_of(m_view->selectionModel()->selectedRows(), [this](const QModelIndex& index) {
        return index.parent().isValid() && !m_model->fileAt(m_proxy->mapToSource(index));
    });
    m_previewAction->setEnabled(running && one && one->hasMetadata && !folder);
    m_renameAction->setEnabled(running && one && one->hasMetadata);
    m_copyMagnetAction->setEnabled(hasMagnet);
    m_saveTorrentAction->setEnabled(running && hasMetadata);
    m_detailsAction->setEnabled(running && any);
    m_categoryAction->setEnabled(running && any);
    updateConnectAction();
}

void TorrentPanel::updateSummary()
{
    updateFilterCounts();
    updateCategoryTabInfo();
    const bool connected = m_ipc && m_ipc->isConnected();
    const bool available = m_status.value(QStringLiteral("available")).toBool(true);
    const bool running = engineRunning();

    QString notice;
    if (!connected) {
        m_summary->setText(tr("Not connected to the eMule core."));
    } else if (!m_statusKnown) {
        m_summary->setText(tr("Asking the core for the BitTorrent state…"));
    } else if (!available) {
        notice = tr("This eMule core was built without BitTorrent support.");
        m_summary->setText(notice);
    } else if (!running) {
        notice = tr("BitTorrent is off — enable it in Options.");
        m_summary->setText(notice);
    } else {
        // Rates summed from the rows: they move with every push, the status does not
        int active = 0;
        qint64 down = 0;
        qint64 up = 0;
        for (int i = 0; i < m_model->count(); ++i) {
            const TorrentRow* r = m_model->rowAt(i);
            if (!r)
                continue;
            if (torrentStateActive(r->state))
                ++active;
            down += r->rateDown;
            up += r->rateUp;
        }
        const qint64 port = m_status.value(QStringLiteral("listenPort")).toInteger();
        const bool listening = m_status.value(QStringLiteral("listening")).toBool();
        // ext controls: v4 / v6 apart (one DHT per listen socket family)
        const QString dht = thePrefs.showExtControls()
            ? tr("%1 v4 / %2 v6")
                  .arg(argStr(m_status.value(QStringLiteral("dhtNodesV4")).toInteger()),
                       argStr(m_status.value(QStringLiteral("dhtNodesV6")).toInteger()))
            : QString::number(m_status.value(QStringLiteral("dhtNodes")).toInteger());
        QString summary =
            tr("%n torrent(s), %1 active — Down: %2, Up: %3 — DHT: %4 nodes — Port %5 %6", nullptr,
               m_model->count())
                .arg(active)
                .arg(formatByteRate(down), formatByteRate(up))
                .arg(dht)
                .arg(port)
                .arg(listening ? tr("(listening)") : tr("(not listening)"));
        if (!m_status.value(QStringLiteral("connected")).toBool(true))
            summary += QStringLiteral(" — ") + tr("Disconnected: DHT and trackers paused");
        m_summary->setText(summary);
        if (m_model->count() == 0)
            notice = tr("No torrents. Use \"Add Torrent…\" or \"Add Magnet Link…\" to start one.");
        else if (m_proxy->rowCount() == 0)
            notice = tr("No torrents match this filter.");
    }

    m_optionsButton->setVisible(connected && m_statusKnown && available && !running);
    // Drawn centred in the empty list by AbstractListView
    m_view->setProperty("emptyNotice", notice);
    m_view->viewport()->update();
}

void TorrentPanel::fetchFiles(const QString& id)
{
    if (id.isEmpty() || !m_ipc || !m_ipc->isConnected())
        return;
    IpcMessage msg(IpcMsgType::GetTorrentDetails);
    msg.append(id);
    m_ipc->sendPoll(this, std::move(msg), [this, id](const IpcMessage& resp) {
        if (!resp.isValid() || !resp.fieldBool(0))
            return;
        m_model->setFiles(id, resp.fieldMap(1).value(QStringLiteral("files")).toArray());
    });
}

void TorrentPanel::setFilePriority(int priority)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    // One request per torrent with its whole priority list
    QHash<QString, QList<int>> changed;
    for (const QModelIndex& index : m_view->selectionModel()->selectedRows()) {
        const QModelIndex src = m_proxy->mapToSource(index);
        const QList<int> files = m_model->filesUnder(src);
        if (files.isEmpty())
            continue;
        const QString id = m_model->idOf(src);
        auto it = changed.find(id);
        if (it == changed.end())
            it = changed.insert(id, m_model->priorities(id));
        for (const int file : files)
            if (file >= 0 && file < it->size())
                (*it)[file] = priority;
    }
    for (auto it = changed.cbegin(); it != changed.cend(); ++it) {
        QCborArray arr;
        for (const int p : it.value())
            arr.append(p);
        IpcMessage msg(IpcMsgType::SetTorrentFilePriorities);
        msg.append(it.key());
        msg.append(arr);
        const QString id = it.key();
        m_ipc->sendRequest(std::move(msg), [this, id](const IpcMessage& resp) {
            if (resp.isValid() && !resp.fieldBool(0))
                StatusBarNotifier::post(tr("Could not change the file priorities."));
            fetchFiles(id);
            m_poller->refreshNow();
        });
    }
}

bool TorrentPanel::takesDrop(const QMimeData* mime) const
{
    // ed3k folders: the main window's
    if (!gui::ed3kFolderDropFiles(mime).isEmpty())
        return false;
    // collections alone and link shortcuts too; a collection among other files may become a torrent
    if (const auto collections = gui::collectionDropFiles(mime); !collections.isEmpty() && collections.size() == mime->urls().size())
        return false;
    if (!gui::linkDropLinks(mime).isEmpty())
        return false;
    return !gui::torrentDropFiles(mime).isEmpty() || TorrentCreatorDialog::acceptsDrop(m_ipc, mime);
}

// ---------------------------------------------------------------------------
// Private — categories
// ---------------------------------------------------------------------------

void TorrentPanel::populateCategoryMenu(QMenu* menu, int index)
{
    if (!menu)
        return;
    m_categoryTabBar->addViewFilterMenu(menu, index);
    menu->addSeparator();

    // No Stop, no Resume next: those are eD2K's (sources, a4af priority)
    const bool running = engineRunning();
    menu->addAction(menuIcon("Pause.ico"), tr("&Pause"), this,
                    [this, index] { sendForIds(idsInCategory(index), IpcMsgType::PauseTorrent); })
        ->setEnabled(running);
    menu->addAction(menuIcon("Start.ico"), tr("&Resume"), this,
                    [this, index] { sendForIds(idsInCategory(index), IpcMsgType::ResumeTorrent); })
        ->setEnabled(running);
    menu->addAction(menuIcon("Delete.ico"), tr("Remove…"), this, [this, index] {
        const QStringList ids = idsInCategory(index);
        if (ids.isEmpty() || !m_ipc || !m_ipc->isConnected())
            return;
        // asked as the list's Remove: the files stay unless ticked
        QMessageBox box(QMessageBox::Question, tr("Remove Torrents"),
                        tr("Remove %n torrent(s) of \"%1\" from the list?", nullptr, int(ids.size()))
                            .arg(m_categoryTabBar->categoryTitle(index)),
                        QMessageBox::Yes | QMessageBox::No, this);
        box.setDefaultButton(QMessageBox::No);
        auto* deleteFiles = new QCheckBox(tr("Also delete the downloaded files"), &box);
        box.setCheckBox(deleteFiles);
        if (box.exec() != QMessageBox::Yes)
            return;
        const bool del = deleteFiles->isChecked();
        for (const QString& id : ids) {
            IpcMessage msg(IpcMsgType::RemoveTorrent);
            msg.append(id);
            msg.append(del);
            m_ipc->sendRequest(std::move(msg));
        }
        m_poller->refreshNow();
    })->setEnabled(running);
}

void TorrentPanel::updateCategoryTabInfo()
{
    // as Transfers ("Show download info on category tabs")
    if (!thePrefs.showCatTabInfos()) {
        m_categoryTabBar->setTabInfo({});
        return;
    }
    QStringList info;
    const int count = int(m_categoryTabBar->categories().size());
    for (int cat = 0; cat < count; ++cat) {
        const int downloading = m_proxy->rowsShownIn(
            cat, [](const CategoryRowFacts& row) { return row.state == CategoryRowFacts::Transferring; });
        info << QStringLiteral("%1/%2").arg(downloading).arg(m_proxy->rowsShownIn(cat));
    }
    m_categoryTabBar->setTabInfo(info);
}

void TorrentPanel::sendSetCategory(const QStringList& ids, int category)
{
    if (ids.isEmpty() || !m_ipc || !m_ipc->isConnected())
        return;
    IpcMessage msg(IpcMsgType::SetTorrentCategory);
    msg.append(QCborArray::fromStringList(ids));
    msg.append(qint64(category));
    m_ipc->sendRequest(std::move(msg), [self = QPointer<TorrentPanel>(this)](const IpcMessage& resp) {
        if (resp.isValid() && resp.type() == IpcMsgType::Error)
            StatusBarNotifier::post(tr("BitTorrent: %1").arg(resp.fieldString(1)), 5000);
        // the rows are pushed; this makes them leave the tab while the user looks
        if (self)
            self->m_poller->refreshNow();
    });
}

QStringList TorrentPanel::idsInCategory(int category) const
{
    QStringList ids;
    const auto& categories = m_categoryTabBar->categories();
    for (int i = 0; i < m_model->count(); ++i)
        if (const TorrentRow* r = m_model->rowAt(i);
            r && categoryShowsRow(categories, category, TorrentFilterProxy::factsOf(*r)))
            ids << r->id;
    return ids;
}

void TorrentPanel::sendForIds(const QStringList& ids, IpcMsgType type)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    for (const QString& id : ids) {
        IpcMessage msg(type);
        msg.append(id);
        m_ipc->sendRequest(std::move(msg), [](const IpcMessage& resp) {
            if (resp.isValid() && resp.type() == IpcMsgType::Error)
                StatusBarNotifier::post(tr("BitTorrent: %1").arg(resp.fieldString(1)), 5000);
        });
    }
    m_poller->refreshNow();
}

QStringList TorrentPanel::categoryChoices() const
{
    QStringList names;
    const int count = int(m_categoryTabBar->categories().size());
    for (int i = 0; i < count; ++i)
        names.append(m_categoryTabBar->categoryTitle(i));
    return names;
}

int TorrentPanel::currentCategory() const
{
    return m_categoryTabBar->currentCategory();
}

} // namespace eMule
