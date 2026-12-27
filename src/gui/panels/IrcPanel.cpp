#include "pch.h"
/// @file IrcPanel.cpp
/// @brief IRC tab panel implementation — matches MFC eMule IRC window.

#include "panels/IrcPanel.h"

#include "panels/ChatChannelView.h"
#include "panels/Ed3kRoomTab.h"

#include "app/UiState.h"
#include "app/SkinColors.h"
#include "controls/AbstractListView.h"
#include "controls/LogTextView.h"
#include "utils/Appearance.h"
#include "utils/BadgeIcons.h"
#include "controls/SortableItems.h"
#include "app/IpcClient.h"
#include "chat/IrcClient.h"
#include "chat/IrcEmuleProto.h"
#include "chat/IrcRouting.h"
#include "media/FfmpegLog.h"
#include "IpcMessage.h"
#include "net/Address.h"
#include "prefs/Preferences.h"
#include "utils/Smileys.h"
#include "utils/TextLinks.h"
#include "app/SkinIcons.h"

#include <QApplication>
#include <QAudioOutput>
#include <QBuffer>
#include <QClipboard>
#include <QImage>
#include <QMimeData>
#include <QDir>
#include <QFile>
#include <QIdentityProxyModel>
#include <QMediaPlayer>
#include <QPainter>
#include <QShowEvent>
#include <QCborArray>
#include <QCborMap>
#include <QDateTime>
#include <QEvent>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QIcon>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMenu>
#include <QPointer>
#include <QPushButton>
#include <QSet>

#include <algorithm>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSplitter>
#include <QStringListModel>
#include <QTabBar>
#include <QTabWidget>
#include <QTextBrowser>
#include <QToolButton>
#include <QTimer>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QVBoxLayout>
#include <QWidgetAction>

namespace eMule {

/// The nick list of an ed3k room: icons in front of the names, other channels as they are. First the
/// moderator star (star option on: instead of the "@", room.md §6), then the message icon of members that
/// take private chats (§2.7). The "@" stays in the source list, where sorting and bare() use it.
class RoomNickProxy : public QIdentityProxyModel {
public:
    using QIdentityProxyModel::QIdentityProxyModel;

    /// @p messageable: shown names without "@"
    void setRoom(bool room, bool star, const QSet<QString>& messageable)
    {
        if (room != m_room || star != m_star) {
            beginResetModel();
            m_room = room;
            m_star = star;
            m_messageable = messageable;
            endResetModel();
        } else if (messageable != m_messageable) {
            m_messageable = messageable;
            if (rowCount() > 0)
                emit dataChanged(index(0, 0), index(rowCount() - 1, 0), {Qt::DecorationRole, Qt::ToolTipRole});
        }
    }

    /// @p x from the row's left edge is on its message icon
    [[nodiscard]] bool onMessageIcon(const QModelIndex& index, int x) const
    {
        const int left = m_star ? kIcon + kGap : 0;
        return m_room && canMessage(rawOf(index)) && x >= left && x < left + kIcon + 2 * kGap;
    }

    QVariant data(const QModelIndex& index, int role) const override
    {
        if (!m_room || (role != Qt::DisplayRole && role != Qt::DecorationRole && role != Qt::ToolTipRole))
            return QIdentityProxyModel::data(index, role);
        const QString raw = rawOf(index);
        const bool mod = m_star && raw.startsWith(QLatin1Char('@'));
        switch (role) {
        case Qt::DisplayRole:
            return mod ? raw.mid(1) : raw;
        case Qt::DecorationRole:
            return icons(mod, canMessage(raw));
        default: {
            QStringList tips;
            if (mod)
                tips << IrcPanel::tr("Moderator");
            if (canMessage(raw))
                tips << IrcPanel::tr("Takes private messages: click the icon to start a private chat");
            return tips.isEmpty() ? QVariant() : QVariant(tips.join(QLatin1Char('\n')));
        }
        }
    }

private:
    static constexpr int kIcon = 16;
    static constexpr int kGap = 3;

    [[nodiscard]] QString rawOf(const QModelIndex& index) const
    {
        return QIdentityProxyModel::data(index, Qt::DisplayRole).toString();
    }

    [[nodiscard]] bool canMessage(const QString& raw) const
    {
        return m_messageable.contains(raw.startsWith(QLatin1Char('@')) ? raw.mid(1) : raw);
    }

    /// Both places are always taken: the names stay in one column
    [[nodiscard]] QPixmap icons(bool mod, bool message) const
    {
        const qreal dpr = qApp->devicePixelRatio();
        const int left = m_star ? kIcon + kGap : 0;
        QPixmap pm(QSize(left + kIcon, kIcon) * dpr);
        pm.setDevicePixelRatio(dpr);
        pm.fill(Qt::transparent);
        QPainter p(&pm);
        if (mod)
            p.drawPixmap(0, 0, BadgeIcons::moderatorMark(kIcon, dpr));
        if (message)
            skinIcon(QStringLiteral(":/icons/Chat.ico")).paint(&p, QRect(left, 0, kIcon, kIcon));
        return pm;
    }

    bool m_room = false;
    bool m_star = false;
    QSet<QString> m_messageable;
};

// ---------------------------------------------------------------------------
// mIRC color table (16 standard colors)
// ---------------------------------------------------------------------------

static constexpr const char* kMircColors[] = {
    "#FFFFFF", "#000000", "#00007F", "#009300",
    "#FF0000", "#7F0000", "#9C009C", "#FC7F00",
    "#FFFF00", "#00FF00", "#007F7F", "#00FFFF",
    "#0000FF", "#FF00FF", "#7F7F7F", "#D2D2D2",
};
static constexpr int kMircColorCount = std::size(kMircColors);

// mIRC purple (6) for actions and notices, lifted on dark backgrounds
static QString ircActionColor()
{
    return themed(QColor(0x9C, 0x00, 0x9C), QColor(0xD0, 0x8C, 0xFF)).name();
}

// ---------------------------------------------------------------------------
// IrcPanel
// ---------------------------------------------------------------------------

IrcPanel::IrcPanel(QWidget* parent)
    : QWidget(parent)
    , m_statusKey(QStringLiteral("__status__"))
{
    m_irc = new IrcClient(this);
    setupUi();
    connectIrcSignals();
}

IrcPanel::~IrcPanel()
{
    // the client's dtor disconnects and emits disconnected(): not into a half-destroyed panel
    if (m_irc) {
        QObject::disconnect(m_irc, nullptr, this, nullptr);
        delete m_irc;
        m_irc = nullptr;
    }
}

void IrcPanel::setCustomFont(const QFont& font)
{
    m_customFont = font;
    if (m_statusBrowser)
        m_statusBrowser->setFont(font);
    for (auto it = m_channels.begin(); it != m_channels.end(); ++it) {
        if (it->log)
            it->log->setFont(font);
        if (it->topicView)
            it->topicView->setFont(font);
    }
}

// ---------------------------------------------------------------------------
// Event filter — arrow key history on input field
// ---------------------------------------------------------------------------

bool IrcPanel::eventFilter(QObject* obj, QEvent* event)
{
    if (obj == m_input && event->type() == QEvent::KeyPress) {
        auto* ke = static_cast<QKeyEvent*>(event);
        if (ke->key() == Qt::Key_Up || ke->key() == Qt::Key_Down) {
            if (auto* ch = activeChannel()) {
                if (const auto text = ch->history.scroll(ke->key() == Qt::Key_Down))
                    m_input->setText(*text);
            }
            return true;
        }
        // Tab completes a nick instead of moving the focus on (IrcWnd.cpp:462).
        if (ke->key() == Qt::Key_Tab && ke->modifiers() == Qt::NoModifier) {
            autoCompleteNick();
            return true;
        }
        // a pasted image goes to a room taking media (§2.6), the line stays its caption
        if (ke->matches(QKeySequence::Paste)) {
            const QMimeData* mime = QApplication::clipboard()->mimeData();
            const IrcChannel* ch = activeChannel();
            if (mime && mime->hasImage() && !mime->hasText() && ch && ch->room && ch->room->mediaMax() > 0) {
                QByteArray media;
                for (const QString& f : {QStringLiteral("image/gif"), QStringLiteral("image/webp")})
                    if (mime->hasFormat(f)) {
                        media = mime->data(f);   // animated stays animated
                        break;
                    }
                if (media.isEmpty()) {
                    QBuffer buf(&media);
                    buf.open(QIODevice::WriteOnly);
                    qvariant_cast<QImage>(mime->imageData()).save(&buf, "PNG");
                }
                postMediaToRoom(ch->room, media, QStringLiteral("pasted.png"));
                return true;
            }
        }
    }
    return QWidget::eventFilter(obj, event);
}

// ---------------------------------------------------------------------------
// Connection slots
// ---------------------------------------------------------------------------

void IrcPanel::onConnectClicked()
{
    if (m_irc->isConnected()) {
        m_irc->disconnect();
        return;
    }

    // Validate nick
    QString nick = thePrefs.ircNick();
    if (nick.isEmpty() || nick.length() > 25) {
        nick = askIrcNick(nick);
        if (nick.isEmpty())
            return;
    }

    QString server = thePrefs.ircServer();
    if (server.isEmpty())
        server = QStringLiteral("irc.mindforge.org:6667");

    // A new session starts with the Status tab alone (MFC IrcWnd.cpp:474-479):
    // what is left from the last one would only look alive.
    removeAllChannelTabs();
    appendInfo(m_statusKey, tr("Connecting"));

    m_irc->connectToServer(server, nick);
}

void IrcPanel::closeChannel(const QString& key)
{
    if (key.isEmpty() || key == m_statusKey)
        return;
    auto it = m_channels.find(key);
    if (it == m_channels.end() || it->type == IrcChannel::ChannelList || it->type == IrcChannel::Ed3kRoomList
        || it->type == IrcChannel::Ed3kRoomFinder)
        return;
    // an ed3k room stays joined: its tab goes, the "Rooms (ed3k)" list opens it again
    if (it->type == IrcChannel::Ed3kRoom) {
        if (it->room) {
            theUiState.setRoomTabClosed(it->room->room(), true);   // kept over a restart
            m_closedRooms.insert(it->room->room(), {});            // its posts still alert
        }
        removeChannelTab(key);
        return;
    }

    // A channel we are in is left first; the tab goes when the server confirms
    // (MFC IrcWnd.cpp:520-523, IrcMain.cpp:381-384).
    if (it->type == IrcChannel::Normal && !it->detached && m_irc->isConnected()) {
        m_irc->partChannel(it->name);
        return;
    }
    removeChannelTab(key);
}

void IrcPanel::onCloseClicked()
{
    closeChannel(activeChannelName());
}

void IrcPanel::onSendClicked()
{
    const QString text = m_input->text();
    if (!canSend(text))
        return;   // the line stays: it would go nowhere

    addToHistory(text);
    processInput(text);
    m_input->clear();
}

void IrcPanel::onTabChanged(int /*index*/)
{
    updateNickList();
    updateAttachButton();
    updateSendState();

    // Reset activity color for the newly active tab
    const int idx = m_tabWidget->currentIndex();
    if (idx >= 0)
        m_tabWidget->tabBar()->setTabTextColor(idx, QColor());
    if (isVisible())
        for (auto it = m_channels.cbegin(); it != m_channels.cend(); ++it)
            if (it->widget && it->widget == m_tabWidget->currentWidget())
                markRead(it.key());
    updateRoomListUnread();
}

void IrcPanel::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    onTabChanged(m_tabWidget->currentIndex());   // the tab on screen is read now
}

