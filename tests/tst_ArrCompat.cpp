/// @file tst_ArrCompat.cpp
/// @brief Sonarr/Radarr bridge helpers: eD2K as a padded info hash, magnet round
///        trip, qBittorrent states, Torznab XML, Wanted lists, Gluetun answers.

#include "TestHelpers.h"
#include "search/SearchExprParser.h"
#include "webserver/ArrCompat.h"
#include "webserver/ArrSearchBridge.h"

#include <QJsonDocument>
#include <QTest>
#include <QXmlStreamReader>

using namespace eMule;
using namespace eMule::arr;

namespace {
const QString kMd4 = QStringLiteral("0123456789abcdef0123456789abcdef");
}

class tst_ArrCompat : public QObject {
    Q_OBJECT

private slots:
    void btih_padsAndUnpads()
    {
        QCOMPARE(btihForMd4(kMd4.toUpper()), kMd4 + QStringLiteral("00000000"));
        QCOMPARE(md4FromBtih(kMd4 + QStringLiteral("00000000")), kMd4);
        // a real torrent hash is no eD2K file
        QVERIFY(md4FromBtih(kMd4 + QStringLiteral("00000001")).isEmpty());
        QVERIFY(md4FromBtih(kMd4).isEmpty());
    }

    void magnet_roundTrip()
    {
        const QString name = QStringLiteral("Show Name S01E02 [x264] & more.mkv");
        const QString magnet = magnetFor(kMd4, name, 734003200);
        const auto ref = parseArrLink(magnet);
        QVERIFY(ref);
        QCOMPARE(ref->hashHex, kMd4);
        QCOMPARE(ref->name, name);
        QCOMPARE(ref->size, quint64(734003200));
        QCOMPARE(ed2kLinkFor(*ref),
                 QStringLiteral("ed2k://|file|Show Name S01E02 [x264] & more.mkv|734003200|%1|/").arg(kMd4.toUpper()));
    }

    void parseArrLink_acceptsEd2kAndUrnEd2k()
    {
        const auto ed2k = parseArrLink(QStringLiteral("ed2k://|file|a.avi|1000|%1|/").arg(kMd4.toUpper()));
        QVERIFY(ed2k);
        QCOMPARE(ed2k->hashHex, kMd4);
        QCOMPARE(ed2k->size, quint64(1000));
        const auto urn = parseArrLink(QStringLiteral("magnet:?xt=urn:ed2k:%1&xl=5&dn=b.mkv").arg(kMd4));
        QVERIFY(urn);
        QCOMPARE(urn->name, QStringLiteral("b.mkv"));
    }

    void parseArrLink_refusesTorrentsAndSizeless()
    {
        QVERIFY(!parseArrLink(QStringLiteral("magnet:?xt=urn:btih:%1ffffffff&xl=5").arg(kMd4)));
        QVERIFY(!parseArrLink(QStringLiteral("magnet:?xt=urn:btih:%100000000").arg(kMd4)));   // no size
        QVERIFY(!parseArrLink(QStringLiteral("http://example.invalid/a.torrent")));
    }

    void qbitState_mapsTheDownload()
    {
        QCOMPARE(qbitState({.complete = true}), QStringLiteral("pausedUP"));
        QCOMPARE(qbitState({.completing = true}), QStringLiteral("moving"));
        QCOMPARE(qbitState({.complete = true, .missing = true}), QStringLiteral("missingFiles"));
        QCOMPARE(qbitState({.error = true, .paused = true}), QStringLiteral("error"));
        QCOMPARE(qbitState({.paused = true, .datarate = 5}), QStringLiteral("pausedDL"));
        QCOMPARE(qbitState({.datarate = 5}), QStringLiteral("downloading"));
        QCOMPARE(qbitState({.sources = 3}), QStringLiteral("queuedDL"));
        QCOMPARE(qbitState({}), QStringLiteral("stalledDL"));
    }

