/// @file tst_Ed2kLinkImporter.cpp
/// @brief Skip policy for eD2K link imports.
///
/// The clipboard watcher must never offer to download a file we already have — that is what
/// Source::Automatic covers. A file the user pasted or clicked is different: a completed or
/// cancelled download is a deliberate re-download request and must survive the filter.

#include "MockCore.h"
#include "app/IpcClient.h"
#include "prefs/Preferences.h"
#include "utils/Ed2kLinkImporter.h"
#include "utils/WebShareLink.h"

#include <QAbstractButton>
#include <QApplication>
#include <QFileOpenEvent>
#include <QMessageBox>
#include <QTimer>
#include <QUrl>
#include <QtTest>

using eMule::Ed2kLinkImporter;

using eMule::Ed2kLinkImporter;
using KnownType = eMule::SearchFile::KnownType;

class TestEd2kLinkImporter : public QObject {
    Q_OBJECT

private slots:
    void downloadRequestCarriesTheCategory();
    void shouldSkip_data();
    void shouldSkip();

    void shouldConfirm_data();
    void shouldConfirm();
    void skipAndConfirmAreNeverBothTrue();

    void skipReason_data();
    void skipReason();

    void skipMessage_data();
    void skipMessage();
    void skipMessageDistinguishesDownloading();

    void splitLinks_data();
    void splitLinks();
    void webLinkImportsAsItsLink();
    void webDlcLinkGoesToTheHosterContainerHandler();

    void configLinkIsRoutedNotInvalid();
    void malformedConfigLinkIsRedacted();

    void otherLinksGoToTheHandlerForManualImportsOnly();
    void bitTorrentMagnetsGoToTheTorrentHandler();
    void ed3kPassLinksGoToTheirHandlerNeverInvalid();
    void ed3kLinksGoToTheLinkHandlerNeverInvalid();
    void clipboardLinksAskOnce();
    void clickedEd3kFileLinksAskWhenKnown();
    void pastedEd3kFileLinksComeInOneCall();
    void searchRowMagnetsGoToTheTorrentHandler();
    void searchRowTorrentFilesGoToTheTorrentHandler();
    void searchRowWebLinksGoToTheHosterHandler();

    void linkKindsIn_data();
    void linkKindsIn();

    void linkFromFileOpenEvent_data();
    void linkFromFileOpenEvent();
};

void TestEd2kLinkImporter::shouldSkip_data()
{
    QTest::addColumn<int>("type");
    QTest::addColumn<int>("source");
    QTest::addColumn<bool>("expected");

    const int automatic = static_cast<int>(Ed2kLinkImporter::Source::Automatic);
    const int manual    = static_cast<int>(Ed2kLinkImporter::Source::Manual);

    // Having the file already makes re-adding pointless no matter who asked.
    QTest::newRow("shared/auto")        << int(KnownType::Shared)      << automatic << true;
    QTest::newRow("shared/manual")      << int(KnownType::Shared)      << manual    << true;
    QTest::newRow("downloading/auto")   << int(KnownType::Downloading) << automatic << true;
    QTest::newRow("downloading/manual") << int(KnownType::Downloading) << manual    << true;

    // Gone from the transfer list: silent for the clipboard, allowed by hand.
    QTest::newRow("downloaded/auto")    << int(KnownType::Downloaded)  << automatic << true;
    QTest::newRow("downloaded/manual")  << int(KnownType::Downloaded)  << manual    << false;
    QTest::newRow("cancelled/auto")     << int(KnownType::Cancelled)   << automatic << true;
    QTest::newRow("cancelled/manual")   << int(KnownType::Cancelled)   << manual    << false;

    // Never seen before — always downloadable.
    QTest::newRow("unknown/auto")       << int(KnownType::Unknown)     << automatic << false;
    QTest::newRow("unknown/manual")     << int(KnownType::Unknown)     << manual    << false;
    QTest::newRow("undetermined/auto")  << int(KnownType::NotDetermined) << automatic << false;
    QTest::newRow("undetermined/manual")<< int(KnownType::NotDetermined) << manual    << false;
}

void TestEd2kLinkImporter::shouldSkip()
{
    QFETCH(int, type);
    QFETCH(int, source);
    QFETCH(bool, expected);

    QCOMPARE(Ed2kLinkImporter::shouldSkip(static_cast<KnownType>(type),
                                          static_cast<Ed2kLinkImporter::Source>(source)),
             expected);
}

void TestEd2kLinkImporter::shouldConfirm_data()
{
    QTest::addColumn<int>("type");
    QTest::addColumn<int>("source");
    QTest::addColumn<bool>("expected");

    const int automatic = static_cast<int>(Ed2kLinkImporter::Source::Automatic);
    const int manual    = static_cast<int>(Ed2kLinkImporter::Source::Manual);

    // The one state that is a question rather than a yes or a no: gone from the
    // transfer list, so wanting it again is legitimate — but silently starting a
    // second copy of something already downloaded is not.
    QTest::newRow("downloaded/manual")  << int(KnownType::Downloaded)  << manual    << true;
    QTest::newRow("cancelled/manual")   << int(KnownType::Cancelled)   << manual    << true;

    // The clipboard watcher never asks; shouldSkip() has already dropped these.
    QTest::newRow("downloaded/auto")    << int(KnownType::Downloaded)  << automatic << false;
    QTest::newRow("cancelled/auto")     << int(KnownType::Cancelled)   << automatic << false;

    // Re-adding these can never do anything useful, so there is nothing to ask.
    QTest::newRow("shared/manual")      << int(KnownType::Shared)      << manual    << false;
    QTest::newRow("downloading/manual") << int(KnownType::Downloading) << manual    << false;

    QTest::newRow("unknown/manual")     << int(KnownType::Unknown)     << manual    << false;
    QTest::newRow("undetermined/manual")<< int(KnownType::NotDetermined) << manual  << false;
}

void TestEd2kLinkImporter::shouldConfirm()
{
    QFETCH(int, type);
    QFETCH(int, source);
    QFETCH(bool, expected);

    QCOMPARE(Ed2kLinkImporter::shouldConfirm(static_cast<KnownType>(type),
                                             static_cast<Ed2kLinkImporter::Source>(source)),
             expected);
}

