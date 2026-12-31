/// @file tst_BtLocateFiles.cpp
/// @brief #224 Locate Files for torrents: found files proved by the torrent's hashes, used in
/// place; the originals survive a remove with files.

#include "BtSession.h"
#include "files/KnownFile.h"
#include "session/BtLocateFiles.h"
#include "session/BtStorageCheck.h"
#include "TestHelpers.h"

#include <libtorrent/create_torrent.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/read_resume_data.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/write_resume_data.hpp>

#include <QBitArray>
#include <QDir>
#include <QFile>
#include <QMutex>
#include <QMutexLocker>
#include <QRandomGenerator>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

using namespace eMule::bt;
namespace lt = libtorrent;

namespace {

constexpr int kPiece = 32 * 1024;
constexpr int kTimeoutMs = 30000;

QByteArray noise(int size, quint32 seed)
{
    QByteArray out(size, Qt::Uninitialized);
    QRandomGenerator gen(seed);
    gen.fillRange(reinterpret_cast<quint32*>(out.data()), size / int(sizeof(quint32)));
    return out;
}

void put(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    QCOMPARE(f.write(data), data.size());
}

QByteArray get(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QByteArray makeTorrent(const QString& content, const QString& root, lt::create_flags_t flags)
{
    lt::create_torrent t(lt::list_files(content.toStdString()), kPiece, flags);
    lt::set_piece_hashes(t, root.toStdString());
    const std::vector<char> buf = t.generate_buf();
    return {buf.data(), qsizetype(buf.size())};
}

std::shared_ptr<const lt::torrent_info> infoOf(const QByteArray& bytes)
{
    return lt::load_torrent_buffer(lt::span<char const>(bytes.constData(), std::ptrdiff_t(bytes.size()))).ti;
}

BtSettings sessionSettings(const QString& stateDir, const QString& downloads)
{
    BtSettings s;
    s.stateDir = stateDir;
    s.downloadDir = downloads;
    s.listenPort = 0;
    s.bindAddresses = {QStringLiteral("127.0.0.1")};
    s.dht = false;
    s.lsd = false;
    s.seedRatioPercent = 0;
    s.userAgent = QStringLiteral("eMuleQt-test/0.0.0");
    return s;
}

bool checked(const BtSession& session, const QString& id)
{
    const auto row = session.torrent(id);
    return row && row->state != BtState::CheckingFiles && row->state != BtState::CheckingResume;
}

std::optional<BtLocateReport> locate(BtSession& session, const QString& id, const QString& dir)
{
    std::optional<BtLocateReport> out;
    bool ended = false;
    session.locateFiles(id, {dir}, [&](std::optional<BtLocateReport> r) {
        out = r;
        ended = true;
    });
    if (!QTest::qWaitFor([&] { return ended; }, kTimeoutMs))
        return std::nullopt;
    return out;
}

/// The pieces of file @p f no other real file touches.
std::vector<int> wholePieces(const lt::torrent_info& ti, int f)
{
    const lt::file_storage& fs = ti.layout();
    std::vector<int> out;
    for (const auto p : ti.piece_range()) {
        const auto slices = fs.map_block(p, 0, fs.piece_size(p));
        const bool own = std::ranges::all_of(slices, [&](const lt::file_slice& sl) { return int(sl.file_index) == f || fs.pad_file_at(sl.file_index); });
        if (own && std::ranges::any_of(slices, [&](const lt::file_slice& sl) { return int(sl.file_index) == f; }))
            out.push_back(int(p));
    }
    return out;
}

int fileOfSize(const lt::torrent_info& ti, qint64 size)
{
    const lt::file_storage& fs = ti.layout();
    for (const auto f : fs.file_range())
        if (!fs.pad_file_at(f) && fs.file_size(f) == size)
            return int(f);
    return -1;
}

QString resumeFile(const QString& stateDir)
{
    const QDir resume(QDir(stateDir).filePath(QStringLiteral("resume")));
    const QStringList files = resume.entryList({QStringLiteral("*.fastresume")}, QDir::Files);
    return files.size() == 1 ? resume.filePath(files.first()) : QString();
}

/// The error lines logged while it lives.
class ErrorLines {
public:
    ErrorLines() { s_lines.clear(); s_before = qInstallMessageHandler(&ErrorLines::handle); }
    ~ErrorLines() { qInstallMessageHandler(s_before); }
    [[nodiscard]] static QStringList lines() { const QMutexLocker lock(&s_mutex); return s_lines; }

private:
    static void handle(QtMsgType type, const QMessageLogContext& ctx, const QString& msg)
    {
        if (type == QtCriticalMsg) {
            const QMutexLocker lock(&s_mutex);
            s_lines << msg;
        }
        if (s_before)
            s_before(type, ctx, msg);
    }
    static inline QMutex s_mutex;
    static inline QStringList s_lines;
    static inline QtMessageHandler s_before = nullptr;
};

/// a whole torrent at @p save, its resume data written (a seed)
QString seedAndStop(const BtSettings& settings, const QByteArray& bytes, const QString& save)
{
    BtSession session;
    session.start(settings);
    const BtAddResult added = session.addTorrentFile(bytes, save);
    if (added.outcome != BtAddOutcome::Added)
        return {};
    const QString id = added.id;
    if (!QTest::qWaitFor([&] { return checked(session, id) && session.torrent(id)->progress >= 1.0; }, kTimeoutMs))
        return {};
    session.stop();
    return id;
}

} // namespace

class tst_BtLocateFiles : public QObject {
    Q_OBJECT

private slots:
    void scanProvesAWholeFileV1();
    void scanProvesAFileV2();
    void scanRefusesSameSizeOtherContent();
    void edgePieceNeedsItsNeighbour();
    void linksInPlaceAndCompletes();
    void copiesProvedPiecesOfAnUnprovableFile();
    void removeWithFilesKeepsTheOriginal();
    void removeWithFilesWhileLinkingKeepsTheOriginal();
    void removeWhileBeingIndexed_data();
    void removeWhileBeingIndexed();
    void removeNamesTheFileThatStayed();
    void removeKeepsForeignFilesThenTheEmptyFolderGoes();
    void removeMagnetWithoutMetadataIsNoError();
    void linkSurvivesARestart();
    void heldWhileSaveFolderGone();
    void stopBeforeSaveFolderProbe();
    void wipedResumeIsRechecked();
    void moveProgressFollowsCopyOrder();
};

void tst_BtLocateFiles::scanProvesAWholeFileV1()
{
    QTemporaryDir dir;
    const QByteArray data = noise(kPiece * 5 + 123, 1);
    put(dir.filePath(QStringLiteral("src/a.bin")), data);
    const auto ti = infoOf(makeTorrent(dir.filePath(QStringLiteral("src/a.bin")), dir.filePath(QStringLiteral("src")), lt::create_torrent::v1_only));
    put(dir.filePath(QStringLiteral("found/renamed.bin")), data);
    const auto scan = locateTorrentFiles(*ti, {dir.filePath(QStringLiteral("found"))}, {0}, {{0, dir.filePath(QStringLiteral("save/a.bin"))}});
    QCOMPARE(scan.found.size(), std::size_t(1));
    QVERIFY(scan.found.at(0).endsWith(QStringLiteral("renamed.bin")));
}

void tst_BtLocateFiles::scanProvesAFileV2()
{
    QTemporaryDir dir;
    const QByteArray data = noise(kPiece * 3 + 77, 2);
    put(dir.filePath(QStringLiteral("src/a.bin")), data);
    const auto ti = infoOf(makeTorrent(dir.filePath(QStringLiteral("src/a.bin")), dir.filePath(QStringLiteral("src")), lt::create_torrent::v2_only));
    put(dir.filePath(QStringLiteral("found/x.bin")), data);
    QByteArray other = data;
    other[kPiece + 5] = char(other[kPiece + 5] ^ 1);
    put(dir.filePath(QStringLiteral("found/bad.bin")), other);
    const auto scan = locateTorrentFiles(*ti, {dir.filePath(QStringLiteral("found"))}, {0}, {{0, dir.filePath(QStringLiteral("save/a.bin"))}});
    QCOMPARE(scan.found.size(), std::size_t(1));
    QVERIFY(scan.found.at(0).endsWith(QStringLiteral("x.bin")));
}

void tst_BtLocateFiles::scanRefusesSameSizeOtherContent()
{
    QTemporaryDir dir;
    const QByteArray data = noise(kPiece * 4, 3);
    put(dir.filePath(QStringLiteral("src/a.bin")), data);
    const auto ti = infoOf(makeTorrent(dir.filePath(QStringLiteral("src/a.bin")), dir.filePath(QStringLiteral("src")), lt::create_torrent::v1_only));
    put(dir.filePath(QStringLiteral("found/other.bin")), noise(kPiece * 4, 4));
    const auto scan = locateTorrentFiles(*ti, {dir.filePath(QStringLiteral("found"))}, {0}, {{0, dir.filePath(QStringLiteral("save/a.bin"))}});
    QVERIFY(scan.found.empty());
    QCOMPARE(scan.partial, 1);
}

void tst_BtLocateFiles::edgePieceNeedsItsNeighbour()
{
    QTemporaryDir dir;
    const QByteArray a = noise(kPiece * 3 + 1000, 5);
    const QByteArray b = noise(kPiece * 3 + 2000, 6);
    put(dir.filePath(QStringLiteral("src/set/a.bin")), a);
    put(dir.filePath(QStringLiteral("src/set/b.bin")), b);
    const auto ti = infoOf(makeTorrent(dir.filePath(QStringLiteral("src/set")), dir.filePath(QStringLiteral("src")), lt::create_torrent::v1_only));
    const lt::file_storage& fs = ti->layout();
    int ia = -1, ib = -1;
    for (const auto f : fs.file_range()) {
        if (fs.pad_file_at(f))
            continue;
        (fs.file_size(f) == a.size() ? ia : ib) = int(f);
    }
    QVERIFY(ia >= 0 && ib >= 0);
    const std::map<int, QString> current{{ia, dir.filePath(QStringLiteral("save/set/a.bin"))}, {ib, dir.filePath(QStringLiteral("save/set/b.bin"))}};
    // alone: the piece it shares cannot be checked, so it is not used; its whole pieces are
    put(dir.filePath(QStringLiteral("one/a.bin")), a);
    auto scan = locateTorrentFiles(*ti, {dir.filePath(QStringLiteral("one"))}, {ia, ib}, current);
    QVERIFY(scan.found.empty());
    QCOMPARE(scan.partial, 0);
    QCOMPARE(scan.copies.size(), std::size_t(1));
    const std::vector<int> own = wholePieces(*ti, ia);
    QCOMPARE(own.size(), std::size_t(3));
    QCOMPARE(scan.copies.at(ia).pieces, own);
    const qint64 start = qint64(own.front()) * kPiece - fs.file_offset(lt::file_index_t(ia));
    const std::vector<char> piece = readLocatedPiece(*ti, own.front(), ia, scan.copies.at(ia).path);
    QCOMPARE(QByteArray(piece.data(), qsizetype(piece.size())), a.mid(start, kPiece));
    // both there: the shared piece passes
    put(dir.filePath(QStringLiteral("one/b.bin")), b);
    scan = locateTorrentFiles(*ti, {dir.filePath(QStringLiteral("one"))}, {ia, ib}, current);
    QCOMPARE(scan.found.size(), std::size_t(2));
}

void tst_BtLocateFiles::linksInPlaceAndCompletes()
{
    QTemporaryDir dir;
    const QByteArray data = noise(kPiece * 6 + 11, 7);
    put(dir.filePath(QStringLiteral("src/a.bin")), data);
    const QByteArray bytes = makeTorrent(dir.filePath(QStringLiteral("src/a.bin")), dir.filePath(QStringLiteral("src")), lt::create_torrent::v1_only);
    const QString original = dir.filePath(QStringLiteral("library/kept.bin"));
    put(original, data);
    // a partial at the torrent's own path must not stop the link or reach the original
    put(dir.filePath(QStringLiteral("save/a.bin")), QByteArray(kPiece, 'x'));

    BtSession session;
    session.start(sessionSettings(dir.filePath(QStringLiteral("state")), dir.filePath(QStringLiteral("save"))));
    const BtAddResult added = session.addTorrentFile(bytes, dir.filePath(QStringLiteral("save")));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    const QString id = added.id;
    QTRY_VERIFY_WITH_TIMEOUT(session.torrent(id) && !session.files(id).isEmpty(), kTimeoutMs);
    QTRY_VERIFY_WITH_TIMEOUT(checked(session, id), kTimeoutMs);

    const auto report = locate(session, id, dir.filePath(QStringLiteral("library")));
    QVERIFY(report.has_value());
    QCOMPARE(report->linked, 1);
    QCOMPARE(report->failed, 0);
    QTRY_VERIFY_WITH_TIMEOUT(session.torrent(id)->progress >= 1.0, kTimeoutMs);
    QCOMPARE(get(original), data);
    QVERIFY(!QFile::exists(dir.filePath(QStringLiteral("save/a.bin"))));
    QVERIFY(!QFile::exists(dir.filePath(QStringLiteral("save/a.bin.located-old"))));
    QCOMPARE(session.locatedFiles(id).size(), std::size_t(1));
    session.stop();
}

void tst_BtLocateFiles::copiesProvedPiecesOfAnUnprovableFile()
{
    QTemporaryDir dir;
    const QByteArray a = noise(kPiece * 3 + 1000, 8);
    const QByteArray b = noise(kPiece * 2 + 3000, 9);
    put(dir.filePath(QStringLiteral("src/set/a.bin")), a);
    put(dir.filePath(QStringLiteral("src/set/b.bin")), b);
    const QByteArray bytes = makeTorrent(dir.filePath(QStringLiteral("src/set")), dir.filePath(QStringLiteral("src")), lt::create_torrent::v1_only);
    const QString original = dir.filePath(QStringLiteral("library/a-copy.bin"));
    put(original, a);

    BtSession session;
    session.start(sessionSettings(dir.filePath(QStringLiteral("state")), dir.filePath(QStringLiteral("save"))));
    const BtAddResult added = session.addTorrentFile(bytes, dir.filePath(QStringLiteral("save")));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    const QString id = added.id;
    QTRY_VERIFY_WITH_TIMEOUT(session.torrent(id) && !session.files(id).isEmpty(), kTimeoutMs);
    QTRY_VERIFY_WITH_TIMEOUT(checked(session, id), kTimeoutMs);

    const auto report = locate(session, id, dir.filePath(QStringLiteral("library")));
    QVERIFY(report.has_value());
    QCOMPARE(report->linked, 0);
    QCOMPARE(report->copied, 1);
    QCOMPARE(report->partial, 0);
    const auto ti = infoOf(bytes);
    const int ia = fileOfSize(*ti, a.size());
    const std::vector<int> own = wholePieces(*ti, ia);
    QCOMPARE(own.size(), std::size_t(3));
    const QBitArray have = session.havePieces(id);
    int count = 0;
    for (int p = 0; p < have.size(); ++p)
        count += have.testBit(p) ? 1 : 0;
    QCOMPARE(count, 3);   // the piece shared with b: still to download
    for (const int p : own)
        QVERIFY(have.testBit(p));
    QVERIFY(session.locatedFiles(id).empty());
    session.stop();
    QCOMPARE(get(original), a);
    const qint64 start = qint64(own.front()) * kPiece - ti->layout().file_offset(lt::file_index_t(ia));
    QCOMPARE(get(dir.filePath(QStringLiteral("save/set/a.bin"))).mid(start, kPiece * 3), a.mid(start, kPiece * 3));
}

void tst_BtLocateFiles::removeWithFilesKeepsTheOriginal()
{
    QTemporaryDir dir;
    const QByteArray a = noise(kPiece * 4, 8);
    const QByteArray b = noise(kPiece * 4, 9);
    put(dir.filePath(QStringLiteral("src/set/a.bin")), a);
    put(dir.filePath(QStringLiteral("src/set/b.bin")), b);
    const QByteArray bytes = makeTorrent(dir.filePath(QStringLiteral("src/set")), dir.filePath(QStringLiteral("src")), lt::create_torrent::v1_only);
    const QString original = dir.filePath(QStringLiteral("library/a-kept.bin"));
    put(original, a);
    put(dir.filePath(QStringLiteral("save/set/b.bin")), b);   // the other file: the torrent's own

    BtSession session;
    session.start(sessionSettings(dir.filePath(QStringLiteral("state")), dir.filePath(QStringLiteral("save"))));
    const BtAddResult added = session.addTorrentFile(bytes, dir.filePath(QStringLiteral("save")));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    const QString id = added.id;
    QTRY_VERIFY_WITH_TIMEOUT(session.torrent(id) && !session.files(id).isEmpty(), kTimeoutMs);
    QTRY_VERIFY_WITH_TIMEOUT(checked(session, id), kTimeoutMs);

    const auto report = locate(session, id, dir.filePath(QStringLiteral("library")));
    QVERIFY(report.has_value());
    QCOMPARE(report->linked, 1);
    QTRY_VERIFY_WITH_TIMEOUT(session.torrent(id)->progress >= 1.0, kTimeoutMs);

    QVERIFY(session.remove(id, true));
    QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(dir.filePath(QStringLiteral("save/set/b.bin"))), kTimeoutMs);
    QCOMPARE(get(original), a);
    session.stop();
}

