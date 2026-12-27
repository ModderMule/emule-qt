#include "pch.h"
#include "panels/ServerPanel.h"
#include "utils/Appearance.h"

#include "app/IpcClient.h"
#include "controls/LocalTextBrowser.h"
#include "utils/Clipboard.h"
#include "utils/CountryFlags.h"
#include "utils/MetaResultActions.h"
#include "core/app/AppConfig.h"
#include "controls/AbstractListView.h"
#include "controls/SortableItems.h"
#include "controls/LogWidget.h"
#include "utils/RichTextCopy.h"
#include "utils/TextLinks.h"
#include "controls/ServerListModel.h"
#include "dialogs/FindInListDialog.h"
#include "dialogs/NetworkInfoDialog.h"
#include "dialogs/VpnPromo.h"

#include "app/UiState.h"
#include "utils/Ed2kLinkImporter.h"
#include "utils/ListActivation.h"
#include "utils/MenuUtils.h"
#include "utils/PanelLayout.h"
#include "utils/PanelPoller.h"
#include "utils/StatusBarNotifier.h"
#include "IpcMessage.h"
#include "net/HttpFileDownload.h"
#include "prefs/Preferences.h"
#include "server/Server.h"   // ServerPriority, Address

#include "protocol/ED2KLink.h"
#include "app/SkinIcons.h"
#include "utils/ArgStr.h"

#include <QPointer>
#include <QActionGroup>
#include <QApplication>
#include <QCborArray>
#include <QCborMap>
#include <QClipboard>
#include <QComboBox>
#include <QDataStream>
#include <QFont>
#include <QFrame>
#include <QHostAddress>
#include <QHostInfo>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QGuiApplication>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QScrollArea>
#include <QScrollBar>
#include <QTextBrowser>
#include <QTextCursor>
#include <QUrl>
#include <QSortFilterProxyModel>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSplitter>
#include <QPainter>
#include <QStyleOptionTab>
#include <QTabBar>
#include <QStyle>
#include <QTimer>
#include <QTreeView>
#include <QVBoxLayout>

#include <algorithm>
#include <memory>

namespace eMule {

namespace {

/// One tab drawn unselected by the style: a section title that looks like the log tabs
class TabTitle : public QWidget {
public:
    TabTitle(const QIcon& icon, const QString& text, QWidget* parent = nullptr)
        : QWidget(parent), m_icon(icon), m_text(text)
    {
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    }

    [[nodiscard]] QSize sizeHint() const override
    {
        const QStyleOptionTab opt = option();
        // as QTabBar::tabSizeHint
        const int iconW = opt.iconSize.width() + 4;
        const QSize contents(fontMetrics().size(Qt::TextShowMnemonic, m_text).width() + iconW
                                 + style()->pixelMetric(QStyle::PM_TabBarTabHSpace, &opt, this),
                             std::max(opt.iconSize.height(), fontMetrics().height())
                                 + style()->pixelMetric(QStyle::PM_TabBarTabVSpace, &opt, this));
        return style()->sizeFromContents(QStyle::CT_TabBarTab, &opt, contents, this);
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        const QStyleOptionTab opt = option();
        style()->drawControl(QStyle::CE_TabBarTab, &opt, &painter, this);
    }

private:
    [[nodiscard]] QStyleOptionTab option() const
    {
        QStyleOptionTab opt;
        opt.initFrom(this);
        opt.state &= ~(QStyle::State_HasFocus | QStyle::State_MouseOver);   // never State_Selected
        opt.rect = rect();
        opt.shape = QTabBar::RoundedNorth;
        opt.position = QStyleOptionTab::OnlyOneTab;
        opt.text = m_text;
        opt.icon = m_icon;
        const int extent = style()->pixelMetric(QStyle::PM_TabBarIconSize, nullptr, this);
        opt.iconSize = QSize(extent, extent);
        return opt;
    }

    QIcon m_icon;
    QString m_text;
};

} // namespace

ServerPanel::ServerPanel(QWidget* parent)
    : QWidget(parent)
{
    setupUi();

    m_poller = new PanelPoller(this, [this] { onRefreshTimer(); });
    m_poller->setInterval(5000);
    m_poller->setEnabled(true);
}

ServerPanel::~ServerPanel() = default;

void ServerPanel::setIpcClient(IpcClient* client)
{
    m_ipc = client;

    if (m_ipc) {
        // Request server list when IPC connects
        connect(m_ipc, &IpcClient::connected, this, &ServerPanel::requestServerList);
        connect(m_ipc, &IpcClient::connected, this, &ServerPanel::requestKadStatus);
        connect(m_ipc, &IpcClient::connected, this, &ServerPanel::requestServerState);
        connect(m_ipc, &IpcClient::connected, this, &ServerPanel::requestNetworkInfo);

        // Refresh server list and button on server state changes
        connect(m_ipc, &IpcClient::serverStateChanged,
                this, [this](const Ipc::IpcMessage& msg) {
            requestServerList();
            const QCborMap info = msg.fieldMap(0);
            m_ed2kConnected  = info.value(QStringLiteral("connected")).toBool();
            m_ed2kConnecting = info.value(QStringLiteral("connecting")).toBool();
            m_ed2kFirewalled = info.value(QStringLiteral("firewalled")).toBool();
            m_ed2kLowID      = info.value(QStringLiteral("lowID")).toBool();
            m_ed2kClientID   = static_cast<uint32_t>(info.value(QStringLiteral("clientID")).toInteger());
            m_ed2kServerName = info.value(QStringLiteral("serverName")).toString();
            m_ed2kPublicIP   = static_cast<uint32_t>(info.value(QStringLiteral("publicIP")).toInteger());
            m_ed2kPublicCC   = info.value(QStringLiteral("publicIPCC")).toString();
            m_ed2kObfuscated = info.value(QStringLiteral("obfuscated")).toBool();
            m_ed2kServerDesc    = info.value(QStringLiteral("serverDescription")).toString();
            m_ed2kServerAddr    = info.value(QStringLiteral("serverAddress")).toString();
            m_ed2kServerPort    = static_cast<uint16_t>(info.value(QStringLiteral("serverPort")).toInteger());
            m_ed2kServerVersion = info.value(QStringLiteral("serverVersion")).toString();
            m_ed2kServerUsers   = static_cast<uint32_t>(info.value(QStringLiteral("serverUsers")).toInteger());
            m_ed2kServerFiles   = static_cast<uint32_t>(info.value(QStringLiteral("serverFiles")).toInteger());
            updateConnectButton(m_ed2kConnected, m_ed2kConnecting);
            // Highlight connected server in blue
            auto serverId = static_cast<uint32_t>(info.value(QStringLiteral("serverId")).toInteger());
            m_serverListModel->setConnectedServer(serverId);
            refreshMyInfo();
        });

        // Track Kad status from push events
        connect(m_ipc, &IpcClient::kadUpdated,
                this, [this](const Ipc::IpcMessage& msg) {
            const QCborMap info = msg.fieldMap(0);
            m_kadRunning    = info.value(QStringLiteral("running")).toBool();
            m_kadConnected  = info.value(QStringLiteral("connected")).toBool();
            m_kadFirewalled = info.value(QStringLiteral("firewalled")).toBool();
            m_kadUdpFirewalled = info.value(QStringLiteral("udpFirewalled")).toBool();
            m_kadUdpVerified   = info.value(QStringLiteral("udpVerified")).toBool();
            m_kadIP         = static_cast<uint32_t>(info.value(QStringLiteral("ip")).toInteger());
            m_kadCC         = info.value(QStringLiteral("ipCC")).toString();
            m_kadId         = static_cast<uint32_t>(info.value(QStringLiteral("id")).toInteger());
            m_kadInternPort = static_cast<uint16_t>(info.value(QStringLiteral("internPort")).toInteger());
            m_kadExternPort = static_cast<uint16_t>(info.value(QStringLiteral("externPort")).toInteger());
            m_kadUsers      = static_cast<uint32_t>(info.value(QStringLiteral("users")).toInteger());
            m_kadUsersExp   = static_cast<uint32_t>(info.value(QStringLiteral("usersExperimental")).toInteger());
            m_kadFiles      = static_cast<uint32_t>(info.value(QStringLiteral("files")).toInteger());
            refreshMyInfo();
        });

        // Daemon gone: nothing is connected any more, and no push will say so
        connect(m_ipc, &IpcClient::disconnected, this, &ServerPanel::resetConnectionState);

        // If already connected, request immediately
        if (m_ipc->isConnected()) {
            requestServerList();
            requestKadStatus();
            requestServerState();
            requestNetworkInfo();
        }
    }
}

// ---------------------------------------------------------------------------
// Slots
// ---------------------------------------------------------------------------

void ServerPanel::onConnectClicked()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    // From the state, not the translated label (MFC ServerWnd.cpp:699-709). Optimistic
    // until the next status update, so a second click cancels instead of re-connecting.
    if (m_ed2kConnected || m_ed2kConnecting) {
        Ipc::IpcMessage req(Ipc::IpcMsgType::DisconnectFromServer);
        m_ipc->sendRequest(std::move(req));
        m_ed2kConnected = false;
        m_ed2kConnecting = false;
    } else {
        Ipc::IpcMessage req(Ipc::IpcMsgType::ConnectToServer);
        m_ipc->sendRequest(std::move(req));
        m_ed2kConnecting = true;
    }
    updateConnectButton(m_ed2kConnected, m_ed2kConnecting);
}

void ServerPanel::onAddServerClicked()
{
    const QString ip = m_newServerIp->text().trimmed();
    const uint16_t port = m_newServerPort->text().trimmed().toUShort();
    const QString name = m_newServerName->text().trimmed();

    if (ip.isEmpty() || port == 0)
        return;

    if (!m_ipc || !m_ipc->isConnected())
        return;

    // The daemon classifies without resolving: a hostname is stored as a dynIP and
    // re-resolved on every connect (A then AAAA), so an AAAA-only host works and
    // nothing blocks the GUI thread. Accepts an IPv6 literal, bracketed or bare.
    sendAddServer(ip, port, name, QString(), [this, ip, port](bool added, const QString& rejected) {
        if (!rejected.isEmpty()) {
            // Inputs stay so the address can be fixed; the daemon already logged it.
            StatusBarNotifier::post(rejected);
            return;
        }
        if (added) {
            m_newServerIp->clear();
            m_newServerPort->setText(QStringLiteral("4661")); // default port, not translatable
            m_newServerName->clear();
            // Row arrives with the refresh
            m_selectAfterRefresh = {{ip, port}};
            requestServerList();
        } else {
            // Duplicate: show the row that is already there
            selectServers({{ip, port}});
        }
    });
}

