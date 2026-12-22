/// @file tst_Ed3kProxyLoopback.cpp
/// @brief A hoster file bought end to end (proxy.md): two nodes on loopback, a seller with a premium
/// login at a fake hoster (Ed3kProxy, its store and budget), a buyer (Ed3kHosterJoin, Ed3kProxyBuyer),
/// both with credits on a fake ledger RPC. In the first test the PROXY record is handed to the buyer;
/// everything after it is the real wire: bid, proof, Check, turn, payment per piece, commitments,
/// blocks, checksum. The others (Ed3kProxyRig.h) find the proxy in Kad, which knows nothing of the
/// file: a piece is passed on and streamed as soon as it is here, and a proxy that goes away and
/// comes back is gone on with. The same against a real hoster: tst_HosterProxyLive.

#include "Ed3kProxyRig.h"

#include <QDir>
#include <QFileInfo>

#include <algorithm>

using namespace eMule;
using namespace eMule::ed3k;
using namespace eMule::ed3k::test;

namespace {

const QString kHost = QStringLiteral("192.168.77.7");   // a literal: no DNS; nothing connects there
const QString kLink = QStringLiteral("https://192.168.77.7/f/abc");

QByteArray content(qsizetype n)
{
    QByteArray out(n, '\0');
    quint32 x = 12345;
    for (qsizetype i = 0; i < n; ++i) {
        x = x * 1664525 + 1013904223;
        out[i] = char(x >> 24);
    }
    return out;
}

/// The hoster: one file, premium for everyone who logs in.
class FakeHoster : public Ed3kResolver {
public:
    QByteArray data;
    bool tellHash = false;
    int opens = 0;
    QList<std::uint64_t> openedAt;
    std::uint64_t pace = 0;                   ///< bytes per 10 ms, held at setLimit; 0: all at once
    std::uint64_t hold = ~std::uint64_t(0);   ///< paced: no byte beyond goes out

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
    TaskId check(const QString&, const std::optional<ResolverAccount>&) override
    {
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Found;
        e.name = QStringLiteral("bought.bin");
        e.size = std::uint64_t(data.size());
        e.resumable = true;
        if (tellHash) {
            e.hashType = QStringLiteral("md5");
            e.hash = QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Md5).toHex());
        }
        return later(e);
    }
    TaskId expand(const QString&) override { return later(failed()); }
    TaskId openContainer(const QString&) override { return later(failed()); }
    TaskId open(const QString&, const std::optional<ResolverAccount>&, const QString& dir, std::uint64_t have) override
    {
        ++opens;
        openedAt << have;
        const TaskId t = m_next++;
        const QString part = QDir(dir).filePath(QStringLiteral("data.part"));
        if (pace > 0) {
            runs[t] = {part, have, have, ~std::uint64_t(0)};
            QTimer::singleShot(10, this, [this, t] { step(t); });
            return t;
        }
        QTimer::singleShot(5, this, [this, t, part, have] {
            QDir().mkpath(QFileInfo(part).path());
            QFile f(part);
            if (!f.open(QIODevice::ReadWrite) || !f.seek(qint64(have)) || f.write(data.mid(qsizetype(have))) < 0)
                return;
            f.close();
            ResolverEvent e;
            e.kind = ResolverEvent::Kind::Progress;
            e.bytes = std::uint64_t(data.size());
            e.total = e.bytes;
            e.path = part;
            e.from = have;
            emit taskEvent(t, e);
            const QString done = part.chopped(5);
            QFile::rename(part, done);
            ResolverEvent d;
            d.kind = ResolverEvent::Kind::Done;
            d.size = std::uint64_t(data.size());
            d.path = done;
            emit taskEvent(t, d);
        });
        return t;
    }
    TaskId accountCheck(const QString&, const ResolverAccount&) override
    {
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Account;
        e.valid = true;
        e.premium = true;
        e.trafficLeft = 100LL << 30;
        e.trafficMax = 100LL << 30;
        e.maxDownloads = -1;
        e.resumable = true;
        return later(e);
    }
    TaskId sites(const QString& host) override
    {
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Sites;
        e.host = host;
        e.sites = {host};
        return later(e);
    }
    TaskId setSolverAccounts(const QList<SolverAccount>&) override { return later(failed()); }
    TaskId solveTest(const QString&, const QString&, const QByteArray&) override { return later(failed()); }
    void answerPuzzle(std::uint64_t, const QString&) override {}
    void cancel(TaskId t) override
    {
        if (runs.erase(t) == 0)
            return;
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Cancelled;
        QTimer::singleShot(5, this, [this, t, e] { emit taskEvent(t, e); });
    }
    void setLimit(TaskId t, std::uint64_t to) override
    {
        if (const auto it = runs.find(t); it != runs.end())
            it->second.limit = to == 0 ? ~std::uint64_t(0) : to;
    }
    void setAskPuzzles(bool) override {}
    void setProxy(const QString&) override {}

