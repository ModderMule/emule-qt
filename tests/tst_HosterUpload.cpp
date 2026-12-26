/// @file tst_HosterUpload.cpp
/// @brief Hoster uploads without hosters: zip volumes, the job rules, what is kept
/// (docs/hoster-upload.local.md §6).

#include "archive/ArchiveVolumeWriter.h"
#include "Ed3kHosterUpload.h"
#include "Ed3kHosterUploadJobs.h"
#include "Ed3kSession.h"
#include "Ed3kShared.h"
#include "prefs/Preferences.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/HashReads.h"
#include "utils/ShutdownFlag.h"

#include <QCryptographicHash>
#include <QDir>
#include <QJsonArray>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QElapsedTimer>
#include <QProcess>
#include <QScopeGuard>
#include <QThread>
#include <QThreadPool>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTest>

#include <archive.h>
#include <archive_entry.h>

#ifdef Q_OS_WIN
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace eMule;
using namespace eMule::ed3k;

namespace {

QByteArray pattern(qint64 n)
{
    QByteArray b(n, Qt::Uninitialized);
    for (qint64 i = 0; i < n; ++i)
        b[i] = char((i * 31 + i / 7) & 0xff);
    return b;
}

QByteArray readAll(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

/// the one entry of the zip made of @p volumes (joined), read back by libarchive
QByteArray unzip(const std::vector<ArchiveVolumeWriter::Volume>& volumes, QString* name, const QString& password = {})
{
    QByteArray joined;
    for (const auto& v : volumes)
        joined += readAll(v.path);
    std::unique_ptr<struct archive, decltype(&archive_read_free)> a(archive_read_new(), &archive_read_free);
    archive_read_support_format_zip(a.get());
    if (!password.isEmpty())
        archive_read_add_passphrase(a.get(), password.toUtf8().constData());
    if (archive_read_open_memory(a.get(), joined.constData(), std::size_t(joined.size())) != ARCHIVE_OK)
        return {};
    struct archive_entry* e = nullptr;
    if (archive_read_next_header(a.get(), &e) != ARCHIVE_OK)
        return {};
    *name = QString::fromUtf8(archive_entry_pathname_utf8(e));
    QByteArray out;
    char buf[65536];
    for (;;) {
        const la_ssize_t n = archive_read_data(a.get(), buf, sizeof buf);
        if (n < 0)
            return {};
        if (n == 0)
            break;
        out.append(buf, n);
    }
    return out;
}

[[maybe_unused]] void writeScript(const QString& path, const char* body)
{
    QFile f(path);
    if (f.open(QIODevice::WriteOnly))
        f.write(QByteArray("#!/bin/sh\n") + body);
    f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}

UploadJob jobWith(const QStringList& hosts, int copies)
{
    UploadJob j;
    j.hosts = hosts;
    j.copies = copies;
    return j;
}

class NoFiles final : public SharedFileSource {
public:
    std::vector<SharedEntry> files() const override { return {}; }
    std::optional<SharedEntry> find(const QByteArray&) const override { return std::nullopt; }
};

} // namespace

class tst_HosterUpload : public QObject {
    Q_OBJECT

private slots:
    void zip_splitsIntoEqualVolumes();
    void zip_singleVolumeIsPlainZip();
    void zip_isDeterministic();
    void zip_withPassword();
    void zip_cancel();
    void external_cancelKillsTheTool();
    void shutdown_leavesAStuckPackAndPacksAgain();
    void expandCommand_dropsPasswordToken();
    void volumeName_numbers();
    void nextHostFor_copiesAndRefusals();
    void nextHostFor_sizeLimit();
    void nextHostFor_videoOnly();
    void nextHostFor_manualOnly();
    void autoReason_rules();
    void excludedName_wildcards();
    void job_jsonRoundTrip();
    void prefs_partBytesClamped();
    void worker_missingIsToldAndFoundLater();
    void links_stayWhileTheDiskIsUnplugged();
    void original_sendsTheFileAndKeepsIt();
};

void tst_HosterUpload::zip_splitsIntoEqualVolumes()
{
    QTemporaryDir dir;
    const QByteArray data = pattern(5 * 1024 * 1024 + 123);
    const QString in = dir.filePath(QStringLiteral("input.bin"));
    QFile f(in);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(data);
    f.close();
    ArchiveVolumeWriter::Options o;
    o.dir = dir.path();
    o.baseName = QStringLiteral("Movie.mkv");
    o.partBytes = 2 * 1024 * 1024;
    o.mtime = 1700000000;
    QByteArray fromSink;
    std::vector<qint64> sinkPerVolume;
    const auto sink = [&](int index, const char* d, std::int64_t n) {
        if (int(sinkPerVolume.size()) <= index)
            sinkPerVolume.resize(std::size_t(index) + 1);
        sinkPerVolume[std::size_t(index)] += n;
        fromSink.append(d, n);
    };
    const auto r = ArchiveVolumeWriter::writeZip({{in, QStringLiteral("Movie.mkv")}}, o, sink, nullptr);
    QVERIFY2(r.ok(), qPrintable(r.error));
    QCOMPARE(r.volumes.size(), std::size_t(3));
    // every volume but the last one is the part size: copies from other hosters fit
    QCOMPARE(r.volumes[0].size, o.partBytes);
    QCOMPARE(r.volumes[1].size, o.partBytes);
    QVERIFY(r.volumes[2].size > 0 && r.volumes[2].size < o.partBytes);
    QVERIFY(r.volumes[0].path.endsWith(QStringLiteral("Movie.mkv.zip.001")));
    QVERIFY(r.volumes[2].path.endsWith(QStringLiteral("Movie.mkv.zip.003")));
    // the sink saw exactly the bytes written, per volume
    for (std::size_t i = 0; i < r.volumes.size(); ++i)
        QCOMPARE(std::uint64_t(sinkPerVolume[i]), r.volumes[i].size);
    QByteArray joined;
    for (const auto& v : r.volumes)
        joined += readAll(v.path);
    QCOMPARE(fromSink, joined);
    QString name;
    QCOMPARE(unzip(r.volumes, &name), data);
    QCOMPARE(name, QStringLiteral("Movie.mkv"));
}

void tst_HosterUpload::zip_singleVolumeIsPlainZip()
{
    QTemporaryDir dir;
    const QString in = dir.filePath(QStringLiteral("small.txt"));
    QFile f(in);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(pattern(1000));
    f.close();
    ArchiveVolumeWriter::Options o;
    o.dir = dir.path();
    o.baseName = QStringLiteral("small.txt");
    o.partBytes = 1024 * 1024;
    const auto r = ArchiveVolumeWriter::writeZip({{in, QStringLiteral("small.txt")}}, o, {}, nullptr);
    QVERIFY2(r.ok(), qPrintable(r.error));
    QCOMPARE(r.volumes.size(), std::size_t(1));
    QVERIFY(r.volumes[0].path.endsWith(QStringLiteral("small.txt.zip")));
    QVERIFY(!QFile::exists(dir.filePath(QStringLiteral("small.txt.zip.001"))));
    QString name;
    QCOMPARE(unzip(r.volumes, &name), pattern(1000));
}

void tst_HosterUpload::zip_isDeterministic()
{
    // a lost volume is packed again: the bytes must come out the same
    QTemporaryDir dir;
    const QString in = dir.filePath(QStringLiteral("in.bin"));
    QFile f(in);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(pattern(3 * 1024 * 1024));
    f.close();
    QByteArray first;
    for (int round = 0; round < 2; ++round) {
        const QString sub = dir.filePath(QString::number(round));
        QVERIFY(QDir().mkpath(sub));
        ArchiveVolumeWriter::Options o;
        o.dir = sub;
        o.baseName = QStringLiteral("in.bin");
        o.partBytes = 1024 * 1024;
        o.mtime = 1600000000;
        const auto r = ArchiveVolumeWriter::writeZip({{in, QStringLiteral("in.bin")}}, o, {}, nullptr);
        QVERIFY2(r.ok(), qPrintable(r.error));
        QByteArray all;
        for (const auto& v : r.volumes)
            all += readAll(v.path);
        const QByteArray digest = QCryptographicHash::hash(all, QCryptographicHash::Sha256);
        if (round == 0)
            first = digest;
        else
            QCOMPARE(digest, first);
        if (round == 0)
            QThread::msleep(1100);   // a clock in the headers would show now
    }
}

void tst_HosterUpload::zip_withPassword()
{
    if (!ArchiveVolumeWriter::supportsPassword())
        QSKIP("this libarchive writes no encrypted zip");
    QTemporaryDir dir;
    const QString in = dir.filePath(QStringLiteral("secret.bin"));
    QFile f(in);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(pattern(300000));
    f.close();
    ArchiveVolumeWriter::Options o;
    o.dir = dir.path();
    o.baseName = QStringLiteral("secret.bin");
    o.partBytes = 100000;
    o.password = QStringLiteral("pa ss");
    const auto r = ArchiveVolumeWriter::writeZip({{in, QStringLiteral("secret.bin")}}, o, {}, nullptr);
    QVERIFY2(r.ok(), qPrintable(r.error));
    QVERIFY(r.volumes.size() >= 3);
    QString name;
    QCOMPARE(unzip(r.volumes, &name, o.password), pattern(300000));
}

void tst_HosterUpload::zip_cancel()
{
    QTemporaryDir dir;
    const QString in = dir.filePath(QStringLiteral("big.bin"));
    QFile f(in);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(pattern(4 * 1024 * 1024));
    f.close();
    ArchiveVolumeWriter::Options o;
    o.dir = dir.path();
    o.baseName = QStringLiteral("big.bin");
    o.partBytes = 1024 * 1024;
    std::atomic<bool> cancel{true};
    const auto r = ArchiveVolumeWriter::writeZip({{in, QStringLiteral("big.bin")}}, o, {}, &cancel);
    QVERIFY(!r.ok());
    QCOMPARE(r.error, QStringLiteral("cancelled"));
    // nothing half-written stays
    QVERIFY(QDir(dir.path()).entryList({QStringLiteral("big.bin.zip*")}, QDir::Files).isEmpty());
}

// The archiver never outlives a stopping core; what it left does not disturb the next pack
void tst_HosterUpload::external_cancelKillsTheTool()
{
    QTemporaryDir dir;
#ifdef Q_OS_WIN
    const QString script = dir.filePath(QStringLiteral("tool.ps1"));
    {
        QFile f(script);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("param($o)\n[IO.File]::WriteAllText(\"$o.pid\", \"$PID\")\n"
                "[IO.File]::WriteAllText(\"$o.rar\", 'half')\nStart-Sleep 60\n");
    }
    const QString tool = QStringLiteral("powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"%1\"").arg(script);
#else
    const QString tool = dir.filePath(QStringLiteral("tool.sh"));
    writeScript(tool, "echo $$ > \"$1.pid\"; echo half > \"$1.rar\"; exec sleep 60\n");
#endif
    ArchiveVolumeWriter::Options o;
    o.dir = dir.filePath(QStringLiteral("out"));
    QVERIFY(QDir().mkpath(o.dir));
    o.baseName = QStringLiteral("a [1].bin");
    std::atomic<bool> cancel{false};
    ArchiveVolumeWriter::Result r;
    std::unique_ptr<QThread> t(QThread::create([&] {
        r = ArchiveVolumeWriter::runExternal(tool + QStringLiteral(" {out}"), {}, o, &cancel);
    }));
    t->start();
    const QString half = QDir(o.dir).filePath(o.baseName + QStringLiteral(".rar"));
    QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(half).size() > 0, 30000);
    const int pid = readAll(QDir(o.dir).filePath(o.baseName + QStringLiteral(".pid"))).trimmed().toInt();
    QVERIFY(pid > 0);
#ifdef Q_OS_WIN
    const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, DWORD(pid));
    QVERIFY(process);
    const auto closeProcess = qScopeGuard([process] { CloseHandle(process); });