void ServerPanel::onUpdateServerMetClicked()
{
    const QString typed = m_updateUrlCombo->currentText().trimmed();
    if (typed.isEmpty()) {
        // MFC: an empty field tries the list in order until one downloads
        QStringList urls = thePrefs.serverListURLs();
        const QString first = urls.takeFirst();   // never empty
        updateServerMetFromUrls(first, urls);
        return;
    }
    if (Preferences::badWebUrl({typed}).isEmpty())
        rememberServerListUrl(typed);
    updateServerMetFromUrl(typed);
}

void ServerPanel::updateServerMetFromUrl(const QString& urlStr)
{
    updateServerMetFromUrls(urlStr, {});
}

void ServerPanel::updateServerMetFromUrls(const QString& urlStr, QStringList fallbacks)
{
    const QUrl url(urlStr);
    if (!url.isValid() || url.scheme().isEmpty()) {
        m_logWidget->appendServerInfo(tr("Invalid URL: %1").arg(urlStr));
        return;
    }

    m_updateBtn->setEnabled(false);
    m_logWidget->appendServerInfo(tr("Downloading server.met from %1 ...").arg(urlStr));

    // Several server.met mirrors serve the file gzipped; a plain one passes through.
    eMule::HttpFileDownload::Options opts;
    opts.preferredNames = {QStringLiteral("server.met")};

    eMule::HttpFileDownload::fetch(this, url, opts,
        [this, fallbacks = std::move(fallbacks)](const eMule::HttpFileDownload::Result& r) mutable {
            m_updateBtn->setEnabled(true);

            const QByteArray& data = r.data;
            const QString& entryName = r.entryName;
            const auto tryNext = [this, &fallbacks] {
                if (fallbacks.isEmpty())
                    return;
                const QString next = fallbacks.takeFirst();
                updateServerMetFromUrls(next, std::move(fallbacks));
            };
            if (!r.ok) {
                m_logWidget->appendServerInfo(
                    tr("Failed to download server.met: %1").arg(r.error));
                tryNext();
                return;
            }
            if (data.isEmpty()) {
                m_logWidget->appendServerInfo(tr("Downloaded empty server.met file."));
                tryNext();
                return;
            }

            m_logWidget->appendServerInfo(
                entryName.isEmpty()
                    ? tr("Downloaded server.met (%1 bytes). Parsing...").arg(data.size())
                    : tr("Downloaded server.met, unpacked \"%1\" (%2 bytes). Parsing...")
                          .arg(argStr(entryName), argStr(data.size())));

            parseAndAddServersFromMet(data);
        });
}

void ServerPanel::refreshUpdateUrl()
{
    // not while the user is typing a URL in it
    if (!m_updateUrlCombo || m_updateUrlCombo->hasFocus())
        return;
    const QStringList urls = thePrefs.serverListURLs();
    QStringList shown;
    for (int i = 0; i < m_updateUrlCombo->count(); ++i)
        shown << m_updateUrlCombo->itemText(i);
    if (shown == urls)
        return;
    const QString current = m_updateUrlCombo->currentText().trimmed();
    const QSignalBlocker block(m_updateUrlCombo);
    m_updateUrlCombo->clear();
    m_updateUrlCombo->addItems(urls);
    const int keep = urls.indexOf(current);
    m_updateUrlCombo->setCurrentIndex(keep >= 0 ? keep : 0);
    m_updateUrlCombo->lineEdit()->setCursorPosition(0);   // a long URL otherwise shows its tail
}

void ServerPanel::applyDisplayOptions()
{
    if (m_serverListModel)
        m_serverListModel->refreshEmphasis();
}

void ServerPanel::onRefreshTimer()
{
    if (m_ipc && m_ipc->isConnected()) {
        requestServerList();
        requestNetworkInfo();
    }
    refreshMyInfo();
}

void ServerPanel::updateConnectButton(bool connected, bool connecting)
{
    // MFC ServerWnd.cpp:699-709. Both non-Connect labels send a disconnect.
    if (connected)
        m_connectBtn->setText(tr("Disconnect"));
    else if (connecting)
        m_connectBtn->setText(tr("Cancel"));
    else
        m_connectBtn->setText(tr("Connect"));
}

void ServerPanel::onServerDoubleClicked(const QModelIndex& index)
{
    // Map proxy index to source model index
    auto* proxy = qobject_cast<QSortFilterProxyModel*>(m_serverListView->model());
    const QModelIndex srcIndex = proxy ? proxy->mapToSource(index) : index;

    const auto* row = m_serverListModel->rowAt(srcIndex.row());
    // numericIp is 0 for an IPv6 server, so identity rests on addr.
    if (!row || (row->numericIp == 0 && row->addr.isEmpty()))
        return;

    connectToRow(*row);   // a copy: the row may not outlive the call
}

