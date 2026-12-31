/// @file tst_BtLocalSwarm.cpp
/// @brief Two BtSessions on loopback, one seeding, one leeching: a real transfer with no
/// network (research doc §5.6). Also the ed3k join door (BtJoinDiskIo): a hook that spoils
/// a piece makes libtorrent fetch it again, with a verdict at once or later from another
/// thread; and the resume data of a restart.

#include "LiveCore.h"
#include "utils/BackgroundFileWriter.h"
#include "BtSession.h"
#include "session/BtDiskJobs.h"
#include "session/BtJoinDiskIo.h"
#include "session/BtSettingsMap.h"

#include <libtorrent/create_torrent.hpp>
#include <libtorrent/ip_filter.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/write_resume_data.hpp>
#include <libtorrent/read_resume_data.hpp>
#include <libtorrent/peer_info.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/session_params.hpp>
#include <libtorrent/torrent_handle.hpp>
#include <libtorrent/torrent_info.hpp>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QRandomGenerator>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>

#ifndef Q_OS_WIN
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

namespace lt = libtorrent;
using namespace eMule::bt;

namespace {

constexpr int kTimeoutMs = 60'000;
constexpr qsizetype kPayload = 3 * 1024 * 1024 + 123;
constexpr int kPieceLength = 256 * 1024;

/// Spoils the first piece it sees, or none; the verdict at once, or later from the test's
/// thread (the hook of an ed3k join answers from the engine's thread).
class SpoilHook final : public BtJoinHook {
public:
    SpoilHook(bool spoilFirst, bool deferred) : m_spoilFirst(spoilFirst), m_deferred(deferred) {}

    void pieceHashed(lt::piece_index_t piece, std::vector<char> data, std::function<void(bool)> done) override
    {
        {
            std::scoped_lock lock(mutex);
            pieces[static_cast<int>(piece)] = std::move(data);
        }
        const bool spoil = calls.fetch_add(1) == 0 && m_spoilFirst;
        if (spoil)
            spoiled = static_cast<int>(piece);
        if (!m_deferred) {
            done(spoil);
            return;
        }
        QMetaObject::invokeMethod(qApp, [done = std::move(done), spoil] { done(spoil); }, Qt::QueuedConnection);
    }

    std::atomic<int> calls{0};
    /// the spoiled piece, -1 none; may be the short tail piece
    std::atomic<int> spoiled{-1};
    /// the bytes the hook was given, by piece
    std::mutex mutex;
    std::map<int, std::vector<char>> pieces;

private:
    bool m_spoilFirst;
    bool m_deferred;
};

/// Holds every verdict until release(): the download never completes meanwhile.
class HoldHook final : public BtJoinHook {
public:
    void pieceHashed(lt::piece_index_t, std::vector<char>, std::function<void(bool)> done) override
    {
        std::scoped_lock lock(mutex);
        held.push_back(std::move(done));
    }
    void release()
    {
        std::vector<std::function<void(bool)>> out;
        {
            std::scoped_lock lock(mutex);
            out.swap(held);
        }
        for (auto& done : out)
            done(false);
    }

    std::mutex mutex;
    std::vector<std::function<void(bool)>> held;
};

/// Hands out a few verdicts at a time: a file check stands still between them.
class StepHook final : public BtJoinHook {
public:
    void pieceHashed(lt::piece_index_t piece, std::vector<char>, std::function<void(bool)> done) override
    {
        std::scoped_lock lock(mutex);
        seen.insert(static_cast<int>(piece));
        held[static_cast<int>(piece)] = std::move(done);
    }
    void release(int count)
    {
        std::vector<std::function<void(bool)>> out;
        {
            std::scoped_lock lock(mutex);
            while (count-- > 0 && !held.empty())
                out.push_back(std::move(held.extract(held.begin()).mapped()));
        }
        for (auto& done : out)
            done(false);
    }
    std::set<int> pieces()
    {
        std::scoped_lock lock(mutex);
        return seen;
    }

private:
    std::mutex mutex;
    std::set<int> seen;
    std::map<int, std::function<void(bool)>> held;   // by piece
};

/// A join sink with nothing to judge: libtorrent alone decides.
class IdleSink final : public BtJoinSink {
public:
    void pieceHashed(const QString&, int, QByteArray, std::function<void(bool)> done) override
    {
        calls.fetch_add(1);
        done(false);
    }
    bool judges(const QString&) const override { return false; }

    std::atomic<int> calls{0};
};

BtSettings settingsIn(const QTemporaryDir& dir, const QString& name)
{
    BtSettings s;
    s.listenPort = 0;
    // loopback only: with port 0 each local address gets its own port, and
    // listen_port() may name another one than 127.0.0.1's (multi-adapter Windows)
    s.bindAddresses = {QStringLiteral("127.0.0.1")};
    s.dht = false;
    s.lsd = false;
    s.seedRatioPercent = 0;
    s.stateDir = dir.filePath(name + QStringLiteral("/BT"));
    s.downloadDir = dir.filePath(name + QStringLiteral("/Incoming"));
    s.userAgent = QStringLiteral("eMuleQt-test/0.0.0");
    return s;
}

struct Torrent {
    QByteArray bytes;
    lt::info_hash_t hashes;
};

Torrent makeTorrent(const QString& file, const QString& root, lt::create_flags_t flags, bool isPrivate = false,
                    const QString& tracker = {})
{
    lt::create_torrent t(lt::list_files(file.toStdString()), kPieceLength, flags);
    t.set_priv(isPrivate);
    if (!tracker.isEmpty())
        t.add_tracker(tracker.toStdString());
    lt::set_piece_hashes(t, root.toStdString());
    const std::vector<char> buf = t.generate_buf();
    Torrent out;
    out.bytes = QByteArray(buf.data(), static_cast<qsizetype>(buf.size()));
    out.hashes = lt::load_torrent_buffer(lt::span<char const>(buf.data(), static_cast<std::ptrdiff_t>(buf.size()))).ti->info_hashes();
    return out;
}

#ifndef Q_OS_WIN
/// A seeder whose read hangs, as on a slow network mount: a FIFO in the file's place, its
/// open() blocks until a writer comes.
struct HungSeeder {
    ~HungSeeder()
    {
        release();   // before the destructors wait for the hung read
        if (seeder)
            seeder->waitStopped();
        if (writer >= 0)
            ::close(writer);
        if (QFile::exists(aside)) {
            QFile::remove(file);
            QFile::rename(aside, file);
        }
    }
    /// Ends the hang: the read fails. Any thread, once the seeder hangs.
    void release()
    {
        if (writer < 0 && QFile::exists(aside))
            writer = ::open(QFile::encodeName(file).constData(), O_RDWR | O_NONBLOCK);
    }

    QString file;
    QString aside;
    std::atomic<int> writer{-1};
    std::unique_ptr<BtSession> seeder;
    std::unique_ptr<BtSession> leecher;
};
#endif

} // namespace

class tst_BtLocalSwarm : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void seedAndLeech();
    void downloadsToUncShare();
    void joinHookPassesEveryPiece_data();
    void joinHookPassesEveryPiece();
    void joinHookSpoilsAPiece_data();
    void joinHookSpoilsAPiece();
    void fullCheckWithLateVerdictsIsFast();
    void unfinishedCheckIsSaved();
    void resumeAfterRestart();
    void peersTrackersAndOptions();
    void ipFilterBlocksPeer();
    void uploadBlockListStopsUploadsOnly();
    void leecherClientGetsNoUpload();
    void hiddenProgressIsBanned();
    void privateTorrentIsLeftAlone_data();
    void privateTorrentIsLeftAlone();
    void heldTrackersAreNotAsked();
    void i2pOnlyDropsDirectPeers_data();
    void i2pOnlyDropsDirectPeers();
    void stopAfterMetadata();
    void magnetI2pListWaitsForMetadata();
    void magnetDefaultTrackersWaitForMetadata();
    void addWithWantedFiles();
    void previewFetchesWhatIsRead();
    void previewPiecesComeFirst();
    void seedLimitStopsPartialTorrent();
    void moveStorageTakesTheFiles();
    void moveStorageClearsAWriteError();
    void uploadSlotLimitsHold();
    void stopDoesNotWaitForAHungRead();
    void quitLeavesAHungRead();
    void quitWaitsForAPendingWrite();
    void diskJobsThatMustFinish();

private:
    void runJoin(bool spoil, bool deferred);
    /// Starts a seeder of a torrent of the payload; its port to `port`.
    void startSeeder(BtSession& seeder, const Torrent& torrent, quint16& port, bool i2pMixed = false,
                     const std::function<void(BtSettings&)>& tweak = {});
#ifndef Q_OS_WIN
    /// Seeds m_v1 to a peer, its read hung. @p before: with the files still fine
    void startHungSeeder(HungSeeder& hung, int diskThreads = 0, const std::function<void(BtSession&)>& before = {});
#endif
    static QString magnet(const Torrent& torrent, quint16 port);
    QByteArray readDownloaded(const BtSession& s, const QString& id) const;

    QTemporaryDir m_dir;
    QString m_seedDir;
    QByteArray m_payload;
    /// v1 and v2
    Torrent m_hybrid;
    /// v1 only: the hook sees each piece once (no v2 block hashes asked for)
    Torrent m_v1;
    int m_seeders = 0;
};

void tst_BtLocalSwarm::initTestCase()
{
    QVERIFY(m_dir.isValid());
    m_seedDir = m_dir.filePath(QStringLiteral("seed"));
    QVERIFY(QDir().mkpath(m_seedDir));
    m_payload.resize(kPayload);
    QRandomGenerator rng(42);
    for (auto& b : m_payload)
        b = static_cast<char>(rng.generate() & 0xff);
    const QString file = m_seedDir + QStringLiteral("/payload.bin");
    QFile f(file);
    QVERIFY(f.open(QIODevice::WriteOnly));
    QCOMPARE(f.write(m_payload), kPayload);
    f.close();

    m_hybrid = makeTorrent(file, m_seedDir, {});
    QVERIFY(m_hybrid.hashes.has_v1() && m_hybrid.hashes.has_v2());
    m_v1 = makeTorrent(file, m_seedDir, lt::create_torrent::v1_only);
    QVERIFY(m_v1.hashes.has_v1() && !m_v1.hashes.has_v2());
}

