/// @file tst_Ed3kHoster.cpp
/// @brief Hoster links (hoster.md) through the hoster join (src/ed3k/Ed3kHosterJoin) on a real
/// ed3k engine, with a fake resolver that writes its part file the way the JDownloader
/// sidecar does: a link without a root downloaded whole (§4.1) and moved to incoming, the
/// user's switch (§3), no plugin, a removed file. And the pure parts of the JD resolver and
/// the Java runtime lookup.

#include "utils/BackgroundFileWriter.h"
#include "utils/FolderMounts.h"
#include "utils/ShutdownFlag.h"
#include "TestHelpers.h"

#include "Ed3kDownloads.h"
#include "Ed3kHosterJoin.h"
#include "Ed3kLocalSharer.h"
#include "Ed3kResolver.h"
#include "Ed3kSession.h"
#ifdef EMULE_HAVE_HOSTER_JD
#include "Ed3kFfmpegTool.h"
#include "Ed3kJavaRuntime.h"
#include "Ed3kJdResolver.h"
#include "Ed3kResolverUpdater.h"
#include "FakeHttpServer.h"
#include "archive/ArchiveReader.h"
#endif

#include <QCryptographicHash>
#include <QDir>
#include <QDateTime>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QFileInfo>
#include <QHash>
#include <QLockFile>
#include <QLoggingCategory>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSet>
#include <QSettings>
#include <QSignalSpy>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QThreadPool>
#include <QStandardPaths>
#include <QProcess>

#include <atomic>
#include <array>
#include <QTimer>
#include <QUrl>

#include <functional>

#ifdef EMULE_HAVE_HOSTER_JD
#include <archive.h>
#ifndef Q_OS_WIN
#include <csignal>
#include <sys/types.h>
#endif
#include <archive_entry.h>
#endif

using namespace eMule;
using namespace eMule::ed3k;

namespace {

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

QByteArray content(int size)
{
    QByteArray b(size, Qt::Uninitialized);
    for (int i = 0; i < size; ++i)
        b[i] = char((i * 31 + i / 7) & 0xff);
    return b;
}

/// One Ed3kHosterJoin::containerOpened().
struct Opened {
    quint64 token = 0;
    QString fileName;
    QList<ResolverLink> links;
    QString code;
    QString text;
};

/// A slot that keeps the first containerOpened() in @p out.
auto opened(std::optional<Opened>& out)
{
    return [&out](quint64 token, const QString& fileName, const QList<ResolverLink>& links, const QString& code,
                  const QString& text) {
        if (!out)
            out = Opened{token, fileName, links, code, text};
    };
}

/// Takes links of fake.example; writes <dir>/data.part in steps, then renames it to data.
class FakeResolver : public Ed3kResolver {
public:
    QByteArray data = content(700 * 1024 + 123);
    QString fileName = QStringLiteral("movie.bin");   ///< the name check() and the done file give
    bool gone = false;
    QSet<QString> goneUrls;      ///< check() says Gone for these
    bool openGone = false;       ///< open() says Gone
    QSet<QString> quotaUrls;     ///< open() says a quota wait of an hour for these
    QHash<QString, std::pair<QString, QString>> hashes;   ///< check() tells this checksum (type, hex)
    QSet<QString> hashFailUrls;  ///< open() fails like JD's own checksum check (code "hash")
    QStringList opened;          ///< urls open() was asked for
    int opens = 0;
    int checks = 0;
    int accountChecks = 0;
    QList<ResolverAccount> checkedAccounts;   ///< what accountCheck() got
    int checkDelayMs = 0;        ///< check() answers this much later
    QSet<QString> hosts{QStringLiteral("fake.example")};   ///< hosters match() takes
    QSet<QString> genericHosts;  ///< sites only the generic http plugin takes (match(): DirectHTTP, "file")
    QSet<QString> privateUrls;   ///< open() fails like the address guard (code "private")
    QSet<QString> premiumHosts;  ///< accountCheck() says premium for these
    QSet<QString> freeHosts;     ///< accountCheck(): logged in, free account (JD: not valid), session
    QSet<QString> browserHosts;  ///< accountCheck(): a browser login nobody asked for (unusable "login")
    QHash<QString, int> maxDownloads;   ///< accountCheck() tells JD's downloads at once
    QHash<QString, std::pair<qint64, qint64>> traffic;   ///< accountCheck() tells left, max
    QSet<QString> codeHosts;     ///< accountCheck() asks for a confirmation code
    std::map<TaskId, QString> codeWaits;   ///< check task → host, until answerCode()
    QStringList codesGot;
    QList<TaskId> codeAnswered;  ///< every answerCode() task
    QHash<QString, QList<DebridHost>> debridHosts;   ///< accountCheck(): these are multi-hosters for these hosts
    QSet<QString> debridFails;   ///< open() through one of these multi-hosters fails
    bool debrid = true;          ///< canDebrid()
    QList<std::optional<ResolverAccount>> openAccounts;   ///< the login of each open(), in order
    QList<QStringList> siteGroups;   ///< one hoster's domains, main first (match() and sites())
    QHash<QString, int> runningChecks;   ///< check() by url host, until it answers
    QHash<QString, int> maxRunningChecks;
    int maxRunningAll = 0;
    /// resume: the first open stops (a hoster busy wait) once this many bytes are written
    qsizetype breakAt = 0;
    /// resume: the hoster cannot resume, JD starts over from 0
    bool refuseResume = false;
    bool muxed = false;          ///< open()'s progress says muxed (HLS/DASH via ffmpeg)
    qsizetype stallAt = 0;       ///< the first open stops writing there (a slow hoster)
    std::uint64_t lastHave = 0;
    QByteArray lastPrefill;   ///< the front of the part file a resumed open found

    bool ready = true;           ///< false: like JD before the Java probe ends
    QStringList openSteps;       ///< open() sends these status events first
    int timerS = 0;              ///< open() waits out a hoster's countdown first
    bool holdAfterSteps = false; ///< open() stops after its steps (a plugin stuck on a captcha)
    QSet<QString> puzzleUrls;    ///< open() asks an image puzzle; no answer ends needsUser{skipped}
    QSet<QString> downHosts;     ///< accountCheck(): no answer
    QSet<QString> captchaHosts;  ///< accountCheck(): a login captcha, then a puzzle to solve in the browser
    QList<TaskId> cancelled;
    std::map<std::uint64_t, TaskId> puzzles;   ///< asked, not answered yet
    std::uint64_t nextPuzzle = 100;
    int puzzlesAsked = 0;

    bool available() const override { return ready; }
    QString unavailableReason() const override { return ready ? QString() : QStringLiteral("No Java runtime"); }
    QString description() const override { return QStringLiteral("fake"); }
    void setReady(bool r)
    {
        ready = r;
        emit stateChanged();
    }

    TaskId match(const QString& url) override
    {
        const TaskId t = next++;
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Matched;
        const QString h = QUrl(url).host();
        if (hosts.contains(h)) {
            e.sites = group(h);
            e.host = e.sites.isEmpty() ? h : e.sites.first();
        } else if (genericHosts.contains(h)) {
            e.host = QStringLiteral("DirectHTTP");
            e.generic = QStringLiteral("file");
        }
        later(t, e);
        return t;
    }
    TaskId sites(const QString& host) override
    {
        const TaskId t = next++;
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Sites;
        e.sites = group(host);
        if (!e.sites.isEmpty())
            e.host = e.sites.first();
        later(t, e);
        return t;
    }
    TaskId check(const QString& url, const std::optional<ResolverAccount>&) override
    {
        ++checks;
        const TaskId t = next++;
        ResolverEvent e;
        e.kind = gone || goneUrls.contains(url) ? ResolverEvent::Kind::Gone : ResolverEvent::Kind::Found;
        e.name = fileName;
        e.size = std::uint64_t(data.size());
        if (const auto hs = hashes.find(url); hs != hashes.end())
            std::tie(e.hashType, e.hash) = *hs;
        if (folders.contains(url)) {
            e = {};
            e.kind = ResolverEvent::Kind::Folder;
        }
        const QString h = QUrl(url).host();
        maxRunningChecks[h] = std::max(maxRunningChecks.value(h), ++runningChecks[h]);
        int all = 0;
        for (int n : std::as_const(runningChecks))
            all += n;
        maxRunningAll = std::max(maxRunningAll, all);
        QTimer::singleShot(checkDelayMs, this, [this, t, e, h] {
            --runningChecks[h];
            emit taskEvent(t, e);
        });
        return t;
    }
    QStringList firsts;   ///< checkFirst() urls, in order
    TaskId checkFirst(const QString& url, const std::optional<ResolverAccount>& account) override
    {
        firsts << url;
        return check(url, account);
    }
    QHash<QString, QList<ResolverLink>> folders;   ///< check(): folders; expand() gives these, none: gone
    QStringList expanded;   ///< expand() urls, in order
    TaskId expand(const QString& url) override
    {
        const TaskId t = next++;
        expanded << url;
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Links;
        if (const auto f = folders.constFind(url); f != folders.cend()) {
            e.links = *f;
            if (f->isEmpty())
                e.kind = ResolverEvent::Kind::Gone;
            later(t, e);
            return t;
        }
        // a DummyCNL link with "bad" in it: nothing decrypts, as with a wrong key
        if (!url.contains(QStringLiteral("dummycnl")) || !QString::fromLatin1(QByteArray::fromHex(url.section(u'#', 1).toLatin1())).contains(QStringLiteral("bad")))
            e.links = {{QStringLiteral("https://fake.example/f/a"), QStringLiteral("a"), QStringLiteral("fake.example"), 1}};
        later(t, e);
        return t;
    }
    QByteArray containerBytes;   ///< what the last openContainer() file held
    QString containerPath;
    /// openContainer(): "limit" in the file fails like the DLC service; else two packages
    TaskId openContainer(const QString& path) override
    {
        const TaskId t = next++;
        containerPath = path;
        QFile f(path);
        containerBytes = f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        ResolverEvent e;
        if (containerBytes == "limit") {
            e.kind = ResolverEvent::Kind::Failed;
            e.code = QStringLiteral("limit");
            e.text = QStringLiteral("Server claims: DLC Limit reached.");
        } else {
            e.kind = ResolverEvent::Kind::Links;
            ResolverLink a{QStringLiteral("https://fake.example/c/1"), QStringLiteral("one.rar"), {}, 0};
            a.package = QStringLiteral("Pkg A");
            a.passwords = {QStringLiteral("pw1"), QStringLiteral("pw2")};
            ResolverLink b{QStringLiteral("https://fake.example/c/2"), {}, {}, 0};
            b.package = QStringLiteral("Pkg B");
            e.links = {a, b};
        }
        later(t, e);
        return t;
    }
    bool canDebrid() const override { return debrid; }
    TaskId open(const QString& url, const std::optional<ResolverAccount>& account, const QString& dir, std::uint64_t have) override
    {
        ++opens;
        opened << url;
        openAccounts << account;
        const TaskId t = next++;
        if (account && debridFails.contains(account->via)) {
            ResolverEvent f;
            f.kind = ResolverEvent::Kind::Failed;
            f.code = QStringLiteral("failed");
            f.text = QStringLiteral("multi-hoster refused");
            later(t, f);
            return t;
        }
        if (openGone) {
            ResolverEvent g;
            g.kind = ResolverEvent::Kind::Gone;
            later(t, g);
            return t;
        }
        if (puzzleUrls.contains(url)) {
            ++puzzlesAsked;
            ResolverEvent pz;
            pz.kind = ResolverEvent::Kind::Puzzle;
            pz.puzzle = nextPuzzle++;
            pz.host = QUrl(url).host();
            pz.image = QByteArray("img");
            pz.timeoutS = 300;
            puzzles[pz.puzzle] = t;
            later(t, pz);
            return t;
        }
        if (privateUrls.contains(url)) {
            ResolverEvent f;
            f.kind = ResolverEvent::Kind::Failed;
            f.code = QStringLiteral("private");
            f.text = QStringLiteral("intranet.example");
            later(t, f);
            return t;
        }
        if (hashFailUrls.contains(url)) {
            ResolverEvent f;
            f.kind = ResolverEvent::Kind::Failed;
            f.code = QStringLiteral("hash");
            f.text = QStringLiteral("md5");
            later(t, f);
            return t;
        }
        if (quotaUrls.contains(url)) {
            ResolverEvent w;
            w.kind = ResolverEvent::Kind::Wait;
            w.text = QStringLiteral("quota");
            w.seconds = 3600;
            later(t, w);
            return t;
        }
        if (timerS > 0) {
            ResolverEvent w;
            w.kind = ResolverEvent::Kind::Wait;
            w.text = QStringLiteral("timer");
            w.seconds = std::uint64_t(timerS);
            later(t, w);
        }
        for (const QString& step : std::as_const(openSteps)) {
            ResolverEvent st;
            st.kind = ResolverEvent::Kind::Status;
            st.text = step;
            later(t, st);
        }
        if (holdAfterSteps)
            return t;
        const QString part = QDir(dir).filePath(QStringLiteral("data.part"));
        lastHave = have;
        lastPrefill.clear();
        if (have > 0) {
            QFile f(part);
            if (f.open(QIODevice::ReadOnly))
                lastPrefill = f.readAll();
        } else {
            QFile::remove(part);
        }
        const qsizetype from = have > 0 && !refuseResume ? qsizetype(have) : 0;
        writeStep(t, part, from, have > 0 ? std::optional<std::uint64_t>(std::uint64_t(from)) : std::nullopt,
                  opens == 1 ? stallAt : 0);
        return t;
    }
    TaskId accountCheck(const QString& host, const ResolverAccount& account) override
    {
        ++accountChecks;
        checkedAccounts.append(account);
        const TaskId t = next++;
        if (codeHosts.contains(host)) {
            ResolverEvent c;
            c.kind = ResolverEvent::Kind::Code;
            c.text = QStringLiteral("We noticed a new sign on your account.");
            c.timeoutS = 600;
            codeWaits[t] = host;
            later(t, c);
            return t;
        }
        if (captchaHosts.contains(host)) {
            ResolverEvent s;
            s.kind = ResolverEvent::Kind::Status;
            s.text = QStringLiteral("puzzle");
            later(t, s);
            ResolverEvent pz;
            pz.kind = ResolverEvent::Kind::Puzzle;
            pz.puzzle = nextPuzzle++;
            pz.host = host;
            pz.page = QStringLiteral("https://%1/api/v2/reCaptcha.html?id=1").arg(host);
            pz.timeoutS = 300;
            puzzles[pz.puzzle] = t;
            later(t, pz);
            return t;
        }
        ResolverEvent e;
        if (downHosts.contains(host)) {
            e.kind = ResolverEvent::Kind::Failed;
            e.code = QStringLiteral("network");
            later(t, e);
            return t;
        }
        e.kind = ResolverEvent::Kind::Account;
        e.valid = true;
        e.premium = premiumHosts.contains(host);
        e.maxDownloads = maxDownloads.value(host);
        if (const auto tr = traffic.find(host); tr != traffic.end())
            std::tie(e.trafficLeft, e.trafficMax) = *tr;
        if (const auto d = debridHosts.find(host); d != debridHosts.end()) {
            e.premium = true;
            e.multi = true;
            e.hosts = *d;
            e.state = QByteArrayLiteral(R"({"token":"t1"})");
        }
        if (freeHosts.contains(host)) {
            e.valid = false;
            e.premium = false;
            e.multi = false;
            e.unusable = QStringLiteral("free");
            e.trafficLeft = 0;
            e.state = QByteArrayLiteral(R"({"token":"free"})");
        }
        if (browserHosts.contains(host)) {
            e.valid = false;
            e.premium = false;
            e.multi = false;
            e.unusable = QStringLiteral("login");
            e.state = QByteArrayLiteral(R"({"token":"stale"})");
        }
        later(t, e);
        return t;
    }
    void answerCode(TaskId task, const QString& code) override
    {
        codeAnswered << task;
        const auto it = codeWaits.find(task);
        if (it == codeWaits.end())
            return;
        codesGot << code;
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Account;
        e.valid = code == QLatin1StringView("726076");
        later(task, e);
        codeWaits.erase(it);
    }
    void answerPuzzle(std::uint64_t puzzle, const QString& text) override
    {
        const auto it = puzzles.find(puzzle);
        if (it == puzzles.end())
            return;
        ResolverEvent end;
        end.kind = ResolverEvent::Kind::PuzzleEnd;
        end.puzzle = puzzle;
        later(0, end);
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::NeedsUser;
        if (!captchaHosts.isEmpty()) {
            e.kind = text.isEmpty() ? ResolverEvent::Kind::Failed : ResolverEvent::Kind::Account;
            e.code = text.isEmpty() ? QStringLiteral("captcha") : QString();
            e.valid = e.premium = !text.isEmpty();
        }
        e.text = text.isEmpty() ? QStringLiteral("skipped") : QStringLiteral("wrong");
        later(it->second, e);
        puzzles.erase(it);
    }
    TaskId setSolverAccounts(const QList<SolverAccount>&) override
    {
        const TaskId t = next++;
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Solvers;
        later(t, e);
        return t;
    }
    TaskId solveTest(const QString&, const QString&, const QByteArray&) override
    {
        const TaskId t = next++;
        ResolverEvent e;
        e.code = QStringLiteral("noSolver");
        later(t, e);
        return t;
    }
    void cancel(TaskId t) override { cancelled << t; }
    void setAskPuzzles(bool) override {}
    void setProxy(const QString&) override {}

    /// an event of a task the join never started (a download's login)
    void emitLater(TaskId t, const ResolverEvent& e) { later(t, e); }

private:
    TaskId next = 1;

    [[nodiscard]] QStringList group(const QString& host) const
    {
        for (const QStringList& g : siteGroups)
            if (g.contains(host))
                return g;
        return {};
    }

    void later(TaskId t, const ResolverEvent& e, int delayMs = 0)
    {
        QTimer::singleShot(delayMs, this, [this, t, e] { emit taskEvent(t, e); });
    }
    /// 300 KiB per step, a progress event each, then done (the part renamed, as JD does);
    /// @p from: told with the first progress of a resumed open
    void writeStep(TaskId t, const QString& part, qsizetype at, std::optional<std::uint64_t> from = std::nullopt,
                   qsizetype stall = 0)
    {
        QTimer::singleShot(5, this, [this, t, part, at, from, stall] {
            const qsizetype n = std::min<qsizetype>(300 * 1024, data.size() - at);
            QFile f(part);
            if (!f.open(QIODevice::ReadWrite) || !f.seek(at) || f.write(data.constData() + at, n) != n)
                return;
            f.close();
            ResolverEvent e;
            e.kind = ResolverEvent::Kind::Progress;
            e.bytes = std::uint64_t(at + n);
            e.total = std::uint64_t(data.size());
            e.path = part;
            e.from = from;
            e.muxed = muxed;
            emit taskEvent(t, e);
            if (opens == 1 && breakAt > 0 && at + n >= breakAt) {
                // the join reads what is on disk first, then the hoster says busy
                QTimer::singleShot(500, this, [this, t] {
                    ResolverEvent w;
                    w.kind = ResolverEvent::Kind::Wait;
                    w.text = QStringLiteral("busy");
                    w.seconds = 1;
                    emit taskEvent(t, w);
                });
                return;
            }
            if (stall > 0 && at + n >= stall)
                return;
            if (at + n < data.size()) {
                writeStep(t, part, at + n, std::nullopt, stall);
                return;
            }
            const QString done = part.chopped(5);
            QFile::rename(part, done);
            ResolverEvent d;
            d.kind = ResolverEvent::Kind::Done;
            d.size = std::uint64_t(data.size());
            d.path = done;
            d.name = fileName;
            emit taskEvent(t, d);
        });
    }
};

/// The item of @p url; 0: none.
::ed3k::Root rootOfHex(const QString& hex)
{
    ::ed3k::Root root{};
    const QByteArray b = QByteArray::fromHex(hex.toLatin1());
    std::copy_n(reinterpret_cast<const std::uint8_t*>(b.constData()), std::min<qsizetype>(b.size(), 32), root.bytes.begin());
    return root;
}

quint32 idOf(const Ed3kHosterJoin& join, const QString& url)
{
    for (const auto& it : join.items())
        if (it.url == url)
            return it.id;
    return 0;
}

/// An unfinished rooted item as a stopped node leaves it: the first @p blocks blocks of
/// @p data in <dir>/<key>.hoster.part, its state beside it.
bool writeHeld(const QString& dir, const QString& key, const QString& url, const QByteArray& data, int blocks,
               bool paused = false, const QString& rootHex = QString(64, QLatin1Char('a')))
{
    QDir().mkpath(dir);
    QFile part(QDir(dir).filePath(key + QStringLiteral(".hoster.part")));
    if (!part.open(QIODevice::WriteOnly) || part.write(data.left(blocks * 256 * 1024)) < 0)
        return false;
    part.close();
    // append, not QJsonArray{QJsonArray{..}}: MSVC takes that as a copy, giving [0,n]
    QJsonArray have;
    have.append(QJsonArray{0, blocks});
    const QJsonObject o{{QStringLiteral("format"), QStringLiteral("ed3k-hoster-met")},
                        {QStringLiteral("v"), 1},
                        {QStringLiteral("url"), url},
                        {QStringLiteral("host"), QStringLiteral("fake.example")},
                        {QStringLiteral("name"), QStringLiteral("held.bin")},
                        {QStringLiteral("size"), qint64(data.size())},
                        {QStringLiteral("root"), rootHex},
                        {QStringLiteral("state"), int(paused ? Ed3kHosterJoin::State::Paused : Ed3kHosterJoin::State::Downloading)},
                        {QStringLiteral("mirrors"), QJsonArray{QString(url + QStringLiteral("-mirror"))}},
                        {QStringLiteral("pkgName"), QStringLiteral("Pack")},
                        {QStringLiteral("have"), have}};
    QFile met(part.fileName() + QStringLiteral(".met"));
    return met.open(QIODevice::WriteOnly) && met.write(QJsonDocument(o).toJson()) > 0;
}

QByteArray bytesOf(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

struct Rig {
    QTemporaryDir tmp;
    Ed3kSession session;
    FakeResolver resolver;
    std::unique_ptr<Ed3kHosterJoin> join;
    Ed3kHosterPrefs prefs;
    std::uint32_t smallNetS = 0;   ///< Ed3kSettings::smallNetS
    std::uint32_t linkFilesMax = 0;   ///< Ed3kSettings::linkFilesMax

    bool start(bool enabled)
    {
        Ed3kSettings s = loopback(tmp.filePath(QStringLiteral("cfg")));
        s.smallNetS = smallNetS;
        s.linkFilesMax = linkFilesMax;
        if (!session.start(s))
            return false;
        join = std::make_unique<Ed3kHosterJoin>(session, tmp.filePath(QStringLiteral("cfg")));
        join->setResolver(&resolver);
        join->setRetryCapForTests(1);   // busy 15 s / ended early 30 s waits made suites time out
        join->setTickMsForTests(200);   // retries, starts and speeds go by the tick, 1 s otherwise
        prefs.enabled = enabled;
        join->setConfig(prefs, tmp.filePath(QStringLiteral("temp")), tmp.filePath(QStringLiteral("incoming")));
        join->start();
        return true;
    }
    [[nodiscard]] Ed3kHosterJoin::State state(quint32 id) const { return join->item(id)->state; }

    /// A complete item whose own link was vouched for.
    quint32 completeOne(const QString& url)
    {
        const auto ids = join->addLinks(url);
        if (ids.size() != 1)
            return 0;
        if (!QTest::qWaitFor([&] { return state(ids[0]) == Ed3kHosterJoin::State::Complete; }, 60000))
            return 0;
        if (!QTest::qWaitFor([&] { return !join->sharedLinks(ids[0]).isEmpty(); }, 10000))
            return 0;
        return ids[0];
    }
    /// Stops the join, lets @p edit change each saved item, starts a new one; @p config instead of
    /// the usual setConfig().
    bool restartItems(const std::function<void(QJsonObject&)>& edit, const std::function<void(Ed3kHosterJoin&)>& config = {})
    {
        join->stop();
        join.reset();
        eMule::BackgroundFileWriter::instance().flush();
        QString path;
        for (QDirIterator it(tmp.path(), {QStringLiteral("items.json")}, QDir::Files, QDirIterator::Subdirectories); it.hasNext();)
            path = it.next();
        QFile f(path);
        if (path.isEmpty() || !f.open(QIODevice::ReadOnly))
            return false;
        QJsonArray list = QJsonDocument::fromJson(f.readAll()).array();
        f.close();
        for (int i = 0; i < list.size(); ++i) {
            QJsonObject o = list.at(i).toObject();
            edit(o);
            list[i] = o;
        }
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) || f.write(QJsonDocument(list).toJson()) < 0)
            return false;
        f.close();
        join = std::make_unique<Ed3kHosterJoin>(session, tmp.filePath(QStringLiteral("cfg")));
        join->setResolver(&resolver);
        join->setRetryCapForTests(1);
        if (config)
            config(*join);
        else
            join->setConfig(prefs, tmp.filePath(QStringLiteral("temp")), tmp.filePath(QStringLiteral("incoming")));
        join->start();
        return true;
    }
    /// Stops the join, lets @p edit change each saved link, starts a new one with prefs.
    bool restart(const std::function<void(QJsonObject&)>& edit = {})
    {
        join->stop();
        join.reset();
        eMule::BackgroundFileWriter::instance().flush();   // items.json is queued (report 43)
        QString itemsPath;
        for (QDirIterator it(tmp.path(), {QStringLiteral("items.json")}, QDir::Files, QDirIterator::Subdirectories); it.hasNext();)
            itemsPath = it.next();
        if (itemsPath.isEmpty())
            return false;
        if (edit) {
            QFile items(itemsPath);
            if (!items.open(QIODevice::ReadOnly))
                return false;
            QJsonArray list = QJsonDocument::fromJson(items.readAll()).array();
            items.close();
            for (int i = 0; i < list.size(); ++i) {
                QJsonObject o = list.at(i).toObject();
                QJsonArray links = o.value(QStringLiteral("links")).toArray();
                for (int k = 0; k < links.size(); ++k) {
                    QJsonObject l = links.at(k).toObject();
                    edit(l);
                    links[k] = l;
                }
                o[QStringLiteral("links")] = links;
                list[i] = o;
            }
            if (!items.open(QIODevice::WriteOnly | QIODevice::Truncate))
                return false;
            items.write(QJsonDocument(list).toJson());
        }
        join = std::make_unique<Ed3kHosterJoin>(session, tmp.filePath(QStringLiteral("cfg")));
        join->setResolver(&resolver);
        join->setRetryCapForTests(1);
        join->setConfig(prefs, tmp.filePath(QStringLiteral("temp")), tmp.filePath(QStringLiteral("incoming")));
        join->start();
        return true;
    }
};

/// A node that keeps the records of another one, which goes offline once they are out.
struct SameNet {
    QTemporaryDir dir;
    Ed3kSession keeper;

    static Ed3kSettings settings(const QString& dir)
    {
        Ed3kSettings s = loopback(dir);
        s.smallNetS = 1;   // connected at once, not after 45 s
        return s;
    }
    bool start(Rig& r)
    {
        r.smallNetS = 1;
        return keeper.start(settings(dir.filePath(QStringLiteral("keeper")))) && r.start(true);
    }
    static bool meet(Ed3kSession& s, Ed3kSession& to)
    {
        const ::ed3k::Node n{*to.nodeId(), ::ed3k::Address::v4(127, 0, 0, 1, to.udpPort())};
        s.post([&](::ed3k::Engine& e, ::ed3k::Now now) { (void)e.bootstrap(now, std::span<const ::ed3k::Node>{&n, 1}); });
        return QTest::qWaitFor([&] { return s.contactCount() > 0; }, 20000);
    }
    bool join(Rig& r) { return meet(r.session, keeper); }
    /// SAME: @p url delivers @p data, from a node nobody reaches afterwards.
    bool publish(const QString& url, const QByteArray& data)
    {
        QTemporaryDir cfg;
        Ed3kSession s;
        if (!s.start(settings(cfg.path())) || !meet(s, keeper))
            return false;
        test::LocalSharer sharer(s, cfg.path());
        sharer.start();
        const auto h = test::localHashOf(data);
        const auto rec = ::ed3k::linkAliasSame(url.toStdString(), h.root, h.size, "record.bin");
        if (!rec || !sharer.shareFile(cfg.filePath(QStringLiteral("f")), data))
            return false;
        int stored = 0;
        QObject::connect(&s, &Ed3kSession::eventPolled, &s, [&stored](const ::ed3k::Event& ev, bool*) {
            if (const auto* k = std::get_if<::ed3k::event::KadStored>(&ev); k && k->nodes > 0)
                ++stored;   // SOURCE records have an event of their own
        }, Qt::DirectConnection);
        // as eMule's shared files do; a record needs its file published
        s.post([&](::ed3k::Engine& e, ::ed3k::Now now) {
            ::ed3k::FileInfo info;
            info.root = h.root;
            info.size = h.size;
            info.name = "record.bin";
            info.sources = 1;
            (void)e.publish(now, info, ::ed3k::Publish::Source);
        });
        bool ok = false;
        (void)QTest::qWaitFor([&] {
            s.post([&](::ed3k::Engine& e, ::ed3k::Now now) { ok = ok || bool(e.publishAlias(now, std::span<const ::ed3k::Bytes>{&*rec, 1})); });
            return ok;
        }, 10000);
        ok = ok && QTest::qWaitFor([&] { return stored > 0; }, 20000);   // at the keeper
        sharer.stop();
        s.stop();
        return ok;
    }
    void source(Rig& r, const ::ed3k::Root& root)
    {
        const ::ed3k::Source src{*keeper.nodeId(), false, ::ed3k::Address::v4(127, 0, 0, 1, keeper.udpPort()), std::nullopt, {}};
        struct Access : Ed3kHosterJoin {
            static auto addSourcePtr() { return &Access::addSource; }
        };
        (r.join.get()->*Access::addSourcePtr())(root, src);
    }
};

#ifdef EMULE_HAVE_HOSTER_JD
/// A zip of @p members (name, data), as resolver.zip is
bool writeZip(const QString& path, const QList<QPair<QString, QByteArray>>& members)
{
    auto* a = archive_write_new();
    archive_write_set_format_zip(a);
    if (archive_write_open_filename(a, path.toUtf8().constData()) != ARCHIVE_OK) {
        archive_write_free(a);
        return false;
    }
    bool ok = true;
    for (const auto& [name, data] : members) {
        auto* entry = archive_entry_new();
        archive_entry_set_pathname(entry, name.toUtf8().constData());
        archive_entry_set_size(entry, data.size());
        archive_entry_set_filetype(entry, AE_IFREG);
        archive_entry_set_perm(entry, 0644);
        ok = ok && archive_write_header(a, entry) == ARCHIVE_OK
             && archive_write_data(a, data.constData(), size_t(data.size())) == data.size();
        archive_entry_free(entry);
    }
    archive_write_close(a);
    archive_write_free(a);
    return ok;
}

/// A resolver.zip of the shipped layout, with stand-in contents
bool writeResolverZip(const QString& path, const QByteArray& revision = "53779", const QByteArray& api = {})
{
    QList<QPair<QString, QByteArray>> members{{QStringLiteral("resolver/Core.jar"), "PK"},
                                              {QStringLiteral("resolver/jd/plugins/hoster/ArchiveOrg.class"), "cafe"},
                                              {QStringLiteral("resolver/libs/js.jar"), "PK"},
                                              {QStringLiteral("resolver/revision.txt"), revision}};
    if (!api.isEmpty())
        members.append({QStringLiteral("resolver/api.txt"), api});
    return writeZip(path, members);
}

QByteArray fileSha256(const QString& path)
{
    QFile f(path);
    QCryptographicHash h(QCryptographicHash::Sha256);
    return f.open(QIODevice::ReadOnly) && h.addData(&f) ? h.result().toHex() : QByteArray();
}
#endif

/// A saved link last checked 100 h ago: past the default 72 h.
/// A downloader @p node in site 10.0.@p site.0/24 reports @p code for @p url, handed out with
/// item @p id's file; site 0: none (a virtual connection).
void report(Rig& r, quint32 id, const QString& url, quint8 node, std::uint32_t code, int site = -1)
{
    ::ed3k::event::HttpResults ev;
    const QByteArray root = QByteArray::fromHex(r.join->item(id)->rootHex.toLatin1());
    std::copy_n(reinterpret_cast<const std::uint8_t*>(root.constData()), std::min<qsizetype>(root.size(), 32), ev.root.bytes.begin());
    ev.node.bytes[0] = node;
    if (site < 0)
        site = node;
    if (site > 0)
        ev.site = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 10, 0, std::uint8_t(site), 0};
    const auto uid = ::ed3k::linkUrlId(url.toStdString());
    for (const auto b : uid)
        ev.results.push_back(std::byte(b));
    for (int i = 0; i < 4; ++i)
        ev.results.push_back(std::byte((code >> (8 * i)) & 0xff));
    for (int i = 0; i < 8; ++i)
        ev.results.push_back(std::byte(0));
    emit r.session.eventPolled(::ed3k::Event{ev}, nullptr);
}

void stale(QJsonObject& l)
{
    l[QStringLiteral("checkedAt")] = QDateTime::currentMSecsSinceEpoch() - 100LL * 3600 * 1000;
}

/// linkChecked() results by url.
struct CheckSpy {
    QHash<QString, Ed3kHosterJoin::LinkCheck> last;
    int count = 0;
    explicit CheckSpy(Ed3kHosterJoin& join)
    {
        QObject::connect(&join, &Ed3kHosterJoin::linkChecked, &join,
                         [this](const QString& url, const Ed3kHosterJoin::LinkCheck& c) {
                             last[url] = c;
                             ++count;
                         });
    }
    [[nodiscard]] Ed3kHosterJoin::LinkStatus status(const QString& url) const
    {
        return last.contains(url) ? last[url].status : Ed3kHosterJoin::LinkStatus::Checking;
    }
};

} // namespace

class tst_Ed3kHoster : public QObject {
    Q_OBJECT

private slots:
    /// EMULE_TEST_SLOW_DISK=1: the whole suite with every folder taken as a slow volume
    void initTestCase() { (void)Ed3kHosterJoin::setSlowDiskForTests(qEnvironmentVariableIsSet("EMULE_TEST_SLOW_DISK")); }

    /// a container's bytes go to a scratch file the resolver reads; the links come back, the file goes
    void container_opensLinksAndDropsScratch()
    {
        Rig r;
        QVERIFY(r.start(true));
        std::optional<Opened> got;
        connect(r.join.get(), &Ed3kHosterJoin::containerOpened, this, opened(got));
        const quint64 token = r.join->openContainer(QByteArray("dlc bytes"), QStringLiteral("../evil/My Set.dlc"));
        QVERIFY(token != 0);
        QTRY_VERIFY(got);
        QCOMPARE(got->token, token);
        QCOMPARE(got->fileName, QStringLiteral("My Set.dlc"));
        QCOMPARE(got->links.size(), 2);
        QCOMPARE(got->links[0].package, QStringLiteral("Pkg A"));
        QCOMPARE(got->links[0].passwords, (QStringList{QStringLiteral("pw1"), QStringLiteral("pw2")}));
        QVERIFY(got->code.isEmpty());
        QCOMPARE(r.resolver.containerBytes, QByteArray("dlc bytes"));
        // the plugin goes by the extension; no path from the GUI's name gets through
        QVERIFY(r.resolver.containerPath.endsWith(QStringLiteral("My Set.dlc")));
        QVERIFY(r.resolver.containerPath.startsWith(r.tmp.filePath(QStringLiteral("temp"))));
        QVERIFY(!QFileInfo::exists(r.resolver.containerPath));
    }

    void container_failureCarriesCode()
    {
        Rig r;
        QVERIFY(r.start(true));
        std::optional<Opened> got;
        connect(r.join.get(), &Ed3kHosterJoin::containerOpened, this, opened(got));
        QVERIFY(r.join->openContainer(QByteArray("limit"), QStringLiteral("x.dlc")) != 0);
        QTRY_VERIFY(got);
        QVERIFY(got->links.isEmpty());
        QCOMPARE(got->code, QStringLiteral("limit"));
        QVERIFY(got->text.contains(QStringLiteral("Limit")));
    }

    /// Click'n'Load: the encrypted list goes to JD's DummyCNL as its JSON in hex; its links
    /// come back after the plain ones, with the post's package and passwords
    void clickNLoad_decryptsThroughDummyCnl()
    {
        Rig r;
        QVERIFY(r.start(true));
        std::optional<Opened> got;
        connect(r.join.get(), &Ed3kHosterJoin::clickNLoadOpened, this, opened(got));
        Ed3kHosterJoin::ClickNLoad post;
        post.urls = QStringLiteral("https://fake.example/f/plain\r\nnot a link");
        post.crypted = QStringLiteral("AAAA");
        post.jk = QStringLiteral("function f(){ return '31323334353637383930313233343536';}");
        post.package = QStringLiteral("Set");
        post.passwords = {QStringLiteral("pw"), QStringLiteral("pw"), QStringLiteral(" ")};
        post.source = QStringLiteral("https://links.example/folder/1");
        const quint64 token = r.join->openClickNLoad(post);
        QVERIFY(token != 0);
        QTRY_VERIFY(got);
        QCOMPARE(got->token, token);
        QCOMPARE(got->fileName, post.source);
        QVERIFY(got->code.isEmpty());
        QCOMPARE(got->links.size(), 2);
        QCOMPARE(got->links[0].url, QStringLiteral("https://fake.example/f/plain"));
        QCOMPARE(got->links[1].url, QStringLiteral("https://fake.example/f/a"));
        for (const ResolverLink& l : std::as_const(got->links)) {
            QCOMPARE(l.package, QStringLiteral("Set"));
            QCOMPARE(l.passwords, QStringList{QStringLiteral("pw")});
        }
        QCOMPARE(r.resolver.expanded.size(), 1);
        const QString url = r.resolver.expanded.first();
        QVERIFY(url.startsWith(QStringLiteral("https://dummycnl.jdownloader.org/#")));
        const QJsonObject o = QJsonDocument::fromJson(QByteArray::fromHex(url.section(u'#', 1).toLatin1())).object();
        QCOMPARE(o.value(QStringLiteral("crypted")).toString(), post.crypted);
        QCOMPARE(o.value(QStringLiteral("jk")).toString(), post.jk);
        QCOMPARE(o.value(QStringLiteral("source")).toString(), post.source);
        QVERIFY(!o.contains(QStringLiteral("k")));
        // no item yet: the user picks in the GUI
        QVERIFY(r.join->items().isEmpty());
    }

    /// plain links only: no resolver task, the answer still after the token
    void clickNLoad_plainLinksOnly()
    {
        Rig r;
        QVERIFY(r.start(true));
        std::optional<Opened> got;
        connect(r.join.get(), &Ed3kHosterJoin::clickNLoadOpened, this, opened(got));
        Ed3kHosterJoin::ClickNLoad post;
        post.urls = QStringLiteral("https://fake.example/f/1 https://fake.example/f/2");
        QVERIFY(r.join->openClickNLoad(post) != 0);
        QVERIFY(!got);
        QTRY_VERIFY(got);
        QCOMPARE(got->links.size(), 2);
        QVERIFY(r.resolver.expanded.isEmpty());
    }

    /// a wrong key decrypts nothing: "invalid", unless plain links came along
    void clickNLoad_nothingDecrypted()
    {
        Rig r;
        QVERIFY(r.start(true));
        std::optional<Opened> got;
        connect(r.join.get(), &Ed3kHosterJoin::clickNLoadOpened, this, opened(got));
        Ed3kHosterJoin::ClickNLoad post;
        post.crypted = QStringLiteral("bad");
        post.k = QStringLiteral("00");
        QVERIFY(r.join->openClickNLoad(post) != 0);
        QTRY_VERIFY(got);
        QVERIFY(got->links.isEmpty());
        QCOMPARE(got->code, QStringLiteral("invalid"));
        got.reset();
        post.urls = QStringLiteral("https://fake.example/f/9");
        QVERIFY(r.join->openClickNLoad(post) != 0);
        QTRY_VERIFY(got);
        QCOMPARE(got->links.size(), 1);
        QVERIFY(got->code.isEmpty());
    }

    /// hosters off, nothing in it, or a page posting over and over: refused at once
    void clickNLoad_refused()
    {
        Rig off;
        QVERIFY(off.start(false));
        Ed3kHosterJoin::ClickNLoad post;
        post.urls = QStringLiteral("https://fake.example/f/1");
        QCOMPARE(off.join->openClickNLoad(post), quint64(0));
        Rig r;
        QVERIFY(r.start(true));
        QCOMPARE(r.join->openClickNLoad({}), quint64(0));
        Ed3kHosterJoin::ClickNLoad noKey;
        noKey.crypted = QStringLiteral("AAAA");
        QCOMPARE(r.join->openClickNLoad(noKey), quint64(0));
        Ed3kHosterJoin::ClickNLoad enc;
        enc.crypted = QStringLiteral("AAAA");
        enc.k = QStringLiteral("00");
        for (int i = 0; i < 4; ++i)
            QVERIFY(r.join->openClickNLoad(enc) != 0);
        QCOMPARE(r.join->openClickNLoad(enc), quint64(0));
    }

    /// hosters off, no bytes or too many: refused at once, nothing follows
    void container_refused()
    {
        Rig r;
        QVERIFY(r.start(false));
        QCOMPARE(r.join->openContainer(QByteArray("x"), QStringLiteral("x.dlc")), quint64(0));
        Rig on;
        QVERIFY(on.start(true));
        QCOMPARE(on.join->openContainer({}, QStringLiteral("x.dlc")), quint64(0));
        QCOMPARE(on.join->openContainer(QByteArray(5 * 1024 * 1024, 'a'), QStringLiteral("x.dlc")), quint64(0));
    }

    /// a container's archive passwords stay with its items, across a restart
    void addMirrored_keepsPasswords()
    {
        Rig r;
        QVERIFY(r.start(true));
        r.resolver.hosts.clear();   // no plugin: the items stay, nothing downloads
        const QStringList pws{QStringLiteral("pw1"), QStringLiteral("pw2")};
        const auto ids = r.join->addMirrored({{QStringLiteral("https://nohost.example/f/1")}}, QStringLiteral("Pkg"), 0, pws);
        QCOMPARE(ids.size(), 1);
        QCOMPARE(r.join->item(ids[0])->passwords, pws);
        QCOMPARE(r.join->item(ids[0])->package, QStringLiteral("Pkg"));
        r.join->stop();
        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        r.join->setResolver(&r.resolver);
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        r.join->start();
        const auto items = r.join->items();
        QCOMPARE(items.size(), 1);
        QCOMPARE(items.first().passwords, pws);
    }

    /// hoster.md §6.1: a queued package's extraction choice changes, and stays across a restart
    void setKeptEntries_changesTheChoice()
    {
        Rig r;
        QVERIFY(r.start(true));
        r.resolver.hosts.clear();   // no plugin: the items stay, nothing downloads
        const auto ids = r.join->addMirrored({{QStringLiteral("https://nohost.example/k/1")}, {QStringLiteral("https://nohost.example/k/2")}},
                                             QStringLiteral("Pkg"));
        QCOMPARE(ids.size(), 2);
        const quint32 pkg = r.join->item(ids[0])->packageId;
        QVERIFY(pkg != 0);
        const QHash<QString, QStringList> kept{{QStringLiteral("a.part1.rar"), {QStringLiteral("x/movie.mkv")}}};
        QVERIFY(r.join->setKeptEntries(pkg, 0, kept));
        bool editable = false;
        QCOMPARE(r.join->keptEntries(pkg, 0, &editable), kept);
        QVERIFY(editable);
        QCOMPARE(r.join->item(ids[1])->keptEntries, kept);
        QVERIFY(!r.join->setKeptEntries(9999, 0, kept));
        r.join->stop();
        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        r.join->setResolver(&r.resolver);
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        r.join->start();
        QCOMPARE(r.join->keptEntries(pkg, 0), kept);
    }

    void linksIn_takesHttpLinksOnly()
    {
        const QStringList l = Ed3kHosterJoin::linksIn(QStringLiteral(
            "see https://a.example/x and\nhttp://b.example/y?z=1\nftp://c.example/f https://a.example/x"));
        QCOMPARE(l, (QStringList{QStringLiteral("https://a.example/x"), QStringLiteral("http://b.example/y?z=1")}));
    }

    /// §4.1: no ALIAS record, the link downloaded whole, its root computed, the file in incoming
    void rootless_downloadsWholeAndCompletes()
    {
        Rig r;
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/1"));
        QCOMPARE(ids.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        const auto item = *r.join->item(ids[0]);
        QCOMPARE(item.name, QStringLiteral("movie.bin"));
        QCOMPARE(item.size, std::uint64_t(r.resolver.data.size()));
        QVERIFY(!item.rootHex.isEmpty());
        QVERIFY(item.file.startsWith(r.tmp.filePath(QStringLiteral("incoming"))));
        QFile f(item.file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), r.resolver.data);
        QCOMPARE(r.resolver.checks, 1);
        QCOMPARE(r.resolver.opens, 1);
        // done: nothing of it left in Temp
        QTRY_VERIFY(QDir(r.tmp.filePath(QStringLiteral("temp"))).entryList({QStringLiteral("*.hoster.part*")}, QDir::Files).isEmpty());
        // the same link again is not a second item
        QVERIFY(r.join->addLinks(QStringLiteral("https://fake.example/f/1")).isEmpty());
    }

    /// a done file is on ed3k at once from the block values of its stream (like a torrent's
    /// member at 100 %): another node fetches it from here, no hash pass first
    void rootless_sharedOnEd3kAtOnce()
    {
        Rig r;
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/1"));
        QCOMPARE(ids.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        const auto root = rootOfHex(r.join->item(ids[0])->rootHex);
        QVERIFY(r.join->sharesRoot(root));

        QTemporaryDir db;
        Ed3kSession b;
        QVERIFY(b.start(loopback(db.path())));
        Ed3kDownloads d(b, db.path());
        d.setSearchEnabled(false);
        d.setDirs(QDir(db.path()).filePath(QStringLiteral("temp")), QDir(db.path()).filePath(QStringLiteral("incoming")));
        d.start();
        QSignalSpy done(&d, &Ed3kDownloads::completed);
        Ed3kDownloadSpec spec;
        spec.root = root;
        spec.size = std::uint64_t(r.resolver.data.size());
        spec.name = QStringLiteral("movie.bin");
        QVERIFY(d.add(spec).has_value());
        d.addSourceTo(root, ::ed3k::Source{*r.session.nodeId(), false, ::ed3k::Address::v4(127, 0, 0, 1, r.session.udpPort()),
                                           std::nullopt, {}});
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 60000);
        QFile f(d.info(root)->path);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), r.resolver.data);
        d.stop();

        // eMule's share list hashed it: it serves it from then on
        r.join->releaseShare(root);
        QVERIFY(!r.join->sharesRoot(root));
    }

    /// the hash of its stream is handed on for the share list's cache, not with sharing off
    void rootless_hashKeptForTheShareList()
    {
        for (const bool share : {true, false}) {
            Rig r;
            r.prefs.shareFiles = share;
            QVERIFY(r.start(true));
            QStringList paths;
            std::optional<Ed3kHosterJoin::FileHash> got;
            r.join->setHashHook([&](const QString& path, const Ed3kHosterJoin::FileHash& h) {
                paths << path;
                got = h;
            });
            const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/1"));
            QCOMPARE(ids.size(), 1);
            QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
            QCOMPARE(paths, share ? QStringList{r.join->item(ids[0])->file} : QStringList{});
            if (!share)
                continue;
            const auto want = eMule::ed3k::test::localHashOf(r.resolver.data);
            QVERIFY(got->root == want.root);
            QCOMPARE(got->size, std::uint64_t(r.resolver.data.size()));
            QVERIFY(got->hashes == want.hashes);
        }
    }

    /// not with sharing off, an archive not at all (only what it holds); closed when removed
    /// with its file or sharing is switched off
    void rootless_sharedOnEd3kOnlyWhenWanted()
    {
        const auto completeOne = [](Rig& r) -> std::optional<::ed3k::Root> {
            const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/1"));
            if (ids.size() != 1
                || !QTest::qWaitFor([&] { return r.state(ids[0]) == Ed3kHosterJoin::State::Complete; }, 60000))
                return std::nullopt;
            return rootOfHex(r.join->item(ids[0])->rootHex);
        };
        {
            Rig r;
            r.prefs.shareFiles = false;
            QVERIFY(r.start(true));
            const auto root = completeOne(r);
            QVERIFY(root && !r.join->sharesRoot(*root));
        }
        {
            Rig r;
            r.resolver.fileName = QStringLiteral("movie.zip");
            QVERIFY(r.start(true));
            const auto root = completeOne(r);
            QVERIFY(root && !r.join->sharesRoot(*root));
        }
        {
            Rig r;
            QVERIFY(r.start(true));
            const auto root = completeOne(r);
            QVERIFY(root && r.join->sharesRoot(*root));
            r.join->remove(r.join->items().front().id, true);
            QVERIFY(!r.join->sharesRoot(*root));
        }
        {
            Rig r;
            QVERIFY(r.start(true));
            const auto root = completeOne(r);
            QVERIFY(root && r.join->sharesRoot(*root));
            r.prefs.shareFiles = false;
            r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
            QVERIFY(!r.join->sharesRoot(*root));
        }
    }

    /// the resolver's open says muxed (HLS/DASH): the item tells it, the GUI and preview see it
    void rootless_muxedOpenMarksItem()
    {
        for (const bool muxed : {true, false}) {
            Rig r;
            r.resolver.muxed = muxed;
            QVERIFY(r.start(true));
            const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/1"));
            QCOMPARE(ids.size(), 1);
            QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
            QCOMPARE(r.join->item(ids[0])->muxed, muxed);
        }
    }

    /// a player reads near the end, far ahead of a rootless stream: a direct or premium link
    /// fetches the end with a second open (sparse part, resumed there); a free hoster does not
    void rootless_tailFetchForPlayer()
    {
        const QString direct = QStringLiteral("https://files.example/v.mp4");
        const QString prem = QStringLiteral("https://prem.example/v.mp4");
        const QString free = QStringLiteral("https://fake.example/v.mp4");
        for (const QString& url : {direct, prem, free}) {
            Rig r;
            r.resolver.data = content(3 * 1024 * 1024 + 77);
            r.resolver.stallAt = 600 * 1024;
            r.resolver.genericHosts = {QStringLiteral("files.example")};
            r.resolver.hosts += QStringLiteral("prem.example");
            r.resolver.premiumHosts = {QStringLiteral("prem.example")};
            r.resolver.maxDownloads[QStringLiteral("prem.example")] = 4;
            r.prefs.accounts = {{QStringLiteral("prem.example"), QStringLiteral("u"), QStringLiteral("p")}};
            QVERIFY(r.start(true));
            if (url == prem)
                QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(QStringLiteral("prem.example")), 2, 10000);
            const auto ids = r.join->addLinks(url);
            QCOMPARE(ids.size(), 1);
            QTRY_VERIFY_WITH_TIMEOUT(r.join->item(ids[0])->done >= 600 * 1024, 60000);
            QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->speed, std::uint64_t(0), 10000);   // stalled
            const std::uint64_t size = std::uint64_t(r.resolver.data.size());
            const std::uint64_t at = size - 200 * 1024 - 5;
            if (url == free) {
                QCOMPARE(*r.join->playFrom(ids[0], at), at);
                QTest::qWait(500);
                QCOMPARE(r.resolver.opens, 1);
                QCOMPARE(*r.join->playFrom(ids[0], at), at);
                continue;
            }
            QCOMPARE(*r.join->playFrom(ids[0], at), at);
            QCOMPARE(r.resolver.opens, 2);
            QCOMPARE(r.resolver.lastHave, at);
            QCOMPARE(r.resolver.lastPrefill.size(), qsizetype(at));   // sparse, as long as the offset
            QTRY_COMPARE_WITH_TIMEOUT(*r.join->playFrom(ids[0], at), size, 10000);
            QCOMPARE(*r.join->playFrom(ids[0], 1000), r.join->item(ids[0])->done);   // behind: the stream's
            QFile f(r.join->item(ids[0])->file);
            QVERIFY(f.open(QIODevice::ReadOnly));
            QVERIFY(f.seek(qint64(at)));
            QCOMPARE(f.readAll(), r.resolver.data.mid(qsizetype(at)));
            // the stream itself is still where it stalled; a read before the tail waits for it
            QCOMPARE(*r.join->playFrom(ids[0], at - 1), at - 1);
            QCOMPARE(r.resolver.opens, 3);   // a new tail from there
        }
    }

    /// the digests the hoster checksum check computes ("123456789" check values)
    void fileDigest_knownTypes()
    {
        QTemporaryDir tmp;
        const QString p = tmp.filePath(QStringLiteral("v"));
        QFile f(p);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("123456789");
        f.close();
        QCOMPARE(Ed3kHosterJoin::fileDigest(p, QStringLiteral("crc32")), QStringLiteral("cbf43926"));
        QCOMPARE(Ed3kHosterJoin::fileDigest(p, QStringLiteral("crc32c")), QStringLiteral("e3069283"));
        QCOMPARE(Ed3kHosterJoin::fileDigest(p, QStringLiteral("md5")), QStringLiteral("25f9e794323b453885f5181f1b624d0b"));
        QCOMPARE(Ed3kHosterJoin::fileDigest(p, QStringLiteral("sha1")), QStringLiteral("f7c3bc1d808e04732adf679965ccc34ca7ae3441"));
        QVERIFY(Ed3kHosterJoin::fileDigest(p, QStringLiteral("whirlpool")).isEmpty());
        QVERIFY(Ed3kHosterJoin::fileDigest(tmp.filePath(QStringLiteral("none")), QStringLiteral("md5")).isEmpty());
    }

    /// the hoster's checksum matches the whole file: complete and vouched as before
    void hash_matchCompletes()
    {
        Rig r;
        const QString u = QStringLiteral("https://fake.example/h/ok");
        r.resolver.hashes[u] = {QStringLiteral("sha256"),
                                QString::fromLatin1(QCryptographicHash::hash(r.resolver.data, QCryptographicHash::Sha256).toHex().toUpper())};
        QVERIFY(r.start(true));
        const quint32 id = r.completeOne(u);
        QVERIFY(id);
        QCOMPARE(r.join->item(id)->reason, Ed3kHosterJoin::Reason::None);
        QCOMPARE(r.join->sharedLinks(id).size(), 1);
    }

    /// hoster.md §4.1: the told checksum a file matched names it; another link telling the same
    /// one, at another node, finds the root by it
    void hash_namesTheFile()
    {
        Rig a;
        Rig c;
        QTemporaryDir db;
        Ed3kSession b;
        QVERIFY(b.start(loopback(db.path())));
        const QString u1 = QStringLiteral("https://fake.example/h/one");
        const QString u2 = QStringLiteral("https://fake.example/h/two");
        const QString u3 = QStringLiteral("https://fake.example/h/crc");
        const QString md5 = QString::fromLatin1(QCryptographicHash::hash(a.resolver.data, QCryptographicHash::Md5).toHex());
        a.resolver.hashes[u1] = {QStringLiteral("md5"), md5.toUpper()};
        c.resolver.hashes[u2] = {QStringLiteral("md5"), md5};
        QVERIFY(a.start(true) && c.start(true));
        const ::ed3k::Node bNode{*b.nodeId(), ::ed3k::Address::v4(127, 0, 0, 1, b.udpPort())};
        for (Ed3kSession* s : {&a.session, &c.session})
            s->post([&](::ed3k::Engine& e, ::ed3k::Now now) { (void)e.bootstrap(now, std::span<const ::ed3k::Node>{&bNode, 1}); });
        QTRY_VERIFY_WITH_TIMEOUT(a.session.contactCount() > 0 && c.session.contactCount() > 0, 20000);
        eMule::ed3k::test::LocalSharer local(a.session, a.tmp.filePath(QStringLiteral("cfg")));
        local.start();
        const quint32 id = a.completeOne(u1);
        QVERIFY(id);
        QVERIFY(local.shareFile(a.join->item(id)->file, a.resolver.data));
        // as eMule's shared files do
        const auto hashed = eMule::ed3k::test::localHashOf(a.resolver.data);
        a.session.post([&](::ed3k::Engine& e, ::ed3k::Now now) {
            ::ed3k::FileInfo info;
            info.root = hashed.root;
            info.size = hashed.size;
            info.name = "movie.bin";
            info.sources = 1;
            (void)e.publish(now, info, ::ed3k::Publish::Source);
        });
        QTRY_VERIFY_WITH_TIMEOUT(a.join->sharedLinks(id).value(0).aliasOut, 20000);
        QTest::qWait(3000);   // stored at B
        const auto ids = c.join->addLinks(u2);
        QCOMPARE(ids.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(c.state(ids[0]), Ed3kHosterJoin::State::Complete, 90000);
        QVERIFY(c.join->item(ids[0])->verified);   // under the root from the start
        QCOMPARE(c.join->item(ids[0])->rootHex, a.join->item(id)->rootHex);
        // told nothing: not computed, not found
        const auto plain = c.join->addLinks(u3);
        QTRY_COMPARE_WITH_TIMEOUT(c.state(plain[0]), Ed3kHosterJoin::State::Complete, 90000);
        QVERIFY(!c.join->item(plain[0])->verified);
        local.stop();
    }

    /// a CRC32 told without its leading zeros still matches
    void hash_crcWithoutLeadingZeros()
    {
        Rig r;
        const QString u = QStringLiteral("https://fake.example/h/crc");
        QTemporaryDir tmp;
        QFile f(tmp.filePath(QStringLiteral("d")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(r.resolver.data);
        f.close();
        QString crc = Ed3kHosterJoin::fileDigest(f.fileName(), QStringLiteral("crc32"));
        // force a leading zero case: told as the number, not 8 digits
        crc = QString::number(crc.toUInt(nullptr, 16), 16);
        r.resolver.hashes[u] = {QStringLiteral("crc32"), crc};
        QVERIFY(r.start(true));
        QVERIFY(r.completeOne(u));
    }

    /// the file is not what the hoster's checksum says: dropped, not vouched, the next mirror
    void hash_mismatchTakesNextMirror()
    {
        Rig r;
        const QString m1 = QStringLiteral("https://fake.example/h/bad");
        const QString m2 = QStringLiteral("https://fake.example/h/good");
        r.resolver.hashes[m1] = {QStringLiteral("md5"), QStringLiteral("00000000000000000000000000000000")};
        QVERIFY(r.start(true));
        const auto ids = r.join->addMirrored({{m1, m2}});
        QCOMPARE(ids.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QCOMPARE(r.join->item(ids[0])->url, m2);
        QTRY_VERIFY(!r.join->sharedLinks(ids[0]).isEmpty());
        const auto links = r.join->sharedLinks(ids[0]);
        QCOMPARE(links.size(), 1);
        QCOMPARE(links[0].url, m2);
        QFile f(r.join->item(ids[0])->file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), r.resolver.data);
    }

    /// no mirror left: Failed with HashMismatch, the bytes gone, nothing in incoming
    void hash_mismatchFails()
    {
        Rig r;
        const QString u = QStringLiteral("https://fake.example/h/bad1");
        r.resolver.hashes[u] = {QStringLiteral("sha1"), QStringLiteral("0000000000000000000000000000000000000000")};
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(u);
        QCOMPARE(ids.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Failed, 60000);
        const auto item = *r.join->item(ids[0]);
        QCOMPARE(item.reason, Ed3kHosterJoin::Reason::HashMismatch);
        QCOMPARE(item.reasonArg, QStringLiteral("sha1"));
        QCOMPARE(item.done, std::uint64_t{0});
        QVERIFY(item.rootHex.isEmpty());
        QVERIFY(!QFile::exists(item.file));
        QVERIFY(r.join->sharedLinks(ids[0]).isEmpty());
        QVERIFY(QDir(r.tmp.filePath(QStringLiteral("incoming"))).entryList(QDir::Files).isEmpty());
    }

    /// JD's own checksum check failed (code "hash"): the same as a mismatch here
    void hash_resolverCheckFails()
    {
        Rig r;
        const QString u = QStringLiteral("https://fake.example/h/jd");
        r.resolver.hashFailUrls = {u};
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(u);
        QCOMPARE(ids.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Failed, 60000);
        QCOMPARE(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::HashMismatch);
        QCOMPARE(r.resolver.opens, 1);
    }

    /// hoster.md §4 "Searcher, SET": the root a folder's published list names is used; nobody
    /// online has its block values: whole from the link alone, and it is that file
    void folderList_rootHolds()
    {
        Rig r;
        QVERIFY(r.start(true));
        const QString url = QStringLiteral("https://fake.example/f/1");
        const auto h = test::localHashOf(r.resolver.data);
        QStringList wrong;
        r.join->setKnownFiles([&](const QString& u) { return u == url ? std::optional(Ed3kHosterJoin::KnownFile{h.root, h.size, QStringLiteral("listed.bin"), {::ed3k::Key32{7}}, true}) : std::nullopt; },
                              [&wrong](const QString& u) { wrong << u; });
        const auto ids = r.join->addLinks(url);
        QCOMPARE(ids.size(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(!r.join->item(ids[0])->rootHex.isEmpty(), 10000);
        QCOMPARE(rootOfHex(r.join->item(ids[0])->rootHex), h.root);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QCOMPARE(r.join->item(ids[0])->name, QStringLiteral("movie.bin"));   // the hoster's name wins
        QVERIFY(wrong.isEmpty());
    }

    /// the list's publisher made a false claim before: its root is not used, the user's own link
    /// goes on alone; a link only that list named ends
    void folderList_bannedPublisher()
    {
        for (const bool own : {true, false}) {
            Rig r;
            QVERIFY(r.start(true));
            const auto h = test::localHashOf(QByteArray(1000, 'x'));
            const ::ed3k::Key32 publisher{7};
            QVERIFY(r.session.engine()->aliasBan(r.session.now(), std::vector<::ed3k::Key32>{publisher}));
            r.join->setKnownFiles([&](const QString&) { return std::optional(Ed3kHosterJoin::KnownFile{h.root, h.size, {}, {publisher}, own}); }, {});
            const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/1"));
            QCOMPARE(ids.size(), 1);
            if (own) {
                QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
                QCOMPARE(rootOfHex(r.join->item(ids[0])->rootHex), test::localHashOf(r.resolver.data).root);
            } else {
                QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Failed, 60000);
                QCOMPARE(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::NotTheFile);
                QCOMPARE(r.resolver.opens, 0);
            }
        }
    }

    /// the link delivers another file than the list says: told, and the user's own link goes on
    /// alone; a link only the list named ends
    void folderList_falseRoot_data()
    {
        QTest::addColumn<bool>("own");
        QTest::addColumn<bool>("peer");
        QTest::newRow("own link, whole file") << true << false;
        QTest::newRow("listed link, whole file") << false << false;
        QTest::newRow("own link, first block") << true << true;
        QTest::newRow("listed link, first block") << false << true;
    }
    void folderList_falseRoot()
    {
        QFETCH(const bool, own);
        QFETCH(const bool, peer);   // a node has the block values of the listed root
        {
            struct Join : Ed3kHosterJoin {
                using Ed3kHosterJoin::Ed3kHosterJoin;
                using Ed3kJoinBase::addSource;
            };
            Rig r;
            QVERIFY(r.session.start(loopback(r.tmp.filePath(QStringLiteral("cfg")))));
            auto made = std::make_unique<Join>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
            Join* join = made.get();
            r.join = std::move(made);
            r.join->setResolver(&r.resolver);
            r.join->setRetryCapForTests(peer ? 20 : 1);
            r.join->setLookupMsForTests(2000);   // no contacts: only times out
            r.prefs.enabled = true;
            r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
            r.join->start();
            const QString url = QStringLiteral("https://fake.example/f/1");
            const QByteArray other(r.resolver.data.size(), 'x');
            const auto h = test::localHashOf(other);
            QTemporaryDir db;
            Ed3kSession b;
            test::LocalSharer sharer(b, db.path());
            if (peer) {
                QVERIFY(b.start(loopback(db.path())));
                sharer.start();
                QVERIFY(sharer.shareFile(db.filePath(QStringLiteral("other.bin")), other, false));   // values, no bytes
            }
            ::ed3k::Key32 publisher{};
            publisher.fill(7);
            bool listed = true;
            QStringList wrong;
            r.join->setKnownFiles(
                [&](const QString& u) {
                    return listed && u == url ? std::optional(Ed3kHosterJoin::KnownFile{h.root, h.size, {}, {publisher}, own}) : std::nullopt;
                },
                [&](const QString& u) {
                    wrong << u;
                    listed = false;
                });
            const auto ids = r.join->addLinks(url);
            QCOMPARE(ids.size(), 1);
            if (peer) {
                QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->rootHex, QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(h.root.bytes.data()), 32).toHex()), 10000);
                join->addSource(h.root, ::ed3k::Source{*b.nodeId(), false, ::ed3k::Address::v4(127, 0, 0, 1, b.udpPort()), std::nullopt, {}});
            }
            QTRY_COMPARE_WITH_TIMEOUT(wrong, QStringList{url}, 60000);
            QCOMPARE(r.session.engine()->aliasUnban(publisher), peer);   // the core blames on a block, the lookup on both
            if (own) {
                QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
                QCOMPARE(rootOfHex(r.join->item(ids[0])->rootHex), test::localHashOf(r.resolver.data).root);
            } else {
                QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Failed, 60000);
                QCOMPARE(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::NotTheFile);
            }
        }
    }

    /// the link's SAME record, nobody online with the block values: whole from the link alone at
    /// the next try; another file than the record says: its publisher is ignored
    void same_noBlockValues_data()
    {
        QTest::addColumn<bool>("right");
        QTest::addColumn<bool>("broken");   // the hoster's checksum does not match its own file
        QTest::newRow("right record") << true << false;
        QTest::newRow("false record") << false << false;
        QTest::newRow("broken file") << false << true;
    }
    void same_noBlockValues()
    {
        QFETCH(const bool, right);
        QFETCH(const bool, broken);
        SameNet net;
        const QString url = QStringLiteral("https://fake.example/s/1");
        Rig r;
        if (broken)
            r.resolver.hashes[url] = {QStringLiteral("md5"), QString(32, u'0')};
        const QByteArray other = right ? r.resolver.data : QByteArray(r.resolver.data.size(), 'x');
        QVERIFY(net.start(r));
        QVERIFY(net.join(r));
        QVERIFY(net.publish(url, other));
        const auto banned = [&r] {
            const auto b = r.session.engine()->aliasBannedExport();
            return b ? QByteArray(reinterpret_cast<const char*>(b->bytes().data()), qsizetype(b->bytes().size())) : QByteArray();
        };
        const QByteArray before = banned();
        const auto ids = r.join->addLinks(url);
        QCOMPARE(ids.size(), 1);
        const QString claimed = QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(test::localHashOf(other).root.bytes.data()), 32).toHex());
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->rootHex, claimed, 25000);
        if (broken) {   // proves nothing about the record
            QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Failed, 60000);
            QCOMPARE(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::HashMismatch);
            QCOMPARE(banned(), before);
            return;
        }
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QCOMPARE(rootOfHex(r.join->item(ids[0])->rootHex), test::localHashOf(r.resolver.data).root);
        QCOMPARE(r.resolver.opens, 2);   // under the root, then alone
        QCOMPARE(banned() != before, !right);
    }

    /// the link is dead, its SAME record names the file: on from ed3k users alone
    void same_deadLinkGoesOnInEd3k()
    {
        SameNet net;
        const QString url = QStringLiteral("https://fake.example/s/2");
        Rig r;
        r.resolver.openGone = true;
        QVERIFY(net.start(r));
        QVERIFY(net.join(r));
        QVERIFY(net.publish(url, r.resolver.data));
        const auto ids = r.join->addLinks(url);
        QCOMPARE(ids.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::Ed3kOnly, 25000);
        QCOMPARE(r.state(ids[0]), Ed3kHosterJoin::State::Downloading);
        QCOMPARE(rootOfHex(r.join->item(ids[0])->rootHex), test::localHashOf(r.resolver.data).root);
    }

    /// "Find links on ed3k" of one package or link: wins over the switch, for new downloads and
    /// for those that run; kept over a restart
    void find_overridesTheSwitch()
    {
        using S = Ed3kHosterJoin::State;
        SameNet net;
        const auto url = [](const char* n) { return QStringLiteral("https://fake.example/f/") + QLatin1StringView(n); };
        Rig r;
        r.resolver.openGone = true;
        QVERIFY(net.start(r));
        r.join->setRelookMsForTests(1000);
        r.prefs.findOnEd3k = false;
        const auto config = [&r] { r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming"))); };
        config();
        QVERIFY(net.join(r));
        for (const char* n : {"on", "later", "off"})
            QVERIFY(net.publish(url(n), r.resolver.data));
        // the switch off, one link on: only that one is looked up
        Ed3kHosterJoin::FindChoice one;
        one.links.insert(url("on"), 1);
        const auto ids = r.join->addMirrored({{url("on")}, {url("later")}}, QStringLiteral("P"), 0, {}, {}, false, {}, one);
        QCOMPARE(ids.size(), 2);
        QCOMPARE(r.join->item(ids[0])->find, 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::Ed3kOnly, 25000);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[1]), S::Gone, 20000);
        QVERIFY(r.join->item(ids[1])->rootHex.isEmpty());
        // the package on: its other link follows, looked up again
        r.join->setPackageFind(r.join->item(ids[1])->packageId, 1);
        QCOMPARE(r.join->item(ids[1])->packageFind, 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[1])->reason, Ed3kHosterJoin::Reason::Ed3kOnly, 25000);

        // the switch on, a package off: never looked up, not at the add either
        r.prefs.findOnEd3k = true;
        config();
        QSet<int> seen;
        QObject::connect(r.join.get(), &Ed3kHosterJoin::itemChanged, r.join.get(), [&](quint32 id) {
            if (r.join->item(id) && r.join->item(id)->package == QLatin1StringView("Q"))
                seen.insert(int(r.state(id)));
        });
        const auto off = r.join->addMirrored({{url("off")}}, QStringLiteral("Q"), 0, {}, {}, false, {}, {-1, {}});
        QTRY_COMPARE_WITH_TIMEOUT(r.state(off[0]), S::Gone, 20000);
        QTest::qWait(3000);   // three looks' time
        QCOMPARE(r.state(off[0]), S::Gone);
        QVERIFY(!seen.contains(int(S::Looking)));
        // a link added to the package later follows it
        const auto more = r.join->addLinks(url("more"), {}, r.join->item(off[0])->packageId, /*paused*/ true);
        QCOMPARE(r.join->item(more[0])->packageFind, -1);
        r.join->setFind(more[0], 9);   // clamped
        QCOMPARE(r.join->item(more[0])->find, 1);

        r.join->stop();
        r.join.reset();
        eMule::BackgroundFileWriter::instance().flush();
        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        r.join->setResolver(&r.resolver);
        config();
        r.join->start();
        int kept = 0;
        for (const auto& it : r.join->items())
            if (it.url == url("more")) {
                QCOMPARE(it.find, 1);
                QCOMPARE(it.packageFind, -1);
                ++kept;
            }
        QCOMPARE(kept, 1);
    }

    /// bytes a failed link left are kept for its resume: a record found later never drops them
    void relook_keepsThePartialFile_data()
    {
        QTest::addColumn<QString>("url");
        QTest::addColumn<int>("state");
        QTest::addColumn<int>("reason");
        QTest::newRow("failed") << QStringLiteral("https://fake.example/s/part") << int(Ed3kHosterJoin::State::Failed)
                                << int(Ed3kHosterJoin::Reason::EndedEarly);
        QTest::newRow("no plugin") << QStringLiteral("https://other.example/s/part") << int(Ed3kHosterJoin::State::NoResolver)
                                   << int(Ed3kHosterJoin::Reason::NoPlugin);
    }
    void relook_keepsThePartialFile()
    {
        using S = Ed3kHosterJoin::State;
        QFETCH(const QString, url);
        QFETCH(const int, state);
        QFETCH(const int, reason);
        const std::uint64_t kept = 1024 * 1024;
        const QString dead = QStringLiteral("https://fake.example/s/dead2");
        SameNet net;
        Rig r;
        r.resolver.data = content(3 * 1024 * 1024 + 77);
        r.resolver.openGone = true;
        const QString temp = r.tmp.filePath(QStringLiteral("temp"));
        const QString partPath = QDir(temp).filePath(QStringLiteral("00000000000000c1.hoster.part"));
        QVERIFY(QDir().mkpath(temp));
        QFile part(partPath);
        QVERIFY(part.open(QIODevice::WriteOnly) && part.write(r.resolver.data.left(qsizetype(kept))) == qint64(kept));
        part.close();
        const QJsonObject o{{QStringLiteral("format"), QStringLiteral("ed3k-hoster-met")},
                            {QStringLiteral("v"), 1},
                            {QStringLiteral("url"), url},
                            {QStringLiteral("host"), QUrl(url).host()},
                            {QStringLiteral("name"), QStringLiteral("movie.bin")},
                            {QStringLiteral("size"), qint64(r.resolver.data.size())},
                            {QStringLiteral("state"), state},
                            {QStringLiteral("reason"), reason},
                            {QStringLiteral("wholeAt"), qint64(kept)}};
        QFile met(partPath + QStringLiteral(".met"));
        QVERIFY(met.open(QIODevice::WriteOnly) && met.write(QJsonDocument(o).toJson()) > 0);
        met.close();

        QVERIFY(net.start(r));
        r.join->setRelookMsForTests(1000);
        const quint32 id = idOf(*r.join, url);
        QVERIFY(id != 0);
        QTRY_COMPARE_WITH_TIMEOUT(int(r.state(id)), state, 20000);
        QVERIFY(net.join(r));
        QVERIFY(net.publish(url, r.resolver.data) && net.publish(dead, r.resolver.data));
        // one with nothing kept goes on in ed3k: the lookups run
        const auto d = r.join->addLinks(dead);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(d[0])->reason, Ed3kHosterJoin::Reason::Ed3kOnly, 25000);
        QTest::qWait(4000);   // several looks' time
        QCOMPARE(int(r.state(id)), state);
        QCOMPARE(r.join->item(id)->done, kept);
        QVERIFY(r.join->item(id)->rootHex.isEmpty());
        QCOMPARE(QFileInfo(partPath).size(), qint64(kept));
        if (r.state(id) != S::Failed)
            return;
        // and the link goes on there
        r.resolver.openGone = false;
        r.join->resume(id);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(id), S::Complete, 60000);
        QCOMPARE(r.resolver.lastHave, kept);
    }

    /// the core's link table full: an item waiting for another hoster's quota gives up its link,
    /// with none left the item waits (was: Failed for good), also one an older build failed
    void linkTableFull_waitsInsteadOfFailing()
    {
        using S = Ed3kHosterJoin::State;
        using R = Ed3kHosterJoin::Reason;
        Rig r;
        r.resolver.hosts += QStringLiteral("quota.example");
        const QString q = QStringLiteral("https://quota.example/f/1");
        r.resolver.quotaUrls = {q};
        QVERIFY(r.start(true));
        const auto waiting = r.join->addLinks(q);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(waiting[0]), S::Waiting, 20000);
        QCOMPARE(r.join->item(waiting[0])->reason, R::HosterQuota);
        const qint64 until = r.join->item(waiting[0])->waitUntil;

        auto* eng = r.session.engine();
        QVERIFY(eng);
        std::vector<std::uint64_t> filler;
        int n = 0;
        const auto fill = [&] {
            for (int i = 0; i < 10000; ++i) {
                const auto link = eng->linkAddRootless(QStringLiteral("https://fill.example/f/%1").arg(n++).toStdString());
                if (!link)
                    return link.error() == ::ed3k::Error::Busy;
                filler.push_back(*link);
            }
            return false;
        };
        QVERIFY(fill());
        const auto a = r.join->addLinks(QStringLiteral("https://fake.example/t/a"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(a[0]), S::Complete, 60000);
        QCOMPARE(r.state(waiting[0]), S::Waiting);   // its turn stays
        QCOMPARE(r.join->item(waiting[0])->waitUntil, until);

        QVERIFY(fill());
        const auto b = r.join->addLinks(QStringLiteral("https://fake.example/t/b"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(b[0]), S::Waiting, 20000);
        QCOMPARE(r.join->item(b[0])->reason, R::Busy);
        QVERIFY(r.join->item(b[0])->waitUntil > QDateTime::currentMSecsSinceEpoch());

        // saved as Failed by an older build: on again at the next start
        r.join->stop();
        r.join.reset();
        eMule::BackgroundFileWriter::instance().flush();
        int edited = 0;
        for (QDirIterator it(r.tmp.path(), {QStringLiteral("*.hoster.part.met")}, QDir::Files, QDirIterator::Subdirectories); it.hasNext();) {
            QFile f(it.next());
            QVERIFY(f.open(QIODevice::ReadOnly));
            QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
            f.close();
            if (!o.value(QStringLiteral("url")).toString().endsWith(QLatin1StringView("/t/b")))
                continue;
            o[QStringLiteral("state")] = int(S::Failed);
            o[QStringLiteral("reason")] = int(R::LinkRefused);
            o[QStringLiteral("reasonArg")] = QStringLiteral("busy (-16)");
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(QJsonDocument(o).toJson());
            ++edited;
        }
        QCOMPARE(edited, 1);
        for (const std::uint64_t link : filler)
            (void)eng->linkRemove(link);
        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        r.join->setResolver(&r.resolver);
        r.join->setTickMsForTests(200);
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        r.join->start();
        QTRY_COMPARE_WITH_TIMEOUT(r.resolver.opened.count(QStringLiteral("https://fake.example/t/b")), 1, 60000);
    }

    /// the core's table of files with links full: told once, not per item and tick; handed out once
    /// there is room
    void shareTableFull_toldOnceThenHandedOut()
    {
        static std::atomic<int> s_full{0}, s_refused{0}, s_out{0};
        s_full = s_refused = s_out = 0;
        static QtMessageHandler s_previous = nullptr;
        const bool wasDebug = eMule::lcEmuleHoster().isDebugEnabled();
        const_cast<QLoggingCategory&>(eMule::lcEmuleHoster()).setEnabled(QtDebugMsg, true);
        s_previous = qInstallMessageHandler([](QtMsgType type, const QMessageLogContext& ctx, const QString& msg) {
            s_full += msg.contains(QLatin1StringView("table of files with links is full"));
            s_refused += msg.contains(QLatin1StringView("links not shared"));
            s_out += msg.contains(QLatin1StringView("handed out with the file"));
            if (s_previous)
                s_previous(type, ctx, msg);
        });
        const auto restore = qScopeGuard([wasDebug] {
            qInstallMessageHandler(s_previous);
            const_cast<QLoggingCategory&>(eMule::lcEmuleHoster()).setEnabled(QtDebugMsg, wasDebug);
        });

        Rig r;
        r.linkFilesMax = 50;
        QVERIFY(r.start(true));
        r.join->setShareRoomMsForTests(300);
        auto* eng = r.session.engine();
        QVERIFY(eng);
        const std::vector<std::string> url{"https://fill.example/f/1"};
        std::vector<::ed3k::Root> filler;
        bool full = false;
        for (int i = 0; i < 10000 && !full; ++i) {
            ::ed3k::Root root{};
            root.bytes[0] = std::uint8_t(i);
            root.bytes[1] = std::uint8_t(i >> 8);
            root.bytes[2] = 1;
            if (const auto ok = eng->linkShare(root, url); ok) {
                filler.push_back(root);
            } else {
                QCOMPARE(ok.error(), ::ed3k::Error::Busy);
                full = true;
            }
        }
        QVERIFY(full);
        QCOMPARE(filler.size(), std::size_t(50));

        QVERIFY(r.completeOne(QStringLiteral("https://fake.example/t/a")));
        QVERIFY(r.completeOne(QStringLiteral("https://fake.example/t/b")));
        QTRY_COMPARE_WITH_TIMEOUT(s_full.load(), 1, 10000);
        QTest::qWait(2000);   // ~10 ticks, ~5 tries
        QCOMPARE(s_full.load(), 1);
        QCOMPARE(s_refused.load(), 0);
        QCOMPARE(s_out.load(), 0);

        for (int i = 0; i < 2; ++i)
            QVERIFY(eng->linkShare(filler[std::size_t(i)], {}));
        QTRY_COMPARE_WITH_TIMEOUT(s_out.load(), 2, 10000);
    }

    /// unfinished downloads are looked up again: a dead link goes on in ed3k, one that waits for
    /// its hoster gets the root and keeps its turn. "Find links on ed3k" off: no lookup at all
    void relook_findsLaterRecords()
    {
        using S = Ed3kHosterJoin::State;
        SameNet net;
        const QString dead = QStringLiteral("https://fake.example/s/dead");
        const QString waits = QStringLiteral("https://fake.example/s/waits");
        Rig r;
        r.resolver.quotaUrls = {waits};
        QVERIFY(net.start(r));
        r.join->setRelookMsForTests(1000);
        r.prefs.findOnEd3k = false;
        const auto config = [&r] { r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming"))); };
        config();
        QVERIFY(net.join(r));
        QVERIFY(net.publish(dead, r.resolver.data) && net.publish(waits, r.resolver.data));
        QSet<int> seen;
        QObject::connect(r.join.get(), &Ed3kHosterJoin::itemChanged, r.join.get(), [&](quint32 id) { seen.insert(int(r.state(id))); });
        const auto w = r.join->addLinks(waits);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(w[0]), S::Waiting, 20000);
        r.resolver.openGone = true;
        const auto d = r.join->addLinks(dead);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(d[0]), S::Gone, 20000);
        QTest::qWait(5000);
        QCOMPARE(r.state(d[0]), S::Gone);
        QVERIFY(r.join->item(w[0])->rootHex.isEmpty());
        QVERIFY(!seen.contains(int(S::Looking)));

        r.prefs.findOnEd3k = true;
        config();
        const qint64 until = r.join->item(w[0])->waitUntil;
        const auto root = test::localHashOf(r.resolver.data).root;
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(d[0])->reason, Ed3kHosterJoin::Reason::Ed3kOnly, 25000);
        QTRY_VERIFY_WITH_TIMEOUT(!r.join->item(w[0])->rootHex.isEmpty(), 25000);
        QCOMPARE(rootOfHex(r.join->item(d[0])->rootHex), root);
        QCOMPARE(rootOfHex(r.join->item(w[0])->rootHex), root);
        QCOMPARE(r.state(w[0]), S::Waiting);
        QCOMPARE(r.join->item(w[0])->waitUntil, until);
        QVERIFY(!seen.contains(int(S::Looking)));   // done beside the item's state
        // ed3k users deliver it while the hoster makes it wait
        const QString path = r.tmp.filePath(QStringLiteral("copy.bin"));
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write(r.resolver.data) == r.resolver.data.size());
        f.close();
        const int opens = r.resolver.opens;
        test::LocalSharer sharer(net.keeper, net.dir.path());
        sharer.start();
        QVERIFY(sharer.shareFile(path, r.resolver.data));
        net.source(r, root);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(w[0]), S::Complete, 25000);
        QCOMPARE(r.resolver.opens, opens);
        sharer.stop();
    }

    /// a file ed3k delivered whole under a record's root, no byte from the link: one block of the
    /// link is compared first. Another file there: dropped, the link's own goes on
    void claim_wholeFromEd3kIsComparedWithTheLink_data()
    {
        QTest::addColumn<bool>("honest");
        QTest::addColumn<bool>("resumes");
        QTest::addColumn<bool>("sameSize");
        QTest::addColumn<bool>("timer");
        QTest::newRow("true claim") << true << true << true << false;
        QTest::newRow("true claim, no resume at the hoster") << true << false << true << false;
        QTest::newRow("false claim") << false << true << true << false;
        // was: completed unchecked
        QTest::newRow("false claim, another size") << false << true << false << false;
        // was: given up at the hoster's countdown, completed unchecked
        QTest::newRow("false claim, a countdown first") << false << true << true << true;
    }
    void claim_wholeFromEd3kIsComparedWithTheLink()
    {
        using S = Ed3kHosterJoin::State;
        QFETCH(bool, honest);
        QFETCH(bool, resumes);
        QFETCH(bool, sameSize);
        QFETCH(bool, timer);
        SameNet net;
        const QString url = QStringLiteral("https://fake.example/s/claimed");
        Rig r;
        r.resolver.openSteps = {QStringLiteral("wait")};
        r.resolver.holdAfterSteps = true;   // the hoster never gets to the bytes
        r.resolver.refuseResume = !resumes;
        QVERIFY(net.start(r));
        QVERIFY(net.join(r));
        QByteArray told = r.resolver.data;
        if (!honest)
            for (char& c : told)
                c = char(c ^ 0x5a);
        if (!sameSize)
            told.chop(told.size() / 3);
        QVERIFY(net.publish(url, told));
        const auto root = test::localHashOf(told).root;
        const auto ids = r.join->addLinks(url);
        QTRY_COMPARE_WITH_TIMEOUT(r.resolver.opens, 1, 25000);
        QCOMPARE(rootOfHex(r.join->item(ids[0])->rootHex), root);

        const QString path = r.tmp.filePath(QStringLiteral("copy.bin"));
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write(told) == told.size());
        f.close();
        r.resolver.holdAfterSteps = false;
        r.resolver.timerS = timer ? 1 : 0;
        test::LocalSharer sharer(net.keeper, net.dir.path());
        sharer.start();
        QVERIFY(sharer.shareFile(path, told));
        net.source(r, root);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), S::Complete, 40000);
        QCOMPARE(r.resolver.opens, honest ? 2 : 3);   // the sample; then the link itself
        QFile done(r.join->item(ids[0])->file);
        QVERIFY(done.open(QIODevice::ReadOnly));
        QCOMPARE(done.readAll(), r.resolver.data);
        sharer.stop();
    }

    /// the link is gone or no plugin takes it: on from ed3k users alone, whole from a copy here
    void folderList_deadLinkGoesOnInEd3k()
    {
        for (const bool plugin : {true, false}) {
            Rig r;
            r.resolver.openGone = true;
            if (!plugin)
                r.resolver.hosts.clear();
            QVERIFY(r.start(true));
            const QByteArray data = r.resolver.data;
            const auto h = test::localHashOf(data);
            r.join->setKnownFiles([&](const QString&) { return std::optional(Ed3kHosterJoin::KnownFile{h.root, h.size, QStringLiteral("listed.bin"), {::ed3k::Key32{7}}, true}); }, {});
            const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/1"));
            QCOMPARE(ids.size(), 1);
            QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::Ed3kOnly, 20000);
            QCOMPARE(r.state(ids[0]), Ed3kHosterJoin::State::Downloading);
            QTest::qWait(1500);   // the tick leaves it alone
            QCOMPARE(r.state(ids[0]), Ed3kHosterJoin::State::Downloading);

            const QString path = r.tmp.filePath(QStringLiteral("copy.bin"));
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly) && f.write(data) == data.size());
            f.close();
            test::LocalSharer local(r.session, r.tmp.path());
            local.start();
            QVERIFY(local.shareFile(path, data));
            r.join->pause(ids[0]);
            r.join->resume(ids[0]);
            QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
            QVERIFY(r.join->sharedLinks(ids[0]).isEmpty());   // nothing vouched, no record of the link
        }
    }

    /// the ed3k network never finds a peer: no ALIAS lookup, straight to the hoster (#88)
    void noPeers_skipsLookupAndCompletes()
    {
        Rig r;
        QVERIFY(r.start(true));
        QCOMPARE(r.session.contactCount(), std::uint64_t{0});
        QSet<int> seen;
        QObject::connect(r.join.get(), &Ed3kHosterJoin::itemChanged, r.join.get(),
                         [&](quint32 id) { seen.insert(int(r.state(id))); });
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/np"));
        QCOMPARE(ids.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QVERIFY(!seen.contains(int(Ed3kHosterJoin::State::Looking)));
        QVERIFY(!r.join->item(ids[0])->rootHex.isEmpty());
    }

    /// #202: a plain web link keeps its site as host, skips the lookup, is never vouched for
    void generic_downloadsNotPublished()
    {
        Rig r;
        r.resolver.genericHosts = {QStringLiteral("www.web.example")};
        QVERIFY(r.start(true));
        QSet<int> seen;
        QObject::connect(r.join.get(), &Ed3kHosterJoin::itemChanged, r.join.get(),
                         [&](quint32 id) { seen.insert(int(r.state(id))); });
        const auto ids = r.join->addLinks(QStringLiteral("https://www.web.example/books/a.epub?token=secret"));
        QCOMPARE(ids.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QVERIFY(!seen.contains(int(Ed3kHosterJoin::State::Looking)));
        const auto item = *r.join->item(ids[0]);
        QVERIFY(item.generic);
        QCOMPARE(item.host, QStringLiteral("www.web.example"));
        QVERIFY(!item.rootHex.isEmpty());   // the file itself is shared
        QVERIFY(r.join->sharedLinks(ids[0]).isEmpty());
        QVERIFY(r.restart());
        QVERIFY(r.join->item(ids[0])->generic);
        QVERIFY(r.join->sharedLinks(ids[0]).isEmpty());
    }

    /// #202: the sidecar refused a non-public address: Failed, not retried
    void generic_privateAddressFails()
    {
        Rig r;
        const QString u = QStringLiteral("http://intranet.example/x.zip");
        r.resolver.genericHosts = {QStringLiteral("intranet.example")};
        r.resolver.privateUrls = {u};
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(u);
        QCOMPARE(ids.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Failed, 60000);
        QCOMPARE(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::PrivateAddress);
        QCOMPARE(r.join->item(ids[0])->reasonArg, QStringLiteral("intranet.example"));
        QTest::qWait(1500);
        QCOMPARE(r.resolver.opens, 1);
    }

    /// §3: no puzzle, timer or account without the user's switch: nothing is opened
    void switchedOff_needsUser()
    {
        Rig r;
        QVERIFY(r.start(false));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/2"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::NeedsUser, 10000);
        QCOMPARE(r.resolver.opens, 0);
        // switched on: it goes on by itself
        r.prefs.enabled = true;
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
    }

    /// resolver not ready yet (Java still probed): the item goes on once it is, also after a restart
    /// the resolver's step before bytes flow shows as the reason of Downloading
    void status_stepShownWhileDownloading()
    {
        Rig r;
        r.resolver.openSteps = {QStringLiteral("link"), QStringLiteral("puzzle")};
        r.resolver.holdAfterSteps = true;
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/st"));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->reasonArg, QStringLiteral("puzzle"), 60000);
        QCOMPARE(r.state(ids[0]), Ed3kHosterJoin::State::Downloading);
        QCOMPARE(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::HosterStep);
    }

    /// "transfer" clears the step; the download completes
    void status_transferClearsStep()
    {
        Rig r;
        r.resolver.openSteps = {QStringLiteral("hoster"), QStringLiteral("transfer")};
        QVERIFY(r.start(true));
        QStringList steps;
        QObject::connect(r.join.get(), &Ed3kHosterJoin::itemChanged, r.join.get(), [&](quint32 id) {
            if (const auto it = r.join->item(id); it && it->reason == Ed3kHosterJoin::Reason::HosterStep)
                steps << it->reasonArg;
        });
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/tr"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QVERIFY(steps.contains(QStringLiteral("hoster")));
        QCOMPARE(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::None);
    }

    void resolverNotReady_retriedWhenReady()
    {
        Rig r;
        r.resolver.ready = false;
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/nr"));
        QCOMPARE(r.state(ids[0]), Ed3kHosterJoin::State::NoResolver);
        QCOMPARE(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::ResolverNotReady);
        // a signal while still not ready changes nothing
        r.resolver.setReady(false);
        QCOMPARE(r.state(ids[0]), Ed3kHosterJoin::State::NoResolver);
        r.resolver.setReady(true);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
    }

    /// saved as not ready, the resolver ready by the next start: start() takes it up
    void resolverNotReady_retriedOnStart()
    {
        Rig r;
        r.resolver.ready = false;
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/nr2"));
        QCOMPARE(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::ResolverNotReady);
        r.join->stop();
        r.resolver.ready = true;   // no signal: ready before the join starts
        r.join->start();
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
    }

    void unknownHoster_noResolver()
    {
        Rig r;
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://other.example/f/3"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::NoResolver, 10000);
    }

    void removedFile_gone()
    {
        Rig r;
        r.resolver.gone = true;
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/4"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Gone, 30000);
        QCOMPARE(r.resolver.opens, 0);
    }

    /// items survive a restart; an unfinished one starts again
    void items_savedAndLoaded()
    {
        Rig r;
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/5"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        r.join->stop();
        Ed3kHosterJoin again(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        QCOMPARE(again.items().size(), 1);
        QCOMPARE(again.items().first().state, Ed3kHosterJoin::State::Complete);
        QCOMPARE(again.items().first().url, QStringLiteral("https://fake.example/f/5"));
    }

    /// removed from the list, its file left in incoming: out of every list, its links still
    /// published (over a restart too); added again it is back, complete; its file gone, the
    /// links are withdrawn and the item dropped
    void removedComplete_keepsItsLinksPublished()
    {
        Rig r;
        const QString url = QStringLiteral("https://fake.example/f/kept");
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(url);
        QCOMPARE(ids.size(), 1);
        const quint32 id = ids[0];
        QTRY_COMPARE_WITH_TIMEOUT(r.state(id), Ed3kHosterJoin::State::Complete, 60000);
        QTRY_VERIFY(!r.join->sharedLinks(id).isEmpty());
        const QString file = r.join->item(id)->file;
        QSignalSpy removed(r.join.get(), &Ed3kHosterJoin::itemRemoved);

        r.join->remove(id, false);
        QCOMPARE(removed.count(), 1);
        QVERIFY(!r.join->item(id));
        QVERIFY(r.join->items().isEmpty());
        QVERIFY(QFileInfo::exists(file));
        QCOMPARE(r.join->sharedLinks(id).size(), 1);
        QVERIFY(!r.join->sharedLinks(id).first().offline);

        QVERIFY(r.restart());
        QVERIFY(r.join->items().isEmpty());
        QCOMPARE(r.join->sharedLinks(id).size(), 1);
        QVERIFY(!r.join->sharedLinks(id).first().offline);

        QCOMPARE(r.join->addLinks(url), QList<quint32>{id});
        QCOMPARE(r.state(id), Ed3kHosterJoin::State::Complete);
        QCOMPARE(r.join->items().size(), 1);
        r.join->remove(id, false);

        QVERIFY(QFile::remove(file));
        QVERIFY(r.restart());
        QTRY_VERIFY_WITH_TIMEOUT(r.join->sharedLinks(id).isEmpty(), 10000);
        QVERIFY(r.join->items().isEmpty());
    }

    /// #307: removed links, complete or not, are remembered over a restart while "remember
    /// cancelled downloads" (off forgets); added again, they are no longer removed
    void removedLinks_remembered()
    {
        const bool keepCancelled = thePrefs.rememberCancelledFiles();
        const bool keepDownloaded = thePrefs.rememberDownloadedFiles();
        thePrefs.setRememberCancelledFiles(true);
        thePrefs.setRememberDownloadedFiles(true);
        Rig r;
        QVERIFY(r.start(true));
        const QString unfinished = QStringLiteral("https://fake.example/f/cancel");
        const QString done = QStringLiteral("https://fake.example/f/done");
        QVERIFY(!r.join->wasRemoved(unfinished));
        const auto a = r.join->addLinks(unfinished);
        r.join->remove(a[0], false);
        QVERIFY(r.join->wasRemoved(unfinished));
        const auto b = r.join->addLinks(done);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(b[0]), Ed3kHosterJoin::State::Complete, 60000);
        r.join->remove(b[0], true);

        QVERIFY(r.restart());
        QVERIFY(r.join->wasRemoved(unfinished));
        QVERIFY(r.join->wasRemoved(done));
        QVERIFY(!r.join->wasRemoved(QStringLiteral("https://fake.example/f/other")));
        thePrefs.setRememberDownloadedFiles(false);   // not the governing pref
        QVERIFY(r.join->wasRemoved(done));
        thePrefs.setRememberDownloadedFiles(true);
        thePrefs.setRememberCancelledFiles(false);
        QVERIFY(!r.join->wasRemoved(unfinished));
        QVERIFY(!r.join->wasRemoved(done));
        thePrefs.setRememberCancelledFiles(true);

        r.join->addLinks(done);
        QVERIFY(!r.join->wasRemoved(done));
        QVERIFY(r.restart());
        QVERIFY(!r.join->wasRemoved(done));
        QVERIFY(r.join->wasRemoved(unfinished));
        thePrefs.setRememberCancelledFiles(keepCancelled);
        thePrefs.setRememberDownloadedFiles(keepDownloaded);
    }

    /// #308: links of an enodemeta release (web set, container) carry it: the release reads
    /// downloading, then complete, then remembered once removed, over a restart
    void metaRelease_marksSearchRows()
    {
        const bool keepCancelled = thePrefs.rememberCancelledFiles();
        thePrefs.setRememberCancelledFiles(true);
        Rig r;
        QVERIFY(r.start(true));
        const QString release = QStringLiteral("0123456789ABCDEF0123");
        const QString done = QStringLiteral("https://fake.example/f/release-done");
        const QString other = QStringLiteral("https://fake.example/f/release-other");
        r.join->noteMetaRelease({done}, release);
        QVERIFY(r.join->metaReleaseKnownTypes().isEmpty());   // noted, not added
        const auto a = r.join->addLinks(done);
        const auto b = r.join->addLinks(other);   // no release
        QCOMPARE(r.join->metaReleaseKnownTypes().value(release), 2);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(a[0]), Ed3kHosterJoin::State::Complete, 60000);
        QCOMPARE(r.join->metaReleaseKnownTypes().value(release), 3);
        QCOMPARE(r.join->metaReleaseKnownTypes().size(), 1);

        QVERIFY(r.restart());   // saved with the item
        QCOMPARE(r.join->metaReleaseKnownTypes().value(release), 3);
        QCOMPARE(r.join->removedMetaReleaseKnownType(release), 0);
        r.join->remove(a[0], true);
        r.join->remove(b[0], false);
        QVERIFY(r.join->metaReleaseKnownTypes().isEmpty());
        QCOMPARE(r.join->removedMetaReleaseKnownType(release), 3);
        QVERIFY(r.restart());
        QCOMPARE(r.join->removedMetaReleaseKnownType(release), 3);
        QCOMPARE(r.join->removedMetaReleaseKnownType(QStringLiteral("FFFFFFFFFFFFFFFFFFFF")), 0);
        thePrefs.setRememberCancelledFiles(keepCancelled);
    }

    /// Add paused: the item waits as Paused, Resume downloads it
    void addPaused_waitsForResume()
    {
        Rig r;
        QVERIFY(r.start(true));
        const auto a = r.join->addMirrored({{QStringLiteral("https://fake.example/z/1")}}, {}, 0, {}, {}, true);
        QCOMPARE(a.size(), 1);
        QCOMPARE(r.state(a[0]), Ed3kHosterJoin::State::Paused);
        QTest::qWait(300);
        QCOMPARE(r.state(a[0]), Ed3kHosterJoin::State::Paused);
        r.join->resume(a[0]);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(a[0]), Ed3kHosterJoin::State::Complete, 60000);
    }

    /// a folder link in a package: its links take its place there, with its priority, "Find links on
    /// ed3k" and passwords; the folder is no removal of the user's
    void folder_replacedInItsPackage()
    {
        Rig r;
        QVERIFY(r.start(true));
        const QString folder = QStringLiteral("https://fake.example/users/x/1/Pack");
        const auto file = [](int i) { return QStringLiteral("https://fake.example/d/%1").arg(i); };
        QList<ResolverLink> links;
        for (int i = 0; i < 3; ++i) {
            links.append({file(i), QStringLiteral("f%1.bin").arg(i), {}, 1});
            links.last().package = QStringLiteral("Named by the plugin");
        }
        links.append({folder, {}, {}, 0});   // itself: skipped
        r.resolver.folders[folder] = links;
        const auto ids = r.join->addMirrored({{folder}}, QStringLiteral("Mega"), 0, {QStringLiteral("pw")});
        QCOMPARE(ids.size(), 1);
        const quint32 pkg = r.join->item(ids[0])->packageId;
        r.join->setPriority(ids[0], 2);
        r.join->setFind(ids[0], -1);

        QTRY_VERIFY_WITH_TIMEOUT(!r.join->item(ids[0]), 20000);
        QCOMPARE(r.resolver.expanded, QStringList{folder});
        const auto items = r.join->items();
        QCOMPARE(items.size(), 3);
        for (const auto& it : items) {
            QVERIFY(it.url.startsWith(QStringLiteral("https://fake.example/d/")));
            QCOMPARE(it.packageId, pkg);
            QCOMPARE(it.package, QStringLiteral("Mega"));
            QCOMPARE(it.priority, 2);
            QCOMPARE(it.find, -1);
            QCOMPARE(it.passwords, QStringList{QStringLiteral("pw")});
        }
        QVERIFY(!r.join->wasRemoved(folder));
        for (const auto& it : items)
            QTRY_COMPARE_WITH_TIMEOUT(r.state(it.id), Ed3kHosterJoin::State::Complete, 60000);
    }

    /// no package: the plugin's names, else the folder's; a folder in a folder opens too, two
    /// naming each other end
    void folder_packagesAndNesting()
    {
        Rig r;
        QVERIFY(r.start(true));
        const QString folder = QStringLiteral("https://fake.example/u/Outer");
        const QString inner = QStringLiteral("https://fake.example/u/Inner");
        ResolverLink a{QStringLiteral("https://fake.example/d/a"), QStringLiteral("a"), {}, 1};
        a.package = QStringLiteral("Title");
        r.resolver.folders[folder] = {a, {QStringLiteral("https://fake.example/d/b"), QStringLiteral("b"), {}, 1}, {inner, {}, {}, 0}};
        r.resolver.folders[inner] = {{QStringLiteral("https://fake.example/d/c"), QStringLiteral("c"), {}, 1}};
        QCOMPARE(r.join->addLinks(folder).size(), 1);
        const auto packageOf = [&](const QString& url) {
            for (const auto& it : r.join->items())
                if (it.url == url)
                    return it.package;
            return QString();
        };
        QTRY_COMPARE_WITH_TIMEOUT(packageOf(QStringLiteral("https://fake.example/d/c")), QStringLiteral("Outer"), 20000);
        QCOMPARE(packageOf(QStringLiteral("https://fake.example/d/a")), QStringLiteral("Title"));
        QCOMPARE(packageOf(QStringLiteral("https://fake.example/d/b")), QStringLiteral("Outer"));
        QCOMPARE(r.join->items().size(), 3);

        const QString x = QStringLiteral("https://fake.example/u/x");
        const QString y = QStringLiteral("https://fake.example/u/y");
        r.resolver.folders[x] = {{y, {}, {}, 0}};
        r.resolver.folders[y] = {{x, {}, {}, 0}};
        QCOMPARE(r.join->addLinks(x).size(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(r.join->items(), [](const auto& it) {
            return it.state == Ed3kHosterJoin::State::Complete && it.reason == Ed3kHosterJoin::Reason::Folder;
        }), 30000);
    }

    /// a full list keeps the folder, Retry (after a restart too) puts its links in; an empty
    /// folder is gone
    void folder_keptWhenFullThenRetried()
    {
        Rig r;
        r.prefs.maxItems = 2;
        QVERIFY(r.start(true));
        const QString folder = QStringLiteral("https://fake.example/u/Full");
        r.resolver.folders[folder] = {{QStringLiteral("https://fake.example/d/1"), QStringLiteral("1"), {}, 1},
                                      {QStringLiteral("https://fake.example/d/2"), QStringLiteral("2"), {}, 1}};
        const auto ids = r.join->addLinks(folder, QStringLiteral("P"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 20000);
        QCOMPARE(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::Folder);
        QCOMPARE(r.join->item(ids[0])->reasonArg, QStringLiteral("2"));
        QCOMPARE(r.join->items().size(), 2);
        const quint32 pkg = r.join->item(ids[0])->packageId;

        r.prefs.maxItems = 100;
        QVERIFY(r.restart());
        QTRY_VERIFY(!r.join->isStarting());
        QVERIFY(r.join->item(ids[0]));
        r.join->retry(ids[0]);
        QTRY_VERIFY_WITH_TIMEOUT(!r.join->item(ids[0]), 20000);
        const auto items = r.join->items();
        QCOMPARE(items.size(), 2);
        for (const auto& it : items)
            QCOMPARE(it.packageId, pkg);

        const QString empty = QStringLiteral("https://fake.example/u/Empty");
        r.resolver.folders[empty] = {};
        const auto gone = r.join->addLinks(empty);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(gone[0]), Ed3kHosterJoin::State::Gone, 20000);
    }

    /// a package: one id and name for its items, its own folder under incoming, kept over a
    /// restart; joining by id, never nested; the folder goes with its last file
    void packages_groupAndFolder()
    {
        Rig r;
        QVERIFY(r.start(true));
        const auto a = r.join->addLinks(QStringLiteral("https://fake.example/p/1"), QStringLiteral("Pack/One"));
        QCOMPARE(a.size(), 1);
        const quint32 pkg = r.join->item(a[0])->packageId;
        QVERIFY(pkg != 0);
        QCOMPARE(r.join->item(a[0])->package, QStringLiteral("Pack_One"));   // a folder name, not a path

        // by id: the same package
        const auto b = r.join->addMirrored({{QStringLiteral("https://fake.example/p/2")}}, {}, pkg);
        QCOMPARE(r.join->item(b[0])->packageId, pkg);
        QCOMPARE(r.join->item(b[0])->package, QStringLiteral("Pack_One"));
        // the same name again is a new package; no name is none
        const auto c = r.join->addMirrored({{QStringLiteral("https://fake.example/p/3")}}, QStringLiteral("Pack/One"));
        QVERIFY(r.join->item(c[0])->packageId != pkg);
        const auto d = r.join->addLinks(QStringLiteral("https://fake.example/p/4"));
        QCOMPARE(r.join->item(d[0])->packageId, quint32(0));
        QVERIFY(r.join->item(d[0])->package.isEmpty());

        QTRY_COMPARE_WITH_TIMEOUT(r.state(a[0]), Ed3kHosterJoin::State::Complete, 60000);
        const QString incoming = r.tmp.filePath(QStringLiteral("incoming"));
        const QString file = r.join->item(a[0])->file;
        QCOMPARE(QFileInfo(file).absolutePath(), QDir(incoming).filePath(QStringLiteral("Pack_One")));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(d[0]), Ed3kHosterJoin::State::Complete, 60000);
        QCOMPARE(QFileInfo(r.join->item(d[0])->file).absolutePath(), QDir(incoming).absolutePath());

        // kept over a restart; a new package after it gets a fresh id
        const quint32 pkgC = r.join->item(c[0])->packageId;
        QVERIFY(r.restart());
        QCOMPARE(r.join->item(a[0])->packageId, pkg);
        QCOMPARE(r.join->item(b[0])->package, QStringLiteral("Pack_One"));
        QCOMPARE(r.join->item(d[0])->packageId, quint32(0));
        const auto e = r.join->addLinks(QStringLiteral("https://fake.example/p/5"), QStringLiteral("Next"));
        QVERIFY(r.join->item(e[0])->packageId > std::max(pkg, pkgC));

        // the folder goes with its last file, not before (c: another package, the same name)
        QTRY_COMPARE_WITH_TIMEOUT(r.state(b[0]), Ed3kHosterJoin::State::Complete, 60000);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(c[0]), Ed3kHosterJoin::State::Complete, 60000);
        QCOMPARE(QFileInfo(r.join->item(c[0])->file).absolutePath(), QDir(incoming).filePath(QStringLiteral("Pack_One")));
        r.join->remove(a[0], true);
        r.join->remove(c[0], true);
        QVERIFY(QFileInfo::exists(QDir(incoming).filePath(QStringLiteral("Pack_One"))));
        r.join->remove(b[0], true);
        // removed on the writer thread
        QTRY_VERIFY(!QFileInfo::exists(QDir(incoming).filePath(QStringLiteral("Pack_One"))));
    }

    /// Add Links "Download to": the file lands there (its package folder in it) and is handed to
    /// sharing; kept over a restart; joining a package takes its folder; incoming or a
    /// relative path: incoming
    void destDir_landsAndShares()
    {
        Rig r;
        QVERIFY(r.start(true));
        QStringList shared;
        r.join->setPublishedHook([&shared](const QStringList& f) { shared << f; });
        const QString other = r.tmp.filePath(QStringLiteral("elsewhere"));
        const QString incoming = r.tmp.filePath(QStringLiteral("incoming"));
        const auto a = r.join->addMirrored({{QStringLiteral("https://fake.example/d/1")}}, QStringLiteral("Pk"), 0, {},
                                           {}, false, other);
        const auto b = r.join->addMirrored({{QStringLiteral("https://fake.example/d/2")}}, {},
                                           r.join->item(a[0])->packageId);
        const auto c = r.join->addMirrored({{QStringLiteral("https://fake.example/d/3")}}, {}, 0, {}, {}, false, other);
        const auto d = r.join->addMirrored({{QStringLiteral("https://fake.example/d/4")}}, {}, 0, {}, {}, false,
                                           QStringLiteral("relative/dir"));
        const auto e = r.join->addMirrored({{QStringLiteral("https://fake.example/d/5")}}, {}, 0, {}, {}, false,
                                           incoming);
        QCOMPARE(r.join->item(b[0])->destDir, QDir::cleanPath(other));
        QVERIFY(r.join->item(d[0])->destDir.isEmpty());
        QVERIFY(r.join->item(e[0])->destDir.isEmpty());
        for (const quint32 id : {a[0], b[0], c[0], d[0], e[0]})
            QTRY_COMPARE_WITH_TIMEOUT(r.state(id), Ed3kHosterJoin::State::Complete, 60000);
        const QString inPkg = QDir(other).filePath(QStringLiteral("Pk"));
        QCOMPARE(QFileInfo(r.join->item(a[0])->file).absolutePath(), inPkg);
        QCOMPARE(QFileInfo(r.join->item(b[0])->file).absolutePath(), inPkg);
        QCOMPARE(QFileInfo(r.join->item(c[0])->file).absolutePath(), QDir(other).absolutePath());
        QCOMPARE(QFileInfo(r.join->item(d[0])->file).absolutePath(), QDir(incoming).absolutePath());
        QVERIFY(shared.contains(r.join->item(a[0])->file));
        QVERIFY(shared.contains(r.join->item(c[0])->file));

        QVERIFY(r.restart());
        QCOMPARE(r.join->item(a[0])->destDir, QDir::cleanPath(other));
        // the package folder goes with its last file, in its own place
        r.join->remove(a[0], true);
        r.join->remove(b[0], true);
        QTRY_VERIFY(!QFileInfo::exists(inPkg));   // removed on the writer thread
    }

    /// an archive waits in Temp, what it holds goes to incoming/<package>/ and is handed to
    /// sharing; the archive stays unless deleteArchives
    void extract_packageArchiveIntoIncoming()
    {
        Rig r;
        const QString zip = r.tmp.filePath(QStringLiteral("src.zip"));
        QVERIFY(writeZip(zip, {{QStringLiteral("a.txt"), QByteArray("alpha")},
                               {QStringLiteral("sub/b.bin"), content(300 * 1024)}}));
        QFile zf(zip);
        QVERIFY(zf.open(QIODevice::ReadOnly));
        r.resolver.data = zf.readAll();
        r.resolver.fileName = QStringLiteral("release.zip");
        QVERIFY(r.start(true));
        QStringList shared;
        r.join->setPublishedHook([&shared](const QStringList& f) { shared << f; });
        QSignalSpy finished(r.join.get(), &Ed3kHosterJoin::downloadFinished);
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/z/1"), QStringLiteral("Rel"));
        QCOMPARE(ids.size(), 1);
        QVERIFY(r.join->setCategory(ids[0], 3));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::Unpacked, 60000);
        const QString dest = QDir(r.tmp.filePath(QStringLiteral("incoming"))).filePath(QStringLiteral("Rel"));
        QCOMPARE(r.join->item(ids[0])->reasonArg, dest);
        QFile a(QDir(dest).filePath(QStringLiteral("a.txt")));
        QVERIFY(a.open(QIODevice::ReadOnly));
        QCOMPARE(a.readAll(), QByteArray("alpha"));
        QVERIFY(QFileInfo::exists(QDir(dest).filePath(QStringLiteral("sub/b.bin"))));
        QVERIFY(!QFileInfo::exists(QDir(dest).filePath(QStringLiteral("release.zip"))));   // no archive in incoming
        QCOMPARE(shared.size(), 2);
        // done once, with what it holds, not with the archive
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.first().at(0).toUInt(), ids[0]);
        QCOMPARE(finished.first().at(1).toStringList().size(), 2);
        r.join->remapCategories({{3u, 2u}});
        // kept in Temp
        const QString kept = r.join->item(ids[0])->file;
        QVERIFY(kept.startsWith(r.tmp.filePath(QStringLiteral("temp"))));
        QVERIFY(QFileInfo::exists(kept));
        QVERIFY(!QFileInfo::exists(QDir(QFileInfo(kept).absolutePath()).filePath(QStringLiteral(".unpack"))));
        // a restart keeps the verdict
        QVERIFY(r.restart());
        QCOMPARE(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::Unpacked);
        QCOMPARE(r.join->item(ids[0])->category, 2);
    }

    /// an archive waiting for its set on an unplugged disk is not given up: it waits for the
    /// disk, the other volume's item is taken up again, then it unpacks
    void storage_waitingArchiveKept()
    {
        Rig r;
        const QString zip = r.tmp.filePath(QStringLiteral("src.zip"));
        QVERIFY(writeZip(zip, {{QStringLiteral("k.txt"), QByteArray("kept")}}));
        QFile zf(zip);
        QVERIFY(zf.open(QIODevice::ReadOnly));
        r.resolver.data = zf.readAll();
        r.resolver.fileName = QStringLiteral("set.zip");
        const QString stuck = QStringLiteral("https://fake.example/z/k2");
        r.resolver.quotaUrls = {stuck};   // the other volume: an hour's wait
        QVERIFY(r.start(true));
        const auto a = r.join->addLinks(QStringLiteral("https://fake.example/z/k1"), QStringLiteral("KPack"));
        QCOMPARE(a.size(), 1);
        QCOMPARE(r.join->addLinks(stuck, {}, r.join->item(a[0])->packageId).size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(a[0])->reason, Ed3kHosterJoin::Reason::UnpackWaiting, 60000);

        const QString temp = r.tmp.filePath(QStringLiteral("temp"));
        const QString off = r.tmp.filePath(QStringLiteral("unplugged"));
        r.join->stop();
        eMule::BackgroundFileWriter::instance().flush();
        QVERIFY(QDir().rename(temp, off));
        QVERIFY(r.restart());
        r.join->setStorageCheckMsForTests(0);
        QCOMPARE(r.join->items().size(), 1);   // the other one's .met is on that disk
        QTRY_VERIFY_WITH_TIMEOUT(!r.join->item(a[0])->missing.isEmpty(), 10000);
        QTest::qWait(2500);   // ticks: was "the archive is gone"
        QCOMPARE(r.join->item(a[0])->reason, Ed3kHosterJoin::Reason::UnpackWaiting);

        QDir(temp).removeRecursively();
        QVERIFY(QDir().rename(off, temp));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->items().size(), 2, 10000);
        QVERIFY(r.join->item(a[0])->missing.isEmpty());
        QCOMPARE(r.join->item(a[0])->reason, Ed3kHosterJoin::Reason::UnpackWaiting);
        for (const auto& it : r.join->items())
            if (it.id != a[0])
                r.join->remove(it.id, true);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(a[0])->reason, Ed3kHosterJoin::Reason::Unpacked, 60000);
    }

    /// "Move to" of an archive waiting for its set: no refusal, it unpacks into the new folder
    /// (same disk: the archive stays where it waits)
    void extract_waitingArchiveMoveTo()
    {
        Rig r;
        const QString zip = r.tmp.filePath(QStringLiteral("src.zip"));
        QVERIFY(writeZip(zip, {{QStringLiteral("w.txt"), QByteArray("waited")}}));
        QFile zf(zip);
        QVERIFY(zf.open(QIODevice::ReadOnly));
        r.resolver.data = zf.readAll();
        r.resolver.fileName = QStringLiteral("set.zip");
        const QString stuck = QStringLiteral("https://fake.example/z/w2");
        r.resolver.quotaUrls = {stuck};   // the other volume of the set: an hour's wait
        QVERIFY(r.start(true));
        const auto a = r.join->addLinks(QStringLiteral("https://fake.example/z/w1"), QStringLiteral("WPack"));
        QCOMPARE(a.size(), 1);
        const auto b = r.join->addLinks(stuck, {}, r.join->item(a[0])->packageId);
        QCOMPARE(b.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(a[0])->reason, Ed3kHosterJoin::Reason::UnpackWaiting, 60000);
        const QString kept = r.join->item(a[0])->file;

        const QString dest = r.tmp.filePath(QStringLiteral("disk2"));
        QString folder = QStringLiteral("unset");
        QCOMPARE(r.join->moveTo(a[0], r.tmp.filePath(QStringLiteral("temp")), &folder, dest), QString());
        QVERIFY(folder.isEmpty());   // same disk: no temp dir adopted
        QCOMPARE(r.join->item(a[0])->destDir, QDir::cleanPath(dest));
        QCOMPARE(r.join->item(a[0])->file, kept);
        QCOMPARE(r.join->item(a[0])->reason, Ed3kHosterJoin::Reason::UnpackWaiting);

        // the set whole: unpacked into the chosen folder
        r.join->remove(b[0], true);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(a[0])->reason, Ed3kHosterJoin::Reason::Unpacked, 60000);
        const QString out = QDir(dest).filePath(QStringLiteral("WPack/w.txt"));
        QFile f(out);
        QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(out));
        QCOMPARE(f.readAll(), QByteArray("waited"));
    }

    void extract_deleteArchivesAfterwards()
    {
        Rig r;
        const QString zip = r.tmp.filePath(QStringLiteral("src.zip"));
        QVERIFY(writeZip(zip, {{QStringLiteral("only.txt"), QByteArray("x")}}));
        QFile zf(zip);
        QVERIFY(zf.open(QIODevice::ReadOnly));
        r.resolver.data = zf.readAll();
        r.resolver.fileName = QStringLiteral("one.zip");
        r.prefs.deleteArchives = true;
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/z/2"));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::Unpacked, 60000);
        QVERIFY(QFileInfo::exists(QDir(r.tmp.filePath(QStringLiteral("incoming"))).filePath(QStringLiteral("only.txt"))));
        QVERIFY(!QFileInfo::exists(r.join->item(ids[0])->file));
    }

    /// alias.md §3 "Deleted file": the volume deleted after unpacking keeps its link's ALIAS
    /// record out without the file (no SOURCE), over a restart and once removed from the list;
    /// a recheck finding the link gone ends it and drops the item
    void extract_deletedVolumeKeepsItsLinkPublished()
    {
        Rig r;
        const QString zip = r.tmp.filePath(QStringLiteral("src.zip"));
        QVERIFY(writeZip(zip, {{QStringLiteral("only.txt"), QByteArray("x")}}));
        QFile zf(zip);
        QVERIFY(zf.open(QIODevice::ReadOnly));
        r.resolver.data = zf.readAll();
        r.resolver.fileName = QStringLiteral("one.zip");
        r.prefs.deleteArchives = true;
        QVERIFY(r.start(true));
        const QString url = QStringLiteral("https://fake.example/z/3");
        const auto ids = r.join->addLinks(url);
        QCOMPARE(ids.size(), 1);
        const quint32 id = ids[0];
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(id)->reason, Ed3kHosterJoin::Reason::Unpacked, 60000);
        QVERIFY(!QFileInfo::exists(r.join->item(id)->file));
        QCOMPARE(r.join->deletedCount(), std::size_t(1));

        // a restart: the file is gone, its link published all the same
        QVERIFY(r.restart());
        QCOMPARE(r.join->deletedCount(), std::size_t(1));
        QTRY_VERIFY_WITH_TIMEOUT(r.join->sharedLinks(id).value(0).aliasOut, 10000);
        // removed from the list: hidden, kept
        r.join->remove(id, false);
        QVERIFY(!r.join->item(id));
        QVERIFY(r.join->sharedLinks(id).value(0).aliasOut);
        QVERIFY(r.restart());
        QVERIFY(r.join->items().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(r.join->sharedLinks(id).value(0).aliasOut, 10000);

        // the weekly recheck finds the link gone: ended, the hidden item dropped
        r.resolver.goneUrls << url;
        QVERIFY(r.restart(stale));
        QTRY_VERIFY_WITH_TIMEOUT(r.join->sharedLinks(id).isEmpty(), 20000);
        QCOMPARE(r.join->deletedCount(), std::size_t(0));
        QVERIFY(r.restart());
        QVERIFY(r.join->sharedLinks(id).isEmpty());
    }

    /// ed3k.deletedFileDays: 0 = no age limit, kept; < 0 = none: the deleted volume's link is withdrawn
    void extract_deletedVolumeEndsAfterItsDays()
    {
        Rig r;
        const QString zip = r.tmp.filePath(QStringLiteral("src.zip"));
        QVERIFY(writeZip(zip, {{QStringLiteral("only.txt"), QByteArray("y")}}));
        QFile zf(zip);
        QVERIFY(zf.open(QIODevice::ReadOnly));
        r.resolver.data = zf.readAll();
        r.resolver.fileName = QStringLiteral("two.zip");
        r.prefs.deleteArchives = true;
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/z/4"));
        QCOMPARE(ids.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::Unpacked, 60000);
        QCOMPARE(r.join->deletedCount(), std::size_t(1));
        QVERIFY(r.restart());
        QTRY_VERIFY_WITH_TIMEOUT(r.join->sharedLinks(ids[0]).value(0).aliasOut, 10000);
        r.join->setDeletedDays(0);
        QCOMPARE(r.join->deletedCount(), std::size_t(1));
        QVERIFY(r.join->sharedLinks(ids[0]).value(0).aliasOut);
        r.join->setDeletedDays(-1);
        QCOMPARE(r.join->deletedCount(), std::size_t(0));
        QVERIFY(!r.join->sharedLinks(ids[0]).value(0).aliasOut);
        // the item stays in the list (unpacked), its link not published again
        QVERIFY(r.restart());
        QVERIFY(r.join->item(ids[0]));
        QTest::qWait(500);
        QVERIFY(!r.join->sharedLinks(ids[0]).value(0).aliasOut);
    }

    /// alias.md §3: a deleted volume's link is asked at least weekly, also with recheckHours 0
    void extract_deletedVolumeRecheckedWeeklyAtZeroHours()
    {
        Rig r;
        const QString zip = r.tmp.filePath(QStringLiteral("src.zip"));
        QVERIFY(writeZip(zip, {{QStringLiteral("only.txt"), QByteArray("w")}}));
        QFile zf(zip);
        QVERIFY(zf.open(QIODevice::ReadOnly));
        r.resolver.data = zf.readAll();
        r.resolver.fileName = QStringLiteral("week.zip");
        r.prefs.deleteArchives = true;
        r.prefs.recheckHours = 0;
        QVERIFY(r.start(true));
        const QString url = QStringLiteral("https://fake.example/z/5");
        const auto ids = r.join->addLinks(url);
        QCOMPARE(ids.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::Unpacked, 60000);
        QCOMPARE(r.join->deletedCount(), std::size_t(1));
        // checked 100 h ago: within the week, not asked
        const int checks = r.resolver.checks;
        QVERIFY(r.restart(stale));
        QTest::qWait(1500);
        QCOMPARE(r.resolver.checks, checks);
        QCOMPARE(r.join->deletedCount(), std::size_t(1));
        // 8 days: asked though recheckHours is 0; the link is gone: the row ends
        r.resolver.goneUrls << url;
        QVERIFY(r.restart([](QJsonObject& l) {
            l[QStringLiteral("checkedAt")] = QDateTime::currentMSecsSinceEpoch() - 8LL * 24 * 3600 * 1000;
        }));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->deletedCount(), std::size_t(0), 20000);
        QVERIFY(r.resolver.checks > checks);
    }

    /// an encrypted zip: the package's passwords first (a container's); none opens it ->
    /// UnpackPassword; a typed one goes first in the package and the extraction runs again
    void extract_passwordFromPackageThenTyped()
    {
        const QString zipTool = QStandardPaths::findExecutable(QStringLiteral("zip"));
        const bool unpacker = std::ranges::any_of(std::array{"7zz", "7z", "unrar", "7za"}, [](const char* n) {
            return !QStandardPaths::findExecutable(QString::fromLatin1(n)).isEmpty();
        });
        if (zipTool.isEmpty() || !unpacker)
            QSKIP("needs zip and 7-Zip");
        Rig r;
        const QString src = r.tmp.filePath(QStringLiteral("enc"));
        QVERIFY(QDir().mkpath(src));
        QFile plain(QDir(src).filePath(QStringLiteral("secret.txt")));
        QVERIFY(plain.open(QIODevice::WriteOnly));
        plain.write("inside");
        plain.close();
        QProcess zip;
        zip.setWorkingDirectory(src);
        zip.start(zipTool, {QStringLiteral("-q"), QStringLiteral("-P"), QStringLiteral("right"),
                            QStringLiteral("enc.zip"), QStringLiteral("secret.txt")});
        QVERIFY(zip.waitForFinished(30000) && zip.exitCode() == 0);
        QFile zf(QDir(src).filePath(QStringLiteral("enc.zip")));
        QVERIFY(zf.open(QIODevice::ReadOnly));
        r.resolver.data = zf.readAll();
        r.resolver.fileName = QStringLiteral("enc.zip");
        QVERIFY(r.start(true));
        const QString incoming = r.tmp.filePath(QStringLiteral("incoming"));

        // the container's right one among others: no question
        const auto a = r.join->addMirrored({{QStringLiteral("https://fake.example/e/1")}}, QStringLiteral("A"), 0,
                                           {QStringLiteral("nope"), QStringLiteral("right")});
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(a[0])->reason, Ed3kHosterJoin::Reason::Unpacked, 60000);
        QVERIFY(QFileInfo::exists(QDir(incoming).filePath(QStringLiteral("A/secret.txt"))));
        QVERIFY(!r.join->setArchivePassword(a[0], QStringLiteral("right")));   // wants none

        // wrong ones only: it waits for the user
        const auto b = r.join->addMirrored({{QStringLiteral("https://fake.example/e/2")}}, QStringLiteral("B"), 0,
                                           {QStringLiteral("nope")});
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(b[0])->reason, Ed3kHosterJoin::Reason::UnpackPassword, 60000);
        QVERIFY(!r.join->setArchivePassword(b[0], QString()));
        QVERIFY(r.join->setArchivePassword(b[0], QStringLiteral("right")));
        QCOMPARE(r.join->item(b[0])->passwords, (QStringList{QStringLiteral("right"), QStringLiteral("nope")}));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(b[0])->reason, Ed3kHosterJoin::Reason::Unpacked, 60000);
        QFile out(QDir(incoming).filePath(QStringLiteral("B/secret.txt")));
        QVERIFY(out.open(QIODevice::ReadOnly));
        QCOMPARE(out.readAll(), QByteArray("inside"));
        // a wrong typed one asks again
        const auto c = r.join->addMirrored({{QStringLiteral("https://fake.example/e/3")}}, QStringLiteral("C"));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(c[0])->reason, Ed3kHosterJoin::Reason::UnpackPassword, 60000);
        QVERIFY(r.join->setArchivePassword(c[0], QStringLiteral("guess")));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(c[0])->reason, Ed3kHosterJoin::Reason::UnpackPassword, 60000);
    }

    /// extraction off: the archive goes to incoming as it is; a plain file is always shared
    void extract_offMovesArchiveToIncoming()
    {
        Rig r;
        r.resolver.fileName = QStringLiteral("raw.zip");   // not a zip inside: never opened
        r.prefs.extract = false;
        QVERIFY(r.start(true));
        QStringList shared;
        r.join->setPublishedHook([&shared](const QStringList& f) { shared << f; });
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/z/3"), QStringLiteral("P"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QCOMPARE(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::None);
        const QString file = r.join->item(ids[0])->file;
        QCOMPARE(QFileInfo(file).absolutePath(),
                 QDir(r.tmp.filePath(QStringLiteral("incoming"))).filePath(QStringLiteral("P")));
        QCOMPARE(shared, QStringList{file});
    }

    /// a broken archive: failed, kept in Temp; switching extraction off releases it to incoming
    void extract_failedThenReleased()
    {
        Rig r;
        r.resolver.fileName = QStringLiteral("broken.zip");
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/z/4"));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::UnpackFailed, 60000);
        QVERIFY(r.join->item(ids[0])->file.startsWith(r.tmp.filePath(QStringLiteral("temp"))));
        r.prefs.extract = false;
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::None, 5000);
        QCOMPARE(QFileInfo(r.join->item(ids[0])->file).absolutePath(),
                 QDir(r.tmp.filePath(QStringLiteral("incoming"))).absolutePath());
    }

    /// a volume given up before its set was whole: extracted once proven to be of it, else failed
    void extract_failedVolumeOfExtractedSet()
    {
        using Reason = Ed3kHosterJoin::Reason;
        Rig r;
        const QString zip = r.tmp.filePath(QStringLiteral("src.zip"));
        QVERIFY(writeZip(zip, {{QStringLiteral("a.txt"), QByteArray("alpha")}, {QStringLiteral("b.bin"), content(300 * 1024)}}));
        const QByteArray whole = bytesOf(zip);
        const qsizetype half = whole.size() / 2;
        r.resolver.data = whole.left(half);
        r.resolver.fileName = QStringLiteral("set.zip.001");
        QVERIFY(r.start(true));
        const auto a = r.join->addLinks(QStringLiteral("https://fake.example/v/1"), QStringLiteral("Vol"));
        QCOMPARE(a.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(a[0])->reason, Reason::UnpackFailed, 60000);
        // the other part: its unpack reads both
        r.resolver.data = whole.mid(half);
        r.resolver.fileName = QStringLiteral("set.zip.002");
        const auto b = r.join->addLinks(QStringLiteral("https://fake.example/v/2"), {}, r.join->item(a[0])->packageId);
        QCOMPARE(b.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(b[0])->reason, Reason::Unpacked, 60000);
        QCOMPARE(r.join->item(a[0])->reason, Reason::Unpacked);

        // a stale failure of an older build: the listing against the folder decides
        const auto stale = [&] {
            return r.restartItems([&](QJsonObject& o) {
                if (o.value(QStringLiteral("id")).toInteger() == qint64(a[0])) {
                    o[QStringLiteral("reason")] = int(Reason::UnpackFailed);
                    o[QStringLiteral("reasonArg")] = QStringLiteral("the archive is gone");
                }
            });
        };
        QVERIFY(stale());
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(a[0])->reason, Reason::Unpacked, 10000);
        const QString dest = QDir(r.tmp.filePath(QStringLiteral("incoming"))).filePath(QStringLiteral("Vol"));
        QCOMPARE(r.join->item(a[0])->reasonArg, dest);
        // something of it is not there: stays failed
        QVERIFY(QFile::remove(QDir(dest).filePath(QStringLiteral("a.txt"))));
        QVERIFY(stale());
        QTest::qWait(1500);
        QCOMPARE(r.join->item(a[0])->reason, Reason::UnpackFailed);
    }

    /// Extract from the menu: also with automatic extraction off, again with or without overwriting
    void extract_onRequest()
    {
        using Reason = Ed3kHosterJoin::Reason;
        Rig r;
        const QString zip = r.tmp.filePath(QStringLiteral("src.zip"));
        QVERIFY(writeZip(zip, {{QStringLiteral("a.txt"), QByteArray("alpha")}}));
        r.resolver.data = bytesOf(zip);
        r.resolver.fileName = QStringLiteral("release.zip");
        r.prefs.extract = false;
        r.prefs.deleteArchives = true;   // greyed out while extract is off: not applied
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/z/m1"), QStringLiteral("Man"));
        QCOMPARE(ids.size(), 1);
        QString why;
        QCOMPARE(r.join->extract(ids, false, &why), 0);   // not downloaded yet
        QVERIFY(!why.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        const QString file = r.join->item(ids[0])->file;
        const QDir dest(QDir(r.tmp.filePath(QStringLiteral("incoming"))).filePath(QStringLiteral("Man")));
        QCOMPARE(QFileInfo(file).absolutePath(), dest.absolutePath());

        QCOMPARE(r.join->extract(ids, false), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->reason, Reason::Unpacked, 30000);
        QCOMPARE(bytesOf(dest.filePath(QStringLiteral("a.txt"))), QByteArray("alpha"));
        QVERIFY(QFileInfo::exists(file));
        QCOMPARE(dest.entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).size(), 2);   // no scratch left

        QFile old(dest.filePath(QStringLiteral("a.txt")));
        QVERIFY(old.open(QIODevice::WriteOnly | QIODevice::Truncate) && old.write("edited") == 6);
        old.close();
        QCOMPARE(r.join->extract(ids, false), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->reason, Reason::Unpacked, 30000);
        QCOMPARE(bytesOf(dest.filePath(QStringLiteral("a.txt"))), QByteArray("edited"));
        QCOMPARE(bytesOf(dest.filePath(QStringLiteral("a (1).txt"))), QByteArray("alpha"));
        QCOMPARE(r.join->extract(ids, true), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->reason, Reason::Unpacked, 30000);
        QCOMPARE(bytesOf(dest.filePath(QStringLiteral("a.txt"))), QByteArray("alpha"));
        QCOMPARE(dest.entryList(QDir::Files).size(), 3);

        // its archive deleted: refused, still extracted
        QVERIFY(QFile::remove(file));
        why.clear();
        QCOMPARE(r.join->extract(ids, true, &why), 0);
        QVERIFY(!why.isEmpty());
        QCOMPARE(r.join->item(ids[0])->reason, Reason::Unpacked);
    }

    /// several archives in one package: each is extracted as soon as its own parts are there
    void extract_independentSetsOfAPackage()
    {
        using Reason = Ed3kHosterJoin::Reason;
        Rig r;
        const QString zip = r.tmp.filePath(QStringLiteral("src.zip"));
        QVERIFY(writeZip(zip, {{QStringLiteral("one.txt"), QByteArray("1")}}));
        r.resolver.data = bytesOf(zip);
        const QString stuck = QStringLiteral("https://fake.example/z/stuck");
        r.resolver.quotaUrls = {stuck};
        r.resolver.fileName = QStringLiteral("two.zip");
        QVERIFY(r.start(true));
        const auto b = r.join->addLinks(stuck, QStringLiteral("Many"));
        QCOMPARE(b.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(b[0])->name, QStringLiteral("two.zip"), 20000);
        r.resolver.fileName = QStringLiteral("one.zip");
        const auto a = r.join->addLinks(QStringLiteral("https://fake.example/z/one"), {}, r.join->item(b[0])->packageId);
        QCOMPARE(a.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(a[0])->reason, Reason::Unpacked, 60000);
        QVERIFY(r.state(b[0]) != Ed3kHosterJoin::State::Complete);
        QCOMPARE(r.join->extract(a, true), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(a[0])->reason, Reason::Unpacked, 30000);
        QCOMPARE(r.join->extract(b, true), 0);
    }

    /// unknown .met files on a cloud mount hold no archive elsewhere (hours); on a local disk they do.
    /// A set that does not open or has a gap meanwhile is not failed before the scan is through
    void extract_whileACloudMountIsScanned_data()
    {
        QTest::addColumn<bool>("cloud");
        QTest::addColumn<QString>("kind");
        QTest::newRow("whole, cloud") << true << QStringLiteral("whole");
        QTest::newRow("whole, local") << false << QStringLiteral("whole");
        QTest::newRow("broken, cloud") << true << QStringLiteral("broken");
        QTest::newRow("gap, cloud") << true << QStringLiteral("gap");
    }
    void extract_whileACloudMountIsScanned()
    {
        using Reason = Ed3kHosterJoin::Reason;
        QFETCH(bool, cloud);
        QFETCH(QString, kind);
        Rig r;
        const QString zip = r.tmp.filePath(QStringLiteral("src.zip"));
        QVERIFY(writeZip(zip, {{QStringLiteral("a.txt"), QByteArray("alpha")}}));
        r.resolver.data = kind == QLatin1String("whole") ? bytesOf(zip) : content(5000);
        r.resolver.fileName = kind == QLatin1String("gap") ? QStringLiteral("set.zip.001") : QStringLiteral("set.zip");
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/z/c1"), QStringLiteral("Cl"));
        QCOMPARE(ids.size(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(r.state(ids[0]) == Ed3kHosterJoin::State::Complete && r.join->item(ids[0])->reason != Reason::UnpackWaiting
                                     && r.join->item(ids[0])->reason != Reason::Unpacking, 60000);
        if (kind == QLatin1String("gap")) {
            QFile third(QDir(QFileInfo(r.join->item(ids[0])->file).absolutePath()).filePath(QStringLiteral("set.zip.003")));
            QVERIFY(third.open(QIODevice::WriteOnly) && third.write("x") == 1);
        }
        // in no index: any package may own them
        const QString other = r.tmp.filePath(QStringLiteral("other"));
        for (int i = 0; i < 160; ++i)
            QVERIFY(writeHeld(other, QStringLiteral("%1").arg(i, 16, 16, QLatin1Char('0')),
                              QStringLiteral("https://fake.example/f/o%1").arg(i), content(1000), 0, /*paused*/ true));
        if (cloud)
            eMule::setManualFolderMounts({other});
        const auto unlist = qScopeGuard([] { eMule::setManualFolderMounts({}); });

        QVERIFY(r.restartItems([](QJsonObject& o) { o[QStringLiteral("reason")] = int(Reason::UnpackWaiting); }, [&](Ed3kHosterJoin& j) {
            j.setBackgroundScans(true);
            j.setTickMsForTests(50);
            j.setMetReadDelayForTests(200);   // 8 at once: ~4 s
            j.setConfig(r.prefs, QStringList{r.tmp.filePath(QStringLiteral("temp")), other}, r.tmp.filePath(QStringLiteral("incoming")));
        }));
        QTRY_VERIFY_WITH_TIMEOUT(r.join->metsListed() >= 160, 10000);
        bool early = false;       // extracted while the scan ran
        bool gaveUp = false;      // failed while it ran
        while (r.join->metsLoading()) {
            early = early || r.join->item(ids[0])->reason == Reason::Unpacked;
            gaveUp = gaveUp || r.join->item(ids[0])->reason == Reason::UnpackFailed;
            QTest::qWait(20);
        }
        QCOMPARE(early, cloud && kind == QLatin1String("whole"));
        QVERIFY(!gaveUp);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->reason,
                                  kind == QLatin1String("whole") ? Reason::Unpacked : Reason::UnpackFailed, 10000);
    }

    /// a listing that lacks known .met files (a cloud mount at times): they stay in pending.json,
    /// their package does not wait for them; out of it once missing for 30 days
    void pendingIndex_keepsWhatAListingLacks()
    {
        Rig r;
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/p1\nhttps://fake.example/f/p2"),
                                          QStringLiteral("Idx"), 0, /*paused*/ true);
        QCOMPARE(ids.size(), 2);
        const QString met = r.join->item(ids[0])->file + QStringLiteral(".met");
        const QString key = QFileInfo(met).fileName().section(u'.', 0, 0);
        const QString away = r.tmp.filePath(QStringLiteral("away.met"));
        QString index;
        const auto read = [&] { return QJsonDocument::fromJson(bytesOf(index)).object(); };
        const auto stop = [&] {
            r.join->stop();
            r.join.reset();
            eMule::BackgroundFileWriter::instance().flush();
        };
        const auto start = [&] {
            r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
            r.join->setBackgroundScans(true);
            r.join->setResolver(&r.resolver);
            r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
            r.join->start();
            return QTest::qWaitFor([&] { return r.join->isStarted() && !r.join->metsLoading(); }, 20000);
        };
        stop();
        for (QDirIterator it(r.tmp.path(), {QStringLiteral("pending.json")}, QDir::Files, QDirIterator::Subdirectories); it.hasNext();)
            index = it.next();
        QVERIFY(read().value(QStringLiteral("keys")).toObject().contains(key));

        QVERIFY(QFile::rename(met, away));
        QVERIFY(start());
        QCOMPARE(r.join->items().size(), qsizetype(1));
        stop();
        QCOMPARE(read().value(QStringLiteral("keys")).toObject().value(key).toArray().at(0).toString(), QStringLiteral("Idx"));
        QVERIFY(read().value(QStringLiteral("unlisted")).toObject().contains(key));

        QVERIFY(QFile::rename(away, met));   // listed again
        QVERIFY(start());
        QCOMPARE(r.join->items().size(), qsizetype(2));
        stop();
        QVERIFY(read().value(QStringLiteral("keys")).toObject().contains(key));
        QVERIFY(!read().contains(QStringLiteral("unlisted")));

        QVERIFY(QFile::remove(met));   // for good
        QJsonObject o = read();
        o[QStringLiteral("unlisted")] = QJsonObject{{key, QDateTime::currentMSecsSinceEpoch() - 31LL * 24 * 3600 * 1000}};
        QFile f(index);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(QJsonDocument(o).toJson()) > 0);
        f.close();
        QVERIFY(start());
        stop();
        QVERIFY(!read().value(QStringLiteral("keys")).toObject().contains(key));
        QVERIFY(!read().contains(QStringLiteral("unlisted")));
    }

    /// §4.1: the downloaded link is vouched for, kept with its check time over a restart
    void shared_vouchedLinkSaved()
    {
        Rig r;
        QVERIFY(r.start(true));
        const QString u = QStringLiteral("https://fake.example/s/1");
        const quint32 id = r.completeOne(u);
        QVERIFY(id);
        auto links = r.join->sharedLinks(id);
        QCOMPARE(links.size(), 1);
        QCOMPARE(links[0].url, u);
        QVERIFY(links[0].checkedAt > 0);
        QVERIFY(!links[0].offline);
        const qint64 at = links[0].checkedAt;
        const int checks = r.resolver.checks;
        QVERIFY(r.restart());
        links = r.join->sharedLinks(id);
        QCOMPARE(links.size(), 1);
        QCOMPARE(links[0].checkedAt, at);
        // fresh: no recheck
        QTest::qWait(1500);
        QCOMPARE(r.resolver.checks, checks);
    }

    /// recheckHours: a stale published link is asked again, though its item is complete
    void recheck_due_online()
    {
        Rig r;
        QVERIFY(r.start(true));
        const QString u = QStringLiteral("https://fake.example/s/2");
        const quint32 id = r.completeOne(u);
        QVERIFY(id);
        const int checks = r.resolver.checks;
        QVERIFY(r.restart(stale));
        QTRY_COMPARE_WITH_TIMEOUT(r.resolver.checks, checks + 1, 20000);
        QTRY_VERIFY_WITH_TIMEOUT(QDateTime::currentMSecsSinceEpoch() - r.join->sharedLinks(id)[0].checkedAt < 60000, 10000);
        QVERIFY(!r.join->sharedLinks(id)[0].offline);
        QCOMPARE(r.join->item(id)->reason, Ed3kHosterJoin::Reason::None);
    }

    /// items.json is written for a finished item that changed, not for others' progress; a check
    /// that only moved a link's time waits for more of them
    void itemsJson_onlyWhenARowChanged()
    {
        Rig r;
        QVERIFY(r.start(true));
        const QString u = QStringLiteral("https://fake.example/s/rows");
        const quint32 id = r.completeOne(u);
        QVERIFY(id);
        QVERIFY(r.restart(stale));
        QString path;
        for (QDirIterator it(r.tmp.path(), {QStringLiteral("items.json")}, QDir::Files, QDirIterator::Subdirectories); it.hasNext();)
            path = it.next();
        QVERIFY(!path.isEmpty());
        auto& writer = eMule::BackgroundFileWriter::instance();
        const auto savedAt = [&path] {
            return QJsonDocument::fromJson(bytesOf(path)).array().at(0).toObject().value(QStringLiteral("links"))
                .toArray().at(0).toObject().value(QStringLiteral("checkedAt")).toInteger();
        };
        const qint64 before = savedAt();
        QTRY_VERIFY_WITH_TIMEOUT(r.join->sharedLinks(id)[0].checkedAt > before, 20000);
        // removed here: any write of it shows. An unfinished item saves meanwhile (5 s debounce)
        writer.flush();
        QVERIFY(QFile::remove(path));
        r.resolver.goneUrls << QStringLiteral("https://fake.example/s/dead");
        QCOMPARE(r.join->addLinks(QStringLiteral("https://fake.example/s/dead")).size(), 1);   // a user's action: written
        writer.flush();
        QVERIFY(QFile::remove(path));
        QTest::qWait(6500);
        writer.flush();
        QVERIFY(!QFile::exists(path));
        // a stop writes all, the check's time too
        QVERIFY(r.restart());
        QVERIFY(r.join->sharedLinks(id)[0].checkedAt > before);

        // a finished item that changed is written by the debounced save
        writer.flush();
        QVERIFY(QFile::remove(path));
        r.resolver.goneUrls << u;
        QVERIFY(r.restart(stale));
        QTRY_VERIFY_WITH_TIMEOUT(r.join->sharedLinks(id)[0].offline, 20000);
        QTRY_VERIFY_WITH_TIMEOUT((writer.flush(), bytesOf(path).contains("\"offline\": true")), 10000);
    }

    /// the check time alone is written once its wait is over
    void itemsJson_checkTimesWrittenLater()
    {
        Rig r;
        QVERIFY(r.start(true));
        const quint32 id = r.completeOne(QStringLiteral("https://fake.example/s/later"));
        QVERIFY(id);
        QVERIFY(r.restart(stale));
        r.join->setChecksSaveMsForTests(1500);
        QString path;
        for (QDirIterator it(r.tmp.path(), {QStringLiteral("items.json")}, QDir::Files, QDirIterator::Subdirectories); it.hasNext();)
            path = it.next();
        const QByteArray before = bytesOf(path);
        QTRY_VERIFY_WITH_TIMEOUT(QDateTime::currentMSecsSinceEpoch() - r.join->sharedLinks(id)[0].checkedAt < 60000, 20000);
        const QByteArray at = QByteArray::number(r.join->sharedLinks(id)[0].checkedAt);
        QVERIFY(!before.contains(at));
        QTRY_VERIFY_WITH_TIMEOUT((eMule::BackgroundFileWriter::instance().flush(), bytesOf(path).contains(at)), 10000);
    }

    /// what the user adds, retries or checks goes ahead at the resolver; a recheck does not
    void check_usersFirst()
    {
        Rig r;
        r.prefs.maxItems = 2;   // full: the folder below stays
        QVERIFY(r.start(true));
        const QString u = QStringLiteral("https://fake.example/s/first");
        QVERIFY(r.completeOne(u));
        QCOMPARE(r.resolver.firsts, QStringList{u});
        const int checks = r.resolver.checks;
        QVERIFY(r.restart(stale));
        QTRY_COMPARE_WITH_TIMEOUT(r.resolver.checks, checks + 1, 20000);
        QCOMPARE(r.resolver.firsts.size(), 1);

        const QString dead = QStringLiteral("https://fake.example/s/dead");
        r.resolver.goneUrls << dead;
        CheckSpy spy(*r.join);
        QVERIFY(r.join->checkLinks({dead}));
        QTRY_COMPARE_WITH_TIMEOUT(spy.status(dead), Ed3kHosterJoin::LinkStatus::Offline, 5000);
        QCOMPARE(r.resolver.firsts, (QStringList{u, dead}));

        const QString folder = QStringLiteral("https://fake.example/u/First");
        r.resolver.folders[folder] = {{QStringLiteral("https://fake.example/s/in"), QStringLiteral("in"), {}, 1}};
        const auto ids = r.join->addLinks(folder);
        QCOMPARE(ids.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 20000);
        r.resolver.firsts.clear();
        r.join->retry(ids[0]);
        QTRY_COMPARE_WITH_TIMEOUT(r.resolver.firsts, QStringList{folder}, 20000);
    }

    /// a recheck finds the link gone: withdrawn, the item says so, a links dialog sees it offline
    void recheck_gone_withdraws()
    {
        Rig r;
        QVERIFY(r.start(true));
        const QString u = QStringLiteral("https://fake.example/s/3");
        const quint32 id = r.completeOne(u);
        QVERIFY(id);
        r.resolver.goneUrls << u;
        QVERIFY(r.restart(stale));
        QTRY_VERIFY_WITH_TIMEOUT(r.join->sharedLinks(id)[0].offline, 20000);
        QCOMPARE(r.state(id), Ed3kHosterJoin::State::Complete);
        QCOMPARE(r.join->item(id)->reason, Ed3kHosterJoin::Reason::LinkOffline);
        CheckSpy spy(*r.join);
        QVERIFY(r.join->checkLinks({u}));
        QTRY_COMPARE_WITH_TIMEOUT(spy.status(u), Ed3kHosterJoin::LinkStatus::Offline, 5000);
        // kept offline over a restart
        QVERIFY(r.restart());
        QVERIFY(r.join->sharedLinks(id)[0].offline);
    }

    /// hosters off: nobody is asked; the stale link is kept as unknown, not withdrawn
    void recheck_hostersOff_keeps()
    {
        Rig r;
        QVERIFY(r.start(true));
        const quint32 id = r.completeOne(QStringLiteral("https://fake.example/s/4"));
        QVERIFY(id);
        const int checks = r.resolver.checks;
        r.prefs.enabled = false;
        QVERIFY(r.restart(stale));
        QTRY_VERIFY_WITH_TIMEOUT(r.join->sharedLinks(id)[0].unknown, 5000);
        QVERIFY(!r.join->sharedLinks(id)[0].offline);
        QCOMPARE(r.resolver.checks, checks);
    }

    /// recheckHours 0: never asked again
    void recheck_zero_never()
    {
        Rig r;
        QVERIFY(r.start(true));
        const quint32 id = r.completeOne(QStringLiteral("https://fake.example/s/5"));
        QVERIFY(id);
        const int checks = r.resolver.checks;
        r.prefs.recheckHours = 0;
        QVERIFY(r.restart(stale));
        QTest::qWait(2500);
        QCOMPARE(r.resolver.checks, checks);
        QVERIFY(!r.join->sharedLinks(id)[0].unknown);
    }

    /// rechecks wait for the check limits as the links dialog's do
    void recheck_respectsLimits()
    {
        Rig r;
        r.prefs.checkMaxPerHost = 1;
        QVERIFY(r.start(true));
        QList<quint32> ids;
        for (int i = 0; i < 3; ++i) {
            const quint32 id = r.completeOne(QStringLiteral("https://fake.example/s/l%1").arg(i));
            QVERIFY(id);
            ids << id;
        }
        r.resolver.checkDelayMs = 200;
        r.resolver.maxRunningChecks.clear();
        const int checks = r.resolver.checks;
        QVERIFY(r.restart(stale));
        QTRY_COMPARE_WITH_TIMEOUT(r.resolver.checks, checks + 3, 30000);
        QCOMPARE(r.resolver.maxRunningChecks.value(QStringLiteral("fake.example")), 1);
    }

    /// hoster.md §2: downloaders in 3 sites report the link gone: checked at once, withdrawn when it is
    void report_threeDead_checksNow()
    {
        Rig r;
        QVERIFY(r.start(true));
        const QString u = QStringLiteral("https://fake.example/s/r1");
        const quint32 id = r.completeOne(u);
        QVERIFY(id);
        r.resolver.goneUrls << u;
        // last checked 7 h ago: past the 6 h floor, far from recheckHours
        QVERIFY(r.restart([](QJsonObject& l) { l[QStringLiteral("checkedAt")] = QDateTime::currentMSecsSinceEpoch() - 7 * 3600 * 1000LL; }));
        QTest::qWait(1500);   // the start publishes the link
        const int checks = r.resolver.checks;
        report(r, id, u, 1, ED3K_HTTP_GONE);
        report(r, id, u, 2, ED3K_HTTP_CORRUPT);
        report(r, id, u, 2, ED3K_HTTP_GONE);         // the same downloader again
        report(r, id, u, 3, ED3K_HTTP_HTTP_FAILED);  // says nothing about the link
        report(r, id, u, 4, ED3K_HTTP_GONE, 1);      // another node in a site that reported
        report(r, id, u, 5, ED3K_HTTP_GONE, 0);      // no site: not counted
        QTest::qWait(1000);
        QCOMPARE(r.resolver.checks, checks);
        QCOMPARE(r.join->sharedLinks(id)[0].reporters.size(), std::size_t(2));
        report(r, id, u, 3, ED3K_HTTP_SIZE_MISMATCH);
        QTRY_VERIFY_WITH_TIMEOUT(r.join->sharedLinks(id)[0].offline, 20000);
        QCOMPARE(r.resolver.checks, checks + 1);
        QCOMPARE(r.join->item(id)->reason, Ed3kHosterJoin::Reason::LinkOffline);
        QVERIFY(r.join->sharedLinks(id)[0].reportCheckAt > 0);
    }

    /// reportRecheckHours: reports within it of the last check wait; it holds over a restart
    void report_floor_holds()
    {
        Rig r;
        QVERIFY(r.start(true));
        const QString u = QStringLiteral("https://fake.example/s/r2");
        const quint32 id = r.completeOne(u);
        QVERIFY(id);
        QTest::qWait(500);
        const int checks = r.resolver.checks;
        // just vouched for: the floor counts from that check
        for (quint8 n = 1; n <= 3; ++n)
            report(r, id, u, n, ED3K_HTTP_GONE);
        QTest::qWait(1000);
        QCOMPARE(r.resolver.checks, checks);
        // a report check 1 h ago, the vouch long before: still held
        QVERIFY(r.restart([](QJsonObject& l) {
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            l[QStringLiteral("checkedAt")] = now - 10 * 3600 * 1000LL;
            l[QStringLiteral("reportCheckAt")] = now - 3600 * 1000LL;
        }));
        QTest::qWait(1500);
        for (quint8 n = 1; n <= 3; ++n)
            report(r, id, u, n, ED3K_HTTP_GONE);
        QTest::qWait(1000);
        QCOMPARE(r.resolver.checks, checks);
        // online after the floor: kept, reports start over
        QVERIFY(r.restart([](QJsonObject& l) {
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            l[QStringLiteral("checkedAt")] = now - 10 * 3600 * 1000LL;
            l[QStringLiteral("reportCheckAt")] = now - 7 * 3600 * 1000LL;
        }));
        QTest::qWait(1500);
        for (quint8 n = 1; n <= 3; ++n)
            report(r, id, u, n, ED3K_HTTP_GONE);
        QTRY_COMPARE_WITH_TIMEOUT(r.resolver.checks, checks + 1, 20000);
        QTRY_VERIFY_WITH_TIMEOUT(QDateTime::currentMSecsSinceEpoch() - r.join->sharedLinks(id)[0].checkedAt < 60000, 10000);
        QVERIFY(!r.join->sharedLinks(id)[0].offline);
        QVERIFY(r.join->sharedLinks(id)[0].reporters.empty());
    }

    /// the first mirror's file is gone: the item goes on with the second
    void mirror_goneFirst_takesNext()
    {
        Rig r;
        const QString m1 = QStringLiteral("https://fake.example/m/1");
        const QString m2 = QStringLiteral("https://fake.example/m/2");
        r.resolver.goneUrls = {m1};
        QVERIFY(r.start(true));
        const auto ids = r.join->addMirrored({{m1, m2}});
        QCOMPARE(ids.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        const auto item = *r.join->item(ids[0]);
        QCOMPARE(item.url, m2);
        QCOMPARE(item.mirrorNo, 1);
        QVERIFY(item.mirrors.isEmpty());
        QCOMPARE(r.resolver.opened, QStringList{m2});
    }

    /// no plugin for the first mirror's hoster: the next one at a known hoster
    void mirror_unknownHoster_takesNext()
    {
        Rig r;
        QVERIFY(r.start(true));
        const auto ids = r.join->addMirrored({{QStringLiteral("https://other.example/x"), QStringLiteral("https://fake.example/m/3")}});
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QCOMPARE(r.join->item(ids[0])->url, QStringLiteral("https://fake.example/m/3"));
    }

    /// an hour's quota at the first mirror is stuck: the next one goes now
    void mirror_longWait_takesNext()
    {
        Rig r;
        const QString m1 = QStringLiteral("https://fake.example/m/4");
        const QString m2 = QStringLiteral("https://fake.example/m/5");
        r.resolver.quotaUrls = {m1};
        QVERIFY(r.start(true));
        const auto ids = r.join->addMirrored({{m1, m2}});
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QCOMPARE(r.join->item(ids[0])->url, m2);
        QCOMPARE(r.resolver.opened, (QStringList{m1, m2}));
    }

    /// every mirror gone: one item, Gone, nothing left to try
    void mirror_allGone_staysGone()
    {
        Rig r;
        r.resolver.gone = true;
        QVERIFY(r.start(true));
        const auto ids = r.join->addMirrored({{QStringLiteral("https://fake.example/m/6"), QStringLiteral("https://fake.example/m/7")}});
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->mirrorNo, 1, 30000);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Gone, 30000);
        QVERIFY(r.join->item(ids[0])->mirrors.isEmpty());
        QCOMPARE(r.join->items().size(), 1);
        QCOMPARE(r.resolver.opens, 0);
    }

    /// Skip ends as PuzzleSkipped and the next mirror asks; "Skip hoster" ends the last one as
    /// HosterSkipped; retry() starts at the first link and asks again
    void puzzle_skipMirrorsThenRetry()
    {
        Rig r;
        r.resolver.hosts << QStringLiteral("other.example");
        const QStringList urls{QStringLiteral("https://fake.example/pz/1"), QStringLiteral("https://other.example/pz/1")};
        r.resolver.puzzleUrls = {urls[0], urls[1]};
        QVERIFY(r.start(true));
        QList<quint64> asked;
        connect(r.join.get(), &Ed3kHosterJoin::puzzleAsked, r.join.get(),
                [&asked](quint32, quint64 p, const QByteArray&, const QString&, const QString&, int) { asked << p; });
        const auto ids = r.join->addMirrored({urls});
        QTRY_COMPARE_WITH_TIMEOUT(asked.size(), 1, 10000);
        QCOMPARE(r.state(ids[0]), Ed3kHosterJoin::State::Puzzle);
        r.join->answerPuzzle(asked[0], {});
        // the next mirror asks its own
        QTRY_COMPARE_WITH_TIMEOUT(asked.size(), 2, 10000);
        QCOMPARE(r.join->item(ids[0])->mirrorNo, 1);
        QCOMPARE(r.join->item(ids[0])->tried, QStringList{urls[0]});
        r.join->answerPuzzle(asked[1], {}, true);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::NeedsUser, 10000);
        QCOMPARE(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::HosterSkipped);
        QCOMPARE(r.join->item(ids[0])->reasonArg, QStringLiteral("other.example"));
        r.join->retry(ids[0]);
        QTRY_COMPARE_WITH_TIMEOUT(asked.size(), 3, 10000);
        QCOMPARE(r.join->item(ids[0])->url, urls[0]);
        QCOMPARE(r.join->item(ids[0])->mirrors, QStringList{urls[1]});
        QCOMPARE(r.join->item(ids[0])->mirrorNo, 0);
        QVERIFY(r.join->item(ids[0])->tried.isEmpty());
        // a wrong answer, then the skipped hoster asks again after the retry
        r.join->answerPuzzle(asked[2], QStringLiteral("abc"));
        QTRY_COMPARE_WITH_TIMEOUT(asked.size(), 4, 10000);
        r.join->answerPuzzle(asked[3], QStringLiteral("abc"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::NeedsUser, 10000);
        QCOMPARE(r.join->item(ids[0])->reason, Ed3kHosterJoin::Reason::PuzzleWrong);
    }

    /// after "Skip hoster" a later puzzle of that hoster is not shown, until a retry
    void puzzle_skipHosterSilencesLaterOnes()
    {
        Rig r;
        r.resolver.puzzleUrls = {QStringLiteral("https://fake.example/pz/a"), QStringLiteral("https://fake.example/pz/b")};
        QVERIFY(r.start(true));
        QList<quint64> asked;
        connect(r.join.get(), &Ed3kHosterJoin::puzzleAsked, r.join.get(),
                [&asked](quint32, quint64 p, const QByteArray&, const QString&, const QString&, int) { asked << p; });
        const auto a = r.join->addLinks(QStringLiteral("https://fake.example/pz/a"));
        QTRY_COMPARE_WITH_TIMEOUT(asked.size(), 1, 10000);
        r.join->answerPuzzle(asked[0], {}, true);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(a[0]), Ed3kHosterJoin::State::NeedsUser, 10000);
        QCOMPARE(r.join->item(a[0])->reason, Ed3kHosterJoin::Reason::HosterSkipped);
        const auto b = r.join->addLinks(QStringLiteral("https://fake.example/pz/b"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(b[0]), Ed3kHosterJoin::State::NeedsUser, 10000);
        QCOMPARE(r.join->item(b[0])->reason, Ed3kHosterJoin::Reason::HosterSkipped);
        QCOMPARE(asked.size(), 1);
        QCOMPARE(r.resolver.puzzlesAsked, 2);
        r.join->retry(b[0]);
        QTRY_COMPARE_WITH_TIMEOUT(asked.size(), 2, 10000);
        r.join->answerPuzzle(asked[1], {});
        QTRY_COMPARE_WITH_TIMEOUT(r.state(b[0]), Ed3kHosterJoin::State::NeedsUser, 10000);
        QCOMPARE(r.join->item(b[0])->reason, Ed3kHosterJoin::Reason::PuzzleSkipped);
    }

    /// the mirrors not tried yet survive a restart
    void mirror_savedAndLoaded()
    {
        Rig r;
        QVERIFY(r.start(false));   // hosters off: the item waits on its first link
        const QStringList urls{QStringLiteral("https://fake.example/m/8"), QStringLiteral("https://fake.example/m/9"),
                               QStringLiteral("https://other.example/m/9")};
        const auto ids = r.join->addMirrored({urls});
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::NeedsUser, 10000);
        QCOMPARE(r.join->item(ids[0])->mirrorNo, 0);   // hosters off is no reason to switch
        r.join->stop();
        Ed3kHosterJoin again(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        // unfinished: taken up from its .met in Temp
        again.setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        QCOMPARE(again.items().size(), 1);
        QCOMPARE(again.items().first().url, urls[0]);
        QCOMPARE(again.items().first().mirrors, urls.mid(1));
    }

    /// a file with any link already an item is not added again
    void mirror_duplicateGroupSkipped()
    {
        Rig r;
        QVERIFY(r.start(false));
        QCOMPARE(r.join->addLinks(QStringLiteral("https://fake.example/m/10")).size(), 1);
        QVERIFY(r.join->addMirrored({{QStringLiteral("https://fake.example/m/11"), QStringLiteral("https://fake.example/m/10")}}).isEmpty());
        QVERIFY(r.join->addLinks(QStringLiteral("https://fake.example/m/12")).size() == 1);
        QVERIFY(r.join->addMirrored({{QStringLiteral("https://fake.example/m/12")}}).isEmpty());
        QCOMPARE(r.join->items().size(), 2);
    }

    /// a links dialog's check: online, name and size, nothing opened; asked again, the result at once
    void probe_found_online()
    {
        Rig r;
        QVERIFY(r.start(true));
        CheckSpy spy(*r.join);
        const QString u = QStringLiteral("https://fake.example/p/1");
        QVERIFY(r.join->checkLinks({u}));
        QTRY_COMPARE_WITH_TIMEOUT(spy.status(u), Ed3kHosterJoin::LinkStatus::Online, 10000);
        QCOMPARE(spy.last[u].host, QStringLiteral("fake.example"));
        QCOMPARE(spy.last[u].name, QStringLiteral("movie.bin"));
        QCOMPARE(spy.last[u].size, std::uint64_t(r.resolver.data.size()));
        QCOMPARE(r.resolver.checks, 1);
        QCOMPARE(r.resolver.opens, 0);
        QVERIFY(r.join->checkLinks({u}));
        QCOMPARE(spy.count, 2);
        QCOMPARE(r.resolver.checks, 1);
    }

    void probe_gone_offline()
    {
        Rig r;
        const QString u = QStringLiteral("https://fake.example/p/2");
        r.resolver.goneUrls = {u};
        QVERIFY(r.start(true));
        CheckSpy spy(*r.join);
        QVERIFY(r.join->checkLinks({u}));
        QTRY_COMPARE_WITH_TIMEOUT(spy.status(u), Ed3kHosterJoin::LinkStatus::Offline, 10000);
    }

    /// ed3k node off (not connected): the resolver checks the links itself
    void probe_noNode_resolverChecks()
    {
        QTemporaryDir tmp;
        Ed3kSession session;   // never started: no engine
        FakeResolver resolver;
        const QString online = QStringLiteral("https://fake.example/p/10");
        const QString gone = QStringLiteral("https://fake.example/p/11");
        resolver.goneUrls = {gone};
        Ed3kHosterJoin join(session, tmp.filePath(QStringLiteral("cfg")));
        join.setResolver(&resolver);
        Ed3kHosterPrefs prefs;
        prefs.enabled = true;
        join.setConfig(prefs, tmp.filePath(QStringLiteral("temp")), tmp.filePath(QStringLiteral("incoming")));
        CheckSpy spy(join);
        QVERIFY(join.checkLinks({online, gone}));
        QTRY_COMPARE_WITH_TIMEOUT(spy.status(online), Ed3kHosterJoin::LinkStatus::Online, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(spy.status(gone), Ed3kHosterJoin::LinkStatus::Offline, 10000);
        QCOMPARE(spy.last[online].name, QStringLiteral("movie.bin"));
        QCOMPARE(resolver.checks, 2);
        QCOMPARE(resolver.opens, 0);
    }

    void probe_unknownHoster_unknown()
    {
        Rig r;
        QVERIFY(r.start(true));
        CheckSpy spy(*r.join);
        const QString u = QStringLiteral("https://other.example/p/3");
        QVERIFY(r.join->checkLinks({u}));
        QTRY_COMPARE_WITH_TIMEOUT(spy.status(u), Ed3kHosterJoin::LinkStatus::Unknown, 10000);
        QVERIFY(spy.last[u].host.isEmpty());
        QCOMPARE(r.resolver.checks, 0);
    }

    /// §3: no hoster is asked anything without the user's switch
    void probe_hostersOff_none()
    {
        Rig r;
        QVERIFY(r.start(false));
        QVERIFY(!r.join->checkLinks({QStringLiteral("https://fake.example/p/4")}));
        QCOMPARE(r.resolver.checks, 0);
        QCOMPARE(r.resolver.accountChecks, 0);
    }

    /// an item's link is never checked beside it: its state answers
    void probe_itemUrl_notProbed()
    {
        Rig r;
        QVERIFY(r.start(true));
        const QString u = QStringLiteral("https://fake.example/p/5");
        const auto ids = r.join->addLinks(u);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        CheckSpy spy(*r.join);
        QVERIFY(r.join->checkLinks({u}));
        QCOMPARE(spy.status(u), Ed3kHosterJoin::LinkStatus::Online);
        QCOMPARE(r.resolver.checks, 1);
    }

    /// an unknown result is not kept: the next dialog asks again
    void probe_unknown_askedAgain()
    {
        Rig r;
        QVERIFY(r.start(true));
        CheckSpy spy(*r.join);
        const QString u = QStringLiteral("https://other.example/p/3b");
        QVERIFY(r.join->checkLinks({u}));
        QTRY_COMPARE_WITH_TIMEOUT(spy.count, 1, 10000);
        QVERIFY(r.join->checkLinks({u}));
        QCOMPARE(spy.count, 1);   // not answered from the cache
        QTRY_COMPARE_WITH_TIMEOUT(spy.count, 2, 10000);
        QCOMPARE(spy.status(u), Ed3kHosterJoin::LinkStatus::Unknown);
    }

    /// a paused item never checked holds no core link: the dialog's check runs, not "unknown"
    void probe_pausedItem_checked()
    {
        Rig r;
        QVERIFY(r.start(true));
        const QString u = QStringLiteral("https://fake.example/p/5b");
        const auto ids = r.join->addLinks(u);
        r.join->pause(ids[0]);
        QCOMPARE(r.state(ids[0]), Ed3kHosterJoin::State::Paused);
        CheckSpy spy(*r.join);
        QVERIFY(r.join->checkLinks({u}));
        QTRY_COMPARE_WITH_TIMEOUT(spy.status(u), Ed3kHosterJoin::LinkStatus::Online, 10000);
    }

    /// Download while the dialog's check runs: the item goes on from that check, no second one
    void probe_adoptedWhileRunning()
    {
        Rig r;
        r.resolver.checkDelayMs = 1500;
        QVERIFY(r.start(true));
        const QString u = QStringLiteral("https://fake.example/p/6");
        QVERIFY(r.join->checkLinks({u}));
        QTRY_COMPARE_WITH_TIMEOUT(r.resolver.checks, 1, 10000);
        const auto ids = r.join->addLinks(u);
        QCOMPARE(ids.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QCOMPARE(r.resolver.checks, 1);
        QCOMPARE(r.resolver.opens, 1);
    }

    /// checked first: the offline mirror goes last, the core keeps it dead
    void probe_thenDownload_offlineLast()
    {
        Rig r;
        const QString m1 = QStringLiteral("https://fake.example/p/7");
        const QString m2 = QStringLiteral("https://fake.example/p/8");
        r.resolver.goneUrls = {m1};
        QVERIFY(r.start(true));
        CheckSpy spy(*r.join);
        QVERIFY(r.join->checkLinks({m1, m2}));
        QTRY_COMPARE_WITH_TIMEOUT(spy.count, 2, 10000);
        QCOMPARE(r.join->rankMirrors({m1, m2}), (QStringList{m2, m1}));
        const auto ids = r.join->addMirrored({{m1, m2}});
        QCOMPARE(r.join->item(ids[0])->url, m2);
        QCOMPARE(r.join->item(ids[0])->mirrors, QStringList{m1});
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QCOMPARE(r.resolver.opened, QStringList{m2});
    }

    /// a link the dialog found dead: its download is refused by the core, no second check
    void probe_deadLink_goneAtOnce()
    {
        Rig r;
        const QString u = QStringLiteral("https://fake.example/p/9");
        r.resolver.goneUrls = {u};
        QVERIFY(r.start(true));
        CheckSpy spy(*r.join);
        QVERIFY(r.join->checkLinks({u}));
        QTRY_COMPARE_WITH_TIMEOUT(spy.status(u), Ed3kHosterJoin::LinkStatus::Offline, 10000);
        const auto ids = r.join->addMirrored({{u}});
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Gone, 30000);
        QCOMPARE(r.resolver.checks, 1);
    }

    /// premium before a free account before none; unchecked links keep their order
    void rank_premiumOverFreeOverNone()
    {
        Rig r;
        r.resolver.hosts += {QStringLiteral("free.example"), QStringLiteral("prem.example")};
        r.resolver.premiumHosts = {QStringLiteral("prem.example")};
        r.prefs.accounts = {{QStringLiteral("free.example"), QStringLiteral("u"), QStringLiteral("p")},
                            {QStringLiteral("prem.example"), QStringLiteral("u"), QStringLiteral("p")}};
        QVERIFY(r.start(true));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(QStringLiteral("prem.example")), 2, 10000);
        QCOMPARE(r.join->accountTier(QStringLiteral("free.example")), 1);
        QCOMPARE(r.join->accountTier(QStringLiteral("www.free.example")), 1);
        QCOMPARE(r.join->accountTier(QStringLiteral("fake.example")), 0);
        QCOMPARE(r.resolver.accountChecks, 2);
        const QString none = QStringLiteral("https://fake.example/r/1");
        const QString free = QStringLiteral("https://free.example/r/1");
        const QString prem = QStringLiteral("https://prem.example/r/1");
        QCOMPARE(r.join->rankMirrors({none, free, prem}), (QStringList{prem, free, none}));
        const QString none2 = QStringLiteral("https://fake.example/r/2");
        QCOMPARE(r.join->rankMirrors({none2, none}), (QStringList{none2, none}));
        // checked again only after hours, not on every dialog
        QVERIFY(r.join->checkLinks({none}));
        QCOMPARE(r.resolver.accountChecks, 2);
    }

    /// a check that gets no answer says nothing of the login: premium stays, the failure shows
    void account_aFailedCheckKeepsWhatIsKnown()
    {
        Rig r;
        const QString prem = QStringLiteral("prem.example");
        r.resolver.hosts += prem;
        r.resolver.premiumHosts = {prem};
        r.prefs.accounts = {{prem, QStringLiteral("u"), QStringLiteral("p")}};
        QVERIFY(r.start(true));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(prem), 2, 10000);
        r.resolver.downHosts = {prem};
        const auto error = [&] { return r.join->loginCheck(prem, QStringLiteral("u")).error; };
        r.join->checkAccount(prem, QStringLiteral("u"), {});
        QTRY_COMPARE_WITH_TIMEOUT(error(), QStringLiteral("network"), 10000);
        QCOMPARE(r.join->accountTier(prem), 2);
        QVERIFY(r.join->ownAccount(prem)->known);
        // not of another password
        r.join->checkAccount(prem, QStringLiteral("u"), QStringLiteral("other"));
        QTRY_VERIFY_WITH_TIMEOUT(!r.join->ownAccount(prem)->known, 10000);
        // an answer clears it
        r.resolver.downHosts.clear();
        r.join->checkAccount(prem, QStringLiteral("u"), {});
        QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(prem), 2, 10000);
        QVERIFY(error().isEmpty());
    }

    /// streams per hoster: a premium account JD's limit (capped by maxStreams), a free one 1
    void streams_premiumAccountLimit()
    {
        Rig r;
        r.resolver.hosts += {QStringLiteral("free.example"), QStringLiteral("prem.example"), QStringLiteral("open.example")};
        r.resolver.premiumHosts = {QStringLiteral("prem.example"), QStringLiteral("open.example")};
        r.resolver.maxDownloads = {{QStringLiteral("prem.example"), 3}, {QStringLiteral("open.example"), -1}};
        r.resolver.openSteps = {QStringLiteral("hoster")};
        r.resolver.holdAfterSteps = true;
        r.prefs.maxStreams = 16;
        r.prefs.accounts = {{QStringLiteral("free.example"), QStringLiteral("u"), QStringLiteral("p")},
                            {QStringLiteral("prem.example"), QStringLiteral("u"), QStringLiteral("p")},
                            {QStringLiteral("open.example"), QStringLiteral("u"), QStringLiteral("p")}};
        QVERIFY(r.start(true));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(QStringLiteral("open.example")), 2, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(QStringLiteral("prem.example")), 2, 10000);
        QCOMPARE(r.join->streamsAt(QStringLiteral("prem.example")), 3);
        QCOMPARE(r.join->streamsAt(QStringLiteral("www.prem.example")), 3);
        QCOMPARE(r.join->streamsAt(QStringLiteral("open.example")), 16);   // unlimited: maxStreams
        QCOMPARE(r.join->streamsAt(QStringLiteral("free.example")), 1);
        QCOMPARE(r.join->streamsAt(QStringLiteral("fake.example")), 1);
        QString links;
        for (int i = 0; i < 4; ++i)
            links += QStringLiteral("https://prem.example/s/%1 https://free.example/s/%1 ").arg(i);
        const auto ids = r.join->addLinks(links);
        QCOMPARE(ids.size(), 8);
        const auto openedAt = [&r](const QString& host) {
            return int(std::ranges::count_if(r.resolver.opened, [&host](const QString& u) { return QUrl(u).host() == host; }));
        };
        QTRY_COMPARE_WITH_TIMEOUT(openedAt(QStringLiteral("prem.example")), 3, 60000);
        QTRY_COMPARE_WITH_TIMEOUT(openedAt(QStringLiteral("free.example")), 1, 60000);
        QTest::qWait(1000);
        QCOMPARE(openedAt(QStringLiteral("prem.example")), 3);
        QCOMPARE(openedAt(QStringLiteral("free.example")), 1);
        // maxStreams over all hosters still caps a premium limit
        r.prefs.maxStreams = 2;
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        QCOMPARE(r.join->streamsAt(QStringLiteral("prem.example")), 2);
    }

    /// queued links of a full hoster do not ask the core; a stream that ends starts the next
    /// one at once, in list order
    void streams_freedStreamStartsTheNext()
    {
        Rig r;
        const QString host = QStringLiteral("prem.example");
        r.resolver.hosts += host;
        r.resolver.premiumHosts = {host};
        r.resolver.maxDownloads = {{host, 2}};
        r.resolver.openSteps = {QStringLiteral("hoster")};
        r.resolver.holdAfterSteps = true;
        r.prefs.maxStreams = 8;
        r.prefs.accounts = {{host, QStringLiteral("u"), QStringLiteral("p")}};
        QVERIFY(r.start(true));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(host), 2, 10000);
        QString links;
        for (int i = 0; i < 12; ++i)
            links += QStringLiteral("https://prem.example/s/%1 ").arg(i);
        const auto ids = r.join->addLinks(links);
        QCOMPARE(ids.size(), 12);
        const auto queued = [&] {
            return int(std::ranges::count_if(ids, [&](quint32 id) { return r.state(id) == Ed3kHosterJoin::State::Queued; }));
        };
        QTRY_COMPARE_WITH_TIMEOUT(queued(), 10, 60000);
        QCOMPARE(r.resolver.opened.size(), 2);
        const auto running = std::ranges::find_if(ids, [&](quint32 id) { return r.state(id) == Ed3kHosterJoin::State::Downloading; });
        QVERIFY(running != ids.end());
        const auto next = std::ranges::find_if(ids, [&](quint32 id) { return r.state(id) == Ed3kHosterJoin::State::Queued; });
        QVERIFY(next != ids.end());
        r.join->pause(*running);
        QTRY_COMPARE_WITH_TIMEOUT(r.resolver.opened.size(), 3, 4000);   // not after the 15 s of a busy answer
        QCOMPARE(r.state(*next), Ed3kHosterJoin::State::Downloading);
        QTest::qWait(1500);
        QCOMPARE(r.resolver.opened.size(), 3);
        QCOMPARE(queued(), 9);
    }

    /// JD's priority: a freed stream goes to the highest queued item, not the first in the
    /// list; a package's priority counts for its items at Default
    void streams_freedStreamGoesToHighestPriority()
    {
        Rig r;
        const QString host = QStringLiteral("prem.example");
        r.resolver.hosts += host;
        r.resolver.premiumHosts = {host};
        r.resolver.maxDownloads = {{host, 2}};
        r.resolver.openSteps = {QStringLiteral("hoster")};
        r.resolver.holdAfterSteps = true;
        r.prefs.maxStreams = 8;
        r.prefs.accounts = {{host, QStringLiteral("u"), QStringLiteral("p")}};
        QVERIFY(r.start(true));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(host), 2, 10000);
        QString links;
        for (int i = 0; i < 6; ++i)
            links += QStringLiteral("https://prem.example/s/%1 ").arg(i);
        const auto ids = r.join->addLinks(links);
        QCOMPARE(ids.size(), 6);
        QString pkgLinks;
        for (int i = 0; i < 3; ++i)
            pkgLinks += QStringLiteral("https://prem.example/p/%1 ").arg(i);
        const auto pkgIds = r.join->addLinks(pkgLinks, QStringLiteral("pkg"));
        QCOMPARE(pkgIds.size(), 3);
        const quint32 pkg = r.join->item(pkgIds[0])->packageId;
        QVERIFY(pkg != 0);
        const auto all = ids + pkgIds;
        const auto queued = [&] {
            return int(std::ranges::count_if(all, [&](quint32 id) { return r.state(id) == Ed3kHosterJoin::State::Queued; }));
        };
        QTRY_COMPARE_WITH_TIMEOUT(queued(), 7, 60000);
        QCOMPARE(r.resolver.opened.size(), 2);
        // the last queued link highest; the package above Default, one of its items Low
        r.join->setPriority(ids.last(), Ed3kHosterJoin::kMaxPriority);
        r.join->setPackagePriority(pkg, 1);
        r.join->setPriority(pkgIds[0], -1);
        QCOMPARE(r.join->item(pkgIds[1])->effectivePriority(), 1);
        QCOMPARE(r.join->item(pkgIds[0])->effectivePriority(), -1);
        r.join->setPriority(ids.last(), 99);   // clamped
        QCOMPARE(r.join->item(ids.last())->priority, Ed3kHosterJoin::kMaxPriority);
        QCOMPARE(r.state(ids.last()), Ed3kHosterJoin::State::Queued);
        const auto freeOne = [&](int expectOpened) {
            const auto running = std::ranges::find_if(all, [&](quint32 id) { return r.state(id) == Ed3kHosterJoin::State::Downloading; });
            QVERIFY(running != all.end());
            r.join->pause(*running);
            QTRY_COMPARE_WITH_TIMEOUT(int(r.resolver.opened.size()), expectOpened, 6000);
        };
        freeOne(3);
        QCOMPARE(r.state(ids.last()), Ed3kHosterJoin::State::Downloading);
        // then the package's items at Default, in list order; its Low item after the rest
        freeOne(4);
        QCOMPARE(r.state(pkgIds[1]), Ed3kHosterJoin::State::Downloading);
        freeOne(5);
        QCOMPARE(r.state(pkgIds[2]), Ed3kHosterJoin::State::Downloading);
        QCOMPARE(r.state(pkgIds[0]), Ed3kHosterJoin::State::Queued);
        // a link added to the package later takes its priority
        const auto later = r.join->addLinks(QStringLiteral("https://prem.example/p/9"), {}, pkg);
        QCOMPARE(later.size(), 1);
        QCOMPARE(r.join->item(later[0])->packagePriority, 1);
    }

    /// a package paused in one batch: the freed streams start none of its queued links, all
    /// end Paused at once
    void streams_batchPauseStartsNone()
    {
        Rig r;
        const QString host = QStringLiteral("prem.example");
        r.resolver.hosts += host;
        r.resolver.premiumHosts = {host};
        r.resolver.maxDownloads = {{host, 2}};
        r.resolver.openSteps = {QStringLiteral("hoster")};
        r.resolver.holdAfterSteps = true;
        r.prefs.maxStreams = 8;
        r.prefs.accounts = {{host, QStringLiteral("u"), QStringLiteral("p")}};
        QVERIFY(r.start(true));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(host), 2, 10000);
        QString links;
        for (int i = 0; i < 12; ++i)
            links += QStringLiteral("https://prem.example/s/%1 ").arg(i);
        const auto ids = r.join->addLinks(links);
        QCOMPARE(ids.size(), 12);
        QTRY_COMPARE_WITH_TIMEOUT(int(r.resolver.opened.size()), 2, 60000);
        // the queued first, then the running: per item, a freed stream would start the rest
        QList<quint32> order;
        for (const quint32 id : ids)
            if (r.state(id) != Ed3kHosterJoin::State::Downloading)
                order << id;
        for (const quint32 id : ids)
            if (r.state(id) == Ed3kHosterJoin::State::Downloading)
                order << id;
        r.join->batch([&] {
            for (const quint32 id : order)
                r.join->pause(id);
        });
        for (const quint32 id : ids)
            QCOMPARE(r.state(id), Ed3kHosterJoin::State::Paused);
        QTest::qWait(1500);
        QCOMPARE(int(r.resolver.opened.size()), 2);
        for (const quint32 id : ids)
            QCOMPARE(r.state(id), Ed3kHosterJoin::State::Paused);
    }

    /// writeBacklogMB: what other downloads left waiting for a drive holds up the feeds to it,
    /// not those to another drive
    void writes_backlogPerDrive_data()
    {
        QTest::addColumn<bool>("sameDrive");
        QTest::addColumn<int>("limit");
        QTest::addColumn<bool>("waits");
        QTest::newRow("same drive") << true << 1 << true;
        QTest::newRow("another drive") << false << 1 << false;
        QTest::newRow("same drive, no limit") << true << 0 << false;
    }
    void writes_backlogPerDrive()
    {
        QFETCH(bool, sameDrive);
        QFETCH(int, limit);
        QFETCH(bool, waits);
        QSemaphore entered, gate;   // outlive the writer
        Rig r;
        r.prefs.writeBacklogMB = limit;
        QVERIFY(r.start(true));
        const QString stuck = r.tmp.filePath(QStringLiteral("stuck/other.part"));
        BlockFileWriter& w = r.join->writerForTests();
        w.setDriveResolver([stuck, sameDrive](const QString& path) {
            return path == stuck && !sameDrive ? QStringLiteral("other") : QStringLiteral("main");
        });
        w.setBeforeWriteHook([&](const QString& path) {
            if (path == stuck) {
                entered.release();
                gate.acquire();
            }
        });
        const auto open = qScopeGuard([&gate] { gate.release(1000); });
        w.write(stuck, 0, QByteArray(2 << 20, 's'), {});
        QVERIFY(entered.tryAcquire(1, 5000));

        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/backlog"));
        QCOMPARE(ids.size(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(r.resolver.opens > 0, 20000);
        if (waits) {
            QTest::qWait(1500);
            QCOMPARE(w.queuedBytes(), std::uint64_t(2 << 20));   // nothing of the download
            QCOMPARE(r.join->item(ids[0])->done, std::uint64_t(0));
        } else if (sameDrive) {
            QTRY_VERIFY_WITH_TIMEOUT(w.queuedBytes() > std::uint64_t(2 << 20), 20000);
        } else {
            QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
            QCOMPARE(w.queuedBytes(), std::uint64_t(2 << 20));   // the other drive still stands
        }
        gate.release(1000);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
    }

    /// maxPerHoster: off, a premium hoster first in the list takes every global slot (JD
    /// default); on, it takes that many and links of another hoster start too
    void streams_perHosterLimit()
    {
        for (const uint32 perHoster : {0u, 2u}) {
            Rig r;
            r.resolver.hosts += {QStringLiteral("a.example"), QStringLiteral("b.example")};
            r.resolver.premiumHosts = {QStringLiteral("a.example"), QStringLiteral("b.example")};
            r.resolver.maxDownloads = {{QStringLiteral("a.example"), -1}, {QStringLiteral("b.example"), -1}};
            r.resolver.openSteps = {QStringLiteral("hoster")};
            r.resolver.holdAfterSteps = true;
            r.prefs.maxStreams = 4;
            r.prefs.maxPerHoster = perHoster;
            r.prefs.accounts = {{QStringLiteral("a.example"), QStringLiteral("u"), QStringLiteral("p")},
                                {QStringLiteral("b.example"), QStringLiteral("u"), QStringLiteral("p")}};
            QVERIFY(r.start(true));
            QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(QStringLiteral("a.example")), 2, 10000);
            QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(QStringLiteral("b.example")), 2, 10000);
            QCOMPARE(r.join->streamsAt(QStringLiteral("a.example")), perHoster ? 2 : 4);
            QString links;
            for (int i = 0; i < 4; ++i)
                links += QStringLiteral("https://a.example/s/%1 ").arg(i);
            for (int i = 0; i < 2; ++i)
                links += QStringLiteral("https://b.example/s/%1 ").arg(i);
            QCOMPARE(r.join->addLinks(links).size(), 6);
            const auto openedAt = [&r](const QString& host) {
                return int(std::ranges::count_if(r.resolver.opened, [&host](const QString& u) { return QUrl(u).host() == host; }));
            };
            QTRY_COMPARE_WITH_TIMEOUT(openedAt(QStringLiteral("a.example")) + openedAt(QStringLiteral("b.example")), 4, 60000);
            QTest::qWait(1000);
            QCOMPARE(openedAt(QStringLiteral("a.example")), perHoster ? 2 : 4);
            QCOMPARE(openedAt(QStringLiteral("b.example")), perHoster ? 2 : 0);
        }
    }

    /// a hoster without a premium login of its own goes through a multi-hoster that downloads it,
    /// with the multi-hoster's login and the session its check gave
    void debrid_downloadsWithoutOwnPremium()
    {
        Rig r;
        DebridHost fake{QStringLiteral("fake.example"), {QStringLiteral("fake.example")}, QStringLiteral("working")};
        fake.maxDownloads = 2;
        r.resolver.debridHosts = {{QStringLiteral("deb.example"), {fake}}};
        r.prefs.maxStreams = 8;
        r.prefs.debrid = {{QStringLiteral("deb.example"), {}, QStringLiteral("k3y")}};
        QVERIFY(r.start(true));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(QStringLiteral("fake.example")), 2, 10000);
        QCOMPARE(r.join->streamsAt(QStringLiteral("fake.example")), 2);   // the multi-hoster's limit
        QCOMPARE(r.join->accountTier(QStringLiteral("other.example")), 0);
        // links window: premium via the multi-hoster, named
        const auto use = r.join->accountUse(QStringLiteral("https://fake.example/d/1"));
        QCOMPARE(use.tier, 2);
        QCOMPARE(use.via, QStringLiteral("deb.example"));
        QVERIFY(!use.proxy);
        QCOMPARE(r.join->accountUse(QStringLiteral("https://other.example/d/1")).tier, 0);
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/d/1"));
        QCOMPARE(ids.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QVERIFY(!r.resolver.openAccounts.isEmpty());
        const auto& acc = r.resolver.openAccounts.last();
        QVERIFY(acc);
        QCOMPARE(acc->via, QStringLiteral("deb.example"));
        QCOMPARE(acc->user, QStringLiteral("apikey"));   // key-only login
        QCOMPARE(acc->password, QStringLiteral("k3y"));
        QCOMPARE(acc->state, QByteArrayLiteral(R"({"token":"t1"})"));
        const auto sum = r.join->debridSummaries();
        QCOMPARE(sum.size(), 1);
        QVERIFY(sum[0].known && sum[0].valid);
        QCOMPARE(sum[0].hosts, 1);
    }

    /// Check without a typed password uses the stored login and its saved session; the new
    /// session is handed out for saving; an unknown login answers noLogin
    void debrid_checkStoredLoginSavesSession()
    {
        Rig r;
        DebridHost fake{QStringLiteral("fake.example"), {QStringLiteral("fake.example")}, QStringLiteral("working")};
        r.resolver.debridHosts = {{QStringLiteral("deb.example"), {fake}}};
        Ed3kHosterAccount stored{QStringLiteral("deb.example"), QStringLiteral("u"), QStringLiteral("p")};
        stored.session = QByteArrayLiteral(R"({"token":"t0"})");
        r.prefs.debrid = {stored};
        QVERIFY(r.start(true));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(QStringLiteral("fake.example")), 2, 10000);
        // the background check: saved session in, no browser login asked
        QVERIFY(!r.resolver.checkedAccounts.isEmpty());
        QCOMPARE(r.resolver.checkedAccounts.first().state, stored.session);
        QVERIFY(!r.resolver.checkedAccounts.first().askLogin);
        QSignalSpy saved(r.join.get(), &Ed3kHosterJoin::sessionSaved);
        QSignalSpy checked(r.join.get(), &Ed3kHosterJoin::accountChecked);
        r.join->checkAccount(QStringLiteral("deb.example"), QStringLiteral("u"), {});
        QTRY_COMPARE_WITH_TIMEOUT(checked.count(), 1, 10000);
        const ResolverAccount& acc = r.resolver.checkedAccounts.last();
        QCOMPARE(acc.password, QStringLiteral("p"));
        QVERIFY(acc.askLogin);
        QCOMPARE(acc.state, QByteArrayLiteral(R"({"token":"t1"})"));   // this run's session first
        // the background check already gave t1: saved once from there or from here
        QVERIFY(saved.count() >= 1);
        QCOMPARE(saved.last().at(2).toByteArray(), QByteArrayLiteral(R"({"token":"t1"})"));
        r.join->checkAccount(QStringLiteral("none.example"), QStringLiteral("x"), {});
        QTRY_COMPARE_WITH_TIMEOUT(checked.count(), 2, 10000);
        const auto ev = checked.last().at(2).value<ResolverEvent>();
        QCOMPARE(ev.kind, ResolverEvent::Kind::Failed);
        QCOMPARE(ev.code, QStringLiteral("noLogin"));
    }

    /// a free account logged in (JD: not valid): its session is still saved, no login again
    void debrid_freeLoginSavesSession()
    {
        Rig r;
        r.resolver.freeHosts = {QStringLiteral("deb.example")};
        r.prefs.debrid = {Ed3kHosterAccount{QStringLiteral("deb.example"), QStringLiteral("u"), QStringLiteral("p")}};
        QVERIFY(r.start(true));
        QSignalSpy saved(r.join.get(), &Ed3kHosterJoin::sessionSaved);
        QTRY_VERIFY_WITH_TIMEOUT(saved.count() >= 1, 10000);
        QCOMPARE(saved.last().at(2).toByteArray(), QByteArrayLiteral(R"({"token":"free"})"));
    }

    /// the startup check needs a browser login: no session saved from it (it's not logged in)
    void debrid_browserLoginNeededSavesNothing()
    {
        Rig r;
        r.resolver.browserHosts = {QStringLiteral("deb.example")};
        r.prefs.debrid = {Ed3kHosterAccount{QStringLiteral("deb.example"), QStringLiteral("u"), QStringLiteral("p")}};
        QVERIFY(r.start(true));
        QSignalSpy saved(r.join.get(), &Ed3kHosterJoin::sessionSaved);
        const auto unusable = [&r] {
            const auto d = r.join->debridSummaries();
            return d.isEmpty() ? QString() : d.first().unusable;
        };
        QTRY_COMPARE_WITH_TIMEOUT(unusable(), QStringLiteral("login"), 10000);
        QTest::qWait(300);
        QCOMPARE(saved.count(), 0);
    }

    /// Options' Hoster page: only logins without a check of the last hour are asked (solvers too,
    /// no browser login); a running check and its failure show
    void account_staleChecksForOptions()
    {
        Rig r;
        const QString cap = QStringLiteral("cap.example");
        const QString solver = QStringLiteral("solver.example");
        r.resolver.captchaHosts = {cap};
        r.prefs.accounts = {{cap, QStringLiteral("u"), QStringLiteral("p")}};
        r.prefs.solversEnabled = true;
        r.prefs.solvers = {{solver, {}, QStringLiteral("key")}};
        QVERIFY(r.start(true));
        QSignalSpy asked(r.join.get(), &Ed3kHosterJoin::puzzleAsked);
        QTRY_COMPARE_WITH_TIMEOUT(asked.count(), 1, 10000);
        QCOMPARE(r.resolver.accountChecks, 1);
        QVERIFY(r.join->loginCheck(cap, QStringLiteral("u")).checking);
        // the running one is not doubled, the solver is asked
        r.join->checkStaleAccounts();
        QCOMPARE(r.resolver.accountChecks, 2);
        QVERIFY(!r.resolver.checkedAccounts.last().askLogin);
        QVERIFY(r.join->loginCheck(solver, {}).checking);
        QTRY_VERIFY_WITH_TIMEOUT(!r.join->loginCheck(solver, {}).checking, 10000);
        QVERIFY(r.join->loginCheck(solver, {}).at > 0);
        QVERIFY(r.join->loginCheck(solver, {}).error.isEmpty());
        // a failed check tells why, and is a check too
        r.join->answerPuzzle(asked.at(0).at(1).toULongLong(), {});
        QTRY_COMPARE_WITH_TIMEOUT(r.join->loginCheck(cap, QStringLiteral("u")).error, QStringLiteral("captcha"), 10000);
        r.join->checkStaleAccounts();
        QCOMPARE(r.resolver.accountChecks, 2);
    }

    /// JD tells no total (max = left): the login's recent peak stands in; a told total stays
    void account_trafficPeakWhenNoMax()
    {
        Rig r;
        const QString host = QStringLiteral("peak.example");
        r.resolver.premiumHosts = {host};
        r.resolver.traffic[host] = {38, 38};
        r.prefs.accounts = {{host, QStringLiteral("u"), QStringLiteral("p")}};
        QVERIFY(r.start(true));   // its check at start answers later
        QHash<QString, qint64> peaks{{host, 150}};
        r.join->setTrafficPeak([&peaks](const QString& h, const QString&, qint64 left) {
            qint64& p = peaks[h];
            p = std::max(p, left);
            return p;
        });
        QSignalSpy spy(r.join.get(), &Ed3kHosterJoin::accountChecked);
        QTRY_VERIFY_WITH_TIMEOUT(r.join->ownAccount(host) && r.join->ownAccount(host)->known, 10000);
        QCOMPARE(r.join->ownAccount(host)->trafficLeft, qint64(38));
        QCOMPARE(r.join->ownAccount(host)->trafficMax, qint64(150));
        QTRY_VERIFY_WITH_TIMEOUT(!spy.isEmpty(), 10000);
        QCOMPARE(spy.size(), 1);   // one answer told, the corrected one
        QCOMPARE(spy.last().at(2).value<ResolverEvent>().trafficMax, qint64(150));

        // a total JD tells wins
        r.resolver.traffic[host] = {38, 100};
        spy.clear();
        r.join->checkAccount(host, QStringLiteral("u"), {});
        QTRY_VERIFY_WITH_TIMEOUT(!spy.isEmpty(), 10000);
        QCOMPARE(spy.last().at(2).value<ResolverEvent>().trafficMax, qint64(100));
    }

    /// a limited login's traffic is asked before a download starts, once for many of them
    void account_trafficAskedOnceForManyStarts()
    {
        Rig r;
        const QString host = QStringLiteral("prem.example");
        r.resolver.hosts += host;
        r.resolver.premiumHosts = {host};
        r.resolver.traffic[host] = {100, 200};
        r.prefs.accounts = {{host, QStringLiteral("u"), QStringLiteral("p")}};
        QVERIFY(r.start(true));
        QTRY_VERIFY_WITH_TIMEOUT(r.join->ownAccount(host) && r.join->ownAccount(host)->known, 10000);
        QCOMPARE(r.resolver.accountChecks, 1);
        r.join->setTrafficTtlForTests(3000);
        QTest::qWait(3100);
        r.resolver.traffic[host] = {60, 200};
        QList<quint32> ids;
        for (const char* link : {"https://prem.example/f/1", "https://prem.example/f/2", "https://prem.example/f/3"})
            ids += r.join->addLinks(QString::fromLatin1(link));
        QCOMPARE(ids.size(), 3);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->ownAccount(host)->trafficLeft, qint64(60), 10000);
        QCOMPARE(r.resolver.accountChecks, 2);
        // none of them waits on: each was opened after the answer
        QTRY_VERIFY_WITH_TIMEOUT(std::ranges::none_of(ids, [&](quint32 id) {
            return r.state(id) == Ed3kHosterJoin::State::Queued || r.state(id) == Ed3kHosterJoin::State::Checking;
        }), 20000);
    }

    /// a login needs a confirmation code: the check waits, the user's code finishes it; a Check
    /// meanwhile starts no second login; a download's ask goes to the stored login too
    void account_confirmationCode()
    {
        Rig r;
        r.resolver.codeHosts = {QStringLiteral("code.example")};
        r.prefs.accounts = {{QStringLiteral("code.example"), QStringLiteral("u"), QStringLiteral("p")}};
        QVERIFY(r.start(true));
        QSignalSpy spy(r.join.get(), &Ed3kHosterJoin::accountChecked);
        const auto got = [&spy](ResolverEvent::Kind kind) {
            int n = 0;
            for (const QList<QVariant>& args : spy)
                if (args.at(2).value<ResolverEvent>().kind == kind && args.at(0).toString() == u"code.example"
                    && args.at(1).toString() == u"u")
                    ++n;
            return n;
        };
        // the background check at start asks too
        QTRY_COMPARE_WITH_TIMEOUT(got(ResolverEvent::Kind::Code), 1, 10000);
        QCOMPARE(r.resolver.accountChecks, 1);
        // the user's Check: the waiting ask again, no second login
        r.join->checkAccount(QStringLiteral("code.example"), QStringLiteral("u"), {});
        QCOMPARE(got(ResolverEvent::Kind::Code), 2);
        QCOMPARE(r.resolver.accountChecks, 1);
        const auto ev = spy.last().at(2).value<ResolverEvent>();
        QVERIFY(!ev.isFinal());
        QVERIFY(ev.text.contains(QStringLiteral("new sign")));
        // another login has no check waiting
        QVERIFY(!r.join->answerAccountCode(QStringLiteral("code.example"), QStringLiteral("other"), QStringLiteral("1")));
        QVERIFY(r.join->answerAccountCode(QStringLiteral("code.example"), QStringLiteral("u"), QStringLiteral(" 726076 ")));
        QTRY_COMPARE_WITH_TIMEOUT(got(ResolverEvent::Kind::Account), 1, 10000);
        QVERIFY(spy.last().at(2).value<ResolverEvent>().valid);
        QCOMPARE(r.resolver.codesGot, QStringList{QStringLiteral("726076")});
        // answered once: no more answers taken
        QVERIFY(!r.join->answerAccountCode(QStringLiteral("code.example"), QStringLiteral("u"), QStringLiteral("1")));

        // a download logging in (any other task): named by the stored login, its site's other name too
        ResolverEvent c;
        c.kind = ResolverEvent::Kind::Code;
        c.host = QStringLiteral("www.code.example");
        c.user = QStringLiteral("u");
        c.timeoutS = 600;
        constexpr Ed3kResolver::TaskId kDownload = 9001;
        r.resolver.emitLater(kDownload, c);
        QTRY_COMPARE_WITH_TIMEOUT(got(ResolverEvent::Kind::Code), 3, 10000);
        QVERIFY(r.join->answerAccountCode(QStringLiteral("code.example"), QStringLiteral("u"), QStringLiteral("42")));
        QCOMPARE(r.resolver.codeAnswered.last(), kDownload);
        // an unknown login is cancelled at once
        c.user = QStringLiteral("nobody");
        c.host = QStringLiteral("elsewhere.example");
        r.resolver.emitLater(kDownload + 1, c);
        QTRY_COMPARE_WITH_TIMEOUT(r.resolver.codeAnswered.last(), kDownload + 1, 10000);
    }

    /// a login captcha (k2s.cc, tezfiles.com): the check tells it is being solved, a puzzle with its
    /// page comes, a Check meanwhile starts no second login; the answer finishes the check, a
    /// skipped one says nothing about the login; another password replaces the waiting check
    void account_loginCaptcha()
    {
        Rig r;
        const QString host = QStringLiteral("cap.example");
        const QString u = QStringLiteral("u");
        r.resolver.captchaHosts = {host};
        r.prefs.accounts = {{host, u, QStringLiteral("p")}};
        QVERIFY(r.start(true));
        QSignalSpy spy(r.join.get(), &Ed3kHosterJoin::accountChecked);
        QSignalSpy asked(r.join.get(), &Ed3kHosterJoin::puzzleAsked);
        QSignalSpy ended(r.join.get(), &Ed3kHosterJoin::puzzleEnded);
        // the background check at start
        QTRY_COMPARE_WITH_TIMEOUT(asked.count(), 1, 10000);
        QCOMPARE(spy.last().at(2).value<ResolverEvent>().kind, ResolverEvent::Kind::Status);
        QCOMPARE(asked.at(0).at(0).toUInt(), 0u);
        QVERIFY(asked.at(0).at(6).toString().startsWith(QStringLiteral("https://cap.example/")));
        QCOMPARE(asked.at(0).at(7).toString(), u);
        // the user's Check: told it waits, no second login
        r.join->checkAccount(host, u, {});
        QCOMPARE(spy.last().at(2).value<ResolverEvent>().text, QStringLiteral("puzzle"));
        QCOMPARE(r.resolver.accountChecks, 1);
        r.join->answerPuzzle(asked.at(0).at(1).toULongLong(), {});
        QTRY_COMPARE_WITH_TIMEOUT(spy.last().at(2).value<ResolverEvent>().code, QStringLiteral("captcha"), 10000);
        QCOMPARE(ended.count(), 1);
        // again, now with another password while it waits: the old check goes
        r.join->checkAccount(host, u, {});
        QTRY_COMPARE_WITH_TIMEOUT(asked.count(), 2, 10000);
        QVERIFY(r.resolver.cancelled.isEmpty());
        r.join->checkAccount(host, u, QStringLiteral("p2"));
        QCOMPARE(r.resolver.cancelled.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(asked.count(), 3, 10000);
        r.join->answerPuzzle(asked.at(2).at(1).toULongLong(), QStringLiteral("03AGdBq"));
        QTRY_COMPARE_WITH_TIMEOUT(spy.last().at(2).value<ResolverEvent>().kind, ResolverEvent::Kind::Account, 10000);
        QVERIFY(spy.last().at(2).value<ResolverEvent>().valid);
    }

    /// the multi-hoster fails: the hoster itself is asked next, without a try counted
    void debrid_failureFallsBackToHoster()
    {
        Rig r;
        r.resolver.debridHosts = {
            {QStringLiteral("deb.example"), {{QStringLiteral("fake.example"), {QStringLiteral("fake.example")}, QStringLiteral("working")}}}};
        r.resolver.debridFails = {QStringLiteral("deb.example")};
        r.prefs.debrid = {{QStringLiteral("deb.example"), QStringLiteral("u"), QStringLiteral("p")}};
        QVERIFY(r.start(true));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(QStringLiteral("fake.example")), 2, 10000);
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/d/2"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QVERIFY(r.resolver.openAccounts.size() >= 2);
        QCOMPARE(r.resolver.openAccounts.first()->via, QStringLiteral("deb.example"));
        QVERIFY(!r.resolver.openAccounts.last() || r.resolver.openAccounts.last()->via.isEmpty());
        // skipped for that hoster now; the account itself still counts for others
        QCOMPARE(r.join->accountTier(QStringLiteral("fake.example")), 0);
        QCOMPARE(r.join->debridSummaries().first().working, 0);
    }

    /// two multi-hosters: the second takes over when the first fails
    void debrid_nextAccountAfterFailure()
    {
        Rig r;
        const QList<DebridHost> fake{{QStringLiteral("fake.example"), {QStringLiteral("fake.example")}, QStringLiteral("working")}};
        r.resolver.debridHosts = {{QStringLiteral("a.example"), fake}, {QStringLiteral("b.example"), fake}};
        r.resolver.debridFails = {QStringLiteral("a.example")};
        r.prefs.debrid = {{QStringLiteral("a.example"), QStringLiteral("u"), QStringLiteral("p")},
                          {QStringLiteral("b.example"), QStringLiteral("u"), QStringLiteral("p")}};
        QVERIFY(r.start(true));
        QTRY_VERIFY_WITH_TIMEOUT(r.join->debridSummaries().size() == 2 && r.join->debridSummaries()[1].known, 10000);
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/d/3"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QStringList vias;
        for (const auto& a : std::as_const(r.resolver.openAccounts))
            vias << (a ? a->via : QString());
        QCOMPARE(vias.first(), QStringLiteral("a.example"));
        QCOMPARE(vias.last(), QStringLiteral("b.example"));
    }

    /// the hoster's own premium login first (JD's order); a used-up quota, a host not working,
    /// the switch off or a resolver without multi-hosters: never through one
    void debrid_notUsed()
    {
        Rig r;
        r.resolver.hosts += {QStringLiteral("prem.example"), QStringLiteral("quota.example"), QStringLiteral("down.example")};
        r.resolver.premiumHosts = {QStringLiteral("prem.example")};
        DebridHost quota{QStringLiteral("quota.example"), {QStringLiteral("quota.example")}, QStringLiteral("working")};
        quota.linksLeft = 0;
        DebridHost down{QStringLiteral("down.example"), {QStringLiteral("down.example")}, QStringLiteral("deactivated_multihost")};
        r.resolver.debridHosts = {
            {QStringLiteral("deb.example"),
             {{QStringLiteral("prem.example"), {QStringLiteral("prem.example")}, QStringLiteral("working")}, quota, down,
              {QStringLiteral("fake.example"), {QStringLiteral("fake.example")}, QStringLiteral("working")}}}};
        r.prefs.accounts = {{QStringLiteral("prem.example"), QStringLiteral("u"), QStringLiteral("p")}};
        r.prefs.debrid = {{QStringLiteral("deb.example"), QStringLiteral("u"), QStringLiteral("p")}};
        QVERIFY(r.start(true));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(QStringLiteral("fake.example")), 2, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(QStringLiteral("prem.example")), 2, 10000);
        QCOMPARE(r.join->accountTier(QStringLiteral("quota.example")), 0);
        QCOMPARE(r.join->accountTier(QStringLiteral("down.example")), 0);
        QCOMPARE(r.join->debridSummaries().first().working, 2);
        const auto ids = r.join->addLinks(QStringLiteral("https://prem.example/d/4"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QVERIFY(r.resolver.openAccounts.last());
        QVERIFY(r.resolver.openAccounts.last()->via.isEmpty());
        QCOMPARE(r.resolver.openAccounts.last()->user, QStringLiteral("u"));
        // switched off; then a resolver that cannot
        r.prefs.debridEnabled = false;
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        QCOMPARE(r.join->accountTier(QStringLiteral("fake.example")), 0);
        r.prefs.debridEnabled = true;
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        QCOMPARE(r.join->accountTier(QStringLiteral("fake.example")), 2);
        r.resolver.debrid = false;
        QCOMPARE(r.join->accountTier(QStringLiteral("fake.example")), 0);
    }

    /// a login stored under one domain of a hoster counts for its others (JD's aliases)
    void rank_accountOnAlias()
    {
        Rig r;
        r.resolver.hosts += {QStringLiteral("rapidgator.net"), QStringLiteral("rg.to")};
        r.resolver.siteGroups = {{QStringLiteral("rapidgator.net"), QStringLiteral("rg.to")}};
        r.resolver.premiumHosts = {QStringLiteral("rg.to")};
        r.prefs.accounts = {{QStringLiteral("rg.to"), QStringLiteral("u"), QStringLiteral("p")}};
        QVERIFY(r.start(true));
        QTRY_COMPARE_WITH_TIMEOUT(r.join->accountTier(QStringLiteral("rapidgator.net")), 2, 10000);
        QCOMPARE(r.join->accountTier(QStringLiteral("www.rapidgator.net")), 2);
        QCOMPARE(r.join->accountTier(QStringLiteral("rg.to")), 2);
        QCOMPARE(r.join->accountTier(QStringLiteral("fake.example")), 0);
        // unchecked mirrors: the URL's own domain is enough
        const QString none = QStringLiteral("https://fake.example/a/1");
        const QString rg = QStringLiteral("https://rapidgator.net/file/1");
        QCOMPARE(r.join->rankMirrors({none, rg}), (QStringList{rg, none}));
    }

    /// link checks: at most checkMaxPerHost at one hoster, others go on beside them
    void probe_limits_perHost()
    {
        Rig r;
        r.resolver.hosts += {QStringLiteral("a.example"), QStringLiteral("b.example")};
        r.resolver.checkDelayMs = 300;
        r.prefs.checkMaxParallel = 30;
        r.prefs.checkMaxPerHost = 2;
        QVERIFY(r.start(true));
        CheckSpy spy(*r.join);
        QStringList urls;
        for (int i = 0; i < 5; ++i)
            urls << QStringLiteral("https://a.example/l/%1").arg(i) << QStringLiteral("https://b.example/l/%1").arg(i);
        QVERIFY(r.join->checkLinks(urls));
        for (const QString& u : std::as_const(urls))
            QTRY_COMPARE_WITH_TIMEOUT(spy.status(u), Ed3kHosterJoin::LinkStatus::Online, 30000);
        QCOMPARE(r.resolver.maxRunningChecks.value(QStringLiteral("a.example")), 2);
        QCOMPARE(r.resolver.maxRunningChecks.value(QStringLiteral("b.example")), 2);
        QCOMPARE(r.resolver.maxRunningAll, 4);
    }

    /// link checks: at most checkMaxParallel in all
    void probe_limits_parallel()
    {
        Rig r;
        r.resolver.checkDelayMs = 300;
        r.prefs.checkMaxParallel = 3;
        r.prefs.checkMaxPerHost = 5;
        QVERIFY(r.start(true));
        CheckSpy spy(*r.join);
        QStringList urls;
        for (int i = 0; i < 7; ++i)
            urls << QStringLiteral("https://fake.example/m/%1").arg(i);
        QVERIFY(r.join->checkLinks(urls));
        for (const QString& u : std::as_const(urls))
            QTRY_COMPARE_WITH_TIMEOUT(spy.status(u), Ed3kHosterJoin::LinkStatus::Online, 30000);
        QCOMPARE(r.resolver.maxRunningAll, 3);
    }

    /// a stream that broke goes on where the core's hash stands: the part file the resolver
    /// gets holds the real bytes up to there (JD checks the file's hash at the end)
    void resume_rootless_goesOnFromHash()
    {
        Rig r;
        r.resolver.data = content(3 * 1024 * 1024 + 77);
        r.resolver.breakAt = 1800 * 1024;
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/r1"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QCOMPARE(r.resolver.opens, 2);
        QVERIFY2(r.resolver.lastHave >= 1024 * 1024, qPrintable(QString::number(r.resolver.lastHave)));
        QCOMPARE(r.resolver.lastPrefill, r.resolver.data.left(qsizetype(r.resolver.lastHave)));
        QFile f(r.join->item(ids[0])->file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), r.resolver.data);
    }

    /// a hoster that cannot resume: the bytes come again from 0 and the core hashes again
    void resume_refused_startsOver()
    {
        Rig r;
        r.resolver.data = content(3 * 1024 * 1024 + 77);
        r.resolver.breakAt = 1800 * 1024;
        r.resolver.refuseResume = true;
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/r2"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QCOMPARE(r.resolver.opens, 2);
        QVERIFY(r.resolver.lastHave > 0);
        QFile f(r.join->item(ids[0])->file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), r.resolver.data);
    }

    /// a rootless item stopped mid-way: its kept bytes (wholeAt in the .met) are hashed again
    /// and the link goes on there after the restart; a part file shorter than that starts over
    void resume_rootless_afterRestart()
    {
        const QByteArray data = content(3 * 1024 * 1024 + 77);
        const std::uint64_t kept = 1024 * 1024;
        const auto writeRootless = [&](const QString& dir, const QString& key, const QString& url, qsizetype onDisk) {
            QDir().mkpath(dir);
            QFile part(QDir(dir).filePath(key + QStringLiteral(".hoster.part")));
            if (!part.open(QIODevice::WriteOnly) || part.write(data.left(onDisk)) < 0)
                return false;
            part.close();
            const QJsonObject o{{QStringLiteral("format"), QStringLiteral("ed3k-hoster-met")},
                                {QStringLiteral("v"), 1},
                                {QStringLiteral("url"), url},
                                {QStringLiteral("host"), QStringLiteral("fake.example")},
                                {QStringLiteral("name"), QStringLiteral("movie.bin")},
                                {QStringLiteral("size"), qint64(data.size())},
                                {QStringLiteral("state"), int(Ed3kHosterJoin::State::Downloading)},
                                {QStringLiteral("wholeAt"), qint64(kept)}};
            QFile met(part.fileName() + QStringLiteral(".met"));
            return met.open(QIODevice::WriteOnly) && met.write(QJsonDocument(o).toJson()) > 0;
        };
        {
            Rig r;
            r.resolver.data = data;
            const QString url = QStringLiteral("https://fake.example/f/rr1");
            // a bit more on disk than kept: what is past wholeAt comes again
            QVERIFY(writeRootless(r.tmp.filePath(QStringLiteral("temp")), QStringLiteral("00000000000000b1"), url, qsizetype(kept) + 5000));
            QVERIFY(r.start(true));
            const quint32 id = idOf(*r.join, url);
            QVERIFY(id != 0);
            QCOMPARE(r.join->item(id)->done, kept);
            // the rehash shows as such while Checking, not as a check of the link
            bool hashingShown = r.join->item(id)->reason == Ed3kHosterJoin::Reason::HashingKept;
            QObject::connect(r.join.get(), &Ed3kHosterJoin::itemChanged, r.join.get(), [&](quint32 changed) {
                if (const auto it = r.join->item(changed); it && it->reason == Ed3kHosterJoin::Reason::HashingKept) {
                    hashingShown = true;
                    QCOMPARE(it->state, Ed3kHosterJoin::State::Checking);
                }
            });
            QTRY_COMPARE_WITH_TIMEOUT(r.state(id), Ed3kHosterJoin::State::Complete, 60000);
            QVERIFY(hashingShown);
            QCOMPARE(r.resolver.opens, 1);
            QCOMPARE(r.resolver.lastHave, kept);
            QCOMPARE(r.resolver.lastPrefill, data.left(qsizetype(kept)));
            const auto item = *r.join->item(id);
            QVERIFY(!item.rootHex.isEmpty());
            QFile f(item.file);
            QVERIFY(f.open(QIODevice::ReadOnly));
            QCOMPARE(f.readAll(), data);
        }
        {
            Rig r;
            r.resolver.data = data;
            const QString url = QStringLiteral("https://fake.example/f/rr2");
            QVERIFY(writeRootless(r.tmp.filePath(QStringLiteral("temp")), QStringLiteral("00000000000000b2"), url, 1000));
            QVERIFY(r.start(true));
            const quint32 id = idOf(*r.join, url);
            QVERIFY(id != 0);
            QCOMPARE(r.join->item(id)->done, std::uint64_t(0));
            QTRY_COMPARE_WITH_TIMEOUT(r.state(id), Ed3kHosterJoin::State::Complete, 60000);
            QCOMPARE(r.resolver.lastHave, std::uint64_t(0));
            QFile f(r.join->item(id)->file);
            QVERIFY(f.open(QIODevice::ReadOnly));
            QCOMPARE(f.readAll(), data);
        }
    }

    /// stopped while its checksum is checked, all bytes there: hashed again after the restart and
    /// the last block read, not the whole file
    void resume_stoppedWhenWhole()
    {
        Rig r;
        r.resolver.data = content(3 * 1024 * 1024 + 77);
        const QString url = QStringLiteral("https://fake.example/f/rw1");
        r.resolver.hashes[url] = {QStringLiteral("md5"),
                                  QString::fromLatin1(QCryptographicHash::hash(r.resolver.data, QCryptographicHash::Md5).toHex())};
        QVERIFY(r.start(true));
        bool stopped = false;
        QObject::connect(r.join.get(), &Ed3kHosterJoin::itemChanged, r.join.get(), [&](quint32 id) {
            if (stopped || r.join->item(id)->reason != Ed3kHosterJoin::Reason::HashChecking)
                return;
            stopped = true;
            QMetaObject::invokeMethod(r.join.get(), [&] { r.join->stop(); }, Qt::QueuedConnection);
        });
        const auto ids = r.join->addLinks(url);
        QCOMPARE(ids.size(), 1);
        const std::uint64_t kept = 3 * 1024 * 1024;
        QTRY_VERIFY_WITH_TIMEOUT(stopped && r.join->item(ids[0])->done == kept, 60000);
        QVERIFY(r.join->item(ids[0])->rootHex.isEmpty());

        r.join.reset();
        eMule::BackgroundFileWriter::instance().flush();
        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        r.join->setResolver(&r.resolver);
        r.join->setRetryCapForTests(1);
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        r.join->start();
        const quint32 id = idOf(*r.join, url);
        QVERIFY(id != 0);
        QCOMPARE(r.join->item(id)->done, kept);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(id), Ed3kHosterJoin::State::Complete, 60000);
        QCOMPARE(r.resolver.opens, 2);
        QCOMPARE(r.resolver.lastHave, kept);
        QFile f(r.join->item(id)->file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), r.resolver.data);
    }

    /// a rooted item saved with verified blocks goes on after them, without a new lookup
    void resume_rooted_afterBlocksHeld()
    {
        Rig r;
        // as if stopped with 6 blocks of 256 KiB held under the root: part file and .met in Temp
        const QByteArray data = content(3 * 1024 * 1024 + 77);
        const QString url = QStringLiteral("https://fake.example/f/r3");
        QVERIFY(writeHeld(r.tmp.filePath(QStringLiteral("temp")), QStringLiteral("00000000000000a3"), url, data, 6));
        QVERIFY(r.start(true));
        const quint32 id = idOf(*r.join, url);
        QVERIFY(id != 0);
        QCOMPARE(r.join->item(id)->done, std::uint64_t(6 * 256 * 1024));
        QTRY_COMPARE_WITH_TIMEOUT(r.resolver.opens, 1, 20000);
        QCOMPARE(r.resolver.lastHave, std::uint64_t(6 * 256 * 1024));
        QCOMPARE(r.resolver.lastPrefill, data.left(6 * 256 * 1024));
        QVERIFY(r.join->item(id)->verified);
    }

    /// stopped as the last block landed: done at the next start, the hoster not asked
    void resume_rooted_everyBlockHeld()
    {
        Rig r;
        const QByteArray data = content(3 * 256 * 1024);
        const QString url = QStringLiteral("https://fake.example/f/r4");
        const auto h = test::localHashOf(data);
        const QString rootHex = QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(h.root.bytes.data()), 32).toHex());
        QVERIFY(writeHeld(r.tmp.filePath(QStringLiteral("temp")), QStringLiteral("00000000000000a4"), url, data, 3, false, rootHex));
        QVERIFY(r.start(true));
        const quint32 id = idOf(*r.join, url);
        QVERIFY(id != 0);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(id), Ed3kHosterJoin::State::Complete, 20000);
        QCOMPARE(r.resolver.opens, 0);
        QFile f(r.join->item(id)->file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), data);
    }

    /// a background scan's items go on by priority, not in folder order
    void start_backgroundScanByPriority()
    {
        Rig r;
        const QByteArray data = content(3 * 1024 * 1024 + 77);
        const QString temp = r.tmp.filePath(QStringLiteral("temp"));
        const auto url = [](int i) { return QStringLiteral("https://fake.example/f/prio%1").arg(i); };
        for (int i = 0; i < 4; ++i) {
            const QString key = QStringLiteral("%1").arg(i, 16, 16, QLatin1Char('0'));
            QVERIFY(writeHeld(temp, key, url(i), data, 6));
            QFile met(QDir(temp).filePath(key + QStringLiteral(".hoster.part.met")));
            QVERIFY(met.open(QIODevice::ReadOnly));
            QJsonObject o = QJsonDocument::fromJson(met.readAll()).object();
            met.close();
            o[QStringLiteral("prio")] = i == 3 ? 3 : i == 2 ? 1 : 0;
            QVERIFY(met.open(QIODevice::WriteOnly | QIODevice::Truncate));
            met.write(QJsonDocument(o).toJson());
        }
        QVERIFY(r.session.start(loopback(r.tmp.filePath(QStringLiteral("cfg")))));
        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        r.join->setBackgroundScans(true);
        r.join->setResolver(&r.resolver);
        QStringList begun;
        QObject::connect(r.join.get(), &Ed3kHosterJoin::itemChanged, r.join.get(), [&](quint32 id) {
            if (const auto it = r.join->item(id); it && it->state == Ed3kHosterJoin::State::Matching && !begun.contains(it->url))
                begun << it->url;
        });
        r.prefs.enabled = true;
        r.join->setConfig(r.prefs, temp, r.tmp.filePath(QStringLiteral("incoming")));
        r.join->start();
        QTRY_COMPARE_WITH_TIMEOUT(begun.size(), 4, 20000);
        QCOMPARE(begun, (QStringList{url(3), url(2), url(0), url(1)}));
    }

    void stop_keepsQueuedWritesAtShutdown_data()
    {
        QTest::addColumn<bool>("keepWrites");
        QTest::addColumn<int>("hashSaveDelay");
        QTest::newRow("queued writes land") << true << 60;
        QTest::newRow("queued writes dropped") << false << 60;
        QTest::newRow("hash state never saved") << false << 0;   // hashed again from the file
    }

    /// ed3kHosterKeepWritesAtStop: a shutdown mid-download lands the queued writes and counts
    /// them; the restart goes on from what was kept, the file whole and right
    /// (keepWrites off: what was written by then). Rootless: from the last whole block written,
    /// also when the core had hashed past it
    void stop_keepsQueuedWritesAtShutdown()
    {
        QFETCH(bool, keepWrites);
        QFETCH(int, hashSaveDelay);
        Rig r;
        r.resolver.data = content(5 * 1024 * 1024 + 77);
        r.prefs.keepWritesAtStop = keepWrites;
        r.prefs.hashSaveDelay = hashSaveDelay;
        const auto unflag = qScopeGuard([] { eMule::setShuttingDown(false); });
        QVERIFY(r.start(true));
        const QString url = QStringLiteral("https://fake.example/f/kw1");
        const auto ids = r.join->addLinks(url);
        QCOMPARE(ids.size(), 1);
        const quint32 id = ids[0];
        // done counts written bytes only (no signal per write): looked at every ms
        bool ran = false;
        std::uint64_t kept = 0;
        QTimer poll;
        QObject::connect(&poll, &QTimer::timeout, r.join.get(), [&] {
            if (ran || r.join->item(id)->done < 1024 * 1024)
                return;
            ran = true;
            poll.stop();
            eMule::setShuttingDown(true);
            r.join->stop();
            eMule::setShuttingDown(false);
            kept = r.join->item(id)->done;
        });
        poll.start(1);
        QTRY_VERIFY_WITH_TIMEOUT(ran, 20000);
        QVERIFY(kept >= 1024 * 1024);
        QVERIFY(kept < std::uint64_t(r.resolver.data.size()));

        r.join.reset();
        eMule::BackgroundFileWriter::instance().flush();
        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        r.join->setResolver(&r.resolver);
        r.join->setRetryCapForTests(1);
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        r.join->start();
        const quint32 again = idOf(*r.join, url);
        QVERIFY(again != 0);
        const std::uint64_t from = r.join->item(again)->done;
        // was: from >= 1 MiB && from <= kept; nothing left when the core was ahead of the writes
        QCOMPARE(from, kept / (256 * 1024) * (256 * 1024));
        bool rehashed = r.join->item(again)->reason == Ed3kHosterJoin::Reason::HashingKept;
        QObject::connect(r.join.get(), &Ed3kHosterJoin::itemChanged, r.join.get(), [&](quint32 changed) {
            if (const auto it = r.join->item(changed); it && it->reason == Ed3kHosterJoin::Reason::HashingKept)
                rehashed = true;
        });
        QTRY_COMPARE_WITH_TIMEOUT(r.state(again), Ed3kHosterJoin::State::Complete, 60000);
        QCOMPARE(r.resolver.lastHave, from);
        QCOMPARE(rehashed, hashSaveDelay == 0);
        QFile f(r.join->item(again)->file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), r.resolver.data);
    }

    /// #224: the root of a rooted item served from disk here (Shared Files, another network's
    /// file): its blocks are copied, the link never opened (no wait, puzzle, quota)
    void localCopy_completesWithoutTheLink()
    {
        Rig r;
        const QByteArray data = content(3 * 1024 * 1024 + 77);
        const auto h = eMule::ed3k::test::localHashOf(data);
        const QString rootHex = QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(h.root.bytes.data()), 32).toHex());
        const QString url = QStringLiteral("https://fake.example/f/lc1");
        QVERIFY(writeHeld(r.tmp.filePath(QStringLiteral("temp")), QStringLiteral("00000000000000d1"), url, data, 2, false, rootHex));
        const QString copy = r.tmp.filePath(QStringLiteral("shared/held.bin"));
        QVERIFY(QDir().mkpath(QFileInfo(copy).path()));
        {
            QFile f(copy);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(data), data.size());
        }
        QVERIFY(r.session.start(loopback(r.tmp.filePath(QStringLiteral("cfg")))));
        eMule::ed3k::test::LocalSharer local(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        local.start();
        QVERIFY(local.shareFile(copy, data));
        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        r.join->setResolver(&r.resolver);
        r.prefs.enabled = true;
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        r.join->start();
        const quint32 id = idOf(*r.join, url);
        QVERIFY(id != 0);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(id), Ed3kHosterJoin::State::Complete, 20000);
        QCOMPARE(r.resolver.opens, 0);
        QFile done(r.join->item(id)->file);
        QVERIFY2(done.open(QIODevice::ReadOnly), qPrintable(done.fileName()));
        QCOMPARE(done.readAll(), data);
        r.join->stop();
    }

    /// #224: a local copy whose bytes the sharer will not serve (not verified there): nothing
    /// copied, the link opened as without it
    void localCopy_unservableOpensTheLink()
    {
        Rig r;
        const QByteArray data = content(2 * 1024 * 1024 + 5);
        const auto h = eMule::ed3k::test::localHashOf(data);
        const QString rootHex = QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(h.root.bytes.data()), 32).toHex());
        const QString url = QStringLiteral("https://fake.example/f/lc2");
        QVERIFY(writeHeld(r.tmp.filePath(QStringLiteral("temp")), QStringLiteral("00000000000000d2"), url, data, 1, false, rootHex));
        QVERIFY(r.session.start(loopback(r.tmp.filePath(QStringLiteral("cfg")))));
        eMule::ed3k::test::LocalSharer local(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        local.start();
        QVERIFY(local.shareFile(r.tmp.filePath(QStringLiteral("nothing.bin")), data, false));
        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        r.resolver.holdAfterSteps = true;   // no bytes of the link: what is there came from the copy
        r.join->setResolver(&r.resolver);
        r.prefs.enabled = true;
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        r.join->start();
        const quint32 id = idOf(*r.join, url);
        QVERIFY(id != 0);
        QTRY_COMPARE_WITH_TIMEOUT(r.resolver.opens, 1, 20000);
        QCOMPARE(r.join->item(id)->done, std::uint64_t(256 * 1024));
        r.join->stop();
    }

    /// an unfinished item is its part file and .met in Temp: copied to another node's temp dir
    /// (any of them) it goes on there; removed, both go
    void copiedItem_goesOnElsewhere()
    {
        const QByteArray data = content(3 * 1024 * 1024 + 77);
        const QString url = QStringLiteral("https://fake.example/f/cp");
        Rig a;
        QVERIFY(writeHeld(a.tmp.filePath(QStringLiteral("temp")), QStringLiteral("00000000000000c1"), url, data, 6, true));
        QVERIFY(a.start(true));
        const quint32 id = idOf(*a.join, url);
        QVERIFY(id != 0);
        QCOMPARE(a.state(id), Ed3kHosterJoin::State::Paused);
        a.join->stop();
        eMule::BackgroundFileWriter::instance().flush();   // the .met is queued (report 43)
        const QString part = a.join->item(id)->file;
        QVERIFY(part.endsWith(QStringLiteral("00000000000000c1.hoster.part")));
        QVERIFY(QFileInfo::exists(part + QStringLiteral(".met")));

        Rig b;
        const QString temp2 = b.tmp.filePath(QStringLiteral("temp2"));
        QVERIFY(QDir().mkpath(temp2));
        QVERIFY(QFile::copy(part, QDir(temp2).filePath(QFileInfo(part).fileName())));
        QVERIFY(QFile::copy(part + QStringLiteral(".met"), QDir(temp2).filePath(QFileInfo(part).fileName() + QStringLiteral(".met"))));
        QVERIFY(b.session.start(loopback(b.tmp.filePath(QStringLiteral("cfg")))));
        b.join = std::make_unique<Ed3kHosterJoin>(b.session, b.tmp.filePath(QStringLiteral("cfg")));
        b.join->setResolver(&b.resolver);
        b.prefs.enabled = true;
        b.join->setConfig(b.prefs, QStringList{b.tmp.filePath(QStringLiteral("temp")), temp2},
                          b.tmp.filePath(QStringLiteral("incoming")));
        b.join->start();
        const quint32 bid = idOf(*b.join, url);
        QVERIFY(bid != 0);
        const auto it = *b.join->item(bid);
        QCOMPARE(it.state, Ed3kHosterJoin::State::Paused);
        QCOMPARE(it.done, std::uint64_t(6 * 256 * 1024));
        QCOMPARE(it.name, QStringLiteral("held.bin"));
        QCOMPARE(it.mirrors, QStringList{QStringLiteral("https://fake.example/f/cp-mirror")});
        QCOMPARE(it.package, QStringLiteral("Pack"));
        QVERIFY(it.packageId != 0);
        QCOMPARE(it.file, QDir(temp2).filePath(QFileInfo(part).fileName()));
        b.join->resume(bid);
        QTRY_COMPARE_WITH_TIMEOUT(b.resolver.opens, 1, 20000);
        QCOMPARE(b.resolver.lastHave, std::uint64_t(6 * 256 * 1024));
        // a copy already taken up is not a second item
        b.join->setConfig(b.prefs, QStringList{b.tmp.filePath(QStringLiteral("temp")), temp2},
                          b.tmp.filePath(QStringLiteral("incoming")));
        QCOMPARE(b.join->items().size(), 1);
        b.join->remove(bid, false);
        // removed on the writer threads
        QTRY_VERIFY(!QFileInfo::exists(it.file));
        QTRY_VERIFY((eMule::BackgroundFileWriter::instance().flush(), !QFileInfo::exists(it.file + QStringLiteral(".met"))));
    }

    /// "Move to" (#187): a paused item's part and .met go to the new folder and stay paused;
    /// a restart with that folder among the temp dirs finds it, and it goes on from its blocks
    void move_pausedItemGoesOnInNewFolder()
    {
        Rig r;
        r.resolver.data = content(3 * 1024 * 1024 + 77);
        const QString url = QStringLiteral("https://fake.example/f/mv1");
        const QString temp = r.tmp.filePath(QStringLiteral("temp"));
        QVERIFY(writeHeld(temp, QStringLiteral("00000000000000d1"), url, r.resolver.data, 6, true));
        QVERIFY(r.start(true));
        const quint32 id = idOf(*r.join, url);
        QVERIFY(id != 0);
        QCOMPARE(r.state(id), Ed3kHosterJoin::State::Paused);
        const QString oldPart = r.join->item(id)->file;
        const QString disk2 = r.tmp.filePath(QStringLiteral("disk2"));
        const QString pkgDir = QDir(disk2).filePath(r.join->item(id)->package);   // held item: package "Pack"
        QVERIFY(!r.join->item(id)->package.isEmpty());
        const QString newPart = QDir(pkgDir).filePath(QFileInfo(oldPart).fileName());

        QCOMPARE(r.join->moveTo(id, disk2), QString());
        QCOMPARE(r.join->moveTo(id, disk2), QStringLiteral("busy"));   // one move at a time
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(id)->file, newPart, 10000);
        eMule::BackgroundFileWriter::instance().flush();
        QVERIFY(QFileInfo::exists(newPart + QStringLiteral(".met")));
        QVERIFY(!QFileInfo::exists(oldPart));
        QVERIFY(!QFileInfo::exists(oldPart + QStringLiteral(".met")));
        QCOMPARE(r.state(id), Ed3kHosterJoin::State::Paused);
        {
            QFile f(newPart);
            QVERIFY(f.open(QIODevice::ReadOnly));
            QCOMPARE(f.readAll(), r.resolver.data.left(6 * 256 * 1024));
        }

        // restarted with the folder as a second temp dir, as the daemon keeps it
        r.join->stop();
        r.join.reset();
        eMule::BackgroundFileWriter::instance().flush();
        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        r.join->setResolver(&r.resolver);
        r.join->setConfig(r.prefs, QStringList{temp, pkgDir}, r.tmp.filePath(QStringLiteral("incoming")));
        r.join->start();
        const quint32 again = idOf(*r.join, url);
        QVERIFY(again != 0);
        QCOMPARE(r.join->item(again)->file, newPart);
        QCOMPARE(r.join->item(again)->done, std::uint64_t(6 * 256 * 1024));
        // goes on after the moved blocks (the held root is made up: it never completes)
        r.join->resume(again);
        QTRY_COMPARE_WITH_TIMEOUT(r.resolver.opens, 1, 20000);
        QCOMPARE(r.resolver.lastHave, std::uint64_t(6 * 256 * 1024));
        QCOMPARE(r.resolver.lastPrefill, r.resolver.data.left(6 * 256 * 1024));
    }

    /// a running item pauses for the move and goes on in the new folder by itself
    void move_runningItemGoesOnThere()
    {
        Rig r;
        r.resolver.data = content(3 * 1024 * 1024 + 77);
        r.resolver.breakAt = 1800 * 1024;   // the hoster says busy once: time to move
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/mv2"));
        QCOMPARE(ids.size(), 1);
        const quint32 id = ids[0];
        QTRY_VERIFY_WITH_TIMEOUT(r.join->item(id)->done >= 1024 * 1024, 20000);
        QVERIFY(r.state(id) != Ed3kHosterJoin::State::Complete);
        const QString disk2 = r.tmp.filePath(QStringLiteral("disk2"));

        QCOMPARE(r.join->moveTo(id, disk2), QString());
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(r.join->item(id)->file).absolutePath() == QDir::cleanPath(disk2)
                                     || r.state(id) == Ed3kHosterJoin::State::Complete, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(id), Ed3kHosterJoin::State::Complete, 60000);
        QVERIFY(r.resolver.opens >= 2);
        QFile f(r.join->item(id)->file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), r.resolver.data);
        QVERIFY(QDir(disk2).entryList(QDir::Files).filter(QStringLiteral(".hoster.part")).isEmpty());
    }

    /// stopped while its file moves: the move is still taken in, the item goes on after the
    /// restart from the new place (was: "moving" for good, the old path kept)
    void move_stopMeanwhile_data()
    {
        QTest::addColumn<bool>("endsWhileStopped");
        QTest::newRow("ends while stopped") << true;
        QTest::newRow("started again at once") << false;
    }
    void move_stopMeanwhile()
    {
        QFETCH(bool, endsWhileStopped);
        Rig r;
        r.resolver.data = content(3 * 1024 * 1024 + 77);
        r.resolver.breakAt = 1800 * 1024;
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/mvs"));
        QCOMPARE(ids.size(), 1);
        const quint32 id = ids[0];
        QTRY_VERIFY_WITH_TIMEOUT(r.join->item(id)->done >= 1024 * 1024, 20000);
        QVERIFY(r.state(id) != Ed3kHosterJoin::State::Complete);
        const QString disk2 = r.tmp.filePath(QStringLiteral("disk2"));
        QCOMPARE(r.join->moveTo(id, disk2), QString());
        r.join->stop();
        if (endsWhileStopped)
            QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(r.join->item(id)->file).absolutePath(), QDir::cleanPath(disk2), 5000);
        r.join->start();
        QTRY_COMPARE_WITH_TIMEOUT(r.state(id), Ed3kHosterJoin::State::Complete, 30000);
        QCOMPARE(r.join->item(id)->movePermille, -1);
        QFile f(r.join->item(id)->file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), r.resolver.data);
        QVERIFY(QDir(disk2).entryList(QDir::Files).filter(QStringLiteral(".hoster.part")).isEmpty());
    }

    /// a package's item goes into its own subfolder of the chosen folder (as a multi-file
    /// torrent does); the chosen folder is the temp dir, a restart finds the item one level down
    void move_packageGoesIntoSubfolder()
    {
        Rig r;
        r.resolver.data = content(512 * 1024);
        QVERIFY(r.start(true));
        const QString url = QStringLiteral("https://fake.example/f/mvp");
        const auto ids = r.join->addMirrored({{url}}, QStringLiteral("My Pack"), 0, {}, {}, true);
        QCOMPARE(ids.size(), 1);
        const quint32 id = ids[0];
        QCOMPARE(r.state(id), Ed3kHosterJoin::State::Paused);
        const QString disk2 = r.tmp.filePath(QStringLiteral("disk2"));
        const QString sub = QDir(disk2).filePath(QStringLiteral("My Pack"));

        QString folder;
        QCOMPARE(r.join->moveTo(id, disk2, &folder), QString());
        QCOMPARE(folder, disk2);   // the temp dir to keep, not the package subfolder
        QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(r.join->item(id)->file).absolutePath(), sub, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(id)->movePermille, -1, 10000);
        eMule::BackgroundFileWriter::instance().flush();
        QVERIFY(QFileInfo::exists(r.join->item(id)->file + QStringLiteral(".met")));
        QVERIFY(QDir(disk2).entryList(QDir::Files).isEmpty());

        // a second move to the same place: nothing to do
        QCOMPARE(r.join->moveTo(id, disk2, &folder), QString());
        QCOMPARE(QFileInfo(r.join->item(id)->file).absolutePath(), sub);

        r.join->stop();
        r.join.reset();
        eMule::BackgroundFileWriter::instance().flush();
        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        r.join->setResolver(&r.resolver);
        r.join->setConfig(r.prefs, QStringList{r.tmp.filePath(QStringLiteral("temp")), disk2},
                          r.tmp.filePath(QStringLiteral("incoming")));
        r.join->start();
        const quint32 again = idOf(*r.join, url);
        QVERIFY(again != 0);
        QCOMPARE(r.join->item(again)->package, QStringLiteral("My Pack"));
        QCOMPARE(QFileInfo(r.join->item(again)->file).absolutePath(), sub);
    }

    /// a running rootless item moved: the core's hash state kept at the pause carries it on,
    /// the bytes moved are not hashed again (no HashingKept), and the file completes whole
    void move_rootlessKeepsHashState()
    {
        Rig r;
        r.resolver.data = content(3 * 1024 * 1024 + 77);
        r.resolver.stallAt = 1600 * 1024;   // the first open stops writing, its stream stays
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/mvh"));
        QCOMPARE(ids.size(), 1);
        const quint32 id = ids[0];
        QTRY_VERIFY_WITH_TIMEOUT(r.join->item(id)->done >= std::uint64_t(r.resolver.stallAt), 20000);
        QVERIFY(r.join->item(id)->rootHex.isEmpty());
        bool rehashed = false;
        QObject::connect(r.join.get(), &Ed3kHosterJoin::itemChanged, r.join.get(), [&](quint32 changed) {
            if (const auto it = r.join->item(changed); it && it->reason == Ed3kHosterJoin::Reason::HashingKept)
                rehashed = true;
        });
        const QString disk2 = r.tmp.filePath(QStringLiteral("disk2"));
        QCOMPARE(r.join->moveTo(id, disk2), QString());
        QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(r.join->item(id)->file).absolutePath(), QDir::cleanPath(disk2), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(id), Ed3kHosterJoin::State::Complete, 60000);
        QVERIFY(!rehashed);
        QCOMPARE(r.resolver.opens, 2);
        // goes on after the whole blocks the core hashed, their bytes in the moved file
        QVERIFY2(r.resolver.lastHave >= 1024 * 1024 && r.resolver.lastHave % (256 * 1024) == 0,
                 qPrintable(QString::number(r.resolver.lastHave)));
        QCOMPARE(r.resolver.lastPrefill, r.resolver.data.left(qsizetype(r.resolver.lastHave)));
        QFile f(r.join->item(id)->file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), r.resolver.data);
    }

    /// a rootless download's hash state, saved once hashSaveDelay old (<part>.hash): a restart
    /// goes on from it, the bytes kept are not hashed again
    void restart_rootlessKeepsSavedHashState()
    {
        Rig r;
        r.prefs.hashSaveDelay = 1;
        r.resolver.data = content(3 * 1024 * 1024 + 77);
        r.resolver.stallAt = 1600 * 1024;   // the first open stops writing, its stream stays
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/rsh"));
        QCOMPARE(ids.size(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(r.join->item(ids[0])->done >= std::uint64_t(r.resolver.stallAt), 20000);
        const QString hashFile = r.join->item(ids[0])->file + QStringLiteral(".hash");
        QTRY_VERIFY_WITH_TIMEOUT((eMule::BackgroundFileWriter::instance().flush(), QFile::exists(hashFile)), 10000);
        // a restart: taken up from its .met in Temp
        r.join->stop();
        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        eMule::BackgroundFileWriter::instance().flush();
        r.join->setResolver(&r.resolver);
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        r.join->start();
        const quint32 id = idOf(*r.join, QStringLiteral("https://fake.example/f/rsh"));
        QVERIFY(id != 0);
        QVERIFY(r.join->item(id)->done >= 1024 * 1024);
        bool rehashed = r.join->item(id)->reason == Ed3kHosterJoin::Reason::HashingKept;
        QObject::connect(r.join.get(), &Ed3kHosterJoin::itemChanged, r.join.get(), [&](quint32 changed) {
            if (const auto it = r.join->item(changed); it && it->reason == Ed3kHosterJoin::Reason::HashingKept)
                rehashed = true;
        });
        QTRY_COMPARE_WITH_TIMEOUT(r.state(id), Ed3kHosterJoin::State::Complete, 60000);
        QVERIFY(!rehashed);
        QVERIFY2(r.resolver.lastHave >= 1024 * 1024 && r.resolver.lastHave % (256 * 1024) == 0,
                 qPrintable(QString::number(r.resolver.lastHave)));
        QFile f(r.join->item(id)->file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), r.resolver.data);
        QVERIFY(!QFile::exists(hashFile));   // gone with the .met at the end
    }

    /// a start and a stop that change nothing a restart goes by write no .met (hundreds of them
    /// queued on a slow mount hung the shutdown); a changed one is written
    void restart_unchangedMetIsNotWritten()
    {
        Rig r;
        const QString url = QStringLiteral("https://fake.example/f/nowr");
        r.resolver.data = content(3 * 1024 * 1024 + 77);
        r.resolver.holdAfterSteps = true;   // asked, no byte comes
        const QString temp = r.tmp.filePath(QStringLiteral("temp"));
        const auto h = eMule::ed3k::test::localHashOf(r.resolver.data);
        const QString rootHex = QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(h.root.bytes.data()), 32).toHex());
        QVERIFY(writeHeld(temp, QStringLiteral("00000000000000e7"), url, r.resolver.data, 6, false, rootHex));
        const auto run = [&](int priority) {
            r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
            r.join->setResolver(&r.resolver);
            r.join->setConfig(r.prefs, temp, r.tmp.filePath(QStringLiteral("incoming")));
            const int opens = r.resolver.opens;
            r.join->start();
            const quint32 id = idOf(*r.join, url);
            QVERIFY(id != 0);
            QTRY_COMPARE_WITH_TIMEOUT(r.resolver.opens, opens + 1, 20000);
            r.join->setPriority(id, priority);
            r.join->stop();
            eMule::BackgroundFileWriter::instance().flush();
        };
        QVERIFY(r.session.start(loopback(r.tmp.filePath(QStringLiteral("cfg")))));
        r.prefs.enabled = true;
        run(1);   // as this version writes it
        const QString met = temp + QStringLiteral("/00000000000000e7.hoster.part.met");
        const auto readMet = [&met] {
            QFile f(met);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        };
        const auto age = [&met] {
            QFile f(met);
            const QDateTime old = QDateTime::currentDateTime().addDays(-1);
            return f.open(QIODevice::ReadWrite) && f.setFileTime(old, QFileDevice::FileModificationTime);
        };
        const QByteArray before = readMet();
        QVERIFY(!before.isEmpty() && age());
        run(1);
        QCOMPARE(readMet(), before);
        QVERIFY(QFileInfo(met).lastModified().secsTo(QDateTime::currentDateTime()) > 3600);
        run(2);
        QVERIFY(QFileInfo(met).lastModified().secsTo(QDateTime::currentDateTime()) < 3600);
        QVERIFY(readMet() != before);
    }

    /// background scans (the daemon): start() lists and reads the .met files on a worker, the
    /// last run's scratch goes there too; the item comes back and completes once the scan is in
    void restart_backgroundScanTakesUpMet()
    {
        Rig r;
        r.resolver.data = content(1024 * 1024 + 33);
        r.resolver.stallAt = 600 * 1024;
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/bgs"));
        QCOMPARE(ids.size(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(r.join->item(ids[0])->done > 0, 20000);
        r.join->stop();
        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        eMule::BackgroundFileWriter::instance().flush();
        const QString scratch = r.tmp.filePath(QStringLiteral("temp/ed3k-hoster/77"));
        QVERIFY(QDir().mkpath(scratch));
        r.join->setBackgroundScans(true);
        r.join->setResolver(&r.resolver);
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        r.join->start();
        QVERIFY(r.join->isStarting());
        QVERIFY(!r.join->isStarted());
        QTRY_VERIFY_WITH_TIMEOUT(r.join->isStarted(), 10000);
        QVERIFY(!r.join->isStarting());
        QVERIFY(!QFileInfo::exists(scratch));
        const quint32 id = idOf(*r.join, QStringLiteral("https://fake.example/f/bgs"));
        QVERIFY(id != 0);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(id), Ed3kHosterJoin::State::Complete, 60000);
        QFile f(r.join->item(id)->file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), r.resolver.data);
    }

    /// a done file whose disk is unplugged at the start: missing, not complete; there again later
    void storage_doneFileMissingAndBack()
    {
        Rig r;
        r.resolver.data = content(300 * 1024);
        QVERIFY(r.start(true));
        const quint32 id = r.completeOne(QStringLiteral("https://fake.example/f/gone"));
        QVERIFY(id != 0);
        QVERIFY(r.join->item(id)->missing.isEmpty());
        const QString incoming = r.tmp.filePath(QStringLiteral("incoming"));
        const QString off = r.tmp.filePath(QStringLiteral("unplugged"));
        QVERIFY(QDir().rename(incoming, off));
        QVERIFY(r.restart());
        r.join->setStorageCheckMsForTests(0);
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(id)->missing, incoming, 10000);
        QCOMPARE(r.state(id), Ed3kHosterJoin::State::Complete);
        // removed from the list meanwhile would keep its links; here it stays and comes back
        QVERIFY(QDir().rename(off, incoming));
        QTRY_VERIFY_WITH_TIMEOUT(r.join->item(id)->missing.isEmpty(), 10000);
        QVERIFY(QFileInfo::exists(r.join->item(id)->file));

        // only the file moved away by the user: not missing
        QVERIFY(QFile::rename(r.join->item(id)->file, r.tmp.filePath(QStringLiteral("mine.bin"))));
        QTest::qWait(2500);   // two looks
        QVERIFY(r.join->item(id)->missing.isEmpty());
    }

    /// an unfinished one fails while its temp disk is gone and goes on by itself after
    void storage_unfinishedGoesOnByItself()
    {
        Rig r;
        r.resolver.data = content(3 * 1024 * 1024 + 33);
        r.resolver.stallAt = 1600 * 1024;
        QVERIFY(r.start(true));
        r.join->setStorageCheckMsForTests(0);
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/tempgone"));
        QCOMPARE(ids.size(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(r.join->item(ids[0])->done >= 1600 * 1024, 20000);   // past a 1 MiB step: kept
        r.join->pause(ids[0]);
        eMule::BackgroundFileWriter::instance().flush();
        const QString temp = r.tmp.filePath(QStringLiteral("temp"));
        const QString off = r.tmp.filePath(QStringLiteral("unplugged"));
        QVERIFY(QDir().rename(temp, off));
        r.resolver.stallAt = 0;
        r.join->resume(ids[0]);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Failed, 5000);   // slow disk: asked on a worker
        QCOMPARE(r.join->item(ids[0])->missing, temp);
        QDir(temp).removeRecursively();
        QVERIFY(QDir().rename(off, temp));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QVERIFY(r.join->item(ids[0])->missing.isEmpty());
        QFile f(r.join->item(ids[0])->file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), r.resolver.data);
    }

    /// background scans: the .met files come in batches while loading (a slow mount shows its
    /// items as read); listed/read counted, loading off once the last batch is in. The list starts
    /// after the first batch: items of later ones go on at once, not after the whole scan.
    void start_backgroundScanTakesUpInBatches()
    {
        constexpr int kItems = 300;   // > one batch
        constexpr int kActive = 60;   // not paused: some land in a later batch
        Rig r;
        r.resolver.data = content(4 * 1024);
        QVERIFY(r.start(true));
        QStringList links, active;
        for (int i = 0; i < kItems; ++i)
            links << QStringLiteral("https://fake.example/f/batch%1").arg(i);
        for (int i = 0; i < kActive; ++i)
            active << QStringLiteral("https://fake.example/f/active%1").arg(i);
        QCOMPARE(r.join->addLinks(links.join(QLatin1Char('\n')), QStringLiteral("Pack"), 0, /*paused*/ true).size(), kItems);
        QCOMPARE(r.join->addLinks(active.join(QLatin1Char('\n')), QStringLiteral("Active"), 0, /*paused*/ true).size(), kActive);
        for (const auto& it : r.join->items())
            if (it.package == QStringLiteral("Active"))
                r.join->resume(it.id);
        r.join->stop();
        r.join.reset();
        eMule::BackgroundFileWriter::instance().flush();
        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        r.join->setBackgroundScans(true);
        r.join->setTickMsForTests(50);   // one of the 60 active completes per tick
        r.join->setResolver(&r.resolver);
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        bool sawLoading = false;
        bool startedWhileLoading = false;
        qsizetype partial = 0;   // items in while still loading
        qsizetype waitingWhileStarted = 0;   // active ones parked although the list runs
        qsizetype activeLate = 0;   // active ones taken up after the list started
        connect(r.join.get(), &Ed3kJoinBase::metScanChanged, r.join.get(), [&] {
            if (!r.join->metsLoading())
                return;
            sawLoading = true;
            const QList<Ed3kHosterJoin::Item> now = r.join->items();
            if (const qsizetype n = now.size(); n > 0 && n < kItems + kActive)
                partial = n;
            if (!r.join->isStarted())
                return;
            startedWhileLoading = true;
            for (const auto& it : now) {
                if (it.package != QStringLiteral("Active"))
                    continue;
                ++activeLate;
                if (it.state == Ed3kHosterJoin::State::Queued && it.reason == Ed3kHosterJoin::Reason::WaitingForNode)
                    ++waitingWhileStarted;
            }
        });
        r.join->start();
        QVERIFY(r.join->metsLoading());
        QVERIFY(!r.join->isStarted());
        QTRY_VERIFY_WITH_TIMEOUT(r.join->isStarted() && !r.join->metsLoading(), 20000);
        QVERIFY(sawLoading);
        QVERIFY(startedWhileLoading);
        QVERIFY(activeLate > 0);
        QCOMPARE(waitingWhileStarted, qsizetype(0));
        QVERIFY(partial > 0);
        QCOMPARE(r.join->metsListed(), qsizetype(kItems + kActive));
        QCOMPARE(r.join->metsRead(), qsizetype(kItems + kActive));
        const QList<Ed3kHosterJoin::Item> items = r.join->items();
        QCOMPARE(items.size(), qsizetype(kItems + kActive));
        // one package each, as before
        QList<Ed3kHosterJoin::Item> pack;
        std::ranges::copy_if(items, std::back_inserter(pack), [](const auto& it) { return it.package == QStringLiteral("Pack"); });
        QCOMPARE(pack.size(), qsizetype(kItems));
        QVERIFY(std::ranges::all_of(pack, [&](const auto& it) { return it.packageId == pack.first().packageId; }));
        QVERIFY(std::ranges::all_of(pack, [](const auto& it) { return it.state == Ed3kHosterJoin::State::Paused; }));
        // every link kept: the active ones download to the end
        for (const auto& it : items)
            if (it.package == QStringLiteral("Active"))
                QTRY_COMPARE_WITH_TIMEOUT(r.state(it.id), Ed3kHosterJoin::State::Complete, 60000);
    }

    /// background scans: pending.json says whose each .met is; only a package with items still
    /// unread is loading; without the file any package may be
    void start_backgroundScanLoadingPackages()
    {
        constexpr int kA = 300, kB = 20;
        Rig r;
        QVERIFY(r.start(true));
        QStringList a, b;
        for (int i = 0; i < kA; ++i)
            a << QStringLiteral("https://fake.example/f/a%1").arg(i);
        for (int i = 0; i < kB; ++i)
            b << QStringLiteral("https://fake.example/f/b%1").arg(i);
        QCOMPARE(r.join->addLinks(a.join(QLatin1Char('\n')), QStringLiteral("A"), 0, /*paused*/ true).size(), kA);
        QCOMPARE(r.join->addLinks(b.join(QLatin1Char('\n')), QStringLiteral("B"), 0, /*paused*/ true).size(), kB);
        eMule::BackgroundFileWriter::instance().flush();
        QString index;
        for (QDirIterator it(r.tmp.path(), {QStringLiteral("pending.json")}, QDir::Files, QDirIterator::Subdirectories); it.hasNext();)
            index = it.next();
        QVERIFY(!index.isEmpty());
        const auto restart = [&](bool expectAll) {
            r.join->stop();
            r.join.reset();
            eMule::BackgroundFileWriter::instance().flush();
            if (expectAll)   // without it: whose not known
                QVERIFY(QFile::remove(index));
            r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
            r.join->setBackgroundScans(true);
            r.join->setResolver(&r.resolver);
            r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
            int checks = 0, wrong = 0, sawAll = 0;
            connect(r.join.get(), &Ed3kJoinBase::metScanChanged, r.join.get(), [&] {
                // null while the join goes away with a scan still out (a failed check above)
                if (!r.join || !r.join->metsLoading() || r.join->metsListed() < 0)
                    return;
                bool all = false;
                const QSet<quint32> loading = r.join->packagesLoading(&all);
                ++checks;
                QHash<quint32, int> have;
                QHash<quint32, int> want;
                for (const auto& it : r.join->items()) {
                    ++have[it.packageId];
                    want[it.packageId] = it.package == QLatin1String("A") ? kA : kB;
                }
                if (all) {   // only while a .met of no known package is unread
                    ++sawAll;
                    if (!expectAll)
                        ++wrong;
                    return;
                }
                // loading exactly while some of its items are not in yet
                for (auto it = have.cbegin(); it != have.cend(); ++it)
                    if (loading.contains(it.key()) != (it.value() < want.value(it.key())))
                        ++wrong;
            });
            r.join->start();
            // started with the first batch, the rest still comes in
            QTRY_VERIFY_WITH_TIMEOUT(r.join->isStarted() && !r.join->metsLoading(), 20000);
            QVERIFY(checks > 0);
            QCOMPARE(wrong, 0);
            QCOMPARE(sawAll > 0, expectAll);
            QCOMPARE(r.join->items().size(), qsizetype(kA + kB));
            bool all = true;
            QVERIFY(r.join->packagesLoading(&all).isEmpty());
            QVERIFY(!all);
        };
        restart(false);
        QVERIFY(!QTest::currentTestFailed());
        restart(true);
        QVERIFY(!QTest::currentTestFailed());
        eMule::BackgroundFileWriter::instance().flush();
        QVERIFY(QFileInfo::exists(index));
    }

    /// background scans on a slow mount: start() joins the scan setConfig() began and goes on
    /// with its next batch, not after all of it (was: every download waited for the whole scan)
    void start_joinsRunningBackgroundScan()
    {
        constexpr int kFiles = 480;
        Rig r;
        QVERIFY(r.start(true));
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/slow"), {}, 0, /*paused*/ true);
        QCOMPARE(ids.size(), 1);
        const QString met = r.join->item(ids[0])->file + QStringLiteral(".met");
        r.join->stop();
        r.join.reset();
        eMule::BackgroundFileWriter::instance().flush();
        QFile in(met);
        QVERIFY2(in.open(QIODevice::ReadOnly), qPrintable(met));
        QJsonObject o = QJsonDocument::fromJson(in.readAll()).object();
        in.close();
        QVERIFY(!o.isEmpty());
        QVERIFY(QFile::remove(met));
        const QDir temp = QFileInfo(met).dir();
        for (int i = 0; i < kFiles; ++i) {
            o[QStringLiteral("url")] = QStringLiteral("https://fake.example/f/slow%1").arg(i);
            QFile out(temp.filePath(QStringLiteral("%1.hoster.part.met").arg(i, 16, 16, QLatin1Char('0'))));
            QVERIFY(out.open(QIODevice::WriteOnly));
            out.write(QJsonDocument(o).toJson());
        }
        const QString scratch = r.tmp.filePath(QStringLiteral("temp/ed3k-hoster/77"));
        QVERIFY(QDir().mkpath(scratch));

        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        r.join->setBackgroundScans(true);
        r.join->setMetReadDelayForTests(100);   // 8 at once: ~6 s in all
        r.join->setResolver(&r.resolver);
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        // under way before the start, as in the daemon
        QTRY_VERIFY_WITH_TIMEOUT(!r.join->items().isEmpty(), 10000);
        QVERIFY(!r.join->isStarted());
        r.join->start();
        QVERIFY(r.join->isStarting());
        QTRY_VERIFY_WITH_TIMEOUT(r.join->isStarted(), 30000);
        QVERIFY(!r.join->isStarting());
        const auto taken = r.join->items().size();
        QVERIFY2(taken < kFiles, qPrintable(QString::number(taken)));
        QVERIFY(!QFileInfo::exists(scratch));
        // the rest comes in behind it, each once
        QTRY_COMPARE_WITH_TIMEOUT(int(r.join->items().size()), kFiles, 30000);
        QTest::qWait(300);
        QCOMPARE(int(r.join->items().size()), kFiles);
    }

    /// a scan again (a disk back, new settings) while the write queue never empties: .met files
    /// come in all the same, and a finished package is not "loading" (was: stuck for hours in a
    /// wait for the queue, every package loading, no archive unpacked)
    void rescan_neverWaitsForTheWriteQueue()
    {
        Rig r;
        r.resolver.data = content(64 * 1024);
        QVERIFY(r.start(true));
        const auto done = r.join->addLinks(QStringLiteral("https://fake.example/f/whole"), QStringLiteral("Done"));
        QCOMPARE(done.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(done[0]), Ed3kHosterJoin::State::Complete, 60000);
        r.join->setBackgroundScans(true);

        const QString temp = r.tmp.filePath(QStringLiteral("temp"));
        auto& writer = eMule::BackgroundFileWriter::instance();
        QSemaphore go;
        QSemaphore busy;
        // a save stuck on a mount, in the lane of the .met files
        writer.write(QDir(temp).filePath(QStringLiteral("stuck.part.met")), "x", [&](const QString&, const QByteArray&) {
            busy.release();
            go.acquire();
            return true;
        });
        const auto free = qScopeGuard([&] {
            go.release();
            writer.flush();
        });
        QVERIFY(busy.tryAcquire(1, 10000));
        // one on disk, one only queued, one whose removal is queued: on disk still, but gone
        const QByteArray data = content(3 * 256 * 1024);
        const auto url = [](int i) { return QStringLiteral("https://fake.example/f/late%1").arg(i); };
        const auto key = [](int i) { return QStringLiteral("00000000000000b%1").arg(i); };
        const auto met = [&](int i) { return QDir(temp).filePath(key(i) + QStringLiteral(".hoster.part.met")); };
        for (int i = 0; i < 3; ++i)
            QVERIFY(writeHeld(temp, key(i), url(i), data, 1, /*paused*/ true));
        QFile queued(met(1));
        QVERIFY(queued.open(QIODevice::ReadOnly));
        const QByteArray bytes = queued.readAll();
        queued.close();
        QVERIFY(queued.remove());
        writer.write(met(1), bytes, {});
        writer.removeLater(met(2));

        int checks = 0, wrong = 0;
        connect(r.join.get(), &Ed3kJoinBase::metScanChanged, r.join.get(), [&] {
            bool all = false;
            const QSet<quint32> loading = r.join->packagesLoading(&all);
            ++checks;
            if (all || loading.contains(r.join->item(done[0])->packageId))
                ++wrong;
        });
        r.join->rescanTempDirs();
        QTRY_VERIFY_WITH_TIMEOUT(!r.join->metsLoading(), 10000);
        QVERIFY(checks > 1);
        QCOMPARE(wrong, 0);
        QVERIFY(idOf(*r.join, url(0)) != 0);
        QVERIFY(idOf(*r.join, url(1)) != 0);
        QCOMPARE(idOf(*r.join, url(2)), 0u);
    }

    /// the core went while a finished file was on its way to incoming (a slow mount: minutes):
    /// the next start takes it as done, not from the start again
    void restart_landedWhileTheCoreWent_data()
    {
        QTest::addColumn<bool>("background");
        QTest::newRow("inline scan") << false;
        QTest::newRow("background scan") << true;
    }
    void restart_landedWhileTheCoreWent()
    {
        QFETCH(bool, background);
        Rig r;
        const QByteArray data = content(3 * 256 * 1024);
        const QString url = QStringLiteral("https://fake.example/f/landed");
        const QString key = QStringLiteral("00000000000000c1");
        const QString temp = r.tmp.filePath(QStringLiteral("temp"));
        const QString cfg = r.tmp.filePath(QStringLiteral("cfg"));
        // pending.json where the join keeps it
        QVERIFY(r.start(true));
        QCOMPARE(r.join->addLinks(QStringLiteral("https://fake.example/f/other"), {}, 0, /*paused*/ true).size(), 1);
        r.join->stop();
        r.join.reset();
        eMule::BackgroundFileWriter::instance().flush();
        QString index;
        for (QDirIterator it(cfg, {QStringLiteral("pending.json")}, QDir::Files, QDirIterator::Subdirectories); it.hasNext();)
            index = it.next();
        QVERIFY(!index.isEmpty());

        QVERIFY(writeHeld(temp, key, url, data, 3));
        const QString to = r.tmp.filePath(QStringLiteral("incoming/Pack/held.bin"));
        QVERIFY(QDir().mkpath(QFileInfo(to).absolutePath()));
        QVERIFY(QFile::rename(QDir(temp).filePath(key + QStringLiteral(".hoster.part")), to));
        QFile f(index);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
        f.close();
        o[QStringLiteral("landing")] = QJsonObject{{key, to}};
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(QJsonDocument(o).toJson());
        f.close();

        const int opens = r.resolver.opens;
        r.join = std::make_unique<Ed3kHosterJoin>(r.session, cfg);
        r.join->setBackgroundScans(background);
        r.join->setResolver(&r.resolver);
        r.join->setConfig(r.prefs, temp, r.tmp.filePath(QStringLiteral("incoming")));
        r.join->start();
        QTRY_VERIFY_WITH_TIMEOUT(r.join->isStarted() && !r.join->metsLoading(), 10000);
        const quint32 id = idOf(*r.join, url);
        QVERIFY(id != 0);
        QCOMPARE(r.state(id), Ed3kHosterJoin::State::Complete);
        QCOMPARE(r.join->item(id)->file, to);
        QTRY_VERIFY(!QFileInfo::exists(QDir(temp).filePath(key + QStringLiteral(".hoster.part.met"))));
        QTest::qWait(500);
        QCOMPARE(r.resolver.opens, opens);
        eMule::BackgroundFileWriter::instance().flush();
        QVERIFY(f.open(QIODevice::ReadOnly));
        QVERIFY(!f.readAll().contains(key.toUtf8()));
    }

    /// a slow volume: finished files of one name land side by side, whole; the renames run on workers
    void finish_slowDiskSameNames()
    {
        const auto fast = qScopeGuard([was = Ed3kHosterJoin::setSlowDiskForTests(true)] {
            (void)Ed3kHosterJoin::setSlowDiskForTests(was);
        });
        Rig r;
        const QByteArray data = content(3 * 256 * 1024);
        const auto h = test::localHashOf(data);
        const QString rootHex = QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(h.root.bytes.data()), 32).toHex());
        const QString temp = r.tmp.filePath(QStringLiteral("temp"));
        constexpr int kFiles = 4;
        const auto url = [](int i) { return QStringLiteral("https://fake.example/f/same%1").arg(i); };
        for (int i = 0; i < kFiles; ++i)
            QVERIFY(writeHeld(temp, QStringLiteral("00000000000000d%1").arg(i), url(i), data, 3, false, rootHex));
        QVERIFY(r.start(true));
        QSet<QString> files;
        for (int i = 0; i < kFiles; ++i) {
            const quint32 id = idOf(*r.join, url(i));
            QVERIFY(id != 0);
            QTRY_COMPARE_WITH_TIMEOUT(r.state(id), Ed3kHosterJoin::State::Complete, 20000);
            QFile f(r.join->item(id)->file);
            QVERIFY(f.open(QIODevice::ReadOnly));
            QCOMPARE(f.readAll(), data);
            files.insert(f.fileName());
        }
        QCOMPARE(files.size(), qsizetype(kFiles));
        eMule::BackgroundFileWriter::instance().flush();
        QVERIFY(QDir(temp).entryList({QStringLiteral("*.hoster.part*")}, QDir::Files).isEmpty());
    }

    /// a link without a root, read whole, and a quit while its file goes to incoming on a slow
    /// volume: the next start places it, the hoster is not asked again
    void finish_quitWhileMovingKeepsTheFile()
    {
        const auto fast = qScopeGuard([was = Ed3kHosterJoin::setSlowDiskForTests(true)] {
            (void)Ed3kHosterJoin::setSlowDiskForTests(was);
        });
        Rig r;
        QVERIFY(r.start(true));
        // the pool taken as the move starts, so it never runs: a quit in the middle of a copy
        auto* pool = QThreadPool::globalInstance();
        QSemaphore go;
        int blocked = 0;
        const auto unblock = qScopeGuard([&] {
            go.release(blocked);
            pool->waitForDone();
        });
        QObject::connect(r.join.get(), &Ed3kHosterJoin::itemChanged, r.join.get(), [&](quint32 id) {
            if (blocked > 0 || r.join->item(id)->movePermille < 0)
                return;
            blocked = pool->maxThreadCount();
            for (int i = 0; i < blocked; ++i)
                pool->start([&go] { go.acquire(); }, 100);
        });
        const QString url = QStringLiteral("https://fake.example/f/quit");
        QCOMPARE(r.join->addLinks(url).size(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(blocked > 0, 60000);
        const int opens = r.resolver.opens;
        r.join->stop();
        r.join.reset();
        pool->clear();   // the move
        go.release(blocked);
        blocked = 0;
        pool->waitForDone();
        eMule::BackgroundFileWriter::instance().flush();
        const QDir temp(r.tmp.filePath(QStringLiteral("temp")));
        QCOMPARE(temp.entryList({QStringLiteral("*.hoster.part")}, QDir::Files).size(), qsizetype(1));

        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        r.join->setResolver(&r.resolver);
        r.join->setConfig(r.prefs, temp.path(), r.tmp.filePath(QStringLiteral("incoming")));
        r.join->start();
        const quint32 id = idOf(*r.join, url);
        QVERIFY(id != 0);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(id), Ed3kHosterJoin::State::Complete, 30000);
        QCOMPARE(r.resolver.opens, opens);
        QFile f(r.join->item(id)->file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), r.resolver.data);
    }

    /// a slow volume: listing an archive's folder and deleting its volumes run on workers; the
    /// deleted volume's link stays published
    void extract_slowDiskDeletesArchives()
    {
        const auto fast = qScopeGuard([was = Ed3kHosterJoin::setSlowDiskForTests(true)] {
            (void)Ed3kHosterJoin::setSlowDiskForTests(was);
        });
        Rig r;
        const QString zip = r.tmp.filePath(QStringLiteral("src.zip"));
        QVERIFY(writeZip(zip, {{QStringLiteral("only.txt"), QByteArray("x")}}));
        QFile zf(zip);
        QVERIFY(zf.open(QIODevice::ReadOnly));
        r.resolver.data = zf.readAll();
        r.resolver.fileName = QStringLiteral("one.zip");
        r.prefs.deleteArchives = true;
        QVERIFY(r.start(true));
        // two sets in one folder: the second waits for the first one's volumes to go
        const auto a = r.join->addLinks(QStringLiteral("https://fake.example/z/s1"), QStringLiteral("Slow"));
        QCOMPARE(a.size(), 1);
        const auto b = r.join->addLinks(QStringLiteral("https://fake.example/z/s2"), {}, r.join->item(a[0])->packageId);
        QCOMPARE(b.size(), 1);
        for (const quint32 id : {a[0], b[0]}) {
            QTRY_COMPARE_WITH_TIMEOUT(r.join->item(id)->reason, Ed3kHosterJoin::Reason::Unpacked, 60000);
            QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(r.join->item(id)->file), 5000);
        }
        QCOMPARE(QDir(r.tmp.filePath(QStringLiteral("incoming/Slow"))).entryList(QDir::Files).size(), 2);
        QCOMPARE(r.join->deletedCount(), std::size_t(1));   // one root
    }

    /// a slow volume: done files moved to one folder keep their date and get a name each
    void move_slowDiskDoneSameNames()
    {
        const auto fast = qScopeGuard([was = Ed3kHosterJoin::setSlowDiskForTests(true)] {
            (void)Ed3kHosterJoin::setSlowDiskForTests(was);
        });
        Rig r;
        r.resolver.data = content(300 * 1024);
        r.resolver.fileName = QStringLiteral("clip.bin");
        QVERIFY(r.start(true));
        std::vector<std::pair<QString, QString>> relocated;
        r.join->setRelocatedHook([&](const QString& from, const QString& to) { relocated.emplace_back(from, to); });
        QList<quint32> ids;
        for (const char* n : {"m1", "m2", "m3"}) {
            // a folder each: every file has the same name there
            const auto one = r.join->addMirrored({{QStringLiteral("https://fake.example/f/") + QString::fromLatin1(n)}}, {}, 0, {}, {},
                                                 false, r.tmp.filePath(QString::fromLatin1(n)));
            QCOMPARE(one.size(), 1);
            ids << one[0];
        }
        const QDateTime date = QDateTime::fromSecsSinceEpoch(1'700'000'000);
        for (const quint32 id : std::as_const(ids)) {
            QTRY_COMPARE_WITH_TIMEOUT(r.state(id), Ed3kHosterJoin::State::Complete, 60000);
            QFile f(r.join->item(id)->file);
            QCOMPARE(QFileInfo(f).fileName(), QStringLiteral("clip.bin"));
            QVERIFY(f.open(QIODevice::ReadWrite));
            QVERIFY(f.setFileTime(date, QFileDevice::FileModificationTime));
        }
        const QString dest = r.tmp.filePath(QStringLiteral("disk2"));
        for (const quint32 id : std::as_const(ids))
            QCOMPARE(r.join->moveTo(id, dest), QString());
        QCOMPARE(r.join->moveTo(ids[0], dest), QStringLiteral("busy"));
        QSet<QString> files;
        for (const quint32 id : std::as_const(ids)) {
            QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(r.join->item(id)->file).absolutePath(), QDir::cleanPath(dest), 10000);
            QCOMPARE(r.join->item(id)->movePermille, -1);
            const QFileInfo fi(r.join->item(id)->file);
            QCOMPARE(fi.size(), qint64(r.resolver.data.size()));
            QCOMPARE(fi.lastModified(), date);
            files.insert(fi.filePath());
        }
        QCOMPARE(files.size(), ids.size());
        QCOMPARE(relocated.size(), std::size_t(ids.size()));
    }

    /// a slow volume: an item removed from the list whose file is there keeps its links, one
    /// whose file is gone does not
    void remove_slowDiskFileGone()
    {
        const auto fast = qScopeGuard([was = Ed3kHosterJoin::setSlowDiskForTests(true)] {
            (void)Ed3kHosterJoin::setSlowDiskForTests(was);
        });
        Rig r;
        r.resolver.data = content(300 * 1024);
        QVERIFY(r.start(true));
        const quint32 kept = r.completeOne(QStringLiteral("https://fake.example/f/rk"));
        const quint32 gone = r.completeOne(QStringLiteral("https://fake.example/f/rg"));
        QVERIFY(kept != 0 && gone != 0);
        QVERIFY(QFile::remove(r.join->item(gone)->file));
        r.join->remove(gone, false);
        QVERIFY(!r.join->item(gone));
        QTRY_VERIFY_WITH_TIMEOUT(r.join->sharedLinks(gone).isEmpty(), 5000);
        r.join->remove(kept, false);
        QVERIFY(!r.join->item(kept));
        QTest::qWait(500);
        QVERIFY(!r.join->sharedLinks(kept).isEmpty());
    }

    /// background scans: a stop() before the scan is in drops it; no start, nothing taken up
    void start_backgroundScanDroppedByStop()
    {
        Rig r;
        QVERIFY(r.start(true));
        r.join->stop();
        r.join = std::make_unique<Ed3kHosterJoin>(r.session, r.tmp.filePath(QStringLiteral("cfg")));
        r.join->setBackgroundScans(true);
        r.join->setResolver(&r.resolver);
        r.join->setConfig(r.prefs, r.tmp.filePath(QStringLiteral("temp")), r.tmp.filePath(QStringLiteral("incoming")));
        r.join->start();
        r.join->stop();
        QVERIFY(!r.join->isStarting());
        QTest::qWait(300);
        QVERIFY(!r.join->isStarted());
    }

    /// a package named after its first file: its folder drops the file's extension; release
    /// names with dots stay whole
    void move_packageFolderDropsExtension()
    {
        Rig r;
        r.resolver.data = content(512 * 1024);
        QVERIFY(r.start(true));
        const QString disk2 = r.tmp.filePath(QStringLiteral("disk2"));
        const std::pair<QString, QString> cases[] = {
            {QStringLiteral("Some_Clip.mp4"), QStringLiteral("Some_Clip")},
            {QStringLiteral("Show.S01.x264"), QStringLiteral("Show.S01.x264")},
            {QStringLiteral("Movie.2024"), QStringLiteral("Movie.2024")},
        };
        int n = 0;
        for (const auto& [package, folder] : cases) {
            const auto ids = r.join->addMirrored({{QStringLiteral("https://fake.example/f/pf%1").arg(++n)}}, package, 0, {}, {}, true);
            QCOMPARE(ids.size(), 1);
            QCOMPARE(r.join->moveTo(ids[0], disk2), QString());
            QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(r.join->item(ids[0])->file).absolutePath(), QDir(disk2).filePath(folder), 10000);
        }
    }

    /// done items, unknown ids and relative folders are refused
    void move_refusals()
    {
        Rig r;
        r.resolver.data = content(512 * 1024);
        QVERIFY(r.start(true));
        QVERIFY(!r.join->moveTo(4242, r.tmp.filePath(QStringLiteral("x"))).isEmpty());
        const auto ids = r.join->addLinks(QStringLiteral("https://fake.example/f/mv3"));
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        QVERIFY(!r.join->moveTo(ids[0], QStringLiteral("relative/x")).isEmpty());
    }

    /// a done file goes to the chosen folder (no temp dir for it), told to the daemon's share;
    /// the package's unfinished items complete there too
    void move_completeFileGoesAlong()
    {
        Rig r;
        r.resolver.data = content(512 * 1024 + 5);
        QVERIFY(r.start(true));
        std::vector<std::pair<QString, QString>> relocated;
        r.join->setRelocatedHook([&relocated](const QString& from, const QString& to) { relocated.emplace_back(from, to); });
        const auto ids = r.join->addMirrored({{QStringLiteral("https://fake.example/f/mvc1")}, {QStringLiteral("https://fake.example/f/mvc2")}},
                                             QStringLiteral("Done Pack"), 0, {}, {}, false);
        QCOMPARE(ids.size(), 2);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(ids[0]), Ed3kHosterJoin::State::Complete, 60000);
        r.join->pause(ids[1]);
        const QString from = r.join->item(ids[0])->file;
        QVERIFY(from.startsWith(r.tmp.filePath(QStringLiteral("incoming"))));
        const QDateTime mtime = QFileInfo(from).lastModified();
        const QString dest = r.tmp.filePath(QStringLiteral("disk2"));
        const QString to = QDir(QDir(dest).filePath(QStringLiteral("Done Pack"))).filePath(QFileInfo(from).fileName());

        QString folder = QStringLiteral("unset");
        QCOMPARE(r.join->moveTo(ids[0], r.tmp.filePath(QStringLiteral("temp2")), &folder, dest), QString());
        QVERIFY(folder.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(r.join->item(ids[0])->file, to, 10000);
        QCOMPARE(r.state(ids[0]), Ed3kHosterJoin::State::Complete);
        QVERIFY(!QFileInfo::exists(from));
        QCOMPARE(QFileInfo(to).lastModified(), mtime);
        QCOMPARE(relocated.size(), std::size_t(1));
        QCOMPARE(relocated[0].second, to);
        {
            QFile f(to);
            QVERIFY(f.open(QIODevice::ReadOnly));
            QCOMPARE(f.readAll(), r.resolver.data);
        }
        // the unfinished one of the package completes there too
        // its part already in its package folder there: only the folder changes, its .met keeps
        // it (a restart neither splits the package nor lands it in incoming)
        const QString temp = r.tmp.filePath(QStringLiteral("temp"));
        QCOMPARE(r.join->moveTo(ids[1], temp, &folder), QString());
        QTRY_VERIFY_WITH_TIMEOUT(r.join->item(ids[1])->file.contains(QStringLiteral("Done Pack")), 10000);
        QCOMPARE(r.join->moveTo(ids[1], temp, &folder, dest), QString());
        const auto metHasDest = [&temp] {
            for (QDirIterator d(temp, {QStringLiteral("*.met")}, QDir::Files, QDirIterator::Subdirectories); d.hasNext();) {
                QFile f(d.next());
                if (f.open(QIODevice::ReadOnly) && f.readAll().contains("disk2"))
                    return true;
            }
            return false;
        };
        QTRY_VERIFY_WITH_TIMEOUT(metHasDest(), 5000);   // right away: a crash before stop() keeps it too
        const quint32 pkg = r.join->item(ids[0])->packageId;
        QVERIFY(r.restart());
        const auto restored = r.join->items();
        const auto unfinished = std::ranges::find_if(restored, [](const auto& it) { return it.state != Ed3kHosterJoin::State::Complete; });
        QVERIFY(unfinished != restored.end());
        QCOMPARE(unfinished->destDir, QDir::cleanPath(dest));
        QCOMPARE(unfinished->packageId, pkg);
        const quint32 rest = unfinished->id;
        r.join->resume(rest);
        QTRY_COMPARE_WITH_TIMEOUT(r.state(rest), Ed3kHosterJoin::State::Complete, 60000);
        QCOMPARE(QFileInfo(r.join->item(rest)->file).absolutePath(), QFileInfo(to).absolutePath());
    }

    /// a package of the same name moved to another's folder joins it (as a restart takes them up)
    void move_joinsSameNamePackage()
    {
        Rig r;
        r.resolver.data = content(1024);
        QVERIFY(r.start(true));
        const QString dest = QDir::cleanPath(r.tmp.filePath(QStringLiteral("disk2")));
        const auto a = r.join->addMirrored({{QStringLiteral("https://fake.example/f/sn1")}}, QStringLiteral("Same"), 0, {}, {}, true, dest);
        const auto b = r.join->addMirrored({{QStringLiteral("https://fake.example/f/sn2")}}, QStringLiteral("Same"), 0, {}, {}, true);
        QCOMPARE(a.size(), 1);
        QCOMPARE(b.size(), 1);
        QVERIFY(r.join->item(a[0])->packageId != r.join->item(b[0])->packageId);
        QString folder;
        QCOMPARE(r.join->moveTo(b[0], r.tmp.filePath(QStringLiteral("temp")), &folder, dest), QString());
        QCOMPARE(r.join->item(b[0])->destDir, dest);
        QCOMPARE(r.join->item(b[0])->packageId, r.join->item(a[0])->packageId);
    }

    /// no resolver at all (EMULE_HOSTER_JD off): the item says so
    void noResolver_built()
    {
        QTemporaryDir tmp;
        Ed3kSession session;
        QVERIFY(session.start(loopback(tmp.filePath(QStringLiteral("cfg")))));
        Ed3kHosterJoin join(session, tmp.filePath(QStringLiteral("cfg")));
        join.start();
        const auto ids = join.addLinks(QStringLiteral("https://fake.example/f/6"));
        QCOMPARE(join.item(ids[0])->state, Ed3kHosterJoin::State::NoResolver);
    }

#ifdef EMULE_HAVE_HOSTER_JD
    void jdResolver_parsesEvents()
    {
        using K = ResolverEvent::Kind;
        auto e = Ed3kJdResolver::parseEvent(
            R"({"id":7,"ev":"found","url":"u","host":"h.example","name":"a.rar","size":42,"hashType":"sha1","hash":"ab"})");
        QVERIFY(e);
        QCOMPARE(e->first, Ed3kResolver::TaskId{7});
        QCOMPARE(e->second.kind, K::Found);
        QCOMPARE(e->second.size, std::uint64_t{42});
        QCOMPARE(e->second.hashType, QStringLiteral("sha1"));
        e = Ed3kJdResolver::parseEvent(R"({"id":3,"ev":"needsUser","kind":"login"})");
        QCOMPARE(e->second.kind, K::NeedsUser);
        QCOMPARE(e->second.text, QStringLiteral("login"));
        e = Ed3kJdResolver::parseEvent(R"({"id":3,"ev":"wait","seconds":30,"reason":"quota"})");
        QCOMPARE(e->second.kind, K::Wait);
        QCOMPARE(e->second.seconds, std::uint64_t{30});
        QCOMPARE(e->second.text, QStringLiteral("quota"));
        QVERIFY(!e->second.isFinal());
        e = Ed3kJdResolver::parseEvent(R"({"id":4,"ev":"puzzle","puzzle":9,"image":"aGk=","timeout":300})");
        QCOMPARE(e->second.image, QByteArray("hi"));
        QCOMPARE(e->second.puzzle, std::uint64_t{9});
        e = Ed3kJdResolver::parseEvent("{\"id\":4,\"ev\":\"puzzle\",\"puzzle\":9,\"kind\":\"browser\",\"url\":\"https://a.test/c\",\"timeout\":300}");
        QVERIFY(e);
        QCOMPARE(e->second.page, QStringLiteral("https://a.test/c"));
        e = Ed3kJdResolver::parseEvent(R"({"id":0,"ev":"puzzleEnd","puzzle":9})");
        QVERIFY(e && !e->second.isFinal());
        QCOMPARE(e->second.puzzle, std::uint64_t{9});
        e = Ed3kJdResolver::parseEvent(R"({"id":5,"ev":"status","text":"puzzle"})");
        QCOMPARE(e->second.kind, K::Status);
        QCOMPARE(e->second.text, QStringLiteral("puzzle"));
        QVERIFY(!e->second.isFinal());
        // captcha solver accounts and a test solve
        e = Ed3kJdResolver::parseEvent(
            R"({"id":6,"ev":"solvers","accounts":[{"host":"2captcha.com","valid":true,"balance":1.25,"currency":"USD"},)"
            R"({"host":"x.example","valid":false,"code":"noPlugin"}]})");
        QCOMPARE(e->second.kind, K::Solvers);
        QVERIFY(e->second.isFinal());
        QCOMPARE(e->second.solvers.size(), 2);
        QCOMPARE(e->second.solvers[0].host, QStringLiteral("2captcha.com"));
        QVERIFY(e->second.solvers[0].valid);
        QCOMPARE(e->second.solvers[0].balance, 1.25);
        QCOMPARE(e->second.solvers[0].currency, QStringLiteral("USD"));
        QVERIFY(!e->second.solvers[1].valid);
        QCOMPARE(e->second.solvers[1].code, QStringLiteral("noPlugin"));
        e = Ed3kJdResolver::parseEvent(R"({"id":8,"ev":"solved","text":"KoYy2j","solver":"9kw.eu","expected":"KoYy2j"})");
        QCOMPARE(e->second.kind, K::Solved);
        QCOMPARE(e->second.text, QStringLiteral("KoYy2j"));
        QCOMPARE(e->second.host, QStringLiteral("9kw.eu"));
        QCOMPARE(e->second.name, QStringLiteral("KoYy2j"));
        // a multi-hoster's account check: its hosts with quotas, and the plugin's session
        e = Ed3kJdResolver::parseEvent(
            R"({"id":10,"ev":"account","valid":true,"premium":true,"multi":true,"state":{"token":"x"},"hosts":[)"
            R"({"domain":"RapidGator.net","domains":["rg.to"],"status":"working","linksLeft":5,"linksMax":5,)"
            R"("trafficLeft":-1,"trafficMax":-1,"factor":200,"maxDownloads":-1},{"status":"working"}]})");
        QCOMPARE(e->second.kind, K::Account);
        QVERIFY(e->second.multi);
        QCOMPARE(e->second.hosts.size(), 1);   // one without a domain is dropped
        QCOMPARE(e->second.hosts[0].domain, QStringLiteral("rapidgator.net"));
        QCOMPARE(e->second.hosts[0].domains, (QStringList{QStringLiteral("rapidgator.net"), QStringLiteral("rg.to")}));
        QCOMPARE(e->second.hosts[0].linksLeft, 5);
        QCOMPARE(e->second.hosts[0].trafficLeft, -1);
        QCOMPARE(e->second.hosts[0].factor, 200);
        QCOMPARE(e->second.state, QByteArray(R"({"token":"x"})"));
        QVERIFY(!e->second.unlimited);
        // a free login the plugin can't use (Real-Debrid); a premium login with no traffic limit
        e = Ed3kJdResolver::parseEvent(R"({"id":11,"ev":"account","valid":false,"unusable":"free","trafficLeft":0})");
        QVERIFY(!e->second.valid);
        QCOMPARE(e->second.unusable, QStringLiteral("free"));
        e = Ed3kJdResolver::parseEvent(R"({"id":12,"ev":"account","valid":true,"premium":true,"unlimited":true})");
        QVERIFY(e->second.unlimited);
        QVERIFY(e->second.unusable.isEmpty());
        e = Ed3kJdResolver::parseEvent(R"({"id":9,"ev":"match","host":"DirectHTTP","generic":"file"})");
        QCOMPARE(e->second.kind, K::Matched);
        QCOMPARE(e->second.generic, QStringLiteral("file"));
        e = Ed3kJdResolver::parseEvent(R"({"id":10,"ev":"match","host":"rapidgator.net"})");
        QVERIFY(e->second.generic.isEmpty());
        QVERIFY(!Ed3kJdResolver::parseEvent(R"({"id":1,"ev":"ok"})"));
        QVERIFY(!Ed3kJdResolver::parseEvent("not json"));
    }

    void jdResolver_unavailableWithoutJava()
    {
        Ed3kJdResolver r;
        QVERIFY(!r.available());
        QSignalSpy spy(&r, &Ed3kResolver::taskEvent);
        r.match(QStringLiteral("https://x.example/"));
        QTRY_COMPARE(spy.size(), 1);
        QCOMPARE(spy.at(0).at(1).value<ResolverEvent>().kind, ResolverEvent::Kind::Failed);
    }

    /// #88: the 48 MB of plugins only while hoster downloads are on; off removes them
    void jdResolver_installsOnlyWhenEnabled()
    {
        QTemporaryDir tmp;
        const QString zip = tmp.filePath(QStringLiteral("resolver.zip"));
        QVERIFY(writeResolverZip(zip));
        const QString cfgDir = tmp.filePath(QStringLiteral("cfg"));
        const QString data = cfgDir + QStringLiteral("/ed3k/resolver");
        Ed3kJdResolver r;
        JdResolverConfig cfg;
        cfg.dataDir = data;
        cfg.zip = zip;
        cfg.java = QStringLiteral("/usr/bin/java");
        cfg.enabled = false;
        r.setConfig(cfg);
        QVERIFY(!QFileInfo::exists(cfgDir));
        QVERIFY(!r.available());

        cfg.enabled = true;
        r.setConfig(cfg);
        QVERIFY(QFileInfo(data + QStringLiteral("/plugins")).isDir());
        QVERIFY(r.available());

        cfg.enabled = false;
        r.setConfig(cfg);
        QVERIFY(!QFileInfo::exists(data + QStringLiteral("/plugins")));
        QVERIFY(!r.available());
    }

    /// #88: an archive of the old loose-classes layout is not taken
    void jdResolver_rejectsLooseClassesLayout()
    {
        QTemporaryDir tmp;
        const QString zip = tmp.filePath(QStringLiteral("resolver.zip"));
        QVERIFY(writeZip(zip, {{QStringLiteral("resolver/classes/org/emuleqt/resolver/ResolverMain.class"), "cafe"},
                               {QStringLiteral("resolver/revision.txt"), "1"}}));
        const QString data = tmp.filePath(QStringLiteral("resolver"));
        QString error;
        QVERIFY(!Ed3kJdResolver::install(zip, data, &error));
        QCOMPARE(error, QStringLiteral("not a resolver archive"));
        QVERIFY(!QFileInfo::exists(data + QStringLiteral("/plugins")));
        QVERIFY(!QFileInfo::exists(data + QStringLiteral("/plugins.tmp")));
    }

    /// Core.jar first, then the root (JD finds jd/plugins beside the jar), then the libs
    void jdResolver_classpathCoreJarPluginsLibs()
    {
        QTemporaryDir tmp;
        const QString zip = tmp.filePath(QStringLiteral("resolver.zip"));
        QVERIFY(writeResolverZip(zip));
        Ed3kJdResolver r;
        JdResolverConfig cfg;
        cfg.dataDir = tmp.filePath(QStringLiteral("resolver"));
        cfg.zip = zip;
        cfg.java = QStringLiteral("/usr/bin/java");
        cfg.enabled = true;
        r.setConfig(cfg);
        QVERIFY2(r.available(), qPrintable(r.unavailableReason()));
        const QStringList args = r.arguments();
        const qsizetype at = args.indexOf(QStringLiteral("-cp"));
        QVERIFY(at >= 0 && at + 1 < args.size());
        const QString root = QDir(cfg.dataDir).filePath(QStringLiteral("plugins/resolver"));
        QCOMPARE(args.at(at + 1).split(QDir::listSeparator()),
                 (QStringList{root + QStringLiteral("/Core.jar"), root, root + QStringLiteral("/libs/*")}));
        QVERIFY(args.contains(QStringLiteral("-Demuleqt.jdRevision=53779")));

        // a lost Core.jar: missing, not started on a broken classpath
        QVERIFY(QFile::remove(root + QStringLiteral("/Core.jar")));
        QVERIFY(!r.available());
    }

    /// Protocol 2: requests over a loopback socket, stdin only carries the token. A fake "java"
    /// writes token and port to files; the test plays the sidecar.
    void jdResolver_socketNeedsToken()
    {
#ifdef Q_OS_WIN
        QSKIP("fake java is a shell script");
#else
        QTemporaryDir tmp;
        const QString zip = tmp.filePath(QStringLiteral("resolver.zip"));
        QVERIFY(writeResolverZip(zip));
        const QString java = tmp.filePath(QStringLiteral("java"));
        {
            QFile f(java);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("#!/bin/sh\n"
                    "read t\n"
                    "for a in \"$@\"; do case \"$a\" in -Demuleqt.port=*) printf '%s' \"${a#-Demuleqt.port=}\" > port;; esac; done\n"
                    "printf '%s' \"$t\" > token.tmp && mv token.tmp token\n"
                    "exec sleep 30\n");
            f.close();
            QVERIFY(f.setPermissions(f.permissions() | QFileDevice::ExeOwner));
        }
        Ed3kJdResolver r;
        JdResolverConfig cfg;
        cfg.dataDir = tmp.filePath(QStringLiteral("resolver"));
        cfg.zip = zip;
        cfg.java = java;
        r.setConfig(cfg);
        QVERIFY2(r.available(), qPrintable(r.unavailableReason()));
        QSignalSpy events(&r, &Ed3kResolver::taskEvent);
        const auto id = r.match(QStringLiteral("https://x.example/f"));
        const QString tokenFile = QDir(cfg.dataDir).filePath(QStringLiteral("token"));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(tokenFile), 10000);
        const auto slurp = [](const QString& path) {
            QFile f(path);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        };
        const QByteArray token = slurp(tokenFile);
        const quint16 port = slurp(QDir(cfg.dataDir).filePath(QStringLiteral("port"))).toUShort();
        QCOMPARE(token.size(), 64);
        QVERIFY(port != 0);
        QVERIFY(!r.arguments().join(u' ').contains(QString::fromLatin1(token)));   // not on the command line

        const auto auth = [](const QByteArray& t) {
            return QJsonDocument(QJsonObject{{QStringLiteral("ev"), QStringLiteral("auth")}, {QStringLiteral("token"), QString::fromLatin1(t)}})
                       .toJson(QJsonDocument::Compact)
                   + '\n';
        };
        // a wrong token is dropped, the listener stays
        QTcpSocket bad;
        bad.connectToHost(QHostAddress::LocalHost, port);
        QVERIFY(bad.waitForConnected(5000));
        bad.write(auth("00"));
        QTRY_COMPARE_WITH_TIMEOUT(bad.state(), QAbstractSocket::UnconnectedState, 5000);

        QTcpSocket good;
        good.connectToHost(QHostAddress::LocalHost, port);
        QVERIFY(good.waitForConnected(5000));
        good.write(auth(token));
        QStringList ops;
        const auto readOps = [&] {
            while (good.canReadLine())
                ops << QJsonDocument::fromJson(good.readLine()).object().value(QStringLiteral("op")).toString();
            return ops.contains(QStringLiteral("match"));
        };
        QTRY_VERIFY2_WITH_TIMEOUT(readOps(), qPrintable(ops.join(u',')), 5000);
        QCOMPARE(ops.first(), QStringLiteral("hello"));   // queued before auth, sent in order

        // the sidecar closing its end ends the open task
        good.disconnectFromHost();
        QTRY_VERIFY_WITH_TIMEOUT(!events.isEmpty(), 10000);
        QCOMPARE(events.first().at(0).value<Ed3kResolver::TaskId>(), id);
        QCOMPARE(events.first().at(1).value<ResolverEvent>().kind, ResolverEvent::Kind::Failed);
        QTRY_VERIFY_WITH_TIMEOUT(!r.running(), 10000);
#endif
    }

    /// uploadSession: request carries host + account; "session" → uploadSessionReady minus id/ev,
    /// "error" → uploadSessionFailed. The test plays the sidecar (as jdResolver_socketNeedsToken)
    void jdResolver_uploadSession()
    {
#ifdef Q_OS_WIN
        QSKIP("fake java is a shell script");
#else
        QTemporaryDir tmp;
        const QString zip = tmp.filePath(QStringLiteral("resolver.zip"));
        QVERIFY(writeResolverZip(zip));
        const QString java = tmp.filePath(QStringLiteral("java"));
        {
            QFile f(java);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("#!/bin/sh\n"
                    "read t\n"
                    "for a in \"$@\"; do case \"$a\" in -Demuleqt.port=*) printf '%s' \"${a#-Demuleqt.port=}\" > port;; esac; done\n"
                    "printf '%s' \"$t\" > token.tmp && mv token.tmp token\n"
                    "exec sleep 30\n");
            f.close();
            QVERIFY(f.setPermissions(f.permissions() | QFileDevice::ExeOwner));
        }
        Ed3kJdResolver r;
        JdResolverConfig cfg;
        cfg.dataDir = tmp.filePath(QStringLiteral("resolver"));
        cfg.zip = zip;
        cfg.java = java;
        r.setConfig(cfg);
        QVERIFY2(r.available(), qPrintable(r.unavailableReason()));
        QSignalSpy ready(&r, &Ed3kJdResolver::uploadSessionReady);
        QSignalSpy failed(&r, &Ed3kJdResolver::uploadSessionFailed);
        const quint64 id = r.uploadSession(QStringLiteral("x.example"), QStringLiteral("u"), QStringLiteral("p"),
                                           QByteArrayLiteral(R"({"cookies":"c"})"));
        QVERIFY(id != 0);
        const QString tokenFile = QDir(cfg.dataDir).filePath(QStringLiteral("token"));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(tokenFile), 10000);
        const auto slurp = [](const QString& path) {
            QFile f(path);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        };
        const QByteArray token = slurp(tokenFile);
        const quint16 port = slurp(QDir(cfg.dataDir).filePath(QStringLiteral("port"))).toUShort();
        const auto line = [](const QJsonObject& o) { return QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n'; };
        QTcpSocket sock;
        sock.connectToHost(QHostAddress::LocalHost, port);
        QVERIFY(sock.waitForConnected(5000));
        sock.write(line({{QStringLiteral("ev"), QStringLiteral("auth")}, {QStringLiteral("token"), QString::fromLatin1(token)}}));
        QList<QJsonObject> reqs;
        const auto readReqs = [&](const QString& op) {
            while (sock.canReadLine())
                reqs << QJsonDocument::fromJson(sock.readLine()).object();
            return std::ranges::find_if(reqs, [&](const QJsonObject& o) { return o.value(QStringLiteral("op")).toString() == op; })
                   != reqs.end();
        };
        QTRY_VERIFY_WITH_TIMEOUT(readReqs(QStringLiteral("uploadSession")), 5000);
        const QJsonObject req = reqs.last();
        QCOMPARE(req.value(QStringLiteral("host")).toString(), QStringLiteral("x.example"));
        QCOMPARE(req.value(QStringLiteral("id")).toInteger(), qint64(id));
        const QJsonObject acc = req.value(QStringLiteral("account")).toObject();
        QCOMPARE(acc.value(QStringLiteral("user")).toString(), QStringLiteral("u"));
        QCOMPARE(acc.value(QStringLiteral("state")).toObject().value(QStringLiteral("cookies")).toString(), QStringLiteral("c"));

        sock.write(line({{QStringLiteral("id"), reqs.first().value(QStringLiteral("id"))}, {QStringLiteral("ev"), QStringLiteral("hello")},
                         {QStringLiteral("protocol"), Ed3kJdResolver::kProtocol}, {QStringLiteral("uploadSession"), true}}));
        const QJsonArray cookies{QJsonObject{{QStringLiteral("name"), QStringLiteral("xfss")}, {QStringLiteral("value"), QStringLiteral("v")},
                                             {QStringLiteral("domain"), QStringLiteral("x.example")}, {QStringLiteral("path"), QStringLiteral("/")}}};
        sock.write(line({{QStringLiteral("id"), qint64(id)}, {QStringLiteral("ev"), QStringLiteral("session")},
                         {QStringLiteral("host"), QStringLiteral("x.example")}, {QStringLiteral("cookies"), cookies},
                         {QStringLiteral("userAgent"), QStringLiteral("UA")}, {QStringLiteral("apiKey"), QStringLiteral("k")}}));
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 5000);
        QCOMPARE(ready.first().at(0).value<quint64>(), id);
        const QJsonObject session = ready.first().at(1).value<QJsonObject>();
        QVERIFY(!session.contains(QStringLiteral("id")) && !session.contains(QStringLiteral("ev")));
        QCOMPARE(session.value(QStringLiteral("cookies")).toArray(), cookies);
        QCOMPARE(session.value(QStringLiteral("apiKey")).toString(), QStringLiteral("k"));
        QVERIFY(r.canUploadSession());

        const quint64 id2 = r.uploadSession(QStringLiteral("x.example"), QStringLiteral("u"), QStringLiteral("bad"));
        QVERIFY(id2 != 0 && id2 != id);
        QTRY_VERIFY_WITH_TIMEOUT(readReqs(QStringLiteral("uploadSession")) && reqs.last().value(QStringLiteral("id")).toInteger() == qint64(id2), 5000);
        sock.write(line({{QStringLiteral("id"), qint64(id2)}, {QStringLiteral("ev"), QStringLiteral("error")},
                         {QStringLiteral("code"), QStringLiteral("login")}, {QStringLiteral("text"), QStringLiteral("wrong password")}}));
        QTRY_COMPARE_WITH_TIMEOUT(failed.size(), 1, 5000);
        QCOMPARE(failed.first().at(0).value<quint64>(), id2);
        QCOMPARE(failed.first().at(1).toString(), QStringLiteral("login"));
        QCOMPARE(failed.first().at(2).toString(), QStringLiteral("wrong password"));
        QCOMPARE(ready.size(), 1);

        // check: "first" only for the user's
        (void)r.check(QStringLiteral("https://x.example/1"), std::nullopt);
        QTRY_VERIFY_WITH_TIMEOUT(readReqs(QStringLiteral("check")), 5000);
        QVERIFY(!reqs.last().contains(QStringLiteral("first")));
        (void)r.checkFirst(QStringLiteral("https://x.example/2"), std::nullopt);
        QTRY_VERIFY_WITH_TIMEOUT(readReqs(QStringLiteral("check")) && reqs.last().value(QStringLiteral("url")) == QStringLiteral("https://x.example/2"), 5000);
        QCOMPARE(reqs.last().value(QStringLiteral("first")), QJsonValue(true));
        sock.disconnectFromHost();
        QTRY_VERIFY_WITH_TIMEOUT(!r.running(), 10000);
#endif
    }

    /// #88: instances with one sharedDir unpack the plugins once; JD's state stays per instance
    void jdResolver_sharedDirInstallsOnce()
    {
        QTemporaryDir tmp;
        const QString zip = tmp.filePath(QStringLiteral("resolver.zip"));
        QVERIFY(writeResolverZip(zip));
        const QString shared = tmp.filePath(QStringLiteral("shared"));
        const auto config = [&](const QString& name) {
            JdResolverConfig cfg;
            cfg.dataDir = tmp.filePath(name + QStringLiteral("/ed3k/resolver"));
            cfg.sharedDir = shared;
            cfg.zip = zip;
            cfg.java = QStringLiteral("/usr/bin/java");
            return cfg;
        };
        Ed3kJdResolver a;
        Ed3kJdResolver b;
        JdResolverConfig ca = config(QStringLiteral("a"));
        a.setConfig(ca);
        b.setConfig(config(QStringLiteral("b")));
        QVERIFY2(a.available(), qPrintable(a.unavailableReason()));
        QVERIFY2(b.available(), qPrintable(b.unavailableReason()));
        QCOMPARE(QDir(shared).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(), 1);
        QCOMPARE(a.pluginRoot(), b.pluginRoot());
        QVERIFY(a.pluginRoot().startsWith(shared + u'/'));
        QVERIFY(QFileInfo::exists(QFileInfo(a.pluginRoot()).path() + QStringLiteral("/.lastused")));
        QVERIFY(!QFileInfo::exists(ca.dataDir + QStringLiteral("/plugins")));

        const QString root = a.pluginRoot();
        const QStringList args = a.arguments();
        QCOMPARE(args.at(args.indexOf(QStringLiteral("-cp")) + 1).split(QDir::listSeparator()),
                 (QStringList{root + QStringLiteral("/Core.jar"), root, root + QStringLiteral("/libs/*")}));
        QVERIFY(args.contains(QStringLiteral("-DROOT=") + QDir(ca.dataDir).filePath(QStringLiteral("jd"))));
        QVERIFY(b.arguments().contains(QStringLiteral("-DROOT=") + QDir(config(QStringLiteral("b")).dataDir).filePath(QStringLiteral("jd"))));

        // one instance off: the shared copy stays for the other
        ca.enabled = false;
        a.setConfig(ca);
        QVERIFY(!a.available());
        QVERIFY(b.available());
        QVERIFY(QFileInfo(root).isDir());

        // no zip (a test build): takes what is in the shared folder
        Ed3kJdResolver c;
        JdResolverConfig cc = config(QStringLiteral("c"));
        cc.zip.clear();
        c.setConfig(cc);
        QCOMPARE(c.pluginRoot(), root);
    }

    /// an installed version is taken while another instance holds the install lock
    void jdResolver_sharedDirInstalledIgnoresLock()
    {
        QTemporaryDir tmp;
        const QString zip = tmp.filePath(QStringLiteral("resolver.zip"));
        QVERIFY(writeResolverZip(zip));
        const QString shared = tmp.filePath(QStringLiteral("shared"));
        QString error;
        const QString root = Ed3kJdResolver::installShared(zip, shared, &error);
        QVERIFY2(!root.isEmpty(), qPrintable(error));
        QLockFile other(shared + QStringLiteral("/.install.lock"));
        QVERIFY(other.tryLock(0));
        QElapsedTimer t;
        t.start();
        QCOMPARE(Ed3kJdResolver::installShared(zip, shared, &error), root);
        QVERIFY(t.elapsed() < 2000);
    }

    /// each zip gets its own folder (mixed app versions don't unpack over each other);
    /// a version nobody started for kSharedKeepDays and left-over tmp dirs go
    void jdResolver_sharedDirVersionsAndPrune()
    {
        QTemporaryDir tmp;
        const QString shared = tmp.filePath(QStringLiteral("shared"));
        const QString zip1 = tmp.filePath(QStringLiteral("r1.zip"));
        const QString zip2 = tmp.filePath(QStringLiteral("r2.zip"));
        const QString zip3 = tmp.filePath(QStringLiteral("r3.zip"));
        QVERIFY(writeResolverZip(zip1));
        const auto other = [](const QString& path, const QByteArray& rev) {
            return writeZip(path, {{QStringLiteral("resolver/Core.jar"), "PK"},
                                   {QStringLiteral("resolver/jd/plugins/hoster/ArchiveOrg.class"), "cafe"},
                                   {QStringLiteral("resolver/revision.txt"), rev}});
        };
        QVERIFY(other(zip2, "53780"));
        QVERIFY(other(zip3, "53781"));
        QString error;
        const QString root1 = Ed3kJdResolver::installShared(zip1, shared, &error);
        const QString root2 = Ed3kJdResolver::installShared(zip2, shared, &error);
        QVERIFY(!root1.isEmpty() && !root2.isEmpty() && root1 != root2);
        QVERIFY(QFileInfo(root1).isDir());   // still in use

        // version 1 unused for long, a crashed install's tmp dir
        QFile used(QFileInfo(root1).path() + QStringLiteral("/.lastused"));
        QVERIFY(used.open(QIODevice::ReadWrite));
        QVERIFY(used.setFileTime(QDateTime::currentDateTime().addDays(-(Ed3kJdResolver::kSharedKeepDays + 1)),
                                 QFileDevice::FileModificationTime));
        used.close();
        const QString stale = shared + QStringLiteral("/0123456789ab.tmp");
        QVERIFY(QDir().mkpath(stale));
        const QString foreign = shared + QStringLiteral("/notes");
        QVERIFY(QDir().mkpath(foreign));

        const QString root3 = Ed3kJdResolver::installShared(zip3, shared, &error);
        QVERIFY2(!root3.isEmpty(), qPrintable(error));
        QVERIFY(!QFileInfo::exists(root1));
        QVERIFY(QFileInfo(root2).isDir());
        QVERIFY(!QFileInfo::exists(stale));
        QVERIFY(QFileInfo(foreign).isDir());   // not ours: kept

        QVERIFY(Ed3kJdResolver::installShared(tmp.filePath(QStringLiteral("missing.zip")), shared, &error).isEmpty());
    }

    /// switching to a shared folder drops the per-instance copy of before
    void jdResolver_sharedDirReplacesInstanceCopy()
    {
        QTemporaryDir tmp;
        const QString zip = tmp.filePath(QStringLiteral("resolver.zip"));
        QVERIFY(writeResolverZip(zip));
        Ed3kJdResolver r;
        JdResolverConfig cfg;
        cfg.dataDir = tmp.filePath(QStringLiteral("resolver"));
        cfg.zip = zip;
        cfg.java = QStringLiteral("/usr/bin/java");
        r.setConfig(cfg);
        QVERIFY(QFileInfo(cfg.dataDir + QStringLiteral("/plugins")).isDir());
        cfg.sharedDir = tmp.filePath(QStringLiteral("shared"));
        r.setConfig(cfg);
        QVERIFY(r.available());
        QVERIFY(!QFileInfo::exists(cfg.dataDir + QStringLiteral("/plugins")));
        QVERIFY(r.pluginRoot().startsWith(cfg.sharedDir));
    }

    /// #155: mixed app versions share the folder: the best version of our api wins, by revision
    void jdResolver_sharedVersionPicksOurApi()
    {
        QTemporaryDir tmp;
        const QString shared = tmp.filePath(QStringLiteral("shared"));
        const QString ours = tmp.filePath(QStringLiteral("ours.zip"));
        const QString older = tmp.filePath(QStringLiteral("older.zip"));
        const QString foreign = tmp.filePath(QStringLiteral("foreign.zip"));
        const QByteArray api = QByteArray::number(Ed3kJdResolver::kProtocol);
        QVERIFY(writeResolverZip(ours, "53800", api));
        QVERIFY(writeResolverZip(older, "53700", api));
        QVERIFY(writeResolverZip(foreign, "53900", QByteArray::number(Ed3kJdResolver::kProtocol + 1)));
        QString error;
        const QString rootOurs = Ed3kJdResolver::installShared(ours, shared, &error);
        QVERIFY(!Ed3kJdResolver::installShared(older, shared, &error).isEmpty());   // used last
        QVERIFY(!Ed3kJdResolver::installShared(foreign, shared, &error).isEmpty());
        QCOMPARE(Ed3kJdResolver::sharedVersion(shared), rootOurs);
        QVERIFY(Ed3kJdResolver::sharedVersion(tmp.filePath(QStringLiteral("none"))).isEmpty());
    }

#ifndef Q_OS_WIN
    /// #155: a read-only shared folder (filled by an admin): a zip that cannot go in leaves
    /// the resolver on the version there, never without plugins
    void jdResolver_sharedDirReadOnlyKeepsInstalled()
    {
        QTemporaryDir tmp;
        const QString shared = tmp.filePath(QStringLiteral("shared"));
        const QString zip1 = tmp.filePath(QStringLiteral("r1.zip"));
        const QString zip2 = tmp.filePath(QStringLiteral("r2.zip"));
        QVERIFY(writeResolverZip(zip1, "53800"));
        QVERIFY(writeResolverZip(zip2, "53900"));
        QString error;
        const QString root1 = Ed3kJdResolver::installShared(zip1, shared, &error);
        QVERIFY(!root1.isEmpty());
        QVERIFY(Ed3kJdResolver::dirWritable(shared));
        QVERIFY(QFile::setPermissions(shared, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto restore = qScopeGuard([&] {
            QFile::setPermissions(shared, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        });
        if (Ed3kJdResolver::dirWritable(shared))
            QSKIP("running as root: permissions do not hold");
        Ed3kJdResolver r;
        JdResolverConfig cfg;
        cfg.dataDir = tmp.filePath(QStringLiteral("a/ed3k/resolver"));
        cfg.sharedDir = shared;
        cfg.zip = zip2;
        cfg.java = QStringLiteral("/usr/bin/java");
        r.setConfig(cfg);
        QVERIFY2(r.available(), qPrintable(r.unavailableReason()));
        QCOMPARE(r.pluginRoot(), root1);
        cfg.zip.clear();
        r.setConfig(cfg);
        QCOMPARE(r.pluginRoot(), root1);
    }
#endif

    /// #155: instances on one sharedPluginDir fetch the zip once: one holds .fetch.lock, the
    /// others wait and take its zip; a tick picks up what another instance fetched
    void resolverUpdater_sharedDirFetchesOnce()
    {
        QTemporaryDir tmp;
        const QString served = tmp.filePath(QStringLiteral("served.zip"));
        QVERIFY(writeResolverZip(served, "53800", QByteArray::number(Ed3kJdResolver::kProtocol)));
        QFile f(served);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray zipBytes = f.readAll();
        f.close();
        FakeHttpServer http;
        QVERIFY(http.isListening());
        int zipRequests = 0;
        http.handler = [&](const QByteArray& path, const QByteArray&) -> FakeHttpServer::Response {
            if (path == "/resolver.zip") {
                ++zipRequests;
                return {200, zipBytes};
            }
            const QJsonObject res{{QStringLiteral("url"), http.url(QStringLiteral("/resolver.zip")).toString()},
                                  {QStringLiteral("sha256"), QString::fromLatin1(fileSha256(served))},
                                  {QStringLiteral("size"), zipBytes.size()},
                                  {QStringLiteral("jdRevision"), 53800},
                                  {QStringLiteral("api"), Ed3kJdResolver::kProtocol}};
            return {200, QJsonDocument(QJsonObject{{QStringLiteral("latest"), QStringLiteral("9.9.9")},
                                                   {QStringLiteral("hosterResolver"), res}})
                             .toJson()};
        };
        const QString dir = tmp.filePath(QStringLiteral("shared/update"));
        const auto make = [&] {
            auto u = std::make_unique<Ed3kResolverUpdater>(dir);
            u->setManifestUrl(http.url(QStringLiteral("/emuleqt-version.json")));
            u->setLockRetryMs(50);
            u->setBundledZip({});
            return u;
        };
        auto a = make();
        auto b = make();
        auto c = make();
        // another instance fetches: b waits, asks nothing
        QVERIFY(QDir().mkpath(dir));
        auto other = std::make_unique<QLockFile>(dir + QStringLiteral("/.fetch.lock"));
        QVERIFY(other->tryLock(0));
        QSignalSpy readyB(b.get(), &Ed3kResolverUpdater::zipReady);
        QVERIFY(b->fetchFirst());
        QVERIFY(b->busy());
        QTest::qWait(200);
        QCOMPARE(http.requestCount(), 0);
        // it ends; a fetches before b looks again (no event loop in between)
        other.reset();
        QSignalSpy readyA(a.get(), &Ed3kResolverUpdater::zipReady);
        QVERIFY(a->fetchFirst());
        QTRY_COMPARE_WITH_TIMEOUT(readyA.size(), 1, 10000);
        // b takes a's zip instead of a second download
        QTRY_COMPARE_WITH_TIMEOUT(readyB.size(), 1, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(!b->busy(), 5000);
        QCOMPARE(b->zipToUse(), a->zipToUse());
        QCOMPARE(zipRequests, 1);
        // c was up all along: its tick reads update.json, no request of its own
        QSignalSpy readyC(c.get(), &Ed3kResolverUpdater::zipReady);
        const int requests = http.requestCount();
        c->setSchedule(true, 24);
        QTRY_COMPARE_WITH_TIMEOUT(readyC.size(), 1, 5000);
        QCOMPARE(c->fetchedRevision(), 53800);
        QTest::qWait(200);
        QCOMPARE(http.requestCount(), requests);   // a's check counts for c
    }

    /// a check right after another, update.json still queued: the updater's own lock is no
    /// other instance's (was: a 30 s wait); others still see it held until the file is written
    void resolverUpdater_checkWhileStateQueued()
    {
        QTemporaryDir tmp;
        FakeHttpServer http;
        QVERIFY(http.isListening());
        http.handler = [](const QByteArray&, const QByteArray&) -> FakeHttpServer::Response {
            return {200, R"({"latest":"9.9.9"})"};
        };
        const QString dir = tmp.filePath(QStringLiteral("update"));
        // the writer stands still: what is queued stays queued
        auto& writer = eMule::BackgroundFileWriter::instance();
        QSemaphore started;
        QSemaphore gate;
        const auto open = qScopeGuard([&] {
            gate.release();
            writer.flush();   // the lambda uses the semaphores
        });
        writer.write(tmp.filePath(QStringLiteral("block.json")), "x", [&](const QString&, const QByteArray&) {
            started.release();
            gate.acquire();
            return true;
        });
        QVERIFY(started.tryAcquire(1, 5000));

        const QString bundled = tmp.filePath(QStringLiteral("bundled.zip"));
        QVERIFY(writeResolverZip(bundled, "53779", "2"));   // none: no scheduled check
        Ed3kResolverUpdater u(dir);
        u.setManifestUrl(http.url(QStringLiteral("/emuleqt-version.json")));
        u.setBundledZip(bundled);
        QSignalSpy checked(&u, &Ed3kResolverUpdater::checked);
        u.setSchedule(true, 24);
        QTRY_COMPARE_WITH_TIMEOUT(checked.size(), 1, 10000);
        QVERIFY(writer.pending(dir + QStringLiteral("/update.json")).has_value());
        const int requests = http.requestCount();
        u.checkNow();
        QTRY_COMPARE_WITH_TIMEOUT(checked.size(), 2, 5000);
        QCOMPARE(http.requestCount(), requests + 1);

        QLockFile other(dir + QStringLiteral("/.fetch.lock"));
        other.setStaleLockTime(0);
        QVERIFY(!other.tryLock(0));
        gate.release();
        writer.flush();
        QVERIFY(QFileInfo::exists(dir + QStringLiteral("/update.json")));
        QVERIFY(other.tryLock(1000));
    }

    /// #155: switching to a shared folder copies a fetched zip along; the old folder stays
    /// (the caller drops an instance folder, never the shared one)
    void resolverUpdater_setDirCopiesZip()
    {
        QTemporaryDir tmp;
        const QString own = tmp.filePath(QStringLiteral("own"));
        const QString shared = tmp.filePath(QStringLiteral("shared/update"));
        QVERIFY(QDir().mkpath(own));
        const QString zip = own + QStringLiteral("/resolver-r53800.zip");
        QVERIFY(writeResolverZip(zip, "53800", QByteArray::number(Ed3kJdResolver::kProtocol)));
        {
            QFile st(own + QStringLiteral("/update.json"));
            QVERIFY(st.open(QIODevice::WriteOnly));
            st.write(QJsonDocument(QJsonObject{{QStringLiteral("file"), QStringLiteral("resolver-r53800.zip")},
                                               {QStringLiteral("revision"), 53800},
                                               {QStringLiteral("api"), Ed3kJdResolver::kProtocol}})
                         .toJson());
        }
        Ed3kResolverUpdater u(own);
        QCOMPARE(u.zipToUse(), zip);
        u.setDir(shared);
        QCOMPARE(u.dir(), shared);
        QCOMPARE(u.zipToUse(), shared + QStringLiteral("/resolver-r53800.zip"));
        QVERIFY(QFileInfo::exists(zip));
        // a second instance sees it there
        Ed3kResolverUpdater v(shared);
        QCOMPARE(v.fetchedRevision(), 53800);
        // and back: the shared zip is copied, not taken
        u.setDir(own + QStringLiteral("2"));
        QVERIFY(QFileInfo::exists(shared + QStringLiteral("/resolver-r53800.zip")));
        QCOMPARE(u.fetchedRevision(), 53800);
    }

    /// #88: the built resolver.zip packs JD's core; only plugins are loose files and the
    /// jars a headless resolver never loads stay out. Skips without a built zip.
    /// revision.txt, api.txt and the layout read from a zip; an old zip has no api
    void resolverZip_info()
    {
        QTemporaryDir tmp;
        const QString zip = tmp.filePath(QStringLiteral("resolver.zip"));
        QVERIFY(writeResolverZip(zip, "53800", "2"));
        auto info = Ed3kJdResolver::readZipInfo(zip);
        QCOMPARE(info.revision, 53800);
        QCOMPARE(info.api, 2);
        QVERIFY(info.layout);
        QVERIFY(writeResolverZip(zip));
        info = Ed3kJdResolver::readZipInfo(zip);
        QCOMPARE(info.revision, 53779);
        QCOMPARE(info.api, 0);
        QVERIFY(writeZip(zip, {{QStringLiteral("resolver/revision.txt"), "1"}}));
        QVERIFY(!Ed3kJdResolver::readZipInfo(zip).layout);
        QCOMPARE(Ed3kJdResolver::readZipInfo(tmp.filePath(QStringLiteral("none.zip"))).revision, 0);
    }

    /// only our api, only newer, only https (http on loopback for tests), with a hash
    void resolverUpdater_wanted()
    {
        HosterResolverRelease r;
        r.file = {QStringLiteral("https://emule-qt.org/pub/resolver.zip"), QString(64, u'a'), 1000};
        r.jdRevision = 53800;
        r.api = Ed3kJdResolver::kProtocol;
        QVERIFY(Ed3kResolverUpdater::wanted(r, 53779));
        QVERIFY(!Ed3kResolverUpdater::wanted(r, 53800));
        auto other = r;
        other.api = Ed3kJdResolver::kProtocol + 1;
        QString why;
        QVERIFY(!Ed3kResolverUpdater::wanted(other, 0, &why));
        QVERIFY2(why.contains(QStringLiteral("api")), qPrintable(why));
        other.api = 0;   // an old manifest: never
        QVERIFY(!Ed3kResolverUpdater::wanted(other, 0));
        other = r;
        other.file.url = QStringLiteral("http://emule-qt.org/pub/resolver.zip");
        QVERIFY(!Ed3kResolverUpdater::wanted(other, 0));
        other.file.url = QStringLiteral("http://127.0.0.1:1/resolver.zip");
        QVERIFY(Ed3kResolverUpdater::wanted(other, 0));
        other = r;
        other.file.sha256.clear();
        QVERIFY(!Ed3kResolverUpdater::wanted(other, 0));
    }

    /// manifest → zip fetched and checked → zipToUse() picks it over an older bundled one;
    /// a later bundled zip that caught up removes it
    void resolverUpdater_fetchesNewerZip()
    {
        QTemporaryDir tmp;
        const QString bundled = tmp.filePath(QStringLiteral("bundled.zip"));
        QVERIFY(writeResolverZip(bundled, "53779", "2"));
        const QString served = tmp.filePath(QStringLiteral("served.zip"));
        QVERIFY(writeResolverZip(served, "53800", QByteArray::number(Ed3kJdResolver::kProtocol)));
        QFile f(served);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray zipBytes = f.readAll();
        f.close();

        FakeHttpServer http;
        QVERIFY(http.isListening());
        int api = Ed3kJdResolver::kProtocol;
        http.handler = [&](const QByteArray& path, const QByteArray&) -> FakeHttpServer::Response {
            if (path == "/resolver.zip")
                return {200, zipBytes};
            const QJsonObject res{{QStringLiteral("url"), http.url(QStringLiteral("/resolver.zip")).toString()},
                                  {QStringLiteral("sha256"), QString::fromLatin1(fileSha256(served))},
                                  {QStringLiteral("size"), zipBytes.size()},
                                  {QStringLiteral("jdRevision"), 53800},
                                  {QStringLiteral("api"), api}};
            return {200, QJsonDocument(QJsonObject{{QStringLiteral("latest"), QStringLiteral("9.9.9")},
                                                   {QStringLiteral("hosterResolver"), res}})
                             .toJson()};
        };
        const QString dir = tmp.filePath(QStringLiteral("update"));
        {
            Ed3kResolverUpdater u(dir);
            u.setManifestUrl(http.url(QStringLiteral("/emuleqt-version.json")));
            u.setBundledZip(bundled);
            QCOMPARE(u.zipToUse(), bundled);
            // another api: checked, nothing fetched
            api = Ed3kJdResolver::kProtocol + 1;
            QSignalSpy checked(&u, &Ed3kResolverUpdater::checked);
            u.setSchedule(true, 24);
            QTRY_COMPARE_WITH_TIMEOUT(checked.size(), 1, 10000);
            QVERIFY(checked.first().at(0).toBool());
            QCOMPARE(u.zipToUse(), bundled);
            QVERIFY(u.lastChecked().isValid());

            api = Ed3kJdResolver::kProtocol;
            QSignalSpy ready(&u, &Ed3kResolverUpdater::zipReady);
            u.checkNow();
            QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 10000);
            QCOMPARE(u.fetchedRevision(), 53800);
            QCOMPARE(u.zipToUse(), QDir(dir).filePath(QStringLiteral("resolver-r53800.zip")));
            QCOMPARE(fileSha256(u.zipToUse()), fileSha256(served));

            // the interval holds the next scheduled check back
            const int requests = http.requestCount();
            u.checkSchedule();
            QTest::qWait(200);
            QCOMPARE(http.requestCount(), requests);
        }
        {
            // a restart remembers it
            Ed3kResolverUpdater u(dir);
            u.setBundledZip(bundled);
            QCOMPARE(u.fetchedRevision(), 53800);
            QCOMPARE(u.zipToUse(), QDir(dir).filePath(QStringLiteral("resolver-r53800.zip")));
            // an application update ships a newer zip: the fetched one goes
            const QString newer = tmp.filePath(QStringLiteral("newer.zip"));
            QVERIFY(writeResolverZip(newer, "53900", "2"));
            u.setBundledZip(newer);
            QCOMPARE(u.zipToUse(), newer);
            QVERIFY(!QFileInfo::exists(QDir(dir).filePath(QStringLiteral("resolver-r53800.zip"))));
        }
        eMule::BackgroundFileWriter::instance().flush();   // update.json is queued: on disk before tmp goes
    }

    /// ffmpeg for HLS: this platform's zip of the manifest's "ffmpeg" entry, both binaries
    /// installed into <base>/ffmpeg and started once (-version)
    void ffmpegTool_installsFromManifest()
    {
        QTemporaryDir tmp;
        const QString zip = tmp.filePath(QStringLiteral("ff.zip"));
#ifdef Q_OS_WIN
        // no program here prints "ffmpeg version": installed, then refused as not starting
        const QByteArray body = "MZ not a program";
#else
        const QByteArray body = "#!/bin/sh\necho 'ffmpeg version 9.0-test'\n";
#endif
        // in a folder, as upstream zips have it
        QVERIFY(writeZip(zip, {{QStringLiteral("bin/") + Ed3kFfmpegTool::exe(QStringLiteral("ffmpeg")), body},
                               {QStringLiteral("bin/") + Ed3kFfmpegTool::exe(QStringLiteral("ffprobe")), body},
                               {QStringLiteral("README.txt"), "x"}}));
        QFile f(zip);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray zipBytes = f.readAll();
        f.close();
        FakeHttpServer http;
        QVERIFY(http.isListening());
        bool withEntry = false;
        http.handler = [&](const QByteArray& path, const QByteArray&) -> FakeHttpServer::Response {
            if (path == "/ff.zip")
                return {200, zipBytes};
            QJsonObject root{{QStringLiteral("latest"), QStringLiteral("9.9.9")}};
            if (withEntry) {
                const QJsonObject d{{QStringLiteral("url"), http.url(QStringLiteral("/ff.zip")).toString()},
                                    {QStringLiteral("sha256"), QString::fromLatin1(fileSha256(zip))},
                                    {QStringLiteral("size"), zipBytes.size()}};
                root.insert(QStringLiteral("ffmpeg"),
                            QJsonObject{{QStringLiteral("version"), QStringLiteral("9.0-test")},
                                        {QStringLiteral("downloads"), QJsonObject{{VersionManifest::platformKey(), d}}}});
            }
            return {200, QJsonDocument(root).toJson()};
        };
        const QString base = tmp.filePath(QStringLiteral("ed3k"));
        {
            // no entry for this platform: failed, logged, no new try right away
            Ed3kFfmpegTool t(base);
            t.setManifestUrl(http.url(QStringLiteral("/emuleqt-version.json")));
            QVERIFY(!t.download());   // not allowed: hoster downloads off
            t.setAllowed(true);
            QVERIFY(t.download());
            QTRY_COMPARE_WITH_TIMEOUT(t.state(), Ed3kFfmpegTool::State::Failed, 10000);
            QVERIFY2(t.error().contains(QStringLiteral("no ffmpeg for")), qPrintable(t.error()));
            QVERIFY(!t.download());
        }
        withEntry = true;
        Ed3kFfmpegTool t(base);
        t.setManifestUrl(http.url(QStringLiteral("/emuleqt-version.json")));
        t.setAllowed(true);
        QVERIFY(t.download());
        QVERIFY(t.busy());
        // Unpacking lasts through the -version start
        QTRY_VERIFY_WITH_TIMEOUT(!t.busy(), 30000);
        const QDir dir(t.toolDir());
        QVERIFY(QFileInfo(dir.filePath(Ed3kFfmpegTool::exe(QStringLiteral("ffmpeg")))).isFile());
        QVERIFY(QFileInfo(dir.filePath(Ed3kFfmpegTool::exe(QStringLiteral("ffprobe")))).isFile());
        QVERIFY(!QFileInfo::exists(dir.filePath(QStringLiteral("README.txt"))));
        QVERIFY(!QFileInfo::exists(t.toolDir() + QStringLiteral(".tmp")));
        QVERIFY(!QFileInfo::exists(QDir(base).filePath(QStringLiteral("ffmpeg-download.zip"))));
#ifdef Q_OS_WIN
        QCOMPARE(t.state(), Ed3kFfmpegTool::State::Failed);
        QVERIFY2(t.error().contains(QStringLiteral("does not start")), qPrintable(t.error()));
#else
        QCOMPARE(t.state(), Ed3kFfmpegTool::State::Ready);
        QCOMPARE(t.ffmpeg(), QFileInfo(dir.filePath(QStringLiteral("ffmpeg"))).absoluteFilePath());
        QCOMPARE(t.ffprobe(), QFileInfo(dir.filePath(QStringLiteral("ffprobe"))).absoluteFilePath());
        QVERIFY(QFileInfo(t.ffmpeg()).isExecutable());
        // a restart finds it without a fetch
        Ed3kFfmpegTool again(base);
        again.locate();
        QCOMPARE(again.state(), Ed3kFfmpegTool::State::Ready);
        QCOMPARE(again.ffmpeg(), t.ffmpeg());
#endif
    }

    /// no zip shipped: nothing at start, fetched once a hoster link wants plugins
    void resolverUpdater_noZipWaitsForLink()
    {
        QTemporaryDir tmp;
        const QString served = tmp.filePath(QStringLiteral("served.zip"));
        QVERIFY(writeResolverZip(served, "53800", QByteArray::number(Ed3kJdResolver::kProtocol)));
        QFile f(served);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray zipBytes = f.readAll();
        f.close();
        FakeHttpServer http;
        QVERIFY(http.isListening());
        http.handler = [&](const QByteArray& path, const QByteArray&) -> FakeHttpServer::Response {
            if (path == "/resolver.zip")
                return {200, zipBytes};
            const QJsonObject res{{QStringLiteral("url"), http.url(QStringLiteral("/resolver.zip")).toString()},
                                  {QStringLiteral("sha256"), QString::fromLatin1(fileSha256(served))},
                                  {QStringLiteral("size"), zipBytes.size()},
                                  {QStringLiteral("jdRevision"), 53800},
                                  {QStringLiteral("api"), Ed3kJdResolver::kProtocol}};
            return {200, QJsonDocument(QJsonObject{{QStringLiteral("latest"), QStringLiteral("9.9.9")},
                                                   {QStringLiteral("hosterResolver"), res}})
                             .toJson()};
        };
        Ed3kResolverUpdater u(tmp.filePath(QStringLiteral("update")));
        u.setManifestUrl(http.url(QStringLiteral("/emuleqt-version.json")));
        u.setBundledZip({});
        u.setSchedule(true, 24);
        QTest::qWait(200);
        QCOMPARE(http.requestCount(), 0);   // not at start

        QSignalSpy ready(&u, &Ed3kResolverUpdater::zipReady);
        QVERIFY(u.fetchFirst());
        QVERIFY(u.fetchFirst());   // running: still fetching
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 10000);
        QCOMPARE(u.fetchedRevision(), 53800);
        QVERIFY(!u.fetchFirst());   // there now

        // the resolver asks once, and says why it waits
        JdResolverConfig cfg;
        cfg.enabled = true;
        cfg.java = tmp.filePath(QStringLiteral("no-java"));
        cfg.dataDir = tmp.filePath(QStringLiteral("resolver"));
        Ed3kJdResolver r;
        r.setConfig(cfg);
        QSignalSpy needed(&r, &Ed3kJdResolver::pluginsNeeded);
        r.wantPlugins();
        QCOMPARE(needed.size(), 1);
        r.setFetching(true);
        r.wantPlugins();
        QCOMPARE(needed.size(), 1);
        QCOMPARE(r.unavailableReason(), QStringLiteral("Downloading resolver plugins"));
        r.setFetching(false);
        cfg.zip = u.zipToUse();
        r.setConfig(cfg);
        QTRY_VERIFY_WITH_TIMEOUT(!r.installing(), 10000);
        QVERIFY(!r.pluginRoot().isEmpty());
        r.wantPlugins();
        QCOMPARE(needed.size(), 1);   // plugins there
    }

    /// a zip whose content is not what the manifest says is dropped
    void resolverUpdater_rejectsWrongZip()
    {
        QTemporaryDir tmp;
        const QString served = tmp.filePath(QStringLiteral("served.zip"));
        QVERIFY(writeResolverZip(served, "53800", "99"));   // api inside differs
        QFile f(served);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray zipBytes = f.readAll();
        FakeHttpServer http;
        http.handler = [&](const QByteArray& path, const QByteArray&) -> FakeHttpServer::Response {
            if (path == "/resolver.zip")
                return {200, zipBytes};
            const QJsonObject res{{QStringLiteral("url"), http.url(QStringLiteral("/resolver.zip")).toString()},
                                  {QStringLiteral("sha256"), QString::fromLatin1(fileSha256(served))},
                                  {QStringLiteral("size"), zipBytes.size()},
                                  {QStringLiteral("jdRevision"), 53800},
                                  {QStringLiteral("api"), Ed3kJdResolver::kProtocol}};
            return {200, QJsonDocument(QJsonObject{{QStringLiteral("latest"), QStringLiteral("9.9.9")},
                                                   {QStringLiteral("hosterResolver"), res}})
                             .toJson()};
        };
        const QString dir = tmp.filePath(QStringLiteral("update"));
        Ed3kResolverUpdater u(dir);
        u.setManifestUrl(http.url(QStringLiteral("/m.json")));
        QSignalSpy checked(&u, &Ed3kResolverUpdater::checked);
        QVERIFY(u.fetchFirst());   // no zip: only on demand
        QTRY_COMPARE_WITH_TIMEOUT(checked.size(), 1, 10000);
        QVERIFY(!checked.first().at(0).toBool());
        QVERIFY(u.zipToUse().isEmpty());
        QVERIFY(!u.fetchFirst());   // retried after kFirstRetrySecs only
        QVERIFY(QDir(dir).entryList({QStringLiteral("*.zip")}, QDir::Files).isEmpty());
    }

    /// background reads: the bundled revision comes later; a fetched zip serves meanwhile, then
    /// the newer bundled one takes over (zipReady) and the fetched one goes
    void resolverUpdater_readsBundledZipOnAWorker()
    {
        QTemporaryDir tmp;
        const QString dir = tmp.filePath(QStringLiteral("update"));
        QVERIFY(QDir().mkpath(dir));
        const QString fetched = QDir(dir).filePath(QStringLiteral("resolver-r53800.zip"));
        QVERIFY(writeResolverZip(fetched, "53800", QByteArray::number(Ed3kJdResolver::kProtocol)));
        {
            QFile f(QDir(dir).filePath(QStringLiteral("update.json")));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QJsonDocument(QJsonObject{{QStringLiteral("file"), QStringLiteral("resolver-r53800.zip")},
                                              {QStringLiteral("revision"), 53800},
                                              {QStringLiteral("api"), Ed3kJdResolver::kProtocol}})
                        .toJson());
        }
        const QString bundled = tmp.filePath(QStringLiteral("bundled.zip"));
        QVERIFY(writeResolverZip(bundled, "53900", QByteArray::number(Ed3kJdResolver::kProtocol)));
        Ed3kResolverUpdater u(dir);
        u.setBackgroundReads(true);
        QSignalSpy ready(&u, &Ed3kResolverUpdater::zipReady);
        u.setBundledZip(bundled);
        QVERIFY(u.bundledPending());
        QCOMPARE(u.zipToUse(), fetched);
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 10000);
        QVERIFY(!u.bundledPending());
        QCOMPARE(u.zipToUse(), bundled);
        QVERIFY(!QFileInfo::exists(fetched));
        eMule::BackgroundFileWriter::instance().flush();   // update.json is queued: on disk before tmp goes
    }

    /// background installs: links wait while a worker unpacks the zip
    void jdResolver_installsOnAWorker()
    {
        QTemporaryDir tmp;
        const QString zip = tmp.filePath(QStringLiteral("r.zip"));
        QVERIFY(writeResolverZip(zip, "53779", "2"));
        Ed3kJdResolver r;
        r.setBackgroundInstalls(true);
        JdResolverConfig cfg;
        cfg.dataDir = tmp.filePath(QStringLiteral("resolver"));
        cfg.zip = zip;
        cfg.enabled = true;
        r.setConfig(cfg);
        QVERIFY(r.installing());
        QTRY_VERIFY_WITH_TIMEOUT(!r.installing(), 10000);
        QCOMPARE(r.engineVersion(), QStringLiteral("r53779"));
    }

    /// a new zip waits while the sidecar runs; once it ends, the new plugins are unpacked
    void jdResolver_newZipWaitsForIdle()
    {
#ifdef Q_OS_WIN
        QSKIP("fake java is a shell script");
#else
        QTemporaryDir tmp;
        const QString oldZip = tmp.filePath(QStringLiteral("old.zip"));
        const QString newZip = tmp.filePath(QStringLiteral("new.zip"));
        QVERIFY(writeResolverZip(oldZip, "53779", "2"));
        QVERIFY(writeResolverZip(newZip, "53800", "2"));
        const QString java = tmp.filePath(QStringLiteral("java"));
        {
            QFile f(java);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("#!/bin/sh\necho $$ > pid\nexec sleep 30\n");
            f.close();
            QVERIFY(f.setPermissions(f.permissions() | QFileDevice::ExeOwner));
        }
        Ed3kJdResolver r;
        JdResolverConfig cfg;
        cfg.dataDir = tmp.filePath(QStringLiteral("resolver"));
        cfg.zip = oldZip;
        cfg.java = java;
        r.setConfig(cfg);
        QCOMPARE(r.engineVersion(), QStringLiteral("r53779"));
        QSignalSpy events(&r, &Ed3kResolver::taskEvent);
        const auto first = r.match(QStringLiteral("https://x.example/f"));
        QVERIFY(r.running());

        cfg.zip = newZip;
        r.setConfig(cfg);
        QVERIFY(r.running());   // not cut
        QCOMPARE(r.pendingZip(), newZip);
        QCOMPARE(r.pendingVersion(), QStringLiteral("r53800"));
        QCOMPARE(r.engineVersion(), QStringLiteral("r53779"));
        QCOMPARE(r.config().zip, oldZip);

        // the sidecar ends (killed here; the idle stop takes the same path)
        const QString pidFile = QDir(cfg.dataDir).filePath(QStringLiteral("pid"));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(pidFile).size() > 0, 10000);
        QFile pf(pidFile);
        QVERIFY(pf.open(QIODevice::ReadOnly));
        QVERIFY(::kill(pid_t(pf.readAll().trimmed().toInt()), SIGTERM) == 0);
        QTRY_VERIFY_WITH_TIMEOUT(!r.running(), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(!events.isEmpty(), 10000);   // the open task failed, not lost
        QCOMPARE(events.first().at(0).value<Ed3kResolver::TaskId>(), first);
        QTRY_VERIFY_WITH_TIMEOUT(!r.installing(), 10000);
        QVERIFY(r.pendingZip().isEmpty());
        QCOMPARE(r.config().zip, newZip);
        QCOMPARE(r.engineVersion(), QStringLiteral("r53800"));
        QVERIFY2(r.unavailableReason().isEmpty(), qPrintable(r.unavailableReason()));
#endif
    }

    void bundledZip_layout()
    {
        const QString zip = Ed3kJdResolver::findBundledZip();
        if (zip.isEmpty())
            QSKIP("no resolver.zip: run scripts/build-hoster-resolver.sh");
        ArchiveReader reader;
        QVERIFY2(reader.open(zip), qPrintable(reader.lastError()));
        const QStringList names = reader.entryNames();
        QVERIFY(names.contains(QStringLiteral("resolver/Core.jar")));
        QVERIFY(names.contains(QStringLiteral("resolver/revision.txt")));
        QVERIFY(names.contains(QStringLiteral("resolver/jd/plugins/hoster/ArchiveOrg.class")));
        QVERIFY(names.contains(QStringLiteral("resolver/libs/seamless-util.jar")));   // ArchiveOrg uses it
        QVERIFY(names.contains(QStringLiteral("resolver/libs/bcprov-jdk15on.jar")));
        qsizetype files = 0;
        for (const QString& n : names) {
            QVERIFY2(!n.startsWith(QStringLiteral("resolver/classes/")), qPrintable(n));
            const QString base = n.section(u'/', -1);
            for (const auto* dropped : {"cling-", "seamless-http", "seamless-xml", "jsvg", "jna_platform.jar"})
                QVERIFY2(!(n.startsWith(QStringLiteral("resolver/libs/")) && base.startsWith(QLatin1StringView(dropped))), qPrintable(n));
            if (!n.endsWith(u'/'))
                ++files;
            if (n.endsWith(QStringLiteral(".class")))
                QVERIFY2(n.startsWith(QStringLiteral("resolver/jd/plugins/hoster/"))
                             || n.startsWith(QStringLiteral("resolver/jd/plugins/decrypter/")),
                         qPrintable(n));
        }
        QVERIFY2(files < 4000, qPrintable(QString::number(files)));
    }

    /// off: a request fails at once and creates no JD folder
    void jdResolver_offCreatesNoJdDir()
    {
        QTemporaryDir tmp;
        const QString data = tmp.filePath(QStringLiteral("cfg/ed3k/resolver"));
        Ed3kJdResolver r;
        JdResolverConfig cfg;
        cfg.dataDir = data;
        cfg.java = QStringLiteral("/usr/bin/java");
        cfg.enabled = false;
        r.setConfig(cfg);
        QSignalSpy spy(&r, &Ed3kResolver::taskEvent);
        r.match(QStringLiteral("https://x.example/"));
        QTRY_COMPARE(spy.size(), 1);
        QCOMPARE(spy.at(0).at(1).value<ResolverEvent>().kind, ResolverEvent::Kind::Failed);
        QVERIFY(!QFileInfo::exists(tmp.filePath(QStringLiteral("cfg"))));
    }

    /// one folder for ed3k: the runtime under config/ed3k/java
    void javaRuntime_livesUnderEd3kDir()
    {
        QTemporaryDir tmp;
        const QString ed3kDir = tmp.filePath(QStringLiteral("Config/ed3k"));
        Ed3kJavaRuntime java(ed3kDir);
        QCOMPARE(java.runtimeDir(), ed3kDir + QStringLiteral("/java/jre"));
    }

    /// a runtime an older version fetched to <eMuleQt>/runtime/jre is moved in, not fetched again
    void javaRuntime_oldRuntimeDirIsMoved()
    {
        QTemporaryDir tmp;
        const QString legacy = tmp.filePath(QStringLiteral("runtime/jre"));
        QVERIFY(QDir().mkpath(legacy + QStringLiteral("/bin")));
        {
            QFile f(legacy + QStringLiteral("/release"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("JAVA_VERSION=\"21\"");
        }
        const QString ed3kDir = tmp.filePath(QStringLiteral("Config/ed3k"));
        Ed3kJavaRuntime java(ed3kDir, legacy);
        java.locate(QString());
        QVERIFY(QFileInfo::exists(ed3kDir + QStringLiteral("/java/jre/release")));
        QVERIFY(!QFileInfo::exists(legacy));
        QVERIFY(!QFileInfo::exists(tmp.filePath(QStringLiteral("runtime"))));
    }

    /// nothing is fetched until hoster downloads are switched on
    void javaRuntime_downloadNeedsHosters()
    {
        QTemporaryDir tmp;
        Ed3kJavaRuntime java(tmp.path());
        QVERIFY(!java.allowed());
        QVERIFY(!java.download());
        QCOMPARE(java.state(), Ed3kJavaRuntime::State::Unknown);
        QVERIFY(!QFileInfo::exists(java.runtimeDir() + QStringLiteral(".tmp")));
    }

    /// #155: with sharedPluginDir the runtime goes to <shared>/java/jre; probed before the
    /// instance's own; a read-only shared folder is probed but fetched into the instance's
    void javaRuntime_sharedDir()
    {
#ifdef Q_OS_WIN
        const QString kJavaExe = QStringLiteral("java.exe");
#else
        const QString kJavaExe = QStringLiteral("java");
#endif
        QTemporaryDir tmp;
        const QString ed3kDir = tmp.filePath(QStringLiteral("Config/ed3k"));
        const QString shared = tmp.filePath(QStringLiteral("shared"));
        const auto fakeJava = [&kJavaExe](const QString& home) {
            QVERIFY(QDir().mkpath(home + QStringLiteral("/bin")));
            QFile j(home + QStringLiteral("/bin/") + kJavaExe);
            QVERIFY(j.open(QIODevice::WriteOnly));
        };
        fakeJava(shared + QStringLiteral("/java/jre"));
        fakeJava(ed3kDir + QStringLiteral("/java/jre"));
        Ed3kJavaRuntime java(ed3kDir);
        java.setSharedDir(shared, true);
        QCOMPARE(java.runtimeDir(), shared + QStringLiteral("/java/jre"));
        const QStringList c = java.candidates({});
        const qsizetype s = c.indexOf(QDir::cleanPath(shared + QStringLiteral("/java/jre/bin/") + kJavaExe));
        const qsizetype o = c.indexOf(QDir::cleanPath(ed3kDir + QStringLiteral("/java/jre/bin/") + kJavaExe));
        QVERIFY(s >= 0 && o > s);
        java.setSharedDir(shared, false);
        QCOMPARE(java.runtimeDir(), ed3kDir + QStringLiteral("/java/jre"));
    }

    /// #155: an instance's own runtime moves into an empty shared folder, not fetched again
    void javaRuntime_sharedDirAdoptsOwn()
    {
        QTemporaryDir tmp;
        const QString ed3kDir = tmp.filePath(QStringLiteral("Config/ed3k"));
        const QString shared = tmp.filePath(QStringLiteral("shared"));
        QVERIFY(QDir().mkpath(ed3kDir + QStringLiteral("/java/jre/bin")));
        {
            QFile f(ed3kDir + QStringLiteral("/java/jre/release"));
            QVERIFY(f.open(QIODevice::WriteOnly));
        }
        Ed3kJavaRuntime java(ed3kDir);
        java.setSharedDir(shared, true);
        java.locate(QString());
        QVERIFY(QFileInfo::exists(shared + QStringLiteral("/java/jre/release")));
        QVERIFY(!QFileInfo::exists(ed3kDir + QStringLiteral("/java/jre")));
        QTRY_VERIFY_WITH_TIMEOUT(java.state() != Ed3kJavaRuntime::State::Probing, 60000);
    }

#ifndef Q_OS_WIN
    /// #155: another instance fetches into the shared folder: this one waits (no request of
    /// its own), then probes what that one installed and drops its own copy
    void javaRuntime_sharedDirWaitsForOtherFetch()
    {
        QTemporaryDir tmp;
        const QString ed3kDir = tmp.filePath(QStringLiteral("Config/ed3k"));
        const QString shared = tmp.filePath(QStringLiteral("shared"));
        QVERIFY(QDir().mkpath(shared + QStringLiteral("/java")));
        auto other = std::make_unique<QLockFile>(shared + QStringLiteral("/java/.install.lock"));
        QVERIFY(other->tryLock(0));
        // an own broken copy, kept until the shared one runs
        QVERIFY(QDir().mkpath(ed3kDir + QStringLiteral("/java/jre")));
        Ed3kJavaRuntime java(ed3kDir);
        java.setLockRetryMs(50);
        java.setSharedDir(shared, true);
        java.setAllowed(true);
        QVERIFY(java.download());
        QCOMPARE(java.state(), Ed3kJavaRuntime::State::Downloading);
        QTest::qWait(200);
        QCOMPARE(java.state(), Ed3kJavaRuntime::State::Downloading);
        QVERIFY(!QFileInfo::exists(shared + QStringLiteral("/java/jre.tmp")));
        // the other instance installs a runtime (a script answering like java) and ends
        const QString home = shared + QStringLiteral("/java/jre");
        QVERIFY(QDir().mkpath(home + QStringLiteral("/bin")));
        QFile j(home + QStringLiteral("/bin/java"));
        QVERIFY(j.open(QIODevice::WriteOnly));
        j.write(QStringLiteral("#!/bin/sh\necho 'java.specification.version = 21'\necho 'java.vendor = Test'\n"
                               "echo 'os.arch = %1'\n").arg(Ed3kJavaRuntime::hostArch()).toUtf8());
        j.close();
        QVERIFY(j.setPermissions(j.permissions() | QFileDevice::ExeOwner));
        other.reset();
        QTRY_COMPARE_WITH_TIMEOUT(java.state(), Ed3kJavaRuntime::State::Ready, 15000);
        QCOMPARE(java.runtime()->java, home + QStringLiteral("/bin/java"));
        QVERIFY(!QFileInfo::exists(ed3kDir + QStringLiteral("/java/jre")));
    }
#endif

    void javaRuntime_parsesProperties()
    {
        const QByteArray out = "Property settings:\n    java.home = /opt/jdk\n    java.specification.version = 21\n"
                               "    java.vendor = Eclipse Adoptium\n    os.arch = aarch64\nopenjdk version \"21.0.5\"\n";
        const auto info = Ed3kJavaRuntime::parseProperties(out, QStringLiteral("/opt/jdk/bin/java"));
        QVERIFY(info);
        QCOMPARE(info->feature, 21);
        QCOMPARE(info->arch, QStringLiteral("arm64"));
        QCOMPARE(info->vendor, QStringLiteral("Eclipse Adoptium"));
        const auto old = Ed3kJavaRuntime::parseProperties("    java.specification.version = 1.8\n    os.arch = amd64\n", {});
        QCOMPARE(old->feature, 8);
        QCOMPARE(old->arch, QStringLiteral("x86_64"));
        QVERIFY(!Ed3kJavaRuntime::parseProperties("garbage", {}));
    }

    void javaRuntime_parsesAdoptium()
    {
        // no multi-line raw string here: moc loses the next slot after one
        const QByteArray json = "[{\"binary\":{\"package\":{\"link\":\"https://github.com/adoptium/x.tar.gz\","
                                "\"checksum\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\","
                                "\"name\":\"x.tar.gz\",\"size\":47000000}}}]";
        const auto p = Ed3kJavaRuntime::parseAdoptium(json);
        QVERIFY(p);
        QCOMPARE(p->name, QStringLiteral("x.tar.gz"));
        QCOMPARE(p->size, qint64{47000000});
        // a name with a path, a plain http link or a bad checksum is refused
        QVERIFY(!Ed3kJavaRuntime::parseAdoptium(QByteArray(json).replace("x.tar.gz\",\"size", "../x\",\"size")));
        QVERIFY(!Ed3kJavaRuntime::parseAdoptium(QByteArray(json).replace("https://github", "http://github")));
        QVERIFY(!Ed3kJavaRuntime::parseAdoptium(QByteArray(json).replace("0123456789abcdef0123", "xyz")));
        QVERIFY(Ed3kJavaRuntime::adoptiumUrl().startsWith(QStringLiteral("https://api.adoptium.net/v3/assets/latest/21/")));
    }

    void javaRuntime_candidatesStartWithPref()
    {
        QTemporaryDir tmp;
        const QString fake = tmp.filePath(QStringLiteral("java"));
        QFile f(fake);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
        Ed3kJavaRuntime rt(tmp.path());
        const QStringList c = rt.candidates(fake);
        QVERIFY(!c.isEmpty());
        QCOMPARE(c.first(), QDir::cleanPath(fake));
        QCOMPARE(c.count(QDir::cleanPath(fake)), 1);
    }

    /// Per-user installs are looked for: %LOCALAPPDATA%\Programs\<vendor> on Windows,
    /// ~/.sdkman elsewhere.
    void javaRuntime_candidatesHavePerUserInstalls()
    {
        QTemporaryDir tmp;
#ifdef Q_OS_WIN
        const char* var = "LOCALAPPDATA";
        const QString home = tmp.filePath(QStringLiteral("Programs/Eclipse Adoptium/jdk-21.0.5.11-hotspot"));
        const QString exe = QStringLiteral("bin/java.exe");
#else
        const char* var = "HOME";
        const QString home = tmp.filePath(QStringLiteral(".sdkman/candidates/java/21.0.5-tem"));
        const QString exe = QStringLiteral("bin/java");
#endif
        QVERIFY(QDir().mkpath(QDir(home).filePath(QStringLiteral("bin"))));
        QFile f(QDir(home).filePath(exe));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
        const QByteArray saved = qgetenv(var);
        qputenv(var, tmp.path().toLocal8Bit());
        Ed3kJavaRuntime rt(tmp.filePath(QStringLiteral("ed3k")));
        const QStringList c = rt.candidates({});
        qputenv(var, saved);
        QVERIFY2(c.contains(QDir::cleanPath(f.fileName())), qPrintable(c.join(u'\n')));
    }

    /// Windows: a JDK found by its installer's registry key alone (no PATH, JAVA_HOME or
    /// Program Files). Skipped without one installed.
    void javaRuntime_candidatesReadRegistry()
    {
#ifndef Q_OS_WIN
        QSKIP("Windows only");
#else
        QStringList homes;
        for (const char* key : {"Microsoft\\JDK", "Eclipse Adoptium\\JDK", "Eclipse Adoptium\\JRE"}) {
            QSettings reg(QStringLiteral("HKEY_LOCAL_MACHINE\\SOFTWARE\\") + QString::fromLatin1(key), QSettings::Registry64Format);
            for (const QString& v : reg.childGroups())
                homes << reg.value(v + QStringLiteral("/hotspot/MSI/Path")).toString();
        }
        homes.removeAll(QString());
        if (homes.isEmpty())
            QSKIP("no Temurin or Microsoft JDK installed");
        const QString java = QDir::cleanPath(QDir(homes.first()).filePath(QStringLiteral("bin/java.exe")));
        const char* vars[] = {"JAVA_HOME", "PATH", "ProgramFiles", "ProgramW6432", "LOCALAPPDATA"};
        QList<QByteArray> saved;
        for (const char* v : vars) {
            saved << qgetenv(v);
            qunsetenv(v);
        }
        QTemporaryDir tmp;
        Ed3kJavaRuntime rt(tmp.path());
        const QStringList c = rt.candidates({});
        for (int i = 0; i < int(std::size(vars)); ++i)
            qputenv(vars[i], saved[i]);
        QVERIFY2(c.contains(java), qPrintable(c.join(u'\n')));
#endif
    }

    /// The real thing: a Java found on this machine, resolver.zip installed, JDownloader's
    /// archive.org plugin, the file through the join into incoming. Network: only with
    /// EMULE_HOSTER_LIVE=1 and a built resolver.zip (scripts/build-hoster-resolver.sh).
    void live_jdResolverDownloads()
    {
        if (qEnvironmentVariable("EMULE_HOSTER_LIVE") != QLatin1StringView("1"))
            QSKIP("live: set EMULE_HOSTER_LIVE=1");
        const QString zip = Ed3kJdResolver::findBundledZip();
        if (zip.isEmpty())
            QSKIP("no resolver.zip: run scripts/build-hoster-resolver.sh");
        QTemporaryDir tmp;
        Ed3kJavaRuntime java(tmp.path());
        java.locate({});
        QTRY_VERIFY_WITH_TIMEOUT(java.state() != Ed3kJavaRuntime::State::Probing, 60000);
        if (!java.runtime())
            QSKIP("no Java 17+ on this machine");

        Ed3kJdResolver resolver;
        JdResolverConfig cfg;
        cfg.java = java.runtime()->java;
        cfg.dataDir = tmp.filePath(QStringLiteral("resolver"));
        cfg.zip = zip;
        resolver.setConfig(cfg);
        QVERIFY2(resolver.available(), qPrintable(resolver.unavailableReason()));
        // a puzzle image of an earlier run: cleared when the sidecar starts
        const QString oldPuzzle = tmp.filePath(QStringLiteral("resolver/jd/captchas/k2s.cc/old.jpg"));
        QVERIFY(QDir().mkpath(QFileInfo(oldPuzzle).path()));
        QFile f(oldPuzzle);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("jpg");
        f.close();

        Ed3kSession session;
        QVERIFY(session.start(loopback(tmp.filePath(QStringLiteral("cfg")))));
        Ed3kHosterJoin join(session, tmp.filePath(QStringLiteral("cfg")));
        join.setResolver(&resolver);
        Ed3kHosterPrefs prefs;
        prefs.enabled = true;
        join.setConfig(prefs, tmp.filePath(QStringLiteral("temp")), tmp.filePath(QStringLiteral("incoming")));
        join.start();
        const auto ids = join.addLinks(QStringLiteral("https://archive.org/download/testmp3testfile/mpthreetest.mp3"));
        QCOMPARE(ids.size(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(join.item(ids[0])->state == Ed3kHosterJoin::State::Complete
                                     || join.item(ids[0])->state == Ed3kHosterJoin::State::Failed,
                                 180000);
        const auto item = *join.item(ids[0]);
        QVERIFY2(item.state == Ed3kHosterJoin::State::Complete, qPrintable(item.reasonArg));
        QCOMPARE(item.name, QStringLiteral("mpthreetest.mp3"));
        QCOMPARE(QFileInfo(item.file).size(), qint64(198658));
        QVERIFY(!item.rootHex.isEmpty());
        QVERIFY(!QFileInfo::exists(oldPuzzle));
    }

    /// Every link container in data/dlc through the real sidecar (JD's DLC plugin asks
    /// service.jdownloader.org for each key): links come back, with the package names.
    /// EMULE_HOSTER_LIVE=1; the service refuses for a while after many files ("limit": skipped).
    void live_jdResolverOpensContainers()
    {
        if (qEnvironmentVariable("EMULE_HOSTER_LIVE") != QLatin1StringView("1"))
            QSKIP("live: set EMULE_HOSTER_LIVE=1");
        const QString zip = Ed3kJdResolver::findBundledZip();
        if (zip.isEmpty())
            QSKIP("no resolver.zip: run scripts/build-hoster-resolver.sh");
        const QDir dlcDir(QStringLiteral(EMULE_STRINGIFY(EMULE_PROJECT_DATA_DIR) "/dlc"));
        const QFileInfoList files = dlcDir.entryInfoList({QStringLiteral("*.dlc"), QStringLiteral("*.rsdf"), QStringLiteral("*.ccf")},
                                                        QDir::Files, QDir::Name);
        if (files.isEmpty())
            QSKIP("no containers in data/dlc");
        QTemporaryDir tmp;
        Ed3kJavaRuntime java(tmp.path());
        java.locate({});
        QTRY_VERIFY_WITH_TIMEOUT(java.state() != Ed3kJavaRuntime::State::Probing, 60000);
        if (!java.runtime())
            QSKIP("no Java 17+ on this machine");
        Ed3kJdResolver resolver;
        JdResolverConfig cfg;
        cfg.java = java.runtime()->java;
        cfg.dataDir = tmp.filePath(QStringLiteral("resolver"));
        cfg.zip = zip;
        resolver.setConfig(cfg);
        QVERIFY2(resolver.available(), qPrintable(resolver.unavailableReason()));

        Ed3kSession session;
        QVERIFY(session.start(loopback(tmp.filePath(QStringLiteral("cfg")))));
        Ed3kHosterJoin join(session, tmp.filePath(QStringLiteral("cfg")));
        join.setResolver(&resolver);
        Ed3kHosterPrefs prefs;
        prefs.enabled = true;
        join.setConfig(prefs, tmp.filePath(QStringLiteral("temp")), tmp.filePath(QStringLiteral("incoming")));
        // no join.start(): a container needs only the resolver
        for (const QFileInfo& fi : files) {
            QFile f(fi.filePath());
            QVERIFY(f.open(QIODevice::ReadOnly));
            std::optional<Opened> got;
            const auto c = connect(&join, &Ed3kHosterJoin::containerOpened, this, opened(got));
            QVERIFY(join.openContainer(f.readAll(), fi.fileName()) != 0);
            QTRY_VERIFY_WITH_TIMEOUT(got, 180000);
            disconnect(c);
            if (got->code == QLatin1StringView("limit"))
                QSKIP(qPrintable(QStringLiteral("DLC service limit at %1").arg(fi.fileName())));
            QVERIFY2(!got->links.isEmpty(), qPrintable(fi.fileName() + u' ' + got->code + u' ' + got->text));
            for (const ResolverLink& l : std::as_const(got->links)) {
                QVERIFY2(l.url.startsWith(QStringLiteral("http")), qPrintable(l.url));
                qInfo("%s: [%s] %s %s pw=%s", qPrintable(fi.fileName()), qPrintable(l.package), qPrintable(l.name),
                      qPrintable(l.url), qPrintable(l.passwords.join(u',')));
            }
            // the test files made for this (data/dlc/archive-*.dlc): known contents
            if (fi.fileName() == QLatin1StringView("archive-test-mp3.dlc")) {
                QCOMPARE(got->links.size(), 1);
                QCOMPARE(got->links[0].url, QStringLiteral("https://archive.org/download/testmp3testfile/mpthreetest.mp3"));
                QCOMPARE(got->links[0].name, QStringLiteral("mpthreetest.mp3"));
                QCOMPARE(got->links[0].package, QStringLiteral("Archive Test MP3"));
            } else if (fi.fileName() == QLatin1StringView("archive-two-packages.dlc")) {
                QCOMPARE(got->links.size(), 2);
                QCOMPARE(got->links[1].package, QStringLiteral("Archive Sample Video"));
                QStringList pws = got->links[1].passwords;   // JD keeps them in a hash set
                pws.sort();
                QCOMPARE(pws, (QStringList{QStringLiteral("emuleqt"), QStringLiteral("second pw")}));
            }
        }
    }

    /// Click'n'Load through the real sidecar: JD's DummyCNL runs jk in Rhino for the key and
    /// decrypts an archive.org link (AES-128-CBC, key = IV = "1234567890123456"). EMULE_HOSTER_LIVE=1.
    void live_jdResolverClickNLoad()
    {
        if (qEnvironmentVariable("EMULE_HOSTER_LIVE") != QLatin1StringView("1"))
            QSKIP("live: set EMULE_HOSTER_LIVE=1");
        const QString zip = Ed3kJdResolver::findBundledZip();
        if (zip.isEmpty())
            QSKIP("no resolver.zip: run scripts/build-hoster-resolver.sh");
        QTemporaryDir tmp;
        Ed3kJavaRuntime java(tmp.path());
        java.locate({});
        QTRY_VERIFY_WITH_TIMEOUT(java.state() != Ed3kJavaRuntime::State::Probing, 60000);
        if (!java.runtime())
            QSKIP("no Java 17+ on this machine");
        Ed3kJdResolver resolver;
        JdResolverConfig cfg;
        cfg.java = java.runtime()->java;
        cfg.dataDir = tmp.filePath(QStringLiteral("resolver"));
        cfg.zip = zip;
        resolver.setConfig(cfg);
        QVERIFY2(resolver.available(), qPrintable(resolver.unavailableReason()));
        Ed3kSession session;
        QVERIFY(session.start(loopback(tmp.filePath(QStringLiteral("cfg")))));
        Ed3kHosterJoin join(session, tmp.filePath(QStringLiteral("cfg")));
        join.setResolver(&resolver);
        Ed3kHosterPrefs prefs;
        prefs.enabled = true;
        join.setConfig(prefs, tmp.filePath(QStringLiteral("temp")), tmp.filePath(QStringLiteral("incoming")));
        const QString crypted = QStringLiteral("LqIguTAYsa6MSCA2694wFP+1AkY5NCqrJT+rwTSim5sbuiEKlUIpoKaS79CYxwl7na46P0CyJW0ygblIUgUBoQ==");
        const QString want = QStringLiteral("https://archive.org/download/testmp3testfile/mpthreetest.mp3");
        // jk (a JavaScript function), then k (the key as hex)
        for (const bool viaJk : {true, false}) {
            Ed3kHosterJoin::ClickNLoad post;
            post.crypted = crypted;
            if (viaJk)
                post.jk = QStringLiteral("function f(){ return '31323334353637383930313233343536';}");
            else
                post.k = QStringLiteral("31323334353637383930313233343536");
            post.package = QStringLiteral("CNL Test");
            std::optional<Opened> got;
            const auto c = connect(&join, &Ed3kHosterJoin::clickNLoadOpened, this, opened(got));
            QVERIFY(join.openClickNLoad(post) != 0);
            QTRY_VERIFY_WITH_TIMEOUT(got, 180000);
            disconnect(c);
            QVERIFY2(got->code.isEmpty(), qPrintable(got->code + u' ' + got->text));
            QCOMPARE(got->links.size(), 1);
            QCOMPARE(got->links[0].url, want);
            QCOMPARE(got->links[0].package, QStringLiteral("CNL Test"));
        }
    }

    /// #88: two sidecars at once from one shared copy; JD writes nothing into it
    void live_jdResolverSharedDir()
    {
        if (qEnvironmentVariable("EMULE_HOSTER_LIVE") != QLatin1StringView("1"))
            QSKIP("live: set EMULE_HOSTER_LIVE=1");
        const QString zip = Ed3kJdResolver::findBundledZip();
        if (zip.isEmpty())
            QSKIP("no resolver.zip: run scripts/build-hoster-resolver.sh");
        QTemporaryDir tmp;
        Ed3kJavaRuntime java(tmp.path());
        java.locate({});
        QTRY_VERIFY_WITH_TIMEOUT(java.state() != Ed3kJavaRuntime::State::Probing, 60000);
        if (!java.runtime())
            QSKIP("no Java 17+ on this machine");
        const QString shared = tmp.filePath(QStringLiteral("shared"));
        Ed3kJdResolver a;
        Ed3kJdResolver b;
        for (auto [r, name] : {std::pair{&a, "a"}, std::pair{&b, "b"}}) {
            JdResolverConfig cfg;
            cfg.java = java.runtime()->java;
            cfg.dataDir = tmp.filePath(QLatin1StringView(name) + QStringLiteral("/resolver"));
            cfg.sharedDir = shared;
            cfg.zip = zip;
            r->setConfig(cfg);
            QVERIFY2(r->available(), qPrintable(r->unavailableReason()));
        }
        QCOMPARE(a.pluginRoot(), b.pluginRoot());
        const QDateTime installed = QDateTime::currentDateTime();

        const QString url = QStringLiteral("https://archive.org/download/testmp3testfile/mpthreetest.mp3");
        std::optional<ResolverEvent> ra;
        std::optional<ResolverEvent> rb;
        connect(&a, &Ed3kResolver::taskEvent, this, [&ra](Ed3kResolver::TaskId, const ResolverEvent& e) {
            if (e.isFinal())
                ra = e;
        });
        connect(&b, &Ed3kResolver::taskEvent, this, [&rb](Ed3kResolver::TaskId, const ResolverEvent& e) {
            if (e.isFinal())
                rb = e;
        });
        a.check(url, std::nullopt);
        b.check(url, std::nullopt);
        QTRY_VERIFY_WITH_TIMEOUT(ra && rb, 180000);
        QVERIFY2(ra->kind == ResolverEvent::Kind::Found, qPrintable(ra->code + u' ' + ra->text));
        QVERIFY2(rb->kind == ResolverEvent::Kind::Found, qPrintable(rb->code + u' ' + rb->text));
        QCOMPARE(ra->size, quint64(198658));
        QCOMPARE(rb->size, quint64(198658));

        // JD's state went to each instance's jd/, not the shared plugins
        QVERIFY(QFileInfo(tmp.filePath(QStringLiteral("a/resolver/jd/cfg"))).isDir());
        QVERIFY(QFileInfo(tmp.filePath(QStringLiteral("b/resolver/jd/cfg"))).isDir());
        QDirIterator it(a.pluginRoot(), QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            if (it.fileInfo().isFile())
                QVERIFY2(it.fileInfo().lastModified() < installed, qPrintable(it.filePath()));
        }
    }

    /// Resume through the real sidecar: the front of the file in data.part, JD goes on from
    /// there (archive.org takes ranges) and tells from = have; the whole file is the same.
    void live_jdResolverResumes()
    {
        if (qEnvironmentVariable("EMULE_HOSTER_LIVE") != QLatin1StringView("1"))
            QSKIP("live: set EMULE_HOSTER_LIVE=1");
        const QString zip = Ed3kJdResolver::findBundledZip();
        if (zip.isEmpty())
            QSKIP("no resolver.zip: run scripts/build-hoster-resolver.sh");
        QTemporaryDir tmp;
        Ed3kJavaRuntime java(tmp.path());
        java.locate({});
        QTRY_VERIFY_WITH_TIMEOUT(java.state() != Ed3kJavaRuntime::State::Probing, 60000);
        if (!java.runtime())
            QSKIP("no Java 17+ on this machine");
        Ed3kJdResolver resolver;
        JdResolverConfig cfg;
        cfg.java = java.runtime()->java;
        cfg.dataDir = tmp.filePath(QStringLiteral("resolver"));
        cfg.zip = zip;
        resolver.setConfig(cfg);
        QVERIFY2(resolver.available(), qPrintable(resolver.unavailableReason()));

        const QString url = QStringLiteral("https://archive.org/download/testmp3testfile/mpthreetest.mp3");
        // the whole file once, for its bytes
        std::map<Ed3kResolver::TaskId, std::vector<ResolverEvent>> seen;
        connect(&resolver, &Ed3kResolver::taskEvent, this,
                [&seen](Ed3kResolver::TaskId t, const ResolverEvent& e) { seen[t].push_back(e); });
        const auto done = [&seen](Ed3kResolver::TaskId t) -> const ResolverEvent* {
            for (const ResolverEvent& e : seen[t])
                if (e.isFinal())
                    return &e;
            return nullptr;
        };
        const QString dir1 = tmp.filePath(QStringLiteral("t1"));
        QDir().mkpath(dir1);
        const auto t1 = resolver.open(url, std::nullopt, dir1, 0);
        QTRY_VERIFY_WITH_TIMEOUT(done(t1), 180000);
        QCOMPARE(done(t1)->kind, ResolverEvent::Kind::Done);
        QFile whole(done(t1)->path);
        QVERIFY(whole.open(QIODevice::ReadOnly));
        const QByteArray data = whole.readAll();
        QVERIFY(data.size() > 100000);

        // again with the first half on disk
        const qsizetype have = data.size() / 2;
        const QString dir2 = tmp.filePath(QStringLiteral("t2"));
        QDir().mkpath(dir2);
        {
            QFile part(QDir(dir2).filePath(QStringLiteral("data.part")));
            QVERIFY(part.open(QIODevice::WriteOnly));
            part.write(data.left(have));
        }
        const auto t2 = resolver.open(url, std::nullopt, dir2, std::uint64_t(have));
        QTRY_VERIFY_WITH_TIMEOUT(done(t2), 180000);
        QCOMPARE(done(t2)->kind, ResolverEvent::Kind::Done);
        std::optional<std::uint64_t> from;
        for (const ResolverEvent& e : seen[t2])
            if (e.from && !from)
                from = e.from;
        QVERIFY(from);
        QCOMPARE(*from, std::uint64_t(have));
        QFile again(done(t2)->path);
        QVERIFY(again.open(QIODevice::ReadOnly));
        QCOMPARE(again.readAll(), data);
    }

    /// HLS through the real sidecar on a machine without ffmpeg: JD skips with FFMPEG_MISSING,
    /// the resolver asks (needTools), Ed3kFfmpegTool fetches the zip a local manifest names,
    /// the paths go in (setTools) and the same task downloads the stream.
    /// EMULE_HOSTER_LIVE_FFMPEG=<an ffmpeg zip of scripts/publish-ffmpeg.sh>; ffmpeg must not be on PATH
    void live_jdResolverFetchesFfmpeg()
    {
        const QString ffZip = qEnvironmentVariable("EMULE_HOSTER_LIVE_FFMPEG");
        if (ffZip.isEmpty())
            QSKIP("live: set EMULE_HOSTER_LIVE_FFMPEG=<ffmpeg-<v>-<platform>.zip>");
        if (!QStandardPaths::findExecutable(Ed3kFfmpegTool::exe(QStringLiteral("ffmpeg"))).isEmpty())
            QSKIP("ffmpeg is on PATH: JD would find it");
        const QString zip = Ed3kJdResolver::findBundledZip();
        if (zip.isEmpty())
            QSKIP("no resolver.zip: run scripts/build-hoster-resolver.sh");
        QTemporaryDir tmp;
        Ed3kJavaRuntime java(tmp.path());
        java.locate({});
        QTRY_VERIFY_WITH_TIMEOUT(java.state() != Ed3kJavaRuntime::State::Probing, 60000);
        if (!java.runtime())
            QSKIP("no Java 17+ on this machine");

        // a 4 s stream, made with the zip's own ffmpeg from a folder JD never looks in
        const QString gen = tmp.filePath(QStringLiteral("gen"));
        {
            ArchiveReader r;
            QVERIFY(r.open(ffZip) && r.extractAll(gen));
        }
        const QString hls = tmp.filePath(QStringLiteral("hls"));
        QVERIFY(QDir().mkpath(hls));
        QProcess mk;
        mk.setProcessChannelMode(QProcess::MergedChannels);
        mk.start(QDir(gen).filePath(Ed3kFfmpegTool::exe(QStringLiteral("ffmpeg"))),
                 {QStringLiteral("-hide_banner"), QStringLiteral("-loglevel"), QStringLiteral("error"),
                  QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), QStringLiteral("testsrc=duration=4:size=320x240:rate=25"),
                  QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), QStringLiteral("sine=frequency=440:duration=4"),
                  QStringLiteral("-c:v"), QStringLiteral("libx264"), QStringLiteral("-c:a"), QStringLiteral("aac"), QStringLiteral("-shortest"),
                  QStringLiteral("-f"), QStringLiteral("hls"), QStringLiteral("-hls_time"), QStringLiteral("1"),
                  QStringLiteral("-hls_playlist_type"), QStringLiteral("vod"),
                  QStringLiteral("-hls_segment_filename"), QDir(hls).filePath(QStringLiteral("seg%d.ts")),
                  QDir(hls).filePath(QStringLiteral("stream.m3u8"))});
        QVERIFY(mk.waitForFinished(60000));
        QVERIFY2(mk.exitCode() == 0, mk.readAll().constData());
        QVERIFY(QDir(gen).removeRecursively());

        QFile zf(ffZip);
        QVERIFY(zf.open(QIODevice::ReadOnly));
        const QByteArray zipBytes = zf.readAll();
        zf.close();
        FakeHttpServer http;
        QVERIFY(http.isListening());
        http.handler = [&](const QByteArray& path, const QByteArray&) -> FakeHttpServer::Response {
            if (path == "/ff.zip")
                return {200, zipBytes};
            if (path == "/emuleqt-version.json") {
                const QJsonObject d{{QStringLiteral("url"), http.url(QStringLiteral("/ff.zip")).toString()},
                                    {QStringLiteral("sha256"), QString::fromLatin1(fileSha256(ffZip))},
                                    {QStringLiteral("size"), zipBytes.size()}};
                const QJsonObject ff{{QStringLiteral("version"), QStringLiteral("live")},
                                     {QStringLiteral("downloads"), QJsonObject{{VersionManifest::platformKey(), d}}}};
                return {200, QJsonDocument(QJsonObject{{QStringLiteral("latest"), QStringLiteral("9.9.9")},
                                                       {QStringLiteral("ffmpeg"), ff}}).toJson()};
            }
            QFile f(QDir(hls).filePath(QString::fromLatin1(path.mid(1))));
            if (path.contains("..") || !f.open(QIODevice::ReadOnly))
                return {404, {}};
            const QByteArray type = path.endsWith(".m3u8") ? "application/vnd.apple.mpegurl" : "video/mp2t";
            return {200, f.readAll(), {{"Content-Type", type}}};
        };

        Ed3kFfmpegTool tool(tmp.filePath(QStringLiteral("ed3k")));
        tool.setManifestUrl(http.url(QStringLiteral("/emuleqt-version.json")));
        tool.setAllowed(true);
        tool.locate();
        QCOMPARE(tool.state(), Ed3kFfmpegTool::State::Missing);

        Ed3kJdResolver resolver;
        JdResolverConfig cfg;
        cfg.java = java.runtime()->java;
        cfg.dataDir = tmp.filePath(QStringLiteral("resolver"));
        cfg.zip = zip;
        cfg.loopbackHosters = true;   // the guard lets 127.0.0.1 through
        resolver.setConfig(cfg);
        QVERIFY2(resolver.available(), qPrintable(resolver.unavailableReason()));
        // DaemonApp's wiring
        int asked = 0;
        connect(&resolver, &Ed3kJdResolver::toolsNeeded, this, [&] {
            ++asked;
            if (!tool.download())
                resolver.toolsFailed(tool.error());
        });
        connect(&tool, &Ed3kFfmpegTool::stateChanged, this, [&] {
            if (tool.state() == Ed3kFfmpegTool::State::Ready) {
                JdResolverConfig c = resolver.config();
                c.ffmpeg = tool.ffmpeg();
                c.ffprobe = tool.ffprobe();
                resolver.setConfig(c);
            } else if (tool.state() == Ed3kFfmpegTool::State::Failed) {
                resolver.toolsFailed(tool.error());
            }
        });
        std::vector<ResolverEvent> seen;
        connect(&resolver, &Ed3kResolver::taskEvent, this,
                [&seen](Ed3kResolver::TaskId, const ResolverEvent& e) { seen.push_back(e); });
        const auto final = [&seen]() -> const ResolverEvent* {
            for (const ResolverEvent& e : seen)
                if (e.isFinal())
                    return &e;
            return nullptr;
        };
        const QString dir = tmp.filePath(QStringLiteral("t"));
        QDir().mkpath(dir);
        // m3u8:// keeps JD's m3u8 crawler (a plain loopback URL would go to DirectHTTP)
        resolver.open(QStringLiteral("m3u8://") + http.url(QStringLiteral("/stream.m3u8")).toString(), std::nullopt, dir, 0);
        QTRY_VERIFY_WITH_TIMEOUT(final(), 600000);
        const ResolverEvent* done = final();
        QVERIFY2(done->kind == ResolverEvent::Kind::Done, qPrintable(done->code + QLatin1Char(' ') + done->text));
        QCOMPARE(asked, 1);
        QCOMPARE(tool.state(), Ed3kFfmpegTool::State::Ready);
        QVERIFY(std::ranges::any_of(seen, [](const ResolverEvent& e) {
            return e.kind == ResolverEvent::Kind::Status && e.text == QLatin1StringView("ffmpeg");
        }));
        QVERIFY(std::ranges::any_of(seen, [](const ResolverEvent& e) { return e.muxed; }));
        qInfo("HLS done: %s, %llu bytes", qPrintable(done->name), qulonglong(QFileInfo(done->path).size()));
        QVERIFY(QFileInfo(done->path).size() > 10000);
    }

    /// Temurin fetched from adoptium.net, its SHA-256 checked, unpacked with tar and found.
    /// About 45 MB: only with EMULE_HOSTER_LIVE_JAVA=1.
    void live_javaDownload()
    {
        if (qEnvironmentVariable("EMULE_HOSTER_LIVE_JAVA") != QLatin1StringView("1"))
            QSKIP("live: set EMULE_HOSTER_LIVE_JAVA=1");
        QTemporaryDir tmp;
        Ed3kJavaRuntime java(tmp.path());
        java.setAllowed(true);
        QVERIFY(java.download());
        QTRY_VERIFY_WITH_TIMEOUT(java.state() == Ed3kJavaRuntime::State::Ready || java.state() == Ed3kJavaRuntime::State::Failed
                                     || java.state() == Ed3kJavaRuntime::State::Missing,
                                 600000);
        QVERIFY2(java.state() == Ed3kJavaRuntime::State::Ready, qPrintable(java.error()));
        QCOMPARE(java.runtime()->feature, Ed3kJavaRuntime::kDownloadFeature);
        QVERIFY(java.runtime()->java.startsWith(java.runtimeDir()));
    }
#endif
};

QTEST_GUILESS_MAIN(tst_Ed3kHoster)
#include "tst_Ed3kHoster.moc"
