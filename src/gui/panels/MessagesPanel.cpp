#include "pch.h"
/// @file MessagesPanel.cpp
/// @brief Messages tab panel implementation — matches MFC eMule Messages window.

#include "panels/MessagesPanel.h"
#include "panels/ChatNetwork.h"
#include "app/SkinColors.h"

#include "prefs/Preferences.h"

#include "app/IpcClient.h"
#include "app/UiState.h"
#include "controls/FitTextTabBar.h"
#include "controls/FriendListModel.h"
#include "controls/LogTextView.h"
#include "controls/NoNeighbourSelect.h"
#include "utils/Appearance.h"
#include "utils/AsyncMessageBox.h"
#include "utils/ChatEditDialogs.h"
#include "dialogs/AddFriendDialog.h"
#include "utils/StringUtils.h"
#include "dialogs/DetailDialog.h"
#include "dialogs/FindInListDialog.h"
#include "utils/CountryFlags.h"
#include "utils/IpcFeedback.h"
#include "utils/ListActivation.h"
#include "utils/PanelPoller.h"
#include "utils/Smileys.h"
#include "utils/TextLinks.h"
#include "app/SkinIcons.h"


#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QMessageBox>
#include <QCborArray>
#include <QColor>
#include <QContextMenuEvent>
#include <QDateTime>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHostAddress>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMenu>
#include <QPointer>
#include <QPushButton>
#include <QSplitter>
#include <QTabBar>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextBrowser>
#include <QTextDocument>
#include <QUrl>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidgetAction>

#include <algorithm>
#include <memory>

#include "net/Address.h"
#include "friends/FriendConnectProgress.h"
#include "utils/ModalHost.h"

namespace eMule {

using namespace Ipc;

namespace {

// own messages may be changed this long (chat.md §2)
constexpr qint64 kChatEditSecs = 15 * 60;
constexpr qint64 kChatRetractSecs = 60 * 60;

/// marks a log block as an own ed3k message that can be changed
class ChatBlock : public QTextBlockUserData {
public:
    explicit ChatBlock(quint64 id) : id(id) {}
    quint64 id;
};

/// zero-width spaces every 8 chars so a word-wrapped label can break a long key
QString breakableHash(const QString& hash)
{
    QString out;
    out.reserve(hash.size() + hash.size() / 8);
    for (qsizetype i = 0; i < hash.size(); ++i) {
        if (i > 0 && i % 8 == 0)
            out += QChar(0x200B);
        out += hash[i];
    }
    return out;
}

} // namespace

MessagesPanel::MessagesPanel(QWidget* parent)
    : QWidget(parent)
{
    setupUi();

    // MFC ChatSelector.cpp:93 — unread sessions blink every 1.5 s
    m_blinkTimer = new QTimer(this);
    m_blinkTimer->setInterval(1500);
    connect(m_blinkTimer, &QTimer::timeout, this, [this] {
        m_blinkOn = !m_blinkOn;
        refreshNotifyCues();
    });
}

MessagesPanel::~MessagesPanel() = default;

void MessagesPanel::setIpcClient(IpcClient* client)
{
    m_ipc = client;
    m_ed2kNet = std::make_unique<Ed2kChatNetwork>(client);
    m_ed3kNet = std::make_unique<Ed3kChatNetwork>(client);

    connect(m_ipc, &IpcClient::connected, this, [this]() {
        requestFriendList();
    });
    connect(m_ipc, &IpcClient::connected, this, &MessagesPanel::updateSendState);
    connect(m_ipc, &IpcClient::disconnected, this, &MessagesPanel::updateSendState);

    connect(m_ipc, &IpcClient::chatStateReceived,
            this, &MessagesPanel::onChatStatePush);
    connect(m_ipc, &IpcClient::chatCaptchaReceived,
            this, &MessagesPanel::onChatCaptchaPush);
    connect(m_ipc, &IpcClient::chatCaptchaResultReceived,
            this, &MessagesPanel::onChatCaptchaResultPush);
    connect(m_ipc, &IpcClient::chatMessageReceived,
            this, &MessagesPanel::onChatMessagePush);
    connect(m_ipc, &IpcClient::friendListChanged,
            this, &MessagesPanel::onFriendListPush);
    // ed3k friends and chat in the same panel (ChatNetwork)
    connect(m_ipc, &IpcClient::ed3kFriendsChanged,
            this, &MessagesPanel::onFriendListPush);
    connect(m_ipc, &IpcClient::ed3kChatMessageReceived,
            this, &MessagesPanel::onEd3kChatMessagePush);
    connect(m_ipc, &IpcClient::ed3kChatStateReceived,
            this, &MessagesPanel::onEd3kChatStatePush);
    connect(m_ipc, &IpcClient::ed3kChatFailed,
            this, &MessagesPanel::onEd3kChatFailedPush);
    connect(m_ipc, &IpcClient::ed3kFriendRequestReceived,
            this, &MessagesPanel::onEd3kFriendRequestPush);

    // Start refresh timer
    // Only the friend list is polled. Incoming chat arrives on its own push, so
    // messages still land while this tab is hidden.
    m_poller = new PanelPoller(this, [this] { onRefreshTimer(); });
    m_poller->setInterval(5000);
    m_poller->setEnabled(true);

    if (m_ipc->isConnected())
        requestFriendList();
}

void MessagesPanel::setCustomFont(const QFont& font)
{
    if (m_chatBrowser)
        m_chatBrowser->setFont(font);
}

void MessagesPanel::showFirstUnread()
{
    for (int i = 0; i < m_chatTabBar->count(); ++i) {
        if (m_notifyHashes.contains(m_chatTabBar->tabData(i).toString())) {
            m_chatTabBar->setCurrentIndex(i);   // onChatTabChanged clears the notify
            return;
        }
    }
}

void MessagesPanel::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    if (m_splitDefaultPending && m_splitter->width() > 0) {
        m_splitDefaultPending = false;
        const int w = m_splitter->width();
        m_splitter->setSizes({w / 4, w - w / 4});
    }
    // The session on screen counts as read once the panel is (ChatSelector::ShowChat)
    if (!m_activeFriendHash.isEmpty())
        setNotify(m_activeFriendHash, false);
}

// ---------------------------------------------------------------------------
// Private slots
// ---------------------------------------------------------------------------

// MFC CChatWnd::OnLvnItemActivateFriendList / OnNmClickFriendList (ChatWnd.cpp:95, :388):
// a click only refreshes the info box. A chat opens through "Send Message".
void MessagesPanel::onFriendClicked(const QModelIndex& index)
{
    updateInfoSection(index.isValid() ? index.row() : -1);
}

void MessagesPanel::onSendClicked()
{
    if (!canSend())
        return;

    const QString text = m_messageInput->text().trimmed();

    // The reply can land after a tab switch, so the echo goes to the hash we sent to.
    const QString target = m_activeFriendHash;
    // was: IpcMessage(SendChatMessage) here; now per network (ChatNetwork::send), which
    // also reads an Error reply as a failure
    networkFor(target).send(target, text, [self = QPointer<MessagesPanel>(this), target, text](bool ok, quint64 id) {
        if (!self)
            return;
        if (!ok)
            self->appendChatStatus(target, tr(" ...failed"));
        else
            self->appendChatMessage(target, tr("Me"), text, true, id);
        if (target == self->m_activeFriendHash)
            self->updateChatDisplay();
    });

    m_inputHistory[target].add(text);
    m_messageInput->clear();
}

bool MessagesPanel::eventFilter(QObject* obj, QEvent* event)
{
    if (m_chatBrowser && obj == m_chatBrowser->viewport() && event->type() == QEvent::ContextMenu) {
        auto* ce = static_cast<QContextMenuEvent*>(event);
        const auto* block = dynamic_cast<const ChatBlock*>(m_chatBrowser->cursorForPosition(ce->pos()).block().userData());
        if (block) {
            showChatMenu(ce);
            return true;
        }
    }
    if (obj == m_messageInput && event->type() == QEvent::KeyPress) {
        const auto* ke = static_cast<QKeyEvent*>(event);
        if (ke->key() == Qt::Key_Up || ke->key() == Qt::Key_Down) {
            if (!m_activeFriendHash.isEmpty()) {
                if (const auto text = m_inputHistory[m_activeFriendHash].scroll(
                        ke->key() == Qt::Key_Down))
                    m_messageInput->setText(*text);
            }
            return true;
        }
    }
    return QWidget::eventFilter(obj, event);
}