void TestEd2kLinkImporter::skipAndConfirmAreNeverBothTrue()
{
    // The importer tests them in sequence, so a state claimed by both would be
    // counted as skipped *and* queued.
    for (const auto source : {Ed2kLinkImporter::Source::Automatic,
                              Ed2kLinkImporter::Source::Manual}) {
        for (int t = 0; t <= int(KnownType::Unknown); ++t) {
            const auto type = static_cast<KnownType>(t);
            QVERIFY(!(Ed2kLinkImporter::shouldSkip(type, source)
                      && Ed2kLinkImporter::shouldConfirm(type, source)));
        }
    }
}

void TestEd2kLinkImporter::skipReason_data()
{
    QTest::addColumn<int>("type");
    QTest::addColumn<bool>("hasReason");

    QTest::newRow("shared")       << int(KnownType::Shared)        << true;
    QTest::newRow("downloading")  << int(KnownType::Downloading)   << true;
    QTest::newRow("downloaded")   << int(KnownType::Downloaded)    << true;
    QTest::newRow("cancelled")    << int(KnownType::Cancelled)     << true;
    QTest::newRow("unknown")      << int(KnownType::Unknown)       << false;
    QTest::newRow("undetermined") << int(KnownType::NotDetermined) << false;
}

/// Every state that can be skipped must be able to explain itself — the reason goes into the
/// log line and the status bar, so a silent skip would leave the user guessing.
void TestEd2kLinkImporter::skipReason()
{
    QFETCH(int, type);
    QFETCH(bool, hasReason);

    QCOMPARE(!Ed2kLinkImporter::skipReason(static_cast<KnownType>(type)).isEmpty(), hasReason);
}

void TestEd2kLinkImporter::skipMessage_data()
{
    skipReason_data();  // same states, same expectation of having something to say
}

/// The message is what the user actually reads — in the log for every skip, and in the popup
/// when a single pasted link was dropped. It has to name the file, or "already have it" gives
/// no clue which one.
void TestEd2kLinkImporter::skipMessage()
{
    QFETCH(int, type);
    QFETCH(bool, hasReason);

    const QString message =
        Ed2kLinkImporter::skipMessage(static_cast<KnownType>(type), QStringLiteral("movie.avi"));

    QCOMPARE(!message.isEmpty(), hasReason);
    if (hasReason)
        QVERIFY(message.contains(QStringLiteral("movie.avi")));
}

/// "You already have it" and "you are already downloading it" are different situations; a
/// shared copy of the wording would tell the user the download is finished when it is not.
void TestEd2kLinkImporter::skipMessageDistinguishesDownloading()
{
    const QString name = QStringLiteral("movie.avi");
    QVERIFY(Ed2kLinkImporter::skipMessage(KnownType::Shared, name)
            != Ed2kLinkImporter::skipMessage(KnownType::Downloading, name));
}

void TestEd2kLinkImporter::splitLinks_data()
{
    QTest::addColumn<QString>("text");
    QTest::addColumn<QStringList>("expected");

    const QString a = QStringLiteral("ed2k://|file|a.avi|100|AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA|/");
    const QString b = QStringLiteral("ed2k://|file|b.avi|200|BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB|/");

    QTest::newRow("empty")     << QString()               << QStringList();
    QTest::newRow("blank")     << QStringLiteral("   \n") << QStringList();
    QTest::newRow("one")       << a                       << QStringList{a};
    QTest::newRow("two lines") << (a + QLatin1Char('\n') + b) << QStringList{a, b};

    // Windows clipboards keep the CR; it must not end up inside the link.
    QTest::newRow("crlf") << (a + QStringLiteral("\r\n") + b) << QStringList{a, b};

    // Copied out of a web page or a chat window: no newline between the links.
    QTest::newRow("same line")         << (a + QLatin1Char(' ') + b) << QStringList{a, b};
    QTest::newRow("same line, no gap") << (a + b)                    << QStringList{a, b};

    // File names may contain spaces, so the link must survive as one piece.
    const QString spaced =
        QStringLiteral("ed2k://|file|my movie.avi|100|AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA|/");
    QTest::newRow("spaces in name") << spaced << QStringList{spaced};

    // Junk still comes through so the caller can report it as an invalid link.
    QTest::newRow("not a link") << QStringLiteral("hello") << QStringList{QStringLiteral("hello")};

    // Leading prose is dropped, the link is not.
    QTest::newRow("prose before link")
        << (QStringLiteral("grab this: ") + a) << QStringList{a};
}

void TestEd2kLinkImporter::splitLinks()
{
    QFETCH(QString, text);
    QFETCH(QStringList, expected);

    QCOMPARE(Ed2kLinkImporter::splitLinks(text), expected);
}

// ---------------------------------------------------------------------------
// HTTP Cache configuration links
//
// The importer is the single funnel every paste, click and clipboard hit goes
// through, so this is where an ed2k://|httpcache| link has to stop being treated
// as an unparseable file link. With no IPC client there is nothing to send to,
// which is exactly what makes the routing decision observable on its own.
// ---------------------------------------------------------------------------

void TestEd2kLinkImporter::configLinkIsRoutedNotInvalid()
{
    const QString link = QStringLiteral(
        "ed2k://|httpcache|Cache|https://cache.example.com|1f4b9c02d7e35a68|k=default|/");

    Ed2kLinkImporter::Result result;
    Ed2kLinkImporter::importLinks(link, /*ipc=*/nullptr, /*parent=*/nullptr,
                                  Ed2kLinkImporter::Source::Manual,
                                  Ed2kLinkImporter::Prompt::Silent,
                                  [&result](const Ed2kLinkImporter::Result& r) { result = r; });

    QCOMPARE(result.httpCacheConfigs, 1);
    QCOMPARE(result.added, 0);          // it starts no download, so no tab switch
    QVERIFY(result.invalid.isEmpty());  // and it is not "a link that could not be parsed"
}

void TestEd2kLinkImporter::malformedConfigLinkIsRedacted()
{
    // %ZZ is not an escape, so this link is refused whole — and the refusal is
    // reported in a dialog and a log line, which is the one place a secret could
    // still leak out of a link that was never applied.
    const QString secret = QStringLiteral("1f4b9c02d7e35a68");
    const QString link =
        QStringLiteral("ed2k://|httpcache|Cache|https://cache.example.com|%1|k=a%ZZ|/").arg(secret);

    Ed2kLinkImporter::Result result;
    Ed2kLinkImporter::importLinks(link, nullptr, nullptr,
                                  Ed2kLinkImporter::Source::Manual,
                                  Ed2kLinkImporter::Prompt::Silent,
                                  [&result](const Ed2kLinkImporter::Result& r) { result = r; });

    QCOMPARE(result.httpCacheConfigs, 0);
    QCOMPARE(result.invalid.size(), 1);
    QVERIFY2(!result.invalid.first().contains(secret), qPrintable(result.invalid.first()));
    QVERIFY(result.invalid.first().contains(QStringLiteral("cache.example.com")));
}

