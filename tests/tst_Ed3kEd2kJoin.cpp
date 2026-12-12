/// @file tst_Ed3kEd2kJoin.cpp
/// @brief eD2K compat (ed3k Protocol.md §14.2, §14.4) in src/ed3k/Ed3kEd2kJoin: node A shares
/// a file over ed3k (Ed3kShared, ed2k ALIAS), node B has an eD2K part file of it and gets the
/// bytes over ed3k; C is the Kad node between them. Pair trust, false pairs, hinted sources.

#include "Ed3kEd2kJoin.h"
#include "Ed3kSession.h"
#include "Ed3kShared.h"
#include "Ed3kStore.h"

#include "app/AppContext.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "files/KnownFileList.h"
#include "files/PartFile.h"
#include "prefs/Preferences.h"
#include "protocol/ED2KLink.h"
#include "transfer/DownloadQueue.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/Opcodes.h"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <array>
#include <cstring>
#include <memory>

using namespace eMule;
using namespace eMule::ed3k;

namespace {

constexpr std::uint64_t kBlock = 256 * 1024;
constexpr int kFileSize = int(3 * kBlock + 12345);   // one eD2K part: the file hash is its hash

QByteArray payload(int size, int seed)
{
    QByteArray data(size, Qt::Uninitialized);
    for (int i = 0; i < size; ++i)
        data[i] = char((i * 13 + (i >> 7) * 3 + seed * 29) & 0xFF);
    return data;
}

QByteArray md4Of(const QByteArray& data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Md4);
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

Ed3kSettings loopback(const QString& dir)
{
    Ed3kSettings s;
    s.configDir = dir;
    s.udpPort = 0;
    s.bindAddress = QHostAddress::LocalHost;
    s.network = QStringLiteral("ed3k test");
    s.forceOpen = true;
    s.smallNetS = 1;   // a few nodes: connected 1 s after the first answer, not 45 s
    return s;
}

::ed3k::Node nodeOf(const Ed3kSession& s)
{
    return ::ed3k::Node{*s.nodeId(), ::ed3k::Address::v4(127, 0, 0, 1, s.udpPort())};
}

/// Asks no blocks: the download never completes (sources are still asked).
class IdleJoin final : public Ed3kEd2kJoin {
public:
    using Ed3kEd2kJoin::Ed3kEd2kJoin;

protected:
    std::vector<std::uint64_t> wantedBlocks(const Download&) const override { return {}; }
};

/// A, B and C on loopback; A and B know C (Kad between them).
struct World {
    QTemporaryDir da, db, dc;
    Ed3kSession a, b, c;

    bool up()
    {
        if (!da.isValid() || !db.isValid() || !dc.isValid())
            return false;
        if (!c.start(loopback(dc.path())) || !a.start(loopback(da.path())) || !b.start(loopback(db.path())))
            return false;
        const auto cNode = nodeOf(c);
        for (Ed3kSession* s : {&a, &b})
            s->post([cNode](::ed3k::Engine& e, ::ed3k::Now now) { (void)e.bootstrap(now, std::span<const ::ed3k::Node>{&cNode, 1}); });
        return QTest::qWaitFor([&] { return a.contactCount() > 0 && b.contactCount() > 0; }, 20000);
    }
};

} // namespace

class tst_Ed3kEd2kJoin : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void init();
    void cleanup();
    void anEd2kDownloadIsFedFromEd3k();
    void aPartFailingWhoseBlocksPassMakesThePairFalse();
    void aSourceNamingAnotherEd2kHashDropsThePair();
    void aHintedSourceIsUsedOverEd3k();
    void anUnansweredHintFallsBackToEd2k();
    void aClientWaitsForEd3kThenFallsBack();
    void aQueuedSourceIsOfferedToEd3kWithoutADial();
    void aContradictedSizeIsNotJoinedAndACorrectedOneIsLookedUpAgain();
    void anEd3kFileOfKnownEd2kHashIsOneJointDownload();
    void aJointDownloadKeepsItsRootOverARestart();
    void thousandsOfDownloadsAreAddedAtOnce();
    void thousandsOfDownloadsAreCancelledAtOnce();

private:
    /// B's eD2K part file for @p md4 of @p size (owned by the queue).
    PartFile* addPartFile(const QByteArray& md4, std::uint64_t size, const QString& name);
    /// B's part file of PARTSIZE bytes for @p real (PARTSIZE + tail bytes): the link's wrong
    /// size, with the real file's MD4 hashset (wrong-download-size.md).
    PartFile* addWrongSizePartFile(const QByteArray& real, const QString& name);
    /// The verdict hook as the daemon has it (queued).
    void hookVerdicts(Ed3kEd2kJoin& join);
    /// Flushes B's part files until @p done (verification runs on a flush).
    bool flushUntil(const std::function<bool()>& done, int ms);

    QTemporaryDir m_dir;
    std::unique_ptr<ClientList> m_clients;
    std::unique_ptr<DownloadQueue> m_queue;
    int m_serial = 0;
};

