/// @file tst_IndexerParse.cpp
/// @brief The newznab / torznab readers, over recorded XML.
///
/// Every case here is a trap that cost something to find, not a smoke test:
/// an error document that arrives with HTTP 200, a `size` attribute that
/// disagrees with `<enclosure length>`, caps booleans spelled "yes", and an
/// attribute namespace under a prefix the spec never promised.

#include "utils/BackgroundFileWriter.h"
#include "IndexerCaps.h"
#include "IndexerResult.h"
#include "PasswordFlagStore.h"

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>
#include <QTimeZone>

using namespace eMule::indexer;


// NOTE: the XML fixtures live *below* the Q_OBJECT class on purpose. moc's
// preprocessor does not understand C++11 raw strings, and a raw string above a
// Q_OBJECT class makes it emit a zero-byte .moc — which fails at link time as
// "missing vtable", pointing nowhere near the cause.

class tst_IndexerParse : public QObject {
    Q_OBJECT

private slots:
    // -- caps -----------------------------------------------------------------
    void caps_readsLimitsModesAndCategories();
    void caps_treatsYesAsTrue();
    void caps_aModeWithNoParamsAcceptsTheBasics();
    void caps_resolvesASubcategoryName();

    // -- errors ---------------------------------------------------------------
    void error_isDetectedDespiteAnHttp200();
    void error_fallsBackToTheCodeWithNoDescription();
    void search_reportsAnErrorDocumentInsteadOfZeroRows();

    // -- search ---------------------------------------------------------------
    void search_torrentIdFromHashOrMagnet();
    void search_readsTitleSizeDateAndAttrs();
    void search_prefersTheSizeAttrOverTheEnclosureLength();
    void search_readsAnRfc822PubDate();
    void search_readsAnIsoPubDate();
    void search_bindsAttrsUnderAnUnexpectedPrefix();
    void search_readsTorznabFields();
    void search_skipsAnItemWithNoDownloadUrl();
    void search_keepsAMagnetOnlyRow();
    void tracker_nyaaFeedIsTorrent();
    void tracker_showRssMagnetLinkIsTorrent();
    void tracker_ezRssNestedTorrentIsRead();
    void tracker_bittorrentEnclosureTypeIsTorrent();
    void tracker_magnetInGuidOnlyIsKept();
    void tracker_plainNzbFeedStaysUsenet();
    void fileLinks_areDownloadsWhenAsked();
    void humanSize_readsUnits();
    void torrentSniff_tellsTorrentFromNzb();
    void search_dedupKeyIgnoresCase();
    void search_classifiesThePasswordAttr();
    void passwordFlag_skipsAValueOnMostRows();
    void passwordFlag_boundsItsCounts();
    void passwordFlagStore_keepsCountsAndNoText();
    void search_takesABracedPasswordOutOfTheTitle();

    // -- usenet-crawler -------------------------------------------------------
    void usenetCrawler_capsIsFullyReadable();
    void usenetCrawler_searchIsFullyReadable();
};

namespace {

const QByteArray kCaps = R"(<?xml version="1.0" encoding="UTF-8"?>
<caps>
  <server version="1.1" title="Test Indexer"/>
  <limits max="100" default="50"/>
  <searching>
    <search available="yes" supportedParams="q"/>
    <tv-search available="yes" supportedParams="q,season,ep"/>
    <movie-search available="no" supportedParams="q,imdbid"/>
    <audio-search available="no" supportedParams=""/>
  </searching>
  <categories>
    <category id="2000" name="Movies">
      <subcat id="2040" name="HD"/>
      <subcat id="2030" name="SD"/>
    </category>
    <category id="5000" name="TV"/>
  </categories>
</caps>)";

/// A normal newznab answer. Note the deliberate disagreement on item 1: the
/// attr says 734003200, the enclosure says 12345 — real indexers put the size of
/// the .nzb itself in the enclosure.
const QByteArray kSearch = R"(<?xml version="1.0" encoding="UTF-8"?>
<rss version="2.0" xmlns:newznab="http://www.newznab.com/DTD/2010/feeds/attributes/">
  <channel>
    <newznab:response offset="0" total="217"/>
    <item>
      <title>Some.Release.2160p.WEB.H265</title>
      <guid isPermaLink="false">abc123</guid>
      <link>https://indexer.example/details/abc123</link>
      <pubDate>Mon, 25 Aug 2026 11:30:00 +0000</pubDate>
      <enclosure url="https://indexer.example/getnzb/abc123.nzb?apikey=SEKRIT"
                 length="12345" type="application/x-nzb"/>
      <newznab:attr name="size" value="734003200"/>
      <newznab:attr name="category" value="2000"/>
      <newznab:attr name="category" value="2040"/>
      <newznab:attr name="grabs" value="42"/>
      <newznab:attr name="language" value="English, French"/>
      <newznab:attr name="language" value="eng"/>
      <newznab:attr name="subs" value="English - German"/>
      <newznab:attr name="resolution" value="1920x800 2.40:1"/>
      <newznab:attr name="files" value="97"/>
      <newznab:attr name="password" value="0"/>
      <newznab:attr name="group" value="alt.binaries.test"/>
    </item>
    <item>
      <title>Locked.Release</title>
      <guid isPermaLink="false">def456</guid>
      <enclosure url="https://indexer.example/getnzb/def456.nzb" length="900" type="application/x-nzb"/>
      <newznab:attr name="password" value="1"/>
    </item>
  </channel>
</rss>)";

/// The two documents usenet-crawler actually emits, copied verbatim from
/// usenet-crawler/pkg/newznab/testdata/.
///
/// They are here so that a change on either side breaks a build rather than a
/// user's search. The Go side pins them with a golden test; when that test fails,
/// the new bytes are regenerated with `go test ./pkg/newznab -update` and pasted
/// below. This is the only thing that crosses between the two projects: a test
/// vector, parsed here by a different language and a different compiler from the
/// one that wrote it — which is what makes it capable of disagreeing with us.
const QByteArray kUsenetCrawlerCaps = R"(<?xml version="1.0" encoding="UTF-8"?>
<caps>
  <server version="1.0" title="usenet-crawler" strapline="a crawl of the binary groups" email="nobody@example.invalid" url="http://indexer.example.invalid"/>
  <limits max="100" default="100"/>
  <retention days="3000"/>
  <registration available="no" open="no"/>
  <searching>
    <search available="yes" supportedParams="q,cat,limit,offset,maxage,minsize,maxsize,group,extended"/>
    <tv-search available="yes" supportedParams="q,cat,limit,offset,maxage,season,ep,extended"/>
    <movie-search available="yes" supportedParams="q,cat,limit,offset,maxage,extended"/>
    <audio-search available="no"/>
    <book-search available="no"/>
  </searching>
  <categories>
    <category id="2000" name="Movies">
      <subcat id="2040" name="HD"/>
    </category>
    <category id="5000" name="TV">
      <subcat id="5040" name="HD"/>
    </category>
    <category id="6000" name="XXX">
      <subcat id="6040" name="x264"/>
    </category>
  </categories>
