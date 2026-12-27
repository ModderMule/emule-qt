/// @file tst_DownloadDelta.cpp
/// @brief GetDownloads with a serial: the core's side (DownloadDelta) and the GUI's (DownloadRowStore).

#include "CborSerializers.h"
#include "DownloadDelta.h"
#include "TestHelpers.h"
#include "app/AppContext.h"
#include "client/UpDownClient.h"
#include "controls/RowStore.h"
#include "files/PartFile.h"
#include "prefs/Preferences.h"
#include "transfer/DownloadQueue.h"
#include "utils/RowSerial.h"

#include <QCborArray>
#include <QElapsedTimer>
#include <QTest>

#include <functional>
#include <map>
#include <memory>

using namespace eMule;

namespace {

PartFile* addFile(DownloadQueue& queue, int n)
{
    auto* f = new PartFile;
    uint8 hash[16]{};
    hash[0] = uint8(n >> 8);   // spread over the refresh slots
    hash[1] = uint8(n);
    hash[15] = 1;
    f->setFileHash(hash);
    f->setFileName(QStringLiteral("file %1.bin").arg(n));
    f->setFileSize(20'000'000);
    f->setAutoDownPriority(false);
    queue.addDownload(f);
    return f;
}

QCborMap rowOf(const PartFile& f)
{
    return Ipc::toCbor(f);
}

/// A client of the core: what it holds after each reply
struct Client {
    DownloadDelta delta;
    uint64 serial = 0;
    qint64 now = 0;
    std::map<QString, QCborMap> rows;
    qsizetype sent = 0;
    bool full = false;

    void poll(const DownloadQueue& queue, qint64 afterMs = 0, const DownloadDelta::BusyElsewhere& busy = {})
    {
        now += afterMs;
        const QCborMap r = delta.reply(queue, serial, now, rowOf, busy);
        serial = uint64(r.value(QStringLiteral("serial")).toInteger());
        full = r.value(QStringLiteral("full")).toBool();
        if (full)
            rows.clear();
        for (const auto& hash : r.value(QStringLiteral("removed")).toArray())
            rows.erase(hash.toString());
        const QCborArray list = r.value(QStringLiteral("rows")).toArray();
        sent = list.size();
        for (const auto& v : list)
            rows[v.toMap().value(QStringLiteral("hash")).toString()] = v.toMap();
        QCOMPARE(r.value(QStringLiteral("count")).toInteger(), qint64(queue.files().size()));
    }

    /// No row older than the core's
    [[nodiscard]] bool matches(const DownloadQueue& queue) const
    {
        if (rows.size() != queue.files().size())
            return false;
        return std::ranges::all_of(queue.files(), [this](const PartFile* f) {
            const auto it = rows.find(md4str(f->fileHash()));
            return it != rows.end() && it->second == rowOf(*f);
        });
    }
};

DownloadRow guiRow(const QString& hash, int sources = 0)
{
    DownloadRow r;
    r.hash = hash;
    r.sourceCount = sources;
    return r;
}

} // namespace

class tst_DownloadDelta : public QObject {
    Q_OBJECT

private slots:
    void init();
    void cleanup();
    void firstReplyIsTheWholeList();
    void quietListSendsNothing();
    void everyVisibleChangeIsSent_data();
    void everyVisibleChangeIsSent();
    void pausedRowShowsPauseOnPreview();
    void busyRowIsSentAlwaysAndOnceAfter();
    void addedAndRemoved();
    void uncountedChangeArrivesWithinTheRefresh();
    void lostTrackAsksForAll();
    void twoClientsEachGetTheChange();
    void store_followsChanges();
    void store_mismatchAsksForAll();
    void manyDownloads();

private:
    std::unique_ptr<testing::TempDir> m_dir;
    std::unique_ptr<DownloadQueue> m_queue;
};

void tst_DownloadDelta::init()
{
    m_dir = std::make_unique<testing::TempDir>();
    thePrefs.setConfigDir(m_dir->path());
    m_queue = std::make_unique<DownloadQueue>();
    theApp.downloadQueue = m_queue.get();
}