void tst_Ed3kEd2kJoin::initTestCase()
{
    QVERIFY(m_dir.isValid());
    thePrefs.load(m_dir.filePath(QStringLiteral("prefs.yaml")));
    thePrefs.setConfigDir(m_dir.path());
    QDir().mkpath(m_dir.filePath(QStringLiteral("temp")));
    thePrefs.setTempDirs({m_dir.filePath(QStringLiteral("temp"))});
    // finished test downloads must not land in the real ~/eMuleQt/Incoming
    QDir().mkpath(m_dir.filePath(QStringLiteral("incoming")));
    thePrefs.setIncomingDir(m_dir.filePath(QStringLiteral("incoming")));
}

void tst_Ed3kEd2kJoin::init()
{
    m_clients = std::make_unique<ClientList>();
    theApp.clientList = m_clients.get();
    m_queue = std::make_unique<DownloadQueue>();
    theApp.downloadQueue = m_queue.get();
}

void tst_Ed3kEd2kJoin::cleanup()
{
    theApp.partVerdict = {};
    theApp.ed3kHint = {};
    m_queue.reset();
    theApp.downloadQueue = nullptr;
    m_clients.reset();
    theApp.clientList = nullptr;
    QTest::qWait(10);
}

// §14.4: blocks verified under BLAKE3 land in the eD2K part file; the part then passes MD4,
// so the pair is trusted
void tst_Ed3kEd2kJoin::anEd2kDownloadIsFedFromEd3k()
{
    World w;
    QVERIFY(w.up());
    const QByteArray data = payload(kFileSize, 1);
    const QByteArray md4 = md4Of(data);
    const QString path = QDir(w.da.path()).filePath(QStringLiteral("both.bin"));
    QVERIFY(writeFile(path, data));
    FakeSource src;
    src.entries.push_back(SharedEntry{md4, path, QStringLiteral("both.bin"), std::uint64_t(data.size())});
    Ed3kShared shared(w.a, src, w.da.path());
    QSignalSpy sharedSpy(&shared, &Ed3kShared::fileShared);
    shared.start();
    QTRY_COMPARE_WITH_TIMEOUT(sharedSpy.count(), 1, 20000);
    QTRY_VERIFY_WITH_TIMEOUT(shared.aliasPublished(md4), 5000);   // ALIAS queued

    PartFile* pf = addPartFile(md4, std::uint64_t(data.size()), QStringLiteral("both.bin"));
    QVERIFY(pf);
    Ed3kEd2kJoin join(w.b, *m_queue, w.db.path());
    join.setSearchGap(1000);
    hookVerdicts(join);
    QSignalSpy pairSpy(&join, &Ed3kEd2kJoin::pairChanged);
    join.start();
    // on loopback the whole file may land between two polls: the join then forgets it, so
    // a trusted pair or a finished download counts as found too
    const auto done = [&] { return !m_queue->fileByID(reinterpret_cast<const uint8*>(md4.constData())) || pf->isComplete(0); };
    QTRY_VERIFY_WITH_TIMEOUT(join.rootOf(md4).has_value() || !pairSpy.isEmpty() || done(), 30000);
    if (const auto root = join.rootOf(md4))
        QCOMPARE(*root, *shared.rootOf(md4));
    QVERIFY(flushUntil([&] { return join.pairOf(md4) == Ed3kEd2kJoin::Pair::Trusted || !m_queue->fileByID(reinterpret_cast<const uint8*>(md4.constData())) || pf->isComplete(0); }, 60000));
    QTRY_VERIFY_WITH_TIMEOUT(!pairSpy.isEmpty(), 5000);
    QCOMPARE(pairSpy.first().at(1).value<Ed3kEd2kJoin::Pair>(), Ed3kEd2kJoin::Pair::Trusted);
    // what File Details shows
    if (const auto info = join.infoOf(md4)) {
        QCOMPARE(info->root, join.rootOf(md4));
        QCOMPARE(info->pair, Ed3kEd2kJoin::Pair::Trusted);
        QVERIFY(!info->searching);
        QCOMPARE(info->bytes, join.ed3kBytes(md4));
        QVERIFY(info->bytes > 0);
        QVERIFY(info->transferring <= info->sources);
        // file bar: the seeder holds every part, none may read "no sources"
        if (!info->partSources.empty()) {
            QCOMPARE(info->partSources.size(), std::size_t(pf->partCount()));
            QVERIFY(std::ranges::all_of(info->partSources, [](std::uint16_t n) { return n >= 1; }));
        }
    }
    QVERIFY(!join.infoOf(md4Of(payload(kFileSize, 9))).has_value());   // not a download here
    join.stop();
    shared.stop();
}

