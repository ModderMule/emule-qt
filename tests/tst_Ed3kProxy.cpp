/// @file tst_Ed3kProxy.cpp
/// @brief The hoster proxy service on a loopback node (proxy.md): nothing is made under
/// config/ed3k for it while no hoster can proxy (no premium account), also across a stop and a
/// new start; missing files load as an empty store.

#include "Ed3kCredit.h"
#include "Ed3kFfi.h"
#include "Ed3kHosterJoin.h"
#include "Ed3kJdResolver.h"
#include "Ed3kProxy.h"
#include "Ed3kProxyLinkFilter.h"
#include "Ed3kSession.h"

#include <QDir>
#include <QFileInfo>
#include <QHostAddress>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include <map>
#include <memory>
#include <optional>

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

/// A hoster whose file grows up to the limit told; cancel() stops it.
class FakeHoster : public Ed3kResolver {
public:
    QByteArray data;
    bool tellSize = true;
    std::optional<bool> tellResume = true;
    bool canResume = true;
    bool stall = false;              ///< opens write nothing
    int maxDownloads = 4;
    qint64 trafficLeft = -1;         ///< -1: unlimited
    qint64 trafficMax = 0;
    struct Run {
        QString part;
        qsizetype at = 0;
        std::optional<std::uint64_t> from;
        std::uint64_t limit = 0;
    };
    std::map<TaskId, Run> runs;
    QList<std::uint64_t> haves;      ///< have of each open
    QList<std::uint64_t> limits;     ///< every setLimit
    int mostAtOnce = 0;
    int cancels = 0;

    bool available() const override { return true; }
    QString unavailableReason() const override { return {}; }
    QString description() const override { return QStringLiteral("fake"); }
    TaskId match(const QString& url) override
    {
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Matched;
        e.host = QUrl(url).host();
        return later(e);
    }
    TaskId sites(const QString& host) override
    {
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Sites;
        e.host = host;
        e.sites = {host, QStringLiteral("alias.example")};
        return later(e);
    }
    TaskId check(const QString&, const std::optional<ResolverAccount>& a) override
    {
        checkedPremium = a && a->premium;
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Found;
        e.name = QStringLiteral("movie.mkv");
        e.size = tellSize ? std::uint64_t(data.size()) : 0;
        e.resumable = tellResume;
        return later(e);
    }
    bool checkedPremium = false;
    TaskId expand(const QString&) override { return 0; }
    TaskId openContainer(const QString&) override { return 0; }
    TaskId open(const QString&, const std::optional<ResolverAccount>&, const QString& dir, std::uint64_t have) override
    {
        haves << have;
        const TaskId t = next++;
        Run r;
        r.part = QDir(dir).filePath(QStringLiteral("data.part"));
        r.at = canResume ? qsizetype(have) : 0;
        if (have > 0)
            r.from = std::uint64_t(r.at);
        if (QFileInfo(r.part).size() < qint64(have))
            qFatal("part file shorter than have");
        if (r.at == 0)
            QFile::remove(r.part);
        runs[t] = r;
        mostAtOnce = std::max(mostAtOnce, int(runs.size()));
        if (!stall)
            QTimer::singleShot(5, this, [this, t] { step(t); });
        return t;
    }
    void setLimit(TaskId t, std::uint64_t to) override
    {
        limits << to;
        if (const auto it = runs.find(t); it != runs.end())
            it->second.limit = to;
    }
    void cancel(TaskId t) override
    {
        if (runs.erase(t) == 0)
            return;
        ++cancels;
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Cancelled;
        QTimer::singleShot(5, this, [this, t, e] { emit taskEvent(t, e); });
    }
    TaskId accountCheck(const QString&, const ResolverAccount&) override
    {
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Account;
        e.valid = true;
        e.premium = true;
        e.unlimited = trafficLeft < 0;
        e.trafficLeft = trafficLeft;
        e.trafficMax = trafficMax;
        e.maxDownloads = maxDownloads;
        return later(e);
    }
    TaskId setSolverAccounts(const QList<SolverAccount>&) override { return 0; }
    TaskId solveTest(const QString&, const QString&, const QByteArray&) override { return 0; }
    void answerPuzzle(std::uint64_t, const QString&) override {}
    void setAskPuzzles(bool) override {}
    void setProxy(const QString&) override {}
    /// the last byte written by any run
    [[nodiscard]] qsizetype furthest() const
    {
        qsizetype n = 0;
        for (const auto& [t, r] : runs)
            n = std::max(n, r.at);
        return n;
    }

private:
    TaskId next = 1;
    TaskId later(const ResolverEvent& e)
    {
        const TaskId t = next++;
        QTimer::singleShot(5, this, [this, t, e] { emit taskEvent(t, e); });
        return t;
    }
    void step(TaskId t)
    {
        const auto it = runs.find(t);
        if (it == runs.end())
            return;
        Run& r = it->second;
        const qsizetype max = r.limit > 0 ? std::min(qsizetype(r.limit), data.size()) : data.size();
        if (r.at < max) {
            QFile f(r.part);
            if (!f.open(QIODevice::ReadWrite) || !f.seek(r.at))
                qFatal("cannot write");
            const qsizetype n = std::min<qsizetype>(1 << 20, max - r.at);
            f.write(data.constData() + r.at, n);
            r.at += n;
        }
        ResolverEvent e;
        e.path = r.part;
        e.from = r.from;
        e.resumable = canResume ? tellResume : std::optional<bool>(false);
        if (r.at >= data.size()) {
            e.kind = ResolverEvent::Kind::Done;
            e.size = std::uint64_t(data.size());
            runs.erase(it);
            emit taskEvent(t, e);
            return;
        }
        e.kind = ResolverEvent::Kind::Progress;
        e.bytes = std::uint64_t(r.at);
        e.total = std::uint64_t(data.size());
        emit taskEvent(t, e);
        QTimer::singleShot(5, this, [this, t] { step(t); });
    }
};

constexpr std::uint64_t kPiece = Ed3kProxyStore::kPiece;
const QString kLink = QStringLiteral("https://hoster.example/f/1");

/// A started proxy on a loopback node with a premium account at hoster.example.
struct Rig {
    QTemporaryDir tmp;
    FakeHoster hoster;
    Ed3kSession session;
    std::unique_ptr<Ed3kHosterJoin> join;
    std::unique_ptr<Ed3kProxy> proxy;
    Ed3kHosterPrefs prefs;
    Ed3kProxy::Key linkId{};
    std::uint64_t size = 0;

