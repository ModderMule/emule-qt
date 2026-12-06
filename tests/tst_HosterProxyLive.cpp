/// @file tst_HosterProxyLive.cpp
/// @brief A proxy download of a real hoster's file, with a real premium login: two nodes and a Kad hub
/// on loopback (Ed3kProxyRig.h), two real sidecars (JDownloader's plugins), credits on a fake ledger.
/// The proxy has the login, the downloader none. Kad knows the proxy but nothing of the file.
///
/// - the first 4 MiB piece is at the downloader and in its preview (HTTP), while the proxy fetched
///   little more from the hoster; a seek is answered from the middle of the file
/// - the proxy's network goes away and comes back, then the proxy quits and starts again: pieces stay,
///   the same proxy goes on
/// - the bytes are the hoster's: pieces compared with a fetch of their own with the login; a small
///   file is downloaded to its end
///
/// Costs the login's traffic (about 60 MiB, a small file twice) and, when its session is no longer
/// good, a login puzzle of a captcha solver. Runs only with EMULE_HOSTER_PROXY_LIVE=1, a built
/// resolver.zip (scripts/build-hoster-resolver.sh), Java 17+ and, in the project .env:
/// EMULE_HOSTER_PROXY_LINK, _USER, _PASS; optional _SESSION (the plugin's, saves the login puzzle) and
/// _FULL_MB (a file up to this is downloaded whole; default 150).

#include "Ed3kProxyRig.h"
#include "TestHelpers.h"

#include "Ed3kJavaRuntime.h"
#include "Ed3kJdResolver.h"
#include "utils/StringUtils.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>

#include <algorithm>
#include <array>
#include <optional>
#include <set>

using namespace eMule;
using namespace eMule::ed3k;
using namespace eMule::ed3k::test;

namespace {

QString env(const char* name)
{
    return qEnvironmentVariable(name).trimmed();
}

/// The captcha solvers of .env with a key, for a login puzzle.
QList<SolverAccount> solvers()
{
    QList<SolverAccount> out;
    for (const auto& [host, key] : {std::pair{"capmonster.cloud", "EMULE_CAPTCHA_CAPMONSTER_KEY"},
                                    std::pair{"anti-captcha.com", "EMULE_CAPTCHA_ANTICAPTCHA_KEY"},
                                    std::pair{"2captcha.com", "EMULE_CAPTCHA_2CAPTCHA_KEY"}})
        if (const QString k = env(key); !k.isEmpty())
            out.append({QString::fromLatin1(host), {}, k});
    return out;
}

} // namespace

class tst_HosterProxyLive : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void live_downloadsThroughAProxy();

private:
    /// [from, from + len) of the link, fetched with the login itself. Empty: failed (@p why).
    QByteArray direct(Ed3kResolver& r, const ResolverAccount& login, const QString& link, const QString& dir, std::uint64_t from,
                      std::uint64_t len, QString* why);
};

void tst_HosterProxyLive::initTestCase()
{
    eMule::testing::loadProjectEnv();
}

