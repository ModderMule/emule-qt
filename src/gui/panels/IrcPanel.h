#pragma once

/// @file IrcPanel.h
/// @brief IRC tab panel replicating the MFC eMule IRC window.
///
/// Layout (matching IRC screenshots):
///   - Left:  Nick list (QListView) with "Nick (N)" header
///   - Right: Tabbed area with Status, Channels, and dynamic channel tabs
///   - Bottom: Connect/Close buttons, format toolbar, input field, Send button

#include "chat/IrcEmuleProto.h"
#include "chat/IrcNickList.h"
#include "chat/IrcRouting.h"
#include "utils/InputHistory.h"

#include "utils/SortHold.h"

#include <QFont>
#include <QMap>
#include <QCborArray>
#include <QHash>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>
#include <QWidget>

#include <functional>

class QAudioOutput;
class QLabel;
class QMediaPlayer;
class QLineEdit;
class QListView;
class QMenu;
class QPushButton;
class QSplitter;
class QStringListModel;
class QTabWidget;
class QTextBrowser;
class QToolButton;
class QTreeWidget;
class TestIrcTabActivity;

namespace eMule {

class ChatChannelView;
class ChatFindBar;
class Ed3kRoomFinder;
class Ed3kRoomList;
class Ed3kRoomTab;
class IpcClient;

class IrcClient;
class RoomNickProxy;

namespace Ipc {
class IpcMessage;
}

/// mIRC formatting state, carried across the pieces of one message.
///
/// A message is split at its links so they can be linkified from the raw text, and
/// bold/italic/colour has to survive those cuts — hence the state lives here rather
/// than inside renderMircCodes().
struct MircFormat {
    bool bold      = false;
    bool italic    = false;
    bool underline = false;
    int  fg        = -1;
    int  bg        = -1;
    bool inSpan    = false;

    /// Close the open <span>, if any. Returns the markup to append.
    [[nodiscard]] QString close();
};

/// Per-channel state for the IRC panel.
struct IrcChannel {
    /// Ed3kRoomList: the "Rooms (ed3k)" tab; Ed3kRoomFinder: "Find rooms (ed3k)"; Ed3kRoom: an
    /// ed3k room (room.md), not IRC.
    enum Type { Status, ChannelList, Normal, Private, Ed3kRoomList, Ed3kRoomFinder, Ed3kRoom };

    QString name;
    IrcNickList nicks;
    QString topic;
    QWidget* widget = nullptr;   ///< what the tab holds: the log, a topic/log splitter, or the list
    QTextBrowser* log = nullptr;        ///< where lines go; null for the channel list
    QTextBrowser* topicView = nullptr;  ///< the topic pane of a channel
    /// We are no longer in it — kicked or disconnected. The tab stays to be read,
    /// titled "(#name)" (MFC m_bDetached).
    bool detached = false;
    InputHistory history;        ///< Up/Down recall (IrcWnd.cpp:458)
    QString typed;               ///< Tab completion: what the user typed (MFC m_sTyped)
    QString tabbed;              ///< Tab completion: last completed input (MFC m_sTabd)
    Type type = Normal;
    Ed3kRoomTab* room = nullptr;   ///< the room of an Ed3kRoom tab (its widget)

    /// An ed3k tab: none of IRC's events touch it.
    [[nodiscard]] bool isEd3k() const { return type == Ed3kRoomList || type == Ed3kRoomFinder || type == Ed3kRoom; }
};

class IrcPanel : public QWidget {
    Q_OBJECT

public:
    explicit IrcPanel(QWidget* parent = nullptr);
    ~IrcPanel() override;

    /// Set a custom font on all IRC text browsers.
    void setCustomFont(const QFont& font);

    /// The daemon link, for eMule's add-friend / send-link exchange only: our own
    /// identity for the reply, and the friend list.
    /// Also the ed3k rooms (IPC 1120-1129): their pushes and the "Rooms (ed3k)" tab.
    void setIpcClient(IpcClient* ipc);

    /// The eD2K link "Send this to friend" offers, set from Shared Files' "Add To
    /// IRC Clipboard" (MFC CIrcWnd::SetSendFileString).
    void setSendLink(const QString& link) { m_sendLink = link; }

    [[nodiscard]] bool isIrcConnected() const;

