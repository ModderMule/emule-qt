/// @file tst_Ed3kAliasHelpers.cpp
/// @brief An ed3k download joins the torrent, Usenet post and hoster links of the sets that
/// list its root (src/ed3k/Ed3kAliasHelpers): the set is found by a member search in Kad, its
/// manifest (and article list) fetched over ed3k, the other network fetches that file only,
/// and the download finishes with bytes judged under its root. Loopback only: A publishes the
/// set, C is the Kad node between, B downloads; libtorrent, a fake news server and a fake
/// resolver are the other networks. Nobody has the file on ed3k: the whole file is hashed.

#include "Ed3kAliasHelpers.h"
#include "Ed3kDownloads.h"
#include "Ed3kSession.h"

#include "BtSession.h"
#include "archive/ArchiveVolumeWriter.h"
#include "FakeNntpServer.h"
#include "decode/YencDecoder.h"
#include "prefs/Preferences.h"

#include <libtorrent/create_torrent.hpp>
#include <libtorrent/load_torrent.hpp>

#include <QBitArray>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include <cstring>
#include <memory>

namespace lt = libtorrent;
using namespace eMule;
using namespace eMule::ed3k;

namespace {

constexpr int kTimeoutMs = 180'000;
const QString kMovie = QStringLiteral("some.long.movie.2026.bin");

QByteArray payload(std::uint64_t size, int seed)
{
    QByteArray data(qsizetype(size), Qt::Uninitialized);
    for (qsizetype i = 0; i < data.size(); ++i)
        data[i] = char((i * 13 + (i >> 7) * 3 + (i >> 18) * 7 + seed * 29) & 0xFF);
    return data;
}

QByteArray md5(const QByteArray& data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Md5);
}

struct Hashed {
    ::ed3k::Root root;
    ::ed3k::Bytes values;
};

Hashed hashOf(const QByteArray& data)
{
    ::ed3k::Hasher h;
    (void)h.update({reinterpret_cast<const std::byte*>(data.constData()), std::size_t(data.size())});
    auto done = h.finish();
    if (!done)
        return {};
    const auto blob = done->hashes.bytes();
    return Hashed{done->root, ::ed3k::Bytes(blob.begin(), blob.end())};
}

