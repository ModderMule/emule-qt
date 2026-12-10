/// @file tst_Ed3kMedia.cpp
/// @brief The media server (src/ed3k/Ed3kMediaServer, chaintube.md §5.6): node B serves a set
/// version by path over loopback HTTP, its member fetched from node A; CORS for the operator's
/// sites only (403 else, preflight with Private Network Access), 421 on a foreign Host, Range
/// 206/416, the manifest at ed3k/set, 404 for paths and versions not held, the fetch policy and
/// the follow limit (403, 429), off by default (not listening). Large members on disk: part
/// files kept across restarts (hashed whole, fetched anew when wrong), stalled fetches given up
/// (404), a set found by its root alone, seeds (PUT/DELETE, read over HTTP first, pinned).

#include "Ed3kJoinBase.h"
#include "Ed3kMediaFiles.h"
#include "Ed3kMediaSeeds.h"
#include "Ed3kMediaServer.h"
#include "Ed3kNames.h"
#include "Ed3kPlumbing.h"
#include "Ed3kSession.h"

#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QDir>
#include <QFileInfo>
#include <QHttpServer>
#include <QHttpServerResponder>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

using namespace eMule;
using namespace eMule::ed3k;

namespace {

Ed3kSettings loopback(const QString& dir)
{
    Ed3kSettings s;
    s.configDir = dir;
    s.udpPort = 0;
    s.bindAddress = QHostAddress::LocalHost;
    s.network = QStringLiteral("ed3k test");
    s.forceOpen = true;
    s.smallNetS = 1;
    return s;
}

::ed3k::Source sourceOf(const Ed3kSession& s)
{
    return ::ed3k::Source{*s.nodeId(), false, ::ed3k::Address::v4(127, 0, 0, 1, s.udpPort()), std::nullopt, {}};
}

::ed3k::Root rootOf(const QByteArray& data)
{
    ::ed3k::Hasher h;
    (void)h.update({reinterpret_cast<const std::byte*>(data.constData()), std::size_t(data.size())});
    auto done = h.finish();
    return done ? done->root : ::ed3k::Root{};
}

QByteArray b32(const ::ed3k::Root& r)
{
    return base32(r.bytes).toLatin1();
}

void varint(QByteArray& out, std::uint64_t v)
{
    while (v >= 0x80) {
        out.append(char((v & 0x7F) | 0x80));
        v >>= 7;
    }
    out.append(char(v));
}

void bytesField(QByteArray& out, int field, const QByteArray& b)
{
    varint(out, std::uint64_t(field) << 3 | 2);
    varint(out, std::uint64_t(b.size()));
    out += b;
}

/// "ed3kset" ‖ 0x01 ‖ SetFile{body = FileSet{title, files: [Member{root, size, path}...], id}, key}
/// (unsigned: what the core checks is not tested here)
QByteArray manifestOf(const QList<std::pair<QString, QByteArray>>& members, const QByteArray& key = {}, const QByteArray& id = {})
{
    QByteArray set;
    bytesField(set, 1, "video");
    if (!id.isEmpty())
        bytesField(set, 6, id);
    for (const auto& [path, data] : members) {
        QByteArray member;
        bytesField(member, 1, Ed3kNames::toBytes(rootOf(data).bytes));
        varint(member, 2 << 3 | 0);
        varint(member, std::uint64_t(data.size()));
        bytesField(member, 3, path.toUtf8());
        bytesField(set, 3, member);
    }
    QByteArray file("ed3kset\x01", 8);
    bytesField(file, 1, set);
    if (!key.isEmpty())
        bytesField(file, 2, key);
    return file;
}

QByteArray manifestOf(const QString& path, const QByteArray& data)
{
    return manifestOf({{path, data}});
}

/// A one-member manifest naming @p root and @p size without the bytes (a member too large to build).
QByteArray manifestNaming(const QString& path, const ::ed3k::Root& root, std::uint64_t size)
{
    QByteArray set;
    bytesField(set, 1, "video");
    QByteArray member;
    bytesField(member, 1, Ed3kNames::toBytes(root.bytes));
    varint(member, 2 << 3 | 0);
    varint(member, size);
    bytesField(member, 3, path.toUtf8());
    bytesField(set, 3, member);
    QByteArray file("ed3kset\x01", 8);
    bytesField(file, 1, set);
    return file;
}

/// Node A's side: serves blobs from memory.
class Sharer final : public Ed3kJoinBase {
public:
    Sharer(Ed3kSession& s, const QString& dir) : Ed3kJoinBase(s, dir, QStringLiteral("share"), nullptr) {}
    void start() override { beginStart(); }
    void stop() override { closeAll(); }
    std::optional<::ed3k::Root> share(const QByteArray& data, const QString& name = QStringLiteral("master.m3u8"))
    {
        return shareBlob(data, name, std::nullopt);
    }

protected:
    std::vector<std::uint64_t> wantedBlocks(const Download&) const override { return {}; }
    void onFileBlock(const Download&, const ::ed3k::event::Block&) override {}
    void onBlobFetched(const QString&, int, const ::ed3k::Root&, const QByteArray&) override {}
    std::optional<FileRead> sharedRead(const Shared&, std::uint64_t, std::uint32_t) const override { return std::nullopt; }
    bool hasOwner(const QString&) const override { return false; }
    void saveOwner(const QString&) override {}
};

struct Http {
    int status = 0;
    QByteArray headers;
    QByteArray body;
    [[nodiscard]] bool has(const QByteArray& line) const { return headers.toLower().contains(line.toLower()); }
};

/// The chunks of a chunked body (all came: the connection closes after).
QByteArray dechunk(const QByteArray& raw)
{
    QByteArray out;
    qsizetype at = 0;
    while (true) {
        const qsizetype eol = raw.indexOf("\r\n", at);
        if (eol < 0)
            return out;
        bool ok = false;
        const qsizetype n = raw.mid(at, eol - at).split(';').front().trimmed().toLongLong(&ok, 16);
        if (!ok || n == 0 || raw.size() < eol + 2 + n)
            return out;
        out += raw.mid(eol + 2, n);
        at = eol + 2 + n + 2;
    }
}

/// One request to 127.0.0.1:@p port; the answer once the server closes or the body is in.
Http request(std::uint16_t port, const QByteArray& host, const QByteArray& path, const QByteArray& extra = {},
             const QByteArray& method = "GET", int timeoutMs = 30000)
{
    QTcpSocket s;
    s.connectToHost(QHostAddress::LocalHost, port);
    if (!s.waitForConnected(5000))
        return {};
    s.write(method + ' ' + path + " HTTP/1.1\r\nHost: " + host + "\r\n" + extra + "Connection: close\r\n\r\n");
    QByteArray raw;
    QDeadlineTimer deadline(timeoutMs);
    Http out;
    while (!deadline.hasExpired()) {
        QTest::qWait(20);
        raw += s.readAll();
        const qsizetype end = raw.indexOf("\r\n\r\n");
        if (end >= 0) {
            out.headers = raw.left(end);
            out.status = raw.mid(9, 3).toInt();
            out.body = raw.mid(end + 4);
            qsizetype length = -1;
            for (const QByteArray& line : out.headers.split('\n'))
                if (line.toLower().startsWith("content-length:"))
                    length = line.mid(15).trimmed().toLongLong();
            const bool chunked = out.has("transfer-encoding: chunked");
            if (method == "HEAD" || (!chunked && length >= 0 && out.body.size() >= length))
                return out;
            if (chunked && out.body.endsWith("0\r\n\r\n")) {
                out.body = dechunk(out.body);
                return out;
            }
        }
        if (s.state() == QAbstractSocket::UnconnectedState)
            break;
    }
    if (out.has("transfer-encoding: chunked"))
        out.body = dechunk(out.body);
    return out;
}

const QByteArray kSite = "Origin: https://tube.example\r\n";

QByteArray testBytes(qsizetype n, int seed)
{
    QByteArray out(n, Qt::Uninitialized);
    for (qsizetype i = 0; i < n; ++i)
        out[i] = char((i * (13 + seed) + i / 509 + seed) & 0xFF);
    return out;
}

/// `.got` of Ed3kMediaFiles: magic, size (big endian), a bit per written block
QByteArray gotOf(std::uint64_t size, std::uint64_t blocks, int written)
{
    QByteArray out("ed3kgot1");
    for (int i = 0; i < 8; ++i)
        out.append(char((size >> (56 - 8 * i)) & 0xFF));
    QByteArray bits(qsizetype((blocks + 7) / 8), '\0');
    for (int i = 0; i < written; ++i)
        bits[i / 8] = char(bits[i / 8] | (1 << (i % 8)));
    return out + bits;
}

bool writeFile(const QString& path, const QByteArray& data)
{
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
}

QByteArray readFile(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

/// A plain HTTP server of files by path (the site daemon's copy of a set).
struct FileServer {
    QHttpServer server;
    QTcpServer tcp;
    QHash<QString, QByteArray> files;
    int gets = 0;
    bool badRange = false;      ///< a Range is answered 206 with no body and a Content-Range not asked for
    QList<QByteArray> ranges;   ///< Range headers asked
    qint64 served = 0;          ///< body bytes sent
    FileServer()
    {
        server.setMissingHandler(&server, [this](const QHttpServerRequest& req, QHttpServerResponder& resp) {
            ++gets;
            const auto it = files.constFind(req.url().path());
            if (it == files.constEnd()) {
                resp.write(QHttpServerResponder::StatusCode::NotFound);
                return;
            }
            const QByteArray range = req.value("Range");
            if (range.startsWith("bytes=") && range.endsWith('-')) {
                ranges << range;
                const qsizetype from = range.mid(6).chopped(1).toLongLong();
                if (badRange) {
                    QHttpHeaders h;
                    h.append(QHttpHeaders::WellKnownHeader::ContentRange, "bytes 0-0/" + QByteArray::number(it->size()));
                    resp.write(QByteArray(), h, QHttpServerResponder::StatusCode::PartialContent);
                    return;
                }
                QHttpHeaders h;
                h.append(QHttpHeaders::WellKnownHeader::ContentType, "application/octet-stream");
                h.append(QHttpHeaders::WellKnownHeader::ContentRange,
                         "bytes " + QByteArray::number(from) + '-' + QByteArray::number(it->size() - 1) + '/' + QByteArray::number(it->size()));
                served += it->size() - from;
                resp.write(it->mid(from), h, QHttpServerResponder::StatusCode::PartialContent);
                return;
            }
            served += it->size();
            resp.write(*it, "application/octet-stream");
        });
    }
    bool listen() { return tcp.listen(QHostAddress::LocalHost) && server.bind(&tcp); }
    [[nodiscard]] QString base() const { return QStringLiteral("http://127.0.0.1:%1").arg(tcp.serverPort()); }
};

} // namespace

class tst_Ed3kMedia : public QObject {
    Q_OBJECT

private slots:
    void originsOfTheOperator();
    void typesFromFirstBytes();
    void offByDefault();
    void aPinnedSetIsServedByPath();
    void fetchPolicyAndFollowLimit();
    void hashBodiesAndFetchCap();
    void largeMemberPreparedOnDisk();
    void fetchMaxAboveRamGoesToDisk();
    void partFilesGoOnAfterRestart();
    void stalledFetchIsGivenUp();
    void setFoundByRootAlone();
    void seedsFetchedAndPinned();
    void httpReadGoesOnAfterRestart();
    void httpFailedInDoneRestartsOnce();
    void restedSeedReadsHttpAgain();
    void oneFailedSeedFileLetsOthersGo();
};

void tst_Ed3kMedia::originsOfTheOperator()
{
    const QStringList sites{QStringLiteral("https://tube.example"), QStringLiteral("plain.example"), QStringLiteral("*.cdn.example")};
    QVERIFY(Ed3kMediaServer::originAllowed(sites, "https://tube.example"));
    QVERIFY(!Ed3kMediaServer::originAllowed(sites, "http://tube.example"));       // scheme named
    QVERIFY(!Ed3kMediaServer::originAllowed(sites, "https://tube.example:8443"));   // port too
    QVERIFY(Ed3kMediaServer::originAllowed(sites, "http://plain.example"));
    QVERIFY(Ed3kMediaServer::originAllowed(sites, "https://plain.example:8443"));
    QVERIFY(!Ed3kMediaServer::originAllowed(sites, "https://evil-plain.example"));
    QVERIFY(Ed3kMediaServer::originAllowed(sites, "https://a.cdn.example"));
    QVERIFY(!Ed3kMediaServer::originAllowed(sites, "https://cdn.example"));         // subdomains only
    QVERIFY(!Ed3kMediaServer::originAllowed(sites, "https://xcdn.example"));
    QVERIFY(!Ed3kMediaServer::originAllowed(sites, "null"));
    QVERIFY(!Ed3kMediaServer::originAllowed({}, "https://tube.example"));
}

void tst_Ed3kMedia::typesFromFirstBytes()
{
    QVERIFY(Ed3kMediaServer::typeLines("\xFF\xD8\xFF\xE0").contains("image/jpeg"));
    QVERIFY(Ed3kMediaServer::typeLines("\x89PNG\r\n\x1A\n....").contains("image/png"));
    QVERIFY(Ed3kMediaServer::typeLines("GIF89a").contains("image/gif"));
    QVERIFY(Ed3kMediaServer::typeLines("RIFF\0\0\0\0WEBPVP8 ").contains("image/webp") == false);   // a C string: cut at \0
    QVERIFY(Ed3kMediaServer::typeLines(QByteArray("RIFF\0\0\0\0WEBPVP8 ", 16)).contains("image/webp"));
    QVERIFY(Ed3kMediaServer::typeLines(QByteArray("\0\0\0\x20" "ftypisom", 12)).contains("video/mp4"));
    QVERIFY(Ed3kMediaServer::typeLines("#EXTM3U\n#EXT-X").contains("mpegurl"));
    // the name says nothing: HTML, SVG or anything else is a download
    const QByteArray html = Ed3kMediaServer::typeLines("<!doctype html>");
    QVERIFY(html.contains("application/octet-stream"));
    QVERIFY(html.contains("Content-Disposition: attachment"));
    QVERIFY(Ed3kMediaServer::typeLines("<svg xmlns=").contains("attachment"));
}

void tst_Ed3kMedia::offByDefault()
{
    QTemporaryDir d;
    QVERIFY(d.isValid());
    Ed3kSession s;
    QVERIFY(s.start(loopback(d.path())));
    Ed3kNames names(s, d.path());
    Ed3kMediaServer media(s, names);
    QVERIFY(!Ed3kMediaPrefs{}.enabled);
    media.setConfig(Ed3kMediaPrefs{});
    QTest::qWait(200);
    QVERIFY(!media.isListening());
    Ed3kMediaPrefs on;
    on.enabled = true;
    media.setConfig(on);
    QTRY_VERIFY_WITH_TIMEOUT(media.isListening(), 5000);
    on.enabled = false;
    media.setConfig(on);
    QVERIFY(!media.isListening());
    names.stop();
    s.stop();
}

// A shares master.m3u8; B holds the manifest of version b3 and fetches the member from A for
// the first request, then serves it at once
void tst_Ed3kMedia::aPinnedSetIsServedByPath()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    const QByteArray playlist = "#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-STREAM-INF:BANDWIDTH=800000\nvideo/720p.m3u8\n";
    Sharer share(a, da.path());
    share.start();
    const auto root = share.share(playlist);
    QVERIFY(root);

