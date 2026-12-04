/// @file tst_Ed3kLiveStreamLive.cpp
/// @brief ed3k live streams end to end (live.md): real emulecored processes on loopback, a real
/// ffmpeg encoder, the stream checked by ffprobe. Only with EMULE_ED3K_STREAM_LIVE=1; the rest
/// from the environment or the project .env:
///
/// - Three scratch cores on a private ed3k network (EMULE_ED3K_NETWORK, a fresh name), linked by
///   ed3k:node links: A broadcasts, B finds the channel by an ed3k channel search (REST
///   type ed3kLive: the channel file published under its keywords) and watches it, C watches the
///   broadcast's ed3k:live link. A third node is needed: with two, the keyword record lands on
///   the searcher itself, which only asks its contacts.
/// - ffmpeg writes HLS fMP4 (H.264 baseline + AAC) into A's folder in real time (-re).
/// - The streams served on B's and C's loopback (live-<id>.localhost:<sitePort>) are read like a
///   player and must probe as h264 + aac with decodable frames; Stop on A ends them (410).
/// - EMULE_FFMPEG / EMULE_FFPROBE: other binaries; EMULE_ED3K_STREAM_MIN (default 10) the time
///   given; EMULE_ED3K_STREAM_LOG a folder for the cores' logs and the stream copies.
/// Nothing reaches the public networks (eD2K, Kad, BT off; ed3k private and bound to loopback).

#include "LiveCore.h"
#include "LiveCoreIpc.h"
#include "TestHelpers.h"

#include <QDeadlineTimer>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QProcess>
#include <QRandomGenerator>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <array>
#include <memory>

using eMule::Ipc::IpcMsgType;
using eMule::testing::CoreIpc;
using eMule::testing::coreApi;
using eMule::testing::freePort;

namespace {

QString env(const char* name)
{
    return qEnvironmentVariable(name).trimmed();
}

constexpr auto kKey = "ed3k-stream-live-test-key-0123456789";
// H.264 constrained baseline 3.0 + AAC-LC: what the ffmpeg line below writes (RFC 6381)
constexpr auto kCodecs = "avc1.42C01E,mp4a.40.2";

QString tool(const char* envName, const char* name)
{
    const QString given = env(envName);
    return given.isEmpty() ? QStandardPaths::findExecutable(QString::fromLatin1(name)) : given;
}

/// One scratch emulecored: its folder, ports, process, IPC.
struct Core {
    QString name;
    std::unique_ptr<QTemporaryDir> dir;
    int ipcPort = 0;
    int webPort = 0;
    int sitePort = 0;
    int ed3kPort = 0;
    QProcess process;
    QByteArray log;
    CoreIpc ipc;
    QString nodeId;