void tst_HosterProxyLive::live_downloadsThroughAProxy()
{
    if (env("EMULE_HOSTER_PROXY_LIVE") != QLatin1StringView("1"))
        QSKIP("live: set EMULE_HOSTER_PROXY_LIVE=1");
    const QString link = env("EMULE_HOSTER_PROXY_LINK");
    const QString host = QUrl(link).host().toLower();
    const QString user = env("EMULE_HOSTER_PROXY_USER");
    const QString pass = env("EMULE_HOSTER_PROXY_PASS");
    if (host.isEmpty() || user.isEmpty() || pass.isEmpty())
        QSKIP("no EMULE_HOSTER_PROXY_LINK, _USER and _PASS in .env");
    if (!diskForProxy())
        QSKIP("a proxy takes no link with under 10 GiB free: set TMPDIR to another disk");
    const QString zip = Ed3kJdResolver::findBundledZip();
    if (zip.isEmpty())
        QSKIP("no resolver.zip: run scripts/build-hoster-resolver.sh");
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    Ed3kJavaRuntime java(tmp.path());
    java.locate({});
    QTRY_VERIFY_WITH_TIMEOUT(java.state() != Ed3kJavaRuntime::State::Probing, 60000);
    if (!java.runtime())
        QSKIP("no Java 17+ on this machine");
    Ed3kJdResolver premium;   // the proxy's, with the login
    Ed3kJdResolver plain;     // the downloader's, without
    for (auto [r, name] : {std::pair{&premium, "premium"}, std::pair{&plain, "plain"}}) {
        JdResolverConfig cfg;
        cfg.java = java.runtime()->java;
        cfg.dataDir = tmp.filePath(QString::fromLatin1(name));
        cfg.sharedDir = tmp.filePath(QStringLiteral("plugins"));
        cfg.zip = zip;
        if (r == &premium)
            cfg.solvers = solvers();
        r->setConfig(cfg);
        QVERIFY2(r->available(), qPrintable(r->unavailableReason()));
    }

    FakeLedger ledger;
    Ed3kSession hub;
    QVERIFY(hub.start(rigSettings(tmp.filePath(QStringLiteral("hub")))));
    Ed3kHosterPrefs prefs;
    Ed3kHosterAccount account{host, user, pass};
    account.session = env("EMULE_HOSTER_PROXY_SESSION").toUtf8();
    prefs.accounts = {account};
    ProxySide proxy(tmp.filePath(QStringLiteral("proxy")), premium, prefs);
    DownloadSide down;

    // -- the login is premium, the hoster is offered --
    QElapsedTimer timer;
    timer.start();
    std::optional<ResolverEvent> checked;
    connect(&premium, &Ed3kResolver::taskEvent, this, [&checked](Ed3kResolver::TaskId, const ResolverEvent& e) {
        if (e.kind == ResolverEvent::Kind::Account)
            checked = e;
    });
    OpenWatch watch(premium);
    QVERIFY(proxy.up(ledger, hub));
    // a login puzzle takes a solver some minutes
    QTRY_VERIFY2_WITH_TIMEOUT(checked || proxy.proxy->quotaOf(host) > 0, "the hoster did not answer the login", 360000);
    QTRY_VERIFY2_WITH_TIMEOUT(proxy.proxy->quotaOf(host) > 0, qPrintable(QStringLiteral("not offered: valid %1 premium %2 left %3 of %4 unusable '%5'")
                                  .arg(checked ? int(checked->valid) : -1).arg(checked ? int(checked->premium) : -1)
                                  .arg(checked ? checked->trafficLeft : -1).arg(checked ? checked->trafficMax : -1)
                                  .arg(checked ? checked->unusable : QString())), 20000);
    const auto quota = proxy.proxy->quotaOf(host);
    qInfo("login checked after %lld s, %s offered today", timer.elapsed() / 1000, qPrintable(formatByteSize(quota)));
    if (quota < 64 * (1ULL << 20))
        QSKIP("too little of the login's daily traffic left");
    QTRY_VERIFY_WITH_TIMEOUT(proxy.session->contactCount() > 0, 20000);
    QTest::qWait(4000);   // its record is at the hub

    // -- the first piece: forwarded and streamed --
    QVERIFY(down.up(tmp.filePath(QStringLiteral("down")), &plain, ledger, hub));
    QTRY_VERIFY_WITH_TIMEOUT(down.session.contactCount() > 0, 20000);
    timer.restart();
    const auto id = down.join->addLinks(link).first();
    QCOMPARE(down.join->setViaProxy(id, true), QString());
    const auto here = [&] { return down.buys->bytesHere(id); };
    const auto state = [&] { return down.join->item(id)->state; };
    const auto whole = [&] { return state() == Ed3kHosterJoin::State::Complete; };
    QVERIFY2(down.wait(id, 300000, [&] { return down.join->playFrom(id, 0).value_or(0) >= kProxyPiece; }), qPrintable(down.text(id)));
    const std::uint64_t size = down.join->item(id)->size;
    qInfo("first piece after %lld s: %s from the hoster, file '%s' of %s", timer.elapsed() / 1000,
          qPrintable(formatByteSize(watch.total())), qPrintable(down.join->item(id)->name), qPrintable(formatByteSize(size)));
    QVERIFY2(size >= 6 * kProxyPiece, "the file is too small for this test");
    QCOMPARE(down.engine->rootsFound, 0);   // Kad knows nothing of the file
    QVERIFY(down.join->item(id)->rootHex.isEmpty());
    QVERIFY(down.engine->searches > 0);
    QVERIFY2(watch.total() < size, "the proxy fetched the whole file before it passed a piece on");
    const QByteArray first = down.preview(id, 0, kProxyPiece);
    QCOMPARE(std::uint64_t(first.size()), kProxyPiece);
    QVERIFY(first == down.fileBytes(id, 0, kProxyPiece));

    // -- the proxy's network goes away and comes back --
    QVERIFY2(!whole(), "the file was here before the proxy could go away");
    timer.restart();
    proxy.cut(true);
    QVERIFY2(down.wait(id, 180000, [&] { return state() != Ed3kHosterJoin::State::Downloading; }), qPrintable(down.text(id)));
    const std::uint64_t kept = here();
    qInfo("network loss noticed after %lld s, %s here", timer.elapsed() / 1000, qPrintable(formatByteSize(kept)));
    QVERIFY(kept >= kProxyPiece && kept < size);
    QVERIFY(down.preview(id, 1000, 100000) == first.mid(1000, 100000));   // streams on from what is here
    QTest::qWait(5000);
    QCOMPARE(here(), kept);
    proxy.cut(false);
    timer.restart();
    QVERIFY2(down.wait(id, 240000, [&] { return whole() || here() > kept; }), qPrintable(down.text(id)));
    qInfo("gone on %lld s after the network came back", timer.elapsed() / 1000);

    // -- it quits and starts again --
    const std::uint64_t before = here();
    std::uint32_t after = 0;   // a piece fetched after the restart
    if (!whole() && size - before > 2 * kProxyPiece) {
        proxy.down();
        QVERIFY2(down.wait(id, 180000, [&] { return state() != Ed3kHosterJoin::State::Downloading; }), qPrintable(down.text(id)));
        const std::uint64_t stopped = here();
        QVERIFY(stopped >= before && stopped < size);
        QTest::qWait(5000);
        const auto known = watch.opens;
        QVERIFY(proxy.up(ledger, hub));
        timer.restart();
        QVERIFY2(down.wait(id, 480000, [&] { return whole() || here() > stopped; }), qPrintable(down.text(id)));
        qInfo("gone on %lld s after the proxy was started again", timer.elapsed() / 1000);
        // the first may be of its store, fetched before it quit; one beyond, from the hoster: not from the file's start
        QVERIFY2(down.wait(id, 240000, [&] { return whole() || here() >= stopped + 3 * kProxyPiece; }), qPrintable(down.text(id)));
        after = down.buys->piecesHere(id).empty() ? 0 : std::uint32_t(std::min(size - 1, stopped + 2 * kProxyPiece) / kProxyPiece);
        int resumed = 0;
        for (const auto& [task, o] : watch.opens)
            if (!known.contains(task) && o.told) {
                ++resumed;
                QVERIFY2(o.from > 0, "the proxy fetched the file from its start again");
            }
        QVERIFY2(resumed > 0, "no fetch of the proxy resumed");
    } else {
        qWarning("the file was nearly here: a proxy that quits was not tested");
    }

    // -- a player seeks --
    if (!whole()) {
        const std::uint64_t at = size / kProxyPiece * 3 / 4 * kProxyPiece;
        timer.restart();
        const QByteArray mid = down.preview(id, at, 1 << 20, 180000);
        QCOMPARE(mid.size(), 1 << 20);
        QVERIFY(mid == down.fileBytes(id, at, 1 << 20));
        qInfo("seek to %s answered after %lld s", qPrintable(formatByteSize(at)), timer.elapsed() / 1000);
    }

    // -- the end: the whole file, or enough of it --
    const auto fullMb = static_cast<std::uint64_t>(std::max(env("EMULE_HOSTER_PROXY_FULL_MB").toInt(), 0));
    if (size <= (fullMb > 0 ? fullMb : 150) << 20)
        QVERIFY2(down.wait(id, 1800000, whole), qPrintable(down.text(id)));
    const auto info = down.join->proxyInfo(id);
    QVERIFY(info);
    QCOMPARE(info->proxies.size(), 1U);
    QVERIFY(info->spent > 0);
    QCOMPARE(info->disputes, 0);
    const auto held = whole() ? std::vector<std::uint32_t>{} : down.buys->piecesHere(id);
    const std::uint64_t got = whole() ? size : here();
    const std::uint64_t cost = watch.total();
    if (!whole())
        down.join->pause(id);
    QTest::qWait(1000);

    // -- the hoster's bytes --
    const auto login = proxy.join->loginFor(host);
    QVERIFY(login);
    const std::uint32_t last = whole() ? std::uint32_t((size - 1) / kProxyPiece) : *std::ranges::max_element(held);
    for (const std::uint32_t piece : std::set{0U, after, last}) {
        const std::uint64_t from = piece * kProxyPiece;
        const std::uint64_t len = std::min(kProxyPiece, size - from);
        QString why;
        const QByteArray want = direct(premium, *login, link, tmp.filePath(QStringLiteral("direct-%1").arg(piece)), from, len, &why);
        QVERIFY2(std::uint64_t(want.size()) == len, qPrintable(QStringLiteral("piece %1 not fetched to compare: %2").arg(piece).arg(why)));
        QVERIFY2(down.fileBytes(id, from, len) == want, qPrintable(QStringLiteral("piece %1 is not the hoster's").arg(piece)));
    }
    qInfo("%s here, %s from the hoster for it, pieces 0, %u and %u are the hoster's bytes", qPrintable(formatByteSize(got)),
          qPrintable(formatByteSize(cost)), after, last);
    down.down();
    proxy.down();
    hub.stop();
}