#endif
    QElapsedTimer timer;
    timer.start();
    cancel = true;
    QVERIFY(t->wait(10000));
    QVERIFY2(timer.elapsed() < HashReads::kLeaveMs, qPrintable(QString::number(timer.elapsed())));
    QCOMPARE(r.error, QStringLiteral("cancelled"));
#ifdef Q_OS_WIN
    QCOMPARE(WaitForSingleObject(process, 0), DWORD(WAIT_OBJECT_0));
#else
    QVERIFY(QProcess::execute(QStringLiteral("/bin/kill"), {QStringLiteral("-0"), QString::number(pid)}) != 0);
#endif
    QVERIFY(QDir(o.dir).entryList(QDir::Files).isEmpty());

    // other names stay
    for (const char* n : {"a [1].bin.rar", "other.rar"}) {
        QFile f(QDir(o.dir).filePath(QString::fromLatin1(n)));
        QVERIFY(f.open(QIODevice::WriteOnly));
    }
    ArchiveVolumeWriter::removeVolumes(o);
    QCOMPARE(QDir(o.dir).entryList(QDir::Files), QStringList{QStringLiteral("other.rar")});
}

// A pack stuck in its read holds up no stop; the next start packs the whole file again
void tst_HosterUpload::shutdown_leavesAStuckPackAndPacksAgain()
{
#ifdef Q_OS_WIN
    QSKIP("needs a fifo");
#else
    QTemporaryDir tmp;
    const QString in = tmp.filePath(QStringLiteral("in.bin"));
    // a fifo without a writer: open() hangs like a dead mount
    QCOMPARE(::mkfifo(QFile::encodeName(in).constData(), 0600), 0);
    Ed3kSettings s;
    s.configDir = tmp.path();
    s.bindAddress = QHostAddress::LocalHost;
    s.network = QStringLiteral("ed3k test");
    s.forceOpen = true;
    Ed3kSession session;
    QVERIFY(session.start(s));
    NoFiles source;
    Ed3kShared shared(session, source, tmp.path());
    const QString id = QStringLiteral("00000000000000aa");
    UploadJob j = jobWith({QStringLiteral("gofile.io")}, 1);
    j.id = id;
    j.md4 = QByteArray(16, 'a');
    j.path = in;
    j.name = QStringLiteral("in.bin");
    j.size = 300000;
    j.mtime = 1'700'000'000;
    const QString file = tmp.filePath(QStringLiteral("ed3k/hoster/upload/jobs.json"));
    QVERIFY(QDir().mkpath(QFileInfo(file).absolutePath()));
    {
        QFile f(file);
        const QJsonObject jobs{{QStringLiteral("jobs"), QJsonArray{jobToJson(j, true)}}};
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write(QJsonDocument(jobs).toJson()) > 0);
    }
    Ed3kHosterUploadPrefs prefs;
    prefs.enabled = true;
    const auto make = [&] {
        auto up = std::make_unique<Ed3kHosterUpload>(session, shared, tmp.path());
        up->setWorkerBinary(tmp.filePath(QStringLiteral("none")));
        up->setConfig(prefs, {}, {tmp.path()}, 72);
        up->start();
        return up;
    };
    auto up = make();
    QTRY_VERIFY_WITH_TIMEOUT((up->tickForTests(), up->job(id)->state == UploadState::Packing), 20000);
    QTest::qWait(200);   // in open()
    {
        setShuttingDown(true);
        const auto unflag = qScopeGuard([] { setShuttingDown(false); });
        QElapsedTimer timer;
        timer.start();
        up->stop();
        up.reset();
        QVERIFY(QThreadPool::globalInstance()->waitForDone(0));   // the exit waits for that one
        QVERIFY(!HashReads::leavePools());
        QVERIFY(timer.elapsed() < 3000);
    }
    // free the thread left behind (a real core is gone here): it sees the cancel
    const int fd = ::open(QFile::encodeName(in).constData(), O_WRONLY | O_NONBLOCK);
    QVERIFY(fd >= 0);
    ::close(fd);
    QVERIFY(HashReads::leavePools());

    QVERIFY(QFile::remove(in));
    {
        QFile f(in);
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write(pattern(300000)) == 300000);
    }
    // kept as "packing": queued again
    QVERIFY(BackgroundFileWriter::instance().flushFor(std::chrono::seconds(5)));
    QVERIFY(readAll(file).contains("\"packing\""));
    up = make();
    // no hoster here: packed is enough
    QTRY_VERIFY_WITH_TIMEOUT((up->tickForTests(), !up->job(id)->volumes.empty()), 20000);
    const auto& volumes = up->job(id)->volumes;
    QCOMPARE(volumes.size(), std::size_t(1));
    QString name;
    QCOMPARE(unzip({{volumes[0].path, volumes[0].size}}, &name), pattern(300000));
    up->stop();