// §14.4: the eD2K part fails while its blocks pass under the root: the pair is false, the
// root dropped
void tst_Ed3kEd2kJoin::aPartFailingWhoseBlocksPassMakesThePairFalse()
{
    World w;
    QVERIFY(w.up());
    const QByteArray data = payload(kFileSize, 2);
    // a record pairing the root with another eD2K file (A shares it under that hash)
    const QByteArray wrong = md4Of(payload(kFileSize, 3));
    const QString path = QDir(w.da.path()).filePath(QStringLiteral("liar.bin"));
    QVERIFY(writeFile(path, data));
    FakeSource src;
    src.entries.push_back(SharedEntry{wrong, path, QStringLiteral("liar.bin"), std::uint64_t(data.size())});
    Ed3kShared shared(w.a, src, w.da.path());
    QSignalSpy sharedSpy(&shared, &Ed3kShared::fileShared);
    shared.start();
    QTRY_COMPARE_WITH_TIMEOUT(sharedSpy.count(), 1, 20000);

    PartFile* pf = addPartFile(wrong, std::uint64_t(data.size()), QStringLiteral("liar.bin"));
    QVERIFY(pf);
    Ed3kEd2kJoin join(w.b, *m_queue, w.db.path());
    join.setSearchGap(1000);
    hookVerdicts(join);
    join.start();
    // found and dropped may lie between two polls: the verdict is what counts
    QVERIFY(flushUntil([&] { return join.pairOf(wrong) == Ed3kEd2kJoin::Pair::False; }, 60000));
    QVERIFY(!join.rootOf(wrong).has_value());
    // nothing of it kept: the part is a gap again
    QVERIFY(!pf->isComplete(0));
    join.stop();
    shared.stop();
}

// §14.4: FileStatus names the root's eD2K hash; another one than ours makes the pair false
void tst_Ed3kEd2kJoin::aSourceNamingAnotherEd2kHashDropsThePair()
{
    World w;
    QVERIFY(w.up());
    const QByteArray data = payload(kFileSize, 4);
    const QByteArray md4 = md4Of(data);
    const QByteArray other = md4Of(payload(kFileSize, 5));
    const QString path = QDir(w.da.path()).filePath(QStringLiteral("named.bin"));
    QVERIFY(writeFile(path, data));
    FakeSource src;
    src.entries.push_back(SharedEntry{md4, path, QStringLiteral("named.bin"), std::uint64_t(data.size())});
    Ed3kShared shared(w.a, src, w.da.path());
    QSignalSpy sharedSpy(&shared, &Ed3kShared::fileShared);
    shared.start();
    QTRY_COMPARE_WITH_TIMEOUT(sharedSpy.count(), 1, 20000);
    // a 2nd record claims the root for `other` too
    const auto root = *shared.rootOf(md4);
    const auto alias = Ed3kShared::ed2kAlias(other, std::uint64_t(data.size()), root, QStringLiteral("named.bin"));
    bool published = false;
    w.a.post([&](::ed3k::Engine& e, ::ed3k::Now now) { published = e.publishAlias(now, std::span{&alias, 1}).has_value(); });
    QTRY_VERIFY_WITH_TIMEOUT(published, 5000);

    QVERIFY(addPartFile(other, std::uint64_t(data.size()), QStringLiteral("named.bin")));
    Ed3kEd2kJoin join(w.b, *m_queue, w.db.path());
    join.setSearchGap(1000);
    join.start();
    QTRY_COMPARE_WITH_TIMEOUT(join.pairOf(other), Ed3kEd2kJoin::Pair::False, 60000);
    QVERIFY(!join.rootOf(other).has_value());
    join.stop();
    shared.stop();
}

// §14.2: an eD2K source with A's derived user hash, at A's address and port, answers over
// ed3k; the client is then used over ed3k only
void tst_Ed3kEd2kJoin::aHintedSourceIsUsedOverEd3k()
{
    World w;
    QVERIFY(w.up());
    const QByteArray data = payload(kFileSize, 6);
    const QByteArray md4 = md4Of(data);
    const QString path = QDir(w.da.path()).filePath(QStringLiteral("hint.bin"));
    QVERIFY(writeFile(path, data));
    FakeSource src;
    src.entries.push_back(SharedEntry{md4, path, QStringLiteral("hint.bin"), std::uint64_t(data.size())});
    Ed3kShared shared(w.a, src, w.da.path());
    QSignalSpy sharedSpy(&shared, &Ed3kShared::fileShared);
    shared.start();
    QTRY_COMPARE_WITH_TIMEOUT(sharedSpy.count(), 1, 20000);

    PartFile* pf = addPartFile(md4, std::uint64_t(data.size()), QStringLiteral("hint.bin"));
    QVERIFY(pf);
    IdleJoin join(w.b, *m_queue, w.db.path());
    join.setSearchGap(1000);
    join.setHintTimeout(60000);
    join.start();
    // root first: a first search that beats A's alias store finds none and drops the hint
    QTRY_VERIFY_WITH_TIMEOUT(join.rootOf(md4).has_value(), 30000);

    auto client = std::make_unique<UpDownClient>();
    const auto hash = ::ed3k::userHash(*w.a.nodeId());
    client->setUserHash(hash.data());
    client->setConnectAddress(Address::fromString(QStringLiteral("127.0.0.1")));
    client->setUserIDHybrid(0x7F000001);   // a HighID
    client->setUserPort(w.a.udpPort());     // §14.1: ed3k UDP = eD2K TCP
    client->setReqFile(pf);
    QCOMPARE(join.offerHint(*client, true), AppContext::Ed3kHint::Started);
    client->setEd3kRoute(Ed3kRoute::Pending);
    // QTRY counts steps, not wall time, and retries on failure: well under the 300 s watchdog
    QTRY_COMPARE_WITH_TIMEOUT(client->ed3kRoute(), Ed3kRoute::Preferred, 30000);
    QCOMPARE(client->downloadStateDisplayString(), QStringLiteral("ViaEd3k"));
    // its source row goes by the node that answered, not the 12 hint bytes: Hello (agent) found
    const auto root = *join.rootOf(md4);
    const auto node = *w.a.nodeId();
    QTRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(join.sourcesOf(root), [&](const auto& s) { return s.node == node; }), 10000);
    QVERIFY(std::ranges::none_of(join.sourcesOf(root), [&](const auto& s) { return !(s.node == node); }));
    const auto hello = w.b.engine()->peerHello(node);
    QVERIFY(hello.has_value());
    QVERIFY(!hello->agent.empty());

    // a legacy hash is no hint
    auto legacy = std::make_unique<UpDownClient>();
    std::array<uint8, 16> plain{};
    plain.fill(0x42);
    plain[5] = 14;
    plain[14] = 111;
    legacy->setUserHash(plain.data());
    legacy->setReqFile(pf);
    QCOMPARE(join.offerHint(*legacy, true), AppContext::Ed3kHint::NoHint);

    join.stop();
    // the node stopped: back to eD2K
    QCOMPARE(client->ed3kRoute(), Ed3kRoute::Untried);
    legacy->setReqFile(nullptr);
    client->setReqFile(nullptr);
    shared.stop();
}

