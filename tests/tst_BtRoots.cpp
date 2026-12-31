/// @file tst_BtRoots.cpp
/// @brief Two torrents of the same name (session/BtRoots): the second one is saved as
/// "Name (2)", from a .torrent and a magnet, across a restart and a move.

#include "BtSession.h"
#include "session/BtRoots.h"

#include <libtorrent/create_torrent.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/torrent_info.hpp>

#include <QDir>
#include <QFile>
#include <QRandomGenerator>
#include <QTemporaryDir>
#include <QTest>

using namespace eMule::bt;
namespace lt = libtorrent;

namespace {

constexpr int kPiece = 32 * 1024;
constexpr int kSize = kPiece * 3 + 100;
constexpr int kTimeoutMs = 30'000;

struct Source {
    QByteArray torrent;
    QByteArray data;    ///< of its file
    QString magnet;     ///< without a peer
};

QByteArray get(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

} // namespace

class tst_BtRoots : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void init();
    void cleanup();
    void rootInPath();
    void torrentFilesOfOneName();
    void magnetsOfOneName();
    void magnetWaitingOverARestart();
    void singleFilesOfOneName();
    void pickedFolderIsKept();
    void addedAgainFindsItsFiles();
    void moveIntoATakenFolder();

private:
    Source make(const QString& file, quint32 seed, lt::create_flags_t flags = {});
    BtSettings settings(const QString& name) const;
    [[nodiscard]] QString down(const QString& path = {}) const { return m_run->filePath(QStringLiteral("down/") + path); }
    [[nodiscard]] QString magnetOf(const Source& s) const { return s.magnet + QStringLiteral("&x.pe=127.0.0.1:%1").arg(m_port); }
    /// adds the .torrent, hands in its pieces, waits for the whole torrent
    QString fetch(const Source& s, const QString& dir = {});
    [[nodiscard]] bool complete(const QString& id) const
    {
        const auto row = m_session->torrent(id);
        return row && row->progress >= 1.0 && row->state == BtState::Seeding;
    }

    QTemporaryDir m_dir;
    std::unique_ptr<QTemporaryDir> m_run;
    BtSession m_seeder;
    std::unique_ptr<BtSession> m_session;
    quint16 m_port = 0;
    int m_sources = 0;
    Source m_a, m_b;     ///< Movies/film.bin, other content
    Source m_f, m_g;     ///< film.bin alone
};

void tst_BtRoots::initTestCase()
{
    m_seeder.start(settings(QStringLiteral("seeder")));
    m_a = make(QStringLiteral("Movies/film.bin"), 1);
    m_b = make(QStringLiteral("Movies/film.bin"), 2);
    m_f = make(QStringLiteral("film.bin"), 3, lt::create_torrent::v1_only);
    m_g = make(QStringLiteral("film.bin"), 4, lt::create_torrent::v1_only);
    QTRY_VERIFY_WITH_TIMEOUT(m_seeder.torrents().size() == 4, kTimeoutMs);
    for (const auto& row : m_seeder.torrents())
        QTRY_VERIFY_WITH_TIMEOUT(m_seeder.torrent(row.id)->state == BtState::Seeding, kTimeoutMs);
    QTRY_VERIFY_WITH_TIMEOUT(m_seeder.status().listenPort != 0, 5000);
    m_port = m_seeder.status().listenPort;
}

void tst_BtRoots::init()
{
    m_run = std::make_unique<QTemporaryDir>();
    m_session = std::make_unique<BtSession>();
    m_session->start(settings(QStringLiteral("state")));
}

void tst_BtRoots::cleanup()
{
    m_session->stop();
    m_session.reset();
}

void tst_BtRoots::rootInPath()
{
    QCOMPARE(withRoot(QStringLiteral("Movies/cd1/a.mkv"), QStringLiteral("Movies (2)")), QStringLiteral("Movies (2)/cd1/a.mkv"));
    QCOMPARE(withRoot(QStringLiteral("a.mkv"), QStringLiteral("a (2).mkv")), QStringLiteral("a (2).mkv"));
    QCOMPARE(withRoot(QStringLiteral("Movies/a.mkv"), {}), QStringLiteral("Movies/a.mkv"));
}