#endif
}

void tst_HosterUpload::expandCommand_dropsPasswordToken()
{
    ArchiveVolumeWriter::Options o;
    o.dir = QStringLiteral("/tmp/x");
    o.baseName = QStringLiteral("My File.mkv");
    o.partBytes = 200ULL << 20;
    const QString tpl = QString::fromLatin1(Ed3kHosterUploadPrefs::kDefaultArchiverCommand);
    const QStringList noPw = ArchiveVolumeWriter::expandCommand(tpl, QStringLiteral("/in/My File.mkv"), o);
    QCOMPARE(noPw, (QStringList{QStringLiteral("rar"), QStringLiteral("a"), QStringLiteral("-m0"), QStringLiteral("-ep1"),
                                QStringLiteral("-idq"), QStringLiteral("-v209715200b"), QStringLiteral("/tmp/x/My File.mkv.rar"),
                                QStringLiteral("/in/My File.mkv")}));
    o.password = QStringLiteral("abc");
    const QStringList pw = ArchiveVolumeWriter::expandCommand(tpl, QStringLiteral("/in/My File.mkv"), o);
    QVERIFY(pw.contains(QStringLiteral("-habc")) || pw.contains(QStringLiteral("-hpabc")));
    QCOMPARE(ArchiveVolumeWriter::expandCommand(QStringLiteral("7z a -v{partMB}m {out}.7z {in}"), QStringLiteral("i"), o).at(2),
             QStringLiteral("-v200m"));
}