    Ed3kNames names(b, db.path());
    names.setSearchEnabled(false);
    const QByteArray manifest = manifestOf(QStringLiteral("master.m3u8"), playlist);
    const auto b3 = rootOf(manifest);
    names.setPinnedManifest(b3, manifest);
    Ed3kMediaServer media(b, names);
    media.setWaitMs(20'000);
    Ed3kMediaPrefs cfg;
    cfg.enabled = true;
    cfg.origins = {QStringLiteral("https://tube.example")};
    media.setConfig(cfg);
    QTRY_VERIFY_WITH_TIMEOUT(media.isListening(), 5000);
    const std::uint16_t port = media.port();
    const QByteArray host = "127.0.0.1:" + QByteArray::number(port);
    const QByteArray base = "/ed3k/v1/set/" + b32(b3) + '/';

    const Http status = request(port, host, "/ed3k/v1/status");
    QCOMPARE(status.status, 200);
    QCOMPARE(status.body, QByteArray("{\"v\":1,\"node\":true}"));

    // the member is fetched from A first (a source by hand: no Kad search here)
    QTimer feed;
    connect(&feed, &QTimer::timeout, &names, [&] { names.addSiteSource(*root, sourceOf(a)); });
    feed.start(100);
    const Http got = request(port, host, base + "master.m3u8", kSite);
    feed.stop();
    QCOMPARE(got.status, 200);
    QCOMPARE(got.body, playlist);
    QVERIFY(got.has("content-type: application/vnd.apple.mpegurl"));
    QVERIFY(got.has("access-control-allow-origin: https://tube.example"));
    QVERIFY(got.has("x-content-type-options: nosniff"));
    QVERIFY(got.has("content-security-policy: sandbox"));
    QVERIFY(got.has("immutable"));
    QVERIFY(got.has("etag: \"" + b32(*root) + '"'));

    // held now: ranges, HEAD, conditional
    const Http part = request(port, host, base + "master.m3u8", "Range: bytes=0-6\r\n");
    QCOMPARE(part.status, 206);
    QCOMPARE(part.body, QByteArray("#EXTM3U"));
    QVERIFY(part.has("content-range: bytes 0-6/" + QByteArray::number(playlist.size())));
    QCOMPARE(request(port, host, base + "master.m3u8", "Range: bytes=99999-\r\n").status, 416);
    QCOMPARE(request(port, host, base + "master.m3u8", {}, "HEAD").status, 200);
    QCOMPARE(request(port, host, base + "master.m3u8", "If-None-Match: \"" + b32(*root) + "\"\r\n").status, 304);
    // the manifest under ed3k/, a path not in the set, another version
    const Http set = request(port, host, base + "ed3k/set");
    QCOMPARE(set.status, 200);
    QCOMPARE(set.body, manifest);
    QCOMPARE(request(port, host, base + "video/720p.m3u8").status, 404);
    QCOMPARE(request(port, host, "/ed3k/v1/set/" + b32(*root) + "/master.m3u8").status, 404);
    QCOMPARE(request(port, host, "/ed3k/v1/set/" + b32(b3).toUpper() + "/master.m3u8").status, 404);   // lower case only
    // the single file by root, its size known here
    QCOMPARE(request(port, host, "/ed3k/v1/file/" + b32(*root)).body, playlist);

    // guards: a foreign Host (DNS rebinding), a site not named, its preflight
    QCOMPARE(request(port, "evil.example:" + QByteArray::number(port), base + "master.m3u8").status, 421);
    QCOMPARE(request(port, host, base + "master.m3u8", "Origin: https://evil.example\r\n").status, 403);
    const Http pre = request(port, host, base + "master.m3u8",
                             kSite + "Access-Control-Request-Method: GET\r\nAccess-Control-Request-Private-Network: true\r\n", "OPTIONS");
    QCOMPARE(pre.status, 204);
    QVERIFY(pre.has("access-control-allow-private-network: true"));
    QVERIFY(pre.has("access-control-allow-headers: range"));
    QCOMPARE(request(port, host, base + "master.m3u8", "Origin: https://evil.example\r\nAccess-Control-Request-Private-Network: true\r\n",
                     "OPTIONS").status,
             403);
    QCOMPARE(request(port, "localhost:" + QByteArray::number(port), "/ed3k/v1/status").status, 200);
    names.stop();
    share.stop();
}

// ed3kMediaFetch: nobody → 403 for a set not held; anyone → followed, at most followsPerMinute
void tst_Ed3kMedia::fetchPolicyAndFollowLimit()
{
    QTemporaryDir d;
    QVERIFY(d.isValid());
    Ed3kSession s;
    QVERIFY(s.start(loopback(d.path())));
    Ed3kNames names(s, d.path());
    names.setSearchEnabled(false);
    Ed3kMediaServer media(s, names);
    media.setWaitMs(1500);
    Ed3kMediaPrefs cfg;
    cfg.enabled = true;
    cfg.fetch = Ed3kMediaPrefs::kFetchNone;
    cfg.followsPerMinute = 1;
    media.setConfig(cfg);
    QTRY_VERIFY_WITH_TIMEOUT(media.isListening(), 5000);
    const std::uint16_t port = media.port();
    const QByteArray host = "127.0.0.1:" + QByteArray::number(port);
    ::ed3k::Key32 key{};
    key.fill(7);
    const QByteArray link = "?key=" + base32(key).toLatin1() + "&id=" + base32(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>("clip"), 4)).toLatin1()
                            + "&sz=300";
    const auto v1 = rootOf("version 1");
    const auto v2 = rootOf("version 2");
    // without key, id and sz nothing can be followed
    QCOMPARE(request(port, host, "/ed3k/v1/set/" + b32(v1) + "/master.m3u8").status, 404);
    QCOMPARE(request(port, host, "/ed3k/v1/set/" + b32(v1) + "/master.m3u8" + link).status, 403);
    cfg.fetch = Ed3kMediaPrefs::kFetchAny;
    media.setConfig(cfg);
    // followed, nothing comes: 504 after the wait; a second new version within the minute: 429
    QCOMPARE(request(port, host, "/ed3k/v1/set/" + b32(v1) + "/master.m3u8" + link).status, 504);
    QVERIFY(names.pinnedPending(v1));
    QCOMPARE(request(port, host, "/ed3k/v1/set/" + b32(v2) + "/master.m3u8" + link).status, 429);
    names.stop();
    s.stop();
}