// §14.2 MUST fall back: a hinted source that never answers over ed3k is released to eD2K
void tst_Ed3kEd2kJoin::anUnansweredHintFallsBackToEd2k()
{
    World w;
    QVERIFY(w.up());
    const QByteArray data = payload(kFileSize, 7);
    const QByteArray md4 = md4Of(data);
    const QString path = QDir(w.da.path()).filePath(QStringLiteral("quiet.bin"));
    QVERIFY(writeFile(path, data));
    FakeSource src;
    src.entries.push_back(SharedEntry{md4, path, QStringLiteral("quiet.bin"), std::uint64_t(data.size())});
    Ed3kShared shared(w.a, src, w.da.path());
    QSignalSpy sharedSpy(&shared, &Ed3kShared::fileShared);
    shared.start();
    QTRY_COMPARE_WITH_TIMEOUT(sharedSpy.count(), 1, 20000);

    PartFile* pf = addPartFile(md4, std::uint64_t(data.size()), QStringLiteral("quiet.bin"));
    QVERIFY(pf);
    IdleJoin join(w.b, *m_queue, w.db.path());   // the file must not complete first
    join.setSearchGap(1000);
    join.setHintTimeout(1500);
    join.start();
    QTRY_VERIFY_WITH_TIMEOUT(join.rootOf(md4).has_value(), 30000);

    // a derived hash of a node nobody runs, at a port nobody listens on
    ::ed3k::NodeId ghost{};
    ghost.bytes.fill(0x77);
    const auto hash = ::ed3k::userHash(ghost);
    auto client = std::make_unique<UpDownClient>();
    client->setUserHash(hash.data());
    client->setConnectAddress(Address::fromString(QStringLiteral("127.0.0.1")));
    client->setUserIDHybrid(0x7F000001);
    client->setUserPort(9);
    client->setReqFile(pf);
    QCOMPARE(join.offerHint(*client, true), AppContext::Ed3kHint::Started);
    client->setEd3kRoute(Ed3kRoute::Pending);
    QTRY_VERIFY_WITH_TIMEOUT(client->ed3kRoute() != Ed3kRoute::Pending, 20000);
    QVERIFY(client->ed3kRoute() != Ed3kRoute::Preferred);
    client->setReqFile(nullptr);
    join.stop();
    shared.stop();
}

// UpDownClient: askForDownload waits for ed3k (no eD2K dial); the verdict lets it go on
void tst_Ed3kEd2kJoin::aClientWaitsForEd3kThenFallsBack()
{
    PartFile* pf = addPartFile(md4Of(payload(1000, 8)), 1000, QStringLiteral("wait.bin"));
    QVERIFY(pf);
    int asked = 0;
    theApp.ed3kHint = [&asked](UpDownClient&, bool wait) {
        ++asked;
        return wait ? AppContext::Ed3kHint::Started : AppContext::Ed3kHint::Off;
    };
    auto client = std::make_unique<UpDownClient>();
    std::array<uint8, 16> hash{};
    hash.fill(0x31);
    client->setUserHash(hash.data());
    client->setConnectAddress(Address::fromString(QStringLiteral("127.0.0.1")));
    client->setUserIDHybrid(0x7F000001);
    client->setUserPort(9);
    client->setReqFile(pf);
    QVERIFY(client->askForDownload());
    QCOMPARE(asked, 1);
    QCOMPARE(client->connectingState(), ConnectingState::Ed3kHint);
    QCOMPARE(client->ed3kRoute(), Ed3kRoute::Pending);
    QVERIFY(!client->socket());
    // not answered: eD2K dials now
    client->setEd3kRoute(Ed3kRoute::Failed);
    QVERIFY(client->connectingState() != ConnectingState::Ed3kHint);
    // Failed: never asked again
    client->setConnectingState(ConnectingState::None);
    client->setDownloadState(DownloadState::None);
    (void)client->askForDownload();
    QCOMPARE(asked, 1);

    // Preferred: idle on eD2K, no dial
    auto viaEd3k = std::make_unique<UpDownClient>();
    hash.fill(0x32);
    viaEd3k->setUserHash(hash.data());
    viaEd3k->setConnectAddress(Address::fromString(QStringLiteral("127.0.0.1")));
    viaEd3k->setUserIDHybrid(0x7F000002);
    viaEd3k->setUserPort(9);
    viaEd3k->setReqFile(pf);
    viaEd3k->setEd3kRoute(Ed3kRoute::Preferred);
    QVERIFY(!viaEd3k->askForDownload());
    QCOMPARE(viaEd3k->connectingState(), ConnectingState::None);
    QCOMPARE(viaEd3k->downloadStateDisplayString(), QStringLiteral("ViaEd3k"));

    if (client->socket())
        client->disconnected(QStringLiteral("test"));
    client->setReqFile(nullptr);
    viaEd3k->setReqFile(nullptr);
}