// ---------------------------------------------------------------------------
// linkKindsIn — what a "Paste eD2K Links" action and the clipboard watcher see
//
// Both used to hardcode their own substring test, and both got it wrong: the
// Transfers action looked only for a file link, so an HTTP Cache configuration
// link left it greyed out, and the Servers action used startsWith(), so any text
// in front of a server link greyed that one out too.
// ---------------------------------------------------------------------------

// C58: MFC EmuleDlg.cpp:1259-1311 acts on these; here they were reported invalid.
void TestEd2kLinkImporter::otherLinksGoToTheHandlerForManualImportsOnly()
{
    const QString text = QStringLiteral(
        "ed2k://|serverlist|http://example.com/server.met|/\n"
        "ed2k://|nodeslist|http://example.com/nodes.dat|/\n"
        "ed2k://|search|some words|/\n"
        "ed2k://|server|192.0.2.7|4661|/|v6=[2001:db8::7]|/\n");

    const auto parsed = Ed2kLinkImporter::otherLinksIn(text);
    QCOMPARE(parsed.serverLists, QStringList{QStringLiteral("http://example.com/server.met")});
    QCOMPARE(parsed.nodesLists, QStringList{QStringLiteral("http://example.com/nodes.dat")});
    QCOMPARE(parsed.searches, QStringList{QStringLiteral("some words")});
    QCOMPARE(parsed.servers.size(), 1);
    QCOMPARE(parsed.servers.first().address, QStringLiteral("192.0.2.7"));
    QCOMPARE(parsed.servers.first().port, quint16{4661});
    QCOMPARE(parsed.servers.first().address6, QStringLiteral("2001:db8::7"));

    int calls = 0;
    Ed2kLinkImporter::OtherLinks seen;
    Ed2kLinkImporter::setOtherLinkHandler(
        [&](const Ed2kLinkImporter::OtherLinks& links, QWidget*) { ++calls; seen = links; });
    const auto reset = qScopeGuard([] { Ed2kLinkImporter::setOtherLinkHandler({}); });

    Ed2kLinkImporter::Result result;
    const auto keep = [&result](const Ed2kLinkImporter::Result& r) { result = r; };

    Ed2kLinkImporter::importLinks(text, nullptr, nullptr, Ed2kLinkImporter::Source::Manual,
                                  Ed2kLinkImporter::Prompt::Silent, keep);
    QCOMPARE(calls, 1);
    QCOMPARE(seen.count(), 4);
    QCOMPARE(result.otherLinks, 4);
    QVERIFY2(result.invalid.isEmpty(), qPrintable(result.invalid.join(u' ')));

    // The clipboard watcher: neither acted on nor called invalid.
    result = {};
    Ed2kLinkImporter::importLinks(text, nullptr, nullptr, Ed2kLinkImporter::Source::Automatic,
                                  Ed2kLinkImporter::Prompt::Ask, keep);
    QCOMPARE(calls, 1);
    QCOMPARE(result.otherLinks, 0);
    QVERIFY(result.invalid.isEmpty());
}

void TestEd2kLinkImporter::bitTorrentMagnetsGoToTheTorrentHandler()
{
    // a paste mixing an eD2K magnet, a BitTorrent magnet and a hybrid one
    const QString bt = QStringLiteral(
        "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&dn=Ubuntu");
    const QString hybrid = QStringLiteral(
        "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567"
        "&xt=urn:ed2k:31D6CFE0D16AE931B73C59D7E0C089C0&dn=a.iso&xl=10");
    const QString text = QStringLiteral(
        "magnet:?xt=urn:ed2k:31D6CFE0D16AE931B73C59D7E0C089C0&dn=b.iso&xl=10\n")
        + bt + QLatin1Char('\n') + hybrid;

    QStringList seen;
    Ed2kLinkImporter::setTorrentLinkHandler(
        [&seen](const QStringList& magnets, QWidget*) { seen += magnets; });
    const auto reset = qScopeGuard([] { Ed2kLinkImporter::setTorrentLinkHandler({}); });

    Ed2kLinkImporter::Result result;
    const auto keep = [&result](const Ed2kLinkImporter::Result& r) { result = r; };
    Ed2kLinkImporter::importLinks(text, nullptr, nullptr, Ed2kLinkImporter::Source::Manual,
                                  Ed2kLinkImporter::Prompt::Silent, keep);
    QCOMPARE(seen, QStringList{bt});   // the hybrid one stays eD2K
    QCOMPARE(result.torrentLinks, 1);
    QVERIFY2(result.invalid.isEmpty(), qPrintable(result.invalid.join(u' ')));

    // the clipboard watcher neither hands them over nor calls them invalid
    seen.clear();
    result = {};
    Ed2kLinkImporter::importLinks(bt, nullptr, nullptr, Ed2kLinkImporter::Source::Automatic,
                                  Ed2kLinkImporter::Prompt::Ask, keep);
    QVERIFY(seen.isEmpty());
    QCOMPARE(result.torrentLinks, 0);
    QVERIFY(result.invalid.isEmpty());

    // no handler (built without BitTorrent): a manual paste reports them invalid
    Ed2kLinkImporter::setTorrentLinkHandler({});
    result = {};
    Ed2kLinkImporter::importLinks(bt, nullptr, nullptr, Ed2kLinkImporter::Source::Manual,
                                  Ed2kLinkImporter::Prompt::Silent, keep);
    QCOMPARE(result.torrentLinks, 0);
    QCOMPARE(result.invalid, QStringList{bt});
}

