#pragma once

/// @file MessagesPanel.h
/// @brief Messages tab panel replicating the MFC eMule Messages window.
///
/// Layout (matching Messages screenshots):
///   - Left:  Friend list (QListView) with "Friends (N)" header + Info section
///   - Right: Chat area with "Messages" icon+label header, per-friend chat tabs,
///            message input, Send/Close buttons

#include "IpcMessage.h"

#include "utils/InputHistory.h"

#include <QHash>
#include <QImage>
#include <QMap>
#include <QSet>
#include <QString>
#include <QVector>
#include <QWidget>

#include <memory>

class QLabel;
class QLineEdit;
class QListView;
class QMenu;
class QPushButton;
class QSplitter;
class QTabBar;
class QContextMenuEvent;
class QTextBrowser;
class QTimer;
class QToolButton;

namespace eMule {

class ChatNetwork;
class FriendListModel;
class IpcClient;
class ChatFindBar;
class LogTextView;
class PanelPoller;

struct ChatMsg {
    QString sender;
    QString text;
    bool    outgoing = false;
    /// A status line from the connection attempt ("*** Connecting"), shown without a
    /// sender and in grey, as MFC's chat window does with STATUS_MSG_COLOR.
    bool    system = false;
    /// A captcha the peer wants solved, shown under a system line.
    QImage  image;
    qint64  timestamp = 0;
    quint64 id = 0;             ///< ed3k message id; 0: can't be changed
    bool    edited = false;     ///< chat.md §2
    bool    retracted = false;
};

class MessagesPanel : public QWidget {
    Q_OBJECT

public:
    explicit MessagesPanel(QWidget* parent = nullptr);
    ~MessagesPanel() override;

    void setIpcClient(IpcClient* client);

    /// Open (or raise) the chat tab for a client — MFC CChatWnd::StartSession.
    void startSession(const QString& userHash, const QString& userName);

    /// Re-read the options this panel acts on ("Show smileys").
    void applyDisplayOptions()
    {
        m_displayedMsgs.clear();   // links, smileys, colours: all again
        updateChatDisplay();
    }

    /// Set a custom font on the chat browser.
    void setCustomFont(const QFont& font);

    /// An `ed3k:friend` link opened from outside (friend.md §2, §3): the Add dialog filled
    /// in, added only on the user's Add (never without the user).
    void addEd3kFriendLink(const QString& link);

    /// Status bar message icon: the leftmost chat tab with unread messages comes on screen.
    void showFirstUnread();

signals:
    /// A link in the chat was clicked. Carries the link as PLAIN TEXT, not a QUrl:
    /// an eD2K link is not a representable QUrl, and one built from it stringifies
    /// back to an empty string (see TextLinks.h). main.cpp routes it.
    void linkActivated(const QString& link);

    /// Unread chat, for the status bar's message icon (MFC ShowMessageState):
    /// 0 none, 1 and 2 the two blink phases.
    void messageStateChanged(int state);

    /// A message arrived for a session that is not on screen. @p newSession: it
    /// opened the session (a closed one counts as new again).
    void unseenChatMessage(const QString& userName, const QString& text, bool newSession);

protected:
    void showEvent(QShowEvent* event) override;
    /// Up/Down in the message input recall sent lines (ChatWnd.cpp:374).
    bool eventFilter(QObject* obj, QEvent* event) override;

private slots:
    void onFriendClicked(const QModelIndex& index);
    void onSendClicked();
    void onChatStatePush(const Ipc::IpcMessage& msg);
    void onChatCaptchaPush(const Ipc::IpcMessage& msg);
    void onChatCaptchaResultPush(const Ipc::IpcMessage& msg);
    void onCloseClicked();
    void onRefreshTimer();
    void onFriendContextMenu(const QPoint& pos);
    void onChatTabContextMenu(const QPoint& pos);
    void onChatMessagePush(const Ipc::IpcMessage& msg);
    void onFriendListPush(const Ipc::IpcMessage& msg);
    void onEd3kChatMessagePush(const Ipc::IpcMessage& msg);
    void onEd3kChatStatePush(const Ipc::IpcMessage& msg);
    void onEd3kChatFailedPush(const Ipc::IpcMessage& msg);
    void onEd3kFriendRequestPush(const Ipc::IpcMessage& msg);
    void showSmileySelector();
    void onChatTabChanged(int index);
    void onChatTabCloseRequested(int index);

private:
    void setupUi();
    void requestFriendList();
    void updateInfoSection(int row);
    void showFriendDetails(const QModelIndex& index);
    void updateChatDisplay();
    void appendChatStatus(const QString& friendHash, const QString& text,
                          const QImage& image = {});
    void appendChatMessage(const QString& friendHash, const QString& sender,
                           const QString& text, bool outgoing, quint64 id = 0);
    /// An ed3k message @p id changed or taken back (chat.md §2); false: not held.
    bool applyChatChange(const QString& key, quint64 id, const QString& text, bool retract, bool outgoing);
    /// The log's menu, with Edit and Delete on an own ed3k message.
    void showChatMenu(QContextMenuEvent* event);
    void changeChatMessage(const QString& key, quint64 id, bool retract);
    [[nodiscard]] QString saveSelection() const;
    void restoreSelection(const QString& key);

