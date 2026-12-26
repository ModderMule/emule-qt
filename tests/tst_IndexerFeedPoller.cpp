/// @file tst_IndexerFeedPoller.cpp
/// @brief The feed poller: what it spends, and what it refuses to spend.
///
/// Runs against an in-process newznab endpoint, so no network and no API key.
/// The sink is a stub that records what it was handed, which is also how the
/// layering is enforced -- this binary does not link eMule::Usenet, and if the
/// poller ever reached into the queue directly it would stop building.
///
/// The cases that matter most assert *absences*: a first poll that adds nothing,
/// a duplicate that is not retried, a magnet that is never fetched. Those
/// are the ones that silently pass when the fix is wrong.

#include "FakeIndexerServer.h"
#include "TestFixtures.h"

#include "IndexerFeedList.h"
#include "IndexerFeedStore.h"
#include "IndexerSearchList.h"
#include "utils/BackgroundFileWriter.h"
#include "IndexerQuery.h"
#include "prefs/Preferences.h"

#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QUrlQuery>

using namespace eMule;
using namespace eMule::indexer;
using namespace eMule::testing;

class tst_IndexerFeedPoller : public QObject {
    Q_OBJECT

private slots:
    void init();
    void cleanup();

    void aNewFeedsFirstPollAddsNothing();
    void grabExistingMakesTheFirstPollAct();
    void aFeedQueuesIntoItsDownloadCategory();
    void theSecondPollActsOnlyOnWhatIsNew();
    void addingAnIndexerToAnExistingFeedSeedsItRatherThanGrabbingItsBacklog();
    void aDuplicateRefusalIsTerminalNotARetry();
    void aFailedGrabIsRetriedAndThenGivenUpOn();
    void aTorznabRowIsGrabbedAsATorrent();
    void aMagnetOnlyRowIsDeliveredWithoutAFetch();
    void aFailedTorrentFetchFallsBackToTheMagnet();
    void aRejectedRowIsNeverRetried();
    void theSeenSetSurvivesARestart();
    void theSeenSetIsBoundedAndEvictsTheOldest();
    void removingAFeedRemovesItsSidecar();
    void aFeedWithNoEnabledIndexerDoesNotPoll();
    void aUrlFeedPollsItsOwnAddress();
    void aUrlFeedNeverPrintsItsKey();
    void aTrackerRssFeedQueuesTorrents();
    void aHintlessFeedForcedToBitTorrentQueuesTorrents();
    void aHintlessAutoFeedSniffsTheFetchedTorrent();
    void aFeedForcedToUsenetIgnoresTorrentHints();
    void checkingEveryFeedStillPollsOneAtATime();
    void removingAFeedMidPollIsSurvivable();
    void aListOnlyFeedListsAndQueuesNothing();
    void switchingBackToDownloadDoesNotQueueWhatWasListed();
    void theFirstPollOfADownloadingFeedIsListedToo();
    void theListKeepsTheNewestAndDoesNotFlap();
    void theListSurvivesARestartAndGoesWithTheFeed();
    void onlyMatchingRowsAreListed();
    void aShownFeedsRowsAreGrabbedWithoutAnAccount();
    void fileLinksAreQueuedButNeverABacklog();

private:
    QTemporaryDir m_dir;
};

namespace {

/// Titles the fake serves, and the .nzb it points each of them at.
QByteArray searchFeed(const QStringList& titles, const QString& host, bool torznab = false)
{
    QByteArray out =
        R"(<?xml version="1.0"?><rss version="2.0"
             xmlns:newznab="http://www.newznab.com/DTD/2010/feeds/attributes/"><channel>)";
    for (const QString& title : titles) {
        out += QStringLiteral(R"(<item><title>%1</title><guid>%1</guid>)").arg(title).toUtf8();
        out += QStringLiteral(R"(<enclosure url="%1/nzb/%2" length="1"/>)")
                   .arg(host, title).toUtf8();
        out += R"(<newznab:attr name="size" value="1000"/>)";
        if (torznab) {
            out += R"(<newznab:attr name="magneturl" value="magnet:?xt=urn:btih:abc"/>)";
            out += R"(<newznab:attr name="seeders" value="4"/>)";
        }
        out += "</item>";
    }
    out += "</channel></rss>";
    return out;
}

QByteArray anNzb()
{
    // Not QByteArrayLiteral: it is a macro, and the preprocessor splits its
    // argument before the raw strings are a single token.
    return QByteArray(
        R"(<?xml version="1.0"?><nzb xmlns="http://www.newzbin.com/DTD/2003/nzb">)"
        // Custom delimiter: the subject's `(1/1)"` would otherwise close a plain
        // R"( ... )" raw string right in the middle of the line.
        R"NZB(<file subject="a (1/1)" poster="p" date="1"><groups><group>alt.bin</group></groups>)NZB"
        R"(<segments><segment bytes="10" number="1">m1@x</segment></segments></file></nzb>)");
}

IndexerConfig accountFor(const FakeIndexerServer& server, const QString& name)
{
    IndexerConfig config;
    config.name = name;
    config.url = server.baseUrl();
    config.apiKey = QStringLiteral("secret-key");
    config.timeoutMs = 5000;
    return config;
}

IndexerFeed feedNamed(const QString& name)
{
    IndexerFeed feed;
    feed.name = name;
    feed.query = QStringLiteral("ubuntu");
    feed.intervalMinutes = IndexerFeed::kMinIntervalMinutes;
    return feed;
}

/// Records everything handed to the sink, and answers however the case needs.
struct SinkLog {
    QStringList titles;
    QList<int> categories;
    QList<bool> torrents;
    QList<QByteArray> payloads;
    FeedAddOutcome answer = FeedAddOutcome::Added;

    IndexerFeedList::NzbSink install()
    {
        return [this](const FeedAddRequest& request, QString& error) {
            titles.append(request.title);
            categories.append(request.downloadCategory);
            torrents.append(request.torrent);
            payloads.append(request.payload);
            if (answer == FeedAddOutcome::Rejected)
                error = QStringLiteral("not an NZB");
            return answer;
        };
    }
};

