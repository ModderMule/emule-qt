/// @file tst_IndexerBlend.cpp
/// @brief The configured indexers in an "All Networks" search: rows, merging, file fetch.

#include "FakeIndexerServer.h"
#include "TestFixtures.h"

#include "IndexerBlend.h"
#include "IndexerSearchList.h"
#include "MetaRowFiles.h"
#include "MetaSearchService.h"

#include "app/AppContext.h"
#include "ipc/CborSerializers.h"
#include "prefs/Preferences.h"
#include "search/SearchFile.h"
#include "search/SearchList.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/Opcodes.h"

#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QUrlQuery>

using namespace eMule;
using namespace eMule::testing;

namespace {

const QString kHash = QStringLiteral("0123456789abcdef0123456789abcdef01234567");

indexer::IndexerResult torrentRow(const QString& id)
{
    indexer::IndexerResult r;
    r.id = id;
    r.indexerName = QStringLiteral("fake");
    r.title = QStringLiteral("Some Release 2026");
    r.size = 700'000'000;
    r.seeders = 12;
    r.categoryIds = {2040};
    r.infoHash = kHash;
    r.downloadUrl = QUrl(QStringLiteral("http://127.0.0.1/dl?apikey=SECRET"));
    return r;
}

SearchParams allNetworks(const QString& text, uint8 blend = kBlendMetaUsenet | kBlendMetaTorrent)
{
    SearchParams p;
    p.type = SearchType::AllNetworks;
    p.expression = text;
    p.blendMeta = blend;
    return p;
}

QByteArray feedXml(const QString& base, bool torrents);

} // namespace