    void showAddFriendDialog();
    /// The Add dialog; @p ed3kLink filled in when not empty.
    void runAddFriendDialog(const QString& ed3kLink);
    void showFindDialog();
    void removeSelectedFriend();   ///< MP_REMOVEFRIEND — menu and Del/⌫
    /// Asks for a name of the user's own for the selected friend (F2)
    void renameSelectedFriend();
    /// Open chat tabs follow the names in the friend list
    void updateTabNames();

    [[nodiscard]] int findTabByHash(const QString& friendHash) const;
    /// @p activate false opens it in the background, as an incoming message does.
    void openChatTab(const QString& friendHash, const QString& friendName, bool activate = true);
    void closeChatTab(int tabIndex);
    /// The chat @p from goes on as @p to: a friend added by IP has learned its hash.
    void moveChat(const QString& from, const QString& to);
    void updateTabBarVisibility();
    /// Send greyed without a chat, a core or text.
    [[nodiscard]] bool canSend() const;
    void updateSendState();

    /// A message in chat @p key (either network): history, tab, unread cue.
    void receiveChatMessage(const QString& key, const QString& senderName, const QString& text, quint64 id = 0);
    /// A dial or look line (ChatConnectProgress) in an open chat.
    void showChatProgress(const QString& key, int progress);
    /// The network a chat key belongs to.
    [[nodiscard]] ChatNetwork& networkFor(const QString& key) const;
    /// Asks the user once per key to accept or decline an ed3k friend request.
    void askEd3kFriendRequest(const QString& key, const QString& node, const QString& text);
    /// "Copy my ed3k friend link": GetEd3kMyFriendLink with a request value, to the clipboard.
    void copyMyEd3kLink();

    /// Mark or clear a session as unread.
    void setNotify(const QString& friendHash, bool on);
    /// Tab icons, tab text colour and the status-bar state for unread sessions.
    void refreshNotifyCues();

    QString m_infoShownHash;          ///< friend the info box is showing
    bool m_infoNoViewShared = false;  ///< its linked client refuses "View Shared Files"

    // Models
    FriendListModel* m_friendModel = nullptr;

    // Views
    QListView*    m_friendListView = nullptr;
    QLabel*       m_friendsLabel = nullptr;
    LogTextView*  m_chatBrowser = nullptr;
    ChatFindBar*  m_findBar = nullptr;       ///< Ctrl+F in the chat
    QLineEdit*    m_messageInput = nullptr;
    QToolButton*  m_smileyBtn = nullptr;
    QPushButton*  m_sendBtn = nullptr;
    QPushButton*  m_closeBtn = nullptr;

    // Chat tab bar (per-friend tabs)
    QTabBar* m_chatTabBar = nullptr;

    // Info section labels
    QLabel* m_infoName = nullptr;
    QLabel* m_infoHash = nullptr;
    QLabel* m_infoSoftware = nullptr;
    QLabel* m_infoIdent = nullptr;
    QLabel* m_infoUploaded = nullptr;
    QLabel* m_infoDownloaded = nullptr;

    // Context menu
    QMenu* m_contextMenu = nullptr;

    // Splitter
    QSplitter* m_splitter = nullptr;
    bool m_splitDefaultPending = false;   ///< no saved sizes: 25/75 on first show

    // Refresh timer
    /// Friend list refresh, suspended while this panel is not the visible tab.
    PanelPoller* m_poller = nullptr;

    // IPC client
    IpcClient* m_ipc = nullptr;
    /// The calls that differ between eD2K and ed3k friends (ChatNetwork.h)
    std::unique_ptr<ChatNetwork> m_ed2kNet;
    std::unique_ptr<ChatNetwork> m_ed3kNet;
    bool m_ed3kRunning = false;          ///< GetEd3kFriends "running"
    QSet<QString> m_ed3kAsked;           ///< request keys already put to the user

    // Active chat friend hash
    QString m_activeFriendHash;
    QString m_displayedFriendHash;   ///< chat the browser currently shows
    QList<size_t> m_displayedMsgs;   ///< hash of each message it shows, for append-only updates

    // Chat history (session-only, keyed by friend hash)
    QMap<QString, QVector<ChatMsg>> m_chatHistory;
    QHash<QString, InputHistory> m_inputHistory;   ///< per friend hash, sent lines

    // Unread sessions (MFC chat item `notify`), blinking while any are left
    QSet<QString> m_notifyHashes;
    QTimer* m_blinkTimer = nullptr;
    bool m_blinkOn = true;
    int m_messageState = 0;
};

} // namespace eMule
