#pragma once

/// @file Ed3kBrowse.h
/// @brief Browsing shared files over ed3k (browse.md), both ways: what this node shows and to
/// whom, and the file list of another node as a Search tab.
///
/// - Shown: the files Ed3kShared serves and publishes, in eD2K's virtual folder names (never
///   local paths). Files of the anonymous key only when Options::anonFiles is set: a list is
///   tied to this node's ID (browse.md §3).
/// - Whom: nobody, friends (Ed3kFriends) or everybody. Nobody (or friends only without a
///   friend): the engine holds no list at all.
/// - The engine takes the list ahead of any request: pushed kPushDelayMs after a change, only
///   the folders that changed.
/// - browse(): folder by folder, one at a time (§2: 1 request a second after 10; the engine
///   waits out BUSY). The first answer opens the tab; a closed tab ends it. A friend not
///   reached is looked up once (friendFind), as for a chat.

#include "Ed3kFfi.h"

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QString>
#include <QTimer>

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <vector>

#include "utils/Types.h"

namespace eMule {
class SearchFile;
}

namespace eMule::ed3k {

class Ed3kFriends;
class Ed3kSession;

class Ed3kBrowse : public QObject {
    Q_OBJECT

public:
    /// Values of the pref ed3kBrowseAccess.
    enum class Access : int { Nobody = 0, Friends = 1, Everybody = 2 };
    struct Options {
        Access access = Access::Friends;
        bool anonFiles = false;

        friend bool operator==(const Options&, const Options&) = default;
    };
    /// One file to show; @p path is local and only picks its folder's shown name.
    struct Item {
        QString path;
        ::ed3k::FileInfo info;
    };
    using Files = std::function<std::vector<Item>(bool anonFiles)>;
    /// SharedFileList::pathKey of a shared folder -> the name others see ("music/live").
    using FolderNames = std::function<QHash<QString, QString>()>;
    /// Filter lists on a row found (Ed3kSearch::judge).
    using Judge = std::function<void(SearchFile& file, const ::ed3k::FoundFile& found)>;

    /// Why browse() did not start.
    enum class Refusal : int { NotRunning = 1, Running, Hiding, Failed };

    static constexpr int kPushDelayMs = 2000;
    static constexpr std::size_t kMaxFolders = 10'000;   ///< of one browse (local)
    /// Folder of files whose own folder is not shared (single files).
    static inline const QString kOtherFolder = QStringLiteral("!Other");

    /// All must outlive this.
    Ed3kBrowse(Ed3kSession& session, Ed3kFriends& friends, QObject* parent = nullptr);
    ~Ed3kBrowse() override;

    void setSources(Files files, FolderNames names);
    void setJudge(Judge judge) { m_judge = std::move(judge); }
    /// The prefs; at once while the node runs.
    void setOptions(const Options& options);
    [[nodiscard]] const Options& options() const { return m_options; }
    /// Tests: a change is pushed after @p ms.
    void setPushDelay(int ms) { m_minDelayMs = m_delayMs = ms; }
    /// Folders the engine shows now, the top level ("") included.
    [[nodiscard]] std::size_t shownFolders() const { return m_shown.size(); }

    /// Lists the files of @p node in the tab of @p title; @p addr as known to the caller.
    /// nullopt: started, the outcome comes as listed() or a status log line.
    std::optional<Refusal> browse(const ::ed3k::NodeId& node, const QString& title,
                                  const std::optional<::ed3k::Address>& addr = std::nullopt);

    /// A browse of @p node runs.
    [[nodiscard]] bool isBrowsing(const ::ed3k::NodeId& node) const { return m_runs.contains(node); }

    /// The folders to show, by name ("" = top level), each a serialised BrowseAnswer.
    [[nodiscard]] static std::map<QString, QByteArray> viewOf(const std::vector<Item>& items, const QHash<QString, QString>& names);
    /// @p name as browse.md §2 allows it: components without '\', control characters, "." or
    /// "..", 255 B each, at most 32. Empty: nothing left.
    [[nodiscard]] static QString cleanFolder(const QString& name);
    /// A BrowseAnswer read back.
    struct Listing {
        QStringList folders;   ///< one component each
        std::vector<::ed3k::FoundFile> files;
    };
    [[nodiscard]] static std::optional<Listing> parse(QByteArrayView answer);

public slots:
    /// The files or their folders changed. @p hide: one must not be seen any more, so a long wait
    /// for a big share is cut short.
    void scheduleRefresh(bool hide = false);

signals:
    /// Files of @p node (16 B) are in search @p searchID; @p first of this browse: bring it up.
    void listed(const QByteArray& node, const QString& title, uint32 searchID, bool first);

private:
    /// One browse of a node.
    struct Run {
        QString title;
        std::optional<::ed3k::Address> addr;
        std::deque<QString> folders;   ///< still to ask, the front one is asked
        std::size_t seen = 1;          ///< folders taken so far
        int files = 0;
        bool answered = false;
        bool lookedUp = false;         ///< friendFind was tried for the folder asked
        bool looking = false;          ///< waits for FriendFound / FriendNotFound
        bool partial = false;
    };

    void onEventPolled(const ::ed3k::Event& event, bool* handled);
    void onSessionStatus();
    void onFriendsChanged();
    void applyAccess();
    /// The whole list again; only folders that changed go to the engine.
    void refresh();
    void clearShown();
    /// Somebody may see a list now.
    [[nodiscard]] bool anyoneAllowed() const;

    /// Asks the front folder of @p node's run. false: not sent.
    bool askNext(const ::ed3k::NodeId& node, Run& run);
    void onListing(const ::ed3k::event::BrowseListing& l);
    void onFailed(const ::ed3k::event::BrowseFailed& f);
    /// Goes on with the next folder, or ends the run.
    void advance(const ::ed3k::NodeId& node);
    void endRun(const ::ed3k::NodeId& node, const QString& problem);
    [[nodiscard]] static QString whyText(const ::ed3k::AskFailed& f);

    Ed3kSession& m_session;
    Ed3kFriends& m_friends;
    Files m_files;
    FolderNames m_names;
    Judge m_judge;
    Options m_options;
    bool m_attached = false;
    QTimer m_pushTimer;
    int m_minDelayMs = kPushDelayMs;
    int m_delayMs = kPushDelayMs;   ///< longer after a refresh that took long
    std::set<::ed3k::NodeId> m_allowed;         ///< friends as the engine has them
    std::map<QString, QByteArray> m_shown;      ///< folder -> digest of what the engine shows
    std::map<::ed3k::NodeId, Run> m_runs;
    std::map<::ed3k::NodeId, uint32> m_tabs;    ///< the last Search tab of a node
};

} // namespace eMule::ed3k