    void qbitTorrentState_mapsTheEngine()
    {
        QCOMPARE(qbitTorrentState({.btState = 3, .rateDown = 9}), QStringLiteral("downloading"));
        QCOMPARE(qbitTorrentState({.btState = 3}), QStringLiteral("stalledDL"));
        QCOMPARE(qbitTorrentState({.btState = 5, .complete = true, .rateUp = 1}), QStringLiteral("uploading"));
        QCOMPARE(qbitTorrentState({.btState = 4, .complete = true}), QStringLiteral("stalledUP"));
        // the seed limit paused it: what lets Arr remove it
        QCOMPARE(qbitTorrentState({.btState = 4, .paused = true, .complete = true}), QStringLiteral("pausedUP"));
        QCOMPARE(qbitTorrentState({.btState = 7}), QStringLiteral("pausedDL"));
        QCOMPARE(qbitTorrentState({.btState = 2}), QStringLiteral("metaDL"));
        QCOMPARE(qbitTorrentState({.btState = 1, .complete = true}), QStringLiteral("checkingUP"));
        QCOMPARE(qbitTorrentState({.btState = 0}), QStringLiteral("queuedDL"));
        QCOMPARE(qbitTorrentState({.btState = 9}), QStringLiteral("moving"));
        QCOMPARE(qbitTorrentState({.btState = 3, .paused = true, .error = true}), QStringLiteral("error"));
    }

    void qbitTorrentHashAndLimits()
    {
        QCOMPARE(qbitTorrentHash(QString(40, u'A'), QString(64, u'b')), QString(40, u'a'));
        QCOMPARE(qbitTorrentHash({}, QString(64, u'B')), QString(40, u'b'));
        QCOMPARE(qbitLimit(0, 1.5), -2.0);
        QCOMPARE(qbitLimit(1, 1.5), -1.0);
        QCOMPARE(qbitLimit(2, 1.5), 1.5);
        QCOMPARE(btLimit(-2, 100, 1), (std::pair<int, int>{0, 0}));
        QCOMPARE(btLimit(-1, 100, 1), (std::pair<int, int>{1, 0}));
        QCOMPARE(btLimit(1.5, 100, 1), (std::pair<int, int>{2, 150}));
        QCOMPARE(btLimit(0, 100, 1), (std::pair<int, int>{2, 1}));   // 0 = stop at once, not "none"
    }

    void categories_mapToEd2kTypes()
    {
        QCOMPARE(ed2kTypeForCategories({5000, 5030, 5040}), QStringLiteral("Video"));
        QCOMPARE(ed2kTypeForCategories({2000, 5000}), QStringLiteral("Video"));
        QCOMPARE(ed2kTypeForCategories({3000}), QStringLiteral("Audio"));
        QCOMPARE(ed2kTypeForCategories({7020}), QStringLiteral("Doc"));
        QCOMPARE(ed2kTypeForCategories({3000, 5000}), QString());
        QCOMPARE(ed2kTypeForCategories({}), QString());
        QCOMPARE(parseCategories(QStringLiteral("5030, 5040,x,5030")), (QList<int>{5030, 5040}));
    }

    void categoryForResult_prefersTheRequestedGroup()
    {
        QCOMPARE(categoryForResult(QStringLiteral("Show.S01E02.mkv"), {2000, 5030}), 5030);
        QCOMPARE(categoryForResult(QStringLiteral("Movie.2019.mkv"), {2040, 5030}), 2040);
        QCOMPARE(categoryForResult(QStringLiteral("Show.S01E02.mkv"), {}), 5000);
        QCOMPARE(categoryForResult(QStringLiteral("Movie.2019.mkv"), {}), 2000);
        QCOMPARE(categoryForResult(QStringLiteral("whatever.mkv"), {5040}), 5040);
        QCOMPARE(categoryForResult(QStringLiteral("Show_1x02.mkv"), {}), 5000);
    }

    void tvQuery_addsSeasonAndEpisode()
    {
        QCOMPARE(tvQuery(QStringLiteral("Show"), QStringLiteral("1"), QStringLiteral("2")), QStringLiteral("Show S01E02"));
        QCOMPARE(tvQuery(QStringLiteral("Show"), QStringLiteral("3"), QString()), QStringLiteral("Show S03"));
        QCOMPARE(tvQuery(QStringLiteral("Show"), QString(), QString()), QStringLiteral("Show"));
    }

    void nameMatchesQuery_needsEveryWord()
    {
        QVERIFY(nameMatchesQuery(QStringLiteral("The.Show.S01E02.720p.mkv"), QStringLiteral("the show S01E02")));
        QVERIFY(!nameMatchesQuery(QStringLiteral("The.Show.S01E03.mkv"), QStringLiteral("the show S01E02")));
        QCOMPARE(releaseTitle(QStringLiteral("The.Show.S01E02.720p.mkv")), QStringLiteral("The.Show.S01E02.720p"));
    }