void IrcPanel::onTabCloseRequested(int index)
{
    // By widget, not by tab text: a detached channel's tab reads "(#name)".
    const QWidget* w = m_tabWidget->widget(index);
    for (auto it = m_channels.cbegin(); it != m_channels.cend(); ++it) {
        if (it->widget == w) {
            closeChannel(it.key());
            return;
        }
    }
}

void IrcPanel::onTabContextMenu(const QPoint& pos)
{
    QTabBar* bar = m_tabWidget->tabBar();
    const int idx = bar->tabAt(pos);
    const QWidget* w = idx >= 0 ? m_tabWidget->widget(idx) : nullptr;
    auto it = m_channels.cbegin();
    while (it != m_channels.cend() && (!w || it->widget != w))
        ++it;
    if (it == m_channels.cend()
        || (it->type != IrcChannel::Normal && it->type != IrcChannel::Private && it->type != IrcChannel::Ed3kRoom))
        return;
    const QString key = it.key();
    const QString room = it->room ? it->room->room() : QString();
    const bool muted = room.isEmpty() ? theUiState.ircChannelMuted(key) : theUiState.roomMuted(room);

    QMenu menu(this);
    QAction* mute = menu.addAction(skinIcon(QStringLiteral(":/icons/Spam.ico")), tr("Mute"));
    mute->setCheckable(true);
    mute->setChecked(muted);
    mute->setToolTip(tr("New messages only turn the tab blue: no \"!\" on the toolbar, no alert or sound"));
    menu.setToolTipsVisible(true);
    menu.addSeparator();
    QAction* close = menu.addAction(tr("Close"));
    QAction* picked = menu.exec(bar->mapToGlobal(pos));
    if (picked == mute) {
        if (room.isEmpty())
            setIrcChannelMuted(key, !muted);
        else
            setEd3kRoomMuted(room, !muted);
    } else if (picked == close) {
        closeChannel(key);
    }
}

// ---------------------------------------------------------------------------
// IRC signal handlers
// ---------------------------------------------------------------------------

void IrcPanel::onIrcConnected()
{
    appendInfo(m_statusKey, tr("Connected"));
    updateSendState();
}

void IrcPanel::onIrcLoggedIn()
{
    m_connectBtn->setText(tr("Disconnect"));

    // Create Channels tab
    ensureChannelTab(QStringLiteral("__channels__"), IrcChannel::ChannelList);

    // Execute perform string if enabled
    if (thePrefs.ircUsePerform()) {
        const QString perform = thePrefs.ircPerformString();
        if (!perform.isEmpty())
            m_irc->executePerform(perform);
    }

    // Auto-join help channel if enabled
    if (thePrefs.ircConnectHelpChannel())
        m_irc->joinChannel(QStringLiteral("#emule-english"));

    // The name part of the filter goes to the server with LIST (MFC IrcMain.cpp:501-502);
    // only the user minimum is applied here.
    if (thePrefs.ircLoadChannelList()) {
        m_irc->requestChannelList(thePrefs.ircUseChannelFilter()
                                      ? thePrefs.ircChannelFilter().section(QLatin1Char('|'), 0, 0)
                                      : QString());
    }
}

void IrcPanel::onIrcDisconnected()
{
    m_connectBtn->setText(tr("Connect"));
    // Nicks and hosts mean nothing on the next connection
    m_linkGate.clear();
    m_verify = 0;
    m_verifyNick.clear();

    // MFC CIrcWnd::SetConnectStatus(false) (IrcWnd.cpp:894-911): every chat is detached
    // and says so; the channel list stays as it is.
    const QStringList keys = m_channels.keys();
    for (const QString& key : keys) {
        const IrcChannel::Type type = m_channels.value(key).type;
        if (type == IrcChannel::ChannelList || m_channels.value(key).isEd3k())
            continue;
        if (type == IrcChannel::Normal || type == IrcChannel::Private)
            detachChannel(key);
        appendInfo(key, tr("* Disconnected"), IrcRouting::LineColor::Quit);
    }

    updateNickList();
    updateSendState();
}

void IrcPanel::onIrcSocketError(const QString& error)
{
    appendInfo(m_statusKey, IrcRouting::errorLine(error));
}

void IrcPanel::onStatusMessage(const QString& message)
{
    // Not behind "Ignore misc. info messages": that option is about kick, mode and
    // nick lines in a channel (MFC reads it in those three places only).
    appendToStatus(formatTimestamp() + formatMessage(message));
}

void IrcPanel::onPingPong()
{
    // MFC IrcMain.cpp:155
    if (!thePrefs.ircIgnorePingPong())
        appendToStatus(formatTimestamp() + QStringLiteral("Ping? Pong!"));
}

void IrcPanel::onServerNumeric(int code, const QString& payload)
{
    using IrcRouting::NumericRoute;
    const NumericRoute route = IrcRouting::numericRoute(code);
    if (route == NumericRoute::Status)
        return;   // already on the Status tab through statusMessage()

    const IrcChannel* current = activeChannel();
    const bool chatting = current && (current->type == IrcChannel::Normal || current->type == IrcChannel::Private)
                       && !current->detached;
    const QString currentKey = activeChannelName();

    if (route == NumericRoute::Current) {
        // whois / whowas: where the user asked (MFC AddCurrent)
        const QString text = code == 317 ? IrcRouting::whoisIdleText(payload) : payload;
        appendInfo(chatting ? currentKey : m_statusKey, text);
        return;
    }

    // An error: Status, and once more where the user is reading (MFC AddStatus)
    const QString line = IrcRouting::errorLine(payload);
    appendInfo(m_statusKey, line, IrcRouting::LineColor::Notice);
    if (chatting)
        appendInfo(currentKey, line, IrcRouting::LineColor::Notice);
}

QString IrcPanel::messageHtml(const QString& key, const QString& nick, const QString& message) const
{
    // MFC CIrcWnd::AddMessage (IrcWnd.cpp:664-682): "<@nick> text", the name in mIRC
    // colour 10 and bold unless it is our own.
    const auto it = m_channels.constFind(key);
    const QString shown = it != m_channels.constEnd() ? it->nicks.decorated(nick) : nick;
    const bool own = nick.compare(m_irc->currentNick(), Qt::CaseInsensitive) == 0;
    return messageLine(formatTimestamp(), shown, message, own);
}

QString IrcPanel::messageLine(const QString& stamp, const QString& shown, const QString& message, bool own) const
{
    return stamp
         + QStringLiteral("&lt;<span style=\"color:%1;%2\">%3</span>&gt; %4")
               .arg(QLatin1StringView(kMircColors[10]),
                    own ? QString() : QStringLiteral("font-weight:bold;"),
                    shown.toHtmlEscaped(), formatMessage(message));
}

void IrcPanel::markActivity(const QString& key)
{
    // soft: joins, leaves, notices, history; red is left to noteMessage (unread)
    const int idx = findTab(key);
    if (idx >= 0 && idx != m_tabWidget->currentIndex() && !m_unread.contains(key))
        m_tabWidget->tabBar()->setTabTextColor(idx, roleColor(TextRole::Info));
}

void IrcPanel::onChannelMessage(const QString& channel, const QString& nick,
                                 const QString& message)
{
    const QString key = channel.toLower();
    ensureChannelTab(key);
    appendToChannel(key, messageHtml(key, nick, message));
    markActivity(key);
    const QString me = m_irc->currentNick();
    if (nick.compare(me, Qt::CaseInsensitive) != 0)
        noteMessage(key, !me.isEmpty() && message.contains(me, Qt::CaseInsensitive));
}

void IrcPanel::onPrivateMessage(const QString& nick, const QString& message)
{
    const QString key = nick.toLower();
    ensureChannelTab(key, IrcChannel::Private);
    appendToChannel(key, messageHtml(key, nick, message));
    markActivity(key);
    noteMessage(key, true);
}

void IrcPanel::onActionReceived(const QString& target, const QString& nick,
                                 const QString& message)
{
    const QString key = target.toLower();
    ensureChannelTab(key, target.startsWith(QLatin1Char('#')) ? IrcChannel::Normal : IrcChannel::Private);
    appendToChannel(key, formatTimestamp()
        + QStringLiteral("<span style=\"color:%1;\">* %2 %3</span>")
              .arg(IrcRouting::colorName(IrcRouting::LineColor::Action), nick.toHtmlEscaped(),
                   formatMessage(message)));
    markActivity(key);
    const QString me = m_irc->currentNick();
    if (nick.compare(me, Qt::CaseInsensitive) != 0)
        noteMessage(key, !target.startsWith(QLatin1Char('#')) || (!me.isEmpty() && message.contains(me, Qt::CaseInsensitive)));
}

void IrcPanel::onNoticeReceived(const QString& source, const QString& target,
                                 const QString& message)
{
    // MFC CIrcWnd::NoticeMessage (IrcWnd.cpp:913-942)
    QStringList openTabs;
    QStringList holdingSource;
    for (auto it = m_channels.cbegin(); it != m_channels.cend(); ++it) {
        if (it->type != IrcChannel::Normal && it->type != IrcChannel::Private)
            continue;
        openTabs << it->name;
        if (it->nicks.contains(source))
            holdingSource << it->name;
    }
    const IrcChannel* current = activeChannel();
    const bool chatting = current && (current->type == IrcChannel::Normal || current->type == IrcChannel::Private)
                       && !current->detached;

    const IrcRouting::NoticeRoute route = IrcRouting::routeNotice(
        source, target, message, m_irc->currentNick(), chatting ? current->name : QString(),
        openTabs, holdingSource);
    if (route.status)
        appendInfo(m_statusKey, route.text, IrcRouting::LineColor::Notice);
    for (const QString& name : route.channels)
        appendInfo(name.toLower(), route.text, IrcRouting::LineColor::Notice);
}

