/// @file tst_UsenetQueueModel.cpp
/// @brief The Usenet queue's progress bars and file checkboxes, off hand-built rows.
///
/// Two ways these could be wrong and still look fine: a release bar that lets
/// the held recovery volumes swamp it, and a checkbox that flips on click before
/// the daemon has agreed — which a refusal would then leave lying.

#include "controls/UsenetQueueModel.h"

#include <QCborArray>
#include <QCborMap>
#include <QDir>
#include <QSignalSpy>
#include <QTest>

#include <algorithm>

using namespace eMule;

namespace {

QCborMap fileMap(const QString& name, qint64 size, UsenetFileRowState state, bool isPar2 = false,
                 bool skipped = false, int index = 0)
{
    return QCborMap{
        {QStringLiteral("name"),    name},
        {QStringLiteral("size"),    size},
        {QStringLiteral("state"),   int(state)},
        {QStringLiteral("isPar2"),  isPar2},
        {QStringLiteral("skipped"), skipped},
        {QStringLiteral("index"),   index},
    };
}

QCborMap itemMap(int status, const QCborArray& files)
{
    return QCborMap{
        {QStringLiteral("id"),     QStringLiteral("rel")},
        {QStringLiteral("name"),   QStringLiteral("Some.Release")},
        {QStringLiteral("status"), status},
        {QStringLiteral("files"),  files},
    };
}

int countOf(const QByteArray& bar, quint8 code)
{
    return int(std::count(bar.cbegin(), bar.cend(), char(code)));
}

} // namespace

class tst_UsenetQueueModel : public QObject {
    Q_OBJECT

private slots:
    void aFileWithoutAMapIsDrawnFromItsState();
    void aReleaseBarLaysItsFilesOutBySize();
    void aCheckboxClickAsksAndChangesNothing();
    void hasCompletedFollowsTheRows();
    void aReplyWithChangesOnly();
    void ed3kSourcesFollowTheFiles();
    void missingFilesAreNotComplete();
};

void tst_UsenetQueueModel::aFileWithoutAMapIsDrawnFromItsState()
{
    UsenetFileRow f;
    f.state = UsenetFileRowState::Complete;
    QCOMPARE(usenetFileBar(f), QByteArray(1, char(kUsenetBarDone)));
    f.state = UsenetFileRowState::Skipped;
    QCOMPARE(usenetFileBar(f), QByteArray(1, char(kUsenetBarSkipped)));
    f.state = UsenetFileRowState::Queued;
    QCOMPARE(usenetFileBar(f), QByteArray(1, char(kUsenetBarQueued)));

    // The daemon's map wins whenever there is one.
    f.state = UsenetFileRowState::Partial;
    f.segmentMap = QByteArray::fromHex("01020300");
    QCOMPARE(usenetFileBar(f), f.segmentMap);
}

void tst_UsenetQueueModel::aReleaseBarLaysItsFilesOutBySize()
{
    const UsenetItemRow item = usenetRowFromCbor(itemMap(1, {
        fileMap(QStringLiteral("a.rar"), 3000, UsenetFileRowState::Complete),
        fileMap(QStringLiteral("b.rar"), 1000, UsenetFileRowState::Missing),
        // Held back and a hundred times larger: drawn, it would be the whole bar.
        fileMap(QStringLiteral("r.vol00+64.par2"), 300000, UsenetFileRowState::Held, true),
    }));

    QCOMPARE(item.bar.size(), 128);
    QCOMPARE(countOf(item.bar, kUsenetBarSkipped), 0);
    QCOMPARE(countOf(item.bar, kUsenetBarDone), 96);
    QCOMPARE(countOf(item.bar, kUsenetBarMissing), 32);
    // In file order: the finished archive first, the short one after it.
    QCOMPARE(quint8(item.bar.at(0)), kUsenetBarDone);
    QCOMPARE(quint8(item.bar.at(127)), kUsenetBarMissing);
}