void ServerPanel::onServerContextMenu(const QPoint& pos)
{
    auto* proxy = qobject_cast<QSortFilterProxyModel*>(m_serverListView->model());
    if (!proxy)
        return;

    // Determine which row (if any) was clicked
    const QModelIndex proxyIdx = m_serverListView->indexAt(pos);
    const QModelIndex srcIdx = proxyIdx.isValid() && proxy
                                   ? proxy->mapToSource(proxyIdx)
                                   : QModelIndex();
    const ServerRow* row = srcIdx.isValid()
                               ? m_serverListModel->rowAt(srcIdx.row())
                               : nullptr;

    const bool hasSelection = (row != nullptr);
    const bool hasItems = (m_serverListModel->rowCount() > 0);
    // Remove/Copy act on every selected row (MFC GetFirstSelectedItemPosition loops)
    const bool anySelected = m_serverListView->selectionModel()
                             && m_serverListView->selectionModel()->hasSelection();
    // Priority/static/enable act on the whole selection too (#240)
    bool anyStatic = false;
    bool anyNonStatic = false;
    bool anyDisabled = false;
    int commonPrio = -1;   // ServerPriority wire value; -1 when mixed
    bool firstRow = true;
    if (anySelected) {
        for (const QModelIndex& idx : m_serverListView->selectionModel()->selectedRows()) {
            const ServerRow* r = m_serverListModel->rowAt(proxy->mapToSource(idx).row());
            if (!r)
                continue;
            (r->isStatic ? anyStatic : anyNonStatic) = true;
            anyDisabled = anyDisabled || r->disabled;
            if (firstRow)
                commonPrio = r->preferenceValue;
            else if (commonPrio != r->preferenceValue)
                commonPrio = -1;
            firstRow = false;
        }
    }

    // Build menu fresh each time
    if (!m_serverMenu)
        m_serverMenu = new QMenu(this);
    else
        m_serverMenu->clear();

    // The only panel with a fallback: with original icons off it shows the
    // platform's own rather than nothing. style() is the widget's, not
    // QApplication's, which is why this stays a lambda over the shared helper.
    auto ico = [this](const char* res, QStyle::StandardPixmap sp) -> QIcon {
        const QIcon icon = menuIcon(res);
        return icon.isNull() ? style()->standardIcon(sp) : icon;
    };

    // -- Connect To -----------------------------------------------------------
    auto* connectAction = showListKey(m_serverMenu->addAction(tr("Connect To")), ListKey::Activate);
    connectAction->setIcon(ico("ConnectDo.ico", QStyle::SP_MediaPlay));
    connectAction->setEnabled(hasSelection);
    if (hasSelection) {
        connect(connectAction, &QAction::triggered, this, [this, r = *row] { connectToRow(r); });
    }

    // -- Connect to ed3k: the index node of this server, beside an eD2K only server ---
    if (hasSelection && offersIndexNode(*row)) {
        auto* ed3kAction = m_serverMenu->addAction(tr("Connect to ed3k"));
        ed3kAction->setIcon(ico("Ed3k.ico", QStyle::SP_MediaPlay));
        ed3kAction->setEnabled(!m_serverListModel->isIndexNodeConnected(*row));
        connect(ed3kAction, &QAction::triggered, this,
                [this, ip = row->numericIp, addr = row->addr, port = row->port] { connectToIndexNode(ip, addr, port); });
    }

    // -- Disconnect: the connected server, or one naming an ed3k index node ------
    // (that index node is dropped from ed3k without a restart)
    auto* disconnectAction = m_serverMenu->addAction(tr("Disconnect"));
    disconnectAction->setIcon(ico("ConnectDrop.ico", QStyle::SP_MediaStop));
    disconnectAction->setEnabled(hasSelection
                                 && ((row->serverId != 0 && row->serverId == m_serverListModel->connectedServer())
                                     || !row->ed3kLink.isEmpty()));
    if (disconnectAction->isEnabled()) {
        const uint32_t ip = row->numericIp;
        const QString addr = row->addr;
        const uint16_t port = row->port;
        connect(disconnectAction, &QAction::triggered, this, [this, ip, addr, port]() {
            disconnectFromServer(ip, addr, port);
        });
    }

    // -- Priority submenu -----------------------------------------------------
    auto* prioMenu = m_serverMenu->addMenu(tr("Priority"));
    prioMenu->setIcon(ico("Priority.ico", QStyle::SP_ArrowRight));
    prioMenu->setEnabled(anySelected);
    // Advanced mode only
    prioMenu->menuAction()->setVisible(thePrefs.showExtControls());

    auto* prioGroup = new QActionGroup(prioMenu);
    prioGroup->setExclusive(true);

    auto* prioLow = prioMenu->addAction(tr("Low"));
    auto* prioNormal = prioMenu->addAction(tr("Normal"));
    auto* prioHigh = prioMenu->addAction(tr("High"));

    prioLow->setCheckable(true);
    prioNormal->setCheckable(true);
    prioHigh->setCheckable(true);
    prioGroup->addAction(prioLow);
    prioGroup->addAction(prioNormal);
    prioGroup->addAction(prioHigh);

    if (anySelected) {
        // Wire value, not the translated name; mixed selection: no check mark
        if (commonPrio == static_cast<int>(ServerPriority::Low))
            prioLow->setChecked(true);
        else if (commonPrio == static_cast<int>(ServerPriority::High))
            prioHigh->setChecked(true);
        else if (commonPrio == static_cast<int>(ServerPriority::Normal))
            prioNormal->setChecked(true);

        auto setPriority = [this](ServerPriority prio) {
            sendToSelectedServers(Ipc::IpcMsgType::SetServerPriority,
                                  QCborValue(static_cast<qint64>(prio)));
        };

        connect(prioLow, &QAction::triggered, this, [setPriority]() {
            setPriority(ServerPriority::Low);
        });
        connect(prioNormal, &QAction::triggered, this, [setPriority]() {
            setPriority(ServerPriority::Normal);
        });
        connect(prioHigh, &QAction::triggered, this, [setPriority]() {
            setPriority(ServerPriority::High);
        });
    }

    m_serverMenu->addSeparator();

    // -- Move Up / Move Down (manual server order, #24) -----------------------
    // Only offered when the user opted into a manual order; each move swaps the
    // selected server with its neighbour in the daemon's list order and pushes the
    // new full order to the daemon (SetServerOrder), which persists it.
    if (thePrefs.useUserSortedServerList()) {
        // Entries carry both the numeric IP and the literal address; the latter is what
        // identifies an IPv6 server, whose numeric form is always 0.
        struct OrderEntry { uint32_t ip; QString addr; uint16_t port; };
        auto moveServer = [this](const QString& selAddr, uint32_t ip, uint16_t port, bool up) {
            std::vector<OrderEntry> order;
            order.reserve(static_cast<size_t>(m_serverListModel->rowCount()));
            int sel = -1;
            for (int i = 0; i < m_serverListModel->rowCount(); ++i) {
                const ServerRow* r = m_serverListModel->rowAt(i);
                if (!r)
                    continue;
                const bool isSel = selAddr.isEmpty() ? (r->numericIp == ip && r->port == port)
                                                     : (r->addr == selAddr && r->port == port);
                if (isSel)
                    sel = static_cast<int>(order.size());
                order.push_back({r->numericIp, r->addr, r->port});
            }
            if (sel < 0)
                return;
            showDaemonOrder();   // a column sort would hide the move
            const int other = up ? sel - 1 : sel + 1;
            if (other < 0 || other >= static_cast<int>(order.size()))
                return;
            std::swap(order[static_cast<size_t>(sel)], order[static_cast<size_t>(other)]);

            if (m_ipc && m_ipc->isConnected()) {
                QCborArray arr;
                for (const auto& e : order) {
                    QCborArray pair;
                    pair.append(static_cast<qint64>(e.ip));
                    pair.append(static_cast<qint64>(e.port));
                    pair.append(e.addr);
                    arr.append(pair);
                }
                Ipc::IpcMessage req(Ipc::IpcMsgType::SetServerOrder);
                req.append(arr);
                m_ipc->sendRequest(std::move(req), [this](const Ipc::IpcMessage&) {
                    requestServerList();
                });
            }
        };

        auto* moveUpAction = m_serverMenu->addAction(tr("Move Up"));
        moveUpAction->setIcon(style()->standardIcon(QStyle::SP_ArrowUp));
        moveUpAction->setEnabled(hasSelection);
        auto* moveDownAction = m_serverMenu->addAction(tr("Move Down"));
        moveDownAction->setIcon(style()->standardIcon(QStyle::SP_ArrowDown));
        moveDownAction->setEnabled(hasSelection);
        if (hasSelection) {
            const uint32_t ip = row->numericIp;
            const QString addr = row->addr;
            const uint16_t port = row->port;
            connect(moveUpAction, &QAction::triggered, this,
                    [moveServer, addr, ip, port]() { moveServer(addr, ip, port, true); });
            connect(moveDownAction, &QAction::triggered, this,
                    [moveServer, addr, ip, port]() { moveServer(addr, ip, port, false); });
        }
        m_serverMenu->addSeparator();
    }

    // -- Add To Static List ---------------------------------------------------
    auto* addStaticAction = m_serverMenu->addAction(tr("Add To Static List"));
    addStaticAction->setIcon(ico("ListAdd.ico", QStyle::SP_FileDialogNewFolder));
    addStaticAction->setEnabled(anyNonStatic);
    connect(addStaticAction, &QAction::triggered, this, [this]() {
        sendToSelectedServers(Ipc::IpcMsgType::SetServerStatic, QCborValue(true));
    });

    // -- Remove From Static List ----------------------------------------------
    auto* removeStaticAction = m_serverMenu->addAction(tr("Remove From Static List"));
    removeStaticAction->setIcon(ico("ListRemove.ico", QStyle::SP_TrashIcon));
    removeStaticAction->setEnabled(anyStatic);
    connect(removeStaticAction, &QAction::triggered, this, [this]() {
        sendToSelectedServers(Ipc::IpcMsgType::SetServerStatic, QCborValue(false));
    });

    // -- Enable (a server disabled after too many failures) --------------------
    if (anyDisabled) {
        auto* enableAction = m_serverMenu->addAction(tr("Enable"));
        connect(enableAction, &QAction::triggered, this, [this]() {
            sendToSelectedServers(Ipc::IpcMsgType::SetServerEnabled, QCborValue(true));
        });
    }

    m_serverMenu->addSeparator();

    // -- Copy eD2K Links ------------------------------------------------------
    auto* copyLinkAction = showListKey(m_serverMenu->addAction(tr("Copy eD2K &Links")), ListKey::Copy);
    copyLinkAction->setIcon(ico("eD2kLink.ico", QStyle::SP_FileIcon));
    copyLinkAction->setEnabled(anySelected);
    connect(copyLinkAction, &QAction::triggered, this, &ServerPanel::copySelectedServerLinks);

    // -- Paste eD2K Links -----------------------------------------------------
    auto* pasteLinkAction = showListKey(m_serverMenu->addAction(tr("Paste eD2K Links")), ListKey::Paste);
    pasteLinkAction->setIcon(ico("eD2kLinkPaste.ico", QStyle::SP_FileDialogContentsView));
    const QString clipText = QApplication::clipboard()->text().trimmed();
    // Anywhere in the text, not just at the front: the handler below already walks every
    // line, so the old startsWith() greyed out clipboards it would have imported fine —
    // a server link with a word in front of it, or on the second line of a pasted list.
    const bool hasEd2kLink =
        Ed2kLinkImporter::linkKindsIn(clipText).testFlag(Ed2kLinkImporter::LinkKind::Server);
    pasteLinkAction->setEnabled(hasEd2kLink && m_ipc && m_ipc->isConnected());
    connect(pasteLinkAction, &QAction::triggered, this, &ServerPanel::pasteServerLinks);

    // -- Remove ---------------------------------------------------------------
    auto* removeAction = showListKey(m_serverMenu->addAction(tr("Remove")), ListKey::Remove);
    removeAction->setIcon(ico("Delete.ico", QStyle::SP_DialogDiscardButton));
    removeAction->setEnabled(anySelected);
    connect(removeAction, &QAction::triggered, this, &ServerPanel::removeSelectedServers);

    // -- Remove All -----------------------------------------------------------
    auto* removeAllAction = m_serverMenu->addAction(tr("Remove All"));
    removeAllAction->setIcon(ico("DeleteAll.ico", QStyle::SP_DialogDiscardButton));
    removeAllAction->setEnabled(hasItems);
    connect(removeAllAction, &QAction::triggered, this, [this]() {
        if (m_ipc && m_ipc->isConnected()) {
            Ipc::IpcMessage req(Ipc::IpcMsgType::RemoveAllServers);
            m_ipc->sendRequest(std::move(req), [this](const Ipc::IpcMessage&) {
                requestServerList();
            });
        }
    });

    m_serverMenu->addSeparator();

    // -- eNode Account... (servers with a Meta API) ----------------------------
    auto* accountAction = m_serverMenu->addAction(tr("eNode Account..."));
    accountAction->setIcon(ico("Server.ico", QStyle::SP_DialogApplyButton));
    accountAction->setEnabled(hasSelection && row->hasMetaApi && !row->addrPort.isEmpty());
    if (accountAction->isEnabled()) {
        const QString addrPort = row->addrPort;
        const QString name = row->name;
        connect(accountAction, &QAction::triggered, this, [this, addrPort, name] {
            if (!m_metaActions)
                m_metaActions = new MetaResultActions(m_ipc, this);
            m_metaActions->manageAccount(addrPort, name);
        });
    }

    // -- Find... --------------------------------------------------------------
    auto* findAction = showListKey(m_serverMenu->addAction(tr("Find...")), ListKey::Find);
    findAction->setIcon(ico("Search.ico", QStyle::SP_FileDialogContentsView));
    findAction->setEnabled(hasItems);
    connect(findAction, &QAction::triggered, this, &ServerPanel::showFindDialog);

    m_serverMenu->popup(m_serverListView->viewport()->mapToGlobal(pos));
}

// ---------------------------------------------------------------------------
// UI setup
// ---------------------------------------------------------------------------

void ServerPanel::setupUi()
{
    auto* mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(2, 2, 2, 2);
    mainLayout->setSpacing(0);

    // MFC layout (CServerWnd): controls column spans the full height on the
    // right; the log sits only under the server list (issue #33)
    m_vertSplitter = new QSplitter(Qt::Vertical);
    m_vertSplitter->setHandleWidth(4);
    m_vertSplitter->setChildrenCollapsible(false);
    useThemedSplitterHandles(m_vertSplitter);

    // Left column: server list (top) + log tabs (bottom)
    m_logWidget = new LogWidget;
    // No polling, only whether the log is on screen: the core sends just the tab shown
    auto* logPoller = new PanelPoller(m_logWidget, {});
    logPoller->setOnScreenHook([log = QPointer<LogWidget>(m_logWidget)](bool on) {
        if (log)   // the poller, its child, goes after it
            log->setOnScreen(on);
    });

    m_vertSplitter->addWidget(createServerListPanel());
    m_vertSplitter->addWidget(m_logWidget);
    m_vertSplitter->setStretchFactor(0, 2);
    m_vertSplitter->setStretchFactor(1, 1);
    PanelLayout::setPaneMinHeights(m_vertSplitter);
    // First-run default, scaled to the real height: log gets ~45%
    m_vertSplitter->setSizes({550, 450});

    // Restore saved splitter position and auto-save on change
    theUiState.bindServerSplitter(m_vertSplitter);

    auto* horzSplitter = new QSplitter(Qt::Horizontal, this);
    horzSplitter->setChildrenCollapsible(false);
    horzSplitter->addWidget(m_vertSplitter);
    horzSplitter->addWidget(createControlsPanel());
    horzSplitter->setStretchFactor(0, 4);
    horzSplitter->setStretchFactor(1, 1);
    theUiState.bindServerHorzSplitter(horzSplitter);

    mainLayout->addWidget(horzSplitter);
}