// A queued source is re-asked over UDP, never through askForDownload(): the hint goes out
// from the UDP re-ask (no wait), and an answer takes it off the eD2K queue
void tst_Ed3kEd2kJoin::aQueuedSourceIsOfferedToEd3kWithoutADial()
{
    PartFile* pf = addPartFile(md4Of(payload(1000, 9)), 1000, QStringLiteral("queued.bin"));
    QVERIFY(pf);
    QList<bool> waits;
    theApp.ed3kHint = [&waits](UpDownClient&, bool wait) {
        waits.append(wait);
        return AppContext::Ed3kHint::Started;
    };
    auto client = std::make_unique<UpDownClient>();
    std::array<uint8, 16> hash{};
    hash.fill(0x33);
    client->setUserHash(hash.data());
    client->setConnectAddress(Address::fromString(QStringLiteral("127.0.0.1")));
    client->setUserIDHybrid(0x7F000003);
    client->setUserPort(9);
    client->setReqFile(pf);
    client->setDownloadState(DownloadState::OnQueue);
    client->udpReaskForDownload();
    QCOMPARE(waits, QList<bool>{false});
    QCOMPARE(client->ed3kRoute(), Ed3kRoute::Pending);
    QCOMPARE(client->downloadState(), DownloadState::OnQueue);
    // pending: not offered twice
    client->udpReaskForDownload();
    QCOMPARE(waits.size(), 1);
    // answered over ed3k: off the eD2K queue
    client->setEd3kRoute(Ed3kRoute::Preferred);
    QCOMPARE(client->downloadState(), DownloadState::None);
    QCOMPARE(client->downloadStateDisplayString(), QStringLiteral("ViaEd3k"));
    // a fresh hard failure: an eD2K answer right after it does not try ed3k again
    client->setEd3kRoute(Ed3kRoute::Failed);
    client->udpReaskACK(5);
    QCOMPARE(client->ed3kRoute(), Ed3kRoute::Failed);
    QCOMPARE(waits.size(), 1);
    client->setReqFile(nullptr);
}

// wrong-download-size.md: a file whose size is in doubt is not joined; once corrected, the
// ed2k alias is looked up under the new md4 ‖ size (dropped first, or seen changed on a tick)
void tst_Ed3kEd2kJoin::aContradictedSizeIsNotJoinedAndACorrectedOneIsLookedUpAgain()
{
    World w;
    QVERIFY(w.up());
    constexpr int kReal = int(PARTSIZE) + 1000;
    FakeSource src;
    std::array<QByteArray, 2> data{payload(kReal, 21), payload(kReal, 22)};
    std::array<QByteArray, 2> md4s;
    for (std::size_t i = 0; i < data.size(); ++i) {
        const QByteArray parts = md4Of(data[i].left(int(PARTSIZE))) + md4Of(data[i].mid(int(PARTSIZE)));
        md4s[i] = md4Of(parts);
        const QString name = QStringLiteral("real%1.bin").arg(i);
        const QString path = QDir(w.da.path()).filePath(name);
        QVERIFY(writeFile(path, data[i]));
        src.entries.push_back(SharedEntry{md4s[i], path, name, std::uint64_t(kReal)});
    }
    Ed3kShared shared(w.a, src, w.da.path());
    QSignalSpy sharedSpy(&shared, &Ed3kShared::fileShared);
    shared.start();
    QTRY_COMPARE_WITH_TIMEOUT(sharedSpy.count(), 2, 30000);
    QTRY_VERIFY_WITH_TIMEOUT(shared.aliasPublished(md4s[0]) && shared.aliasPublished(md4s[1]), 5000);   // ALIAS queued

    PartFile* held = addWrongSizePartFile(data[0], QStringLiteral("held.bin"));
    PartFile* quick = addWrongSizePartFile(data[1], QStringLiteral("quick.bin"));
    QVERIFY(held && quick);
    IdleJoin join(w.b, *m_queue, w.db.path());
    join.setSearchGap(1000);
    join.start();
    // both looked up under the wrong size first (nothing proves it wrong yet)
    for (const auto& md4 : md4s) {
        const auto info = join.infoOf(md4);
        QVERIFY(info);
        QCOMPARE(info->size, std::uint64_t(PARTSIZE));
    }

    // held: contradicted, the join drops it and does not take it while in doubt
    QVERIFY(held->checkSizeAgainstHashset());
    join.sync();
    QVERIFY(!join.infoOf(md4s[0]).has_value());
    join.sync();
    QVERIFY(!join.infoOf(md4s[0]).has_value());
    held->applyCorrectedSize(std::uint64_t(kReal), QStringLiteral("test"));
    join.sync();
    QVERIFY(join.infoOf(md4s[0]).has_value());
    QCOMPARE(join.infoOf(md4s[0])->size, std::uint64_t(kReal));

    // quick: contradicted and corrected between two syncs, the changed size is seen
    QVERIFY(quick->checkSizeAgainstHashset());
    quick->applyCorrectedSize(std::uint64_t(kReal), QStringLiteral("test"));
    QCOMPARE(uint64(quick->fileSize()), std::uint64_t(kReal));
    join.sync();
    QCOMPARE(join.infoOf(md4s[1])->size, std::uint64_t(kReal));

    // the new md4 ‖ size finds A's roots
    QTRY_VERIFY_WITH_TIMEOUT(join.rootOf(md4s[0]).has_value() && join.rootOf(md4s[1]).has_value(), 30000);
    QCOMPARE(*join.rootOf(md4s[0]), *shared.rootOf(md4s[0]));
    QCOMPARE(*join.rootOf(md4s[1]), *shared.rootOf(md4s[1]));
    join.stop();
    shared.stop();
}

