/// @file tst_Ed3kEd2kJoinLive.cpp
/// @brief An ed3k search row of a file with a known eD2K hash becomes one eD2K download fed from
/// ed3k (Protocol.md §14.4), on the real networks. Only with EMULE_ED3K_JOIN_LIVE=1; the rest from
/// the environment or the project .env:
///
/// - A scratch emulecored (eD2K, Kad, ed3k on; free ports or EMULE_TCP_PORT/EMULE_UDP_PORT) asks
///   ed3k for the eMule Qt v0.8.5 Windows setup (no web seed), downloads the row through the REST
///   API like the web UI, and must list it as the eD2K download of its MD4. Passes when servers
///   and Kad found eD2K sources and both networks sent bytes (complete: ed3k part between 0 and
///   the size; else pair trusted + an eD2K source transferring) within EMULE_ED3K_JOIN_MIN
///   minutes (default 15). Needs an ed3k peer and eD2K sources of that file.
/// - EMULE_ED3K_JOIN_LINK: an ed3k:file link with ed2k= to add instead of searching.
/// - EMULE_ED3K_JOIN_EXPECT=any: an eD2K or ed3k byte is enough. EMULE_ED3K_JOIN_LOG: core log copy.
/// Nothing is left behind; the file name reaches the ed3k network.

#include "LiveCore.h"
#include "TestHelpers.h"

#include <QDeadlineTimer>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>

using eMule::testing::coreApi;
using eMule::testing::freePort;

namespace {

QString env(const char* name)
{
    return qEnvironmentVariable(name).trimmed();
}

constexpr auto kKey = "ed3k-join-live-test-key-0123456789";
constexpr auto kName = "eMuleQt-v0.8.5-win64-setup.exe";
constexpr qint64 kSize = 66064394;
constexpr auto kMd4 = "0f98283c697e2c8012fae3ea6fc87c6c";

} // namespace

class tst_Ed3kEd2kJoinLive : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void live_anEd3kRowOfKnownEd2kHashGetsBothNetworks();

private:
    QJsonObject api(const QString& path, const QJsonObject& body = {}, int* status = nullptr) const
    {
        return coreApi(m_web, kKey, path, body, status);
    }

    int m_web = 0;
};

void tst_Ed3kEd2kJoinLive::initTestCase()
{
    eMule::testing::loadProjectEnv();
}

