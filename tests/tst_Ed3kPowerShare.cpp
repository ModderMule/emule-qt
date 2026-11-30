/// @file tst_Ed3kPowerShare.cpp
/// @brief PowerShare on ed3k (Ed3kPowerShare, Ed3kShared, packmule's lane), real nodes on
/// loopback: the sources of a shared root counted over Kad, requesters and uploaded bytes of
/// shared files, and a PowerShare file's requester ranked ahead of one waiting longer.

#include "Ed3kJoinBase.h"
#include "Ed3kPowerShare.h"
#include "Ed3kSession.h"
#include "Ed3kShared.h"
#include "Ed3kUploads.h"

#include "app/AppContext.h"

#include <QDir>
#include <QFile>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <optional>

using namespace eMule;
using namespace eMule::ed3k;

namespace {

constexpr std::uint64_t kBlock = 256 * 1024;

QByteArray payload(int size, int seed = 0)
{
    QByteArray data(size, Qt::Uninitialized);
    for (int i = 0; i < size; ++i)
        data[i] = char((i * 13 + (i >> 7) * 3 + seed * 29) & 0xFF);
    return data;
}

bool writeFile(const QString& path, const QByteArray& data)
{
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
}

class FakeSource final : public SharedFileSource {
public:
    std::vector<SharedEntry> entries;
    std::vector<SharedEntry> files() const override { return entries; }
    std::optional<SharedEntry> find(const QByteArray& md4) const override
    {
        for (const auto& e : entries)
            if (e.md4 == md4)
                return e;
        return std::nullopt;
    }
};

/// A downloader: fetches a root into memory over the base's download path.
class Fetcher final : public Ed3kJoinBase {
public:
    QByteArray got;

    Fetcher(Ed3kSession& s, const QString& dir) : Ed3kJoinBase(s, dir, QStringLiteral("fetch"), nullptr) {}
    void start() override { beginStart(); }
    void stop() override { closeAll(); }
    bool fetch(const ::ed3k::Root& root, std::uint64_t size, const ::ed3k::Source& from)
    {
        if (!fetchBlob(root, size, QStringLiteral("t"), 0))
            return false;
        addSource(root, from);
        return true;
    }

protected:
    std::vector<std::uint64_t> wantedBlocks(const Download&) const override { return {}; }
    void onFileBlock(const Download&, const ::ed3k::event::Block&) override {}
    void onBlobFetched(const QString&, int, const ::ed3k::Root&, const QByteArray& data) override { got = data; }
    std::optional<FileRead> sharedRead(const Shared&, std::uint64_t, std::uint32_t) const override { return std::nullopt; }
    bool hasOwner(const QString&) const override { return false; }
    void saveOwner(const QString&) override {}
};

Ed3kSettings loopback(const QString& dir)
{
    Ed3kSettings s;
    s.configDir = dir;
    s.udpPort = 0;
    s.bindAddress = QHostAddress::LocalHost;
    s.network = QStringLiteral("ed3k test");
    s.forceOpen = true;
    return s;
}

::ed3k::Source sourceOf(const Ed3kSession& s)
{
    return ::ed3k::Source{*s.nodeId(), false, ::ed3k::Address::v4(127, 0, 0, 1, s.udpPort()), std::nullopt, {}};
}

} // namespace

class tst_Ed3kPowerShare : public QObject {
    Q_OBJECT

private slots:
    void sourcesAreCountedByRoot();
    void requestersAndUploadedBytes();
    void aPowerShareFileIsServedFirst();
};

