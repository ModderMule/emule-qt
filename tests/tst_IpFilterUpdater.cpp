/// @file tst_IpFilterUpdater.cpp
/// @brief Tests for ipfilter/IpFilterUpdater: scheduled runs are conditional (#112),
/// manual runs always download in full.

#include "FakeHttpServer.h"
#include "TestHelpers.h"
#include "ipfilter/IPFilter.h"
#include "ipfilter/IpFilterUpdater.h"
#include "utils/BackgroundFileWriter.h"
#include "prefs/Preferences.h"
#include "utils/SystemMemory.h"

#include <archive.h>
#include <archive_entry.h>

#include <QDateTime>
#include <QFile>
#include <QSignalSpy>
#include <QTest>
#include <QTimeZone>

#include <memory>

using namespace eMule;
using eMule::testing::TempDir;

namespace {

const QByteArray kList = "1.2.3.0 - 1.2.3.255 , 0 , blocked\n";
const QByteArray kETag = "\"6ae623cb-2d1503\"";
const QByteArray kLastModified = "Sat, 31 Oct 2026 17:22:19 GMT";

QString validatorKey()
{
    return QString::fromLatin1(IpFilterUpdater::kValidatorKey);
}

} // namespace

class tst_IpFilterUpdater : public QObject {
    Q_OBJECT

private slots:
    void init();
    void cleanup();

    void scheduled_downloadsAndStoresValidators();
    void scheduled_notModifiedKeepsFile();
    void scheduled_otherUrlSendsNoValidators();
    void scheduled_missingFileSendsNoValidators();
    void scheduled_notDueSendsNothing();
    void updateNow_alwaysDownloadsInFull();
    void maxListBytes_followsRam();
    void updateNow_listAbove64MB();
    void stamp_parsesHeaderComments();
    void stamp_olderDownloadKeepsNewerList();
    void stamp_otherUrlReplacesNewerList();
    void compareListFiles_stampThenFileTime();

private:
    /// Answers 304 to the current ETag, else the list.
    void serveConditional();
    /// Run one scheduled check; true when it finished.
    bool runScheduled(bool& ok, QString& message);
    [[nodiscard]] QString listPath() const { return m_dir->filePath(QStringLiteral("ipfilter.dat")); }

    std::unique_ptr<TempDir> m_dir;
    std::unique_ptr<FakeHttpServer> m_server;
    std::unique_ptr<IPFilter> m_filter;
    std::unique_ptr<IpFilterUpdater> m_updater;
    QString m_url;
};

void tst_IpFilterUpdater::init()
{
    m_dir = std::make_unique<TempDir>();
    m_server = std::make_unique<FakeHttpServer>();
    QVERIFY(m_server->isListening());
    m_filter = std::make_unique<IPFilter>();
    m_updater = std::make_unique<IpFilterUpdater>(m_filter.get(), m_dir->path());

    m_url = m_server->url(QStringLiteral("/ipfilter.zip")).toString();
    thePrefs.setIpFilterUpdateUrl(m_url);
    thePrefs.setIpFilterAutoUpdate(true);
    thePrefs.setIpFilterUpdateDays(1);
    thePrefs.setIpFilterLastUpdate(0);
    thePrefs.setDownloadValidators(validatorKey(), m_url, {});
    serveConditional();
}

void tst_IpFilterUpdater::cleanup()
{
    m_updater.reset();
    m_filter.reset();
    m_server.reset();
    m_dir.reset();
    thePrefs.setIpFilterAutoUpdate(false);
}

void tst_IpFilterUpdater::scheduled_downloadsAndStoresValidators()
{
    bool ok = false;
    QString message;
    QVERIFY(runScheduled(ok, message));
    QVERIFY2(ok, qPrintable(message));

    QCOMPARE(m_server->requestCount(), 1);
    QVERIFY(m_server->header("If-None-Match").isEmpty());   // nothing on disk yet
    BackgroundFileWriter::instance().flush();
    QVERIFY(QFile::exists(listPath()));
    QCOMPARE(m_filter->entryCount(), 1);
    QVERIFY(thePrefs.ipFilterLastUpdate() > 0);

    const HttpValidators v = thePrefs.downloadValidators(validatorKey(), m_url);
    QCOMPARE(v.etag, kETag);
    QCOMPARE(v.lastModified, kLastModified);
}

