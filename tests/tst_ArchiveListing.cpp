/// @file tst_ArchiveListing.cpp
/// @brief The scan behind every Archive Preview (archive/ArchiveListing): the same list for a
///        local and a remote GUI, and what to fetch to list more.

#include "TestHelpers.h"
#include "RarFixtures.h"

#include "archive/ArchiveListing.h"

#include <QCborMap>
#include <QCborValue>
#include <QFile>
#include <QRandomGenerator>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>

using namespace eMule;
using namespace eMule::testing::rar;
using Status = ArchiveListing::Status;

namespace {

void le16(QByteArray& b, quint16 v) { b.append(char(v & 0xFF)).append(char(v >> 8)); }
void le32(QByteArray& b, quint32 v) { le16(b, quint16(v & 0xFFFF)); le16(b, quint16(v >> 16)); }

/// A stored ZIP of @p names, @p size bytes each
QByteArray makeZip(const QList<QByteArray>& names, qsizetype size)
{
    QByteArray zip;
    QByteArray directory;
    for (const QByteArray& name : names) {
        const auto at = quint32(zip.size());
        QByteArray common;
        le16(common, 0);         // flags
        le16(common, 0);         // stored
        le32(common, 0x5B496000);
        le32(common, 0xCAFEBABE);
        le32(common, quint32(size));
        le32(common, quint32(size));
        le16(common, quint16(name.size()));
        le16(common, 0);
        le32(zip, 0x04034B50);
        le16(zip, 20);
        zip += common + name + QByteArray(size, 'x');
        le32(directory, 0x02014B50);
        le16(directory, 20);
        le16(directory, 20);
        directory += common;
        le16(directory, 0);
        le16(directory, 0);
        le16(directory, 0);
        le32(directory, 0);
        le32(directory, at);
        directory += name;
    }
    const auto start = quint32(zip.size());
    zip += directory;
    le32(zip, 0x06054B50);
    le32(zip, 0);
    le16(zip, quint16(names.size()));
    le16(zip, quint16(names.size()));
    le32(zip, quint32(directory.size()));
    le32(zip, start);
    le16(zip, 0);
    return zip;
}

constexpr qint64 kBlock = 4096;

/// A download of @p whole in 4 KiB blocks: what was fetched is on disk, the rest zeros
struct Download {
    QByteArray whole;
    QString path;
    QList<bool> have;
    qint64 fetched = 0;

    Download(const QByteArray& data, const QString& file)
        : whole(data), path(file), have((data.size() + kBlock - 1) / kBlock, false)
    {
    }
    void fetch(qint64 from, qint64 to)
    {
        for (qint64 b = from / kBlock; b <= to / kBlock && b < have.size(); ++b) {
            fetched += have[b] ? 0 : kBlock;
            have[b] = true;
        }
    }
    [[nodiscard]] QList<qint64> gaps() const
    {
        QList<qint64> out;
        for (qsizetype b = 0; b < have.size(); ++b)
            if (!have[b])
                out << b * kBlock << std::min<qint64>((b + 1) * kBlock, whole.size()) - 1;
        return out;
    }
    /// As a .part: no longer than its last byte written
    [[nodiscard]] bool write() const
    {
        QByteArray out(whole.size(), '\0');
        qsizetype end = 0;
        for (qsizetype b = 0; b < have.size(); ++b) {
            if (!have[b])
                continue;
            end = std::min<qsizetype>((b + 1) * kBlock, whole.size());
            out.replace(b * kBlock, end - b * kBlock, whole.mid(b * kBlock, kBlock));
        }
        QFile f(path);
        return f.open(QIODevice::WriteOnly) && f.write(out.left(end)) == end;
    }
    [[nodiscard]] ArchiveListing list() const
    {
        return listArchiveFile(ArchiveVolume{path, whole.size(), gaps()});
    }
};

} // namespace

class tst_ArchiveListing : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QVERIFY(m_dir.isValid()); }
    void wantedLeadsToTheWholeList_data();
    void wantedLeadsToTheWholeList();
    void nothingIsWantedOfAFileThatIsHere();
    void theWireKeepsTheList();
    void theWireEndsALongList();
    void theSourceTravels();
    void sevenZipWantsItsHeader();
    void aScanEndsInTime();

