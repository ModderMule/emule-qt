/// @file tst_Ed3kCandidatesLive.cpp
/// @brief Candidate files (src/ed3k/Ed3kCandidates) on the real networks. Only with
/// EMULE_CANDIDATE_LIVE=1; everything else from the environment or the project .env:
///
/// - EMULE_CANDIDATE_TORRENT (magnet link or .torrent path) + EMULE_CANDIDATE_FILE (a copy of the
///   file in it, read to know its eD2K hashes, never uploaded): an eD2K download without sources is
///   proven by the real swarm, and the same swarm is refused by a download of another eD2K hash.
///   Fetches about two eD2K parts (20 MB) per case.
/// - EMULE_CANDIDATE_LINK (an ed2k:// file or ed3k: link): a scratch emulecored with candidates on
///   looks for candidates of it: servers, Kads, Meta API. Passes when a network was searched and
///   the core quits cleanly. EMULE_CANDIDATE_EXPECT=confirmed|refused asks for that outcome;
///   EMULE_CANDIDATE_MIN (default 25) is the time given, EMULE_CANDIDATE_LOG a file for the core's log. Free ports, the own profile untouched.
///   Nothing is left behind, but the link's file name reaches the searched networks.

#include "TestHelpers.h"

#include "Ed3kCandidates.h"
#include "Ed3kSession.h"

#include "BtSession.h"
#include "app/AppContext.h"
#include "client/ClientList.h"
#include "files/PartFile.h"
#include "prefs/Preferences.h"
#include "transfer/DownloadQueue.h"
#include "utils/Opcodes.h"

#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QProcess>
#include <QRandomGenerator>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QTest>
#include <QUdpSocket>

#include <array>
#include <cstring>
#include <memory>
#include <set>
#include <vector>

using namespace eMule;
using namespace eMule::ed3k;

namespace {

QString env(const char* name)
{
    return qEnvironmentVariable(name).trimmed();
}

/// A port free for TCP and UDP, below the ephemeral range: nobody gets it meanwhile.
int freePort()
{
    static std::set<int> given;
    for (int i = 0; i < 200; ++i) {
        const int port = int(QRandomGenerator::global()->bounded(20000, 32000));
        QTcpServer tcp;
        QUdpSocket udp;
        if (!given.contains(port) && tcp.listen(QHostAddress::Any, quint16(port)) && udp.bind(QHostAddress::Any, quint16(port))) {
            given.insert(port);
            return port;
        }
    }
    return 0;
}

/// eD2K part hashes of a file.
std::vector<std::array<uint8, 16>> partHashes(const QString& path)
{
    std::vector<std::array<uint8, 16>> out;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return out;
    while (!f.atEnd()) {
        const QByteArray h = QCryptographicHash::hash(f.read(qint64(PARTSIZE)), QCryptographicHash::Md4);
        std::array<uint8, 16> a{};
        std::memcpy(a.data(), h.constData(), 16);
        out.push_back(a);
    }
    if (f.size() % qint64(PARTSIZE) == 0)   // a whole number of parts: one more, of nothing
        out.push_back([] {
            std::array<uint8, 16> a{};
            std::memcpy(a.data(), QCryptographicHash::hash({}, QCryptographicHash::Md4).constData(), 16);
            return a;
        }());
    return out;
}

QByteArray fileHash(const std::vector<std::array<uint8, 16>>& parts)
{
    if (parts.size() == 1)
        return QByteArray(reinterpret_cast<const char*>(parts[0].data()), 16);
    QByteArray all;
    for (const auto& p : parts)
        all.append(reinterpret_cast<const char*>(p.data()), 16);
    return QCryptographicHash::hash(all, QCryptographicHash::Md4);
}

/// An eD2K queue, an ed3k node alone in its network, a real BitTorrent client.
struct Rig {
    QTemporaryDir dir;
    std::unique_ptr<ClientList> clients;
    std::unique_ptr<DownloadQueue> queue;
    Ed3kSession session;
    std::unique_ptr<bt::BtSession> bt;
    std::unique_ptr<Ed3kDownloads> downloads;
    std::unique_ptr<Ed3kEd2kJoin> join;
    std::unique_ptr<Ed3kCandidates> cand;