void tst_DownloadDelta::cleanup()
{
    m_queue->deleteAll();
    theApp.downloadQueue = nullptr;
    m_queue.reset();
    m_dir.reset();
}

void tst_DownloadDelta::firstReplyIsTheWholeList()
{
    for (int i = 0; i < 5; ++i)
        addFile(*m_queue, i);
    Client c;
    c.poll(*m_queue);
    QVERIFY(c.full);
    QCOMPARE(c.sent, 5);
    QVERIFY(c.matches(*m_queue));
}

void tst_DownloadDelta::quietListSendsNothing()
{
    for (int i = 0; i < 5; ++i)
        addFile(*m_queue, i);
    Client c;
    c.poll(*m_queue);
    c.poll(*m_queue);   // the fake verdict is made while the first rows are built
    c.poll(*m_queue);
    QVERIFY(!c.full);
    QCOMPARE(c.sent, 0);
}

void tst_DownloadDelta::everyVisibleChangeIsSent_data()
{
    using Change = std::function<void(PartFile&)>;
    QTest::addColumn<Change>("change");
    const auto add = [](const char* name, Change c) { QTest::newRow(name) << c; };

    add("name", [](PartFile& f) { f.setFileName(QStringLiteral("other.avi")); });
    add("type", [](PartFile& f) { f.setFileType(QStringLiteral("Video")); });
    add("size", [](PartFile& f) { f.setFileSize(30'000'000); });
    add("gap filled", [](PartFile& f) { f.fillGap(0, 999'999); });
    add("gap added", [](PartFile& f) { f.fillGap(0, 999'999); f.addGap(0, 10); });
    add("status", [](PartFile& f) { f.setStatus(PartFileStatus::Error); });
    add("pause", [](PartFile& f) { f.pauseFile(); });
    add("no space", [](PartFile& f) { f.pauseFile(true); });
    add("stop", [](PartFile& f) { f.stopFile(); });
    add("priority", [](PartFile& f) { f.setDownPriority(kPrVeryHigh); });
    add("auto priority", [](PartFile& f) { f.setAutoDownPriority(true); f.updateAutoDownPriority(); });
    add("category", [](PartFile& f) { f.setCategory(3); });
    add("source limit", [](PartFile& f) { f.setPrivateMaxSources(77); });
    add("preview parts", [](PartFile& f) { f.setPreviewPrio(true); });
    add("pause on preview", [](PartFile& f) { f.setPauseOnPreview(true); });
    add("file op", [](PartFile& f) { f.setFileOp(PartFileOp::Hashing); });
    add("hashset", [](PartFile& f) { f.setMD4HashsetNeeded(false); });
    add("comment", [](PartFile& f) { f.setHasComment(true); });
    add("rating", [](PartFile& f) { f.setUserRating(4); });
    add("Kad note", [](PartFile& f) {
        static_cast<AbstractFile&>(f).addKadNote(QByteArray(16, 'p'), 1, QStringLiteral("fake"));
    });
    add("notes lookup", [](PartFile& f) { f.setKadCommentSearchRunning(true); });
    add("request", [](PartFile& f) { f.statistic.addRequest(); });
    add("accept", [](PartFile& f) { f.statistic.addAccepted(); });
    add("uploaded", [](PartFile& f) { f.statistic.addTransferred(4711); });
    add("part frequency", [](PartFile& f) { f.srcPartFrequency().assign(f.partCount(), 7); });
    add("data", [](PartFile& f) {
        const std::vector<uint8> data(1000, 1);
        f.writeToBuffer(1000, data.data(), 0, 999, nullptr);
    });
}

void tst_DownloadDelta::everyVisibleChangeIsSent()
{
    QFETCH(std::function<void(PartFile&)>, change);
    for (int i = 0; i < 5; ++i)
        addFile(*m_queue, i);
    PartFile* f = m_queue->files()[2];
    Client c;
    c.poll(*m_queue);
    c.poll(*m_queue);
    QVERIFY(c.matches(*m_queue));

    change(*f);
    QVERIFY(!c.matches(*m_queue));   // it does show in the row
    c.poll(*m_queue);
    QVERIFY(!c.full);
    QCOMPARE(c.sent, 1);
    QVERIFY(c.matches(*m_queue));
}

// #355: the menu's tick is the setting, not whether it could pause right now
void tst_DownloadDelta::pausedRowShowsPauseOnPreview()
{
    PartFile* f = addFile(*m_queue, 1);
    f->setFileName(QStringLiteral("film.avi"));
    f->pauseFile();
    const auto shown = [f] { return rowOf(*f).value(QStringLiteral("pauseOnPreview")).toBool(); };
    QVERIFY(!shown());
    f->setPauseOnPreview(true);
    QVERIFY(shown());
    f->setPauseOnPreview(false);
    QVERIFY(!shown());
}

void tst_DownloadDelta::busyRowIsSentAlwaysAndOnceAfter()
{
    addFile(*m_queue, 1);
    PartFile* f = addFile(*m_queue, 2);
    bool busy = true;
    const auto busyElsewhere = [&](const PartFile& p) { return busy && &p == f; };
    Client c;
    c.poll(*m_queue, 0, busyElsewhere);
    for (int i = 0; i < 3; ++i) {
        c.poll(*m_queue, 0, busyElsewhere);
        QCOMPARE(c.sent, 1);
    }
    busy = false;
    c.poll(*m_queue, 0, busyElsewhere);
    QCOMPARE(c.sent, 1);
    c.poll(*m_queue, 0, busyElsewhere);
    QCOMPARE(c.sent, 0);

    // a file with a source counts as busy by itself
    UpDownClient source;
    f->addSource(&source);
    QVERIFY(f->isRowBusy());
    c.poll(*m_queue);
    c.poll(*m_queue);
    QCOMPARE(c.sent, 1);
    f->removeSource(&source);
    c.poll(*m_queue);
    QVERIFY(c.matches(*m_queue));
}

void tst_DownloadDelta::addedAndRemoved()
{
    for (int i = 0; i < 5; ++i)
        addFile(*m_queue, i);
    Client c;
    c.poll(*m_queue);

    std::unique_ptr<PartFile> gone(m_queue->files()[1]);
    m_queue->removeFile(gone.get());
    addFile(*m_queue, 99);
    c.poll(*m_queue);
    QVERIFY(!c.full);
    QVERIFY(c.matches(*m_queue));

    // removed and back again between two polls
    std::unique_ptr<PartFile> back(m_queue->files()[1]);
    const int number = (back->fileHash()[0] << 8) | back->fileHash()[1];
    m_queue->removeFile(back.get());
    back.reset();
    addFile(*m_queue, number);
    c.poll(*m_queue);
    QVERIFY(!c.full);
    QVERIFY(c.matches(*m_queue));
}

void tst_DownloadDelta::uncountedChangeArrivesWithinTheRefresh()
{
    constexpr int kFiles = 600;
    for (int i = 0; i < kFiles; ++i)
        addFile(*m_queue, i * 109);   // over all 65536 slots
    Client c;
    c.poll(*m_queue, 12'345);
    c.poll(*m_queue);

    std::map<QString, int> times;
    qsizetype most = 0;
    qint64 passed = 0;
    for (; passed < DownloadDelta::kRefreshMs; passed += 1500) {
        auto before = std::exchange(c.rows, {});   // what comes, comes by its turn
        c.poll(*m_queue, 1500);
        QVERIFY(!c.full);
        most = std::max(most, c.sent);
        for (const auto& [hash, row] : c.rows)
            ++times[hash];
        c.rows = std::move(before);
    }
    QCOMPARE(times.size(), std::size_t(kFiles));   // each one had its turn
    QVERIFY(std::ranges::all_of(times, [](const auto& t) { return t.second == 1; }));
    QVERIFY2(most < kFiles / 20, "the refresh comes in small pieces");

    // Away for longer than a round (the tab was hidden): all of it
    c.poll(*m_queue, DownloadDelta::kRefreshMs);
    QVERIFY(c.full);
}

void tst_DownloadDelta::lostTrackAsksForAll()
{
    for (int i = 0; i < 3; ++i)
        addFile(*m_queue, i);
    Client c;
    c.poll(*m_queue);
    c.poll(*m_queue);
    QVERIFY(!c.full);

    m_queue->resyncRows();   // preferences changed
    c.poll(*m_queue);
    QVERIFY(c.full);
    c.poll(*m_queue);
    QVERIFY(!c.full);

    c.serial = 5;   // of an earlier core run
    c.poll(*m_queue);
    QVERIFY(c.full);
    c.serial = RowSerial::current() + 1'000'000;   // the clock was set back
    c.poll(*m_queue);
    QVERIFY(c.full);

    // more removals than the log keeps
    const uint64 since = c.serial;
    for (int i = 0; i < 4200; ++i) {
        std::unique_ptr<PartFile> f(addFile(*m_queue, 1000 + i));
        m_queue->removeFile(f.get());
    }
    QVERIFY(!m_queue->removedSince(since));
    c.poll(*m_queue);
    QVERIFY(c.full);
    QVERIFY(c.matches(*m_queue));
}

void tst_DownloadDelta::twoClientsEachGetTheChange()
{
    PartFile* f = addFile(*m_queue, 1);
    Client a;
    Client b;
    a.poll(*m_queue);
    b.poll(*m_queue);
    f->setCategory(2);
    a.poll(*m_queue);
    QVERIFY(a.matches(*m_queue));
    b.poll(*m_queue);
    QVERIFY(b.matches(*m_queue));
}

void tst_DownloadDelta::store_followsChanges()
{
    DownloadRowStore s;
    QCOMPARE(s.serial(), 0);
    QVERIFY(s.apply({guiRow(QStringLiteral("a")), guiRow(QStringLiteral("b")), guiRow(QStringLiteral("c"))}, {}, true, 10, 3));
    QCOMPARE(s.serial(), 10);
    QVERIFY(!s.apply({}, {}, false, 11, 3));
    QVERIFY(!s.apply({guiRow(QStringLiteral("b"))}, {}, false, 12, 3));   // sent again, the same
    QVERIFY(s.apply({guiRow(QStringLiteral("b"), 4)}, {}, false, 13, 3));
    QCOMPARE(s.rows()[1].sourceCount, 4);

    // b and c swap places with what is removed and added; b is in both
    QVERIFY(s.apply({guiRow(QStringLiteral("b"), 1), guiRow(QStringLiteral("d"))}, {QStringLiteral("a"), QStringLiteral("b")}, false, 14, 3));
    QCOMPARE(s.serial(), 14);
    QStringList hashes;
    for (const DownloadRow& r : s.rows())
        hashes << r.hash;
    QCOMPARE(hashes, QStringList({QStringLiteral("c"), QStringLiteral("b"), QStringLiteral("d")}));
    QVERIFY(s.apply({guiRow(QStringLiteral("c"), 9)}, {}, false, 15, 3));   // the index moved along
    QCOMPARE(s.rows()[0].sourceCount, 9);
}

void tst_DownloadDelta::store_mismatchAsksForAll()
{
    DownloadRowStore s;
    s.apply({guiRow(QStringLiteral("a")), guiRow(QStringLiteral("b"))}, {}, true, 10, 2);
    s.apply({}, {}, false, 11, 1);   // the core has one less
    QCOMPARE(s.serial(), 0);
    s.apply({guiRow(QStringLiteral("b"))}, {}, true, 12, 1);
    QCOMPARE(s.serial(), 12);
    QCOMPARE(s.rows().size(), std::size_t(1));
    s.clear();
    QCOMPARE(s.serial(), 0);
}

void tst_DownloadDelta::manyDownloads()
{
    for (int i = 0; i < 3000; ++i)
        addFile(*m_queue, i * 21);
    Client c;
    c.poll(*m_queue);
    const qsizetype all = c.sent;
    c.poll(*m_queue);
    for (int i = 0; i < 10; ++i)
        m_queue->files()[std::size_t(i) * 100]->statistic.addRequest();
    c.poll(*m_queue, 1500);
    QCOMPARE(all, 3000);
    QVERIFY2(c.sent >= 10 && c.sent < 150, qPrintable(QString::number(c.sent)));
    QVERIFY(c.matches(*m_queue));
}

QTEST_MAIN(tst_DownloadDelta)
#include "tst_DownloadDelta.moc"