</caps>
)";

const QByteArray kUsenetCrawlerSearch = R"(<?xml version="1.0" encoding="UTF-8"?>
<rss version="2.0" xmlns:atom="http://www.w3.org/2005/Atom" xmlns:newznab="http://www.newznab.com/DTD/2010/feeds/attributes/">
<channel>
  <atom:link href="http://indexer.example.invalid/api" rel="self" type="application/rss+xml"/>
  <title>usenet-crawler</title>
  <description>usenet-crawler API results</description>
  <link>http://indexer.example.invalid/</link>
  <language>en-gb</language>
  <webMaster>nobody@example.invalid (usenet-crawler)</webMaster>
  <newznab:response offset="0" total="1"/>
  <item>
    <title>A.Tv.Show.S06E05.1080p.WEB-DL "special" &amp; &lt;friends&gt;</title>
    <guid isPermaLink="false">ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789</guid>
    <link>http://indexer.example.invalid/getnzb/ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789.nzb</link>
    <pubDate>Tue, 23 Jun 2026 09:30:00 +0000</pubDate>
    <category>TV &gt; HD</category>
    <description>A.Tv.Show.S06E05.1080p.WEB-DL "special" &amp; &lt;friends&gt;</description>
    <enclosure url="http://indexer.example.invalid/getnzb/ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789.nzb" length="4294967295" type="application/x-nzb"/>
    <newznab:attr name="category" value="5000"/>
    <newznab:attr name="category" value="5040"/>
    <newznab:attr name="size" value="4294967295"/>
    <newznab:attr name="files" value="42"/>
    <newznab:attr name="poster" value="yenc@power-post"/>
    <newznab:attr name="group" value="alt.binaries.teevee"/>
    <newznab:attr name="coverurl" value="https://indexer.example.invalid/covers/tv/123.jpg"/>
    <newznab:attr name="grabs" value="7"/>
    <newznab:attr name="comments" value="0"/>
    <newznab:attr name="password" value="0"/>
    <newznab:attr name="usenetdate" value="Mon, 22 Jun 2026 06:54:22 +0000"/>
    <newznab:attr name="completion" value="100"/>
    <newznab:attr name="parts" value="12345"/>
    <newznab:attr name="catalogid" value="nzb:ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789"/>
  </item>
</channel>
</rss>
)";

} // namespace

// ---------------------------------------------------------------------------
// caps
// ---------------------------------------------------------------------------

void tst_IndexerParse::caps_readsLimitsModesAndCategories()
{
    QString error;
    const IndexerCaps caps = parseIndexerCaps(kCaps, error);

    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(caps.serverTitle, QStringLiteral("Test Indexer"));
    QCOMPARE(caps.limitMax, 100);
    QCOMPARE(caps.limitDefault, 50);
    QCOMPARE(caps.categories.size(), 2);
    QCOMPARE(caps.categories.at(0).subcategories.size(), 2);
    QVERIFY(caps.probedAt.isValid());
}

void tst_IndexerParse::caps_treatsYesAsTrue()
{
    // The caps schema spells its booleans as words. A naive toBool() reads
    // available="yes" as false and greys out every search field the indexer
    // actually supports.
    QString error;
    const IndexerCaps caps = parseIndexerCaps(kCaps, error);

    QVERIFY(caps.supportsMode(kModeSearch));
    QVERIFY(caps.supportsMode(kModeTvSearch));
    QVERIFY(!caps.supportsMode(kModeMovieSearch));   // available="no"

    QVERIFY(caps.supportsParam(kModeTvSearch, u"season"));
    QVERIFY(!caps.supportsParam(kModeSearch, u"season"));
    // A mode that is not available supports nothing, whatever it lists.
    QVERIFY(!caps.supportsParam(kModeMovieSearch, u"imdbid"));
}

void tst_IndexerParse::caps_aModeWithNoParamsAcceptsTheBasics()
{
    // An indexer that advertises a mode but lists no supportedParams is saying
    // nothing, not saying no. Reading it as "supports nothing" would leave the
    // search box greyed out on several real indexers.
    const QByteArray xml = R"(<caps><searching><search available="yes"/></searching></caps>)";
    QString error;
    const IndexerCaps caps = parseIndexerCaps(xml, error);

    QVERIFY(caps.supportsMode(kModeSearch));
    QVERIFY(caps.supportsParam(kModeSearch, u"q"));
    QVERIFY(caps.supportsParam(kModeSearch, u"anythingElse"));
}

void tst_IndexerParse::caps_resolvesASubcategoryName()
{
    QString error;
    const IndexerCaps caps = parseIndexerCaps(kCaps, error);

    QCOMPARE(caps.categoryName(2000), QStringLiteral("Movies"));
    QCOMPARE(caps.categoryName(2040), QStringLiteral("HD"));
    QVERIFY(caps.categoryName(9999).isEmpty());
}

// ---------------------------------------------------------------------------
// errors — the ones that arrive looking like success
// ---------------------------------------------------------------------------

void tst_IndexerParse::error_isDetectedDespiteAnHttp200()
{
    // This is the whole reason parseIndexerError() exists and runs first.
    const QByteArray xml =
        R"(<?xml version="1.0"?><error code="100" description="Incorrect user credentials"/>)";
    QCOMPARE(parseIndexerError(xml), QStringLiteral("Incorrect user credentials"));
}

void tst_IndexerParse::error_fallsBackToTheCodeWithNoDescription()
{
    QCOMPARE(parseIndexerError(R"(<error code="910"/>)"),
             QStringLiteral("indexer error 910"));
    // A perfectly good feed is not an error.
    QVERIFY(parseIndexerError(kSearch).isEmpty());
    QVERIFY(parseIndexerError(kCaps).isEmpty());
}

void tst_IndexerParse::search_reportsAnErrorDocumentInsteadOfZeroRows()
{
    const QByteArray xml = R"(<error code="101" description="Account suspended"/>)";
    const IndexerSearchPage page =
        parseIndexerSearch(xml, QStringLiteral("Test"), QStringLiteral("test"));

    QCOMPARE(page.error, QStringLiteral("Account suspended"));
    QVERIFY(page.results.isEmpty());
}

// ---------------------------------------------------------------------------
// search
// ---------------------------------------------------------------------------