void tst_Ed3kEd2kJoinLive::live_anEd3kRowOfKnownEd2kHashGetsBothNetworks()
{
    if (env("EMULE_ED3K_JOIN_LIVE") != QLatin1StringView("1"))
        QSKIP("live: set EMULE_ED3K_JOIN_LIVE=1");
    const QString link = env("EMULE_ED3K_JOIN_LINK");
    const bool anyBytes = env("EMULE_ED3K_JOIN_EXPECT") == QLatin1StringView("any");
    const int minutes = env("EMULE_ED3K_JOIN_MIN").isEmpty() ? 15 : std::max(1, env("EMULE_ED3K_JOIN_MIN").toInt());

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    m_web = freePort();
    const int ipc = freePort();
    for (const auto* d : {"cfg", "temp", "incoming"})
        QDir().mkpath(dir.filePath(QLatin1String(d)));
    const auto port = [](const char* name, int other) { return env(name).toInt() > 0 ? env(name).toInt() : other; };
    QFile prefs(dir.filePath(QStringLiteral("cfg/preferences.yml")));
    QVERIFY(prefs.open(QIODevice::WriteOnly));
    prefs.write(QStringLiteral("general:\n  nick: test\n  autoConnect: true\n  reconnect: true\n"
                               "network:\n  port: %1\n  udpPort: %2\n  networkED2K: true\n"
                               "directories:\n  incomingDir: %3/incoming\n  tempDirs: [%3/temp]\n"
                               "logging:\n  verbose: true\n  ed3kVerboseLog: true\n"
                               "webserver:\n  enabled: true\n  port: %4\n  apiKey: %5\n  restApiEnabled: true\n  listenAddress: 127.0.0.1\n"
                               "kademlia:\n  enabled: true\n"
                               "bittorrent:\n  enabled: false\n"
                               "ed3k:\n  enabled: true\n  udpPort: %6\n  jointDownloads: true\n")
                    .arg(QString::number(port("EMULE_TCP_PORT", freePort())), QString::number(port("EMULE_UDP_PORT", freePort())), dir.path(),
                         QString::number(m_web), QString::fromLatin1(kKey), QString::number(freePort()))
                    .toUtf8());
    prefs.close();

    QProcess core;
    core.setProcessChannelMode(QProcess::MergedChannels);
    QByteArray log;
    QFile copy(env("EMULE_ED3K_JOIN_LOG"));
    if (!copy.fileName().isEmpty())
        QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Unbuffered));
    connect(&core, &QProcess::readyRead, this, [&] {
        const QByteArray more = core.readAll();
        log += more;
        if (copy.isOpen())
            copy.write(more);
    });
    core.start(QStringLiteral(EMULE_STRINGIFY(EMULECORED_PATH)),
               {QStringLiteral("--config"), dir.filePath(QStringLiteral("cfg")), QStringLiteral("--port"), QString::number(ipc)});
    QVERIFY2(core.waitForStarted(10000), qPrintable(core.errorString()));
    const auto quit = qScopeGuard([&] {
        core.terminate();
        if (!core.waitForFinished(60000))
            core.kill();
    });
    QVERIFY(QTest::qWaitFor([&] {
        int status = 0;
        (void)api(QStringLiteral("/health"), {}, &status);
        return status == 200;
    }, 60000));
    const auto lines = [&](const char* what) {
        QStringList out;
        for (const QByteArray& l : log.split('\n'))
            if (l.contains(what))
                out << QString::fromUtf8(l).trimmed();
        return out;
    };
    const QDeadlineTimer until(qint64(minutes) * 60 * 1000);
    int status = 0;

    QString root;
    if (!link.isEmpty()) {
        QVERIFY2(link.contains(QLatin1String("ed2k=")), "EMULE_ED3K_JOIN_LINK needs ed2k=");
        const auto added = api(QStringLiteral("/ed3k/downloads"), {{QStringLiteral("link"), link}}, &status);
        QVERIFY2(status >= 200 && status < 300, QJsonDocument(added).toJson().constData());
        root = added.value(QStringLiteral("items")).toArray().first().toObject().value(QStringLiteral("root")).toString();
    } else {
        // the ed3k network first: a search before it is joined finds nothing
        QJsonObject row;
        qint64 searchId = 0;
        for (QElapsedTimer again; row.isEmpty() && !until.hasExpired() && core.state() == QProcess::Running;) {
            if (searchId == 0 || again.hasExpired(90'000)) {
                const auto started = api(QStringLiteral("/search"),
                                         {{QStringLiteral("expression"), QString::fromLatin1(kName)}, {QStringLiteral("type"), QStringLiteral("ed3k")}},
                                         &status);
                if (status >= 200 && status < 300)
                    searchId = started.value(QStringLiteral("searchID")).toInteger();
                again.start();
            }
            QTest::qWait(3000);
            if (searchId == 0)
                continue;
            const auto results = api(QStringLiteral("/search/%1/results?limit=200").arg(searchId));
            for (const auto& v : results.value(QStringLiteral("items")).toArray()) {
                const auto r = v.toObject();
                if (r.value(QStringLiteral("fileSize")).toInteger() == kSize && !r.value(QStringLiteral("ed3kRoot")).toString().isEmpty()) {
                    row = r;
                    break;
                }
            }
        }
        QVERIFY2(!row.isEmpty(), "no ed3k row of the v0.8.5 setup: is a peer sharing it online?");
        qInfo().noquote() << "ed3k row:" << QJsonDocument(row).toJson(QJsonDocument::Compact);
        const auto added = api(QStringLiteral("/search/%1/download").arg(searchId),
                               {{QStringLiteral("hash"), row.value(QStringLiteral("hash"))}, {QStringLiteral("paused"), false}}, &status);
        QVERIFY2(status >= 200 && status < 300, QJsonDocument(added).toJson().constData());
        root = added.value(QStringLiteral("ed3kRoot")).toString();
    }
    QCOMPARE(root.size(), 64);

    // one download: the eD2K one of the MD4, not a plain ed3k one
    const auto ed2k = api(QStringLiteral("/downloads/%1").arg(QLatin1String(kMd4)), {}, &status);
    QVERIFY2(status == 200, "not an eD2K download: eD2K sources are not looked for");
    QCOMPARE(ed2k.value(QStringLiteral("fileSize")).toInteger(), kSize);
    QVERIFY(!lines("ed3k file added as eD2K download").isEmpty());
    (void)api(QStringLiteral("/ed3k/downloads/%1").arg(root), {}, &status);
    QVERIFY2(status == 404, "a plain ed3k download of the root as well");

    // both networks: eD2K sources from servers and Kad, bytes from eD2K and from ed3k
    qint64 done = 0;
    int sources = 0;
    int transferring = 0;
    // Kad's answers for the MD4: a fast download may complete before any is added
    const QByteArray kadTarget = "target=" + QByteArray(kMd4).toUpper() + ", count=";
    const auto kadSources = [&] {
        qint64 n = 0;
        for (const QByteArray& l : log.split('\n'))
            if (const qsizetype at = l.indexOf(kadTarget); at >= 0)
                n += l.mid(at + kadTarget.size()).toLongLong();
        return n;
    };
    const auto trusted = [&] { return !lines("pair trusted").isEmpty(); };
    const auto complete = [&] { return !lines("Download completed").isEmpty(); };
    while (!until.hasExpired() && core.state() == QProcess::Running && !complete()) {
        QTest::qWait(3000);
        const auto f = api(QStringLiteral("/downloads/%1").arg(QLatin1String(kMd4)), {}, &status);
        if (status != 200)   // complete and off the list
            break;
        done = std::max(done, f.value(QStringLiteral("completedSize")).toInteger());
        sources = std::max(sources, f.value(QStringLiteral("sourceCount")).toInt());
        transferring = std::max(transferring, f.value(QStringLiteral("transferringSrcCount")).toInt());
        if (anyBytes && done > 0)
            break;
        // not complete in time is fine once both networks delivered
        if (trusted() && sources > 0 && kadSources() > 0 && transferring > 0 && until.remainingTime() < 60'000)
            break;
    }
    // complete before Kad answered: give its file search the time
    (void)QTest::qWaitFor([&] { return kadSources() > 0 || until.hasExpired(); }, 120'000);
    // "<n> bytes came over ed3k": logged when the download ends
    qint64 overEd3k = -1;
    for (const QString& l : lines("bytes came over ed3k")) {
        const auto words = l.section(QLatin1String("\": "), -1).split(QLatin1Char(' '));
        overEd3k = words.value(0).toLongLong();
    }
    qInfo("%lld bytes verified, %lld over ed3k, up to %d eD2K sources (%d transferring), %lld Kad sources, complete: %d",
          static_cast<long long>(done), static_cast<long long>(overEd3k), sources, transferring,
          static_cast<long long>(kadSources()), int(complete()));
    for (const auto* what : {"ed3k file added as eD2K download", "pair trusted", "came over ed3k", "also downloading over ed3k", "Download completed"})
        for (const QString& l : lines(what))
            qInfo().noquote() << l;
    QVERIFY2(core.state() == QProcess::Running, log.right(4000).constData());
    if (anyBytes) {
        QVERIFY2(done > 0 || complete(), "no byte from either network");
    } else {
        QVERIFY2(sources > 0, "no eD2K source found (servers, Kad)");
        QVERIFY2(kadSources() > 0, "Kad found no eD2K source");
        QVERIFY2(trusted() || overEd3k > 0, "no byte over ed3k");
        if (complete()) {
            QVERIFY2(overEd3k > 0 && overEd3k < kSize, "complete, but not from both networks");
        } else {
            QVERIFY2(transferring > 0, "no eD2K source sent bytes");
        }
    }

    core.terminate();
    QVERIFY(core.waitForFinished(60000));
    QCOMPARE(core.exitStatus(), QProcess::NormalExit);
    QCOMPARE(core.exitCode(), 0);
}

QTEST_GUILESS_MAIN(tst_Ed3kEd2kJoinLive)
#include "tst_Ed3kEd2kJoinLive.moc"
