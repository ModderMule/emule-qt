#pragma once

/// @file Ed3kHttpServe.h
/// @brief What the local HTTP servers of verified ed3k bytes share: Ed3kSiteServer (websites,
/// name.md §6.3) and Ed3kMediaServer (sets by path, chaintube.md §5.6).
///
/// - Free helpers (namespace http): Range parsing (RFC 9110, one range), the Host port, answers
///   from `Name: value` header lines.
/// - Ed3kHttpServe: a member served from memory (Ed3kNames), from a whole copy on disk
///   (Ed3kJoinBase::localCopyPath) or fetched first; one range → 206 from the blocks verified
///   so far, 416 beyond the end; a GET without Range of a member not held is streamed chunked,
///   its verified blocks in file order, cut on a bad block. Requests park up to kMemberWaitMs
///   (504 then). Only verified bytes go out.
///   A subclass routes requests and serves again what it parked (resume()).

#include "Ed3kFfi.h"

#include <QByteArray>
#include <QHttpHeaders>
#include <QHttpServerRequest>
#include <QHttpServerResponder>
#include <QObject>
#include <QString>
#include <QTimer>

#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

class QFile;

namespace eMule::ed3k {

class Ed3kNames;
class Ed3kSession;

namespace http {

[[nodiscard]] QByteArray methodName(QHttpServerRequest::Method m);
/// The port of a Host header; 0: none or not a number.
[[nodiscard]] std::uint16_t hostPort(const QByteArray& host);
/// The host of a Host header without port and brackets, lower case.
[[nodiscard]] QByteArray hostName(const QByteArray& host);
/// The ETag of `Name: value` lines; empty: none.
[[nodiscard]] QByteArray etagOf(const QByteArray& headerLines);
[[nodiscard]] QHttpHeaders headersOf(const QByteArray& headerLines);
[[nodiscard]] qint64 nowMs();
[[nodiscard]] inline std::string_view viewOf(const QByteArray& b) { return {b.constData(), std::size_t(b.size())}; }
/// An answer; HEAD, 304 or no body: the headers alone.
void answer(QHttpServerResponder& r, int status, const QByteArray& body = {}, const QByteArray& headerLines = {}, bool head = false);

/// text/plain, nosniff, no-store
extern const QByteArray kPlain;

/// What a Range header asks of a member of a size (RFC 9110 §14.1.2, §14.2).
struct RangeAsk {
    enum Kind { Whole, One, Unsatisfiable } kind = Whole;
    std::uint64_t first = 0;
    std::uint64_t last = 0;   ///< inclusive
};
/// One byte range only: several are answered with the whole member (a server MAY ignore Range,
/// §14.2; no multipart/byteranges). Not "bytes=" or not parsing: ignored too.
[[nodiscard]] RangeAsk parseRange(const QByteArray& header, std::uint64_t size);

} // namespace http

class Ed3kHttpServe : public QObject {
    Q_OBJECT

public:
    /// name.md §6.3: a member not there within this long is answered 504.
    static constexpr int kMemberWaitMs = 60'000;

    ~Ed3kHttpServe() override;

    /// How long a request waits for a manifest, a member or a name (tests shorten it).
    void setWaitMs(int ms) { m_waitMs = ms; }

protected:
    /// A request answered later: a manifest, a member or a name is coming.
    struct Pending {
        explicit Pending(QHttpServerResponder&& r) : responder(std::move(r)) {}

        QHttpServerResponder responder;
        qint64 deadline = 0;   ///< ms since the epoch
        bool head = false;
        bool user = false;
        QString path;          ///< percent-encoded, from "/"
        QByteArray query;      ///< percent-encoded, without "?"
        QByteArray ifNoneMatch;
        QByteArray range;      ///< Range of a GET (RFC 9110 §14.2), If-Range with it
        QByteArray ifRange;
        QByteArray extra;      ///< header lines added to every answer (CORS)
        // a set's origin (site server)
        ::ed3k::Key32 key{};
        QByteArray id;
        QByteArray manifest;   ///< once there: waiting for a member
        std::optional<::ed3k::Root> member;
        /// a range parked for its blocks: offset, length (0: the whole member)
        std::uint64_t rangeFirst = 0;
        std::uint64_t rangeLen = 0;
        // a readable host (site server)
        std::optional<std::uint64_t> resolve;
        // a set not held: waiting for its manifest since parkedAt (ms)
        bool setWait = false;
        qint64 parkedAt = 0;
        // a held site followed anew: waits for its head check (name.md §6.1)
        bool headWait = false;
        // a pinned set version not held (media server): waits for its manifest
        std::optional<::ed3k::Root> pinned;
        /// its copy on disk was unreadable: not looked at again
        bool noDisk = false;
        // the hash body of a member being made (media server)
        std::optional<::ed3k::Root> hashWait;
        // a GET without Range streamed as its blocks verify (§6.3): chunked
        bool stream = false;
        bool started = false;     ///< the status line and headers are out
        int status = 200;
        QByteArray headerLines;
        std::uint64_t size = 0;
        std::uint64_t sent = 0;   ///< bytes out, in file order
    };