// libtorrent has the link, its answer is not read yet: the file is the user's already
void tst_BtLocateFiles::removeWithFilesWhileLinkingKeepsTheOriginal()
{
    QTemporaryDir dir;
    const QByteArray a = noise(kPiece * 4, 8);
    const QByteArray b = noise(kPiece * 4, 9);
    put(dir.filePath(QStringLiteral("src/set/a.bin")), a);
    put(dir.filePath(QStringLiteral("src/set/b.bin")), b);
    const QByteArray bytes = makeTorrent(dir.filePath(QStringLiteral("src/set")), dir.filePath(QStringLiteral("src")), lt::create_torrent::v1_only);
    const QString original = dir.filePath(QStringLiteral("library/a-kept.bin"));
    const QString own = dir.filePath(QStringLiteral("save/set/b.bin"));
    put(original, a);
    put(own, b);

    BtSession session;
    session.start(sessionSettings(dir.filePath(QStringLiteral("state")), dir.filePath(QStringLiteral("save"))));
    const BtAddResult added = session.addTorrentFile(bytes, dir.filePath(QStringLiteral("save")));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    const QString id = added.id;
    QTRY_VERIFY_WITH_TIMEOUT(session.torrent(id) && !session.files(id).isEmpty(), kTimeoutMs);
    QTRY_VERIFY_WITH_TIMEOUT(checked(session, id), kTimeoutMs);

    bool removed = false;
    session.setLinksAskedHookForTests([&] { removed = session.remove(id, true); });
    QVERIFY(!locate(session, id, dir.filePath(QStringLiteral("library"))).has_value());   // ended by the remove
    QVERIFY(removed);
    QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(own), kTimeoutMs);
    session.stop();   // the disk work is done after it
    QCOMPARE(get(original), a);
}

