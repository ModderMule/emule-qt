/// @file tst_DownloadProgress.cpp
/// @brief Taskbar / Dock progress over every network -- eMule::DownloadProgress.
///
/// The add rules (paused, complete, a torrent's check left out; errors counted) and an
/// empty sum with no engine running.

#include "DownloadProgress.h"
#include "SingleTransfer.h"
#include "UsenetBridge.h"

#include "TestHelpers.h"
#include "prefs/Preferences.h"
#include "UsenetSession.h"
#include "queue/UsenetQueue.h"
#include "queue/UsenetQueueItem.h"

#include <QCborArray>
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
    void usenetRow_completeIsHundredPercent();
    void usenetQueue_sendsOnlyChanges();
    void singleTransfer_listsEveryJobOfTheMode();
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

/// A recovery volume nobody needed is in the total, yet a finished release reads 100 %.
void tst_DownloadProgress::usenetRow_completeIsHundredPercent()
{
    usenet::UsenetQueueItem item;
    for (const bool fetched : {true, false}) {
        usenet::NzbSegment segment;
        segment.bytes = fetched ? 900 : 100;
        usenet::NzbFileInfo file;
        file.segments.append(segment);
        item.nzb.files.append(file);
        usenet::UsenetFileState state;
        state.done = QBitArray(1, fetched);
        item.files.append(state);
    }

    item.status = usenet::UsenetItemStatus::Downloading;
    QCborMap row = UsenetBridge::itemToCbor(item);
    QCOMPARE(row.value(QStringLiteral("percent")).toDouble(), 90.0);
    QCOMPARE(row.value(QStringLiteral("progressBytes")).toInteger(), 900);

    item.status = usenet::UsenetItemStatus::Complete;
    row = UsenetBridge::itemToCbor(item);
    QCOMPARE(row.value(QStringLiteral("percent")).toDouble(), 100.0);
    QCOMPARE(row.value(QStringLiteral("progressBytes")).toInteger(), 1000);
}

/// GetUsenetQueue with a serial: an idle queue sends nothing, a change its one row.
void tst_DownloadProgress::usenetQueue_sendsOnlyChanges()
{
    eMule::testing::TempDir tmp;
    thePrefs.setConfigDir(tmp.path());
    thePrefs.setTempDirs({tmp.filePath(QStringLiteral("temp"))});
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));

    usenet::UsenetQueue queue;   // not started: nothing is fetched
    QStringList ids;
    for (int i = 0; i < 20; ++i) {
        const QByteArray nzb = QStringLiteral("<?xml version=\"1.0\"?><nzb xmlns=\"http://www.newzbin.com/DTD/2003/nzb\">"
                                              "<file poster=\"p\" date=\"1700000000\" subject=\"&quot;f%1.bin&quot; yEnc (1/1)\">"
                                              "<groups><group>a.b</group></groups><segments>"
                                              "<segment bytes=\"3500\" number=\"1\">m%1@x</segment></segments></file></nzb>")
                                   .arg(i).toUtf8();
        QString error;
        ids << queue.addNzb(nzb, QStringLiteral("release %1").arg(i), error);
        QVERIFY2(!ids.last().isEmpty(), qPrintable(error));
        QVERIFY(queue.pauseItem(ids.last()));
    }

    RowDelta<QString> delta;
    uint64 since = 0;
    qint64 now = 1000;
    const auto ask = [&] {
        const QCborMap r = UsenetBridge::changesToCbor(queue, delta, since, now);
        since = static_cast<uint64>(r.value(QStringLiteral("serial")).toInteger());
        return r;
    };
    const auto rowIds = [](const QCborMap& r) {
        QStringList out;
        for (const auto& v : r.value(QStringLiteral("rows")).toArray())
            out << v.toMap().value(QStringLiteral("id")).toString();
        return out;
    };
    QCborMap r = ask();
    QVERIFY(r.value(QStringLiteral("full")).toBool());
    QCOMPARE(rowIds(r).size(), 20);
    QVERIFY(rowIds(ask()).isEmpty());

    QVERIFY(queue.setItemPriority(ids[3], usenet::kUsenetPriorityHigh));
    QCOMPARE(rowIds(ask()), QStringList{ids[3]});
    QVERIFY(rowIds(ask()).isEmpty());

    QVERIFY(queue.removeItem(ids[5], true));
    r = ask();
    QVERIFY(!r.value(QStringLiteral("full")).toBool());
    QCOMPARE(r.value(QStringLiteral("count")).toInteger(), 19);
    QCOMPARE(r.value(QStringLiteral("removed")).toArray(), QCborArray{ids[5]});

    // each row once a minute, for a change nobody noticed
    QSet<QString> seen;
    for (int i = 0; i < 31; ++i) {
        now += 2000;
        for (const QString& id : rowIds(ask()))
            seen.insert(id);
    }
    QCOMPARE(seen.size(), 19);
}