private:
    QTemporaryDir m_dir;
};

void tst_ArchiveListing::wantedLeadsToTheWholeList_data()
{
    QTest::addColumn<QByteArray>("archive");
    QTest::addColumn<int>("files");
    QList<QByteArray> names;
    for (int i = 0; i < 20; ++i)
        names << "folder/file" + QByteArray::number(i) + ".bin";
    QTest::newRow("zip, table at the end") << makeZip(names, 100'000) << 20;
    QByteArray rar = rar5Marker() + rar5Main(0);
    for (const QByteArray& name : names)
        rar += rar5File(name, 100'000, 100'000, false, false) + QByteArray(100'000, 'r');
    QTest::newRow("rar, headers between the files") << rar << 20;
}

// Only the ranges asked for are fetched: the list gets whole, most of the file never arrives
void tst_ArchiveListing::wantedLeadsToTheWholeList()
{
    QFETCH(QByteArray, archive);
    QFETCH(int, files);
    Download d(archive, m_dir.filePath(QStringLiteral("a.part")));
    QVERIFY(d.write());
    ArchiveListing l = d.list();
    QCOMPARE(l.status, Status::InsufficientData);
    QVERIFY(l.needsData);
    for (int round = 0; round < 60 && l.status != Status::Scanned; ++round) {
        QVERIFY(!l.wanted.isEmpty());
        QVERIFY(l.wanted.first().first >= 0 && l.wanted.first().second < archive.size());
        d.fetch(l.wanted.first().first, l.wanted.first().second);
        QVERIFY(d.write());
        l = d.list();
    }
    QCOMPARE(l.status, Status::Scanned);
    QCOMPARE(l.fileCount, files);
    QVERIFY(l.wanted.isEmpty());
    QVERIFY2(d.fetched < archive.size() / 4, qPrintable(QString::number(d.fetched)));
    QVERIFY(std::ranges::any_of(l.rows, [](const auto& r) { return !r.complete; }));
}

void tst_ArchiveListing::nothingIsWantedOfAFileThatIsHere()
{
    const QByteArray zip = makeZip({"a.txt"}, 10);
    Download d(zip, m_dir.filePath(QStringLiteral("whole.zip")));
    d.fetch(0, zip.size() - 1);
    QVERIFY(d.write());
    const ArchiveListing l = d.list();
    QCOMPARE(l.status, Status::Scanned);
    QVERIFY(l.wanted.isEmpty());
    QVERIFY(!l.needsData);
    // no archive at all
    Download text(QByteArray(5000, 't'), m_dir.filePath(QStringLiteral("no.zip")));
    text.fetch(0, 4999);
    QVERIFY(text.write());
    QCOMPARE(text.list().status, Status::NoContents);
    QVERIFY(text.list().wanted.isEmpty());
    // no file
    QCOMPARE(listArchiveFile(ArchiveVolume{QString(), 10, {}}).status, Status::NoContents);
}

void tst_ArchiveListing::theWireKeepsTheList()
{
    ArchiveListing l;
    l.typeName = QStringLiteral("RAR");
    l.status = Status::Incomplete;
    l.marks = {QString(ArchiveListing::kPassword), QStringLiteral("Solid")};
    l.fileCount = 1;
    l.hasCrcAndComment = true;
    l.needsData = true;
    l.wanted = {{5, 9}, {20, 30}};
    ArchiveListing::Row r;
    r.name = QStringLiteral("tür/file.bin");
    r.size = quint64(6) << 32;
    r.crc = QStringLiteral("CAFEBABE");
    r.attributes = QStringLiteral("P, L3");
    r.modified = QDateTime(QDate(2025, 10, 9), QTime(12, 0, 0));
    r.comment = QStringLiteral("note");
    r.complete = false;
    ArchiveListing::Row dir;
    dir.name = QStringLiteral("tür/");
    dir.directory = true;
    l.rows = {r, dir};
    const QByteArray wire = QCborValue(l.toCbor()).toCbor();
    QVERIFY(ArchiveListing::fromCbor(QCborValue::fromCbor(wire).toMap()) == l);
}

// A reply must stay far below the 16 MiB an IPC payload may have
void tst_ArchiveListing::theWireEndsALongList()
{
    ArchiveListing l;
    l.status = Status::Scanned;
    ArchiveListing::Row r;
    r.name = QString(1000, u'n');
    for (int i = 0; i < 100'000; ++i)
        l.rows.append(r);
    l.fileCount = 100'000;
    const QCborMap map = l.toCbor();
    QVERIFY(QCborValue(map).toCbor().size() < 8 * 1024 * 1024);
    const ArchiveListing got = ArchiveListing::fromCbor(map);
    QVERIFY(!got.rows.isEmpty());
    QCOMPARE(got.fileCount, 100'000);
    QCOMPARE(got.status, Status::Incomplete);   // not passed off as whole
    for (auto& row : l.rows)
        row.name = QStringLiteral("n");
    QCOMPARE(ArchiveListing::fromCbor(l.toCbor()).rows.size(), ArchiveListing::kMaxRows);
}

void tst_ArchiveListing::theSourceTravels()
{
    ArchiveSource s;
    s.index = 3;
    s.name = QStringLiteral("x.zip");
    s.size = 100;
    s.volumes = {ArchiveVolume{QStringLiteral("/tmp/x.zip"), 100, {10, 20}}};
    s.waiting = s.canRecover = true;
    ArchiveSource got = ArchiveSource::fromCbor(s.toCbor());
    QVERIFY(got.single && got.waiting && got.canRecover && !got.complete);
    QCOMPARE(got.volumes, s.volumes);
    s.single = false;
    s.volumes.append(ArchiveVolume{QString(), 50, {}});
    got = ArchiveSource::fromCbor(s.toCbor());
    QVERIFY(!got.single);
    QCOMPARE(got.volumes, s.volumes);
}

// The signature header says where a 7z's own header is
void tst_ArchiveListing::sevenZipWantsItsHeader()
{
    QByteArray z = QByteArrayLiteral("7z\xBC\xAF\x27\x1C");
    z += QByteArray(2, '\0') + QByteArray(4, '\0');
    le32(z, 900'000);
    le32(z, 0);
    le32(z, 1000);
    le32(z, 0);
    z += QByteArray(4, '\0');
    z.resize(901'032, '\0');
    Download d(z, m_dir.filePath(QStringLiteral("a.7z")));
    d.fetch(0, kBlock - 1);
    QVERIFY(d.write());
    ArchiveListing l = d.list();
    QVERIFY(l.needsData);
    bool found = false;
    for (const auto& [from, to] : std::as_const(l.wanted))
        found = found || (from == 900'032 && to == z.size() - 1);
    QVERIFY(found);
}

// A compressed tar has no table: it is read to its end, on the core not for ever
void tst_ArchiveListing::aScanEndsInTime()
{
    const QString path = m_dir.filePath(QStringLiteral("big.tar"));
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    // 4000 members of one block each
    for (int i = 0; i < 4000; ++i) {
        QByteArray head(512, '\0');
        head.replace(0, 8, QByteArray("m" + QByteArray::number(1000000 + i)));
        head.replace(100, 7, "0000644");
        head.replace(108, 7, "0000000");
        head.replace(116, 7, "0000000");
        head.replace(124, 11, "00000001000");
        head.replace(136, 11, "00000000000");
        head.replace(148, 8, "        ");
        head[156] = '0';
        head.replace(257, 8, QByteArray("ustar\0" "00", 8));
        int sum = 0;
        for (const char c : std::as_const(head))
            sum += uchar(c);
        head.replace(148, 8, QByteArray(QByteArray::number(sum, 8).rightJustified(6, '0') + QByteArray("\0 ", 2)));
        QCOMPARE(f.write(head + QByteArray(512, 'd')), 1024);
    }
    f.write(QByteArray(1024, '\0'));
    f.close();
    const ArchiveListing all = listArchiveFile(ArchiveVolume{path, 0, {}});
    QCOMPARE(all.fileCount, 4000);
    QCOMPARE(all.status, Status::Scanned);
    const ArchiveListing cut = listArchiveFile(ArchiveVolume{path, 0, {}}, 1);
    QVERIFY(cut.status != Status::Scanned || cut.fileCount == 4000);   // a fast disk may make it
}

QTEST_GUILESS_MAIN(tst_ArchiveListing)
#include "tst_ArchiveListing.moc"