    bool start(qsizetype bytes)
    {
        hoster.data.resize(bytes);
        for (qsizetype i = 0; i < bytes; ++i)
            hoster.data[i] = char(i * 31 + (i >> 12));
        size = std::uint64_t(bytes);
        const auto id = ::ed3k::proxyLinkId(kLink.toStdString());
        if (!id)
            return false;
        std::copy(id->first.begin(), id->first.end(), linkId.begin());
        const QString cfg = tmp.filePath(QStringLiteral("cfg"));
        if (!session.start(loopback(cfg)))
            return false;
        join = std::make_unique<Ed3kHosterJoin>(session, cfg);
        join->setResolver(&hoster);
        prefs.enabled = true;
        prefs.accounts = {Ed3kHosterAccount{QStringLiteral("hoster.example"), QStringLiteral("me"), QStringLiteral("pw")}};
        join->setConfig(prefs, tmp.filePath(QStringLiteral("temp")), tmp.filePath(QStringLiteral("incoming")));
        join->start();
        proxy = std::make_unique<Ed3kProxy>(session, *join, cfg);
        proxy->setConfig(prefs, true);
        proxy->start();
        join->checkAccount(QStringLiteral("hoster.example"), QStringLiteral("me"), {});
        return QTest::qWaitFor([this] { return proxy->quotaOf(QStringLiteral("hoster.example")) > 0; }, 5000);
    }
    ~Rig()
    {
        if (proxy)
            proxy->stop();
        proxy.reset();
        if (join)
            join->stop();
        join.reset();
        session.stop();
    }
    [[nodiscard]] const Ed3kProxyStore::Blob* blob() const { return proxy->store()->find(linkId, size); }
    [[nodiscard]] bool held(std::uint32_t i) const { return blob() && blob()->pieces.contains(i); }
    [[nodiscard]] QByteArray read(std::uint32_t i) const
    {
        const auto* b = blob();
        return Ed3kProxyStore::readPlain(proxy->store()->pathOf(linkId, size), b->key, i * kPiece, std::uint32_t(b->pieceLen(i)),
                                         proxy->store()->cipher())
            .value_or(QByteArray());
    }
    [[nodiscard]] QByteArray expect(std::uint32_t i) const { return hoster.data.mid(qsizetype(i * kPiece), qsizetype(kPiece)); }
};

} // namespace

class tst_Ed3kProxy : public QObject {
    Q_OBJECT

private slots:
    void linkFilter_oneJudgedRecordRefuses();
    void linkFilter_waitsThenGoesOn();
    void noPremiumAccountMakesNoFiles();
    void linkTargetMustBeGlobalUnicast();
    void resumeOpensAtTheCommittedPieceBefore();
    void reCheckOfAnotherFileIsChanged();
    void resumableFromPluginAndTransfers();
    void denyListMatchesNamesAndLinks();
    void fetchStopsAfterThePiecesAsked();
    void failedFetchTellsWhy();
    void parkedFetchGoesOnFromItsWorkFile();
    void endedFetchKeepsWhatItBegan();
    void stopKeepsWhatWasBegun();
    void keptBytesStayWithinTheCap();
    void damagedTailIsFetchedAgain();
    void fileReplacedAtTheHosterIsNoticed();
    void fileChargedWholeHasToFitWhole();
    void aSeekIsASecondOpen();
    void streamLimitMakesPiecesWait();
    void aHosterThatStartsOverIsNotResumable();
    void notResumableIsFetchedToTheEnd();
    void notResumableCutShortIsDropped();
    void oneUnresumableLinkAtATime();
    void sizeIsAskedWithADownload();
    void movedCacheFolderKeepsBlobs();
    void engineStateSurvivesARestart();
    void servedRowsPerNodeAndLink();

private:
    /// the engine and the store know the blob, as after an accepted ask
    void know(Rig& r, bool resumable);
    /// piece 0 held, the first 768 KiB of piece 1 in the work file
    void fetchBegunBefore(Rig& r);
    /// the Check of a buyer's ask went as @p ev says
    void check(Rig& r, std::uint64_t ask);
};

void tst_Ed3kProxy::noPremiumAccountMakesNoFiles()
{
    QTemporaryDir tmp;
    const QString cfg = tmp.filePath(QStringLiteral("cfg"));
    Ed3kSession session;
    QVERIFY(session.start(loopback(cfg)));
    Ed3kHosterJoin join(session, cfg);
    Ed3kHosterPrefs prefs;
    // a stored login, never checked: not premium, so not proxied (§2)
    Ed3kHosterAccount acc{QStringLiteral("hoster.example"), QStringLiteral("me"), QStringLiteral("pw")};
    prefs.accounts = {acc};
    join.setConfig(prefs, tmp.filePath(QStringLiteral("temp")), tmp.filePath(QStringLiteral("incoming")));
    join.start();
    const QString state = QDir(cfg).filePath(QStringLiteral("ed3k"));
    const auto none = [&state] {
        return !QFileInfo::exists(QDir(state).filePath(QStringLiteral("proxy")))
               && !QFileInfo::exists(QDir(state).filePath(QStringLiteral("proxy.json")))
               && !QFileInfo::exists(QDir(state).filePath(QStringLiteral("proxy-budget.json")));
    };
    {
        Ed3kProxy proxy(session, join, cfg);
        proxy.setConfig(prefs, true);
        proxy.start();
        QVERIFY(proxy.isStarted());
        QVERIFY(proxy.store());
        QVERIFY(proxy.store()->blobs().isEmpty());
        QCOMPARE(proxy.quotaOf(QStringLiteral("hoster.example")), 0u);
        QTest::qWait(200);
        // a settings change and a stop save what there is: nothing
        prefs.proxyCache = 0;
        proxy.setConfig(prefs, true);
        proxy.stop();
        QVERIFY(none());
        // started again: the missing files load as an empty store
        proxy.start();
        QVERIFY(proxy.store()->blobs().isEmpty());
        proxy.stop();
    }
    QVERIFY(none());
    join.stop();
    session.stop();
}

