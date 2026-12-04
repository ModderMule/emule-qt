#pragma once

/// @file Ed3kSiteServer.h
/// @brief The local website server of name.md §6.2: its own QHttpServer on 127.0.0.1 and
/// ::1 (never the web interface's), one origin per set (`<id>.<key>.localhost:<port>`).
///
/// Per request: siteHost → siteGate (421, 405, 403) → a readable host is resolved and
/// answered with a 302 only; a set's origin is looked up with sitePage over the newest
/// manifest held and its member sent with sitePage's headers. A held site not followed is
/// followed on any request and the request waits for its head check (name.md §6.1, batch 15
/// #16; Ed3kNames::siteHeadPending): the held manifest after `SetHeadChecked`, a newer one when
/// it comes, 504 after 60 s. (was: served at once, followed for the user only)
/// Only verified bytes go out: members not held are fetched first (Ed3kNames, whole, at most
/// kSiteMemberMax) and answered 504 after 60 s (§6.3). Listens only while the node runs.
/// Range (RFC 9110): one range of a GET → 206 from the blocks verified so far (it waits for
/// them within the same 60 s), 416 beyond the end; several ranges → the whole member (200).
/// A GET without Range of a member not held is streamed (batch 13 #12): chunked, its verified
/// blocks in file order as they come; 504 when no first byte within 60 s, cut (no last chunk,
/// connection closed) on a bad block of it or 60 s without the next one. HEAD waits for all.
/// A set not held: siteSetStatus (§6.3, batch 12) says wait for its manifest, 504 or 503.
/// A set that is no website is offered for download (setOffered, §6.1). Other hosts of the
/// port (live streams, Ed3kLive) go to a host handler first.
///
/// Visitor parts (§6.5, §6.6; multi-author-set.md §3):
/// - Below `Open.dir` (sitePartPath): `parts.json` (siteListing of Ed3kNames::siteParts, authors
///   the hook hides left out), `<node ID>/<path>` a file of that author's part with the
///   sandboxed headers (sitePartPage); a file not held is fetched like a member up to
///   ED3K_SITE_PART_FETCH_MAX (1 MiB), a larger one is 403 (the user downloads parts in
///   eMuleQt, Ed3kSets). Every other path there: its status.
/// - `POST <Open.dir>/` (the gate: same-origin only, 403): another path, a name's host or a set
///   without open parts 405; the body read by sitePostRead (400/413); the poster (hook, the
///   part held here: Ed3kOwnSets::postAuthor) with the posted files over its last version
///   inside sitePartLimits, else 413 (403 when not shown at all: banned, no certificate of a
///   rule issuer). Then at once 303 to `_next` (a path of this site) or 202, the post kept
///   (one per set, another 429; 1 h) and postWaiting() for the user's yes (takePost).
/// - A member (an owner's or a part's) with a whole copy here (Ed3kJoinBase::localCopyPath:
///   shared, so verified when hashed; the user downloaded that part, it is the user's own) is
///   read from disk, never fetched: so a part file above 1 MiB after the user's download.
/// was: ToDo: a part file above 1 MiB the user downloaded (Ed3kSets downloadParts) is served from
/// the site cache only, not from the download on disk: still 403. (done: serveFromDisk)
/// ToDo: turning visitor content off per site (§6.5 MAY).

#include "Ed3kNames.h"
#include "Ed3kOwnSets.h"

#include <QHttpHeaders>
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
#include <vector>

class QHttpServer;
class QHttpServerRequest;

namespace eMule::ed3k {

class Ed3kSession;

class Ed3kSiteServer : public QObject {
    Q_OBJECT

public:
    /// §6.3: a member not there within this long is answered 504.
    static constexpr int kMemberWaitMs = 60'000;

    Ed3kSiteServer(Ed3kSession& session, Ed3kNames& names, QObject* parent = nullptr);
    ~Ed3kSiteServer() override;

    /// The port (pref ed3k.sitePort, picked once and kept: it is part of every origin);
    /// 0 = any free one (tests). A change while listening rebinds.
    void setPort(std::uint16_t port);
    /// The port listened on; 0 while not listening.
    [[nodiscard]] std::uint16_t port() const;
    [[nodiscard]] bool isListening() const { return port() != 0; }
    /// http://<id>.<key>.localhost:<port>/<path> of a set; empty while not listening.
    [[nodiscard]] QString originUrl(const ::ed3k::Key32& key, const QByteArray& id, const QString& path = {}) const;
    /// How long a request waits for a manifest, a member or a name (tests shorten it).
    void setWaitMs(int ms) { m_waitMs = ms; }
    /// Takes requests of hosts it knows before the sites do (true: taken, @p responder moved
    /// or answered). Live streams (Ed3kLive): `live-<stream hex>.localhost:<port>`.
    using HostHandler = std::function<bool(const QHttpServerRequest& request, QHttpServerResponder& responder)>;
    void setHostHandler(HostHandler handler) { m_hostHandler = std::move(handler); }
    /// When the user's fetch of a set began (Unix seconds); tests set an old one (§6.3: 504).
    void setFetchingSince(const ::ed3k::Key32& key, const QByteArray& id, qint64 secs);