QWidget* ServerPanel::createServerListPanel()
{
    auto* widget = new QWidget;
    auto* layout = new QVBoxLayout(widget);
    layout->setContentsMargins(2, 2, 2, 2);
    layout->setSpacing(2);

    m_serversLabel = new QLabel(tr("\u25B8 Servers (0)"));
    QFont boldFont = m_serversLabel->font();
    boldFont.setBold(true);
    m_serversLabel->setFont(boldFont);
    layout->addWidget(m_serversLabel);

    m_serverListModel = new ServerListModel(this);
    auto* serverProxy = new SortValueProxy(this);
    serverProxy->setSourceModel(m_serverListModel);
    serverProxy->setSortRole(Qt::UserRole);
    auto* serverView = new ListTreeView;
    m_serverListView = serverView;
    m_serverListView->setModel(serverProxy);
    m_serverListView->setRootIsDecorated(false);
    m_serverListView->setAlternatingRowColors(true);
    m_serverListView->setSortingEnabled(true);
    m_serverListView->setSelectionMode(QAbstractItemView::ExtendedSelection);   // MFC multi-select
    m_serverListView->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_serverListView->setUniformRowHeights(true);

    auto* header = m_serverListView->header();
    header->setStretchLastSection(true);
    header->setDefaultSectionSize(80);
    // Name, IP, Description, Ping, Users, Max Users, Files, Preference, Failed,
    // Static, Soft File Limit, LowID, Obfuscation, Country, IPv6.
    // MFC ServerListCtrl.cpp:566-578
    serverView->setDescendingFirst({ServerListModel::ColUsers, ServerListModel::ColMaxUsers,
                                    ServerListModel::ColFiles, ServerListModel::ColPreference,
                                    ServerListModel::ColStatic, ServerListModel::ColSoftFiles,
                                    ServerListModel::ColLowID, ServerListModel::ColObfuscation,
                                    ServerListModel::ColHardFiles});
    serverView->setDefaultSort(ServerListModel::ColUsers, Qt::DescendingOrder);
    serverView->bindColumns(QStringLiteral("serverList"),
        {140, 140, 160, 80, 80, 80, 80, 80, 80, 80, 80, 80, 80, 100, 220, 80, 60},
        {ServerListModel::ColCountry, ServerListModel::ColIPv6, ServerListModel::ColHardFiles,
         ServerListModel::ColVersion});
    CountryFlags::bindFlagColumn(serverView);

    m_serverListView->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_serverListView, &QTreeView::doubleClicked,
            this, &ServerPanel::onServerDoubleClicked);

    // MFC CServerListCtrl::OnCommand (srchybrid/ServerListCtrl.cpp:387): Enter connects,
    // the same as a double click; no server detail sheet, so Alt+Enter stays unbound.
    // Del removes, Ctrl+C/X/V copy, cut and paste server links, Ctrl+F/F3 find.
    ListKeyHandlers keys;
    keys.activate = [this](const QModelIndex& index) { onServerDoubleClicked(index); };
    keys.remove = [this] { removeSelectedServers(); };
    keys.copy = [this] { copySelectedServerLinks(); };
    keys.cut = [this] { cutSelectedServers(); };
    keys.paste = [this] { pasteServerLinks(); };
    keys.find = true;
    bindListKeys(m_serverListView, std::move(keys));
    connect(m_serverListView, &QTreeView::customContextMenuRequested,
            this, &ServerPanel::onServerContextMenu);
    // Manual-order mode (#24) is applied by the first list refresh, after the saved
    // header state (and its sort column) is back.

    layout->addWidget(m_serverListView);

    return widget;
}

QWidget* ServerPanel::createControlsPanel()
{
    auto* widget = new QWidget;
    // grows with the text size, or larger fonts clip the column
    widget->setMinimumWidth(PanelLayout::fontScaled(widget, 200));
    widget->setMaximumWidth(PanelLayout::fontScaled(widget, 300));
    auto* layout = new QVBoxLayout(widget);
    layout->setContentsMargins(4, 2, 4, 2);
    layout->setSpacing(6);

    // Connect button (top, matching screenshot)
    m_connectBtn = new QPushButton(tr("Connect"));
    auto* connectRow = new QHBoxLayout;
    connectRow->addStretch();
    connectRow->addWidget(m_connectBtn);
    layout->addLayout(connectRow);
    connect(m_connectBtn, &QPushButton::clicked, this, &ServerPanel::onConnectClicked);

    // New Server section
    auto* newServerGroup = new QGroupBox(tr("New Server"));
    auto* nsLayout = new QVBoxLayout(newServerGroup);
    nsLayout->setSpacing(4);

    // Labels above fields like MFC (emule.rc IDC_SSTATIC4/7/3), so the IP field gets the width
    auto* fieldGrid = new QGridLayout;
    fieldGrid->setHorizontalSpacing(6);
    fieldGrid->setVerticalSpacing(2);
    fieldGrid->addWidget(new QLabel(tr("IP Address:")), 0, 0);
    fieldGrid->addWidget(new QLabel(tr("Port:")), 0, 1);
    m_newServerIp = new QLineEdit;
    m_newServerIp->setPlaceholderText(QStringLiteral("0.0.0.0"));
    // fit a full dotted IPv4 plus frame padding
    m_newServerIp->setMinimumWidth(
        m_newServerIp->fontMetrics().horizontalAdvance(QStringLiteral("255.255.255.255")) + 16);
    fieldGrid->addWidget(m_newServerIp, 1, 0);
    m_newServerPort = new QLineEdit(QStringLiteral("4661"));
    m_newServerPort->setMaximumWidth(55);
    fieldGrid->addWidget(m_newServerPort, 1, 1);
    fieldGrid->addWidget(new QLabel(tr("Name:")), 2, 0, 1, 2);
    m_newServerName = new QLineEdit;
    fieldGrid->addWidget(m_newServerName, 3, 0, 1, 2);
    fieldGrid->setColumnStretch(0, 1);
    nsLayout->addLayout(fieldGrid);

    // Add to list button
    m_addServerBtn = new QPushButton(tr("Add to list"));
    auto* addBtnRow = new QHBoxLayout;
    addBtnRow->addStretch();
    addBtnRow->addWidget(m_addServerBtn);
    nsLayout->addLayout(addBtnRow);
    connect(m_addServerBtn, &QPushButton::clicked, this, &ServerPanel::onAddServerClicked);
    // MFC CServerWnd::PreTranslateMessage (ServerWnd.cpp:642): Enter in a field adds
    for (QLineEdit* edit : {m_newServerIp, m_newServerPort, m_newServerName})
        connect(edit, &QLineEdit::returnPressed, this, &ServerPanel::onAddServerClicked);

    layout->addWidget(newServerGroup);

    // Update server.met from URL section
    auto* updateRow = new QHBoxLayout;
    updateRow->setSpacing(4);
    auto* updateIcon = new QLabel;
    if (thePrefs.useOriginalIcons()) {
        setSkinPixmap(updateIcon, QStringLiteral(":/icons/ServersUpdate.ico"));
    } else {
        updateIcon->setText(QStringLiteral("\u21BB")); // ↻ refresh icon
    }
    updateIcon->setToolTip(tr("Update server.met from URL"));
    updateRow->addWidget(updateIcon);
    updateRow->addWidget(new QLabel(tr("Update server.met from URL:")));
    updateRow->addStretch();
    layout->addLayout(updateRow);

    auto* urlRow = new QHBoxLayout;
    urlRow->setSpacing(4);
    // Same list as Options "List..." and the startup auto-update; a typed URL joins it on Update.
    m_updateUrlCombo = new QComboBox;
    m_updateUrlCombo->setEditable(true);
    m_updateUrlCombo->setInsertPolicy(QComboBox::NoInsert);   // rememberServerListUrl adds
    m_updateUrlCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_updateUrlCombo->setMinimumContentsLength(10);
    m_updateUrlCombo->lineEdit()->setPlaceholderText(tr("Empty = try the list in order"));
    refreshUpdateUrl();
    urlRow->addWidget(m_updateUrlCombo, 1);
    m_updateBtn = new QPushButton(tr("Update"));
    urlRow->addWidget(m_updateBtn);
    layout->addLayout(urlRow);
    connect(m_updateBtn, &QPushButton::clicked, this, &ServerPanel::onUpdateServerMetClicked);
    connect(m_updateUrlCombo->lineEdit(), &QLineEdit::returnPressed,
            this, &ServerPanel::onUpdateServerMetClicked);

    // My Info section: titled by an unselected tab with MFC's Info icon, left like the log tabs
    layout->addWidget(new TabTitle(skinIcon(QStringLiteral(":/icons/Info.ico")), tr("My Info")),
                      0, Qt::AlignLeft);

    // A text browser, not a wrapped label in a scroll area: the label kept a wrap width
    // wider than the viewport at large text sizes, clipping the right edge.
    // Scrolls like MFC's My Info box and doesn't pin the window's minimum height.
    m_infoView = new LocalTextBrowser;
    TextLinks::wireLinkClicks(m_infoView, this,
                              [this](const QString& link) { emit linkActivated(link); });
    m_infoView->setTextInteractionFlags(Qt::TextBrowserInteraction);
    m_infoView->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_infoView->setLineWrapMode(QTextEdit::WidgetWidth);
    m_infoView->setFrameShape(QFrame::NoFrame);
    m_infoView->setMinimumHeight(40);
    m_infoView->viewport()->setAutoFillBackground(false);
    m_infoView->document()->setDocumentMargin(0);
    // Copy as HTML/Markdown/plain text, the VPN pitch left out
    RichTextCopy::install(m_infoView, [this] { return m_infoCopyHtml; });
    connect(CountryFlagsNotifier::instance(), &CountryFlagsNotifier::changed, this, &ServerPanel::refreshMyInfo);
    refreshMyInfo();
    // My Info fills the rest of the full-height column, as in MFC
    layout->addWidget(m_infoView, 1);

    // The whole column scrolls too: its full height would otherwise pin the
    // main window's minimum height.
    return PanelLayout::scrollableColumn(widget);
}

// ---------------------------------------------------------------------------
// My Info refresh
// ---------------------------------------------------------------------------

void ServerPanel::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    if (m_myInfoStale)
        refreshMyInfo();
}