void tst_HosterUpload::volumeName_numbers()
{
    QCOMPARE(ArchiveVolumeWriter::volumeName(QStringLiteral("a"), 0, 1), QStringLiteral("a.zip"));
    QCOMPARE(ArchiveVolumeWriter::volumeName(QStringLiteral("a"), 0, 2), QStringLiteral("a.zip.001"));
    QCOMPARE(ArchiveVolumeWriter::volumeName(QStringLiteral("a"), 11, 12), QStringLiteral("a.zip.012"));
}

void tst_HosterUpload::nextHostFor_copiesAndRefusals()
{
    const std::vector<UploadHostInfo> hosts{{QStringLiteral("rapidgator.net"), {QStringLiteral("rg.to")}, QStringLiteral("api"), 0},
                                            {QStringLiteral("gofile.io"), {}, QStringLiteral("none"), 0},
                                            {QStringLiteral("pixeldrain.com"), {}, QStringLiteral("api"), 0}};
    // account under another domain of the host
    UploadJob j = jobWith({QStringLiteral("rg.to"), QStringLiteral("gofile.io"), QStringLiteral("nothere.com"),
                           QStringLiteral("pixeldrain.com")},
                          2);
    UploadVolume v;
    v.size = 1000;
    QCOMPARE(nextHostFor(j, v, hosts, {}), QStringLiteral("rg.to"));
    QCOMPARE(nextHostFor(j, v, hosts, {QStringLiteral("rg.to")}), QStringLiteral("gofile.io"));
    v.links.push_back({QStringLiteral("rg.to"), QStringLiteral("https://rg.to/file/1")});
    QCOMPARE(nextHostFor(j, v, hosts, {}), QStringLiteral("gofile.io"));
    v.refused[QStringLiteral("gofile.io")] = QStringLiteral("quota");
    // a domain lockerup cannot drive is skipped
    QCOMPARE(nextHostFor(j, v, hosts, {}), QStringLiteral("pixeldrain.com"));
    v.links.push_back({QStringLiteral("pixeldrain.com"), QStringLiteral("https://pixeldrain.com/u/x")});
    QVERIFY(nextHostFor(j, v, hosts, {}).isEmpty());   // two copies
    // a dead link does not count
    v.links.back().offline = true;
    QCOMPARE(v.liveLinks(), 1);
    // the own dead link goes up again, to the same host
    QCOMPARE(nextHostFor(j, v, hosts, {}), QStringLiteral("pixeldrain.com"));
}