void tst_UsenetQueueModel::aCheckboxClickAsksAndChangesNothing()
{
    UsenetQueueModel model;
    model.setItems({usenetRowFromCbor(itemMap(1, {
        fileMap(QStringLiteral("movie.mkv"), 5000, UsenetFileRowState::Partial, false, false, 0),
        fileMap(QStringLiteral("rel.par2"), 100, UsenetFileRowState::Queued, true, false, 1),
    }))});

    const QModelIndex release = model.index(0, 0);
    const QModelIndex movie = model.index(0, UsenetQueueModel::ColName, release);
    const QModelIndex par2 = model.index(1, UsenetQueueModel::ColName, release);

    QVERIFY(model.flags(movie) & Qt::ItemIsUserCheckable);
    QCOMPARE(movie.data(Qt::CheckStateRole).toInt(), int(Qt::Checked));
    QVERIFY(!(model.flags(par2) & Qt::ItemIsUserCheckable));
    QVERIFY(!par2.data(Qt::CheckStateRole).isValid());

    QSignalSpy asked(&model, &UsenetQueueModel::fileSkipRequested);
    QVERIFY(!model.setData(movie, int(Qt::Unchecked), Qt::CheckStateRole));
    QCOMPARE(asked.count(), 1);
    QCOMPARE(asked.at(0).at(0).toString(), QStringLiteral("rel"));
    QCOMPARE(asked.at(0).at(1).toInt(), 0);
    QVERIFY(asked.at(0).at(2).toBool());
    // Unchanged until the daemon's push says otherwise.
    QCOMPARE(movie.data(Qt::CheckStateRole).toInt(), int(Qt::Checked));

    // A finished release is past choosing.
    model.upsertItem(usenetRowFromCbor(itemMap(3, {
        fileMap(QStringLiteral("movie.mkv"), 5000, UsenetFileRowState::Complete, false, false, 0),
        fileMap(QStringLiteral("rel.par2"), 100, UsenetFileRowState::Held, true, false, 1),
    })));
    QVERIFY(!(model.flags(model.index(0, UsenetQueueModel::ColName, model.index(0, 0)))
              & Qt::ItemIsUserCheckable));
}

QTEST_MAIN(tst_UsenetQueueModel)
void tst_UsenetQueueModel::hasCompletedFollowsTheRows()
{
    const auto row = [](const QString& id, int status) {
        QCborMap m = itemMap(status, {});
        m.insert(QStringLiteral("id"), id);
        return usenetRowFromCbor(m);
    };

    UsenetQueueModel model;
    QVERIFY(!model.hasCompleted());

    // Failed (4) and Verifying (5) are not what Clear Completed removes.
    model.setItems({row(QStringLiteral("a"), 1), row(QStringLiteral("b"), 4)});
    QVERIFY(!model.hasCompleted());
    model.upsertItem(row(QStringLiteral("a"), 5));
    QVERIFY(!model.hasCompleted());

    model.upsertItem(row(QStringLiteral("a"), 3));
    QVERIFY(model.hasCompleted());

    model.removeItem(QStringLiteral("a"));
    QVERIFY(!model.hasCompleted());
}

void tst_UsenetQueueModel::aReplyWithChangesOnly()
{
    UsenetQueueModel model;
    const auto item = [](const QString& id, int status) {
        QCborMap m = itemMap(status, {fileMap(QStringLiteral("f"), 10, UsenetFileRowState::Queued)});
        m.insert(QStringLiteral("id"), id);
        return usenetRowFromCbor(m);
    };
    const QString a = QStringLiteral("a"), b = QStringLiteral("b"), c = QStringLiteral("c"), d = QStringLiteral("d");
    model.setItems({item(a, 0), item(b, 0), item(c, 0)});
    model.applyRows({item(c, 3), item(d, 0)}, {a}, false);
    QCOMPARE(model.itemCount(), 3);
    QVERIFY(!model.findById(a));
    QCOMPARE(model.findById(b)->status, UsenetRowStatus::Queued);
    QCOMPARE(model.findById(c)->status, UsenetRowStatus::Complete);
    QVERIFY(model.findById(d));
}