void MessagesPanel::onCloseClicked()
{
    const int current = m_chatTabBar->currentIndex();
    if (current < 0)
        return;
    closeChatTab(current);
}

void MessagesPanel::onRefreshTimer()
{
    if (m_ipc && m_ipc->isConnected())
        requestFriendList();
}

void MessagesPanel::onFriendContextMenu(const QPoint& pos)
{
    m_contextMenu->exec(m_friendListView->viewport()->mapToGlobal(pos));
}

void MessagesPanel::onChatMessagePush(const IpcMessage& msg)
{
    receiveChatMessage(msg.fieldString(0), msg.fieldString(1), msg.fieldString(2));
}

void MessagesPanel::receiveChatMessage(const QString& senderHash, const QString& senderName,
                                       const QString& message, quint64 id)
{
    appendChatMessage(senderHash, senderName, message, false, id);

    // A new session opens behind the one being read (MFC StartSession(sender, false));
    // the first tab becomes current on its own.
    const bool newSession = findTabByHash(senderHash) < 0;
    if (newSession)
        openChatTab(senderHash, senderName, /*activate*/ false);

    if (senderHash == m_activeFriendHash)
        updateChatDisplay();

    // MFC ChatSelector.cpp:239-248: flag it unless it is the session on screen
    if (senderHash != m_activeFriendHash || !isVisible()) {
        setNotify(senderHash, true);
        emit unseenChatMessage(senderName, message, newSession);
    }
}

void MessagesPanel::onFriendListPush(const IpcMessage& /*msg*/)
{
    requestFriendList();
}

// [node, name, text, id, edits, retract]: an ed3k chat keyed "ed3k:<node>"; a stranger by its node
void MessagesPanel::onEd3kChatMessagePush(const IpcMessage& msg)
{
    const QString node = msg.fieldString(0);
    if (node.isEmpty())
        return;
    const QString name = msg.fieldString(1);
    // chat.md §2: a change of a message held; else shown as any
    if (const auto edits = quint64(msg.fieldInt(4)); edits != 0
        && applyChatChange(FriendListModel::ed3kKey(node), edits, msg.fieldString(2), msg.fieldBool(5), false))
        return;
    receiveChatMessage(FriendListModel::ed3kKey(node),
                       name.isEmpty() ? tr("ed3k %1").arg(node.left(8)) : name, msg.fieldString(2),
                       quint64(msg.fieldInt(3)));
}

void MessagesPanel::onEd3kChatStatePush(const IpcMessage& msg)
{
    const QString node = msg.fieldString(0);
    if (!node.isEmpty())
        showChatProgress(FriendListModel::ed3kKey(node), static_cast<int>(msg.fieldInt(1)));
}

// [node, id, why, retryAfter]: ED3K_ASK_* (1 no chat, 2 refused, 3 unreachable, 4 lost, 5 bad)
void MessagesPanel::onEd3kChatFailedPush(const IpcMessage& msg)
{
    const QString key = FriendListModel::ed3kKey(msg.fieldString(0));
    if (findTabByHash(key) < 0)
        return;
    QString text;
    switch (msg.fieldInt(2)) {
    case 1:  text = tr(" ...failed: the peer does not chat"); break;
    case 2:  text = msg.fieldInt(3) > 0
                 ? tr(" ...failed: refused, try again in %1 s").arg(msg.fieldInt(3))
                 : tr(" ...failed: refused"); break;
    case 3:  text = tr(" ...failed: not reachable"); break;
    default: text = tr(" ...failed"); break;
    }
    appendChatStatus(key, text);
    if (key == m_activeFriendHash)
        updateChatDisplay();
}

void MessagesPanel::onEd3kFriendRequestPush(const IpcMessage& msg)
{
    askEd3kFriendRequest(msg.fieldString(0), msg.fieldString(1), msg.fieldString(2));
}

// ---------------------------------------------------------------------------
// Private helpers
// ---------------------------------------------------------------------------

