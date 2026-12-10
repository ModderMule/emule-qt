#pragma once

/// @file Ed3kCandidateFeeds.h
/// @brief Ed3kCandidates' hidden downloads of other networks: each fetches into its own folder,
/// only where allow() lets it, and says which bytes are on disk and passed its network's own
/// hash. The reader checks them again under the download's own hash.

#include "Ed3kResolver.h"
#include "prefs/NewsServer.h"
#include "utils/Types.h"

#include <QByteArray>
#include <QObject>
#include <QPointer>
#include <QNetworkProxy>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace eMule {
class DownloadQueue;
class PartFile;
namespace bt {
class BtSession;
}
} // namespace eMule

namespace eMule::ed3k {

/// [from, to) of the file
using CandidateRange = std::pair<std::uint64_t, std::uint64_t>;

class Ed3kCandidateFeed : public QObject {
    Q_OBJECT

public:
    /// Discards the hidden download and its files.
    ~Ed3kCandidateFeed() override = default;

    /// Bytes its network hashes at once: the step of the waste cap.
    [[nodiscard]] virtual std::uint64_t unit() const = 0;
    /// The only ranges fetched from now on, the first one first where that can be had.
    virtual void allow(const std::vector<CandidateRange>& ranges) = 0;
    /// On disk and checked by its network, sorted, not touching.
    [[nodiscard]] virtual std::vector<CandidateRange> ready() = 0;
    /// Being fetched now (left to it by the download where it can).
    [[nodiscard]] virtual std::vector<CandidateRange> busy() const { return {}; }
    /// The file, offset 0 its first byte; empty: not known yet.
    [[nodiscard]] virtual QString path() const = 0;
    /// Bytes fetched.
    [[nodiscard]] virtual std::uint64_t received() const = 0;
    /// Its own network's sources, for the GUI (#320); -1: not known.
    [[nodiscard]] virtual int sources() const { return -1; }
    /// false: gone, refused, or not the file it claimed to be.
    [[nodiscard]] virtual bool alive() const = 0;
};

/// A hidden eD2K download (DownloadQueue::addCandidate) of @p md4.
class Ed2kCandidateFeed : public Ed3kCandidateFeed {
    Q_OBJECT

public:
    Ed2kCandidateFeed(DownloadQueue& queue, const QByteArray& md4, std::uint64_t size, const QString& name, const QString& dir);
    ~Ed2kCandidateFeed() override;

    [[nodiscard]] std::uint64_t unit() const override;
    void allow(const std::vector<CandidateRange>& ranges) override;
    [[nodiscard]] std::vector<CandidateRange> ready() override;
    [[nodiscard]] std::vector<CandidateRange> busy() const override;
    [[nodiscard]] QString path() const override;
    [[nodiscard]] std::uint64_t received() const override;
    [[nodiscard]] int sources() const override;
    [[nodiscard]] bool alive() const override;

private:
    [[nodiscard]] PartFile* file() const;

    DownloadQueue& m_queue;
    QByteArray m_md4;
    bool m_added = false;
};

#ifdef EMULE_HAVE_BITTORRENT
/// A hidden torrent (BtSession::addCandidate) with a file of @p size named like @p name.
/// @p fetch: hands a .torrent or magnet link to its callback (empty: none), maybe later.
class BtCandidateFeed : public Ed3kCandidateFeed {
    Q_OBJECT

public:
    using Fetch = std::function<void(std::function<void(QByteArray)>)>;

    /// @p member >= 0: the file is the torrent's member-th file without padding (a set's
    /// member, torrent.md §2), its size checked; else found by size and name. @p magnet: the
    /// row's trackers for a .torrent without them (BtSession::addCandidate).
    BtCandidateFeed(bt::BtSession& bt, const Fetch& fetch, std::uint64_t size, const QString& name, const QString& dir,
                    int member = -1, const QString& magnet = {});
    ~BtCandidateFeed() override;

    [[nodiscard]] std::uint64_t unit() const override;
    void allow(const std::vector<CandidateRange>& ranges) override;
    [[nodiscard]] std::vector<CandidateRange> ready() override;
    [[nodiscard]] QString path() const override;
    [[nodiscard]] std::uint64_t received() const override;
    [[nodiscard]] int sources() const override;
    [[nodiscard]] bool alive() const override;
    /// Peers by hand (tests).
    [[nodiscard]] const QString& torrentId() const { return m_id; }

private:
    void add(const QByteArray& torrent);
    /// Finds the file once the metadata is there; dead when there is none, or it is private.
    void findFile();
    void applyAllowed();

    QPointer<bt::BtSession> m_bt;
    QString m_id;
    QString m_name;
    QString m_dir;
    QString m_path;
    QString m_magnet;
    std::uint64_t m_size = 0;
    int m_member = -1;
    std::uint64_t m_offset = 0;       ///< of the file in the torrent
    std::uint64_t m_pieceLength = 0;
    int m_pieces = 0;
    bool m_dead = false;
    std::vector<CandidateRange> m_allowed;
    QList<int> m_asked;               ///< pieces set last
    QList<int> m_askedFirst;
    std::set<int> m_flushed;          ///< pieces on disk
    std::set<int> m_flushing;         ///< asked of libtorrent's cache
};
#endif

/// A file of a Usenet post fetched article by article outside the queue (an ed3k download's
/// helper, usenet.md §2): the articles of the allowed ranges, each at its decoded offset.
class UsenetHelperFeed : public Ed3kCandidateFeed {
    Q_OBJECT

public:
    /// @p ids: message IDs of parts 1 to n (no "<>"); @p size: the decoded file's.
    UsenetHelperFeed(QList<NewsServer> servers, const QNetworkProxy& proxy, const QString& name, std::uint64_t size,
                     const QStringList& ids, const QString& dir);
    ~UsenetHelperFeed() override;