void ServerPanel::refreshMyInfo()
{
    // pushes come several times a second: the page is made when somebody sees it
    // (a minimized window's panel stays "visible"; m_poller refreshes on restore)
    m_myInfoStale = !isVisible() || window()->isMinimized();
    if (m_myInfoStale)
        return;
    // Format Kad-style IP (first octet in MSB, same as QHostAddress) to dotted string
    auto fmtIP = [](uint32_t ip) -> QString {
        return QHostAddress(static_cast<quint32>(ip)).toString();
    };
    // Format eD2K-style IP (first octet in LSB) to dotted string — byte-swaps for QHostAddress
    auto fmtIPSwap = [](uint32_t ip) -> QString {
        const quint32 net = ((ip & 0xFF) << 24) | ((ip & 0xFF00) << 8)
                          | ((ip >> 8) & 0xFF00) | ((ip >> 24) & 0xFF);
        return QHostAddress(net).toString();
    };
    auto fmtNum = [](uint32_t n) -> QString {
        return QLocale().toString(n);
    };
    const auto sp = QStringLiteral("&nbsp;&nbsp;");
    // VPN link next to our IP:Port; anonymity only once reachable
    QString html;
    QString vpn;
    if constexpr (VpnPromo::kEnabled) {
        const bool open = (m_ed2kConnected && !m_ed2kLowID) || (m_kadConnected && !m_kadFirewalled);
        // own block: wrapped lines keep the indent of the rows above
        vpn = QStringLiteral("<div style='margin-left:%1px'>").arg(fontMetrics().horizontalAdvance(QStringLiteral("  ")))
            + VpnPromo::Text::html(open ? VpnPromo::Pitch::Anonymity : VpnPromo::Pitch::HighId)
            + QStringLiteral("</div>");
    }
    // a block after <br> leaves an empty line
    const auto addVpn = [&html, &vpn] {
        if (vpn.isEmpty())
            return;
        if (html.endsWith(QLatin1StringView("<br>")))
            html.chop(4);
        html += vpn;
    };

    // same order as the Network Info dialog: shared files after the client; no blank line
    // at the top, one after (the table carries its own margin)
    if (QString shared = NetworkInfoDialog::sharedHtml(m_sharedInfo, thePrefs.showExtControls(), true);
        !shared.isEmpty())
        html += shared.mid(4) + (shared.endsWith(QLatin1StringView("</table>")) ? QString() : QStringLiteral("<br>"));

    // ---- eD2K Network -------------------------------------------------------
    html += QStringLiteral("<b>") + tr("eD2K Network") + QStringLiteral("</b><br>");
    const bool ed2kConn    = m_ed2kConnected;
    const bool ed2kConning = m_ed2kConnecting;
    const bool lowId       = m_ed2kLowID;
    if (ed2kConn) {
        // Orange for LowID, green for HighID — same convention as the Kad section below.
        html += sp + tr("Status:")
              + (lowId ? QStringLiteral(" <font color='orange'>")
                       : QStringLiteral(" <font color='green'>"))
              + tr("Connected") + QStringLiteral("</font><br>");

        // IP:Port (public IP from server, or Unknown if low ID and no public IP)
        const uint32_t pubIP = m_ed2kPublicIP;
        if (lowId && pubIP == 0)
            html += sp + tr("IP:Port:") + QStringLiteral("\t") + tr("Unknown") + QStringLiteral("<br>");
        else
            html += sp + tr("IP:Port:") + QStringLiteral("\t") + CountryFlags::flagHtml(m_ed2kPublicCC)
                  + QStringLiteral("%1:%2").arg(fmtIPSwap(pubIP)).arg(thePrefs.port()) + QStringLiteral("<br>");
        addVpn();

        // Client ID
        const uint32_t clientId = m_ed2kClientID;
        html += sp + tr("ID:") + QStringLiteral("\t%1<br>").arg(clientId);
        html += sp + QStringLiteral("\t%1<br>")
                    .arg(lowId
                             ? QStringLiteral("<font color='orange'>") + tr("Low ID") + QStringLiteral("</font>")
                             : QStringLiteral("<font color='green'>") + tr("High ID") + QStringLiteral("</font>"));

        // eD2K Server details
        const QString&  srvName    = m_ed2kServerName;
        const QString&  srvDesc    = m_ed2kServerDesc;
        const QString&  srvAddr    = m_ed2kServerAddr;
        const QString&  srvVersion = m_ed2kServerVersion;
        const uint16_t  srvPort    = m_ed2kServerPort;
        const uint32_t  srvUsers   = m_ed2kServerUsers;
        const uint32_t  srvFiles   = m_ed2kServerFiles;
        const bool      obfuscated = m_ed2kObfuscated;
        if (!srvName.isEmpty()) {
            html += QStringLiteral("<br>") + sp + QStringLiteral("<b>") + tr("eD2K Server") + QStringLiteral("</b><br>");
            html += sp + tr("Name:") + QStringLiteral("\t") + TextLinks::escapeAndLinkify(srvName) + QStringLiteral("<br>");
            if (!srvDesc.isEmpty())
                html += sp + tr("Description:") + QStringLiteral("\t") + TextLinks::escapeAndLinkify(srvDesc) + QStringLiteral("<br>");
            html += sp + tr("IP:Port:") + QStringLiteral("\t%1:%2<br>").arg(srvAddr.toHtmlEscaped()).arg(srvPort);
            if (!srvVersion.isEmpty())
                html += sp + tr("Version:") + QStringLiteral("\t") + srvVersion.toHtmlEscaped() + QStringLiteral("<br>");
            html += sp + tr("Users:") + QStringLiteral("\t") + fmtNum(srvUsers) + QStringLiteral("<br>");
            html += sp + tr("Files:") + QStringLiteral("\t") + fmtNum(srvFiles) + QStringLiteral("<br>");
            html += sp + tr("Connection:") + QStringLiteral("\t")
                    + (obfuscated ? tr("Obfuscated") : tr("Normal")) + QStringLiteral("<br>");
        }
    } else if (ed2kConning) {
        html += sp + tr("Status:") + QStringLiteral(" <font color='orange'>") + tr("Connecting...") + QStringLiteral("</font><br>");
        addVpn();
    } else {
        html += sp + tr("Status:") + QStringLiteral(" ") + tr("Disconnected") + QStringLiteral("<br>");
        addVpn();
    }

    // ---- Kad Network --------------------------------------------------------
    html += QStringLiteral("<br><b>") + tr("Kad Network") + QStringLiteral("</b><br>");
    if (m_kadRunning) {
        if (m_kadConnected) {
            // Status: Open / Firewalled
            if (m_kadFirewalled) {
                html += sp + tr("Status:") + QStringLiteral("\t")
                    + QStringLiteral("<font color='orange'>") + tr("Firewalled") + QStringLiteral("</font><br>");
            } else {
                html += sp + tr("Status:") + QStringLiteral("\t")
                    + QStringLiteral("<font color='green'>") + tr("Open") + QStringLiteral("</font><br>");
            }
            // UDP Status
            if (m_kadUdpFirewalled) {
                html += sp + tr("UDP Status:") + QStringLiteral("\t")
                    + QStringLiteral("<font color='orange'>") + tr("Firewalled") + QStringLiteral("</font><br>");
            } else {
                QString udpText = tr("Open");
                if (!m_kadUdpVerified)
                    udpText += QStringLiteral(" (") + tr("unverified") + QStringLiteral(")");
                html += sp + tr("UDP Status:") + QStringLiteral("\t")
                    + QStringLiteral("<font color='green'>") + udpText + QStringLiteral("</font><br>");
            }
            // IP:Port (Kad IP has first octet in MSB, same as QHostAddress)
            if (m_kadIP != 0) {
                html += sp + tr("IP:Port:") + QStringLiteral("\t%1:%2<br>")
                        .arg(CountryFlags::flagHtml(m_kadCC) + fmtIP(m_kadIP)).arg(thePrefs.udpPort());
            }
            // ID (numeric)
            if (m_kadId != 0)
                html += sp + tr("ID:") + QStringLiteral("\t%1<br>").arg(m_kadId);
            // External UDP port (only if different from internal)
            if (m_kadExternPort != 0 && m_kadExternPort != m_kadInternPort) {
                html += sp + tr("Extern UDP Port:") + QStringLiteral("\t%1<br>").arg(m_kadExternPort);
            }
            // Users and Files
            if (m_kadUsers > 0)
                html += sp + tr("Users:") + QStringLiteral("\t") + fmtNum(m_kadUsers) + QStringLiteral("<br>");
            if (m_kadFiles > 0)
                html += sp + tr("Files:") + QStringLiteral("\t") + fmtNum(m_kadFiles) + QStringLiteral("<br>");
        } else {
            html += sp + tr("Status:") + QStringLiteral("\t")
                + QStringLiteral("<font color='orange'>") + tr("Connecting...") + QStringLiteral("</font><br>");
        }
    } else {
        html += sp + tr("Status:") + QStringLiteral("\t") + tr("Disconnected") + QStringLiteral("<br>");
    }

    // ---- ed3k Network (no MFC original) ---------------------------------------
    // own section like the dialog's, though ed3k has no servers yet
    html += NetworkInfoDialog::ed3kHtml(m_ed3kInfo, true);

    // ---- Web Interface ------------------------------------------------------
    html += QStringLiteral("<br><b>") + tr("Web Interface") + QStringLiteral("</b><br>");
    html += sp + tr("Status:") + QStringLiteral("\t")
        + (thePrefs.webServerEnabled() ? tr("Enabled") : tr("Disabled")) + QStringLiteral("<br>");

    if (html == m_infoHtml)
        return;
    // a selection being dragged: the next push catches up
    if ((QGuiApplication::mouseButtons() & Qt::LeftButton) && m_infoView->textCursor().hasSelection())
        return;
    m_infoHtml = html;
    // the pitch is a block that replaced a <br>
    m_infoCopyHtml = TextLinks::withRealHrefs(CountryFlags::withoutFlagHtml(
        vpn.isEmpty() ? html : QString(html).replace(vpn, QStringLiteral("<br>"))));
    // setHtml() jumps to the top and drops the selection; keep both on periodic refreshes
    QScrollBar* bar = m_infoView->verticalScrollBar();
    const int pos = bar->value();
    const QTextCursor sel = m_infoView->textCursor();
    const bool hadSelection = sel.hasSelection();
    const int selAnchor = sel.anchor();   // read now: setHtml() moves the cursor
    const int selPos = sel.position();
    const QString oldText = hadSelection ? m_infoView->toPlainText() : QString();
    m_infoView->setHtml(html);
    if (hadSelection)
        restoreInfoSelection(oldText, selAnchor, selPos);
    bar->setValue(pos);
}