    void torznabFeed_carriesMagnetAndAttrs()
    {
        TorznabItem item;
        item.title = QStringLiteral("The.Show.S01E02");
        item.fileName = QStringLiteral("The.Show.S01E02.mkv");
        item.hashHex = kMd4;
        item.size = 1234;
        item.category = 5030;
        item.seeders = 2;
        item.peers = 7;
        item.published = QDateTime(QDate(2026, 11, 28), QTime(10, 0), QTimeZone::UTC);
        const QByteArray xml = torznabFeed({item}, QStringLiteral("http://h/torznab/api"));

        QXmlStreamReader r(xml);
        QMap<QString, QStringList> attrs;
        QString enclosure, pubDate;
        while (!r.atEnd()) {
            if (r.readNext() != QXmlStreamReader::StartElement)
                continue;
            if (r.name() == QLatin1StringView("attr"))
                attrs[r.attributes().value(QStringLiteral("name")).toString()]
                    << r.attributes().value(QStringLiteral("value")).toString();
            else if (r.name() == QLatin1StringView("enclosure"))
                enclosure = r.attributes().value(QStringLiteral("url")).toString();
            else if (r.name() == QLatin1StringView("pubDate"))
                pubDate = r.readElementText();
        }
        QVERIFY2(!r.hasError(), qPrintable(r.errorString()));
        QCOMPARE(attrs.value(QStringLiteral("infohash")), QStringList{kMd4 + QStringLiteral("00000000")});
        QCOMPARE(attrs.value(QStringLiteral("seeders")), QStringList{QStringLiteral("2")});
        QCOMPARE(attrs.value(QStringLiteral("category")), (QStringList{QStringLiteral("5030"), QStringLiteral("5000")}));
        QCOMPARE(pubDate, QStringLiteral("Sat, 28 Nov 2026 10:00:00 +0000"));
        const auto ref = parseArrLink(enclosure);
        QVERIFY(ref);
        QCOMPARE(ref->size, quint64(1234));
    }

    void torznabCapsAndError_areXml()
    {
        QXmlStreamReader caps(torznabCaps());
        while (!caps.atEnd())
            caps.readNext();
        QVERIFY(!caps.hasError());
        QVERIFY(torznabError(100, QStringLiteral("bad")).contains("code=\"100\""));
    }

    void episodesInName_readsTheUsualForms()
    {
        using E = QList<Episode>;
        QCOMPARE(episodesInName(QStringLiteral("Show.S01E05.mkv")), (E{{1, 5}}));
        QCOMPARE(episodesInName(QStringLiteral("show s1e5.avi")), (E{{1, 5}}));
        QCOMPARE(episodesInName(QStringLiteral("Show_1x05_[x264].avi")), (E{{1, 5}}));
        QCOMPARE(episodesInName(QStringLiteral("Show.S01E05E06.mkv")), (E{{1, 5}, {1, 6}}));
        QCOMPARE(episodesInName(QStringLiteral("Show.S01E05-07.mkv")), (E{{1, 5}, {1, 6}, {1, 7}}));
        QCOMPARE(episodesInName(QStringLiteral("Show.S01E05-720p.mkv")), (E{{1, 5}}));
        QCOMPARE(episodesInName(QStringLiteral("Clip.1920x1080.x264.mkv")), E{});
    }

    void searchExpression_asksBothEpisodeForms()
    {
        WantedTerm t{.title = QStringLiteral("The Show"), .category = 5000, .episodes = {{1, 5}}};
        QCOMPARE(searchExpression(t), QStringLiteral("the show (S01E05 OR 1x05)"));
        // the parser refuses more than ten operators: never build one it would refuse
        for (int e = 6; e < 30; ++e) {
            QVERIFY2(searchExpressionError(searchExpression(t), SearchType::Kademlia).isEmpty(),
                     qPrintable(searchExpression(t)));
            t.episodes.append({1, e});
        }
        QCOMPARE(searchExpression(t), QStringLiteral("the show"));
        // no Kad keyword in the title: the episode is the keyword
        const WantedTerm shortTitle{.title = QStringLiteral("24"), .category = 5000, .episodes = {{1, 5}, {1, 6}}};
        QCOMPARE(searchExpression(shortTitle), QStringLiteral("24 S01E05"));
        // apostrophe words are spelled in several ways: matched here, not asked for
        QCOMPARE(searchExpression({.title = QStringLiteral("Ana's Show"), .category = 2000, .year = 2009}),
                 QStringLiteral("show 2009"));
        // no operator slips in from a title
        QCOMPARE(searchExpression({.title = QStringLiteral("Truth OR -Dare"), .category = 2000}),
                 QStringLiteral("truth dare"));
    }

