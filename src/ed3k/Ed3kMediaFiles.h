#pragma once

/// @file Ed3kMediaFiles.h
/// @brief Large members fetched for the media server (Ed3kMediaServer, chaintube.md §5.6) onto
/// disk instead of into memory: those above ed3k.media.fetchMaxMB (a whole single-file video, a
/// long rendition), and every member of a seeded set (Ed3kMediaSeeds). A request starts the
/// fetch and gets 403 "preparing" until it is complete; then the file is served from disk
/// (Ed3kJoinBase::localCopyPath finds it) and shared.
///
/// - Files under Config/ed3k/names/media-files/: `<root>.part` while fetching (blocks verified by
///   the core before they are written), `<root>.got` which blocks of it are written (saved every
///   few seconds and at a stop), `<root>` once complete, `<root>.hashes` its block values (hash
///   blob: hash bodies without hashing, sharing again after a restart).
/// - At most kMaxFetches at once (seeds not counted: Ed3kMediaSeeds fetches one at a time);
///   the complete files LRU-bounded (setMax, ed3k.media.cacheMB), the oldest used first; a fetch
///   under way and a pinned (seeded) file are never evicted. Seeds are not bound by cacheMB at
///   all: not counted, never TooLarge.
/// - A restart keeps the part files: the fetch goes on with the blocks not written yet. Such a
///   file is hashed whole once complete (blocks of an earlier run), and fetched anew when its
///   root differs.
/// - A fetch with no block for stallMs is retried (download opened anew: sources searched
///   again) ed3k.media.fetchRetries times, then given up: its part file stays, fetch() says
///   GaveUp for restMs, after that a request starts it again.
/// - With an HTTP URL (a seed: the site daemon's copy) the file is read from it first, written
///   as it comes and hashed whole; a wrong root, a short body or an error: fetched over ed3k.
///   A restart goes on where it was (Range; a server without ranges: from 0).
///   Such a URL is handed out as HTTP source of the file once held (http-source.md §2.1), in
///   FileStatus only: a site daemon's URL is never published in Kad.
///
/// was: ToDo: keep part files across restarts (the blocks written + their hash blob). (done: `.got`)
/// was: ToDo: give up a fetch that got no block for a long time (no source has the file).
/// (done: kStallMs, fetchRetries, GaveUp)
/// was: ToDo: an HTTP read cut by a restart starts from 0 again (no `.got` for unverified bytes).
/// (done: `.got` of an HTTP read names how far it got and the URL; it goes on with a Range
/// request, the file hashed whole at the end; a wrong root reads it once more from 0)

#include "Ed3kJoinBase.h"

#include "utils/BlockFileWriter.h"

#include <QPointer>
#include <QString>
#include <QTimer>
#include <QUrl>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

class QNetworkReply;

namespace eMule {
class GuardedNetworkAccessManager;
}

namespace eMule::ed3k {

class Ed3kMediaFiles : public Ed3kJoinBase {
    Q_OBJECT

public:
    /// Fetches at once at most (each a whole large file).
    static constexpr int kMaxFetches = 4;
    /// A fetch with no block this long is retried.
    static constexpr qint64 kStallMs = 10 * 60 * 1000;
    /// A fetch given up is not started again for this long.
    static constexpr qint64 kRestMs = 60 * 60 * 1000;
    /// Progress (`.got`) saved at most this often, stalls checked as often.
    static constexpr int kTickMs = 5000;

    Ed3kMediaFiles(Ed3kSession& session, const QString& configDir, QObject* parent = nullptr);
    ~Ed3kMediaFiles() override;

    void start() override;
    void stop() override;

    /// Bytes on disk at most (complete files and those under way); seeds not counted.
    void setMax(std::uint64_t bytes);
    [[nodiscard]] std::uint64_t max() const { return m_max; }
    /// Retries of a stalled fetch before it is given up (ed3k.media.fetchRetries).
    void setRetries(int retries) { m_retries = std::max(retries, 0); }
    /// Stall and rest times (tests shorten them); the tick follows.
    void setTimes(qint64 stallMs, qint64 restMs);