/// In the mode the Usenet window is hidden: its jobs are rows of Transfers whatever "Show all
/// downloads" says, paused and unjoined ones too. Outside it only with the check box.
void tst_DownloadProgress::singleTransfer_listsEveryJobOfTheMode()
{
    eMule::testing::TempDir tmp;
    thePrefs.setConfigDir(tmp.path());
    thePrefs.setTempDirs({tmp.filePath(QStringLiteral("temp"))});
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    const bool ed3k = thePrefs.ed3kEnabled(), usenetOn = thePrefs.usenetEnabled(), mode = thePrefs.usenetSingleTransfer();
    const auto restore = qScopeGuard([&] {
        thePrefs.setEd3kEnabled(ed3k);
        thePrefs.setUsenetEnabled(usenetOn);
        thePrefs.setUsenetSingleTransfer(mode);
    });
    thePrefs.setEd3kEnabled(true);
    thePrefs.setUsenetEnabled(true);
    thePrefs.setUsenetSingleTransfer(false);

    usenet::UsenetSession session;   // not started: nothing is fetched
    usenet::theUsenetSession = &session;
    const auto clear = qScopeGuard([] { usenet::theUsenetSession = nullptr; });
    QString error;
    const QString id = session.queue()->addNzb("<?xml version=\"1.0\"?><nzb xmlns=\"http://www.newzbin.com/DTD/2003/nzb\">"
                                               "<file poster=\"p\" date=\"1700000000\" subject=\"&quot;a.bin&quot; yEnc (1/1)\">"
                                               "<groups><group>a.b</group></groups><segments>"
                                               "<segment bytes=\"3500\" number=\"1\">m@x</segment></segments></file></nzb>",
                                               QStringLiteral("release"), error);
    QVERIFY2(!id.isEmpty(), qPrintable(error));
    QVERIFY(session.queue()->pauseItem(id));

    const auto rows = [](bool all) {
        QCborArray out;
        SingleTransfer::appendRows(out, all);
        return out;
    };
    QVERIFY(rows(false).isEmpty());
    QCOMPARE(rows(true).size(), 1);
    QCborMap row = rows(true).first().toMap();
    QCOMPARE(row.value(QStringLiteral("root")).toString(), SingleTransfer::keyOf(QStringLiteral("usenet"), id));
    QVERIFY(!row.value(QStringLiteral("mode")).toBool());

    thePrefs.setUsenetSingleTransfer(true);
    for (const bool all : {false, true}) {
        QCOMPARE(rows(all).size(), 1);
        row = rows(all).first().toMap();
        QVERIFY(row.value(QStringLiteral("mode")).toBool());
        QCOMPARE(row.value(QStringLiteral("state")).toInteger(), qint64(S::Paused));
    }
    // the view alone pauses and resumes nothing
    thePrefs.setUsenetSingleTransfer(false);
    QCOMPARE(session.queue()->findItem(id)->status, usenet::UsenetItemStatus::Paused);
}

QTEST_GUILESS_MAIN(tst_DownloadProgress)
#include "tst_DownloadProgress.moc"