/// Poll @p name and wait for the poller to report it finished.
void pollAndWait(IndexerFeedList& feeds, const QString& name)
{
    QSignalSpy status(&feeds, &IndexerFeedList::feedStatusChanged);
    QString error;
    QVERIFY(feeds.pollNow(name, error));

    // The last report of a poll carries polling == false. Waiting for the signal
    // alone would catch the one that announced the poll starting.
    QDeadlineTimer deadline(5000);
    while (!deadline.hasExpired()) {
        if (!feeds.statusFor(name).polling && feeds.statusFor(name).lastPolled.isValid())
            return;
        QTest::qWait(20);
    }
    QFAIL("the feed never finished polling");
}

} // namespace

void tst_IndexerFeedPoller::init()
{
    QVERIFY(m_dir.isValid());
    // Every sidecar this test writes lands under the temp config dir, and
    // IndexerFeedStore::directory() reads it from thePrefs.
    thePrefs.setConfigDir(m_dir.path());
    thePrefs.setIndexerFeeds({});
    thePrefs.setIndexers({});
}

void tst_IndexerFeedPoller::cleanup()
{
    thePrefs.setIndexerFeeds({});
    thePrefs.setIndexers({});
}

void tst_IndexerFeedPoller::aNewFeedsFirstPollAddsNothing()
{
    // Fifty releases the indexer still lists. To a feed that has never run every
    // one of them is new -- which is exactly why acting on the first answer is
    // the wrong thing and this is the headline case of the whole feature.
    QStringList titles;
    for (int i = 0; i < 50; ++i)
        titles.append(QStringLiteral("ubuntu-%1").arg(i));
    ScopedStatistics stats;

    QString host;
    FakeIndexerServer server([&titles, &host](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/nzb/")))
            return qMakePair(200, anNzb());
        return qMakePair(200, searchFeed(titles, host));
    });
    host = server.urlFor(QString());

    thePrefs.setIndexers({accountFor(server, QStringLiteral("Main"))});
    thePrefs.setIndexerFeeds({feedNamed(QStringLiteral("Ubuntu"))});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();

    pollAndWait(feeds, QStringLiteral("Ubuntu"));

    QCOMPARE(sink.titles.size(), 0);
    QCOMPARE(feeds.statusFor(QStringLiteral("Ubuntu")).seenCount, 50);
    QCOMPARE(feeds.statusFor(QStringLiteral("Ubuntu")).lastMatched, 0);

    // And it fetched only the search: not one .nzb was pulled.
    for (const QString& path : server.seenPaths)
        QVERIFY(!path.startsWith(QStringLiteral("/nzb/")));

    QCOMPARE(stats->indexerSession().feedPolls, uint64(1));
    QCOMPARE(stats->indexerSession().feedMatches, uint64(0));
    QCOMPARE(stats->indexerSession().nzbFetches, uint64(0));
}

void tst_IndexerFeedPoller::grabExistingMakesTheFirstPollAct()
{
    QString host;
    FakeIndexerServer server([&host](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/nzb/")))
            return qMakePair(200, anNzb());
        return qMakePair(200, searchFeed({QStringLiteral("A"), QStringLiteral("B")}, host));
    });
    host = server.urlFor(QString());

    thePrefs.setIndexers({accountFor(server, QStringLiteral("Main"))});
    IndexerFeed feed = feedNamed(QStringLiteral("Eager"));
    feed.grabExisting = true;
    thePrefs.setIndexerFeeds({feed});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();

    pollAndWait(feeds, QStringLiteral("Eager"));

    QCOMPARE(sink.titles.size(), 2);
    QCOMPARE(feeds.statusFor(QStringLiteral("Eager")).lastMatched, 2);
}

void tst_IndexerFeedPoller::aFeedQueuesIntoItsDownloadCategory()
{
    QString host;
    FakeIndexerServer server([&host](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/nzb/")))
            return qMakePair(200, anNzb());
        return qMakePair(200, searchFeed({QStringLiteral("A"), QStringLiteral("B")}, host));
    });
    host = server.urlFor(QString());

    thePrefs.setIndexers({accountFor(server, QStringLiteral("Main"))});
    IndexerFeed feed = feedNamed(QStringLiteral("Shows"));
    feed.grabExisting = true;
    feed.downloadCategory = 3;
    thePrefs.setIndexerFeeds({feed});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();

    pollAndWait(feeds, QStringLiteral("Shows"));

    // Every match carries the feed's category out through the sink. It is an
    // opaque int on the way past -- this module names nothing in eMule::Usenet,
    // and what the number indexes is the sink's business.
    QCOMPARE(sink.titles.size(), 2);
    QCOMPARE(sink.categories, QList<int>({3, 3}));
}

void tst_IndexerFeedPoller::theSecondPollActsOnlyOnWhatIsNew()
{
    QStringList titles{QStringLiteral("old-1"), QStringLiteral("old-2")};
    ScopedStatistics stats;

    QString host;
    FakeIndexerServer server([&titles, &host](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/nzb/")))
            return qMakePair(200, anNzb());
        return qMakePair(200, searchFeed(titles, host));
    });
    host = server.urlFor(QString());

    thePrefs.setIndexers({accountFor(server, QStringLiteral("Main"))});
    thePrefs.setIndexerFeeds({feedNamed(QStringLiteral("Rolling"))});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();

    pollAndWait(feeds, QStringLiteral("Rolling"));
    QCOMPARE(sink.titles.size(), 0);

    // Two more appear, the old two are still listed.
    titles.prepend(QStringLiteral("new-2"));
    titles.prepend(QStringLiteral("new-1"));

    pollAndWait(feeds, QStringLiteral("Rolling"));

    QCOMPARE(sink.titles.size(), 2);
    QVERIFY(sink.titles.contains(QStringLiteral("new-1")));
    QVERIFY(sink.titles.contains(QStringLiteral("new-2")));

    QCOMPARE(stats->indexerSession().feedPolls, uint64(2));
    QCOMPARE(stats->indexerSession().feedMatches, uint64(2));
    QCOMPARE(stats->indexerSession().nzbFetches, uint64(2));
    QCOMPARE(stats->indexerSession().nzbFetchErrors, uint64(0));
}