QByteArray bytesOf(const ::ed3k::Root& r)
{
    return QByteArray(reinterpret_cast<const char*>(r.bytes.data()), 32);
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

// -- protobuf, just enough for a manifest and an article list -------------------

QByteArray varint(std::uint64_t v)
{
    QByteArray out;
    do {
        std::uint8_t b = v & 0x7F;
        v >>= 7;
        if (v)
            b |= 0x80;
        out.append(char(b));
    } while (v);
    return out;
}

QByteArray field(std::uint32_t number, const QByteArray& bytes)
{
    return varint((std::uint64_t(number) << 3) | 2) + varint(std::uint64_t(bytes.size())) + bytes;
}

QByteArray field(std::uint32_t number, std::uint64_t v)
{
    return varint(std::uint64_t(number) << 3) + varint(v);
}

struct Member {
    QByteArray data;
    QString name;
    QStringList links;
};

/// "ed3kset" ‖ 0x01 ‖ SetFile{body}: members, then @p extra (torrent 9 / usenet 10)
QByteArray manifest(const QString& title, const std::vector<Member>& members, const QByteArray& extra)
{
    QByteArray body = field(1, title.toUtf8());
    for (const Member& m : members) {
        QByteArray member = field(1, bytesOf(hashOf(m.data).root)) + field(2, std::uint64_t(m.data.size())) + field(3, m.name.toUtf8());
        for (const QString& l : m.links)
            member += field(11, l.toUtf8());
        body += field(3, member);
    }
    body += extra;
    return QByteArray("ed3kset\x01", 8) + field(1, body);
}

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

::ed3k::Node nodeOf(const Ed3kSession& s)
{
    return ::ed3k::Node{*s.nodeId(), ::ed3k::Address::v4(127, 0, 0, 1, s.udpPort())};
}

bt::BtSettings btSettings(const QString& dir)
{
    bt::BtSettings s;
    s.listenPort = 0;
    s.bindAddresses = {QStringLiteral("127.0.0.1")};
    s.dht = false;
    s.lsd = false;
    s.seedRatioPercent = 0;
    s.stateDir = dir + QStringLiteral("/BT");
    s.downloadDir = dir + QStringLiteral("/Incoming");
    s.userAgent = QStringLiteral("eMuleQt-test/0.0.0");
    return s;
}

/// A publishes sets and serves blobs over ed3k, B downloads, C is the Kad node between.
struct World {
    QTemporaryDir da, db, dc;
    Ed3kSession a, b, c;
    std::unique_ptr<Ed3kDownloads> downloads;
    std::unique_ptr<Ed3kAliasHelpers> helpers;
    std::map<::ed3k::Root, QByteArray> blobs;   ///< what A serves
    QMetaObject::Connection serving;

    bool up()
    {
        if (!da.isValid() || !db.isValid() || !dc.isValid())
            return false;
        if (!c.start(loopback(dc.path())) || !a.start(loopback(da.path())) || !b.start(loopback(db.path())))
            return false;
        const auto cNode = nodeOf(c);
        for (Ed3kSession* s : {&a, &b})
            s->post([cNode](::ed3k::Engine& e, ::ed3k::Now now) { (void)e.bootstrap(now, std::span<const ::ed3k::Node>{&cNode, 1}); });
        if (!QTest::qWaitFor([&] { return a.contactCount() > 0 && b.contactCount() > 0; }, 20000))
            return false;
        downloads = std::make_unique<Ed3kDownloads>(b, db.path());
        downloads->setSearchEnabled(false);   // nobody has the file on ed3k
        downloads->setDirs(QDir(db.path()).filePath(QStringLiteral("temp")), QDir(db.path()).filePath(QStringLiteral("incoming")));
        downloads->start();
        helpers = std::make_unique<Ed3kAliasHelpers>(b, *downloads, db.path(), hiddenDir());
        helpers->setDelays(1500, 0);   // a lookup again soon: the records may come later
        helpers->start();
        serving = QObject::connect(&a, &Ed3kSession::eventPolled, &a, [this](const ::ed3k::Event& ev, bool* handled) {
            namespace event = ::ed3k::event;
            if (const auto* r = std::get_if<event::FileRequested>(&ev); r && blobs.contains(r->root)) {
                (void)a.engine()->queueSet(a.now(), r->node, 0, 0);
                *handled = true;
            } else if (const auto* w = std::get_if<event::WantBlock>(&ev); w && blobs.contains(w->root)) {
                const QByteArray& data = blobs[w->root];
                auto buf = ::ed3k::Buffer::alloc(w->len);
                if (buf && w->offset + w->len <= std::uint64_t(data.size())) {
                    std::memcpy(buf->bytes().data(), data.constData() + w->offset, w->len);
                    (void)a.engine()->blockProvide(a.now(), w->id, std::move(*buf));
                } else {
                    (void)a.engine()->blockFail(a.now(), w->id);
                }
                *handled = true;
            }
        });
        return true;
    }

    [[nodiscard]] QString hiddenDir() const { return QDir(db.path()).filePath(QStringLiteral("temp/ed3k-helpers")); }

    /// A shares @p data over ed3k (SOURCE record); its root.
    ::ed3k::Root share(const QByteArray& data, const std::string& name)
    {
        const Hashed h = hashOf(data);
        blobs[h.root] = data;
        a.post([root = h.root, size = std::uint64_t(data.size()), values = h.values, name](::ed3k::Engine& e, ::ed3k::Now now) {
            (void)e.fileOpen(now, ::ed3k::SharedFile{root, size, name, std::nullopt, std::nullopt, ::ed3k::Have::complete(), std::span{values}});
            (void)e.publish(now, ::ed3k::FileInfo{root, size, name, std::nullopt, 1, 0, 0, 0, 0, 0}, ::ed3k::Publish::Source);
        });
        return h.root;
    }

    /// A holds @p data with no piece (MEMBER records go out only for members the publisher
    /// shares, file-set.md §6), so it serves no byte of it; no SOURCE record.
    void member(const QByteArray& data, const std::string& name)
    {
        const Hashed h = hashOf(data);
        const std::size_t pieces = std::size_t((data.size() + (4 << 20) - 1) / (4 << 20));
        a.post([root = h.root, size = std::uint64_t(data.size()), values = h.values, name, pieces](::ed3k::Engine& e, ::ed3k::Now now) {
            (void)e.fileOpen(now, ::ed3k::SharedFile{root, size, name, std::nullopt, std::nullopt,
                                                     ::ed3k::Have::pieces(std::vector<std::uint8_t>((pieces + 7) / 8, 0)), std::span{values}});
        });
    }

    /// A shares the manifest @p file and publishes the set: MEMBER records of its files.
    bool publishSet(const QByteArray& file)
    {
        const ::ed3k::Root root = share(file, "set.ed3kset");
        bool ok = false;
        a.post([file, root, &ok](::ed3k::Engine& e, ::ed3k::Now now) {
            ok = e.setPublish(now, std::span{reinterpret_cast<const std::byte*>(file.constData()), std::size_t(file.size())}, root,
                              "set.ed3kset").has_value();
        });
        a.pump();
        return QTest::qWaitFor([&] { return ok; }, 5000);
    }

    /// B downloads @p data as a plain ed3k download.
    bool download(const QByteArray& data)
    {
        return downloads->add(Ed3kDownloadSpec{.root = hashOf(data).root, .size = std::uint64_t(data.size()), .name = kMovie}).has_value();
    }

    ~World()
    {
        helpers.reset();
        if (downloads)
            downloads->stop();
        downloads.reset();
        QObject::disconnect(serving);
    }
};

/// A resolver whose links are files it has: open() writes them in two steps.
class FakeResolver : public Ed3kResolver {
public:
    QHash<QString, QByteArray> files;   ///< link → its file
    QStringList opened;

    bool available() const override { return true; }
    QString unavailableReason() const override { return {}; }
    QString description() const override { return QStringLiteral("fake"); }
    TaskId match(const QString&) override { return 0; }
    TaskId check(const QString&, const std::optional<ResolverAccount>&) override { return 0; }
    TaskId expand(const QString&) override { return 0; }
    TaskId openContainer(const QString&) override { return 0; }
    TaskId accountCheck(const QString&, const ResolverAccount&) override { return 0; }
    TaskId sites(const QString&) override { return 0; }
    TaskId setSolverAccounts(const QList<SolverAccount>&) override { return 0; }
    TaskId solveTest(const QString&, const QString&, const QByteArray&) override { return 0; }
    void answerPuzzle(std::uint64_t, const QString&) override {}
    void cancel(TaskId) override {}
    void setAskPuzzles(bool) override {}
    void setProxy(const QString&) override {}
    TaskId open(const QString& url, const std::optional<ResolverAccount>&, const QString& dir, std::uint64_t) override
    {
        opened << url;
        const TaskId task = ++m_next;
        QTimer::singleShot(50, this, [this, task, url, dir] {
            ResolverEvent ev;
            if (!files.contains(url)) {
                ev.kind = ResolverEvent::Kind::Failed;
                ev.code = QStringLiteral("unavailable");
                emit taskEvent(task, ev);
                return;
            }
            const QByteArray data = files.value(url);
            const QString path = QDir(dir).filePath(QStringLiteral("movie.bin"));
            const qsizetype half = data.size() / 2;
            (void)writeFile(path, data.left(half));
            ev.kind = ResolverEvent::Kind::Progress;
            ev.path = path;
            ev.bytes = std::uint64_t(half);
            ev.total = std::uint64_t(data.size());
            emit taskEvent(task, ev);
            QTimer::singleShot(50, this, [this, task, path, data] {
                (void)writeFile(path, data);
                ResolverEvent done;
                done.kind = ResolverEvent::Kind::Done;
                done.path = path;
                done.size = std::uint64_t(data.size());
                emit taskEvent(task, done);
            });
        });
        return task;
    }

private:
    TaskId m_next = 0;
};

/// One yEnc article of @p whole, parts of @p partSize.
QByteArray article(const QByteArray& whole, int part, int parts, int partSize, const QString& name)
{
    const int offset = (part - 1) * partSize;
    const QByteArray bytes = whole.mid(offset, partSize);
    QByteArray out = QStringLiteral("=ybegin part=%1 total=%2 line=128 size=%3 name=%4\n").arg(part).arg(parts).arg(whole.size()).arg(name).toLatin1();
    out += QStringLiteral("=ypart begin=%1 end=%2\n").arg(offset + 1).arg(offset + bytes.size()).toLatin1();
    QByteArray line;
    for (const char raw : bytes) {
        const auto enc = quint8(quint8(raw) + 42);
        if (enc == 0x00 || enc == 0x0A || enc == 0x0D || enc == '=') {
            line.append('=');
            line.append(char(quint8(enc + 64)));
        } else {
            line.append(char(enc));
        }
        if (line.size() >= 128) {
            out += line + '\n';
            line.clear();
        }
    }
    if (!line.isEmpty())
        out += line + '\n';
    out += QStringLiteral("=yend size=%1 part=%2 pcrc32=%3").arg(bytes.size()).arg(part)
               .arg(usenet::yencCrc32(0, bytes), 8, 16, QLatin1Char('0')).toLatin1();
    return out;
}

} // namespace