void MessagesPanel::setupUi()
{
    auto* mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);

    m_splitter = new QSplitter(Qt::Horizontal, this);
    mainLayout->addWidget(m_splitter);

    // --- Left panel: Friends list + Info ---
    auto* leftWidget = new QWidget(this);
    auto* leftLayout = new QVBoxLayout(leftWidget);
    leftLayout->setContentsMargins(4, 2, 0, 2);

    // Friends header with icon
    auto* friendsHeader = new QHBoxLayout;
    auto* friendsIcon = new QLabel(leftWidget);
    setSkinPixmap(friendsIcon, QStringLiteral(":/icons/User.ico"));
    friendsHeader->addWidget(friendsIcon);
    m_friendsLabel = new QLabel(tr("Friends (0)"), leftWidget);
    auto headerFont = m_friendsLabel->font();
    headerFont.setBold(true);
    m_friendsLabel->setFont(headerFont);
    friendsHeader->addWidget(m_friendsLabel);
    friendsHeader->addStretch();
    leftLayout->addLayout(friendsHeader);

    // Friend list view
    m_friendModel = new FriendListModel(this);
    m_friendListView = new NoNeighbourSelect<QListView>(leftWidget);
    m_friendListView->setModel(m_friendModel);
    SkinColors::bind(m_friendListView, {QStringLiteral("FriendsLv"), QStringLiteral("DefLv")}, true);
    m_friendListView->setSelectionMode(QAbstractItemView::SingleSelection);
    m_friendListView->setContextMenuPolicy(Qt::CustomContextMenu);
    CountryFlags::bindFlagColumn(m_friendListView);
    leftLayout->addWidget(m_friendListView, 1);

    connect(m_friendListView, &QListView::clicked,
            this, &MessagesPanel::onFriendClicked);
    connect(m_friendListView->selectionModel(), &QItemSelectionModel::currentChanged,
            this, &MessagesPanel::onFriendClicked);
    // MFC CFriendListCtrl::OnNmDblClk (FriendListCtrl.cpp:232-238)
    connect(m_friendListView, &QListView::doubleClicked, this,
            [this](const QModelIndex& index) { showFriendDetails(index); });
    connect(m_friendListView, &QWidget::customContextMenuRequested,
            this, &MessagesPanel::onFriendContextMenu);

    // MFC CFriendListCtrl (srchybrid/FriendListCtrl.cpp:200): Enter and Alt+Enter both
    // open the friend's details.
    // FriendListCtrl.cpp:253 PreTranslateMessage: Del removes, Insert adds. The general-
    // purpose find (Ctrl+F / F3) selects like a click, so the info pane follows.
    ListKeyHandlers keys;
    keys.activate = [this](const QModelIndex& index) { showFriendDetails(index); };
    keys.details = [this](const QModelIndex& index) { showFriendDetails(index); };
    keys.remove = [this] { removeSelectedFriend(); };
    keys.insert = [this] { showAddFriendDialog(); };
    keys.rename = [this] { renameSelectedFriend(); };
    keys.find = true;
    keys.found = [this](const QModelIndex& index) { onFriendClicked(index); };
    bindListKeys(m_friendListView, std::move(keys));

    // Info section
    auto* infoGroup = new QGroupBox(tr("Info"), leftWidget);
    auto* infoLayout = new QVBoxLayout(infoGroup);
    infoLayout->setSpacing(2);

    auto makeInfoRow = [&](const QString& label) -> QLabel* {
        auto* row = new QHBoxLayout;
        auto* lbl = new QLabel(label, infoGroup);
        lbl->setStyleSheet(QStringLiteral("font-weight: bold;"));
        auto* val = new QLabel(QStringLiteral("-"), infoGroup);
        val->setWordWrap(true);   // long ed3k keys must not pin the splitter
        val->setMinimumWidth(0);
        row->addWidget(lbl, 0, Qt::AlignTop);
        row->addWidget(val, 1);
        infoLayout->addLayout(row);
        return val;
    };

    m_infoName       = makeInfoRow(tr("Name:"));
    m_infoHash       = makeInfoRow(tr("Hash:"));
    m_infoSoftware   = makeInfoRow(tr("Software:"));
    m_infoIdent      = makeInfoRow(tr("Identification:"));
    m_infoUploaded   = makeInfoRow(tr("Uploaded:"));
    m_infoDownloaded = makeInfoRow(tr("Downloaded:"));

    leftLayout->addWidget(infoGroup);

    m_splitter->addWidget(leftWidget);

    // --- Right panel: Chat area ---
    auto* rightWidget = new QWidget(this);
    auto* rightLayout = new QVBoxLayout(rightWidget);
    rightLayout->setContentsMargins(0, 2, 4, 2);

    // "Messages" static header with icon (matching MFC style)
    auto* messagesHeader = new QHBoxLayout;
    auto* messagesIcon = new QLabel(rightWidget);
    setSkinPixmap(messagesIcon, QStringLiteral(":/icons/Messages.ico"));
    messagesHeader->addWidget(messagesIcon);
    auto* messagesLabel = new QLabel(tr("Messages"), rightWidget);
    auto msgFont = messagesLabel->font();
    msgFont.setBold(true);
    messagesLabel->setFont(msgFont);
    messagesHeader->addWidget(messagesLabel);
    messagesHeader->addStretch();
    rightLayout->addLayout(messagesHeader);

    // Per-friend chat tab bar (hidden when no chats are open)
    m_chatTabBar = new FitTextTabBar(rightWidget);
    m_chatTabBar->setTabsClosable(true);
    m_chatTabBar->setVisible(false);
    connect(m_chatTabBar, &QTabBar::currentChanged,
            this, &MessagesPanel::onChatTabChanged);
    connect(m_chatTabBar, &QTabBar::tabCloseRequested,
            this, &MessagesPanel::onChatTabCloseRequested);
    m_chatTabBar->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_chatTabBar, &QWidget::customContextMenuRequested,
            this, &MessagesPanel::onChatTabContextMenu);
    rightLayout->addWidget(m_chatTabBar, 0, Qt::AlignLeft);

    // Chat browser
    m_chatBrowser = new LogTextView(rightWidget);
    m_chatBrowser->setReadOnly(true);
    m_chatBrowser->viewport()->installEventFilter(this);   // Edit, Delete (chat.md §2)
    SkinColors::bind(m_chatBrowser, {QStringLiteral("Chat")});
    // A friend's ed2k:// link has to reach the importer, not the OS.
    TextLinks::wireLinkClicks(m_chatBrowser, this,
                              [this](const QString& link) { emit linkActivated(link); });
    rightLayout->addWidget(m_chatBrowser, 1);

    // Message input + buttons
    auto* inputLayout = new QHBoxLayout;

    m_smileyBtn = new QToolButton(rightWidget);
    m_smileyBtn->setIcon(skinIcon(QStringLiteral(":/smileys/Smiley_Smile.ico")));
    m_smileyBtn->setIconSize(QSize(20, 20));
    m_smileyBtn->setAutoRaise(true);
    m_smileyBtn->setToolTip(tr("Smileys"));
    connect(m_smileyBtn, &QToolButton::clicked, this, &MessagesPanel::showSmileySelector);
    inputLayout->addWidget(m_smileyBtn);

    m_messageInput = new QLineEdit(rightWidget);
    m_messageInput->setPlaceholderText(tr("Type a message..."));
    inputLayout->addWidget(m_messageInput, 1);

    m_sendBtn = new QPushButton(tr("Send"), rightWidget);
    m_closeBtn = new QPushButton(tr("Close"), rightWidget);
    inputLayout->addWidget(m_sendBtn);
    inputLayout->addWidget(m_closeBtn);
    rightLayout->addLayout(inputLayout);

    connect(m_sendBtn, &QPushButton::clicked, this, &MessagesPanel::onSendClicked);
    connect(m_closeBtn, &QPushButton::clicked, this, &MessagesPanel::onCloseClicked);
    connect(m_messageInput, &QLineEdit::textChanged, this, &MessagesPanel::updateSendState);
    updateSendState();
    connect(m_messageInput, &QLineEdit::returnPressed, this, &MessagesPanel::onSendClicked);
    m_messageInput->installEventFilter(this);

    m_splitter->addWidget(rightWidget);

    // Default split: ~25% friends, ~75% chat
    m_splitter->setStretchFactor(0, 1);
    m_splitter->setStretchFactor(1, 3);

    m_splitDefaultPending = !theUiState.bindMessagesSplitter(m_splitter);

    // --- Context menu ---
    m_contextMenu = new QMenu(this);

    // MFC CFriendListCtrl::OnContextMenu (FriendListCtrl.cpp:143-169): "Details..."
    // leads, only with a selection; no separators.
    auto* detailsAction = showListKey(m_contextMenu->addAction(
        skinIcon(QStringLiteral(":/icons/UserDetails.ico")), tr("&Details...")), ListKey::Details);
    connect(detailsAction, &QAction::triggered, this,
            [this] { showFriendDetails(m_friendListView->currentIndex()); });

    auto* addAction = showListKey(m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/UserAdd.ico")), tr("Add...")), ListKey::Insert);
    connect(addAction, &QAction::triggered, this, &MessagesPanel::showAddFriendDialog);

    auto* removeAction = showListKey(m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/UserDelete.ico")), tr("Remove")), ListKey::Remove);
    connect(removeAction, &QAction::triggered, this, &MessagesPanel::removeSelectedFriend);

    // no MFC original: a name of the user's own, for both networks and paired phones
    auto* renameAction = showListKey(m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/FileRename.ico")), tr("Rename...")), ListKey::Rename);
    connect(renameAction, &QAction::triggered, this, &MessagesPanel::renameSelectedFriend);

    auto* sendMsgAction = m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/UserMessage.ico")), tr("Send &Message"));
    connect(sendMsgAction, &QAction::triggered, this, [this]() {
        if (const FriendRow* row = m_friendModel->rowAt(m_friendListView->currentIndex().row()))
            startSession(row->hash, !row->name.isEmpty() ? row->name
                                    : row->network == FriendNetwork::Ed3k ? tr("ed3k %1").arg(row->node.left(8))
                                    : row->id.isEmpty() ? row->addr
                                                        : QString());
    });

    auto* viewSharedAction = m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/SharedFilesList.ico")), tr("&View Shared Files"));
    connect(viewSharedAction, &QAction::triggered, this, [this]() {
        if (!IpcFeedback::requireConnection(m_ipc, tr("cannot view shared files.")))
            return;
        const auto sel = m_friendListView->currentIndex();
        if (!sel.isValid())
            return;
        const auto* row = m_friendModel->rowAt(sel.row());
        if (!row)
            return;

        IpcMessage msg(IpcMsgType::RequestClientSharedFiles);
        msg.append(row->id);
        // a friend added by IP has no hash: the daemon matches address + port
        msg.append(row->addr);
        msg.append(qint64(row->port));
        m_ipc->sendRequest(std::move(msg));
    });

    auto* friendSlotAction = m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/FriendSlot.ico")), tr("Establish Friend Slot"));
    friendSlotAction->setCheckable(true);
    connect(friendSlotAction, &QAction::triggered, this, [this, friendSlotAction]() {
        const auto sel = m_friendListView->currentIndex();
        if (!sel.isValid())
            return;
        const auto* row = m_friendModel->rowAt(sel.row());
        if (!row)
            return;
        // one friend slot for both networks (the daemon clears the other's)
        auto& net = row->network == FriendNetwork::Ed3k ? *m_ed3kNet : *m_ed2kNet;
        net.setFriendSlot(*row, friendSlotAction->isChecked(), [self = QPointer<MessagesPanel>(this)] {
            if (self)
                self->requestFriendList();
        });
    });

    auto* findAction = showListKey(m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/Search.ico")), tr("Find...")), ListKey::Find);
    connect(findAction, &QAction::triggered, this, &MessagesPanel::showFindDialog);

    // ed3k (no MFC original): this node's friend link with a request value, to hand out
    auto* copyEd3kLinkAction = m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/Copy.ico")),
                                                        tr("Copy my ed3k friend link"));
    connect(copyEd3kLinkAction, &QAction::triggered, this, &MessagesPanel::copyMyEd3kLink);

    // Update context menu state before showing
    connect(m_contextMenu, &QMenu::aboutToShow, this,
            [this, detailsAction, removeAction, renameAction, sendMsgAction, viewSharedAction,
             friendSlotAction, findAction, copyEd3kLinkAction]() {
        const bool hasSel = m_friendListView->currentIndex().isValid();
        const FriendRow* selRow = hasSel ? m_friendModel->rowAt(m_friendListView->currentIndex().row()) : nullptr;
        const bool ed3kRow = selRow && selRow->network == FriendNetwork::Ed3k;
        detailsAction->setVisible(hasSel);
        removeAction->setEnabled(hasSel);
        renameAction->setEnabled(hasSel);
        sendMsgAction->setEnabled(hasSel);
        // not for a linked client that refuses it (FriendListCtrl.cpp:160); no client for ed3k
        viewSharedAction->setEnabled(hasSel && !m_infoNoViewShared && !ed3kRow);
        // was: eD2K only; ed3k has its own friend slot now (friend.md §4: local policy)
        // friendSlotAction->setEnabled(hasSel && !ed3kRow);
        friendSlotAction->setEnabled(hasSel);
        findAction->setEnabled(m_friendModel->rowCount() > 0);
        copyEd3kLinkAction->setVisible(m_ed3kRunning);

        if (hasSel) {
            const auto* row = m_friendModel->rowAt(m_friendListView->currentIndex().row());
            friendSlotAction->setChecked(row && row->friendSlot);
        }
    });
}

void MessagesPanel::requestFriendList()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    // was: GetFriends here; now each network asks for its own rows (ChatNetwork)
    m_ed2kNet->requestFriends(this, [this](const QCborArray& friends, const QCborMap&) {
        const QString sel = saveSelection();
        m_friendModel->refreshFromCborArray(friends);
        m_friendsLabel->setText(tr("Friends (%1)").arg(m_friendModel->rowCount()));
        for (int i = m_chatTabBar->count() - 1; i >= 0; --i) {
            const QString key = m_chatTabBar->tabData(i).toString();
            if (const QString now = m_friendModel->currentKey(key); now != key)
                moveChat(key, now);
        }
        restoreSelection(m_friendModel->currentKey(sel));
        updateTabNames();
    });
    m_ed3kNet->requestFriends(this, [this](const QCborArray& friends, const QCborMap& all) {
        const QString sel = saveSelection();
        m_ed3kRunning = all.value(QStringLiteral("running")).toBool();
        m_friendModel->refreshEd3k(friends);
        m_friendsLabel->setText(tr("Friends (%1)").arg(m_friendModel->rowCount()));
        restoreSelection(sel);
        updateTabNames();
        // requests that came while no GUI was connected
        for (const QCborValue& v : all.value(QStringLiteral("requests")).toArray()) {
            const QCborMap r = v.toMap();
            askEd3kFriendRequest(r.value(QStringLiteral("key")).toString(),
                                 r.value(QStringLiteral("node")).toString(),
                                 r.value(QStringLiteral("text")).toString());
        }
    });
}

// MFC CChatWnd::ShowFriendMsgDetails (srchybrid/ChatWnd.cpp:107-159)
void MessagesPanel::updateInfoSection(int row)
{
    const auto* r = row >= 0 ? m_friendModel->rowAt(row) : nullptr;
    const QString none = QStringLiteral("-");
    const QString unknown = QStringLiteral("?");
    m_infoNoViewShared = false;
    if (!r) {
        m_infoShownHash.clear();
        for (QLabel* label : {m_infoName, m_infoHash, m_infoSoftware, m_infoIdent,
                              m_infoUploaded, m_infoDownloaded})
            label->setText(none);
        return;
    }

    if (r->network == FriendNetwork::Ed3k) {
        // no client behind an ed3k friend: its key and how far the friendship is
        m_infoShownHash = r->hash;
        m_infoName->setText(r->name.isEmpty() ? unknown : r->name);
        m_infoHash->setText(breakableHash(r->id));
        // a paired phone proved its key when it was paired; it confirms no friendship and
        // transfers no files of its own
        if (r->paired) {
            const QString notApplicable = tr("Not applicable");
            m_infoSoftware->setText(QStringLiteral("qDonkey"));
            m_infoIdent->setText(tr("Paired phone"));
            m_infoUploaded->setText(notApplicable);
            m_infoDownloaded->setText(notApplicable);
            return;
        }
        m_infoSoftware->setText(QStringLiteral("ed3k"));
        m_infoIdent->setText(r->asking ? tr("Request pending")
                             : r->mutual ? tr("Successful")
                                         : tr("Not confirmed"));
        m_infoUploaded->setText(none);
        m_infoDownloaded->setText(none);
        return;
    }

    // What the friend entry knows; the linked client, if there is one, fills the rest
    const bool sameFriend = m_infoShownHash == r->hash;
    m_infoShownHash = r->hash;
    m_infoName->setText(r->name.isEmpty() ? unknown : r->name);
    m_infoHash->setText(r->id.isEmpty() ? unknown : breakableHash(r->id));
    if (!sameFriend) {
        for (QLabel* label : {m_infoSoftware, m_infoIdent, m_infoUploaded, m_infoDownloaded})
            label->setText(unknown);
    }
    if (!m_ipc || !m_ipc->isConnected() || r->id.isEmpty())
        return;

    IpcMessage msg(IpcMsgType::GetClientDetails);
    msg.append(r->hash);
    m_ipc->sendRequest(std::move(msg),
        [self = QPointer<MessagesPanel>(this), hash = r->hash](const IpcMessage& resp) {
            if (!self || self->m_infoShownHash != hash || !resp.isValid())
                return;
            const QString unknown = QStringLiteral("?");
            if (!resp.fieldBool(0)) {   // offline: no client behind the friend
                for (QLabel* label : {self->m_infoSoftware, self->m_infoIdent,
                                      self->m_infoUploaded, self->m_infoDownloaded})
                    label->setText(unknown);
                return;
            }
            const QCborMap d = resp.field(1).toMap();
            const QString name = d.value(QStringLiteral("userName")).toString();
            if (!name.isEmpty())
                self->m_infoName->setText(name);
            const QString software = d.value(QStringLiteral("software")).toString();
            self->m_infoSoftware->setText(software.isEmpty() ? unknown : software);
            self->m_infoNoViewShared = d.value(QStringLiteral("noViewSharedFiles")).toBool();
            if (!d.value(QStringLiteral("creditsKnown")).toBool()) {
                for (QLabel* label : {self->m_infoIdent, self->m_infoUploaded,
                                      self->m_infoDownloaded})
                    label->setText(unknown);
                return;
            }
            const QString ident = d.value(QStringLiteral("identification")).toString();
            self->m_infoIdent->setText(ident == QLatin1String("ok") ? tr("Successful")
                                       : ident == QLatin1String("pending") ? tr("Pending")
                                       : ident == QLatin1String("failed") ? tr("Invalid")
                                       : tr("Not supported or disabled"));
            self->m_infoUploaded->setText(formatByteSize(
                static_cast<uint64>(d.value(QStringLiteral("uploadedTotal")).toInteger())));
            self->m_infoDownloaded->setText(formatByteSize(
                static_cast<uint64>(d.value(QStringLiteral("downloadedTotal")).toInteger())));
        });
}

// MFC CFriendListCtrl::ShowFriendDetails (FriendListCtrl.cpp:240-251): the client
// sheet while the friend is linked to a client, else the friend's own sheet.
void MessagesPanel::showFriendDetails(const QModelIndex& index)
{
    const FriendRow* row = m_friendModel->rowAt(index.row());
    if (!row)
        return;
    const FriendRow copy = *row;
    const auto showSheet = [self = QPointer<MessagesPanel>(this), copy] {
        if (!self)
            return;
        auto* dlg = new AddFriendDialog(self);
        dlg->setAttribute(Qt::WA_DeleteOnClose);
        dlg->showFriend(copy.name, copy.id,   // empty: added by IP, hash not known
                        copy.hasAddress() ? copy.addr : QString(),
                        copy.port, copy.kadID, copy.lastSeen);
        dlg->show();   // not exec(): this may run inside an IPC reply
    };
    if (row->id.isEmpty() || row->network == FriendNetwork::Ed3k)
        showSheet();   // ed3k: the friend's own sheet, its key as the hash
    else
        showClientDetails(this, m_ipc, row->hash, {}, showSheet);
}

// MFC CChatSelector::OnContextMenu (srchybrid/ChatSelector.cpp:572-610)
void MessagesPanel::onChatTabContextMenu(const QPoint& pos)
{
    const int tab = m_chatTabBar->tabAt(pos);
    if (tab < 0)
        return;
    const QString hash = m_chatTabBar->tabData(tab).toString();
    const int friendRow = m_friendModel->findByHash(hash);
    const bool isFriend = friendRow >= 0;
    // a chat by address has no hash to ask for or to add
    QString addr;
    int port = 0;
    const bool ed2k = networkFor(hash).hasClientDetails()
                      && !FriendListModel::parseAddressKey(hash, addr, port);

    QMenu menu(this);
    if (ed2k)
        menu.addAction(skinIcon(QStringLiteral(":/icons/UserDetails.ico")), tr("&Details..."), this,
                       [this, hash] { showClientDetails(this, m_ipc, hash); });
    else if (isFriend)
        menu.addAction(skinIcon(QStringLiteral(":/icons/UserDetails.ico")), tr("&Details..."), this,
                       [this, friendRow] { showFriendDetails(m_friendModel->index(friendRow, 0)); });
    // an ed3k stranger has no key to add: only a link makes a friend (friend.md §1)
    if (!isFriend && ed2k) {
        menu.addAction(skinIcon(QStringLiteral(":/icons/UserAdd.ico")), tr("Add to friends list"),
                       this, [this, hash, name = m_chatTabBar->tabText(tab)] {
            if (!m_ipc || !m_ipc->isConnected())
                return;
            // hash and name only: the daemon takes the address from the client
            IpcMessage msg(IpcMsgType::AddFriend);
            msg.append(hash);
            msg.append(name);
            msg.append(qint64(0));
            msg.append(qint64(0));
            msg.append(QString());
            m_ipc->sendRequest(std::move(msg), [self = QPointer<MessagesPanel>(this)](const IpcMessage&) {
                if (self)
                    self->requestFriendList();
            });
        });
    } else if (isFriend) {
        menu.addAction(skinIcon(QStringLiteral(":/icons/UserDelete.ico")), tr("Remove"),
                       this, [this, hash] {
            // was: IpcMessage(RemoveFriend) with the hash; now per network
            const FriendRow* row = m_friendModel->rowAt(m_friendModel->findByHash(hash));
            if (!row)
                return;
            networkFor(hash).removeFriend(*row, [self = QPointer<MessagesPanel>(this)] {
                if (self)
                    self->requestFriendList();
            });
        });
    }
    menu.addAction(tr("Close"), this, [this, hash] {
        if (const int now = findTabByHash(hash); now >= 0)
            closeChatTab(now);
    });
    menu.exec(m_chatTabBar->mapToGlobal(pos));
}

void MessagesPanel::updateChatDisplay()
{
    // The pane is rebuilt from history on every message. Same chat and the user
    // scrolled up: keep the position, as MFC's chat log does; else show the end.
    const bool keepPosition = m_displayedFriendHash == m_activeFriendHash
                              && !m_chatBrowser->isFollowing();
    const int scrollValue = m_chatBrowser->verticalScrollBar()->value();
    m_displayedFriendHash = m_activeFriendHash;

    const QList<ChatMsg> msgs = m_chatHistory.value(m_activeFriendHash);
    // Only new messages at the end: add those. An edit, a deletion, another chat, other
    // colours: all again. was: always all, links and smileys of a long chat per message
    const size_t look = qHash(m_activeFriendHash, qHash(roleColorName(TextRole::Info),
        size_t(thePrefs.showSmileys()) | size_t(thePrefs.chatWebLinks()) << 1 | size_t(isDarkScheme()) << 2));
    QList<size_t> hashes;
    hashes.reserve(msgs.size());
    for (const auto& msg : msgs)
        hashes.append(qHashMulti(look, msg.text, msg.sender, msg.timestamp, msg.outgoing, msg.system, msg.edited,
                                 msg.retracted, msg.id, msg.image.cacheKey()));
    const bool append = !m_displayedMsgs.isEmpty() && m_displayedMsgs.size() <= hashes.size()
                        && std::equal(m_displayedMsgs.cbegin(), m_displayedMsgs.cend(), hashes.cbegin());
    const qsizetype first = append ? m_displayedMsgs.size() : 0;
    m_displayedMsgs = hashes;
    if (!append)
        m_chatBrowser->clear();

    if (m_activeFriendHash.isEmpty())
        return;

    int imageNo = 0;
    for (qsizetype i = 0; i < first; ++i)
        imageNo += msgs[i].system && !msgs[i].image.isNull() ? 1 : 0;
    for (qsizetype n = first; n < msgs.size(); ++n) {
        const ChatMsg& msg = msgs[n];
        const QString ts = QDateTime::fromSecsSinceEpoch(msg.timestamp)
                               .toString(QStringLiteral("HH:mm:ss"));
        if (msg.system) {
            // No sender, no linkifying: this is us narrating the connection attempt.
            m_chatBrowser->append(
                QStringLiteral("<font color='gray'>[%1] %2</font>")
                    .arg(ts, msg.text.toHtmlEscaped()));
            if (!msg.image.isNull()) {
                // clear() dropped the document's resources, so register it each time
                const QUrl url(QStringLiteral("captcha://%1").arg(imageNo++));
                m_chatBrowser->document()->addResource(QTextDocument::ImageResource, url,
                                                       msg.image);
                m_chatBrowser->append(QStringLiteral("<img src='%1'>").arg(url.toString()));
            }
            continue;
        }

        const QString color = msg.outgoing
            ? roleColorName(TextRole::Info)
            : themed(QColor(0xCC, 0x00, 0x00), QColor(0xFF, 0x6B, 0x6B)).name();
        // Linkify the raw message; smileys are rendered into the gaps between links
        // only, so a ':/' inside a URL cannot turn into an image (TextLinks.h).
        // "Show smileys" off: the text as typed (MFC ChatSelector.cpp:155)
        const bool smileys = thePrefs.showSmileys();
        const auto render = [smileys](const QString& text) {
            return smileys ? Smileys::render(text) : text.toHtmlEscaped();
        };
        // privacy: web links only when asked (Options › Messages)
        QString escapedText = TextLinks::linkifyChat(msg.text, render, thePrefs.chatWebLinks());
        if (msg.retracted)
            escapedText = QStringLiteral("<font color='gray'>%1</font>").arg(tr("Message deleted").toHtmlEscaped());
        else if (msg.edited)
            escapedText += QStringLiteral(" <font color='gray'>%1</font>").arg(tr("(edited)").toHtmlEscaped());
        QTextDocument* doc = m_chatBrowser->document();
        const int before = doc->isEmpty() ? 0 : doc->blockCount();
        m_chatBrowser->append(
            QStringLiteral("<font color='gray'>[%1]</font> "
                           "<font color='%2'><b>%3:</b></font> %4")
                .arg(ts, color, msg.sender.toHtmlEscaped(), escapedText));
        if (msg.outgoing && msg.id != 0)
            for (QTextBlock b = doc->findBlockByNumber(before); b.isValid(); b = b.next())
                b.setUserData(new ChatBlock(msg.id));
    }

    if (keepPosition)
        m_chatBrowser->restoreScrollValue(scrollValue);
    else
        m_chatBrowser->scrollToBottom();
}

void MessagesPanel::onChatStatePush(const IpcMessage& msg)
{
    // A friend added by IP is keyed by address until its hello; this push comes before
    // any message under the new hash, so the chat moves in time.
    const QString byAddress = FriendListModel::addressKey(msg.fieldString(2), static_cast<int>(msg.fieldInt(3)));
    QString key = msg.fieldString(0);
    if (key.isEmpty())
        key = byAddress;
    else
        moveChat(byAddress, key);
    showChatProgress(key, static_cast<int>(msg.fieldInt(1)));
}

void MessagesPanel::showChatProgress(const QString& friendHash, int progress)
{
    if (friendHash.isEmpty())
        return;

    // No tab, no transcript: the cancellation we ourselves asked for reports Failed, and
    // appending it would re-create the history entry closeChatTab() just dropped.
    if (findTabByHash(friendHash) < 0)
        return;

    QString text;
    switch (static_cast<ChatConnectProgress>(progress)) {
    case ChatConnectProgress::Connecting:     text = tr("*** Connecting");              break;
    case ChatConnectProgress::Authenticating: text = tr("*** Authenticating friend");   break;
    case ChatConnectProgress::SearchingKad:   text = tr("*** Searching friend in Kad"); break;
    case ChatConnectProgress::FoundInKad:     text = tr(" ...found");                   break;
    case ChatConnectProgress::Connected:      text = tr(" ...OK");                      break;
    case ChatConnectProgress::Failed:         text = tr(" ...failed");                  break;
    }

    appendChatStatus(friendHash, text);
    if (friendHash.compare(m_activeFriendHash, Qt::CaseInsensitive) == 0)
        updateChatDisplay();
}

// MFC CChatSelector::ShowCaptchaRequest (srchybrid/ChatSelector.cpp:252-262): the peer
// answers our first message with a picture; the letters go back as an ordinary message.
void MessagesPanel::onChatCaptchaPush(const IpcMessage& msg)
{
    const QString senderHash = msg.fieldString(0);
    const QImage image = QImage::fromData(
        QByteArray::fromBase64(msg.fieldString(2).toLatin1()), "PNG");
    if (senderHash.isEmpty() || image.isNull() || findTabByHash(senderHash) < 0)
        return;

    appendChatStatus(senderHash,
                     tr("*** In order to avoid spam messages, this user requires you to solve "
                        "a captcha before you can send him a message. Please enter the "
                        "letters you see on this image as response:"),
                     image);
    if (senderHash.compare(m_activeFriendHash, Qt::CaseInsensitive) == 0)
        updateChatDisplay();
}

void MessagesPanel::onChatCaptchaResultPush(const IpcMessage& msg)
{
    const QString senderHash = msg.fieldString(0);
    if (senderHash.isEmpty() || findTabByHash(senderHash) < 0)
        return;

    appendChatStatus(senderHash,
                     msg.fieldBool(1)
                         ? tr("*** You have passed the captcha check and the user has "
                              "received your message.")
                         : tr("*** Your response to the captcha was wrong and your message "
                              "has been ignored. You can request a new captcha by sending "
                              "a new message."));
    if (senderHash.compare(m_activeFriendHash, Qt::CaseInsensitive) == 0)
        updateChatDisplay();
}

void MessagesPanel::appendChatStatus(const QString& friendHash, const QString& text,
                                     const QImage& image)
{
    ChatMsg cm;
    cm.text = text;
    cm.image = image;
    cm.system = true;
    cm.timestamp = QDateTime::currentSecsSinceEpoch();
    m_chatHistory[friendHash].append(std::move(cm));
}

void MessagesPanel::appendChatMessage(const QString& friendHash, const QString& sender,
                                       const QString& text, bool outgoing, quint64 id)
{
    ChatMsg cm;
    cm.id = id;
    cm.sender = sender;
    cm.text = text;
    cm.outgoing = outgoing;
    cm.timestamp = QDateTime::currentSecsSinceEpoch();
    m_chatHistory[friendHash].append(std::move(cm));
}

bool MessagesPanel::applyChatChange(const QString& key, quint64 id, const QString& text, bool retract, bool outgoing)
{
    const auto it = m_chatHistory.find(key);
    if (it == m_chatHistory.end())
        return false;
    for (ChatMsg& m : *it) {
        if (m.system || m.id != id || m.outgoing != outgoing)
            continue;
        if (!m.retracted) {   // final
            m.retracted = retract;
            m.edited = !retract;
            m.text = retract ? QString() : text;
            if (key == m_activeFriendHash)
                updateChatDisplay();
        }
        return true;
    }
    return false;
}

void MessagesPanel::showChatMenu(QContextMenuEvent* event)
{
    const auto* block = dynamic_cast<const ChatBlock*>(m_chatBrowser->cursorForPosition(event->pos()).block().userData());
    const std::unique_ptr<QMenu> menu(m_chatBrowser->createStandardContextMenu(event->pos()));
    if (block) {
        const QString key = m_activeFriendHash;
        const quint64 id = block->id;
        const auto history = m_chatHistory.value(key);
        const auto msg = std::ranges::find_if(history, [id](const ChatMsg& m) { return m.outgoing && m.id == id; });
        const qint64 age = msg != history.cend() && !msg->retracted ? QDateTime::currentSecsSinceEpoch() - msg->timestamp : kChatRetractSecs + 1;
        if (age <= kChatRetractSecs) {
            QAction* first = menu->actions().value(0);
            if (age <= kChatEditSecs) {
                auto* edit = new QAction(tr("Edit..."), menu.get());
                connect(edit, &QAction::triggered, this, [this, key, id] { changeChatMessage(key, id, false); });
                menu->insertAction(first, edit);
            }
            auto* del = new QAction(tr("Delete message..."), menu.get());
            connect(del, &QAction::triggered, this, [this, key, id] { changeChatMessage(key, id, true); });
            menu->insertAction(first, del);
            menu->insertSeparator(first);
        }
    }
    m_chatBrowser->addAutoScrollAction(menu.get());
    menu->exec(event->globalPos());
}

void MessagesPanel::changeChatMessage(const QString& key, quint64 id, bool retract)
{
    const auto send = [self = QPointer<MessagesPanel>(this), key, id, retract](const QString& text) {
        if (!self || !self->m_ipc || !self->m_ipc->isConnected())
            return;
        self->networkFor(key).change(key, id, text, retract, [self, key, id, text, retract](bool ok) {
            if (!self)
                return;
            if (ok) {
                self->applyChatChange(key, id, text, retract, true);
                return;
            }
            self->appendChatStatus(key, tr(" ...failed"));
            if (key == self->m_activeFriendHash)
                self->updateChatDisplay();
        });
    };
    if (retract) {
        auto* box = new QMessageBox(QMessageBox::Question, tr("Delete message"), ChatEditDialogs::deleteText(),
                                    QMessageBox::Yes | QMessageBox::No, this);
        box->setAttribute(Qt::WA_DeleteOnClose);
        box->setDefaultButton(QMessageBox::No);
        connect(box, &QMessageBox::finished, this, [send](int answer) {
            if (answer == QMessageBox::Yes)
                send({});
        });
        box->open();
        return;
    }
    const auto history = m_chatHistory.value(key);
    const auto msg = std::ranges::find_if(history, [id](const ChatMsg& m) { return m.outgoing && m.id == id; });
    if (msg != history.cend())
        ChatEditDialogs::editText(this, msg->text, send);
}

QString MessagesPanel::saveSelection() const
{
    const auto idx = m_friendListView->currentIndex();
    if (!idx.isValid())
        return {};
    const auto* row = m_friendModel->rowAt(idx.row());
    return row ? row->hash : QString();
}

void MessagesPanel::restoreSelection(const QString& key)
{
    if (key.isEmpty())
        return;
    const int row = m_friendModel->findByHash(key);
    if (row >= 0) {
        m_friendListView->setCurrentIndex(m_friendModel->index(row, 0));
    }
}

void MessagesPanel::showAddFriendDialog()
{
    runAddFriendDialog({});
}

void MessagesPanel::addEd3kFriendLink(const QString& link)
{
    runAddFriendDialog(link);
}

void MessagesPanel::runAddFriendDialog(const QString& ed3kLink)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    AddFriendDialog dlg(this);
    // The dialog waits for the daemon's verdict, so a duplicate can be told where
    // the user can still correct it.
    dlg.setSubmitter([this](const AddFriendDialog& d, std::function<void(bool)> done) {
        // Send the literal address and let the daemon parse it. That keeps IPv6 intact
        // (which has no uint32 form) and avoids the byte-order trap: the numeric field
        // is eD2K network order, whereas QHostAddress::toIPv4Address() returns host order.
        const Address addr = Address::fromString(d.ipAddress());

        IpcMessage msg(IpcMsgType::AddFriend);
        msg.append(d.friendHash());
        msg.append(d.friendName());
        msg.append(static_cast<qint64>(addr.toNetworkUint32()));
        msg.append(static_cast<qint64>(d.port()));
        msg.append(addr.toString());
        m_ipc->sendRequest(std::move(msg), [done = std::move(done)](const IpcMessage& resp) {
            done(resp.fieldBool(0));
        });
    });
    // an ed3k:friend link instead: AddEd3kFriend, the daemon's ed3k::Error on failure
    dlg.setEd3kSubmitter([this](const QString& link, const QString& text, std::function<void(int)> done) {
        IpcMessage msg(IpcMsgType::AddEd3kFriend);
        msg.append(link);
        msg.append(text);
        m_ipc->sendRequest(std::move(msg), [done = std::move(done)](const IpcMessage& resp) {
            if (resp.type() == IpcMsgType::Error || !resp.isValid())
                done(AddFriendDialog::kEd3kNoNode);
            else
                done(resp.fieldBool(0) ? AddFriendDialog::kEd3kAdded
                                       : static_cast<int>(resp.fieldMap(1).value(QStringLiteral("error")).toInteger()));
        });
    });
    dlg.setEd3kAvailable(m_ed3kRunning);
    if (!ed3kLink.isEmpty())
        dlg.setEd3kLink(ed3kLink);   // friend.md §3: the user confirms
    if (dlg.exec() == QDialog::Accepted)
        requestFriendList();
}