void tst_IndexerFeedPoller::addingAnIndexerToAnExistingFeedSeedsItRatherThanGrabbingItsBacklog()
{
    QString firstHost;
    FakeIndexerServer first([&firstHost](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/nzb/")))
            return qMakePair(200, anNzb());
        return qMakePair(200, searchFeed({QStringLiteral("first-1")}, firstHost));
    });
    firstHost = first.urlFor(QString());

    QString secondHost;
    FakeIndexerServer second([&secondHost](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/nzb/")))
            return qMakePair(200, anNzb());
        QStringList backlog;
        for (int i = 0; i < 20; ++i)
            backlog.append(QStringLiteral("second-%1").arg(i));
        return qMakePair(200, searchFeed(backlog, secondHost));
    });
    secondHost = second.urlFor(QString());

    thePrefs.setIndexers({accountFor(first, QStringLiteral("First"))});
    thePrefs.setIndexerFeeds({feedNamed(QStringLiteral("Grower"))});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();
    pollAndWait(feeds, QStringLiteral("Grower"));
    QCOMPARE(sink.titles.size(), 0);

    // A second account joins a feed that has already seeded the first. Its whole
    // retention window is new to this feed -- the same flood a brand-new feed
    // would cause, which is why seeding is per account and not per feed.
    thePrefs.setIndexers({accountFor(first, QStringLiteral("First")),
                          accountFor(second, QStringLiteral("Second"))});
    feeds.applyPreferences();
    pollAndWait(feeds, QStringLiteral("Grower"));

    QCOMPARE(sink.titles.size(), 0);
    QCOMPARE(feeds.statusFor(QStringLiteral("Grower")).seenCount, 21);
}

void tst_IndexerFeedPoller::aDuplicateRefusalIsTerminalNotARetry()
{
    QString host;
    FakeIndexerServer server([&host](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/nzb/")))
            return qMakePair(200, anNzb());
        return qMakePair(200, searchFeed({QStringLiteral("dupe")}, host));
    });
    host = server.urlFor(QString());

    thePrefs.setIndexers({accountFor(server, QStringLiteral("Main"))});
    IndexerFeed feed = feedNamed(QStringLiteral("Dupes"));
    feed.grabExisting = true;
    thePrefs.setIndexerFeeds({feed});

    SinkLog sink;
    sink.answer = FeedAddOutcome::AlreadyHave;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();

    pollAndWait(feeds, QStringLiteral("Dupes"));
    QCOMPARE(sink.titles.size(), 1);

    // The queue already had it. That is the answer, not a failure -- so the feed
    // must never ask again. Treating it as transient is an infinite loop that
    // spends an API hit and an .nzb fetch on every single poll, forever.
    pollAndWait(feeds, QStringLiteral("Dupes"));
    pollAndWait(feeds, QStringLiteral("Dupes"));
    QCOMPARE(sink.titles.size(), 1);
}

void tst_IndexerFeedPoller::aFailedGrabIsRetriedAndThenGivenUpOn()
{
    int nzbRequests = 0;
    ScopedStatistics stats;
    QString host;
    FakeIndexerServer server([&nzbRequests, &host](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/nzb/"))) {
            ++nzbRequests;
            return qMakePair(500, QByteArray());
        }
        return qMakePair(200, searchFeed({QStringLiteral("flaky")}, host));
    });
    host = server.urlFor(QString());

    thePrefs.setIndexers({accountFor(server, QStringLiteral("Main"))});
    IndexerFeed feed = feedNamed(QStringLiteral("Flaky"));
    feed.grabExisting = true;
    thePrefs.setIndexerFeeds({feed});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();

    // Bounded, and more than one: a single 503 must not lose a release, and a
    // permanently dead URL must not be retried on every poll forever.
    for (int i = 0; i < 6; ++i)
        pollAndWait(feeds, QStringLiteral("Flaky"));

    QCOMPARE(nzbRequests, IndexerFeedList::kMaxGrabAttempts);
    QCOMPARE(sink.titles.size(), 0);

    // One match, however many times it was retried; every attempt a failed fetch.
    QCOMPARE(stats->indexerSession().feedPolls, uint64(6));
    QCOMPARE(stats->indexerSession().feedMatches, uint64(1));
    QCOMPARE(stats->indexerSession().nzbFetches, uint64(IndexerFeedList::kMaxGrabAttempts));
    QCOMPARE(stats->indexerSession().nzbFetchErrors,
             uint64(IndexerFeedList::kMaxGrabAttempts));
}

void tst_IndexerFeedPoller::aTorznabRowIsGrabbedAsATorrent()
{
    QString host;
    FakeIndexerServer server([&host](const QUrl& url) {
        if (url.path().contains(QStringLiteral("/nzb/")))
            return qMakePair(200, QByteArray("d4:infod4:name1:xee"));
        return qMakePair(200, searchFeed({QStringLiteral("torrent-row")}, host,
                                         /*torznab*/ true));
    });
    host = server.urlFor(QString());

    IndexerConfig account = accountFor(server, QStringLiteral("Jackett"));
    account.kind = IndexerKind::Torznab;
    thePrefs.setIndexers({account});

    IndexerFeed feed = feedNamed(QStringLiteral("Torrents"));
    feed.grabExisting = true;
    thePrefs.setIndexerFeeds({feed});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();

    pollAndWait(feeds, QStringLiteral("Torrents"));

    // A torznab-only account is polled, and its row leaves marked as a torrent
    QCOMPARE(sink.titles, QStringList{QStringLiteral("torrent-row")});
    QCOMPARE(sink.torrents, QList<bool>{true});
    QVERIFY(sink.payloads.first().startsWith("d4:info"));
    QCOMPARE(feeds.statusFor(QStringLiteral("Torrents")).lastMatched, 1);
}

