/// @file tst_BtUploadFilter.cpp
/// @brief The torrents-only IP list (#336): fetched when switched on, its own file, ranges to
/// the session only, the app's IP filter untouched.

#include "TestHelpers.h"
#include "FakeHttpServer.h"

#include "BtUploadFilter.h"

#include "app/AppContext.h"
#include "prefs/Preferences.h"
#include "utils/BackgroundFileWriter.h"

#include <QFile>
#include <QSignalSpy>
#include <QTest>

using namespace eMule;
using namespace eMule::testing;

class tst_BtUploadFilter : public QObject {
    Q_OBJECT

private slots:
    void init();
    void cleanup();
    void offDoesNothing();
    void switchedOnFetchesOnce();
    void autoUpdateChecksAgain();
    void reloadTakesEdits();

private:
    void make();
    [[nodiscard]] QString listPath() const { return m_dir->filePath(QStringLiteral("BT/ipfilter.dat")); }

    std::unique_ptr<TempDir> m_dir;
    std::unique_ptr<FakeHttpServer> m_server;
    std::unique_ptr<BtUploadFilter> m_filter;
    /// what the session was given
    int m_pushes = 0;
    std::vector<bt::BtIpRange4> m_v4;
    std::vector<bt::BtIpRange6> m_v6;
};

void tst_BtUploadFilter::init()
{
    m_dir = std::make_unique<TempDir>();
    m_server = std::make_unique<FakeHttpServer>();
    QVERIFY(m_server->isListening());
    m_server->handler = [](const QByteArray&, const QByteArray&) -> FakeHttpServer::Response {
        return {200, "# Generated at 2026-12-11 14:31:14 UTC.\n1.2.3.0/24\n5.6.7.8\n2001:db8::/32\n", {}};
    };
    thePrefs.setBtEnabled(true);
    thePrefs.setBtIpFilter(false);
    thePrefs.setBtIpFilterAutoUpdate(false);
    thePrefs.setBtIpFilterLastUpdate(0);
    thePrefs.setBtIpFilterUrl(m_server->url(QStringLiteral("/all.txt")).toString());
    m_pushes = 0;
    m_v4.clear();
    m_v6.clear();
}

void tst_BtUploadFilter::cleanup()
{
    m_filter.reset();
    BackgroundFileWriter::instance().flush();
    QVERIFY(!theApp.btIpFilter && !theApp.btIpFilterUpdater);
    m_server.reset();
    m_dir.reset();
}

void tst_BtUploadFilter::make()
{
    m_filter = std::make_unique<BtUploadFilter>(m_dir->filePath(QStringLiteral("BT")), [this](const auto& v4, const auto& v6) {
        ++m_pushes;
        m_v4 = v4;
        m_v6 = v6;
    });
    m_filter->applyPreferences();
}

void tst_BtUploadFilter::offDoesNothing()
{
    make();
    QTest::qWait(200);
    QCOMPARE(m_server->requestCount(), 0);
    QVERIFY(m_v4.empty() && m_v6.empty());
}

void tst_BtUploadFilter::switchedOnFetchesOnce()
{
    make();
    thePrefs.setBtIpFilter(true);
    m_filter->applyPreferences();
    QTRY_COMPARE(m_v4.size(), std::size_t{2});
    QCOMPARE(m_v4[0].first, 0x01020300u);
    QCOMPARE(m_v4[0].last, 0x010203FFu);
    QCOMPARE(m_v6.size(), std::size_t{1});
    BackgroundFileWriter::instance().flush();
    QVERIFY(QFile::exists(listPath()));
    QVERIFY(!QFile::exists(m_dir->filePath(QStringLiteral("ipfilter.dat"))));   // the app's
    QCOMPARE(m_server->requestCount(), 1);

    thePrefs.setBtIpFilter(false);
    m_filter->applyPreferences();
    QTRY_VERIFY(m_v4.empty() && m_v6.empty());
    QVERIFY(theApp.btIpFilter->isEmpty());

    // on again: from disk
    thePrefs.setBtIpFilterLastUpdate(1);
    thePrefs.setBtIpFilter(true);
    m_filter->applyPreferences();
    QTRY_COMPARE(m_v4.size(), std::size_t{2});
    QTest::qWait(100);
    QCOMPARE(m_server->requestCount(), 1);
}

void tst_BtUploadFilter::autoUpdateChecksAgain()
{
    thePrefs.setBtIpFilter(true);
    thePrefs.setBtIpFilterAutoUpdate(true);
    thePrefs.setBtIpFilterUpdateDays(2);
    make();
    QTRY_COMPARE(m_v4.size(), std::size_t{2});
    QVERIFY(thePrefs.btIpFilterLastUpdate() > 0);
    BackgroundFileWriter::instance().flush();
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    thePrefs.setBtIpFilterLastUpdate(now - 24 * 3600);
    m_filter->applyPreferences();
    QTest::qWait(100);
    QCOMPARE(m_server->requestCount(), 1);
    thePrefs.setBtIpFilterLastUpdate(now - 2 * 24 * 3600 - 1);
    m_filter->applyPreferences();
    QTRY_COMPARE(m_server->requestCount(), 2);
    QTRY_VERIFY(!theApp.btIpFilterUpdater->isRunning());
}

void tst_BtUploadFilter::reloadTakesEdits()
{
    thePrefs.setBtIpFilter(true);
    make();
    QTRY_COMPARE(m_v4.size(), std::size_t{2});
    BackgroundFileWriter::instance().flush();
    {
        QFile f(listPath());
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("8.8.0.0/16 , 200 , any level counts\n");
    }
    theApp.btIpFilter->loadFromDefaultFileAsync(m_dir->filePath(QStringLiteral("BT")));
    QTRY_COMPARE(m_v4.size(), std::size_t{1});
    QCOMPARE(m_v4[0].last, 0x0808FFFFu);
}

QTEST_GUILESS_MAIN(tst_BtUploadFilter)
#include "tst_BtUploadFilter.moc"
