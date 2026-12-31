#pragma once

/// @file Ed3kProxyRig.h
/// @brief Test rig of a proxy download (proxy.md): a ledger, a Kad hub, a node that offers fetches of
/// a hoster (ProxySide) and one that downloads through it (DownloadSide), all on loopback. The
/// resolvers are the test's: a fake hoster, or the real sidecar. Kad is the real one: the proxy's
/// PROXY record and the file lookups go through the hub, nothing is handed over.

#include "TestPorts.h"
#include "Ed3kCredit.h"
#include "Ed3kHosterJoin.h"
#include "Ed3kProxy.h"
#include "Ed3kProxyBuyer.h"
#include "Ed3kResolver.h"
#include "Ed3kSession.h"
#include "webserver/WebServer.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QStorageInfo>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QUrl>

#include <functional>
#include <map>
#include <memory>

namespace eMule::ed3k::test {

inline constexpr std::uint64_t kProxyPiece = 4ULL << 20;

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

inline Ed3kCreditPrefs testChain()
{
    Ed3kCreditPrefs p;
    p.chainId = 31337;
    p.contract = QStringLiteral("0x5fbdb2315678afecb367f032d93f642f64180aa3");
    return p;
}

/// The session's engine; counts what Kad was asked and answered.
class WatchedEngine final : public Ed3kProxyEngine {
public:
    explicit WatchedEngine(Ed3kSession& s) : m(makeProxyEngine(s)) {}
    int searches = 0;      ///< for proxies of a hoster
    int rootsFound = 0;    ///< files Kad named for a link or a checksum
    int late = 0;

    [[nodiscard]] bool running() const override { return m->running(); }
    std::optional<std::uint64_t> search(const std::string& host) override
    {
        ++searches;
        return m->search(host);
    }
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
    std::optional<std::uint32_t> aliasStart(const ::ed3k::Key32& l) override { return m->aliasStart(l); }
    std::optional<std::uint32_t> aliasStartHash(std::string_view scheme, std::span<const std::uint8_t> id) override
    {
        return m->aliasStartHash(scheme, id);
    }
    std::vector<Alias> aliasTake(std::uint32_t s) override
    {
        auto out = m->aliasTake(s);
        rootsFound += int(out.size());
        return out;
    }
    void aliasEnd(std::uint32_t s) override { m->aliasEnd(s); }
    std::optional<std::uint64_t> sources(const ::ed3k::Root& r) override { return m->sources(r); }

private:
    std::unique_ptr<Ed3kProxyEngine> m;
};

inline Ed3kSettings rigSettings(const QString& dir, const QString& ledger = {}, std::uint16_t port = 0)
{
    Ed3kSettings s;
    s.configDir = dir;
    s.udpPort = port ? port : eMule::testing::freePort();   // some start again on it
    s.bindAddress = QHostAddress::LocalHost;
    s.network = QStringLiteral("ed3k test");
    s.forceOpen = true;
    s.smallNetS = 1;
    if (!ledger.isEmpty())
        s.creditRpc = {ledger};
    return s;
}

/// A proxy takes no new link below 10 GiB free (proxy.md §10.1). False: too little where temp files go
/// (TMPDIR moves them).
inline bool diskForProxy()
{
    const QStorageInfo disk(QDir::tempPath());
    return disk.isValid() && disk.bytesAvailable() > (11LL << 30);
}

/// @p s joins the Kad of @p hub.
inline void joinKad(Ed3kSession& s, const Ed3kSession& hub)
{
    const ::ed3k::Node node{*hub.nodeId(), ::ed3k::Address::v4(127, 0, 0, 1, hub.udpPort())};
    s.post([node](::ed3k::Engine& e, ::ed3k::Now now) { (void)e.bootstrap(now, std::span<const ::ed3k::Node>{&node, 1}); });
}

/// The node that offers fetches. up() after down() is the same node again: keys, port, store.
class ProxySide {
public:
    ProxySide(QString dir, Ed3kResolver& resolver, Ed3kHosterPrefs prefs) : m_dir(std::move(dir)), m_resolver(resolver), m_prefs(std::move(prefs)) {}
    ~ProxySide() { down(); }