void tst_BtLocalSwarm::seedAndLeech()
{
    BtSession seeder;
    quint16 port = 0;
    startSeeder(seeder, m_hybrid, port);
    QVERIFY(port != 0);

    BtSession leecher;
    leecher.start(settingsIn(m_dir, QStringLiteral("leech")));
    QSignalSpy finished(&leecher, &BtSession::torrentFinished);
    // the share takes each file once on disk, before the torrent ends
    QSignalSpy fileDone(&leecher, &BtSession::fileCompleted);
    // the completion command: a download, not the seeder's checked files
    QSignalSpy downloaded(&leecher, &BtSession::downloadFinished);
    QSignalSpy seederDownloaded(&seeder, &BtSession::downloadFinished);
    int filesAtFinish = -1;
    connect(&leecher, &BtSession::torrentFinished, this, [&] { filesAtFinish = int(fileDone.count()); });
    const BtAddResult added = leecher.addMagnet(magnet(m_hybrid, port));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QVERIFY(added.id.startsWith(QStringLiteral("bt:v1:")));
    QCOMPARE(leecher.addMagnet(magnet(m_hybrid, port)).outcome, BtAddOutcome::Duplicate);
    QTRY_VERIFY_WITH_TIMEOUT(finished.count() > 0, kTimeoutMs);
    QCOMPARE(finished.first().first().toString(), added.id);
    QCOMPARE(filesAtFinish, 1);
    QCOMPARE(downloaded.count(), 1);
    QCOMPARE(seederDownloaded.count(), 0);
    QCOMPARE(fileDone.first().at(0).toString(), added.id);
    const QString donePath = fileDone.first().at(1).toString();
    QVERIFY2(donePath.endsWith(QStringLiteral("/payload.bin")) && QFileInfo(donePath).size() == kPayload, qPrintable(donePath));
    QCOMPARE(readDownloaded(leecher, added.id), m_payload);
    QTRY_VERIFY_WITH_TIMEOUT(leecher.torrent(added.id)->state == BtState::Seeding, 5000);
    QCOMPARE(leecher.files(added.id).size(), 1);

    // a player's view (preview stream): finished, all of it on disk
    const auto span = leecher.streamFrom(added.id, -1, 1000, true);
    QVERIFY(span);
    QVERIFY(span->complete);
    QCOMPARE(span->size, kPayload);
    QCOMPARE(span->availableEnd, kPayload);
    QCOMPARE(span->name, QStringLiteral("payload.bin"));
    QVERIFY(QFile::exists(span->path));
    QVERIFY(!leecher.streamFrom(added.id, 5, 0, false));
    QVERIFY(!leecher.streamFrom(QStringLiteral("bt:v1:none"), -1, 0, false));

    // a join's flush: one cacheFlushed once the last of two asks is done (a member is
    // hashed only after it)
    QSignalSpy flushed(&leecher, &BtSession::cacheFlushed);
    QVERIFY(!leecher.flushCache(QStringLiteral("bt:v1:none")));
    QVERIFY(leecher.flushCache(added.id) && leecher.flushCache(added.id));
    QTRY_COMPARE_WITH_TIMEOUT(flushed.count(), 1, kTimeoutMs);
    QTest::qWait(200);
    QCOMPARE(flushed.count(), 1);
    QCOMPARE(flushed.first().first().toString(), added.id);
    leecher.stop();
    seeder.stop();
}

// #359: the default folder on a Windows share, in Qt's spelling, set while running
void tst_BtLocalSwarm::downloadsToUncShare()
{
#ifndef Q_OS_WIN
    QSKIP("UNC paths are Windows only");
#else
    const QString onDisk = QFileInfo(m_dir.path()).canonicalFilePath();
    const QString unc = QStringLiteral("//localhost/%1$%2/unc").arg(onDisk.left(1), onDisk.mid(2));
    if (!QDir().mkpath(unc))
        QSKIP("no access to the administrative share");

    BtSession seeder;
    quint16 port = 0;
    startSeeder(seeder, m_v1, port);

    BtSettings settings = settingsIn(m_dir, QStringLiteral("leechUnc"));
    BtSession leecher;
    leecher.start(settings);
    settings.downloadDir = unc;
    leecher.applySettings(settings);
    QSignalSpy finished(&leecher, &BtSession::torrentFinished);
    const BtAddResult added = leecher.addMagnet(magnet(m_v1, port));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(finished.count() > 0, kTimeoutMs);
    QCOMPARE(QDir::fromNativeSeparators(leecher.torrent(added.id)->savePath), unc);
    QCOMPARE(readDownloaded(leecher, added.id), m_payload);
    QCOMPARE(QFileInfo(onDisk + QStringLiteral("/unc/payload.bin")).size(), kPayload);
    leecher.stop();
    seeder.stop();
#endif
}

void tst_BtLocalSwarm::joinHookPassesEveryPiece_data()
{
    QTest::addColumn<bool>("deferred");
    QTest::newRow("verdict at once") << false;
    QTest::newRow("verdict later, another thread") << true;
}

void tst_BtLocalSwarm::joinHookPassesEveryPiece()
{
    // a hook that passes every piece changes nothing: every piece goes through it once
    QFETCH(bool, deferred);
    runJoin(false, deferred);
}

void tst_BtLocalSwarm::joinHookSpoilsAPiece_data()
{
    joinHookPassesEveryPiece_data();
}

void tst_BtLocalSwarm::joinHookSpoilsAPiece()
{
    // a spoiled piece fails in libtorrent. Its one local seeder is banned for it, as
    // libtorrent blames a peer that alone sent a failed piece, so the download stops
    // there: the test checks the failure, not a second fetch
    QFETCH(bool, deferred);
    runJoin(true, deferred);
}

void tst_BtLocalSwarm::fullCheckWithLateVerdictsIsFast()
{
    // #152: a joined torrent's late verdicts waited for libtorrent's tick (500 ms), with
    // 4 MiB checked per tick: ~8 MB/s. Woken at once now, 32 MiB read ahead
    constexpr qsizetype kSize = 64 * 1024 * 1024;
    const QString dir = m_dir.filePath(QStringLiteral("check"));
    QVERIFY(QDir().mkpath(dir));
    const QString file = dir + QStringLiteral("/payload.bin");
    {
        QByteArray big(kSize, Qt::Uninitialized);
        QRandomGenerator rng(152);
        rng.fillRange(reinterpret_cast<quint32*>(big.data()), kSize / 4);
        QFile f(file);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write(big), kSize);
    }
    const Torrent torrent = makeTorrent(file, dir, lt::create_torrent::v1_only);
    const int pieces = int(kSize / kPieceLength);

    BtSession s;
    s.start(settingsIn(m_dir, QStringLiteral("checker")));
    QVERIFY(s.diskIo() != nullptr);
    auto hook = std::make_shared<SpoilHook>(false, true);
    s.diskIo()->attach(torrent.hashes, hook);
    QElapsedTimer clock;
    clock.start();
    const BtAddResult r = s.addTorrentFile(torrent.bytes, dir);
    QCOMPARE(r.outcome, BtAddOutcome::Added);
    const auto seeding = [&] { return s.torrent(r.id).has_value() && s.torrent(r.id)->state == BtState::Seeding; };
    QTRY_VERIFY_WITH_TIMEOUT(seeding(), kTimeoutMs);
    const qint64 firstMs = clock.elapsed();
    QCOMPARE(hook->calls.load(), pieces);

    // a forced recheck goes the same way
    clock.restart();
    QVERIFY(s.recheck(r.id));
    QTRY_VERIFY_WITH_TIMEOUT(hook->calls.load() == 2 * pieces && seeding(), kTimeoutMs);
    const qint64 recheckMs = clock.elapsed();
    // tick-paced: 64 MiB / 4 MiB per 500 ms = 8 s each
    QVERIFY2(firstMs < 5000 && recheckMs < 5000, qPrintable(QStringLiteral("check %1 ms, recheck %2 ms").arg(firstMs).arg(recheckMs)));

    // a join with no set to check against: pieces are neither read twice nor asked
    auto idle = std::make_shared<IdleSink>();
    QVERIFY(s.attachJoin(r.id, idle));
    QSignalSpy checked(&s, &BtSession::torrentChecked);
    QVERIFY(s.recheck(r.id));
    QTRY_VERIFY_WITH_TIMEOUT(checked.count() > 0 && seeding(), kTimeoutMs);
    QCOMPARE(idle->calls.load(), 0);
    QCOMPARE(hook->calls.load(), 2 * pieces);
    s.detachJoin(r.id);
    s.diskIo()->detach(torrent.hashes);
    s.stop();
    QTest::qWait(50);
}

