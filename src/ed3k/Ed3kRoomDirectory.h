#pragma once

/// @file Ed3kRoomDirectory.h
/// @brief Finding ed3k rooms (room.md §5.1, §5.2) in the daemon: the own listed rooms' files
/// published, public rooms searched by the words of their title, friends asked which rooms
/// they recommend, and the rooms found.
///
/// - Own: a room with Ed3kRooms::Room::listWanted has its `.ed3kroom` file shared, its
///   `listed` renewed before half of it passed; the rooms the user recommends go to the core.
/// - search(): the own listed rooms at once, then a keyword search with ext `ed3kroom`; each file found is fetched and read by
///   the core (signature of the room key, `listed`): what fails is not shown.
/// - askFriends(): every friend looked up in Kad (friendFind) and asked on the connection.
///   Not again while one runs, nor within kFriendsEveryS of the last (§5.2).
/// - Rooms found are kept until their `listed` passes, for this run.
/// - The official eMuleQt room (kOfficialKey) is always in found(), listed or not.

#include "Ed3kFfi.h"
#include "Ed3kRoomFiles.h"
#include "Ed3kSearch.h"

#include <QObject>
#include <QString>
#include <QTimer>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <vector>

namespace eMule::ed3k {

class Ed3kRooms;
class Ed3kSession;

class Ed3kRoomDirectory : public QObject {
    Q_OBJECT

public:
    /// friends asked again at the earliest (§5.2)
    static constexpr qint64 kFriendsEveryS = 5 * 60;
    static constexpr int kFriendsTimeoutMs = 90 * 1000;
    static constexpr int kSearchTimeoutMs = 90 * 1000;
    static constexpr int kFetchMs = 20 * 1000;
    /// files fetched per search, those with the most sources
    static constexpr int kFetchMax = 48;
    /// an own `listed` is renewed below this (§2.1: before half of it passed)
    static constexpr std::uint64_t kRenewBelowS = 20 * 24 * 3600;
    static constexpr std::size_t kFoundMax = 2000;
    /// the eMuleQt room, always in found() (`key=…&id=…` of its public link)
    static constexpr const char* kOfficialKey = "key=b62rvpi4oawzn7o54efqj34k5s5d66k2yalveabg6u653pgkc7jq&id=h2id42fprwhvs";

    /// One room found, signed by its room key.
    struct Found {
        QString link;             ///< public: no `s`
        QString title;
        QString about;
        bool moderated = false;
        bool media = false;       ///< images and videos allowed
        std::uint64_t seq = 0;
        std::uint64_t until = 0;  ///< listed until (Unix)
        bool kad = false;         ///< found by a search
        bool own = false;         ///< a listed room of the user, matched here
        bool marked = false;      ///< a filter list marks its publisher
        bool official = false;    ///< the built-in eMuleQt room: always shown
        std::set<::ed3k::NodeId> friends;   ///< friends that recommend it
        QString key;              ///< key and id of the link: the same room
    };

    Ed3kRoomDirectory(Ed3kSession& session, Ed3kRooms& rooms, const QString& configDir, QObject* parent = nullptr);
    ~Ed3kRoomDirectory() override;

    /// Stops the files before the session goes.
    void stop();

    [[nodiscard]] std::vector<Found> found() const;
    /// Searches the words of @p words; the one running is dropped. False: refused (no node,
    /// no word of 3 characters).
    bool search(const QString& words);
    [[nodiscard]] bool searching() const { return m_searching; }
    /// Ends the search and drops what searches found (Kad, own matches); friends' rooms stay.
    void clearSearch();
    /// Asks every friend but those setSkip() leaves out; State: no node, Busy: one runs or too
    /// soon, NotFound: no friend to ask.
    ::ed3k::Result<> askFriends();
    [[nodiscard]] bool askingFriends() const { return !m_asked.empty(); }
    /// Unix time from which askFriends() is taken again; 0: now.
    [[nodiscard]] qint64 friendsNext() const;
    /// Friends of the last round, and those of them that gave a list. 0: none this run.
    [[nodiscard]] int friendsAsked() const { return int(m_round.size()); }
    [[nodiscard]] int friendsAnswered() const { return int(m_answered.size()); }
    /// Friends not asked: the own paired phones, they recommend nothing.
    using Skip = std::function<bool(const ::ed3k::NodeId& node)>;
    void setSkip(Skip skip) { m_skip = std::move(skip); }

    using Judge = std::function<Ed3kSearch::Verdict(const ::ed3k::FoundFile& found)>;
    /// Filter lists: Hide leaves a found file out, Mark shows its rooms marked.
    void setJudge(Judge judge) { m_judge = std::move(judge); }

    /// The entries of a serialised RoomList the core checked (no checks here).
    [[nodiscard]] static std::vector<Found> readList(QByteArrayView list);

signals:
    /// found(), searching(), askingFriends() or friendsNext() changed.
    void changed();

private:
    void onEventPolled(const ::ed3k::Event& event, ::ed3k::KeyKind key, bool* handled);
    void onSessionStatus();
    void onKadFound(const ::ed3k::event::KadFound& found);
    /// A found file's bytes (empty: none).
    void onFile(int run, const QByteArray& file, bool marked);
    void merge(std::vector<Found> list, const std::optional<::ed3k::NodeId>& from, bool marked);
    void endSearch();
    /// The own listed rooms with every word of @p words in title or topic.
    void addOwn(const QString& words);
    /// Rooms neither found, recommended nor own go.
    void dropOrphans();
    void friendDone(const ::ed3k::NodeId& node);
    /// The own listed rooms' files and what the user recommends, as the rooms are now.
    void sync();

    Ed3kSession& m_session;
    Ed3kRooms& m_rooms;
    Ed3kRoomFiles m_files;
    Judge m_judge;
    Skip m_skip;
    std::map<QString, Found> m_found;   ///< by Found::key
    // own listings: room → the file published
    struct Own {
        QByteArray file;
        ::ed3k::Root root;
    };
    std::map<::ed3k::Room, Own> m_own;
    std::vector<::ed3k::Room> m_offered;
    QTimer m_syncTimer;
    QTimer m_renewTimer;
    // the search
    bool m_searching = false;   ///< from search() to endSearch()
    std::optional<std::uint64_t> m_lookup;
    ::ed3k::KeyKind m_lookupKey = ::ed3k::KeyKind::Node;
    int m_run = 0;        ///< a later search voids the fetches of the one before
    int m_fetching = 0;
    QTimer m_searchTimer;
    // friends
    std::set<::ed3k::NodeId> m_asked;   ///< friends whose answer is awaited
    std::set<::ed3k::NodeId> m_round;      ///< all asked in the last round
    std::set<::ed3k::NodeId> m_answered;   ///< those of m_round that gave a list
    qint64 m_friendsAt = 0;             ///< the last round began or ended (Unix)
    QTimer m_friendsTimer;
};

} // namespace eMule::ed3k