class tst_IndexerBlend : public QObject {
    Q_OBJECT

private slots:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        thePrefs.setConfigDir(m_dir.path());
        theApp.searchList = &m_list;
        (void)MetaSearchService::instance();
    }

    void cleanup()
    {
        m_list.clear();
        indexer::theIndexerSearchList = nullptr;
        m_indexers.reset();
        thePrefs.setIndexers({});
    }

    void cleanupTestCase()
    {
        BackgroundFileWriter::instance().flush();
        theApp.searchList = nullptr;
    }

    void query_mapsTypeAndNotWords()
    {
        QStringList exclude;
        SearchParams p = allNetworks(QStringLiteral("foo bar NOT cam"));
        p.fileType = QStringLiteral(ED2KFTSTR_AUDIO);
        p.minSize = 5;
        const auto q = indexerQueryFor(p, false, exclude);
        QVERIFY(q);
        QCOMPARE(q->text, QStringLiteral("foo bar"));
        QCOMPARE(q->categories, QList<int>{3000});
        QCOMPARE(q->minSize, qint64(5));
        QCOMPARE(exclude, QStringList{QStringLiteral("cam")});
        // no category for pictures, no OR, no eD2K server terms: no quota spent
        p.fileType = QStringLiteral(ED2KFTSTR_IMAGE);
        QVERIFY(!indexerQueryFor(p, false, exclude));
        QVERIFY(!indexerQueryFor(allNetworks(QStringLiteral("a OR b")), true, exclude));
        QVERIFY(!indexerQueryFor(allNetworks(QStringLiteral("ed2k::") + QString(32, u'a')), true, exclude));
    }

    void row_torrentAndNzb()
    {
        const SearchParams p = allNetworks(QStringLiteral("x"));
        const auto t = searchFileFromIndexerResult(torrentRow(QStringLiteral("fake/1")), true, p);
        QVERIFY(t && t->meta().isTorrent() && !t->meta().isMagnetOnly());
        QCOMPARE(t->fileName(), QStringLiteral("Some Release 2026"));
        QCOMPARE(t->meta().indexerResult, QStringLiteral("fake/1"));
        QCOMPARE(t->meta().seeders, uint32{12});
        QVERIFY(t->isIndexerOnly());
        QVERIFY(enodemeta::verifyIdentity(t->fileHash(), QByteArray::fromHex(kHash.toLatin1())));
        // the wrong network's search leaves it out
        QVERIFY(!searchFileFromIndexerResult(torrentRow(QStringLiteral("fake/1")), false, p));

        // the URL with the key never reaches a client
        const QByteArray wire = QCborValue(Ipc::toCbor(*t)).toCbor();
        QVERIFY(!wire.contains("SECRET"));
        QVERIFY(wire.contains("fake/1"));

        indexer::IndexerResult magnet = torrentRow(QStringLiteral("fake/2"));
        magnet.infoHash.clear();
        magnet.magnetUrl = QUrl(QStringLiteral("magnet:?xt=urn:btih:") + kHash);
        magnet.downloadUrl = magnet.magnetUrl;
        const auto m = searchFileFromIndexerResult(magnet, true, p);
        QVERIFY(m && m->meta().isMagnetOnly() && !m->meta().magnet.isEmpty());
        QCOMPARE(QByteArray(reinterpret_cast<const char*>(m->fileHash()), 16),
                 QByteArray(reinterpret_cast<const char*>(t->fileHash()), 16));

        indexer::IndexerResult nzb;
        nzb.id = QStringLiteral("fake/3");
        nzb.title = QStringLiteral("Post");
        nzb.size = 0;   // not stated
        nzb.downloadUrl = QUrl(QStringLiteral("http://127.0.0.1/n"));
        nzb.audioLanguages = {QStringLiteral("fr"), QStringLiteral("en")};
        const auto n = searchFileFromIndexerResult(nzb, false, p);
        QVERIFY(n && n->meta().isNzb());
        QCOMPARE(Ipc::toCbor(*n).value(QStringLiteral("audioLanguages")).toArray(), (QCborArray{QStringLiteral("fr"), QStringLiteral("en")}));
    }

    /// The same torrent from a server and an indexer: one row either can fetch
    void row_mergesWithAServers()
    {
        const SearchParams p = allNetworks(QStringLiteral("x"));
        for (const bool serverFirst : {true, false}) {
            const uint32 id = m_list.reserveSearch();
            auto fromServer = searchFileFromIndexerResult(torrentRow(QStringLiteral("s")), true, p);
            fromServer->setIndexerResult({});
            fromServer->addServer({.ip = 0x0100007F, .port = 4661});
            auto fromIndexer = searchFileFromIndexerResult(torrentRow(QStringLiteral("fake/1")), true, p);
            fromIndexer->addAudioLanguages({QStringLiteral("German")});
            m_list.addMetaSearchResult(id, serverFirst ? fromServer.release() : fromIndexer.release());
            m_list.addMetaSearchResult(id, serverFirst ? fromIndexer.release() : fromServer.release());
            int rows = 0;
            m_list.forEachResult(id, [&](const SearchFile* f) {
                ++rows;
                QCOMPARE(f->meta().indexerResult, QStringLiteral("fake/1"));
                QVERIFY(!f->isIndexerOnly());
                QCOMPARE(f->audioLanguages(), QStringList{QStringLiteral("de")});
            });
            QCOMPARE(rows, 1);
        }
    }

    /// Both networks asked, rows added, file fetched; then with the search gone (restored tab)
    void endToEnd()
    {
        FakeIndexerServer fake([this](const QUrl& url) -> QPair<int, QByteArray> {
            if (url.path() == u"/get")
                return {200, m_payload};
            if (QUrlQuery(url).queryItemValue(QStringLiteral("t")) == u"caps")
                return {200, "<caps/>"};
            return {200, feedXml(m_base, url.path().startsWith(u"/bt"))};
        });
        m_base = fake.urlFor({});
        m_payload = "<nzb/>";
        thePrefs.setIndexers({{.name = QStringLiteral("use"), .url = m_base + QStringLiteral("/nzb/api"), .kind = IndexerKind::Newznab},
                              {.name = QStringLiteral("bt"), .url = m_base + QStringLiteral("/bt/api"), .kind = IndexerKind::Torznab}});
        m_indexers = std::make_unique<indexer::IndexerSearchList>();
        indexer::theIndexerSearchList = m_indexers.get();

        IndexerBlend blend;
        // boxes off, or the core's own search: no quota spent
        QVERIFY(!blend.start(1, allNetworks(QStringLiteral("x"), 0)));
        SearchParams own = allNetworks(QStringLiteral("x"));
        own.internal = true;
        QVERIFY(!blend.start(1, own));

        auto& svc = MetaSearchService::instance();
        const uint32 id = m_list.reserveSearch();
        QVERIFY(svc.hasIndexers(allNetworks(QStringLiteral("x"))));
        QSignalSpy done(&svc.indexers(), &IndexerBlend::finished);
        svc.startIndexers(id, allNetworks(QStringLiteral("x NOT cam")));
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 10'000);
        QCOMPARE(done.first().at(1).toString(), QString());

        QHash<QString, MetaRow> rows;
        m_list.forEachResult(id, [&rows](const SearchFile* f) {
            rows.insert(f->fileName(), metaRowOf(*f, QByteArray(reinterpret_cast<const char*>(f->fileHash()), 16)));
        });
        QCOMPARE(rows.size(), 2);   // "... cam" left out
        MetaRow nzb = rows.value(QStringLiteral("nzb release"));
        QVERIFY(nzb.isNzb() && nzb.canFetch() && !nzb.target);
        QVERIFY(rows.value(QStringLiteral("bt release")).isTorrent());

        const auto fetch = [](const MetaRow& row) {
            std::optional<MetaRowFile> got;
            fetchMetaRow(row, 0, [&got](const MetaRowFile& f) { got = f; });
            (void)QTest::qWaitFor([&got] { return got.has_value(); }, 5000);
            return got.value_or(MetaRowFile{});
        };
        const MetaRowFile live = fetch(nzb);
        QCOMPARE(live.status, Ipc::MetaStatus::Ok);
        QCOMPARE(live.file.content(), QByteArray("<nzb/>"));
        QCOMPARE(live.origin.indexerName, QStringLiteral("use"));   // for a replacement on failure

        nzb.searchID = 0;
        QCOMPARE(fetch(nzb).status, Ipc::MetaStatus::Ok);
        nzb.indexerResult = QStringLiteral("use/unknown");
        const MetaRowFile gone = fetch(nzb);
        QVERIFY(gone.status != Ipc::MetaStatus::Ok && !gone.error.isEmpty());
    }