    bool up(const FakeLedger& ledger, const Ed3kSession& hub)
    {
        session = std::make_unique<Ed3kSession>();
        session->setPeerFilter([this](const QHostAddress&) { return m_cut; });
        if (!session->start(rigSettings(m_dir, ledger.url(), m_port)))
            return false;
        m_port = session->udpPort();
        credit = std::make_unique<Ed3kCredit>(*session, m_dir);
        Ed3kCreditPrefs c = testChain();
        c.sellFloor = 1'000'000;
        c.sellSlots = 3;
        credit->setConfig(c, 1);
        join = std::make_unique<Ed3kHosterJoin>(*session, m_dir);
        join->setResolver(&m_resolver);
        join->setConfig(m_prefs, QStringList{m_dir + QStringLiteral("/temp")}, m_dir + QStringLiteral("/in"));
        join->start();
        proxy = std::make_unique<Ed3kProxy>(*session, *join, m_dir);
        proxy->setCanSell([this] {
            const auto s = credit->status();
            return s.configured && s.endpoints > 0;
        });
        QObject::connect(credit.get(), &Ed3kCredit::statusChanged, proxy.get(), &Ed3kProxy::creditChanged);
        proxy->setConfig(m_prefs, true);
        proxy->start();
        joinKad(*session, hub);
        return credit->status().configured;
    }
    /// As the daemon quits.
    void down()
    {
        if (!session)
            return;
        proxy->stop();
        join->stop();
        proxy.reset();
        join.reset();
        credit.reset();
        session->stop();
        session.reset();
    }
    /// No datagram reaches or leaves the node (true): its network is gone, nobody is told.
    void cut(bool on) { m_cut = on; }
    [[nodiscard]] std::uint16_t port() const { return m_port; }

    std::unique_ptr<Ed3kSession> session;
    std::unique_ptr<Ed3kCredit> credit;
    std::unique_ptr<Ed3kHosterJoin> join;
    std::unique_ptr<Ed3kProxy> proxy;

private:
    QString m_dir;
    Ed3kResolver& m_resolver;
    Ed3kHosterPrefs m_prefs;
    std::uint16_t m_port = 0;
    bool m_cut = false;
};

/// The node that downloads, with the preview server of the app.
class DownloadSide {
public:
    ~DownloadSide() { down(); }

    /// A silent connection ends after this many seconds, 0 = 30 as in production. Below 20 (the
    /// keepalive) only while nothing waits on a silent stream.
    std::uint32_t idleS = 0;

    bool up(const QString& dir, Ed3kResolver* resolver, const FakeLedger& ledger, const Ed3kSession& hub)
    {
        Ed3kSettings settings = rigSettings(dir, ledger.url());
        settings.idleS = idleS;
        if (!session.start(settings))
            return false;
        credit = std::make_unique<Ed3kCredit>(session, dir);
        credit->setConfig(testChain(), 1);
        join = std::make_unique<Ed3kHosterJoin>(session, dir);
        join->setResolver(resolver);
        auto e = std::make_unique<WatchedEngine>(session);
        engine = e.get();
        buys = std::make_unique<Ed3kProxyBuyer>(std::move(e), dir + QStringLiteral("/ed3k/hoster/proxy-buy.json"));
        buys->setClock([this] { return QDateTime::currentSecsSinceEpoch() + m_ahead; });
        QObject::connect(&session, &Ed3kSession::eventPolled, buys.get(), [b = buys.get()](const PolledEvent& p, bool*) { b->onEvent(p); }, Qt::DirectConnection);
        buys->setWallet([this] {
            const auto c = credit->status();
            return Ed3kProxyBuyer::Wallet{c.configured && c.endpoints > 0, c.balance, c.overdrawn, false, c.ledgerDown};
        });
        buys->setBidGuard([this](const ::ed3k::Root& r, bool on) { credit->setOwnBid(r, on); });
        join->setProxyBuyer(buys.get());
        Ed3kHosterPrefs p;
        p.proxyBuyRootlessCap = 0;   // one proxy, any size
        join->setConfig(p, QStringList{dir + QStringLiteral("/temp")}, dir + QStringLiteral("/in"));
        join->start();
        joinKad(session, hub);
        return credit->status().configured;
    }
    void down()
    {
        web.reset();
        if (!join)
            return;
        join->stop();
        join->setProxyBuyer(nullptr);
        buys.reset();
        join.reset();
        credit.reset();
        session.stop();
    }

    /// Waits for @p done while the download runs; false: not in time, or it failed.
    bool wait(quint32 id, int ms, const std::function<bool()>& done)
    {
        QDeadlineTimer until(ms);
        while (!until.hasExpired()) {
            if (done())
                return true;
            const auto it = join->item(id);
            if (!it || it->state == Ed3kHosterJoin::State::Failed || it->state == Ed3kHosterJoin::State::Gone)
                return false;
            QTest::qWait(50);
            buys->tick();
        }
        return done();
    }
    /// The retry times of the download side come @p s earlier.
    void skip(std::int64_t s) { m_ahead += s; }