void tst_IndexerFeedPoller::aMagnetOnlyRowIsDeliveredWithoutAFetch()
{
    const QByteArray xml = R"(<?xml version="1.0"?><rss version="2.0"
        xmlns:torznab="http://torznab.com/schemas/2015/feed"><channel>
        <item><title>magnet-row</title><guid>m1</guid>
        <torznab:attr name="size" value="1000"/>
        <torznab:attr name="infohash" value="0123456789abcdef0123456789abcdef01234567"/>
        </item></channel></rss>)";
    FakeIndexerServer server([&xml](const QUrl&) { return qMakePair(200, xml); });

    IndexerConfig account = accountFor(server, QStringLiteral("Jackett"));
    account.kind = IndexerKind::Torznab;
    thePrefs.setIndexers({account});

    IndexerFeed feed = feedNamed(QStringLiteral("Magnets"));
    feed.grabExisting = true;
    thePrefs.setIndexerFeeds({feed});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();

    pollAndWait(feeds, QStringLiteral("Magnets"));

    QCOMPARE(sink.torrents, QList<bool>{true});
    QVERIFY(sink.payloads.first().startsWith(
        "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567"));
    // only the search went out
    for (const QString& path : server.seenPaths)
        QVERIFY2(path.endsWith(QStringLiteral("api")), qPrintable(path));
}

void tst_IndexerFeedPoller::aFailedTorrentFetchFallsBackToTheMagnet()
{
    QString host;
    FakeIndexerServer server([&host](const QUrl& url) {
        if (url.path().contains(QStringLiteral("/nzb/")))
            return qMakePair(404, QByteArray("gone"));
        return qMakePair(200, searchFeed({QStringLiteral("dead-link")}, host,
                                         /*torznab*/ true));
    });
    host = server.urlFor(QString());

    IndexerConfig account = accountFor(server, QStringLiteral("Jackett"));
    account.kind = IndexerKind::Torznab;
    thePrefs.setIndexers({account});

    IndexerFeed feed = feedNamed(QStringLiteral("Fallback"));
    feed.grabExisting = true;
    thePrefs.setIndexerFeeds({feed});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();

    pollAndWait(feeds, QStringLiteral("Fallback"));

    QCOMPARE(sink.payloads, QList<QByteArray>{QByteArray("magnet:?xt=urn:btih:abc")});
    QCOMPARE(sink.torrents, QList<bool>{true});
}

void tst_IndexerFeedPoller::aRejectedRowIsNeverRetried()
{
    int nzbRequests = 0;
    QString host;
    FakeIndexerServer server([&nzbRequests, &host](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/nzb/"))) {
            ++nzbRequests;
            return qMakePair(200, anNzb());
        }
        return qMakePair(200, searchFeed({QStringLiteral("junk")}, host));
    });
    host = server.urlFor(QString());

    thePrefs.setIndexers({accountFor(server, QStringLiteral("Main"))});
    IndexerFeed feed = feedNamed(QStringLiteral("Junk"));
    feed.grabExisting = true;
    thePrefs.setIndexerFeeds({feed});

    SinkLog sink;
    sink.answer = FeedAddOutcome::Rejected;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();

    pollAndWait(feeds, QStringLiteral("Junk"));
    pollAndWait(feeds, QStringLiteral("Junk"));

    // An unparseable payload is the same payload next time.
    QCOMPARE(nzbRequests, 1);
}

void tst_IndexerFeedPoller::theSeenSetSurvivesARestart()
{
    QString host;
    FakeIndexerServer server([&host](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/nzb/")))
            return qMakePair(200, anNzb());
        return qMakePair(200, searchFeed({QStringLiteral("kept-1"), QStringLiteral("kept-2")}, host));
    });
    host = server.urlFor(QString());

    thePrefs.setIndexers({accountFor(server, QStringLiteral("Main"))});
    thePrefs.setIndexerFeeds({feedNamed(QStringLiteral("Persistent"))});

    {
        SinkLog sink;
        IndexerFeedList feeds;
        feeds.setNzbSink(sink.install());
        feeds.applyPreferences();
        pollAndWait(feeds, QStringLiteral("Persistent"));
        QCOMPARE(feeds.statusFor(QStringLiteral("Persistent")).seenCount, 2);
    }

    // A fresh poller: without the sidecar it would seed again, and with a
    // *wrongly* restored one it would grab the backlog it already dismissed.
    SinkLog sink;
    IndexerFeedList restarted;
    restarted.setNzbSink(sink.install());
    restarted.applyPreferences();

    QCOMPARE(restarted.statusFor(QStringLiteral("Persistent")).seenCount, 2);
    pollAndWait(restarted, QStringLiteral("Persistent"));
    QCOMPARE(sink.titles.size(), 0);
}

void tst_IndexerFeedPoller::theSeenSetIsBoundedAndEvictsTheOldest()
{
    FeedState state;
    for (int i = 0; i < IndexerFeedStore::kMaxSeenEntries + 25; ++i) {
        FeedSeenEntry entry;
        entry.guid = QStringLiteral("g%1").arg(i);
        entry.at = QDateTime::currentDateTimeUtc().addSecs(i);
        state.recordSeen(entry);
    }

    state.evict(IndexerFeedStore::kMaxSeenEntries);
    QCOMPARE(int(state.seen.size()), IndexerFeedStore::kMaxSeenEntries);

    // The oldest twenty-five went; the newest survived. An eviction that dropped
    // the newest would re-admit whatever the feed just handled.
    QVERIFY(state.find(QStringLiteral("g0")) == nullptr);
    QVERIFY(state.find(QStringLiteral("g24")) == nullptr);
    QVERIFY(state.find(QStringLiteral("g25")) != nullptr);
}