// subscription.md §9.3 (batch 14): a pass link is a credential: handed over when pasted by hand,
// dropped by the clipboard watcher (a voucher meant for someone else), never in `invalid`
void TestEd2kLinkImporter::ed3kPassLinksGoToTheirHandlerNeverInvalid()
{
    const QString pass = QStringLiteral("ed3k:pass?p=abcdef&k=secretsecret");
    QStringList seen;
    Ed2kLinkImporter::setEd3kPassLinkHandler([&seen](const QStringList& links, QWidget*) { seen += links; });
    const auto reset = qScopeGuard([] { Ed2kLinkImporter::setEd3kPassLinkHandler({}); });
    Ed2kLinkImporter::Result result;
    const auto keep = [&result](const Ed2kLinkImporter::Result& r) { result = r; };
    Ed2kLinkImporter::importLinks(pass, nullptr, nullptr, Ed2kLinkImporter::Source::Manual, Ed2kLinkImporter::Prompt::Silent, keep);
    QCOMPARE(seen, QStringList{pass});
    QCOMPARE(result.ed3kPassLinks, 1);
    QVERIFY(result.invalid.isEmpty());
    seen.clear();
    result = {};
    Ed2kLinkImporter::importLinks(pass, nullptr, nullptr, Ed2kLinkImporter::Source::Automatic, Ed2kLinkImporter::Prompt::Ask, keep);
    QVERIFY(seen.isEmpty());
    QCOMPARE(result.ed3kPassLinks, 0);
    QVERIFY(result.invalid.isEmpty());
}

// batch 15: the other ed3k links pasted by hand go to the link handler (manual
// only); without one they are invalid, redacted (s, k, p, a cache key)
void TestEd2kLinkImporter::ed3kLinksGoToTheLinkHandlerNeverInvalid()
{
    const QString secret = QStringLiteral("q7secretq7secretq7");
    const QStringList links{QStringLiteral("ed3k:friend?key=abc&s=%1").arg(secret), QStringLiteral("ed3k:node?id=00112233&ep=1.2.3.4:5662"),
                            QStringLiteral("ed3k:cache?url=https%3A%2F%2Fc.example&key=%1").arg(secret),
                            QStringLiteral("ED3K:set?key=abc&id=x")};
    const QString text = links.join(QLatin1Char('\n'));
    QStringList seen;
    Ed2kLinkImporter::setEd3kLinkHandler([&seen](const QStringList& l, QWidget*, Ed2kLinkImporter::Source) { seen << l; });
    Ed2kLinkImporter::Result result;
    const auto keep = [&result](const Ed2kLinkImporter::Result& r) { result = r; };
    Ed2kLinkImporter::importLinks(text, nullptr, nullptr, Ed2kLinkImporter::Source::Manual, Ed2kLinkImporter::Prompt::Silent, keep);
    QCOMPARE(seen, links);
    QCOMPARE(result.ed3kLinks, 4);
    QVERIFY(result.invalid.isEmpty());
    // the clipboard watcher: nothing
    seen.clear();
    result = {};
    Ed2kLinkImporter::importLinks(text, nullptr, nullptr, Ed2kLinkImporter::Source::Automatic, Ed2kLinkImporter::Prompt::Ask, keep);
    QVERIFY(seen.isEmpty());
    QCOMPARE(result.ed3kLinks, 0);
    QVERIFY(result.invalid.isEmpty());
    // ... but its plain file links (no bt=), also inside other text
    const QString file = QStringLiteral("ed3k:file?b3=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff&sz=5&dn=a%20b.txt");
    const QString torrent = QStringLiteral("ed3k:file?b3=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"
                                           "&bt=0011223344556677889900112233445566778899");
    QVERIFY(Ed2kLinkImporter::hasEd3kClipboardFileLink(QStringLiteral("get it: %1 now").arg(file)));
    QVERIFY(!Ed2kLinkImporter::hasEd3kClipboardFileLink(torrent));
    QVERIFY(!Ed2kLinkImporter::hasEd3kClipboardFileLink(text));
    // (asked for in one box: clipboardLinksAskOnce); without a core nothing is handed over
    Ed2kLinkImporter::importLinks(QStringLiteral("%1\nget it: %2 now\n%3").arg(text, file, torrent), nullptr, nullptr,
                                  Ed2kLinkImporter::Source::Automatic, Ed2kLinkImporter::Prompt::Ask, keep);
    QVERIFY(seen.isEmpty());
    QCOMPARE(result.ed3kLinks, 0);
    QVERIFY(result.invalid.isEmpty());
    // GetKnownTypes key: root hex (+ ":md4" with ed2k=); padding and upper case read too
    const QString root = QStringLiteral("00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff");
    const QString b3 = QStringLiteral("aaisem2ekvthpcezvk54zxpo74abcirtirkwm54itgvlxtg5537q");
    QCOMPARE(Ed2kLinkImporter::ed3kKnownKey(QStringLiteral("ed3k:file?b3=%1&sz=5").arg(b3)), root);
    QCOMPARE(Ed2kLinkImporter::ed3kKnownKey(QStringLiteral("ed3k:file?sz=5&b3=%1====&ed2k=0123456789ABCDEF0123456789ABCDEF")
                                                .arg(b3.toUpper())),
             root + QStringLiteral(":0123456789abcdef0123456789abcdef"));
    QCOMPARE(Ed2kLinkImporter::ed3kKnownKey(QStringLiteral("ed3k:file?b3=%1&ed2k=xyz").arg(b3)), root);   // bad ed2k= ignored
    QVERIFY(Ed2kLinkImporter::ed3kKnownKey(file).isEmpty());                                              // b3 in hex: no key
    QVERIFY(Ed2kLinkImporter::ed3kKnownKey(QStringLiteral("ed3k:file?sz=5")).isEmpty());
    // no handler: invalid, and no secret in the list (logged and shown)
    Ed2kLinkImporter::setEd3kLinkHandler({});
    result = {};
    Ed2kLinkImporter::importLinks(text, nullptr, nullptr, Ed2kLinkImporter::Source::Manual, Ed2kLinkImporter::Prompt::Silent, keep);
    QCOMPARE(result.invalid.size(), 4);
    for (const QString& bad : result.invalid)
        QVERIFY2(!bad.contains(secret), qPrintable(bad));
    // "Paste eD2K Links" is enabled for ed3k text
    QVERIFY(Ed2kLinkImporter::linkKindsIn(text).testFlag(Ed2kLinkImporter::LinkKind::Ed3k));
    QVERIFY(!Ed2kLinkImporter::linkKindsIn(QStringLiteral("ed2k://|server|1.2.3.4|4661|/")).testFlag(Ed2kLinkImporter::LinkKind::Ed3k));
}

