/// @file tst_ArchivePreviewLoader.cpp
/// @brief The Archive Preview's way to its list and its preview file: beside the core it reads
///        and opens the core's own files, else the core scans and the copy comes over IPC.

#include "TestHelpers.h"

#include "MockCore.h"

#include "app/IpcClient.h"
#include "archive/ArchiveListing.h"
#include "dialogs/ArchivePreviewLoader.h"
#include "dialogs/ArchivePreviewPanel.h"
#include "prefs/Preferences.h"
#include "utils/ArchivePreviewFile.h"

#include <QCborArray>
#include <QCborMap>
#include <QFile>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QLabel>
#include <QPushButton>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTreeView>

using namespace eMule;
using namespace eMule::Ipc;
using testing::MockCore;

namespace {

/// No entries, one end record
QByteArray emptyZip()
{
    return QByteArray("PK\x05\x06", 4) + QByteArray(18, '\0');
}

QCborMap source(const QString& path, qint64 size)
{
    ArchiveSource s;
    s.name = QStringLiteral("a.zip");
    s.size = size;
    s.volumes = {ArchiveVolume{path, size, {}}};
    s.complete = true;
    return s.toCbor();
}

} // namespace

class tst_ArchivePreviewLoader : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void init();
    void cleanup();
    void besideTheCoreThePanelReadsTheFile();
    void elsewhereTheCoreScans();
    void itAsksAgainWhileHeadersAreFetched();
    void aPassiveOneFetchesNothing();
    void itStartsWhenShown();
    void aLocalPreviewFileOpensWhereItIs();
    void aRemotePreviewFileComesOverTheLink();
    void aCopyThatGoesIsNotOpened();
    void anUnsafeNameIsNotOpened();
    void extractTakesTheWholeChosenFiles();
    void aLocalExtractGoesIntoTheFolder();
    void aRemoteExtractComesOverTheLink();
    void theFolderIsNamedAsTheArchive();

private:
    [[nodiscard]] QStringList labels() const;

    QTemporaryDir m_dir;
    QString m_zip;
    std::unique_ptr<MockCore> m_core;
    std::unique_ptr<IpcClient> m_ipc;
    std::unique_ptr<ArchivePreviewPanel> m_panel;
    ArchivePreviewLoader* m_loader = nullptr;
    QStringList m_opened;
    QStringList m_shownFolders;
    QString m_picked;
};

void tst_ArchivePreviewLoader::initTestCase()
{
    QVERIFY(m_dir.isValid());
    thePrefs.load(m_dir.filePath(QStringLiteral("prefs.yaml")));
    m_zip = m_dir.filePath(QStringLiteral("a.zip"));
    QFile f(m_zip);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(emptyZip());
    f.close();
    ArchivePreviewFile::opener() = [this](const QString& path, const std::function<void(bool)>& done) {
        m_opened << path;
        if (done)
            done(true);
    };
    ArchivePreviewFile::folderOpener() = [this](const QString& folder) {
        m_shownFolders << folder;
    };
    ArchivePreviewFile::folderPicker() = [this](QWidget*, const QString&) { return m_picked; };
}

void tst_ArchivePreviewLoader::init()
{
    m_opened.clear();
    m_shownFolders.clear();
    m_picked.clear();
    m_core = std::make_unique<MockCore>();
    QVERIFY(m_core->listen());
    m_ipc = std::make_unique<IpcClient>();
    m_ipc->connectToDaemon(QHostAddress(QHostAddress::LocalHost), m_core->port());
    QTRY_VERIFY(m_ipc->isConnected());
    m_panel = std::make_unique<ArchivePreviewPanel>();
    m_loader = new ArchivePreviewLoader(m_panel.get(), m_ipc.get());
    m_loader->setSubject(QStringLiteral("ed2k"), QString(32, u'a'));
}

void tst_ArchivePreviewLoader::cleanup()
{
    m_panel.reset();
    m_ipc.reset();
    m_core.reset();
}