    bool up()
    {
        if (!dir.isValid())
            return false;
        thePrefs.load(dir.filePath(QStringLiteral("prefs.yaml")));
        thePrefs.setConfigDir(dir.path());
        for (const auto* d : {"temp", "incoming", "bt"})
            QDir().mkpath(dir.filePath(QLatin1String(d)));
        thePrefs.setTempDirs({dir.filePath(QStringLiteral("temp"))});
        thePrefs.setIncomingDir(dir.filePath(QStringLiteral("incoming")));
        clients = std::make_unique<ClientList>();
        theApp.clientList = clients.get();
        queue = std::make_unique<DownloadQueue>();
        theApp.downloadQueue = queue.get();

        Ed3kSettings e;
        e.configDir = dir.path();
        e.udpPort = 0;
        e.bindAddress = QHostAddress::LocalHost;
        e.network = QStringLiteral("ed3k test");
        e.forceOpen = true;
        if (!session.start(e))
            return false;
        bt::BtSettings s;
        s.listenPort = 0;
        s.seedRatioPercent = 0;
        s.stateDir = dir.filePath(QStringLiteral("BT"));
        s.downloadDir = dir.filePath(QStringLiteral("bt"));
        s.userAgent = QStringLiteral("eMuleQt-test/0.0.0");
        bt = std::make_unique<bt::BtSession>();
        bt->start(s);
        if (!bt->isRunning())
            return false;
        downloads = std::make_unique<Ed3kDownloads>(session, dir.path());
        downloads->setSearchEnabled(false);
        join = std::make_unique<Ed3kEd2kJoin>(session, *queue, dir.path());
        join->start();
        cand = std::make_unique<Ed3kCandidates>(session, queue.get(), join.get(), *downloads, dir.path(), hiddenDir());
        cand->setDelays(0, 60'000);
        cand->setOpenFeed([this](const CandidateHit& hit, const Ed3kCandidates::Query& q, const QString& d) -> std::unique_ptr<Ed3kCandidateFeed> {
            return std::make_unique<BtCandidateFeed>(*bt, hit.fetch, q.size, q.name, d);
        });
        theApp.partVerdict = [this](PartFile& file, uint32 part, bool ok) {
            const QByteArray hash(reinterpret_cast<const char*>(file.fileHash()), 16);
            QMetaObject::invokeMethod(cand.get(), [this, hash, part, ok] { cand->onPartVerdict(hash, part, ok); }, Qt::QueuedConnection);
        };
        return true;
    }

    [[nodiscard]] QString hiddenDir() const { return dir.filePath(QStringLiteral("temp/ed3k-candidates")); }
    [[nodiscard]] bool hiddenEmpty() const
    {
        QDirIterator it(hiddenDir(), QDir::Files, QDirIterator::Subdirectories);
        return !it.hasNext();
    }

    ~Rig()
    {
        theApp.partVerdict = {};
        cand.reset();
        if (join)
            join->stop();
        join.reset();
        downloads.reset();
        bt.reset();
        session.stop();
        queue.reset();
        theApp.downloadQueue = nullptr;
        clients.reset();
        theApp.clientList = nullptr;
        QTest::qWait(10);
    }
};

} // namespace

class tst_Ed3kCandidatesLive : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void live_aRealSwarmProvesTheDownload();
    void live_aDownloadOfAnotherHashRefusesTheSwarm();
    void live_aCoreLooksForCandidates();

private:
    void trySwarm(bool right);
    /// POST or GET @p path of the scratch core.
    QJsonObject api(int port, const QString& path, const QJsonObject& body = {}, int* status = nullptr);

    static constexpr auto kKey = "candidate-live-test-key-0123456789";
};

void tst_Ed3kCandidatesLive::initTestCase()
{
    eMule::testing::loadProjectEnv();
}

void tst_Ed3kCandidatesLive::live_aRealSwarmProvesTheDownload()
{
    trySwarm(true);
}

void tst_Ed3kCandidatesLive::live_aDownloadOfAnotherHashRefusesTheSwarm()
{
    trySwarm(false);
}