void tst_BtLocateFiles::removeWhileBeingIndexed_data()
{
    QTest::addColumn<QString>("root");
    QTest::addColumn<bool>("deleteFiles");
    QTest::newRow("local-keep") << QDir::tempPath() << false;
    QTest::newRow("local-delete") << QDir::tempPath() << true;
#ifdef Q_OS_WIN
    const QString unc = qEnvironmentVariable("EMULE_TEST_UNC_ROOT");
    if (!unc.isEmpty()) {
        QTest::newRow("unc-keep") << unc << false;
        QTest::newRow("unc-delete") << unc << true;
    }
#endif
}

void tst_BtLocateFiles::removeWhileBeingIndexed()
{
    QFETCH(QString, root);
    QFETCH(bool, deleteFiles);
    QTemporaryDir source;
    QTemporaryDir save(QDir(root).filePath(QStringLiteral("emule-bt-delete-XXXXXX")));
    QVERIFY(source.isValid());
    QVERIFY(save.isValid());
    const QString name = QStringLiteral("payload.bin");
    const auto payload = noise(kPiece * 4, 867);
    put(source.filePath(name), payload);
    const QByteArray bytes = makeTorrent(source.filePath(name), source.path(), lt::create_torrent::v1_only);
    const QString own = save.filePath(name);
    const QString unrelated = save.filePath(QStringLiteral("unrelated.bin"));
    put(own, payload);
    put(unrelated, QByteArray("keep"));

    BtSession session;
    session.start(sessionSettings(source.filePath(QStringLiteral("state")), save.path()));
    const BtAddResult added = session.addTorrentFile(bytes, save.path());
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(checked(session, added.id) && session.torrent(added.id)->progress >= 1.0, kTimeoutMs);

    bool asked = false;
    bool removed = false;
    eMule::KnownFile indexed;
    const bool hashed = indexed.createFromFile(save.path(), name, [&](eMule::uint64) {
        if (!asked) {
            asked = true;
            removed = session.remove(added.id, deleteFiles);
            // Wait for libtorrent's disk jobs while the actual hashing reader is
            // still open, not for a timing-dependent sleep on this thread.
            session.stop();
        }
    });
    QVERIFY(asked);
    QVERIFY(removed);
    QCOMPARE(QFileInfo::exists(own), !deleteFiles);
    QCOMPARE(hashed, !deleteFiles);
    QCOMPARE(get(unrelated), QByteArray("keep"));
    QCOMPARE(get(source.filePath(name)), payload);
}