    [[nodiscard]] std::uint64_t unit() const override;
    void allow(const std::vector<CandidateRange>& ranges) override;
    [[nodiscard]] std::vector<CandidateRange> ready() override;
    [[nodiscard]] QString path() const override;
    [[nodiscard]] std::uint64_t received() const override;
    [[nodiscard]] bool alive() const override;

signals:
    /// Raw bytes read from @p accountId's server (charged to its meter).
    void bytesUsed(const QString& accountId, qint64 bytes);

private:
    class Grab;
    std::unique_ptr<Grab> m_grab;
    std::uint64_t m_size = 0;
    std::uint64_t m_part = 0;       ///< decoded bytes per article, as the first part's (§2)
    int m_parts = 0;
    QString m_note;                 ///< why it cannot run
};

/// A hoster link opened through the resolver into its own folder (an ed3k download's helper,
/// hoster.md §5): the file grows from its front; the next link when one fails. Never asks the
/// user: a puzzle no solver took is skipped. Its tasks are foreign to Ed3kHosterJoin (ownsTask).
class HosterHelperFeed : public Ed3kCandidateFeed {
    Q_OBJECT

public:
    using Login = std::function<std::optional<ResolverAccount>(const QString& host)>;

    HosterHelperFeed(Ed3kResolver& resolver, const QStringList& links, Login login, std::uint64_t size, const QString& dir);
    ~HosterHelperFeed() override;

    [[nodiscard]] std::uint64_t unit() const override;
    void allow(const std::vector<CandidateRange>& ranges) override;
    [[nodiscard]] std::vector<CandidateRange> ready() override;
    [[nodiscard]] QString path() const override;
    [[nodiscard]] std::uint64_t received() const override;
    [[nodiscard]] bool alive() const override;
    /// The link being fetched (tests).
    [[nodiscard]] QString link() const { return m_index < m_links.size() ? m_links.at(m_index) : QString(); }

    /// A task of a helper (Ed3kHosterJoin::setForeignTasksOf).
    [[nodiscard]] static bool ownsTask(Ed3kResolver::TaskId task);
    /// Opens of helpers at the hosts @p match takes.
    [[nodiscard]] static int opens(const std::function<bool(const QString& host)>& match);

private:
    void openNext();
    void onEvent(Ed3kResolver::TaskId task, const ResolverEvent& ev);

    QPointer<Ed3kResolver> m_resolver;
    QStringList m_links;
    Login m_login;
    std::uint64_t m_size = 0;
    QString m_dir;
    qsizetype m_index = -1;
    Ed3kResolver::TaskId m_task = 0;
    QString m_path;
    std::uint64_t m_bytes = 0;      ///< on disk from the front
    bool m_muxed = false;           ///< bytes only with the done
    bool m_done = false;
    bool m_dead = false;
};

/// The volumes of an archive that holds the file (a PACKED record, hoster.md §6), fetched from
/// their hoster links one after another, then the file unpacked from them: ready only as a
/// whole, judged under the root by the reader. Each volume through a HosterHelperFeed.
class PackedHosterFeed : public Ed3kCandidateFeed {
    Q_OBJECT

public:
    struct Volume {
        QString name;
        std::uint64_t size = 0;
        QStringList links;   ///< those the gate let through
    };

    /// @p entry: the archive's member to take; empty: the only file, else one of @p size.
    PackedHosterFeed(Ed3kResolver& resolver, std::vector<Volume> volumes, HosterHelperFeed::Login login, std::uint64_t size,
                     const QString& entry, const QString& password, const QString& dir);
    ~PackedHosterFeed() override;

    [[nodiscard]] std::uint64_t unit() const override;
    void allow(const std::vector<CandidateRange>& ranges) override;
    [[nodiscard]] std::vector<CandidateRange> ready() override;
    [[nodiscard]] QString path() const override;
    [[nodiscard]] std::uint64_t received() const override;
    [[nodiscard]] bool alive() const override;
    /// Volumes complete (tests).
    [[nodiscard]] int volumesDone() const { return int(m_paths.size()); }

    /// Unpacks @p entry (see the constructor) of @p volumes into @p out; empty: done, else why not.
    [[nodiscard]] static QString unpack(const QStringList& volumes, const QString& entry, const QString& password,
                                        std::uint64_t size, const QString& out);

private:
    void next();
    void onTick();
    void startUnpack();

    QPointer<Ed3kResolver> m_resolver;
    std::vector<Volume> m_volumes;
    HosterHelperFeed::Login m_login;
    std::uint64_t m_size = 0;
    QString m_entry;
    QString m_password;
    QString m_dir;
    std::unique_ptr<HosterHelperFeed> m_volume;   ///< the volume being fetched
    QStringList m_paths;                          ///< the complete ones, in order
    std::uint64_t m_doneBytes = 0;
    QString m_out;
    QTimer* m_timer = nullptr;
    bool m_unpacking = false;
    bool m_ready = false;
    bool m_dead = false;
};

} // namespace eMule::ed3k
