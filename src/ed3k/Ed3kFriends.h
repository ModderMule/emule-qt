#pragma once

/// @file Ed3kFriends.h
/// @brief ed3k friends (friend.md) and chat (chat.md) in the daemon: the Friend* and Chat*
/// events of the session, the friend view for IPC, names, addresses and chat sends.
///
/// - Chats are keyed by node ID (a ChatMessage carries only the node).
/// - A send goes to the newest address known (FriendFound/FriendSeen), else to the node
///   alone (an open connection is used at once). A friend's send that fails Unreachable or
///   Lost is retried once after a look (friendFind): chatProgress tells the GUI.
/// - Names come from `dn` of the added link and are kept in Config/ed3k/friend-names.dat
///   (not a credential). Open links, their text and the state blob are credentials: never
///   logged (ffi.md "Friends").
/// - Presence looks on while the node runs (friendSetPresence).
/// - The chat log: what was said in this run, for clients that come and go (qDonkey). Memory only.
/// - The friend slot (eMule's, friend.md §4 local policy): one friend waits ahead of the upload
///   queue; kept in Config/ed3k/friend-slot.dat and set again at every start.

#include "Ed3kFfi.h"

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

namespace eMule::ed3k {

class Ed3kSession;

class Ed3kFriends : public QObject {
    Q_OBJECT

public:
    /// One friend as the GUI shows it.
    struct Friend {
        ::ed3k::Key32 key{};
        ::ed3k::NodeId node;
        QString name;           ///< `dn` of the link; empty: unknown
        bool mutual = false;    ///< it added us too
        bool asking = false;    ///< our request to it is pending
        bool heldLink = false;  ///< an open link of it is held
        std::optional<::ed3k::Address> addr;   ///< newest known address
        qint64 lastSeen = 0;    ///< Unix s of that address; 0 never
        bool friendSlot = false;   ///< holds the friend slot
    };
    /// A request shown to the user, each key once (friend.md §3).
    struct Request {
        ::ed3k::Key32 key{};
        ::ed3k::NodeId node;
        QString text;
        std::uint64_t issued = 0;
    };
    /// One message of the log.
    struct ChatEntry {
        enum class State : int { Sending, Sent, Failed };
        std::uint64_t id = 0;      ///< own: the one sendChat gave; else the sender's
        qint64 at = 0;             ///< ms, unique and rising over all chats
        bool mine = false;
        QString text;
        State state = State::Sent;
        int why = 0;               ///< ED3K_ASK_* of a failed one
        quint32 retryAfter = 0;
        bool whole = true;         ///< in one message: can be changed (chat.md §2)
        bool edited = false;
        bool retracted = false;
    };
    /// From the eD2K "Messages and Comments" options (DaemonApp; tests set them).
    struct ChatOptions {
        bool friendsOnly = false;   ///< msgOnlyFriends: ChatPolicy::FriendsOnly
        bool rateLimit = true;      ///< enableSpamFilter: the engine's 20 a minute, else none
        QStringList filter;         ///< messageFilter split at '|': such messages dropped
    };
    /// What chatProgress says (values of ChatConnectProgress the GUI knows).
    enum class Progress : int { Searching = 2, Found = 3, Failed = 5 };

    explicit Ed3kFriends(Ed3kSession& session, QObject* parent = nullptr);
    ~Ed3kFriends() override;

    void setChatOptions(const ChatOptions& options);
    [[nodiscard]] const ChatOptions& chatOptions() const { return m_options; }

    [[nodiscard]] bool isRunning() const;
    /// Every friend; empty while not running.
    [[nodiscard]] std::vector<Friend> friends();
    /// Requests waiting for the user's answer.
    [[nodiscard]] std::vector<Request> requests() const;
    [[nodiscard]] bool isFriend(const ::ed3k::NodeId& node);
    /// Friend name of @p node, empty when unknown.
    [[nodiscard]] QString nameOf(const ::ed3k::NodeId& node);

