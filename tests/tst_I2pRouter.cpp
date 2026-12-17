/// @file tst_I2pRouter.cpp
/// @brief The own I2P router's supervisor (I2pRouter): args, ready, crash restart, stop;
/// and its download (I2pdInstaller).
/// A shell script stands in for i2pd ($EMULE_I2PD): it opens the SAM port it was given.
/// EMULE_I2PD_LIVE=1 also fetches the pinned release from GitHub.

#include "net/GuardedNetworkAccessManager.h"
#include "net/I2pRouter.h"
#include "net/I2pdInstaller.h"

#include <QCryptographicHash>
#include <QProcess>
#include <QUrl>

#include <QFile>
#include <QHostAddress>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QNetworkReply>
#include <QTest>

#include <memory>

using namespace eMule;

namespace {

/// A fake i2pd. @p mode: "serve" opens the SAM port, "exit" ends at once with code 3.
[[maybe_unused]] QString writeFakeRouter(const QTemporaryDir& dir, const QByteArray& mode)
{
    const QString path = dir.filePath(QStringLiteral("emuleqt-i2pd"));
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return {};
    f.write("#!/bin/sh\n"
            "echo \"$@\" > \"$(dirname \"$0\")/args.txt\"\n"
            "echo '12:00:00@1/warn - fake router up'\n");
    if (mode == "serve") {
        f.write("for a in \"$@\"; do case \"$a\" in --sam.port=*) PORT=\"${a#--sam.port=}\";; esac; done\n"
                "exec python3 -c 'import socket,sys,time\n"
                "s=socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)\n"
                "s.bind((\"127.0.0.1\", int(sys.argv[1]))); s.listen(4)\n"
                "while True:\n"
                "    c,_=s.accept(); f=c.makefile(\"rwb\", 0)\n"
                "    for l in f:\n"
                "        if l.startswith(b\"HELLO\"): f.write(b\"HELLO REPLY RESULT=OK VERSION=3.3\\n\")\n"
                "        elif l.startswith(b\"SESSION CREATE\"):\n"
                "            time.sleep(1); f.write(b\"SESSION STATUS RESULT=OK DESTINATION=x\\n\")\n"
                "    c.close()' \"$PORT\"\n");
    } else {
        f.write("exit 3\n");
    }
    f.close();
    f.setPermissions(f.permissions() | QFileDevice::ExeOwner);
    return path;
}

[[maybe_unused]] I2pRouter::Config configIn(const QTemporaryDir& dir)
{
    I2pRouter::Config c;
    c.dataDir = dir.filePath(QStringLiteral("I2P"));
    c.routerPort = 23456;
    c.share = 40;
    c.address4 = QStringLiteral("10.8.0.2");
    return c;
}

/// A release-like tar.gz in @p dir: emuleqt-i2pd (no exec bit), certificates/, LICENSE.
[[maybe_unused]] I2pdInstaller::Asset writeFakeRelease(const QTemporaryDir& dir)
{
    const QString src = dir.filePath(QStringLiteral("src"));
    QDir().mkpath(src + QStringLiteral("/certificates/reseed"));
    for (const auto& [name, text] : {std::pair{"emuleqt-i2pd", "#!/bin/sh\nexit 0\n"},
                                     std::pair{"LICENSE", "BSD\n"},
                                     std::pair{"certificates/reseed/a.crt", "cert\n"}}) {
        QFile f(src + QLatin1Char('/') + QLatin1StringView(name));
        if (!f.open(QIODevice::WriteOnly))
            return {};
        f.write(text);
    }
    const QString archive = dir.filePath(QStringLiteral("i2pd-test.tar.gz"));
    if (QProcess::execute(QStringLiteral("tar"), {QStringLiteral("-czf"), archive, QStringLiteral("-C"), src,
                                                  QStringLiteral(".")}) != 0)
        return {};
    QFile f(archive);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    const QString sha = QString::fromLatin1(QCryptographicHash::hash(f.readAll(), QCryptographicHash::Sha256).toHex());
    return {QStringLiteral("i2pd-test.tar.gz"), sha, QUrl::fromLocalFile(archive), I2pdInstaller::pinnedAsset().release};
}

} // namespace

class tst_I2pRouter : public QObject {
    Q_OBJECT

private slots:
    void arguments();
    void httpProxyAlwaysRuns();
    void i2pHostsTakeTheRouterProxy();
    void seedAddressBook();
    void readyOnceSamAnswers();
    void crashRestartsWithPause();
    void stopEndsIt();
    void installerUnpacksAndStamps();
    void installerBadHashKeepsOld();
    void installerLive();
};