private:
    struct Run {
        QString part;
        std::uint64_t from = 0;
        std::uint64_t at = 0;
        std::uint64_t limit = 0;
    };
    void step(TaskId t)
    {
        const auto it = runs.find(t);
        if (it == runs.end())
            return;
        Run& r = it->second;
        const std::uint64_t to = std::min({std::uint64_t(data.size()), r.limit, hold, r.at + pace});
        if (to > r.at) {
            QFile f(r.part);
            if (!f.open(QIODevice::ReadWrite) || !f.seek(qint64(r.at)) || f.write(data.constData() + r.at, qint64(to - r.at)) < 0)
                return;
            f.close();
            r.at = to;
            ResolverEvent e;
            e.kind = ResolverEvent::Kind::Progress;
            e.bytes = r.at;
            e.total = std::uint64_t(data.size());
            e.path = r.part;
            e.from = r.from;
            emit taskEvent(t, e);
            if (!runs.contains(t))
                return;
        }
        if (r.at < std::uint64_t(data.size())) {
            QTimer::singleShot(10, this, [this, t] { step(t); });
            return;
        }
        const QString done = r.part.chopped(5);
        QFile::rename(r.part, done);
        runs.erase(t);
        ResolverEvent d;
        d.kind = ResolverEvent::Kind::Done;
        d.size = std::uint64_t(data.size());
        d.path = done;
        emit taskEvent(t, d);
    }
    std::map<TaskId, Run> runs;
    static ResolverEvent failed()
    {
        ResolverEvent e;
        e.code = QStringLiteral("failed");
        return e;
    }
    TaskId later(const ResolverEvent& e)
    {
        const TaskId t = m_next++;
        QTimer::singleShot(1, this, [this, t, e] { emit taskEvent(t, e); });
        return t;
    }
    TaskId m_next = 1;
};

/// The session's engine, only the Kad search is answered by the test.
class NoSearch final : public Ed3kProxyEngine {
public:
    explicit NoSearch(Ed3kSession& s) : m(makeProxyEngine(s)) {}
    static constexpr std::uint64_t kLookup = 0xFFFF'0001;
    [[nodiscard]] bool running() const override { return m->running(); }
    std::optional<std::uint64_t> search(const std::string&) override { return kLookup; }
    std::optional<std::uint64_t> request(const ::ed3k::ProxyRequestInfo& r) override { return m->request(r); }
    bool ask(std::uint64_t s, std::span<const ::ed3k::Range> r) override { return m->ask(s, r); }
    void close(std::uint64_t s) override { m->close(s); }
    bool rooted(std::uint64_t s, const ::ed3k::Root& r, std::span<const ::ed3k::Key32> c) override { return m->rooted(s, r, c); }
    std::optional<std::uint64_t> rootHashes(const ::ed3k::Source& s, const ::ed3k::Root& r, std::uint64_t n) override { return m->rootHashes(s, r, n); }
    std::optional<std::uint64_t> lateReceipt(const ::ed3k::Source& s, const ::ed3k::Key32& l, std::uint64_t b) override
    {
        ++late;
        return m->lateReceipt(s, l, b);
    }
    void holdBytes(const ::ed3k::Root& r, std::uint64_t n) override { m->holdBytes(r, n); }
    std::optional<std::uint32_t> aliasStart(const ::ed3k::Key32&) override { return std::nullopt; }
    std::vector<Alias> aliasTake(std::uint32_t) override { return {}; }
    void aliasEnd(std::uint32_t) override {}
    std::optional<std::uint64_t> sources(const ::ed3k::Root&) override { return std::nullopt; }
    int late = 0;

private:
    std::unique_ptr<Ed3kProxyEngine> m;
};