// §14.4 "sources from both networks feed one download": an ed3k search row (or link) whose
// FileInfo names its eD2K hash (A published the `ed2k` ALIAS) is added as an eD2K download,
// so servers/Kad are asked for eD2K sources, and the row's root is used at once over ed3k
void tst_Ed3kEd2kJoin::anEd3kFileOfKnownEd2kHashIsOneJointDownload()
{
    World w;
    QVERIFY(w.up());
    const QString name = QStringLiteral("eMuleQt-v0.8.5-win64-setup.exe");
    const QByteArray data = payload(kFileSize, 11);
    const QByteArray md4 = md4Of(data);
    const QString path = QDir(w.da.path()).filePath(name);
    QVERIFY(writeFile(path, data));
    FakeSource src;
    src.entries.push_back(SharedEntry{md4, path, name, std::uint64_t(data.size())});
    Ed3kShared shared(w.a, src, w.da.path());
    QSignalSpy sharedSpy(&shared, &Ed3kShared::fileShared);
    // A's source record stored: B's one source search (no re-search within the test) finds it
    bool sourcesStored = false;
    const auto storedConn = QObject::connect(&w.a, &Ed3kSession::eventPolled, [&](const ::ed3k::Event& ev, bool*) {
        if (const auto* p = std::get_if<::ed3k::event::SourcesPublished>(&ev); p && p->nodes > 0)
            sourcesStored = true;
    });
    shared.start();
    QTRY_COMPARE_WITH_TIMEOUT(sharedSpy.count(), 1, 20000);
    QTRY_VERIFY_WITH_TIMEOUT(shared.aliasPublished(md4), 5000);   // ALIAS queued
    const ::ed3k::Root root = *shared.rootOf(md4);
    QTRY_VERIFY_WITH_TIMEOUT(sourcesStored, 30000);
    QObject::disconnect(storedConn);

    Ed3kEd2kJoin join(w.b, *m_queue, w.db.path());
    join.setSearchGap(60 * 60 * 1000);   // the root comes from the row, not an alias search
    hookVerdicts(join);
    QSignalSpy pairSpy(&join, &Ed3kEd2kJoin::pairChanged);
    join.start();
    // a plain ed3k download of the root here: not joined, the caller adds it on ed3k
    bool plainHeld = true;
    join.setRootTaken([&](const ::ed3k::Root& r) { return plainHeld && r == root; });
    {
        const auto r = join.addDownload(root, md4, std::uint64_t(data.size()), name, 0, false);
        QVERIFY(r.has_value() && !*r);
    }
    QVERIFY(!m_queue->fileByID(reinterpret_cast<const uint8*>(md4.constData())));
    plainHeld = false;
    // no eD2K hash known: nothing for the eD2K side
    {
        const auto r = join.addDownload(root, QByteArray(), std::uint64_t(data.size()), name, 0, false);
        QVERIFY(r.has_value() && !*r);
    }

    const auto added = join.addDownload(root, md4, std::uint64_t(data.size()), name, 0, false);
    QVERIFY2(added.has_value(), qPrintable(added.has_value() ? QString() : added.error()));
    QVERIFY(*added);
    PartFile* pf = m_queue->fileByID(reinterpret_cast<const uint8*>(md4.constData()));
    QVERIFY(pf);
    QCOMPARE(uint64(pf->fileSize()), std::uint64_t(data.size()));
    QCOMPARE(pf->fileName(), name);
    // eD2K looks for sources of it: a running download, not paused or stopped
    QVERIFY(!pf->isPaused() && !pf->isStopped());
    // the row's root at once, no alias search first
    const auto info = join.infoOf(md4);
    QVERIFY(info.has_value() || pf->isComplete(0));
    if (info) {
        QCOMPARE(info->root, std::optional(root));
        QVERIFY(!info->searching);
    }
    // a second add: refused, it is downloading already
    QVERIFY(!join.addDownload(root, md4, std::uint64_t(data.size()), name, 0, false).has_value());

    // the bytes come over ed3k into the eD2K part file; MD4 passes: the pair is trusted
    QVERIFY(flushUntil([&] { return join.pairOf(md4) == Ed3kEd2kJoin::Pair::Trusted || !m_queue->fileByID(reinterpret_cast<const uint8*>(md4.constData())) || pf->isComplete(0); }, 60000));
    QTRY_VERIFY_WITH_TIMEOUT(!pairSpy.isEmpty(), 5000);
    QCOMPARE(pairSpy.first().at(1).value<Ed3kEd2kJoin::Pair>(), Ed3kEd2kJoin::Pair::Trusted);
    join.stop();
    shared.stop();
}

