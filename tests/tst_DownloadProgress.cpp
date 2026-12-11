/// @file tst_DownloadProgress.cpp
/// @brief Taskbar / Dock progress over every network -- eMule::DownloadProgress.
///
/// The add rules (paused, complete, a torrent's check left out; errors counted) and an
/// empty sum with no engine running.

#include "DownloadProgress.h"

#include <QCborMap>
#include <QTest>

using namespace eMule;
using S = SingleTransfer::RowState;

namespace {

SingleTransfer::Job job(qint64 size, qint64 done, S state, int transferring = 0)
{
    SingleTransfer::Job j;
    j.size = size;
    j.done = done;
    j.state = state;
    j.transferring = transferring;
    return j;
}

} // namespace

class tst_DownloadProgress : public QObject {
    Q_OBJECT

private slots:
    void add_runningCounts();
    void add_pausedAndCompleteSkipped();
    void add_checkingSkippedForTorrents();
    void add_errorCounted();
    void add_doneClampedToSize();
    void insert_noEnginesIsEmpty();
};

void tst_DownloadProgress::add_runningCounts()
{
    DownloadProgress::Totals t;
    DownloadProgress::add(t, job(1000, 250, S::Running, 2));
    DownloadProgress::add(t, job(500, 500, S::Checking));   // Usenet repair: done, still listed
    QCOMPARE(t.size, 1500);
    QCOMPARE(t.done, 750);
    QCOMPARE(t.transferring, 2);
    QCOMPARE(t.errors, 0);
}

void tst_DownloadProgress::add_pausedAndCompleteSkipped()
{
    DownloadProgress::Totals t;
    DownloadProgress::add(t, job(1000, 100, S::Paused));
    DownloadProgress::add(t, job(2000, 2000, S::Complete, 3));   // a seeding torrent
    QCOMPARE(t.size, 0);
    QCOMPARE(t.done, 0);
    QCOMPARE(t.transferring, 0);
}

void tst_DownloadProgress::add_checkingSkippedForTorrents()
{
    DownloadProgress::Totals t;
    DownloadProgress::add(t, job(1000, 0, S::Checking), true);
    QCOMPARE(t.size, 0);
}

void tst_DownloadProgress::add_errorCounted()
{
    DownloadProgress::Totals t;
    DownloadProgress::add(t, job(1000, 400, S::Error));
    QCOMPARE(t.size, 1000);
    QCOMPARE(t.done, 400);
    QCOMPARE(t.errors, 1);
}

void tst_DownloadProgress::add_doneClampedToSize()
{
    DownloadProgress::Totals t;
    DownloadProgress::add(t, job(100, 150, S::Running));
    DownloadProgress::add(t, job(-1, -5, S::Running));
    QCOMPARE(t.size, 100);
    QCOMPARE(t.done, 100);
}

void tst_DownloadProgress::insert_noEnginesIsEmpty()
{
    QCborMap stats;
    DownloadProgress::insert(stats);
    QCOMPARE(stats.value(QStringLiteral("progressDownSize")).toInteger(), 0);
    QCOMPARE(stats.value(QStringLiteral("progressDownDone")).toInteger(), 0);
    QCOMPARE(stats.value(QStringLiteral("progressTransferring")).toInteger(), 0);
    QCOMPARE(stats.value(QStringLiteral("progressErrors")).toInteger(), 0);
}

QTEST_GUILESS_MAIN(tst_DownloadProgress)
#include "tst_DownloadProgress.moc"