    QJsonObject api(const QString& path, const QJsonObject& body = {}, int* status = nullptr) const
    {
        return coreApi(webPort, kKey, path, body, status);
    }
    /// GetEd3kLive rows: watched streams and our broadcasts
    QCborArray streams()
    {
        const auto live = ipc.call(IpcMsgType::GetEd3kLive);
        return live ? live->value(QStringLiteral("streams")).toArray() : QCborArray{};
    }
    QCborMap stream(const QString& id)
    {
        for (const auto& v : streams())
            if (v.toMap().value(QStringLiteral("id")).toString() == id)
                return v.toMap();
        return {};
    }
};

/// The body of a GET of a stream at 127.0.0.1:@p port (Host live-<id>.localhost), read for
/// @p ms like a player; chunked encoding taken off. @p status gets the HTTP status.
QByteArray readStream(int port, const QString& id, int ms, int* status)
{
    QTcpSocket s;
    s.connectToHost(QHostAddress::LocalHost, quint16(port));
    if (!s.waitForConnected(5000))
        return {};
    s.write("GET /stream HTTP/1.1\r\nHost: live-" + id.toLatin1() + ".localhost:" + QByteArray::number(port)
            + "\r\nAccept: */*\r\nConnection: close\r\n\r\n");
    QByteArray raw;
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms && s.state() == QAbstractSocket::ConnectedState) {
        s.waitForReadyRead(200);
        raw += s.readAll();
    }
    raw += s.readAll();
    const qsizetype head = raw.indexOf("\r\n\r\n");
    if (head < 0)
        return {};
    const QByteArray headers = raw.left(head);
    *status = headers.mid(headers.indexOf(' ') + 1, 3).toInt();
    QByteArray rest = raw.mid(head + 4);
    if (!headers.toLower().contains("transfer-encoding: chunked"))
        return rest;
    QByteArray body;
    for (qsizetype at = 0;;) {
        const qsizetype eol = rest.indexOf("\r\n", at);
        if (eol < 0)
            break;
        bool ok = false;
        const qsizetype size = rest.mid(at, eol - at).split(';').first().trimmed().toLongLong(&ok, 16);
        if (!ok || size == 0 || eol + 2 + size > rest.size())
            break;   // the last chunk, or cut off by us
        body += rest.mid(eol + 2, size);
        at = eol + 2 + size + 2;
    }
    return body;
}

/// ffprobe's "codec_name,codec_type" lines of @p file
QStringList probeStreams(const QString& ffprobe, const QString& file)
{
    QProcess p;
    p.start(ffprobe, {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-show_entries"), QStringLiteral("stream=codec_name,codec_type"),
                      QStringLiteral("-of"), QStringLiteral("csv=p=0"), file});
    if (!p.waitForFinished(30000))
        return {};
    // CRLF on Windows: lines trimmed
    QStringList lines;
    for (const QString& l : QString::fromUtf8(p.readAllStandardOutput()).split(QLatin1Char('\n'), Qt::SkipEmptyParts))
        if (const QString t = l.trimmed(); !t.isEmpty())
            lines << t;
    return lines;
}

/// video frames ffprobe decodes from @p file
int decodedFrames(const QString& ffprobe, const QString& file)
{
    QProcess p;
    p.start(ffprobe, {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-count_frames"), QStringLiteral("-select_streams"),
                      QStringLiteral("v:0"), QStringLiteral("-show_entries"), QStringLiteral("stream=nb_read_frames"), QStringLiteral("-of"),
                      QStringLiteral("csv=p=0"), file});
    if (!p.waitForFinished(60000))
        return -1;
    return QString::fromUtf8(p.readAllStandardOutput()).trimmed().toInt();
}

} // namespace

class tst_Ed3kLiveStreamLive : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void live_aBroadcastIsFoundWatchedAndPlayed();
    void cleanup();

private:
    bool startCore(Core& c, const QString& network);
    void saveLogs();

    std::array<Core, 3> m_cores;
    QProcess m_ffmpeg;
};

void tst_Ed3kLiveStreamLive::initTestCase()
{
    eMule::testing::loadProjectEnv();
    m_cores[0].name = QStringLiteral("A");
    m_cores[1].name = QStringLiteral("B");
    m_cores[2].name = QStringLiteral("C");
}