void tst_Ed3kProxy::linkTargetMustBeGlobalUnicast()
{
    // proxy.md §4 → http-source.md §5: refused address → REFUSED{FILTERED}
    const auto ok = [](const char* ip, bool named = false) { return Ed3kProxy::linkTargetAllowed(QHostAddress(QString::fromLatin1(ip)), named); };
    QVERIFY(ok("8.8.8.8"));
    QVERIFY(ok("2a00:1450:4001:80b::200e"));
    QVERIFY(!ok("127.0.0.1"));
    QVERIFY(!ok("10.1.2.3"));
    QVERIFY(!ok("192.168.1.1"));
    QVERIFY(!ok("169.254.1.1"));
    QVERIFY(!ok("0.0.0.0"));
    QVERIFY(!ok("::1"));
    QVERIFY(!ok("fe80::1"));
    QVERIFY(!ok("fd00::1"));
    QVERIFY(!ok("::"));
    QVERIFY(!Ed3kProxy::linkTargetAllowed(QHostAddress(), false));
    // embedded IPv4 judged as IPv4
    QVERIFY(!ok("::ffff:127.0.0.1"));
    QVERIFY(ok("::ffff:8.8.8.8"));
    QVERIFY(!ok("64:ff9b::a00:1"));      // NAT64 of 10.0.0.1
    QVERIFY(ok("64:ff9b::808:808"));     // NAT64 of 8.8.8.8
    QVERIFY(!ok("2002:c0a8:101::1"));    // 6to4 of 192.168.1.1
    QVERIFY(ok("2002:808:808::1"));      // 6to4 of 8.8.8.8
    // a named network allows private ranges
    QVERIFY(ok("192.168.1.1", true));
    QVERIFY(ok("10.1.2.3", true));
}

