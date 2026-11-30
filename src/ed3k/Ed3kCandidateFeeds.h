#pragma once

/// @file Ed3kCandidateFeeds.h
/// @brief Ed3kCandidates' hidden downloads of other networks: each fetches into its own folder,
/// only where allow() lets it, and says which bytes are on disk and passed its network's own
/// hash. The reader checks them again under the download's own hash.

#include "utils/Types.h"

#include <QByteArray>
#include <QObject>
#include <QPointer>
#include <QString>

#include <cstdint>
#include <functional>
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

    BtCandidateFeed(bt::BtSession& bt, const Fetch& fetch, std::uint64_t size, const QString& name, const QString& dir);
    ~BtCandidateFeed() override;

    [[nodiscard]] std::uint64_t unit() const override;
    void allow(const std::vector<CandidateRange>& ranges) override;
    [[nodiscard]] std::vector<CandidateRange> ready() override;
    [[nodiscard]] QString path() const override;
    [[nodiscard]] std::uint64_t received() const override;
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
    std::uint64_t m_size = 0;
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

} // namespace eMule::ed3k