    /// Adds an `ed3k:friend` link (with `r`: a request carrying @p text). The new key.
    ::ed3k::Result<::ed3k::Key32> add(const QString& link, const QString& text);
    ::ed3k::Result<> remove(const ::ed3k::Key32& key);
    /// The user's name for a friend; empty: none. NotFound: no friend.
    ::ed3k::Result<> rename(const ::ed3k::Key32& key, const QString& name);
    /// The friend slot to @p key (one at a time), or off when @p on is false.
    ::ed3k::Result<> setFriendSlot(const ::ed3k::Key32& key, bool on);
    /// No friend slot (the eD2K one was set: one slot for both networks).
    void clearFriendSlot();
    [[nodiscard]] std::optional<::ed3k::Key32> friendSlot() const { return m_slot; }
    /// The user's answer to a request (friend.md §3).
    ::ed3k::Result<> answerRequest(const ::ed3k::Key32& key, bool accept);
    /// This node's friend link, with `r` when @p withRequest; a name as `dn`.
    ::ed3k::Result<QString> myLink(bool withRequest, const QString& name);
    /// The open link (friend.md §2: whoever holds it finds this node in Kad) named @p name, made
    /// when there is none. A credential: never logged.
    ::ed3k::Result<QString> openLink(const QString& name);
    /// Takes the open links named @p name back.
    void revokeOpenLinks(const QString& name);
    /// Sends @p text to @p node; the ids of its messages (each ends as chatSent/chatFailed).
    ::ed3k::Result<std::vector<std::uint64_t>> sendChat(const ::ed3k::NodeId& node, const QString& text);
    /// Changes the own message @p edits to @p node, or takes it back (nullopt), chat.md §2; the id of
    /// the message that says so. Ends as chatSent/chatFailed. State: not delivered yet.
    ::ed3k::Result<std::uint64_t> changeChat(const ::ed3k::NodeId& node, std::uint64_t edits, const std::optional<QString>& text);
    /// The chat window closed: sends waiting for a look are dropped.
    void endChat(const ::ed3k::NodeId& node);
    /// The log of @p node, oldest first; empty: none.
    [[nodiscard]] std::vector<ChatEntry> chatLog(const ::ed3k::NodeId& node) const;
    /// The nodes with a log.
    [[nodiscard]] std::vector<::ed3k::NodeId> chatNodes() const;
    void clearChatLog(const ::ed3k::NodeId& node);
    static constexpr qint64 kEditS = 900;        ///< chat.md §2 (initial)
    static constexpr qint64 kRetractS = 3600;
    static constexpr std::size_t kLogEntries = 500;        ///< per chat
    static constexpr qsizetype kLogChars = 128 * 1024;     ///< per chat
    static constexpr std::size_t kLogChats = 64;

    /// How to reach @p node: its newest known address, else the node alone.
    [[nodiscard]] ::ed3k::Source sourceOf(const ::ed3k::NodeId& node) const;
    [[nodiscard]] std::optional<::ed3k::Key32> keyOfNode(const ::ed3k::NodeId& node);
    [[nodiscard]] static QByteArray toBytes(std::span<const std::uint8_t> bytes);
    [[nodiscard]] static std::optional<::ed3k::Key32> keyFrom(const QByteArray& bytes);
    [[nodiscard]] static std::optional<::ed3k::NodeId> nodeFrom(const QByteArray& bytes);

signals:
    /// rename() gave @p key (32 bytes) this name
    void friendRenamed(const QByteArray& key, const QString& name);
    /// The list, a name, an address or a request changed.
    void friendsChanged();
    /// A message to show once; @p node 16 bytes.
    /// @p edits: the message of that node it changes (0 none), taken back with @p retract.
    void chatMessage(const QByteArray& node, const QString& name, const QString& text, quint64 id, quint64 edits, bool retract);
    void chatSent(const QByteArray& node, quint64 id);
    /// @p why AskFailure (ED3K_ASK_*), @p retryAfter s.
    void chatFailed(const QByteArray& node, quint64 id, int why, quint32 retryAfter);
    /// A friend's send waits for a look: Progress.
    void chatProgress(const QByteArray& node, int progress);
    /// The log of @p node: @p entry new or changed; nullopt: cleared.
    void chatLogged(const QByteArray& node, const QString& name, const std::optional<eMule::ed3k::Ed3kFriends::ChatEntry>& entry, bool isNew);
    /// A request to answer with answerRequest.
    void friendRequest(const QByteArray& key, const QByteArray& node, const QString& text, quint64 issued);

private:
    /// The open links of this node with `dn` @p name: id and text
    [[nodiscard]] std::vector<std::pair<std::uint64_t, QString>> openLinksNamed(const QString& name);
    /// A send that may be retried after a look.
    struct Outgoing {
        ::ed3k::NodeId node;
        QString text;
        std::uint64_t group = 0;   ///< first id of the send
        bool retried = false;
        std::uint64_t edits = 0;   ///< a change of this own message (chat.md §2)
        bool retract = false;
        std::uint64_t entry = 0;   ///< its log entry (the first id, also after a retry)
    };
    /// A message taken, while it may be changed.
    struct Taken {
        std::uint64_t id = 0;
        qint64 at = 0;
        bool change = false;
        std::string subject;       ///< its thread: a change names it too
        std::uint64_t edits = 0;   ///< a change taken before its target counts once that came
        bool retract = false;
        QString text;
    };
    static constexpr std::size_t kTakenMax = 1024;   ///< per node