    /// An `ed3k:room` link (ExternalLinkHandler, a click in a chat): asks, then joins and
    /// shows the room's tab.
    /// Asks, then joins and shows the room. False when the user said no, or when the
    /// room list is not in yet: then the link waits for it (membership check first).
    bool openEd3kRoomLink(const QString& link);

    /// True when the room list is in and holds @p link's room (same key + id).
    [[nodiscard]] bool isEd3kRoomMember(const QString& link) const;

    /// --subtab: the tab at @p index (Status, Rooms (ed3k), then channels and rooms); a room
    /// tab opens once the core lists it, so this waits up to 30 s for it.
    void switchToSubTab(int index);

    /// Status bar message icon: the leftmost tab with unread messages comes on screen.
    void showFirstUnread();

    /// Chat options changed (moderator star): the nick list and room logs drawn again.
    void applyChatPrefs();

signals:
    /// A link in a channel, private or status tab was clicked. Carries the link as
    /// PLAIN TEXT, not a QUrl: an eD2K link is not a representable QUrl, and one
    /// built from it stringifies back to an empty string (see TextLinks.h).
    /// main.cpp routes it, which is why this panel needs no IpcClient of its own.
    void linkActivated(const QString& link);
    /// A peer sent an eD2K link and the options let it in: start it.
    void linkReceived(const QString& link);
    /// Logged in or gone; Shared Files greys "Add To IRC Clipboard" with it.
    void ircConnectionChanged(bool connected);
    /// A room link that waited for the room list was joined: show the IRC tab.
    void ed3kRoomJoined();
    /// The user opened an NZB, DLC or torrent posted in an ed3k room: to its add dialog.
    void roomFileOpened(const QString& name, const QByteArray& bytes);
    /// Some channel, private chat or ed3k room holds messages not read yet (or none now).
    void unreadChanged(bool unread);
    /// Someone's message arrived while not on screen; @p mention: private, my nick, or a reply
    /// to my post.
    void messageArrived(bool mention);

protected:
    bool eventFilter(QObject* obj, QEvent* event) override;
    void showEvent(QShowEvent* event) override;

private slots:
    // Connection flow
    void onConnectClicked();
    void onCloseClicked();
    void onSendClicked();
    void onTabChanged(int index);
    void onTabCloseRequested(int index);
    /// Right click on a channel or ed3k room tab: Mute.
    void onTabContextMenu(const QPoint& pos);

    // IRC signals
    void onIrcConnected();
    void onIrcLoggedIn();
    void onIrcDisconnected();
    void onIrcSocketError(const QString& error);
    void onStatusMessage(const QString& message);
    void onChannelMessage(const QString& channel, const QString& nick,
                          const QString& message);
    void onPrivateMessage(const QString& nick, const QString& message);
    void onActionReceived(const QString& target, const QString& nick,
                          const QString& message);
    void onNoticeReceived(const QString& source, const QString& target,
                          const QString& message);
    void onUserJoined(const QString& channel, const QString& nick);
    void onUserParted(const QString& channel, const QString& nick,
                      const QString& reason);
    void onUserQuit(const QString& nick, const QString& reason);
    void onUserKicked(const QString& channel, const QString& nick,
                      const QString& by, const QString& reason);
    void onNickChanged(const QString& oldNick, const QString& newNick);
    void onTopicChanged(const QString& channel, const QString& nick,
                        const QString& topic);
    void onNamesReceived(const QString& channel, const QStringList& nicks);
    void onNamesFinished(const QString& channel);
    void onChannelListed(const QString& channel, int userCount,
                         const QString& topic);
    void onChannelListStarted();
    void onChannelListFinished();
    void onNickInUse(const QString& nick);
    void onModeChanged(const QString& target, const QString& nick,
                       const QString& modes, const QString& params);
    void onServerNumeric(int code, const QString& payload);
    void onPingPong();
    void onSoundReceived(const QString& target, const QString& nick, const QString& params);
    void onEmuleProto(const QString& nick, const QString& body, const QString& userHost);
    void onNickContextMenu(const QPoint& pos);

private:
    void setupUi();
    void connectIrcSignals();