/// The nodes of the tests that search Kad.
struct Rig {
    explicit Rig(qsizetype size)
    {
        hoster.data = content(size);
        own.data = hoster.data;
        own.tellHash = true;
        Ed3kHosterPrefs p;
        p.accounts = {Ed3kHosterAccount{kHost, QStringLiteral("me"), QStringLiteral("pw")}};
        proxy = std::make_unique<ProxySide>(tmp.filePath(QStringLiteral("proxy")), hoster, p);
    }
    ~Rig()
    {
        down.down();
        proxy->down();
        hub.stop();
    }
    bool hubUp() { return hub.start(rigSettings(tmp.filePath(QStringLiteral("hub")))); }
    bool downUp() { return down.up(tmp.filePath(QStringLiteral("down")), &own, ledger, hub); }
    /// The proxy is up and its record had the time to reach the hub.
    bool proxyUp()
    {
        if (!proxy->up(ledger, hub) || !QTest::qWaitFor([this] { return proxy->proxy->quotaOf(kHost) > 0 && proxy->session->contactCount() > 0; }, 20000))
            return false;
        QTest::qWait(4000);
        return true;
    }

    QTemporaryDir tmp;
    FakeLedger ledger;
    FakeHoster hoster;
    FakeHoster own;   ///< of the downloader: Check only
    Ed3kSession hub;
    std::unique_ptr<ProxySide> proxy;
    DownloadSide down;
};

} // namespace

class tst_Ed3kProxyLoopback : public QObject {
    Q_OBJECT

private slots:
    void init()
    {
        if (!diskForProxy())
            QSKIP("a proxy takes no link with under 10 GiB free: set TMPDIR to another disk");
    }
    void aFileIsBoughtPaidAndProven();
    void aPieceIsPassedOnAndStreamedAtOnce();
    void aProxyThatComesBackIsGoneOnWith_data();
    void aProxyThatComesBackIsGoneOnWith();
    void aProxyComingLaterIsFound();
};

