/// @file tst_ArchiveListingBridge.cpp
/// @brief Archive Preview over IPC (GetArchiveListing, CreateArchivePreview, DropArchiveCopy):
///        a local client gets paths and nothing is copied for it, a remote one gets the list
///        and a copy it reads with ReadStream, gone afterwards.

#include "TestHelpers.h"

#include "ArchiveCopies.h"
#include "ArchiveListingBridge.h"
#include "IpcStreamBridge.h"

#include "app/AppContext.h"
#include "files/KnownFile.h"
#include "files/KnownFileList.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "prefs/Preferences.h"
#include "transfer/DownloadQueue.h"

#include <QCborArray>
#include <QCborMap>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <cstring>
#include <memory>
#include <optional>

using namespace eMule;
using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

void le16(QByteArray& b, quint16 v) { b.append(char(v & 0xFF)).append(char(v >> 8)); }
void le32(QByteArray& b, quint32 v) { le16(b, quint16(v & 0xFFFF)); le16(b, quint16(v >> 16)); }

quint32 crc32Of(const QByteArray& data)
{
    quint32 crc = 0xFFFFFFFFu;
    for (const char c : data) {
        crc ^= quint8(c);
        for (int k = 0; k < 8; ++k)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

/// A stored ZIP: alpha.bin, beta.bin; its central directory's offset in @p directory
QByteArray makeZip(qsizetype size, qint64* directory)
{
    QByteArray zip;
    QByteArray table;
    for (const QByteArray& name : {QByteArray("alpha.bin"), QByteArray("beta.bin")}) {
        const auto at = quint32(zip.size());
        QByteArray common;
        le16(common, 0);
        le16(common, 0);
        le32(common, 0x5B496000);
        le32(common, crc32Of(QByteArray(size, name.at(0))));
        le32(common, quint32(size));
        le32(common, quint32(size));
        le16(common, quint16(name.size()));
        le16(common, 0);
        le32(zip, 0x04034B50);
        le16(zip, 20);
        zip += common + name + QByteArray(size, name.at(0));
        le32(table, 0x02014B50);
        le16(table, 20);
        le16(table, 20);
        table += common;
        le16(table, 0);
        le16(table, 0);
        le16(table, 0);
        le32(table, 0);
        le32(table, at);
        table += name;
    }
    *directory = zip.size();
    le32(table, 0x06054B50);
    le32(table, 0);
    le16(table, 2);
    le16(table, 2);
    le32(table, quint32(table.size() - 12));
    le32(table, quint32(zip.size()));
    le16(table, 0);
    return zip + table;
}

QString hex(const uint8* hash)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(hash), 16).toHex());
}

} // namespace

class tst_ArchiveListingBridge : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();
    void aSharedFile();
    void aDownloadsHeadersAreFetchedFirst();
    void nothingIsFetchedWithSeekingOff();
    void unknownOnes();
    void aLocalPreviewFileIsTheOnlyOne();
    void aRemoteCopyIsReadAndDropped();
    void aCopyGoesWithItsClient();
    void onlyOneAtATime();
    void aSharedFileIsExtractedInPlace();
    void aDownloadsWholeFilesAreExtractedForTransfer();

private:
    std::optional<IpcMessage> ask(IpcMessage msg, QObject* owner = nullptr);
    IpcMessage listing(const QString& kind, const QString& id, bool fetch, bool scan, const QCborArray& wanted = {});
    IpcMessage create(bool transfer);
    [[nodiscard]] QStringList tempEntries() const;

    QTemporaryDir m_dir;
    QString m_temp;
    std::unique_ptr<DownloadQueue> m_queue;
    PartFile* m_part = nullptr;
    QString m_sharedHash;
    QString m_partHash;
    QString m_zipPath;
    QByteArray m_zip;
    qint64 m_directory = 0;
    QStringList m_before;
};