void tst_I2pRouter::arguments()
{
    I2pRouter::Config c;
    c.dataDir = QStringLiteral("/cfg/I2P");
    c.routerPort = 12345;
    c.share = 150;
    c.address6 = QStringLiteral("fd00::2");
    const QStringList a = I2pRouter::arguments(c, 40000, QStringLiteral("/app/i2pd-certificates"));
    QVERIFY(a.contains(QStringLiteral("--sam.enabled=true")));
    QVERIFY(a.contains(QStringLiteral("--sam.address=127.0.0.1")));
    QVERIFY(a.contains(QStringLiteral("--sam.port=40000")));
    QVERIFY(a.contains(QStringLiteral("--port=12345")));
    QVERIFY(a.contains(QStringLiteral("--share=100")));
    // nothing else listens, and UPnP is the app's
    QVERIFY(a.contains(QStringLiteral("--http.enabled=false")));
    QVERIFY(a.contains(QStringLiteral("--httpproxy.enabled=false")));
    QVERIFY(a.contains(QStringLiteral("--socksproxy.enabled=false")));
    QVERIFY(a.contains(QStringLiteral("--upnp.enabled=false")));
    QVERIFY(a.contains(QStringLiteral("--address6=fd00::2")));
    QVERIFY(!a.join(QLatin1Char(' ')).contains(QStringLiteral("--address4")));
    QVERIFY(a.join(QLatin1Char(' ')).contains(QStringLiteral("--certsdir=")));
    // more than reg.i2p, or .i2p tracker names stay unknown (report 38)
    const QString subs = QStringLiteral("--addressbook.subscriptions=")
                         + I2pRouter::kAddressBookSubscriptions.join(QLatin1Char(','));
    QVERIFY(a.contains(subs));

    // browser proxy: opt-in, loopback unless preferences.yml binds elsewhere
    c.browserProxyPort = 4444;
    QStringList p = I2pRouter::arguments(c, 40000, {});
    QVERIFY(p.contains(QStringLiteral("--httpproxy.enabled=true")));
    QVERIFY(p.contains(QStringLiteral("--httpproxy.address=127.0.0.1")));
    QVERIFY(p.contains(QStringLiteral("--httpproxy.port=4444")));
    QVERIFY(!p.contains(QStringLiteral("--httpproxy.enabled=false")));
    QVERIFY(p.contains(QStringLiteral("--http.enabled=false")));
    c.browserProxyAddress = QStringLiteral("192.0.2.7");
    p = I2pRouter::arguments(c, 40000, {});
    QVERIFY(p.contains(QStringLiteral("--httpproxy.address=192.0.2.7")));
    c.browserProxyPort = 0;

    // status page: opt-in webconsole, auth only with a password, user defaults to i2pd
    c.statusPagePort = 7071;
    p = I2pRouter::arguments(c, 40000, {});
    QVERIFY(p.contains(QStringLiteral("--http.enabled=true")));
    QVERIFY(p.contains(QStringLiteral("--http.address=127.0.0.1")));
    QVERIFY(p.contains(QStringLiteral("--http.port=7071")));
    QVERIFY(!p.contains(QStringLiteral("--http.enabled=false")));
    QVERIFY(!p.join(QLatin1Char(' ')).contains(QStringLiteral("--http.auth")));
    QVERIFY(!p.join(QLatin1Char(' ')).contains(QStringLiteral("strictheaders")));
    c.statusPagePassword = QStringLiteral("s3cret");
    p = I2pRouter::arguments(c, 40000, {});
    QVERIFY(p.contains(QStringLiteral("--http.auth=true")));
    QVERIFY(p.contains(QStringLiteral("--http.user=i2pd")));
    QVERIFY(p.contains(QStringLiteral("--http.pass=s3cret")));
    c.statusPageUser = QStringLiteral("me");
    c.statusPageAddress = QStringLiteral("0.0.0.0");
    p = I2pRouter::arguments(c, 40000, {});
    QVERIFY(p.contains(QStringLiteral("--http.user=me")));
    QVERIFY(p.contains(QStringLiteral("--http.address=0.0.0.0")));
    QVERIFY(p.contains(QStringLiteral("--http.strictheaders=false")));
    c.statusPagePort = 0;

    // the user's i2pd.conf choice wins
    QTemporaryDir dir;
    c.dataDir = dir.path();
    QFile conf(dir.filePath(QStringLiteral("i2pd.conf")));
    QVERIFY(conf.open(QIODevice::WriteOnly));
    conf.write("[addressbook]\n  subscriptions = http://example.i2p/hosts.txt\n");
    conf.close();
    QVERIFY(!I2pRouter::arguments(c, 40000, {}).join(QLatin1Char(' ')).contains(QStringLiteral("subscriptions")));
}