// libtorrent forgets a file's error once the next one is deleted
void tst_BtLocateFiles::removeNamesTheFileThatStayed()
{
    QTemporaryDir dir;
    for (const QString& root : {QStringLiteral("src"), QStringLiteral("save")}) {
        put(dir.filePath(root + QStringLiteral("/set/a/held.bin")), noise(kPiece * 2, 21));
        put(dir.filePath(root + QStringLiteral("/set/b.bin")), noise(kPiece * 2, 22));
    }
    const QByteArray bytes = makeTorrent(dir.filePath(QStringLiteral("src/set")), dir.filePath(QStringLiteral("src")), lt::create_torrent::v1_only);
    const QString held = dir.filePath(QStringLiteral("save/set/a/held.bin"));

    BtSession session;
    session.start(sessionSettings(dir.filePath(QStringLiteral("state")), dir.filePath(QStringLiteral("save"))));
    const BtAddResult added = session.addTorrentFile(bytes, dir.filePath(QStringLiteral("save")));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(checked(session, added.id) && session.torrent(added.id)->progress >= 1.0, kTimeoutMs);

    const eMule::testing::HeldFile hold(held);
    const ErrorLines errors;
    QVERIFY(session.remove(added.id, true));
    QTRY_COMPARE_WITH_TIMEOUT(errors.lines().size(), 1, kTimeoutMs);
    QVERIFY2(errors.lines().first().contains(QStringLiteral("1 of 2")), qPrintable(errors.lines().first()));
    QVERIFY(errors.lines().first().contains(QStringLiteral("held.bin")));
    QVERIFY(QFile::exists(held));
    QVERIFY(!QFile::exists(dir.filePath(QStringLiteral("save/set/b.bin"))));
}