void MessagesPanel::showFindDialog()
{
    // The shared list find, so F3 can repeat it; a hit selects like a click.
    const QPersistentModelIndex before = m_friendListView->currentIndex();
    showFindInListDialog(this, m_friendListView);
    const QModelIndex after = m_friendListView->currentIndex();
    if (after.isValid() && after != before)
        onFriendClicked(after);
}

void MessagesPanel::removeSelectedFriend()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    const auto sel = m_friendListView->currentIndex();
    if (!sel.isValid())
        return;
    const auto* row = m_friendModel->rowAt(sel.row());
    if (!row)
        return;

    // was: IpcMessage(RemoveFriend) with row->hash; now per network
    networkFor(row->hash).removeFriend(*row, [self = QPointer<MessagesPanel>(this)] {
        if (self)
            self->requestFriendList();
    });
}

void MessagesPanel::renameSelectedFriend()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    const FriendRow* sel = m_friendModel->rowAt(m_friendListView->currentIndex().row());
    if (!sel)
        return;
    const FriendRow row = *sel;   // the list may refresh while the dialog is open
    const bool ed3k = row.network == FriendNetwork::Ed3k;
    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("Rename Friend"),
                                               ed3k ? tr("Name:") : tr("Name (empty: the friend's own):"),
                                               QLineEdit::Normal, row.name, &ok).simplified();
    if (!ok || name == row.name)
        return;
    auto& net = ed3k ? *m_ed3kNet : *m_ed2kNet;
    net.renameFriend(row, name, [self = QPointer<MessagesPanel>(this)] {
        if (self)
            self->requestFriendList();
    });
}