void IrcPanel::onUserJoined(const QString& channel, const QString& nick)
{
    const QString key = channel.toLower();
    const bool own = nick.compare(m_irc->currentNick(), Qt::CaseInsensitive) == 0;

    if (own) {
        // Back in a channel we were kicked from or cut off of: start it afresh
        // (MFC IrcMain.cpp:363-367). NAMES fills the list, ourselves included.
        if (const auto it = m_channels.constFind(key); it != m_channels.constEnd() && it->detached)
            removeChannelTab(key);
        const int idx = ensureChannelTab(key);
        if (idx >= 0)
            m_tabWidget->setCurrentIndex(idx);
        return;
    }

    ensureChannelTab(key);
    if (auto it = m_channels.find(key); it != m_channels.end())
        it->nicks.add(nick, m_irc->serverModes());

    if (!thePrefs.ircIgnoreJoinMessages())
        appendInfo(key, tr("* %1 has joined %2").arg(nick, channel));

    if (activeChannelName() == key)
        updateNickList();
}

void IrcPanel::onUserParted(const QString& channel, const QString& nick,
                              const QString& reason)
{
    const QString key = channel.toLower();
    // Our own PART coming back is what closes the tab (MFC IrcMain.cpp:381-384).
    if (nick.compare(m_irc->currentNick(), Qt::CaseInsensitive) == 0) {
        removeChannelTab(key);
        return;
    }

    if (auto it = m_channels.find(key); it != m_channels.end())
        it->nicks.remove(nick);
    forgetNickIfGone(nick);

    if (!thePrefs.ircIgnorePartMessages())
        appendInfo(key, tr("* %1 has parted %2 (%3)").arg(nick, channel, reason));

    if (activeChannelName() == key)
        updateNickList();
}

void IrcPanel::onUserQuit(const QString& nick, const QString& reason)
{
    // Remove nick from all channels they were in
    for (auto it = m_channels.begin(); it != m_channels.end(); ++it) {
        if (it->isEd3k())
            continue;
        if (it->nicks.remove(nick) && !thePrefs.ircIgnoreQuitMessages())
            appendInfo(it.key(), tr("* %1 has quit (%2)").arg(nick, reason), IrcRouting::LineColor::Quit);
    }
    m_linkGate.forgetNick(nick);
    updateNickList();
}

void IrcPanel::onUserKicked(const QString& channel, const QString& nick,
                              const QString& by, const QString& reason)
{
    const QString key = channel.toLower();
    const bool own = nick.compare(m_irc->currentNick(), Qt::CaseInsensitive) == 0;
    const QString line = tr("* %1 was kicked by %2 (%3)").arg(nick, by, reason);

    if (own) {
        // The tab stays, marked as left, and Status says why (MFC IrcMain.cpp:438-441).
        appendInfo(key, line);
        detachChannel(key);
        appendInfo(m_statusKey, line);
        updateNickList();
        return;
    }

    if (auto it = m_channels.find(key); it != m_channels.end())
        it->nicks.remove(nick);
    forgetNickIfGone(nick);
    if (!thePrefs.ircIgnoreMiscInfoMessages())
        appendInfo(key, line);
    if (activeChannelName() == key)
        updateNickList();
}

void IrcPanel::onNickChanged(const QString& oldNick, const QString& newNick)
{
    // The server has confirmed our own change: only now is it the nick to keep
    // (MFC IrcMain.cpp:418-422).
    if (newNick.compare(m_irc->currentNick(), Qt::CaseInsensitive) == 0)
        thePrefs.setIrcNick(newNick);
    m_linkGate.renameNick(oldNick, newNick);
    if (m_verifyNick.compare(oldNick, Qt::CaseInsensitive) == 0)
        m_verifyNick = newNick;

    for (auto it = m_channels.begin(); it != m_channels.end(); ++it) {
        if (it->isEd3k())
            continue;
        if (it->nicks.rename(oldNick, newNick) && !thePrefs.ircIgnoreMiscInfoMessages())
            appendInfo(it.key(), tr("* %1 is now known as %2").arg(oldNick, newNick));
    }
    updateNickList();
}

void IrcPanel::onModeChanged(const QString& target, const QString& nick,
                              const QString& modes, const QString& params)
{
    // MFC CIrcWnd::ParseChangeMode (IrcWnd.cpp:1039-1097). A reply to our own MODE
    // query (324) names nobody and changes nothing.
    if (nick.isEmpty() || !target.startsWith(QLatin1Char('#')))
        return;
    const QString key = target.toLower();
    auto it = m_channels.find(key);
    if (it == m_channels.end())
        return;

    const auto changes = parseModeChange(modes, params.split(QLatin1Char(' '), Qt::SkipEmptyParts),
                                         m_irc->serverModes());
    for (const IrcModeChange& change : changes) {
        if (change.userMode)
            it->nicks.changeMode(change.param, change.mode, change.on, m_irc->serverModes());
    }
    if (!thePrefs.ircIgnoreMiscInfoMessages())
        appendInfo(key, tr("* %1 sets mode: %2 %3").arg(nick, modes, params));
    if (activeChannelName() == key)
        updateNickList();
}

void IrcPanel::onTopicChanged(const QString& channel, const QString& nick,
                               const QString& topic)
{
    const QString key = channel.toLower();
    auto it = m_channels.find(key);
    if (it != m_channels.end()) {
        it->topic = topic;
        if (it->topicView)
            it->topicView->setHtml(formatMessage(topic));
    }

    appendInfo(key, nick.isEmpty() ? tr("* Channel Topic: %1").arg(topic)
                                   : tr("* %1 changes topic to '%2'").arg(nick, topic));
}

void IrcPanel::onNamesReceived(const QString& channel, const QStringList& nicks)
{
    const QString key = channel.toLower();
    auto it = m_channels.find(key);
    if (it == m_channels.end())
        return;
    for (const QString& nick : nicks)
        it->nicks.add(nick, m_irc->serverModes());
}

void IrcPanel::onNamesFinished(const QString& channel)
{
    if (activeChannelName() == channel.toLower())
        updateNickList();
}

void IrcPanel::onChannelListed(const QString& channel, int userCount,
                                const QString& topic)
{
    if (!m_channelListWidget)
        return;

    // The server was given the name; only the user minimum is checked here
    // (MFC IrcChannelListCtrl.cpp:196).
    if (thePrefs.ircUseChannelFilter()
        && userCount < thePrefs.ircChannelFilter().section(QLatin1Char('|'), 1, 1).toInt())
        return;

    m_channelSort.hold();
    auto* item = new SortableTreeItem(m_channelListWidget);
    item->setText(0, channel);
    item->setText(1, QString::number(userCount));
    // "busiest first" is the point of this list, and as text 950 outranks 10000.
    item->setData(1, SortRole, userCount);
    item->setTextAlignment(1, Qt::AlignRight | Qt::AlignVCenter);
    item->setText(2, IrcRouting::stripMircCodes(topic));   // IrcChannelListCtrl.cpp:199
    item->setIcon(0, skinIcon(QStringLiteral(":/icons/IRC.ico")));
    item->setData(0, Qt::UserRole, channel);
}

void IrcPanel::onChannelListStarted()
{
    m_channelListPending = true;
    if (m_channelListWidget)
        m_channelListWidget->clear();
}

void IrcPanel::onChannelListFinished()
{
    m_channelListPending = false;
    // The user's own sort and widths win; only a list never arranged starts busiest first.
    if (m_channelListWidget && !theUiState.hasHeaderState(QStringLiteral("ircChannelList")))
        m_channelListWidget->sortByColumn(1, Qt::DescendingOrder);
}

void IrcPanel::onNickInUse(const QString& nick)
{
    // A /nick that collided while logged in: the error line (onServerNumeric) says it,
    // nothing else happens — as MFC (IrcMain.cpp:572-581).
    if (m_irc->isLoggedIn())
        return;

    // At login the port asks for another nick right away instead of disconnecting
    // and asking on the next Connect — deliberate, 2026-10.
    bool ok = false;
    QString newNick = QInputDialog::getText(
        this, tr("Nick in use"),
        tr("The nick \"%1\" is already in use.\nPlease choose another:").arg(nick),
        QLineEdit::Normal, nick + QStringLiteral("_"), &ok);
    if (ok && !newNick.isEmpty()) {
        newNick.remove(QRegularExpression(QStringLiteral("[^A-Za-z0-9_\\-{}\\[\\]\\\\]")));
        newNick.truncate(25);
        if (!newNick.isEmpty()) {
            thePrefs.setIrcNick(newNick);
            m_irc->changeNick(newNick);
        }
    }
}

void IrcPanel::onSoundReceived(const QString& target, const QString& nick, const QString& params)
{
    // MFC IrcMain.cpp:214-234
    if (!thePrefs.ircPlaySoundEvents())
        return;
    const QString file = IrcRouting::soundFileName(params);
    if (file.isEmpty())
        return;
    const QString message = params.section(QLatin1Char(' '), 1).remove(QChar(char16_t(1)));
    const QString key = (target.startsWith(QLatin1Char('#')) ? target : nick).toLower();
    appendInfo(key, QStringLiteral("* %1 %2").arg(nick, message.isEmpty() ? QStringLiteral("[SOUND]") : message));
    playIrcSound(file);
}

void IrcPanel::playIrcSound(const QString& fileName)
{
    // MFC plays <exe dir>\Sounds\IRC\<name>; the config dir is looked at as well, so
    // a user can add sounds without touching the installation.
    for (const QString& base : {QCoreApplication::applicationDirPath(), thePrefs.configDir()}) {
        const QString path = QDir(base).filePath(QStringLiteral("Sounds/IRC/") + fileName);
        if (!QFile::exists(path))
            continue;
        if (!m_soundOutput) {
            m_soundOutput = new QAudioOutput(this);
            m_soundPlayer = new QMediaPlayer(this);
            captureFfmpegLog();
            m_soundPlayer->setAudioOutput(m_soundOutput);
        }
        m_soundPlayer->setSource(QUrl::fromLocalFile(path));
        m_soundPlayer->play();
        return;
    }
}

// ---------------------------------------------------------------------------
// setupUi
// ---------------------------------------------------------------------------