void tst_IndexerFeedPoller::removingAFeedRemovesItsSidecar()
{
    const IndexerFeed feed = feedNamed(QStringLiteral("Doomed"));
    thePrefs.setIndexerFeeds({feed});

    FeedState state;
    state.name = feed.name;
    state.seededAccounts.append(QStringLiteral("Main"));
    QVERIFY(IndexerFeedStore::save(feed, state));
    BackgroundFileWriter::instance().flush();
    QVERIFY(QFile::exists(IndexerFeedStore::pathFor(feed)));

    thePrefs.setIndexerFeeds({});
    IndexerFeedList feeds;
    feeds.applyPreferences();

    // A later feed reusing the name must seed its own history rather than skip
    // the seed pass because a stranger's file said it already had.
    QVERIFY(!QFile::exists(IndexerFeedStore::pathFor(feed)));
}

void tst_IndexerFeedPoller::aFeedWithNoEnabledIndexerDoesNotPoll()
{
    IndexerConfig account;
    account.name = QStringLiteral("Off");
    account.url = QStringLiteral("http://127.0.0.1:1/api");
    account.enabled = false;
    thePrefs.setIndexers({account});
    thePrefs.setIndexerFeeds({feedNamed(QStringLiteral("Orphan"))});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();

    QString error;
    QVERIFY(feeds.pollNow(QStringLiteral("Orphan"), error));
    QTest::qWait(200);

    // No verdict and no spend -- and deliberately not recorded as a poll, so the
    // next attempt is not pushed a whole interval away for a condition the user
    // may fix in the next minute.
    const IndexerFeedStatus status = feeds.statusFor(QStringLiteral("Orphan"));
    QVERIFY(!status.lastPolled.isValid());
    QVERIFY(!status.lastError.isEmpty());
    QCOMPARE(sink.titles.size(), 0);
}

void tst_IndexerFeedPoller::aUrlFeedPollsItsOwnAddress()
{
    QString host;
    FakeIndexerServer server([&host](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/nzb/")))
            return qMakePair(200, anNzb());
        return qMakePair(200, searchFeed({QStringLiteral("from-url")}, host));
    });
    host = server.urlFor(QString());

    // No account at all: a URL feed carries its own credentials.
    thePrefs.setIndexers({});

    IndexerFeed feed;
    feed.name = QStringLiteral("Pasted");
    feed.kind = IndexerFeedKind::Url;
    feed.url = server.urlFor(QStringLiteral("/rss?t=search&r=secret-key"));
    feed.grabExisting = true;
    feed.intervalMinutes = IndexerFeed::kMinIntervalMinutes;
    thePrefs.setIndexerFeeds({feed});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();

    pollAndWait(feeds, QStringLiteral("Pasted"));

    QCOMPARE(sink.titles.size(), 1);
    QCOMPARE(sink.titles.first(), QStringLiteral("from-url"));
}

namespace {

/// A plain tracker RSS (no torznab attrs). @p torrentHint adds a bittorrent
/// enclosure type; without it the links say nothing about the payload.
QByteArray trackerFeed(const QString& host, bool torrentHint)
{
    QByteArray out = R"(<?xml version="1.0"?><rss version="2.0"><channel>)";
    out += "<item><title>Show.S01E01</title><guid>t1</guid>";
    if (torrentHint)
        out += QStringLiteral(R"(<enclosure url="%1/get/1" length="10" type="application/x-bittorrent"/>)")
                   .arg(host).toUtf8();
    else
        out += QStringLiteral(R"(<link>%1/get/1</link>)").arg(host).toUtf8();
    out += "</item></channel></rss>";
    return out;
}

IndexerFeed urlFeed(const QString& name, const QString& url, IndexerFeedNetwork network)
{
    IndexerFeed feed;
    feed.name = name;
    feed.kind = IndexerFeedKind::Url;
    feed.url = url;
    feed.network = network;
    feed.grabExisting = true;
    feed.intervalMinutes = IndexerFeed::kMinIntervalMinutes;
    return feed;
}

} // namespace

void tst_IndexerFeedPoller::aTrackerRssFeedQueuesTorrents()
{
    QString host;
    FakeIndexerServer server([&host](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/get/")))
            return qMakePair(200, QByteArray("d4:infod4:name1:xee"));
        return qMakePair(200, trackerFeed(host, /*torrentHint*/ true));
    });
    host = server.urlFor(QString());
    thePrefs.setIndexers({});
    thePrefs.setIndexerFeeds({urlFeed(QStringLiteral("Tracker"),
                                      server.urlFor(QStringLiteral("/rss")),
                                      IndexerFeedNetwork::Auto)});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();
    pollAndWait(feeds, QStringLiteral("Tracker"));

    QCOMPARE(sink.titles, QStringList{QStringLiteral("Show.S01E01")});
    QCOMPARE(sink.torrents, QList<bool>{true});
    QVERIFY(sink.payloads.first().startsWith("d4:info"));
}

void tst_IndexerFeedPoller::aHintlessFeedForcedToBitTorrentQueuesTorrents()
{
    // body is not bencoded either: only the override can say torrent
    QString host;
    FakeIndexerServer server([&host](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/get/")))
            return qMakePair(200, QByteArray("opaque"));
        return qMakePair(200, trackerFeed(host, /*torrentHint*/ false));
    });
    host = server.urlFor(QString());
    thePrefs.setIndexers({});
    thePrefs.setIndexerFeeds({urlFeed(QStringLiteral("Forced"),
                                      server.urlFor(QStringLiteral("/rss")),
                                      IndexerFeedNetwork::BitTorrent)});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();
    pollAndWait(feeds, QStringLiteral("Forced"));

    QCOMPARE(sink.torrents, QList<bool>{true});
}