// several eD2K and ed3k file links on the clipboard: one known-file check, one box naming the
// new files only
void TestEd2kLinkImporter::clipboardLinksAskOnce()
{
    using namespace eMule;
    using Ipc::IpcMessage;
    using Ipc::IpcMsgType;
    QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs);   // a native alert has no widget to answer
    const QString b3 = QStringLiteral("aisem2ekvthpcezvk54zxpo74abcirtirkwm54itgvlxtg5537q");
    const auto ed3k = [&b3](QChar first, const QString& name) {
        return QStringLiteral("ed3k:file?b3=%1%2&sz=5&dn=%3").arg(first).arg(b3, name);
    };
    const auto ed2k = [](const QString& name, QChar digit) {
        return QStringLiteral("ed2k://|file|%1|5|%2|/").arg(name, QString(32, digit));
    };
    const QString one = ed3k(u'a', QStringLiteral("one.bin"));
    const QString two = ed3k(u'b', QStringLiteral("two.bin"));
    const QString have = ed3k(u'c', QStringLiteral("have.bin"));
    const QString movie = QStringLiteral("magnet:?xt=urn:btih:%1&dn=movie").arg(QString(40, u'a'));
    const QString gone = QStringLiteral("magnet:?xt=urn:btih:%1&dn=gone").arg(QString(32, u'A'));   // base32
    const QString text = QStringList{ed2k(QStringLiteral("old.bin"), u'1'), ed2k(QStringLiteral("mule.bin"), u'2'),
                                     one, two, have, one,
                                     // two magnets on one line, inside other text
                                     QStringLiteral("see %1 and %2").arg(movie, gone)}.join(u'\n');

    testing::MockCore core;
    QStringList keys;
    core.onRequest = [&core, &keys](const IpcMessage& msg) {
        if (msg.type() != IpcMsgType::GetKnownTypes) {
            core.reply(msg);
            return;
        }
        QCborArray types;
        keys.clear();
        for (const auto& k : msg.fieldArray(0))
            keys << k.toString();
        for (qsizetype i = 0; i < keys.size(); ++i)
            types.append(static_cast<int>(i == 0 || i == 4 || i == 6 ? KnownType::Downloaded : KnownType::Unknown));
        core.reply(msg, types);
    };
    QVERIFY(core.listen());
    IpcClient ipc;
    ipc.connectToDaemon(QStringLiteral("127.0.0.1"), core.port());
    QTRY_VERIFY(ipc.isConnected());

    QList<QStringList> calls;
    Ed2kLinkImporter::setEd3kLinkHandler([&calls](const QStringList& l, QWidget*, Ed2kLinkImporter::Source) { calls << l; });
    QList<QStringList> torrentCalls;
    Ed2kLinkImporter::setTorrentLinkHandler([&torrentCalls](const QStringList& l, QWidget*) { torrentCalls << l; });
    const bool btWas = thePrefs.btEnabled();
    thePrefs.setBtEnabled(true);
    const auto reset = qScopeGuard([btWas] {
        Ed2kLinkImporter::setEd3kLinkHandler({});
        Ed2kLinkImporter::setTorrentLinkHandler({});
        thePrefs.setBtEnabled(btWas);
    });

    for (const auto answer : {QMessageBox::No, QMessageBox::Yes}) {
        calls.clear();
        torrentCalls.clear();
        QStringList boxes;
        QTimer closer;
        connect(&closer, &QTimer::timeout, this, [&boxes, answer] {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                boxes << box->text();
                box->button(answer)->click();
            }
        });
        closer.start(20);
        bool finished = false;
        Ed2kLinkImporter::Result result;
        Ed2kLinkImporter::importLinks(text, &ipc, nullptr, Ed2kLinkImporter::Source::Automatic, Ed2kLinkImporter::Prompt::Ask,
                                      [&](const Ed2kLinkImporter::Result& r) { result = r; finished = true; });
        QTRY_VERIFY(finished);
        QCOMPARE(boxes.size(), 1);
        QVERIFY2(boxes.first().endsWith(QStringLiteral("\n\nmule.bin\none.bin\ntwo.bin\nmovie")), qPrintable(boxes.first()));
        QCOMPARE(result.skipped, 3);
        const bool yes = answer == QMessageBox::Yes;
        QCOMPARE(result.added, yes ? 1 : 0);
        QCOMPARE(result.ed3kLinks, yes ? 2 : 0);
        QCOMPARE(calls, (yes ? QList<QStringList>{{one, two}} : QList<QStringList>{}));
        QCOMPARE(result.torrentLinks, yes ? 1 : 0);
        QCOMPARE(torrentCalls, (yes ? QList<QStringList>{QStringList{movie}} : QList<QStringList>{}));
        QCOMPARE(keys.size(), 7);
        QCOMPARE(keys.at(5), QStringLiteral("bt:v1:") + QString(40, u'A'));
        QCOMPARE(keys.at(6), QStringLiteral("bt:v1:") + QString(40, u'0'));
    }
    QCOMPARE(core.count(IpcMsgType::GetKnownTypes), 2);
    QTRY_COMPARE(core.count(IpcMsgType::DownloadSearchFile), 1);   // the rest is the handlers'

    // BitTorrent off: the watcher leaves magnets alone, no lookup
    thePrefs.setBtEnabled(false);
    bool finished = false;
    Ed2kLinkImporter::importLinks(movie, &ipc, nullptr, Ed2kLinkImporter::Source::Automatic, Ed2kLinkImporter::Prompt::Ask,
                                  [&](const Ed2kLinkImporter::Result& r) { finished = r.torrentLinks == 0; });
    QVERIFY(finished);
    QCOMPARE(core.count(IpcMsgType::GetKnownTypes), 2);
}