void tst_Ed3kLiveStreamLive::live_aBroadcastIsFoundWatchedAndPlayed()
{
    if (env("EMULE_ED3K_STREAM_LIVE") != QLatin1StringView("1"))
        QSKIP("live: set EMULE_ED3K_STREAM_LIVE=1");
    const QString ffmpeg = tool("EMULE_FFMPEG", "ffmpeg");
    const QString ffprobe = tool("EMULE_FFPROBE", "ffprobe");
    if (ffmpeg.isEmpty() || ffprobe.isEmpty())
        QSKIP("no ffmpeg/ffprobe (PATH, EMULE_FFMPEG, EMULE_FFPROBE)");
    const int minutes = env("EMULE_ED3K_STREAM_MIN").isEmpty() ? 10 : std::max(1, env("EMULE_ED3K_STREAM_MIN").toInt());
    const QDeadlineTimer until(qint64(minutes) * 60 * 1000);

    // a network of our own: these nodes find no one else and no one finds them
    const QString network = QStringLiteral("stream-live-%1").arg(QRandomGenerator::global()->generate64(), 0, 16);
    for (Core& c : m_cores)
        QVERIFY2(startCore(c, network), qPrintable(c.name + QStringLiteral(": ") + QString::fromUtf8(c.log.right(3000))));
    Core& a = m_cores[0];
    Core& b = m_cores[1];
    Core& c = m_cores[2];

    // every node knows every other (bootstrap.md §1 source 3, as the GUI's node link)
    for (Core& from : m_cores)
        for (const Core& to : m_cores) {
            if (&from == &to)
                continue;
            QString why;
            const QString link = QStringLiteral("ed3k:node?id=%1&ep=127.0.0.1:%2").arg(to.nodeId).arg(to.ed3kPort);
            QVERIFY2(from.ipc.call(IpcMsgType::OpenEd3kNodeLink, {link}, &why), qPrintable(from.name + QStringLiteral(": ") + why));
        }

    // the encoder: HLS fMP4 in real time into A's folder (live.md §4, as the feature page says)
    const QString hls = a.dir->filePath(QStringLiteral("hls"));
    QVERIFY(QDir().mkpath(hls));
    m_ffmpeg.setWorkingDirectory(hls);
    m_ffmpeg.setProcessChannelMode(QProcess::MergedChannels);
    m_ffmpeg.start(ffmpeg, QStringList{QStringLiteral("-hide_banner"), QStringLiteral("-loglevel"), QStringLiteral("error"), QStringLiteral("-re"),
                                       QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), QStringLiteral("testsrc2=size=640x360:rate=25"),
                                       QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), QStringLiteral("sine=frequency=440:sample_rate=48000"),
                                       QStringLiteral("-c:v"), QStringLiteral("libx264"), QStringLiteral("-profile:v"), QStringLiteral("baseline"),
                                       QStringLiteral("-level"), QStringLiteral("3.0"), QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"),
                                       QStringLiteral("-preset"), QStringLiteral("veryfast"), QStringLiteral("-tune"), QStringLiteral("zerolatency"),
                                       QStringLiteral("-g"), QStringLiteral("50"), QStringLiteral("-keyint_min"), QStringLiteral("50"),
                                       QStringLiteral("-sc_threshold"), QStringLiteral("0"), QStringLiteral("-b:v"), QStringLiteral("800k"),
                                       QStringLiteral("-c:a"), QStringLiteral("aac"), QStringLiteral("-b:a"), QStringLiteral("96k"),
                                       QStringLiteral("-f"), QStringLiteral("hls"), QStringLiteral("-hls_time"), QStringLiteral("2"),
                                       QStringLiteral("-hls_list_size"), QStringLiteral("10"), QStringLiteral("-hls_flags"),
                                       QStringLiteral("delete_segments+independent_segments"), QStringLiteral("-hls_segment_type"),
                                       QStringLiteral("fmp4"), QStringLiteral("-hls_fmp4_init_filename"), QStringLiteral("init.mp4"),
                                       QStringLiteral("live.m3u8")});
    QVERIFY2(m_ffmpeg.waitForStarted(10000), qPrintable(m_ffmpeg.errorString()));
    QVERIFY2(QTest::qWaitFor([&] {
        QFile pl(QDir(hls).filePath(QStringLiteral("live.m3u8")));
        return pl.open(QIODevice::ReadOnly) && pl.readAll().count("#EXTINF") >= 2;
    }, 30000), m_ffmpeg.readAll().constData());

    // A broadcasts: [folder, title, private, playlist, codecs, comment, lang, kbps]
    const QString word = QStringLiteral("emuleqtlivetest%1").arg(QRandomGenerator::global()->bounded(100000, 999999));
    QString why;
    const auto started = a.ipc.call(IpcMsgType::BroadcastEd3kLive,
                                    {hls, QStringLiteral("%1 Test Pattern").arg(word), false, QString(), QString::fromLatin1(kCodecs),
                                     QStringLiteral("ffmpeg testsrc2"), QStringLiteral("en"), qint64(900)},
                                    &why);
    QVERIFY2(started, qPrintable(why));
    const QString broadcastId = started->value(QStringLiteral("id")).toString();
    const QString link = started->value(QStringLiteral("link")).toString();
    QVERIFY2(link.startsWith(QLatin1String("ed3k:live?")), qPrintable(link));

    // on air, segments sent, the channel file shared (§1.2)
    QString channelFile;
    QVERIFY2(QTest::qWaitFor([&] {
        const QCborMap row = a.stream(broadcastId);
        channelFile = row.value(QStringLiteral("channelFile")).toString().toLower();
        return row.value(QStringLiteral("segments")).toInteger() > 0 && !channelFile.isEmpty();
    }, 60000), qPrintable(QStringLiteral("broadcast not on air: ") + QCborValue(a.stream(broadcastId)).toDiagnosticNotation()));
    qInfo().noquote() << "on air:" << link << "channel file" << channelFile;

    // C joins by the link
    const auto byLink = c.ipc.call(IpcMsgType::WatchEd3kLive, {link}, &why);
    QVERIFY2(byLink, qPrintable(why));
    const QString linkStream = byLink->value(QStringLiteral("id")).toString();
    QCOMPARE(linkStream, broadcastId);

    // B finds the channel by keyword: the record was published to Kad, then searched there
    qint64 size = 0;
    {
        qint64 searchId = 0;
        int status = 0;
        for (QElapsedTimer again; size == 0 && !until.hasExpired();) {
            if (searchId == 0 || again.hasExpired(60'000)) {
                const auto r = b.api(QStringLiteral("/search"), {{QStringLiteral("expression"), word}, {QStringLiteral("type"), QStringLiteral("ed3kLive")}},
                                     &status);
                QVERIFY2(status < 400, QJsonDocument(r).toJson(QJsonDocument::Compact).constData());
                searchId = r.value(QStringLiteral("searchID")).toInteger();
                again.start();
            }
            QTest::qWait(3000);
            if (searchId == 0)
                continue;
            const auto results = b.api(QStringLiteral("/search/%1/results?limit=200").arg(searchId));
            for (const auto& v : results.value(QStringLiteral("items")).toArray()) {
                const auto row = v.toObject();
                if (row.value(QStringLiteral("ed3kRoot")).toString().toLower() == channelFile) {
                    size = row.value(QStringLiteral("fileSize")).toInteger();
                    qInfo().noquote() << "found:" << QJsonDocument(row).toJson(QJsonDocument::Compact);
                }
            }
        }
    }
    QVERIFY2(size > 0, "the channel was not found by its keyword");

    // B watches the channel file found (fetched first: may answer later)
    const auto found = b.ipc.call(IpcMsgType::WatchEd3kLiveFile, {channelFile, size}, &why, 60000);
    QVERIFY2(found, qPrintable(why));
    QString foundStream = found->value(QStringLiteral("id")).toString();
    if (found->value(QStringLiteral("pending")).toBool()) {
        QString error;
        QVERIFY2(QTest::qWaitFor([&] {
            for (const auto& p : b.ipc.pushes)
                if (p.type() == IpcMsgType::PushEd3kLiveFileWatched && p.fieldString(0) == channelFile) {
                    foundStream = p.fieldMap(2).value(QStringLiteral("id")).toString();
                    error = p.fieldBool(1) ? QString() : p.fieldMap(2).value(QStringLiteral("error")).toString();
                    return true;
                }
            return false;
        }, 60000), "the channel file was not fetched");
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }
    QCOMPARE(foundStream, broadcastId);

    // both viewers playing
    for (Core* v : {&b, &c})
        QVERIFY2(QTest::qWaitFor([&] {
            const QCborMap row = v->stream(broadcastId);
            return row.value(QStringLiteral("state")).toInteger() == 1 && row.value(QStringLiteral("segments")).toInteger() >= 2;
        }, 120000), qPrintable(v->name + QStringLiteral(" not playing: ") + QCborValue(v->stream(broadcastId)).toDiagnosticNotation()));

    // read like a player, probe like one
    const QString out = env("EMULE_ED3K_STREAM_LOG").isEmpty() ? a.dir->path() : env("EMULE_ED3K_STREAM_LOG");
    for (Core* v : {&b, &c}) {
        int status = 0;
        const QByteArray body = readStream(v->sitePort, broadcastId, 12000, &status);
        QCOMPARE(status, 200);
        QVERIFY2(body.size() > 100 * 1024, qPrintable(QStringLiteral("%1: %2 bytes").arg(v->name).arg(body.size())));
        const QString file = QDir(out).filePath(QStringLiteral("stream-%1.mp4").arg(v->name));
        QFile f(file);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(body);
        f.close();
        const QStringList streams = probeStreams(ffprobe, file);
        qInfo().noquote() << v->name << body.size() << "bytes:" << streams.join(QLatin1String(" | "));
        QVERIFY2(streams.contains(QLatin1String("h264,video")), qPrintable(streams.join(QLatin1Char(' '))));
        QVERIFY2(streams.contains(QLatin1String("aac,audio")), qPrintable(streams.join(QLatin1Char(' '))));
        const int frames = decodedFrames(ffprobe, file);
        QVERIFY2(frames >= 100, qPrintable(QStringLiteral("%1: %2 frames decoded").arg(v->name).arg(frames)));   // 4 s at 25 fps
    }
    // a browser gets the player page
    {
        QTcpSocket s;
        s.connectToHost(QHostAddress::LocalHost, quint16(b.sitePort));
        QVERIFY(s.waitForConnected(5000));
        s.write("GET / HTTP/1.1\r\nHost: live-" + broadcastId.toLatin1() + ".localhost:" + QByteArray::number(b.sitePort)
                + "\r\nAccept: text/html\r\nConnection: close\r\n\r\n");
        QByteArray page;
        QTRY_VERIFY_WITH_TIMEOUT((page += s.readAll()).contains("<video"), 5000);
    }

    // Stop on A ends the broadcast for both viewers
    QVERIFY(a.ipc.call(IpcMsgType::LeaveEd3kLive, {broadcastId}, &why));
    for (Core* v : {&b, &c})
        QVERIFY2(QTest::qWaitFor([&] { return v->stream(broadcastId).value(QStringLiteral("state")).toInteger() == 4; }, 60000),
                 qPrintable(v->name + QStringLiteral(" did not see the end: ") + QCborValue(v->stream(broadcastId)).toDiagnosticNotation()));
    int status = 0;
    (void)readStream(b.sitePort, broadcastId, 2000, &status);
    QCOMPARE(status, 410);

    for (Core& core : m_cores)
        QVERIFY2(core.process.state() == QProcess::Running, qPrintable(core.name + QStringLiteral(" quit")));
}

