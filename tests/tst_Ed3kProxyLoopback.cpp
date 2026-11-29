/// @file tst_Ed3kProxyLoopback.cpp
/// @brief A hoster file bought end to end (proxy.md): two nodes on loopback, a seller with a premium
/// login at a fake hoster (Ed3kProxy, its store and budget), a buyer (Ed3kHosterJoin, Ed3kProxyBuyer),
/// both with credits on a fake ledger RPC. The PROXY record is handed to the buyer (a Kad of two nodes
/// is no test of the search); everything after it is the real wire: bid, proof, Check, turn, payment
/// per piece, commitments, blocks, checksum.

#include "Ed3kCredit.h"
#include "Ed3kHosterJoin.h"
#include "Ed3kProxy.h"
#include "Ed3kProxyBuyer.h"
#include "Ed3kResolver.h"
#include "Ed3kSession.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include <memory>

using namespace eMule;
using namespace eMule::ed3k;

namespace {

const QString kHost = QStringLiteral("192.168.77.7");   // a literal: no DNS; nothing connects there
const QString kLink = QStringLiteral("http://192.168.77.7/f/abc");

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

/// The ledger: everyone is mature and rich, every hold is there, transactions are mined at once.
class FakeLedger : public QObject {
public:
    FakeLedger()
    {
        if (!m_server.listen(QHostAddress::LocalHost))
            qFatal("no port");
        connect(&m_server, &QTcpServer::newConnection, this, [this] { onConnection(); });
    }
    [[nodiscard]] QString url() const { return QStringLiteral("http://127.0.0.1:%1/rpc").arg(m_server.serverPort()); }
    int sent = 0;

private:
    static QString words(const QList<quint64>& w)
    {
        QString out = QStringLiteral("0x");
        for (const quint64 x : w)
            out += QStringLiteral("%1").arg(x, 64, 16, QLatin1Char('0'));
        return out;
    }
    static QString call(const QString& data)
    {
        const quint64 now = quint64(QDateTime::currentSecsSinceEpoch());
        const QString sel = data.mid(2, 8);
        constexpr quint64 kRich = 1'000'000'000'000;
        if (sel == u"70a08231")
            return words({kRich});   // balanceOf
        if (sel == u"8086b8ba")
            return words({kRich, 0, now / 86400, 1, 1ULL << 40, 9, 0, 1});   // accountOf
        if (sel == u"43b55d5e")
            return words({0});   // isOverdrawn
        if (sel == u"e77c70e8")
            return words({1});   // isMature
        if (sel == u"b693e5c6")
            return words({0, 0, 0});   // settled
        if (sel == u"44b03222")
            return words({kRich / 10, now + 6 * 3600});   // holdOf: the ledger takes none of the whole balance
        return words({0});
    }
    QJsonValue answer(const QString& method, const QJsonArray& params)
    {
        if (method == u"eth_chainId")
            return QStringLiteral("0x7a69");
        if (method == u"eth_call")
            return call(params.at(0).toObject().value(QStringLiteral("data")).toString());
        if (method == u"eth_getBalance")
            return QStringLiteral("0xde0b6b3a7640000");
        if (method == u"eth_getTransactionCount")
            return QStringLiteral("0x%1").arg(sent, 0, 16);
        if (method == u"eth_estimateGas")
            return QStringLiteral("0x20000");
        if (method == u"eth_sendRawTransaction") {
            ++sent;
            const QByteArray raw = QByteArray::fromHex(params.at(0).toString().mid(2).toLatin1());
            return QString(QStringLiteral("0x") + QString::fromLatin1(QCryptographicHash::hash(raw, QCryptographicHash::Keccak_256).toHex()));
        }
        if (method == u"eth_getTransactionReceipt")
            return QJsonObject{{QStringLiteral("transactionHash"), params.at(0)},
                               {QStringLiteral("status"), QStringLiteral("0x1")},
                               {QStringLiteral("blockNumber"), QStringLiteral("0x10")},
                               {QStringLiteral("gasUsed"), QStringLiteral("0x10000")},
                               {QStringLiteral("logs"), QJsonArray{}}};
        return {};
    }
    void onConnection()
    {
        while (QTcpSocket* c = m_server.nextPendingConnection()) {
            auto buf = std::make_shared<QByteArray>();
            connect(c, &QTcpSocket::disconnected, c, &QObject::deleteLater);
            connect(c, &QTcpSocket::readyRead, c, [this, c, buf] {
                *buf += c->readAll();
                const qsizetype end = buf->indexOf("\r\n\r\n");
                if (end < 0)
                    return;
                const qsizetype at = buf->toLower().indexOf("content-length: ");
                const qsizetype len = at < 0 ? 0 : buf->mid(at + 16, buf->indexOf("\r\n", at) - at - 16).toLongLong();
                if (buf->size() < end + 4 + len)
                    return;
                const QJsonObject q = QJsonDocument::fromJson(buf->mid(end + 4, len)).object();
                QJsonObject a{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")}, {QStringLiteral("id"), q.value(QStringLiteral("id"))}};
                const QJsonValue r = answer(q.value(QStringLiteral("method")).toString(), q.value(QStringLiteral("params")).toArray());
                if (r.isNull() || r.isUndefined())
                    a.insert(QStringLiteral("error"), QJsonObject{{QStringLiteral("code"), -32601}, {QStringLiteral("message"), QStringLiteral("no")}});
                else
                    a.insert(QStringLiteral("result"), r);
                const QByteArray body = QJsonDocument(a).toJson(QJsonDocument::Compact);
                c->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " + QByteArray::number(body.size())
                         + "\r\n\r\n" + body);
                c->disconnectFromHost();
            });
        }
    }
    QTcpServer m_server;
};

/// The hoster: one file, premium for everyone who logs in.
class FakeHoster : public Ed3kResolver {
public:
    QByteArray data;
    bool tellHash = false;
    int opens = 0;
    QList<std::uint64_t> openedAt;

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
    void cancel(TaskId) override {}
    void setAskPuzzles(bool) override {}
    void setProxy(const QString&) override {}

private:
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

Ed3kCreditPrefs testChain()
{
    Ed3kCreditPrefs p;
    p.chainId = 31337;
    p.contract = QStringLiteral("0x5fbdb2315678afecb367f032d93f642f64180aa3");
    return p;
}

} // namespace

class tst_Ed3kProxyLoopback : public QObject {
    Q_OBJECT

private slots:
    void aFileIsBoughtPaidAndProven();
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

QTEST_GUILESS_MAIN(tst_Ed3kProxyLoopback)
#include "tst_Ed3kProxyLoopback.moc"