    void nameMatchesWanted_titleAndEpisode()
    {
        const WantedTerm t{.title = QStringLiteral("Ana's Show"), .category = 5000, .episodes = {{1, 5}, {2, 1}}};
        for (const char* name : {"Anas.Show.S01E05.mkv", "Ana's Show - 1x05.avi", "ana s show s2e1.mkv",
                                 "Ana\u2019s Show 2x01.mkv"})
            QVERIFY2(nameMatchesWanted(QString::fromUtf8(name), t), name);
        QVERIFY(!nameMatchesWanted(QStringLiteral("Anas.Show.S01E06.mkv"), t));
        QVERIFY(!nameMatchesWanted(QStringLiteral("Other.Show.S01E05.mkv"), t));
        const WantedTerm m{.title = QStringLiteral("My Movie"), .category = 2000, .year = 2009};
        QVERIFY(nameMatchesWanted(QStringLiteral("My.Movie.(Director,2009).mkv"), m));
        QVERIFY(!nameMatchesWanted(QStringLiteral("My.Movie.2010.mkv"), m));
    }

    void nameIsCertain_isStricter()
    {
        const WantedTerm m{.title = QStringLiteral("My Movie"), .category = 2000, .year = 2009};
        QVERIFY(nameIsCertain(QStringLiteral("My.Movie.2009.mkv"), m));
        QVERIFY(nameIsCertain(QStringLiteral("[Grp] My Movie (Director,2009).mkv"), m));
        QVERIFY(!nameIsCertain(QStringLiteral("My.Movie.Returns.2009.mkv"), m));
        QVERIFY(!nameIsCertain(QStringLiteral("Not.My.Movie.2009.mkv"), m));
        const WantedTerm t{.title = QStringLiteral("Show"), .category = 5000, .year = 2005, .episodes = {{1, 5}}};
        QVERIFY(nameIsCertain(QStringLiteral("Show.S01E05.mkv"), t));
        QVERIFY(nameIsCertain(QStringLiteral("Show (2005) - 1x05.mkv"), t));
        QVERIFY(!nameIsCertain(QStringLiteral("Show.1963.S01E05.mkv"), t));   // the older one
        QVERIFY(!nameIsCertain(QStringLiteral("Show.Extra.S01E05.mkv"), t));
    }

    void withYearAfterTitle_movesTheYear()
    {
        const WantedTerm m{.title = QStringLiteral("My Movie"), .category = 2000, .year = 2009};
        const auto fixed = [&m](const char* name) { return withYearAfterTitle(QString::fromUtf8(name), m); };
        QCOMPARE(fixed("My.Movie.(Director,2009).DVDRip"), QStringLiteral("My.Movie.(2009).(Director).DVDRip"));
        QCOMPARE(fixed("My Movie [2009, Director, USA]"), QStringLiteral("My Movie (2009) (Director, USA)"));
        for (const char* same : {"My.Movie.(2009).DVDRip", "My.Movie.2009.DVDRip", "My.Movie.Returns.(X,2009)",
                                 "My.Movie.(Director,2010)", "Other.(X,2009)"})
            QCOMPARE(fixed(same), QString::fromUtf8(same));
    }

    void termsFromAQuery()
    {
        const auto tv = termForEpisode(QStringLiteral("Doctor Who 2005"), QStringLiteral("1"), QStringLiteral("5"));
        QVERIFY(tv);
        QCOMPARE(tv->title, QStringLiteral("Doctor Who"));
        QCOMPARE(tv->year, 2005);
        QCOMPARE(termForEpisode(QStringLiteral("Space 1999"), QStringLiteral("1"), QStringLiteral("5"))->title,
                 QStringLiteral("Space 1999"));
        QVERIFY(!termForEpisode(QStringLiteral("Show"), QStringLiteral("1"), QString()));
        QVERIFY(!termForEpisode(QString(), QStringLiteral("1"), QStringLiteral("5")));
        QCOMPARE(termForMovie(QStringLiteral("My Movie 2009"))->year, 2009);
        QVERIFY(!termForMovie(QStringLiteral("My Movie")));
    }