// the row's root is no ALIAS anybody publishes: a restart takes it from roots.tsv, no
// alias search; gone with the download
void tst_Ed3kEd2kJoin::aJointDownloadKeepsItsRootOverARestart()
{
    World w;
    QVERIFY(w.up());
    const QString name = QStringLiteral("kept-root.bin");
    const QByteArray data = payload(kFileSize, 17);
    const QByteArray md4 = md4Of(data);
    ::ed3k::Root root{};
    for (std::size_t i = 0; i < root.bytes.size(); ++i)
        root.bytes[i] = std::uint8_t(i * 7 + 3);
    {
        IdleJoin join(w.b, *m_queue, w.db.path());
        join.setSearchGap(60 * 60 * 1000);
        join.start();
        const auto added = join.addDownload(root, md4, std::uint64_t(data.size()), name, 0, false);
        QVERIFY2(added.has_value() && *added, qPrintable(added.has_value() ? QString() : added.error()));
        QCOMPARE(join.rootOf(md4), std::optional(root));
        join.stop();
    }
    flushBlobWrites();

    // the next run: the part file is there, the root at once
    IdleJoin again(w.b, *m_queue, w.db.path());
    again.setSearchGap(60 * 60 * 1000);
    QCOMPARE(again.seededRoot(md4), std::optional(root));
    again.start();
    QCOMPARE(again.rootOf(md4), std::optional(root));
    const auto info = again.infoOf(md4);
    QVERIFY(info.has_value());
    QVERIFY(!info->searching);

    // removed: not kept any more
    PartFile* pf = m_queue->fileByID(reinterpret_cast<const uint8*>(md4.constData()));
    QVERIFY(pf);
    m_queue->removeFile(pf);
    delete pf;
    QVERIFY(!again.seededRoot(md4).has_value());
    again.stop();
    flushBlobWrites();
    IdleJoin third(w.b, *m_queue, w.db.path());
    QVERIFY(!third.seededRoot(md4).has_value());
}

// ---------------------------------------------------------------------------

PartFile* tst_Ed3kEd2kJoin::addPartFile(const QByteArray& md4, std::uint64_t size, const QString& name)
{
    auto file = std::make_unique<PartFile>();
    const QString temp = m_dir.filePath(QStringLiteral("temp"));
    file->setFileName(QStringLiteral("%1-%2").arg(++m_serial).arg(name));
    file->setFileSize(EMFileSize(size));
    file->setTmpPath(temp);
    file->setFileHash(reinterpret_cast<const uint8*>(md4.constData()));
    if (!file->createPartFile(temp))
        return nullptr;
    PartFile* raw = file.release();
    m_queue->addDownload(raw);
    return raw;
}

PartFile* tst_Ed3kEd2kJoin::addWrongSizePartFile(const QByteArray& real, const QString& name)
{
    std::vector<std::array<uint8, 16>> parts(2);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const QByteArray h = md4Of(i == 0 ? real.left(int(PARTSIZE)) : real.mid(int(PARTSIZE)));
        std::memcpy(parts[i].data(), h.constData(), 16);
    }
    QByteArray rootIn;
    for (const auto& p : parts)
        rootIn.append(reinterpret_cast<const char*>(p.data()), 16);
    const QByteArray md4 = md4Of(rootIn);
    auto file = std::make_unique<PartFile>();
    const QString temp = m_dir.filePath(QStringLiteral("temp"));
    file->setFileName(QStringLiteral("%1-%2").arg(++m_serial).arg(name));
    file->setFileSize(EMFileSize(uint64(PARTSIZE)));
    file->setTmpPath(temp);
    file->setFileHash(reinterpret_cast<const uint8*>(md4.constData()));
    if (!file->fileIdentifier().setMD4HashSet(parts) || !file->createPartFile(temp))
        return nullptr;
    PartFile* raw = file.release();
    m_queue->addDownload(raw);
    return raw;
}

void tst_Ed3kEd2kJoin::hookVerdicts(Ed3kEd2kJoin& join)
{
    theApp.partVerdict = [j = QPointer<Ed3kEd2kJoin>(&join)](PartFile& file, uint32 part, bool ok) {
        const QByteArray md4(reinterpret_cast<const char*>(file.fileHash()), 16);
        QMetaObject::invokeMethod(
            j.data(), [j, md4, part, ok] {
                if (j)
                    j->onPartVerdict(md4, part, ok);
            },
            Qt::QueuedConnection);
    };
}

bool tst_Ed3kEd2kJoin::flushUntil(const std::function<bool()>& done, int ms)
{
    return QTest::qWaitFor(
        [&] {
            for (PartFile* f : m_queue->files())
                if (f)
                    f->flushBuffer();
            return done();
        },
        ms);
}