void MessagesPanel::updateTabNames()
{
    for (int i = 0; i < m_chatTabBar->count(); ++i) {
        const FriendRow* row = m_friendModel->rowAt(m_friendModel->findByHash(m_chatTabBar->tabData(i).toString()));
        if (row && !row->name.isEmpty() && m_chatTabBar->tabText(i) != row->name)
            m_chatTabBar->setTabText(i, row->name);
    }
}

// ---------------------------------------------------------------------------
// Chat tab management
// ---------------------------------------------------------------------------

int MessagesPanel::findTabByHash(const QString& friendHash) const
{
    for (int i = 0; i < m_chatTabBar->count(); ++i) {
        if (m_chatTabBar->tabData(i).toString() == friendHash)
            return i;
    }
    return -1;
}

void MessagesPanel::startSession(const QString& userHash, const QString& userName)
{
    if (userHash.isEmpty())
        return;
    openChatTab(userHash, userName.isEmpty() ? userHash.left(8) : userName, true);
    m_messageInput->setFocus();
}

void MessagesPanel::openChatTab(const QString& friendHash, const QString& friendName,
                                bool activate)
{
    const int existing = findTabByHash(friendHash);
    if (existing >= 0) {
        if (activate)
            m_chatTabBar->setCurrentIndex(existing);
        return;
    }

    // Data is set before the tab can become current: adding the first tab emits
    // currentChanged, and onChatTabChanged reads it.
    const QSignalBlocker block(m_chatTabBar);
    const int idx = m_chatTabBar->addTab(
        skinIcon(QStringLiteral(":/icons/Chat.ico")), friendName);
    m_chatTabBar->setTabData(idx, QVariant(friendHash));
    updateTabBarVisibility();
    if (activate || m_chatTabBar->count() == 1) {
        m_chatTabBar->setCurrentIndex(idx);
        onChatTabChanged(idx);
    }
}