void tst_I2pRouter::seedAddressBook()
{
    // #168: tracker names resolve before i2pd's first book download, also in an old book
    QTemporaryDir dir;
    const int all = static_cast<int>(std::size(I2pRouter::kSeedHosts));
    QCOMPARE(I2pRouter::seedAddressBook(dir.path()), all);
    QCOMPARE(I2pRouter::seedAddressBook(dir.path()), 0);   // idempotent
    const QString csv = dir.filePath(QStringLiteral("addressbook/addresses.csv"));
    QFile f(csv);
    QVERIFY(f.open(QIODevice::ReadOnly));
    const QByteArray fresh = f.readAll();
    f.close();
    QCOMPARE(fresh.count('\n'), all);
    QVERIFY(fresh.contains("tracker2.postman.i2p,6a4kxkg5wp33p25qqhgwl6sj4yh4xuf5b3p3qldwgclebchm3eea\n"));

    // an existing book: its entries stay (also a seeded name with another address), no
    // newline at the end is fine
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write("other.i2p,aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n"
            "reg.i2p,bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
    f.close();
    QCOMPARE(I2pRouter::seedAddressBook(dir.path()), all - 1);
    QVERIFY(f.open(QIODevice::ReadOnly));
    const QList<QByteArray> lines = f.readAll().split('\n');
    QVERIFY(lines.contains("other.i2p,aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"));
    QVERIFY(lines.contains("reg.i2p,bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"));
    QVERIFY(lines.contains("surfsup.i2p,surfsupqyw6a3zegz7ia7ez7pkz7nbuiffqzpeewqlghj7jetmgq"));
    QCOMPARE(lines.count(QByteArray()), 1);   // the final newline only
}

void tst_I2pRouter::readyOnceSamAnswers()
{
#ifdef Q_OS_WIN
    QSKIP("the fake router is a shell script");
#else
    QTemporaryDir dir;
    const QString bin = writeFakeRouter(dir, "serve");
    qputenv("EMULE_I2PD", bin.toLocal8Bit());
    I2pRouter router;
    QVERIFY(router.available());
    QSignalSpy spy(&router, &I2pRouter::stateChanged);
    router.start(configIn(dir));
    QCOMPARE(router.state(), I2pRouter::State::Starting);
    QVERIFY(router.samPort() != 0);
    // SAM answers first, the test session's OK comes a second later
    QTRY_COMPARE_WITH_TIMEOUT(router.state(), I2pRouter::State::Tunnels, 15000);
    QVERIFY(router.samOpen());
    QTRY_COMPARE_WITH_TIMEOUT(router.state(), I2pRouter::State::Ready, 15000);
    // browser proxy off: its own loopback HTTP proxy for .i2p fetches all the same
    const QNetworkProxy http = router.httpProxy();
    QCOMPARE(http.type(), QNetworkProxy::HttpProxy);
    QCOMPARE(http.hostName(), QStringLiteral("127.0.0.1"));
    QVERIFY(http.port() != 0 && http.port() != router.samPort());
    QVERIFY(QFile::exists(dir.filePath(QStringLiteral("I2P/i2pd.conf"))));
    QVERIFY(QFile::exists(dir.filePath(QStringLiteral("I2P/tunnels.conf"))));
    QFile args(dir.filePath(QStringLiteral("args.txt")));
    QVERIFY(args.open(QIODevice::ReadOnly));
    const QByteArray line = args.readAll();
    QVERIFY(line.contains("--address4=10.8.0.2"));
    QVERIFY(line.contains("--port=23456"));
    QVERIFY(line.contains(QStringLiteral("--httpproxy.port=%1").arg(http.port()).toUtf8()));
    // same config again: no restart
    const int changes = int(spy.count());
    router.start(configIn(dir));
    QCOMPARE(int(spy.count()), changes);
    router.stop();
    QCOMPARE(router.state(), I2pRouter::State::Stopped);
    QCOMPARE(router.httpProxy().type(), QNetworkProxy::NoProxy);
    qunsetenv("EMULE_I2PD");
#endif
}

void tst_I2pRouter::httpProxyAlwaysRuns()
{
    I2pRouter::Config c;
    // browser proxy off: one on loopback at the free port
    I2pRouter::Config run = I2pRouter::withHttpProxy(c, 41000);
    QCOMPARE(run.browserProxyPort, quint16(41000));
    QCOMPARE(run.browserProxyAddress, QStringLiteral("127.0.0.1"));
    QVERIFY(I2pRouter::arguments(run, 40000, {}).contains(QStringLiteral("--httpproxy.enabled=true")));
    // no free port: off, as before
    QCOMPARE(I2pRouter::withHttpProxy(c, 0).browserProxyPort, quint16(0));
    // browser proxy on: that one, bind kept
    c.browserProxyPort = 4444;
    c.browserProxyAddress = QStringLiteral("0.0.0.0");
    run = I2pRouter::withHttpProxy(c, 41000);
    QCOMPARE(run.browserProxyPort, quint16(4444));
    QCOMPARE(run.browserProxyAddress, QStringLiteral("0.0.0.0"));
}

void tst_I2pRouter::i2pHostsTakeTheRouterProxy()
{
    using Nam = GuardedNetworkAccessManager;
    Nam nam;
    QVERIFY(Nam::isI2pHost(QStringLiteral("insulaocculta.i2p")));
    QVERIFY(Nam::isI2pHost(QStringLiteral("ABC.b32.I2P")));
    QVERIFY(!Nam::isI2pHost(QStringLiteral("i2p.example.org")));
    QVERIFY(Nam::isI2pHost(QStringLiteral("insulaocculta.i2p.")));
    QCOMPARE(Nam::timeoutFor(QUrl(QStringLiteral("http://x.i2p/a")), 30000), Nam::kI2pMinTimeoutMs);
    QCOMPARE(Nam::timeoutFor(QUrl(QStringLiteral("http://example.org/a")), 30000), 30000);

    // no router: a dead loopback route, never NoProxy (= a DNS lookup of the name)
    Nam::setI2pProxy(QNetworkProxy(QNetworkProxy::NoProxy));
    const QNetworkProxy dead = nam.routeFor(QStringLiteral("tracker.i2p"));
    QCOMPARE(dead.type(), QNetworkProxy::HttpProxy);
    QCOMPARE(dead.hostName(), QStringLiteral("127.0.0.1"));
    // and a request is not sent at all
    QNetworkReply* reply = nam.get(QNetworkRequest(QUrl(QStringLiteral("http://insulaocculta.i2p/torznab/api?t=caps"))));
    QSignalSpy done(reply, &QNetworkReply::finished);
    QVERIFY(done.wait(2000));
    QCOMPARE(reply->error(), QNetworkReply::NetworkSessionFailedError);
    reply->deleteLater();

    // a router: its proxy, also ahead of the app's clearnet proxy
    const QNetworkProxy router(QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), 4444);
    Nam::setI2pProxy(router);
    QCOMPARE(nam.routeFor(QStringLiteral("insulaocculta.i2p")), router);
    QVERIFY(nam.routeFor(QStringLiteral("localhost")) != router);
    Nam::setI2pProxy(QNetworkProxy(QNetworkProxy::NoProxy));
}