void tst_IpFilterUpdater::scheduled_notModifiedKeepsFile()
{
    bool ok = false;
    QString message;
    QVERIFY(runScheduled(ok, message));
    QVERIFY2(ok, qPrintable(message));
    BackgroundFileWriter::instance().flush();   // the list is written off the main thread
    const QDateTime written = QFileInfo(listPath()).lastModified();
    QVERIFY(written.isValid());

    thePrefs.setIpFilterLastUpdate(0);   // due again
    QVERIFY(runScheduled(ok, message));
    QVERIFY2(ok, qPrintable(message));
    QVERIFY2(message.contains(QStringLiteral("up to date")), qPrintable(message));

    QCOMPARE(m_server->requestCount(), 2);
    QCOMPARE(m_server->header("If-None-Match"), kETag);
    QCOMPARE(m_server->header("If-Modified-Since"), kLastModified);
    QCOMPARE(QFileInfo(listPath()).lastModified(), written);   // not rewritten
    QCOMPARE(m_filter->entryCount(), 1);
    QVERIFY(thePrefs.ipFilterLastUpdate() > 0);
}

void tst_IpFilterUpdater::scheduled_otherUrlSendsNoValidators()
{
    bool ok = false;
    QString message;
    QVERIFY(runScheduled(ok, message));
    QVERIFY2(ok, qPrintable(message));

    // Validators of one list say nothing about another
    thePrefs.setIpFilterUpdateUrl(m_server->url(QStringLiteral("/other.zip")).toString());
    thePrefs.setIpFilterLastUpdate(0);
    QVERIFY(runScheduled(ok, message));
    QVERIFY2(ok, qPrintable(message));
    QCOMPARE(m_server->requestCount(), 2);
    QVERIFY(m_server->header("If-None-Match").isEmpty());
    QVERIFY(m_server->header("If-Modified-Since").isEmpty());
}

void tst_IpFilterUpdater::scheduled_missingFileSendsNoValidators()
{
    bool ok = false;
    QString message;
    QVERIFY(runScheduled(ok, message));
    QVERIFY2(ok, qPrintable(message));

    // A 304 would leave the user with no list at all
    BackgroundFileWriter::instance().flush();
    QVERIFY(QFile::remove(listPath()));
    thePrefs.setIpFilterLastUpdate(0);
    QVERIFY(runScheduled(ok, message));
    QVERIFY2(ok, qPrintable(message));
    QVERIFY(m_server->header("If-None-Match").isEmpty());
    BackgroundFileWriter::instance().flush();
    QVERIFY(QFile::exists(listPath()));
}

void tst_IpFilterUpdater::scheduled_notDueSendsNothing()
{
    thePrefs.setIpFilterLastUpdate(QDateTime::currentSecsSinceEpoch());
    m_updater->checkSchedule();
    QVERIFY(!m_updater->isRunning());
    QTest::qWait(50);
    QCOMPARE(m_server->requestCount(), 0);
}

void tst_IpFilterUpdater::updateNow_alwaysDownloadsInFull()
{
    bool ok = false;
    QString message;
    QVERIFY(runScheduled(ok, message));
    QVERIFY2(ok, qPrintable(message));

    bool done = false;
    m_updater->updateNow({}, [&](bool success, int entries, const QString& msg) {
        done = true;
        ok = success;
        message = msg;
        QCOMPARE(entries, 1);
    });
    QTRY_VERIFY_WITH_TIMEOUT(done, 10000);
    QVERIFY2(ok, qPrintable(message));
    QCOMPARE(m_server->requestCount(), 2);
    QVERIFY(m_server->header("If-None-Match").isEmpty());
    QVERIFY(m_server->header("If-Modified-Since").isEmpty());
}

void tst_IpFilterUpdater::maxListBytes_followsRam()
{
    constexpr uint64 MiB = 1024 * 1024;
    QCOMPARE(IPFilter::maxListBytes(2048 * MiB), 64 * MiB);
    QCOMPARE(IPFilter::maxListBytes(std::nullopt), 64 * MiB);
    QCOMPARE(IPFilter::maxListBytes(3900 * MiB), 512 * MiB);   // a "4 GB" machine
    QCOMPARE(IPFilter::maxListBytes(16384 * MiB), 512 * MiB);
}

