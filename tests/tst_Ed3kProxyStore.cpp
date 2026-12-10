/// @file tst_Ed3kProxyStore.cpp
/// @brief Hoster proxy (proxy.md §3, §10.1) without the engine: the encrypted blob store
/// (file name, cipher round trip, metadata, LRU eviction, pins, cap 0, export) and the daily
/// budget per hoster. A stand-in keystream replaces packmule's proxyCipher.

#include "Ed3kProxyBudget.h"
#include "Ed3kProxyStore.h"
#include "utils/PathUtils.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimeZone>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

using namespace eMule::ed3k;

namespace {

using Key = Ed3kProxyStore::Key;
constexpr std::uint64_t kPiece = Ed3kProxyStore::kPiece;

/// a seekable keystream: depends on key and absolute offset only
void testCipher(const Key& key, std::uint64_t offset, std::span<std::byte> buf)
{
    for (std::size_t i = 0; i < buf.size(); ++i) {
        const std::uint64_t at = offset + i;
        buf[i] ^= std::byte(key[at % 32] ^ std::uint8_t(at * 131 + (at >> 8)));
    }
}

Key keyOf(std::uint8_t b)
{
    Key k{};
    k.fill(b);
    return k;
}

QByteArray pattern(qsizetype n, char seed)
{
    QByteArray b(n, Qt::Uninitialized);
    for (qsizetype i = 0; i < n; ++i)
        b[i] = char(seed + i * 7);
    return b;
}

Ed3kProxyStore::Piece piece(std::uint32_t i)
{
    return Ed3kProxyStore::Piece{i, 20000, QByteArray(32, char(i + 1)), QByteArray(64, char(i + 2))};
}

/// a blob of @p pieces whole pieces, all written and committed
void fill(Ed3kProxyStore& s, const Key& link, std::uint32_t pieces, qint64 lastUse)
{
    const std::uint64_t size = pieces * kPiece;
    const auto& b = s.ensure(link, size, QStringLiteral("f%1.bin").arg(link[0]), QStringLiteral("hoster.example"), lastUse);
    for (std::uint32_t i = 0; i < pieces; ++i) {
        QVERIFY(Ed3kProxyStore::writePiece(s.pathOf(link, size), b.key, i * kPiece, pattern(qsizetype(kPiece), char(i)), s.cipher()));
        QVERIFY(s.commit(link, size, piece(i)));
    }
    s.touch(link, size, lastUse);
}

} // namespace

class tst_Ed3kProxyStore : public QObject {
    Q_OBJECT

private slots:
    void fileNameIsLinkIdAndSizeInHex();
    void piecesAreEncryptedAndReadBack();
    void metadataSurvivesALoad();
    void lruEvictsWholeUnpinnedBlobs();
    void pinnedBlobsAloneRefuse();
    void pinnedGoEarlyForNewAsk();
    void capZeroDropsUnpinned();
    void idlePartialBlobsExpire();
    void exportWritesADecryptedCopy();
    void budgetFollowsShareReserveAndDay();
    void budgetFallbackCapWithoutTrafficMax();
    void budgetDayFollowsTheRefill();
    void resumeSeenIsKept();
    void blobsMoveToAnotherFolder();
    void punchedSpaceReadsAsZeros();
    void engineCipherIsSymmetric();
    void holdsDoesNotWrap();
    void lockedMetadataLosesNothing();
    void damagedMetadataIsKept();
    void aBlobFileInUseGoesLater();
    void savesComeLaterAndOnce();
    void budgetReadLateIsAdded();
};