void tst_I2pRouter::crashRestartsWithPause()
{
#ifdef Q_OS_WIN
    QSKIP("the fake router is a shell script");
#else
    QTemporaryDir dir;
    qputenv("EMULE_I2PD", writeFakeRouter(dir, "exit").toLocal8Bit());
    I2pRouter router;
    router.start(configIn(dir));
    QTRY_COMPARE_WITH_TIMEOUT(router.state(), I2pRouter::State::Failed, 5000);
    QVERIFY(router.lastError().contains(QStringLiteral("code 3")));
    QCOMPARE(router.samPort(), quint16(0));
    // the next try comes after kFirstRestartMs, not at once
    QTest::qWait(1000);
    QCOMPARE(router.state(), I2pRouter::State::Failed);
    router.stop();
    QCOMPARE(router.state(), I2pRouter::State::Stopped);
    qunsetenv("EMULE_I2PD");
#endif
}

void tst_I2pRouter::stopEndsIt()
{
#ifdef Q_OS_WIN
    QSKIP("the fake router is a shell script");
#else
    QTemporaryDir dir;
    qputenv("EMULE_I2PD", writeFakeRouter(dir, "serve").toLocal8Bit());
    auto router = std::make_unique<I2pRouter>();
    router->start(configIn(dir));
    QTRY_COMPARE_WITH_TIMEOUT(router->state(), I2pRouter::State::Ready, 15000);
    const quint16 port = router->samPort();
    // destroyed while running: the child goes too, its port is free again
    router.reset();
    const auto portFree = [port] {
        QTcpServer probe;
        return probe.listen(QHostAddress::LocalHost, port);
    };
    QTRY_VERIFY_WITH_TIMEOUT(portFree(), 5000);
    qunsetenv("EMULE_I2PD");
#endif
}