QStringList tst_ArchivePreviewLoader::labels() const
{
    QStringList out;
    for (const auto* l : m_panel->findChildren<QLabel*>())
        out << l->text();
    return out;
}

void tst_ArchivePreviewLoader::besideTheCoreThePanelReadsTheFile()
{
    m_core->onRequest = [this](const IpcMessage& m) { m_core->reply(m, source(m_zip, 22)); };
    QSignalSpy scanned(m_panel.get(), &ArchivePreviewPanel::scanFinished);
    m_loader->load();
    QTRY_COMPARE(scanned.count(), 1);
    QVERIFY(labels().contains(ArchivePreviewPanel::tr("Archive scanned.")));
    QCOMPARE(m_core->count(IpcMsgType::GetArchiveListing), 1);
    QVERIFY(!m_core->last(IpcMsgType::GetArchiveListing).fieldBool(4));   // not scanned there
    QVERIFY(m_core->last(IpcMsgType::GetArchiveListing).fieldBool(3));
    QVERIFY(!m_loader->remoteDisk());
    QCOMPARE(m_core->count(IpcMsgType::ReadStream), 0);
}

// A core whose files are not on this disk (another computer, a container)
void tst_ArchivePreviewLoader::elsewhereTheCoreScans()
{
    m_core->onRequest = [this](const IpcMessage& m) {
        if (!m.fieldBool(4)) {
            m_core->reply(m, source(QStringLiteral("/no/such/disk/a.zip"), 1000));
            return;
        }
        ArchiveListing l;
        l.typeName = QStringLiteral("ZIP");
        l.status = ArchiveListing::Status::Scanned;
        l.marks = {QString(ArchiveListing::kPassword), QStringLiteral("Solid")};
        l.fileCount = 1;
        l.hasCrcAndComment = true;
        ArchiveListing::Row r;
        r.name = QStringLiteral("far away.txt");
        r.size = 5;
        l.rows = {r};
        QCborMap out = source(QString(), 1000);
        out.remove(QStringLiteral("path"));
        out.insert(QStringLiteral("listing"), l.toCbor());
        m_core->reply(m, out);
    };
    QSignalSpy scanned(m_panel.get(), &ArchivePreviewPanel::scanFinished);
    m_loader->load();
    QTRY_COMPARE(scanned.count(), 1);
    auto* view = m_panel->findChild<QTreeView*>();
    QCOMPARE(view->model()->rowCount(), 1);
    QCOMPARE(view->model()->index(0, 0).data().toString(), QStringLiteral("far away.txt"));
    QVERIFY(labels().contains(ArchivePreviewPanel::tr("Archive scanned.")));
    QVERIFY(labels().contains(ArchivePreviewPanel::tr("Password protection") + QStringLiteral(",Solid")));
    QVERIFY(m_loader->remoteDisk());
    // Update: straight to the core
    m_loader->load();
    QTRY_COMPARE(scanned.count(), 2);
    QCOMPARE(m_core->count(IpcMsgType::GetArchiveListing), 3);
    // another subject is looked at anew
    m_loader->setSubject(QStringLiteral("ed2k"), QString(32, u'b'));
    QVERIFY(!m_loader->remoteDisk());
}