class tst_Ed3kAliasHelpers : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void manifestReadsTheOtherNetworks();
    void aTorrentOfTheSetFeedsThatFileOnly();
    void aUsenetPostOfTheSetFeedsThatFileOnly();
    void hosterLinksOfTheSetOnlyAtPremiumHosters();
    void packedUnpacksTheMemberFromSplitVolumes();
    void sourceLinksOfTheFileFeedIt();
    void anArchiveAtPremiumHostersFeedsTheFile();

private:
    QTemporaryDir m_dir;
    int m_serial = 0;
};

void tst_Ed3kAliasHelpers::initTestCase()
{
    QVERIFY(m_dir.isValid());
    thePrefs.load(m_dir.filePath(QStringLiteral("prefs.yaml")));
    thePrefs.setConfigDir(m_dir.path());
}

void tst_Ed3kAliasHelpers::manifestReadsTheOtherNetworks()
{
    const QByteArray btih(20, char(7));
    const QByteArray list = QByteArray("ed3knzb\x01", 8) + field(1, field(1, QByteArray("a.bin")) + field(2, std::uint64_t(5))
                                                                    + field(3, QByteArray("p1@x")) + field(3, QByteArray("p2@x")));
    const Hashed listHash = hashOf(list);
    const QByteArray file = manifest(QStringLiteral("t"), {{QByteArray(5, 'a'), QStringLiteral("a.bin"), {QStringLiteral("https://h.example/1")}}},
                                     field(9, field(1, btih)) + field(10, field(1, QByteArray(32, char(1))) + field(2, bytesOf(listHash.root))
                                                                           + field(3, std::uint64_t(list.size()))));
    const auto m = Ed3kSetManifest::parse(file);
    QVERIFY(m);
    QVERIFY(m->torrent);
    QCOMPARE(m->torrent->btih, btih);
    QVERIFY(m->usenet);
    QCOMPARE(m->usenet->list, listHash.root);
    QCOMPARE(m->usenet->listSize, std::uint32_t(list.size()));
    QCOMPARE(m->files.size(), std::size_t(1));
    QCOMPARE(m->files[0].links, QStringList{QStringLiteral("https://h.example/1")});
    const auto posts = parseEd3kArticleList(list);
    QVERIFY(posts);
    QCOMPARE(posts->size(), std::size_t(1));
    QCOMPARE((*posts)[0].ids, (QStringList{QStringLiteral("p1@x"), QStringLiteral("p2@x")}));
    QCOMPARE((*posts)[0].size, std::uint64_t(5));
    // a torrent field without an infohash: a plain set (torrent.md §3)
    QVERIFY(!Ed3kSetManifest::parse(manifest(QStringLiteral("t"), {}, field(9, field(4, std::uint64_t(3)))))->torrent);
}