void tst_Ed3kProxyLoopback::aFileIsBoughtPaidAndProven()
{
    QTemporaryDir tmp;
    FakeLedger ledger;
    const auto settings = [&](const QString& dir) {
        Ed3kSettings s;
        s.configDir = tmp.filePath(dir);
        s.udpPort = 0;
        s.bindAddress = QHostAddress::LocalHost;
        s.network = QStringLiteral("ed3k test");
        s.forceOpen = true;
        s.creditRpc = {ledger.url()};
        return s;
    };
    // two pieces and a bit
    FakeHoster hoster;
    hoster.data = content(9 * 1024 * 1024 + 4321);
    FakeHoster own;   // the buyer's resolver: Check only
    own.data = hoster.data;
    own.tellHash = true;

    Ed3kSession seller;
    Ed3kSession buyer;
    QVERIFY(seller.start(settings(QStringLiteral("seller"))));
    QVERIFY(buyer.start(settings(QStringLiteral("buyer"))));

    // the seller: credits sold, a premium login proxied
    Ed3kCredit sellerCredit(seller, tmp.filePath(QStringLiteral("seller")));
    Ed3kCreditPrefs sell = testChain();
    sell.sellFloor = 1'000'000;
    sell.sellSlots = 3;
    sellerCredit.setConfig(sell, 1);
    QVERIFY2(sellerCredit.status().configured, qPrintable(sellerCredit.status().problem));
    Ed3kHosterJoin sellerJoin(seller, tmp.filePath(QStringLiteral("seller")));
    sellerJoin.setResolver(&hoster);
    Ed3kHosterPrefs sp;
    sp.accounts = {Ed3kHosterAccount{kHost, QStringLiteral("me"), QStringLiteral("pw")}};
    sellerJoin.setConfig(sp, tmp.filePath(QStringLiteral("seller/temp")), tmp.filePath(QStringLiteral("seller/in")));
    sellerJoin.start();
    Ed3kProxy proxy(seller, sellerJoin, tmp.filePath(QStringLiteral("seller")));
    proxy.setConfig(sp, true);
    proxy.start();
    QTRY_VERIFY_WITH_TIMEOUT(proxy.quotaOf(kHost) > 0, 10000);

    // the buyer
    Ed3kCredit buyerCredit(buyer, tmp.filePath(QStringLiteral("buyer")));
    buyerCredit.setConfig(testChain(), 1);
    QVERIFY(buyerCredit.status().configured);
    Ed3kHosterJoin join(buyer, tmp.filePath(QStringLiteral("buyer")));
    join.setResolver(&own);
    auto engine = std::make_unique<NoSearch>(buyer);
    NoSearch* seam = engine.get();
    Ed3kProxyBuyer buys(std::move(engine), tmp.filePath(QStringLiteral("buyer/ed3k/hoster/proxy-buy.json")));
    connect(&buyer, &Ed3kSession::eventPolled, &buys, [&buys](const PolledEvent& e, bool*) { buys.onEvent(e); }, Qt::DirectConnection);
    buys.setWallet([&buyerCredit] {
        const auto c = buyerCredit.status();
        return Ed3kProxyBuyer::Wallet{c.configured && c.endpoints > 0, c.balance, c.overdrawn, false};
    });
    buys.setBidGuard([&buyerCredit](const ::ed3k::Root& r, bool on) { buyerCredit.setOwnBid(r, on); });
    join.setProxyBuyer(&buys);
    QStringList shared;
    QStringList held;
    join.setPublishedHook([&shared](const QStringList& f) { shared += f; });
    join.setHoldHook([&held](const QStringList& f, bool on) { if (on) held += f; });
    Ed3kHosterPrefs bp;
    join.setConfig(bp, tmp.filePath(QStringLiteral("buyer/temp")), tmp.filePath(QStringLiteral("buyer/in")));
    join.start();

    const auto id = join.addLinks(kLink).first();
    QCOMPARE(join.setViaProxy(id, true), QString());
    // the record a Kad search would find
    const auto sellerId = seller.nodeId();
    QVERIFY(sellerId);
    ::ed3k::ProxyOfferInfo offer;
    offer.node = *sellerId;
    offer.source.id = *sellerId;
    offer.source.ep4 = ::ed3k::Address::v4(127, 0, 0, 1, seller.udpPort());
    offer.ad = {1'000'000, 0, 50ULL << 30, true};
    QDeadlineTimer deadline(90000);
    bool found = false;
    while (!deadline.hasExpired() && join.item(id)->state != Ed3kHosterJoin::State::Complete
           && join.item(id)->state != Ed3kHosterJoin::State::Failed) {
        QTest::qWait(100);
        buys.tick();
        if (!found && buys.active(id) && buyerCredit.status().balance) {
            found = true;
            buys.onEvent(::ed3k::Event{::ed3k::event::ProxyFound{NoSearch::kLookup, kHost.toStdString(), {offer}}});
            buyer.pump();
        }
    }
    const auto item = *join.item(id);
    const auto info = join.proxyInfo(id);
    QVERIFY2(item.state == Ed3kHosterJoin::State::Complete,
             qPrintable(QStringLiteral("state %1 reason %2 %3, done %4, opens %5, phase %6")
                            .arg(int(item.state)).arg(int(item.reason)).arg(item.reasonArg).arg(item.done).arg(hoster.opens)
                            .arg(info ? int(info->phase) : -1)));
    // the bytes, proven by the own Check's checksum: shared, nothing held back
    QFile f(item.file);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QVERIFY(f.readAll() == hoster.data);
    QVERIFY(!item.unverified);
    QVERIFY(item.verified);
    QCOMPARE(shared, QStringList{item.file});
    QVERIFY(held.isEmpty());
    // the link is vouched for: the hoster's checksum of the whole file matched
    QCOMPARE(join.sharedLinks(id).size(), 1);
    // paid: three pieces, the last by its bytes, at a price within the bid
    QVERIFY(info);
    QCOMPARE(info->proxies.size(), 1U);
    QCOMPARE(info->proxies[0].pieces, 3);
    QVERIFY2(info->spent >= 9'000'000 && info->spent <= 28'000'000, qPrintable(QString::number(info->spent)));
    QVERIFY(sellerCredit.status().receiptsTaken > 0);
    // the seller holds the whole encrypted blob and counted the hoster's bytes
    QVERIFY(proxy.store());
    QVERIFY(own.opens == 0);
    QVERIFY(hoster.opens >= 1);
    // §6.2: the pieces' kib comes late, by a stream of its own
    QTRY_VERIFY_WITH_TIMEOUT(seam->late > 0, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(buys.lateReceipts() == 0, 30000);
    QTRY_VERIFY_WITH_TIMEOUT(sellerCredit.status().kibTaken > 0, 10000);

    join.stop();
    join.setProxyBuyer(nullptr);
    proxy.stop();
    sellerJoin.stop();
    buyer.stop();
    seller.stop();
}

/// The hoster gives one piece and a bit: that piece is at the downloader and in its preview, though
/// the proxy has no more. Kad knows the proxy, not the file.
void tst_Ed3kProxyLoopback::aPieceIsPassedOnAndStreamedAtOnce()
{
    Rig r(5 * qsizetype(kProxyPiece) + 4321);
    r.hoster.pace = 256 << 10;
    r.hoster.hold = kProxyPiece + (64 << 10);
    QVERIFY(r.hubUp() && r.proxyUp() && r.downUp());
    QTRY_VERIFY_WITH_TIMEOUT(r.down.session.contactCount() > 0, 20000);
    OpenWatch watch(r.hoster);
    const auto id = r.down.join->addLinks(kLink).first();
    QCOMPARE(r.down.join->setViaProxy(id, true), QString());
    QVERIFY2(r.down.wait(id, 60000, [&] { return r.down.join->playFrom(id, 0).value_or(0) >= kProxyPiece; }), qPrintable(r.down.text(id)));
    QCOMPARE(r.down.join->playFrom(id, 0).value(), kProxyPiece);
    QVERIFY(watch.total() <= r.hoster.hold);
    QCOMPARE(r.down.buys->bytesHere(id), kProxyPiece);
    QVERIFY(r.down.preview(id, 0, kProxyPiece) == r.hoster.data.left(qsizetype(kProxyPiece)));
    // a player reads on into what is not here: answered once the hoster gives it
    QTimer::singleShot(1000, &r.hoster, [&r] { r.hoster.hold = ~std::uint64_t(0); });
    QVERIFY(r.down.preview(id, kProxyPiece, 100000) == r.hoster.data.mid(qsizetype(kProxyPiece), 100000));
    QVERIFY2(r.down.wait(id, 90000, [&] { return r.down.join->item(id)->state == Ed3kHosterJoin::State::Complete; }), qPrintable(r.down.text(id)));
    QVERIFY(r.down.fileBytes(id, 0, std::uint64_t(r.hoster.data.size())) == r.hoster.data);
    QCOMPARE(r.down.engine->rootsFound, 0);
    QVERIFY(r.down.engine->searches > 0);
}

void tst_Ed3kProxyLoopback::aProxyThatComesBackIsGoneOnWith_data()
{
    QTest::addColumn<bool>("quit");
    QTest::addColumn<bool>("atOnce");   // before the downloader noticed
    QTest::newRow("quit and started again") << true << false;
    QTest::newRow("network lost and back") << false << false;
    QTest::newRow("quit and started at once") << true << true;
}

/// The proxy goes away in the middle of a piece: the download waits with what it has, and goes on at
/// the same proxy without fetching it again.
void tst_Ed3kProxyLoopback::aProxyThatComesBackIsGoneOnWith()
{
    QFETCH(bool, quit);
    QFETCH(bool, atOnce);
    Rig r(6 * qsizetype(kProxyPiece) + 4321);
    r.hoster.pace = 256 << 10;
    r.hoster.hold = 2 * kProxyPiece + (kProxyPiece >> 1);
    r.down.idleS = 10;   // a proxy gone without a word is noticed then
    QVERIFY(r.hubUp() && r.proxyUp() && r.downUp());
    QTRY_VERIFY_WITH_TIMEOUT(r.down.session.contactCount() > 0, 20000);
    const auto id = r.down.join->addLinks(kLink).first();
    QCOMPARE(r.down.join->setViaProxy(id, true), QString());
    const auto here = [&] { return r.down.buys->bytesHere(id); };
    QVERIFY2(r.down.wait(id, 60000, [&] { return here() >= 2 * kProxyPiece; }), qPrintable(r.down.text(id)));
    QTest::qWait(500);
    if (quit)
        r.proxy->down();
    else
        r.proxy->cut(true);
    const int opens = r.hoster.opens;
    if (atOnce) {
        r.hoster.hold = ~std::uint64_t(0);
        QVERIFY(r.proxyUp());
    }
    // noticed: no stream, what is here stays and streams
    // back at once: the stream may move to the new connection before that shows (Protocol.md §4.6)
    const auto movedOn = [&] { return atOnce && r.hoster.opens > opens; };
    QVERIFY2(r.down.wait(id, 180000, [&] {
        return movedOn() || r.down.join->item(id)->state != Ed3kHosterJoin::State::Downloading;
    }), qPrintable(r.down.text(id)));
    if (!movedOn()) {
        QCOMPARE(here(), 2 * kProxyPiece);
        QVERIFY(r.down.preview(id, 1000, 100000) == r.hoster.data.mid(1000, 100000));
    }
    r.hoster.hold = ~std::uint64_t(0);
    if (!atOnce) {
        r.down.skip(61);   // tried while away
        QVERIFY(!r.down.wait(id, 10000, [&] { return here() > 2 * kProxyPiece; }));
        if (quit)
            QVERIFY(r.proxyUp());
        else
            r.proxy->cut(false);
    }
    QVERIFY2(r.down.wait(id, 240000, [&] {
        if (r.down.join->item(id)->state != Ed3kHosterJoin::State::Downloading)
            r.down.skip(1);
        return r.down.join->item(id)->state == Ed3kHosterJoin::State::Complete;
    }), qPrintable(r.down.text(id)));
    QVERIFY(r.down.fileBytes(id, 0, std::uint64_t(r.hoster.data.size())) == r.hoster.data);
    // not from the start: the piece before is fetched again to compare (§8), no more
    if (r.hoster.opens > opens)
        QVERIFY2(r.hoster.openedAt.at(opens) >= kProxyPiece, qPrintable(QString::number(r.hoster.openedAt.at(opens))));
    const auto info = r.down.join->proxyInfo(id);
    QVERIFY(info);
    QCOMPARE(info->proxies.size(), 1U);   // the same one
    QCOMPARE(info->proxies[0].pieces, 7);
    QCOMPARE(r.down.engine->rootsFound, 0);
}

/// Nobody offers the hoster yet: the download waits, and takes the first proxy a later search names.
void tst_Ed3kProxyLoopback::aProxyComingLaterIsFound()
{
    Rig r(2 * qsizetype(kProxyPiece));
    QVERIFY(r.hubUp() && r.downUp());
    QTRY_VERIFY_WITH_TIMEOUT(r.down.session.contactCount() > 0, 20000);
    const auto id = r.down.join->addLinks(kLink).first();
    QCOMPARE(r.down.join->setViaProxy(id, true), QString());
    QVERIFY2(r.down.wait(id, 60000, [&] { return r.down.join->item(id)->reason == Ed3kHosterJoin::Reason::ProxyNone; }), qPrintable(r.down.text(id)));
    QVERIFY(r.proxyUp());
    r.down.skip(10 * 60);
    QVERIFY2(r.down.wait(id, 60000, [&] { return r.down.join->item(id)->state == Ed3kHosterJoin::State::Complete; }), qPrintable(r.down.text(id)));
    QVERIFY(r.down.fileBytes(id, 0, std::uint64_t(r.hoster.data.size())) == r.hoster.data);
}

QTEST_GUILESS_MAIN(tst_Ed3kProxyLoopback)
#include "tst_Ed3kProxyLoopback.moc"