void ServerPanel::restoreInfoSelection(const QString& oldText, int anchor, int position)
{
    // the text around the changed part stays the same: shift positions behind it
    const QString newText = m_infoView->toPlainText();
    const qsizetype common = std::min(oldText.size(), newText.size());
    qsizetype head = 0;
    while (head < common && oldText.at(head) == newText.at(head))
        ++head;
    qsizetype tail = 0;
    while (tail < common - head
           && oldText.at(oldText.size() - 1 - tail) == newText.at(newText.size() - 1 - tail))
        ++tail;
    const auto mapped = [&](qsizetype p) {
        if (p <= head)
            return static_cast<int>(p);
        if (p >= oldText.size() - tail)
            return static_cast<int>(p + newText.size() - oldText.size());
        return static_cast<int>(std::min(p, newText.size() - tail));
    };
    QTextCursor cursor(m_infoView->document());
    cursor.setPosition(mapped(anchor));
    cursor.setPosition(mapped(position), QTextCursor::KeepAnchor);
    m_infoView->setTextCursor(cursor);
}

// ---------------------------------------------------------------------------
// IPC: request server list from daemon
// ---------------------------------------------------------------------------

void ServerPanel::requestServerList()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    const int srvScroll = m_serverListView->verticalScrollBar()->value();
    const QStringList keys = saveSelection();

    Ipc::IpcMessage req(Ipc::IpcMsgType::GetServers);
    m_ipc->sendPoll(this, std::move(req), [this, keys, srvScroll](const Ipc::IpcMessage& resp) {
        if (!resp.fieldBool(0))
            return;
        const QCborArray servers = resp.fieldArray(1);
        m_serverListModel->refreshFromCborArray(servers);
        m_serversLabel->setText(
            tr("\u25B8 Servers (%1)").arg(m_serverListModel->rowCount()));
        applyServerSortMode();   // #24: manual order on a pref change only
        restoreSelection(keys);
        m_serverListView->verticalScrollBar()->setValue(srvScroll);
        // Replies come in request order, so this refresh already holds the rows.
        if (!m_selectAfterRefresh.empty())
            selectServers(std::exchange(m_selectAfterRefresh, {}));
    });
}

// ---------------------------------------------------------------------------
// Selection save/restore — keyed by the daemon's serverId (a dual-stack merge
// can change the IP column text of a selected row)
// ---------------------------------------------------------------------------

void ServerPanel::applyServerSortMode()
{
    auto* proxy = qobject_cast<QSortFilterProxyModel*>(m_serverListView->model());
    if (!proxy)
        return;
    // Headers always sort (#239). Manual order starts in the daemon's list order so
    // Move Up/Down is visible (#24); a header click sorts like any other list.
    const bool manual = thePrefs.useUserSortedServerList();
    if (m_manualOrderApplied == manual)
        return;
    m_manualOrderApplied = manual;
    m_serverListView->setSortingEnabled(true);
    if (manual)
        showDaemonOrder();
}

void ServerPanel::showDaemonOrder()
{
    auto* proxy = qobject_cast<QSortFilterProxyModel*>(m_serverListView->model());
    if (!proxy || proxy->sortColumn() < 0)
        return;
    // Indicator -1 hides the arrow; the view's slot then calls proxy->sort(-1)
    m_serverListView->header()->setSortIndicator(-1, Qt::AscendingOrder);
    proxy->sort(-1);
}

QStringList ServerPanel::saveSelection() const
{
    // Current row first so restore can put the focus back on it.
    QStringList keys;
    auto* sel = m_serverListView->selectionModel();
    if (!sel || !sel->hasSelection())
        return keys;
    const QModelIndex current = sel->currentIndex();
    const auto keyOf = [](const QModelIndex& idx) {
        return QString::number(idx.data(ServerListModel::ServerIdRole).toUInt());
    };
    if (current.isValid() && sel->isRowSelected(current.row(), current.parent()))
        keys << keyOf(current);
    for (const QModelIndex& idx : sel->selectedRows(ServerListModel::ColIP)) {
        const QString key = keyOf(idx);
        if (!keys.contains(key))
            keys << key;
    }
    return keys;
}

void ServerPanel::restoreSelection(const QStringList& keys)
{
    if (keys.isEmpty())
        return;

    auto* proxyModel = qobject_cast<QSortFilterProxyModel*>(
        m_serverListView->model());
    auto* sel = m_serverListView->selectionModel();
    if (!proxyModel || !sel)
        return;

    // setCurrentIndex(NoUpdate) + one select(): the view's own setCurrentIndex()
    // would ClearAndSelect and collapse a multi-row selection to one row.
    QItemSelection selection;
    QModelIndex current;
    const int lastCol = proxyModel->columnCount() - 1;
    for (int row = 0; row < proxyModel->rowCount(); ++row) {
        const QModelIndex idx = proxyModel->index(row, ServerListModel::ColIP);
        const qsizetype pos = keys.indexOf(
            QString::number(idx.data(ServerListModel::ServerIdRole).toUInt()));
        if (pos < 0)
            continue;
        selection.select(proxyModel->index(row, 0), proxyModel->index(row, lastCol));
        if (pos == 0)
            current = idx;
    }
    if (selection.isEmpty())
        return;
    if (current.isValid())
        sel->setCurrentIndex(current, QItemSelectionModel::NoUpdate);
    sel->select(selection, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
}

void ServerPanel::selectServers(const std::vector<ServerAddr>& servers)
{
    auto* proxy = qobject_cast<QSortFilterProxyModel*>(m_serverListView->model());
    auto* sel = m_serverListView->selectionModel();
    if (!proxy || !sel)
        return;

    // setCurrentIndex(NoUpdate) + one select(), as in restoreSelection().
    QItemSelection selection;
    QModelIndex first;
    const int lastCol = proxy->columnCount() - 1;
    for (const auto& [address, port] : servers) {
        const int row = m_serverListModel->rowForAddress(address, port);
        if (row < 0)
            continue;
        const QModelIndex idx = proxy->mapFromSource(
            m_serverListModel->index(row, ServerListModel::ColName));
        if (!idx.isValid())
            continue;
        selection.select(idx, proxy->index(idx.row(), lastCol));
        if (!first.isValid())
            first = idx;
    }
    if (!first.isValid())
        return;
    sel->setCurrentIndex(first, QItemSelectionModel::NoUpdate);
    sel->select(selection, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    m_serverListView->scrollTo(first);
}

void ServerPanel::showFindDialog()
{
    showFindInListDialog(this, m_serverListView);
}

void ServerPanel::requestKadStatus()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    Ipc::IpcMessage req(Ipc::IpcMsgType::GetKadStatus);
    m_ipc->sendRequest(std::move(req), [this](const Ipc::IpcMessage& resp) {
        if (resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0))
            return;

        const QCborMap status = resp.fieldMap(1);
        m_kadRunning    = status.value(QStringLiteral("running")).toBool();
        m_kadConnected  = status.value(QStringLiteral("connected")).toBool();
        m_kadFirewalled = status.value(QStringLiteral("firewalled")).toBool();
        m_kadUdpFirewalled = status.value(QStringLiteral("udpFirewalled")).toBool();
        m_kadUdpVerified   = status.value(QStringLiteral("udpVerified")).toBool();
        m_kadIP         = static_cast<uint32_t>(status.value(QStringLiteral("ip")).toInteger());
        m_kadCC         = status.value(QStringLiteral("ipCC")).toString();
        m_kadId         = static_cast<uint32_t>(status.value(QStringLiteral("id")).toInteger());
        m_kadInternPort = static_cast<uint16_t>(status.value(QStringLiteral("internPort")).toInteger());
        m_kadExternPort = static_cast<uint16_t>(status.value(QStringLiteral("externPort")).toInteger());
        m_kadUsers      = static_cast<uint32_t>(status.value(QStringLiteral("users")).toInteger());
        m_kadUsersExp   = static_cast<uint32_t>(status.value(QStringLiteral("usersExperimental")).toInteger());
        m_kadFiles      = static_cast<uint32_t>(status.value(QStringLiteral("files")).toInteger());
        refreshMyInfo();
    });
}

void ServerPanel::requestServerState()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    Ipc::IpcMessage req(Ipc::IpcMsgType::GetServerState);
    m_ipc->sendRequest(std::move(req), [this](const Ipc::IpcMessage& resp) {
        if (resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0))
            return;

        const QCborMap info = resp.fieldMap(1);
        m_ed2kConnected  = info.value(QStringLiteral("connected")).toBool();
        m_ed2kConnecting = info.value(QStringLiteral("connecting")).toBool();
        m_ed2kFirewalled = info.value(QStringLiteral("firewalled")).toBool();
        m_ed2kLowID      = info.value(QStringLiteral("lowID")).toBool();
        m_ed2kClientID   = static_cast<uint32_t>(info.value(QStringLiteral("clientID")).toInteger());
        m_ed2kServerName = info.value(QStringLiteral("serverName")).toString();
        m_ed2kPublicIP   = static_cast<uint32_t>(info.value(QStringLiteral("publicIP")).toInteger());
        m_ed2kPublicCC   = info.value(QStringLiteral("publicIPCC")).toString();
        m_ed2kObfuscated = info.value(QStringLiteral("obfuscated")).toBool();
        m_ed2kServerDesc    = info.value(QStringLiteral("serverDescription")).toString();
        m_ed2kServerAddr    = info.value(QStringLiteral("serverAddress")).toString();
        m_ed2kServerPort    = static_cast<uint16_t>(info.value(QStringLiteral("serverPort")).toInteger());
        m_ed2kServerVersion = info.value(QStringLiteral("serverVersion")).toString();
        m_ed2kServerUsers   = static_cast<uint32_t>(info.value(QStringLiteral("serverUsers")).toInteger());
        m_ed2kServerFiles   = static_cast<uint32_t>(info.value(QStringLiteral("serverFiles")).toInteger());
        updateConnectButton(m_ed2kConnected, m_ed2kConnecting);
        auto serverId = static_cast<uint32_t>(info.value(QStringLiteral("serverId")).toInteger());
        m_serverListModel->setConnectedServer(serverId);
        refreshMyInfo();
    });
}