void tst_Ed3kPowerShare::sourcesAreCountedByRoot()
{
    const auto restore = qScopeGuard([] { theApp.ed3kConnected = {}; });
    const QByteArray data = payload(int(kBlock + 77), 3);
    QTemporaryDir da, db, dc;
    QVERIFY(da.isValid() && db.isValid() && dc.isValid());
    const QString pathA = QDir(da.path()).filePath(QStringLiteral("rare.bin"));
    const QString pathC = QDir(dc.path()).filePath(QStringLiteral("rare.bin"));
    QVERIFY(writeFile(pathA, data) && writeFile(pathC, data));
    Ed3kSession a, b, c;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    QVERIFY(c.start(loopback(dc.path())));
    // a and c know b: their source records go there
    const ::ed3k::Node bNode{*b.nodeId(), ::ed3k::Address::v4(127, 0, 0, 1, b.udpPort())};
    int stored = 0;
    for (Ed3kSession* s : {&a, &c}) {
        s->post([&](::ed3k::Engine& e, ::ed3k::Now now) { (void)e.bootstrap(now, std::span<const ::ed3k::Node>{&bNode, 1}); });
        connect(s, &Ed3kSession::eventPolled, this, [&stored](const ::ed3k::Event& ev, bool*) {
            if (const auto* p = std::get_if<::ed3k::event::SourcesPublished>(&ev); p && p->nodes > 0)
                ++stored;
        }, Qt::DirectConnection);
    }
    QTRY_VERIFY_WITH_TIMEOUT(a.contactCount() > 0 && c.contactCount() > 0, 20000);

    const QByteArray md4(16, char(0x21));
    FakeSource srcA, srcC;
    srcA.entries.push_back(SharedEntry{md4, pathA, QStringLiteral("rare.bin"), std::uint64_t(data.size())});
    srcC.entries.push_back(SharedEntry{md4, pathC, QStringLiteral("rare.bin"), std::uint64_t(data.size())});
    Ed3kShared sharedA(a, srcA, da.path());
    Ed3kShared sharedC(c, srcC, dc.path());
    Ed3kUploads up(a);
    Ed3kPowerShare power(a, sharedA, up);
    const PowerShareEd3k side = power.side();
    QVERIFY(!side.ready(md4));   // not hashed yet
    sharedA.start();
    sharedC.start();
    QTRY_VERIFY_WITH_TIMEOUT(sharedA.rootOf(md4) && sharedC.rootOf(md4), 20000);
    QVERIFY(!side.ready(md4));   // not connected
    theApp.ed3kConnected = [] { return true; };
    QVERIFY(side.ready(md4));
    QVERIFY(!side.ready(QByteArray(16, char(0x22))));

    QTRY_VERIFY_WITH_TIMEOUT(stored >= 2, 90000);   // small network: stores are held 45 s
    bool answered = false;
    std::optional<AvailabilityLookup::Ed3kCount> count;
    const auto cancel = side.ask(md4, 0, [&](std::optional<AvailabilityLookup::Ed3kCount> n) {
        answered = true;
        count = n;
    });
    QVERIFY(cancel);
    QTRY_VERIFY_WITH_TIMEOUT(answered, 30000);
    QVERIFY(count);
    QCOMPARE(count->others, 1u);   // c; a's own record not counted
    // a file not shared: nothing to ask
    QVERIFY(!side.ask(QByteArray(16, char(0x22)), 0, [](auto) {}));
    // cancelled: no answer
    answered = false;
    const auto off = side.ask(md4, 0, [&](auto) { answered = true; });
    QVERIFY(off);
    off();
    QTest::qWait(1000);
    QVERIFY(!answered);
    sharedA.stop();
    sharedC.stop();
}

void tst_Ed3kPowerShare::requestersAndUploadedBytes()
{
    const QByteArray data = payload(int(4 * kBlock + 5), 5);
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    const QString path = QDir(da.path()).filePath(QStringLiteral("up.bin"));
    QVERIFY(writeFile(path, data));
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    FakeSource src;
    const QByteArray md4(16, char(0x31));
    src.entries.push_back(SharedEntry{md4, path, QStringLiteral("up.bin"), std::uint64_t(data.size())});
    Ed3kShared shared(a, src, da.path());
    shared.start();
    QTRY_VERIFY_WITH_TIMEOUT(shared.rootOf(md4), 20000);
    Ed3kUploads up(a);
    Ed3kPowerShare power(a, shared, up);
    bool asked = false;
    connect(&up, &Ed3kUploads::changed, this, [&] {
        for (const auto& r : power.requesters())
            asked = asked || r.hash == md4;
    });
    std::uint64_t bytes = 0;
    connect(&power, &Ed3kPowerShare::uploaded, this, [&](const QByteArray& hash, std::uint64_t n) {
        if (hash == md4)
            bytes += n;
    });
    // a root of no shared file is nobody's
    ::ed3k::Root other;
    other.bytes.fill(9);
    emit up.turnEnded(other, 1000);

    Fetcher f(b, db.path());
    f.setSearchEnabled(false);
    f.start();
    QVERIFY(f.fetch(*shared.rootOf(md4), std::uint64_t(data.size()), sourceOf(a)));
    QTRY_VERIFY_WITH_TIMEOUT(f.got == data, 30000);
    f.stop();
    QVERIFY(asked);
    const auto bytesOfRoot = shared.rootOf(md4)->bytes;
    const QByteArray root(reinterpret_cast<const char*>(bytesOfRoot.data()), qsizetype(bytesOfRoot.size()));
    QCOMPARE(power.hashOfRoot(root), md4);
    QCOMPARE(power.hashOfRoot(QByteArray(32, char(9))), QByteArray());
    QCOMPARE(power.hashOfRoot(QByteArray()), QByteArray());
    QTRY_VERIFY_WITH_TIMEOUT(bytes >= std::uint64_t(data.size()), 150000);
    shared.stop();
}