// clicked or pasted ed3k:file links: shared ones dropped, cancelled ones asked about, also
// with "add clicked links without asking" on
void TestEd2kLinkImporter::clickedEd3kFileLinksAskWhenKnown()
{
    using namespace eMule;
    using Ipc::IpcMessage;
    QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    const auto link = [](QChar first, const QString& name) {
        return QStringLiteral("ed3k:file?b3=%1qisem2ekvthpcezvk54zxpo74abcirtirkwm54itgvlxtg5537q&sz=5&dn=%2").arg(first).arg(name);
    };
    const QString fresh = link(u'a', QStringLiteral("fresh.bin"));
    const QString cancelled = link(u'b', QStringLiteral("cancelled.bin"));
    const QString shared = link(u'c', QStringLiteral("shared.bin"));

    testing::MockCore core;
    core.onRequest = [&core](const IpcMessage& msg) {
        QCborArray types;
        for (const auto& k : msg.fieldArray(0)) {
            // base32 'a', 'b', 'c' first: root byte 0x04, 0x0c, 0x14
            const QString key = k.toString();
            types.append(static_cast<int>(key.startsWith(QStringLiteral("0c")) ? KnownType::Cancelled
                                          : key.startsWith(QStringLiteral("14")) ? KnownType::Shared
                                                                                 : KnownType::Unknown));
        }
        core.reply(msg, types);
    };
    QVERIFY(core.listen());
    IpcClient ipc;
    ipc.connectToDaemon(QStringLiteral("127.0.0.1"), core.port());
    QTRY_VERIFY(ipc.isConnected());

    QStringList boxes;
    auto answer = QMessageBox::No;
    QTimer closer;
    connect(&closer, &QTimer::timeout, this, [&] {
        if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
            boxes << box->text();
            box->button(answer)->click();
        }
    });
    closer.start(20);
    QStringList added;
    const auto take = [&added](const QStringList& l) { added << l; };

    // no confirmation wanted: the cancelled one is asked about all the same
    Ed2kLinkImporter::checkEd3kFileLinks({fresh, cancelled, shared}, &ipc, nullptr, Ed2kLinkImporter::Prompt::Silent, take);
    QTRY_COMPARE(added, QStringList{fresh});
    QCOMPARE(boxes.size(), 1);
    QVERIFY2(boxes.first().contains(QStringLiteral("cancelled.bin (")), qPrintable(boxes.first()));
    QVERIFY(!boxes.first().contains(QStringLiteral("fresh.bin")));

    added.clear();
    boxes.clear();
    answer = QMessageBox::Yes;
    Ed2kLinkImporter::checkEd3kFileLinks({cancelled}, &ipc, nullptr, Ed2kLinkImporter::Prompt::Ask, take);
    QTRY_COMPARE(added, QStringList{cancelled});
    QCOMPARE(boxes.size(), 1);   // one box for both questions
}

// pasted by hand: the file links together (the handler asks once), other ed3k links on their own
void TestEd2kLinkImporter::pastedEd3kFileLinksComeInOneCall()
{
    const QString a = QStringLiteral("ed3k:file?b3=aa&dn=a");
    const QString b = QStringLiteral("ed3k:file?b3=bb&dn=b");
    const QString node = QStringLiteral("ed3k:node?id=00112233&ep=1.2.3.4:5662");
    QList<QStringList> calls;
    Ed2kLinkImporter::setEd3kLinkHandler([&calls](const QStringList& l, QWidget*, Ed2kLinkImporter::Source) { calls << l; });
    const auto reset = qScopeGuard([] { Ed2kLinkImporter::setEd3kLinkHandler({}); });
    Ed2kLinkImporter::importLinks(QStringList{a, node, b}.join(u'\n'), nullptr, nullptr, Ed2kLinkImporter::Source::Manual,
                                  Ed2kLinkImporter::Prompt::Silent);
    QCOMPARE(calls, (QList<QStringList>{{node}, {a, b}}));
}

// magnet-only search rows: sendTorrentLinks reuses the paste handler, false without one
void TestEd2kLinkImporter::searchRowMagnetsGoToTheTorrentHandler()
{
    const QStringList magnets{QStringLiteral(
        "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&dn=Ubuntu")};

    Ed2kLinkImporter::setTorrentLinkHandler({});
    QVERIFY(!Ed2kLinkImporter::sendTorrentLinks(magnets, nullptr));   // caller copies instead

    QStringList seen;
    Ed2kLinkImporter::setTorrentLinkHandler(
        [&seen](const QStringList& m, QWidget*) { seen += m; });
    const auto reset = qScopeGuard([] { Ed2kLinkImporter::setTorrentLinkHandler({}); });
    QVERIFY(!Ed2kLinkImporter::sendTorrentLinks({}, nullptr));         // nothing to hand over
    QVERIFY(seen.isEmpty());
    QVERIFY(Ed2kLinkImporter::sendTorrentLinks(magnets, nullptr));
    QCOMPARE(seen, magnets);
}

void TestEd2kLinkImporter::searchRowTorrentFilesGoToTheTorrentHandler()
{
    const QByteArray data("d4:infod4:name6:Ubuntuee");

    Ed2kLinkImporter::setTorrentFileHandler({});
    Ed2kLinkImporter::setTorrentLinkHandler([](const QStringList&, QWidget*) {});
    QVERIFY(!Ed2kLinkImporter::torrentsReady());                      // caller saves instead
    QVERIFY(!Ed2kLinkImporter::sendTorrentFile(QStringLiteral("u.torrent"), data, nullptr));

    QString seenName;
    QByteArray seenData;
    Ed2kLinkImporter::setTorrentFileHandler(
        [&](const QString& name, const QByteArray& bytes, const QList<int>&, QWidget*) {
            seenName = name;
            seenData = bytes;
        });
    const auto reset = qScopeGuard([] {
        Ed2kLinkImporter::setTorrentFileHandler({});
        Ed2kLinkImporter::setTorrentLinkHandler({});
        Ed2kLinkImporter::setTorrentsReady({});
    });
    QVERIFY(Ed2kLinkImporter::torrentsReady());
    bool engineOn = false;                                            // BitTorrent off in Options
    Ed2kLinkImporter::setTorrentsReady([&engineOn] { return engineOn; });
    QVERIFY(!Ed2kLinkImporter::torrentsReady());
    engineOn = true;
    QVERIFY(Ed2kLinkImporter::torrentsReady());
    QVERIFY(!Ed2kLinkImporter::sendTorrentFile(QStringLiteral("u.torrent"), {}, nullptr));   // empty
    QVERIFY(seenName.isEmpty());
    QVERIFY(Ed2kLinkImporter::sendTorrentFile(QStringLiteral("u.torrent"), data, nullptr));
    QCOMPARE(seenName, QStringLiteral("u.torrent"));
    QCOMPARE(seenData, data);
}