void tst_Ed3kAliasHelpers::aTorrentOfTheSetFeedsThatFileOnly()
{
    World w;
    QVERIFY(w.up());
    // a torrent of a readme (3 pieces of its own) and the movie, seeded
    const QByteArray readme(3 * 64 * 1024 + 4567, 'r');
    const QByteArray movie = payload(9 * 64 * 1024 + 1234, 1);
    const QString seedDir = m_dir.filePath(QStringLiteral("seed-%1").arg(++m_serial));
    const QString rel = seedDir + QStringLiteral("/Release");
    QVERIFY(QDir().mkpath(rel));
    QVERIFY(writeFile(rel + QStringLiteral("/a readme.txt"), readme));
    QVERIFY(writeFile(rel + QLatin1Char('/') + kMovie, movie));
    lt::create_torrent t(lt::list_files(rel.toStdString()), 64 * 1024, lt::create_torrent::v1_only);
    lt::set_piece_hashes(t, seedDir.toStdString());
    const std::vector<char> buf = t.generate_buf();
    const QByteArray torrent(buf.data(), qsizetype(buf.size()));
    const auto ti = lt::load_torrent_buffer(lt::span<char const>(torrent.constData(), torrent.size())).ti;
    const auto v1 = ti->info_hashes().v1;
    const QByteArray btih(v1.data(), int(v1.size()));
    bt::BtSession seeder, leech;
    seeder.start(btSettings(seedDir));
    const auto added = seeder.addTorrentFile(torrent, seedDir);
    QCOMPARE(added.outcome, bt::BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(seeder.torrent(added.id) && seeder.torrent(added.id)->state == bt::BtState::Seeding
                                 && seeder.status().listenPort > 0, 30000);
    // the set lists the torrent's files in its order (torrent.md §2): libtorrent's, not ours
    const auto layout = seeder.layout(added.id);
    QVERIFY(layout && layout->files.size() == 2);
    std::vector<Member> members;
    int movieAt = -1;
    std::uint64_t readmeFrom = 0;
    for (const auto& f : layout->files) {
        const bool isMovie = f.path.endsWith(kMovie);
        if (isMovie)
            movieAt = int(members.size());
        else
            readmeFrom = std::uint64_t(f.offset);
        members.push_back(isMovie ? Member{movie, kMovie, {}} : Member{readme, QStringLiteral("a readme.txt"), {}});
    }
    // pieces wholly inside the readme
    const std::uint64_t pl = std::uint64_t(layout->pieceLength);
    const int readmeFirst = int((readmeFrom + pl - 1) / pl);
    const int readmeLast = int((readmeFrom + std::uint64_t(readme.size())) / pl) - 1;
    QVERIFY(readmeLast >= readmeFirst);
    const quint16 port = quint16(seeder.status().listenPort);
    leech.start(btSettings(m_dir.filePath(QStringLiteral("leech-%1").arg(++m_serial))));

    // the set: the torrent's files in its order (torrent.md §2), the infohash
    w.member(readme, "a readme.txt");
    w.member(movie, kMovie.toStdString());
    QVERIFY(w.publishSet(manifest(QStringLiteral("Release"), members, field(9, field(1, btih)))));
    QPointer<BtCandidateFeed> opened;
    Ed3kAliasHelpers::Helper seen;
    w.helpers->setOpenFeed([&](const Ed3kAliasHelpers::Helper& h, const QString& dir) -> std::unique_ptr<Ed3kCandidateFeed> {
        if (h.network != Ed3kAliasHelpers::Network::Torrent)
            return nullptr;
        seen = h;
        // the infohash of the set, the seeder told by hand (no DHT here)
        const QByteArray magnet = QByteArray("magnet:?xt=urn:btih:") + h.torrent.btih.toHex() + "&x.pe=127.0.0.1:" + QByteArray::number(port);
        auto feed = std::make_unique<BtCandidateFeed>(leech, [magnet](const auto& done) { done(magnet); }, h.size, h.name, dir, h.member);
        opened = feed.get();
        return feed;
    });
    w.helpers->setAllowed([](Ed3kAliasHelpers::Network, ::ed3k::KeyKind) { return true; });
    w.helpers->setAskFiles(true);
    QSignalSpy asked(w.helpers.get(), &Ed3kAliasHelpers::askFiles);
    QSignalSpy done(w.downloads.get(), &Ed3kDownloads::completed);
    QVERIFY(w.download(movie));
    const auto root = hashOf(movie).root;
    QTRY_VERIFY_WITH_TIMEOUT(w.helpers->serves(root), 60000);
    QCOMPARE(seen.member, movieAt);
    QCOMPARE(seen.torrent.btih, btih);
    // the readme's own pieces are never fetched: that file only
    bool readmeHad = false;
    int polled = 0;
    QTimer watch;
    QObject::connect(&watch, &QTimer::timeout, [&] {
        if (!opened)
            return;
        const QBitArray have = leech.havePieces(opened->torrentId());
        if (have.size() <= readmeLast)
            return;
        ++polled;
        for (int p = readmeFirst; p <= readmeLast; ++p)
            readmeHad = readmeHad || have.testBit(p);
    });
    watch.start(50);
    QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), kTimeoutMs);
    watch.stop();
    QCOMPARE(md5(readFile(done.first().at(1).toString())), md5(movie));
    QVERIFY(w.helpers->bytesOf(root) > 0);
    QVERIFY(polled > 0);
    QVERIFY(!readmeHad);
    // the extended option: asked once about the readme
    QCOMPARE(asked.count(), 1);
    const auto files = asked.first().at(5).value<std::vector<Ed3kSetEntry>>();
    QCOMPARE(files.size(), std::size_t(2));
    // complete: the job and its hidden torrent are gone
    QTRY_VERIFY_WITH_TIMEOUT(!w.helpers->serves(root), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!opened, 10000);
    w.helpers.reset();
    leech.stop();
    seeder.stop();
}