    /// A member to serve: what sitePage says of it, or the media server's lookup.
    struct Member {
        ::ed3k::Root root;
        std::uint64_t size = 0;
        int status = 200;
        QByteArray headers;       ///< `Name: value` lines, ETag among them
    };

    Ed3kHttpServe(Ed3kSession& session, Ed3kNames& names, QObject* parent = nullptr);

    /// A member: from memory, from disk, or fetched when at most @p fetchMax (else
    /// tooLargeText(), 403); ranges and streams as name.md §6.3.
    void serveMember(std::unique_ptr<Pending> p, const Member& m, std::uint64_t fetchMax);
    /// The member or range @p p parked for is there now (p->member reset): serve it again.
    virtual void resume(std::unique_ptr<Pending> p) = 0;
    /// The wait of @p p (nothing sent yet) is over: 504.
    virtual void expired(std::unique_ptr<Pending> p);
    /// Starts the fetch of a member; false: not fetched (above the cap, not running).
    virtual bool fetchMember(const ::ed3k::Root& root, std::uint64_t size);
    /// The 403 text of a member above the fetch cap.
    [[nodiscard]] virtual QByteArray tooLargeText() const;
    /// A member above the fetch cap, no copy here: answered (403 tooLargeText() here).
    virtual void tooLarge(Pending& p, const ::ed3k::Root& root, std::uint64_t size);
    /// fetchMember() refused a member within the cap (RAM budget full, not running): 504 here.
    virtual void fetchRefused(Pending& p, const ::ed3k::Root& root, std::uint64_t size);
    /// A whole copy of @p root on disk (Ed3kJoinBase::localCopyPath here); empty: none.
    [[nodiscard]] virtual QString copyPath(const ::ed3k::Root& root, std::uint64_t size) const;

    /// A large member read back from the disk cache on a worker: @p p parked until then (true).
    bool waitForKept(std::unique_ptr<Pending>& p, const ::ed3k::Root& root);
    /// Its bytes [first, first + want) and the open file after them; null file: unreadable.
    using Opened = std::function<void(std::unique_ptr<Pending> p, std::shared_ptr<QFile> file, QByteArray data)>;
    /// Opens @p path (must be @p size B) on a worker of its drive, a sleeping disk stalls nobody.
    /// @p then on this thread, not at all once the server stopped (@p p answered 503 then).
    void openOnDisk(std::unique_ptr<Pending> p, const QString& path, std::uint64_t size, std::uint64_t first, std::uint64_t want, Opened then);

    /// @p body held whole in memory (immutable, an ETag in @p headerLines): 304, one range 206,
    /// 416 beyond the end, else 200.
    void serveBytes(Pending& p, const QByteArray& body, const QByteArray& headerLines);
    /// An answer to @p p with its extra header lines.
    void reply(Pending& p, int status, const QByteArray& body = {}, const QByteArray& headerLines = {});
    void park(std::unique_ptr<Pending> p);
    /// Takes every parked request @p match accepts.
    std::vector<std::unique_ptr<Pending>> take(const std::function<bool(const Pending&)>& match);
    /// Ends a stream under way without its last chunk: the client sees a cut body.
    void cut(std::unique_ptr<Pending> p);
    /// Every parked request not started: 503; streams cut. The tick stops.
    void dropAll(const QByteArray& why);
    void startTick() { m_tick.start(); }

    Ed3kSession& m_session;
    Ed3kNames& m_names;
    int m_waitMs = kMemberWaitMs;
    std::list<std::unique_ptr<Pending>> m_pending;

private:
    void onTick();
    void onMemberReady(const QByteArray& root);
    void onMemberBlock(const QByteArray& root);
    void onMemberBad(const QByteArray& root);
    /// Sends what verified blocks follow; true: the stream is done (the last chunk out).
    bool pumpStream(Pending& p);
    void pumpStreams(const QByteArray& root);
    /// A whole copy of the member on disk (localCopyPath): answered from it, the whole or the
    /// inclusive @p range (206), @p p taken then; false: none here. One changed since it was
    /// hashed: resume() with noDisk.
    bool serveFromDisk(std::unique_ptr<Pending>& p, const Member& m, const QByteArray& headerLines,
                       const std::optional<std::pair<std::uint64_t, std::uint64_t>>& range);

    /// openOnDisk() runs for these; kept here, a responder never goes on a worker
    struct Opening {
        std::unique_ptr<Pending> p;
        Opened then;
    };
    std::map<quint64, Opening> m_opening;
    quint64 m_openId = 0;
    QTimer m_tick;
};

} // namespace eMule::ed3k