void TestEd2kLinkImporter::searchRowWebLinksGoToTheHosterHandler()
{
    // one file with two mirrors, one with one
    const QList<QStringList> urls{{QStringLiteral("https://host.example/f/1"), QStringLiteral("https://mirror.example/f/1")},
                                  {QStringLiteral("https://host.example/f/2")}};

    Ed2kLinkImporter::setHosterLinkHandler({}, {});                   // built without the hoster
    QVERIFY(!Ed2kLinkImporter::hosterReady());
    QVERIFY(!Ed2kLinkImporter::sendHosterLinks(urls, nullptr));

    QList<QStringList> seen;
    bool enabled = false;                                             // ed3kHosterEnabled off
    QString package;
    Ed2kLinkImporter::setHosterLinkHandler([&seen, &package](const QList<QStringList>& u, const QString& p,
                                                              QWidget*) { seen += u; package = p; },
                                           [&enabled] { return enabled; });
    const auto reset = qScopeGuard([] { Ed2kLinkImporter::setHosterLinkHandler({}, {}); });
    QVERIFY(!Ed2kLinkImporter::hosterReady());
    QVERIFY(!Ed2kLinkImporter::sendHosterLinks(urls, nullptr));
    QVERIFY(seen.isEmpty());

    enabled = true;
    QVERIFY(Ed2kLinkImporter::hosterReady());
    QVERIFY(!Ed2kLinkImporter::sendHosterLinks({}, nullptr));         // nothing to hand over
    QVERIFY(Ed2kLinkImporter::sendHosterLinks(urls, nullptr, QStringLiteral("Pack")));
    QCOMPARE(seen, urls);
    QCOMPARE(package, QStringLiteral("Pack"));
}

void TestEd2kLinkImporter::linkKindsIn_data()
{
    QTest::addColumn<QString>("text");
    QTest::addColumn<int>("expected");

    const int none  = 0;
    const int file  = static_cast<int>(Ed2kLinkImporter::LinkKind::File);
    const int cache = static_cast<int>(Ed2kLinkImporter::LinkKind::HttpCache);
    const int srv   = static_cast<int>(Ed2kLinkImporter::LinkKind::Server);

    const QString fileLink = QStringLiteral(
        "ed2k://|file|Name.rar|4960062|95818F7E4E4E0C1D1E2A3B4C5D6E7F80|/");
    const QString cacheLink = QStringLiteral(
        "ed2k://|httpcache|HTTP%20Cache%20upload%20config|http://danielmac.local:8080"
        "|9932a62be8ffb62e3d6da8e923e6163dc3a05391a943168c|k=default|/");
    const QString serverLink = QStringLiteral("ed2k://|server|1.2.3.4|4661|/");

    QTest::newRow("empty")       << QString()                       << none;
    QTest::newRow("prose")       << QStringLiteral("no links here") << none;

    QTest::newRow("file")        << fileLink   << file;
    QTest::newRow("httpcache")   << cacheLink  << cache;
    QTest::newRow("server")      << serverLink << srv;

    // Case is not part of the type token.
    QTest::newRow("uppercase")   << cacheLink.toUpper() << cache;

    // The clipboard is rarely just a link.
    QTest::newRow("server after prose")
        << QStringLiteral("Add this: %1").arg(serverLink) << srv;
    QTest::newRow("file on second line")
        << QStringLiteral("here you go\n%1").arg(fileLink) << file;

    QTest::newRow("file and config")
        << QStringLiteral("%1\n%2").arg(fileLink, cacheLink) << (file | cache);

    // serverlist is a different link with a different handler — the trailing '|'
    // in the needle is what keeps it out of Server.
    const int other = int(Ed2kLinkImporter::LinkKind::Other);
    QTest::newRow("serverlist is not a server")
        << QStringLiteral("ed2k://|serverlist|http://example.com/server.met|/") << other;
    QTest::newRow("nodeslist")
        << QStringLiteral("ed2k://|nodeslist|http://example.com/nodes.dat|/") << other;
    QTest::newRow("search")
        << QStringLiteral("ed2k://|search|foo|/") << other;
}

void TestEd2kLinkImporter::linkKindsIn()
{
    QFETCH(QString, text);
    QFETCH(int, expected);

    QCOMPARE(static_cast<int>(Ed2kLinkImporter::linkKindsIn(text).toInt()), expected);
}

// ---------------------------------------------------------------------------
// linkFromFileOpenEvent - the macOS Apple Event route
//
// A browser or Finder click on an ed2k:// link reaches the application as a
// QEvent::FileOpen. The Cocoa plugin only wraps the string in a QUrl if it parses,
// and an eD2K link never does - '|' is not a legal host character - so Qt takes its
// fallback and the link ends up in file(), not url(). Reading url().toString() was
// what made the whole macOS route silently do nothing for every link type.
//
// Every case here builds the event exactly the way Qt does on that fallback path:
// handleFileOpenEvent(QString) -> FileOpenEvent(QUrl::fromLocalFile(s)) ->
// QFileOpenEvent(url). If that round trip ever stops preserving the link these fail
// here, rather than the feature failing in the field.
// ---------------------------------------------------------------------------

void TestEd2kLinkImporter::linkFromFileOpenEvent_data()
{
    QTest::addColumn<QString>("delivered");   // what macOS handed to Qt
    QTest::addColumn<QString>("expected");

    const QString fileLink = QStringLiteral(
        "ed2k://|file|Name.rar|4960062|95818F7E4E4E0C1D1E2A3B4C5D6E7F80|/");
    QTest::newRow("file") << fileLink << fileLink;

    // A name carrying both a percent escape and an escaped pipe: the link must come
    // back byte for byte, because parseED2KLink() splits on '|' before decoding and
    // a single stray decode would re-split it into the wrong number of fields.
    const QString escapedName = QStringLiteral(
        "ed2k://|file|Some%20Name%7Cwith%20bar.rar|4960062"
        "|95818F7E4E4E0C1D1E2A3B4C5D6E7F80|h=4XEIHTHRC2SIQD5IEFXHRC2SIQD5I|/");
    QTest::newRow("escaped name") << escapedName << escapedName;

    // The credential in a configuration link has to survive intact, or the server
    // rejects the upload key with no clue as to why.
    const QString cacheLink = QStringLiteral(
        "ed2k://|httpcache|HTTP%20Cache%20upload%20config|https://cache.example.com"
        "|9932a62be8ffb62e3d6da8e923e6163dc3a05391a943168c|k=default|/");
    QTest::newRow("httpcache") << cacheLink << cacheLink;

    const QString serverLink = QStringLiteral("ed2k://|server|1.2.3.4|4661|/");
    QTest::newRow("server") << serverLink << serverLink;

    // Case is not part of the scheme test.
    QTest::newRow("uppercase scheme")
        << QStringLiteral("ED2K://|file|A|1|95818F7E4E4E0C1D1E2A3B4C5D6E7F80|/")
        << QStringLiteral("ED2K://|file|A|1|95818F7E4E4E0C1D1E2A3B4C5D6E7F80|/");

    // A dropped file must not be mistaken for a link: the importer would report it as
    // invalid, and the event has to stay available to whatever else may want it.
    QTest::newRow("plain path")  << QStringLiteral("/Users/x/movie.emulecollection") << QString();
    QTest::newRow("http url")    << QStringLiteral("https://example.com/x")          << QString();
    QTest::newRow("empty")       << QString()                                        << QString();
}