// a check that finds no good piece is no change to libtorrent: was saved every 30 min only,
// and begun again at piece 0 when the torrent had downloaded something
void tst_BtLocalSwarm::unfinishedCheckIsSaved()
{
    constexpr int pieces = 32;
    constexpr qsizetype kSize = qsizetype(pieces) * kPieceLength;
    const QString dir = m_dir.filePath(QStringLiteral("wrongData"));
    QVERIFY(QDir().mkpath(dir));
    const QString file = dir + QStringLiteral("/payload.bin");
    const auto fill = [&](char c) {
        QFile f(file);
        return f.open(QIODevice::WriteOnly) && f.write(QByteArray(kSize, c)) == kSize;
    };
    QVERIFY(fill('a'));
    const Torrent torrent = makeTorrent(file, dir, lt::create_torrent::v1_only);
    QVERIFY(fill('x'));
    BtSettings settings = settingsIn(m_dir, QStringLiteral("unfinished"));
    settings.resumeSaveSecs = 1;
    const QDir resumeDir(settings.stateDir + QStringLiteral("/resume"));
    const auto saved = [&] {
        lt::add_torrent_params atp;
        const QStringList files = resumeDir.entryList({QStringLiteral("*.fastresume")}, QDir::Files);
        QFile f(files.isEmpty() ? QString() : resumeDir.filePath(files.first()));
        if (!files.isEmpty() && f.open(QIODevice::ReadOnly)) {
            const QByteArray raw = f.readAll();
            lt::error_code ec;
            atp = lt::read_resume_data(lt::span<char const>(raw.constData(), std::ptrdiff_t(raw.size())), ec);
        }
        return atp;
    };

    QString id;
    {
        BtSession s;
        s.start(settings);
        QVERIFY(s.diskIo() != nullptr);
        auto hook = std::make_shared<StepHook>();
        const auto end = qScopeGuard([&] {
            s.stopInBackground();
            hook->release(pieces);   // the end waits for them
            s.waitStopped();
        });
        s.diskIo()->attach(torrent.hashes, hook);
        id = s.addTorrentFile(torrent.bytes, dir).id;
        QTRY_COMPARE_WITH_TIMEOUT(int(hook->pieces().size()), pieces, 10'000);
        QTest::qWait(2500);   // the changes of the add are saved by now
        // 12 checked: 8 saved, the file has whole bytes only
        hook->release(12);
        QTRY_COMPARE_WITH_TIMEOUT(saved().have_pieces.size(), 8, 10'000);
        QVERIFY(saved().have_pieces.none_set());
    }

    // data was downloaded once: the zeros are still an unfinished check, no wiped torrent
    {
        lt::add_torrent_params atp = saved();
        QCOMPARE(atp.have_pieces.size(), 8);
        atp.total_downloaded = 2 * kPieceLength;
        const std::vector<char> buf = lt::write_resume_data_buf(atp);
        QFile f(resumeDir.filePath(resumeDir.entryList({QStringLiteral("*.fastresume")}, QDir::Files).first()));
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(f.write(buf.data(), qint64(buf.size())), qint64(buf.size()));
    }

    // goes on at piece 8; the quit saves it, no timed save here
    settings.resumeSaveSecs = 300;
    {
        BtSession s;
        s.start(settings);
        auto hook = std::make_shared<StepHook>();
        const auto end = qScopeGuard([&] {
            s.stopInBackground();
            hook->release(pieces);
            s.waitStopped();
        });
        s.diskIo()->attach(torrent.hashes, hook);
        QTRY_COMPARE_WITH_TIMEOUT(int(hook->pieces().size()), pieces - 8, 10'000);
        QCOMPARE(*hook->pieces().begin(), 8);
        hook->release(10);
        QTRY_VERIFY_WITH_TIMEOUT(s.torrent(id) && s.torrent(id)->state == BtState::CheckingFiles
                                     && qRound(s.torrent(id)->progress * pieces) == 18, 10'000);
        QCOMPARE(saved().have_pieces.size(), 8);
    }
    QCOMPARE(saved().have_pieces.size(), 16);
}

void tst_BtLocalSwarm::runJoin(bool spoil, bool deferred)
{
    BtSession seeder;
    quint16 port = 0;
    startSeeder(seeder, m_v1, port);
    QVERIFY(port != 0);

    BtSession leecher;
    leecher.start(settingsIn(m_dir, QStringLiteral("join%1%2").arg(spoil ? 1 : 0).arg(deferred ? 1 : 0)));
    QVERIFY(leecher.diskIo() != nullptr);
    auto hook = std::make_shared<SpoilHook>(spoil, deferred);
    leecher.diskIo()->attach(m_v1.hashes, hook);
    QVERIFY(leecher.diskIo()->attached(m_v1.hashes));
    QSignalSpy finished(&leecher, &BtSession::torrentFinished);
    const BtAddResult added = leecher.addMagnet(magnet(m_v1, port));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    const auto state = [&] {
        const auto row = leecher.torrent(added.id);
        return QStringLiteral("hook calls %1, state %2, done %3/%4, failed %5")
            .arg(hook->calls.load())
            .arg(row ? int(row->state) : -1)
            .arg(row ? row->done : -1)
            .arg(row ? row->size : -1)
            .arg(row ? row->failedBytes : -1);
    };
    if (spoil) {
        QTRY_VERIFY2_WITH_TIMEOUT(hook->spoiled.load() >= 0, qPrintable(state()), kTimeoutMs);
        // the first piece hashed is spoiled: the tail piece is shorter than kPieceLength
        const qint64 spoiledLen = std::min<qint64>(kPieceLength, kPayload - qint64(hook->spoiled.load()) * kPieceLength);
        QTRY_VERIFY2_WITH_TIMEOUT(leecher.torrent(added.id).has_value() && leecher.torrent(added.id)->failedBytes >= spoiledLen,
                                  qPrintable(state()), kTimeoutMs);
        QVERIFY(finished.isEmpty());
    } else {
        QTRY_VERIFY2_WITH_TIMEOUT(finished.count() > 0, qPrintable(state()), kTimeoutMs);
        const int pieces = static_cast<int>((kPayload + kPieceLength - 1) / kPieceLength);
        QCOMPARE(hook->calls.load(), pieces);
        QCOMPARE(readDownloaded(leecher, added.id), m_payload);
        // the hook saw each piece's bytes as written
        {
            std::scoped_lock lock(hook->mutex);
            QCOMPARE(int(hook->pieces.size()), pieces);
            for (const auto& [piece, bytes] : hook->pieces)
                QCOMPARE(QByteArray(bytes.data(), qsizetype(bytes.size())), m_payload.mid(piece * kPieceLength, kPieceLength));
        }
        QCOMPARE(leecher.torrent(added.id)->failedBytes, 0);
    }
    leecher.diskIo()->detach(m_v1.hashes);
    QVERIFY(!leecher.diskIo()->attached(m_v1.hashes));
    // a deferred verdict still queued lands after the session is gone: dropped, no crash
    leecher.stop();
    seeder.stop();
    QTest::qWait(50);
}

void tst_BtLocalSwarm::resumeAfterRestart()
{
    // the leecher of seedAndLeech has resume data now
    BtSession again;
    QSignalSpy added(&again, &BtSession::torrentAdded);
    again.start(settingsIn(m_dir, QStringLiteral("leech")));
    QTRY_VERIFY_WITH_TIMEOUT(added.count() > 0, 10'000);
    const QString id = added.first().first().toString();
    QTRY_VERIFY_WITH_TIMEOUT(again.torrent(id).has_value() && again.torrent(id)->state == BtState::Seeding, 10'000);
    QVERIFY(again.remove(id, false));
    QVERIFY(again.torrents().isEmpty());
    again.stop();
}

void tst_BtLocalSwarm::peersTrackersAndOptions()
{
    BtSession seeder;
    quint16 port = 0;
    startSeeder(seeder, m_v1, port);
    const QString seedId = seeder.torrents().first().id;

    BtTorrentOptions opts;
    opts.uploadLimitKb = 256;
    opts.maxPeers = 20;
    opts.maxUploads = 6;
    opts.ratioMode = BtLimitMode::Custom;
    opts.ratioPercent = 250;
    opts.seedTimeMode = BtLimitMode::Unlimited;
    opts.minSeedsMode = BtLimitMode::Custom;
    opts.minSeeds = 3;
    QVERIFY(seeder.setOptions(seedId, opts));
    const auto got = seeder.options(seedId);
    QVERIFY(got.has_value());
    QCOMPARE(got->uploadLimitKb, 256);
    QCOMPARE(got->downloadLimitKb, 0);
    QCOMPARE(got->maxPeers, 20);
    QCOMPARE(got->maxUploads, 6);
    QCOMPARE(got->ratioMode, BtLimitMode::Custom);
    QCOMPARE(got->ratioPercent, 250);
    QCOMPARE(got->seedTimeMode, BtLimitMode::Unlimited);
    QCOMPARE(got->minSeedsMode, BtLimitMode::Custom);
    QCOMPARE(got->minSeeds, 3);
    QVERIFY(!seeder.options(QStringLiteral("bt:v1:0000000000000000000000000000000000000000")).has_value());

    BtSession leecher;
    leecher.start(settingsIn(m_dir, QStringLiteral("leechPeers")));
    const BtAddResult added = leecher.addMagnet(magnet(m_v1, port));
    QCOMPARE(added.outcome, BtAddOutcome::Added);

    // Loopback ignores rate limits: the transfer is over in moments, so collect what
    // both ends saw meanwhile rather than one snapshot.
    bool sawOutgoingSeed = false;   // the leecher dialled a peer that has everything
    bool sawIncoming = false;       // ... and the seeder saw it come in
    bool sawAvailable = false;      // every piece with at least one peer
    bool sawSeedBitfield = false;   // the seed's piece bitfield: one bit per piece, all set
    QTRY_VERIFY_WITH_TIMEOUT(([&] {
        const auto t = leecher.torrent(added.id);
        for (const auto& p : leecher.peers(added.id)) {
            sawOutgoingSeed = sawOutgoingSeed
                || (p.address.startsWith(QStringLiteral("127.0.0.1:")) && !p.flags.contains(QLatin1Char('I')) && p.progress >= 1.0);
            if (t && t->pieces > 0 && p.progress >= 1.0 && p.have.size() == (t->pieces + 7) / 8) {
                int set = 0;
                for (int i = 0; i < t->pieces; ++i)
                    set += (static_cast<quint8>(p.have[i / 8]) >> (i % 8)) & 1;
                sawSeedBitfield = sawSeedBitfield || set == t->pieces;
            }
        }
        for (const auto& p : seeder.peers(seedId))
            sawIncoming = sawIncoming || p.flags.contains(QLatin1Char('I'));
        const QByteArray avail = leecher.availabilityMap(added.id);
        sawAvailable = sawAvailable
            || (!avail.isEmpty() && std::all_of(avail.cbegin(), avail.cend(), [](char c) { return c != 0; }));
        return sawOutgoingSeed && sawIncoming && sawAvailable && sawSeedBitfield;
    }()), kTimeoutMs);
    QTRY_VERIFY_WITH_TIMEOUT(leecher.torrent(added.id).has_value() && leecher.torrent(added.id)->totalSize == kPayload, 10'000);

    // trackers: add, no duplicate, remove
    const QString url = QStringLiteral("udp://127.0.0.1:9/announce");
    QVERIFY(seeder.addTrackers(seedId, {url, url, QStringLiteral(" ")}));
    QTRY_COMPARE_WITH_TIMEOUT(seeder.trackers(seedId).size(), 1, 5000);
    QCOMPARE(seeder.trackers(seedId).first().url, url);
    QVERIFY(seeder.removeTrackers(seedId, {url}));
    QTRY_VERIFY_WITH_TIMEOUT(seeder.trackers(seedId).isEmpty(), 5000);
    QVERIFY(!seeder.addTrackers(QStringLiteral("bt:v1:0000000000000000000000000000000000000000"), {url}));

    leecher.stop();
    seeder.stop();

    // options survive a restart: speeds in the resume data, seed limits in the JSON
    BtSession again;
    QSignalSpy addedAgain(&again, &BtSession::torrentAdded);
    again.start(settingsIn(m_dir, QStringLiteral("seeder%1").arg(m_seeders)));
    QTRY_VERIFY_WITH_TIMEOUT(addedAgain.count() > 0, 10'000);
    const auto restored = again.options(seedId);
    QVERIFY(restored.has_value());
    QCOMPARE(restored->uploadLimitKb, 256);
    QCOMPARE(restored->maxPeers, 20);
    QCOMPARE(restored->maxUploads, 6);
    QCOMPARE(restored->ratioMode, BtLimitMode::Custom);
    QCOMPARE(restored->ratioPercent, 250);
    QCOMPARE(restored->seedTimeMode, BtLimitMode::Unlimited);
    QCOMPARE(restored->minSeedsMode, BtLimitMode::Custom);
    QCOMPARE(restored->minSeeds, 3);

    // back to the defaults: the JSON entry goes
    QVERIFY(again.setOptions(seedId, BtTorrentOptions{}));
    const auto cleared = again.options(seedId);
    QCOMPARE(cleared->uploadLimitKb, 0);
    QCOMPARE(cleared->maxPeers, 0);
    QCOMPARE(cleared->maxUploads, 0);
    QCOMPARE(cleared->ratioMode, BtLimitMode::Global);
    QCOMPARE(cleared->minSeedsMode, BtLimitMode::Global);
    eMule::BackgroundFileWriter::instance().flush();   // saves are queued (report 43)
    QFile json(m_dir.filePath(QStringLiteral("seeder%1/BT/torrent-options.json").arg(m_seeders)));
    QVERIFY(json.open(QIODevice::ReadOnly));
    QVERIFY(!json.readAll().contains(seedId.toUtf8()));
    again.stop();
}

void tst_BtLocalSwarm::ipFilterBlocksPeer()
{
    BtSession seeder;
    quint16 port = 0;
    startSeeder(seeder, m_v1, port);
    QVERIFY(port != 0);

    BtSession leecher;
    // set before start: the session keeps it across start/stop
    leecher.setIpFilter({{0x7F000000u, 0x7FFFFFFFu}}, {});
    leecher.start(settingsIn(m_dir, QStringLiteral("filtered")));
    QSignalSpy finished(&leecher, &BtSession::torrentFinished);
    const BtAddResult added = leecher.addMagnet(magnet(m_v1, port));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(leecher.blockedPeers() > 0, 10'000);
    QTest::qWait(1000);
    QVERIFY(finished.isEmpty());
    QCOMPARE(leecher.torrent(added.id)->done, 0);
    leecher.stop();
    seeder.stop();
}

// #336: a listed peer stays connected and may serve us, but gets nothing until it is let in
void tst_BtLocalSwarm::uploadBlockListStopsUploadsOnly()
{
    const auto watchLoopback = [](BtSettings& s) { s.leechLimits.localPeers = true; };
    BtSession seeder;
    quint16 port = 0;
    seeder.setUploadBlockList({{0x7F000000u, 0x7FFFFFFFu}}, {});
    startSeeder(seeder, m_v1, port, false, watchLoopback);
    QVERIFY(port != 0);
    const QString seedId = seeder.torrents().first().id;
    QSignalSpy banned(&seeder, &BtSession::uploadBanned);

    BtSession leecher;
    BtSettings ls = settingsIn(m_dir, QStringLiteral("blockedLeech"));
    watchLoopback(ls);
    leecher.setUploadBlockList({{0x7F000000u, 0x7FFFFFFFu}}, {});   // its own list: downloads go on
    leecher.start(ls);
    QSignalSpy finished(&leecher, &BtSession::torrentFinished);
    const BtAddResult added = leecher.addMagnet(magnet(m_v1, port));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(!banned.isEmpty(), kTimeoutMs);
    QCOMPARE(banned.first().at(0).toString(), seedId);
    QVERIFY(banned.first().at(1).toString().startsWith(QStringLiteral("127.0.0.1:")));
    QTest::qWait(4000);
    QVERIFY(finished.isEmpty());
    QCOMPARE(leecher.torrent(added.id)->done, 0);
    QTRY_VERIFY(!seeder.peers(seedId).isEmpty());   // still connected
    QCOMPARE(banned.count(), 1);

    seeder.setUploadBlockList({}, {});
    QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), kTimeoutMs);
    QCOMPARE(readDownloaded(leecher, added.id), m_payload);
    leecher.stop();
    seeder.stop();
}

void tst_BtLocalSwarm::leecherClientGetsNoUpload()
{
    const auto tweak = [](BtSettings& s) {
        s.leechLimits.localPeers = true;
        s.banLeecherClients = true;
    };
    BtSession seeder;
    quint16 port = 0;
    startSeeder(seeder, m_v1, port, false, tweak);
    const QString seedId = seeder.torrents().first().id;
    QSignalSpy banned(&seeder, &BtSession::uploadBanned);

    BtSession leecher;
    BtSettings ls = settingsIn(m_dir, QStringLiteral("xunleiLeech"));
    ls.userAgent = QStringLiteral("Xunlei/0.0.1.2");
    leecher.start(ls);
    QSignalSpy finished(&leecher, &BtSession::torrentFinished);
    const BtAddResult added = leecher.addMagnet(magnet(m_v1, port));
    QTRY_VERIFY_WITH_TIMEOUT(!banned.isEmpty(), kTimeoutMs);
    QVERIFY2(banned.first().at(2).toString().contains(QStringLiteral("xunlei")), qPrintable(banned.first().at(2).toString()));
    QTest::qWait(3000);
    QVERIFY(finished.isEmpty());
    QTRY_VERIFY(!seeder.peers(seedId).isEmpty());   // still connected

    // switched off: served again
    BtSettings off = settingsIn(m_dir, QStringLiteral("seeder%1").arg(m_seeders));
    seeder.applySettings(off);
    QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), kTimeoutMs);
    QCOMPARE(readDownloaded(leecher, added.id), m_payload);
    leecher.stop();
    seeder.stop();
}

// a held piece is never reported: to the seeder the peer takes and takes and has nothing
void tst_BtLocalSwarm::hiddenProgressIsBanned()
{
    const auto tweak = [](BtSettings& s) {
        s.leechLimits = {.minTorrentSize = 1024 * 1024, .graceMs = 1000, .banMs = 60'000, .localPeers = true};
        s.antiLeech = true;
    };
    BtSession seeder;
    quint16 port = 0;
    startSeeder(seeder, m_v1, port, false, tweak);
    const QString seedId = seeder.torrents().first().id;
    QSignalSpy banned(&seeder, &BtSession::uploadBanned);

    BtSession honest;
    honest.start(settingsIn(m_dir, QStringLiteral("honestLeech")));
    QSignalSpy honestDone(&honest, &BtSession::torrentFinished);
    honest.addMagnet(magnet(m_v1, port));
    QTRY_VERIFY_WITH_TIMEOUT(!honestDone.isEmpty(), kTimeoutMs);
    QTest::qWait(2500);   // past the grace time
    QVERIFY(banned.isEmpty());
    honest.stop();

    BtSession leecher;
    leecher.start(settingsIn(m_dir, QStringLiteral("hidingLeech")));
    auto hook = std::make_shared<HoldHook>();
    leecher.diskIo()->attach(m_v1.hashes, hook);
    leecher.addMagnet(magnet(m_v1, port));
    QTRY_VERIFY_WITH_TIMEOUT(!banned.isEmpty(), kTimeoutMs);
    QTRY_VERIFY(!seeder.peers(seedId).isEmpty());   // still connected
    qInfo("reason: %s", qPrintable(banned.first().at(2).toString()));
    hook->release();
    leecher.stop();
    seeder.stop();
}

void tst_BtLocalSwarm::privateTorrentIsLeftAlone_data()
{
    QTest::addColumn<bool>("list");
    QTest::addColumn<bool>("clients");
    QTest::addColumn<bool>("behaviour");
    QTest::newRow("IP list") << true << false << false;
    QTest::newRow("client") << false << true << false;
    QTest::newRow("behaviour") << false << false << true;
}

// private tracker (ALT): each check bans with the switch off and none of it counts with it on
void tst_BtLocalSwarm::privateTorrentIsLeftAlone()
{
    QFETCH(const bool, list);
    QFETCH(const bool, clients);
    QFETCH(const bool, behaviour);

    // private seeds serve no metadata, so no magnet: the .torrent, and a tracker naming the seeder
    quint16 port = 0;
    QTcpServer tracker;
    QVERIFY(tracker.listen(QHostAddress::LocalHost));
    connect(&tracker, &QTcpServer::newConnection, this, [&tracker, &port] {
        QTcpSocket* s = tracker.nextPendingConnection();
        connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
        connect(s, &QTcpSocket::readyRead, s, [s, &port] {
            if (!s->peek(64 * 1024).contains("\r\n\r\n"))
                return;
            s->readAll();
            const char peer[] = {127, 0, 0, 1, char(port >> 8), char(port & 0xff)};
            s->write("HTTP/1.0 200 OK\r\n\r\nd8:intervali60e5:peers" + (port ? "6:" + QByteArray(peer, 6) : QByteArray("0:")) + "e");
            s->disconnectFromHost();
        });
    });
    const Torrent priv = makeTorrent(m_seedDir + QStringLiteral("/payload.bin"), m_seedDir, lt::create_torrent::v1_only, true,
                                     QStringLiteral("http://127.0.0.1:%1/announce").arg(tracker.serverPort()));

    const auto tweak = [&](BtSettings& s) {
        s.leechLimits = {.minTorrentSize = 1024 * 1024, .graceMs = 1000, .banMs = 600'000, .localPeers = true};
        s.banLeecherClients = clients;
        s.antiLeech = behaviour;
    };
    BtSession seeder;
    if (list)
        seeder.setUploadBlockList({{0x7F000000u, 0x7FFFFFFFu}}, {});
    startSeeder(seeder, priv, port, false, [&tweak](BtSettings& s) {
        tweak(s);
        s.antiLeechSkipPrivate = false;
    });
    QVERIFY(port != 0);
    QSignalSpy banned(&seeder, &BtSession::uploadBanned);
    const auto leech = [&](BtSession& s, const QString& name) {
        BtSettings ls = settingsIn(m_dir, name + QString::fromLatin1(QTest::currentDataTag()));
        ls.userAgent = QStringLiteral("Xunlei/0.0.1.2");
        s.start(ls);
    };

    BtSession bannedLeech;
    leech(bannedLeech, QStringLiteral("privBanned"));
    auto hook = std::make_shared<HoldHook>();
    bannedLeech.diskIo()->attach(priv.hashes, hook);
    QCOMPARE(bannedLeech.addTorrentFile(priv.bytes).outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(!banned.isEmpty(), kTimeoutMs);
    hook->release();
    bannedLeech.stop();

    // on, the default; a ban of its address by behaviour is still running
    BtSettings on = settingsIn(m_dir, QStringLiteral("seeder%1").arg(m_seeders));
    tweak(on);
    QVERIFY(on.antiLeechSkipPrivate);
    seeder.applySettings(on);
    BtSession served;
    leech(served, QStringLiteral("privServed"));
    QSignalSpy finished(&served, &BtSession::torrentFinished);
    const BtAddResult added = served.addTorrentFile(priv.bytes);
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), kTimeoutMs);
    QCOMPARE(readDownloaded(served, added.id), m_payload);
    QCOMPARE(banned.count(), 1);
    served.stop();
    seeder.stop();
}

// toolbar Disconnect: no tracker request, forced or of a new torrent; peers stay
void tst_BtLocalSwarm::heldTrackersAreNotAsked()
{
    int asked = 0;
    QTcpServer tracker;
    QVERIFY(tracker.listen(QHostAddress::LocalHost));
    connect(&tracker, &QTcpServer::newConnection, this, [&tracker, &asked] {
        QTcpSocket* s = tracker.nextPendingConnection();
        connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
        connect(s, &QTcpSocket::readyRead, s, [s, &asked] {
            if (!s->peek(64 * 1024).contains("\r\n\r\n"))
                return;
            s->readAll();
            ++asked;
            s->write("HTTP/1.0 200 OK\r\n\r\nd8:intervali1800e12:min intervali1e5:peers0:e");
            s->disconnectFromHost();
        });
    });
    const QString url = QStringLiteral("http://127.0.0.1:%1/announce").arg(tracker.serverPort());
    const QString file = m_seedDir + QStringLiteral("/payload.bin");
    const Torrent first = makeTorrent(file, m_seedDir, lt::create_torrent::v1_only, false, url);
    const Torrent second = makeTorrent(file, m_seedDir, lt::create_torrent::v2_only, false, url);

    BtSession seeder;
    BtSettings settings = settingsIn(m_dir, QStringLiteral("heldTrackers"));
    settings.downloadDir = m_seedDir;
    seeder.start(settings);
    const BtAddResult a = seeder.addTorrentFile(first.bytes);
    QCOMPARE(a.outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(asked > 0, 10'000);
    QTRY_VERIFY_WITH_TIMEOUT(seeder.status().listenPort != 0, 10'000);

    BtSession leecher;
    leecher.start(settingsIn(m_dir, QStringLiteral("heldLeecher")));
    // never done: two seeds drop their link
    auto hook = std::make_shared<HoldHook>();
    leecher.diskIo()->attach(first.hashes, hook);
    QCOMPARE(leecher.addMagnet(magnet(first, seeder.status().listenPort)).outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(!seeder.peers(a.id).isEmpty(), 10'000);

    settings.holdTrackers = true;
    seeder.applySettings(settings);
    QTest::qWait(500);   // a request on its way
    const int before = asked;
    QVERIFY(seeder.reannounce(a.id));
    const BtAddResult b = seeder.addTorrentFile(second.bytes);
    QCOMPARE(b.outcome, BtAddOutcome::Added);
    QTest::qWait(12'000);   // past the 10 s timer
    QCOMPARE(asked, before);
    QVERIFY(!seeder.peers(a.id).isEmpty());
    QVERIFY(!seeder.torrent(a.id)->paused);

    // on again: both are asked, nothing else needed
    settings.holdTrackers = false;
    seeder.applySettings(settings);
    QTRY_VERIFY_WITH_TIMEOUT(asked >= before + 2, 15'000);
    hook->release();
}

void tst_BtLocalSwarm::i2pOnlyDropsDirectPeers_data()
{
    QTest::addColumn<bool>("mixed");
    QTest::newRow("strict") << false;
    // mixed: libtorrent lets the redial reach attach_peer, the gate refuses it there
    QTest::newRow("mixed") << true;
}

// switched to I2P only after the add: the direct peer is disconnected and stays out
void tst_BtLocalSwarm::i2pOnlyDropsDirectPeers()
{
    QFETCH(const bool, mixed);
    BtSession seeder;
    quint16 port = 0;
    startSeeder(seeder, m_v1, port, mixed);
    const QString seedId = seeder.torrents().first().id;

    BtSession leecher;
    leecher.start(settingsIn(m_dir, QStringLiteral("leechI2pDrop%1").arg(mixed ? 1 : 0)));
    auto hook = std::make_shared<HoldHook>();
    leecher.diskIo()->attach(m_v1.hashes, hook);
    const BtAddResult added = leecher.addMagnet(magnet(m_v1, port));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(!seeder.peers(seedId).isEmpty() && !leecher.peers(added.id).isEmpty(), kTimeoutMs);

    BtTorrentOptions o = *seeder.options(seedId);
    QCOMPARE(o.i2pMode, BtI2pMode::Direct);
    o.i2pMode = BtI2pMode::I2pOnly;
    QVERIFY(seeder.setOptions(seedId, o));
    QTRY_VERIFY_WITH_TIMEOUT(seeder.peers(seedId).isEmpty(), 5000);
    // the leecher redials: an I2P torrent without mixed mode takes no direct peer
    QTest::qWait(3000);
    QVERIFY(seeder.peers(seedId).isEmpty());

    // a fresh direct peer dials in: the gate refuses it inside attach_peer
    BtSession late;
    late.start(settingsIn(m_dir, QStringLiteral("leechI2pLate%1").arg(mixed ? 1 : 0)));
    QSignalSpy lateFinished(&late, &BtSession::torrentFinished);
    QCOMPARE(late.addMagnet(magnet(m_v1, port)).outcome, BtAddOutcome::Added);
    QTest::qWait(3000);
    QVERIFY(seeder.peers(seedId).isEmpty());
    QVERIFY(lateFinished.isEmpty());

    hook->release();
    late.stop();
    leecher.stop();
    seeder.stop();
}

void tst_BtLocalSwarm::stopAfterMetadata()
{
    BtSession seeder;
    quint16 port = 0;
    startSeeder(seeder, m_v1, port);

    const BtSettings settings = settingsIn(m_dir, QStringLiteral("leechStop"));
    const QString stopsFile = QDir(settings.stateDir).filePath(QStringLiteral("stop-after-metadata.json"));
    QString id;
    {
        BtSession leecher;
        leecher.start(settings);
        QSignalSpy metadata(&leecher, &BtSession::metadataReceived);
        QSignalSpy finished(&leecher, &BtSession::torrentFinished);
        const BtAddResult added = leecher.addMagnet(magnet(m_v1, port), {}, false, std::nullopt, true);
        QCOMPARE(added.outcome, BtAddOutcome::Added);
        id = added.id;
        eMule::BackgroundFileWriter::instance().flush();   // saves are queued (report 43)
        QVERIFY(QFile::exists(stopsFile));

        QTRY_VERIFY_WITH_TIMEOUT(metadata.count() > 0, kTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(leecher.torrent(id)->paused, 5000);
        QVERIFY(!QFile::exists(stopsFile));
        // the file list is there, every file wanted again, nothing of it downloaded
        const auto files = leecher.files(id);
        QCOMPARE(files.size(), 1);
        QCOMPARE(files.first().priority, 4);
        // untick: read back at once, before libtorrent's disk job applied it (report 21)
        QVERIFY(leecher.setFilePriorities(id, {0}));
        QCOMPARE(leecher.files(id).first().priority, 0);
        QTest::qWait(500);
        QCOMPARE(leecher.files(id).first().priority, 0);
        QVERIFY(leecher.setFilePriorities(id, {4}));
        QCOMPARE(leecher.files(id).first().priority, 4);
        QTest::qWait(1000);
        QCOMPARE(leecher.torrent(id)->haveBytes, 0);
        // nothing wanted while stopped: not a finished download
        QCOMPARE(finished.count(), 0);
        leecher.stop();
    }

    // still stopped after a restart; resumed, it downloads
    BtSession again;
    QSignalSpy added(&again, &BtSession::torrentAdded);
    again.start(settings);
    QTRY_VERIFY_WITH_TIMEOUT(added.count() > 0, 10'000);
    QTRY_VERIFY_WITH_TIMEOUT(again.torrent(id).has_value(), 5000);
    QVERIFY(again.torrent(id)->paused);
    QSignalSpy finished(&again, &BtSession::torrentFinished);
    QVERIFY(again.resume(id));
    QTRY_VERIFY_WITH_TIMEOUT(finished.count() > 0, kTimeoutMs);
    QCOMPARE(readDownloaded(again, id), m_payload);
    again.stop();
    seeder.stop();
}

void tst_BtLocalSwarm::addWithWantedFiles()
{
    // a three-file torrent; a search row's file: only it, the others skipped
    const QString root = m_dir.filePath(QStringLiteral("multi"));
    const QString folder = root + QStringLiteral("/set");
    QVERIFY(QDir().mkpath(folder));
    for (const char* name : {"a.bin", "b.bin", "c.bin"}) {
        QFile f(folder + u'/' + QLatin1StringView(name));
        QVERIFY(f.open(QIODevice::WriteOnly));
        QVERIFY(f.write(m_payload.left(64 * 1024)) > 0);
    }
    const Torrent torrent = makeTorrent(folder, root, lt::create_torrent::v1_only);
    const auto ti = lt::load_torrent_buffer(
                        lt::span<char const>(torrent.bytes.constData(), static_cast<std::ptrdiff_t>(torrent.bytes.size())))
                        .ti;
    const auto indexOf = [&ti](const char* name) {
        for (const lt::file_index_t i : ti->layout().file_range())
            if (ti->layout().file_path(i).ends_with(name))
                return static_cast<int>(i);
        return -1;
    };
    QVERIFY(indexOf("b.bin") >= 0 && indexOf("c.bin") >= 0);

    BtSession session;
    session.start(settingsIn(m_dir, QStringLiteral("wanted")));
    const BtAddResult added =
        session.addTorrentFile(torrent.bytes, {}, true, std::nullopt, std::nullopt, {indexOf("b.bin")});
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    const auto priorityOf = [&session, &added](const QString& tail) {
        for (const auto& f : session.files(added.id))
            if (f.path.endsWith(tail))
                return f.priority;
        return -1;
    };
    QCOMPARE(priorityOf(QStringLiteral("a.bin")), 0);
    QCOMPARE(priorityOf(QStringLiteral("b.bin")), 4);
    QCOMPARE(priorityOf(QStringLiteral("c.bin")), 0);

    // another file row of the same torrent: switched on in the listed one
    const BtAddResult again = session.addTorrentFile(torrent.bytes, {}, true, std::nullopt, std::nullopt, {indexOf("c.bin")});
    QCOMPARE(again.outcome, BtAddOutcome::Duplicate);
    QCOMPARE(again.id, added.id);
    QCOMPARE(priorityOf(QStringLiteral("a.bin")), 0);
    QCOMPARE(priorityOf(QStringLiteral("b.bin")), 4);
    QCOMPARE(priorityOf(QStringLiteral("c.bin")), 4);
    session.stop();
}

void tst_BtLocalSwarm::previewFetchesWhatIsRead()
{
    // a video, and a larger archive with a skipped file beside it
    const QString root = m_dir.filePath(QStringLiteral("preview"));
    const QString folder = root + QStringLiteral("/set");
    QVERIFY(QDir().mkpath(folder));
    const auto write = [&folder](const char* name, qint64 size) {
        QByteArray data(size, Qt::Uninitialized);
        QRandomGenerator rng{quint32(size)};
        for (auto& b : data)
            b = static_cast<char>(rng.generate() & 0xff);
        QFile f(folder + u'/' + QLatin1StringView(name));
        return f.open(QIODevice::WriteOnly) && f.write(data) == size;
    };
    QVERIFY(write("a.zip", 6 * 1024 * 1024));
    QVERIFY(write("b.mkv", 2 * 1024 * 1024));
    QVERIFY(write("c.zip", 1024 * 1024));
    const Torrent torrent = makeTorrent(folder, root, lt::create_torrent::v1_only);

    BtSession seeder;
    seeder.start(settingsIn(m_dir, QStringLiteral("previewSeed")));
    const BtAddResult seed = seeder.addTorrentFile(torrent.bytes, root);
    QTRY_VERIFY_WITH_TIMEOUT(seeder.torrent(seed.id) && seeder.torrent(seed.id)->state == BtState::Seeding, kTimeoutMs);
    QTRY_VERIFY_WITH_TIMEOUT(seeder.status().listenPort != 0, 5000);

    // slow enough to see the order
    BtTorrentOptions slow;
    slow.uploadLimitKb = 512;
    QVERIFY(seeder.setOptions(seed.id, slow));

    BtSession leecher;
    leecher.start(settingsIn(m_dir, QStringLiteral("previewLeech")));
    const BtAddResult added = leecher.addMagnet(magnet(torrent, seeder.status().listenPort));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(leecher.filePreview(added.id, -1, false).has_value(), kTimeoutMs);
    int zip = -1;
    int skipped = -1;
    for (const auto& f : leecher.files(added.id)) {
        if (f.path.endsWith(QLatin1String("a.zip")))
            zip = f.index;
        if (f.path.endsWith(QLatin1String("c.zip")))
            skipped = f.index;
    }
    QVERIFY(zip >= 0 && skipped >= 0);
    QCOMPARE(leecher.filePreview(added.id, -1, false)->name, QStringLiteral("b.mkv"));   // not the larger zip
    QVERIFY(!leecher.filePreview(added.id, 99, false));

    // no more of it comes: told, not waited for
    QList<int> prio(leecher.files(added.id).size(), 4);
    prio[skipped] = 0;
    // libtorrent applies the file priorities later, on top of the preview's: those come back
    QVERIFY(leecher.filePreview(added.id, zip, true).has_value());
    QVERIFY(leecher.setFilePriorities(added.id, prio));
    QTRY_VERIFY_WITH_TIMEOUT(leecher.filePreview(added.id, skipped, false)->skipped
                                 || leecher.filePreview(added.id, skipped, false)->complete, kTimeoutMs);

    // the archive's two ends, polled by two readers at once, before its middle
    const qint64 size = 6 * 1024 * 1024;
    const auto endsHere = [&] {
        const auto p = leecher.filePreview(added.id, zip, true);
        return p && (p->gaps.isEmpty() || (p->gaps.first().first > 0 && p->gaps.last().second < size - 1));
    };
    QTRY_VERIFY_WITH_TIMEOUT(endsHere(), kTimeoutMs);
    const auto p = leecher.filePreview(added.id, zip, false);
    QVERIFY(!p->complete && !p->gaps.isEmpty());
    for (const auto& [from, to] : p->gaps)
        QVERIFY(from <= to);

    // a player at the start and one at the end: both served, then the whole file
    const auto playersDone = [&] {
        const auto tail = leecher.streamFrom(added.id, zip, size - 1024, true);
        const auto head = leecher.streamFrom(added.id, zip, 0, true);
        return tail && head && head->complete;
    };
    QTRY_VERIFY_WITH_TIMEOUT(playersDone(), kTimeoutMs);
    leecher.stop();
    seeder.stop();
}

void tst_BtLocalSwarm::previewPiecesComeFirst()
{
    // "Try to download preview chunks first": 9.28 MiB at each end of a video, then its middle
    // libtorrent takes up to 8 MiB in a row from a fast peer, beyond an end too: a middle much larger
    constexpr int kPieces = 384;
    constexpr int kEnd = 38;   // pieces
    const QString root = m_dir.filePath(QStringLiteral("previewFirst"));
    QVERIFY(QDir().mkpath(root));
    const QString file = root + QStringLiteral("/movie.mkv");
    {
        QByteArray data(qsizetype(kPieces) * kPieceLength, Qt::Uninitialized);
        QRandomGenerator rng(7);
        rng.fillRange(reinterpret_cast<quint32*>(data.data()), data.size() / 4);
        QFile f(file);
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write(data) == data.size());
    }
    const Torrent torrent = makeTorrent(file, root, lt::create_torrent::v1_only);

    BtSession seeder;
    seeder.start(settingsIn(m_dir, QStringLiteral("previewFirstSeed")));
    const BtAddResult seed = seeder.addTorrentFile(torrent.bytes, root);
    QTRY_VERIFY_WITH_TIMEOUT(seeder.torrent(seed.id) && seeder.torrent(seed.id)->state == BtState::Seeding, kTimeoutMs);
    QTRY_VERIFY_WITH_TIMEOUT(seeder.status().listenPort != 0, 5000);
    BtTorrentOptions slow;   // slow enough to see the order
    slow.uploadLimitKb = 8 * 1024;
    QVERIFY(seeder.setOptions(seed.id, slow));

    BtSession leecher;
    BtSettings settings = settingsIn(m_dir, QStringLiteral("previewFirstLeech"));
    settings.previewPiecesFirst = true;
    leecher.start(settings);
    QList<int> order;
    connect(&leecher, &BtSession::pieceResult, this, [&order](const QString&, int piece, bool ok) {
        if (ok)
            order << piece;
    });
    const BtAddResult added = leecher.addMagnet(magnet(torrent, seeder.status().listenPort));
    QCOMPARE(added.outcome, BtAddOutcome::Added);

    // no preview is asked for: the order comes from the priorities alone
    const auto endsMissing = [&order] {
        int n = 2 * kEnd;
        for (const int p : std::as_const(order))
            n -= p < kEnd || p >= kPieces - kEnd ? 1 : 0;
        return n;
    };
    QTRY_VERIFY_WITH_TIMEOUT(endsMissing() == 0, kTimeoutMs);
    const auto middle = order.size() - 2 * kEnd;
    QStringList came;
    for (const int p : std::as_const(order))
        came << QString::number(p);
    QVERIFY2(middle < (kPieces - 2 * kEnd) / 2,
             qPrintable(QStringLiteral("%1 middle pieces came before the ends: %2").arg(middle).arg(came.join(u' '))));
    leecher.stop();
    seeder.stop();
}

void tst_BtLocalSwarm::seedLimitStopsPartialTorrent()
{
    // two files of several pieces: wanting one leaves the torrent Finished, never Seeding
    const QString root = m_dir.filePath(QStringLiteral("limit"));
    const QString folder = root + QStringLiteral("/set");
    QVERIFY(QDir().mkpath(folder));
    const qsizetype fileSize = kPieceLength * 3;
    QVERIFY(m_payload.size() >= fileSize * 2);
    for (int i = 0; i < 2; ++i) {
        QFile f(folder + QStringLiteral("/%1.bin").arg(i));
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write(m_payload.mid(i * fileSize, fileSize)), fileSize);
    }
    const Torrent torrent = makeTorrent(folder, root, lt::create_torrent::v1_only);

    BtSession full;
    full.start(settingsIn(m_dir, QStringLiteral("limitFull")));
    const BtAddResult source = full.addTorrentFile(torrent.bytes, root);
    QCOMPARE(source.outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(full.torrent(source.id) && full.torrent(source.id)->state == BtState::Seeding, kTimeoutMs);
    QTRY_VERIFY_WITH_TIMEOUT(full.status().listenPort != 0, 5000);

    BtSettings limited = settingsIn(m_dir, QStringLiteral("limitPartial"));
    limited.seedRatioPercent = 1;
    BtSession partial;
    partial.start(limited);
    QTRY_VERIFY_WITH_TIMEOUT(partial.status().listenPort != 0, 5000);
    const BtAddResult added = partial.addMagnet(magnet(torrent, full.status().listenPort) + QStringLiteral("&so=0"));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(partial.torrent(added.id) && partial.torrent(added.id)->state == BtState::Finished, kTimeoutMs);

    // a pause and resume below the limit must not switch the limit off
    QVERIFY(partial.pause(added.id));
    QTRY_VERIFY_WITH_TIMEOUT(partial.torrent(added.id)->paused, 5000);
    QVERIFY(partial.resume(added.id));
    QTRY_VERIFY_WITH_TIMEOUT(!partial.torrent(added.id)->paused, 5000);

    full.stop();
    BtSession leech;
    leech.start(settingsIn(m_dir, QStringLiteral("limitLeech")));
    QCOMPARE(leech.addMagnet(magnet(torrent, partial.status().listenPort)).outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(partial.torrent(added.id)->paused, kTimeoutMs);
    leech.stop();

    // the scheduler's resume leaves the limit on
    QVERIFY(partial.resume(added.id, false));
    QTRY_VERIFY_WITH_TIMEOUT(!partial.torrent(added.id)->paused, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(partial.torrent(added.id)->paused, 5000);

    // the user's resume at the limit seeds on
    QVERIFY(partial.resume(added.id));
    QTRY_VERIFY_WITH_TIMEOUT(!partial.torrent(added.id)->paused, 5000);
    QTest::qWait(2500);
    QVERIFY(!partial.torrent(added.id)->paused);
    partial.stop();

    // report 108: ... over a restart too, the state read at once or on a worker (daemon)
    const auto restart = [&](BtSession& s, bool background) {
        s.setBackgroundResumeReads(background);
        s.start(limited);
        QTRY_VERIFY_WITH_TIMEOUT(!s.isResuming(added.id) && s.torrent(added.id)
                                     && s.torrent(added.id)->state == BtState::Finished, kTimeoutMs);
    };
    for (const bool background : {false, true}) {
        BtSession again;
        restart(again, background);
        if (QTest::currentTestFailed())
            return;
        QTest::qWait(2500);
        QVERIFY(!again.torrent(added.id)->paused);
        again.stop();
    }

    // other global limits while it was off: they apply again, and the override is gone for good
    const QString overrides = QDir(limited.stateDir).filePath(QStringLiteral("seed-limit-override.json"));
    eMule::BackgroundFileWriter::instance().flush();
    QVERIFY(QFileInfo::exists(overrides));
    limited.seedRatioPercent = 2;
    BtSession changed;
    restart(changed, true);
    if (QTest::currentTestFailed())
        return;
    QTRY_VERIFY_WITH_TIMEOUT(changed.torrent(added.id)->paused, 5000);
    changed.stop();
    eMule::BackgroundFileWriter::instance().flush();
    QVERIFY(!QFileInfo::exists(overrides));
}

void tst_BtLocalSwarm::moveStorageTakesTheFiles()
{
    // "Move to" (#187): a seeding torrent's files go to the folder, it seeds on from there,
    // and a restart keeps the new place
    const QString name = QStringLiteral("mover");
    const QString from = m_dir.filePath(name + QStringLiteral("/from"));
    const QString to = m_dir.filePath(name + QStringLiteral("/to"));
    QVERIFY(QDir().mkpath(from));
    QVERIFY(QFile::copy(m_seedDir + QStringLiteral("/payload.bin"), from + QStringLiteral("/payload.bin")));

    BtSession s;
    s.start(settingsIn(m_dir, name));
    const BtAddResult r = s.addTorrentFile(m_v1.bytes, from);
    QCOMPARE(r.outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(s.torrent(r.id).has_value() && s.torrent(r.id)->state == BtState::Seeding, kTimeoutMs);

    QVERIFY(!s.moveStorage(QStringLiteral("bt:v1:0000000000000000000000000000000000000000"), to));
    QSignalSpy changed(&s, &BtSession::torrentChanged);
    QVERIFY(s.moveStorage(r.id, to));
    QTRY_VERIFY_WITH_TIMEOUT(QDir::cleanPath(s.torrent(r.id)->savePath) == QDir::cleanPath(to), kTimeoutMs);
    QTRY_VERIFY_WITH_TIMEOUT(s.torrent(r.id)->state == BtState::Seeding, kTimeoutMs);
    QVERIFY(!QFileInfo::exists(from + QStringLiteral("/payload.bin")));
    QCOMPARE(readDownloaded(s, r.id), m_payload);
    QVERIFY(changed.count() > 0);
    QVERIFY(s.moveStorage(r.id, to));   // already there: nothing to do
    s.stop();

    BtSession again;
    QSignalSpy added(&again, &BtSession::torrentAdded);
    again.start(settingsIn(m_dir, name));
    QTRY_VERIFY_WITH_TIMEOUT(added.count() > 0, 10'000);
    QTRY_VERIFY_WITH_TIMEOUT(again.torrent(r.id).has_value() && again.torrent(r.id)->state == BtState::Seeding, kTimeoutMs);
    QCOMPARE(QDir::cleanPath(again.torrent(r.id)->savePath), QDir::cleanPath(to));
    again.stop();
}

void tst_BtLocalSwarm::moveStorageClearsAWriteError()
{
    // a download that cannot write (as with a full disk) stops with an error; moved to a
    // folder that takes it, the error goes and it finishes there
    BtSession seeder;
    quint16 port = 0;
    startSeeder(seeder, m_v1, port);

    const QString name = QStringLiteral("stuck");
    BtSettings settings = settingsIn(m_dir, name);
    QVERIFY(QDir().mkpath(settings.downloadDir));
    QVERIFY(QFile::setPermissions(settings.downloadDir, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
    const auto restore = qScopeGuard([&] {
        QFile::setPermissions(settings.downloadDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    });
    if (QFile probe(settings.downloadDir + QStringLiteral("/probe")); probe.open(QIODevice::WriteOnly)) {
        probe.close();
        probe.remove();
        QSKIP("a read-only folder takes files here (root, or no POSIX permissions)");
    }

    BtSession leecher;
    leecher.start(settings);
    QSignalSpy finished(&leecher, &BtSession::torrentFinished);
    const BtAddResult added = leecher.addMagnet(magnet(m_v1, port));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTRY_VERIFY2_WITH_TIMEOUT(leecher.torrent(added.id).has_value() && leecher.torrent(added.id)->state == BtState::Error,
                              qPrintable(QStringLiteral("state %1 error '%2'").arg(int(leecher.torrent(added.id)->state)).arg(leecher.torrent(added.id)->error)),
                              kTimeoutMs);
    QVERIFY(!leecher.torrent(added.id)->error.isEmpty());   // the list says why
    QCOMPARE(finished.count(), 0);

    const QString roomy = m_dir.filePath(name + QStringLiteral("/roomy"));
    QVERIFY(leecher.moveStorage(added.id, roomy));
    QTRY_VERIFY_WITH_TIMEOUT(finished.count() > 0, kTimeoutMs);
    QCOMPARE(QDir::cleanPath(leecher.torrent(added.id)->savePath), QDir::cleanPath(roomy));
    QCOMPARE(readDownloaded(leecher, added.id), m_payload);
    leecher.stop();
    seeder.stop();
}

// mixed I2P: a magnet's private flag is unknown, so the list waits for metadata
void tst_BtLocalSwarm::magnetI2pListWaitsForMetadata()
{
    const auto hasI2p = [](const BtSession& s, const QString& id) {
        const auto list = s.trackers(id);
        return std::ranges::any_of(list, [](const auto& t) { return t.url.contains(QLatin1StringView(".i2p")); });
    };
    const QString ownTracker = QStringLiteral("&tr=http%3A%2F%2F127.0.0.1%3A9%2Fannounce");
    BtSettings settings = settingsIn(m_dir, QStringLiteral("leechI2pList"));
    settings.i2pEnabled = true;
    settings.i2pMixed = true;
    settings.i2pTrackers = {QStringLiteral("http://tracker.example.i2p/a")};

    // public: list added once metadata proves it
    {
        BtSession seeder;
        quint16 port = 0;
        startSeeder(seeder, m_v1, port);
        BtSession leecher;
        leecher.start(settings);
        QSignalSpy metadata(&leecher, &BtSession::metadataReceived);
        const BtAddResult added = leecher.addMagnet(magnet(m_v1, port) + ownTracker, {}, false);
        QCOMPARE(added.outcome, BtAddOutcome::Added);
        QVERIFY(!hasI2p(leecher, added.id));
        QTRY_VERIFY_WITH_TIMEOUT(metadata.count() > 0, kTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(hasI2p(leecher, added.id), 5000);
        leecher.remove(added.id, true);
        leecher.stop();
        seeder.stop();
    }

    // private: libtorrent seeds don't serve its metadata, the list never goes out
    const Torrent priv = makeTorrent(m_seedDir + QStringLiteral("/payload.bin"), m_seedDir, lt::create_torrent::v1_only, true);
    BtSession seeder;
    quint16 port = 0;
    startSeeder(seeder, priv, port);
    BtSession leecher;
    leecher.start(settings);
    const BtAddResult added = leecher.addMagnet(magnet(priv, port) + ownTracker, {}, false);
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTest::qWait(3000);
    QVERIFY(!hasI2p(leecher, added.id));
    leecher.stop();
    seeder.stop();
}

void tst_BtLocalSwarm::magnetDefaultTrackersWaitForMetadata()
{
    const QString kDefault = QStringLiteral("udp://default.example:6969/announce");
    const auto hasDefault = [&kDefault](const BtSession& s, const QString& id) {
        const auto list = s.trackers(id);
        return std::ranges::any_of(list, [&kDefault](const auto& t) { return t.url == kDefault; });
    };
    const QString ownTracker = QStringLiteral("&tr=http%3A%2F%2F127.0.0.1%3A9%2Fannounce");
    BtSettings settings = settingsIn(m_dir, QStringLiteral("leechDefaultTrackers"));
    settings.defaultTrackers = {kDefault};

    // public: the defaults once metadata proves it, in a tier after the torrent's
    {
        BtSession seeder;
        quint16 port = 0;
        startSeeder(seeder, m_v1, port);
        BtSession leecher;
        leecher.start(settings);
        QSignalSpy metadata(&leecher, &BtSession::metadataReceived);
        const BtAddResult added = leecher.addMagnet(magnet(m_v1, port) + ownTracker, {}, false);
        QCOMPARE(added.outcome, BtAddOutcome::Added);
        QVERIFY(!hasDefault(leecher, added.id));
        QTRY_VERIFY_WITH_TIMEOUT(metadata.count() > 0, kTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(hasDefault(leecher, added.id), 5000);
        const auto list = leecher.trackers(added.id);
        QCOMPARE(list.size(), 2);
        QVERIFY(list.at(1).tier > list.at(0).tier);
        leecher.remove(added.id, true);
        leecher.stop();
        seeder.stop();
    }

    // private: never
    const Torrent priv = makeTorrent(m_seedDir + QStringLiteral("/payload.bin"), m_seedDir, lt::create_torrent::v1_only, true);
    BtSession seeder;
    quint16 port = 0;
    startSeeder(seeder, priv, port);
    BtSession leecher;
    leecher.start(settings);
    const BtAddResult added = leecher.addMagnet(magnet(priv, port) + ownTracker, {}, false);
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTest::qWait(3000);
    QVERIFY(!hasDefault(leecher, added.id));
    leecher.stop();
    seeder.stop();
}

void tst_BtLocalSwarm::startSeeder(BtSession& seeder, const Torrent& torrent, quint16& port, bool i2pMixed,
                                   const std::function<void(BtSettings&)>& tweak)
{
    port = 0;
    // a state dir of its own: one of an earlier test would resume the torrent
    BtSettings s = settingsIn(m_dir, QStringLiteral("seeder%1").arg(++m_seeders));
    if (i2pMixed) {
        // no SAM bridge (port 0): only allow_i2p_mixed matters
        s.i2pEnabled = true;
        s.i2pMixed = true;
    }
    if (tweak)
        tweak(s);
    seeder.start(s);
    const BtAddResult r = seeder.addTorrentFile(torrent.bytes, m_seedDir);
    QCOMPARE(r.outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(seeder.torrent(r.id).has_value() && seeder.torrent(r.id)->state == BtState::Seeding, kTimeoutMs);
    QTRY_VERIFY_WITH_TIMEOUT(seeder.status().listenPort != 0, 5000);
    port = seeder.status().listenPort;
}

QString tst_BtLocalSwarm::magnet(const Torrent& torrent, quint16 port)
{
    const auto& v1 = torrent.hashes.v1;
    const QByteArray hex = QByteArray(reinterpret_cast<const char*>(v1.data()), static_cast<qsizetype>(v1.size())).toHex();
    return QStringLiteral("magnet:?xt=urn:btih:%1&dn=payload.bin&x.pe=127.0.0.1:%2").arg(QString::fromLatin1(hex)).arg(port);
}

QByteArray tst_BtLocalSwarm::readDownloaded(const BtSession& s, const QString& id) const
{
    const auto row = s.torrent(id);
    if (!row)
        return {};
    QFile f(row->savePath + QStringLiteral("/payload.bin"));
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return f.readAll();
}

// A changed slot limit moves the running uploads, and a peer without a slot gets nothing
// (fix-upload-slot-limits.patch, allowed_fast_set_size 0). Plain libtorrent sessions with the
// app's settings: loopback peers need no slot unless the class filter says otherwise.
void tst_BtLocalSwarm::uploadSlotLimitsHold()
{
    constexpr int kPeers = 8;
    const auto packOf = [this](const QString& name) {
        BtSettings s = settingsIn(m_dir, name);
        // not 0: libtorrent wants the OS's TCP port for UDP too and gives up where Windows
        // reserves it (Hyper-V/WinNAT port ranges). BtSession picks one itself
        s.listenPort = quint16(eMule::testing::freePort());
        lt::settings_pack p = BtSettingsMap::toPack(s);
        p.set_bool(lt::settings_pack::allow_multiple_connections_per_ip, true);
        return p;
    };
    lt::settings_pack seedPack = packOf(QStringLiteral("slotSeed"));
    seedPack.set_int(lt::settings_pack::upload_rate_limit, 200 * 1024);   // the transfer outlasts the test
    lt::session seeder{lt::session_params(seedPack)};
    lt::ip_filter classes;
    classes.add_rule(lt::make_address("0.0.0.0"), lt::make_address("255.255.255.255"),
                     1u << static_cast<std::uint32_t>(lt::session::global_peer_class_id));
    seeder.set_peer_class_filter(classes);

    const auto params = [this](const QString& dir) {
        lt::add_torrent_params p = lt::load_torrent_buffer(
            lt::span<char const>(m_v1.bytes.constData(), static_cast<std::ptrdiff_t>(m_v1.bytes.size())));
        p.save_path = dir.toStdString();
        p.flags &= ~(lt::torrent_flags::auto_managed | lt::torrent_flags::paused);
        return p;
    };
    lt::add_torrent_params seedParams = params(m_seedDir);
    seedParams.max_uploads = 5;
    const lt::torrent_handle h = seeder.add_torrent(seedParams);
    QTRY_VERIFY_WITH_TIMEOUT(h.status().is_seeding && seeder.listen_port() != 0, 10'000);

    std::vector<std::unique_ptr<lt::session>> leechers;
    for (int i = 0; i < kPeers; ++i) {
        const QString name = QStringLiteral("slotLeech%1").arg(i);
        auto s = std::make_unique<lt::session>(lt::session_params(packOf(name)));
        lt::add_torrent_params p = params(m_dir.filePath(name));
        p.peers.emplace_back(lt::make_address("127.0.0.1"), seeder.listen_port());
        s->add_torrent(p);
        leechers.push_back(std::move(s));
    }

    const auto peers = [&h] {
        std::vector<lt::peer_info> v;
        h.get_peer_info(v);
        return v;
    };
    const auto open = [&peers] {
        const auto v = peers();
        return static_cast<int>(std::ranges::count_if(v, [](const lt::peer_info& p) { return !(p.flags & lt::peer_info::choked); }));
    };
    const auto waiting = [&peers] {
        const auto v = peers();
        return static_cast<int>(std::ranges::count_if(v, [](const lt::peer_info& p) {
            return static_cast<bool>(p.flags & lt::peer_info::remote_interested); }));
    };
    QTRY_COMPARE_WITH_TIMEOUT(waiting(), kPeers, 15'000);
    QTRY_COMPARE_WITH_TIMEOUT(open(), 5, 5'000);
    QTest::qWait(2000);
    const auto now = peers();
    QCOMPARE(std::ranges::count_if(now, [](const lt::peer_info& p) { return p.total_upload > 0; }), 5);

    h.set_max_uploads(2);   // lowered: the slots above it close
    QTRY_COMPARE_WITH_TIMEOUT(open(), 2, 5'000);
    h.set_max_uploads(6);   // raised: handed out
    QTRY_COMPARE_WITH_TIMEOUT(open(), 6, 5'000);

    const auto setGlobal = [&seeder](int limit) {
        lt::settings_pack p;
        p.set_int(lt::settings_pack::unchoke_slots_limit, limit);
        seeder.apply_settings(std::move(p));
    };
    setGlobal(3);
    // one of the 3 is the optimistic slot, filled every 30 s only
    QTRY_VERIFY_WITH_TIMEOUT(open() == 2 || open() == 3, 5'000);
    setGlobal(-1);   // no session limit: the torrent's own still holds, and follows a change
    QTRY_COMPARE_WITH_TIMEOUT(open(), 6, 5'000);
    h.set_max_uploads(2);
    QTRY_COMPARE_WITH_TIMEOUT(open(), 2, 5'000);
    h.set_max_uploads(4);
    QTRY_COMPARE_WITH_TIMEOUT(open(), 4, 5'000);

    // the 4 slots don't stay with whoever came first (fix-upload-slot-rotation.patch): each of
    // the peers gets its turn, never more than 4 at once
    std::map<int, qint64> before;
    for (const lt::peer_info& p : peers())
        before[p.remote_endpoint().port()] = p.total_upload;
    lt::settings_pack fast;
    fast.set_int(lt::settings_pack::unchoke_interval, 1);
    fast.set_int(lt::settings_pack::optimistic_unchoke_interval, 2);
    seeder.apply_settings(std::move(fast));
    int most = 0;
    const auto served = [&] {
        most = std::max(most, open());
        const auto v = peers();
        return static_cast<int>(std::ranges::count_if(v, [&](const lt::peer_info& p) {
            return p.total_upload > before[p.remote_endpoint().port()]; }));
    };
    QTRY_COMPARE_WITH_TIMEOUT(served(), kPeers, 30'000);
    QVERIFY2(most <= 4, qPrintable(QString::number(most)));
}

// a read that hangs (a slow network mount) holds neither the stop nor, once it returns, the
// reads queued behind it
void tst_BtLocalSwarm::stopDoesNotWaitForAHungRead()
{
#ifdef Q_OS_WIN
    QSKIP("needs a FIFO");
#else
    HungSeeder hung;
    startHungSeeder(hung);
    if (QTest::currentTestFailed())
        return;

    QElapsedTimer took;
    took.start();
    hung.seeder->stopInBackground();
    QVERIFY2(took.elapsed() < 8000, qPrintable(QString::number(took.elapsed())));
    QVERIFY(!hung.seeder->isRunning());
    QTest::qWait(3000);   // trackers and peers are done by now
    QVERIFY(hung.seeder->isClosing());   // the hung read

    hung.release();
    QTRY_VERIFY_WITH_TIMEOUT(!hung.seeder->isClosing(), 10'000);
    QCOMPARE(hung.seeder->openDiskJobs(), QString());
#endif
}

// the core's end: a hung read is left behind, with the session and its threads
void tst_BtLocalSwarm::quitLeavesAHungRead()
{
#ifdef Q_OS_WIN
    QSKIP("needs a FIFO");
#else
    HungSeeder hung;
    startHungSeeder(hung);
    if (QTest::currentTestFailed())
        return;

    hung.seeder->stopInBackground();
    QElapsedTimer took;
    took.start();
    QVERIFY(!hung.seeder->waitForWrites());
    QVERIFY2(took.elapsed() < 5000, qPrintable(QString::number(took.elapsed())));
    QVERIFY(hung.seeder->isClosing());
    const QString open = hung.seeder->openDiskJobs();
    QVERIFY2(open.contains(QStringLiteral("read")) && open.contains(m_seedDir) && !open.contains(QStringLiteral("write")),
             qPrintable(open));
    took.restart();
    hung.seeder.reset();   // no wait here either
    QVERIFY2(took.elapsed() < 1000, qPrintable(QString::number(took.elapsed())));
    hung.release();
    QTest::qWait(1000);   // the threads left behind end on their own, without the session
#endif
}

// the same hung read with a downloaded piece not on disk yet: the end waits for that
void tst_BtLocalSwarm::quitWaitsForAPendingWrite()
{
#ifdef Q_OS_WIN
    QSKIP("needs a FIFO");
#else
    const QString otherDir = m_dir.filePath(QStringLiteral("other"));
    QVERIFY(QDir().mkpath(otherDir));
    QFile other(otherDir + QStringLiteral("/other.bin"));
    QVERIFY(other.open(QIODevice::WriteOnly));
    const QByteArray data = m_payload.first(4 * kPieceLength);
    QCOMPARE(other.write(data), data.size());
    other.close();
    const Torrent torrent = makeTorrent(other.fileName(), otherDir, lt::create_torrent::v1_only);

    HungSeeder hung;
    QString id;
    // one disk thread: the hung read keeps every write in the cache
    startHungSeeder(hung, 1, [&](BtSession& s) {
        const BtAddResult r = s.addTorrentFile(torrent.bytes);
        QCOMPARE(r.outcome, BtAddOutcome::Added);
        id = r.id;
        QTRY_VERIFY_WITH_TIMEOUT(s.torrent(id) && s.torrent(id)->state == BtState::Downloading, 10'000);
    });
    if (QTest::currentTestFailed())
        return;
    const QString target = hung.seeder->torrent(id)->savePath + QStringLiteral("/other.bin");
    QVERIFY(hung.seeder->addPiece(id, 1, data.mid(kPieceLength, kPieceLength)));
    QTRY_VERIFY_WITH_TIMEOUT(hung.seeder->openDiskJobs().contains(QStringLiteral("write")), 5'000);

    hung.seeder->stopInBackground();
    QElapsedTimer took;
    took.start();
    std::thread later([&hung] {
        std::this_thread::sleep_for(std::chrono::seconds(6));
        hung.release();
    });
    const auto joined = qScopeGuard([&later] { later.join(); });
    // true or false: what is left once the write is done does not matter
    static_cast<void>(hung.seeder->waitForWrites());
    const qint64 ms = took.elapsed();
    QVERIFY2(ms >= 5500 && ms < 12'000, qPrintable(QString::number(ms)));
    QFile f(target);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QVERIFY(f.seek(kPieceLength));
    QCOMPARE(f.read(kPieceLength), data.mid(kPieceLength, kPieceLength));
#endif
}

// which jobs hold the end of the core
void tst_BtLocalSwarm::diskJobsThatMustFinish()
{
    using Kind = BtDiskJobs::Kind;
    BtDiskJobs jobs;
    QVERIFY(!jobs.allStopped());   // the session still runs
    jobs.setEnding();
    QVERIFY(jobs.allStopped() && jobs.mustFinish() == 0 && jobs.summary().isEmpty());
    const auto place = jobs.addPlace("/nas");
    QVERIFY(!jobs.allStopped());
    auto r1 = BtDiskJobs::begin(place, Kind::Read);
    auto r2 = BtDiskJobs::begin(place, Kind::Read);
    auto hash = BtDiskJobs::begin(place, Kind::Hash);
    QCOMPARE(jobs.mustFinish(), 0);
    auto write = BtDiskJobs::begin(place, Kind::Write);
    const auto copy = write;
    QCOMPARE(jobs.mustFinish(), 1);
    QCOMPARE(jobs.summary(), QStringLiteral("1 write, 2 reads, 1 hash check (/nas)"));
    write.reset();
    QCOMPARE(jobs.mustFinish(), 1);   // the copy

    // blocks of files left out: the part file's index must be saved, once
    QCOMPARE(place->closeKind(), Kind::Close);
    place->noteWrite();
    QCOMPARE(place->closeKind(), Kind::Close);   // no part file
    place->setPartFile();
    QCOMPARE(place->closeKind(), Kind::PartFile);
    auto close = BtDiskJobs::begin(place, place->closeKind());
    QCOMPARE(jobs.mustFinish(), 2);
    place->noteWrite();   // after the close was asked: not in that index
    close.reset();
    QCOMPARE(place->closeKind(), Kind::PartFile);
    BtDiskJobs::begin(place, place->closeKind()).reset();
    QCOMPARE(place->closeKind(), Kind::Close);
    place->setStopped();
    QVERIFY(jobs.allStopped());
    place->noteWrite();   // it was a pause: resumed since
    QVERIFY(!jobs.allStopped());
    place->setStopped();
    QVERIFY(jobs.allStopped());
}

#ifndef Q_OS_WIN
void tst_BtLocalSwarm::startHungSeeder(HungSeeder& hung, int diskThreads, const std::function<void(BtSession&)>& before)
{
    hung.file = m_seedDir + QStringLiteral("/payload.bin");
    hung.aside = m_dir.filePath(QStringLiteral("payload.aside"));
    hung.seeder = std::make_unique<BtSession>();
    BtSession& seeder = *hung.seeder;
    quint16 port = 0;
    startSeeder(seeder, m_v1, port);
    if (QTest::currentTestFailed())
        return;
    BtSettings settings = settingsIn(m_dir, QStringLiteral("seeder%1").arg(m_seeders));
    settings.diskThreads = diskThreads;
    // a restart from resume data: no file open yet
    seeder.stop();
    QSignalSpy back(&seeder, &BtSession::torrentAdded);
    seeder.start(settings);
    QTRY_VERIFY_WITH_TIMEOUT(back.count() > 0, 10'000);
    const QString id = back.first().first().toString();
    QTRY_VERIFY_WITH_TIMEOUT(seeder.torrent(id) && seeder.torrent(id)->state == BtState::Seeding, 10'000);
    QTRY_VERIFY_WITH_TIMEOUT(seeder.status().listenPort != 0, 10'000);
    port = quint16(seeder.status().listenPort);
    if (before)
        before(seeder);
    if (QTest::currentTestFailed())
        return;

    QVERIFY(QFile::rename(hung.file, hung.aside));
    QCOMPARE(::mkfifo(QFile::encodeName(hung.file).constData(), 0600), 0);

    hung.leecher = std::make_unique<BtSession>();
    hung.leecher->start(settingsIn(m_dir, QStringLiteral("hungLeech%1").arg(m_seeders)));
    QCOMPARE(hung.leecher->addMagnet(magnet(m_v1, port)).outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(seeder.torrent(id)->peers > 0, 20'000);
    QTRY_VERIFY_WITH_TIMEOUT(seeder.openDiskJobs().contains(QStringLiteral("read")), 20'000);
    QTest::qWait(500);   // the read reached its thread
}
#endif

QTEST_GUILESS_MAIN(tst_BtLocalSwarm)
#include "tst_BtLocalSwarm.moc"