    /// §6.5: authors left out of a site's parts (a followed filter list marks them, the user hid them).
    using AuthorHidden = std::function<bool(const ::ed3k::Key32& author)>;
    void setAuthorHidden(AuthorHidden f) { m_authorHidden = std::move(f); }
    /// §6.6: what a post to the set (owner, id) would be published as (Ed3kOwnSets::postAuthor).
    using PostAuthorOf = std::function<Ed3kOwnSets::PostAuthor(const ::ed3k::Key32& owner, const QByteArray& id)>;
    void setPostAuthor(PostAuthorOf f) { m_postAuthor = std::move(f); }

    /// A post waiting for the user's yes (§6.6).
    struct Post {
        quint64 id = 0;
        ::ed3k::Key32 key{};      ///< owner key of the set
        QByteArray setId;
        QString title;            ///< of the set's manifest
        std::vector<std::pair<QString, QByteArray>> files;
        QString authorKey;        ///< base32; empty: a new key, made at the yes
        QString certName;
        qint64 at = 0;            ///< ms since the epoch
    };
    /// A post kept this long for the user's answer.
    static constexpr qint64 kPostKeepMs = 60LL * 60 * 1000;
    [[nodiscard]] std::vector<Post> posts() const;
    /// The post @p id, no longer waiting (the user answered); nullopt: none (gone, answered).
    std::optional<Post> takePost(quint64 id);

signals:
    /// §6.6: a page posted to a site: ask the user (takePost, then Ed3kOwnSets::post on yes).
    void postWaiting(quint64 id);
    /// A readable host the user typed resolved to a name that needs the user's yes first
    /// (§4.4 confirm, §5.3 DNS unverified): the GUI asks, then opens it.
    void confirmNeeded(const eMule::ed3k::Ed3kNames::Resolved& r);
    /// The user opened a set that is no website (§6.1): offer it for download (Ed3kSets).
    void setOffered(const QString& link);

private:
    struct Pending;

    void onSessionStatus();
    void listen();
    void close();
    void onRequest(const QHttpServerRequest& request, QHttpServerResponder& responder);
    /// A set's request with its manifest: the page, or a member fetch to wait for.
    void servePage(std::unique_ptr<Pending> p, const QByteArray& manifest);
    /// A member of @p page (an owner's or a part's): from memory, or fetched when at most
    /// @p fetchMax (else 403), ranges and streams as §6.3.
    void serveMember(std::unique_ptr<Pending> p, const QByteArray& manifest, const ::ed3k::SitePage& page, std::uint64_t fetchMax);
    /// §6.5: a path below Open.dir.
    void servePart(std::unique_ptr<Pending> p, const QByteArray& manifest, const ::ed3k::SitePartPath& where);
    /// §6.6: a visitor's POST to a set's origin.
    void servePost(const QHttpServerRequest& req, QHttpServerResponder& resp, const ::ed3k::Key32& key, const QByteArray& id);
    void onSiteChanged(const QByteArray& key, const QByteArray& id);
    /// §6.1: the requests parked for a held site's head check are served (the held manifest)
    void onHeadChecked(const QByteArray& key, const QByteArray& id, bool newer);
    void onMemberReady(const QByteArray& root);
    void onMemberBlock(const QByteArray& root);
    void onMemberBad(const QByteArray& root);
    void onResolved(const Ed3kNames::Resolved& r);
    void onFailed(quint64 id, const QString& name, int why, const QList<QByteArray>& ties);
    void onTick();
    /// A set not held (§6.3): wait for its manifest, or answer siteSetStatus's 504 / 503.
    void waitForSet(std::unique_ptr<Pending> p);
    /// Sends what verified blocks follow; true: the stream is done (the last chunk out).
    bool pumpStream(Pending& p);
    void pumpStreams(const QByteArray& root);
    /// Ends a stream under way without its last chunk: the client sees a cut body.
    void cut(std::unique_ptr<Pending> p);
    void park(std::unique_ptr<Pending> p);
    /// Takes every parked request @p match accepts.
    std::vector<std::unique_ptr<Pending>> take(const std::function<bool(const Pending&)>& match);
    static void answer(QHttpServerResponder& r, int status, const QByteArray& body = {}, const QByteArray& headerLines = {},
                       bool head = false);
    [[nodiscard]] static QHttpHeaders headersOf(const QByteArray& headerLines);
    /// A whole copy of @p page's member on disk (localCopyPath): answered from it, the whole
    /// or the inclusive @p range (206); false: none here (or changed since hashed).
    bool serveFromDisk(Pending& p, const ::ed3k::SitePage& page, const QByteArray& headerLines,
                       const std::optional<std::pair<std::uint64_t, std::uint64_t>>& range);

    Ed3kSession& m_session;
    Ed3kNames& m_names;
    std::unique_ptr<QHttpServer> m_server;
    std::uint16_t m_wantPort = 0;
    std::uint16_t m_port = 0;
    int m_waitMs = kMemberWaitMs;
    bool m_toldFetchSite = false;
    HostHandler m_hostHandler;
    AuthorHidden m_authorHidden;
    PostAuthorOf m_postAuthor;
    std::vector<Post> m_posts;
    quint64 m_nextPost = 1;
    /// sets fetched for the user (§6.2) → when the fetch began (Unix seconds)
    std::map<QString, qint64> m_fetching;
    std::list<std::unique_ptr<Pending>> m_pending;
    QTimer m_tick;
};

} // namespace eMule::ed3k