void tst_IndexerFeedPoller::aHintlessAutoFeedSniffsTheFetchedTorrent()
{
    QString host;
    FakeIndexerServer server([&host](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/get/")))
            return qMakePair(200, QByteArray("d8:announce3:x:14:infod4:name1:xee"));
        return qMakePair(200, trackerFeed(host, /*torrentHint*/ false));
    });
    host = server.urlFor(QString());
    thePrefs.setIndexers({});
    thePrefs.setIndexerFeeds({urlFeed(QStringLiteral("Sniffed"),
                                      server.urlFor(QStringLiteral("/rss")),
                                      IndexerFeedNetwork::Auto)});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();
    pollAndWait(feeds, QStringLiteral("Sniffed"));

    QCOMPARE(sink.torrents, QList<bool>{true});
}

void tst_IndexerFeedPoller::aFeedForcedToUsenetIgnoresTorrentHints()
{
    QString host;
    FakeIndexerServer server([&host](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/get/")))
            return qMakePair(200, anNzb());
        return qMakePair(200, trackerFeed(host, /*torrentHint*/ true));
    });
    host = server.urlFor(QString());
    thePrefs.setIndexers({});
    thePrefs.setIndexerFeeds({urlFeed(QStringLiteral("Nzbs"),
                                      server.urlFor(QStringLiteral("/rss")),
                                      IndexerFeedNetwork::Usenet)});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();
    pollAndWait(feeds, QStringLiteral("Nzbs"));

    QCOMPARE(sink.torrents, QList<bool>{false});
}

void tst_IndexerFeedPoller::aUrlFeedNeverPrintsItsKey()
{
    // newznab's RSS endpoint names the key `r`, not `apikey` -- a pasted feed URL
    // is the one place that spelling reaches this code, and redaction is the
    // only layer between it and log.log.
    const QString url =
        QStringLiteral("https://indexer.example/rss?t=search&q=x&r=SUPERSECRET&extended=1");

    const QString redacted = redactApiKey(QUrl(url));
    QVERIFY(!redacted.contains(QStringLiteral("SUPERSECRET")));
    QVERIFY2(redacted.contains(QStringLiteral("r=%3Credacted%3E"))
                 || redacted.contains(QStringLiteral("r=<redacted>")),
             qPrintable(redacted));

    // And in prose, which is how Qt's own network errors carry it.
    const QString prose = QStringLiteral("Error transferring %1 - server replied: Forbidden")
                              .arg(url);
    QVERIFY(!redactApiKey(prose).contains(QStringLiteral("SUPERSECRET")));
}

void tst_IndexerFeedPoller::checkingEveryFeedStillPollsOneAtATime()
{
    QString host;
    FakeIndexerServer server([&host](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/nzb/")))
            return qMakePair(200, anNzb());
        return qMakePair(200, searchFeed({QStringLiteral("only")}, host));
    });
    host = server.urlFor(QString());

    thePrefs.setIndexers({accountFor(server, QStringLiteral("Main"))});
    thePrefs.setIndexerFeeds({feedNamed(QStringLiteral("One")),
                              feedNamed(QStringLiteral("Two")),
                              feedNamed(QStringLiteral("Three"))});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();

    // All three are due — none has ever been polled. "Check all" must not turn
    // that into three simultaneous requests against one indexer, which is also
    // what stops a daemon start from doing it.
    QString error;
    QVERIFY(feeds.pollNow(QString(), error));
    QTest::qWait(1000);

    QCOMPARE(server.requestCount, 1);

    int polled = 0;
    for (const QString& name : {QStringLiteral("One"), QStringLiteral("Two"),
                                QStringLiteral("Three")}) {
        if (feeds.statusFor(name).lastPolled.isValid())
            ++polled;
    }
    QCOMPARE(polled, 1);
}

void tst_IndexerFeedPoller::removingAFeedMidPollIsSurvivable()
{
    QString host;
    FakeIndexerServer server([&host](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/nzb/")))
            return qMakePair(200, anNzb());
        return qMakePair(200, searchFeed({QStringLiteral("doomed")}, host));
    });
    host = server.urlFor(QString());

    thePrefs.setIndexers({accountFor(server, QStringLiteral("Main"))});
    IndexerFeed feed = feedNamed(QStringLiteral("Vanishing"));
    feed.grabExisting = true;
    thePrefs.setIndexerFeeds({feed});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();

    QString error;
    QVERIFY(feeds.pollNow(QStringLiteral("Vanishing"), error));

    // The settings page saves while the search is still out. Every callback is
    // QPointer-guarded and re-finds its feed by name rather than holding a
    // pointer into a map that has just been rebuilt — the trap IndexerSearch
    // documents and this inherits.
    thePrefs.setIndexerFeeds({});
    feeds.applyPreferences();

    QTest::qWait(1500);
    QCOMPARE(sink.titles.size(), 0);
    QVERIFY(feeds.statuses().isEmpty());
}

namespace {

QStringList listedTitles(const IndexerFeedList& feeds, const QString& name)
{
    QStringList out;
    if (const auto* items = feeds.items(name))
        for (const auto& row : *items)
            out.append(row.title);
    return out;
}

} // namespace

void tst_IndexerFeedPoller::aListOnlyFeedListsAndQueuesNothing()
{
    QStringList titles{QStringLiteral("a"), QStringLiteral("b")};
    QString host;
    FakeIndexerServer server([&](const QUrl&) { return qMakePair(200, searchFeed(titles, host)); });
    host = server.urlFor(QString());
    thePrefs.setIndexers({accountFor(server, QStringLiteral("Main"))});
    IndexerFeed feed = feedNamed(QStringLiteral("Lister"));
    feed.listOnly = true;
    feed.grabExisting = true;   // list-only wins
    thePrefs.setIndexerFeeds({feed});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();
    QSignalSpy added(&feeds, &IndexerFeedList::itemsAdded);

    pollAndWait(feeds, feed.name);
    QCOMPARE(feeds.statusFor(feed.name).itemCount, 2);

    titles.prepend(QStringLiteral("c"));
    pollAndWait(feeds, feed.name);
    QTRY_COMPARE(feeds.statusFor(feed.name).itemCount, 3);
    QCOMPARE(sink.titles.size(), 0);
    for (const QString& path : server.seenPaths)
        QVERIFY(!path.startsWith(QStringLiteral("/nzb/")));

    // the second poll reports only what is new
    QCOMPARE(added.size(), 2);
    const auto rows = added.at(1).at(1).value<QList<IndexerResult>>();
    QCOMPARE(rows.size(), 1);
    QCOMPARE(rows.first().title, QStringLiteral("c"));
}