namespace {
/// Nobody else may open it while this lives: Windows by sharing, elsewhere by its mode.
class Locked {
public:
    explicit Locked(const QString& path) : m_path(path)
    {
#ifdef Q_OS_WIN
        m_h = CreateFileW(QDir::toNativeSeparators(path).toStdWString().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
#else
        QFile::setPermissions(path, {});
#endif
    }
    ~Locked()
    {
#ifdef Q_OS_WIN
        CloseHandle(m_h);
#else
        QFile::setPermissions(m_path, QFile::ReadOwner | QFile::WriteOwner);
#endif
    }

private:
    QString m_path;
#ifdef Q_OS_WIN
    HANDLE m_h = INVALID_HANDLE_VALUE;
#endif
};
} // namespace

void tst_Ed3kProxyStore::lockedMetadataLosesNothing()
{
    QTemporaryDir dir;
    const QString blobs = dir.filePath(QStringLiteral("blobs"));
    const QString meta = dir.filePath(QStringLiteral("proxy.json"));
    {
        Ed3kProxyStore s(blobs, meta, testCipher);
        fill(s, keyOf(2), 1, 500);
    }
    Ed3kProxyStore s(blobs, meta, testCipher);
    QSignalSpy loaded(&s, &Ed3kProxyStore::loaded);
    {
        const Locked lock(meta);
        if (QFile f(meta); f.open(QIODevice::ReadOnly))
            QSKIP("runs as root");
        s.load();
        QVERIFY(s.blobs().isEmpty());
        // a blob made meanwhile, not saved over the old ones
        fill(s, keyOf(3), 1, 600);
        QVERIFY(!s.save());
    }
    QVERIFY(QFileInfo::exists(s.pathOf(keyOf(2), kPiece)));
    s.touch(keyOf(3), kPiece, 700);
    QTRY_COMPARE(loaded.size(), 1);
    QVERIFY(s.find(keyOf(2), kPiece));
    QVERIFY(s.find(keyOf(3), kPiece));
    QVERIFY(s.save());
    Ed3kProxyStore again(blobs, meta, testCipher);
    again.load();
    QCOMPARE(again.blobs().size(), 2);
}

void tst_Ed3kProxyStore::damagedMetadataIsKept()
{
    QTemporaryDir dir;
    const QString blobs = dir.filePath(QStringLiteral("blobs"));
    const QString meta = dir.filePath(QStringLiteral("proxy.json"));
    QString path;
    {
        Ed3kProxyStore s(blobs, meta, testCipher);
        fill(s, keyOf(2), 1, 500);
        path = s.pathOf(keyOf(2), kPiece);
    }
    QFile f(meta);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write("{\"blobs\":[{");
    f.close();
    Ed3kProxyStore s(blobs, meta, testCipher);
    s.load();
    QVERIFY(s.blobs().isEmpty());
    QVERIFY(QFileInfo::exists(meta + QStringLiteral(".bad")));
    QVERIFY(QFileInfo::exists(path));
}

void tst_Ed3kProxyStore::aBlobFileInUseGoesLater()
{
    QTemporaryDir dir;
    Ed3kProxyStore s(dir.filePath(QStringLiteral("blobs")), dir.filePath(QStringLiteral("proxy.json")), testCipher);
    fill(s, keyOf(2), 1, 500);
    const QString path = s.pathOf(keyOf(2), kPiece);
    {
        QFile f(path);   // no delete sharing on Windows
        QVERIFY(f.open(QIODevice::ReadOnly));
        QVERIFY(s.remove(keyOf(2), kPiece));
#ifdef Q_OS_WIN
        QVERIFY(QFileInfo::exists(path));
#endif
    }
    s.sweep(0);
    QVERIFY(!QFileInfo::exists(path));
}

void tst_Ed3kProxyStore::savesComeLaterAndOnce()
{
    QTemporaryDir dir;
    const QString blobs = dir.filePath(QStringLiteral("blobs"));
    const QString meta = dir.filePath(QStringLiteral("proxy.json"));
    Ed3kProxyStore s(blobs, meta, testCipher);
    fill(s, keyOf(2), 1, 500);
    QVERIFY(!QFileInfo::exists(meta));   // not on this thread
    QTRY_VERIFY(QFileInfo::exists(meta));
    Ed3kProxyStore again(blobs, meta, testCipher);
    again.load();
    QCOMPARE(again.blobs().size(), 1);
}

void tst_Ed3kProxyStore::budgetReadLateIsAdded()
{
    const QDateTime now = QDateTime::currentDateTime();
    const QString x = QStringLiteral("x.example");
    Ed3kProxyBudget saved, b;
    saved.addSold(x, 1000, now);
    b.addSold(x, 24, now);
    b.mergeJson(saved.toJson());
    Ed3kProxyBudget want;
    want.addSold(x, 1024, now);
    QCOMPARE(b.toJson(), want.toJson());
}

void tst_Ed3kProxyStore::holdsDoesNotWrap()
{
    Ed3kProxyStore::Blob b;
    b.size = 1000;
    b.pieces[0] = {};
    QVERIFY(b.holds(0, 1000));
    QVERIFY(!b.holds(1, 1000));
    QVERIFY(!b.holds(0, 0));
    QVERIFY(!b.holds(~std::uint64_t(0) - 9, 20));   // offset + len = 10
}

void tst_Ed3kProxyStore::fileNameIsLinkIdAndSizeInHex()
{
    const QString name = Ed3kProxyStore::fileName(keyOf(0xab), 0x1234);
    QCOMPARE(name, QStringLiteral("ab").repeated(32) + QStringLiteral("-1234"));
    QVERIFY(!name.contains(QLatin1Char('.')));
    QCOMPARE(Ed3kProxyStore::keyFromHex(Ed3kProxyStore::hex(keyOf(7))), std::optional<Key>(keyOf(7)));
    QVERIFY(!Ed3kProxyStore::keyFromHex(QStringLiteral("abc")));
}

void tst_Ed3kProxyStore::piecesAreEncryptedAndReadBack()
{
    QTemporaryDir dir;
    Ed3kProxyStore s(dir.filePath(QStringLiteral("blobs")), dir.filePath(QStringLiteral("proxy.json")), testCipher);
    const Key link = keyOf(1);
    const std::uint64_t size = kPiece + 1000;   // the last piece is short
    const auto& b = s.ensure(link, size, QStringLiteral("movie.mkv"), QStringLiteral("hoster.example"), 100);
    QCOMPARE(b.pieceCount(), 2u);
    QCOMPARE(b.pieceLen(1), 1000u);
    QVERIFY(b.key != Key{});   // a random key
    const QByteArray p1 = pattern(1000, 'x');
    QVERIFY(Ed3kProxyStore::writePiece(s.pathOf(link, size), b.key, kPiece, p1, s.cipher()));
    // at rest: noise, not the plain bytes
    QFile f(s.pathOf(link, size));
    QVERIFY(f.open(QIODevice::ReadOnly));
    QVERIFY(f.seek(qint64(kPiece)));
    QVERIFY(f.read(1000) != p1);
    f.close();
    QCOMPARE(Ed3kProxyStore::readPlain(s.pathOf(link, size), b.key, kPiece, 1000, s.cipher()), std::optional<QByteArray>(p1));
    // a block inside the piece, at an offset of its own
    QCOMPARE(Ed3kProxyStore::readPlain(s.pathOf(link, size), b.key, kPiece + 10, 20, s.cipher()), std::optional<QByteArray>(p1.mid(10, 20)));
    QVERIFY(!s.find(link, size)->holds(kPiece, 1000));
    QVERIFY(s.commit(link, size, piece(1)));
    QVERIFY(s.find(link, size)->holds(kPiece, 1000));
    QVERIFY(!s.find(link, size)->whole());
    QCOMPARE(s.findHolding(link, kPiece + 10, 20), s.find(link, size));
    QCOMPARE(s.used(), 1000u);
}

void tst_Ed3kProxyStore::metadataSurvivesALoad()
{
    QTemporaryDir dir;
    const QString blobs = dir.filePath(QStringLiteral("blobs"));
    const QString meta = dir.filePath(QStringLiteral("proxy.json"));
    Key key{};
    {
        Ed3kProxyStore s(blobs, meta, testCipher);
        fill(s, keyOf(2), 1, 500);
        s.pin(keyOf(2), kPiece, 1000);
        s.setRoot(keyOf(2), kPiece, keyOf(9));
        QVERIFY(s.setSeed(keyOf(2), kPiece, false));
        // §8: the Check's checksum is kept for the re-Check; an empty one keeps it
        s.setChecksum(keyOf(2), kPiece, QStringLiteral("md5:00ff"));
        s.setChecksum(keyOf(2), kPiece, QString());
        key = s.find(keyOf(2), kPiece)->key;
    }
    // a file nobody knows the key of goes
    QFile stray(QDir(blobs).filePath(Ed3kProxyStore::fileName(keyOf(3), 10)));
    QVERIFY(stray.open(QIODevice::WriteOnly));
    stray.write("x");
    stray.close();
    Ed3kProxyStore s(blobs, meta, testCipher);
    s.load();
    const auto* b = s.find(keyOf(2), kPiece);
    QVERIFY(b);
    QCOMPARE(b->key, key);
    QCOMPARE(b->name, QStringLiteral("f2.bin"));
    QCOMPARE(b->pieces.size(), std::size_t(1));
    QCOMPARE(b->pieces.at(0).cv, piece(0).cv);
    QCOMPARE(b->pieces.at(0).blocks, piece(0).blocks);
    QCOMPARE(b->pinnedUntil, 1000 + 7 * 86400);
    QCOMPARE(b->root, std::optional<Key>(keyOf(9)));
    QVERIFY(!b->seed);
    QCOMPARE(b->checksum, QStringLiteral("md5:00ff"));
    QVERIFY(b->whole());
    QCOMPARE(s.findByRoot(keyOf(9)), b);
    QVERIFY(!QFile::exists(stray.fileName()));
    QCOMPARE(Ed3kProxyStore::readPlain(s.pathOf(keyOf(2), kPiece), b->key, 0, 64, s.cipher()),
             std::optional<QByteArray>(pattern(qsizetype(kPiece), 0).left(64)));
}

void tst_Ed3kProxyStore::lruEvictsWholeUnpinnedBlobs()
{
    QTemporaryDir dir;
    Ed3kProxyStore s(dir.filePath(QStringLiteral("blobs")), dir.filePath(QStringLiteral("proxy.json")), testCipher);
    s.setCap(3 * kPiece);
    QList<Key> dropped;
    s.setOnDropped([&dropped](const Key& k, std::uint64_t) { dropped.append(k); });
    fill(s, keyOf(1), 1, 100);   // oldest, pinned: stays
    fill(s, keyOf(2), 1, 200);   // next oldest: goes
    fill(s, keyOf(3), 1, 300);
    s.pin(keyOf(1), kPiece, 1000);
    s.touch(keyOf(1), kPiece, 100);
    // asking drops nothing
    QVERIFY(s.hasRoom(kPiece, 1000));
    QVERIFY(dropped.isEmpty());
    QVERIFY(s.makeRoom(kPiece, 1000));
    QCOMPARE(dropped, QList<Key>{keyOf(2)});
    QVERIFY(!s.find(keyOf(2), kPiece));
    QVERIFY(!QFile::exists(s.pathOf(keyOf(2), kPiece)));
    QVERIFY(s.find(keyOf(1), kPiece));
    // a blob in use is never evicted either
    QVERIFY(!s.hasRoom(2 * kPiece, 1000, [](const Ed3kProxyStore::Blob& b) { return b.linkId == keyOf(3); }));
    QVERIFY(!s.makeRoom(2 * kPiece, 1000, [](const Ed3kProxyStore::Blob& b) { return b.linkId == keyOf(3); }));
    QCOMPARE(dropped.size(), 1);
}

void tst_Ed3kProxyStore::pinnedBlobsAloneRefuse()
{
    QTemporaryDir dir;
    Ed3kProxyStore s(dir.filePath(QStringLiteral("blobs")), dir.filePath(QStringLiteral("proxy.json")), testCipher);
    s.setCap(2 * kPiece);
    fill(s, keyOf(1), 1, 100);
    fill(s, keyOf(2), 1, 200);
    s.pin(keyOf(1), kPiece, 1000);
    s.pin(keyOf(2), kPiece, 1000);
    QVERIFY(!s.makeRoom(kPiece, 1000));   // the caller answers BUSY
    QCOMPARE(s.blobs().size(), 2);
    // pins run out after keep days
    QVERIFY(s.makeRoom(kPiece, 1000 + 8 * 86400));
    QCOMPARE(s.blobs().size(), 1);
}

void tst_Ed3kProxyStore::pinnedGoEarlyForNewAsk()
{
    QTemporaryDir dir;
    Ed3kProxyStore s(dir.filePath(QStringLiteral("blobs")), dir.filePath(QStringLiteral("proxy.json")), testCipher);
    s.setCap(3 * kPiece);
    QList<Key> dropped;
    s.setOnDropped([&dropped](const Key& k, std::uint64_t) { dropped.append(k); });
    fill(s, keyOf(1), 1, 100);
    fill(s, keyOf(2), 1, 100);
    fill(s, keyOf(3), 1, 900);   // unpinned, newest: still first to go
    s.pin(keyOf(1), kPiece, 1000);
    s.pin(keyOf(2), kPiece, 1000);
    s.touch(keyOf(2), kPiece, 1100);
    const qint64 served = 1100 + Ed3kProxyStore::kServingS - 1;
    // still served: kept
    QVERIFY(!s.hasRoom(3 * kPiece, served, {}, true));
    QVERIFY(!s.makeRoom(2 * kPiece, 1000 + Ed3kProxyStore::kServingS - 1, {}, true));
    QCOMPARE(dropped, QList<Key>{keyOf(3)});
    // idle: least recently used pinned one goes, never one in use
    const qint64 idle = 1100 + Ed3kProxyStore::kServingS;
    const auto use2 = [](const Ed3kProxyStore::Blob& b) { return b.linkId == keyOf(2); };
    QVERIFY(!s.hasRoom(3 * kPiece, idle, use2, true));
    QVERIFY(s.hasRoom(2 * kPiece, idle, use2, true));
    QVERIFY(!s.makeRoom(2 * kPiece, idle));   // without dropPinned: refused, nothing more dropped
    QCOMPARE(dropped.size(), 1);
    QVERIFY(s.makeRoom(2 * kPiece, idle, use2, true));
    QCOMPARE(dropped, (QList<Key>{keyOf(3), keyOf(1)}));
}

void tst_Ed3kProxyStore::capZeroDropsUnpinned()
{
    QTemporaryDir dir;
    Ed3kProxyStore s(dir.filePath(QStringLiteral("blobs")), dir.filePath(QStringLiteral("proxy.json")), testCipher);
    s.setCap(0);
    fill(s, keyOf(1), 1, 100);
    fill(s, keyOf(2), 1, 100);
    s.pin(keyOf(2), kPiece, 1000);
    QVERIFY(s.makeRoom(10 * kPiece, 1000));   // no cache: never refuses
    s.sweep(1000);
    QVERIFY(!s.find(keyOf(1), kPiece));
    QVERIFY(s.find(keyOf(2), kPiece));
    QVERIFY(s.remove(keyOf(2), kPiece));
    QVERIFY(s.blobs().isEmpty());
}

void tst_Ed3kProxyStore::idlePartialBlobsExpire()
{
    QTemporaryDir dir;
    Ed3kProxyStore s(dir.filePath(QStringLiteral("blobs")), dir.filePath(QStringLiteral("proxy.json")), testCipher);
    QList<Key> dropped;
    s.setOnDropped([&](const Key& k, std::uint64_t) { dropped.append(k); });
    const auto partial = [&s](const Key& link, qint64 at) {
        const auto& b = s.ensure(link, 3 * kPiece, QStringLiteral("p.bin"), QStringLiteral("hoster.example"), at);
        QVERIFY(Ed3kProxyStore::writePiece(s.pathOf(link, 3 * kPiece), b.key, 0, pattern(qsizetype(kPiece), 'a'), s.cipher()));
        QVERIFY(s.commit(link, 3 * kPiece, piece(0)));
        s.touch(link, 3 * kPiece, at);
    };
    constexpr qint64 day = 86400;
    partial(keyOf(1), 0);            // idle 3 days: goes
    partial(keyOf(2), 0);            // pinned: stays
    s.pin(keyOf(2), 3 * kPiece, 0, 7);
    s.touch(keyOf(2), 3 * kPiece, 0);
    partial(keyOf(3), 0);            // in use: stays
    partial(keyOf(4), day);          // asked 2 days ago: stays
    fill(s, keyOf(5), 1, 0);         // whole: left to the cap
    const auto use3 = [](const Ed3kProxyStore::Blob& b) { return b.linkId == keyOf(3); };
    s.sweep(3 * day - 1, use3);
    QVERIFY(dropped.isEmpty());
    s.sweep(3 * day, use3);
    QCOMPARE(dropped, QList<Key>{keyOf(1)});
    QVERIFY(s.find(keyOf(2), 3 * kPiece));
    QVERIFY(s.find(keyOf(3), 3 * kPiece));
    QVERIFY(s.find(keyOf(4), 3 * kPiece));
    QVERIFY(s.find(keyOf(5), kPiece));
    s.setPartialDays(0);             // 0: kept to the cap
    s.sweep(100 * day);
    QCOMPARE(dropped.size(), 1);
}

void tst_Ed3kProxyStore::exportWritesADecryptedCopy()
{
    QTemporaryDir dir;
    Ed3kProxyStore s(dir.filePath(QStringLiteral("blobs")), dir.filePath(QStringLiteral("proxy.json")), testCipher);
    fill(s, keyOf(4), 2, 100);
    const QString out = dir.filePath(QStringLiteral("out"));
    QVERIFY(QDir().mkpath(out));
    // a partial blob is not exported
    s.ensure(keyOf(5), kPiece * 2, QStringLiteral("half.bin"), {}, 1);
    QVERIFY(!s.exportCopy(keyOf(5), kPiece * 2, out));
    QFile taken(QDir(out).filePath(QStringLiteral("f4.bin")));
    QVERIFY(taken.open(QIODevice::WriteOnly));
    taken.close();
    QSignalSpy spy(&s, &Ed3kProxyStore::exported);
    QVERIFY(s.exportCopy(keyOf(4), 2 * kPiece, out));
    QVERIFY(spy.wait(10000));
    QVERIFY(spy.at(0).at(2).toBool());
    const QString path = spy.at(0).at(1).toString();
    QCOMPARE(QFileInfo(path).fileName(), QStringLiteral("f4 (2).bin"));
    QFile f(path);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QCOMPARE(f.size(), qint64(2 * kPiece));
    QCOMPARE(f.read(qint64(kPiece)), pattern(qsizetype(kPiece), 0));
    QCOMPARE(f.read(qint64(kPiece)), pattern(qsizetype(kPiece), 1));
    // a name with path parts stays in the folder
    QCOMPARE(QFileInfo(Ed3kProxyStore::uniqueTarget(out, QStringLiteral("../../etc/x"))).dir().absolutePath(),
             QDir(out).absolutePath());
    // nothing Windows rejects, on any system
    QCOMPARE(QFileInfo(Ed3kProxyStore::uniqueTarget(out, QStringLiteral("Film: part 1?.mkv"))).fileName(),
             QStringLiteral("Film_ part 1_.mkv"));
    QCOMPARE(QFileInfo(Ed3kProxyStore::uniqueTarget(out, QStringLiteral(".. "))).fileName(), QStringLiteral("file"));
}

void tst_Ed3kProxyStore::budgetFollowsShareReserveAndDay()
{
    Ed3kProxyBudget b;
    const Ed3kProxyBudget::Limits l{50, 1ULL << 30, 40ULL << 30};
    const Ed3kProxyBudget::Traffic t{qint64(30) << 30, qint64(100) << 30, false};
    const QDateTime noon(QDate(2026, 11, 28), QTime(12, 0), QTimeZone::LocalTime);
    QCOMPARE(Ed3kProxyBudget::sellMax(l, t), 50ULL << 30);
    // min(sell_max − sold, trafficLeft − reserve)
    QCOMPARE(b.sellToday(QStringLiteral("x.com"), l, t, noon), 29ULL << 30);
    b.addSold(QStringLiteral("x.com"), 45ULL << 30, noon);
    QCOMPARE(b.sellToday(QStringLiteral("x.com"), l, t, noon), 0u);   // trafficLeft read before
    b.trafficRead(QStringLiteral("x.com"));
    QCOMPARE(b.sellToday(QStringLiteral("x.com"), l, t, noon), 5ULL << 30);
    // quota: whole pieces only
    b.addSold(QStringLiteral("x.com"), 1000, noon);
    QCOMPARE(b.quota(QStringLiteral("x.com"), l, t, noon) % kPiece, 0u);
    QCOMPARE(b.quota(QStringLiteral("x.com"), l, t, noon), (5ULL << 30) - kPiece);
    // other hosters count apart
    QCOMPARE(b.sold(QStringLiteral("y.com"), noon), 0u);
    // what is promised comes off, a reserve of a non-resumable link too
    QCOMPARE(b.quota(QStringLiteral("x.com"), l, t, noon, 1ULL << 30), (4ULL << 30) - kPiece);
    QCOMPARE(b.quota(QStringLiteral("x.com"), l, t, noon, 6ULL << 30), 0u);
    // fetched since trafficLeft was read, for buyers or the user, is gone from it
    Ed3kProxyBudget f;
    f.addSold(QStringLiteral("x.com"), 5ULL << 30, noon);
    QCOMPARE(f.sellToday(QStringLiteral("x.com"), l, t, noon), 24ULL << 30);
    f.addFetched(QStringLiteral("x.com"), 10ULL << 30);
    QCOMPARE(f.sellToday(QStringLiteral("x.com"), l, t, noon), 14ULL << 30);
    QCOMPARE(f.sold(QStringLiteral("x.com"), noon), 5ULL << 30);
    f.trafficRead(QStringLiteral("x.com"));
    QCOMPARE(f.sellToday(QStringLiteral("x.com"), l, t, noon), 29ULL << 30);
    // next local day: a fresh cap, nothing carried
    const QDateTime tomorrow = noon.addDays(1);
    QCOMPARE(b.sold(QStringLiteral("x.com"), tomorrow), 0u);
    QCOMPARE(b.nextDay(QStringLiteral("x.com"), noon), QDateTime(QDate(2026, 11, 29), QTime(0, 0), QTimeZone::LocalTime).toSecsSinceEpoch());
    // spent: 0
    b.addSold(QStringLiteral("z.com"), 60ULL << 30, noon);
    QCOMPARE(b.sellToday(QStringLiteral("z.com"), l, t, noon), 0u);
    // persisted
    Ed3kProxyBudget c;
    c.fromJson(b.toJson());
    QCOMPARE(c.sold(QStringLiteral("x.com"), noon), (45ULL << 30) + 1000);
}

void tst_Ed3kProxyStore::budgetDayFollowsTheRefill()
{
    const QString x = QStringLiteral("x.com");
    Ed3kProxyBudget b;
    const Ed3kProxyBudget::Limits l{50, 0, 0};
    const auto traffic = [](qint64 left) { return Ed3kProxyBudget::Traffic{left << 30, qint64(100) << 30, false}; };
    const QDateTime t0(QDate(2026, 11, 28), QTime(14, 0), QTimeZone::LocalTime);
    b.addSold(x, 40ULL << 30, t0);
    QVERIFY(!b.observe(x, traffic(30), t0));
    // too far apart: could be anything
    QVERIFY(!b.observe(x, traffic(100), t0.addSecs(2 * 3600)));
    QVERIFY(!b.observe(x, traffic(30), t0.addSecs(2 * 3600 + 60)));
    // a small rise is no refill; other bought traffic never is
    QVERIFY(!b.observe(x, traffic(60), t0.addSecs(2 * 3600 + 120)));
    auto bought = traffic(100);
    bought.noRefill = true;
    Ed3kProxyBudget n;
    QVERIFY(!n.observe(x, bought, t0));
    QCOMPARE(b.sold(x, t0.addSecs(2 * 3600 + 120)), 40ULL << 30);
    // back to full within the hour: a new budget day starts, the next ones 24 h apart
    const QDateTime r = t0.addSecs(3 * 3600);
    QVERIFY(b.observe(x, traffic(100), r));
    QCOMPARE(b.sold(x, r), 0u);
    QCOMPARE(b.nextDay(x, r.addSecs(600)), r.toSecsSinceEpoch() + 86400);
    b.addSold(x, 50ULL << 30, r.addSecs(600));
    QCOMPARE(b.sellToday(x, l, traffic(90), r.addSecs(23 * 3600)), 0u);   // over local midnight: still spent
    b.trafficRead(x);
    QCOMPARE(b.sellToday(x, l, traffic(90), r.addSecs(25 * 3600)), 50ULL << 30);
    QCOMPARE(b.nextDay(x, r.addSecs(25 * 3600)), r.toSecsSinceEpoch() + 2 * 86400);
    Ed3kProxyBudget c;
    c.fromJson(b.toJson());
    QCOMPARE(c.sold(x, r.addSecs(900)), 50ULL << 30);
    QCOMPARE(c.nextDay(x, r), b.nextDay(x, r));
    // reads alone leave nothing to save
    QVERIFY(n.isEmpty());
}

void tst_Ed3kProxyStore::resumeSeenIsKept()
{
    const QString x = QStringLiteral("x.com");
    Ed3kProxyBudget b;
    const QDateTime now = QDateTime::currentDateTime();
    QVERIFY(!b.resume(x, now));
    b.setResume(x, false, now);
    Ed3kProxyBudget c;
    c.fromJson(b.toJson());
    QCOMPARE(c.resume(x, now), std::optional<bool>(false));
    // asked again after a while; a "can" stays
    QVERIFY(!c.resume(x, now.addSecs(Ed3kProxyBudget::kNoResumeS + 1)));
    c.setResume(x, true, now);
    QCOMPARE(c.resume(x, now.addSecs(Ed3kProxyBudget::kNoResumeS + 1)), std::optional<bool>(true));
}

void tst_Ed3kProxyStore::blobsMoveToAnotherFolder()
{
    QTemporaryDir dir;
    const QString meta = dir.filePath(QStringLiteral("proxy.json"));
    const QString a = dir.filePath(QStringLiteral("a"));
    const QString to = dir.filePath(QStringLiteral("b"));
    {
        Ed3kProxyStore s(a, meta, testCipher);
        fill(s, keyOf(1), 2, 100);
        fill(s, keyOf(2), 1, 200);
        QVERIFY(s.save());
    }
    Ed3kProxyStore s(to, meta, testCipher);
    s.load();
    QCOMPARE(s.blobs().size(), 2);
    // readable where it is
    const std::uint64_t size = 2 * kPiece;
    QVERIFY(s.pathOf(keyOf(1), size).startsWith(a));
    const auto read = [&s] {
        return Ed3kProxyStore::readPlain(s.pathOf(keyOf(1), size), s.find(keyOf(1), size)->key, kPiece, 1000, s.cipher());
    };
    QCOMPARE(read(), std::optional<QByteArray>(pattern(1000, char(1))));
    // one in use waits
    bool busy = true;
    s.moveBlobs([&busy](const Ed3kProxyStore::Blob& b) { return busy && b.linkId == keyOf(2); });
    QTRY_VERIFY(s.pathOf(keyOf(1), size).startsWith(to));
    QCOMPARE(read(), std::optional<QByteArray>(pattern(1000, char(1))));
    QVERIFY(s.pathOf(keyOf(2), kPiece).startsWith(a));
    // a restart in between knows both places
    {
        Ed3kProxyStore again(to, meta, testCipher);
        again.load();
        QCOMPARE(again.blobs().size(), 2);
        QVERIFY(again.pathOf(keyOf(2), kPiece).startsWith(a));
    }
    busy = false;
    s.moveBlobs();
    QTRY_VERIFY(s.pathOf(keyOf(2), kPiece).startsWith(to));
    QVERIFY(QDir(a).entryList(QDir::Files).isEmpty());
    // removed: the file too
    const QString path = s.pathOf(keyOf(2), kPiece);
    QVERIFY(QFileInfo::exists(path));
    QVERIFY(s.remove(keyOf(2), kPiece));
    QVERIFY(!QFileInfo::exists(path));
}

void tst_Ed3kProxyStore::punchedSpaceReadsAsZeros()
{
    QTemporaryDir dir;
    QFile f(dir.filePath(QStringLiteral("work")));
    QVERIFY(f.open(QIODevice::ReadWrite));
    f.write(QByteArray(3 * qsizetype(kPiece), 'x'));
    f.flush();
    if (!eMule::punchFileHole(f, qint64(kPiece), qint64(kPiece)))
        QSKIP("no holes on this file system");
    QCOMPARE(f.size(), 3 * qint64(kPiece));
    QVERIFY(f.seek(qint64(kPiece)));
    QCOMPARE(f.read(qint64(kPiece)), QByteArray(qsizetype(kPiece), '\0'));
    QCOMPARE(f.read(1), QByteArray("x"));
    QVERIFY(f.seek(qint64(kPiece) - 1));
    QCOMPARE(f.read(1), QByteArray("x"));
}

void tst_Ed3kProxyStore::budgetFallbackCapWithoutTrafficMax()
{
    Ed3kProxyBudget b;
    const Ed3kProxyBudget::Limits l{50, 0, 40ULL << 30};
    const QDateTime now = QDateTime::currentDateTime();
    // unlimited: the fallback cap, trafficLeft not counted
    QCOMPARE(b.sellToday(QStringLiteral("x.com"), l, Ed3kProxyBudget::Traffic{-1, -1, true}, now), 40ULL << 30);
    // unknown max, known left: the cap, bounded by what is left
    QCOMPARE(b.sellToday(QStringLiteral("x.com"), l, Ed3kProxyBudget::Traffic{qint64(10) << 30, -1, false}, now), 10ULL << 30);
    // share 0: nothing for others
    QCOMPARE(b.sellToday(QStringLiteral("x.com"), Ed3kProxyBudget::Limits{0, 0, 0},
                         Ed3kProxyBudget::Traffic{qint64(10) << 30, qint64(10) << 30, false}, now),
             0u);
}

void tst_Ed3kProxyStore::engineCipherIsSymmetric()
{
    // packmule's proxyCipher: see tst_Ed3kProxyStore in the ed3k module tests once the hpp has it.
    // Here: the stand-in, so the store's contract (same call en- and decrypts, seekable) holds.
    QByteArray a = pattern(5000, 'q');
    const QByteArray plain = a;
    testCipher(keyOf(3), 77, {reinterpret_cast<std::byte*>(a.data()), std::size_t(a.size())});
    QVERIFY(a != plain);
    QByteArray tail = a.mid(1000);
    testCipher(keyOf(3), 77 + 1000, {reinterpret_cast<std::byte*>(tail.data()), std::size_t(tail.size())});
    QCOMPARE(tail, plain.mid(1000));
}

QTEST_GUILESS_MAIN(tst_Ed3kProxyStore)
#include "tst_Ed3kProxyStore.moc"