/// Public lists unpack to more than 64 MB (109 MB in 2026-12)
void tst_IpFilterUpdater::updateNow_listAbove64MB()
{
    const auto ram = systemMemory();
    if (!ram || IPFilter::maxListBytes(ram->total) <= kMaxUnpackedBytes)
        QSKIP("needs a machine with 4 GB RAM");

    // comment lines: the size counts here, not how fast millions of lines parse
    const QByteArray filler = "# " + QByteArray(1000, 'x') + '\n';
    const QByteArray plain = kList + filler.repeated(qsizetype(kMaxUnpackedBytes) / filler.size() + 1);
    QByteArray zip(8 * 1024 * 1024, Qt::Uninitialized);
    size_t used = 0;
    auto* ar = archive_write_new();
    archive_write_set_format_zip(ar);
    QCOMPARE(archive_write_open_memory(ar, zip.data(), size_t(zip.size()), &used), ARCHIVE_OK);
    auto* entry = archive_entry_new();
    archive_entry_set_pathname(entry, "guarding.p2p");
    archive_entry_set_size(entry, plain.size());
    archive_entry_set_filetype(entry, AE_IFREG);
    archive_entry_set_perm(entry, 0644);
    QCOMPARE(archive_write_header(ar, entry), ARCHIVE_OK);
    QCOMPARE(archive_write_data(ar, plain.constData(), size_t(plain.size())), la_ssize_t(plain.size()));
    archive_entry_free(entry);
    QCOMPARE(archive_write_close(ar), ARCHIVE_OK);
    archive_write_free(ar);
    zip.truncate(qsizetype(used));
    m_server->handler = [zip](const QByteArray&, const QByteArray&) -> FakeHttpServer::Response {
        return {200, zip, {}};
    };

    bool done = false, ok = false;
    QString message;
    m_updater->updateNow({}, [&](bool success, int, const QString& msg) {
        done = true;
        ok = success;
        message = msg;
    });
    QTRY_VERIFY_WITH_TIMEOUT(done, 60000);
    QVERIFY2(ok, qPrintable(message));
    QCOMPARE(m_filter->entryCount(), 1);
}

void tst_IpFilterUpdater::stamp_parsesHeaderComments()
{
    auto built = [](const char* text) { return IPFilter::listStamp(QByteArray(text)).built; };
    const QDateTime nov1(QDate(2026, 11, 1), QTime(0, 0), QTimeZone::UTC);
    QCOMPARE(built("# Updated: 2026-11-01\n1.2.3.0 - 1.2.3.255 , 0 , x\n"), nov1);
    QCOMPARE(built("// Version 20261101\n"), nov1);
    QCOMPARE(built("# Last modified = 2026.11.01 07:41:36\n"),
             QDateTime(QDate(2026, 11, 1), QTime(7, 41, 36), QTimeZone::UTC));
    QCOMPARE(built("# date: Sun, 01 Nov 2026 07:41:36 GMT\n"),
             QDateTime(QDate(2026, 11, 1), QTime(7, 41, 36), QTimeZone::UTC));
    QCOMPARE(IPFilter::listStamp(QByteArray("# Version: v105\n")).version, 105);
    // No stamp: plain ranges, a stamp after the ranges, PeerGuardian2 binary
    QVERIFY(!IPFilter::listStamp(kList).isValid());
    QVERIFY(!IPFilter::listStamp(QByteArray(kList + "# Updated: 2026-11-01\n")).isValid());
    QVERIFY(!IPFilter::listStamp(QByteArray("\xFF\xFF\xFF\xFFP2B\x02", 8)).isValid());

    const IPFilterListStamp older{nov1, -1};
    const IPFilterListStamp newer{nov1.addDays(1), -1};
    QVERIFY(IPFilter::compareListStamps(newer, older) > 0);
    QVERIFY(IPFilter::compareListStamps(older, newer) < 0);
    QCOMPARE(IPFilter::compareListStamps(older, IPFilterListStamp{{}, 7}), 0);   // not comparable
}