void tst_Ed3kAliasHelpers::aUsenetPostOfTheSetFeedsThatFileOnly()
{
    World w;
    QVERIFY(w.up());
    constexpr int kPart = 100 * 1024;
    const QByteArray movie = payload(7 * kPart + 4321, 2);
    const QByteArray par2 = payload(2 * kPart, 3);
    testing::FakeNntpServer news;
    const quint16 port = news.start();
    QVERIFY(port != 0);
    const auto post = [&](const QByteArray& data, const QString& name, const QString& tag) {
        const int parts = int((data.size() + kPart - 1) / kPart);
        QStringList ids;
        for (int p = 1; p <= parts; ++p) {
            ids << QStringLiteral("%1.%2@test").arg(tag).arg(p);
            news.addArticle(ids.last(), article(data, p, parts, kPart, name));
        }
        QByteArray out = field(1, name.toUtf8()) + field(2, std::uint64_t(data.size()));
        for (const QString& id : ids)
            out += field(3, id.toUtf8());
        return out;
    };
    // the article list in the post's order; the set lists the same files (usenet.md §3)
    const QByteArray list = QByteArray("ed3knzb\x01", 8) + field(1, post(par2, QStringLiteral("a.par2"), QStringLiteral("par")))
                          + field(1, post(movie, kMovie, QStringLiteral("mov")));
    const ::ed3k::Root listRoot = w.share(list, "post.ed3knzb");
    w.member(par2, "a.par2");
    w.member(movie, kMovie.toStdString());
    QVERIFY(w.publishSet(manifest(QString(), {{par2, QStringLiteral("a.par2"), {}}, {movie, kMovie, {}}},
                                  field(10, field(1, QByteArray(32, char(9))) + field(2, bytesOf(listRoot))
                                                + field(3, std::uint64_t(list.size()))))));
    NewsServer server;
    server.name = QStringLiteral("fake");
    server.host = QStringLiteral("127.0.0.1");
    server.port = port;
    server.tlsMode = NntpTlsMode::None;
    server.user = QStringLiteral("testuser");
    server.pass = QStringLiteral("testpass");
    server.maxConnections = 2;
    w.helpers->setOpenFeed([&](const Ed3kAliasHelpers::Helper& h, const QString& dir) -> std::unique_ptr<Ed3kCandidateFeed> {
        if (h.network != Ed3kAliasHelpers::Network::Usenet)
            return nullptr;
        return std::make_unique<UsenetHelperFeed>(QList<NewsServer>{server}, QNetworkProxy(QNetworkProxy::NoProxy), h.name, h.size,
                                                  h.post.ids, dir);
    });
    w.helpers->setAllowed([](Ed3kAliasHelpers::Network, ::ed3k::KeyKind) { return true; });
    QSignalSpy done(w.downloads.get(), &Ed3kDownloads::completed);
    QVERIFY(w.download(movie));
    const auto root = hashOf(movie).root;
    QTRY_VERIFY_WITH_TIMEOUT(w.helpers->helperOf(root, Ed3kAliasHelpers::Network::Usenet).has_value(), 60000);
    QCOMPARE(w.helpers->helperOf(root, Ed3kAliasHelpers::Network::Usenet)->post.ids.size(), qsizetype(8));
    QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), kTimeoutMs);
    QCOMPARE(md5(readFile(done.first().at(1).toString())), md5(movie));
    // only the movie's articles were asked
    const QStringList asked = news.receivedCommands();
    QVERIFY(std::ranges::any_of(asked, [](const QString& c) { return c.contains(QStringLiteral("mov.1@test")); }));
    QVERIFY(std::ranges::none_of(asked, [](const QString& c) { return c.contains(QStringLiteral("par.")); }));
}

