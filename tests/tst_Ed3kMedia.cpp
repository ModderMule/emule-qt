/// @file tst_Ed3kMedia.cpp
/// @brief The media server (src/ed3k/Ed3kMediaServer, chaintube.md §5.6): node B serves a set
/// version by path over loopback HTTP, its member fetched from node A; CORS for the operator's
/// sites only (403 else, preflight with Private Network Access), 421 on a foreign Host, Range
/// 206/416, the manifest at ed3k/set, 404 for paths and versions not held, the fetch policy and
/// the follow limit (403, 429), off by default (not listening).

#include "Ed3kJoinBase.h"
#include "Ed3kMediaServer.h"
#include "Ed3kNames.h"
#include "Ed3kPlumbing.h"
#include "Ed3kSession.h"

#include <QDeadlineTimer>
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

/// "ed3kset" ‖ 0x01 ‖ SetFile{body = FileSet{title, files: [Member{root, size, path}]}}
QByteArray manifestOf(const QString& path, const QByteArray& data)
{
    QByteArray member;
    bytesField(member, 1, Ed3kNames::toBytes(rootOf(data).bytes));
    varint(member, 2 << 3 | 0);
    varint(member, std::uint64_t(data.size()));
    bytesField(member, 3, path.toUtf8());
    QByteArray set;
    bytesField(set, 1, "video");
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
    std::optional<::ed3k::Root> share(const QByteArray& data) { return shareBlob(data, QStringLiteral("master.m3u8"), std::nullopt); }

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

} // namespace

class tst_Ed3kMedia : public QObject {
    Q_OBJECT

private slots:
    void originsOfTheOperator();
    void typesFromFirstBytes();
    void offByDefault();
    void aPinnedSetIsServedByPath();
    void fetchPolicyAndFollowLimit();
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

QTEST_MAIN(tst_Ed3kMedia)
#include "tst_Ed3kMedia.moc"