void ServerPanel::requestNetworkInfo()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetNetworkInfo),
                       [this](const Ipc::IpcMessage& resp) {
        if (resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0))
            return;
        const QCborMap info = resp.fieldMap(1);
        QCborMap ed3k = info.value(QStringLiteral("ed3k")).toMap();
        QCborMap shared = info.value(QStringLiteral("shared")).toMap();
        // Kad can learn a new public IP after login; no server-state push follows (#294)
        const QCborMap ed2k = info.value(QStringLiteral("ed2k")).toMap();
        const auto publicIP = ed2k.contains(QStringLiteral("publicIP"))
            ? static_cast<uint32_t>(ed2k.value(QStringLiteral("publicIP")).toInteger())
            : m_ed2kPublicIP;
        // countries can come later too, with the database
        const QString publicCC = ed2k.value(QStringLiteral("publicIPCC")).toString();
        const QCborMap kad = info.value(QStringLiteral("kad")).toMap();
        const QString kadCC = kad.contains(QStringLiteral("ipCC")) ? kad.value(QStringLiteral("ipCC")).toString() : m_kadCC;
        if (ed3k == m_ed3kInfo && shared == m_sharedInfo && publicIP == m_ed2kPublicIP
            && publicCC == m_ed2kPublicCC && kadCC == m_kadCC)
            return;
        m_ed2kPublicIP = publicIP;
        m_ed2kPublicCC = publicCC;
        m_kadCC = kadCC;
        m_ed3kInfo = std::move(ed3k);
        m_sharedInfo = std::move(shared);
        // a server naming a connected index node is emphasised like the eD2K one
        QStringList indexUp;
        for (const auto& v : m_ed3kInfo.value(QStringLiteral("indexNodes")).toArray()) {
            const QCborMap n = v.toMap();
            if (n.value(QStringLiteral("state")).toInteger() == 2)
                indexUp.append(n.value(QStringLiteral("node")).toString());
        }
        m_serverListModel->setConnectedIndexNodes(indexUp);
        refreshMyInfo();
    });
}

// ---------------------------------------------------------------------------
// server.met binary parser — lightweight GUI-side parser
// ---------------------------------------------------------------------------
//
// Format:
//   [1 byte: header (0x0E or 0x0F or 0xE0)]
//   [4 bytes: server count (LE uint32)]
//   For each server:
//     [4 bytes: IP (LE uint32)]
//     [2 bytes: port (LE uint16)]
//     [4 bytes: tag count (LE uint32)]
//     For each tag:
//       [1 byte: type (high bit set → new-format name follows)]
//       Name: if high bit was set → [1 byte: nameId]
//              else → [2 bytes: nameLen (LE)] + [nameLen bytes: name string]
//       Value: depends on type
//
// We extract: IP, port, server name (ST_SERVERNAME=0x01), dynamic IP (ST_DYNIP=0x85)
// ---------------------------------------------------------------------------

void ServerPanel::parseAndAddServersFromMet(const QByteArray& metData)
{
    // Tag type constants (from Opcodes.h)
    constexpr uint8_t kTagTypeString  = 0x02;
    constexpr uint8_t kTagTypeUInt32  = 0x03;
    constexpr uint8_t kTagTypeFloat32 = 0x04;
    constexpr uint8_t kTagTypeBool    = 0x05;
    constexpr uint8_t kTagTypeBoolArr = 0x06;
    constexpr uint8_t kTagTypeBlob    = 0x07;
    constexpr uint8_t kTagTypeUInt16  = 0x08;
    constexpr uint8_t kTagTypeUInt8   = 0x09;
    constexpr uint8_t kTagTypeBSOB    = 0x0A;
    constexpr uint8_t kTagTypeUInt64  = 0x0B;
    constexpr uint8_t kTagTypeHash    = 0x01;
    constexpr uint8_t kTagTypeStr1    = 0x11;
    constexpr uint8_t kTagTypeStr22   = 0x26;

    // Server tag IDs
    constexpr uint8_t kStServerName   = 0x01;
    constexpr uint8_t kStDynIP        = 0x85;
    constexpr uint8_t kStIPv6         = 0x99;   // local extension, see ST_IPV6 in Opcodes.h

    QDataStream stream(metData);
    stream.setByteOrder(QDataStream::LittleEndian);

    // Read header
    uint8_t header = 0;
    stream >> header;
    if (header != 0x0E && header != 0x0F && header != 0xE0) {
        m_logWidget->appendServerInfo(
            tr("Invalid server.met header: 0x%1").arg(header, 2, 16, QChar(u'0')));
        return;
    }

    uint32_t serverCount = 0;
    stream >> serverCount;

    if (serverCount > 10000) {
        m_logWidget->appendServerInfo(
            tr("Server count too large: %1").arg(serverCount));
        return;
    }

    int addedCount = 0;
    int skippedCount = 0;

    for (uint32_t s = 0; s < serverCount && stream.status() == QDataStream::Ok; ++s) {
        uint32_t ip = 0;
        uint16_t port = 0;
        stream >> ip >> port;

        uint32_t tagCount = 0;
        stream >> tagCount;

        if (tagCount > 500) {
            m_logWidget->appendServerInfo(
                tr("Corrupt server.met: tag count %1 at server %2").arg(tagCount).arg(s));
            return;
        }

        QString serverName;
        QString dynIP;
        Address ipv6;   // from the local ST_IPV6 tag; the header ip is 0 for those

        for (uint32_t t = 0; t < tagCount && stream.status() == QDataStream::Ok; ++t) {
            uint8_t rawType = 0;
            stream >> rawType;

            // Parse tag name
            uint8_t nameId = 0;
            bool newFormat = (rawType & 0x80) != 0;
            uint8_t tagType = rawType;

            if (newFormat) {
                tagType = rawType & 0x7F;
                stream >> nameId;
            } else {
                uint16_t nameLen = 0;
                stream >> nameLen;
                if (nameLen == 1) {
                    stream >> nameId;
                } else if (nameLen > 0) {
                    // Skip the name string bytes
                    if (stream.skipRawData(nameLen) != static_cast<int>(nameLen)) {
                        m_logWidget->appendServerInfo(
                            tr("Corrupt server.met: truncated tag name"));
                        return;
                    }
                }
            }

            // Parse tag value — skip what we don't need, capture name/dynIP
            auto readTagString = [&]() -> QString {
                uint16_t strLen = 0;
                stream >> strLen;
                if (strLen == 0 || strLen > 0x7FFF)
                    return {};
                QByteArray raw(strLen, Qt::Uninitialized);
                if (stream.readRawData(raw.data(), strLen) != strLen)
                    return {};
                return QString::fromUtf8(raw);
            };

            switch (tagType) {
            case kTagTypeString: {
                QString val = readTagString();
                if (nameId == kStServerName && serverName.isEmpty())
                    serverName = val;
                else if (nameId == kStDynIP && dynIP.isEmpty())
                    dynIP = val;
                break;
            }
            case kTagTypeUInt32:
                stream.skipRawData(4);
                break;
            case kTagTypeUInt64:
                stream.skipRawData(8);
                break;
            case kTagTypeUInt16:
                stream.skipRawData(2);
                break;
            case kTagTypeUInt8:
                stream.skipRawData(1);
                break;
            case kTagTypeFloat32:
                stream.skipRawData(4);
                break;
            case kTagTypeBool:
                stream.skipRawData(1);
                break;
            case kTagTypeBoolArr:
                stream.skipRawData(4); // uint16 count + data? Actually variable — skip count
                // BoolArray is rarely used in server.met, skip gracefully
                break;
            case kTagTypeHash: {
                std::array<uint8_t, 16> raw{};
                if (stream.readRawData(reinterpret_cast<char*>(raw.data()), 16) != 16) {
                    m_logWidget->appendServerInfo(tr("Corrupt server.met: truncated hash tag"));
                    return;
                }
                if (nameId == kStIPv6 && ipv6.isNull())
                    ipv6 = Address::fromIPv6Bytes(raw.data());
                break;
            }
            case kTagTypeBlob: {
                uint32_t blobLen = 0;
                stream >> blobLen;
                if (blobLen > 0)
                    stream.skipRawData(static_cast<int>(blobLen));
                break;
            }
            case kTagTypeBSOB: {
                uint8_t bsobLen = 0;
                stream >> bsobLen;
                if (bsobLen > 0)
                    stream.skipRawData(bsobLen);
                break;
            }
            default:
                // STR1–STR22 compact string types
                if (tagType >= kTagTypeStr1 && tagType <= kTagTypeStr22) {
                    int strLen = tagType - kTagTypeStr1 + 1;
                    QByteArray raw(strLen, Qt::Uninitialized);
                    if (stream.readRawData(raw.data(), strLen) == strLen) {
                        QString val = QString::fromUtf8(raw);
                        if (nameId == kStServerName && serverName.isEmpty())
                            serverName = val;
                        else if (nameId == kStDynIP && dynIP.isEmpty())
                            dynIP = val;
                    }
                } else {
                    // Unknown tag type — cannot continue safely
                    m_logWidget->appendServerInfo(
                        tr("Unknown tag type 0x%1 at server %2, stopping parse")
                            .arg(tagType, 2, 16, QChar(u'0')).arg(s));
                    goto done;
                }
                break;
            }
        }

        // Build address string for AddServer IPC. A dual-stack entry (IPv4 header
        // plus ST_IPV6 tag) sends the IPv4 as the address and the IPv6 as addr6.
        QString address;
        QString address6;
        if (!dynIP.isEmpty()) {
            address = dynIP;
        } else if (ip != 0) {
            // server.met stores IPs in eD2K byte order (first octet in LSB) — swap for QHostAddress
            const quint32 swapped = ((ip & 0xFF) << 24) | ((ip & 0xFF00) << 8)
                                  | ((ip >> 8) & 0xFF00) | ((ip >> 24) & 0xFF);
            address = QHostAddress(swapped).toString();
            if (!ipv6.isNull())
                address6 = ipv6.toString();
        } else if (!ipv6.isNull()) {
            // IPv6 server: the 4-byte header field was 0 and the address came in the tag.
            address = ipv6.toString();
        }

        if (address.isEmpty() || port == 0) {
            ++skippedCount;
            continue;
        }

        if (serverName.isEmpty())
            serverName = address;

        // Send AddServer IPC
        if (m_ipc && m_ipc->isConnected()) {
            Ipc::IpcMessage req(Ipc::IpcMsgType::AddServer);
            req.append(address);
            req.append(static_cast<qint64>(port));
            req.append(serverName);
            if (!address6.isEmpty())
                req.append(address6);
            m_ipc->sendRequest(std::move(req));
            ++addedCount;
        }
    }

done:
    m_logWidget->appendServerInfo(
        tr("server.met processed: %1 servers added, %2 skipped (duplicates/invalid).")
            .arg(addedCount).arg(skippedCount));

    // Refresh the server list view
    if (m_ipc && m_ipc->isConnected())
        requestServerList();
}