// eD2K with seeking: what the scan here missed goes to the core until the list is whole
void tst_ArchivePreviewLoader::itAsksAgainWhileHeadersAreFetched()
{
    const QString part = m_dir.filePath(QStringLiteral("001.part"));
    QFile f(part);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(QByteArray(100'000, '\0'));
    f.close();
    bool arrived = false;
    m_core->onRequest = [&](const IpcMessage& m) {
        ArchiveSource s;
        s.name = QStringLiteral("a.zip");
        s.size = arrived ? 22 : 100'000;
        s.volumes = {ArchiveVolume{arrived ? m_zip : part, s.size, arrived ? QList<qint64>() : QList<qint64>{0, 99'999}}};
        s.waiting = true;
        m_core->reply(m, s.toCbor());
    };
    m_panel->show();
    QSignalSpy scanned(m_panel.get(), &ArchivePreviewPanel::scanFinished);
    m_loader->load();
    QTRY_COMPARE(scanned.count(), 1);
    QCOMPARE(m_core->last(IpcMsgType::GetArchiveListing).fieldArray(5).size(), 0);
    QVERIFY(labels().contains(ArchivePreviewLoader::tr("Waiting for the archive's table of contents...")));
    QTRY_COMPARE_WITH_TIMEOUT(m_core->count(IpcMsgType::GetArchiveListing), 2, 6000);
    const QCborArray wanted = m_core->last(IpcMsgType::GetArchiveListing).fieldArray(5);
    QVERIFY(wanted.size() >= 2);
    QCOMPARE(wanted.at(0).toInteger(), 0);
    QTRY_COMPARE(scanned.count(), 2);
    arrived = true;
    QTRY_COMPARE_WITH_TIMEOUT(scanned.count(), 3, 6000);
    QVERIFY(m_panel->listedWhole());
    QTest::qWait(3500);   // whole: no more questions
    QCOMPARE(m_core->count(IpcMsgType::GetArchiveListing), 3);
}

void tst_ArchivePreviewLoader::aPassiveOneFetchesNothing()
{
    m_loader->setPassive();
    m_core->onRequest = [this](const IpcMessage& m) {
        QCborMap s = source(m_zip, 22);
        s.insert(QStringLiteral("complete"), false);
        s.insert(QStringLiteral("canRecover"), true);
        m_core->reply(m, s);
    };
    QSignalSpy scanned(m_panel.get(), &ArchivePreviewPanel::scanFinished);
    m_loader->load();
    QTRY_COMPARE(scanned.count(), 1);
    QVERIFY(!m_core->last(IpcMsgType::GetArchiveListing).fieldBool(3));
    QVERIFY(m_panel->findChild<QPushButton*>(QStringLiteral("createPreviewFile"))->isHidden());
}

void tst_ArchivePreviewLoader::itStartsWhenShown()
{
    m_core->onRequest = [this](const IpcMessage& m) { m_core->reply(m, source(m_zip, 22)); };
    m_loader->setActivateOnShow();
    QTest::qWait(50);
    QCOMPARE(m_core->count(IpcMsgType::GetArchiveListing), 0);
    QSignalSpy scanned(m_panel.get(), &ArchivePreviewPanel::scanFinished);
    m_panel->show();
    QTRY_COMPARE(scanned.count(), 1);
    m_panel->hide();
    m_panel->show();
    QTest::qWait(100);
    QCOMPARE(m_core->count(IpcMsgType::GetArchiveListing), 1);   // once
}

void tst_ArchivePreviewLoader::aLocalPreviewFileOpensWhereItIs()
{
    m_core->onRequest = [this](const IpcMessage& m) { m_core->reply(m, m_zip); };
    emit m_panel->previewFileRequested();
    QTRY_COMPARE(m_opened, QStringList{m_zip});
    const IpcMessage req = m_core->last(IpcMsgType::CreateArchivePreview);
    QCOMPARE(req.fieldString(0), QStringLiteral("ed2k"));
    QCOMPARE(req.fieldString(1), QString(32, u'a'));
    QVERIFY(!req.fieldBool(3));   // no transfer, so no copy
    QTest::qWait(50);
    QCOMPARE(m_core->count(IpcMsgType::ReadStream), 0);
    QCOMPARE(m_core->count(IpcMsgType::DropArchiveCopy), 0);
}

void tst_ArchivePreviewLoader::aRemotePreviewFileComesOverTheLink()
{
    QByteArray content(5 * 1024 * 1024 + 123, Qt::Uninitialized);
    for (qsizetype i = 0; i < content.size(); ++i)
        content[i] = char(i * 7 + (i >> 11));
    m_core->onRequest = [&](const IpcMessage& m) {
        if (m.type() == IpcMsgType::CreateArchivePreview) {
            IpcMessage r = IpcMessage::makeResult(m.seqId(), true, QCborValue(QStringLiteral("/no/such/disk/x-rec.zip")));
            if (m.fieldBool(3))
                r.append(QCborMap{{QStringLiteral("id"), QStringLiteral("copy-1")},
                                  {QStringLiteral("name"), QStringLiteral("x-rec.zip")},
                                  {QStringLiteral("size"), content.size()}});
            m_core->push(r);
        } else if (m.type() == IpcMsgType::ReadStream) {
            // at most half of what was asked for: a short answer is no end
            const qint64 length = std::max<qint64>(1, m.fieldInt(2) / 2);
            m_core->reply(m, QCborMap{{QStringLiteral("data"), content.mid(m.fieldInt(1), length)}});
        } else {
            m_core->reply(m);
        }
    };
    emit m_panel->previewFileRequested();
    QTRY_COMPARE_WITH_TIMEOUT(m_opened.size(), 1, 15000);
    QCOMPARE(QFileInfo(m_opened.first()).fileName(), QStringLiteral("x-rec.zip"));
    QFile f(m_opened.first());
    QVERIFY(f.open(QIODevice::ReadOnly));
    QVERIFY(f.readAll() == content);
    QTRY_COMPARE(m_core->count(IpcMsgType::DropArchiveCopy), 1);
    QCOMPARE(m_core->last(IpcMsgType::DropArchiveCopy).fieldString(0), QStringLiteral("copy-1"));
}

// The dialog goes while it is fetched: the core's copy is dropped, nothing opens
void tst_ArchivePreviewLoader::aCopyThatGoesIsNotOpened()
{
    m_core->onRequest = [this](const IpcMessage& m) {
        if (m.type() != IpcMsgType::CreateArchivePreview)
            return;   // no bytes ever
        IpcMessage r = IpcMessage::makeResult(m.seqId(), true, QCborValue(QStringLiteral("/no/such/disk/x-rec.zip")));
        r.append(QCborMap{{QStringLiteral("id"), QStringLiteral("copy-2")},
                          {QStringLiteral("name"), QStringLiteral("x-rec.zip")},
                          {QStringLiteral("size"), 3'000'000}});
        m_core->push(r);
    };
    emit m_panel->previewFileRequested();
    QTRY_VERIFY(m_core->count(IpcMsgType::ReadStream) > 0);
    m_panel.reset();
    QTRY_COMPARE(m_core->count(IpcMsgType::DropArchiveCopy), 1);
    QVERIFY(m_opened.isEmpty());
}

void tst_ArchivePreviewLoader::anUnsafeNameIsNotOpened()
{
    QCOMPARE(ArchivePreviewFile::localName(QStringLiteral("a-rec.zip")), QStringLiteral("a-rec.zip"));
    QCOMPARE(ArchivePreviewFile::localName(QStringLiteral("..\\..\\a-rec.RAR")), QStringLiteral("a-rec.RAR"));
    QCOMPARE(ArchivePreviewFile::localName(QStringLiteral("../x/a:b-rec.iso")), QStringLiteral("a_b-rec.iso"));
    QVERIFY(ArchivePreviewFile::localName(QStringLiteral("run.zip.exe")).isEmpty());
    QVERIFY(ArchivePreviewFile::localName(QStringLiteral("run.app")).isEmpty());
    QVERIFY(ArchivePreviewFile::localName(QString()).isEmpty());
    m_core->onRequest = [this](const IpcMessage& m) {
        IpcMessage r = IpcMessage::makeResult(m.seqId(), true, QCborValue(QStringLiteral("/no/such/disk/x")));
        r.append(QCborMap{{QStringLiteral("id"), QStringLiteral("copy-3")},
                          {QStringLiteral("name"), QStringLiteral("x.exe")},
                          {QStringLiteral("size"), 100}});
        m_core->push(r);
    };
    emit m_panel->previewFileRequested();
    QTRY_COMPARE(m_core->count(IpcMsgType::DropArchiveCopy), 1);
    QCOMPARE(m_core->count(IpcMsgType::ReadStream), 0);
    QVERIFY(m_opened.isEmpty());
}

// None chosen: all; a chosen folder: what is in it; never what has not arrived whole
void tst_ArchivePreviewLoader::extractTakesTheWholeChosenFiles()
{
    auto* button = m_panel->findChild<QPushButton*>(QStringLiteral("extractArchive"));
    QVERIFY(button);
    QVERIFY(!button->isEnabled());
    ArchiveListing listing;
    listing.status = ArchiveListing::Status::Incomplete;
    listing.rows = {{.name = QStringLiteral("dir"), .directory = true},
                    {.name = QStringLiteral("dir\\a.bin"), .size = 1},
                    {.name = QStringLiteral("dir\\b.bin"), .size = 1, .complete = false},
                    {.name = QStringLiteral("director.bin"), .size = 1},
                    {.name = QStringLiteral("c.bin"), .size = 1}};
    m_panel->setListing(listing);
    QVERIFY(button->isEnabled());
    QSignalSpy spy(m_panel.get(), &ArchivePreviewPanel::extractRequested);
    button->click();
    QCOMPARE(spy.size(), 1);
    QCOMPARE(spy.at(0).at(0).toStringList(),
             (QStringList{QStringLiteral("dir\\a.bin"), QStringLiteral("director.bin"), QStringLiteral("c.bin")}));
    QCOMPARE(spy.at(0).at(1).toInt(), 1);

    auto* view = m_panel->findChild<QTreeView*>();
    view->sortByColumn(0, Qt::AscendingOrder);
    const QModelIndexList found = view->model()->match(view->model()->index(0, 0), Qt::DisplayRole, QStringLiteral("dir"), 1, Qt::MatchExactly);
    QCOMPARE(found.size(), 1);
    view->selectionModel()->select(found.first(), QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    button->click();
    QCOMPARE(spy.size(), 2);
    QCOMPARE(spy.at(1).at(0).toStringList(), QStringList{QStringLiteral("dir\\a.bin")});
    QCOMPARE(spy.at(1).at(1).toInt(), 1);
}

void tst_ArchivePreviewLoader::aLocalExtractGoesIntoTheFolder()
{
    m_picked = m_dir.filePath(QStringLiteral("pick-local"));
    QVERIFY(QDir().mkpath(m_picked));
    m_core->onRequest = [this](const IpcMessage& m) {
        m_core->reply(m, QCborMap{{QStringLiteral("files"), QCborArray{QCborMap{{QStringLiteral("path"), QStringLiteral("a.bin")},
                                                                                 {QStringLiteral("size"), 1}}}}});
    };
    emit m_panel->extractRequested({QStringLiteral("a.bin")}, 0);
    const QString folder = QDir(m_picked).filePath(QStringLiteral("Extracted"));
    QTRY_COMPARE(m_shownFolders, QStringList{folder});
    QVERIFY(QFileInfo(folder).isDir());
    const IpcMessage req = m_core->last(IpcMsgType::ExtractArchive);
    QCOMPARE(req.fieldString(0), QStringLiteral("ed2k"));
    QCOMPARE(req.fieldString(1), QString(32, u'a'));
    QVERIFY(!req.fieldBool(3));
    QCOMPARE(req.fieldArray(4).toVariantList(), QVariantList{QStringLiteral("a.bin")});
    QCOMPARE(req.fieldString(5), folder);
    QCOMPARE(m_core->count(IpcMsgType::ReadStream), 0);

    // again: a folder of its own, nothing overwritten
    emit m_panel->extractRequested({QStringLiteral("a.bin")}, 0);
    QTRY_COMPARE(m_shownFolders.size(), 2);
    QCOMPARE(m_shownFolders.at(1), QDir(m_picked).filePath(QStringLiteral("Extracted (2)")));
}

// A core in a container answers 412 for the folder: the files come over the link instead
void tst_ArchivePreviewLoader::aRemoteExtractComesOverTheLink()
{
    m_picked = m_dir.filePath(QStringLiteral("pick-remote"));
    QVERIFY(QDir().mkpath(m_picked));
    QByteArray one(2 * 1024 * 1024 + 77, Qt::Uninitialized);
    for (qsizetype i = 0; i < one.size(); ++i)
        one[i] = char(i * 13 + (i >> 9));
    const QHash<QString, QByteArray> data{{QStringLiteral("copy-a"), one}, {QStringLiteral("copy-c"), {}}};
    m_core->onRequest = [&](const IpcMessage& m) {
        if (m.type() == IpcMsgType::ExtractArchive) {
            if (!m.fieldBool(3)) {
                m_core->push(IpcMessage::makeError(m.seqId(), 412, QStringLiteral("No such folder")));
                return;
            }
            const auto file = [](const char* id, const char* path, qint64 size) {
                return QCborMap{{QStringLiteral("id"), QLatin1StringView(id)}, {QStringLiteral("path"), QLatin1StringView(path)},
                                {QStringLiteral("size"), size}};
            };
            m_core->reply(m, QCborMap{{QStringLiteral("files"), QCborArray{file("copy-a", "sub/one.bin", one.size()),
                                                                           file("copy-b", "../evil.bin", 3),
                                                                           file("copy-c", "empty.txt", 0)}}});
        } else if (m.type() == IpcMsgType::ReadStream) {
            const qint64 length = std::max<qint64>(1, m.fieldInt(2) / 2);
            m_core->reply(m, QCborMap{{QStringLiteral("data"), data.value(m.fieldString(0)).mid(m.fieldInt(1), length)}});
        } else {
            m_core->reply(m);
        }
    };
    emit m_panel->extractRequested({QStringLiteral("sub/one.bin"), QStringLiteral("empty.txt")}, 0);
    const QString folder = QDir(m_picked).filePath(QStringLiteral("Extracted"));
    QTRY_COMPARE_WITH_TIMEOUT(m_shownFolders, QStringList{folder}, 15000);
    QFile f(QDir(folder).filePath(QStringLiteral("sub/one.bin")));
    QVERIFY(f.open(QIODevice::ReadOnly));
    QVERIFY(f.readAll() == one);
    QVERIFY(QFileInfo(QDir(folder).filePath(QStringLiteral("empty.txt"))).isFile());
    QVERIFY(!QFileInfo::exists(QDir(m_picked).filePath(QStringLiteral("evil.bin"))));
    QCOMPARE(m_core->count(IpcMsgType::ExtractArchive), 2);
    QTRY_COMPARE(m_core->count(IpcMsgType::DropArchiveCopy), 3);   // each, the refused one too
}

void tst_ArchivePreviewLoader::theFolderIsNamedAsTheArchive()
{
    using ArchivePreviewFile::folderName;
    QCOMPARE(folderName(QStringLiteral("Some.Release.2020.part01.rar")), QStringLiteral("Some.Release.2020"));
    QCOMPARE(folderName(QStringLiteral("x.7z.001")), QStringLiteral("x"));
    QCOMPARE(folderName(QStringLiteral("x.tar.gz")), QStringLiteral("x"));
    QCOMPARE(folderName(QStringLiteral("dir\\a:b.zip")), QStringLiteral("a_b"));
    QCOMPARE(folderName(QStringLiteral("..")), QStringLiteral("Extracted"));
    QCOMPARE(folderName(QString()), QStringLiteral("Extracted"));
}

QTEST_MAIN(tst_ArchivePreviewLoader)
#include "tst_ArchivePreviewLoader.moc"