void tst_IndexerParse::search_readsTitleSizeDateAndAttrs()
{
    const IndexerSearchPage page =
        parseIndexerSearch(kSearch, QStringLiteral("Test"), QStringLiteral("test"));

    QVERIFY2(page.error.isEmpty(), qPrintable(page.error));
    QCOMPARE(page.results.size(), 2);
    QCOMPARE(page.total, 217);
    QCOMPARE(page.offset, 0);

    const IndexerResult& row = page.results.at(0);
    QCOMPARE(row.title, QStringLiteral("Some.Release.2160p.WEB.H265"));
    QCOMPARE(row.guid, QStringLiteral("abc123"));
    QCOMPARE(row.grabs, 42);
    QCOMPARE(row.audioLanguages, (QStringList{QStringLiteral("en"), QStringLiteral("fr")}));
    QCOMPARE(row.subtitleLanguages, (QStringList{QStringLiteral("en"), QStringLiteral("de")}));
    QCOMPARE(row.videoQuality(), QStringList{QStringLiteral("1080p")});   // the attribute, not the title's
    QCOMPARE(row.files, 97);
    QCOMPARE(row.group, QStringLiteral("alt.binaries.test"));
    QVERIFY(!row.passwordProtected);
    QCOMPARE(row.categoryIds, QList<int>({2000, 2040}));
    QCOMPARE(row.indexerName, QStringLiteral("Test"));
    QCOMPARE(row.id, QStringLiteral("test/abc123"));
    QVERIFY(row.isUsenet());

    // password="1" is protected; anything but "0" is.
    QVERIFY(page.results.at(1).passwordProtected);
}

void tst_IndexerParse::search_prefersTheSizeAttrOverTheEnclosureLength()
{
    // The two disagree in the fixture on purpose: 734003200 in the attr,
    // 12345 in the enclosure. Taking the enclosure would show a 700 MB release
    // as 12 KB.
    const IndexerSearchPage page =
        parseIndexerSearch(kSearch, QStringLiteral("Test"), QStringLiteral("test"));

    QCOMPARE(page.results.at(0).size, 734003200LL);

    // With no attr at all, the enclosure length is all there is.
    QCOMPARE(page.results.at(1).size, 900LL);
}

void tst_IndexerParse::search_readsAnRfc822PubDate()
{
    // The fixture says "Mon, 25 Aug 2026" and 25 August 2026 is a Tuesday. That
    // is deliberate: Qt's RFC2822 parser validates the day name against the date
    // and rejects the whole timestamp when they disagree, and feeds in the wild
    // get it wrong routinely. Rejecting the date over it blanks the Age column,
    // which is the most useful thing about a Usenet result.
    const IndexerSearchPage page =
        parseIndexerSearch(kSearch, QStringLiteral("Test"), QStringLiteral("test"));

    const IndexerResult& row = page.results.at(0);
    QVERIFY(row.published.isValid());
    QCOMPARE(row.published.toUTC().date(), QDate(2026, 8, 25));
    QVERIFY(row.ageDays() >= 0);

    // An item with no date at all reports an unknown age rather than "today".
    QCOMPARE(page.results.at(1).ageDays(), -1);
}

void tst_IndexerParse::search_readsAnIsoPubDate()
{
    // A few indexers emit ISO 8601 rather than RFC 822.
    const QByteArray xml = R"(<?xml version="1.0"?>
<rss version="2.0"><channel><item>
  <title>Iso.Release</title><guid>iso</guid>
  <pubDate>2026-08-25T11:30:00Z</pubDate>
  <enclosure url="https://x.example/iso.nzb" length="10"/>
</item></channel></rss>)";

    const IndexerSearchPage page =
        parseIndexerSearch(xml, QStringLiteral("Test"), QStringLiteral("test"));
    QCOMPARE(page.results.size(), 1);
    QVERIFY(page.results.at(0).published.isValid());
    QCOMPARE(page.results.at(0).published.toUTC().date(), QDate(2026, 8, 25));
}

void tst_IndexerParse::search_bindsAttrsUnderAnUnexpectedPrefix()
{
    // A prefix is a document-local label. Prowlarr, Jackett and NZBHydra2 do not
    // agree on it, and a reader that matched the literal "newznab:" would read
    // zero attributes from this — a feed with titles and no sizes.
    const QByteArray xml = R"(<?xml version="1.0"?>
<rss version="2.0" xmlns:nn="http://www.newznab.com/DTD/2010/feeds/attributes/">
  <channel>
    <item>
      <title>Prefixed.Release</title>
      <guid>zzz</guid>
      <enclosure url="https://indexer.example/z.nzb" length="1" type="application/x-nzb"/>
      <nn:attr name="size" value="4096"/>
      <nn:attr name="grabs" value="7"/>
    </item>
  </channel>
</rss>)";

    const IndexerSearchPage page =
        parseIndexerSearch(xml, QStringLiteral("Test"), QStringLiteral("test"));

    QCOMPARE(page.results.size(), 1);
    QCOMPARE(page.results.at(0).size, 4096LL);
    QCOMPARE(page.results.at(0).grabs, 7);
}

void tst_IndexerParse::search_readsTorznabFields()
{
    // Nothing consumes these yet. They are parsed now so that a BitTorrent
    // module inherits a working reader instead of a second one being written.
    const QByteArray xml = R"(<?xml version="1.0"?>
<rss version="2.0" xmlns:torznab="http://torznab.com/schemas/2015/feed">
  <channel>
    <item>
      <title>Torrent.Release</title>
      <guid>tor1</guid>
      <enclosure url="https://tracker.example/t.torrent" length="10" type="application/x-bittorrent"/>
      <torznab:attr name="size" value="2048"/>
      <torznab:attr name="seeders" value="123"/>
      <torznab:attr name="peers" value="140"/>
      <torznab:attr name="magneturl" value="magnet:?xt=urn:btih:0123456789abcdef"/>
      <torznab:attr name="infohash" value="0123456789abcdef"/>
    </item>
  </channel>
</rss>)";

    const IndexerSearchPage page =
        parseIndexerSearch(xml, QStringLiteral("Tracker"), QStringLiteral("tracker"));

    QCOMPARE(page.results.size(), 1);
    const IndexerResult& row = page.results.at(0);
    QCOMPARE(row.seeders, 123);
    QCOMPARE(row.peers, 140);
    QCOMPARE(row.infoHash, QStringLiteral("0123456789abcdef"));
    // A row with a torrent payload is not Usenet, whatever the account is
    // configured as — an aggregator answers one query with both kinds.
    QVERIFY(!row.isUsenet());
}