// each add sorted, disk-checked and synced the whole list (report 89)
void tst_Ed3kEd2kJoin::thousandsOfDownloadsAreAddedAtOnce()
{
    constexpr int kDownloads = 6000;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Ed3kSession session;
    QVERIFY(session.start(loopback(dir.path())));
    Ed3kEd2kJoin join(session, *m_queue, dir.path());
    join.start();
    m_queue->checkDiskspaceTimed();   // running as in the core: adds are disk-checked

    std::vector<PartFile*> files;
    for (int i = 0; i < kDownloads; ++i) {
        const QByteArray md4 = md4Of(QByteArray::number(i));
        auto* file = new PartFile;   // no part file on disk: only listed
        file->setFileName(QStringLiteral("many%1.bin").arg(i));
        file->setFileSize(EMFileSize(uint64(kFileSize)));
        file->setTmpPath(m_dir.filePath(QStringLiteral("temp")));
        file->setFileHash(reinterpret_cast<const uint8*>(md4.constData()));
        file->setAutoDownPriority(false);
        file->setDownPriority(i % 3 == 0 ? kPrHigh : i % 3 == 1 ? kPrLow : kPrNormal);
        files.push_back(file);
    }
    QElapsedTimer clock;
    clock.start();
    for (PartFile* file : files)
        m_queue->addDownload(file);
    const qint64 ms = clock.elapsed();
    qInfo("%d downloads added in %lld ms", kDownloads, ms);

    // in priority order and looked up at once, without a tick
    const auto& listed = m_queue->files();
    QCOMPARE(int(listed.size()), kDownloads);
    QVERIFY(std::ranges::is_sorted(listed, [](const PartFile* a, const PartFile* b) { return PartFile::rightFileHasHigherPrio(b, a); }));
    for (const PartFile* file : files)
        QVERIFY(join.infoOf(QByteArray(reinterpret_cast<const char*>(file->fileHash()), 16)));
    QVERIFY2(ms < 3000, qPrintable(QStringLiteral("%1 ms").arg(ms)));
    join.stop();
}

// part files on disk and a saved ed3k root each, as in a core that ran for a while
void tst_Ed3kEd2kJoin::thousandsOfDownloadsAreCancelledAtOnce()
{
    constexpr int kDownloads = 6000;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    KnownFileList known;
    known.init(dir.path());
    m_queue->setKnownFileList(&known);
    const auto md4At = [](int i) { return md4Of("cancel" + QByteArray::number(i)); };
    QByteArray roots;
    for (int i = 0; i < kDownloads; ++i)
        roots += md4At(i).toHex() + '\t' + md4At(i).toHex() + md4At(i).toHex() + '\n';
    const QString rootsPath = QDir(stateDir(dir.path())).filePath(QStringLiteral("ed2k/roots.tsv"));
    QVERIFY(QDir().mkpath(QFileInfo(rootsPath).path()));
    QVERIFY(writeFile(rootsPath, roots));

    Ed3kSession session;
    QVERIFY(session.start(loopback(dir.path())));
    Ed3kEd2kJoin join(session, *m_queue, dir.path());
    join.start();
    QVERIFY(join.seededRoot(md4At(0)));

    const QString temp = m_dir.filePath(QStringLiteral("temp"));
    const auto partFiles = [&temp] { return QDir(temp).entryList({QStringLiteral("*.part*")}, QDir::Files).size(); };
    const auto before = partFiles();
    for (int i = 0; i < kDownloads; ++i)
        QVERIFY(m_queue->addDownloadFromED2KLink(
            ed2kFileLink(QStringLiteral("cancel%1.bin").arg(i), kFileSize, QString::fromLatin1(md4At(i).toHex())), temp));
    BackgroundFileWriter::instance().flush();
    QVERIFY(partFiles() >= before + kDownloads);

    // every other one first: what stays keeps its order and is still found
    const std::vector<PartFile*> listed = m_queue->files();
    std::vector<PartFile*> kept;
    QElapsedTimer clock;
    clock.start();
    for (std::size_t i = 0; i < listed.size(); ++i) {
        if (i % 2 == 0)
            m_queue->cancelFile(listed[i]);
        else
            kept.push_back(listed[i]);
    }
    qint64 ms = clock.elapsed();
    const bool inOrder = m_queue->files() == kept;
    for (PartFile* file : kept)
        QCOMPARE(m_queue->fileByID(file->fileHash()), file);

    clock.start();
    for (PartFile* file : kept)
        m_queue->cancelFile(file);
    ms += clock.elapsed();
    qInfo("%d downloads cancelled in %lld ms", kDownloads, ms);
    QVERIFY(inOrder);
    QVERIFY(m_queue->files().empty());
    QVERIFY(!join.seededRoot(md4At(0)));
    QVERIFY(known.isCancelledFileByID(reinterpret_cast<const uint8*>(md4At(0).constData())));
    BackgroundFileWriter::instance().flush();
    QCOMPARE(partFiles(), before);
    QVERIFY2(ms < 5000, qPrintable(QStringLiteral("%1 ms").arg(ms)));
    join.stop();
    m_queue->setKnownFileList(nullptr);
}

QTEST_MAIN(tst_Ed3kEd2kJoin)
#include "tst_Ed3kEd2kJoin.moc"