// ed3k/<root>: the hash body of a member (http-source.md §3.1), the member fetched first;
// ed3k.media.fetchMaxMB: a member above it not held → 403
void tst_Ed3kMedia::hashBodiesAndFetchCap()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    // 5 blocks, the last of 10 bytes: levels of 5, 3, 2 nodes
    constexpr qsizetype kBlock = 256 * 1024;
    QByteArray video(4 * kBlock + 10, Qt::Uninitialized);
    for (qsizetype i = 0; i < video.size(); ++i)
        video[i] = char((i * 7 + i / 251) & 0xFF);
    const QByteArray small = "one block";
    Sharer share(a, da.path());
    share.start();
    const auto root = share.share(video, QStringLiteral("video.bin"));
    QVERIFY(root);

    Ed3kNames names(b, db.path());
    names.setSearchEnabled(false);
    const QByteArray manifest = manifestOf({{QStringLiteral("video.bin"), video}, {QStringLiteral("small.txt"), small}});
    const auto b3 = rootOf(manifest);
    names.setPinnedManifest(b3, manifest);
    Ed3kMediaServer media(b, names);
    media.setWaitMs(20'000);
    Ed3kMediaPrefs cfg;
    cfg.enabled = true;
    cfg.fetchMaxMB = 1;   // below the member
    media.setConfig(cfg);
    QTRY_VERIFY_WITH_TIMEOUT(media.isListening(), 5000);
    const std::uint16_t port = media.port();
    const QByteArray host = "127.0.0.1:" + QByteArray::number(port);
    const QByteArray base = "/ed3k/v1/set/" + b32(b3) + '/';
    const QByteArray hashes = base + "ed3k/" + b32(*root);

    QCOMPARE(request(port, host, base + "video.bin").status, 403);
    QCOMPARE(request(port, host, hashes).status, 403);
    // not of this version, not lower case, a one-block member: no body
    QCOMPARE(request(port, host, base + "ed3k/" + b32(rootOf("other"))).status, 404);
    QCOMPARE(request(port, host, base + "ed3k/" + b32(*root).toUpper()).status, 404);
    QCOMPARE(request(port, host, base + "ed3k/" + b32(rootOf(small))).status, 404);

    cfg.fetchMaxMB = 64;
    media.setConfig(cfg);
    QCOMPARE(names.mediaMemberMax(), 64ULL << 20);
    QTimer feed;
    connect(&feed, &QTimer::timeout, &names, [&] { names.addSiteSource(*root, sourceOf(a)); });
    feed.start(100);
    const Http got = request(port, host, hashes);
    feed.stop();
    QCOMPARE(got.status, 200);
    QCOMPARE(got.body.size(), 32 * (2 + 3 + 5));
    QVERIFY(got.has("content-type: application/octet-stream"));
    QVERIFY(got.has("content-disposition: attachment"));
    QVERIFY(got.has("etag: \"" + b32(*root) + ".hashes\""));
    // level 0 last: the block values
    for (qsizetype i = 0; i < 5; ++i) {
        const auto cv = ::ed3k::blockValue(std::uint64_t(i * kBlock),
                                           {reinterpret_cast<const std::byte*>(video.constData() + i * kBlock),
                                            std::size_t(std::min(kBlock, video.size() - i * kBlock))});
        QVERIFY(cv);
        QCOMPARE(got.body.mid(32 * (5 + i), 32), QByteArray(reinterpret_cast<const char*>(cv->data()), 32));
    }
    // kept: ranges (a reader fetches the top first), conditional
    const Http top = request(port, host, hashes, "Range: bytes=0-63\r\n");
    QCOMPARE(top.status, 206);
    QCOMPARE(top.body, got.body.left(64));
    QCOMPARE(request(port, host, hashes, "Range: bytes=320-\r\n").status, 416);
    QCOMPARE(request(port, host, hashes, "If-None-Match: \"" + b32(*root) + ".hashes\"\r\n").status, 304);
    // the member itself is held now
    QCOMPARE(request(port, host, base + "video.bin").body, video);
    names.stop();
    share.stop();
}