    void sonarrMissing_onePerSeries()
    {
        const QByteArray json = R"x({"page":1,"records":[
            {"seasonNumber":1,"episodeNumber":2,"monitored":true,
             "series":{"title":"The Show (2005)","year":2005,"imdbId":"tt0436992"}},
            {"seasonNumber":1,"episodeNumber":3,"monitored":true,"series":{"title":"The Show (2005)","year":2005}},
            {"seasonNumber":2,"episodeNumber":10,"monitored":false,"series":{"title":"Other"}},
            {"seasonNumber":3,"episodeNumber":4,"series":{}},
            {"seasonNumber":1,"episodeNumber":1,"series":{"title":"24"}},
            {"seasonNumber":1,"episodeNumber":2,"series":{"title":"24"}}]})x";
        const auto terms = parseSonarrMissing(QJsonDocument::fromJson(json), QStringLiteral("Sonarr"));
        QCOMPARE(terms.size(), 3);   // "24" has no keyword: one per episode
        QCOMPARE(terms.first().title, QStringLiteral("The Show"));
        QCOMPARE(terms.first().episodes, (QList<Episode>{{1, 2}, {1, 3}}));
        QCOMPARE(terms.first().imdbId, QStringLiteral("0436992"));
        QCOMPARE(terms.first().category, 5000);
    }

    void radarrMovies_onlyMissingAndAvailable()
    {
        const QByteArray json = R"([
            {"title":"Wanted","year":2019,"monitored":true,"hasFile":false,"isAvailable":true,"imdbId":"tt123"},
            {"title":"Have","year":2018,"monitored":true,"hasFile":true,"isAvailable":true},
            {"title":"Later","year":2030,"monitored":true,"hasFile":false,"isAvailable":false},
            {"title":"Ignored","year":2017,"monitored":false,"hasFile":false}])";
        const auto terms = parseRadarrMovies(QJsonDocument::fromJson(json), QStringLiteral("Radarr"), 10);
        QCOMPARE(terms.size(), 1);
        QCOMPARE(searchExpression(terms.first()), QStringLiteral("wanted 2019"));
        QCOMPARE(terms.first().imdbId, QStringLiteral("123"));
        QCOMPARE(terms.first().category, 2000);
    }

    void searchOrder_walksTheWholeList()
    {
        QList<WantedTerm> all;
        for (int i = 0; i < 30; ++i)
            all.append({.title = QStringLiteral("series %1").arg(i), .category = 5000,
                        .source = QStringLiteral("S"), .episodes = {{1, 1}}});
        all.append({.title = QStringLiteral("movie"), .category = 2000, .source = QStringLiteral("R")});
        QHash<QString, qint64> at;
        QSet<QString> searched;
        qint64 clock = 0;
        // four polls that each get ten titles in: nothing waits behind the first ones
        for (int poll = 0; poll < 4; ++poll) {
            const auto order = ArrSearchBridge::searchOrder(all, [&at](const WantedTerm& t) { return at.value(t.key()); });
            QCOMPARE(order.size(), all.size());
            if (poll == 0)
                QCOMPARE(order.at(1).title, QStringLiteral("movie"));   // instances take turns
            for (int i = 0; i < 10; ++i) {
                at[order.at(i).key()] = ++clock;
                searched.insert(order.at(i).key());
            }
        }
        QCOMPARE(searched.size(), all.size());
    }

    void torznabFeed_namesTheFileTwiceAndTheMovie()
    {
        TorznabItem a{.title = QStringLiteral("a"), .hashHex = kMd4, .fileName = QStringLiteral("a.mkv"), .size = 1};
        TorznabItem b = a;
        b.guid = kMd4 + QStringLiteral("-0011");
        b.imdbId = QStringLiteral("0436992");
        const QByteArray xml = torznabFeed({a, b}, QStringLiteral("http://h"), 100, 250);
        QVERIFY(xml.contains(QByteArray(">" + kMd4.toLatin1() + "</guid>")));
        QVERIFY(xml.contains(QByteArray(">" + kMd4.toLatin1() + "-0011</guid>")));
        QCOMPARE(xml.count("name=\"imdb\" value=\"0436992\""), 1);
        QVERIFY(xml.contains("offset=\"100\" total=\"250\""));
    }

    void gluetun_parsesBothPortShapes()
    {
        QCOMPARE(parseGluetunPort(R"({"port":51413})"), quint16(51413));
        QCOMPARE(parseGluetunPort(R"({"ports":[40000,40001]})"), quint16(40000));
        QCOMPARE(parseGluetunPort(R"({"port":0})"), quint16(0));
        QCOMPARE(parseGluetunPort("not json"), quint16(0));
        QCOMPARE(parseGluetunStatus(R"({"status":"running"})"), QStringLiteral("running"));
        QCOMPARE(parseGluetunPublicIp(R"({"public_ip":"198.51.100.7"})"), QStringLiteral("198.51.100.7"));
    }
};

QTEST_GUILESS_MAIN(tst_ArrCompat)
#include "tst_ArrCompat.moc"