void MessagesPanel::closeChatTab(int tabIndex)
{
    if (tabIndex < 0 || tabIndex >= m_chatTabBar->count())
        return;

    const QString hash = m_chatTabBar->tabData(tabIndex).toString();
    m_chatHistory.remove(hash);
    m_notifyHashes.remove(hash);
    m_chatTabBar->removeTab(tabIndex);

    // Tell core the session is over, or the peer stays ChatState::Chatting for ever:
    // never reaped, and holding its socket open twice as long. MFC does this from
    // CChatSelector::EndSession (srchybrid/ChatSelector.cpp:464-490).
    // was: IpcMessage(EndChatSession) with the hash; now per network
    if (m_ipc && !hash.isEmpty())
        networkFor(hash).endSession(hash);
    updateTabBarVisibility();
    refreshNotifyCues();

    if (m_chatTabBar->count() == 0) {
        m_activeFriendHash.clear();
        updateSendState();
        updateChatDisplay();
        updateInfoSection(-1);
    }
}

void MessagesPanel::moveChat(const QString& from, const QString& to)
{
    const int tab = findTabByHash(from);
    if (tab < 0 || from == to)
        return;

    // A message may have opened the hash chat already: one log, by time
    auto log = m_chatHistory.take(from);
    log += m_chatHistory.value(to);
    std::ranges::stable_sort(log, {}, &ChatMsg::timestamp);
    m_chatHistory[to] = std::move(log);
    if (const auto sent = m_inputHistory.take(from); !m_inputHistory.contains(to))
        m_inputHistory.insert(to, sent);
    if (m_notifyHashes.remove(from))
        m_notifyHashes.insert(to);
    if (m_infoShownHash == from)
        m_infoShownHash = to;
    if (m_displayedFriendHash == from)
        m_displayedFriendHash = to;   // keeps the scroll position
    const bool active = m_activeFriendHash == from;

    if (const int other = findTabByHash(to); other >= 0) {
        // no EndChatSession: the session goes on in the other tab
        if (active)
            m_chatTabBar->setCurrentIndex(other);
        m_chatTabBar->removeTab(tab);
    } else {
        m_chatTabBar->setTabData(tab, QVariant(to));
        if (active)
            m_activeFriendHash = to;
    }
    refreshNotifyCues();
    if (m_activeFriendHash == to) {
        if (isVisible())
            setNotify(to, false);
        updateChatDisplay();
    }
}