void tst_Ed3kCandidatesLive::trySwarm(bool right)
{
    if (env("EMULE_CANDIDATE_LIVE") != QLatin1StringView("1"))
        QSKIP("live: set EMULE_CANDIDATE_LIVE=1");
    const QString torrent = env("EMULE_CANDIDATE_TORRENT");
    const QString path = env("EMULE_CANDIDATE_FILE");
    if (torrent.isEmpty() || path.isEmpty())
        QSKIP("no EMULE_CANDIDATE_TORRENT and EMULE_CANDIDATE_FILE");
    QByteArray source = torrent.toUtf8();
    if (!torrent.startsWith(QLatin1String("magnet:"))) {
        QFile f(torrent);
        QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(torrent));
        source = f.readAll();
    }
    const QFileInfo file(path);
    QVERIFY2(std::uint64_t(file.size()) > Ed3kCandidates::kMinSize, qPrintable(path));
    auto parts = partHashes(path);
    QVERIFY(!parts.empty());
    if (!right)
        for (auto& p : parts)
            p[0] = uint8(~p[0]);   // another file of the same size and name
    const QByteArray hash = fileHash(parts);

    Rig rig;
    QVERIFY(rig.up());
    auto part = std::make_unique<PartFile>();
    part->setFileName(file.fileName());
    part->setFileSize(EMFileSize(uint64(file.size())));
    part->setTmpPath(rig.dir.filePath(QStringLiteral("temp")));
    part->setFileHash(reinterpret_cast<const uint8*>(hash.constData()));
    if (parts.size() > 1)
        QVERIFY(part->fileIdentifier().setMD4HashSet(parts));
    QVERIFY(part->createPartFile(rig.dir.filePath(QStringLiteral("temp"))));
    PartFile* pf = part.release();
    rig.queue->addDownload(pf);

    CandidateHit hit;
    hit.kind = CandidateHit::Kind::Torrent;
    hit.id = QCryptographicHash::hash(source, QCryptographicHash::Md5);
    hit.name = file.fileName();
    hit.size = std::uint64_t(file.size());
    hit.sources = 1;
    hit.fetch = [source](const std::function<void(QByteArray)>& done) { done(source); };
    rig.cand->setSearch([hit](Ed3kCandidates::Step step, const Ed3kCandidates::Query&, const Ed3kCandidates::Found& found) {
        if (step != Ed3kCandidates::Step::Torrents)
            return false;
        found({hit});
        return true;
    });
    QSignalSpy confirmed(rig.cand.get(), &Ed3kCandidates::confirmed);
    QSignalSpy refused(rig.cand.get(), &Ed3kCandidates::refused);
    rig.cand->setEnabled(true);
    std::uint64_t most = 0;
    for (QDeadlineTimer until(20 * 60 * 1000); confirmed.isEmpty() && refused.isEmpty() && !until.hasExpired();) {
        rig.cand->tick();
        QTest::qWait(1000);
        pf->flushBuffer(true);
        most = std::max(most, rig.cand->bytesOf(hash));
    }
    qInfo("%lld bytes of the swarm taken before the verdict", static_cast<long long>(most));
    QVERIFY2(!confirmed.isEmpty() || !refused.isEmpty(), "no verdict: no peers, or the torrent has no such file");
    QVERIFY(most <= 2 * PARTSIZE || right);
    if (right) {
        QVERIFY(refused.isEmpty());
        bool any = false;
        for (uint32 p = 0; p < pf->partCount(); ++p)
            any = any || pf->isPartVerified(p);
        QVERIFY(any);
    } else {
        QVERIFY(confirmed.isEmpty());
        QVERIFY(rig.cand->isRefused(hash, hit));
        QTRY_VERIFY_WITH_TIMEOUT(rig.hiddenEmpty(), 10000);
        QCOMPARE(uint64(pf->totalGapSize()), uint64(file.size()));   // as before the candidate
        QVERIFY(rig.bt->torrents().isEmpty());
        QCOMPARE(rig.queue->userFileByID(reinterpret_cast<const uint8*>(hash.constData())), pf);
    }
}