void tst_I2pRouter::installerUnpacksAndStamps()
{
#ifdef Q_OS_WIN
    QSKIP("the fake release is a shell script");
#else
    QTemporaryDir dir;
    const I2pdInstaller::Asset asset = writeFakeRelease(dir);
    QVERIFY(!asset.name.isEmpty());
    I2pdInstaller inst;
    inst.setDir(I2pRouter::installDir(dir.filePath(QStringLiteral("I2P"))));
    QVERIFY(inst.binary().isEmpty());
    QVERIFY(!inst.current());
    QSignalSpy done(&inst, &I2pdInstaller::finished);
    QVERIFY(inst.install(asset));
    QVERIFY(inst.running());
    QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 10000);
    QVERIFY2(done.first().first().toBool(), qPrintable(inst.error()));
    QVERIFY(!inst.running());
    const QString bin = inst.binary();
    QVERIFY(!bin.isEmpty());
    QVERIFY(QFileInfo(bin).isExecutable());
    // the stamp names the pin
    QCOMPARE(inst.current(), I2pdInstaller::supported());
    QCOMPARE(I2pRouter::findCertificates(bin), QDir::cleanPath(inst.dir() + QStringLiteral("/certificates")));
    // no archive or temp folder left
    QVERIFY(!QFileInfo::exists(dir.filePath(QStringLiteral("I2P/i2pd-test.tar.gz"))));
    QVERIFY(!QFileInfo::exists(inst.dir() + QStringLiteral(".tmp")));
#endif
}

void tst_I2pRouter::installerBadHashKeepsOld()
{
#ifdef Q_OS_WIN
    QSKIP("the fake release is a shell script");
#else
    QTemporaryDir dir;
    I2pdInstaller::Asset asset = writeFakeRelease(dir);
    QVERIFY(!asset.name.isEmpty());
    I2pdInstaller inst;
    inst.setDir(I2pRouter::installDir(dir.filePath(QStringLiteral("I2P"))));
    QSignalSpy done(&inst, &I2pdInstaller::finished);
    QVERIFY(inst.install(asset));
    QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 10000);
    QVERIFY(done.takeFirst().first().toBool());
    asset.sha256 = QString(64, QLatin1Char('0'));
    asset.release = QStringLiteral("other 00");
    QVERIFY(inst.install(asset));
    QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 10000);
    QVERIFY(!done.first().first().toBool());
    QVERIFY(inst.error().contains(QStringLiteral("SHA-256")));
    QVERIFY(!inst.binary().isEmpty());
#endif
}

void tst_I2pRouter::installerLive()
{
    if (qEnvironmentVariableIntValue("EMULE_I2PD_LIVE") != 1)
        QSKIP("EMULE_I2PD_LIVE=1 downloads the pinned release");
    if (!I2pdInstaller::supported())
        QSKIP("no release for this system");
    QTemporaryDir dir;
    I2pdInstaller inst;
    inst.setDir(I2pRouter::installDir(dir.path()));
    QSignalSpy done(&inst, &I2pdInstaller::finished);
    QVERIFY(inst.install());
    QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 120000);
    QVERIFY2(done.first().first().toBool(), qPrintable(inst.error()));
    QVERIFY(inst.current());
    QVERIFY(!I2pRouter::findCertificates(inst.binary()).isEmpty());
    QProcess p;
    p.start(inst.binary(), {QStringLiteral("--version")});
    QVERIFY(p.waitForFinished(10000));
    QVERIFY(p.readAll().contains("i2pd"));
}

QTEST_GUILESS_MAIN(tst_I2pRouter)
#include "tst_I2pRouter.moc"