void tst_IndexerParse::search_keepsAMagnetOnlyRow()
{
    // public trackers via Jackett: no .torrent, only a magnet or an infohash
    const QByteArray xml = R"(<?xml version="1.0"?>
<rss version="2.0" xmlns:torznab="http://torznab.com/schemas/2015/feed"><channel>
  <item><title>Magnet.Only</title><guid>m1</guid>
    <torznab:attr name="magneturl" value="magnet:?xt=urn:btih:aa"/></item>
  <item><title>Hash Only</title><guid>h1</guid>
    <torznab:attr name="infohash" value="0123456789abcdef0123456789abcdef01234567"/></item>
</channel></rss>)";

    const IndexerSearchPage page = parseIndexerSearch(xml, QStringLiteral("T"), QStringLiteral("t"));
    QCOMPARE(page.results.size(), 2);
    QCOMPARE(page.results.at(0).downloadUrl.scheme(), QStringLiteral("magnet"));
    QVERIFY(!page.results.at(0).isUsenet());
    const QString built = page.results.at(1).downloadUrl.toString();
    QVERIFY2(built.startsWith(QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef")), qPrintable(built));
    QVERIFY(built.contains(QStringLiteral("dn=Hash")));
}

void tst_IndexerParse::tracker_nyaaFeedIsTorrent()
{
    // nyaa: <link> is the .torrent, guid a view page, infoHash/size in own namespace
    const QByteArray xml = R"(<?xml version="1.0" encoding="UTF-8"?>
<rss xmlns:atom="http://www.w3.org/2005/Atom" xmlns:nyaa="https://nyaa.si/xmlns/nyaa" version="2.0">
<channel><title>Nyaa - Home - Torrent File RSS</title>
<item>
  <title>[Group] Show - 01 (1080p).mkv</title>
  <link>https://tracker.example/download/123.torrent</link>
  <guid isPermaLink="true">https://tracker.example/view/123</guid>
  <pubDate>Thu, 26 Nov 2026 10:00:00 -0000</pubDate>
  <nyaa:seeders>42</nyaa:seeders>
  <nyaa:leechers>3</nyaa:leechers>
  <nyaa:infoHash>0123456789abcdef0123456789abcdef01234567</nyaa:infoHash>
  <nyaa:size>1.5 GiB</nyaa:size>
</item>
</channel></rss>)";

    const IndexerSearchPage page = parseIndexerSearch(xml, QStringLiteral("Nyaa"), QStringLiteral("nyaa"));
    QVERIFY2(page.error.isEmpty(), qPrintable(page.error));
    QCOMPARE(page.results.size(), 1);
    const IndexerResult& row = page.results.at(0);
    QCOMPARE(row.downloadUrl, QUrl(QStringLiteral("https://tracker.example/download/123.torrent")));
    QCOMPARE(row.infoHash, QStringLiteral("0123456789abcdef0123456789abcdef01234567"));
    QCOMPARE(row.seeders, 42);
    QCOMPARE(row.size, qint64(1.5 * 1024 * 1024 * 1024));
    QCOMPARE(row.payload, IndexerPayload::Torrent);
    QVERIFY(!row.isUsenet());
}

void tst_IndexerParse::tracker_showRssMagnetLinkIsTorrent()
{
    // showRSS style: magnet in <link> and enclosure, tv:info_hash
    const QByteArray xml = R"(<?xml version="1.0" encoding="UTF-8"?>
<rss version="2.0" xmlns:tv="https://showrss.example/tv"><channel>
<item>
  <title>Show S01E02 720p</title>
  <link>magnet:?xt=urn:btih:ABCDEF0123456789ABCDEF0123456789ABCDEF01&amp;dn=Show</link>
  <guid isPermaLink="false">ABCDEF0123456789ABCDEF0123456789ABCDEF01</guid>
  <tv:info_hash>ABCDEF0123456789ABCDEF0123456789ABCDEF01</tv:info_hash>
  <enclosure url="magnet:?xt=urn:btih:ABCDEF0123456789ABCDEF0123456789ABCDEF01&amp;dn=Show" length="0" type="application/x-bittorrent"/>
</item>
</channel></rss>)";

    const IndexerSearchPage page = parseIndexerSearch(xml, QStringLiteral("S"), QStringLiteral("s"));
    QCOMPARE(page.results.size(), 1);
    const IndexerResult& row = page.results.at(0);
    QCOMPARE(row.downloadUrl.scheme(), QStringLiteral("magnet"));
    QCOMPARE(row.magnetUrl, row.downloadUrl);
    QCOMPARE(row.infoHash, QStringLiteral("ABCDEF0123456789ABCDEF0123456789ABCDEF01"));
    QVERIFY(!row.isUsenet());
}

void tst_IndexerParse::tracker_ezRssNestedTorrentIsRead()
{
    const QByteArray xml = R"(<?xml version="1.0"?>
<rss version="2.0"><channel>
<item>
  <title>Distro 24.04 ISO</title>
  <link>https://tracker.example/details/9</link>
  <guid>ez-9</guid>
  <torrent xmlns="http://xmlns.ezrss.it/0.1/">
    <fileName>distro.iso.torrent</fileName>
    <contentLength>3221225472</contentLength>
    <infoHash>FEDCBA9876543210FEDCBA9876543210FEDCBA98</infoHash>
    <magnetURI><![CDATA[magnet:?xt=urn:btih:FEDCBA9876543210FEDCBA9876543210FEDCBA98]]></magnetURI>
    <trackers><group order="random"><tracker>udp://t.example:80</tracker></group></trackers>
  </torrent>
</item>
</channel></rss>)";

    const IndexerSearchPage page = parseIndexerSearch(xml, QStringLiteral("E"), QStringLiteral("e"));
    QCOMPARE(page.results.size(), 1);
    const IndexerResult& row = page.results.at(0);
    QCOMPARE(row.size, qint64(3221225472LL));
    QCOMPARE(row.infoHash, QStringLiteral("FEDCBA9876543210FEDCBA9876543210FEDCBA98"));
    QVERIFY(row.magnetUrl.toString().startsWith(QStringLiteral("magnet:?xt=urn:btih:FEDCBA")));
    // <link> is a details page: the magnet is what gets grabbed
    QCOMPARE(row.downloadUrl, row.magnetUrl);
    QVERIFY(!row.isUsenet());
}

void tst_IndexerParse::tracker_bittorrentEnclosureTypeIsTorrent()
{
    // private tracker: download.php link, no .torrent suffix, only the type says so
    const QByteArray xml = R"(<?xml version="1.0"?>
<rss version="2.0"><channel>
<item><title>Private.Release</title><guid>p1</guid>
  <enclosure url="https://tracker.example/download.php?id=7&amp;passkey=x" length="2048" type="application/x-bittorrent"/>
</item>
<item><title>Suffix.Only</title><guid>p2</guid>
  <link>https://tracker.example/dl/8/Suffix.Only.TORRENT?passkey=x</link>
</item>
</channel></rss>)";

    const IndexerSearchPage page = parseIndexerSearch(xml, QStringLiteral("P"), QStringLiteral("p"));
    QCOMPARE(page.results.size(), 2);
    QCOMPARE(page.results.at(0).payload, IndexerPayload::Torrent);
    QCOMPARE(page.results.at(0).size, qint64(2048));
    QCOMPARE(page.results.at(1).payload, IndexerPayload::Torrent);

    // details-page <link> plus a bare hash: magnet built from the hash
    const QByteArray hashOnly = R"(<?xml version="1.0"?>