    /// What the preview server sends for [from, from + len) of @p id; empty: not a 206.
    QByteArray preview(quint32 id, std::uint64_t from, std::uint64_t len, int ms = 90000)
    {
        if (!web) {
            web = std::make_unique<WebServer>();
            web->setBundleDir({});
            // Ed3kHosterBridge::streamFrom, any file type
            web->setHosterStreamResolver([this](const QString& n, qint64 offset, bool fetch) {
                UsenetStreamSource src;
                const auto it = join->item(n.toUInt());
                if (!it || it->file.isEmpty())
                    return src;
                src.found = true;
                src.fileName = QStringLiteral("movie.mkv");
                src.complete = it->state == Ed3kHosterJoin::State::Complete;
                src.totalSize = qint64(it->size);
                if (!fetch) {
                    src.pieces = {{it->file, 0, 0, 0}};
                    return src;
                }
                const auto held = join->playFrom(it->id, std::uint64_t(offset));
                if (!held)
                    return UsenetStreamSource{};
                src.availableEnd = qint64(*held);
                src.pieces = {{it->file, 0, 0, qint64(it->size)}};
                return src;
            });
            WebServerConfig c;
            c.enabled = true;
            c.restApiEnabled = true;
            c.port = 0;
            c.listenAddress = QStringLiteral("127.0.0.1");
            if (!web->start(c))
                return {};
        }
        QNetworkRequest rq(QUrl(QStringLiteral("http://127.0.0.1:%1/api/v1/hoster/%2/preview?token=%3").arg(web->port()).arg(id).arg(web->streamToken())));
        rq.setRawHeader("Range", "bytes=" + QByteArray::number(qulonglong(from)) + '-' + QByteArray::number(qulonglong(from + len - 1)));
        QNetworkAccessManager nam;
        std::unique_ptr<QNetworkReply> r(nam.get(rq));
        QDeadlineTimer until(ms);
        while (!r->isFinished() && !until.hasExpired()) {
            QTest::qWait(20);
            buys->tick();
        }
        const int code = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (!r->isFinished() || code != 206) {
            qWarning("preview: status %d%s", code, r->isFinished() ? "" : ", not finished");
            return {};
        }
        return r->readAll();
    }
    /// [from, from + len) of the part file (or the finished one).
    [[nodiscard]] QByteArray fileBytes(quint32 id, std::uint64_t from, std::uint64_t len) const
    {
        const auto it = join->item(id);
        QFile f(it ? it->file : QString());
        if (!f.open(QIODevice::ReadOnly) || !f.seek(qint64(from)))
            return {};
        return f.read(qint64(len));
    }
    /// Where the download stands, for failure messages.
    [[nodiscard]] QString text(quint32 id) const
    {
        const auto it = join->item(id);
        const auto info = join->proxyInfo(id);
        return QStringLiteral("state %1 reason %2 '%3', %4 of %5 bytes here, phase %6, %7 proxies, %8 searches")
            .arg(it ? int(it->state) : -1).arg(it ? int(it->reason) : -1).arg(it ? it->reasonArg : QString())
            .arg(buys->bytesHere(id)).arg(it ? it->size : 0).arg(info ? int(info->phase) : -1)
            .arg(info ? info->proxies.size() : 0).arg(engine->searches);
    }

    Ed3kSession session;
    std::unique_ptr<Ed3kCredit> credit;
    std::unique_ptr<Ed3kHosterJoin> join;
    std::unique_ptr<Ed3kProxyBuyer> buys;
    WatchedEngine* engine = nullptr;   ///< of buys
    std::unique_ptr<WebServer> web;

private:
    std::int64_t m_ahead = 0;
};

/// What a resolver's opens took from the hoster.
class OpenWatch : public QObject {
public:
    struct Open {
        std::uint64_t from = 0;    ///< as asked or told
        std::uint64_t bytes = 0;   ///< end of what is on disk
        bool told = false;         ///< the hoster's start is known
    };
    explicit OpenWatch(Ed3kResolver& r)
    {
        connect(&r, &Ed3kResolver::taskEvent, this, [this](Ed3kResolver::TaskId t, const ResolverEvent& e) {
            if (e.kind != ResolverEvent::Kind::Progress)
                return;
            Open& o = opens[t];
            o.told = o.told || e.from;   // once, when the transfer runs
            o.from = e.from.value_or(o.from);
            o.bytes = std::max(o.bytes, e.bytes);
        });
    }
    /// Bytes from the hoster, all opens.
    [[nodiscard]] std::uint64_t total() const
    {
        std::uint64_t n = 0;
        for (const auto& [t, o] : opens)
            n += o.bytes > o.from ? o.bytes - o.from : 0;
        return n;
    }
    std::map<Ed3kResolver::TaskId, Open> opens;
};

} // namespace eMule::ed3k::test