void tst_BtLocateFiles::removeKeepsForeignFilesThenTheEmptyFolderGoes()
{
    QTemporaryDir dir;
    for (const QString& root : {QStringLiteral("src"), QStringLiteral("save")})
        put(dir.filePath(root + QStringLiteral("/set/a.bin")), noise(kPiece * 2, 23));
    const QByteArray bytes = makeTorrent(dir.filePath(QStringLiteral("src/set")), dir.filePath(QStringLiteral("src")), lt::create_torrent::v1_only);
    const QString own = dir.filePath(QStringLiteral("save/set/a.bin"));
    const QString foreign = dir.filePath(QStringLiteral("save/set/notes.txt"));
    put(foreign, QByteArray("mine"));

    BtSession session;
    session.start(sessionSettings(dir.filePath(QStringLiteral("state")), dir.filePath(QStringLiteral("save"))));
    const BtAddResult added = session.addTorrentFile(bytes, dir.filePath(QStringLiteral("save")));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(checked(session, added.id) && session.torrent(added.id)->progress >= 1.0, kTimeoutMs);

    const ErrorLines errors;
    QVERIFY(session.remove(added.id, true));
    QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(own), kTimeoutMs);
    QTest::qWait(500);   // the alert and the worker after it
    QCOMPARE(get(foreign), QByteArray("mine"));
    QCOMPARE(errors.lines(), QStringList());   // a kept folder is no failure
    QVERIFY(QFile::remove(foreign));
    QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(dir.filePath(QStringLiteral("save/set"))), kTimeoutMs);
    QVERIFY(QFileInfo::exists(dir.filePath(QStringLiteral("save"))));
}