void tst_Ed3kAliasHelpers::hosterLinksOfTheSetOnlyAtPremiumHosters()
{
    World w;
    QVERIFY(w.up());
    const QByteArray movie = payload(5 * 256 * 1024 + 99, 4);
    const QString free = QStringLiteral("https://free.example/f/1");
    const QString premium = QStringLiteral("https://premium.example/f/2");
    FakeResolver resolver;
    resolver.files[free] = movie;
    resolver.files[premium] = movie;
    w.member(movie, kMovie.toStdString());
    QVERIFY(w.publishSet(manifest(QStringLiteral("links"), {{movie, kMovie, {free, premium}}}, {})));
    // what the daemon's gate does with ed3kJoinPremiumHostersOnly: a premium account's hosters only
    w.helpers->setHosterGate([](const QString& link) { return QUrl(link).host() == QStringLiteral("premium.example"); });
    w.helpers->setOpenFeed([&](const Ed3kAliasHelpers::Helper& h, const QString& dir) -> std::unique_ptr<Ed3kCandidateFeed> {
        if (h.network != Ed3kAliasHelpers::Network::Hoster)
            return nullptr;
        return std::make_unique<HosterHelperFeed>(resolver, h.links, HosterHelperFeed::Login{}, h.size, dir);
    });
    w.helpers->setAllowed([](Ed3kAliasHelpers::Network, ::ed3k::KeyKind) { return true; });
    QSignalSpy done(w.downloads.get(), &Ed3kDownloads::completed);
    QVERIFY(w.download(movie));
    const auto root = hashOf(movie).root;
    QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), kTimeoutMs);
    QCOMPARE(md5(readFile(done.first().at(1).toString())), md5(movie));
    QCOMPARE(resolver.opened, QStringList{premium});
    QVERIFY(w.helpers->bytesOf(root) > 0 || !w.helpers->serves(root));
    // no task of a helper is left once it is done
    QVERIFY(!HosterHelperFeed::ownsTask(1));
}