    enum class Fetch { Started, Fetching, Held, Busy, TooLarge, Failed, GaveUp };
    /// Starts fetching @p root (@p size bytes) to disk; with @p http read from there first; a
    /// @p seed is not counted in kMaxFetches. Fetching: under way already; Held: complete here;
    /// Busy: kMaxFetches under way; TooLarge: above setMax() (never for a seed); Failed: not running; GaveUp: no
    /// source for a while (restMs).
    Fetch fetch(const ::ed3k::Root& root, std::uint64_t size, const QUrl& http = {}, bool seed = false);
    /// Percent of @p root's blocks written (0-100); nullopt: not fetching.
    [[nodiscard]] std::optional<int> progress(const ::ed3k::Root& root) const;
    [[nodiscard]] bool isFetching(const ::ed3k::Root& root) const { return m_fetching.contains(root); }
    /// Started with an engine: a Failed fetch is then the file's own (size, refused download).
    [[nodiscard]] bool canFetch() const;
    /// The complete file of @p root here; empty: none.
    [[nodiscard]] QString held(const ::ed3k::Root& root, std::uint64_t size) const;
    /// @p root was served now (LRU).
    void touch(const ::ed3k::Root& root);
    /// Pinned files are never evicted (seeds).
    void setPinned(std::set<::ed3k::Root> roots);
    /// HTTP source handed out with @p root once shared (http-source.md §2.1); empty url: none.
    void setOffer(const ::ed3k::Root& root, const QString& url, const QString& hashesUrl);
    /// A source of a file being fetched (tests: no Kad search).
    void addFileSource(const ::ed3k::Root& root, const ::ed3k::Source& source) { addSource(root, source); }
    /// The folder of the files (tests).
    [[nodiscard]] QString dir() const { return m_dir; }
    /// Fetches with their download open (tests).
    [[nodiscard]] int openFetches() const;

signals:
    /// @p root is complete on disk (raw 32 bytes).
    void fileReady(const QByteArray& root);
    /// The fetch of @p root was given up (no block after every retry) or failed.
    void fileFailed(const QByteArray& root);

protected:
    [[nodiscard]] std::vector<std::uint64_t> wantedBlocks(const Download& d) const override;
    [[nodiscard]] bool writesBehind(const Download& d) const override;
    void onFileBlock(const Download& d, const ::ed3k::event::Block& b) override;
    void onBlobFetched(const QString& owner, int member, const ::ed3k::Root& root, const QByteArray& data) override;
    void onDownloadHashes(const Download& d, const ::ed3k::Bytes& blob) override;
    [[nodiscard]] std::optional<FileRead> sharedRead(const Shared& s, std::uint64_t offset, std::uint32_t len) const override;
    bool readHashes(const ::ed3k::Root& root, const HashesDone& done) override;
    [[nodiscard]] bool hasOwner(const QString& owner) const override;
    void saveOwner(const QString& owner) override;

private:
    struct Fetching {
        std::uint64_t size = 0;
        int member = 0;
        std::vector<bool> got;    ///< per block: arrived (written or queued)
        std::vector<bool> done;   ///< per block: written (what `.got` says)
        std::uint64_t written = 0;
        ::ed3k::Bytes hashes;
        bool failed = false;
        bool open = false;        ///< its download is open on the engine
        bool resumed = false;     ///< blocks of an earlier run: hashed whole once complete
        bool dirty = false;       ///< `.got` behind
        bool verifying = false;   ///< hashed whole on a worker
        bool seed = false;
        qint64 blockMs = 0;       ///< last block, open or retry
        int retries = 0;
        qint64 gaveUpMs = 0;      ///< given up then (no download); 0: not
        QUrl http;                ///< read from there first
        QPointer<QNetworkReply> reply;
        std::uint64_t httpAt = 0; ///< bytes of the HTTP body queued
        bool httpRange = false;   ///< asked from httpAt on (Range): the answer not seen yet
        bool httpResumed = false; ///< bytes of an earlier run's HTTP read: a wrong root reads it again from 0
    };
    struct File {
        std::uint64_t size = 0;
        qint64 usedMs = 0;
        int member = 0;
        ::ed3k::Bytes hashes;
    };
    struct Offer {
        QString url;
        QString hashes;
    };

    [[nodiscard]] QString pathOf(const ::ed3k::Root& root, const QString& suffix = {}) const;
    [[nodiscard]] const Fetching* fetchingOf(int member, ::ed3k::Root* root = nullptr) const;
    /// Opens the ed3k download of a fetch (again); false: refused.
    bool openFetch(const ::ed3k::Root& root, Fetching& f);
    /// Every block written: hashed whole first when needed, then it lands.
    void complete(const ::ed3k::Root& root);
    /// The part file becomes the file with its hash blob @p hashes.
    void land(const ::ed3k::Root& root, ::ed3k::Bytes hashes);
    /// A write failed: the fetch ends, its files go.
    void abandon(const ::ed3k::Root& root, const QString& why);
    /// The blocks written are dropped, the fetch starts from 0 over ed3k.
    void restart(const ::ed3k::Root& root, const QString& why);
    /// No block after every retry: the download stops, the part file stays.
    void giveUp(const ::ed3k::Root& root);
    /// Opens a complete file on the engine (served to peers too) and hands out its offer.
    void shareFile(const ::ed3k::Root& root, const File& f);
    void offer(const ::ed3k::Root& root);
    /// The complete files and part files read from the folder; strays removed.
    void loadFolder();
    /// `.got` of a fetch queued (after the block writes it lists).
    void saveProgress(const ::ed3k::Root& root, Fetching& f);
    void onTick();
    /// The HTTP read of a fetch.
    void startHttp(const ::ed3k::Root& root, Fetching& f);
    void onHttpData(const ::ed3k::Root& root);
    void onHttpDone(const ::ed3k::Root& root);
    /// The HTTP read failed: over ed3k instead.
    void httpFailed(const ::ed3k::Root& root, const QString& why);
    /// Hashes the part file on a worker once written: @p then with its blob when the root is
    /// @p root, nullopt else.
    void verifyWhole(const ::ed3k::Root& root, std::function<void(std::optional<::ed3k::Bytes>)> then);
    /// The oldest used complete files (and given-up part files) go until @p room more bytes fit.
    void evict(std::uint64_t room);
    [[nodiscard]] std::uint64_t bytesHeld() const;
    [[nodiscard]] int activeFetches() const;

    QString m_dir;
    std::uint64_t m_max = 20ULL << 30;
    int m_retries = 3;
    qint64 m_stallMs = kStallMs;
    qint64 m_restMs = kRestMs;
    std::map<::ed3k::Root, Fetching> m_fetching;
    std::map<::ed3k::Root, File> m_files;
    std::set<::ed3k::Root> m_pinned;
    std::map<::ed3k::Root, Offer> m_offers;
    int m_nextMember = 0;
    bool m_loaded = false;
    QTimer m_tick;
    GuardedNetworkAccessManager* m_nam = nullptr;
    std::shared_ptr<std::atomic<bool>> m_cancel = std::make_shared<std::atomic<bool>>(false);
    BlockFileWriter m_writer{this};
};

} // namespace eMule::ed3k