    // Tab/channel management
    int findTab(const QString& name) const;
    int ensureChannelTab(const QString& name, IrcChannel::Type type = IrcChannel::Normal);
    void removeChannelTab(const QString& name);
    /// Keep the tab but mark it left: "(#name)", empty nick list.
    void detachChannel(const QString& key);
    /// The Close button and a tab's own close box.
    void closeChannel(const QString& key);
    void removeAllChannelTabs();
    [[nodiscard]] QString activeChannelName() const;
    IrcChannel* activeChannel();

    // Display helpers
    void appendToChannel(const QString& channel, const QString& html);
    void appendToStatus(const QString& html);
    /// An event line ("* nick has joined", "-nick- notice"); coloured by its first
    /// character unless @p color says otherwise.
    void appendInfo(const QString& key, const QString& text,
                    IrcRouting::LineColor color = IrcRouting::LineColor::Default);
    /// "<@nick> text" for a channel or private chat.
    [[nodiscard]] QString messageHtml(const QString& key, const QString& nick, const QString& message) const;
    /// The line of messageHtml for a name as shown: an IRC message or an ed3k post.
    [[nodiscard]] QString messageLine(const QString& stamp, const QString& shown, const QString& message, bool own) const;
    /// Soft tab colour for a line in a tab not shown; never over the red of unread.
    void markActivity(const QString& key);
    /// Someone's message in tab @p key: unread unless on screen; sound and alert (MainWindow).
    void noteMessage(const QString& key, bool mention);
    /// Tab @p key unread unless on screen (red tab, toolbar "!"); true when on screen.
    bool markUnread(const QString& key);
    /// Tab @p key read or gone.
    void markRead(const QString& key);
    /// IRC channel mute (UiState, GUI only): messages only turn the tab blue.
    void setIrcChannelMuted(const QString& key, bool on);
    /// "Muted" tooltip on tab @p idx.
    void setMutedTip(int idx, bool muted);
    void playIrcSound(const QString& fileName);
    [[nodiscard]] QString formatTimestamp() const;
    [[nodiscard]] QString renderMircCodes(QStringView text, MircFormat& fmt) const;
    [[nodiscard]] QString formatMessage(const QString& text) const;

    // Nick list
    void updateNickList();
    /// The selected nick without its mode prefix; empty when none.
    [[nodiscard]] QString selectedNick() const;
    void openPrivateChannel(const QString& nick);
    void joinSelectedChannels(QTreeWidget* tree);

    // eMule's CTCP extensions (IrcEmuleProto.h)
    void requestFriend(const QString& nick);
    void sendLinkTo(const QString& nick);
    void answerFriendRequest(const QString& nick, const QString& verify);
    void protoNotice(const QString& text);
    /// PART / KICK: drop @p nick from m_linkGate once it is in none of our channels.
    void forgetNickIfGone(const QString& nick);

    // Input processing
    void processInput(const QString& text);
    /// What @ref IrcRouting::interpretInput needs to know of the tab on screen.
    [[nodiscard]] IrcRouting::InputContext inputContext();
    /// @p text would go somewhere from the tab on screen.
    [[nodiscard]] bool canSend(const QString& text);
    /// Send greyed while the line would go nowhere.
    void updateSendState();
    void addToHistory(const QString& text);
    /// Tab: complete the last word to the next matching nick (IrcChannelTabCtrl.cpp:84).
    void autoCompleteNick();

    // Format buttons
    void insertFormatCode(char code);
    void showColorPopup();
    void showSmileySelector();