void tst_Ed3kAliasHelpers::packedUnpacksTheMemberFromSplitVolumes()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QByteArray movie = payload(3 * 256 * 1024 + 77, 5);
    const QString in = dir.filePath(kMovie);
    QVERIFY(writeFile(in, movie));
    QDir().mkpath(dir.filePath(QStringLiteral("vol")));
    ArchiveVolumeWriter::Options o;
    o.dir = dir.filePath(QStringLiteral("vol"));
    o.baseName = kMovie;
    o.partBytes = 300 * 1024;
    const auto r = ArchiveVolumeWriter::writeZip({{in, kMovie}}, o);
    QVERIFY2(r.ok(), qPrintable(r.error));
    QVERIFY(r.volumes.size() > 1);
    QStringList volumes;
    for (const auto& v : r.volumes)
        volumes << v.path;
    const QString out = dir.filePath(QStringLiteral("out"));
    // by name, and by size alone
    QCOMPARE(PackedHosterFeed::unpack(volumes, kMovie, {}, std::uint64_t(movie.size()), out), QString());
    QCOMPARE(md5(readFile(out)), md5(movie));
    QCOMPARE(PackedHosterFeed::unpack(volumes, {}, {}, std::uint64_t(movie.size()), out), QString());
    QCOMPARE(md5(readFile(out)), md5(movie));
    // no member of that size: nothing left behind
    QVERIFY(!PackedHosterFeed::unpack(volumes, {}, {}, std::uint64_t(movie.size()) + 1, out).isEmpty());
    QVERIFY(!QFileInfo::exists(out));
}

void tst_Ed3kAliasHelpers::sourceLinksOfTheFileFeedIt()
{
    World w;
    QVERIFY(w.up());
    const QByteArray movie = payload(4 * 256 * 1024 + 5, 6);
    const QString free = QStringLiteral("https://free.example/f/9");
    const QString premium = QStringLiteral("https://premium.example/f/9");
    FakeResolver resolver;
    resolver.files[free] = movie;
    resolver.files[premium] = movie;
    w.helpers->setHosterGate([](const QString& link) { return QUrl(link).host() == QStringLiteral("premium.example"); });
    w.helpers->setOpenFeed([&](const Ed3kAliasHelpers::Helper& h, const QString& dir) -> std::unique_ptr<Ed3kCandidateFeed> {
        if (h.network != Ed3kAliasHelpers::Network::Hoster || !h.volumes.empty())
            return nullptr;
        return std::make_unique<HosterHelperFeed>(resolver, h.links, HosterHelperFeed::Login{}, h.size, dir);
    });
    w.helpers->setAllowed([](Ed3kAliasHelpers::Network, ::ed3k::KeyKind) { return true; });
    QSignalSpy done(w.downloads.get(), &Ed3kDownloads::completed);
    QVERIFY(w.download(movie));
    const auto root = hashOf(movie).root;
    // what a source lookup's answer carries (Ed3kJoinBase::sourceLinksFound)
    emit w.downloads->sourceLinksFound(root, {free, premium});
    QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), kTimeoutMs);
    QCOMPARE(md5(readFile(done.first().at(1).toString())), md5(movie));
    QCOMPARE(resolver.opened, QStringList{premium});
}