void tst_BtRoots::torrentFilesOfOneName()
{
    const QString a = fetch(m_a);
    const QString b = fetch(m_b);
    QVERIFY(complete(a) && complete(b));
    const auto inPlace = [&] {
        QCOMPARE(m_session->torrent(a)->name, QStringLiteral("Movies"));
        QCOMPARE(m_session->torrent(b)->name, QStringLiteral("Movies (2)"));
        QCOMPARE(m_session->files(b).first().path, QStringLiteral("Movies (2)/film.bin"));
        QCOMPARE(QDir::cleanPath(m_session->layout(b)->files.first().path), QDir::cleanPath(down(QStringLiteral("Movies (2)/film.bin"))));
        QCOMPARE(get(down(QStringLiteral("Movies/film.bin"))), m_a.data);
        QCOMPARE(get(down(QStringLiteral("Movies (2)/film.bin"))), m_b.data);
    };
    inPlace();

    // the same places after a restart, and not held as gone
    m_session->stop();
    m_session->start(settings(QStringLiteral("state")));
    QTRY_VERIFY_WITH_TIMEOUT(complete(a) && complete(b), kTimeoutMs);
    inPlace();

    QVERIFY(m_session->remove(b, true));
    QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(down(QStringLiteral("Movies (2)"))), kTimeoutMs);
    QCOMPARE(get(down(QStringLiteral("Movies/film.bin"))), m_a.data);
}

void tst_BtRoots::magnetsOfOneName()
{
    const BtAddResult a = m_session->addMagnet(magnetOf(m_a));
    QTRY_VERIFY_WITH_TIMEOUT(complete(a.id), kTimeoutMs);
    const BtAddResult b = m_session->addMagnet(magnetOf(m_b));
    QTRY_VERIFY_WITH_TIMEOUT(complete(b.id), kTimeoutMs);
    QCOMPARE(m_session->torrent(b.id)->name, QStringLiteral("Movies (2)"));
    QTRY_COMPARE_WITH_TIMEOUT(get(down(QStringLiteral("Movies (2)/film.bin"))), m_b.data, kTimeoutMs);
    QCOMPARE(get(down(QStringLiteral("Movies/film.bin"))), m_a.data);
}

void tst_BtRoots::magnetWaitingOverARestart()
{
    const QString a = fetch(m_a);
    m_session->stop();
    BtSettings offline = settings(QStringLiteral("state"));
    offline.networkBlocked = true;
    m_session->start(offline);
    const BtAddResult b = m_session->addMagnet(magnetOf(m_b));   // no metadata in this run
    QTRY_VERIFY_WITH_TIMEOUT(QDir(m_run->filePath(QStringLiteral("state/resume"))).entryList({QStringLiteral("*.fastresume")}).size() == 2, kTimeoutMs);
    m_session->stop();
    m_session->start(settings(QStringLiteral("state")));
    QTRY_VERIFY_WITH_TIMEOUT(m_session->torrent(b.id).has_value(), kTimeoutMs);
    QTRY_VERIFY_WITH_TIMEOUT(complete(b.id), kTimeoutMs);
    QTRY_COMPARE_WITH_TIMEOUT(get(down(QStringLiteral("Movies (2)/film.bin"))), m_b.data, kTimeoutMs);
    QCOMPARE(get(down(QStringLiteral("Movies/film.bin"))), m_a.data);
    QVERIFY(m_session->torrent(a).has_value());
}

void tst_BtRoots::singleFilesOfOneName()
{
    const QString f = fetch(m_f);
    const QString g = fetch(m_g);
    QCOMPARE(m_session->torrent(g)->name, QStringLiteral("film (2).bin"));
    QTRY_COMPARE_WITH_TIMEOUT(get(down(QStringLiteral("film (2).bin"))), m_g.data, kTimeoutMs);
    QCOMPARE(get(down(QStringLiteral("film.bin"))), m_f.data);
    QVERIFY(complete(f));
}