    // ed3k rooms (IrcPanelEd3k.cpp)
    void connectEd3kRooms();
    void refreshEd3kRooms();
    friend class ::TestIrcTabActivity;
    void onEd3kRooms(const Ipc::IpcMessage& reply);
    void onEd3kRoomPost(const Ipc::IpcMessage& msg);
    void onEd3kRoomPostsRemoved(const Ipc::IpcMessage& msg);
    void onEd3kRoomPresence(const Ipc::IpcMessage& msg);
    void onEd3kRoomNotice(const Ipc::IpcMessage& msg);
    void onEd3kRoomAction(int action, const QString& room);
    /// The tab of @p room (made from its list row when missing); null when unknown.
    Ed3kRoomTab* ensureRoomTab(const QString& room, bool show = false);
    [[nodiscard]] Ed3kRoomTab* roomTab(const QString& room) const;
    /// After the first posts of a tab: those after the read mark (uistate) are unread.
    void noteUnreadRoomPosts(Ed3kRoomTab* tab);
    /// The list row (GetEd3kRooms) of @p room; empty when unknown.
    [[nodiscard]] QCborMap roomRow(const QString& room) const;
    /// A post of a joined room whose tab the user closed: the alerts a tab gives.
    void noteClosedRoomPost(const QString& room, const QCborMap& map);
    /// Once per node start: posts of a closed room after its read mark are unread.
    void checkClosedRoom(const QString& room);
    /// Closed rooms with unread posts: red row and red "Rooms (ed3k)" tab.
    void updateRoomListUnread();
    /// A post of a muted room: blue tab, or blue row without a tab; read when on screen.
    void noteMutedRoomPost(const QString& room);
    /// Room mute (UiState, GUI only): unread goes blue on mute, red again on unmute.
    void setEd3kRoomMuted(const QString& room, bool on);
    /// Room tab @p key read: its newest post is the read mark.
    void rememberRoomRead(const QString& key);
    /// Posts @p text in the active room tab.
    void postToRoom(Ed3kRoomTab* tab, const QString& text);
    void postToRoom(Ed3kRoomTab* tab, const QString& text, const QString& replyTo, bool withoutInfo);
    /// A room with a secret whose room info isn't here yet (room.md §2.1): post anyway?
    void askWithoutInfo(const QString& room, const QString& text, const QString& replyTo);
    void ed3kNickMenu(Ed3kRoomTab* tab, const QString& shown, const QPoint& globalPos);
    void fillEd3kNickMenu(QMenu& menu, Ed3kRoomTab* tab, const QString& shown);
    void dumpEd3kNickMenus();
    void selfTestRoomFiles(const QString& dir);
    void createEd3kRoom();
    /// Owner: the room listed for everyone (room.md §5.1), or no longer.
    void setEd3kRoomListed(const QString& room, bool on);
    /// @p askNick: a nick for this room alone, else the usual one (ed3kNick).
    void joinEd3kRoom(const QString& link, bool askNick = false);
    void editEd3kRoomInfo(Ed3kRoomTab* tab);
    void admitEd3kMember(const QString& room, const QString& memberKey);
    void moderateEd3kMember(const QString& room, int action, const QString& memberKey);
    /// Asks, then bans. @p keep: only later posts are refused, else the held ones go too (room.md §2.3).
    /// @p names: one per key.
    /// @return true once sent.
    bool banEd3kMembers(QWidget* parent, const QString& room, const QStringList& memberKeys, const QStringList& names, bool keep);
    void setEd3kModerator(Ed3kRoomTab* tab, const QString& memberKey, bool on);
    /// The keys banned now, to lift (room.md §2.3).
    void showEd3kBans(Ed3kRoomTab* tab);
    /// §2.7: hidden invite posts per author, for a moderator.
    void showEd3kInvitePosts(Ed3kRoomTab* tab);
    void openEd3kInvitePosts(Ed3kRoomTab* tab);
    /// §2.6: the attach button shows in a room tab that takes media.
    void updateAttachButton();
    /// A picked file posted with the input line as caption (room.md §2.6).
    void attachToRoom();
    /// @p data (a file or a pasted image) posted to @p tab; false: refused with a message.
    bool postMediaToRoom(Ed3kRoomTab* tab, const QByteArray& media, const QString& name);
    void onEd3kRoomMedia(const Ipc::IpcMessage& msg);
    /// §2.5: the next post of @p tab answers @p postId.
    void replyInEd3kRoom(Ed3kRoomTab* tab, const QString& postId);
    /// Asks for the new text of an own post, or whether to take it back (room.md §2.8).
    void changeInEd3kRoom(Ed3kRoomTab* tab, const QString& postId, bool retract);
    /// §2.7: a private room with @p memberKey of @p tab's room, after a question.
    void startEd3kPrivateChat(Ed3kRoomTab* tab, const QString& memberKey);
    /// Sends the invite; @p then runs with the chat's tab once it is open.
    void inviteEd3kMember(const QString& room, const QString& memberKey, const QString& shown,
                          std::function<void(Ed3kRoomTab*)> then = {});
    /// "Ask to be friends...": this node's friend link into a private chat with @p memberKey, after
    /// a question; the member adds it, then the user accepts the request (friend.md §3).
    void askEd3kFriend(Ed3kRoomTab* tab, const QString& memberKey);
    /// §2.7: asks about open invites, each once per GUI run; closes answered ones.
    void showEd3kInvites(const QCborArray& invites);
    /// Opens the tab of a room a request made or joined.
    void showEd3kRoom(const QString& room);
    /// §2.7: a line when a third member shows up in a private chat.
    void checkEd3kPrivateChat(Ed3kRoomTab* tab);
    /// §6: a member ID muted (or unmuted) here alone; kept by the daemon.
    void muteEd3kMember(const QString& room, const QString& memberId, bool on);
    /// A failed room request: "error" of the reply as a line in Status.
    void ed3kRoomFailed(const QString& what, const Ipc::IpcMessage& reply);
    /// Room nick: the IRC nick, else the eMule nick unless a default one (a URL); empty: none.
    [[nodiscard]] QString ed3kNick() const;
    /// The IRC nick prompt (also for ed3k rooms without a nick); stored in Options->IRC. Empty: cancelled.
    [[nodiscard]] QString askIrcNick(const QString& start);