<rss version="2.0" xmlns:nyaa="https://nyaa.si/xmlns/nyaa"><channel>
<item><title>Hash.Row</title><guid>h1</guid><link>https://tracker.example/view/1</link>
  <nyaa:infoHash>0123456789abcdef0123456789abcdef01234567</nyaa:infoHash></item>
</channel></rss>)";
    const IndexerSearchPage page2 = parseIndexerSearch(hashOnly, QStringLiteral("P"), QStringLiteral("p"));
    QCOMPARE(page2.results.size(), 1);
    QVERIFY(page2.results.at(0).downloadUrl.toString().startsWith(
        QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef")));
}

void tst_IndexerParse::tracker_magnetInGuidOnlyIsKept()
{
    const QByteArray xml = R"(<?xml version="1.0"?>
<rss version="2.0"><channel>
<item><title>Guid.Magnet</title><guid>magnet:?xt=urn:btih:11112222333344445555666677778888aaaabbbb</guid></item>
</channel></rss>)";

    const IndexerSearchPage page = parseIndexerSearch(xml, QStringLiteral("G"), QStringLiteral("g"));
    QCOMPARE(page.results.size(), 1);
    QCOMPARE(page.results.at(0).downloadUrl.scheme(), QStringLiteral("magnet"));
    QVERIFY(!page.results.at(0).isUsenet());
}

void tst_IndexerParse::tracker_plainNzbFeedStaysUsenet()
{
    const QByteArray xml = R"(<?xml version="1.0"?>
<rss version="2.0"><channel>
<item><title>Nzb.Release</title><guid>n1</guid>
  <link>https://indexer.example/details/n1</link>
  <enclosure url="https://indexer.example/getnzb/n1.nzb?r=key" length="500" type="application/x-nzb"/>
</item>
</channel></rss>)";

    const IndexerSearchPage page = parseIndexerSearch(xml, QStringLiteral("N"), QStringLiteral("n"));
    QCOMPARE(page.results.size(), 1);
    QCOMPARE(page.results.at(0).payload, IndexerPayload::Unknown);
    QVERIFY(page.results.at(0).isUsenet());
}

void tst_IndexerParse::fileLinks_areDownloadsWhenAsked()
{
    const QByteArray xml = R"xx(<?xml version="1.0"?>
<rss version="2.0"><channel>
<item><title>Direct</title><guid>g1</guid><link>ed2k://|file|Some%20File.mkv|1000|0123456789ABCDEF0123456789ABCDEF|/</link></item>
<item><title>Post</title><guid>g2</guid><link>https://site.example/post/2</link>
  <description><![CDATA[<a href="ED2K://|file|One.avi|10|11111111111111111111111111111111|h=ABCDEFGHIJKLMNOPQRSTUVWXYZ234567|/">x</a>
  ed2k://%7Cfile%7CTwo.avi%7C20%7C22222222222222222222222222222222%7C/
  (ed3k:file?b3=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa&amp;sz=30&amp;dn=Three%20x.avi).
  ed3k:file?b3=bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbba&amp;sz=30&amp;bt=1 ed2k://|server|1.2.3.4|4661|/]]></description></item>
<item><title>Nzb</title><guid>g3</guid><enclosure url="https://site.example/a.nzb" type="application/x-nzb"/>
  <description>ed2k://|file|Some%20File.mkv|1000|0123456789ABCDEF0123456789ABCDEF|/</description></item>
</channel></rss>)xx";

    const auto page = parseIndexerSearch(xml, QStringLiteral("F"), QStringLiteral("f"), /*fileLinks*/ true);
    QCOMPARE(page.results.size(), 5);
    const auto& direct = page.results.at(0);
    QCOMPARE(direct.title, QStringLiteral("Direct"));
    QCOMPARE(direct.guid, QStringLiteral("g1"));
    QCOMPARE(direct.payload, IndexerPayload::Ed2k);
    QCOMPARE(direct.size, 1000);
    QVERIFY(!direct.isUsenet());
    QVERIFY(direct.downloadUrl.isEmpty());
    QVERIFY(direct.fileLink.startsWith(QStringLiteral("ed2k://|file|")));
    // a post with several files: a row each, named after the file
    QCOMPARE(page.results.at(1).title, QStringLiteral("One.avi"));
    QVERIFY(page.results.at(1).fileLink.startsWith(QStringLiteral("ed2k://|file|")));
    QCOMPARE(page.results.at(2).title, QStringLiteral("Two.avi"));
    QVERIFY(page.results.at(1).guid != page.results.at(2).guid);
    QCOMPARE(page.results.at(3).payload, IndexerPayload::Ed3k);
    QCOMPARE(page.results.at(3).title, QStringLiteral("Three x.avi"));
    QCOMPARE(page.results.at(3).size, 30);
    // an .nzb stays one, whatever its text says
    QVERIFY(page.results.at(4).isUsenet());

    // off: as before
    const auto off = parseIndexerSearch(xml, QStringLiteral("F"), QStringLiteral("f"));
    QVERIFY(std::ranges::all_of(off.results, [](const IndexerResult& r) { return r.fileLink.isEmpty(); }));
}

void tst_IndexerParse::humanSize_readsUnits()
{
    QCOMPARE(parseHumanSize(u"1234"), qint64(1234));
    QCOMPARE(parseHumanSize(u" 700 MiB "), qint64(700) * 1024 * 1024);
    QCOMPARE(parseHumanSize(u"1.5 GB"), qint64(1.5 * 1024 * 1024 * 1024));
    QCOMPARE(parseHumanSize(u"2 TiB"), qint64(2) * 1024 * 1024 * 1024 * 1024);
    QCOMPARE(parseHumanSize(u"1,024 KiB"), qint64(1024) * 1024);
    QCOMPARE(parseHumanSize(u"n/a"), qint64(0));
    QCOMPARE(parseHumanSize(u"12 parsecs"), qint64(0));
}

void tst_IndexerParse::torrentSniff_tellsTorrentFromNzb()
{
    QVERIFY(looksLikeTorrentFile("d8:announce13:udp://t:80/a4:infod4:name1:xee"));
    QVERIFY(!looksLikeTorrentFile("<?xml version=\"1.0\"?><nzb/>"));
    QVERIFY(!looksLikeTorrentFile(""));
}

void tst_IndexerParse::search_skipsAnItemWithNoDownloadUrl()
{
    const QByteArray xml = R"(<?xml version="1.0"?>
<rss version="2.0"><channel>
  <item><title>No.Payload</title><guid>x</guid></item>
  <item><title/><enclosure url="https://x.example/a.nzb" length="1"/></item>
</channel></rss>)";

    const IndexerSearchPage page =
        parseIndexerSearch(xml, QStringLiteral("Test"), QStringLiteral("test"));
    QVERIFY(page.results.isEmpty());
}