void IrcPanel::setupUi()
{
    auto* mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);

    m_splitter = new QSplitter(Qt::Horizontal, this);
    mainLayout->addWidget(m_splitter, 1);

    // --- Left panel: Nick list ---
    auto* leftWidget = new QWidget(this);
    auto* leftLayout = new QVBoxLayout(leftWidget);
    leftLayout->setContentsMargins(4, 2, 0, 2);
    leftLayout->setSpacing(2);

    // Nick header with count
    auto* nickHeader = new QHBoxLayout;
    m_nickLabel = new QLabel(tr("Nick"), leftWidget);
    auto headerFont = m_nickLabel->font();
    headerFont.setBold(true);
    m_nickLabel->setFont(headerFont);
    nickHeader->addWidget(m_nickLabel);
    nickHeader->addStretch();

    auto* nickArrow = new QLabel(QStringLiteral("\u25B8"), leftWidget);
    nickHeader->addWidget(nickArrow);
    leftLayout->addLayout(nickHeader);

    // Nick list view
    m_nickModel = new QStringListModel(this);
    m_nickListView = new NoNeighbourSelect<QListView>(leftWidget);
    SkinColors::bind(m_nickListView, {QStringLiteral("IRCNicksLv"), QStringLiteral("DefLv")}, true);
    m_nickProxy = new RoomNickProxy(this);
    m_nickProxy->setSourceModel(m_nickModel);
    m_nickListView->setModel(m_nickProxy);
    m_nickListView->setSelectionMode(QAbstractItemView::SingleSelection);
    m_nickListView->setEditTriggers(QAbstractItemView::NoEditTriggers);
    // MFC CIrcNickListCtrl: a menu on the nick, a double click opens a private channel
    m_nickListView->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_nickListView, &QWidget::customContextMenuRequested,
            this, &IrcPanel::onNickContextMenu);
    connect(m_nickListView, &QListView::doubleClicked, this, [this] {
        // an ed3k room has no private messages: chat.md needs the node, a room shows keys (§6)
        if (const IrcChannel* ch = activeChannel(); ch && ch->type == IrcChannel::Ed3kRoom)
            return;
        openPrivateChannel(selectedNick());
    });
    connect(m_nickListView, &QListView::clicked, this, [this](const QModelIndex& index) {
        const IrcChannel* ch = activeChannel();
        const int x = m_nickListView->viewport()->mapFromGlobal(QCursor::pos()).x() - m_nickListView->visualRect(index).left();
        if (!ch || ch->type != IrcChannel::Ed3kRoom || !ch->room || !m_nickProxy->onMessageIcon(index, x))
            return;
        // not inside the click: a question box follows
        QTimer::singleShot(0, this, [this, tab = QPointer<Ed3kRoomTab>(ch->room), key = ch->room->keyOfShown(selectedNick())] {
            if (tab && !key.isEmpty())
                startEd3kPrivateChat(tab, key);
        });
    });
    leftLayout->addWidget(m_nickListView, 1);

    m_splitter->addWidget(leftWidget);

    // --- Right panel: Tab area ---
    auto* rightWidget = new QWidget(this);
    auto* rightLayout = new QVBoxLayout(rightWidget);
    rightLayout->setContentsMargins(0, 2, 4, 2);
    rightLayout->setSpacing(2);

    m_tabWidget = new QTabWidget(rightWidget);
    m_tabWidget->setTabsClosable(true);
    m_tabWidget->setMovable(false);
    m_tabWidget->setDocumentMode(true);
    m_tabWidget->tabBar()->setExpanding(false);
    rightLayout->addWidget(m_tabWidget, 1);

    connect(m_tabWidget, &QTabWidget::currentChanged, this, &IrcPanel::onTabChanged);
    connect(m_tabWidget, &QTabWidget::tabCloseRequested, this, &IrcPanel::onTabCloseRequested);
    m_tabWidget->tabBar()->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_tabWidget->tabBar(), &QWidget::customContextMenuRequested, this, &IrcPanel::onTabContextMenu);

    m_splitter->addWidget(rightWidget);

    // Default split: ~12% nick list, ~88% chat (matching MFC)
    m_splitter->setSizes({120, 880});
    m_splitter->setStretchFactor(0, 0);
    m_splitter->setStretchFactor(1, 1);

    theUiState.bindIrcSplitter(m_splitter);

    // --- Status tab (always present) ---
    m_statusBrowser = new LogTextView(this);
    m_statusBrowser->setReadOnly(true);
    TextLinks::wireLinkClicks(m_statusBrowser, this,
                              [this](const QString& link) { emit linkActivated(link); });

    IrcChannel statusCh;
    statusCh.name = QStringLiteral("Status");
    statusCh.type = IrcChannel::Status;
    statusCh.widget = m_statusBrowser;
    statusCh.log = m_statusBrowser;
    m_channels[m_statusKey] = statusCh;

    m_tabWidget->addTab(m_statusBrowser, skinIcon(QStringLiteral(":/icons/IRC.ico")),
                        tr("Status"));
    // Remove close button from Status tab
    m_tabWidget->tabBar()->setTabButton(0, QTabBar::RightSide, nullptr);
    m_tabWidget->tabBar()->setTabButton(0, QTabBar::LeftSide, nullptr);

    // --- Bottom bar ---
    auto* bottomLayout = new QHBoxLayout;
    bottomLayout->setContentsMargins(4, 2, 4, 4);
    bottomLayout->setSpacing(4);

    m_connectBtn = new QPushButton(tr("Connect"), this);
    m_closeBtn = new QPushButton(tr("Close"), this);
    bottomLayout->addWidget(m_connectBtn);
    bottomLayout->addWidget(m_closeBtn);

    connect(m_connectBtn, &QPushButton::clicked, this, &IrcPanel::onConnectClicked);
    connect(m_closeBtn, &QPushButton::clicked, this, &IrcPanel::onCloseClicked);

    // Separator
    auto* sep = new QLabel(QStringLiteral("|"), this);
    sep->setStyleSheet(QStringLiteral("color: gray;"));
    bottomLayout->addWidget(sep);

    // Format toolbar
    m_smileyBtn = new QToolButton(this);
    m_smileyBtn->setIcon(skinIcon(QStringLiteral(":/smileys/Smiley_Smile.ico")));
    m_smileyBtn->setIconSize(QSize(20, 20));
    m_smileyBtn->setAutoRaise(true);
    m_smileyBtn->setToolTip(tr("Smileys"));
    connect(m_smileyBtn, &QToolButton::clicked, this, &IrcPanel::showSmileySelector);
    bottomLayout->addWidget(m_smileyBtn);

    m_boldBtn = new QToolButton(this);
    if (thePrefs.useOriginalIcons()) {
        m_boldBtn->setIcon(skinIcon(QStringLiteral(":/icons/bold.ico")));
        m_boldBtn->setIconSize(QSize(20, 20));
    } else {
        m_boldBtn->setText(QStringLiteral("B"));
        m_boldBtn->setFont([]{
            QFont f;
            f.setBold(true);
            return f;
        }());
    }
    m_boldBtn->setAutoRaise(true);
    m_boldBtn->setFixedSize(24, 24);
    m_boldBtn->setToolTip(tr("Bold"));
    connect(m_boldBtn, &QToolButton::clicked, this, [this]{ insertFormatCode('\x02'); });
    bottomLayout->addWidget(m_boldBtn);

    m_italicBtn = new QToolButton(this);
    if (thePrefs.useOriginalIcons()) {
        m_italicBtn->setIcon(skinIcon(QStringLiteral(":/icons/italic.ico")));
        m_italicBtn->setIconSize(QSize(20, 20));
    } else {
        m_italicBtn->setText(QStringLiteral("I"));
        m_italicBtn->setFont([]{
            QFont f;
            f.setItalic(true);
            return f;
        }());
    }
    m_italicBtn->setAutoRaise(true);
    m_italicBtn->setFixedSize(24, 24);
    m_italicBtn->setToolTip(tr("Italic"));
    connect(m_italicBtn, &QToolButton::clicked, this, [this]{ insertFormatCode('\x1D'); });
    bottomLayout->addWidget(m_italicBtn);

    m_underlineBtn = new QToolButton(this);
    if (thePrefs.useOriginalIcons()) {
        m_underlineBtn->setIcon(skinIcon(QStringLiteral(":/icons/underline.ico")));
        m_underlineBtn->setIconSize(QSize(20, 20));
    } else {
        m_underlineBtn->setText(QStringLiteral("U"));
        m_underlineBtn->setFont([]{
            QFont f;
            f.setUnderline(true);
            return f;
        }());
    }
    m_underlineBtn->setAutoRaise(true);
    m_underlineBtn->setFixedSize(24, 24);
    m_underlineBtn->setToolTip(tr("Underline"));
    connect(m_underlineBtn, &QToolButton::clicked, this, [this]{ insertFormatCode('\x1F'); });
    bottomLayout->addWidget(m_underlineBtn);

    m_colorBtn = new QToolButton(this);
    if (thePrefs.useOriginalIcons()) {
        m_colorBtn->setIcon(skinIcon(QStringLiteral(":/icons/colour.ico")));
        m_colorBtn->setIconSize(QSize(20, 20));
    } else {
        m_colorBtn->setText(QStringLiteral("\u25A0"));
    }
    m_colorBtn->setAutoRaise(true);
    m_colorBtn->setFixedSize(24, 24);
    m_colorBtn->setToolTip(tr("Color"));
    connect(m_colorBtn, &QToolButton::clicked, this, &IrcPanel::showColorPopup);
    bottomLayout->addWidget(m_colorBtn);

    m_resetBtn = new QToolButton(this);
    if (thePrefs.useOriginalIcons()) {
        m_resetBtn->setIcon(skinIcon(QStringLiteral(":/icons/resetformat.ico")));
        m_resetBtn->setIconSize(QSize(20, 20));
    } else {
        m_resetBtn->setText(QStringLiteral("F"));
    }
    m_resetBtn->setAutoRaise(true);
    m_resetBtn->setFixedSize(24, 24);
    m_resetBtn->setToolTip(tr("Reset Formatting"));
    connect(m_resetBtn, &QToolButton::clicked, this, [this]{ insertFormatCode('\x0F'); });
    bottomLayout->addWidget(m_resetBtn);

    // Separator
    auto* sep2 = new QLabel(QStringLiteral("|"), this);
    sep2->setStyleSheet(QStringLiteral("color: gray;"));
    bottomLayout->addWidget(sep2);

    // Input + Send; a room taking media gets an attach button (room.md §2.6)
    m_attachBtn = new QToolButton(this);
    m_attachBtn->setIcon(skinIcon(QStringLiteral(":/icons/FileTypePicture.ico")));
    m_attachBtn->setIconSize(QSize(20, 20));
    m_attachBtn->setAutoRaise(true);
    m_attachBtn->setToolTip(tr("Send an image or video (or paste an image into the line)"));
    m_attachBtn->hide();
    connect(m_attachBtn, &QToolButton::clicked, this, &IrcPanel::attachToRoom);
    bottomLayout->addWidget(m_attachBtn);

    m_input = new QLineEdit(this);
    m_input->setPlaceholderText(tr("Type a message..."));
    m_input->installEventFilter(this);
    bottomLayout->addWidget(m_input, 1);

    connect(m_input, &QLineEdit::returnPressed, this, &IrcPanel::onSendClicked);

    m_sendBtn = new QPushButton(tr("Send"), this);
    bottomLayout->addWidget(m_sendBtn);
    connect(m_sendBtn, &QPushButton::clicked, this, &IrcPanel::onSendClicked);
    connect(m_input, &QLineEdit::textChanged, this, &IrcPanel::updateSendState);
    updateSendState();

    mainLayout->addLayout(bottomLayout);
}