void tst_HosterUpload::nextHostFor_sizeLimit()
{
    const std::vector<UploadHostInfo> hosts{{QStringLiteral("small.host"), {}, QStringLiteral("api"), 1000},
                                            {QStringLiteral("big.host"), {}, QStringLiteral("api"), 0}};
    UploadJob j = jobWith({QStringLiteral("small.host"), QStringLiteral("big.host")}, 1);
    UploadVolume v;
    v.size = 1000;
    QCOMPARE(nextHostFor(j, v, hosts, {}), QStringLiteral("small.host"));
    // sealed: the ciphertext is longer than the host takes
    j.mode = 1;
    QCOMPARE(nextHostFor(j, v, hosts, {}), QStringLiteral("big.host"));
}

void tst_HosterUpload::nextHostFor_videoOnly()
{
    UploadHostInfo video{QStringLiteral("voe.sx"), {}, QStringLiteral("api")};
    video.videoOnly = true;
    const std::vector<UploadHostInfo> hosts{video, {QStringLiteral("gofile.io"), {}, QStringLiteral("none")}};
    UploadVolume v;
    v.size = 1000;
    // packed volumes never go there
    QCOMPARE(nextHostFor(jobWith({QStringLiteral("voe.sx"), QStringLiteral("gofile.io")}, 1), v, hosts, {}), QStringLiteral("gofile.io"));
    QVERIFY(nextHostFor(jobWith({QStringLiteral("voe.sx")}, 1), v, hosts, {}).isEmpty());
    // the file itself goes there and nowhere else
    UploadJob original = jobWith({QStringLiteral("gofile.io"), QStringLiteral("voe.sx")}, 1);
    original.mode = kModeOriginal;
    QCOMPARE(nextHostFor(original, v, hosts, {}), QStringLiteral("voe.sx"));
    // never by itself
    original.autoJob = true;
    QVERIFY(nextHostFor(original, v, hosts, {}).isEmpty());
    original.id = QStringLiteral("0123456789abcdef");
    original.md4 = QByteArray(16, 'm');
    QCOMPARE(jobFromJson(jobToJson(original, true))->mode, kModeOriginal);
}

// The flag apart from videoOnly: packed volumes go there, but only when the user started the job
void tst_HosterUpload::nextHostFor_manualOnly()
{
    UploadHostInfo manual{QStringLiteral("rootz.so"), {}, QStringLiteral("api")};
    manual.manualOnly = true;
    const std::vector<UploadHostInfo> hosts{manual, {QStringLiteral("gofile.io"), {}, QStringLiteral("none")}};
    QVERIFY(!manual.takesAuto() && hosts.back().takesAuto());
    UploadVolume v;
    v.size = 1000;
    UploadJob j = jobWith({QStringLiteral("rootz.so"), QStringLiteral("gofile.io")}, 1);
    QCOMPARE(nextHostFor(j, v, hosts, {}), QStringLiteral("rootz.so"));
    // its dead link goes up again as anywhere else, while the pref is on
    QVERIFY(deadLinkGoesUpAgain(j, true) && !deadLinkGoesUpAgain(j, false));
    UploadJob x = j;
    x.withdrawn = true;
    QVERIFY(!deadLinkGoesUpAgain(x, true));
    x = j;
    x.mode = kModeOriginal;
    QVERIFY(!deadLinkGoesUpAgain(x, true));
    j.autoJob = true;
    QCOMPARE(nextHostFor(j, v, hosts, {}), QStringLiteral("gofile.io"));
}