void tst_IndexerParse::search_dedupKeyIgnoresCase()
{
    IndexerResult a;
    a.title = QStringLiteral("Some.Release");
    a.size = 100;
    IndexerResult b;
    b.title = QStringLiteral("some.release");
    b.size = 100;
    IndexerResult c;
    c.title = QStringLiteral("Some.Release");
    c.size = 101;

    QCOMPARE(a.dedupKey(), b.dedupKey());
    QVERIFY(a.dedupKey() != c.dedupKey());
}

void tst_IndexerParse::search_classifiesThePasswordAttr()
{
    // The attribute is specified as a flag — 0/1/2 — and "-1" turns up in the
    // wild. But indexers also put the real passphrase in it, so the value has to
    // be classified rather than just compared against "0".
    //
    // The rule: anything that parses as an integer is a flag and never a
    // password ("1" is nobody's passphrase, and using it as one turns a release
    // that would have asked the user into one that fails with "wrong password").
    // Everything else is a candidate, with a length floor for the "n/a" and "?"
    // placeholders.
    const auto rowFor = [](const QString& value) {
        const QString xml =
            QStringLiteral(R"(<?xml version="1.0"?>
<rss xmlns:newznab="http://www.newznab.com/DTD/2010/feeds/attributes/">
 <channel><item>
  <title>Release.Name</title>
  <guid>g1</guid>
  <enclosure url="https://x/1.nzb" length="10"/>
  <newznab:attr name="password" value="%1"/>
 </item></channel></rss>)").arg(value);
        const IndexerSearchPage page = parseIndexerSearch(
            xml.toUtf8(), QStringLiteral("Test"), QStringLiteral("test"));
        return page.results.value(0);
    };

    // Flags: never a password, whatever they say about protection.
    QVERIFY(!rowFor(QStringLiteral("0")).passwordProtected);
    QVERIFY(rowFor(QStringLiteral("0")).password.isEmpty());

    for (const QString& flag : {QStringLiteral("1"), QStringLiteral("2"),
                               QStringLiteral("-1")}) {
        const IndexerResult row = rowFor(flag);
        QVERIFY2(row.passwordProtected, qPrintable(flag));
        QVERIFY2(row.password.isEmpty(), qPrintable(flag));
    }

    // Only a plain "locked" counts for the fake-file verdict; unknowns do not
    QVERIFY(rowFor(QStringLiteral("1")).passwordStated);
    QVERIFY(rowFor(QStringLiteral("10")).passwordStated);
    for (const QString& flag : {QStringLiteral("0"), QStringLiteral("2"), QStringLiteral("-1"),
                               QStringLiteral("255"), QStringLiteral("n/a"), QStringLiteral("s3cretpw")})
        QVERIFY2(!rowFor(flag).passwordStated, qPrintable(flag));

    // Too short to be anything but a placeholder: protected, but nothing usable.
    for (const QString& junk : {QStringLiteral("ab"), QStringLiteral("?"),
                               QStringLiteral("n/a")}) {
        const IndexerResult row = rowFor(junk);
        QVERIFY2(row.passwordProtected, qPrintable(junk));
        QVERIFY2(row.password.isEmpty(), qPrintable(junk));
    }

    // A real one.
    const IndexerResult real = rowFor(QStringLiteral("s3cretpw"));
    QVERIFY(real.passwordProtected);
    QCOMPARE(real.password, QStringLiteral("s3cretpw"));
}

void tst_IndexerParse::passwordFlag_skipsAValueOnMostRows()
{
    // One row per entry; an entry is the flag, or a title carrying {{secret}}.
    const auto pageOf = [](const QStringList& flags) {
        IndexerSearchPage page;
        for (const QString& flag : flags) {
            const QString xml =
                QStringLiteral(R"(<?xml version="1.0"?>
<rss xmlns:newznab="http://www.newznab.com/DTD/2010/feeds/attributes/">
 <channel><item>
  <title>%1</title>
  <guid>g</guid>
  <enclosure url="https://x/1.nzb" length="10"/>
  <newznab:attr name="password" value="%2"/>
 </item></channel></rss>)")
                    .arg(flag.contains(u'{') ? flag : QStringLiteral("Release.Name"),
                         flag.contains(u'{') ? QStringLiteral("255") : flag);
            page.results += parseIndexerSearch(xml.toUtf8(), QStringLiteral("Test"),
                                               QStringLiteral("test")).results;
        }
        return page;
    };
    const auto repeat = [](const QString& flag, int n) { return QStringList(n, flag); };
    const auto marked = [](const IndexerSearchPage& page) {
        int n = 0;
        for (const IndexerResult& row : page.results)
            n += row.passwordProtected ? 1 : 0;
        return n;
    };
    const QString f255 = QStringLiteral("255");
    const QString f1 = QStringLiteral("1");

    // The crawler case: one unknown value on every row.
    {
        PasswordFlagTally tally;
        IndexerSearchPage page = pageOf(repeat(f255, 30));
        tally.apply(page);
        QCOMPARE(marked(page), 0);

        // What was learnt covers a later short page too.
        IndexerSearchPage next = pageOf(repeat(f255, 2));
        tally.apply(next);
        QCOMPARE(marked(next), 0);
    }

    // A rare unknown value still means something.
    {
        PasswordFlagTally tally;
        IndexerSearchPage page = pageOf(repeat(QStringLiteral("0"), 97)
                                        + repeat(QStringLiteral("-1"), 3));
        tally.apply(page);
        QCOMPARE(marked(page), 3);
    }

    // Even "locked" says nothing when every row has it; the verdict follows.
    {
        PasswordFlagTally tally;
        IndexerSearchPage page = pageOf(repeat(f1, 30));
        tally.apply(page);
        QCOMPARE(marked(page), 0);
        QVERIFY(!page.results.at(0).passwordStated);
    }

    // Too few rows to judge a share: only the specified values mark.
    {
        PasswordFlagTally tally;
        IndexerSearchPage page = pageOf(repeat(f255, 4));
        tally.apply(page);
        QCOMPARE(marked(page), 0);

        PasswordFlagTally fresh;
        IndexerSearchPage one = pageOf({f1});
        fresh.apply(one);
        QCOMPARE(marked(one), 1);
        QVERIFY(one.results.at(0).passwordStated);
    }

    // A dominant value and a rare one on the same indexer.
    {
        PasswordFlagTally tally;
        IndexerSearchPage page = pageOf(repeat(f255, 60) + repeat(f1, 5)
                                        + repeat(QStringLiteral("0"), 35));
        tally.apply(page);
        QCOMPARE(marked(page), 5);
        QVERIFY(page.results.at(60).passwordStated);
    }

    // A real passphrase is not a flag: attribute or title, it stays marked.
    {
        PasswordFlagTally tally;
        IndexerSearchPage page = pageOf(repeat(f255, 30)
                                        + QStringList{QStringLiteral("s3cretpw"),
                                                      QStringLiteral("Release{{letmein}}")});
        tally.apply(page);
        QCOMPARE(marked(page), 2);
        QCOMPARE(page.results.at(31).password, QStringLiteral("letmein"));
    }

    // Exactly half is not "most".
    {
        PasswordFlagTally tally;
        IndexerSearchPage page = pageOf(repeat(f255, 20) + repeat(QStringLiteral("0"), 20));
        tally.apply(page);
        QCOMPARE(marked(page), 20);
    }
}