// ---------------------------------------------------------------------------
// connectIrcSignals
// ---------------------------------------------------------------------------

void IrcPanel::connectIrcSignals()
{
    connect(m_irc, &IrcClient::connected,    this, &IrcPanel::onIrcConnected);
    connect(m_irc, &IrcClient::loggedIn,     this, &IrcPanel::onIrcLoggedIn);
    connect(m_irc, &IrcClient::disconnected, this, &IrcPanel::onIrcDisconnected);
    connect(m_irc, &IrcClient::socketError,  this, &IrcPanel::onIrcSocketError);

    connect(m_irc, &IrcClient::statusMessage, this, &IrcPanel::onStatusMessage);
    connect(m_irc, &IrcClient::channelMessageReceived, this, &IrcPanel::onChannelMessage);
    connect(m_irc, &IrcClient::privateMessageReceived, this, &IrcPanel::onPrivateMessage);
    connect(m_irc, &IrcClient::actionReceived,  this, &IrcPanel::onActionReceived);
    connect(m_irc, &IrcClient::noticeReceived,  this, &IrcPanel::onNoticeReceived);

    connect(m_irc, &IrcClient::userJoined,  this, &IrcPanel::onUserJoined);
    connect(m_irc, &IrcClient::userParted,  this, &IrcPanel::onUserParted);
    connect(m_irc, &IrcClient::userQuit,    this, &IrcPanel::onUserQuit);
    connect(m_irc, &IrcClient::userKicked,  this, &IrcPanel::onUserKicked);
    connect(m_irc, &IrcClient::nickChanged, this, &IrcPanel::onNickChanged);
    connect(m_irc, &IrcClient::topicChanged, this, &IrcPanel::onTopicChanged);

    connect(m_irc, &IrcClient::namesReceived,  this, &IrcPanel::onNamesReceived);
    connect(m_irc, &IrcClient::namesFinished,  this, &IrcPanel::onNamesFinished);

    connect(m_irc, &IrcClient::channelListed,   this, &IrcPanel::onChannelListed);
    connect(m_irc, &IrcClient::channelListStarted,  this, &IrcPanel::onChannelListStarted);
    connect(m_irc, &IrcClient::channelListFinished, this, &IrcPanel::onChannelListFinished);

    connect(m_irc, &IrcClient::nickInUse, this, &IrcPanel::onNickInUse);
    connect(m_irc, &IrcClient::modeChanged, this, &IrcPanel::onModeChanged);
    connect(m_irc, &IrcClient::serverNumeric, this, &IrcPanel::onServerNumeric);
    connect(m_irc, &IrcClient::pingPong, this, &IrcPanel::onPingPong);
    connect(m_irc, &IrcClient::soundReceived, this, &IrcPanel::onSoundReceived);
    connect(m_irc, &IrcClient::emuleProtoReceived, this, &IrcPanel::onEmuleProto);
    connect(m_irc, &IrcClient::loggedIn, this, [this] { emit ircConnectionChanged(true); });
    connect(m_irc, &IrcClient::disconnected, this, [this] { emit ircConnectionChanged(false); });
}

// ---------------------------------------------------------------------------
// Tab/channel management
// ---------------------------------------------------------------------------

int IrcPanel::findTab(const QString& name) const
{
    // By widget, never by tab text: a detached channel's tab reads "(#name)".
    const auto it = m_channels.constFind(name.toLower());
    return it != m_channels.constEnd() && it->widget ? m_tabWidget->indexOf(it->widget) : -1;
}

int IrcPanel::ensureChannelTab(const QString& name, IrcChannel::Type type)
{
    const QString key = name.toLower();

    auto it = m_channels.find(key);
    if (it != m_channels.end() && it->widget) {
        return m_tabWidget->indexOf(it->widget);
    }

    // Create new tab
    IrcChannel ch;
    ch.name = name;
    ch.type = type;

    if (type == IrcChannel::ChannelList) {
        // Channel list tab with QTreeWidget
        auto* tree = new ListTreeWidget(this);
        tree->setHeaderLabels({tr("Channel"), tr("Users"), tr("Topic")});
        tree->setRootIsDecorated(false);
        // MFC CIrcChannelListCtrl joins every selected channel (IrcChannelListCtrl.cpp:217-225)
        tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
        tree->setSortingEnabled(true);
        tree->header()->setStretchLastSection(true);
        tree->bindColumns(QStringLiteral("ircChannelList"), {220, 70, 400});

        connect(tree, &QTreeWidget::itemDoubleClicked, this,
                [this, tree] { joinSelectedChannels(tree); });
        // "Join", greyed with nothing selected or before the login (:168-180)
        tree->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(tree, &QWidget::customContextMenuRequested, this, [this, tree](const QPoint& pos) {
            QMenu menu(this);
            QAction* join = menu.addAction(tr("Join"), this, [this, tree] { joinSelectedChannels(tree); });
            join->setEnabled(!tree->selectedItems().isEmpty() && m_irc->isLoggedIn());
            menu.exec(tree->viewport()->mapToGlobal(pos));
        });

        m_channelListWidget = tree;
        m_channelSort.setView(tree);
        ch.widget = tree;

        // right after Status: the ed3k rooms tabs may be there already (batch 12)
        const int idx = m_tabWidget->insertTab(1, tree,
            skinIcon(QStringLiteral(":/icons/IRC.ico")), tr("Channels"));
        // Non-closeable
        m_tabWidget->tabBar()->setTabButton(idx, QTabBar::RightSide, nullptr);
        m_tabWidget->tabBar()->setTabButton(idx, QTabBar::LeftSide, nullptr);

        m_channels[key] = ch;
        return idx;
    }

    // Normal channel or private — the log, a channel's topic above it
    // (MFC IrcChannelTabCtrl.cpp:186-230)
    auto* view = new ChatChannelView(type == IrcChannel::Normal,
                                     [this](const QString& link) { emit linkActivated(link); }, this);
    view->applyFont(m_customFont);
    ch.log = view->log();
    ch.topicView = view->topicView();
    ch.widget = view;
    // was: the panes built here; moved to ChatChannelView, shared with ed3k rooms (batch 12)
    // auto* browser = new LogTextView(this);
    // browser->setReadOnly(true);
    // // Channels are full of ed2k:// links; those belong to the importer, not the OS.
    // TextLinks::wireLinkClicks(browser, this,
    //                           [this](const QString& link) { emit linkActivated(link); });
    // if (!m_customFont.family().isEmpty())
    //     browser->setFont(m_customFont);
    // ch.log = browser;
    // ch.widget = browser;
    //
    // if (type == IrcChannel::Normal) {
    //     // A channel has its topic above the log, behind a splitter
    //     // (MFC IrcChannelTabCtrl.cpp:186-230; 18 px by default, up to 108).
    //     // Theme colours rather than MFC's white on black — deliberate, 2026-10.
    //     auto* topic = new LogTextView(this);
    //     topic->setReadOnly(true);
    //     topic->setObjectName(QStringLiteral("ircTopic"));
    //     topic->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    //     topic->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    //     topic->setMinimumHeight(18);
    //     topic->setMaximumHeight(108);
    //     TextLinks::wireLinkClicks(topic, this,
    //                               [this](const QString& link) { emit linkActivated(link); });
    //     if (!m_customFont.family().isEmpty())
    //         topic->setFont(m_customFont);
    //
    //     auto* split = new QSplitter(Qt::Vertical, this);
    //     split->addWidget(topic);
    //     split->addWidget(browser);
    //     split->setStretchFactor(0, 0);
    //     split->setStretchFactor(1, 1);
    //     split->setSizes({topic->fontMetrics().height() + 8, 400});
    //     split->setChildrenCollapsible(false);
    //     ch.topicView = topic;
    //     ch.widget = split;
    // }

    const int idx = m_tabWidget->addTab(ch.widget,
        skinIcon(QStringLiteral(":/icons/IRC.ico")), name);
    if (type == IrcChannel::Normal || type == IrcChannel::Private)
        setMutedTip(idx, theUiState.ircChannelMuted(key));

    m_channels[key] = ch;
    return idx;
}

void IrcPanel::detachChannel(const QString& key)
{
    // MFC CIrcChannelTabCtrl::DetachChannel (IrcChannelTabCtrl.cpp:300-317): the tab
    // stays to be read, titled "(#name)", with nobody in it.
    auto it = m_channels.find(key.toLower());
    if (it == m_channels.end() || it->detached
        || (it->type != IrcChannel::Normal && it->type != IrcChannel::Private))
        return;
    it->detached = true;
    it->nicks.clear();
    const int idx = findTab(key);
    if (idx >= 0)
        m_tabWidget->setTabText(idx, QStringLiteral("(%1)").arg(it->name));
    updateSendState();
}

void IrcPanel::removeChannelTab(const QString& name)
{
    const QString key = name.toLower();
    markRead(key);
    auto it = m_channels.find(key);
    if (it == m_channels.end())
        return;

    if (it->widget) {
        const int idx = m_tabWidget->indexOf(it->widget);
        if (idx >= 0)
            m_tabWidget->removeTab(idx);
        delete it->widget;
    }

    if (key == QStringLiteral("__channels__"))
        m_channelListWidget = nullptr;
    if (it->type == IrcChannel::Ed3kRoomList)
        m_roomList = nullptr;
    if (it->type == IrcChannel::Ed3kRoomFinder)
        m_roomFinder = nullptr;

    m_channels.erase(it);
}

void IrcPanel::removeAllChannelTabs()
{
    QStringList keys;
    for (auto it = m_channels.cbegin(); it != m_channels.cend(); ++it) {
        // ed3k rooms are no part of an IRC session
        if (it.key() != m_statusKey && !it->isEd3k())
            keys.append(it.key());
    }
    for (const QString& k : keys)
        removeChannelTab(k);
}

QString IrcPanel::activeChannelName() const
{
    const int idx = m_tabWidget->currentIndex();
    if (idx < 0)
        return {};

    QWidget* w = m_tabWidget->widget(idx);
    for (auto it = m_channels.cbegin(); it != m_channels.cend(); ++it) {
        if (it->widget == w)
            return it.key();
    }
    return {};
}

IrcChannel* IrcPanel::activeChannel()
{
    const QString name = activeChannelName();
    if (name.isEmpty())
        return nullptr;
    auto it = m_channels.find(name);
    return it != m_channels.end() ? &*it : nullptr;
}

// ---------------------------------------------------------------------------
// Display helpers
// ---------------------------------------------------------------------------