void tst_HosterUpload::autoReason_rules()
{
    Ed3kHosterUploadPrefs p;
    p.autoMinSizeMB = 50;
    p.autoMaxSizeGB = 20;
    p.autoMinAgeHours = 24;
    p.autoMinRequests = 20;
    p.autoDays = 7;
    p.autoMaxSources = 5;
    p.autoCategories = {QStringLiteral("Movies")};
    p.autoExclude = QStringLiteral("*sample*");
    UploadCandidate c;
    c.md4 = QByteArray(16, 'a');
    c.name = QStringLiteral("Film.mkv");
    c.size = 700ULL << 20;
    c.sharedSecs = 48 * 3600;
    c.requests = 130;
    c.completeSources = 2;
    const qint64 today = 1000;
    RequestSamples s{{today - 10, 90}, {today - 7, 100}, {today - 3, 120}};
    QCOMPARE(autoReason(c, p, s, today), QStringLiteral("popular"));   // 30 requests in 7 days
    c.requests = 115;
    QVERIFY(autoReason(c, p, s, today).isEmpty());
    c.keep = true;
    QCOMPARE(autoReason(c, p, s, today), QStringLiteral("chosen"));
    c.keep = false;
    c.category = QStringLiteral("movies");
    QCOMPARE(autoReason(c, p, s, today), QStringLiteral("category"));
    // hard limits beat every reason
    c.keep = true;
    for (const auto& change : std::initializer_list<std::function<void(UploadCandidate&)>>{
             [](UploadCandidate& x) { x.anon = true; }, [](UploadCandidate& x) { x.partFile = true; },
             [](UploadCandidate& x) { x.size = 10ULL << 20; }, [](UploadCandidate& x) { x.size = 30ULL << 30; },
             [](UploadCandidate& x) { x.sharedSecs = 3600; }, [](UploadCandidate& x) { x.name = QStringLiteral("a-SAMPLE.mkv"); }}) {
        UploadCandidate x = c;
        change(x);
        QVERIFY(autoReason(x, p, s, today).isEmpty());
    }
    // popular: too many complete sources
    c.keep = false;
    c.category.clear();
    c.requests = 200;
    c.completeSources = 9;
    QVERIFY(autoReason(c, p, s, today).isEmpty());
    // no samples yet: nothing to compare with
    c.completeSources = 0;
    QVERIFY(autoReason(c, p, {}, today).isEmpty());
}

void tst_HosterUpload::excludedName_wildcards()
{
    QVERIFY(excludedName(QStringLiteral("x.ISO"), QStringLiteral("*.iso; *sample*")));
    QVERIFY(excludedName(QStringLiteral("my sample.avi"), QStringLiteral("*.iso;*sample*")));
    QVERIFY(excludedName(QStringLiteral("ab"), QStringLiteral("a?")));
    QVERIFY(!excludedName(QStringLiteral("abc"), QStringLiteral("a?")));
    QVERIFY(!excludedName(QStringLiteral("film.mkv"), QString()));
}

void tst_HosterUpload::job_jsonRoundTrip()
{
    UploadJob j;
    j.id = QStringLiteral("0123456789abcdef");
    j.md4 = QByteArray(16, '\x11');
    j.fileRoot = QByteArray(32, '\x22');
    j.path = QStringLiteral("/share/f.mkv");
    j.name = QStringLiteral("f.mkv");
    j.size = 5ULL << 30;
    j.mode = 1;
    j.hosts = {QStringLiteral("rapidgator.net"), QStringLiteral("gofile.io")};
    j.copies = 2;
    j.state = UploadState::Packing;
    j.seed = QByteArray(32, '\x33');
    UploadVolume v;
    v.name = QStringLiteral("f.mkv.zip.001");
    v.size = 200ULL << 20;
    v.root = QByteArray(32, '\x44');
    v.key = QByteArray(32, '\x55');
    v.iv = QByteArray(16, '\x66');
    v.digest = QByteArray(32, '\x77');
    v.links.push_back({QStringLiteral("rapidgator.net"), QStringLiteral("https://rapidgator.net/file/abc"),
                       QStringLiteral("del"), QStringLiteral("abc"), 5, 6, false});
    v.refused[QStringLiteral("gofile.io")] = QStringLiteral("tooLarge");
    j.volumes.push_back(v);

    // without secrets: no key, seed, delete URL
    const QJsonObject pub = jobToJson(j, false);
    const QByteArray pubText = QJsonDocument(pub).toJson();
    QVERIFY(!pubText.contains(QByteArray(32, '\x55').toHex()));
    QVERIFY(!pubText.contains(QByteArray(32, '\x33').toHex()));
    QVERIFY(!pubText.contains("\"del\""));

    const auto back = jobFromJson(jobToJson(j, true));
    QVERIFY(back.has_value());
    QCOMPARE(back->id, j.id);
    QCOMPARE(back->md4, j.md4);
    QCOMPARE(back->size, j.size);
    QCOMPARE(back->mode, 1);
    QCOMPARE(back->hosts, j.hosts);
    QCOMPARE(back->seed, j.seed);
    // a packing interrupted by a restart starts over
    QCOMPARE(back->state, UploadState::Queued);
    QCOMPARE(back->volumes.size(), std::size_t(1));
    const UploadVolume& bv = back->volumes.front();
    QCOMPARE(bv.key, v.key);
    QCOMPARE(bv.iv, v.iv);
    QCOMPARE(bv.digest, v.digest);
    QCOMPARE(bv.links.size(), std::size_t(1));
    QCOMPARE(bv.links.front().deleteUrl, QStringLiteral("del"));
    QCOMPARE(bv.refused.at(QStringLiteral("gofile.io")), QStringLiteral("tooLarge"));
}