void tst_Ed3kProxy::resumeOpensAtTheCommittedPieceBefore()
{
    constexpr std::uint64_t piece = Ed3kProxyStore::kPiece;
    Ed3kProxyStore::Blob b;
    b.size = 5 * piece;
    b.pieces[0] = Ed3kProxyStore::Piece{0, 1, QByteArray(32, 'a'), {}};
    b.pieces[1] = Ed3kProxyStore::Piece{1, 1, QByteArray(32, 'b'), {}};
    // §8: the end of the committed piece before the missing one, re-fetched and compared
    auto o = Ed3kProxy::openFor(b, 2, true);
    QCOMPARE(o.from, 2 * piece - Ed3kProxy::kOverlap);
    QCOMPARE(o.known, 2 * piece);
    QVERIFY(!o.verify);
    // it differed: that piece whole
    o = Ed3kProxy::openFor(b, 2, true, true);
    QCOMPARE(o.from, piece);
    QCOMPARE(o.known, std::uint64_t(0));
    QCOMPARE(o.verify, std::optional<std::uint32_t>(1));
    // begun already: from there on
    b.tails[2] = 700'000;
    o = Ed3kProxy::openFor(b, 2, true);
    QCOMPARE(o.known, 2 * piece + 700'000);
    QCOMPARE(o.from, o.known - Ed3kProxy::kOverlap);
    b.tails.clear();
    // nothing committed right before: at the piece itself
    o = Ed3kProxy::openFor(b, 4, true);
    QCOMPARE(o.from, 4 * piece);
    QVERIFY(!o.verify);
    o = Ed3kProxy::openFor(b, 0, true);
    QCOMPARE(o.from, std::uint64_t(0));
    QVERIFY(!o.verify);
    // not resumable: from 0, every held piece comes again (and is compared)
    o = Ed3kProxy::openFor(b, 2, false);
    QCOMPARE(o.from, std::uint64_t(0));
    QVERIFY(!o.verify);
}

void tst_Ed3kProxy::reCheckOfAnotherFileIsChanged()
{
    Ed3kProxyStore::Blob b;
    b.size = 100;
    b.checksum = QStringLiteral("md5:aa");
    // §8: another size with pieces held, or another checksum → CHANGED
    QVERIFY(!Ed3kProxy::changedAtHoster(b, 200, {}));   // nothing held: replaced quietly
    b.pieces[0] = Ed3kProxyStore::Piece{0, 1, QByteArray(32, 'a'), {}};
    QVERIFY(Ed3kProxy::changedAtHoster(b, 200, {}));
    QVERIFY(!Ed3kProxy::changedAtHoster(b, 100, QStringLiteral("md5:AA")));
    QVERIFY(!Ed3kProxy::changedAtHoster(b, 100, {}));   // none told: no claim
    QVERIFY(Ed3kProxy::changedAtHoster(b, 100, QStringLiteral("md5:bb")));
    b.checksum.clear();
    QVERIFY(!Ed3kProxy::changedAtHoster(b, 100, QStringLiteral("md5:bb")));
}

void tst_Ed3kProxy::know(Rig& r, bool resumable)
{
    const QString id = Ed3kProxyStore::fileName(r.linkId, r.size);
    const QString site = QStringLiteral("hoster.example");
    r.proxy->m_known[id] = {kLink, QStringLiteral("movie.mkv"), site, site, {}, resumable};
    r.proxy->announceBlob(r.proxy->m_store->ensure(r.linkId, r.size, QStringLiteral("movie.mkv"), site, 1, kLink));
}

void tst_Ed3kProxy::check(Rig& r, std::uint64_t ask)
{
    Ed3kProxy::Ask a;
    a.ask = ask;
    a.linkId = r.linkId;
    a.link = kLink;
    a.host = QStringLiteral("hoster.example");
    a.site = a.host;
    r.proxy->startCheck(std::move(a));
}

void tst_Ed3kProxy::resumableFromPluginAndTransfers()
{
    QVERIFY(Ed3kProxy::resumableOf(true, std::nullopt));
    QVERIFY(!Ed3kProxy::resumableOf(false, std::nullopt));
    QVERIFY(!Ed3kProxy::resumableOf(false, true));   // this link, whatever others did
    QVERIFY(!Ed3kProxy::resumableOf(true, false));   // seen not to
    QVERIFY(Ed3kProxy::resumableOf(std::nullopt, true));
    QVERIFY(!Ed3kProxy::resumableOf(std::nullopt, std::nullopt));
    // the sidecar's words
    const auto found = Ed3kJdResolver::parseEvent(R"({"ev":"found","id":3,"name":"a","size":5,"resumable":false})");
    QVERIFY(found);
    QCOMPARE(found->second.resumable, std::optional<bool>(false));
    const auto none = Ed3kJdResolver::parseEvent(R"({"ev":"found","id":3,"name":"a","size":5})");
    QVERIFY(!none->second.resumable);
    const auto acc = Ed3kJdResolver::parseEvent(R"({"ev":"account","id":4,"valid":true,"noRefill":true,"resumable":true})");
    QVERIFY(acc->second.noRefill);
    QCOMPARE(acc->second.resumable, std::optional<bool>(true));
}

void tst_Ed3kProxy::denyListMatchesNamesAndLinks()
{
    const QString list = QStringLiteral("*.exe; keygen ;https://bad.example/*");
    QVERIFY(Ed3kProxy::denied(list, QStringLiteral("Setup.EXE")));
    QVERIFY(Ed3kProxy::denied(list, QStringLiteral("my KeyGen v2.zip")));
    QVERIFY(Ed3kProxy::denied(list, QStringLiteral("https://bad.example/f/1")));
    QVERIFY(!Ed3kProxy::denied(list, QStringLiteral("movie.mkv")));
    QVERIFY(!Ed3kProxy::denied(list, QString()));
    QVERIFY(!Ed3kProxy::denied({}, QStringLiteral("x.exe")));
}

void tst_Ed3kProxy::fetchStopsAfterThePiecesAsked()
{
    Rig r;
    QVERIFY(r.start(qsizetype(5 * kPiece)));
    know(r, true);
    r.proxy->onFetch(r.linkId, r.size, 0, kLink);
    QTRY_VERIFY(r.held(0));
    QTest::qWait(100);
    // not a piece more than asked (plus the writer's buffer)
    QVERIFY(r.hoster.furthest() < qsizetype(2 * kPiece));
    QCOMPARE(r.read(0), r.expect(0));
    // the next one: the same transfer goes on
    r.proxy->onFetch(r.linkId, r.size, 1, kLink);
    QTRY_VERIFY(r.held(1));
    QCOMPARE(r.read(1), r.expect(1));
    QCOMPARE(r.hoster.haves, QList<std::uint64_t>{0});
    QVERIFY(r.proxy->budget().sold(QStringLiteral("hoster.example"), QDateTime::currentDateTime()) < 3 * kPiece);
}

// the Hoster window and the proxy cache tell why nothing came
void tst_Ed3kProxy::failedFetchTellsWhy()
{
    Rig r;
    QVERIFY(r.start(qsizetype(2 * kPiece)));
    know(r, true);
    r.hoster.stall = true;
    r.proxy->onFetch(r.linkId, r.size, 0, kLink);
    QVERIFY(r.proxy->fetchError(r.linkId, r.size).isEmpty());
    ResolverEvent e;
    e.kind = ResolverEvent::Kind::NeedsUser;
    e.text = QStringLiteral("wrong");   // a refused captcha answer
    emit r.hoster.taskEvent(r.proxy->m_fetches.begin()->second.task, e);
    QVERIFY(r.proxy->m_fetches.empty());
    QCOMPARE(r.proxy->fetchError(r.linkId, r.size), QStringLiteral("captcha"));

    // asked again, bytes come: forgotten
    r.hoster.stall = false;
    r.proxy->onFetch(r.linkId, r.size, 0, kLink);
    QTRY_VERIFY(r.held(0));
    QVERIFY(r.proxy->fetchError(r.linkId, r.size).isEmpty());
}

void tst_Ed3kProxy::parkedFetchGoesOnFromItsWorkFile()
{
    Rig r;
    QVERIFY(r.start(qsizetype(5 * kPiece)));
    know(r, true);
    r.proxy->onFetch(r.linkId, r.size, 0, kLink);
    QTRY_VERIFY(r.held(0));
    QTest::qWait(50);
    // nobody asks for a while: the connection ends, the bytes stay
    r.proxy->m_fetches.begin()->second.lastAsk = 0;
    r.proxy->sweepAsks();
    QTRY_VERIFY(!r.proxy->m_fetches.empty() && r.proxy->m_fetches.begin()->second.task == 0);
    QVERIFY(r.hoster.runs.empty());
    r.proxy->m_fetches.begin()->second.lastAsk = Ed3kProxy::nowMs();
    r.proxy->onFetch(r.linkId, r.size, 1, kLink);
    QTRY_VERIFY(r.held(1));
    QCOMPARE(r.read(1), r.expect(1));
    QCOMPARE(r.hoster.haves.size(), 2);
    QVERIFY(r.hoster.haves.at(1) > kPiece);   // mid-piece, nothing fetched twice
    // a resume at an offset was seen
    QCOMPARE(r.proxy->budget().resume(QStringLiteral("hoster.example"), QDateTime::currentDateTime()), std::optional<bool>(true));
    // parked too long: the work file goes
    QTest::qWait(50);
    r.proxy->m_fetches.begin()->second.lastAsk = 0;
    r.proxy->sweepAsks();
    QTRY_VERIFY(r.proxy->m_fetches.begin()->second.task == 0);
    r.proxy->sweepAsks();
    QVERIFY(r.proxy->m_fetches.empty());
    QTRY_VERIFY(QDir(r.proxy->workDir({})).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
}

void tst_Ed3kProxy::fetchBegunBefore(Rig& r)
{
    QVERIFY(r.start(qsizetype(5 * kPiece)));
    know(r, true);
    r.proxy->onFetch(r.linkId, r.size, 0, kLink);
    QTRY_VERIFY(r.held(0));
    // the writer's buffer of the piece after it is there too
    QTRY_COMPARE(r.proxy->m_fetches.begin()->second.onDisk, kPiece + (768ULL << 10));
}

// what an ended fetch has of the next piece isn't fetched again
void tst_Ed3kProxy::endedFetchKeepsWhatItBegan()
{
    Rig r;
    fetchBegunBefore(r);
    if (QTest::currentTestFailed())
        return;
    const QString site = QStringLiteral("hoster.example");
    const auto sold = [&] { return r.proxy->budget().sold(site, QDateTime::currentDateTime()); };
    const std::uint64_t before = sold();
    r.proxy->endFetch(r.proxy->m_fetches.begin()->first);
    QTRY_VERIFY(r.blob()->tails.contains(1));
    QCOMPARE(r.blob()->tails.at(1), 768u << 10);
    QCOMPARE(r.proxy->store()->used(), kPiece + (768ULL << 10));   // counted in the cap
    QVERIFY(!r.blob()->holds(kPiece, 1));                          // never served
    QTRY_VERIFY(QDir(r.proxy->workDir({})).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
    r.proxy->onFetch(r.linkId, r.size, 1, kLink);
    QTRY_VERIFY(r.held(1));
    QCOMPARE(r.hoster.haves.at(1), kPiece + (768ULL << 10) - Ed3kProxy::kOverlap);
    QCOMPARE(r.read(1), r.expect(1));
    QVERIFY(r.blob()->tails.empty());
    QTRY_COMPARE(r.proxy->m_fetches.begin()->second.onDisk, 2 * kPiece + (768ULL << 10));
    QCOMPARE(sold() - before, kPiece + Ed3kProxy::kOverlap);
}

void tst_Ed3kProxy::stopKeepsWhatWasBegun()
{
    Rig r;
    fetchBegunBefore(r);
    if (QTest::currentTestFailed())
        return;
    r.proxy->stop();
    r.proxy.reset();
    const QString cfg = r.tmp.filePath(QStringLiteral("cfg"));
    r.proxy = std::make_unique<Ed3kProxy>(r.session, *r.join, cfg);
    r.proxy->setConfig(r.prefs, true);
    r.proxy->start();
    QVERIFY(r.held(0));
    QCOMPARE(r.blob()->tails.size(), std::size_t(1));
    know(r, true);
    r.proxy->onFetch(r.linkId, r.size, 1, kLink);
    QTRY_VERIFY(r.held(1));
    QCOMPARE(r.hoster.haves.at(1), kPiece + (768ULL << 10) - Ed3kProxy::kOverlap);
    QCOMPARE(r.read(1), r.expect(1));
}

void tst_Ed3kProxy::keptBytesStayWithinTheCap()
{
    Rig r;
    r.prefs.proxyCache = kPiece + (512ULL << 10);
    fetchBegunBefore(r);
    if (QTest::currentTestFailed())
        return;
    r.proxy->endFetch(r.proxy->m_fetches.begin()->first);
    QVERIFY(r.proxy->m_keeps.empty());
    QVERIFY(r.blob()->tails.empty());
    QVERIFY(r.proxy->store()->used() <= r.prefs.proxyCache);
    // no room for the piece either: not fetched
    r.proxy->onFetch(r.linkId, r.size, 1, kLink);
    QTest::qWait(50);
    QCOMPARE(r.hoster.haves.size(), 1);
    QVERIFY(r.held(0));
    // an idle blob goes for it, once it is enough
    Ed3kProxy::Key old{};
    old.fill(9);
    const auto key = r.proxy->m_store->ensure(old, kPiece, QStringLiteral("old"), QStringLiteral("hoster.example"), 1).key;
    QVERIFY(r.proxy->m_store->setTail(old, kPiece, key, 0, 512u << 10));
    r.prefs.proxyCache = 2 * kPiece;
    r.proxy->setConfig(r.prefs, true);
    // it goes on after the piece before it
    r.proxy->onFetch(r.linkId, r.size, 1, kLink);
    QTRY_COMPARE(r.hoster.haves.size(), 2);
    QCOMPARE(r.hoster.haves.at(1), kPiece - Ed3kProxy::kOverlap);
    QVERIFY(!r.proxy->store()->find(old, kPiece));
    QTRY_VERIFY(r.held(1));
    QCOMPARE(r.proxy->store()->used(), 2 * kPiece);
}

// kept bytes that are not the hoster's: a whole piece is compared, the file didn't change
void tst_Ed3kProxy::damagedTailIsFetchedAgain()
{
    Rig r;
    fetchBegunBefore(r);
    if (QTest::currentTestFailed())
        return;
    r.proxy->endFetch(r.proxy->m_fetches.begin()->first);
    QTRY_VERIFY(r.blob()->tails.contains(1));
    const std::uint64_t at = kPiece + r.blob()->tails.at(1) - 100;
    QVERIFY(Ed3kProxyStore::writePiece(r.proxy->store()->pathOf(r.linkId, r.size), r.blob()->key, at, QByteArray(100, 'x'),
                                       r.proxy->store()->cipher()));
    r.proxy->onFetch(r.linkId, r.size, 1, kLink);
    QTRY_VERIFY(r.held(1));
    QCOMPARE(r.hoster.haves.size(), 3);
    QCOMPARE(r.hoster.haves.at(2), std::uint64_t(0));   // the committed piece before
    QCOMPARE(r.read(0), r.expect(0));
    QCOMPARE(r.read(1), r.expect(1));
}

void tst_Ed3kProxy::fileReplacedAtTheHosterIsNoticed()
{
    Rig r;
    fetchBegunBefore(r);
    if (QTest::currentTestFailed())
        return;
    r.proxy->endFetch(r.proxy->m_fetches.begin()->first);
    QTRY_VERIFY(r.blob()->tails.contains(1));
    for (char& c : r.hoster.data)
        c = char(c ^ 0x55);
    r.proxy->onFetch(r.linkId, r.size, 1, kLink);
    // CHANGED: the old copy goes
    QTRY_VERIFY(!r.blob() || !r.held(0));
    QVERIFY(!r.held(1) || r.read(1) == r.expect(1));
}

// a hoster that takes the file's size at its start: counted whole, once
void tst_Ed3kProxy::fileChargedWholeHasToFitWhole()
{
    Rig r;
    r.hoster.trafficMax = qint64(20 * kPiece);
    r.hoster.trafficLeft = r.hoster.trafficMax;
    QVERIFY(r.start(qsizetype(8 * kPiece)));
    const QString site = QStringLiteral("hoster.example");
    const QString id = Ed3kProxyStore::fileName(r.linkId, r.size);
    r.proxy->m_budget.fromJson({{site, QJsonObject{{QStringLiteral("wholeFile"), true}}}});
    const auto sold = [&] { return r.proxy->budget().sold(site, QDateTime::currentDateTime()); };
    QCOMPARE(r.proxy->quotaOf(site), 10 * kPiece);   // half of it is the proxy's
    // accepted: promised whole, the engine may use all of it for that file
    r.proxy->m_charges[id] = {r.linkId, r.size, site, {7}};
    know(r, true);
    QCOMPARE(r.proxy->quotaOf(site), 2 * kPiece);
    QCOMPARE(r.proxy->engineQuota(site), 10 * kPiece);
    r.proxy->onFetch(r.linkId, r.size, 0, kLink);
    QTRY_VERIFY(r.held(0));
    QCOMPARE(sold(), r.size);
    QCOMPARE(r.proxy->reservedAt(site), std::uint64_t(0));
    QCOMPARE(r.proxy->engineQuota(site) - r.proxy->quotaOf(site), 7 * kPiece);
    // started again: nothing more
    r.proxy->endFetch(r.proxy->m_fetches.begin()->first);
    r.proxy->onFetch(r.linkId, r.size, 1, kLink);
    QTRY_VERIFY(r.held(1));
    QCOMPARE(sold(), r.size);
    // the buyer left; it comes back and is not turned away
    r.proxy->onEnded(7);
    QVERIFY(r.proxy->m_charges.empty());
    r.proxy->m_known.clear();
    check(r, 42);
    QTRY_VERIFY(r.proxy->m_known.contains(id));
    // another day's budget too short for a file never started
    r.proxy->m_known.clear();
    r.proxy->m_budget = {};
    r.proxy->m_budget.fromJson({{site, QJsonObject{{QStringLiteral("wholeFile"), true}}}});
    r.proxy->m_budget.addSold(site, 5 * kPiece, QDateTime::currentDateTime());
    check(r, 43);
    QTRY_VERIFY(r.proxy->m_asks.empty());
    QVERIFY(r.proxy->m_known.empty());
    QVERIFY(r.proxy->m_charges.empty());
}

void tst_Ed3kProxy::aSeekIsASecondOpen()
{
    Rig r;
    QVERIFY(r.start(qsizetype(6 * kPiece)));
    know(r, true);
    r.hoster.stall = true;
    r.proxy->onFetch(r.linkId, r.size, 0, kLink);
    r.hoster.stall = false;
    r.proxy->onFetch(r.linkId, r.size, 4, kLink);   // far ahead: no unpaid pieces in between
    QCOMPARE(r.hoster.mostAtOnce, 2);
    QCOMPARE(r.hoster.haves, (QList<std::uint64_t>{0, 4 * kPiece}));
    QTRY_VERIFY(r.held(4));
    QCOMPARE(r.read(4), r.expect(4));
    QVERIFY(!r.held(0));
}

void tst_Ed3kProxy::streamLimitMakesPiecesWait()
{
    Rig r;
    r.hoster.maxDownloads = 1;
    QVERIFY(r.start(qsizetype(6 * kPiece)));
    know(r, true);
    QCOMPARE(r.join->streamsAt(QStringLiteral("hoster.example")), 1);
    r.hoster.stall = true;
    r.proxy->onFetch(r.linkId, r.size, 0, kLink);
    r.hoster.stall = false;
    r.proxy->onFetch(r.linkId, r.size, 4, kLink);
    QCOMPARE(r.hoster.mostAtOnce, 1);
    QCOMPARE(r.proxy->m_waiting.size(), 1);
    // the first ends: the waiting piece gets the stream
    r.proxy->endFetch(r.proxy->m_fetches.begin()->first);
    QTRY_VERIFY(r.held(4));
    QVERIFY(r.proxy->m_waiting.isEmpty());
    QCOMPARE(r.hoster.mostAtOnce, 1);
}

void tst_Ed3kProxy::aHosterThatStartsOverIsNotResumable()
{
    Rig r;
    QVERIFY(r.start(qsizetype(3 * kPiece)));
    know(r, true);
    r.hoster.canResume = false;
    r.proxy->onFetch(r.linkId, r.size, 2, kLink);
    QTRY_VERIFY(r.held(2));
    QCOMPARE(r.read(2), r.expect(2));
    QCOMPARE(r.proxy->budget().resume(QStringLiteral("hoster.example"), QDateTime::currentDateTime()), std::optional<bool>(false));
    // the ads say so
    r.proxy->publishAds();
    QVERIFY(!r.proxy->m_ads.empty());
    QVERIFY(!r.proxy->m_ads.begin()->second.resumable);
    QCOMPARE(r.proxy->m_ads.begin()->second.maxSize, r.prefs.proxyMaxSize);
}

void tst_Ed3kProxy::notResumableIsFetchedToTheEnd()
{
    Rig r;
    QVERIFY(r.start(qsizetype(3 * kPiece + 1000)));
    know(r, false);
    const QString id = Ed3kProxyStore::fileName(r.linkId, r.size);
    const QString site = QStringLiteral("hoster.example");
    const auto sold = [&] { return r.proxy->budget().sold(site, QDateTime::currentDateTime()); };
    r.proxy->m_reserves[id] = {r.linkId, r.size, site, r.size, {7}};
    // queued, not fetched: the buyer gone gives it back
    // the first piece: everything comes, in order, whatever is paid
    r.proxy->onFetch(r.linkId, r.size, 0, kLink);
    QVERIFY(!r.hoster.limits.contains(kPiece + (768ULL << 10)));
    r.proxy->onEnded(7);   // the buyer leaves: the fetch goes on
    QVERIFY(r.proxy->m_reserves.contains(id));
    QTRY_VERIFY(r.blob() && r.blob()->whole());
    QTRY_VERIFY(!r.proxy->m_reserves.contains(id));
    QCOMPARE(r.read(3), r.expect(3));
    QVERIFY(r.blob()->root);
    QCOMPARE(sold(), r.size);   // reserved and fetched: counted once
    QTRY_VERIFY(r.proxy->m_fetches.empty());
}

void tst_Ed3kProxy::notResumableCutShortIsDropped()
{
    Rig r;
    QVERIFY(r.start(qsizetype(3 * kPiece)));
    know(r, false);
    const QString id = Ed3kProxyStore::fileName(r.linkId, r.size);
    const QString site = QStringLiteral("hoster.example");
    r.proxy->m_reserves[id] = {r.linkId, r.size, site, r.size, {7}};
    r.hoster.stall = true;
    r.proxy->onFetch(r.linkId, r.size, 0, kLink);
    r.proxy->onEnded(7);
    QVERIFY(r.blob());
    const auto task = r.hoster.runs.begin()->first;
    ResolverEvent e;
    e.kind = ResolverEvent::Kind::Failed;
    e.code = QStringLiteral("io");
    emit r.hoster.taskEvent(task, e);
    // §5: it never sent a byte: tried again, then nothing to go on with: the partial copy goes, the reserve
    // comes back
    QVERIFY(r.blob());
    QCOMPARE(r.proxy->reservedAt(site), r.size);
    for (int i = 1; i < 3; ++i) {
        const auto fetchId = r.proxy->m_fetches.begin()->first;
        QVERIFY(r.proxy->openFetch(fetchId));
        emit r.hoster.taskEvent(r.proxy->m_fetches.at(fetchId).task, e);
    }
    QVERIFY(!r.blob());
    QVERIFY(r.proxy->m_reserves.empty());
    QCOMPARE(r.proxy->budget().sold(site, QDateTime::currentDateTime()), 0u);
}

void tst_Ed3kProxy::oneUnresumableLinkAtATime()
{
    Rig r;
    QVERIFY(r.start(qsizetype(2 * kPiece)));
    r.hoster.tellResume = false;
    Ed3kProxy::Key other{};
    other.fill(9);
    r.proxy->m_reserves[Ed3kProxyStore::fileName(other, 5)] = {other, 5, QStringLiteral("hoster.example"), 5, {1}};
    check(r, 42);
    QTRY_VERIFY(r.proxy->m_asks.empty());
    QVERIFY(r.hoster.checkedPremium);
    // BUSY: nothing reserved for it
    QCOMPARE(r.proxy->m_reserves.size(), std::size_t(1));
    // §3: a queued one would free its reserve; one nobody is queued for (fetched on) keeps its place
    const QString mine = Ed3kProxyStore::fileName(r.linkId, r.size);
    QCOMPARE(r.proxy->reservesFreed(mine), std::optional<std::uint64_t>(5));
    QCOMPARE(r.proxy->displacedBy(99, mine), std::nullopt);   // the engine knows no such ask
    r.proxy->m_reserves.begin()->second.asks.clear();
    QCOMPARE(r.proxy->reservesFreed(mine), std::nullopt);
    r.proxy->m_reserves.clear();
    // accepted, but the engine knows no such ask: no reserve stays behind
    check(r, 43);
    QTRY_VERIFY(r.proxy->m_asks.empty());
    QVERIFY(r.proxy->m_reserves.empty());
    QCOMPARE(r.proxy->budget().sold(QStringLiteral("hoster.example"), QDateTime::currentDateTime()), 0u);
    // too large for one go
    r.prefs.proxyMaxSize = kPiece;
    r.proxy->setConfig(r.prefs, true);
    r.proxy->m_known.clear();
    check(r, 44);
    QTRY_VERIFY(r.proxy->m_asks.empty());
    QVERIFY(r.proxy->m_known.empty());
    // 0 = no limit
    r.prefs.proxyMaxSize = 0;
    r.proxy->setConfig(r.prefs, true);
    check(r, 45);
    QTRY_VERIFY(r.proxy->m_asks.empty());
    QVERIFY(!r.proxy->m_known.empty());
}

void tst_Ed3kProxy::sizeIsAskedWithADownload()
{
    Rig r;
    QVERIFY(r.start(qsizetype(2 * kPiece)));
    r.hoster.tellSize = false;
    check(r, 5);
    const QString id = Ed3kProxyStore::fileName(r.linkId, r.size);
    QTRY_VERIFY(r.proxy->m_known.contains(id));   // accepted with the size the open told
    QVERIFY(r.proxy->m_known[id].resumable);
    QCOMPARE(r.hoster.haves.size(), 1);
    QVERIFY(r.hoster.limits.contains(1ULL));
    QCOMPARE(r.hoster.cancels, 1);
    QTRY_VERIFY(r.proxy->m_ending.empty());
    QVERIFY(QDir(r.proxy->workDir({})).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
}

void tst_Ed3kProxy::movedCacheFolderKeepsBlobs()
{
    Rig r;
    QVERIFY(r.start(qsizetype(2 * kPiece)));
    know(r, true);
    r.proxy->onFetch(r.linkId, r.size, 0, kLink);
    QTRY_VERIFY(r.held(0));
    const QString to = r.tmp.filePath(QStringLiteral("elsewhere"));
    r.prefs.proxyCacheDir = to;
    r.proxy->setConfig(r.prefs, true);
    QVERIFY(r.held(0));
    QCOMPARE(r.read(0), r.expect(0));
    QTRY_VERIFY(r.proxy->store()->pathOf(r.linkId, r.size).startsWith(to));
    QCOMPARE(r.read(0), r.expect(0));
    // and it goes on there
    r.proxy->onFetch(r.linkId, r.size, 1, kLink);
    QTRY_VERIFY(r.held(1));
    QCOMPARE(r.read(1), r.expect(1));
    QVERIFY(r.blob()->whole());
    // what went out is counted for the blob of the link id; other roots are not ours
    r.proxy->addUploaded(r.linkId, QByteArray(16, 'n'), 1000);
    r.proxy->addUploaded(Ed3kProxy::Key{}, QByteArray(16, 'm'), 1000);
    QCOMPARE(r.blob()->uploaded, std::uint64_t(1000));
    QCOMPARE(r.blob()->users.size(), 1);
}

void tst_Ed3kProxy::engineStateSurvivesARestart()
{
    Rig r;
    QVERIFY(r.start(qsizetype(kPiece)));
    const QString path = r.proxy->statePath();
    Ed3kCredit credit(r.session, r.tmp.filePath(QStringLiteral("cfg")));
    Ed3kCreditPrefs chain;
    chain.chainId = 31337;
    chain.contract = QStringLiteral("0x5fbdb2315678afecb367f032d93f642f64180aa3");
    credit.setConfig(chain, 1);
    QVERIFY2(credit.status().configured, qPrintable(credit.status().problem));
    // nothing paid: no file
    r.proxy->saveState();
    QVERIFY(!QFileInfo::exists(path));
    // paid pieces are saved together, soon
    const auto paid = [&r] {
        ::ed3k::Event e = ::ed3k::event::ProxyPaid{};
        auto& p = std::get<::ed3k::event::ProxyPaid>(e);
        std::copy(r.linkId.begin(), r.linkId.end(), p.linkId.begin());
        p.size = r.size;
        bool handled = false;
        r.proxy->onEvent(PolledEvent{e}, &handled);
    };
    paid();
    QVERIFY(!QFileInfo::exists(path));
    QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(path), 5000);
#ifndef Q_OS_WIN
    QCOMPARE(QFile::permissions(path) & (QFile::ReadGroup | QFile::ReadOther | QFile::WriteOther), QFile::Permissions());
#endif
    // the engine takes it back
    QFile f(path);
    QVERIFY(f.open(QIODevice::ReadOnly));
    const QByteArray data = f.readAll();
    QVERIFY(r.session.engine()->proxyStateImport(r.session.now(), std::as_bytes(std::span(data.constData(), std::size_t(data.size())))));
    f.close();
    // a stop saves what is pending; a damaged file is no harm
    QVERIFY(QFile::remove(path));
    paid();
    r.proxy->stop();
    QVERIFY(QFileInfo::exists(path));
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write("junk");
    f.close();
    r.proxy->start();
    QVERIFY(r.proxy->isStarted());
    // the next budget day was told per host
    r.proxy->publishAds();
    QVERIFY(r.proxy->m_resumeAt.empty() || r.proxy->m_resumeAt.begin()->second > std::uint64_t(Ed3kProxy::nowS()));
}

namespace {

/// Kad's ALIAS answers for Ed3kProxyLinkFilter.
struct FakeAlias {
    std::uint32_t next = 1;
    QStringList started;                  ///< "scheme:bytes"
    std::map<std::uint32_t, std::vector<Ed3kProxyLinkFilter::Candidate>> answers;
    QList<std::uint32_t> ended;
    Ed3kProxyLinkFilter::Engine engine()
    {
        return {[this](std::string_view s, std::span<const std::uint8_t> id) -> std::optional<std::uint32_t> {
                    started << QString::fromLatin1(s.data(), qsizetype(s.size())) + QLatin1Char(':') + QString::number(id.size());
                    return next++;
                },
                [this](std::uint32_t s) { return answers[s]; }, [this](std::uint32_t s) { ended << s; }};
    }
};

} // namespace

void tst_Ed3kProxy::linkFilter_oneJudgedRecordRefuses()
{
    FakeAlias kad;
    Ed3kProxyLinkFilter f(kad.engine());
    Ed3kProxyLinkFilter::Key bad{}, good{}, link{};
    bad[0] = 1;
    good[0] = 2;
    bool lists = false;
    f.setFilter([&](const Ed3kProxyLinkFilter::Key& r) { return r == bad; }, [&] { return lists; });
    std::optional<bool> got;
    const auto done = [&](bool no) { got = no; };
    // no list hides or refuses: nothing looked up
    f.look(1, link);
    f.finish(1, 100, QStringLiteral("md5:") + QString(32, QLatin1Char('a')), 5000, done);
    QCOMPARE(got, std::optional(false));
    QVERIFY(kad.started.isEmpty());

    lists = true;
    got.reset();
    f.look(2, link);   // search 1
    QCOMPARE(kad.started, QStringList{QStringLiteral("url:32")});
    kad.answers[1] = {{good, 100}, {bad, 100}};
    QVERIFY(f.found(1));
    QVERIFY(!f.found(1));
    f.finish(2, 100, {}, 5000, done);   // known already
    QCOMPARE(got, std::optional(true));

    // a record of another size isn't about this file
    got.reset();
    f.look(3, link);   // search 2
    kad.answers[2] = {{bad, 99}};
    QVERIFY(f.found(2));
    f.finish(3, 100, {}, 5000, done);
    QCOMPARE(got, std::optional(false));

    // the hoster's checksum names it
    got.reset();
    f.look(4, link);   // search 3
    f.finish(4, 100, QStringLiteral("sha1:") + QString(40, QLatin1Char('b')), 5000, done);   // search 4
    QCOMPARE(kad.started.last(), QStringLiteral("sha1:20"));
    kad.answers[4] = {{bad, 0}};
    QVERIFY(f.found(4));
    QCOMPARE(got, std::optional(true));
    QVERIFY(kad.ended.contains(3U));   // the other one is not waited for
    QVERIFY(!Ed3kProxyLinkFilter::checksumId(QStringLiteral("md5:zz")));
    QVERIFY(!Ed3kProxyLinkFilter::checksumId(QStringLiteral("crc:00000000")));
}

void tst_Ed3kProxy::linkFilter_waitsThenGoesOn()
{
    FakeAlias kad;
    Ed3kProxyLinkFilter f(kad.engine());
    Ed3kProxyLinkFilter::Key link{};
    f.setFilter([](const Ed3kProxyLinkFilter::Key&) { return true; }, [] { return true; });
    std::optional<bool> got;
    f.look(1, link);
    f.finish(1, 100, {}, 50, [&](bool no) { got = no; });
    QVERIFY(!got);
    QTRY_COMPARE_WITH_TIMEOUT(got, std::optional(false), 2000);
    QVERIFY(kad.ended.contains(1U));
    QVERIFY(!f.found(1));   // late: nobody's
    // the asker left: never told
    got.reset();
    f.look(2, link);
    f.finish(2, 100, {}, 50, [&](bool no) { got = no; });
    f.cancel(2);
    QTest::qWait(120);
    QVERIFY(!got);
}

// the Hoster window's read-only rows: one per node and link, kept after the stream ends
void tst_Ed3kProxy::servedRowsPerNodeAndLink()
{
    QTemporaryDir tmp;
    const QString cfg = tmp.filePath(QStringLiteral("cfg"));
    Ed3kSession session;
    QVERIFY(session.start(loopback(cfg)));
    Ed3kHosterJoin join(session, cfg);
    Ed3kProxy proxy(session, join, cfg);
    const QByteArray nodeA(16, 'a');
    const QByteArray nodeB(16, 'b');
    Ed3kProxy::Key link1{};
    Ed3kProxy::Key link2{};
    link1[0] = 1;
    link2[0] = 2;
    using S = Ed3kProxy::ServedState;

    // refused before its Check: no row stays
    proxy.servedAsked(1, nodeA, link1, QStringLiteral("https://h.example/1"), QStringLiteral("h.example"));
    QCOMPARE(proxy.served().size(), 1);
    QCOMPARE(proxy.served().first().state, S::Checking);
    proxy.servedEnded(1);
    QVERIFY(proxy.served().isEmpty());

    proxy.servedAsked(2, nodeA, link1, QStringLiteral("https://h.example/1"), QStringLiteral("h.example"));
    proxy.servedChecked(2, QStringLiteral("a.bin"), 100);
    auto rows = proxy.served();
    QCOMPARE(rows.size(), 1);
    const std::uint64_t id1 = rows.first().id;
    QCOMPARE(rows.first().name, QStringLiteral("a.bin"));
    QCOMPARE(rows.first().size, 100u);
    QCOMPARE(rows.first().node, nodeA);
    QCOMPARE(rows.first().state, S::Waiting);
    // the stream ends: the row stays
    proxy.servedEnded(2);
    QCOMPARE(proxy.served().first().state, S::Ended);

    // the next link of the node, another node
    proxy.servedAsked(3, nodeA, link2, QStringLiteral("https://h.example/2"), QStringLiteral("h.example"));
    proxy.servedAsked(4, nodeB, link1, QStringLiteral("https://h.example/1"), QStringLiteral("h.example"));
    proxy.servedChecked(4, QStringLiteral("a.bin"), 100);
    QCOMPARE(proxy.served().size(), 3);
    // asked again: the same row
    proxy.servedAsked(5, nodeA, link1, QStringLiteral("https://h.example/1"), QStringLiteral("h.example"));
    rows = proxy.served();
    QCOMPARE(rows.size(), 3);
    QCOMPARE(rows.first().id, id1);
    QCOMPARE(rows.first().state, S::Waiting);

    // long ended rows go
    proxy.servedEnded(5);
    proxy.m_served.at(id1).endedAt -= 2 * 60 * 60'000;
    proxy.sweepServed();
    rows = proxy.served();
    QCOMPARE(rows.size(), 2);
    QVERIFY(std::ranges::none_of(rows, [id1](const auto& r) { return r.id == id1; }));
    session.stop();
}

QTEST_GUILESS_MAIN(tst_Ed3kProxy)
#include "tst_Ed3kProxy.moc"