/// Keeps as many lines as a log pane: channels ran for days without an end.
static void appendHtmlTrimmed(QTextBrowser* browser, const QString& html)
{
    TextLinks::appendHtml(browser, html);
    if (auto* log = qobject_cast<LogTextView*>(browser))
        (void)log->trimTo(static_cast<int>(thePrefs.maxLogLines()));
}

void IrcPanel::appendToChannel(const QString& channel, const QString& html)
{
    const QString key = channel.toLower();
    auto it = m_channels.find(key);
    if (it == m_channels.end())
        return;

    if (it->log)
        appendHtmlTrimmed(it->log, html);
}

void IrcPanel::appendToStatus(const QString& html)
{
    if (m_statusBrowser)
        appendHtmlTrimmed(m_statusBrowser, html);
}

void IrcPanel::appendInfo(const QString& key, const QString& text, IrcRouting::LineColor color)
{
    // MFC CIrcWnd::AddInfoMessage (IrcWnd.cpp:596-610): the line's first character
    // picks the colour unless the caller names one.
    if (color == IrcRouting::LineColor::Default)
        color = IrcRouting::infoLineColor(text);
    const QString name = IrcRouting::colorName(color);
    const QString body = formatMessage(text);
    appendToChannel(key, formatTimestamp()
        + (name.isEmpty() ? body : QStringLiteral("<span style=\"color:%1;\">%2</span>").arg(name, body)));
    markActivity(key);
}

QString IrcPanel::formatTimestamp() const
{
    // In the text's own colour, as MFC (IrcWnd.cpp:44-52)
    if (!thePrefs.ircAddTimestamp())
        return {};
    return QStringLiteral("[%1] ").arg(QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss")));
}

QString MircFormat::close()
{
    if (!inSpan)
        return {};
    inSpan = false;
    return QStringLiteral("</span>");
}

QString IrcPanel::renderMircCodes(QStringView text, MircFormat& fmt) const
{
    QString result;
    result.reserve(text.size() * 2);

    // The state lives in the caller's MircFormat so a line split around a URL keeps
    // its colour: formatMessage() renders the pieces either side of the link with
    // the same fmt, then closes whatever is still open.
    bool& bold      = fmt.bold;
    bool& italic    = fmt.italic;
    bool& underline = fmt.underline;
    int&  fgColor   = fmt.fg;
    int&  bgColor   = fmt.bg;

    auto closeSpan = [&]() { result += fmt.close(); };

    auto openSpan = [&]() {
        closeSpan();
        QString style;
        if (bold)
            style += QStringLiteral("font-weight:bold;");
        if (italic)
            style += QStringLiteral("font-style:italic;");
        if (underline)
            style += QStringLiteral("text-decoration:underline;");
        if (fgColor >= 0 && fgColor < kMircColorCount)
            style += QStringLiteral("color:%1;").arg(QLatin1StringView(kMircColors[fgColor]));
        if (bgColor >= 0 && bgColor < kMircColorCount)
            style += QStringLiteral("background-color:%1;").arg(QLatin1StringView(kMircColors[bgColor]));

        if (!style.isEmpty()) {
            result += QStringLiteral("<span style=\"%1\">").arg(style);
            fmt.inSpan = true;
        }
    };

    for (qsizetype i = 0; i < text.size(); ++i) {
        const QChar c = text[i];
        const char16_t code = c.unicode();

        if (code == 0x02) { // Bold toggle
            bold = !bold;
            openSpan();
        } else if (code == 0x1D) { // Italic toggle
            italic = !italic;
            openSpan();
        } else if (code == 0x1F) { // Underline toggle
            underline = !underline;
            openSpan();
        } else if (code == 0x0F) { // Reset
            bold = false;
            italic = false;
            underline = false;
            fgColor = -1;
            bgColor = -1;
            closeSpan();
        } else if (code == 0x03) { // Color
            // Parse color number(s): \x03FG or \x03FG,BG
            int fg = -1;
            int bg = -1;

            if (i + 1 < text.size() && text[i + 1].isDigit()) {
                ++i;
                fg = text[i].digitValue();
                if (i + 1 < text.size() && text[i + 1].isDigit()) {
                    ++i;
                    fg = fg * 10 + text[i].digitValue();
                }
                if (i + 1 < text.size() && text[i + 1] == QLatin1Char(',')) {
                    ++i; // skip comma
                    if (i + 1 < text.size() && text[i + 1].isDigit()) {
                        ++i;
                        bg = text[i].digitValue();
                        if (i + 1 < text.size() && text[i + 1].isDigit()) {
                            ++i;
                            bg = bg * 10 + text[i].digitValue();
                        }
                    }
                }
                fgColor = fg;
                if (bg >= 0)
                    bgColor = bg;
            } else {
                // Bare \x03 = color reset
                fgColor = -1;
                bgColor = -1;
            }
            openSpan();
        } else if (code == 0x16) { // Reverse (swap fg/bg) — simplified: just ignore
            // no-op
        } else {
            if (c == QLatin1Char('<'))
                result += QStringLiteral("&lt;");
            else if (c == QLatin1Char('>'))
                result += QStringLiteral("&gt;");
            else if (c == QLatin1Char('&'))
                result += QStringLiteral("&amp;");
            else
                result += c;
        }
    }

    // Deliberately no closeSpan() here — an open span has to survive into the next
    // segment. formatMessage() closes it once, after the last one.
    return result;
}

QString IrcPanel::formatMessage(const QString& text) const
{
    // Links are found in the RAW message and everything around them is rendered
    // through mIRC codes (which escape). The old order — render
    // first, then regex the HTML for URLs — captured "&amp;" inside a query string
    // and only worked because the parser unescaped the href again; percent-encoding
    // it into an emuleqt:link wrapper would not survive that. It also handed
    // ed2k:// links straight to QUrl, where they vanish (TextLinks.h).
    // Smileys are matched on the raw text too and ride through the escaping as
    // placeholders — matched afterwards, ">_>" was already "&gt;_&gt;".
    MircFormat fmt;
    const auto render = [this, &fmt](const QString& segment) {
        if (!thePrefs.ircShowSmileys())
            return renderMircCodes(segment, fmt);
        return Smileys::expand(renderMircCodes(Smileys::protect(segment), fmt));
    };
    // privacy: web links only when asked (a click tells their owner our IP)
    QString html = TextLinks::linkifyChat(text, render, thePrefs.chatWebLinks());
    return html + fmt.close();
}

// ---------------------------------------------------------------------------
// Nick list
// ---------------------------------------------------------------------------

namespace {

/// Bring @p model to @p nicks by row moves/inserts/removes, not setStringList(): a
/// reset between the two clicks of a double click swallows it (busy channels).
void syncNickModel(QStringListModel* model, const QStringList& nicks)
{
    QStringList cur = model->stringList();
    const QSet<QString> want(nicks.cbegin(), nicks.cend());
    if (cur.isEmpty() || want.size() != nicks.size()
        || QSet<QString>(cur.cbegin(), cur.cend()).size() != cur.size()) {
        model->setStringList(nicks);
        return;
    }
    // another channel: mostly new nicks, a reset is cheaper
    const auto kept = std::ranges::count_if(cur, [&](const QString& n) { return want.contains(n); });
    if (kept * 2 < cur.size()) {
        model->setStringList(nicks);
        return;
    }
    for (int r = int(cur.size()) - 1; r >= 0; --r) {
        if (!want.contains(cur[r])) {
            model->removeRows(r, 1);
            cur.removeAt(r);
        }
    }
    for (int i = 0; i < int(nicks.size()); ++i) {
        if (i < int(cur.size()) && cur[i] == nicks[i])
            continue;
        if (const int j = int(cur.indexOf(nicks[i], i + 1)); j >= 0) {
            model->moveRows({}, j, 1, {}, i);
            cur.move(j, i);
        } else {
            model->insertRows(i, 1);
            model->setData(model->index(i), nicks[i]);
            cur.insert(i, nicks[i]);
        }
    }
}

} // namespace

void IrcPanel::updateNickList()
{
    const QString key = activeChannelName();
    auto it = m_channels.constFind(key);

    if (it == m_channels.constEnd() || (it->type != IrcChannel::Normal && it->type != IrcChannel::Ed3kRoom)) {
        m_nickLabel->setText(tr("Nick"));
        m_nickModel->setStringList({});
        return;
    }

    m_nickLabel->setText(tr("Nick (%1)").arg(it->nicks.size()));
    // the star only by option: else the "@" as in IRC channels
    const bool room = it->type == IrcChannel::Ed3kRoom && it->room;
    m_nickProxy->setRoom(room, room && thePrefs.chatModStar(), room ? it->room->messageableNames() : QSet<QString>());
    syncNickModel(m_nickModel, it->nicks.display());
}

void IrcPanel::switchToSubTab(int index)
{
    if (index < 0)
        return;
    auto* timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, [this, timer, index, tries = 60]() mutable {
        const bool there = index < m_tabWidget->count();
        if (there)
            m_tabWidget->setCurrentIndex(index);
        if (there || --tries <= 0)
            timer->deleteLater();
    });
    timer->start(500);
}

void IrcPanel::showFirstUnread()
{
    if (m_unread.isEmpty())
        return;
    QSet<QString> unread;   // m_channels keys are lower case
    for (const QString& key : std::as_const(m_unread))
        unread.insert(key.toLower());
    for (int i = 0; i < m_tabWidget->count(); ++i) {
        const QWidget* w = m_tabWidget->widget(i);
        for (auto it = m_channels.cbegin(); it != m_channels.cend(); ++it) {
            if (it->widget == w && unread.contains(it.key())) {
                m_tabWidget->setCurrentIndex(i);   // read once on screen (onTabChanged/showEvent)
                return;
            }
        }
    }
    // a room whose tab was closed: opened to be read
    for (auto it = m_closedRooms.cbegin(); it != m_closedRooms.cend(); ++it) {
        if (m_unread.contains(Ed3kRoomTab::keyOf(it.key()))) {
            const QString room = it.key();   // the entry goes with the tab's creation
            ensureRoomTab(room, true);
            return;
        }
    }
}

void IrcPanel::applyChatPrefs()
{
    for (const IrcChannel& ch : std::as_const(m_channels))
        if (ch.room)
            ch.room->redraw();
    updateNickList();
}

QString IrcPanel::selectedNick() const
{
    // an ed3k room marks moderators with "@" whatever the IRC server uses
    const IrcChannel* ch = const_cast<IrcPanel*>(this)->activeChannel();
    const bool room = ch && ch->type == IrcChannel::Ed3kRoom;
    return IrcNickList::bare(m_nickListView->currentIndex().data().toString(), room ? IrcServerModes{} : m_irc->serverModes());
}