void tst_Ed3kPowerShare::aPowerShareFileIsServedFirst()
{
    const QByteArray slow = payload(int(14 * kBlock), 6);
    const QByteArray rare = payload(int(2 * kBlock), 7);
    QTemporaryDir da;
    QVERIFY(da.isValid());
    const QString slowPath = QDir(da.path()).filePath(QStringLiteral("slow.bin"));
    const QString rarePath = QDir(da.path()).filePath(QStringLiteral("rare.bin"));
    QVERIFY(writeFile(slowPath, slow) && writeFile(rarePath, rare));
    Ed3kSession a;
    QVERIFY(a.start(loopback(da.path())));
    a.setUploadSlots(2);
    a.setPowerShareSlots(75);
    a.setLimits(64 * 1024, 0);   // the holders stay for a while
    FakeSource src;
    const QByteArray slowMd4(16, char(0x41)), rareMd4(16, char(0x42));
    src.entries.push_back(SharedEntry{slowMd4, slowPath, QStringLiteral("slow.bin"), std::uint64_t(slow.size())});
    src.entries.push_back(SharedEntry{rareMd4, rarePath, QStringLiteral("rare.bin"), std::uint64_t(rare.size())});
    src.entries.back().powerShared = true;
    Ed3kShared shared(a, src, da.path());
    shared.start();
    QTRY_VERIFY_WITH_TIMEOUT(shared.rootOf(slowMd4) && shared.rootOf(rareMd4), 30000);
    Ed3kUploads up(a);

    struct Peer {
        QTemporaryDir dir;
        Ed3kSession session;
        std::optional<Fetcher> fetch;
    };
    std::array<Peer, 4> peers;   // two hold the slots, one waits, then PowerShare's
    for (std::size_t i = 0; i < peers.size(); ++i) {
        Peer& p = peers[i];
        QVERIFY(p.session.start(loopback(p.dir.path())));
        p.fetch.emplace(p.session, p.dir.path());
        p.fetch->setSearchEnabled(false);
        p.fetch->start();
        const bool last = i + 1 == peers.size();
        QVERIFY(p.fetch->fetch(*shared.rootOf(last ? rareMd4 : slowMd4), std::uint64_t((last ? rare : slow).size()), sourceOf(a)));
        QTRY_COMPARE_WITH_TIMEOUT(up.uploading().size() + up.waiting().size(), i + 1, 20000);
    }
    QTRY_COMPARE_WITH_TIMEOUT(up.waiting().size(), std::size_t(2), 10000);
    const auto placeOf = [&up](const Ed3kSession& s) {
        for (const auto& r : up.waiting())
            if (r.node == *s.nodeId())
                return r.place;
        return 0;
    };
    QCOMPARE(placeOf(peers[3].session), 1);   // came last, is first
    // and gets the next slot, past the longer wait
    std::optional<::ed3k::NodeId> served;
    const auto look = [&] {
        for (const auto& r : up.uploading())
            for (const Peer* p : {&peers[2], &peers[3]})
                if (!served && r.node == *p->session.nodeId())
                    served = r.node;
    };
    connect(&up, &Ed3kUploads::changed, this, look);
    QTRY_VERIFY_WITH_TIMEOUT(served.has_value(), 180000);
    QCOMPARE(*served, *peers[3].session.nodeId());
    for (Peer& p : peers)
        p.fetch->stop();
    shared.stop();
}

QTEST_GUILESS_MAIN(tst_Ed3kPowerShare)
#include "tst_Ed3kPowerShare.moc"