// ---------------------------------------------------------------------------
// Selection commands — context menu and list keys share these
// ---------------------------------------------------------------------------

std::vector<ServerPanel::ServerKey> ServerPanel::selectedServers() const
{
    std::vector<ServerKey> out;
    auto* proxy = qobject_cast<QSortFilterProxyModel*>(m_serverListView->model());
    auto* sel = m_serverListView->selectionModel();
    if (!proxy || !sel)
        return out;

    // selectedRows() is in click order; the clipboard wants view order.
    QModelIndexList rows = sel->selectedRows();
    std::ranges::sort(rows, {}, &QModelIndex::row);
    out.reserve(static_cast<size_t>(rows.size()));
    for (const QModelIndex& idx : rows) {
        const ServerRow* row = m_serverListModel->rowAt(proxy->mapToSource(idx).row());
        if (!row)
            continue;
        // row->ip is Server::address() — a bare literal or hostname, never "ip:port";
        // ED2KServerLink::toLink() adds the brackets an IPv6 literal needs.
        out.push_back({row->numericIp, row->addr, row->port,
                       ED2KServerLink{row->ip, row->port, row->addr6}.toLink()});
    }
    return out;
}

void ServerPanel::removeSelectedServers()
{
    const std::vector<ServerKey> servers = selectedServers();
    if (servers.empty() || !m_ipc || !m_ipc->isConnected())
        return;

    // MFC AutoSelectItem: focus moves on to the row after the removed block, so a
    // second Del keeps deleting. Select it now; the refresh restores it by key.
    auto* proxy = m_serverListView->model();
    auto* sel = m_serverListView->selectionModel();
    int lastSelected = 0;
    for (const QModelIndex& idx : sel->selectedRows())
        lastSelected = std::max(lastSelected, idx.row());
    int next = -1;
    for (int row = lastSelected; row < proxy->rowCount(); ++row) {
        if (!sel->isRowSelected(row, {})) {
            next = row;
            break;
        }
    }
    for (int row = proxy->rowCount() - 1; next < 0 && row >= 0; --row) {
        if (!sel->isRowSelected(row, {}))
            next = row;
    }
    if (next >= 0)
        m_serverListView->setCurrentIndex(proxy->index(next, 0));
    else
        sel->clearSelection();

    // One refresh after the last reply, not one per server.
    auto pending = std::make_shared<int>(static_cast<int>(servers.size()));
    for (const ServerKey& key : servers) {
        Ipc::IpcMessage req(Ipc::IpcMsgType::RemoveServer);
        req.append(static_cast<qint64>(key.ip));
        req.append(static_cast<qint64>(key.port));
        req.append(key.addr);
        m_ipc->sendRequest(std::move(req), [this, pending](const Ipc::IpcMessage&) {
            if (--*pending == 0)
                requestServerList();
        });
    }
}

void ServerPanel::sendToSelectedServers(Ipc::IpcMsgType type, const QCborValue& value)
{
    const std::vector<ServerKey> servers = selectedServers();
    if (servers.empty() || !m_ipc || !m_ipc->isConnected())
        return;
    // One refresh after the last reply, not one per server.
    auto pending = std::make_shared<int>(static_cast<int>(servers.size()));
    for (const ServerKey& key : servers) {
        Ipc::IpcMessage req(type);
        req.append(static_cast<qint64>(key.ip));
        req.append(static_cast<qint64>(key.port));
        req.append(value);
        req.append(key.addr);
        m_ipc->sendRequest(std::move(req), [this, pending](const Ipc::IpcMessage&) {
            if (--*pending == 0)
                requestServerList();
        });
    }
}

void ServerPanel::copySelectedServerLinks()
{
    QStringList links;
    for (const ServerKey& key : selectedServers())
        links << key.link;
    if (!links.isEmpty())
        eMule::Clipboard::setText(links.join(QLatin1Char('\n')));
}

void ServerPanel::cutSelectedServers()
{
    // MFC MP_CUT (ServerListCtrl.cpp:415): copy the links, then delete the servers.
    copySelectedServerLinks();
    removeSelectedServers();
}

void ServerPanel::pasteServerLinks()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    // Each clipboard line may hold one server link; a file link or junk is skipped.
    std::vector<ED2KServerLink> links;
    const QString clipText = QApplication::clipboard()->text().trimmed();
    for (const QString& line : clipText.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
        auto parsed = parseED2KLink(line.trimmed());
        if (!parsed)
            continue;
        // Literals of either family and hostnames alike: the daemon classifies them.
        if (auto* srvLink = std::get_if<ED2KServerLink>(&*parsed); srvLink && srvLink->port != 0)
            links.push_back(*srvLink);
    }
    addServerLinks(links);
}

void ServerPanel::addServerLinks(const std::vector<ED2KServerLink>& links)
{
    if (links.empty() || !m_ipc || !m_ipc->isConnected())
        return;

    // One status-bar line and one refresh per paste, after the last reply.
    struct Batch {
        size_t                  pending = 0;
        QStringList             rejected;
        std::vector<ServerAddr> listed;   // added or already there, in paste order
    };
    auto batch = std::make_shared<Batch>();
    batch->pending = links.size();
    for (const ED2KServerLink& link : links) {
        sendAddServer(link.address, link.port, QString(), link.address6,
                      [this, batch, addr = ServerAddr{link.address, link.port}]
                      (bool, const QString& rejected) {
            if (!rejected.isEmpty())
                batch->rejected << rejected;
            else
                batch->listed.push_back(addr);
            if (--batch->pending != 0)
                return;
            m_selectAfterRefresh = std::move(batch->listed);
            if (batch->rejected.size() == 1)
                StatusBarNotifier::post(batch->rejected.constFirst());
            else if (batch->rejected.size() > 1)
                StatusBarNotifier::post(tr("%n server(s) not added — LAN addresses are filtered",
                                           nullptr, static_cast<int>(batch->rejected.size())));
            requestServerList();
        });
    }
}

void ServerPanel::sendAddServer(const QString& address, uint16_t port, const QString& name,
                                const QString& address6,
                                std::function<void(bool added, const QString& rejected)> done)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    Ipc::IpcMessage req(Ipc::IpcMsgType::AddServer);
    req.append(address);
    req.append(static_cast<qint64>(port));
    req.append(name);
    if (!address6.isEmpty())
        req.append(address6);   // the daemon joins it to an IPv4 primary
    m_ipc->sendRequest(std::move(req), [done = std::move(done)](const Ipc::IpcMessage& resp) {
        // Error(ErrServerLanFiltered, text) is the only rejection worth telling the
        // user about; Result(false) is a duplicate, which MFC stays quiet on too.
        const bool lanFiltered = resp.isValid() && resp.type() == Ipc::IpcMsgType::Error
                                 && resp.fieldInt(0) == Ipc::ErrServerLanFiltered;
        const bool added = resp.isValid() && resp.type() == Ipc::IpcMsgType::Result
                           && resp.fieldBool(0);
        done(added, lanFiltered ? resp.fieldString(1) : QString());
    });
}

void ServerPanel::connectToServer(uint32_t ip, const QString& addr, uint16_t port)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    Ipc::IpcMessage req(Ipc::IpcMsgType::ConnectToServer);
    req.append(static_cast<qint64>(ip));
    req.append(static_cast<qint64>(port));
    req.append(addr);
    m_ipc->sendRequest(std::move(req));

    // Optimistic, like onConnectClicked, so the button cancels. Connected stays as is:
    // the same server sends no state push to correct it.
    if (!m_ed2kConnected) {
        m_ed2kConnecting = true;
        updateConnectButton(m_ed2kConnected, m_ed2kConnecting);
    }
}

void ServerPanel::connectToRow(ServerRow row)
{
    if (!row.ed3kLink.isEmpty() && m_ed3kInfo.value(QStringLiteral("running")).toBool()
        && !m_serverListModel->isIndexNodeConnected(row))
        connectToIndexNode(row.numericIp, row.addr, row.port);
    connectToServer(row.numericIp, row.addr, row.port);
}

void ServerPanel::connectToIndexNode(uint32_t ip, const QString& addr, uint16_t port)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    Ipc::IpcMessage req(Ipc::IpcMsgType::ConnectToServer);
    req.append(static_cast<qint64>(ip));
    req.append(static_cast<qint64>(port));
    req.append(addr);
    req.append(true);
    // the index node before is gone at once, the new one shows with a later poll
    m_ipc->sendRequest(std::move(req), [this](const Ipc::IpcMessage&) { requestNetworkInfo(); });
}

bool ServerPanel::offersIndexNode(const ServerRow& row) const
{
    return m_ed3kInfo.value(QStringLiteral("running")).toBool() && m_serverListModel->isSecondConnection(row);
}

void ServerPanel::disconnectFromServer(uint32_t ip, const QString& addr, uint16_t port)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    Ipc::IpcMessage req(Ipc::IpcMsgType::DisconnectFromServer);
    req.append(static_cast<qint64>(ip));
    req.append(static_cast<qint64>(port));
    req.append(addr);
    m_ipc->sendRequest(std::move(req));
}

void ServerPanel::resetConnectionState()
{
    m_ed2kConnected = m_ed2kConnecting = m_ed2kFirewalled = m_ed2kLowID = false;
    m_ed2kClientID = 0;
    m_ed2kPublicIP = 0;
    m_ed2kPublicCC.clear();
    m_kadCC.clear();
    m_kadRunning = m_kadConnected = m_kadFirewalled = false;
    m_kadUdpFirewalled = m_kadUdpVerified = false;
    m_kadIP = m_kadId = 0;
    m_kadUsers = m_kadUsersExp = m_kadFiles = 0;
    m_ed3kInfo.clear();
    m_serverListModel->setConnectedIndexNodes({});
    m_sharedInfo.clear();
    updateConnectButton(false, false);
    m_serverListModel->setConnectedServer(0);
    refreshMyInfo();
}

void ServerPanel::rememberServerListUrl(const QString& url)
{
    QStringList urls = thePrefs.serverListURLs();
    if (urls.contains(url))
        return;
    urls << url;
    thePrefs.setServerListURLs(urls);
    m_updateUrlCombo->addItem(url);
    m_updateUrlCombo->setCurrentIndex(m_updateUrlCombo->count() - 1);
    if (!m_ipc || !m_ipc->isConnected())
        return;
    Ipc::IpcMessage req(Ipc::IpcMsgType::SetPreferences);
    req.append(QStringLiteral("serverListURLs"));
    req.append(QCborArray::fromStringList(urls));
    m_ipc->sendRequest(std::move(req));
}

} // namespace eMule