// MFC CIrcNickListCtrl::OpenPrivateChannel (IrcNickListCtrl.cpp:114-122)
void IrcPanel::openPrivateChannel(const QString& nick)
{
    if (nick.isEmpty())
        return;
    const QString key = nick.toLower();
    const bool isNew = findTab(key) < 0;
    const int idx = ensureChannelTab(key, IrcChannel::Private);
    if (isNew) {
        appendInfo(key, tr("* Private chat session started"));
    }
    if (idx >= 0)
        m_tabWidget->setCurrentIndex(idx);
    m_input->setFocus();
}

void IrcPanel::joinSelectedChannels(QTreeWidget* tree)
{
    if (!m_irc->isLoggedIn())
        return;
    for (const QTreeWidgetItem* item : tree->selectedItems()) {
        const QString channel = item->data(0, Qt::UserRole).toString();
        if (!channel.isEmpty())
            m_irc->joinChannel(channel);
    }
}

// MFC CIrcNickListCtrl::OnContextMenu / OnCommand (IrcNickListCtrl.cpp:85-112, :380-425)
void IrcPanel::onNickContextMenu(const QPoint& pos)
{
    const QString nick = selectedNick();
    const IrcChannel* ch = activeChannel();
    if (nick.isEmpty() || !ch)
        return;
    if (ch->type == IrcChannel::Ed3kRoom) {
        ed3kNickMenu(ch->room, m_nickListView->currentIndex().data().toString(),
                     m_nickListView->viewport()->mapToGlobal(pos));
        return;
    }
    const QString channel = ch->name;

    QMenu menu(this);
    QAction* title = menu.addAction(tr("Nick : %1").arg(nick));
    title->setEnabled(false);
    menu.addSeparator();
    QAction* priv = menu.addAction(tr("Private Message"), this,
                                   [this, nick] { openPrivateChannel(nick); });
    menu.setDefaultAction(priv);
    menu.addAction(tr("Add to friends list"), this, [this, nick] { requestFriend(nick); });
    menu.addAction(tr("Send this to friend: ")
                       + (m_sendLink.isEmpty() ? tr("No Shared File Selected") : m_sendLink),
                   this, [this, nick] { sendLinkTo(nick); });
    // Kick/Ban only work for channel operators: advanced mode only
    if (thePrefs.showExtControls()) {
        menu.addAction(tr("Kick"), this, [this, channel, nick] {
            m_irc->sendRaw(QStringLiteral("KICK %1 %2").arg(channel, nick));
        });
        menu.addAction(tr("Ban"), this, [this, channel, nick] {
            m_irc->sendRaw(QStringLiteral("MODE %1 +b %2").arg(channel, nick));
        });
    }
    auto* slap = menu.addAction(tr("Slap"), this, [this, channel, nick] {
        // not translated: it goes to the channel
        const QString action = QStringLiteral("slaps %1 around with a large Babelfish!").arg(nick);
        m_irc->sendCtcp(channel, QStringLiteral("ACTION"), action);
        appendToChannel(channel.toLower(), formatTimestamp()
            + QStringLiteral(" <font color='%1'>* %2 %3</font>")
                  .arg(ircActionColor(), m_irc->currentNick().toHtmlEscaped(), action.toHtmlEscaped()));
    });
    slap->setVisible(thePrefs.showExtControls());   // advanced mode only
    menu.exec(m_nickListView->viewport()->mapToGlobal(pos));
}

// ---------------------------------------------------------------------------
// eMule's CTCP extensions — MFC CIrcMain (srchybrid/IrcMain.cpp:267-342)
// ---------------------------------------------------------------------------

bool IrcPanel::isIrcConnected() const
{
    return m_irc->isLoggedIn();
}

void IrcPanel::requestFriend(const QString& nick)
{
    if (!m_irc->isLoggedIn())
        return;
    // A fresh challenge; only a reply that echoes it is taken (MFC SetVerify)
    do {
        m_verify = QRandomGenerator::global()->generate();
    } while (m_verify == 0);
    m_verifyNick = nick;
    m_irc->sendRaw(QStringLiteral("PRIVMSG %1 :\001%2\001")
                       .arg(nick, IrcEmuleProto::friendRequest(m_verify)));
}

void IrcPanel::sendLinkTo(const QString& nick)
{
    if (m_sendLink.isEmpty() || !m_irc->isLoggedIn() || !m_ipc || !m_ipc->isConnected())
        return;
    // Our user hash goes along, so the other side can accept links from friends
    // only. It is the daemon's hash, not this GUI's.
    m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetNetworkInfo),
        [self = QPointer<IrcPanel>(this), nick, link = m_sendLink](const Ipc::IpcMessage& resp) {
            if (!self || !resp.isValid() || !resp.fieldBool(0) || !self->m_irc->isLoggedIn())
                return;
            const QString hash = resp.fieldMap(1).value(QStringLiteral("client")).toMap()
                                     .value(QStringLiteral("hash")).toString();
            self->m_irc->sendRaw(QStringLiteral("PRIVMSG %1 :\001%2\001")
                                     .arg(nick, IrcEmuleProto::sendLink(hash, link)));
        });
}

void IrcPanel::protoNotice(const QString& text)
{
    appendToStatus(formatTimestamp()
        + QStringLiteral(" <font color='%1'>-*EmuleProto*- %2</font>")
              .arg(ircActionColor(), text.toHtmlEscaped()));
}

void IrcPanel::onEmuleProto(const QString& nick, const QString& body, const QString& userHost)
{
    // Someone asks for what it takes to add us as a friend
    if (const auto verify = IrcEmuleProto::parseFriendRequest(body)) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        const bool flood = now < m_lastProtoRequestMs + 1000;   // excess flood protection
        m_lastProtoRequestMs = now;
        if (flood || !thePrefs.ircAllowEmuleAddFriend())
            return;
        answerFriendRequest(nick, *verify);
        return;
    }

    // The answer to our own request
    if (const auto reply = IrcEmuleProto::parseFriendReply(body)) {
        if (m_verify == 0 || reply->verify != m_verify)
            return;   // not asked for
        m_verify = 0;
        // Our nonce came back from the nick we asked: bind its hash to that nick + host
        // for friends-only links. The only place the gate is filled.
        if (nick.compare(m_verifyNick, Qt::CaseInsensitive) == 0)
            m_linkGate.noteVerifiedFriend(nick, userHost, reply->userHashHex);
        m_verifyNick.clear();
        if (!m_ipc || !m_ipc->isConnected())
            return;
        // The client ID as the last known address, 0 for a firewalled peer
        Ipc::IpcMessage msg(Ipc::IpcMsgType::AddFriend);
        msg.append(reply->userHashHex);
        msg.append(nick);
        msg.append(static_cast<qint64>(reply->clientId));
        msg.append(static_cast<qint64>(reply->port));
        msg.append(QString());
        m_ipc->sendRequest(std::move(msg));
        return;
    }

    // An eD2K link
    const auto link = IrcEmuleProto::parseSendLink(body);
    if (!link)
        return;
    const bool quiet = thePrefs.ircIgnoreEmuleSendLinkMsgs();
    if (!thePrefs.ircAcceptLinks()) {
        if (!quiet) {
            protoNotice(tr("%1 attempted to send you a file. If you wanted to accept the files "
                           "from this person, enable Receive files in the IRC Preferences.").arg(nick));
        }
        return;
    }
    const auto accept = [this, nick, quiet, text = link->link] {
        if (!quiet)
            protoNotice(tr("%1 sent (%2) to be auto started.").arg(nick, text));
        emit linkReceived(text);
    };
    if (!thePrefs.ircAcceptLinksFriendsOnly()) {
        accept();
        return;
    }
    const auto refuse = [this, nick, quiet] {
        if (!quiet) {
            protoNotice(tr("%1 attempted to send you a file. If you wanted to accept the "
                           "files from this person, add him as a friend or change your "
                           "IRC Preferences.").arg(nick));
        }
    };
    // The hash in SENDLINK is the sender's claim: it counts only for the nick + host
    // that gave it in our own friend handshake (not MFC, which trusts it)
    if (!m_linkGate.allows(nick, userHost, link->userHashHex)) {
        refuse();
        return;
    }
    if (!m_ipc || !m_ipc->isConnected())
        return;
    // Friends only: is the sender's user hash one of ours?
    m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetFriends),
        [self = QPointer<IrcPanel>(this), accept, refuse,
         hash = link->userHashHex](const Ipc::IpcMessage& resp) {
            if (!self || !resp.isValid() || !resp.fieldBool(0))
                return;
            for (const QCborValue& v : resp.fieldArray(1)) {
                if (v.toMap().value(QStringLiteral("hash")).toString()
                        .compare(hash, Qt::CaseInsensitive) == 0) {
                    accept();
                    return;
                }
            }
            refuse();
        });
}

void IrcPanel::answerFriendRequest(const QString& nick, const QString& verify)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    // Who we are comes from the daemon: ID, port and the server we are on
    m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetNetworkInfo),
        [self = QPointer<IrcPanel>(this), nick, verify](const Ipc::IpcMessage& resp) {
            if (!self || !resp.isValid() || !resp.fieldBool(0) || !self->m_irc->isLoggedIn())
                return;
            const QCborMap info = resp.fieldMap(1);
            const QCborMap client = info.value(QStringLiteral("client")).toMap();
            const QCborMap ed2k = info.value(QStringLiteral("ed2k")).toMap();
            const QCborMap server = ed2k.value(QStringLiteral("server")).toMap();

            const bool firewalled = ed2k.value(QStringLiteral("firewalled")).toBool();
            const auto clientId = firewalled
                ? 0u : static_cast<uint32>(ed2k.value(QStringLiteral("clientID")).toInteger());
            const uint32 serverIp =
                Address::fromString(server.value(QStringLiteral("addr")).toString()).toNetworkUint32();

            self->m_irc->sendRaw(QStringLiteral("PRIVMSG %1 :\001%2\001").arg(nick,
                IrcEmuleProto::friendReply(QApplication::applicationVersion(), verify, clientId,
                    static_cast<uint16>(client.value(QStringLiteral("tcpPort")).toInteger()),
                    serverIp, static_cast<uint16>(server.value(QStringLiteral("port")).toInteger()),
                    client.value(QStringLiteral("hash")).toString())));
            if (!thePrefs.ircIgnoreEmuleAddFriendMsgs())
                self->protoNotice(tr("%1 added you as friend!").arg(nick));
        });
}

// ---------------------------------------------------------------------------
// Input processing
// ---------------------------------------------------------------------------