private:
    QTemporaryDir m_dir;
    SearchList m_list;
    std::unique_ptr<indexer::IndexerSearchList> m_indexers;
    QString m_base;
    QByteArray m_payload;
};

namespace {

QByteArray feedXml(const QString& base, bool torrents)
{
    QByteArray out = "<?xml version=\"1.0\"?><rss version=\"2.0\" xmlns:newznab=\"http://www.newznab.com/DTD/2010/feeds/attributes/\""
                     " xmlns:torznab=\"http://torznab.com/schemas/2015/feed\"><channel>"
                     "<newznab:response offset=\"0\" total=\"2\"/>";
    const QString kind = torrents ? QStringLiteral("bt") : QStringLiteral("nzb");
    for (const QString& title : {kind + QStringLiteral(" release"), kind + QStringLiteral(" cam")}) {
        out += QStringLiteral("<item><title>%1</title><guid>%1</guid><enclosure url=\"%2/get?n=%3\" length=\"1\"/>"
                              "<newznab:attr name=\"size\" value=\"1000\"/>")
                   .arg(title, base, title.section(u' ', 1)).toUtf8();
        if (torrents)
            out += "<torznab:attr name=\"seeders\" value=\"3\"/><torznab:attr name=\"infohash\" value=\""
                   + QByteArray(40, title.endsWith(u'm') ? 'b' : 'a') + "\"/>";
        out += "</item>";
    }
    return out + "</channel></rss>";
}

} // namespace

QTEST_MAIN(tst_IndexerBlend)
#include "tst_IndexerBlend.moc"