void TestEd2kLinkImporter::linkFromFileOpenEvent()
{
    QFETCH(QString, delivered);
    QFETCH(QString, expected);

    // What Qt's cocoa plugin produces for a string that does not parse as a URL.
    if (!delivered.isEmpty()) {
        const QFileOpenEvent fallback(QUrl::fromLocalFile(delivered));
        QCOMPARE(Ed2kLinkImporter::linkFromFileOpenEvent(fallback), expected);
    }

    // And for one that does - magnet: has no authority, so it survives as a real QUrl
    // and has to be read out of url() instead. Same function, other accessor.
    const QUrl magnet(QStringLiteral("magnet:?xt=urn:ed2k:95818F7E4E4E0C1D1E2A3B4C5D6E7F80"));
    QVERIFY(magnet.isValid());
    const QFileOpenEvent parsed(magnet);
    QCOMPARE(Ed2kLinkImporter::linkFromFileOpenEvent(parsed), magnet.toString());
}

// MFC CDirectDownloadDlg passes its category tab to AddFileLinkToDownload
// (DirectDownloadDlg.cpp:98). The paste dialog had no category at all.
void TestEd2kLinkImporter::downloadRequestCarriesTheCategory()
{
    const eMule::Ipc::IpcMessage msg = Ed2kLinkImporter::downloadRequest(
        QStringLiteral("00112233445566778899AABBCCDDEEFF"), QStringLiteral("file.avi"), 1234,
        QStringLiteral("ed2k://|file|file.avi|1234|00112233445566778899AABBCCDDEEFF|/"), 3);
    QCOMPARE(msg.type(), eMule::Ipc::IpcMsgType::DownloadSearchFile);
    QCOMPARE(msg.fieldString(1), QStringLiteral("file.avi"));
    QCOMPARE(msg.fieldInt(2), 1234);
    QVERIFY(msg.fieldString(3).startsWith(QStringLiteral("ed2k://")));
    QCOMPARE(msg.fieldInt(4), 3);

    // 0 is "nobody chose": the daemon's auto-categories still decide
    QCOMPARE(Ed2kLinkImporter::downloadRequest({}, {}, 0, {}, 0).fieldInt(4), 0);
}

QTEST_MAIN(TestEd2kLinkImporter)
// A pasted emule-qt.org/open/#… link imports as the link it carries
void TestEd2kLinkImporter::webLinkImportsAsItsLink()
{
    const QString link = QStringLiteral("ed2k://|file|a%20b.iso|1000|0123456789ABCDEF0123456789ABCDEF|/");
    const QString web = eMule::WebShareLink::wrap(link);
    QVERIFY(Ed2kLinkImporter::linkKindsIn(web).testFlag(Ed2kLinkImporter::LinkKind::File));
    QCOMPARE(Ed2kLinkImporter::splitLinks(QStringLiteral("look: ") + web), QStringList{link});
    const QString magnet = QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&dn=a%20b");
    QCOMPARE(Ed2kLinkImporter::splitLinks(eMule::WebShareLink::wrap(magnet)), QStringList{magnet});
}

// /open/#dlc: pasted by hand opens in the Hoster tab; hosters off: invalid, never the raw container
void TestEd2kLinkImporter::webDlcLinkGoesToTheHosterContainerHandler()
{
    const QByteArray dlc = QByteArray(96, 'd').toBase64() + QByteArray(64, 'k').toBase64();
    const QString web = eMule::WebShareLink::wrapDlc(dlc);
    QVERIFY(!web.isEmpty());

    bool on = true;
    QList<QByteArray> seen;
    Ed2kLinkImporter::setHosterLinkHandler([](const QList<QStringList>&, const QString&, QWidget*) {},
                                           [&on] { return on; });
    Ed2kLinkImporter::setHosterContainerHandler(
        [&seen](const QString& name, const QByteArray& data, QWidget*) {
            QCOMPARE(name, QStringLiteral("links.dlc"));
            seen << data;
        });
    const auto reset = qScopeGuard([] {
        Ed2kLinkImporter::setHosterLinkHandler({}, {});
        Ed2kLinkImporter::setHosterContainerHandler({});
    });

    Ed2kLinkImporter::Result result;
    const auto keep = [&result](const Ed2kLinkImporter::Result& r) { result = r; };
    Ed2kLinkImporter::importLinks(QStringLiteral("get this: ") + web, nullptr, nullptr, Ed2kLinkImporter::Source::Manual,
                                  Ed2kLinkImporter::Prompt::Silent, keep);
    QCOMPARE(seen, QList<QByteArray>{dlc});
    QCOMPARE(result.hosterContainers, 1);
    QVERIFY2(result.invalid.isEmpty(), qPrintable(result.invalid.join(u' ')));

    // the clipboard watcher leaves it alone
    seen.clear();
    result = {};
    Ed2kLinkImporter::importLinks(web, nullptr, nullptr, Ed2kLinkImporter::Source::Automatic,
                                  Ed2kLinkImporter::Prompt::Ask, keep);
    QVERIFY(seen.isEmpty());
    QVERIFY(result.invalid.isEmpty());

    // hoster downloads off: invalid, shortened
    on = false;
    result = {};
    Ed2kLinkImporter::importLinks(web, nullptr, nullptr, Ed2kLinkImporter::Source::Manual,
                                  Ed2kLinkImporter::Prompt::Silent, keep);
    QVERIFY(seen.isEmpty());
    QCOMPARE(result.hosterContainers, 0);
    QCOMPARE(result.invalid, QStringList{QStringLiteral("https://emule-qt.org/open/#dlc:\u2026")});
}

#include "tst_Ed2kLinkImporter.moc"