void MessagesPanel::updateTabBarVisibility()
{
    m_chatTabBar->setVisible(m_chatTabBar->count() > 0);
}

bool MessagesPanel::canSend() const
{
    return m_ipc && m_ipc->isConnected() && !m_activeFriendHash.isEmpty()
        && !m_messageInput->text().trimmed().isEmpty();
}

void MessagesPanel::updateSendState()
{
    m_sendBtn->setEnabled(canSend());
}

void MessagesPanel::onChatTabChanged(int index)
{
    if (index < 0 || index >= m_chatTabBar->count()) {
        m_activeFriendHash.clear();
        updateSendState();
        updateChatDisplay();
        return;
    }

    const QString hash = m_chatTabBar->tabData(index).toString();
    m_activeFriendHash = hash;
    updateSendState();
    updateChatDisplay();
    setNotify(hash, false);   // MFC ShowChat clears it on selection

    // Select the corresponding friend in the list and update info
    const int friendRow = m_friendModel->findByHash(hash);
    if (friendRow >= 0) {
        m_friendListView->setCurrentIndex(m_friendModel->index(friendRow, 0));
        updateInfoSection(friendRow);
    }
}

void MessagesPanel::onChatTabCloseRequested(int index)
{
    closeChatTab(index);
}

// ---------------------------------------------------------------------------
// Smiley selector
// ---------------------------------------------------------------------------