// ed3k-first.md phase 5: a member above fetchMaxMB is fetched to disk; 403 "preparing"
// meanwhile, served from disk (and its hash body from the stored blob) once complete
void tst_Ed3kMedia::largeMemberPreparedOnDisk()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    constexpr qsizetype kBlock = 256 * 1024;
    QByteArray video(6 * kBlock + 77, Qt::Uninitialized);   // 1.5 MiB: above a 1 MiB cap
    for (qsizetype i = 0; i < video.size(); ++i)
        video[i] = char((i * 13 + i / 509) & 0xFF);
    Sharer share(a, da.path());
    share.start();
    const auto root = share.share(video, QStringLiteral("video.mp4"));
    QVERIFY(root);

    const QByteArray manifest = manifestOf({{QStringLiteral("video.mp4"), video}});
    const auto b3 = rootOf(manifest);
    QString filesDir;
    {
        Ed3kNames names(b, db.path());
        names.setSearchEnabled(false);
        names.setPinnedManifest(b3, manifest);
        Ed3kMediaServer media(b, names);
        Ed3kMediaPrefs cfg;
        cfg.enabled = true;
        cfg.fetch = Ed3kMediaPrefs::kFetchNone;
        cfg.fetchMaxMB = 1;
        media.setConfig(cfg);
        QTRY_VERIFY_WITH_TIMEOUT(media.isListening(), 5000);
        const std::uint16_t port = media.port();
        const QByteArray host = "127.0.0.1:" + QByteArray::number(port);
        const QByteArray path = "/ed3k/v1/set/" + b32(b3) + "/video.mp4";

        // nobody may make it fetch: a plain refusal, nothing started
        const Http refused = request(port, host, path);
        QCOMPARE(refused.status, 403);
        QVERIFY(!refused.has("x-ed3k-preparing"));
        QVERIFY(!names.mediaFiles().progress(*root));

        cfg.fetch = Ed3kMediaPrefs::kFetchOrigins;   // a local player may
        media.setConfig(cfg);
        const Http first = request(port, host, path);
        QCOMPARE(first.status, 403);
        QVERIFY(first.has("x-ed3k-preparing: 0"));
        QVERIFY(first.has("retry-after: 120"));
        QVERIFY(first.has("cache-control: no-store"));
        QVERIFY(names.mediaFiles().progress(*root));
        filesDir = names.mediaFiles().dir();

        QTimer feed;
        connect(&feed, &QTimer::timeout, &names, [&] { names.mediaFiles().addFileSource(*root, sourceOf(a)); });
        feed.start(100);
        QTRY_VERIFY_WITH_TIMEOUT(!names.mediaFiles().held(*root, std::uint64_t(video.size())).isEmpty(), 30'000);
        feed.stop();
        QVERIFY(!names.mediaFiles().progress(*root));

        const Http got = request(port, host, path);
        QCOMPARE(got.status, 200);
        QCOMPARE(got.body, video);
        QVERIFY(got.has("content-type: application/octet-stream"));   // no ftyp: a download
        const Http part = request(port, host, path, "Range: bytes=262144-262153\r\n");
        QCOMPARE(part.status, 206);
        QCOMPARE(part.body, video.mid(kBlock, 10));
        // hash body from the stored blob: 7 + 4 + 2 nodes
        const Http body = request(port, host, "/ed3k/v1/set/" + b32(b3) + "/ed3k/" + b32(*root));
        QCOMPARE(body.status, 200);
        QCOMPARE(body.body.size(), 32 * (2 + 4 + 7));
        names.stop();
    }
    // complete files are kept across restarts, part files are not
    QVERIFY(QFileInfo::exists(QDir(filesDir).filePath(QString::fromLatin1(b32(*root)))));
    Ed3kNames again(b, db.path());
    QCOMPARE(again.mediaFiles().held(*root, std::uint64_t(video.size())), QDir(filesDir).filePath(QString::fromLatin1(b32(*root))));
    again.stop();
    share.stop();
}