void tst_ArchiveListingBridge::initTestCase()
{
    QVERIFY(m_dir.isValid());
    thePrefs.load(m_dir.filePath(QStringLiteral("prefs.yaml")));
    thePrefs.setConfigDir(m_dir.path());
    m_temp = m_dir.filePath(QStringLiteral("temp"));
    QVERIFY(QDir().mkpath(m_temp));
    thePrefs.setTempDirs({m_temp});

    m_zip = makeZip(300'000, &m_directory);
    m_zipPath = m_dir.filePath(QStringLiteral("files.zip"));
    QFile f(m_zipPath);
    QVERIFY(f.open(QIODevice::WriteOnly));
    QCOMPARE(f.write(m_zip), m_zip.size());
    f.close();

    auto* known = new KnownFileList;
    theApp.knownFileList = known;
    auto* shared = new SharedFileList(known, this);
    theApp.sharedFileList = shared;
    uint8 hash[16];
    std::memset(hash, 0x5A, sizeof(hash));
    auto* kf = new KnownFile;
    kf->setFileHash(hash);
    kf->setFileName(QStringLiteral("files.zip"));
    kf->setFileSize(static_cast<uint64>(m_zip.size()));
    kf->setFilePath(m_zipPath);
    QVERIFY(shared->safeAddKFile(kf));
    m_sharedHash = hex(hash);

    // a download with the first file of the ZIP and half of the second
    m_queue = std::make_unique<DownloadQueue>();
    theApp.downloadQueue = m_queue.get();
    m_part = new PartFile;
    std::memset(hash, 0x3C, sizeof(hash));
    m_part->setFileHash(hash);
    m_part->setFileName(QStringLiteral("download.zip"));
    m_part->setFileSize(static_cast<uint64>(m_zip.size()));
    m_part->setTmpPath(m_temp);
    QVERIFY(m_part->createPartFile(m_temp));
    QByteArray arrived = m_zip.left(450'000);
    m_part->writeToBuffer(static_cast<uint64>(arrived.size()), reinterpret_cast<const uint8*>(arrived.constData()), 0,
                          static_cast<uint64>(arrived.size() - 1), nullptr);
    m_part->flushBuffer();
    m_queue->addDownload(m_part);
    m_partHash = hex(hash);
    QCOMPARE(m_part->missingOnDisk().size(), std::size_t{1});
    m_before = tempEntries();
}

void tst_ArchiveListingBridge::cleanupTestCase()
{
    theApp.downloadQueue = nullptr;
    theApp.sharedFileList = nullptr;
    theApp.knownFileList = nullptr;
    m_queue.reset();
}

std::optional<IpcMessage> tst_ArchiveListingBridge::ask(IpcMessage msg, QObject* owner)
{
    auto got = std::make_shared<std::optional<IpcMessage>>();
    const auto reply = [got](const IpcMessage& r) { *got = r; };
    if (!owner)
        owner = this;
    const IpcMessage tagged = msg.withSeqId(7);
    if (!ArchiveListingBridge::handleRequest(tagged, owner, reply)
        && !IpcStreamBridge::handleRequest(tagged, owner, reply))
        return std::nullopt;
    QElapsedTimer clock;
    clock.start();
    while (!*got && clock.elapsed() < 5000)
        QTest::qWait(10);
    return *got;
}

IpcMessage tst_ArchiveListingBridge::listing(const QString& kind, const QString& id, bool fetch, bool scan,
                                             const QCborArray& wanted)
{
    IpcMessage msg(IpcMsgType::GetArchiveListing);
    msg.append(kind);
    msg.append(id);
    msg.append(qint64(0));
    msg.append(fetch);
    msg.append(scan);
    msg.append(wanted);
    return msg;
}

IpcMessage tst_ArchiveListingBridge::create(bool transfer)
{
    IpcMessage msg(IpcMsgType::CreateArchivePreview);
    msg.append(QStringLiteral("ed2k"));
    msg.append(m_partHash);
    msg.append(qint64(0));
    msg.append(transfer);
    return msg;
}

QStringList tst_ArchiveListingBridge::tempEntries() const
{
    // without the download's own .part, .met and .bak
    QStringList out = QDir(m_temp).entryList(QDir::AllEntries | QDir::NoDotAndDotDot, QDir::Name);
    out.removeIf([](const QString& name) { return name.startsWith(QLatin1StringView("000.part")); });
    return out;
}

void tst_ArchiveListingBridge::aSharedFile()
{
    // beside the core: where it is, nothing scanned
    auto r = ask(listing(QStringLiteral("ed2k"), m_sharedHash, true, false));
    QVERIFY(r && r->fieldBool(0));
    QCOMPARE(r->fieldMap(1).value(QStringLiteral("path")).toString(), m_zipPath);
    QVERIFY(!r->fieldMap(1).contains(QStringLiteral("listing")));
    QVERIFY(r->fieldMap(1).value(QStringLiteral("complete")).toBool());
    // elsewhere: the list, no paths
    r = ask(listing(QStringLiteral("ed2k"), m_sharedHash, true, true));
    QVERIFY(r && r->fieldBool(0));
    QCOMPARE(r->seqId(), 7);
    QVERIFY(!r->fieldMap(1).contains(QStringLiteral("path")));
    const auto l = ArchiveListing::fromCbor(r->fieldMap(1).value(QStringLiteral("listing")).toMap());
    QCOMPARE(l.status, ArchiveListing::Status::Scanned);
    QCOMPARE(l.fileCount, 2);
    QCOMPARE(l.rows.at(1).name, QStringLiteral("beta.bin"));
    QTRY_COMPARE(tempEntries(), m_before);   // deleted on the pool
}

// Both ways: the end record is missing, so the end of the file is fetched first
void tst_ArchiveListingBridge::aDownloadsHeadersAreFetchedFirst()
{
    thePrefs.setDownloadSeeking(true);
    QVERIFY(!m_part->streamFocus());
    auto r = ask(listing(QStringLiteral("ed2k"), m_partHash, false, true));
    QVERIFY(r && r->fieldBool(0));
    QVERIFY(!m_part->streamFocus());   // not asked to fetch

    r = ask(listing(QStringLiteral("ed2k"), m_partHash, true, true));
    QVERIFY(r && r->fieldBool(0));
    const QCborMap m = r->fieldMap(1);
    QVERIFY(m.value(QStringLiteral("waiting")).toBool());
    QVERIFY(m.value(QStringLiteral("canRecover")).toBool());
    const auto l = ArchiveListing::fromCbor(m.value(QStringLiteral("listing")).toMap());
    QCOMPARE(l.status, ArchiveListing::Status::Incomplete);
    QCOMPARE(l.rows.size(), 2);
    QVERIFY(!l.rows.at(1).complete);
    QVERIFY(m_part->streamFocus());
    QVERIFY(*m_part->streamFocus() >= uint64(m_zip.size() - 22 - 0xFFFF));

    // a local client scans itself and tells what it missed
    r = ask(listing(QStringLiteral("ed2k"), m_partHash, true, false, QCborArray{500'000, 500'100}));
    QVERIFY(r && r->fieldBool(0));
    QVERIFY(QFile::exists(r->fieldMap(1).value(QStringLiteral("path")).toString()));
    QCOMPARE(m_part->streamFocus().value_or(0), uint64(500'000));
    QCOMPARE(r->fieldMap(1).value(QStringLiteral("gaps")).toArray().at(0).toInteger(), 450'000);
}

void tst_ArchiveListingBridge::nothingIsFetchedWithSeekingOff()
{
    thePrefs.setDownloadSeeking(false);
    const auto before = m_part->streamFocus();
    const auto r = ask(listing(QStringLiteral("ed2k"), m_partHash, true, false, QCborArray{520'000, 520'100}));
    QVERIFY(r && r->fieldBool(0));
    QVERIFY(!r->fieldMap(1).value(QStringLiteral("waiting")).toBool());
    QCOMPARE(m_part->streamFocus(), before);
}

void tst_ArchiveListingBridge::unknownOnes()
{
    for (const QString& kind : {QStringLiteral("ed2k"), QStringLiteral("ed3k"), QStringLiteral("torrent"),
                                QStringLiteral("usenet"), QStringLiteral("other"), QString()}) {
        for (const bool scan : {false, true}) {
            const auto r = ask(listing(kind, QString(32, u'1'), true, scan));
            QVERIFY2(r, qPrintable(kind));
            QCOMPARE(r->type(), IpcMsgType::Error);
        }
    }
    const auto r = ask(listing(QStringLiteral("ed2k"), QStringLiteral("../../etc/passwd"), true, true));
    QVERIFY(r && r->type() == IpcMsgType::Error);
    QVERIFY(!ask(IpcMessage(IpcMsgType::GetStats)));
}

// Beside the core: the one file in the temp folder it always was
void tst_ArchiveListingBridge::aLocalPreviewFileIsTheOnlyOne()
{
    const auto r = ask(create(false));
    QVERIFY(r && r->fieldBool(0));
    const QString path = r->fieldString(1);
    QCOMPARE(path, QDir(m_temp).filePath(QStringLiteral("downl-rec.zip")));
    QCOMPARE(r->fieldCount(), 2);
    QStringList expected = m_before;
    expected << QStringLiteral("downl-rec.zip");
    expected.sort();
    QStringList now = tempEntries();
    now.sort();
    QCOMPARE(now, expected);
    // what it holds can be listed whole
    const ArchiveListing l = listArchiveFile(ArchiveVolume{path, 0, {}});
    QCOMPARE(l.status, ArchiveListing::Status::Scanned);
    QCOMPARE(l.rows.first().name, QStringLiteral("alpha.bin"));
    QVERIFY(QFile::remove(path));
}

void tst_ArchiveListingBridge::aRemoteCopyIsReadAndDropped()
{
    auto r = ask(create(true));
    QVERIFY(r && r->fieldBool(0));
    const QString path = r->fieldString(1);
    const QCborMap copy = r->fieldMap(2);
    const QString id = copy.value(QStringLiteral("id")).toString();
    const qint64 size = copy.value(QStringLiteral("size")).toInteger();
    QCOMPARE(copy.value(QStringLiteral("name")).toString(), QStringLiteral("downl-rec.zip"));
    QVERIFY(QFile::exists(path));

    QByteArray got;
    while (got.size() < size) {
        IpcMessage read(IpcMsgType::ReadStream);
        read.append(id);
        read.append(qint64(got.size()));
        read.append(qint64(100'000));
        r = ask(read);
        QVERIFY(r && r->fieldBool(0));
        const QByteArray data = r->fieldMap(1).value(QStringLiteral("data")).toByteArray();
        QVERIFY(!data.isEmpty());
        got += data;
    }
    QFile f(path);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QCOMPARE(got, f.readAll());
    f.close();

    // another client has no use for the id
    QObject other;
    IpcMessage read(IpcMsgType::ReadStream);
    read.append(id);
    read.append(qint64(0));
    read.append(qint64(10));
    r = ask(read, &other);
    QVERIFY(r && !r->fieldBool(0));
    IpcMessage drop(IpcMsgType::DropArchiveCopy);
    drop.append(id);
    r = ask(drop, &other);
    QVERIFY(r && !r->fieldBool(0));
    QVERIFY(QFile::exists(path));

    r = ask(drop);
    QVERIFY(r && r->fieldBool(0));
    QTRY_COMPARE(tempEntries(), m_before);   // deleted on the pool
    r = ask(read);
    QVERIFY(r && !r->fieldBool(0));
}

void tst_ArchiveListingBridge::aCopyGoesWithItsClient()
{
    auto client = std::make_unique<QObject>();
    const auto r = ask(create(true), client.get());
    QVERIFY(r && r->fieldBool(0));
    QVERIFY(tempEntries() != m_before);
    client.reset();
    QTRY_COMPARE(tempEntries(), m_before);

    // gone while it was built: nothing left either
    client = std::make_unique<QObject>();
    bool replied = false;
    QVERIFY(ArchiveListingBridge::handleRequest(create(true).withSeqId(8), client.get(),
                                                [&replied](const IpcMessage&) { replied = true; }));
    client.reset();
    QTRY_VERIFY(!m_part->isRecoveringArchive());
    QTRY_COMPARE(tempEntries(), m_before);
    QVERIFY(!replied);
}

void tst_ArchiveListingBridge::onlyOneAtATime()
{
    QList<IpcMessage> replies;
    const auto reply = [&replies](const IpcMessage& r) { replies.append(r); };
    QVERIFY(ArchiveListingBridge::handleRequest(create(true).withSeqId(1), this, reply));
    QVERIFY(ArchiveListingBridge::handleRequest(create(true).withSeqId(2), this, reply));
    QTRY_COMPARE(replies.size(), 2);
    // the second one is refused at once, or built after the first was done
    const auto ok = std::ranges::count_if(replies, [](const IpcMessage& r) { return r.type() != IpcMsgType::Error; });
    QVERIFY(ok >= 1);
    for (const IpcMessage& r : std::as_const(replies)) {
        if (r.type() == IpcMsgType::Error)
            continue;
        IpcMessage drop(IpcMsgType::DropArchiveCopy);
        drop.append(r.fieldMap(2).value(QStringLiteral("id")).toString());
        const auto dropped = ask(drop);
        QVERIFY(dropped && dropped->fieldBool(0));
    }
    QTRY_COMPARE(tempEntries(), m_before);   // deleted on the pool
}

namespace {

IpcMessage extract(const QString& hash, bool transfer, const QStringList& entries, const QString& folder = {})
{
    IpcMessage msg(IpcMsgType::ExtractArchive);
    msg.append(QStringLiteral("ed2k"));
    msg.append(hash);
    msg.append(qint64(0));
    msg.append(transfer);
    msg.append(QCborArray::fromStringList(entries));
    msg.append(folder);
    return msg;
}

} // namespace

// Beside the core: into the client's folder, only what was asked
void tst_ArchiveListingBridge::aSharedFileIsExtractedInPlace()
{
    const QString folder = m_dir.filePath(QStringLiteral("out"));
    auto r = ask(extract(m_sharedHash, false, {QStringLiteral("beta.bin")}, folder));
    QVERIFY(r && r->type() == IpcMsgType::Error);
    QCOMPARE(r->fieldInt(0), 412);   // not on the core's disk
    QVERIFY(QDir().mkpath(folder));
    r = ask(extract(m_sharedHash, false, {}, folder));
    QVERIFY(r && r->type() == IpcMsgType::Error);

    r = ask(extract(m_sharedHash, false, {QStringLiteral("beta.bin")}, folder));
    QVERIFY(r && r->fieldBool(0));
    const QCborArray files = r->fieldMap(1).value(QStringLiteral("files")).toArray();
    QCOMPARE(files.size(), 1);
    QCOMPARE(files.at(0).toMap().value(QStringLiteral("path")).toString(), QStringLiteral("beta.bin"));
    QVERIFY(!files.at(0).toMap().contains(QStringLiteral("id")));
    QCOMPARE(QDir(folder).entryList(QDir::Files), QStringList{QStringLiteral("beta.bin")});
    QFile f(QDir(folder).filePath(QStringLiteral("beta.bin")));
    QVERIFY(f.open(QIODevice::ReadOnly));
    QCOMPARE(f.readAll(), QByteArray(300'000, 'b'));
    QTRY_COMPARE(tempEntries(), m_before);   // deleted on the pool
}

// A download in progress, for a client elsewhere: from its preview file, then read and dropped
void tst_ArchiveListingBridge::aDownloadsWholeFilesAreExtractedForTransfer()
{
    // the second file has not arrived whole
    auto r = ask(extract(m_partHash, true, {QStringLiteral("beta.bin")}));
    QVERIFY(r && r->type() == IpcMsgType::Error);
    QTRY_COMPARE(tempEntries(), m_before);

    r = ask(extract(m_partHash, true, {QStringLiteral("alpha.bin"), QStringLiteral("beta.bin")}));
    QVERIFY(r && r->fieldBool(0));
    const QCborArray files = r->fieldMap(1).value(QStringLiteral("files")).toArray();
    QCOMPARE(files.size(), 1);
    const QCborMap file = files.at(0).toMap();
    QCOMPARE(file.value(QStringLiteral("path")).toString(), QStringLiteral("alpha.bin"));
    QCOMPARE(file.value(QStringLiteral("size")).toInteger(), 300'000);
    const QString id = file.value(QStringLiteral("id")).toString();
    QByteArray got;
    while (got.size() < 300'000) {
        IpcMessage read(IpcMsgType::ReadStream);
        read.append(id);
        read.append(qint64(got.size()));
        read.append(qint64(100'000));
        r = ask(read);
        QVERIFY(r && r->fieldBool(0));
        const QByteArray data = r->fieldMap(1).value(QStringLiteral("data")).toByteArray();
        QVERIFY(!data.isEmpty());
        got += data;
    }
    QCOMPARE(got, QByteArray(300'000, 'a'));
    QVERIFY(tempEntries() != m_before);   // only the files' folder; the preview file went
    QTRY_COMPARE(tempEntries().size(), m_before.size() + 1);
    IpcMessage drop(IpcMsgType::DropArchiveCopy);
    drop.append(id);
    r = ask(drop);
    QVERIFY(r && r->fieldBool(0));
    QTRY_COMPARE(tempEntries(), m_before);   // deleted on the pool
}

QTEST_GUILESS_MAIN(tst_ArchiveListingBridge)
#include "tst_ArchiveListingBridge.moc"