void tst_Ed3kAliasHelpers::anArchiveAtPremiumHostersFeedsTheFile()
{
    World w;
    QVERIFY(w.up());
    QTemporaryDir pack;
    QVERIFY(pack.isValid());
    const QByteArray movie = payload(6 * 256 * 1024 + 321, 7);
    const QString in = pack.filePath(kMovie);
    QVERIFY(writeFile(in, movie));
    ArchiveVolumeWriter::Options o;
    o.dir = pack.path();
    o.baseName = QStringLiteral("packed");
    o.partBytes = 700 * 1024;
    const auto r = ArchiveVolumeWriter::writeZip({{in, kMovie}}, o);
    QVERIFY2(r.ok(), qPrintable(r.error));
    QVERIFY(r.volumes.size() >= 2);
    // the packer: the volumes at hosters (a free one only for the first), their manifest, PACKED
    FakeResolver resolver;
    std::vector<Member> members;
    for (std::size_t i = 0; i < r.volumes.size(); ++i) {
        const QByteArray data = readFile(r.volumes[i].path);
        const QString name = QFileInfo(r.volumes[i].path).fileName();
        const QString premium = QStringLiteral("https://premium.example/v/%1").arg(i);
        const QString free = QStringLiteral("https://free.example/v/%1").arg(i);
        resolver.files[premium] = data;
        resolver.files[free] = data;
        members.push_back(Member{data, name, i == 0 ? QStringList{free, premium} : QStringList{premium}});
    }
    const QByteArray volumes = manifest(QStringLiteral("packed"), members, {});
    const auto movieRoot = w.share(movie, kMovie.toStdString());
    const auto manifestRoot = w.share(volumes, "packed.volumes");
    bool owned = false;
    std::vector<std::uint32_t> idx(r.volumes.size());
    for (std::uint32_t i = 0; i < idx.size(); ++i)
        idx[i] = i;
    QTRY_VERIFY_WITH_TIMEOUT(([&] {
        w.a.post([&](::ed3k::Engine& e, ::ed3k::Now now) {
            owned = e.packedOwn(now, movieRoot, std::uint64_t(movie.size()),
                                std::span{reinterpret_cast<const std::byte*>(volumes.constData()), std::size_t(volumes.size())}, idx,
                                kMovie.toStdString(), "", "packed.volumes").has_value();
        });
        w.a.pump();
        return owned;
    }()), 10000);
    Q_UNUSED(manifestRoot)
    w.helpers->setHosterGate([](const QString& link) { return QUrl(link).host() == QStringLiteral("premium.example"); });
    w.helpers->setOpenFeed([&](const Ed3kAliasHelpers::Helper& h, const QString& dir) -> std::unique_ptr<Ed3kCandidateFeed> {
        if (h.network != Ed3kAliasHelpers::Network::Hoster || h.volumes.empty())
            return nullptr;
        return std::make_unique<PackedHosterFeed>(resolver, h.volumes, HosterHelperFeed::Login{}, h.size, h.entry, h.password, dir);
    });
    w.helpers->setAllowed([](Ed3kAliasHelpers::Network, ::ed3k::KeyKind) { return true; });
    QSignalSpy done(w.downloads.get(), &Ed3kDownloads::completed);
    QVERIFY(w.download(movie));
    QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), kTimeoutMs);
    QCOMPARE(md5(readFile(done.first().at(1).toString())), md5(movie));
    QVERIFY(w.helpers->packedLookups() > 0);
    // every volume from the premium hoster, none from the free one
    QCOMPARE(resolver.opened.size(), qsizetype(r.volumes.size()));
    QVERIFY(std::ranges::all_of(resolver.opened, [](const QString& l) { return l.contains(QStringLiteral("premium.example")); }));
}

QTEST_MAIN(tst_Ed3kAliasHelpers)
#include "tst_Ed3kAliasHelpers.moc"