    // Members
    IrcClient* m_irc = nullptr;
    IpcClient* m_ipc = nullptr;
    QString m_sendLink;             ///< link "Send this to friend" offers
    quint32 m_verify = 0;           ///< nonce of our pending friend request, 0 = none
    QString m_verifyNick;           ///< whom that request went to
    IrcLinkGate m_linkGate;         ///< friends-only SENDLINK: hashes our own handshake bound
    qint64 m_lastProtoRequestMs = 0;   ///< flood guard, as MFC m_dwLastRequest

    // Layout widgets
    QSplitter* m_splitter = nullptr;
    QLabel* m_nickLabel = nullptr;
    QListView* m_nickListView = nullptr;
    QStringListModel* m_nickModel = nullptr;
    RoomNickProxy* m_nickProxy = nullptr;   ///< ed3k rooms: a star for "@", no "@"
    QTabWidget* m_tabWidget = nullptr;
    ChatFindBar* m_findBar = nullptr;   ///< Ctrl+F in the current tab's log
    QTextBrowser* m_statusBrowser = nullptr;

    // Bottom bar
    QPushButton* m_connectBtn = nullptr;
    QPushButton* m_closeBtn = nullptr;
    QToolButton* m_smileyBtn = nullptr;
    QToolButton* m_boldBtn = nullptr;
    QToolButton* m_italicBtn = nullptr;
    QToolButton* m_underlineBtn = nullptr;
    QToolButton* m_colorBtn = nullptr;
    QToolButton* m_resetBtn = nullptr;
    QLineEdit* m_input = nullptr;
    QPushButton* m_sendBtn = nullptr;
    QToolButton* m_attachBtn = nullptr;   ///< ed3k room media (§2.6)

    // Channel state
    QMap<QString, IrcChannel> m_channels; // keyed by lowercase name
    QString m_statusKey;                  // key for Status tab in m_channels
    QSet<QString> m_unread;               // keys of tabs with unread messages
    QFont m_customFont;                   // custom font for text browsers

    // Channel list accumulator
    QTreeWidget* m_channelListWidget = nullptr;
    SortHold m_channelSort;   ///< thousands of LIST replies: one sort per loop turn
    bool m_channelListPending = false;

    // ed3k rooms: the "Rooms (ed3k)" tab while the node runs
    Ed3kRoomList* m_roomList = nullptr;
    Ed3kRoomFinder* m_roomFinder = nullptr;   ///< "Find rooms (ed3k)", next to it
    QStringList m_pendingRoomLinks;     ///< room links opened before the first room list
    bool m_roomListShownOnce = false;   ///< first "Rooms (ed3k)" tab of this GUI run gets the focus
    QHash<QString, QPointer<QWidget>> m_inviteBoxes;   ///< invite id -> its question (§2.7); null: closed
    QSet<QString> m_chatsNotAlone;   ///< private chats whose third member was told
    QHash<QString, QSet<QString>> m_closedRooms;   ///< joined room without a tab -> its unread post ids
    QSet<QString> m_roomActivity;   ///< muted rooms (hex) without a tab that got posts: blue rows

    // CTCP SOUND playback, created on first use
    QMediaPlayer* m_soundPlayer = nullptr;
    QAudioOutput* m_soundOutput = nullptr;
};

} // namespace eMule