void tst_UsenetQueueModel::missingFilesAreNotComplete()
{
    UsenetQueueModel model;
    const auto row = [](const QString& missing) {
        QCborMap m = itemMap(3, {fileMap(QStringLiteral("f.mkv"), 10, UsenetFileRowState::Complete)});
        m[QStringLiteral("percent")] = 100.0;
        m[QStringLiteral("missing")] = missing;
        return usenetRowFromCbor(m);
    };
    model.setItems({row(QStringLiteral("/Volumes/WD/in"))});
    const auto at = [&model](int col, int role, const QModelIndex& parent = {}) { return model.index(0, col, parent).data(role); };
    constexpr int progress = UsenetQueueModel::ColProgress, status = UsenetQueueModel::ColStatus;
    QCOMPARE(at(progress, Qt::UserRole).toDouble(), 0.0);
    QCOMPARE(at(progress, kUsenetBarCompleteRole).toBool(), false);
    QVERIFY(at(status, Qt::DisplayRole).toString().contains(QDir::toNativeSeparators(QStringLiteral("/Volumes/WD/in"))));
    QCOMPARE(at(progress, kUsenetBarCompleteRole, model.index(0, 0)).toBool(), false);
    model.setItems({row({})});   // back
    QCOMPARE(at(progress, Qt::UserRole).toDouble(), 100.0);
    QCOMPARE(at(progress, kUsenetBarCompleteRole).toBool(), true);
    QCOMPARE(at(progress, kUsenetBarCompleteRole, model.index(0, 0)).toBool(), true);
}

void tst_UsenetQueueModel::ed3kSourcesFollowTheFiles()
{
    const auto source = [](const QString& key, const QString& state) {
        return QCborMap{
            {QStringLiteral("userHash"), key},
            {QStringLiteral("userName"), QString(QStringLiteral("peer-") + key)},
            {QStringLiteral("addr"), QStringLiteral("192.0.2.7")},
            {QStringLiteral("port"), 4662},
            {QStringLiteral("downloadState"), state},
            {QStringLiteral("datarate"), 2048},
            {QStringLiteral("availPartCount"), 1},
            {QStringLiteral("partCount"), 2},
            {QStringLiteral("sourcePartMap"), QCborArray{1, 0}},
            {QStringLiteral("key"), QStringLiteral("Node")},
            {QStringLiteral("join"), QStringLiteral("usenet")},
        };
    };
    QCborMap item = itemMap(1, {fileMap(QStringLiteral("movie.mkv"), 5000, UsenetFileRowState::Partial)});
    item.insert(QStringLiteral("ed3kSources"), QCborArray{source(QStringLiteral("a"), QStringLiteral("Downloading"))});

    UsenetQueueModel model;
    model.setItems({usenetRowFromCbor(item)});
    const QModelIndex release = model.index(0, 0);
    QCOMPARE(model.rowCount(release), 2);
    const QModelIndex peer = model.index(1, UsenetQueueModel::ColName, release);
    QVERIFY(!model.fileAt(peer));
    QVERIFY(model.ed3kSourceAt(peer));
    QCOMPARE(peer.data().toString(), QStringLiteral("peer-a"));
    QVERIFY(!(model.flags(peer) & Qt::ItemIsUserCheckable));
    QVERIFY(model.index(1, UsenetQueueModel::ColStatus, release).data().toString().contains(QStringLiteral("192.0.2.7:4662")));
    QCOMPARE(model.index(1, UsenetQueueModel::ColProgress, release).data(kUsenetBarRole).toByteArray().size(), 2);
    QVERIFY(!model.ed3kSourceAt(model.index(0, 0, release)));

    // a second source, then none: the rows follow
    item.insert(QStringLiteral("ed3kSources"), QCborArray{source(QStringLiteral("a"), QStringLiteral("OnQueue")),
                                                          source(QStringLiteral("b"), QStringLiteral("Downloading"))});
    model.upsertItem(usenetRowFromCbor(item));
    QCOMPARE(model.rowCount(release), 3);
    item.remove(QStringLiteral("ed3kSources"));
    model.upsertItem(usenetRowFromCbor(item));
    QCOMPARE(model.rowCount(release), 1);
}

#include "tst_UsenetQueueModel.moc"