void tst_HosterUpload::prefs_partBytesClamped()
{
    Ed3kHosterUploadPrefs p;
    QCOMPARE(p.partBytes(), 200ULL << 20);   // the default: 200 MB
    p.partSize = 1;
    QCOMPARE(p.partBytes(), quint64(Ed3kHosterUploadPrefs::kPartSizeMin) << 20);
    p.partSize = 100000;
    QCOMPARE(p.partBytes(), quint64(Ed3kHosterUploadPrefs::kPartSizeMax) << 20);
    QVERIFY(!p.enabled);
    QVERIFY(!p.autoUpload);
    QCOMPARE(p.mode, 0);
}

// Without lockerup the options page is told so; saving the options looks for it again at once.
void tst_HosterUpload::worker_missingIsToldAndFoundLater()
{
    const QString real = lockerup::Worker::defaultBinary();
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    NoFiles source;
    Ed3kSession session;
    Ed3kShared shared(session, source, tmp.path());
    Ed3kHosterUpload up(session, shared, tmp.path());
    const auto is = [&up](const char* key) { return up.hostsJson().value(QLatin1StringView(key)).toBool(); };

    up.setWorkerBinary(tmp.filePath(QStringLiteral("lockerup.exe")));
    QVERIFY(is("missing"));   // also while uploads are off
    Ed3kHosterUploadPrefs prefs;
    prefs.enabled = true;
    up.setConfig(prefs, {}, {tmp.path()}, 72);
    QVERIFY(is("missing"));
    QVERIFY(!is("ready"));

    if (!QFileInfo(real).isExecutable())
        QSKIP("lockerup is not built");
    up.setWorkerBinary(real);
    QVERIFY(!is("missing"));
    up.setConfig(prefs, {}, {tmp.path()}, 72);
    QTRY_VERIFY_WITH_TIMEOUT(is("ready"), 20000);
    QVERIFY(!is("missing"));
}

// "Withdraw links of files no longer shared": not for a file whose disk is unplugged
void tst_HosterUpload::links_stayWhileTheDiskIsUnplugged()
{
#ifdef Q_OS_WIN
    QSKIP("needs a mount folder");
#endif
#ifdef Q_OS_MACOS
    const QString gone = QStringLiteral("/Volumes/emuleqt-test-not-there/share");
#else
    const QString gone = QStringLiteral("/mnt/emuleqt-test-not-there/share");
#endif
    QTemporaryDir tmp;
    Ed3kSettings s;
    s.configDir = tmp.path();
    s.bindAddress = QHostAddress::LocalHost;
    s.network = QStringLiteral("ed3k test");
    s.forceOpen = true;
    Ed3kSession session;
    QVERIFY(session.start(s));
    const auto job = [](const QString& id, const QString& path, UploadState state) {
        UploadJob j = jobWith({QStringLiteral("gofile.io")}, 1);
        j.id = id;
        j.md4 = QByteArray(16, id.back().toLatin1());
        j.path = path;
        j.name = QFileInfo(path).fileName();
        j.size = 10;
        j.state = state;
        return jobToJson(j, true);
    };
    const QJsonObject jobs{{QStringLiteral("jobs"), QJsonArray{
        job(QStringLiteral("000000000000000a"), gone + QStringLiteral("/a.bin"), UploadState::Done),
        job(QStringLiteral("000000000000000b"), tmp.filePath(QStringLiteral("b.bin")), UploadState::Done),
        job(QStringLiteral("000000000000000c"), gone + QStringLiteral("/c.bin"), UploadState::Queued)}}};
    NoFiles source;
    Ed3kShared shared(session, source, tmp.path());
    const QString file = tmp.filePath(QStringLiteral("ed3k/hoster/upload/jobs.json"));
    QVERIFY(QDir().mkpath(QFileInfo(file).absolutePath()));
    {
        QFile f(file);
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write(QJsonDocument(jobs).toJson()) > 0);
    }
    Ed3kHosterUpload up(session, shared, tmp.path());
    up.setWorkerBinary(tmp.filePath(QStringLiteral("none")));
    up.setStorageCheckMsForTests(0);
    up.setFileLookup([](const QByteArray&) { return std::optional<Ed3kHosterUpload::SourceFile>{}; });   // none shared
    Ed3kHosterUploadPrefs prefs;
    prefs.enabled = true;
    prefs.withdraw = true;
    up.setConfig(prefs, {}, {tmp.path()}, 72);
    up.start();
    QCOMPARE(up.jobs().size(), std::size_t(3));
    const auto withdrawn = [&](const char* id) { return up.job(QString::fromLatin1(id))->withdrawn; };
    QTRY_VERIFY_WITH_TIMEOUT((up.tickForTests(), withdrawn("000000000000000b")), 20000);
    QVERIFY(!withdrawn("000000000000000a"));
    QCOMPARE(up.job(QStringLiteral("000000000000000a"))->missing, gone);
    // not packed, not failed: it waits
    const UploadJob* waiting = up.job(QStringLiteral("000000000000000c"));
    QCOMPARE(waiting->state, UploadState::Queued);
    QCOMPARE(waiting->missing, gone);
    up.stop();
}