void tst_IpFilterUpdater::stamp_olderDownloadKeepsNewerList()
{
    const QByteArray newer = "# Updated: 2026-11-20\n" + kList + "5.6.7.0 - 5.6.7.255 , 0 , new\n";
    {
        QFile f(listPath());
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(newer);
    }
    m_server->handler = [](const QByteArray&, const QByteArray&) -> FakeHttpServer::Response {
        return {200, "# Updated: 2026-11-01\n" + kList, {}};
    };

    bool ok = false;
    QString message;
    QVERIFY(runScheduled(ok, message));
    QVERIFY2(ok, qPrintable(message));
    QVERIFY2(message.contains(QStringLiteral("older")), qPrintable(message));
    BackgroundFileWriter::instance().flush();
    QFile f(listPath());
    QVERIFY(f.open(QIODevice::ReadOnly));
    QCOMPARE(f.readAll(), newer);
    QVERIFY(thePrefs.ipFilterLastUpdate() > 0);   // checked: not due again at once

    // A newer download replaces it
    m_server->handler = [](const QByteArray&, const QByteArray&) -> FakeHttpServer::Response {
        return {200, "# Updated: 2026-11-21\n" + kList, {}};
    };
    thePrefs.setIpFilterLastUpdate(0);
    QVERIFY(runScheduled(ok, message));
    QVERIFY2(ok && message.contains(QStringLiteral("updated")), qPrintable(message));
    QCOMPARE(IPFilter::listStampOf(listPath()).built.date(), QDate(2026, 11, 21));
}

void tst_IpFilterUpdater::stamp_otherUrlReplacesNewerList()
{
    {
        QFile f(listPath());
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("# Updated: 2026-11-20\n" + kList);
    }
    m_server->handler = [](const QByteArray&, const QByteArray&) -> FakeHttpServer::Response {
        return {200, "# Updated: 2026-11-01\n" + kList, {}};
    };
    bool done = false;
    bool ok = false;
    m_updater->updateNow(m_server->url(QStringLiteral("/other.dat")).toString(),
                         [&](bool success, int, const QString&) {
                             done = true;
                             ok = success;
                         });
    QTRY_VERIFY_WITH_TIMEOUT(done, 10000);
    QVERIFY(ok);
    QCOMPARE(IPFilter::listStampOf(listPath()).built.date(), QDate(2026, 11, 1));
}

void tst_IpFilterUpdater::compareListFiles_stampThenFileTime()
{
    const QString a = m_dir->filePath(QStringLiteral("a.dat"));
    const QString b = m_dir->filePath(QStringLiteral("b.dat"));
    auto write = [](const QString& path, const QByteArray& data, const QDateTime& mtime) {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(data);
        QVERIFY(f.flush());   // a write on close would bump the time again
        QVERIFY(f.setFileTime(mtime, QFileDevice::FileModificationTime));
    };
    const QDateTime now = QDateTime::currentDateTimeUtc();
    // Unstamped: file times decide
    write(a, kList, now.addDays(-2));
    write(b, kList, now);
    QVERIFY(IPFilter::compareListFiles(a, b) < 0);
    // Stamps beat file times
    write(a, "# Version: 12\n" + kList, now.addDays(-2));
    write(b, "# Version: 11\n" + kList, now);
    QVERIFY(IPFilter::compareListFiles(a, b) > 0);
}

// ---------------------------------------------------------------------------

void tst_IpFilterUpdater::serveConditional()
{
    m_server->handler = [](const QByteArray&, const QByteArray& request) -> FakeHttpServer::Response {
        const QList<std::pair<QByteArray, QByteArray>> headers = {
            {"ETag", kETag}, {"Last-Modified", kLastModified}};
        // Qt 6.10 sends header names in lower case
        if (request.toLower().contains(QByteArray("if-none-match: " + kETag).toLower()))
            return {304, {}, headers};
        return {200, kList, headers};
    };
}

bool tst_IpFilterUpdater::runScheduled(bool& ok, QString& message)
{
    QSignalSpy spy(m_updater.get(), &IpFilterUpdater::updateFinished);
    m_updater->checkSchedule();
    if (!spy.wait(10000) && spy.isEmpty())
        return false;
    ok = spy.first().at(0).toBool();
    message = spy.first().at(2).toString();
    return true;
}

QTEST_MAIN(tst_IpFilterUpdater)
#include "tst_IpFilterUpdater.moc"