void MessagesPanel::showSmileySelector()
{
    constexpr int kSmileyCols = 6;

    auto* menu = new QMenu(this);
    menu->setAttribute(Qt::WA_DeleteOnClose);

    auto* gridWidget = new QWidget(menu);
    auto* grid = new QGridLayout(gridWidget);
    grid->setSpacing(2);
    grid->setContentsMargins(4, 4, 4, 4);

    const auto smileys = Smileys::picker();
    for (int i = 0; i < static_cast<int>(smileys.size()); ++i) {
        const auto& smiley = smileys[static_cast<size_t>(i)];
        auto* btn = new QToolButton(gridWidget);
        btn->setIcon(skinIcon(QStringLiteral(":/smileys/%1.ico").arg(QLatin1StringView(smiley.icon))));
        btn->setIconSize(QSize(24, 24));
        btn->setFixedSize(28, 28);
        btn->setAutoRaise(true);
        btn->setToolTip(QString::fromLatin1(smiley.code));

        connect(btn, &QToolButton::clicked, this,
                [this, code = QString::fromLatin1(smiley.code), menu]() {
            const int pos = m_messageInput->cursorPosition();
            QString text = m_messageInput->text();

            // Insert with surrounding spaces (matching MFC SmileySelector behavior)
            QString insert;
            if (pos > 0 && !text[pos - 1].isSpace())
                insert += QLatin1Char(' ');
            insert += code;
            if (pos < text.length() && !text[pos].isSpace())
                insert += QLatin1Char(' ');

            text.insert(pos, insert);
            m_messageInput->setText(text);
            m_messageInput->setCursorPosition(pos + static_cast<int>(insert.length()));
            m_messageInput->setFocus();
            menu->close();
        });

        grid->addWidget(btn, i / kSmileyCols, i % kSmileyCols);
    }

    auto* widgetAction = new QWidgetAction(menu);
    widgetAction->setDefaultWidget(gridWidget);
    menu->addAction(widgetAction);

    menu->popup(m_smileyBtn->mapToGlobal(QPoint(0, -menu->sizeHint().height())));
}

// ---------------------------------------------------------------------------
// Private: unread sessions
// ---------------------------------------------------------------------------

void MessagesPanel::setNotify(const QString& friendHash, bool on)
{
    if (on == m_notifyHashes.contains(friendHash))
        return;
    if (on)
        m_notifyHashes.insert(friendHash);
    else
        m_notifyHashes.remove(friendHash);
    refreshNotifyCues();
}

void MessagesPanel::refreshNotifyCues()
{
    // MFC CChatSelector::OnTimer (ChatSelector.cpp:372-399): an unread session alternates
    // Message and MessagePending, every other one shows Chat.
    if (m_notifyHashes.isEmpty()) {
        m_blinkTimer->stop();
        m_blinkOn = true;   // the next one starts on the Message phase
    } else if (!m_blinkTimer->isActive()) {
        m_blinkTimer->start();
    }

    for (int i = 0; i < m_chatTabBar->count(); ++i) {
        const bool notify = m_notifyHashes.contains(m_chatTabBar->tabData(i).toString());
        const QString icon = !notify  ? QStringLiteral(":/icons/Chat.ico")
                             : m_blinkOn ? QStringLiteral(":/icons/Message.ico")
                                         : QStringLiteral(":/icons/MessagePending.ico");
        m_chatTabBar->setTabIcon(i, skinIcon(icon));
        // The same cue IrcPanel gives an inactive channel with new lines
        m_chatTabBar->setTabTextColor(i, notify ? QColor(Qt::red) : QColor());
    }

    const int state = m_notifyHashes.isEmpty() ? 0 : (m_blinkOn ? 1 : 2);
    if (state != m_messageState) {
        m_messageState = state;
        emit messageStateChanged(state);
    }
}

// ---------------------------------------------------------------------------
// Private: ed3k friends
// ---------------------------------------------------------------------------

ChatNetwork& MessagesPanel::networkFor(const QString& key) const
{
    return ChatNetwork::networkOf(key) == FriendNetwork::Ed3k ? *m_ed3kNet : *m_ed2kNet;
}

// friend.md §3: shown once per key, never accepted without the user
void MessagesPanel::askEd3kFriendRequest(const QString& key, const QString& node, const QString& text)
{
    if (key.isEmpty() || m_ed3kAsked.contains(key))
        return;
    m_ed3kAsked.insert(key);

    // not exec(): this runs inside an IPC push
    auto* box = new QMessageBox(QMessageBox::Question, tr("ed3k Friend Request"),
                                text.isEmpty()
                                    ? tr("The ed3k node %1 asks to become your friend.").arg(node.left(16))
                                    : tr("The ed3k node %1 asks to become your friend:\n\n%2")
                                          .arg(node.left(16), text),
                                QMessageBox::NoButton, this);
    box->setAttribute(Qt::WA_DeleteOnClose);
    auto* acceptBtn = box->addButton(tr("Accept"), QMessageBox::AcceptRole);
    auto* declineBtn = box->addButton(tr("Decline"), QMessageBox::RejectRole);
    box->addButton(tr("Later"), QMessageBox::DestructiveRole);
    connect(box, &QMessageBox::buttonClicked, this, [this, key, acceptBtn, declineBtn](QAbstractButton* b) {
        if (b != acceptBtn && b != declineBtn) {
            m_ed3kAsked.remove(key);   // asked again on the next list
            return;
        }
        if (!m_ipc || !m_ipc->isConnected())
            return;
        IpcMessage msg(IpcMsgType::AnswerEd3kFriendRequest);
        msg.append(key);
        msg.append(b == acceptBtn);
        m_ipc->sendRequest(std::move(msg), [self = QPointer<MessagesPanel>(this)](const IpcMessage&) {
            if (self)
                self->requestFriendList();
        });
    });
    ModalHost::show(box);
}

void MessagesPanel::copyMyEd3kLink()
{
    if (!IpcFeedback::requireConnection(m_ipc, tr("cannot read the ed3k friend link.")))
        return;
    IpcMessage msg(IpcMsgType::GetEd3kMyFriendLink);
    msg.append(true);   // with `r`: whoever gets it can ask to be added
    msg.append(thePrefs.nick());
    m_ipc->sendRequest(std::move(msg), [self = QPointer<MessagesPanel>(this)](const IpcMessage& resp) {
        if (!self)
            return;
        if (resp.type() == IpcMsgType::Error || !resp.fieldBool(0)) {
            AsyncMessageBox::warning(self, tr("ed3k"), tr("The ed3k node is not running."));
            return;
        }
        QApplication::clipboard()->setText(resp.fieldString(1));
    });
}

} // namespace eMule