void tst_BtRoots::pickedFolderIsKept()
{
    (void)fetch(m_a);
    // the same name in another folder: no clash
    const QString b = fetch(m_b, down(QStringLiteral("other")));
    QCOMPARE(m_session->torrent(b)->name, QStringLiteral("Movies"));
    QVERIFY(m_session->remove(b, true));
    // the folder of the first, picked by the user
    const BtAddResult again = m_session->addTorrentFile(m_b.torrent, down(), true);
    QCOMPARE(again.outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(!m_session->files(again.id).isEmpty(), kTimeoutMs);
    QTest::qWait(500);
    QCOMPARE(m_session->torrent(again.id)->name, QStringLiteral("Movies"));
}

void tst_BtRoots::addedAgainFindsItsFiles()
{
    const QString a = fetch(m_a);
    QTRY_COMPARE_WITH_TIMEOUT(get(down(QStringLiteral("Movies/film.bin"))), m_a.data, kTimeoutMs);
    QVERIFY(m_session->remove(a, false));
    const BtAddResult again = m_session->addTorrentFile(m_a.torrent);   // no peer: from disk
    QTRY_VERIFY_WITH_TIMEOUT(complete(again.id), kTimeoutMs);
    QCOMPARE(m_session->torrent(again.id)->name, QStringLiteral("Movies"));
}

void tst_BtRoots::moveIntoATakenFolder()
{
    (void)fetch(m_a);
    const QString other = down(QStringLiteral("other"));
    const QString b = fetch(m_b, other);
    QTRY_COMPARE_WITH_TIMEOUT(get(other + QStringLiteral("/Movies/film.bin")), m_b.data, kTimeoutMs);
    QVERIFY(m_session->moveStorage(b, down()));
    QTRY_COMPARE_WITH_TIMEOUT(get(down(QStringLiteral("Movies (2)/film.bin"))), m_b.data, kTimeoutMs);
    QTRY_VERIFY_WITH_TIMEOUT(complete(b) && m_session->torrent(b)->name == QStringLiteral("Movies (2)"), kTimeoutMs);
    QCOMPARE(get(down(QStringLiteral("Movies/film.bin"))), m_a.data);
    QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(other + QStringLiteral("/Movies")), kTimeoutMs);
    QVERIFY(!QFileInfo::exists(other + QStringLiteral("/Movies (2)")));
}

Source tst_BtRoots::make(const QString& file, quint32 seed, lt::create_flags_t flags)
{
    Source out;
    out.data.resize(kSize);
    QRandomGenerator gen(seed);
    for (char& c : out.data)
        c = char(gen.generate() & 0xff);
    const QString root = m_dir.filePath(QStringLiteral("source%1").arg(++m_sources));
    const QString path = root + u'/' + file;
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(out.data) != out.data.size())
        return {};
    f.close();
    const QString content = root + u'/' + file.section(u'/', 0, 0);
    lt::create_torrent t(lt::list_files(content.toStdString()), kPiece, flags);
    lt::set_piece_hashes(t, root.toStdString());
    const std::vector<char> buf = t.generate_buf();
    out.torrent = QByteArray(buf.data(), qsizetype(buf.size()));
    const auto v1 = lt::load_torrent_buffer(lt::span<char const>(buf.data(), std::ptrdiff_t(buf.size()))).ti->info_hashes().v1;
    out.magnet = QStringLiteral("magnet:?xt=urn:btih:")
        + QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(v1.data()), qsizetype(v1.size())).toHex());
    (void)m_seeder.addTorrentFile(out.torrent, root);
    return out;
}

BtSettings tst_BtRoots::settings(const QString& name) const
{
    const QTemporaryDir& dir = m_run ? *m_run : m_dir;
    BtSettings s;
    s.stateDir = dir.filePath(name);
    s.downloadDir = dir.filePath(QStringLiteral("down"));
    s.listenPort = 0;
    s.bindAddresses = {QStringLiteral("127.0.0.1")};
    s.dht = false;
    s.lsd = false;
    s.seedRatioPercent = 0;
    s.resumeSaveSecs = 1;
    s.userAgent = QStringLiteral("eMuleQt-test/0.0.0");
    QDir().mkpath(s.downloadDir);
    return s;
}

QString tst_BtRoots::fetch(const Source& s, const QString& dir)
{
    const BtAddResult added = m_session->addTorrentFile(s.torrent, dir);
    if (added.outcome != BtAddOutcome::Added)
        return {};
    const auto ready = [&] {
        const auto row = m_session->torrent(added.id);
        return row && row->state == BtState::Downloading;
    };
    if (!QTest::qWaitFor(ready, kTimeoutMs))
        return {};
    for (int p = 0; p * kPiece < s.data.size(); ++p)
        if (!m_session->addPiece(added.id, p, s.data.mid(p * kPiece, kPiece)))
            return {};
    return QTest::qWaitFor([&] { return complete(added.id); }, kTimeoutMs) ? added.id : QString();
}

QTEST_GUILESS_MAIN(tst_BtRoots)
#include "tst_BtRoots.moc"