void tst_IndexerFeedPoller::switchingBackToDownloadDoesNotQueueWhatWasListed()
{
    QStringList titles{QStringLiteral("a"), QStringLiteral("b")};
    QString host;
    FakeIndexerServer server([&](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/nzb/")))
            return qMakePair(200, anNzb());
        return qMakePair(200, searchFeed(titles, host));
    });
    host = server.urlFor(QString());
    thePrefs.setIndexers({accountFor(server, QStringLiteral("Main"))});
    IndexerFeed feed = feedNamed(QStringLiteral("Switcher"));
    feed.listOnly = true;
    thePrefs.setIndexerFeeds({feed});

    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();
    pollAndWait(feeds, feed.name);
    titles.append(QStringLiteral("listed-later"));
    pollAndWait(feeds, feed.name);
    QTRY_COMPARE(feeds.statusFor(feed.name).itemCount, 3);

    feed.listOnly = false;
    thePrefs.setIndexerFeeds({feed});
    feeds.applyPreferences();
    titles.append(QStringLiteral("fresh"));
    pollAndWait(feeds, feed.name);
    QTRY_COMPARE(sink.titles, QStringList{QStringLiteral("fresh")});
}

void tst_IndexerFeedPoller::theFirstPollOfADownloadingFeedIsListedToo()
{
    QString host;
    FakeIndexerServer server([&](const QUrl&) {
        return qMakePair(200, searchFeed({QStringLiteral("a"), QStringLiteral("b")}, host));
    });
    host = server.urlFor(QString());
    thePrefs.setIndexers({accountFor(server, QStringLiteral("Main"))});
    thePrefs.setIndexerFeeds({feedNamed(QStringLiteral("Seeder"))});
    SinkLog sink;
    IndexerFeedList feeds;
    feeds.setNzbSink(sink.install());
    feeds.applyPreferences();
    pollAndWait(feeds, QStringLiteral("Seeder"));
    QCOMPARE(sink.titles.size(), 0);
    QCOMPARE(feeds.statusFor(QStringLiteral("Seeder")).itemCount, 2);
}

void tst_IndexerFeedPoller::theListKeepsTheNewestAndDoesNotFlap()
{
    // no dates: an RSS lists its newest first
    QStringList titles{QStringLiteral("d"), QStringLiteral("c"), QStringLiteral("b"), QStringLiteral("a")};
    QString host;
    FakeIndexerServer server([&](const QUrl&) { return qMakePair(200, searchFeed(titles, host)); });
    host = server.urlFor(QString());
    thePrefs.setIndexers({accountFor(server, QStringLiteral("Main"))});
    IndexerFeed feed = feedNamed(QStringLiteral("Capped"));
    feed.listOnly = true;
    feed.historyLimit = 2;
    thePrefs.setIndexerFeeds({feed});
    IndexerFeedList feeds;
    feeds.applyPreferences();
    QSignalSpy added(&feeds, &IndexerFeedList::itemsAdded);

    const QStringList newest{QStringLiteral("c"), QStringLiteral("d")};
    pollAndWait(feeds, feed.name);
    QCOMPARE(listedTitles(feeds, feed.name), newest);
    pollAndWait(feeds, feed.name);
    QTRY_COMPARE(server.requestCount, 2);
    QTRY_VERIFY(!feeds.statusFor(feed.name).polling);
    QCOMPARE(listedTitles(feeds, feed.name), newest);
    QCOMPARE(added.size(), 1);   // the same rows are not new again
}

void tst_IndexerFeedPoller::theListSurvivesARestartAndGoesWithTheFeed()
{
    QString host;
    FakeIndexerServer server([&](const QUrl&) {
        return qMakePair(200, searchFeed({QStringLiteral("kept")}, host, /*torznab*/ true));
    });
    host = server.urlFor(QString());
    thePrefs.setIndexers({accountFor(server, QStringLiteral("Main"))});
    IndexerFeed feed = feedNamed(QStringLiteral("Stored"));
    feed.listOnly = true;
    thePrefs.setIndexerFeeds({feed});
    {
        IndexerFeedList feeds;
        feeds.applyPreferences();
        pollAndWait(feeds, feed.name);
    }
    BackgroundFileWriter::instance().flush();
    QVERIFY(QFile::exists(IndexerFeedStore::itemsPathFor(feed)));

    IndexerFeedList restarted;
    restarted.applyPreferences();
    const auto* items = restarted.items(feed.name);
    QVERIFY(items);
    QCOMPARE(items->size(), 1);
    const IndexerResult& row = items->first();
    QCOMPARE(row.title, QStringLiteral("kept"));
    QCOMPARE(row.size, 1000);
    QCOMPARE(row.seeders, 4);
    QVERIFY(!row.isUsenet());
    QCOMPARE(row.downloadUrl, QUrl(host + QStringLiteral("/nzb/kept")));
    QVERIFY(restarted.itemById(row.id));

    // a save still queued must not bring the file back
    IndexerFeedStore::saveItems(feed, *items);
    thePrefs.setIndexerFeeds({});
    restarted.applyPreferences();
    BackgroundFileWriter::instance().flush();
    QVERIFY(!QFile::exists(IndexerFeedStore::itemsPathFor(feed)));
}