// ed3k.media.fetchMaxMB above the RAM budget (kMemberFetchRamMax): a member within the setting
// the RAM fetch refuses goes to disk (403 "preparing"), not 504 for good
void tst_Ed3kMedia::fetchMaxAboveRamGoesToDisk()
{
    QTemporaryDir db;
    QVERIFY(db.isValid());
    Ed3kSession b;
    QVERIFY(b.start(loopback(db.path())));
    ::ed3k::Root root{};
    std::ranges::fill(root.bytes, std::uint8_t(0x5A));
    const std::uint64_t size = Ed3kNames::kMemberFetchRamMax + 3 * 256 * 1024;   // above the RAM budget
    const QByteArray manifest = manifestNaming(QStringLiteral("video.mp4"), root, size);
    const auto b3 = rootOf(manifest);

    Ed3kNames names(b, db.path());
    names.setSearchEnabled(false);
    names.setPinnedManifest(b3, manifest);
    Ed3kMediaServer media(b, names);
    Ed3kMediaPrefs cfg;
    cfg.enabled = true;
    cfg.fetch = Ed3kMediaPrefs::kFetchOrigins;
    cfg.fetchMaxMB = 1024;   // the member is within it
    media.setConfig(cfg);
    QTRY_VERIFY_WITH_TIMEOUT(media.isListening(), 5000);
    const std::uint16_t port = media.port();
    const QByteArray host = "127.0.0.1:" + QByteArray::number(port);

    const Http first = request(port, host, "/ed3k/v1/set/" + b32(b3) + "/video.mp4");
    QCOMPARE(first.status, 403);
    QVERIFY(first.has("x-ed3k-preparing: 0"));
    QVERIFY(names.mediaFiles().progress(root));
    names.stop();
}