// libtorrent answers "deletion failed: Success": there is no storage yet
void tst_BtLocateFiles::removeMagnetWithoutMetadataIsNoError()
{
    QTemporaryDir dir;
    BtSession session;
    session.start(sessionSettings(dir.filePath(QStringLiteral("state")), dir.filePath(QStringLiteral("save"))));
    const BtAddResult added = session.addMagnet(QStringLiteral("magnet:?xt=urn:btih:") + QString(40, u'a'), dir.filePath(QStringLiteral("save")));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTest::qWait(300);   // libtorrent has it
    const ErrorLines errors;
    QVERIFY(session.remove(added.id, true));
    QTest::qWait(500);
    QCOMPARE(errors.lines(), QStringList());
}

void tst_BtLocateFiles::linkSurvivesARestart()
{
    QTemporaryDir dir;
    const QByteArray data = noise(kPiece * 5 + 9, 10);
    put(dir.filePath(QStringLiteral("src/a.bin")), data);
    const QByteArray bytes = makeTorrent(dir.filePath(QStringLiteral("src/a.bin")), dir.filePath(QStringLiteral("src")), lt::create_torrent::v1_only);
    const QString original = dir.filePath(QStringLiteral("library/kept.bin"));
    put(original, data);
    const BtSettings settings = sessionSettings(dir.filePath(QStringLiteral("state")), dir.filePath(QStringLiteral("save")));
    QString id;
    {
        BtSession session;
        session.start(settings);
        const BtAddResult added = session.addTorrentFile(bytes, dir.filePath(QStringLiteral("save")));
        QCOMPARE(added.outcome, BtAddOutcome::Added);
        id = added.id;
        QTRY_VERIFY_WITH_TIMEOUT(session.torrent(id) && !session.files(id).isEmpty(), kTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(checked(session, id), kTimeoutMs);
        const auto report = locate(session, id, dir.filePath(QStringLiteral("library")));
        QVERIFY(report.has_value());
        QCOMPARE(report->linked, 1);
        QTRY_VERIFY_WITH_TIMEOUT(session.torrent(id)->progress >= 1.0, kTimeoutMs);
        session.stop();
    }
    BtSession again;
    again.start(settings);
    QTRY_VERIFY_WITH_TIMEOUT(again.torrent(id).has_value(), kTimeoutMs);
    QTRY_VERIFY_WITH_TIMEOUT(checked(again, id) && again.torrent(id)->progress >= 1.0, kTimeoutMs);
    QCOMPARE(again.locatedFiles(id).size(), std::size_t(1));
    QVERIFY(!QFile::exists(dir.filePath(QStringLiteral("save/a.bin"))));
    QVERIFY(again.remove(id, true));
    QTest::qWait(500);
    QCOMPARE(get(original), data);
    again.stop();
}

/// disk unplugged at start: held, nothing saved over its resume data; back: whole again
void tst_BtLocateFiles::heldWhileSaveFolderGone()
{
    QTemporaryDir dir;
    const QByteArray data = noise(kPiece * 6 + 17, 11);
    put(dir.filePath(QStringLiteral("src/a.bin")), data);
    const QByteArray bytes = makeTorrent(dir.filePath(QStringLiteral("src/a.bin")), dir.filePath(QStringLiteral("src")), lt::create_torrent::v1_only);
    const QString disk = dir.filePath(QStringLiteral("disk"));
    const QString save = QDir(disk).filePath(QStringLiteral("save"));
    put(QDir(save).filePath(QStringLiteral("a.bin")), data);
    const BtSettings settings = sessionSettings(dir.filePath(QStringLiteral("state")), dir.filePath(QStringLiteral("downloads")));
    const QString id = seedAndStop(settings, bytes, save);
    QVERIFY(!id.isEmpty());
    const QString resume = resumeFile(settings.stateDir);
    QVERIFY(!resume.isEmpty());
    const QByteArray saved = get(resume);

    const QString off = dir.filePath(QStringLiteral("disk-off"));
    QVERIFY(QDir().rename(disk, off));
    {
        BtSession session;
        session.start(settings);
        QTRY_VERIFY_WITH_TIMEOUT(session.torrent(id).has_value(), kTimeoutMs);
        QTRY_COMPARE_WITH_TIMEOUT(session.torrent(id)->state, BtState::Error, kTimeoutMs);
        QVERIFY(session.torrent(id)->error.contains(QStringLiteral("not available")));
        QVERIFY(session.resume(id, true));   // still gone: stays held
        QTest::qWait(1500);
        QCOMPARE(session.torrent(id)->state, BtState::Error);
        QVERIFY(!QFileInfo::exists(save));
        session.stop();
    }
    QCOMPARE(get(resume), saved);

    BtSession session;
    session.start(settings);
    QTRY_VERIFY_WITH_TIMEOUT(session.torrent(id).has_value(), kTimeoutMs);
    QTRY_COMPARE_WITH_TIMEOUT(session.torrent(id)->state, BtState::Error, kTimeoutMs);
    QVERIFY(QDir().rename(off, disk));
    QVERIFY(session.resume(id, true));
    QTRY_VERIFY_WITH_TIMEOUT(checked(session, id) && session.torrent(id)->state != BtState::Error
                                 && session.torrent(id)->progress >= 1.0, kTimeoutMs);
    QCOMPARE(get(QDir(save).filePath(QStringLiteral("a.bin"))), data);
    session.stop();
}

/// save folders probed on a worker at start: listed meanwhile, a stop first keeps the resume data
void tst_BtLocateFiles::stopBeforeSaveFolderProbe()
{
    QTemporaryDir dir;
    const QByteArray data = noise(kPiece * 3 + 9, 13);
    put(dir.filePath(QStringLiteral("src/a.bin")), data);
    const QByteArray bytes = makeTorrent(dir.filePath(QStringLiteral("src/a.bin")), dir.filePath(QStringLiteral("src")), lt::create_torrent::v1_only);
    const QString save = dir.filePath(QStringLiteral("save"));
    put(QDir(save).filePath(QStringLiteral("a.bin")), data);
    const BtSettings settings = sessionSettings(dir.filePath(QStringLiteral("state")), save);
    const QString id = seedAndStop(settings, bytes, save);
    QVERIFY(!id.isEmpty());
    const QString resume = resumeFile(settings.stateDir);
    const QByteArray saved = get(resume);
    {
        BtSession session;
        session.start(settings);
        QVERIFY(session.isResuming(id));
        // a second add of it while the probe runs: already listed
        QCOMPARE(session.addTorrentFile(bytes, save).outcome, BtAddOutcome::Duplicate);
        session.stop();
        QVERIFY(!session.isResuming(id));
        QTest::qWait(300);   // the probe's answer comes to a stopped session
        QVERIFY(!session.torrent(id).has_value());
    }
    QCOMPARE(get(resume), saved);

    BtSession session;
    session.start(settings);
    QTRY_VERIFY_WITH_TIMEOUT(checked(session, id) && session.torrent(id)->progress >= 1.0, kTimeoutMs);
    session.stop();
}

/// resume data an older build saved with no piece while the disk was gone: checked again
void tst_BtLocateFiles::wipedResumeIsRechecked()
{
    QTemporaryDir dir;
    const QByteArray data = noise(kPiece * 4 + 5, 12);
    put(dir.filePath(QStringLiteral("src/a.bin")), data);
    const QByteArray bytes = makeTorrent(dir.filePath(QStringLiteral("src/a.bin")), dir.filePath(QStringLiteral("src")), lt::create_torrent::v1_only);
    const QString save = dir.filePath(QStringLiteral("save"));
    put(QDir(save).filePath(QStringLiteral("a.bin")), data);
    const BtSettings settings = sessionSettings(dir.filePath(QStringLiteral("state")), save);
    const QString id = seedAndStop(settings, bytes, save);
    QVERIFY(!id.isEmpty());
    const QString resume = resumeFile(settings.stateDir);
    const QByteArray raw = get(resume);
    lt::error_code ec;
    lt::add_torrent_params atp = lt::read_resume_data(lt::span<char const>(raw.constData(), std::ptrdiff_t(raw.size())), ec);
    QVERIFY(!ec);
    atp.flags &= ~lt::torrent_flags::seed_mode;
    atp.have_pieces.clear();
    atp.have_pieces.resize(atp.ti->num_pieces(), false);
    atp.verified_pieces.clear();
    atp.completed_time = 1;
    const std::vector<char> wiped = lt::write_resume_data_buf(atp);
    QFile::remove(resume + QStringLiteral(".bak"));
    QFile f(resume);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write(wiped.data(), qint64(wiped.size()));
    f.close();

    BtSession session;
    session.start(settings);
    QTRY_VERIFY_WITH_TIMEOUT(session.torrent(id).has_value(), kTimeoutMs);
    QTRY_VERIFY_WITH_TIMEOUT(checked(session, id) && session.torrent(id)->progress >= 1.0, kTimeoutMs);
    session.stop();
}

void tst_BtLocateFiles::moveProgressFollowsCopyOrder()
{
    // libtorrent copies in file order, sources deleted at the end
    QTemporaryDir dir;
    const QString from = dir.filePath(QStringLiteral("from"));
    const QString to = dir.filePath(QStringLiteral("to"));
    constexpr int kSize = 256 * 1024;
    const std::vector<BtMoveFile> files{{QStringLiteral("a.bin"), kSize},
                                        {QStringLiteral("sub/b.bin"), kSize},
                                        {QStringLiteral("c.bin"), kSize},
                                        {QStringLiteral("d.bin"), kSize}};
    for (const BtMoveFile& f : files)
        put(QDir(from).filePath(f.path), noise(kSize, 1));
    // d.bin there before the move: dont_replace keeps it, no progress
    put(QDir(to).filePath(QStringLiteral("d.bin")), noise(kSize, 2));
    const std::vector<bool> present = moveTargetsPresent(to, files);
    QCOMPARE(present, (std::vector<bool>{false, false, false, true}));
    QCOMPARE(moveProgress(from, to, files, present), 0.0);

    put(QDir(to).filePath(QStringLiteral("a.bin")), noise(kSize, 1));
    QCOMPARE(moveProgress(from, to, files, present), 0.25);
    // b half copied: a done, b by its allocated bytes
    put(QDir(to).filePath(QStringLiteral("sub/b.bin")), noise(kSize / 2, 1));
    QCOMPARE(moveProgress(from, to, files, present), 0.375);
    put(QDir(to).filePath(QStringLiteral("c.bin")), noise(kSize / 2, 1));
    QCOMPARE(moveProgress(from, to, files, present), 0.625);
    // source gone (renamed on the same volume): that file is done
    QVERIFY(QFile::remove(QDir(from).filePath(QStringLiteral("c.bin"))));
    QCOMPARE(moveProgress(from, to, files, present), 0.75);
    QCOMPARE(moveProgress(from, to, {}, {}), 0.0);
}

QTEST_MAIN(tst_BtLocateFiles)
#include "tst_BtLocateFiles.moc"