    void onEventPolled(const ::ed3k::Event& event, bool* handled);
    void onSessionStatus();
    void attach();
    void applyChatOptions();
    void onChatFailed(const ::ed3k::event::ChatFailed& f);
    /// Remembers a taken message; whether the change it carries counts (chat.md §2).
    bool noteTaken(const ::ed3k::event::ChatMessage& m);
    /// The changes of @p m taken before it, oldest first.
    [[nodiscard]] std::vector<Taken> earlyChanges(const ::ed3k::event::ChatMessage& m) const;
    /// Sends @p o; the ids.
    ::ed3k::Result<std::vector<std::uint64_t>> sendNow(const Outgoing& o);
    void onFound(const ::ed3k::Key32& key, const ::ed3k::NodeId& node, const ::ed3k::Address& addr, qint64 when);
    void onNotFound(const ::ed3k::NodeId& node);
    void logEntry(const ::ed3k::NodeId& node, ChatEntry entry);
    /// The own (@p mine) or their message @p id of the log; null: not held.
    [[nodiscard]] ChatEntry* findEntry(const ::ed3k::NodeId& node, std::uint64_t id, bool mine);
    void changeEntry(const ::ed3k::NodeId& node, ChatEntry& entry, const QString& text, bool retract);
    /// @p o ended: the log says how.
    void logSent(const Outgoing& o);
    void logFailed(const Outgoing& o, int why, quint32 retryAfter);
    [[nodiscard]] bool filtered(const QString& text) const;
    void loadNames();
    void saveNames() const;
    [[nodiscard]] QString namesPath() const;
    /// Hands m_slot to the engine; a friend gone since drops it.
    void applySlot();
    void loadSlot();
    void saveSlot() const;

    Ed3kSession& m_session;
    ChatOptions m_options;
    bool m_attached = false;
    std::map<::ed3k::Key32, QString> m_names;
    std::optional<::ed3k::Key32> m_slot;
    std::map<::ed3k::Key32, Request> m_requests;
    std::map<::ed3k::NodeId, ::ed3k::Address> m_addr;
    std::map<::ed3k::NodeId, qint64> m_seen;
    std::map<std::uint64_t, Outgoing> m_out;               ///< by message id
    std::map<std::uint64_t, std::uint64_t> m_resentAs;     ///< id -> its id after a retry (a change names that one)
    std::map<::ed3k::NodeId, std::deque<Taken>> m_taken;
    std::map<::ed3k::NodeId, std::deque<ChatEntry>> m_log;
    qint64 m_lastAt = 0;
    std::set<std::uint64_t> m_suppressed;                  ///< ids whose failure is not shown (retried)
    std::map<::ed3k::NodeId, std::vector<Outgoing>> m_waiting;   ///< sends waiting for a look
};

} // namespace eMule::ed3k