void tst_Ed3kCandidatesLive::live_aCoreLooksForCandidates()
{
    if (env("EMULE_CANDIDATE_LIVE") != QLatin1StringView("1"))
        QSKIP("live: set EMULE_CANDIDATE_LIVE=1");
    const QString link = env("EMULE_CANDIDATE_LINK");
    if (link.isEmpty())
        QSKIP("no EMULE_CANDIDATE_LINK");
    const QString expect = env("EMULE_CANDIDATE_EXPECT");
    const int minutes = env("EMULE_CANDIDATE_MIN").isEmpty() ? 25 : std::max(1, env("EMULE_CANDIDATE_MIN").toInt());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const int web = freePort();
    const int ipc = freePort();
    QDir().mkpath(dir.filePath(QStringLiteral("cfg")));
    QDir().mkpath(dir.filePath(QStringLiteral("temp")));
    QDir().mkpath(dir.filePath(QStringLiteral("incoming")));
    // the ports of .env (forwarded ones), else free ones: LowID and firewalled, good enough to search
    const auto port = [](const char* name, int other) { return env(name).toInt() > 0 ? env(name).toInt() : other; };
    QFile prefs(dir.filePath(QStringLiteral("cfg/preferences.yml")));
    QVERIFY(prefs.open(QIODevice::WriteOnly));
    prefs.write(QStringLiteral("general:\n  nick: test\n  autoConnect: true\n  reconnect: true\n"
                               "network:\n  port: %1\n  udpPort: %2\n  networkED2K: true\n"
                               "bandwidth:\n  maxDownload: 80\n  maxUpload: 40\n"   // not complete before the lookup
                               "directories:\n  incomingDir: %3/incoming\n  tempDirs: [%3/temp]\n"
                               "logging:\n  verbose: true\n  ed3kVerboseLog: true\n"
                               "webserver:\n  enabled: true\n  port: %4\n  apiKey: %5\n  restApiEnabled: true\n  listenAddress: 127.0.0.1\n"
                               "kademlia:\n  enabled: true\n"
                               "bittorrent:\n  enabled: true\n  listenPort: %6\n"
                               "ed3k:\n  enabled: true\n  udpPort: %7\n  candidates: true\n  candidateSources: 100000\n")
                    .arg(QString::number(port("EMULE_TCP_PORT", freePort())), QString::number(port("EMULE_UDP_PORT", freePort())), dir.path(),
                         QString::number(web), QString::fromLatin1(kKey), QString::number(freePort()), QString::number(freePort()))
                    .toUtf8());
    prefs.close();

    QProcess core;
    core.setProcessChannelMode(QProcess::MergedChannels);
    QByteArray log;
    QFile copy(env("EMULE_CANDIDATE_LOG"));
    if (!copy.fileName().isEmpty())
        QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Unbuffered));
    connect(&core, &QProcess::readyRead, this, [&] {
        const QByteArray more = core.readAll();
        log += more;
        if (copy.isOpen())
            copy.write(more);
    });
    core.start(QStringLiteral(EMULE_STRINGIFY(EMULECORED_PATH)), {QStringLiteral("--config"), dir.filePath(QStringLiteral("cfg")), QStringLiteral("--port"), QString::number(ipc)});
    QVERIFY2(core.waitForStarted(10000), qPrintable(core.errorString()));
    const auto quit = qScopeGuard([&] {
        core.terminate();
        if (!core.waitForFinished(60000))
            core.kill();
    });
    QVERIFY(QTest::qWaitFor([&] {
        int status = 0;
        (void)api(web, QStringLiteral("/health"), {}, &status);
        return status == 200;
    }, 60000));
    const QString path = link.startsWith(QLatin1String("ed2k:")) ? QStringLiteral("/downloads") : QStringLiteral("/ed3k/downloads");
    int status = 0;
    const auto added = api(web, path, {{QStringLiteral("link"), link}}, &status);
    QVERIFY2(status >= 200 && status < 300, QJsonDocument(added).toJson().constData());

    // five minutes short of sources first, then the steps
    const QDeadlineTimer until(qint64(minutes) * 60 * 1000);
    const auto lines = [&](const char* what) {
        QStringList out;
        for (const QByteArray& l : log.split('\n'))
            if (l.contains(what))
                out << QString::fromUtf8(l).trimmed();
        return out;
    };
    QElapsedTimer lastStep;
    lastStep.start();
    while (!until.hasExpired() && core.state() == QProcess::Running) {
        QTest::qWait(2000);
        if (!lines("is the same file, its bytes are used").isEmpty() || !lines("): discarded").isEmpty())
            break;
        // the last step (the connected server) answered a while ago and nothing is tried
        if (lines("candidates, step 4").isEmpty())
            lastStep.restart();
        else if (expect.isEmpty() && lastStep.hasExpired(15'000) && lines("as a candidate").isEmpty())
            break;
    }
    const QStringList steps = lines("candidates, step");
    for (const auto* what : {"candidates, step", "as a candidate", "is the same file", "): discarded", "given up"})
        for (const QString& l : lines(what))
            qInfo().noquote() << l;
    QVERIFY2(lines("Download completed").isEmpty(), "complete before the verdict: take a larger file");
    QVERIFY2(core.state() == QProcess::Running, log.right(4000).constData());
    // step 0 is the open searches: a network must have answered too
    QVERIFY2(std::ranges::any_of(steps, [](const QString& l) { return !l.contains(QLatin1String("step 0")); }), log.right(4000).constData());
    if (expect == QLatin1String("confirmed"))
        QVERIFY(!lines("is the same file, its bytes are used").isEmpty());
    else if (expect == QLatin1String("refused"))
        QVERIFY(!lines("): discarded").isEmpty());
    core.terminate();
    QVERIFY(core.waitForFinished(60000));
    QCOMPARE(core.exitStatus(), QProcess::NormalExit);
    QCOMPARE(core.exitCode(), 0);
    QVERIFY(QFileInfo::exists(dir.filePath(QStringLiteral("cfg/ed3k/candidates.json"))));
}

QJsonObject tst_Ed3kCandidatesLive::api(int port, const QString& path, const QJsonObject& body, int* status)
{
    QNetworkAccessManager net;
    QNetworkRequest req(QUrl(QStringLiteral("http://127.0.0.1:%1/api/v1%2").arg(port).arg(path)));
    req.setRawHeader("X-Api-Key", kKey);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    req.setTransferTimeout(10000);
    std::unique_ptr<QNetworkReply> reply(body.isEmpty() ? net.get(req) : net.post(req, QJsonDocument(body).toJson()));
    (void)QTest::qWaitFor([&] { return reply->isFinished(); }, 15000);
    if (status)
        *status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    return QJsonDocument::fromJson(reply->readAll()).object();
}

QTEST_GUILESS_MAIN(tst_Ed3kCandidatesLive)
#include "tst_Ed3kCandidatesLive.moc"