// A video host gets the shared file itself: no volumes, nothing published, the user's file stays
void tst_HosterUpload::original_sendsTheFileAndKeepsIt()
{
#ifdef Q_OS_WIN
    QSKIP("needs a shell script as the worker");
#endif
    QTemporaryDir tmp;
    Ed3kSettings s;
    s.configDir = tmp.path();
    s.bindAddress = QHostAddress::LocalHost;
    s.network = QStringLiteral("ed3k test");
    s.forceOpen = true;
    Ed3kSession session;
    QVERIFY(session.start(s));
    const QString film = tmp.filePath(QStringLiteral("film.mkv"));
    {
        QFile f(film);
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write(QByteArray(1000, 'v')) == 1000);
    }
    // a worker with one video host; it notes what it is asked to upload
    const QString worker = tmp.filePath(QStringLiteral("lockerup.sh"));
    const QString asked = tmp.filePath(QStringLiteral("asked"));
    writeScript(worker, R"(while read -r l; do
id=$(printf '%s' "$l" | sed -n 's/.*"id":\([0-9]*\).*/\1/p')
case "$l" in
*'"op":"hello"'*) echo '{"id":'$id',"ev":"hello","protocol":1,"version":"t"}' ;;
*'"op":"hosts"'*) echo '{"id":'$id',"ev":"hosts","hosts":[{"host":"video.test","domains":[],"login":"none","videoOnly":true}]}' ;;
*'"op":"upload"'*) printf '%s\n' "$l" >> "$(dirname "$0")/asked"
echo '{"id":'$id',"ev":"done","url":"https://video.test/v/1"}' ;;
esac
done
)");
    UploadJob j = jobWith({QStringLiteral("video.test")}, 1);
    j.id = QStringLiteral("000000000000000a");
    j.md4 = QByteArray(16, 'a');
    j.fileRoot = QByteArray(32, 'r');
    j.path = film;
    j.name = QStringLiteral("film.mkv");
    j.size = 1000;
    j.mode = kModeOriginal;
    const QString file = tmp.filePath(QStringLiteral("ed3k/hoster/upload/jobs.json"));
    QVERIFY(QDir().mkpath(QFileInfo(file).absolutePath()));
    {
        QFile f(file);
        QVERIFY(f.open(QIODevice::WriteOnly)
                && f.write(QJsonDocument(QJsonObject{{QStringLiteral("jobs"), QJsonArray{jobToJson(j, true)}}}).toJson()) > 0);
    }
    NoFiles source;
    Ed3kShared shared(session, source, tmp.path());
    Ed3kHosterUpload up(session, shared, tmp.path());
    up.setWorkerBinary(worker);
    up.setStorageCheckMsForTests(0);
    up.setFileLookup([&film](const QByteArray&) {
        return std::optional(Ed3kHosterUpload::SourceFile{film, QStringLiteral("film.mkv"), 1000, 0});
    });
    Ed3kHosterUploadPrefs prefs;
    prefs.enabled = true;
    prefs.keepVolumes = false;   // removes volumes, not the user's file
    up.setConfig(prefs, {}, {tmp.path()}, 72);
    up.start();
    QTRY_VERIFY_WITH_TIMEOUT((up.tickForTests(), up.job(j.id)->state == UploadState::Done), 20000);
    const UploadJob* done = up.job(j.id);
    QCOMPARE(done->volumes.size(), std::size_t(1));
    QCOMPARE(done->volumes.front().links.size(), std::size_t(1));
    up.tickForTests();
    QVERIFY(!up.job(j.id)->published);
    QFile f(asked);
    QVERIFY(f.open(QIODevice::ReadOnly));
    const QJsonObject req = QJsonDocument::fromJson(f.readLine()).object();
    QCOMPARE(req.value(QStringLiteral("path")).toString(), film);
    QCOMPARE(req.value(QStringLiteral("name")).toString(), QStringLiteral("film.mkv"));
    QVERIFY(up.action(j.id, QStringLiteral("deleteRemote")));
    QCOMPARE(QFileInfo(film).size(), 1000);
    up.stop();
}

QTEST_GUILESS_MAIN(tst_HosterUpload)
#include "tst_HosterUpload.moc"