void tst_Ed3kLiveStreamLive::cleanup()
{
    if (m_ffmpeg.state() != QProcess::NotRunning) {
        m_ffmpeg.terminate();
        if (!m_ffmpeg.waitForFinished(5000))
            m_ffmpeg.kill();
    }
    saveLogs();
    for (Core& c : m_cores) {
        if (c.process.state() == QProcess::NotRunning)
            continue;
        c.process.terminate();
        if (!c.process.waitForFinished(60000))
            c.process.kill();
    }
}

bool tst_Ed3kLiveStreamLive::startCore(Core& c, const QString& network)
{
    c.dir = std::make_unique<QTemporaryDir>();
    if (!c.dir->isValid())
        return false;
    const QDir d(c.dir->path());
    for (const auto* sub : {"cfg", "temp", "incoming"})
        QDir().mkpath(d.filePath(QLatin1String(sub)));
    c.ipcPort = freePort();
    c.webPort = freePort();
    c.sitePort = freePort();
    c.ed3kPort = freePort();
    QFile prefs(d.filePath(QStringLiteral("cfg/preferences.yml")));
    if (!prefs.open(QIODevice::WriteOnly))
        return false;
    // ed3k only, on loopback; autoConnect starts it (Ed3kBridge::connectWanted)
    prefs.write(QStringLiteral("general:\n  nick: %1\n  autoConnect: true\n  reconnect: true\n"
                               "network:\n  port: %2\n  udpPort: %3\n  networkED2K: false\n  bindAddress: 127.0.0.1\n"
                               "directories:\n  incomingDir: %4/incoming\n  tempDirs: [%4/temp]\n"
                               "logging:\n  verbose: true\n  ed3kVerboseLog: true\n"
                               "webserver:\n  enabled: true\n  port: %5\n  apiKey: %6\n  restApiEnabled: true\n  listenAddress: 127.0.0.1\n"
                               "kademlia:\n  enabled: false\n"
                               "bittorrent:\n  enabled: false\n"
                               "ed3k:\n  enabled: true\n  udpPort: %7\n  forceOpen: true\n  nodeListAuto: false\n  seedFromEd2k: false\n"
                               "  sitePort: %8\n")
                    .arg(QStringLiteral("live") + c.name, QString::number(freePort()), QString::number(freePort()), c.dir->path(),
                         QString::number(c.webPort), QString::fromLatin1(kKey), QString::number(c.ed3kPort), QString::number(c.sitePort))
                    .toUtf8());
    prefs.close();

    QProcessEnvironment e = QProcessEnvironment::systemEnvironment();
    e.insert(QStringLiteral("EMULE_ED3K_NETWORK"), network);
    c.process.setProcessEnvironment(e);
    c.process.setProcessChannelMode(QProcess::MergedChannels);
    QObject::connect(&c.process, &QProcess::readyRead, this, [&c] { c.log += c.process.readAll(); });
    c.process.start(QStringLiteral(EMULE_STRINGIFY(EMULECORED_PATH)),
                    {QStringLiteral("--config"), d.filePath(QStringLiteral("cfg")), QStringLiteral("--port"), QString::number(c.ipcPort)});
    if (!c.process.waitForStarted(10000))
        return false;
    if (!QTest::qWaitFor([&] {
            int status = 0;
            (void)c.api(QStringLiteral("/health"), {}, &status);
            return status == 200;
        }, 60000))
        return false;
    if (!c.ipc.connect(c.ipcPort))
        return false;
    // the node runs: its id for the others' links
    return QTest::qWaitFor([&] {
        const auto st = c.ipc.call(IpcMsgType::GetEd3kStatus);
        if (!st || !st->value(QStringLiteral("running")).toBool())
            return false;
        c.nodeId = st->value(QStringLiteral("nodeId")).toString();
        return !c.nodeId.isEmpty();
    }, 60000);
}

void tst_Ed3kLiveStreamLive::saveLogs()
{
    const QString out = env("EMULE_ED3K_STREAM_LOG");
    if (out.isEmpty())
        return;
    QDir().mkpath(out);
    for (Core& c : m_cores) {
        QFile f(QDir(out).filePath(QStringLiteral("core-%1.log").arg(c.name)));
        if (f.open(QIODevice::WriteOnly))
            f.write(c.log);
    }
}

QTEST_GUILESS_MAIN(tst_Ed3kLiveStreamLive)
#include "tst_Ed3kLiveStreamLive.moc"