void IrcPanel::processInput(const QString& text)
{
    // an ed3k room posts through the daemon, whatever IRC does
    if (IrcChannel* room = activeChannel(); room && room->type == IrcChannel::Ed3kRoom) {
        postToRoom(room->room, text);
        return;
    }
    // MFC CIrcChannelTabCtrl::ChatSend (IrcChannelTabCtrl.cpp:531-628)
    if (!m_irc->isConnected())
        return;

    const IrcRouting::InputContext ctx = inputContext();
    const IrcRouting::InputResult result = IrcRouting::interpretInput(text, ctx);
    for (const QString& line : result.raw)
        m_irc->sendRaw(line);

    const QString key = result.echoTo == IrcRouting::InputResult::Echo::Tab ? activeChannelName()
                                                                             : m_statusKey;
    if (result.echoTo != IrcRouting::InputResult::Echo::None) {
        if (result.ownMessage)
            appendToChannel(key, messageHtml(key, ctx.ownNick, result.echo));
        else
            appendInfo(key, result.echo, result.echoColor);
    }
    if (!result.sound.isEmpty())
        playIrcSound(result.sound);
}

IrcRouting::InputContext IrcPanel::inputContext()
{
    const IrcChannel* ch = activeChannel();
    IrcRouting::InputContext ctx;
    ctx.ownNick = m_irc->currentNick();
    if (ch && (ch->type == IrcChannel::Normal || ch->type == IrcChannel::Private)) {
        ctx.tabName = ch->name;
        ctx.isChannel = ch->type == IrcChannel::Normal;
        ctx.live = !ch->detached;
    }
    return ctx;
}

bool IrcPanel::canSend(const QString& text)
{
    const IrcChannel* ch = activeChannel();
    if (!ch || text.trimmed().isEmpty())
        return false;
    if (ch->type == IrcChannel::Ed3kRoom)
        return ch->room && m_ipc && m_ipc->isConnected() && ch->room->canPost();
    // the room list and the finder are no chat, nor an IRC command line
    if (ch->isEd3k() || !m_irc->isConnected())
        return false;
    // a left channel or chat: commands only, text would be taken for a raw line
    if (ch->detached && !text.startsWith(QLatin1Char('/')))
        return false;
    // e.g. "/me" in Status sends nothing
    return !IrcRouting::interpretInput(text, inputContext()).raw.isEmpty();
}

void IrcPanel::updateSendState()
{
    if (m_sendBtn)   // setupUi's first addTab fires currentChanged before the button exists
        m_sendBtn->setEnabled(canSend(m_input->text()));
    if (m_attachBtn) {
        const IrcChannel* ch = activeChannel();
        m_attachBtn->setEnabled(ch && ch->room && ch->room->canPost() && m_ipc && m_ipc->isConnected());
    }
}

void IrcPanel::addToHistory(const QString& text)
{
    auto* ch = activeChannel();
    if (!ch)
        return;

    ch->history.add(text);
}

void IrcPanel::autoCompleteNick()
{
    auto* ch = activeChannel();
    if (!ch)
        return;
    const QString input = m_input->text();
    if (input.isEmpty()) {
        ch->typed.clear();
        ch->tabbed.clear();
        return;
    }
    if (input != ch->tabbed) {   // edited since the last Tab: restart
        ch->typed = input;
        ch->tabbed.clear();
    }

    const qsizetype start = ch->typed.lastIndexOf(QLatin1Char(' ')) + 1;
    const QString word = ch->typed.mid(start);    // what is being completed
    const QString prev = ch->tabbed.mid(start);   // the last completion offered
    const QString head = ch->typed.left(start);

    // Next nick after prev in case-insensitive order, wrapping to the first.
    QString first;
    QString next;
    const QStringList nicks = ch->nicks.bareNicks();
    for (const QString& nick : nicks) {
        if (!nick.startsWith(word, Qt::CaseInsensitive))
            continue;
        if (first.isEmpty() || first.compare(nick, Qt::CaseInsensitive) > 0)
            first = nick;
        if (prev.compare(nick, Qt::CaseInsensitive) < 0
            && (next.isEmpty() || next.compare(nick, Qt::CaseInsensitive) > 0))
            next = nick;
    }
    if (!next.isEmpty())
        ch->tabbed = head + next;
    else if (!first.isEmpty())
        ch->tabbed = head + first;
    ch->typed = head + word;
    if (ch->tabbed.isEmpty())
        ch->tabbed = ch->typed;
    m_input->setText(ch->tabbed);
}

// ---------------------------------------------------------------------------
// Format buttons
// ---------------------------------------------------------------------------

void IrcPanel::insertFormatCode(char code)
{
    const int pos = m_input->cursorPosition();
    QString text = m_input->text();
    text.insert(pos, QChar(static_cast<char16_t>(code)));
    m_input->setText(text);
    m_input->setCursorPosition(pos + 1);
    m_input->setFocus();
}

void IrcPanel::showColorPopup()
{
    auto* menu = new QMenu(this);
    menu->setAttribute(Qt::WA_DeleteOnClose);

    auto* gridWidget = new QWidget(menu);
    auto* grid = new QGridLayout(gridWidget);
    grid->setSpacing(2);
    grid->setContentsMargins(4, 4, 4, 4);

    for (int i = 0; i < kMircColorCount; ++i) {
        auto* btn = new QToolButton(gridWidget);
        btn->setFixedSize(24, 24);
        btn->setAutoRaise(true);
        btn->setStyleSheet(QStringLiteral("background-color: %1; border: 1px solid #888;")
                               .arg(QLatin1StringView(kMircColors[i])));
        btn->setToolTip(QStringLiteral("Color %1").arg(i));

        connect(btn, &QToolButton::clicked, this, [this, i, menu]() {
            const int pos = m_input->cursorPosition();
            QString text = m_input->text();
            // Insert \x03 followed by color number
            QString colorCode = QStringLiteral("%1%2")
                                    .arg(QChar(char16_t(0x03)))
                                    .arg(i, 2, 10, QLatin1Char('0'));
            text.insert(pos, colorCode);
            m_input->setText(text);
            m_input->setCursorPosition(pos + static_cast<int>(colorCode.length()));
            m_input->setFocus();
            menu->close();
        });

        grid->addWidget(btn, i / 8, i % 8);
    }

    auto* widgetAction = new QWidgetAction(menu);
    widgetAction->setDefaultWidget(gridWidget);
    menu->addAction(widgetAction);

    menu->popup(m_colorBtn->mapToGlobal(QPoint(0, -menu->sizeHint().height())));
}

void IrcPanel::showSmileySelector()
{
    auto* menu = new QMenu(this);
    menu->setAttribute(Qt::WA_DeleteOnClose);

    auto* gridWidget = new QWidget(menu);
    auto* grid = new QGridLayout(gridWidget);
    grid->setSpacing(2);
    grid->setContentsMargins(4, 4, 4, 4);

    constexpr int kSmileyCols = 6;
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
            const int pos = m_input->cursorPosition();
            QString text = m_input->text();

            QString insert;
            if (pos > 0 && !text[pos - 1].isSpace())
                insert += QLatin1Char(' ');
            insert += code;
            if (pos < text.length() && !text[pos].isSpace())
                insert += QLatin1Char(' ');

            text.insert(pos, insert);
            m_input->setText(text);
            m_input->setCursorPosition(pos + static_cast<int>(insert.length()));
            m_input->setFocus();
            menu->close();
        });

        grid->addWidget(btn, i / kSmileyCols, i % kSmileyCols);
    }

    auto* widgetAction = new QWidgetAction(menu);
    widgetAction->setDefaultWidget(gridWidget);
    menu->addAction(widgetAction);

    menu->popup(m_smileyBtn->mapToGlobal(QPoint(0, -menu->sizeHint().height())));
}

void IrcPanel::forgetNickIfGone(const QString& nick)
{
    // Out of every channel we share: we no longer see who holds the nick
    for (const auto& ch : std::as_const(m_channels)) {
        if (!ch.isEd3k() && ch.nicks.contains(nick))
            return;
    }
    m_linkGate.forgetNick(nick);
}

QString IrcPanel::askIrcNick(const QString& start)
{
    bool ok = false;
    QString nick = QInputDialog::getText(
        this, tr("Select an IRC nick."),
        tr("Should be no longer than 25 characters: letters, digits or "
           "symbols [_-{}]\\.\nNick can be changed again in Options->IRC."),
        QLineEdit::Normal, start, &ok);
    if (!ok)
        return {};
    // Strip bad chars
    nick.remove(QRegularExpression(QStringLiteral("[^A-Za-z0-9_\\-{}\\[\\]\\\\]")));
    nick.truncate(25);
    if (!nick.isEmpty())
        thePrefs.setIrcNick(nick);
    return nick;
}

void IrcPanel::noteMessage(const QString& key, bool mention)
{
    // muted channel/private chat: markActivity's blue only, read when on screen
    if (theUiState.ircChannelMuted(key) && m_channels.value(key).type != IrcChannel::Ed3kRoom)
        return;
    if (!markUnread(key) || !window()->isActiveWindow())
        emit messageArrived(mention);
}

bool IrcPanel::markUnread(const QString& key)
{
    const int idx = findTab(key);
    const bool onScreen = isVisible() && idx >= 0 && idx == m_tabWidget->currentIndex();
    if (!onScreen && !m_unread.contains(key)) {
        m_unread.insert(key);
        if (m_unread.size() == 1)
            emit unreadChanged(true);
    }
    // red tab = unread, like the toolbar "!"
    if (idx >= 0 && idx != m_tabWidget->currentIndex())
        m_tabWidget->tabBar()->setTabTextColor(idx, roleColor(TextRole::Error));
    else if (idx < 0)
        updateRoomListUnread();
    return onScreen;
}

void IrcPanel::markRead(const QString& key)
{
    if (m_unread.remove(key) && m_unread.isEmpty())
        emit unreadChanged(false);
    updateRoomListUnread();
    rememberRoomRead(key);
}

void IrcPanel::setIrcChannelMuted(const QString& key, bool on)
{
    theUiState.setIrcChannelMuted(key, on);
    const int idx = findTab(key);
    if (on && m_unread.remove(key)) {
        // unread so far: blue now, the "!" goes when no other chat is unread
        if (m_unread.isEmpty())
            emit unreadChanged(false);
        if (idx >= 0 && idx != m_tabWidget->currentIndex())
            m_tabWidget->tabBar()->setTabTextColor(idx, roleColor(TextRole::Info));
    }
    setMutedTip(idx, on);
    if (m_channels.value(key).type == IrcChannel::Private)
        appendInfo(key, on ? tr("* Chat muted: new messages only turn its tab blue") : tr("* Chat unmuted"));
    else
        appendInfo(key, on ? tr("* Channel muted: new messages only turn its tab blue") : tr("* Channel unmuted"));
}

void IrcPanel::setMutedTip(int idx, bool muted)
{
    if (idx >= 0)
        m_tabWidget->setTabToolTip(idx, muted ? tr("Muted") : QString());
}

} // namespace eMule