namespace {

/// @p n rows that all carry the flag @p flag ("0" for none).
IndexerSearchPage flagPage(const QString& flag, int n)
{
    IndexerSearchPage page;
    for (int i = 0; i < n; ++i) {
        IndexerResult row;
        row.title = QStringLiteral("Release.Name");
        if (flag != QLatin1String("0")) {
            row.passwordProtected = true;
            row.passwordStated = flag == QLatin1String("1");
            row.passwordFlag = flag;
        }
        page.results.append(row);
    }
    return page;
}

int markedRows(const IndexerSearchPage& page)
{
    int n = 0;
    for (const IndexerResult& row : page.results)
        n += row.passwordProtected ? 1 : 0;
    return n;
}

} // namespace

void tst_IndexerParse::passwordFlag_boundsItsCounts()
{
    // A value per row would grow the counts without end: only the first 32 are kept.
    {
        PasswordFlagTally tally;
        IndexerSearchPage page;
        for (int i = 0; i < 40; ++i)
            page.results += flagPage(QStringLiteral("v%1").arg(i), 1).results;
        tally.apply(page);
        QCOMPARE(tally.counts().size(), qsizetype(PasswordFlagTally::kMaxFlagValues));
        QCOMPARE(tally.rows(), 40);
    }

    // Past the ceiling the counts halve and the share, so the verdict, survives.
    {
        PasswordFlagTally tally;
        IndexerSearchPage page = flagPage(QStringLiteral("255"), PasswordFlagTally::kMaxRows + 2);
        tally.apply(page);
        QCOMPARE(tally.rows(), PasswordFlagTally::kMaxRows / 2 + 1);
        QCOMPARE(tally.counts().value(QStringLiteral("255")), tally.rows());
        IndexerSearchPage next = flagPage(QStringLiteral("255"), 3);
        tally.apply(next);
        QCOMPARE(markedRows(next), 0);
    }

    // Stored nonsense is dropped, not trusted.
    {
        PasswordFlagTally tally;
        tally.restore(100, {{QStringLiteral("a"), 90}, {QStringLiteral("b"), -4},
                            {QStringLiteral("c"), 500}});
        QCOMPARE(tally.counts().size(), qsizetype(1));
        tally.restore(-1, {{QStringLiteral("a"), 1}});
        QCOMPARE(tally.rows(), 0);
        QVERIFY(tally.counts().isEmpty());
    }
}

void tst_IndexerParse::passwordFlagStore_keepsCountsAndNoText()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("PasswordFlags.json"));
    const QString crawler = QStringLiteral("my_crawler");
    const QString other = QStringLiteral("other_indexer");
    const auto readFile = [&path] {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    };

    {
        PasswordFlagStore store(path);
        IndexerSearchPage page = flagPage(QStringLiteral("255"), 30);
        page.results += flagPage(QStringLiteral("n/a"), 2).results;
        store.apply(crawler, page);
        QCOMPARE(markedRows(page), 2);

        // Another indexer starts from nothing: counts are not shared.
        IndexerSearchPage few = flagPage(QStringLiteral("1"), 3);
        store.apply(other, few);
        QCOMPARE(markedRows(few), 3);
    }   // the destructor writes

    // Counts only: no indexer name and no flag text in the file.
    eMule::BackgroundFileWriter::instance().flush();   // saves are queued (report 43)
    const QByteArray stored = readFile();
    QVERIFY(!stored.isEmpty());
    QVERIFY(!stored.contains("crawler"));
    QVERIFY(!stored.contains("other_indexer"));
    QVERIFY(!stored.contains("255"));
    QVERIFY(!stored.contains("n/a"));
    const QJsonObject root = QJsonDocument::fromJson(stored).object();
    QCOMPARE(root.value(QStringLiteral("salt")).toString().size(), qsizetype(32));
    const QJsonObject indexers = root.value(QStringLiteral("indexers")).toObject();
    QCOMPARE(indexers.size(), qsizetype(2));
    for (auto it = indexers.constBegin(); it != indexers.constEnd(); ++it)
        QCOMPARE(it.key().size(), qsizetype(16));

    // A restart knows the indexer at once: a short page needs no fallback...
    {
        PasswordFlagStore store(path);
        IndexerSearchPage page = flagPage(QStringLiteral("255"), 2);
        store.apply(crawler, page);
        QCOMPARE(markedRows(page), 0);

        // ...and the rare value still marks, which the fallback would not do.
        IndexerSearchPage rare = flagPage(QStringLiteral("n/a"), 1);
        store.apply(crawler, rare);
        QCOMPARE(markedRows(rare), 1);

        store.forget(crawler);
    }
    eMule::BackgroundFileWriter::instance().flush();
    const QJsonObject after = QJsonDocument::fromJson(readFile()).object();
    QCOMPARE(after.value(QStringLiteral("indexers")).toObject().size(), qsizetype(1));
    QCOMPARE(after.value(QStringLiteral("salt")), root.value(QStringLiteral("salt")));

    // Forgotten means the fallback again: one row of an unknown value is not marked.
    {
        PasswordFlagStore store(path);
        IndexerSearchPage page = flagPage(QStringLiteral("n/a"), 1);
        store.apply(crawler, page);
        QCOMPARE(markedRows(page), 0);
    }

    // Another installation salts differently, so its ids match nothing here.
    const QString path2 = dir.filePath(QStringLiteral("Second.json"));
    {
        PasswordFlagStore store(path2);
        IndexerSearchPage page = flagPage(QStringLiteral("1"), 3);
        store.apply(other, page);
    }
    eMule::BackgroundFileWriter::instance().flush();
    QFile second(path2);
    QVERIFY(second.open(QIODevice::ReadOnly));
    const QJsonObject root2 = QJsonDocument::fromJson(second.readAll()).object();
    QVERIFY(root2.value(QStringLiteral("salt")) != root.value(QStringLiteral("salt")));
    QVERIFY(!indexers.contains(root2.value(QStringLiteral("indexers")).toObject().keys().value(0)));

    // A broken or foreign file reads as empty and is replaced.
    for (const QByteArray& junk : {QByteArray("{not json"), QByteArray(R"({"version":9})"),
                                   QByteArray(R"({"version":1,"salt":"zz","indexers":7})")}) {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(junk);
        file.close();
        {
            PasswordFlagStore store(path);
            IndexerSearchPage page = flagPage(QStringLiteral("255"), 30);
            store.apply(crawler, page);
            QCOMPARE(markedRows(page), 0);
        }
        eMule::BackgroundFileWriter::instance().flush();
        QCOMPARE(QJsonDocument::fromJson(readFile()).object().value(QStringLiteral("version")).toInt(), 1);
    }
}