void tst_IndexerFeedPoller::onlyMatchingRowsAreListed()
{
    QString host;
    FakeIndexerServer server([&](const QUrl&) {
        return qMakePair(200, searchFeed({QStringLiteral("good-one"), QStringLiteral("bad-one")}, host));
    });
    host = server.urlFor(QString());
    thePrefs.setIndexers({accountFor(server, QStringLiteral("Main"))});
    IndexerFeed feed = feedNamed(QStringLiteral("Picky"));
    feed.listOnly = true;
    feed.reject = QStringLiteral("^bad");
    thePrefs.setIndexerFeeds({feed});
    IndexerFeedList feeds;
    feeds.applyPreferences();
    pollAndWait(feeds, feed.name);
    QCOMPARE(listedTitles(feeds, feed.name), QStringList{QStringLiteral("good-one")});
}

void tst_IndexerFeedPoller::fileLinksAreQueuedButNeverABacklog()
{
    QByteArray body;
    const auto item = [](char c) {
        return QStringLiteral("<item><title>%1</title><guid>%1</guid><link>http://site.example/%1</link>"
                              "<description>ed2k://|file|%1.avi|10|%2|/</description></item>")
            .arg(QChar::fromLatin1(c), QString(32, QChar::fromLatin1(c))).toUtf8();
    };
    FakeIndexerServer server([&body](const QUrl&) {
        return qMakePair(200, QByteArray("<rss><channel>") + body + "</channel></rss>");
    });
    thePrefs.setIndexers({});
    IndexerFeed feed = urlFeed(QStringLiteral("Links"), server.urlFor(QStringLiteral("/rss")), IndexerFeedNetwork::Auto);
    feed.grabExisting = false;
    thePrefs.setIndexerFeeds({feed});
    SinkLog log;
    IndexerFeedList feeds;
    feeds.setNzbSink(log.install());
    feeds.applyPreferences();
    const auto poll = [&] {
        const int before = server.requestCount;
        pollAndWait(feeds, feed.name);
        QTRY_VERIFY(server.requestCount > before);
        QTRY_VERIFY(!feeds.statusFor(feed.name).polling);
    };

    // a feed that ran before the setting existed
    thePrefs.setIndexerFeedFileLinks(false);
    body = item('a');
    poll();
    thePrefs.setIndexerFeedFileLinks(true);
    body = item('a') + item('b');
    poll();
    QVERIFY2(log.titles.isEmpty(), "switching the links on downloaded what the feed still lists");
    // what comes after that is new
    body = item('c') + item('a') + item('b');
    poll();
    QCOMPARE(log.titles, QStringList{QStringLiteral("c")});
    QCOMPARE(log.payloads.first(), QByteArray("ed2k://|file|c.avi|10|cccccccccccccccccccccccccccccccc|/"));
    QCOMPARE(log.torrents, QList<bool>{false});
    poll();
    QCOMPARE(log.titles.size(), 1);

    // the list keeps the link over a restart
    BackgroundFileWriter::instance().flush();
    const auto kept = IndexerFeedStore::loadItems(feed);
    QVERIFY(std::ranges::any_of(kept, [](const IndexerResult& r) {
        return r.payload == IndexerPayload::Ed2k && r.fileLink.contains(QStringLiteral("c.avi"));
    }));
}

void tst_IndexerFeedPoller::aShownFeedsRowsAreGrabbedWithoutAnAccount()
{
    QString host;
    FakeIndexerServer server([&host](const QUrl& url) {
        if (url.path().startsWith(QStringLiteral("/get/")))
            return qMakePair(200, QByteArray("d4:infod4:name1:xee"));
        return qMakePair(200, trackerFeed(host, /*torrentHint*/ true));
    });
    host = server.urlFor(QString());
    thePrefs.setIndexers({});
    IndexerFeed feed = urlFeed(QStringLiteral("Tracker list"), server.urlFor(QStringLiteral("/rss")),
                               IndexerFeedNetwork::Auto);
    feed.listOnly = true;
    thePrefs.setIndexerFeeds({feed});

    IndexerFeedList feeds;
    feeds.applyPreferences();
    theIndexerFeeds = &feeds;
    const auto reset = qScopeGuard([] { theIndexerFeeds = nullptr; });
    pollAndWait(feeds, feed.name);
    QCOMPARE(feeds.statusFor(feed.name).itemCount, 1);

    IndexerSearchList searches;
    connect(&feeds, &IndexerFeedList::itemsAdded, &searches, &IndexerSearchList::appendFeedRows);
    QSignalSpy rows(&searches, &IndexerSearchList::resultsReady);
    QSignalSpy done(&searches, &IndexerSearchList::searchFinished);
    const quint32 id = searches.openFeed(feed.name, {}, true, *feeds.items(feed.name));
    QCOMPARE(rows.size(), 0);   // only after the caller answered
    QTRY_COMPARE(done.size(), 1);
    QCOMPARE(rows.size(), 1);

    // an open tab gets what a later poll finds, once
    IndexerResult later = feeds.items(feed.name)->first();
    later.id += QStringLiteral("-2");
    searches.appendFeedRows(feed.key(), {later});
    searches.appendFeedRows(feed.key(), {later});
    QCOMPARE(rows.size(), 2);
    searches.appendFeedRows(QStringLiteral("another"), {later});
    QCOMPARE(rows.size(), 2);

    const QString rowId = feeds.items(feed.name)->first().id;
    QByteArray payload;
    const auto take = [&payload](bool ok, const QByteArray& body, const QString&, const QString&,
                                 const QString& error) {
        payload = ok ? body : "error: " + error.toUtf8();
    };
    searches.grab(id, rowId, take);
    QTRY_COMPARE(payload, QByteArray("d4:infod4:name1:xee"));

    // its search gone (core restarted): the feed still knows the row
    searches.removeSearch(id);
    payload.clear();
    searches.grab(id, rowId, take);
    QTRY_COMPARE(payload, QByteArray("d4:infod4:name1:xee"));
    QVERIFY(searches.grabSource(id, rowId));
}

QTEST_MAIN(tst_IndexerFeedPoller)
#include "tst_IndexerFeedPoller.moc"