QByteArray tst_HosterProxyLive::direct(Ed3kResolver& r, const ResolverAccount& login, const QString& link, const QString& dir,
                                       std::uint64_t from, std::uint64_t len, QString* why)
{
    QDir().mkpath(dir);
    QFile part(QDir(dir).filePath(QStringLiteral("data.part")));
    if (!part.open(QIODevice::WriteOnly) || !part.resize(qint64(from))) {
        *why = part.errorString();
        return {};
    }
    part.close();
    bool enough = false;
    bool ended = false;
    QString path;
    Ed3kResolver::TaskId task = 0;
    QObject ctx;
    connect(&r, &Ed3kResolver::taskEvent, &ctx, [&](Ed3kResolver::TaskId t, const ResolverEvent& e) {
        if (t != task)
            return;
        if (!e.path.isEmpty())
            path = e.path;
        if (e.kind == ResolverEvent::Kind::Progress && e.from.value_or(from) <= from && e.bytes >= from + len)
            enough = true;
        // the last piece: the sparse front fails a checksum of the whole file at the end
        if (e.kind == ResolverEvent::Kind::Done || (e.kind == ResolverEvent::Kind::Failed && e.code == QLatin1StringView("hash")))
            enough = true;
        if (e.isFinal()) {
            ended = true;
            *why = e.code + u' ' + e.text;
        }
    });
    task = r.open(link, login, dir, from);
    r.setLimit(task, from + len + (768 << 10));
    QByteArray out;
    QDeadlineTimer until(180000);
    while (!until.hasExpired() && std::uint64_t(out.size()) < len && (!ended || enough)) {
        QTest::qWait(200);
        if (!enough)
            continue;
        // renamed at its end, or its write buffer not out yet
        for (const QString& name : {path, QDir(dir).filePath(QStringLiteral("data")), QDir(dir).filePath(QStringLiteral("data.part"))}) {
            QFile f(name);
            if (!name.isEmpty() && f.open(QIODevice::ReadOnly) && f.seek(qint64(from)))
                out = f.read(qint64(len));
            if (std::uint64_t(out.size()) == len)
                break;
        }
    }
    r.cancel(task);
    return out;
}

QTEST_GUILESS_MAIN(tst_HosterProxyLive)
#include "tst_HosterProxyLive.moc"