void tst_IndexerParse::search_takesABracedPasswordOutOfTheTitle()
{
    // Some indexers carry the passphrase in the title with NZBGet's marker
    // rather than in an attribute. Taken *out* of the title as well as read, or
    // the release is queued under a name with its own password showing.
    const QByteArray xml = R"(<?xml version="1.0"?>
<rss xmlns:newznab="http://www.newznab.com/DTD/2010/feeds/attributes/">
 <channel><item>
  <title>Some.Release.2160p{{letmein}}</title>
  <guid>g1</guid>
  <enclosure url="https://x/1.nzb" length="10"/>
 </item></channel></rss>)";

    const IndexerSearchPage page =
        parseIndexerSearch(xml, QStringLiteral("Test"), QStringLiteral("test"));
    QCOMPARE(page.results.size(), 1);
    QCOMPARE(page.results.at(0).title, QStringLiteral("Some.Release.2160p"));
    QCOMPARE(page.results.at(0).password, QStringLiteral("letmein"));
    QVERIFY(page.results.at(0).passwordProtected);
}

// ---------------------------------------------------------------------------
// usenet-crawler — the documents the sibling crawler emits
// ---------------------------------------------------------------------------

void tst_IndexerParse::usenetCrawler_capsIsFullyReadable()
{
    QString error;
    const IndexerCaps caps = parseIndexerCaps(kUsenetCrawlerCaps, error);

    QVERIFY2(error.isEmpty(), qPrintable(error));

    QCOMPARE(caps.serverTitle, QStringLiteral("usenet-crawler"));
    QCOMPARE(caps.limitMax, 100);
    QCOMPARE(caps.limitDefault, 100);

    // The modes are keyed by the element name, which is also what we send as t=.
    QVERIFY(caps.supportsMode(kModeSearch));
    QVERIFY(caps.supportsMode(kModeTvSearch));
    QVERIFY(caps.supportsMode(kModeMovieSearch));
    QVERIFY(!caps.supportsMode(kModeAudioSearch));
    QVERIFY(!caps.supportsMode(kModeBookSearch));

    // And the parameters our query builder gates on are advertised.
    QVERIFY(caps.supportsParam(kModeTvSearch, u"season"));
    QVERIFY(caps.supportsParam(kModeTvSearch, u"ep"));
    QVERIFY(caps.supportsParam(kModeSearch, u"cat"));
    QVERIFY(caps.supportsParam(kModeSearch, u"maxage"));
    // Not advertised because that crawler does not filter on it, so we must not
    // send it and believe the result was narrowed.
    QVERIFY(!caps.supportsParam(kModeTvSearch, u"imdbid"));

    // The tree resolves both levels, which is what a results list needs to show
    // a heading without a second round trip.
    QCOMPARE(caps.categoryName(5000), QStringLiteral("TV"));
    QCOMPARE(caps.categoryName(5040), QStringLiteral("HD"));
}

void tst_IndexerParse::usenetCrawler_searchIsFullyReadable()
{
    const IndexerSearchPage page = parseIndexerSearch(
        kUsenetCrawlerSearch, QStringLiteral("usenet-crawler"),
        QStringLiteral("usenet_crawler"));

    QVERIFY2(page.error.isEmpty(), qPrintable(page.error));
    QCOMPARE(page.total, 1);
    QCOMPARE(page.offset, 0);
    QCOMPARE(page.results.size(), 1);

    const IndexerResult& row = page.results.at(0);

    // The title round-trips through XML escaping with its punctuation intact.
    QCOMPARE(row.title,
             QStringLiteral("A.Tv.Show.S06E05.1080p.WEB-DL \"special\" & <friends>"));

    // The size attribute and the enclosure length agree, so the pick between
    // them cannot go wrong.
    QCOMPARE(row.size, 4294967295LL);

    QCOMPARE(row.files, 42);
    QCOMPARE(row.grabs, 7);
    QCOMPARE(row.poster, QStringLiteral("yenc@power-post"));
    QCOMPARE(row.group, QStringLiteral("alt.binaries.teevee"));
    QCOMPARE(row.coverUrl, QUrl(QStringLiteral("https://indexer.example.invalid/covers/tv/123.jpg")));

    // Parent then leaf, both present.
    QCOMPARE(row.categoryIds.size(), 2);
    QCOMPARE(row.categoryIds.at(0), 5000);
    QCOMPARE(row.categoryIds.at(1), 5040);

    // password="0" is a flag and never a passphrase.
    QVERIFY(!row.passwordProtected);
    QVERIFY(row.password.isEmpty());

    // usenetdate wins over pubDate, and both parse: the day names are generated
    // from the timestamps rather than separately, so the strict RFC 2822 reader
    // accepts them without the fallback.
    QVERIFY(row.published.isValid());
    QCOMPARE(row.published.toUTC(),
             QDateTime(QDate(2026, 6, 22), QTime(6, 54, 22), QTimeZone::UTC));

    // The download URL is the enclosure's, and it names the release by its own
    // digest — so a row we cached stays valid across a re-crawl of that catalogue.
    QVERIFY(row.downloadUrl.isValid());
    QVERIFY(row.downloadUrl.path().endsWith(QStringLiteral(".nzb")));
    QCOMPARE(row.guid,
             QStringLiteral("ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789"));
}

void tst_IndexerParse::search_torrentIdFromHashOrMagnet()
{
    const QString id = QStringLiteral("bt:v1:0123456789ABCDEF0123456789ABCDEF01234567");
    IndexerResult r;
    QVERIFY(r.torrentId().isEmpty());   // Usenet
    r.infoHash = QStringLiteral(" 0123456789abcdef0123456789abcdef01234567 ");
    QCOMPARE(r.torrentId(), id);

    r.infoHash.clear();
    r.magnetUrl = QUrl(QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&dn=x"));
    QCOMPARE(r.torrentId(), id);
    r.magnetUrl = QUrl(QStringLiteral("magnet:?xt=urn:btih:AERUKZ4JVPG66AJDIVTYTK6N54ASGRLH&dn=x"));   // base32
    QCOMPARE(r.torrentId(), id);
    r.magnetUrl = QUrl(QStringLiteral("magnet:?xt=urn:btih:nonsense"));
    QVERIFY(r.torrentId().isEmpty());
}

QTEST_MAIN(tst_IndexerParse)
#include "tst_IndexerParse.moc"