// part files of the last run: the fetch goes on from the blocks its .got names; hashed whole
// once complete, fetched anew when a block kept was wrong
void tst_Ed3kMedia::partFilesGoOnAfterRestart()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    constexpr qsizetype kBlock = 256 * 1024;
    const QByteArray good = testBytes(6 * kBlock + 77, 1);
    const QByteArray bad = testBytes(6 * kBlock + 99, 2);
    Sharer share(a, da.path());
    share.start();
    const auto rootGood = share.share(good, QStringLiteral("a.mp4"));
    const auto rootBad = share.share(bad, QStringLiteral("b.mp4"));
    QVERIFY(rootGood && rootBad);

    QString dir;
    {
        Ed3kNames first(b, db.path());
        dir = first.mediaFiles().dir();
        first.stop();
    }
    QVERIFY(QDir().mkpath(dir));
    // 4 of 7 blocks of each written by an earlier run; one of b's is wrong (a lost write)
    const auto pathOf = [&](const ::ed3k::Root& r, const QString& suffix) { return QDir(dir).filePath(QString::fromLatin1(b32(r)) + suffix); };
    QVERIFY(writeFile(pathOf(*rootGood, QStringLiteral(".part")), good.left(4 * kBlock)));
    QVERIFY(writeFile(pathOf(*rootGood, QStringLiteral(".got")), gotOf(std::uint64_t(good.size()), 7, 4)));
    QByteArray broken = bad.left(4 * kBlock);
    broken.replace(2 * kBlock, 100, QByteArray(100, '\0'));
    QVERIFY(writeFile(pathOf(*rootBad, QStringLiteral(".part")), broken));
    QVERIFY(writeFile(pathOf(*rootBad, QStringLiteral(".got")), gotOf(std::uint64_t(bad.size()), 7, 4)));
    // a part file without .got is a stray
    QVERIFY(writeFile(QDir(dir).filePath(QString::fromLatin1(b32(rootOf("x"))) + QStringLiteral(".part")), "x"));

    Ed3kNames names(b, db.path());
    names.setSearchEnabled(false);
    auto& files = names.mediaFiles();
    QVERIFY(files.isFetching(*rootGood));
    QCOMPARE(files.progress(*rootGood).value_or(-1), 57);
    QVERIFY(!QFileInfo::exists(QDir(dir).filePath(QString::fromLatin1(b32(rootOf("x"))) + QStringLiteral(".part"))));
    QTimer feed;
    connect(&feed, &QTimer::timeout, &names, [&] {
        files.addFileSource(*rootGood, sourceOf(a));
        files.addFileSource(*rootBad, sourceOf(a));
    });
    feed.start(100);
    QTRY_VERIFY_WITH_TIMEOUT(!files.held(*rootGood, std::uint64_t(good.size())).isEmpty(), 30'000);
    QTRY_VERIFY_WITH_TIMEOUT(!files.held(*rootBad, std::uint64_t(bad.size())).isEmpty(), 30'000);
    feed.stop();
    QCOMPARE(readFile(files.held(*rootGood, std::uint64_t(good.size()))), good);
    QCOMPARE(readFile(files.held(*rootBad, std::uint64_t(bad.size()))), bad);
    QVERIFY(!QFileInfo::exists(pathOf(*rootGood, QStringLiteral(".got"))));
    QVERIFY(!QFileInfo::exists(pathOf(*rootBad, QStringLiteral(".part"))));
    names.stop();
    share.stop();
}

// no block for the stall time: retried fetchRetries times, then given up (404, part kept); after
// the rest a request starts it again
void tst_Ed3kMedia::stalledFetchIsGivenUp()
{
    QTemporaryDir db;
    QVERIFY(db.isValid());
    Ed3kSession b;
    QVERIFY(b.start(loopback(db.path())));
    Ed3kNames names(b, db.path());
    names.setSearchEnabled(false);
    auto& files = names.mediaFiles();
    files.setTimes(300, 2000);
    Ed3kMediaServer media(b, names);
    Ed3kMediaPrefs cfg;
    cfg.enabled = true;
    cfg.fetchMaxMB = 1;
    cfg.fetchRetries = 2;
    media.setConfig(cfg);
    QTRY_VERIFY_WITH_TIMEOUT(media.isListening(), 5000);
    const std::uint16_t port = media.port();
    const QByteArray host = "127.0.0.1:" + QByteArray::number(port);
    const auto nobody = rootOf("a file nobody has");
    const QByteArray path = "/ed3k/v1/file/" + b32(nobody) + "?sz=2000000";

    QSignalSpy failed(&files, &Ed3kMediaFiles::fileFailed);
    QElapsedTimer t;
    t.start();
    const Http first = request(port, host, path);
    QCOMPARE(first.status, 403);
    QVERIFY(first.has("x-ed3k-preparing: 0"));
    QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, 10'000);
    QVERIFY(t.elapsed() >= 3 * 300 - 50);   // the first wait and two retries
    QCOMPARE(files.openFetches(), 0);
    const Http gone = request(port, host, path);
    QCOMPARE(gone.status, 404);
    QVERIFY(!gone.has("x-ed3k-preparing"));
    QVERIFY(gone.has("retry-after: 3600"));
    QVERIFY(gone.has("cache-control: no-store"));
    // rested: started again
    QTest::qWait(2100);
    const Http again = request(port, host, path);
    QCOMPARE(again.status, 403);
    QVERIFY(again.has("x-ed3k-preparing"));
    QCOMPARE(files.openFetches(), 1);
    names.stop();
}

// a b3-only lookup: no key and id in the URL; the manifest is fetched as a file by its root and
// size, its key and id followed pinned
void tst_Ed3kMedia::setFoundByRootAlone()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    const QByteArray playlist = "#EXTM3U\n#EXT-X-VERSION:7\n";
    ::ed3k::Key32 seed{};
    seed.fill(0x2A);
    ::ed3k::SetFields sf;
    sf.title = "video";
    sf.created = 1'700'000'000;
    for (const char ch : QByteArrayLiteral("vid-1"))
        sf.id.push_back(std::byte(ch));
    sf.seq = 1;
    ::ed3k::SetMemberIn sm;
    sm.root = rootOf(playlist);
    sm.size = std::uint64_t(playlist.size());
    sm.path = "master.m3u8";
    const auto signedManifest = ::ed3k::setManifestWrite(std::uint64_t(QDateTime::currentSecsSinceEpoch()), seed, sf, std::span(&sm, 1));
    QVERIFY(signedManifest);
    const QByteArray manifest(reinterpret_cast<const char*>(signedManifest->bytes().data()), qsizetype(signedManifest->size()));
    const auto b3 = rootOf(manifest);
    Sharer share(a, da.path());
    share.start();
    QVERIFY(share.share(playlist));
    QVERIFY(share.share(manifest, QStringLiteral("set.ed3kset")));

    Ed3kNames names(b, db.path());
    names.setSearchEnabled(false);
    QSignalSpy pinnedSpy(&names, &Ed3kNames::pinnedReady);
    Ed3kMediaServer media(b, names);
    media.setWaitMs(20'000);
    Ed3kMediaPrefs cfg;
    cfg.enabled = true;
    media.setConfig(cfg);
    QTRY_VERIFY_WITH_TIMEOUT(media.isListening(), 5000);
    const std::uint16_t port = media.port();
    const QByteArray host = "127.0.0.1:" + QByteArray::number(port);
    const QByteArray base = "/ed3k/v1/set/" + b32(b3) + "/master.m3u8";

    QCOMPARE(request(port, host, base).status, 404);   // no size: nothing to fetch by
    QTimer feed;
    connect(&feed, &QTimer::timeout, &names, [&] {
        names.addSiteSource(b3, sourceOf(a));
        names.addSiteSource(rootOf(playlist), sourceOf(a));
    });
    feed.start(100);
    const Http got = request(port, host, base + "?sz=" + QByteArray::number(manifest.size()));
    feed.stop();
    QCOMPARE(got.status, 200);
    QCOMPARE(got.body, playlist);
    QVERIFY(pinnedSpy.count() >= 1);
    names.stop();
    share.stop();
}

// seeds: a token holder names a set version; its manifest and members are read over HTTP from
// seedUrl first (a wrong body: from ed3k peers), held on disk, never evicted, until DELETE
void tst_Ed3kMedia::seedsFetchedAndPinned()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    constexpr qsizetype kBlock = 256 * 1024;
    const QByteArray playlist = "#EXTM3U\n#EXT-X-VERSION:7\n";
    const QByteArray video = testBytes(3 * kBlock + 5, 3);
    const QByteArray key(32, 'k');
    const QByteArray id = "vid-2";
    const QByteArray manifest = manifestOf({{QStringLiteral("master.m3u8"), playlist}, {QStringLiteral("v/video.mp4"), video}}, key, id);
    const auto b3 = rootOf(manifest);
    const auto videoRoot = rootOf(video);
    Sharer share(a, da.path());
    share.start();
    QVERIFY(share.share(video, QStringLiteral("video.mp4")));

    // the daemon's copy: the video's body is wrong there
    FileServer daemon;
    QVERIFY(daemon.listen());
    const QString setBase = QStringLiteral("/ed3k/v1/set/") + QString::fromLatin1(b32(b3));
    daemon.files.insert(setBase + QStringLiteral("/ed3k/set"), manifest);
    daemon.files.insert(setBase + QStringLiteral("/master.m3u8"), playlist);
    QByteArray wrong = video;
    wrong[kBlock + 3] = char(wrong[kBlock + 3] ^ 0x55);
    daemon.files.insert(setBase + QStringLiteral("/v/video.mp4"), wrong);

    Ed3kNames names(b, db.path());
    names.setSearchEnabled(false);
    Ed3kMediaServer media(b, names);
    Ed3kMediaPrefs cfg;
    cfg.enabled = true;
    cfg.token = QStringLiteral("s3cret");
    media.setConfig(cfg);
    QTRY_VERIFY_WITH_TIMEOUT(media.isListening(), 5000);
    const std::uint16_t port = media.port();
    const QByteArray host = "127.0.0.1:" + QByteArray::number(port);
    const QByteArray seedPath = "/ed3k/v1/seed/" + b32(b3);
    const QByteArray query = "?key=" + base32(std::span(reinterpret_cast<const std::uint8_t*>(key.constData()), 32)).toLower().toLatin1()
                             + "&id=" + base32(std::span(reinterpret_cast<const std::uint8_t*>(id.constData()), std::size_t(id.size()))).toLower().toLatin1()
                             + "&sz=" + QByteArray::number(manifest.size());
    const QByteArray auth = "Authorization: Bearer s3cret\r\nContent-Length: 0\r\n";

    QCOMPARE(request(port, host, seedPath + query, auth, "PUT").status, 403);   // seeding off
    cfg.seed = true;
    cfg.seedUrl = daemon.base() + QLatin1Char('/');
    media.setConfig(cfg);
    QCOMPARE(request(port, host, seedPath + query, "Content-Length: 0\r\n", "PUT").status, 401);
    QCOMPARE(request(port, host, seedPath, auth, "PUT").status, 404);   // no key, id, sz
    QCOMPARE(request(port, host, seedPath + query, auth, "GET").status, 405);
    const Http put = request(port, host, seedPath + query, auth, "PUT");
    QCOMPARE(put.status, 202);
    QVERIFY(media.seeds().has(b3));

    auto& files = names.mediaFiles();
    QTimer feed;
    connect(&feed, &QTimer::timeout, &names, [&] { files.addFileSource(videoRoot, sourceOf(a)); });
    feed.start(100);
    QTRY_VERIFY_WITH_TIMEOUT(media.seeds().complete(b3), 30'000);
    feed.stop();
    QCOMPARE(readFile(files.held(b3, std::uint64_t(manifest.size()))), manifest);
    QCOMPARE(readFile(files.held(rootOf(playlist), std::uint64_t(playlist.size()))), playlist);
    QCOMPARE(readFile(files.held(videoRoot, std::uint64_t(video.size()))), video);   // from A, not the wrong body
    QVERIFY(daemon.gets >= 3);
    // kept across a restart of the list, never evicted while seeded
    QCOMPARE(Ed3kMediaSeeds(names, QFileInfo(files.dir()).absolutePath() + QStringLiteral("/media-seeds.tsv")).count(), 1);
    files.setMax(1);
    QVERIFY(!files.held(videoRoot, std::uint64_t(video.size())).isEmpty());
    // a seeded file is served at once (no "preparing")
    const Http got = request(port, host, "/ed3k/v1/set/" + b32(b3) + "/v/video.mp4");
    QCOMPARE(got.status, 200);
    QCOMPARE(got.body, video);

    // a single file (an ed3k:file attachment, in no set): root and size alone, read from the
    // daemon; a seed is not bound by the cache cap (still 1 byte here)
    const QByteArray attachment = testBytes(kBlock + 17, 4);
    const auto attRoot = rootOf(attachment);
    daemon.files.insert(QStringLiteral("/ed3k/v1/file/") + QString::fromLatin1(b32(attRoot)), attachment);
    const QByteArray filePath = "/ed3k/v1/seed/" + b32(attRoot);
    QCOMPARE(request(port, host, filePath, auth, "PUT").status, 404);   // no sz
    QCOMPARE(request(port, host, filePath + "?sz=" + QByteArray::number(attachment.size()), auth, "PUT").status, 202);
    QTRY_VERIFY_WITH_TIMEOUT(media.seeds().complete(attRoot), 30'000);
    QCOMPARE(readFile(files.held(attRoot, std::uint64_t(attachment.size()))), attachment);
    QCOMPARE(Ed3kMediaSeeds(names, QFileInfo(files.dir()).absolutePath() + QStringLiteral("/media-seeds.tsv")).count(), 2);
    QVERIFY(!media.seeds().manifests().contains(attRoot));
    const Http att = request(port, host, "/ed3k/v1/file/" + b32(attRoot) + "?sz=" + QByteArray::number(attachment.size()));
    QCOMPARE(att.status, 200);
    QCOMPARE(att.body, attachment);
    QCOMPARE(request(port, host, filePath, auth, "DELETE").status, 204);
    QVERIFY(!media.seeds().has(attRoot));

    QCOMPARE(request(port, host, seedPath, auth, "DELETE").status, 204);
    QVERIFY(!media.seeds().has(b3));
    QTRY_VERIFY_WITH_TIMEOUT(files.held(videoRoot, std::uint64_t(video.size())).isEmpty(), 5000);   // evicted now
    names.stop();
    share.stop();
}

/// `.got` of an HTTP read: magic, size, bytes on disk (8 B big endian each), then the URL
QByteArray gotHttpOf(std::uint64_t size, std::uint64_t at, const QByteArray& url)
{
    QByteArray out("ed3khttp");
    for (const std::uint64_t v : {size, at})
        for (int i = 0; i < 8; ++i)
            out += char((v >> (56 - 8 * i)) & 0xFF);
    return out + url;
}

// an HTTP read cut by a restart goes on with a Range request; kept bytes that are wrong: the
// whole file once more from 0
void tst_Ed3kMedia::httpReadGoesOnAfterRestart()
{
    QTemporaryDir db;
    QVERIFY(db.isValid());
    Ed3kSession b;
    QVERIFY(b.start(loopback(db.path())));
    constexpr qsizetype kBlock = 256 * 1024;
    const QByteArray good = testBytes(9 * kBlock + 5, 7);
    const QByteArray bad = testBytes(5 * kBlock + 11, 8);
    const std::optional<::ed3k::Root> rootGood = rootOf(good);
    const std::optional<::ed3k::Root> rootBad = rootOf(bad);
    FileServer web;
    web.files.insert(QStringLiteral("/g"), good);
    web.files.insert(QStringLiteral("/b"), bad);
    QVERIFY(web.listen());

    QString dir;
    {
        Ed3kNames first(b, db.path());
        dir = first.mediaFiles().dir();
        first.stop();
    }
    QVERIFY(QDir().mkpath(dir));
    const auto pathOf = [&](const ::ed3k::Root& r, const QString& suffix) { return QDir(dir).filePath(QString::fromLatin1(b32(r)) + suffix); };
    // 3 blocks read before the restart; b's kept bytes are wrong
    QVERIFY(writeFile(pathOf(*rootGood, QStringLiteral(".part")), good.left(3 * kBlock)));
    QVERIFY(writeFile(pathOf(*rootGood, QStringLiteral(".got")), gotHttpOf(std::uint64_t(good.size()), 3 * kBlock, (web.base() + QStringLiteral("/g")).toUtf8())));
    QByteArray broken = bad.left(2 * kBlock);
    broken[100] = char(broken.at(100) ^ 0x33);
    QVERIFY(writeFile(pathOf(*rootBad, QStringLiteral(".part")), broken));
    QVERIFY(writeFile(pathOf(*rootBad, QStringLiteral(".got")), gotHttpOf(std::uint64_t(bad.size()), 2 * kBlock, (web.base() + QStringLiteral("/b")).toUtf8())));

    Ed3kNames names(b, db.path());
    names.setSearchEnabled(false);
    auto& files = names.mediaFiles();
    QVERIFY(files.isFetching(*rootGood));
    QTRY_VERIFY_WITH_TIMEOUT(!files.held(*rootGood, std::uint64_t(good.size())).isEmpty(), 30'000);
    QTRY_VERIFY_WITH_TIMEOUT(!files.held(*rootBad, std::uint64_t(bad.size())).isEmpty(), 30'000);
    QCOMPARE(readFile(files.held(*rootGood, std::uint64_t(good.size()))), good);
    QCOMPARE(readFile(files.held(*rootBad, std::uint64_t(bad.size()))), bad);
    QVERIFY(web.ranges.contains("bytes=" + QByteArray::number(3 * kBlock) + '-'));
    QVERIFY(web.ranges.contains("bytes=" + QByteArray::number(2 * kBlock) + '-'));
    // g: only the rest; b: the rest, then all of it
    QCOMPARE(web.served, (good.size() - 3 * kBlock) + (bad.size() - 2 * kBlock) + bad.size());
    QVERIFY(!QFileInfo::exists(pathOf(*rootGood, QStringLiteral(".got"))));
    names.stop();
}

namespace {
QStringList g_restarts;
}

// M10: a read that fails inside onHttpDone (range not asked, no body) goes over to ed3k once
void tst_Ed3kMedia::httpFailedInDoneRestartsOnce()
{
    QTemporaryDir db;
    QVERIFY(db.isValid());
    Ed3kSession b;
    QVERIFY(b.start(loopback(db.path())));
    constexpr qsizetype kBlock = 256 * 1024;
    const QByteArray good = testBytes(6 * kBlock + 9, 11);
    const std::optional<::ed3k::Root> root = rootOf(good);
    FileServer web;
    web.badRange = true;
    web.files.insert(QStringLiteral("/g"), good);
    QVERIFY(web.listen());

    QString dir;
    {
        Ed3kNames first(b, db.path());
        dir = first.mediaFiles().dir();
        first.stop();
    }
    QVERIFY(QDir().mkpath(dir));
    const auto pathOf = [&](const QString& suffix) { return QDir(dir).filePath(QString::fromLatin1(b32(*root)) + suffix); };
    QVERIFY(writeFile(pathOf(QStringLiteral(".part")), good.left(2 * kBlock)));
    QVERIFY(writeFile(pathOf(QStringLiteral(".got")), gotHttpOf(std::uint64_t(good.size()), 2 * kBlock, (web.base() + QStringLiteral("/g")).toUtf8())));

    g_restarts.clear();
    const QtMessageHandler previous = qInstallMessageHandler([](QtMsgType, const QMessageLogContext&, const QString& msg) {
        if (msg.contains(QStringLiteral("starts again")))
            g_restarts.append(msg);
    });
    const auto restore = qScopeGuard([previous] { qInstallMessageHandler(previous); });
    Ed3kNames names(b, db.path());
    names.setSearchEnabled(false);
    auto& files = names.mediaFiles();
    QSignalSpy failed(&files, &Ed3kMediaFiles::fileFailed);
    QTRY_VERIFY_WITH_TIMEOUT(!web.ranges.isEmpty(), 10'000);
    QTRY_VERIFY_WITH_TIMEOUT(!g_restarts.isEmpty(), 10'000);
    QTest::qWait(300);
    QCOMPARE(g_restarts.size(), 1);   // was: twice (the done handler went on with the failed read)
    QVERIFY(files.isFetching(*root));  // over ed3k now
    QCOMPARE(failed.count(), 0);
    names.stop();
}

// M11: a seed whose HTTP read failed went over to ed3k and was given up; after the rest the
// URL is read again (it never completed before: restart() had dropped the URL for good)
void tst_Ed3kMedia::restedSeedReadsHttpAgain()
{
    QTemporaryDir db;
    QVERIFY(db.isValid());
    Ed3kSession b;
    QVERIFY(b.start(loopback(db.path())));
    constexpr qsizetype kBlock = 256 * 1024;
    const QByteArray body = testBytes(3 * kBlock + 17, 12);
    const std::optional<::ed3k::Root> root = rootOf(body);
    const auto size = std::uint64_t(body.size());
    FileServer web;
    QVERIFY(web.listen());   // nothing there yet: 404
    const QUrl url(web.base() + QStringLiteral("/s"));

    Ed3kNames names(b, db.path());
    names.setSearchEnabled(false);
    auto& files = names.mediaFiles();
    files.setTimes(200, 400);
    files.setRetries(0);
    QSignalSpy failed(&files, &Ed3kMediaFiles::fileFailed);
    QCOMPARE(files.fetch(*root, size, url, true), Ed3kMediaFiles::Fetch::Started);
    QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, 10'000);   // 404, then no ed3k source
    QCOMPARE(files.fetch(*root, size, url, true), Ed3kMediaFiles::Fetch::GaveUp);

    web.files.insert(QStringLiteral("/s"), body);
    QTest::qWait(450);
    QCOMPARE(files.fetch(*root, size, url, true), Ed3kMediaFiles::Fetch::Started);
    QTRY_VERIFY_WITH_TIMEOUT(!files.held(*root, size).isEmpty(), 15'000);
    QCOMPARE(readFile(files.held(*root, size)), body);
    names.stop();
}

// L26: one seed file refused (another size of its root fetching) does not hold back the others
void tst_Ed3kMedia::oneFailedSeedFileLetsOthersGo()
{
    QTemporaryDir db;
    QVERIFY(db.isValid());
    Ed3kSession b;
    QVERIFY(b.start(loopback(db.path())));
    Ed3kNames names(b, db.path());
    names.setSearchEnabled(false);
    auto& files = names.mediaFiles();
    auto x = rootOf("seed file x");
    auto y = rootOf("seed file y");
    if (y < x)
        std::swap(x, y);   // x is looked at first
    QCOMPARE(files.fetch(x, 5000), Ed3kMediaFiles::Fetch::Started);   // x at another size: x's seed is refused

    Ed3kMediaSeeds seeds(names, db.path() + QStringLiteral("/seeds-test.tsv"));
    seeds.addFile(x, 4000);
    seeds.addFile(y, 3000);
    seeds.setActive(true);
    seeds.pump();
    QVERIFY(files.isFetching(y));   // was: the loop ended at x
    names.stop();
}

QTEST_MAIN(tst_Ed3kMedia)
#include "tst_Ed3kMedia.moc"
