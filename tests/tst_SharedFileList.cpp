/// @file tst_SharedFileList.cpp
/// @brief Tests for files/SharedFileList — shared file management, hashing thread.

#include "utils/BackgroundFileWriter.h"
#include "TestHelpers.h"
#include "TestFixtures.h"
#include "client/ClientList.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadPrefs.h"
#include "kademlia/KadSearch.h"
#include "kademlia/KadSearchManager.h"
#include "files/Collection.h"
#include "files/KnownFile.h"
#include "files/KnownFileList.h"
#include "app/AppContext.h"
#include "files/SharedDirSet.h"
#include "files/SharedDirWatcher.h"
#include "files/SharedFileList.h"
#include "files/SharedFileUpgrade.h"
#include "files/ShareDiskWorker.h"
#include "utils/FileDate.h"
#include "client/UpDownClient.h"

#include "prefs/Preferences.h"
#include "server/Server.h"
#include "utils/PathUtils.h"
#include "utils/SharedDirState.h"

#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <QCryptographicHash>
#include <QSignalSpy>
#include <QTest>
#include <QTemporaryDir>

#include <atomic>
#include <cstring>
#include <thread>

// A rescan lists its folders on the disk thread first (#84): runs the call and waits
// until its pass applied.
#define RESCAN(list, call)                                                         \
    do {                                                                           \
        QSignalSpy scanSpy(&(list), &eMule::SharedFileList::scanned);              \
        (list).call;                                                               \
        QVERIFY2(!scanSpy.isEmpty() || scanSpy.wait(10000), "rescan never applied"); \
    } while (false)

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

using namespace eMule;

class tst_SharedFileList : public QObject {
    Q_OBJECT

private slots:
    void construct_empty();
    void safeAddKFile_addsToMap();
    void safeAddKFile_emitsSignal();
    void removeFile_removes();
    void removeFile_addsToUnshared();
    void isUnsharedFile();
    void getDataSize();
    void hashingThread_completesFile();
    void hashingThread_failsGracefully();
    void hashingThread_feedsTheSideHashFromItsRead();
    void getCount();
    void sendListToServer_noServerConnect_noop();
    void sendListToServer_notConnected_noop();

    // Share membership (MFC ShouldBeShared)
    void unsharedMark_isNotAReAddGate();
    void excludeFile_survivesReload();
    void excludeFile_refusedForIncomingDir();
    void excludeFile_refusedForCategoryIncomingDir();
    void sharedFilesConfig_roundTrips();
    void addSingleSharedFiles_batchSharesAllAndReportsRefused();
    void purgeUnseenEntries_dropsLongMissing();
    void scan_skipsAFileStillBeingDelivered();
    void scan_skipsThumbsDbAndOversizedFiles();
    void scan_skipsListedExtensions();
    void scan_winSkipsSystemAndTemporarySharesHidden();
    void scan_winShellLinkFollowsTheOption();
    void pathRules_matchOtherSpellingsByKey();
    void neverShared_anOpenedPlainCopyStaysOut();
    void directoryIndex_followsAddRemoveAndMove();
    void pseudoDirNames_hideThePathAboveTheShare();
    void browseRecord_isTheClientVariant();
    void rescan_addsKeywordsThroughTheFrontDoor();
    void reload_dropsKeywordsOfFilesNoLongerShared();
    void knownListReplace_unhooksTheSharedOldObject();

    // Incremental reload, hashing retries, the watcher
    void kadPublishTimes_surviveARestartUntilTheFilesChange();
    void kadPublishStore_roundTripAndDamage();
    void kadSourcePublish_addressChangeSeenOverARestart();
    void forEachFileIn_onlyFilesOfTheFolders();
    void kadSourcePublish_dueAgainWhenAdvertisedIPv6Changes();
    void kadSourcePublish_dueAgainWhenKadIPv4Changes();
    void hashing_aFileChangedSinceTheScanIsNotAFailure();
    void hashFailure_givenUpSurvivesARestart();
    void hashFailure_networkVolumeWaitsInsteadOfGivingUp();
    void hashOrder_coldStartTakesTheSmallFilesFirst();
    void hashing_volumesRunSideBySideOneVolumeInSequence();
    void hashing_bigFilesAreNotHandedOutAhead();
    void hashProgress_countsTheRunByBytes();
    void hashProgress_fullRehashCounts();
    void hashEta_slowestDiskDecides();
    void hashing_laterVolumeDoesNotWalkEarlierQueue();
    void reload_nameWithWindowsReservedCharsIsNotRehashed();
    void reload_eD2kDisabledListsNewFilesForEd3kAlone();
    void moveBetweenSharedDirs_keepsTheFileAndHashesNothing_data();
    void moveBetweenSharedDirs_keepsTheFileAndHashesNothing();
    void singleSharedFile_itsDirectoryIsWatchedAndRescanned();
    void staleMediaStamp_isBroughtUpToDateInTheBackground();
    void reload_leavesUnchangedFilesAlone();
    void reload_aShiftedDateOnALocalTimeVolumeIsNotAChangedFile();
    void reload_followsDeleteChangeAndRename();
    void reload_aVolumeGoneAndBackRejoinsWithoutHashing();
    void incomingTree_sharesSubfoldersButNotOwnOnes();
    void incomingTree_otherDirsStayFlat();
    void sharedDirsEdit_countsFromTheListItWasMadeFrom();
    void recursiveWalk_findsNewAndGoneFolders();
    void recursiveWalk_followsNoLoop();
    void recursiveShare_newSubfolderJoins();
    void recursiveShare_isStored();
    void configFolder_isNeverShared();
    void usenetDownloadDir_sharedLikeIncoming();
    void stillWriting_keepsATorrentOutUntilDone();
    void stillWriting_blockedAfterScanIsNotHashed();
    void completedDownload_sharedInAnIncomingSubfolderEitherWay();
    void reload_doesNotHashAFileTwice();
    void hashFailure_isRetriedThenRememberedUntilTheFileChanges();
    void freshFile_isHeldBackWhileWatching();
    void watching_aNetworkShareIsSharedFromThePoll();
    void rescan_takesTheWatcherListingInsteadOfTheDisk();
    void incomingTree_isWalkedOffTheCoreThread();
    void moveProbe_runsOffTheCoreThread();
    void singleSharedFiles_areStatedOffTheCoreThread();
    void filesOfAFolder_holdItsPathOnce();
    void rescanTrees_coversTheFoldersBelow();
    void watching_picksUpACopiedInFileWithoutAReload();
    void hashFinished_duplicateContentKeepsTheSharedFile();
    void rescan_duplicateIsNotHashedAgain();
    void movedCopy_isNotHashedAgain_data();
    void movedCopy_isNotHashedAgain();
    void copyTakesOverTheRecordOfItsUnsharedOriginal();
    void renamedOriginalWithACopyBesideItIsNotHashedAgain();

    // OP_OFFERFILES selection (MFC SendListToServer)
    void offer_capIsTheServersSoftFilesLimit();
    void offer_v1BatchHardAndSoftBudget();
    void offer_v1ReofferUsesNoBudget();
    void offer_v1IntervalHasAFloor();
    void offer_newFilesAreGathered();
    void offer_skipsLargeFilesForServersThatCannotIndexThem();
    void offer_marksPublishedSoTheNextPassIsEmpty();
    void offer_knownFileSharedAgainArmsThePublisher();
    void republishFile_offersACompletedFileAgain();
    void offer_usesThePublishedFileType();
    void offer_carriesTheMediaTagsServersCanSearch();

    // Fake-file verdicts (warmContainerChecks)
    void theSweepSettlesVerdictsOffThePollPath();
    void theSweepStopsAndANewFileRestartsIt();

    // Kad publish probe
    void nextDueFile_isOneWalkAndRoundRobin();
    void publishDueNotes_probesAreSpacedTwoSeconds();
    void sourcePublishBudget_followsTheShareSize();
    void publishDueSource_usesTheBudget();
    void keywordPublishBudget_followsTheUnits();
    void publishDueKeyword_skipsNotDueKeywords();
    void publishDueKeyword_bigKeywordRepublishesPerBatch();
    void unstoredSourcePublish_isDueAgain();
    void canPublishToKad_firewalledNeedsABuddy();

    // Rebuild of the media tags on request
    void rebuildMetaData_rereadsSharedFilesOnly();
    void rehashAllFiles_rebuildsKnownMetAtTheEnd();

    // Locking (one mutex, no nesting)
    void concurrentIterationWhileMutating();
    void reloadDoesNotDeadlockAgainstTheScan();
    void attachCollection_parsesAFileSharedBeforeItWasComplete();
};

namespace {

/// A KnownFile that looks real enough for the shared list: a distinct hash, a size,
/// and a name so keyword extraction has something to chew on.
KnownFile* makeFile(KnownFileList& known, uint8 hashByte, const QString& name,
                    uint64 size = 1000)
{
    auto* f = new KnownFile();
    uint8 hash[16];
    std::memset(hash, hashByte, 16);
    f->setFileHash(hash);
    f->setFileName(name);
    f->setFileSize(size);
    known.safeAddKFile(f);
    return f;
}

/// Write a file with real content, so a directory scan will pick it up.
QString writeFile(const QString& dir, const QString& name, const QByteArray& content)
{
    QDir().mkpath(dir);
    QFile f(QDir(dir).filePath(name));
    if (!f.open(QIODevice::WriteOnly))
        return {};
    f.write(content);
    f.close();
    return QDir(dir).filePath(name);
}

/// A shared file backed by real bytes on disk, so the container sweep has something
/// to read. The name lies about the contents on purpose.
KnownFile* makeFileOnDisk(KnownFileList& known, SharedFileList& shared, uint8 hashByte,
                          const QString& dir, const QString& name, const QByteArray& head)
{
    const QString path = writeFile(dir, name, head);
    auto* f = makeFile(known, hashByte, name, static_cast<uint64>(head.size()));
    f->setPath(dir);
    f->setFilePath(path);
    shared.safeAddKFile(f);
    return f;
}

} // namespace

void tst_SharedFileList::construct_empty()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    QCOMPARE(shared.getCount(), 0);
}

void tst_SharedFileList::safeAddKFile_addsToMap()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    auto* file = new KnownFile();
    uint8 hash[16];
    std::memset(hash, 0x11, 16);
    file->setFileHash(hash);
    file->setFileSize(1000);
    knownFiles.safeAddKFile(file);

    QVERIFY(shared.safeAddKFile(file));
    QCOMPARE(shared.getCount(), 1);

    auto* found = shared.getFileByID(hash);
    QCOMPARE(found, file);
}

void tst_SharedFileList::safeAddKFile_emitsSignal()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    QSignalSpy spy(&shared, &SharedFileList::fileAdded);

    auto* file = new KnownFile();
    uint8 hash[16];
    std::memset(hash, 0x22, 16);
    file->setFileHash(hash);
    knownFiles.safeAddKFile(file);

    shared.safeAddKFile(file);
    QCOMPARE(spy.count(), 1);
}

void tst_SharedFileList::removeFile_removes()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    auto* file = new KnownFile();
    uint8 hash[16];
    std::memset(hash, 0x33, 16);
    file->setFileHash(hash);
    knownFiles.safeAddKFile(file);

    shared.safeAddKFile(file);
    QCOMPARE(shared.getCount(), 1);

    QVERIFY(shared.removeFile(file));
    QCOMPARE(shared.getCount(), 0);
}

void tst_SharedFileList::removeFile_addsToUnshared()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    auto* file = new KnownFile();
    uint8 hash[16];
    std::memset(hash, 0x44, 16);
    file->setFileHash(hash);
    knownFiles.safeAddKFile(file);

    shared.safeAddKFile(file);
    shared.removeFile(file);

    // Hash should now be in unshared set
    QVERIFY(shared.isUnsharedFile(hash));
}

void tst_SharedFileList::isUnsharedFile()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    uint8 hash[16];
    std::memset(hash, 0x55, 16);

    // Not unshared initially
    QVERIFY(!shared.isUnsharedFile(hash));
}

void tst_SharedFileList::getDataSize()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    auto* file1 = new KnownFile();
    uint8 hash1[16];
    std::memset(hash1, 0x66, 16);
    file1->setFileHash(hash1);
    file1->setFileSize(1000);
    knownFiles.safeAddKFile(file1);
    shared.safeAddKFile(file1);

    auto* file2 = new KnownFile();
    uint8 hash2[16];
    std::memset(hash2, 0x77, 16);
    file2->setFileHash(hash2);
    file2->setFileSize(2000);
    knownFiles.safeAddKFile(file2);
    shared.safeAddKFile(file2);

    uint64 largest = 0;
    uint64 total = shared.getDataSize(largest);
    QCOMPARE(total, uint64{3000});
    QCOMPARE(largest, uint64{2000});
}

void tst_SharedFileList::hashingThread_completesFile()
{
    eMule::testing::TempDir tmpDir;

    // Create a test file to hash
    const QString filename = QStringLiteral("hashme.bin");
    QFile f(tmpDir.filePath(filename));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(QByteArray(1024, 'H'));
    f.close();

    HashingThread thread;
    // forward declared in the header: unknown to a moc file compiled alone (.sln)
    qRegisterMetaType<KnownFile*>();
    QSignalSpy finishedSpy(&thread, &HashingThread::hashingFinished);

    thread.start();
    thread.enqueue({tmpDir.path(), filename, {}});

    // Wait for signal (up to 5 seconds)
    QVERIFY(finishedSpy.wait(5000));
    QCOMPARE(finishedSpy.count(), 1);

    // Clean up the created KnownFile
    auto* kf = finishedSpy.at(0).at(0).value<KnownFile*>();
    QVERIFY(kf != nullptr);
    QVERIFY(!kf->hasNullHash());
    delete kf;

    thread.requestStop();
    thread.wait();
}

// ed3k's hash from eD2K's read: every byte, then the MD4; none for a full rehash
void tst_SharedFileList::hashingThread_feedsTheSideHashFromItsRead()
{
    struct Seen {
        QByteArray bytes;
        QByteArray md4;
        quint64 size = 0;
        int made = 0;
    };
    auto seen = std::make_shared<Seen>();
    class Recorder final : public SideHash {
    public:
        explicit Recorder(std::shared_ptr<Seen> s) : m_s(std::move(s)) {}
        void update(std::span<const std::byte> data) override
        {
            m_s->bytes.append(reinterpret_cast<const char*>(data.data()), qsizetype(data.size()));
        }
        void finish(const QByteArray& md4, const QString&, quint64 size, qint64) override
        {
            m_s->md4 = md4;
            m_s->size = size;
        }
    private:
        std::shared_ptr<Seen> m_s;
    };

    eMule::testing::TempDir tmpDir;
    const QString filename = QStringLiteral("side.bin");
    QByteArray data(300 * 1024 + 7, Qt::Uninitialized);
    for (qsizetype i = 0; i < data.size(); ++i)
        data[i] = char((i * 7 + (i >> 9)) & 0xFF);
    QFile f(tmpDir.filePath(filename));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(data);
    f.close();

    auto slot = std::make_shared<SideHasherSlot>();
    slot->set([seen](const QString&, quint64, bool) -> std::unique_ptr<SideHash> {
        ++seen->made;
        return std::make_unique<Recorder>(seen);
    });
    HashingThread thread;
    thread.setSideHasher(slot);
    QSignalSpy finishedSpy(&thread, &HashingThread::hashingFinished);
    QSignalSpy rehashSpy(&thread, &HashingThread::fullRehashDone);
    thread.start();
    thread.enqueue({tmpDir.path(), filename, {}});
    QVERIFY(finishedSpy.wait(5000));
    auto* kf = finishedSpy.at(0).at(0).value<KnownFile*>();
    QVERIFY(kf != nullptr);
    QCOMPARE(seen->made, 1);
    QVERIFY(seen->bytes == data);
    QCOMPARE(seen->size, quint64(data.size()));
    QCOMPARE(seen->md4, QByteArray(reinterpret_cast<const char*>(kf->fileHash()), 16));
    delete kf;

    HashingThread::Job again{tmpDir.path(), filename, {}};
    again.fullRehash = true;
    thread.enqueue(std::move(again));
    QVERIFY(rehashSpy.wait(5000));
    delete rehashSpy.at(0).at(0).value<KnownFile*>();
    QCOMPARE(seen->made, 1);

    thread.requestStop();
    thread.wait();
}

void tst_SharedFileList::hashingThread_failsGracefully()
{
    HashingThread thread;
    QSignalSpy failedSpy(&thread, &HashingThread::hashingFailed);

    thread.start();
    thread.enqueue({QStringLiteral("/nonexistent"), QStringLiteral("nofile.bin"), {}});

    QVERIFY(failedSpy.wait(5000));
    QCOMPARE(failedSpy.count(), 1);

    thread.requestStop();
    thread.wait();
}

void tst_SharedFileList::getCount()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    QCOMPARE(shared.getCount(), 0);

    auto* file = new KnownFile();
    uint8 hash[16];
    std::memset(hash, 0x88, 16);
    file->setFileHash(hash);
    knownFiles.safeAddKFile(file);

    shared.safeAddKFile(file);
    QCOMPARE(shared.getCount(), 1);
}

void tst_SharedFileList::sendListToServer_noServerConnect_noop()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    // No server connect set — should not crash
    shared.sendListToServer();
    QCOMPARE(shared.getCount(), 0);
}

void tst_SharedFileList::sendListToServer_notConnected_noop()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    // Add a file so the list isn't empty
    auto* file = new KnownFile();
    uint8 hash[16];
    std::memset(hash, 0x99, 16);
    file->setFileHash(hash);
    file->setFileSize(1000);
    knownFiles.safeAddKFile(file);
    shared.safeAddKFile(file);

    // No server connect — should not crash even with files present
    shared.sendListToServer();
    QVERIFY(!file->publishedED2K()); // should not have been published
}

// ---------------------------------------------------------------------------
// Share membership
// ---------------------------------------------------------------------------

void tst_SharedFileList::unsharedMark_isNotAReAddGate()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    KnownFile* file = makeFile(knownFiles, 0xA1, QStringLiteral("readd.bin"));
    QVERIFY(shared.safeAddKFile(file));

    QVERIFY(shared.removeFile(file));
    QVERIFY2(shared.isUnsharedFile(file->fileHash()),
             "removeFile must record the hash so isUnsharedFile() can answer a peer");

    // The old code refused this forever, because isDuplicate() consulted the same set.
    QVERIFY2(shared.safeAddKFile(file),
             "a previously removed file must be addable again (MFC AddFile:695)");
    QCOMPARE(shared.getCount(), 1);
    QVERIFY2(!shared.isUnsharedFile(file->fileHash()),
             "a successful add must clear the mark");
}

void tst_SharedFileList::pathRules_matchOtherSpellingsByKey()
{
    eMule::testing::TempDir tmp;
    const QString shareDir = tmp.filePath(QStringLiteral("Share"));
    const QString path = writeFile(shareDir, QStringLiteral("One.bin"), QByteArray(64, 'o'));
    QVERIFY(!path.isEmpty());

    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({shareDir + QLatin1Char('/')});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    // trailing slash, case, and a ".." detour all name the same directory and file
    const QString detour = shareDir + QStringLiteral("/../Share");
    QVERIFY(shared.shouldBeShared(shareDir, path, false));
    QVERIFY(shared.shouldBeShared(shareDir.toUpper(), path.toUpper(), false));
    QVERIFY(shared.shouldBeShared(detour, detour + QStringLiteral("/One.bin"), false));
    QVERIFY(!shared.shouldBeShared(shareDir + QStringLiteral("2"), path, false));

    // an exclusion is found under any spelling too, among many others
    for (int i = 0; i < 5000; ++i)
        shared.m_singleExcludedFiles.insert(
            PathId::of(SharedFileList::pathKey(shareDir + QStringLiteral("/x%1.bin").arg(i))), QString());
    QVERIFY(shared.excludeFile(detour + QStringLiteral("/ONE.BIN")));
    QVERIFY(!shared.shouldBeShared(shareDir, path, false));
    QCOMPARE(shared.m_singleExcludedFiles.size(), 5001);

    // one snapshot answers many questions
    const SharedFileList::ShareRules rules = shared.shareRules();
    QVERIFY(rules.sharedDirs.contains(SharedFileList::pathKey(shareDir)));
    QVERIFY(!shared.shouldBeShared(rules, shareDir, path, false));
    QVERIFY(shared.shouldBeShared(rules, shareDir, shareDir + QStringLiteral("/other.bin"), false));

    // un-excluding by yet another spelling
    QVERIFY(shared.addSingleSharedFile(path.toLower()));
    QVERIFY(shared.shouldBeShared(shareDir, path, false));
}

// ed3k batch 15 #12 (hidden-set.md §4.2 MUST): the opened plain copy of a sealed set member
// is never shared, also inside a shared directory: dropped, refused, not scanned in again
void tst_SharedFileList::neverShared_anOpenedPlainCopyStaysOut()
{
    eMule::testing::TempDir tmp;
    const QString shareDir = tmp.filePath(QStringLiteral("share"));
    const QString otherPath = writeFile(shareDir, QStringLiteral("other.bin"), QByteArray(512, 'k'));
    QVERIFY(!otherPath.isEmpty());

    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({shareDir});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    // shared before the rule came (e.g. opened by an older version)
    KnownFile* plain = makeFileOnDisk(knownFiles, shared, 0x6E, shareDir, QStringLiteral("e.bin"), QByteArray(600, 'p'));
    const QString plainPath = plain->filePath();
    QCOMPARE(shared.getCount(), 1);
    QVERIFY(shared.shouldBeShared(shareDir, plainPath, false));

    shared.setNeverShared([&](const QString& p) { return SharedFileList::pathKey(p) == SharedFileList::pathKey(plainPath); });
    QCOMPARE(shared.getCount(), 0);
    QVERIFY(!shared.shouldBeShared(shareDir, plainPath, false));
    QVERIFY(!shared.shouldBeShared(shareDir, plainPath.toUpper(), false));   // any spelling (pathKey)
    QVERIFY2(shared.shouldBeShared(shareDir, otherPath, false), "the rule names one file, not its directory");

    // a rescan does not bring it back
    RESCAN(shared, reload());
    bool sawPlain = false;
    shared.forEachFile([&](KnownFile* f) {
        if (SharedFileList::pathKey(f->filePath()) == SharedFileList::pathKey(plainPath))
            sawPlain = true;
    });
    QVERIFY(!sawPlain);
}

// C73: a browsing client is given names, not paths (MFC GetPseudoDirName):
// the last component, a shared parent kept in front, duplicates numbered.
void tst_SharedFileList::pseudoDirNames_hideThePathAboveTheShare()
{
    eMule::testing::TempDir tmp;
    const QString root = tmp.path();
    const QString music = root + QStringLiteral("/private/music");
    const QString live = music + QStringLiteral("/live");
    const QString other = root + QStringLiteral("/elsewhere/music");
    const QString incoming = root + QStringLiteral("/incoming");
    for (const QString& dir : {music, live, other, incoming})
        QVERIFY(QDir().mkpath(dir));

    const QStringList savedShared = thePrefs.sharedDirs();
    const QString savedIncoming = thePrefs.incomingDir();
    const auto restore = qScopeGuard([&] {
        thePrefs.setSharedDirs(savedShared);
        thePrefs.setIncomingDir(savedIncoming);
    });
    thePrefs.setIncomingDir(incoming);
    thePrefs.setSharedDirs({music, live, other});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    const std::vector<QString> names = shared.browseDirectoryNames();
    QCOMPARE(names, (std::vector<QString>{QStringLiteral("music"), QStringLiteral("music/live"),
                                          QStringLiteral("music_2"), QStringLiteral("incoming")}));
    QCOMPARE(shared.dirNameByPseudo(QStringLiteral("music/live")), live);
    QCOMPARE(shared.dirNameByPseudo(QStringLiteral("music_2")), other);
    QVERIFY(shared.dirNameByPseudo(live).isEmpty());             // a path is no name
    QVERIFY(shared.dirNameByPseudo(QStringLiteral("nope")).isEmpty());

    QVERIFY(shared.pseudoDirName(music + QLatin1Char('/')).isEmpty());   // named already
    QVERIFY(shared.pseudoDirName(root + QStringLiteral("/private")).isEmpty());   // not shared

    // every request names them anew
    QCOMPARE(shared.browseDirectoryNames().size(), size_t{4});
}

// C83: the record a browsing client gets is MFC's client variant.
void tst_SharedFileList::browseRecord_isTheClientVariant()
{
    KnownFileList knownFiles;
    KnownFile* file = makeFile(knownFiles, 0xC6, QStringLiteral("Song.MP3"));
    file->addTagUnique(Tag(FT_MEDIA_LENGTH, uint32{3725}));
    file->addTagUnique(Tag(FT_MEDIA_ARTIST, QStringLiteral("Somebody")));
    file->setMetaDataVer(1);
    file->setFileRating(4);

    const auto find = [](const std::vector<Tag>& tags, uint8 id, const char* name) -> const Tag* {
        for (const Tag& t : tags) {
            if ((id != 0 && t.nameId() == id) || (name && t.name() == name))
                return &t;
        }
        return nullptr;
    };

    const auto modern = SharedFileList::offeredTagsForClient(*file, makeClientVersion(0, 50, 0));
    QCOMPARE(find(modern, FT_FILERATING, nullptr)->intValue(), uint32{4 * 51});
    QCOMPARE(find(modern, 0, FT_ED2K_MEDIA_ARTIST)->strValue(), QStringLiteral("Somebody"));
    QCOMPARE(find(modern, 0, FT_ED2K_MEDIA_LENGTH)->intValue(), uint32{3725});
    QVERIFY(find(modern, FT_FILEFORMAT, nullptr) == nullptr);

    const auto old = SharedFileList::offeredTagsForClient(*file, makeClientVersion(0, 30, 0));
    QCOMPARE(find(old, 0, FT_ED2K_MEDIA_LENGTH)->strValue(), QStringLiteral("1:02:05"));

    const auto foreign = SharedFileList::offeredTagsForClient(*file, 0);
    QCOMPARE(find(foreign, FT_FILEFORMAT, nullptr)->strValue(), QStringLiteral("mp3"));

    // the server variant is untouched
    Server srv(0x01020304u, 4661);
    const auto offered = SharedFileList::offeredTags(*file, &srv);
    QCOMPARE(find(offered, FT_FILERATING, nullptr)->intValue(), uint32{4});
    QVERIFY(find(offered, 0, FT_ED2K_MEDIA_ARTIST) == nullptr);
}

void tst_SharedFileList::directoryIndex_followsAddRemoveAndMove()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    KnownFile* a = makeFile(knownFiles, 0xD1, QStringLiteral("a.bin"));
    KnownFile* b = makeFile(knownFiles, 0xD2, QStringLiteral("b.bin"));
    KnownFile* c = makeFile(knownFiles, 0xD3, QStringLiteral("c.bin"));
    a->setPath(QStringLiteral("/share/one"));
    b->setPath(QStringLiteral("/share/one"));
    c->setPath(QStringLiteral("/somewhere/else"));
    c->setSharedDirectory(QStringLiteral("/linked"));   // what a peer is shown
    for (KnownFile* f : {a, b, c})
        QVERIFY(shared.safeAddKFile(f));

    auto dirs = shared.sharedDirectories();
    std::ranges::sort(dirs);
    QCOMPARE(dirs, (std::vector<QString>{QStringLiteral("/linked"), QStringLiteral("/share/one")}));
    QCOMPARE(shared.filesInDirectory(QStringLiteral("/share/one")).size(), size_t{2});
    QCOMPARE(shared.filesInDirectory(QStringLiteral("/linked")), std::vector<KnownFile*>{c});
    QVERIFY(shared.filesInDirectory(QStringLiteral("/somewhere/else")).empty());
    // another spelling of the same path (MFC EqualPaths)
    QCOMPARE(shared.filesInDirectory(QStringLiteral("/SHARE/ONE/")).size(), size_t{2});

    // a completed download moves; nothing else re-files it
    b->setPath(QStringLiteral("/incoming"));
    shared.refreshDirectoryOf(b);
    QCOMPARE(shared.filesInDirectory(QStringLiteral("/share/one")), std::vector<KnownFile*>{a});
    QCOMPARE(shared.filesInDirectory(QStringLiteral("/incoming")), std::vector<KnownFile*>{b});

    QVERIFY(shared.removeFile(a));
    QVERIFY(shared.filesInDirectory(QStringLiteral("/share/one")).empty());
    QCOMPARE(shared.sharedDirectories().size(), size_t{2});

    RESCAN(shared, reload());   // nothing on disk: everything goes
    QVERIFY(shared.sharedDirectories().empty());
}

void tst_SharedFileList::excludeFile_survivesReload()
{
    eMule::testing::TempDir tmp;
    const QString shareDir = tmp.filePath(QStringLiteral("share"));
    const QString keepPath = writeFile(shareDir, QStringLiteral("keep.bin"), QByteArray(512, 'k'));
    const QString dropPath = writeFile(shareDir, QStringLiteral("drop.bin"), QByteArray(512, 'd'));
    QVERIFY(!keepPath.isEmpty() && !dropPath.isEmpty());

    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({shareDir});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    QVERIFY(shared.shouldBeShared(shareDir, dropPath, false));
    QVERIFY(shared.excludeFile(dropPath));
    QVERIFY(!shared.shouldBeShared(shareDir, dropPath, false));
    QVERIFY2(shared.shouldBeShared(shareDir, keepPath, false),
             "excluding one file must not affect its neighbours");

    // The point of the whole exercise: a rescan must not put it back. The in-memory
    // hash set never survived this, which is why unsharing looked permanent and wasn't.
    RESCAN(shared, reload());
    bool sawDropped = false;
    shared.forEachFile([&](KnownFile* f) {
        if (f->filePath().compare(dropPath, Qt::CaseInsensitive) == 0)
            sawDropped = true;
    });
    QVERIFY2(!sawDropped, "an excluded file must stay out across a reload");
}

void tst_SharedFileList::excludeFile_refusedForIncomingDir()
{
    eMule::testing::TempDir tmp;
    const QString incoming = tmp.filePath(QStringLiteral("incoming"));
    const QString path = writeFile(incoming, QStringLiteral("got.bin"), QByteArray(256, 'i'));
    QVERIFY(!path.isEmpty());

    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(incoming);
    thePrefs.setSharedDirs({});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    QVERIFY(shared.shouldBeShared(incoming, path, false));
    QVERIFY2(shared.shouldBeShared(incoming, path, /*mustBeShared=*/true),
             "the incoming directory is shared unconditionally");
    QVERIFY2(!shared.excludeFile(path),
             "a file in the incoming directory cannot be unshared (MFC ExcludeFile:1448)");
    QVERIFY(shared.shouldBeShared(incoming, path, false));
}

void tst_SharedFileList::excludeFile_refusedForCategoryIncomingDir()
{
    eMule::testing::TempDir tmp;
    const QString incoming = tmp.filePath(QStringLiteral("incoming"));
    const QString movies = tmp.filePath(QStringLiteral("movies"));
    const QString path = writeFile(movies, QStringLiteral("film.bin"), QByteArray(256, 'm'));
    QVERIFY(!path.isEmpty());

    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(incoming);
    thePrefs.setSharedDirs({});

    eMule::DownloadCategory all;
    all.title = QStringLiteral("All");
    eMule::DownloadCategory cat;
    cat.title = QStringLiteral("Movies");
    cat.incomingPath = movies;
    thePrefs.setCategories({all, cat});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    // A category's incoming directory is where its completed downloads land, so
    // it carries the same rule as the global one: always shared, never
    // unshareable (MFC ShouldBeShared:1394).
    QVERIFY(shared.shouldBeShared(movies, path, false));
    QVERIFY2(shared.shouldBeShared(movies, path, /*mustBeShared=*/true),
             "a category incoming directory is shared unconditionally");
    QVERIFY2(!shared.excludeFile(path),
             "a file in a category incoming directory cannot be unshared");

    // Dropping the category's folder gives the directory back its ordinary
    // status — it is no longer somewhere downloads arrive.
    thePrefs.setCategories({all});
    QVERIFY(!shared.shouldBeShared(movies, path, false));
}

// files.staleRecordDays: an entry goes once its file has been missing long enough;
// a shared one counts from its record's last-seen, others from the first miss.
void tst_SharedFileList::purgeUnseenEntries_dropsLongMissing()
{
    eMule::testing::TempDir tmp;
    const QString outside = tmp.filePath(QStringLiteral("elsewhere"));
    const QString shareDir = tmp.filePath(QStringLiteral("share"));
    const QString oldSingle = writeFile(outside, QStringLiteral("old.bin"), QByteArray(256, 'o'));
    const QString newSingle = writeFile(outside, QStringLiteral("new.bin"), QByteArray(256, 'n'));
    const QString kept = writeFile(outside, QStringLiteral("kept.bin"), QByteArray(256, 'k'));
    const QString excluded = writeFile(shareDir, QStringLiteral("nope.bin"), QByteArray(256, 'x'));
    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({shareDir});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    QVERIFY(shared.addSingleSharedFile(oldSingle));
    QVERIFY(shared.addSingleSharedFile(newSingle));
    QVERIFY(shared.addSingleSharedFile(kept));
    QVERIFY(shared.excludeFile(excluded));
    QTRY_VERIFY(!shared.diskJobsPending());
    QVERIFY(QFile::remove(oldSingle) && QFile::remove(newSingle) && QFile::remove(excluded));

    const time_t now = std::time(nullptr);
    const QString store = tmp.filePath(QStringLiteral("sharedfiles_missing.dat"));
    shared.purgeUnseenEntries(now - DAY2S(365),
                              {{PathId::of(SharedFileList::pathKey(oldSingle)), now - DAY2S(400)}});
    QTRY_VERIFY(!shared.diskJobsPending());
    QVERIFY(!shared.shouldBeShared(outside, oldSingle, false));
    QVERIFY(shared.shouldBeShared(outside, newSingle, false));
    QVERIFY(!shared.shouldBeShared(shareDir, excluded, false));
    QVERIFY(QFile::exists(store));

    // a year on: the rest of the missing go, the present file and the store do not stay
    shared.purgeUnseenEntries(now + 10, {});
    QTRY_VERIFY(!shared.diskJobsPending());
    QVERIFY(!shared.shouldBeShared(outside, newSingle, false));
    QVERIFY(shared.shouldBeShared(shareDir, excluded, false));
    QVERIFY(shared.shouldBeShared(outside, kept, false));
    QVERIFY(!QFile::exists(store));

    SharedFileList reloaded(&knownFiles);
    QVERIFY(reloaded.shouldBeShared(outside, kept, false));
    QVERIFY(!reloaded.shouldBeShared(outside, newSingle, false));
}

// a 10k-file hoster unpack: one batch, refused paths returned, the list saved once and complete
void tst_SharedFileList::addSingleSharedFiles_batchSharesAllAndReportsRefused()
{
    eMule::testing::TempDir tmp;
    const QString outside = tmp.filePath(QStringLiteral("unpacked"));
    const QString shareDir = tmp.filePath(QStringLiteral("share"));
    QStringList files;
    for (int i = 0; i < 20; ++i)
        files << writeFile(outside, QStringLiteral("f%1.bin").arg(i), QByteArray(256, char('a' + i)));
    const QString inConfig = writeFile(tmp.path(), QStringLiteral("cfg.bin"), QByteArray(256, 'c'));
    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({shareDir});

    {
        KnownFileList knownFiles;
        SharedFileList shared(&knownFiles);
        const QStringList refused = shared.addSingleSharedFiles(QStringList(files) << inConfig << QString());
        QCOMPARE(refused, (QStringList{inConfig, QString()}));
        for (const QString& f : std::as_const(files))
            QVERIFY(shared.shouldBeShared(outside, f, false));
        QTRY_VERIFY(!shared.diskJobsPending());
    }
    KnownFileList knownFiles;
    SharedFileList reloaded(&knownFiles);
    for (const QString& f : std::as_const(files))
        QVERIFY(reloaded.shouldBeShared(outside, f, false));
}

void tst_SharedFileList::sharedFilesConfig_roundTrips()
{
    eMule::testing::TempDir tmp;
    const QString outside = tmp.filePath(QStringLiteral("elsewhere"));
    const QString shareDir = tmp.filePath(QStringLiteral("share"));
    // A non-ASCII name, because the file format is UTF-16 for exactly this reason.
    const QString singlePath = writeFile(outside, QStringLiteral("björk — tröst.bin"),
                                         QByteArray(256, 's'));
    const QString excludedPath = writeFile(shareDir, QStringLiteral("nope.bin"),
                                           QByteArray(256, 'n'));
    QVERIFY(!singlePath.isEmpty() && !excludedPath.isEmpty());

    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({shareDir});

    {
        KnownFileList knownFiles;
        SharedFileList shared(&knownFiles);
        QVERIFY(shared.addSingleSharedFile(singlePath));
        QVERIFY(shared.excludeFile(excludedPath));
        QVERIFY(shared.containsSingleSharedFiles(outside));

        // The folder tree's bold marks: one entry per folder, however many files,
        // and none for a folder that only holds an excluded file.
        const QString second = writeFile(outside, QStringLiteral("second.bin"),
                                         QByteArray(256, 't'));
        QVERIFY(shared.addSingleSharedFile(second));
        const QStringList singleDirs = shared.singleSharedDirs();
        QCOMPARE(singleDirs.size(), 1);
        QCOMPARE(SharedFileList::pathKey(singleDirs.first()), SharedFileList::pathKey(outside));
    }

    QVERIFY2(QFile::exists(QDir(tmp.path()).filePath(QStringLiteral("sharedfiles.dat"))),
             "the lists must be persisted, or unsharing lasts only until restart");

    // A fresh instance, as after a restart.
    KnownFileList knownFiles;
    SharedFileList reloaded(&knownFiles);
    QVERIFY2(reloaded.shouldBeShared(outside, singlePath, false),
             "a single-shared file must come back after a restart");
    QVERIFY2(!reloaded.shouldBeShared(shareDir, excludedPath, false),
             "an excluded file must stay excluded after a restart");
    QVERIFY(reloaded.containsSingleSharedFiles(outside));
}

// R10: a download still being copied in from another volume is not shared.
void tst_SharedFileList::scan_skipsAFileStillBeingDelivered()
{
    eMule::testing::TempDir tmp;
    const QString shareDir = tmp.filePath(QStringLiteral("share"));
    QVERIFY(!writeFile(shareDir, QStringLiteral("movie.bin") + Preferences::kCompletingSuffix,
                       QByteArray(512, 'c')).isEmpty());

    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({shareDir});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());

    QCOMPARE(shared.getCount(), 0);
    QCOMPARE(shared.getHashingCount(), 0);
}

void tst_SharedFileList::scan_skipsThumbsDbAndOversizedFiles()
{
    // MFC CheckAndAddSingleFile: no file over MAX_EMULE_FILE_SIZE, no thumbs.db.
    QVERIFY(SharedFileList::isShareableFile(QStringLiteral("a.bin"), MAX_EMULE_FILE_SIZE));
    QVERIFY(!SharedFileList::isShareableFile(QStringLiteral("a.bin"), MAX_EMULE_FILE_SIZE + 1));
    QVERIFY(!SharedFileList::isShareableFile(QStringLiteral("a.bin"), 0));
    QVERIFY(!SharedFileList::isShareableFile(QStringLiteral("Thumbs.db"), 512));

    eMule::testing::TempDir tmp;
    const QString shareDir = tmp.filePath(QStringLiteral("share"));
    QVERIFY(!writeFile(shareDir, QStringLiteral("Thumbs.db"), QByteArray(512, 't')).isEmpty());

    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({shareDir});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());

    QCOMPARE(shared.getCount(), 0);
    QCOMPARE(shared.getHashingCount(), 0);
}

void tst_SharedFileList::scan_skipsListedExtensions()
{
    eMule::testing::TempDir tmp;
    const QString shareDir = tmp.filePath(QStringLiteral("share"));
    const QString incoming = tmp.filePath(QStringLiteral("incoming"));
    QVERIFY(!writeFile(shareDir, QStringLiteral("movie.mkv.dctmp"), QByteArray(512, 'd')).isEmpty());
    QVERIFY(!writeFile(incoming, QStringLiteral("song.mp3.CRDOWNLOAD"), QByteArray(512, 'c')).isEmpty());
    QVERIFY(!writeFile(shareDir, QStringLiteral("keep.bin"), QByteArray(512, 'k')).isEmpty());
    // #335: a name without extension, and a folder shared by hand that is listed
    QVERIFY(!writeFile(shareDir, QStringLiteral("SYNOINDEX_MEDIA_INFO"), QByteArray(512, 's')).isEmpty());
    const QString eaDir = shareDir + QStringLiteral("/@eaDir");
    QVERIFY(!writeFile(eaDir, QStringLiteral("thumb.jpg"), QByteArray(512, 't')).isEmpty());

    const QStringList saved = thePrefs.skippedShareExtensions();
    thePrefs.setSkippedShareExtensions({QStringLiteral(".dctmp"), QStringLiteral("crdownload"),
                                        QStringLiteral("SYNOINDEX_MEDIA_INFO"), QStringLiteral("@EADIR/")});
    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(incoming);
    thePrefs.setSharedDirs({shareDir, eaDir});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    thePrefs.setSkippedShareExtensions(saved);

    QCOMPARE(shared.getCount() + shared.getHashingCount(), 1);   // only keep.bin
}

// MFC SharedFileList.cpp:1474: system and temporary files stay out, hidden ones are shared.
void tst_SharedFileList::scan_winSkipsSystemAndTemporarySharesHidden()
{
#ifndef Q_OS_WIN
    QSKIP("file attributes are a Windows thing");
#else
    eMule::testing::TempDir tmp;
    const QString shareDir = tmp.filePath(QStringLiteral("share"));
    const auto putWithAttr = [&](const QString& name, DWORD attr) {
        const QString path = writeFile(shareDir, name, QByteArray(512, 'w'));
        return !path.isEmpty()
            && SetFileAttributesW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(path).utf16()),
                                  attr);
    };
    QVERIFY(putWithAttr(QStringLiteral("system.bin"), FILE_ATTRIBUTE_SYSTEM));
    QVERIFY(putWithAttr(QStringLiteral("temporary.bin"), FILE_ATTRIBUTE_TEMPORARY));
    QVERIFY(putWithAttr(QStringLiteral("hidden.bin"), FILE_ATTRIBUTE_HIDDEN));

    QVERIFY(!SharedFileList::isShareableFile(QFileInfo(QDir(shareDir).filePath(QStringLiteral("system.bin")))));
    QVERIFY(!SharedFileList::isShareableFile(QFileInfo(QDir(shareDir).filePath(QStringLiteral("temporary.bin")))));
    QVERIFY(SharedFileList::isShareableFile(QFileInfo(QDir(shareDir).filePath(QStringLiteral("hidden.bin")))));

    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({shareDir});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
    QCOMPARE(shared.getHashingCount(), 0);
    bool hiddenShared = false;
    shared.forEachFile([&](KnownFile* f) { hiddenShared |= f->fileName() == QStringLiteral("hidden.bin"); });
    QVERIFY(hiddenShared);
#endif
}

// MFC SharedFileList.cpp:1488-1524: a .lnk is never shared itself; its target only
// with the option on.
void tst_SharedFileList::scan_winShellLinkFollowsTheOption()
{
#ifndef Q_OS_WIN
    QSKIP("shell links are a Windows thing");
#else
    eMule::testing::TempDir tmp;
    const QString shareDir = tmp.filePath(QStringLiteral("share"));
    QVERIFY(QDir().mkpath(shareDir));
    const QString target = writeFile(tmp.filePath(QStringLiteral("elsewhere")),
                                     QStringLiteral("target.bin"), QByteArray(777, 'l'));
    QVERIFY(!target.isEmpty());
    const QString link = QDir(shareDir).filePath(QStringLiteral("to target.lnk"));
    QVERIFY(QFile::link(target, link));
    QVERIFY(QFileInfo(link).isShortcut());

    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({shareDir});
    const bool before = thePrefs.resolveShellLinks();

    {
        thePrefs.setResolveShellLinks(false);
        KnownFileList knownFiles;
        SharedFileList shared(&knownFiles);
        RESCAN(shared, reload());
        QTest::qWait(300);
        QCOMPARE(shared.getCount(), 0);
        QCOMPARE(shared.getHashingCount(), 0);
    }
    {
        thePrefs.setResolveShellLinks(true);
        KnownFileList knownFiles;
        SharedFileList shared(&knownFiles);
        RESCAN(shared, reload());
        QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
        KnownFile* found = nullptr;
        shared.forEachFile([&](KnownFile* f) { found = f; });
        QVERIFY(found);
        QCOMPARE(found->fileName(), QStringLiteral("target.bin"));
        QCOMPARE(found->fileSize(), uint64{777});
        QCOMPARE(QFileInfo(found->filePath()), QFileInfo(target));
    }
    thePrefs.setResolveShellLinks(before);
#endif
}

void tst_SharedFileList::rescan_addsKeywordsThroughTheFrontDoor()
{
    eMule::testing::TempDir tmp;
    const QString shareDir = tmp.filePath(QStringLiteral("share"));
    QVERIFY(!writeFile(shareDir, QStringLiteral("rescanned.bin"), QByteArray(512, 'r')).isEmpty());

    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({shareDir});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    // Pretend the file is already known, which is the branch that used to write m_map
    // directly: it skipped isDuplicate(), the collection check and addKeywords(), so a
    // rescanned file was invisible to Kad keyword publishing.
    const QFileInfo fi(QDir(shareDir).filePath(QStringLiteral("rescanned.bin")));
    auto* known = new KnownFile();
    uint8 hash[16];
    std::memset(hash, 0xB2, 16);
    known->setFileHash(hash);
    known->setFileName(fi.fileName());
    known->setFileSize(static_cast<uint64>(fi.size()));
    known->setUtcFileDate(static_cast<time_t>(fi.lastModified().toSecsSinceEpoch()));
    known->setFilePath(fi.absoluteFilePath());
    known->setPath(fi.absolutePath());
    knownFiles.safeAddKFile(known);

    QSignalSpy addedSpy(&shared, &SharedFileList::fileAdded);
    RESCAN(shared, reload());

    QVERIFY2(shared.getFileByID(hash) != nullptr, "the rescan must find the known file");
    QCOMPARE(addedSpy.count(), 1);

    // Adding it a second time must be refused, rather than silently overwriting the
    // map entry as the direct write did.
    QVERIFY2(!shared.safeAddKFile(known), "a duplicate hash must be rejected");
    QCOMPARE(shared.getCount(), 1);
}

namespace {

/// Share dir + config in a temp dir, nothing else shared.
struct ShareEnv {
    eMule::testing::TempDir tmp;
    QString shareDir = tmp.filePath(QStringLiteral("share"));
    ShareEnv()
    {
        QDir().mkpath(shareDir);
        thePrefs.setConfigDir(tmp.path());
        thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
        thePrefs.setSharedDirs({shareDir});
    }
    QString put(const QString& name, const QByteArray& content) const
    {
        return writeFile(shareDir, name, content);
    }
};

KnownFile* sharedAt(const SharedFileList& shared, const QString& path)
{
    KnownFile* found = nullptr;
    shared.forEachFile([&](KnownFile* f) {
        if (f->filePath().compare(path, Qt::CaseInsensitive) == 0)
            found = f;
    });
    return found;
}

} // namespace

namespace {

PublishKeyword* keywordNamed(PublishKeywordList& list, const QString& word)
{
    list.resetNextKeyword();
    PublishKeyword* found = nullptr;
    while (PublishKeyword* kw = list.getNextKeyword())
        if (kw->keyword().compare(word, Qt::CaseInsensitive) == 0)
            found = kw;
    list.resetNextKeyword();
    return found;
}

} // namespace

// Keyword publish times used to live in memory only: every start published the
// whole share again.
void tst_SharedFileList::kadPublishTimes_surviveARestartUntilTheFilesChange()
{
    ShareEnv env;
    env.put(QStringLiteral("holiday alpha.bin"), QByteArray(700, 'a'));
    env.put(QStringLiteral("winter beta.bin"), QByteArray(900, 'b'));
    const QString storePath = env.tmp.filePath(QStringLiteral("kadpublish.dat"));
    const time_t now = std::time(nullptr);

    KnownFileList knownFiles;
    {
        SharedFileList shared(&knownFiles);
        shared.setKadPublishStorePath(storePath);
        RESCAN(shared, reload());
        QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 2, 10000);

        PublishKeyword* holiday = keywordNamed(shared.m_keywords, QStringLiteral("holiday"));
        PublishKeyword* winter = keywordNamed(shared.m_keywords, QStringLiteral("winter"));
        QVERIFY(holiday && winter);
        QVERIFY(shared.keywordIsDue(*holiday, now));
        shared.noteKeywordPublished(*holiday, now, true);
        shared.noteKeywordPublished(*winter, now, true);
        QVERIFY(!shared.keywordIsDue(*holiday, now + 60));
    }   // saved on the way out
    QVERIFY(QFile::exists(storePath));

    // Same files after a restart: nothing is due.
    {
        SharedFileList shared(&knownFiles);
        shared.setKadPublishStorePath(storePath);
        RESCAN(shared, reload());
        QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 2, 10000);

        PublishKeyword* holiday = keywordNamed(shared.m_keywords, QStringLiteral("holiday"));
        QVERIFY(holiday);
        QCOMPARE(holiday->nextPublishTime(), time_t{0});
        QVERIFY(!shared.keywordIsDue(*holiday, now + 60));
        QVERIFY(shared.keywordIsDue(*holiday, now + KADEMLIAREPUBLISHTIMEK + 1));
    }

    // A file added while we were off shares one keyword: that one is due, the
    // other is not.
    env.put(QStringLiteral("holiday gamma.bin"), QByteArray(800, 'c'));
    {
        SharedFileList shared(&knownFiles);
        shared.setKadPublishStorePath(storePath);
        RESCAN(shared, reload());
        QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 3, 10000);

        PublishKeyword* holiday = keywordNamed(shared.m_keywords, QStringLiteral("holiday"));
        PublishKeyword* winter = keywordNamed(shared.m_keywords, QStringLiteral("winter"));
        QVERIFY(holiday && winter);
        QVERIFY(shared.keywordIsDue(*holiday, now + 60));
        QVERIFY(!shared.keywordIsDue(*winter, now + 60));
    }
}

void tst_SharedFileList::kadSourcePublish_dueAgainWhenAdvertisedIPv6Changes()
{
    // source records carry our IPv6 (TAG_IPV6): a new one makes every file due (aMule)
    ShareEnv env;
    env.put(QStringLiteral("alpha.bin"), QByteArray(700, 'a'));
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
    KnownFile* file = nullptr;
    shared.forEachFile([&](KnownFile* f) { file = f; });
    QVERIFY(file);

    const bool hadAssume = thePrefs.ipv6AssumeReachable();
    SharedFileList* hadList = theApp.sharedFileList;
    thePrefs.setIpv6AssumeReachable(true);
    theApp.sharedFileList = &shared;
    const auto restore = qScopeGuard([&] {
        theApp.setPublicIPv6Override(Address{});
        theApp.sharedFileList = hadList;
        thePrefs.setIpv6AssumeReachable(hadAssume);
    });

    const time_t later = std::time(nullptr) + 3600;
    const Address a = Address::fromString(QStringLiteral("2606:4700::42"));
    theApp.setPublicIPv6Override(a);
    file->setLastPublishTimeKadSrc(later);
    theApp.setPublicIPv6Override(a);   // unchanged: stays published
    QCOMPARE(file->lastPublishTimeKadSrc(), later);
    theApp.setPublicIPv6Override(Address::fromString(QStringLiteral("2606:4700::43")));
    QCOMPARE(file->lastPublishTimeKadSrc(), time_t{0});
    file->setLastPublishTimeKadSrc(later);
    theApp.setPublicIPv6Override(Address{});   // withdrawn: the records name it, due too
    QCOMPARE(file->lastPublishTimeKadSrc(), time_t{0});
}

void tst_SharedFileList::kadSourcePublish_dueAgainWhenKadIPv4Changes()
{
    // the storing node keeps the IPv4 the publish came from: a new one makes every file due
    ShareEnv env;
    env.put(QStringLiteral("alpha.bin"), QByteArray(700, 'a'));
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
    KnownFile* file = nullptr;
    shared.forEachFile([&](KnownFile* f) { file = f; });
    QVERIFY(file);

    SharedFileList* hadList = theApp.sharedFileList;
    theApp.sharedFileList = &shared;
    kad::Kademlia kad;
    kad.start();
    const auto restore = qScopeGuard([&] {
        kad.getPrefs()->setIPAddress(0);
        kad.stop();
        theApp.sharedFileList = hadList;
    });

    const time_t later = std::time(nullptr) + 3600;
    kad.getPrefs()->setIPAddress(0);
    kad.getPrefs()->setIPAddress(0x2D010101);   // first address: nothing published yet
    file->setLastPublishTimeKadSrc(later);
    kad.getPrefs()->setIPAddress(0x2D010101);   // unchanged: stays published
    QCOMPARE(file->lastPublishTimeKadSrc(), later);
    kad.getPrefs()->setIPAddress(0x2D010102);
    QCOMPARE(file->lastPublishTimeKadSrc(), time_t{0});
}

void tst_SharedFileList::kadPublishStore_roundTripAndDamage()
{
    eMule::testing::TempDir tmp;
    const QString path = tmp.filePath(QStringLiteral("kadpublish.dat"));
    const time_t now = 1'000'000;

    uint8 rawA[16]{1}, rawB[16]{2}, hash1[16]{0x11}, hash2[16]{0x22};
    const kad::UInt128 a(rawA), b(rawB);
    KadPublishStore::Fingerprint one{}, both{};
    KadPublishStore::mix(one, hash1);
    KadPublishStore::mix(both, hash1);
    KadPublishStore::mix(both, hash2);

    KadPublishStore store;
    store.load(path);                       // no file: empty, no complaint
    QCOMPARE(store.count(), size_t{0});
    store.note(a, now + 500, one);
    store.note(b, now - 5, both);           // already due: not worth keeping
    const Address v6 = Address::fromString(QStringLiteral("2606:4700::42"));
    store.setSourceIPv4(Address::fromHostOrder(0x2D010101));
    store.setSourceIPv6(v6);
    store.setSourcesChangedAt(now - 100);
    QVERIFY(store.isDirty());
    QVERIFY(store.save(path, now));
    QVERIFY(!store.isDirty());

    KadPublishStore loaded;
    loaded.load(path);
    QCOMPARE(loaded.count(), size_t{1});
    QCOMPARE(loaded.sourceIPv4().toUint32(), 0x2D010101u);
    QCOMPARE(loaded.sourceIPv6(), v6);
    QCOMPARE(loaded.sourcesChangedAt(), now - 100);
    QCOMPARE(loaded.dueTime(a, one), std::optional<time_t>(now + 500));
    QVERIFY(!loaded.dueTime(a, both));      // other files behind the keyword
    QVERIFY(!loaded.dueTime(b, both));

    // Order of the files does not matter.
    KadPublishStore::Fingerprint swapped{};
    KadPublishStore::mix(swapped, hash2);
    KadPublishStore::mix(swapped, hash1);
    QCOMPARE(swapped, both);

    // A cut-off file reads as nothing rather than as half a list.
    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadWrite));
    QVERIFY(file.resize(file.size() - 7));
    file.close();
    loaded.load(path);
    QCOMPARE(loaded.count(), size_t{0});
}

// The addresses the source records name are kept: the same ones after a restart leave the
// publish times alone, another one makes every file due, also one that joins later
void tst_SharedFileList::kadSourcePublish_addressChangeSeenOverARestart()
{
    ShareEnv env;
    const QString path = env.put(QStringLiteral("alpha.bin"), QByteArray(700, 'a'));
    const QString storePath = env.tmp.filePath(QStringLiteral("kadpublish.dat"));
    const time_t now = std::time(nullptr);
    const time_t later = now - 3600 + KADEMLIAREPUBLISHTIMES;   // sent an hour ago
    const Address v4 = Address::fromHostOrder(0x2D010101);
    const Address v6 = Address::fromString(QStringLiteral("2606:4700::42"));

    KnownFileList knownFiles;
    KnownFile* file = nullptr;
    {
        SharedFileList shared(&knownFiles);
        shared.setKadPublishStorePath(storePath);
        RESCAN(shared, reload());
        QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
        file = sharedAt(shared, path);
        shared.noteKadSourceIPv4(v4);
        shared.noteKadSourceIPv6(v6, now);
    }
    QVERIFY(file);
    file->setLastPublishTimeKadSrc(later);
    {
        SharedFileList shared(&knownFiles);
        shared.setKadPublishStorePath(storePath);
        RESCAN(shared, reload());
        QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
        // the IPv6 takes a moment to be found again
        shared.noteKadSourceIPv6(Address{}, now);
        shared.noteKadSourceIPv4(v4);
        shared.noteKadSourceIPv6(v6, now + 30);
        QCOMPARE(file->lastPublishTimeKadSrc(), later);
    }
    {
        // gone for good
        SharedFileList shared(&knownFiles);
        shared.setKadPublishStorePath(storePath);
        RESCAN(shared, reload());
        QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
        shared.noteKadSourceIPv6(Address{}, now);
        shared.noteKadSourceIPv6(Address{}, now + 60);
        QCOMPARE(file->lastPublishTimeKadSrc(), later);
        shared.noteKadSourceIPv6(Address{}, now + SharedFileList::kKadIPv6SettleSecs);
        QCOMPARE(file->lastPublishTimeKadSrc(), time_t{0});
    }
    file->setLastPublishTimeKadSrc(later);
    {
        // another IPv4: seen before the share is read, the file that joins after it is due too
        SharedFileList shared(&knownFiles);
        shared.setKadPublishStorePath(storePath);
        shared.noteKadSourceIPv4(Address::fromHostOrder(0x2D010102));
        RESCAN(shared, reload());
        QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
        QCOMPARE(file->lastPublishTimeKadSrc(), later);
        QVERIFY(file->publishSrc(shared.m_publishStore.sourcesChangedAt()));
    }
}

void tst_SharedFileList::forEachFileIn_onlyFilesOfTheFolders()
{
    ShareEnv env;
    const QString sub = env.shareDir + QStringLiteral("/Sub");
    const QString other = env.shareDir + QStringLiteral("/Sub2");
    QVERIFY(QDir().mkpath(sub) && QDir().mkpath(other));
    thePrefs.setSharedDirs({env.shareDir, sub, other});
    env.put(QStringLiteral("top.bin"), QByteArray(700, 'a'));
    writeFile(sub, QStringLiteral("one.bin"), QByteArray(800, 'b'));
    writeFile(sub, QStringLiteral("two.bin"), QByteArray(900, 'c'));
    writeFile(other, QStringLiteral("three.bin"), QByteArray(950, 'd'));
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 4, 10000);

    const auto names = [&](const QStringList& dirs) {
        QSet<QString> keys;
        for (const QString& dir : dirs)
            keys.insert(SharedFileList::pathKey(dir));
        QStringList out;
        shared.forEachFileIn(keys, [&](KnownFile* f) { out << f->fileName(); });
        out.sort();
        return out;
    };
    QCOMPARE(names({sub}), (QStringList{QStringLiteral("one.bin"), QStringLiteral("two.bin")}));
    QCOMPARE(names({env.shareDir}), QStringList{QStringLiteral("top.bin")});
    QCOMPARE(names({sub, other}).size(), 3);
    QVERIFY(names({}).isEmpty());
}

void tst_SharedFileList::reload_leavesUnchangedFilesAlone()
{
    ShareEnv env;
    const QString a = env.put(QStringLiteral("alpha one.bin"), QByteArray(700, 'a'));
    const QString b = env.put(QStringLiteral("beta two.bin"), QByteArray(900, 'b'));

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 2, 10000);
    KnownFile* const fa = sharedAt(shared, a);
    KnownFile* const fb = sharedAt(shared, b);
    QVERIFY(fa && fb);
    fa->setPublishedED2K(true);

    QSignalSpy added(&shared, &SharedFileList::fileAdded);
    QSignalSpy removed(&shared, &SharedFileList::fileRemoved);
    const int keywords = shared.m_keywords.keywordCount();
    RESCAN(shared, reload());
    QTest::qWait(200);

    QCOMPARE(added.count(), 0);
    QCOMPARE(removed.count(), 0);
    QCOMPARE(sharedAt(shared, a), fa);
    QCOMPARE(sharedAt(shared, b), fb);
    QVERIFY2(fa->publishedED2K(), "an untouched file keeps its publish state");
    QCOMPARE(shared.m_keywords.keywordCount(), keywords);
    QCOMPARE(shared.getHashingCount(), 0);
}

// Issue #9: on FAT a DST switch moves every file date by an hour, and the whole share
// was read again. The record keeps its hash and takes the date the disk reports now.
void tst_SharedFileList::reload_aShiftedDateOnALocalTimeVolumeIsNotAChangedFile()
{
    ShareEnv env;
    const QString a = env.put(QStringLiteral("gamma three.bin"), QByteArray(700, 'g'));

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
    KnownFile* const file = sharedAt(shared, a);
    QVERIFY(file);
    const time_t hashedDate = file->utcFileDate();

    const auto shiftBy = [&a](qint64 secs) {
        QFile f(a);
        return f.open(QIODevice::ReadWrite)
            && f.setFileTime(QFileInfo(a).lastModified().addSecs(secs),
                             QFileDevice::FileModificationTime);
    };
    struct ProbeReset {
        ~ProbeReset() { setLocalTimeVolumeProbe({}); }
    } const probeReset;

    setLocalTimeVolumeProbe([](const QString&) { return true; });
    QVERIFY(shiftBy(3600));
    QSignalSpy added(&shared, &SharedFileList::fileAdded);
    QSignalSpy removed(&shared, &SharedFileList::fileRemoved);
    RESCAN(shared, reload());
    QTest::qWait(200);

    QCOMPARE(removed.count(), 0);
    QCOMPARE(added.count(), 0);
    QCOMPARE(shared.getHashingCount(), 0);
    QCOMPARE(sharedAt(shared, a), file);
    QCOMPARE(file->utcFileDate(), hashedDate + 3600);
    QVERIFY2(knownFiles.isDirty(), "the adopted date has to reach known.met");

    // Off NTFS-style volumes too an exact hour is the same file (issue #46), any
    // other shift is a changed file.
    setLocalTimeVolumeProbe([](const QString&) { return false; });
    QVERIFY(shiftBy(-3600));
    RESCAN(shared, reload());
    QTest::qWait(200);
    QCOMPARE(removed.count(), 0);
    QCOMPARE(file->utcFileDate(), hashedDate);
    QVERIFY(shiftBy(1800));
    RESCAN(shared, reload());
    QTRY_VERIFY_WITH_TIMEOUT(removed.count() == 1, 10000);
}

void tst_SharedFileList::reload_followsDeleteChangeAndRename()
{
    ShareEnv env;
    const QString gone = env.put(QStringLiteral("gone.bin"), QByteArray(500, 'g'));
    const QString grown = env.put(QStringLiteral("grown.bin"), QByteArray(600, 'c'));
    const QString before = env.put(QStringLiteral("before name.bin"), QByteArray(800, 'r'));

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 3, 10000);
    KnownFile* const renamed = sharedAt(shared, before);
    QVERIFY(renamed);
    const QByteArray renamedHash(reinterpret_cast<const char*>(renamed->fileHash()), 16);
    const QByteArray grownHash(reinterpret_cast<const char*>(sharedAt(shared, grown)->fileHash()), 16);

    QVERIFY(QFile::remove(gone));
    QVERIFY(!env.put(QStringLiteral("grown.bin"), QByteArray(650, 'c')).isEmpty());
    const QString after = QDir(env.shareDir).filePath(QStringLiteral("after name.bin"));
    QVERIFY(QFile::rename(before, after));

    QSignalSpy removed(&shared, &SharedFileList::fileRemoved);
    QSignalSpy relocated(&shared, &SharedFileList::fileRelocated);
    RESCAN(shared, rescanDirectory(env.shareDir));
    QTRY_VERIFY(!shared.diskJobsPending());   // gone files are probed for a move first

    // deleted: gone once the probe found it nowhere
    QVERIFY(!sharedAt(shared, gone));
    // renamed: the same object, no hashing, new name and keywords
    QCOMPARE(relocated.count(), 1);
    QCOMPARE(sharedAt(shared, after), renamed);
    QCOMPARE(renamed->fileName(), QStringLiteral("after name.bin"));
    QCOMPARE(QByteArray(reinterpret_cast<const char*>(renamed->fileHash()), 16), renamedHash);
    bool hasAfter = false, hasBefore = false;
    shared.m_keywords.resetNextKeyword();
    while (PublishKeyword* kw = shared.m_keywords.getNextKeyword()) {
        hasAfter |= kw->keyword() == QStringLiteral("after");
        hasBefore |= kw->keyword() == QStringLiteral("before");
    }
    QVERIFY(hasAfter && !hasBefore);
    // changed: out now, back with a new hash once hashed
    QCOMPARE(removed.count(), 2);
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, grown) != nullptr, 10000);
    QVERIFY(QByteArray(reinterpret_cast<const char*>(sharedAt(shared, grown)->fileHash()), 16) != grownHash);
    QCOMPARE(shared.getCount(), 2);
}

// An external volume unmounted and mounted again: its files leave, then rejoin from
// known.met, the same records, nothing hashed.
void tst_SharedFileList::reload_aVolumeGoneAndBackRejoinsWithoutHashing()
{
    ShareEnv env;
    const QString a = env.put(QStringLiteral("movie.mkv"), QByteArray(900, 'm'));
    const QString b = env.put(QStringLiteral("song.mp3"), QByteArray(700, 's'));

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 2, 10000);
    KnownFile* const fileA = sharedAt(shared, a);
    KnownFile* const fileB = sharedAt(shared, b);
    QVERIFY(fileA && fileB);

    // unmounted: the share directory is not there
    const QString away = env.shareDir + QStringLiteral(" (unmounted)");
    QVERIFY(QDir().rename(env.shareDir, away));
    RESCAN(shared, reload());
    QTRY_VERIFY(!shared.diskJobsPending());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 0, 10000);
    QCOMPARE(knownFiles.count(), size_t{2});   // the records stay

    // mounted again
    QSignalSpy added(&shared, &SharedFileList::fileAdded);
    QVERIFY(QDir().rename(away, env.shareDir));
    RESCAN(shared, rescanDirectory(env.shareDir));
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 2, 10000);
    QCOMPARE(sharedAt(shared, a), fileA);
    QCOMPARE(sharedAt(shared, b), fileB);
    QCOMPARE(shared.getHashingCount(), 0);
    QCOMPARE(knownFiles.count(), size_t{2});
}

// #124: incoming shared with its subfolders; hidden and the app's own folders not. A
// rescan of incoming finds a new folder, and a removed one's files leave.
void tst_SharedFileList::incomingTree_sharesSubfoldersButNotOwnOnes()
{
    ShareEnv env;
    const QString incoming = thePrefs.incomingDir();
    const QString temp = QDir(incoming).filePath(QStringLiteral("temp"));
    const QStringList oldTemps = thePrefs.tempDirs();
    thePrefs.setTempDirs({temp});
    const QString deep = writeFile(incoming + QStringLiteral("/Torrent/CD1"), QStringLiteral("track.mp3"), QByteArray(700, 't'));
    const QString hidden = writeFile(incoming + QStringLiteral("/.cache"), QStringLiteral("h.bin"), QByteArray(710, 'h'));
    const QString inTemp = writeFile(temp + QStringLiteral("/sub"), QStringLiteral("x.bin"), QByteArray(720, 'x'));
    const QString top = writeFile(incoming, QStringLiteral("top.bin"), QByteArray(730, 'o'));

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, deep) && sharedAt(shared, top), 10000);
    QVERIFY(!sharedAt(shared, hidden));
    QVERIFY(!sharedAt(shared, inTemp));
    QCOMPARE(shared.getCount(), 2);
    // below incoming a file can be unshared, unlike in incoming itself
    QVERIFY(shared.excludeFile(deep));
    QVERIFY(!sharedAt(shared, deep));
    QVERIFY(!shared.excludeFile(top));

    // a new folder: a rescan of incoming alone finds it
    const QString fresh = writeFile(incoming + QStringLiteral("/Usenet Job/Sample"), QStringLiteral("movie.mkv"), QByteArray(740, 'm'));
    RESCAN(shared, rescanDirectory(incoming));
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, fresh), 10000);
    // a removed one: its files leave once the walk is back
    QVERIFY(QDir(incoming + QStringLiteral("/Usenet Job")).removeRecursively());
    RESCAN(shared, rescanDirectory(incoming));
    QTRY_VERIFY_WITH_TIMEOUT(!sharedAt(shared, fresh), 10000);

    // shared again: the exclusion goes
    QVERIFY(shared.addSingleSharedFile(deep));
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, deep), 10000);

    thePrefs.setTempDirs(oldTemps);
}

// Keys, tokens and passwords: the config folder stays out, even as the incoming, a category
// or a shared folder; a download folder inside it (--config) is shared as ever
void tst_SharedFileList::configFolder_isNeverShared()
{
    ShareEnv env;
    const QString config = env.tmp.filePath(QStringLiteral("cfg"));
    const QString oldConfig = thePrefs.configDir();
    const QString oldIncoming = thePrefs.incomingDir();
    const QStringList oldShared = thePrefs.sharedDirs();
    const auto restore = qScopeGuard([&] {
        thePrefs.setConfigDir(oldConfig);
        thePrefs.setIncomingDir(oldIncoming);
        thePrefs.setSharedDirs(oldShared);
    });
    const QString secret = writeFile(config, QStringLiteral("preferences.yml"), QByteArray(600, 's'));
    const QString key = writeFile(config + QStringLiteral("/ed3k"), QStringLiteral("node.key"), QByteArray(610, 'k'));
    const QString movie = writeFile(config + QStringLiteral("/Incoming/Job"), QStringLiteral("a.mkv"), QByteArray(620, 'm'));
    const QString flat = env.put(QStringLiteral("c.bin"), QByteArray(630, 'c'));
    thePrefs.setConfigDir(config);

    // the config folder as incoming and as a shared folder
    thePrefs.setIncomingDir(config);
    thePrefs.setSharedDirs({env.shareDir, config});
    {
        KnownFileList knownFiles;
        SharedFileList shared(&knownFiles);
        QVERIFY(!shared.shouldBeShared(config, secret, false));
        QVERIFY(!shared.shouldBeShared(config, secret, /*mustBeShared=*/true));
        QVERIFY(!shared.shouldBeShared(QFileInfo(key).absolutePath(), key, false));
        // router keys, tracker passkeys, archive passwords; the folder as a share of its own too
        for (const QString& sub : appSecretFolders()) {
            const QString dir = config + u'/' + sub;
            const QString file = writeFile(dir + QStringLiteral("/deep"), QStringLiteral("x.dat"), QByteArray(640, 'x'));
            QVERIFY2(!shared.shouldBeShared(QFileInfo(file).absolutePath(), file, false), qPrintable(sub));
            QVERIFY2(holdsAppSecrets(config, dir) && holdsAppSecrets(config, dir + QStringLiteral("/deep")), qPrintable(sub));
        }
        QVERIFY(!holdsAppSecrets(config, config + QStringLiteral("/Incoming")));
        thePrefs.setSharedDirs({env.shareDir, config, config + QStringLiteral("/Usenet/deep"), config + QStringLiteral("/BT/deep")});
        RESCAN(shared, reload());
        QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, flat), 10000);
        QVERIFY(!sharedAt(shared, secret));
        QVERIFY(!sharedAt(shared, key));
        QCOMPARE(shared.getCount(), 1);
    }
#ifndef Q_OS_WIN
    // by a link: the text differs, the folder does not
    const QString link = env.tmp.filePath(QStringLiteral("link"));
    QVERIFY(QFile::link(config, link));
    thePrefs.setIncomingDir(link);
    thePrefs.setSharedDirs({env.shareDir});
    {
        KnownFileList knownFiles;
        SharedFileList shared(&knownFiles);
        RESCAN(shared, reload());
        QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, flat), 10000);
        QTest::qWait(300);   // the tree walk
        QCOMPARE(shared.getCount(), 1);
    }
#endif
#ifndef Q_OS_WIN
    // links to single secrets in a folder that is shared
    {
        const QString toPrefs = QDir(env.shareDir).filePath(QStringLiteral("leak1.bin"));
        const QString toKey = QDir(env.shareDir).filePath(QStringLiteral("leak2.bin"));
        QVERIFY(QFile::link(secret, toPrefs) && QFile::link(key, toKey));
        KnownFileList knownFiles;
        SharedFileList shared(&knownFiles);
        RESCAN(shared, reload());
        QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, flat), 10000);
        QTest::qWait(300);
        QCOMPARE(shared.getCount(), 1);
        QVERIFY(QFile::remove(toPrefs) && QFile::remove(toKey));
    }
#endif
#ifdef Q_OS_WIN
    // the same by shell links, with the option that follows them
    {
        const bool before = thePrefs.resolveShellLinks();
        const auto restoreLinks = qScopeGuard([before] { thePrefs.setResolveShellLinks(before); });
        thePrefs.setResolveShellLinks(true);
        thePrefs.setIncomingDir(env.tmp.filePath(QStringLiteral("incoming")));
        thePrefs.setSharedDirs({env.shareDir});
        const QString toPrefs = QDir(env.shareDir).filePath(QStringLiteral("leak1.lnk"));
        const QString toKey = QDir(env.shareDir).filePath(QStringLiteral("leak2.lnk"));
        const QString toMovie = QDir(env.shareDir).filePath(QStringLiteral("movie.lnk"));
        QVERIFY(QFile::link(secret, toPrefs) && QFile::link(key, toKey) && QFile::link(movie, toMovie));
        KnownFileList knownFiles;
        SharedFileList shared(&knownFiles);
        RESCAN(shared, reload());
        QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, flat) && sharedAt(shared, movie), 10000);
        QTest::qWait(300);
        QVERIFY(!sharedAt(shared, secret));
        QVERIFY(!sharedAt(shared, key));
        QCOMPARE(shared.getCount(), 2);
        QVERIFY(QFile::remove(toPrefs) && QFile::remove(toKey) && QFile::remove(toMovie));
    }
#endif
    // incoming inside the config folder
    thePrefs.setIncomingDir(config + QStringLiteral("/Incoming"));
    thePrefs.setSharedDirs({});
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, movie), 10000);
    QCOMPARE(shared.getCount(), 1);
}

// #131: only incoming shares its subfolders; a separate BT download dir and a shared
// dir stay flat
void tst_SharedFileList::incomingTree_otherDirsStayFlat()
{
    ShareEnv env;
    const QString btDir = env.tmp.filePath(QStringLiteral("torrents"));
    const QString oldBt = thePrefs.btDownloadDir();
    thePrefs.setBtDownloadDir(btDir);
    const QString inBt = writeFile(btDir + QStringLiteral("/Torrent"), QStringLiteral("a.bin"), QByteArray(750, 'a'));
    const QString below = writeFile(env.shareDir + QStringLiteral("/sub"), QStringLiteral("b.bin"), QByteArray(760, 'b'));
    const QString flat = env.put(QStringLiteral("c.bin"), QByteArray(770, 'c'));
    const QString deep = writeFile(thePrefs.incomingDir() + QStringLiteral("/Job"), QStringLiteral("d.bin"), QByteArray(780, 'd'));

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, flat) && sharedAt(shared, deep), 10000);
    QVERIFY(!sharedAt(shared, inBt));
    QVERIFY(!sharedAt(shared, below));
    QVERIFY(!shared.shouldBeShared(QFileInfo(inBt).absolutePath(), {}, false));
    QVERIFY(!shared.shouldBeShared(QFileInfo(below).absolutePath(), {}, false));
    thePrefs.setBtDownloadDir(oldBt);
}

namespace {

QStringList sorted(QStringList list)
{
    list.sort();
    return list;
}

} // namespace

// "Share with Subdirectories": what a client's edit does to the list and its flags
void tst_SharedFileList::sharedDirsEdit_countsFromTheListItWasMadeFrom()
{
    const auto s = [](const char* p) { return QString::fromLatin1(p); };
    SharedDirSet set{{s("/x")}, {}, {}};
    set = applySharedDirsEdit(set, {{s("/x"), s("/r"), s("/r/a"), s("/r/b")}, QStringList{s("/x")}, {s("/r")}, {}});
    QCOMPARE(set.dirs, (QStringList{s("/x"), s("/r"), s("/r/a"), s("/r/b")}));
    QCOMPARE(set.recursive, QStringList{s("/r")});

    // unshared below the recursive folder: remembered; elsewhere: just gone
    set = applySharedDirsEdit(set, {{s("/r"), s("/r/b")}, set.dirs, {}, {}});
    QCOMPARE(set.dirs, (QStringList{s("/r"), s("/r/b")}));
    QCOMPARE(set.excluded, QStringList{s("/r/a")});

    // an old list: /r/new came since and stays, unlike what the edit took away
    set = applySharedDirWalk(set, {{s("/r/new")}, {}});
    set = applySharedDirsEdit(set, {{s("/r"), s("/y")}, QStringList{s("/r"), s("/r/b")}, {}, {}});
    QCOMPARE(set.dirs, (QStringList{s("/r"), s("/r/new"), s("/y")}));
    QCOMPARE(sorted(set.excluded), (QStringList{s("/r/a"), s("/r/b")}));

    // over IPC the same
    const SharedDirsEdit edit{{s("/r")}, QStringList{}, {s("/r")}, {s("/r/c")}};
    const SharedDirsEdit back = SharedDirsEdit::fromCbor(edit.toCbor());
    QCOMPARE(back.dirs, edit.dirs);
    QVERIFY(back.base && back.base->isEmpty());
    QCOMPARE(back.recursive, edit.recursive);
    QCOMPARE(back.unshared, edit.unshared);
    QVERIFY(!SharedDirsEdit::fromCbor(SharedDirsEdit{{s("/r")}, {}, {}, {}}.toCbor()).base);

    // shared by hand again, then the whole folder again: no longer remembered
    SharedDirSet again = applySharedDirsEdit(set, {{s("/r/a")}, QStringList{}, {}, {}});
    QCOMPARE(again.excluded, QStringList{s("/r/b")});
    again = applySharedDirsEdit(set, {{s("/r")}, QStringList{}, {s("/r")}, {s("/r/c")}});
    QCOMPARE(again.excluded, QStringList{s("/r/c")});

    // a folder gone from disk is not remembered as unshared
    QVERIFY(!applySharedDirWalk(set, {{}, {s("/r/new")}}).excluded.contains(s("/r/new")));

    // unshared itself: flag and memory go. A plain list replaces
    set = applySharedDirsEdit(set, {{s("/y")}, {}, {}, {}});
    QCOMPARE(set, (SharedDirSet{{s("/y")}, {}, {}}));
}

void tst_SharedFileList::recursiveWalk_findsNewAndGoneFolders()
{
    eMule::testing::TempDir tmp;
    const QString root = QDir(tmp.path()).filePath(QStringLiteral("root"));
    const auto at = [&root](const char* rel) { return root + u'/' + QLatin1String(rel); };
    for (const char* rel : {"new/deep", "off/below", "on/later", ".hidden", "temp/x", "@eaDir"})
        QVERIFY(QDir().mkpath(at(rel)));
    SharedDirSet set{{root, at("on"), at("gone"), at("gone/sub"), at("off/listed")}, {root}, {at("off")}};
    SharedDirWalkRules rules;
    rules.refused = {SharedDirState::dirKey(at("temp"))};
    rules.skipped = {QStringLiteral("@eadir/")};
    rules.configDir = tmp.filePath(QStringLiteral("cfg"));

    SharedDirWalk walk = walkRecursiveDirs(set, rules);
    QCOMPARE(sorted(walk.found), (QStringList{at("new"), at("new/deep"), at("on/later")}));
    // off/listed is missing too, but nothing would add it again
    QCOMPARE(sorted(walk.gone), (QStringList{at("gone"), at("gone/sub")}));
    set = applySharedDirWalk(set, walk);
    QVERIFY(walkRecursiveDirs(set, rules).isEmpty());

    // only where something changed
    QVERIFY(QDir().mkpath(at("on/more")) && QDir().mkpath(at("new/more")));
    QCOMPARE(walkRecursiveDirs(set, rules, {at("on")}).found, QStringList{at("on/more")});
    QVERIFY(walkRecursiveDirs(set, rules, {root, tmp.path()}).isEmpty());

    // the folder itself away (an unmounted drive): nothing leaves the list
    QVERIFY(QDir().rename(root, root + QStringLiteral("-off")));
    QVERIFY(walkRecursiveDirs(set, rules).isEmpty());
    QVERIFY(QDir().rename(root + QStringLiteral("-off"), root));

    // no flag, no walk
    set.recursive.clear();
    QVERIFY(walkRecursiveDirs(set, rules).isEmpty());
}

void tst_SharedFileList::recursiveWalk_followsNoLoop()
{
#ifdef Q_OS_WIN
    QSKIP("needs symlinks");
#else
    eMule::testing::TempDir tmp;
    const QString root = QDir(tmp.path()).filePath(QStringLiteral("root"));
    const QString outside = QDir(tmp.path()).filePath(QStringLiteral("outside"));
    const QString config = QDir(tmp.path()).filePath(QStringLiteral("cfg"));
    QVERIFY(QDir().mkpath(root + QStringLiteral("/a")) && QDir().mkpath(outside + QStringLiteral("/sub"))
            && QDir().mkpath(config));
    QVERIFY(QFile::link(root, root + QStringLiteral("/a/up")));
    QVERIFY(QFile::link(tmp.path(), root + QStringLiteral("/a/top")));
    QVERIFY(QFile::link(root + QStringLiteral("/a"), root + QStringLiteral("/twin")));
    QVERIFY(QFile::link(config, root + QStringLiteral("/secrets")));
    QVERIFY(QFile::link(outside, root + QStringLiteral("/link")));
    const SharedDirWalkRules rules{{}, {}, config};
    const QStringList expected{root + QStringLiteral("/a"), root + QStringLiteral("/link"),
                               root + QStringLiteral("/link/sub")};
    const SharedDirSet set{{root}, {root}, {}};
    QCOMPARE(sorted(walkRecursiveDirs(set, rules).found), expected);
    QCOMPARE(sorted(walkRecursiveDirs(set, rules, {root}).found), expected);
#endif
}

// New folders below a recursive one join by themselves, watched; an unshared one stays out
void tst_SharedFileList::recursiveShare_newSubfolderJoins()
{
    ShareEnv env;
    const auto reset = qScopeGuard([] { thePrefs.setSharedDirSet({}); });
    // a file written a moment ago would wait to settle: dated back
    const auto writeOld = [](const QString& dir, const QString& name, const QByteArray& data) {
        const QString path = writeFile(dir, name, data);
        QFile file(path);
        if (file.open(QIODevice::ReadWrite))
            file.setFileTime(QDateTime::currentDateTime().addSecs(-3600), QFileDevice::FileModificationTime);
        return path;
    };
    const QString off = writeFile(env.shareDir + QStringLiteral("/off"), QStringLiteral("o.bin"), QByteArray(810, 'o'));
    const QString offDir = QFileInfo(off).absolutePath();
    thePrefs.editSharedDirs({{env.shareDir}, QStringList{env.shareDir, offDir}, {env.shareDir}, {}});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    shared.setWatchingEnabled(true);
    RESCAN(shared, reload());
    QTRY_VERIFY(!shared.diskJobsPending());
    QCOMPARE(thePrefs.sharedDirs(), QStringList{env.shareDir});

    // through the watcher alone, nested
    const QString deep = writeOld(env.shareDir + QStringLiteral("/Album/CD1"), QStringLiteral("t.mp3"), QByteArray(820, 't'));
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, deep), 10000);
    QVERIFY(thePrefs.sharedDirs().contains(QFileInfo(deep).absolutePath()));
    // and below one that joined itself
    const QString later = writeOld(env.shareDir + QStringLiteral("/Album/CD2"), QStringLiteral("u.mp3"), QByteArray(830, 'u'));
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, later), 10000);
    QVERIFY(!sharedAt(shared, off));

    // renamed: the old entries go, the files follow
    QVERIFY(QDir().rename(env.shareDir + QStringLiteral("/Album"), env.shareDir + QStringLiteral("/Renamed")));
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, env.shareDir + QStringLiteral("/Renamed/CD1/t.mp3")), 10000);
    QTRY_VERIFY(!sharedAt(shared, deep));
    QTRY_COMPARE(thePrefs.sharedDirs().size(), 4);
    QVERIFY(!thePrefs.sharedDirs().contains(env.shareDir + QStringLiteral("/Album")));
    QVERIFY(!sharedAt(shared, off));
}

void tst_SharedFileList::recursiveShare_isStored()
{
    eMule::testing::TempDir tmp;
    const QString file = tmp.filePath(QStringLiteral("preferences.yml"));
    const SharedDirSet set{{QStringLiteral("/r"), QStringLiteral("/r/a")}, {QStringLiteral("/r")}, {QStringLiteral("/r/b")}};
    Preferences saved;
    saved.load(file);
    saved.setSharedDirSet(set);
    QVERIFY(saved.saveTo(file));
    Preferences loaded;
    QVERIFY(loaded.load(file));
    QCOMPARE(loaded.sharedDirSet(), set);
    Preferences mirror;
    mirror.updateFromCbor(saved.toIpcMap());
    QCOMPARE(mirror.sharedDirsRecursive(), set.recursive);
}

// usenetDownloadDir: a share root like incoming, subfolders too; can't be unshared
void tst_SharedFileList::usenetDownloadDir_sharedLikeIncoming()
{
    ShareEnv env;
    eMule::testing::TempDir unTmp;   // outside the config dir (env.tmp), which is refused
    const QString unDir = unTmp.filePath(QStringLiteral("usenet"));
    const QString oldUn = thePrefs.usenetDownloadDir();
    const auto restore = qScopeGuard([&] { thePrefs.setUsenetDownloadDir(oldUn); });
    QVERIFY(QDir().mkpath(unDir));
    thePrefs.setUsenetDownloadDir(unDir);
    QCOMPARE(thePrefs.usenetDownloadDir(), unDir);
    const QString flat = writeFile(unDir, QStringLiteral("u.bin"), QByteArray(790, 'u'));
    const QString deep = writeFile(unDir + QStringLiteral("/Release"), QStringLiteral("v.bin"), QByteArray(800, 'v'));

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, flat) && sharedAt(shared, deep), 10000);
    QVERIFY(shared.shouldBeShared(unDir, {}, true));   // must-be-shared root
}

// #124: a torrent's files are not hashed while BitTorrent writes them; once done the
// folder is scanned again, and a file written again goes at once
void tst_SharedFileList::stillWriting_keepsATorrentOutUntilDone()
{
    ShareEnv env;
    const QString incoming = thePrefs.incomingDir();
    const QString file = writeFile(incoming + QStringLiteral("/Some Torrent"), QStringLiteral("a.bin"), QByteArray(900, 'b'));
    const QString other = writeFile(incoming, QStringLiteral("other.bin"), QByteArray(910, 'c'));

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    bool writing = true;
    shared.setStillWriting([&](const QString& p) { return writing && p.contains(QStringLiteral("Some Torrent")); });
    RESCAN(shared, reload());
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, other), 10000);
    QVERIFY(!sharedAt(shared, file));
    QVERIFY(!shared.addFileInSharedLocation(file));

    writing = false;
    RESCAN(shared, rescanDirectory(QFileInfo(file).absolutePath()));
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, file), 10000);

    writing = true;   // e.g. a skipped file picked again
    shared.dropNeverShared();
    QVERIFY(!sharedAt(shared, file));
    QVERIFY(sharedAt(shared, other));
    shared.setStillWriting({});
}

// #122: a torrent blocked after the scan queued its files (resume data loads after
// the share scan): they leave the hash queue, an in-flight hash is no known file
void tst_SharedFileList::stillWriting_blockedAfterScanIsNotHashed()
{
    ShareEnv env;
    const QString incoming = thePrefs.incomingDir();
    QStringList files;
    for (int i = 0; i < 40; ++i)
        files << writeFile(incoming + QStringLiteral("/Late Torrent"), QStringLiteral("f%1.bin").arg(i),
                           QByteArray(1000 + i, char('a' + i % 26)));
    const QString other = writeFile(incoming, QStringLiteral("other.bin"), QByteArray(990, 'z'));

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    bool writing = false;
    shared.setStillWriting([&](const QString& p) { return writing && p.contains(QStringLiteral("Late Torrent")); });
    RESCAN(shared, reload());   // queues all of them
    writing = true;    // the torrent shows up
    shared.dropNeverShared();

    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, other), 10000);
    QTest::qWait(1000);   // a hash already on a worker comes back
    for (const QString& f : std::as_const(files)) {
        QVERIFY2(!sharedAt(shared, f), qPrintable(f));
        QVERIFY2(!knownFiles.findKnownFileByPath(f), qPrintable(f));
    }

    writing = false;   // done: shared once its folder is scanned again
    RESCAN(shared, rescanDirectory(QFileInfo(files.first()).absolutePath()));
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, files.first()) && sharedAt(shared, files.last()), 20000);
    shared.setStillWriting({});
}

// a finished ed3k set member / hoster package / Usenet job in incoming/<folder>/: shared by
// the tree; outside any shared location as a single shared file (MFC shares downloads)
void tst_SharedFileList::completedDownload_sharedInAnIncomingSubfolderEitherWay()
{
    ShareEnv env;
    const QString incoming = thePrefs.incomingDir();
    const QString inTree = writeFile(incoming + QStringLiteral("/Some Set"), QStringLiteral("a.bin"), QByteArray(920, 'a'));
    const QString single = writeFile(env.tmp.filePath(QStringLiteral("elsewhere/CD1")), QStringLiteral("b.bin"), QByteArray(930, 'b'));
    const QString top = writeFile(incoming, QStringLiteral("c.bin"), QByteArray(940, 'c'));

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    QVERIFY(shared.addFileInSharedLocation(inTree));
    QVERIFY(shared.shareCompletedFile(inTree));
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, inTree), 10000);

    QVERIFY(!shared.addFileInSharedLocation(single));
    QVERIFY(shared.shareCompletedFile(single));
    QVERIFY(shared.shareCompletedFile(top));
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, single) && sharedAt(shared, top), 10000);
    // a single shared file: it stays after a reload
    RESCAN(shared, reload());
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, single), 10000);
}

void tst_SharedFileList::reload_doesNotHashAFileTwice()
{
    ShareEnv env;
    for (int i = 0; i < 40; ++i)
        QVERIFY(!env.put(QStringLiteral("file %1.bin").arg(i), QByteArray(2000 + i, char('a' + i % 20))).isEmpty());

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    QSignalSpy added(&shared, &SharedFileList::fileAdded);
    RESCAN(shared, reload());
    // while the first ones are on the worker or done, and the rest still wait
    for (int i = 0; i < 5; ++i) {
        QTest::qWait(1);
        shared.reload();
    }
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 40, 20000);
    QTest::qWait(200);
    QCOMPARE(added.count(), 40);
    QCOMPARE(shared.getHashingCount(), 0);
}

void tst_SharedFileList::hashFailure_isRetriedThenRememberedUntilTheFileChanges()
{
#ifdef Q_OS_WIN
    QSKIP("needs POSIX permissions to make a file unreadable");
#else
    ShareEnv env;
    const QString locked = env.put(QStringLiteral("locked.bin"), QByteArray(400, 'l'));
    QVERIFY(QFile::setPermissions(locked, QFileDevice::Permissions{}));
    if (QFile(locked).open(QIODevice::ReadOnly))
        QSKIP("running as a user who can read anything");

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    shared.m_hashRetrySecs = {0, 0, 0};
    const QString key = SharedFileList::pathKey(locked);

    RESCAN(shared, reload());
    QTRY_VERIFY_WITH_TIMEOUT(shared.m_hashFailures.contains(key), 5000);
    // three more tries, each started by the tick
    for (int i = 0; i < 200 && !shared.m_hashFailures.value(key).givenUp; ++i) {
        shared.process();
        QTest::qWait(20);
    }
    QVERIFY(shared.m_hashFailures.value(key).givenUp);
    QCOMPARE(shared.m_hashFailures.value(key).attempts, 3);

    // remembered: neither the tick nor a reload queues it again
    shared.process();
    RESCAN(shared, reload());
    QCOMPARE(shared.getHashingCount(), 0);
    QCOMPARE(shared.getCount(), 0);

    // readable, and changed: hashed
    QVERIFY(QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
    QVERIFY(!env.put(QStringLiteral("locked.bin"), QByteArray(450, 'l')).isEmpty());
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
    QVERIFY(!shared.m_hashFailures.contains(key));
#endif
}

void tst_SharedFileList::hashing_aFileChangedSinceTheScanIsNotAFailure()
{
    ShareEnv env;
    const QString path = env.put(QStringLiteral("moving.bin"), QByteArray(500, 'm'));
    const QFileInfo fi(path);

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    const QString key = SharedFileList::pathKey(path);
    {
        // As if the scan had seen it 100 bytes shorter.
        QMutexLocker locker(&shared.m_hashMutex);
        shared.queueForHash({fi.absolutePath(), fi.fileName(), {}, key, 400,
                             static_cast<time_t>(fi.lastModified().toSecsSinceEpoch()),
                             shared.volumeKeyFor(fi.absolutePath())});
        shared.hashNextFile();
    }
    QCOMPARE(shared.getHashingCount(), 1);
    QTRY_COMPARE_WITH_TIMEOUT(shared.getHashingCount(), 0, 5000);

    QCOMPARE(shared.getCount(), 0);
    QVERIFY2(!shared.m_hashFailures.contains(key), "a file that moved on is not a failed one");
    QVERIFY(shared.m_settleDirs.contains(fi.absolutePath()));

    // The next look at the directory takes it as it is now.
    RESCAN(shared, rescanDirectory(fi.absolutePath()));
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
}

void tst_SharedFileList::hashFailure_givenUpSurvivesARestart()
{
    ShareEnv env;
    const QString bad = env.put(QStringLiteral("bad.bin"), QByteArray(400, 'b'));
    const QString storePath = env.tmp.filePath(QStringLiteral("hashfailures.dat"));
    const QString key = SharedFileList::pathKey(bad);
    const QFileInfo fi(bad);

    KnownFileList knownFiles;
    {
        SharedFileList shared(&knownFiles);
        shared.setHashFailureStorePath(storePath);
        // Given up on, as after the retry ladder.
        auto& failure = shared.m_hashFailures[key];
        failure.entry = {fi.absolutePath(), fi.fileName(), {}, key};
        failure.size = static_cast<uint64>(fi.size());
        failure.mtime = static_cast<time_t>(fi.lastModified().toSecsSinceEpoch());
        failure.attempts = 3;
        failure.givenUp = true;
        // One still on the ladder is not worth keeping.
        auto& retrying = shared.m_hashFailures[QStringLiteral("/elsewhere/x.bin")];
        retrying.entry = {QStringLiteral("/elsewhere"), QStringLiteral("x.bin"), {},
                          QStringLiteral("/elsewhere/x.bin")};
        retrying.retryAt = std::time(nullptr) + 3600;
    }   // saved on the way out
    QCOMPARE(HashFailureFile::read(storePath).size(), size_t{1});

    {
        SharedFileList shared(&knownFiles);
        shared.setHashFailureStorePath(storePath);
        QVERIFY(shared.m_hashFailures.value(key).givenUp);
        RESCAN(shared, reload());
        QCOMPARE(shared.getHashingCount(), 0);     // left alone
        QTest::qWait(100);
        QCOMPARE(shared.getCount(), 0);

        // Changed: worth another look.
        QVERIFY(!env.put(QStringLiteral("bad.bin"), QByteArray(450, 'b')).isEmpty());
        RESCAN(shared, reload());
        QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
        QVERIFY(!shared.m_hashFailures.contains(key));
    }
    QCOMPARE(HashFailureFile::read(storePath).size(), size_t{0});
}

void tst_SharedFileList::hashFailure_networkVolumeWaitsInsteadOfGivingUp()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    shared.m_volumeKeyFn = [](const QString&) { return QStringLiteral("net"); };
    shared.m_volumeHoldSecs = {100, 200, 300, 400, 500};
    const QString dir = QStringLiteral("/nowhere");
    const QString name = QStringLiteral("a.bin");
    const QString key = SharedFileList::pathKey(dir + u'/' + name);
    const QString volume = QStringLiteral("net");

    // the file as if on the worker; the queue emptied so nothing reaches a real worker
    const auto failOnWorker = [&](bool volumeAway) {
        {
            QMutexLocker locker(&shared.m_hashMutex);
            for (auto& [worker, queue] : shared.m_waitingForHash) {
                queue.clear();
                shared.m_hashTally[worker].waiting = 0;
            }
            shared.m_hashing.insert(key, {nullptr, UnknownFileEntry{dir, name, {}, key, 400, 1, volume}});
        }
        shared.onHashingFailed(dir, name, shared.m_generation, 400, 1, volumeAway);
    };
    const auto hold = [&] { return shared.m_volumeHolds.value(volume); };

    // dropped out: held, the file waits in the queue, nothing counts against it
    const time_t start = std::time(nullptr);
    failOnWorker(true);
    QCOMPARE(shared.pausedHashVolumes(), 1);
    QCOMPARE(shared.waitingForHashCount(), size_t{1});
    QCOMPARE(shared.m_hashFailures.value(key).attempts, 0);
    QVERIFY(!shared.m_hashFailures.value(key).givenUp);
    QVERIFY(hold().resumeAt >= start + 100);
    // one more in flight when the hold began: no second step
    failOnWorker(true);
    QCOMPARE(hold().strikes, 1);

    // back after the wait, but still failing: a longer wait
    shared.m_volumeHolds[volume].resumeAt = 1;
    {
        QMutexLocker locker(&shared.m_hashMutex);
        for (auto& [worker, queue] : shared.m_waitingForHash)
            queue.clear();
    }
    shared.stepDeferredScans();
    QCOMPARE(shared.pausedHashVolumes(), 0);
    failOnWorker(true);
    QCOMPARE(hold().strikes, 2);
    QVERIFY(hold().resumeAt >= start + 200);
    QCOMPARE(shared.m_hashFailures.value(key).attempts, 0);

    // another file read OK there: now a failure is this file's own
    shared.m_volumeHolds.remove(volume);
    failOnWorker(true);
    QCOMPARE(shared.pausedHashVolumes(), 0);
    QCOMPARE(shared.m_hashFailures.value(key).attempts, 1);

    // the Retry Failed button
    shared.m_hashFailures[key].givenUp = true;
    QCOMPARE(shared.failedHashCount(), 1);
    QCOMPARE(shared.retryFailedHashes(), 1);
    QCOMPARE(shared.failedHashCount(), 0);
    QCOMPARE(shared.m_hashFailures.value(key).attempts, 0);
    QVERIFY(shared.m_hashFailures.value(key).queued);
}

void tst_SharedFileList::hashOrder_coldStartTakesTheSmallFilesFirst()
{
    const auto entry = [](const char* name, uint64 size, const char* volume = "/") {
        const QString file = QString::fromLatin1(name);
        return UnknownFileEntry{QStringLiteral("/s"), file, {}, QStringLiteral("/s/") + file,
                                size, 1, QString::fromLatin1(volume)};
    };
    const auto names = [](const std::vector<UnknownFileEntry>& entries) {
        QStringList out;
        for (const UnknownFileEntry& e : entries)
            out << e.filename;
        return out.join(u' ');
    };
    const uint64 mib = 1024 * 1024;

    // A share with a history: path order within a volume, nothing else.
    std::vector<UnknownFileEntry> entries{entry("c", 5), entry("a", 900), entry("b", 1, "/vol2"),
                                          entry("d", 3)};
    SharedFileList::orderForHashing(entries, false);
    QCOMPARE(names(entries), QStringLiteral("a c d b"));

    // Nothing hashed yet: smallest first, across volumes.
    SharedFileList::orderForHashing(entries, true);
    QCOMPARE(names(entries), QStringLiteral("b d c a"));

    // The early group stops at 256 MiB; what is left keeps path order.
    std::vector<UnknownFileEntry> big{entry("z-small", 1 * mib), entry("a-huge", 400 * mib),
                                      entry("m-mid", 200 * mib), entry("b-large", 100 * mib)};
    SharedFileList::orderForHashing(big, true);
    QCOMPARE(names(big), QStringLiteral("z-small b-large a-huge m-mid"));

    // ... and at 200 files.
    std::vector<UnknownFileEntry> many;
    for (int i = 0; i < 260; ++i)
        many.push_back(entry(qPrintable(QStringLiteral("f%1").arg(i, 3, 10, QLatin1Char('0'))),
                             static_cast<uint64>(1000 - i)));
    SharedFileList::orderForHashing(many, true);
    QCOMPARE(many.front().filename, QStringLiteral("f259"));      // the smallest
    QCOMPARE(many[199].filename, QStringLiteral("f060"));
    QCOMPARE(many[200].filename, QStringLiteral("f000"));         // then by path
}

// Two files on one disk only slow each other down; two disks can work at once.
void tst_SharedFileList::hashing_volumesRunSideBySideOneVolumeInSequence()
{
    eMule::testing::TempDir tmp;
    const QString dirA = tmp.filePath(QStringLiteral("diskA"));
    const QString dirB = tmp.filePath(QStringLiteral("diskB"));
    for (int i = 0; i < 3; ++i) {
        QVERIFY(!writeFile(dirA, QStringLiteral("a%1.bin").arg(i), QByteArray(600 + i, 'a')).isEmpty());
        QVERIFY(!writeFile(dirB, QStringLiteral("b%1.bin").arg(i), QByteArray(700 + i, 'b')).isEmpty());
    }
    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({dirA, dirB});

    {
        KnownFileList knownFiles;
        SharedFileList shared(&knownFiles);
        shared.m_volumeKeyFn = [](const QString& dir) { return QFileInfo(dir).fileName(); };
        RESCAN(shared, reload());   // dispatches before any worker result is delivered

        // Each worker is handed its whole volume ahead: small files need no round trip
        QCOMPARE(shared.m_hashWorkers.size(), size_t{2});
        QCOMPARE(shared.m_hashing.size(), 6);
        QSet<QString> volumes;
        QSet<HashingThread*> workers;
        for (const auto& h : std::as_const(shared.m_hashing)) {
            volumes.insert(h.entry.volume);
            workers.insert(h.worker);
        }
        QCOMPARE(volumes.size(), 2);
        QCOMPARE(workers.size(), 2);
        QCOMPARE(shared.getHashingCount(), 6);
        QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 6, 10000);
        QCOMPARE(shared.getHashingCount(), 0);
    }

    // Everything on one volume: one worker, which reads them one after the other.
    {
        KnownFileList knownFiles;
        SharedFileList shared(&knownFiles);
        shared.m_volumeKeyFn = [](const QString&) { return QStringLiteral("one"); };
        RESCAN(shared, reload());
        QCOMPARE(shared.m_hashWorkers.size(), size_t{1});
        QCOMPARE(shared.m_hashing.size(), 6);
        QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 6, 10000);
    }
}

// A disk queued behind a big one is topped up from its own files: a walk over every
// file of the other disks per hashed file kept the core too busy for IPC (#67).
void tst_SharedFileList::hashing_laterVolumeDoesNotWalkEarlierQueue()
{
    eMule::testing::TempDir tmp;
    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    constexpr int bigCount = 100000;
    constexpr int smallCount = 2000;

    QMutexLocker locker(&shared.m_hashMutex);
    const auto queue = [&](const QString& volume, int count) {
        for (int i = 0; i < count; ++i) {
            const QString name = QStringLiteral("%1-%2.bin").arg(volume).arg(i);
            // missing on disk: the worker fails them quickly, never delivered here
            shared.queueForHash({tmp.filePath(volume), name, {}, volume + u'/' + name,
                                 100, 0, volume});
        }
    };
    queue(QStringLiteral("big"), bigCount);
    queue(QStringLiteral("small"), smallCount);
    HashingThread* smallWorker = shared.workerFor(QStringLiteral("small"));
    // getHashingCount() takes the mutex held here
    const auto pending = [&shared] {
        return static_cast<int>(shared.waitingForHashCount()) + static_cast<int>(shared.m_hashing.size());
    };
    shared.hashNextFile();
    QCOMPARE(pending(), bigCount + smallCount);

    // The small disk's files finish one by one, each topping its worker up again
    QElapsedTimer timer;
    timer.start();
    for (int done = 0; done < smallCount; ++done) {
        QString finished;
        for (auto it = shared.m_hashing.cbegin(); it != shared.m_hashing.cend(); ++it) {
            if (it->worker == smallWorker) {
                finished = it.key();
                break;
            }
        }
        QVERIFY(!finished.isEmpty());
        static_cast<void>(shared.takeHashing(finished));
        shared.hashNextFile();
    }
    // a walk of the big queue per file took minutes here
    QVERIFY2(timer.elapsed() < 5000, qPrintable(QString::number(timer.elapsed())));
    QCOMPARE(pending(), bigCount);
}

// Small files go to the worker in a batch, big ones only up to kMaxBytesPerWorker:
// a reload can still take back the rest.
void tst_SharedFileList::hashing_bigFilesAreNotHandedOutAhead()
{
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("big"));
    QDir().mkpath(dir);
    constexpr qint64 size = 40ll * 1024 * 1024;   // two of them pass the cap
    for (int i = 0; i < 3; ++i) {
        QFile f(QDir(dir).filePath(QStringLiteral("big%1.bin").arg(i)));
        QVERIFY(f.open(QIODevice::WriteOnly));
        QVERIFY(f.resize(size));   // sparse: quick to write
        f.write(QByteArray(1, static_cast<char>(i)));   // unique content
    }
    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(dir);
    thePrefs.setSharedDirs({});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QCOMPARE(shared.m_hashing.size(), 2);
    QCOMPARE(shared.getHashingCount(), 3);
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 3, 60000);
}

// Waiting, read and dropped work: done + left is the run; a new run starts at 0.
void tst_SharedFileList::hashProgress_countsTheRunByBytes()
{
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("share"));
    for (int i = 0; i < 4; ++i)
        QVERIFY(!writeFile(dir, QStringLiteral("f%1.bin").arg(i), QByteArray(1000, char('a' + i))).isEmpty());
    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(dir);
    thePrefs.setSharedDirs({});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    QCOMPARE(shared.hashProgress().percent(), 100);   // nothing to do

    RESCAN(shared, reload());
    HashProgress p = shared.hashProgress();
    QCOMPARE(p.files, 4);
    QCOMPARE(p.disks.size(), size_t{1});
    // bytesRead() of the worker may move some of it to done already
    QCOMPARE(p.disks[0].done + p.disks[0].left, 4 * hashWork(1000));

    QTRY_COMPARE_WITH_TIMEOUT(shared.getHashingCount(), 0, 10000);
    p = shared.hashProgress();
    QCOMPARE(p.disks[0].done, 4 * hashWork(1000));
    QCOMPARE(p.disks[0].left, uint64{0});
    QCOMPARE(p.percent(), 100);

    // a new run: done starts again; a file dropped unread is not done
    {
        QMutexLocker locker(&shared.m_hashMutex);
        shared.queueForHash({dir, QStringLiteral("gone.bin"), {}, SharedFileList::pathKey(dir + QStringLiteral("/gone.bin")),
                             500, 0, QStringLiteral("x")});
    }
    p = shared.hashProgress();
    QCOMPARE(p.files, 1);
    QCOMPARE(p.percent(), 0);
    {
        QMutexLocker locker(&shared.m_hashMutex);
        shared.hashNextFile();
    }
    QTRY_COMPARE_WITH_TIMEOUT(shared.getHashingCount(), 0, 10000);
    for (const HashProgress::Disk& d : shared.hashProgress().disks) {
        QCOMPARE(d.done, uint64{0});
        QCOMPARE(d.left, uint64{0});
    }
}

void tst_SharedFileList::hashProgress_fullRehashCounts()
{
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("share"));
    for (int i = 0; i < 3; ++i)
        QVERIFY(!writeFile(dir, QStringLiteral("r%1.bin").arg(i), QByteArray(700, char('a' + i))).isEmpty());
    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(dir);
    thePrefs.setSharedDirs({});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 3, 10000);

    QCOMPARE(shared.rehashAllFiles(), 3);
    const HashProgress p = shared.hashProgress();
    QCOMPARE(p.files, 3);
    uint64 all = 0;
    for (const HashProgress::Disk& d : p.disks)
        all += d.done + d.left;
    QCOMPARE(all, 3 * hashWork(700));
    QTRY_VERIFY_WITH_TIMEOUT(!shared.isRehashingAllFiles(), 10000);
    for (const HashProgress::Disk& d : shared.hashProgress().disks)
        QCOMPARE(d.left, uint64{0});
}

void tst_SharedFileList::hashEta_slowestDiskDecides()
{
    const int fast = 0;
    const int slow = 0;
    HashEtaEstimator eta;
    const auto at = [&](qint64 ms, uint64 fastDone, uint64 fastLeft, uint64 slowDone, uint64 slowLeft) {
        HashProgress p;
        p.files = 2;
        p.disks = {{&fast, fastDone, fastLeft}, {&slow, slowDone, slowLeft}};
        eta.sample(p, ms);
        return eta.secondsLeft();
    };
    QCOMPARE(at(0, 0, 1000, 0, 1000), -1);               // no speed yet
    QCOMPARE(at(1000, 100, 900, 10, 990), -1);           // too short to tell
    QCOMPARE(at(10000, 1000, 0, 100, 900), 90);          // fast disk done, slow: 10/s
    QCOMPARE(at(20000, 1000, 0, 300, 700), 46);          // 15/s over the window
    // stalled for the whole window: not known
    for (qint64 ms = 21000; ms <= 81000; ms += 1000)
        static_cast<void>(at(ms, 1000, 0, 300, 700));
    QCOMPARE(eta.secondsLeft(), -1);
    // a new run forgets the old speed; the end is 0
    QCOMPARE(at(82000, 0, 100, 0, 100), -1);
    eta.sample({}, 83000);
    QCOMPARE(eta.secondsLeft(), 0);
}

// A name Windows would not allow stays as it is in the record. Changed to '-', it
// never matched the disk again and was hashed at every reload and start (#46).
void tst_SharedFileList::reload_nameWithWindowsReservedCharsIsNotRehashed()
{
#ifdef Q_OS_WIN
    QSKIP("such names cannot exist on Windows");
#else
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("share"));
    const QString name = QStringLiteral("what: \"really\"?.bin");
    QVERIFY(!writeFile(dir, name, QByteArray(900, 'r')).isEmpty());
    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(dir);
    thePrefs.setSharedDirs({});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
    QTRY_COMPARE_WITH_TIMEOUT(shared.getHashingCount(), 0, 10000);
    KnownFile* file = nullptr;
    shared.forEachFile([&](KnownFile* f) { file = f; });
    QVERIFY(file);
    QCOMPARE(file->fileName(), name);

    RESCAN(shared, reload());
    QCOMPARE(shared.getHashingCount(), 0);
    QCOMPARE(shared.getCount(), 1);
#endif
}

// eD2K disabled: a new file is hashed for ed3k alone (no MD4/AICH), shared under its root's
// head and kept in known_ed3k.met; on again, its eD2K hash takes the record's place
void tst_SharedFileList::reload_eD2kDisabledListsNewFilesForEd3kAlone()
{
    // a stand-in root: SHA-256 of the bytes, asked for ed3k-only files alone
    class RootHash final : public SideHash {
    public:
        void update(std::span<const std::byte> data) override
        {
            m_hash.addData(QByteArrayView(reinterpret_cast<const char*>(data.data()), qsizetype(data.size())));
        }
        void finish(const QByteArray&, const QString&, quint64, qint64) override {}
        QByteArray root() override { return m_hash.result(); }
    private:
        QCryptographicHash m_hash{QCryptographicHash::Sha256};
    };
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("share"));
    QVERIFY(!writeFile(dir, QStringLiteral("known.bin"), QByteArray(900, 'k')).isEmpty());
    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(dir);
    thePrefs.setSharedDirs({});
    thePrefs.setDisableEd2k(false);

    KnownFileList knownFiles;
    QVERIFY(knownFiles.init(tmp.path()));
    SharedFileList shared(&knownFiles);
    shared.setSideHasher([](const QString&, quint64, bool rootWanted) -> std::unique_ptr<SideHash> {
        return rootWanted ? std::make_unique<RootHash>() : nullptr;
    });
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
    QTRY_COMPARE_WITH_TIMEOUT(shared.getHashingCount(), 0, 10000);

    thePrefs.setDisableEd2k(true);
    const QByteArray freshData(700, 'f');
    const QString fresh = writeFile(dir, QStringLiteral("fresh.bin"), freshData);
    QVERIFY(!fresh.isEmpty());
    QVERIFY(!writeFile(dir, QStringLiteral("empty.bin"), {}).isEmpty());   // ed3k shares none
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 2, 10000);
    QTRY_COMPARE_WITH_TIMEOUT(shared.getHashingCount(), 0, 10000);
    const QByteArray root = QCryptographicHash::hash(freshData, QCryptographicHash::Sha256);
    KnownFile* only = shared.getFileByID(reinterpret_cast<const uint8*>(root.constData()));
    QVERIFY(only);
    QVERIFY(only->isEd3kOnly());
    QCOMPARE(only->ed3kOnlyRoot(), root);
    QVERIFY(only->getED2kLink().isEmpty());
    QVERIFY(!only->fileIdentifier().hasAICHHash());
    only->setUpPriority(kPrHigh, false);
    only->setAutoUpPriority(false);
    // a second scan keeps it, nothing read again
    RESCAN(shared, reload());
    QCOMPARE(shared.getHashingCount(), 0);
    QCOMPARE(shared.getFileByID(reinterpret_cast<const uint8*>(root.constData())), only);

    // kept apart from known.met
    knownFiles.save();
    eMule::BackgroundFileWriter::instance().flush();   // saves are queued
    QVERIFY(QFileInfo::exists(tmp.filePath(QStringLiteral("known_ed3k.met"))));
    {
        KnownFileList again;
        QVERIFY(again.init(tmp.path()));
        KnownFile* loaded = again.findKnownFileByID(reinterpret_cast<const uint8*>(root.constData()));
        QVERIFY(loaded);
        QVERIFY(loaded->isEd3kOnly());
        QCOMPARE(loaded->ed3kOnlyRoot(), root);
        QVERIFY(again.findKnownFile(QStringLiteral("fresh.bin"), loaded->utcFileDate(), 700) == loaded);
    }

    QVERIFY(QFile::remove(dir + QStringLiteral("/empty.bin")));
    thePrefs.setDisableEd2k(false);
    RESCAN(shared, reload());
    QTRY_VERIFY_WITH_TIMEOUT(!shared.getFileByID(reinterpret_cast<const uint8*>(root.constData())), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(shared.getHashingCount(), 0, 10000);
    QCOMPARE(shared.getCount(), 2);
    KnownFile* ed2k = nullptr;
    shared.forEachFile([&](KnownFile* f) {
        if (f->fileName() == QLatin1String("fresh.bin"))
            ed2k = f;
    });
    QVERIFY(ed2k);
    QVERIFY(!ed2k->isEd3kOnly());
    QVERIFY(!ed2k->getED2kLink().isEmpty());
    QCOMPARE(ed2k->upPriority(), uint8(kPrHigh));   // the user's settings follow
    knownFiles.save();
    eMule::BackgroundFileWriter::instance().flush();
    QVERIFY(!QFileInfo::exists(tmp.filePath(QStringLiteral("known_ed3k.met"))));
}

// The watcher reports both directories of a move in one batch; seen one at a time
// the file was unshared in the first rescan and re-added in the second.
void tst_SharedFileList::moveBetweenSharedDirs_keepsTheFileAndHashesNothing_data()
{
    // Which directories the watcher reports, in which order: 'a' is where the file
    // was, 'b' where it went. The two ends often arrive apart.
    QTest::addColumn<QStringList>("reports");
    QTest::newRow("both at once") << QStringList{QStringLiteral("a+b")};
    QTest::newRow("old home only") << QStringList{QStringLiteral("a")};
    QTest::newRow("old home first") << QStringList{QStringLiteral("a"), QStringLiteral("b")};
    QTest::newRow("new home first") << QStringList{QStringLiteral("b"), QStringLiteral("a")};
}

void tst_SharedFileList::moveBetweenSharedDirs_keepsTheFileAndHashesNothing()
{
    QFETCH(QStringList, reports);

    eMule::testing::TempDir tmp;
    const QString dirA = tmp.filePath(QStringLiteral("a"));
    const QString dirB = tmp.filePath(QStringLiteral("b"));
    QDir().mkpath(dirB);
    const QString before = writeFile(dirA, QStringLiteral("travels.bin"), QByteArray(900, 't'));
    QVERIFY(!writeFile(dirA, QStringLiteral("stays.bin"), QByteArray(700, 's')).isEmpty());
    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({dirA, dirB});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 2, 10000);
    KnownFile* const file = sharedAt(shared, before);
    QVERIFY(file);

    const QString after = QDir(dirB).filePath(QStringLiteral("travels.bin"));
    QVERIFY(QFile::rename(before, after));

    QSignalSpy removed(&shared, &SharedFileList::fileRemoved);
    QSignalSpy added(&shared, &SharedFileList::fileAdded);
    QSignalSpy relocated(&shared, &SharedFileList::fileRelocated);
    for (const QString& report : reports) {
        if (report == QLatin1String("a+b"))
            shared.rescanDirectories({dirA, dirB});
        else
            shared.rescanDirectories({report == QLatin1String("a") ? dirA : dirB});
    }
    QTRY_VERIFY(!shared.diskJobsPending());   // the move probe runs off-thread

    QCOMPARE(removed.count(), 0);
    QCOMPARE(added.count(), 0);
    QCOMPARE(relocated.count(), 1);
    QCOMPARE(sharedAt(shared, after), file);
    QCOMPARE(shared.getCount(), 2);
    QCOMPARE(shared.getHashingCount(), 0);
}

void tst_SharedFileList::singleSharedFile_itsDirectoryIsWatchedAndRescanned()
{
    ShareEnv env;
    const QString outside = env.tmp.filePath(QStringLiteral("elsewhere"));
    const QString single = writeFile(outside, QStringLiteral("lonely.bin"), QByteArray(600, 'l'));
    QVERIFY(!writeFile(outside, QStringLiteral("neighbour.bin"), QByteArray(650, 'n')).isEmpty());

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    shared.setWatchingEnabled(true);
    shared.m_settleSecs = 0;
    QVERIFY(!shared.watcher()->roots().contains(outside));

    QVERIFY(shared.addSingleSharedFile(single));
    QVERIFY2(shared.watcher()->roots().contains(outside),
             "the directory of a file shared by itself is watched");
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
    KnownFile* const first = sharedAt(shared, single);
    QVERIFY(first);
    const QByteArray firstHash(reinterpret_cast<const char*>(first->fileHash()), 16);

    // Rewritten in place: what the watcher's report leads to. Only that file is
    // looked at — its neighbour is not shared and stays out.
    QVERIFY(!writeFile(outside, QStringLiteral("lonely.bin"), QByteArray(640, 'L')).isEmpty());
    RESCAN(shared, rescanDirectories({outside}));
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, single) != nullptr
                                 && QByteArray(reinterpret_cast<const char*>(
                                        sharedAt(shared, single)->fileHash()), 16) != firstHash,
                             10000);
    QCOMPARE(shared.getCount(), 1);

    QVERIFY(shared.excludeFile(single));
    QVERIFY(!shared.watcher()->roots().contains(outside));
}

// A library hashed by an older build is read again once the start delay is over;
// a freshly hashed file is not.
void tst_SharedFileList::staleMediaStamp_isBroughtUpToDateInTheBackground()
{
    ShareEnv env;
    env.put(QStringLiteral("one.bin"), QByteArray(600, '1'));
    env.put(QStringLiteral("two.bin"), QByteArray(700, '2'));

    KnownFileList knownFiles;
    {
        SharedFileList shared(&knownFiles);
        RESCAN(shared, reload());
        QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 2, 10000);
        QVERIFY2(shared.m_upgrade->isIdle(), "just hashed: already up to date");

        // As loaded from an older known.met.
        int stale = 0;
        shared.forEachFile([&](KnownFile* f) {
            f->setUpgradeVersion(0);
            ++stale;
        });
        QCOMPARE(stale, 2);
    }

    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QCOMPARE(shared.getCount(), 2);
    QCOMPARE(shared.m_upgrade->left(), 2);
    const qint64 wait = shared.m_upgrade->m_startAt.remainingTime();
    QVERIFY2(wait > 4 * 60'000 && wait <= 15 * 60'000, qPrintable(QString::number(wait)));
    shared.process();
    QCOMPARE(shared.m_upgrade->left(), 2);   // too early
    shared.m_upgrade->m_startAt.setRemainingTime(0);
    // read on the drive's thread, applied on the main thread
    shared.process();
    QTRY_VERIFY_WITH_TIMEOUT(shared.m_upgrade->isIdle(), 10000);
    shared.forEachFile([](KnownFile* f) { QVERIFY(!f->needsUpgrade()); });

    // nothing in it for the steps it missed: stamped at once, not read
    shared.forEachFile([&](KnownFile* f) {
        f->setUpgradeVersion(3);
        shared.m_upgrade->add(*f);
        QVERIFY(!f->needsUpgrade());
    });
    QVERIFY(shared.m_upgrade->isIdle());

    // switched off: keeps its old stamp
    thePrefs.setUpgradeSharedFiles(false);
    const auto on = qScopeGuard([] { thePrefs.setUpgradeSharedFiles(true); });
    shared.forEachFile([&](KnownFile* f) {
        f->setUpgradeVersion(0);
        shared.m_upgrade->add(*f);
        QVERIFY(f->needsUpgrade());
    });
    QVERIFY(shared.m_upgrade->isIdle());
}

void tst_SharedFileList::freshFile_isHeldBackWhileWatching()
{
    ShareEnv env;
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    shared.m_settleSecs = 5;

    const QString fresh = env.put(QStringLiteral("fresh.bin"), QByteArray(300, 'f'));
    const QString old = env.put(QStringLiteral("old.bin"), QByteArray(310, 'o'));
    {
        QFile f(old);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.setFileTime(QDateTime::currentDateTime().addSecs(-3600), QFileDevice::FileModificationTime));
    }

    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
    QVERIFY(sharedAt(shared, old));
    QVERIFY2(shared.m_settleDirs.contains(env.shareDir), "the directory is looked at again later");

    // the later look, once the file has been quiet long enough
    {
        QFile f(fresh);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.setFileTime(QDateTime::currentDateTime().addSecs(-60), QFileDevice::FileModificationTime));
    }
    shared.m_settleDirs[env.shareDir] = 0;
    shared.process();
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 2, 10000);
    QVERIFY(shared.m_settleDirs.isEmpty());
}

void tst_SharedFileList::watching_picksUpACopiedInFileWithoutAReload()
{
    ShareEnv env;
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    shared.setWatchingEnabled(true);
    shared.m_settleSecs = 0;
    QVERIFY(shared.watcher());
    shared.watcher()->setTimings(100, 1000, 200);
    QCOMPARE(shared.watcher()->roots().size(), 2);   // incoming + share
    QTRY_VERIFY(!shared.watcher()->watchesPending());   // watches set up off-thread

    const QString path = env.put(QStringLiteral("dropped in.bin"), QByteArray(1234, 'd'));
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 15000);
    QVERIFY(sharedAt(shared, path));

    QVERIFY(QFile::remove(path));
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 0, 15000);

    // a directory that stops being shared stops being watched
    thePrefs.setSharedDirs({});
    RESCAN(shared, reload());
    QCOMPARE(shared.watcher()->roots().size(), 1);
}

// A share the OS cannot watch (NAS) is listed by the watcher's poll; a file that
// turns up there gets shared without a reload (#84).
void tst_SharedFileList::watching_aNetworkShareIsSharedFromThePoll()
{
    ShareEnv env;
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    shared.setPollMinutes(5);
    shared.setWatchingEnabled(true);
    shared.m_settleSecs = 0;
    const QString share = env.shareDir;
    shared.watcher()->setRemoteCheck([share](const QString& dir) { return dir == share; });
    shared.watcher()->setTimings(100, 1000, 150);
    // roots asked before the remote check was in place: ask again
    shared.watcher()->setRoots({});
    RESCAN(shared, reload());
    QTRY_VERIFY(!shared.watcher()->watchesPending());
    QVERIFY(shared.watcher()->polledRoots().contains(share));

    const QString path = env.put(QStringLiteral("on the nas.bin"), QByteArray(2345, 'n'));
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 15000);
    QVERIFY(sharedAt(shared, path));
}

// What the watcher listed off-thread stands in for the disk once, while fresh.
void tst_SharedFileList::rescan_takesTheWatcherListingInsteadOfTheDisk()
{
    ShareEnv env;
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QCOMPARE(shared.getCount(), 0);

    env.put(QStringLiteral("listed.bin"), QByteArray(700, 'l'));
    const auto listing = SharedFileList::scanDirectory(env.shareDir);
    QCOMPARE(listing.size(), 1);
    env.put(QStringLiteral("after the listing.bin"), QByteArray(800, 'a'));

    shared.m_prelisted.insert(SharedFileList::pathKey(env.shareDir),
                              {listing, QDateTime::currentMSecsSinceEpoch()});
    RESCAN(shared, rescanDirectory(env.shareDir));
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
    QTest::qWait(300);
    QCOMPARE(shared.getCount(), 1);   // the later file was not looked for
    QVERIFY(shared.m_prelisted.isEmpty());

    // taken once: the next rescan reads the disk
    RESCAN(shared, rescanDirectory(env.shareDir));
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 2, 10000);

    // a stale listing is not used
    env.put(QStringLiteral("third.bin"), QByteArray(900, 't'));
    shared.m_prelisted.insert(SharedFileList::pathKey(env.shareDir),
                              {listing, QDateTime::currentMSecsSinceEpoch() - 120'000});
    RESCAN(shared, rescanDirectory(env.shareDir));
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 3, 10000);
}

// #84: the tree walk runs on its own thread; a rescan uses the last walk and does
// not wait for a new one. Subfolders join when it is back.
void tst_SharedFileList::incomingTree_isWalkedOffTheCoreThread()
{
    ShareEnv env;
    const QString incoming = thePrefs.incomingDir();
    const QString deep = writeFile(incoming + QStringLiteral("/Job/CD1"), QStringLiteral("a.bin"), QByteArray(610, 'a'));
    const QString top = writeFile(incoming, QStringLiteral("b.bin"), QByteArray(620, 'b'));

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    shared.reload();
    QVERIFY2(shared.diskJobsPending(), "listing handed to the disk thread");
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, deep) && sharedAt(shared, top), 10000);
    QTRY_VERIFY(!shared.treeWalkPending());
    QVERIFY(shared.shareRoots().contains(QFileInfo(deep).absolutePath()));

    // a walk that hangs (a NAS): rescans still answer from the last walk
    const QString later = writeFile(incoming + QStringLiteral("/Later"), QStringLiteral("c.bin"), QByteArray(630, 'c'));
    shared.diskWorker()->run({}, [] {
        QThread::msleep(1500);
        return ShareDiskApply{};
    });
    QElapsedTimer timer;
    timer.start();
    shared.rescanDirectory(incoming);   // the walk it asks for waits behind the slow one
    shared.reload();
    QVERIFY2(timer.elapsed() < 1000, "rescan waited for the tree walk");
    QVERIFY(sharedAt(shared, deep));   // from the last walk
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, later), 15000);
    QTRY_VERIFY(!shared.treeWalkPending());
}

// #84: a file gone from a scanned folder is looked for in the other roots on the
// disk thread; a rescan does not wait for that, and nothing changes until it is back.
void tst_SharedFileList::moveProbe_runsOffTheCoreThread()
{
    eMule::testing::TempDir tmp;
    const QString dirA = tmp.filePath(QStringLiteral("a"));
    const QString dirB = tmp.filePath(QStringLiteral("b"));
    QDir().mkpath(dirB);
    const QString before = writeFile(dirA, QStringLiteral("travels.bin"), QByteArray(900, 't'));
    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({dirA, dirB});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
    QTRY_VERIFY(!shared.diskJobsPending());
    KnownFile* const file = sharedAt(shared, before);
    QVERIFY(file);
    const QString after = QDir(dirB).filePath(QStringLiteral("travels.bin"));
    QVERIFY(QFile::rename(before, after));

    // a share that hangs: the probe waits behind it
    shared.diskWorker()->run({}, [] {
        QThread::msleep(1500);
        return ShareDiskApply{};
    });
    QSignalSpy removed(&shared, &SharedFileList::fileRemoved);
    QElapsedTimer timer;
    timer.start();
    shared.rescanDirectories({dirA});
    QVERIFY2(timer.elapsed() < 1000, "rescan waited for the move probe");
    QCOMPARE(sharedAt(shared, before), file);   // untouched until the probe is back
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, after) == file, 10000);
    QCOMPARE(removed.count(), 0);
}

// #84: files shared one by one are stat'ed on the disk thread; a rescan uses the
// last stats, and one not stat'ed yet is left as it is.
void tst_SharedFileList::singleSharedFiles_areStatedOffTheCoreThread()
{
    ShareEnv env;
    const QString outside = env.tmp.filePath(QStringLiteral("elsewhere"));
    const QString single = writeFile(outside, QStringLiteral("lonely.bin"), QByteArray(600, 'l'));

    KnownFileList knownFiles;
    {
        SharedFileList shared(&knownFiles);
        QVERIFY(shared.addSingleSharedFile(single));
        QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(shared.getHashingCount(), 0, 10000);
        shared.reload();
        QCOMPARE(shared.getCount(), 1);   // not stat'ed yet: kept
        QTRY_VERIFY(!shared.diskJobsPending());
        QVERIFY(sharedAt(shared, single));
    }

    // a fresh start reads sharedfiles.dat: the file joins once its stat is back
    SharedFileList shared(&knownFiles);
    shared.reload();
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, single) != nullptr, 10000);

    // a stat that hangs does not hold up the rescan; the file leaves once it is back
    QVERIFY(QFile::remove(single));
    shared.diskWorker()->run({}, [] {
        QThread::msleep(1500);
        return ShareDiskApply{};
    });
    QElapsedTimer timer;
    timer.start();
    shared.rescanDirectories({outside});
    QVERIFY2(timer.elapsed() < 1000, "rescan waited for the stat");
    QVERIFY(sharedAt(shared, single));   // last stat said it is there
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, single) == nullptr, 10000);
}

// one string per folder, not one per file (50,000 files in 107 folders)
void tst_SharedFileList::filesOfAFolder_holdItsPathOnce()
{
    ShareEnv env;
    const QString outside = env.tmp.filePath(QStringLiteral("elsewhere"));
    const QStringList singles{writeFile(outside, QStringLiteral("a.bin"), QByteArray(600, 'a')),
                              writeFile(outside, QStringLiteral("b.bin"), QByteArray(601, 'b'))};
    KnownFileList knownFiles;
    const auto check = [&](SharedFileList& shared) {
        QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 2, 10000);
        KnownFile* a = sharedAt(shared, singles[0]);
        KnownFile* b = sharedAt(shared, singles[1]);
        QVERIFY(a && b);
        QCOMPARE(a->path(), QFileInfo(singles[0]).absolutePath());
        QCOMPARE(a->path().constData(), b->path().constData());
    };
    {
        SharedFileList shared(&knownFiles);   // hashed
        QCOMPARE(shared.addSingleSharedFiles(singles), QStringList{});
        check(shared);
        QTRY_VERIFY(!shared.diskJobsPending());
    }
    SharedFileList shared(&knownFiles);   // known, from sharedfiles.dat
    shared.reload();
    check(shared);
}

// #84: a torrent folder released by BtShareGuard: the folders below come from the
// last tree walk, not from a walk on the core thread.
void tst_SharedFileList::rescanTrees_coversTheFoldersBelow()
{
    ShareEnv env;
    const QString incoming = thePrefs.incomingDir();
    const QString deep = writeFile(incoming + QStringLiteral("/Album/CD1"), QStringLiteral("01.bin"), QByteArray(640, 'd'));

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    bool blocked = true;
    shared.setNeverShared([&](const QString& p) { return blocked && p.contains(QStringLiteral("/Album/")); });
    RESCAN(shared, reload());
    QTRY_VERIFY(!shared.diskJobsPending());
    QVERIFY(!sharedAt(shared, deep));
    QVERIFY(shared.shareRoots().contains(QFileInfo(deep).absolutePath()));

    blocked = false;
    shared.rescanTrees({incoming + QStringLiteral("/Album")});
    QTRY_VERIFY_WITH_TIMEOUT(sharedAt(shared, deep) != nullptr, 10000);
}

// MFC Reload() (srchybrid/SharedFileList.cpp:784-796). The map is emptied wholesale, so
// without this the keyword refs of everything that was shared stay behind for good.
void tst_SharedFileList::reload_dropsKeywordsOfFilesNoLongerShared()
{
    eMule::testing::TempDir tmp;
    const QString shareDir = tmp.filePath(QStringLiteral("share"));
    QVERIFY(!writeFile(shareDir, QStringLiteral("staying.bin"), QByteArray(512, 's')).isEmpty());

    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({shareDir});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    auto makeKnown = [&](const QString& name, uint8 pattern, bool onDisk) {
        auto* known = new KnownFile();
        uint8 hash[16];
        std::memset(hash, pattern, 16);
        known->setFileHash(hash);
        known->setFileName(name);
        if (onDisk) {
            const QFileInfo fi(QDir(shareDir).filePath(name));
            known->setFileSize(static_cast<uint64>(fi.size()));
            known->setUtcFileDate(static_cast<time_t>(fi.lastModified().toSecsSinceEpoch()));
            known->setFilePath(fi.absoluteFilePath());
            known->setPath(fi.absolutePath());
        } else {
            known->setFileSize(1000);
        }
        knownFiles.safeAddKFile(known);
        return known;
    };

    makeKnown(QStringLiteral("staying.bin"), 0xC1, true);
    KnownFile* gone = makeKnown(QStringLiteral("vanished.bin"), 0xC2, false);

    RESCAN(shared, reload());
    QVERIFY(shared.safeAddKFile(gone));   // shared by hand, in no shared directory
    QCOMPARE(shared.getCount(), 2);
    const int both = shared.m_keywords.keywordCount();
    QVERIFY(both >= 2);

    RESCAN(shared, reload());                      // the rescan does not find "vanished"
    QCOMPARE(shared.getCount(), 1);
    QVERIFY2(shared.m_keywords.keywordCount() < both,
             "keywords of a file that is no longer shared must be purged");

    PublishKeyword* kw = nullptr;
    shared.m_keywords.resetNextKeyword();
    while ((kw = shared.m_keywords.getNextKeyword()) != nullptr) {
        for (const KnownFile* f : kw->fileRefs())
            QVERIFY2(f != gone, "no keyword may still reference the dropped file");
    }
}

// MFC SafeAddKFile (srchybrid/KnownFileList.cpp:276-336). Replacing a known entry deletes
// the old object, so it has to leave the shared list, its keywords and its uploaders first.
void tst_SharedFileList::knownListReplace_unhooksTheSharedOldObject()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    theApp.sharedFileList = &shared;

    uint8 hash[16];
    std::memset(hash, 0xD1, 16);
    auto make = [&](const QString& name) {
        auto* f = new KnownFile();
        f->setFileHash(hash);
        f->setFileName(name);
        f->setFileSize(4096);
        return f;
    };

    KnownFile* older = make(QStringLiteral("older name.bin"));
    older->statistic.setAllTimeTransferred(700);
    QVERIFY(knownFiles.safeAddKFile(older));
    QVERIFY(shared.safeAddKFile(older));

    UpDownClient client;
    client.setUploadFileID(older);

    KnownFile* newer = make(QStringLiteral("newer name.bin"));
    newer->statistic.setAllTimeTransferred(50);
    QVERIFY(knownFiles.safeAddKFile(newer));   // deletes `older`

    QCOMPARE(shared.getFileByID(hash), newer);
    QCOMPARE(shared.getCount(), 1);
    QVERIFY2(client.uploadFile() == nullptr, "an uploader must not keep the deleted file");
    QCOMPARE(newer->statistic.allTimeTransferred(), uint64{750});
    QCOMPARE(knownFiles.totalTransferred, uint64{750});

    shared.m_keywords.resetNextKeyword();
    while (PublishKeyword* kw = shared.m_keywords.getNextKeyword()) {
        for (const KnownFile* f : kw->fileRefs())
            QCOMPARE(f, newer);
    }

    // Adding the same object again is a no-op, not a self-delete.
    QVERIFY(knownFiles.safeAddKFile(newer));
    QCOMPARE(shared.getFileByID(hash), newer);

    theApp.sharedFileList = nullptr;
}

// MFC FileHashingFinished (srchybrid/SharedFileList.cpp:732-765): the same content at a
// second path is dropped before the known list ever sees it.
void tst_SharedFileList::hashFinished_duplicateContentKeepsTheSharedFile()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    theApp.sharedFileList = &shared;

    uint8 hash[16];
    std::memset(hash, 0xD2, 16);
    auto* first = new KnownFile();
    first->setFileHash(hash);
    first->setFileName(QStringLiteral("first.bin"));
    first->setFileSize(4096);
    QVERIFY(knownFiles.safeAddKFile(first));
    QVERIFY(shared.safeAddKFile(first));

    auto* second = new KnownFile();
    second->setFileHash(hash);
    second->setFileName(QStringLiteral("second.bin"));
    second->setFileSize(4096);
    shared.onHashingFinished(second, shared.m_generation);

    QCOMPARE(shared.getFileByID(hash), first);
    QCOMPARE(knownFiles.findKnownFileByID(hash), first);
    QCOMPARE(first->fileName(), QStringLiteral("first.bin"));   // still alive and readable

    theApp.sharedFileList = nullptr;
}

// #130: a copy of a shared file was dropped without a trace, so every rescan hashed
// it again (and stored its AICH set again). Hashed once, until it or the original changes.
void tst_SharedFileList::rescan_duplicateIsNotHashedAgain()
{
    eMule::testing::TempDir tmp;
    const QString shareDir = tmp.filePath(QStringLiteral("share"));
    const QByteArray content(3000, 'd');
    const QString pathA = writeFile(shareDir, QStringLiteral("a.bin"), content);
    const QString pathB = writeFile(shareDir, QStringLiteral("b.bin"), content);
    QVERIFY(!pathA.isEmpty() && !pathB.isEmpty());

    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({shareDir});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    theApp.sharedFileList = &shared;
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getHashingCount(), 0, 10000);
    QCOMPARE(shared.getCount(), 1);

    // Nothing changed: nothing to hash
    RESCAN(shared, reload());
    QCOMPARE(shared.getHashingCount(), 0);

    // After a restart neither: duplicates.dat remembers the copy
    {
        const QString store = tmp.filePath(QStringLiteral("duplicates.dat"));
        SharedFileList first(&knownFiles);
        first.setDuplicateStorePath(store);
        theApp.sharedFileList = &first;
        RESCAN(first, reload());
        QTRY_COMPARE_WITH_TIMEOUT(first.getHashingCount(), 0, 10000);
        QCOMPARE(first.getCount(), 1);
    }   // saved on destruction
    {
        SharedFileList second(&knownFiles);
        second.setDuplicateStorePath(tmp.filePath(QStringLiteral("duplicates.dat")));
        theApp.sharedFileList = &second;
        RESCAN(second, reload());
        QCOMPARE(second.getHashingCount(), 0);
        QCOMPARE(second.getCount(), 1);
    }
    theApp.sharedFileList = &shared;

    // The original leaves: the copy takes its place
    KnownFile* kept = nullptr;
    shared.forEachFile([&](KnownFile* f) { kept = f; });
    QVERIFY(kept);
    const QString keptPath = kept->filePath();
    QVERIFY(QFile::remove(keptPath));
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 1, 10000);
    KnownFile* now = nullptr;
    shared.forEachFile([&](KnownFile* f) { now = f; });
    QVERIFY(now);
    QVERIFY(QFileInfo(now->filePath()) != QFileInfo(keptPath));

    theApp.sharedFileList = nullptr;
}

namespace {

bool setDate(const QString& path, const QDateTime& date)
{
    QFile f(path);
    return f.open(QIODevice::ReadWrite) && f.setFileTime(date, QFileDevice::FileModificationTime);
}

/// One file shared, a copy of it known as such: a/orig.bin and b/<copyName>
struct CopyEnv {
    eMule::testing::TempDir tmp;
    QString dirA = tmp.filePath(QStringLiteral("a"));
    QString dirB = tmp.filePath(QStringLiteral("b"));
    QString orig;
    QString copy;
    KnownFileList knownFiles;
    SharedFileList shared{&knownFiles};

    bool init(const QDateTime& copyDate)
    {
        thePrefs.setConfigDir(tmp.path());
        thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
        theApp.sharedFileList = &shared;
        const QByteArray content(3000, 'd');
        orig = writeFile(dirA, QStringLiteral("orig.bin"), content);
        if (!setDate(orig, QDateTime::fromSecsSinceEpoch(1'700'000'000)))
            return false;
        thePrefs.setSharedDirs({dirA});
        if (!scan() || shared.getCount() != 1)
            return false;
        copy = writeFile(dirB, QStringLiteral("copy.bin"), content);
        if (!setDate(copy, copyDate))
            return false;
        thePrefs.setSharedDirs({dirA, dirB});
        return scan() && shared.getCount() == 1 && sharedAt(shared, orig);
    }
    ~CopyEnv() { theApp.sharedFileList = nullptr; }

    /// Rescanned and everything hashed
    bool scan()
    {
        return rescan() && QTest::qWaitFor([this] { return shared.getHashingCount() == 0; }, 10000);
    }
    bool rescan()
    {
        QSignalSpy scanned(&shared, &SharedFileList::scanned);
        shared.reload();
        return !scanned.isEmpty() || scanned.wait(10000);
    }
};

} // namespace

// #372: a copy has no known.met record of its own; moved, it was hashed again.
void tst_SharedFileList::movedCopy_isNotHashedAgain_data()
{
    QTest::addColumn<QString>("to");
    QTest::newRow("other folder") << QStringLiteral("a/copy.bin");
    QTest::newRow("renamed") << QStringLiteral("b/new name.bin");
}

void tst_SharedFileList::movedCopy_isNotHashedAgain()
{
    QFETCH(QString, to);
    CopyEnv env;
    QVERIFY(env.init(QDateTime::fromSecsSinceEpoch(1'700'005'000)));

    QVERIFY(QFile::rename(env.copy, env.tmp.filePath(to)));
    QVERIFY(env.rescan());
    QCOMPARE(env.shared.getHashingCount(), 0);
    QCOMPARE(env.shared.getCount(), 1);
    QVERIFY(sharedAt(env.shared, env.orig));
}

// #372: a folder unshared, and the copies of its files elsewhere were hashed again.
void tst_SharedFileList::copyTakesOverTheRecordOfItsUnsharedOriginal()
{
    CopyEnv env;
    QVERIFY(env.init(QDateTime::fromSecsSinceEpoch(1'700'005'000)));
    KnownFile* const file = sharedAt(env.shared, env.orig);

    thePrefs.setSharedDirs({env.dirB});
    QVERIFY(env.rescan());
    QCOMPARE(env.shared.getHashingCount(), 0);
    QCOMPARE(sharedAt(env.shared, env.copy), file);
    QCOMPARE(file->fileName(), QStringLiteral("copy.bin"));
    QCOMPARE(file->utcFileDate(), time_t{1'700'005'000});

    // Another full scan, then the original is shared again: now it is the copy
    QVERIFY(env.rescan());
    thePrefs.setSharedDirs({env.dirA, env.dirB});
    QVERIFY(env.rescan());
    QCOMPARE(env.shared.getHashingCount(), 0);
    QCOMPARE(env.shared.getCount(), 1);
    QCOMPARE(sharedAt(env.shared, env.copy), file);

    // A copy changed since is hashed, never taken for the original
    QVERIFY(setDate(env.orig, QDateTime::fromSecsSinceEpoch(1'700'009'000)));
    thePrefs.setSharedDirs({env.dirA});
    QVERIFY(env.rescan());
    QCOMPARE(env.shared.getHashingCount(), 1);
    QTRY_COMPARE_WITH_TIMEOUT(env.shared.getCount(), 1, 10000);
}

// Same date too (hard link, cp -p): the copy must not hide the original's rename.
void tst_SharedFileList::renamedOriginalWithACopyBesideItIsNotHashedAgain()
{
    CopyEnv env;
    QVERIFY(env.init(QDateTime::fromSecsSinceEpoch(1'700'000'000)));
    KnownFile* const file = sharedAt(env.shared, env.orig);

    const QString after = env.dirA + QStringLiteral("/after.bin");
    QVERIFY(QFile::rename(env.orig, after));
    QVERIFY(env.rescan());
    QCOMPARE(env.shared.getHashingCount(), 0);
    QCOMPARE(sharedAt(env.shared, after), file);
}

// ---------------------------------------------------------------------------
// OP_OFFERFILES selection
// ---------------------------------------------------------------------------

void tst_SharedFileList::offer_capIsTheServersSoftFilesLimit()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    // More than any cap under test, so the cap is always what limits the result.
    for (int i = 0; i < 210; ++i) {
        auto* f = new KnownFile();
        uint8 hash[16];
        std::memset(hash, 0, 16);
        hash[0] = static_cast<uint8>(i & 0xFF);
        hash[1] = static_cast<uint8>(i >> 8);
        f->setFileHash(hash);
        f->setFileName(QStringLiteral("f%1.bin").arg(i));
        f->setFileSize(1000);
        knownFiles.safeAddKFile(f);
        QVERIFY(shared.safeAddKFile(f));
    }
    QCOMPARE(shared.getCount(), 210);

    const auto unpublishAll = [&] {
        shared.forEachFile([](KnownFile* f) { f->setPublishedED2K(false); });
    };

    Server srv(0x01020304u, 4661);

    // A server that says nothing gets our own ceiling.
    srv.setSoftFiles(0);
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&srv).size()), 200);

    // A lower limit is honoured...
    unpublishAll();
    srv.setSoftFiles(50);
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&srv).size()), 50);

    // ...but it may not raise ours (srchybrid/SharedFileList.cpp:832-834).
    unpublishAll();
    srv.setSoftFiles(5000);
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&srv).size()), 200);

    // No server at all behaves like "unknown".
    unpublishAll();
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(nullptr).size()), 200);
}

// OFFERFILES v1 (#185): a packet is at most min(batch_max, hard - 1, 200) files, and
// only files new to the connection spend the soft budget.
namespace {
void addNumberedFiles(KnownFileList& knownFiles, SharedFileList& shared, int count)
{
    for (int i = 0; i < count; ++i) {
        auto* f = new KnownFile();
        uint8 hash[16];
        std::memset(hash, 0, 16);
        hash[0] = static_cast<uint8>(i & 0xFF);
        hash[1] = static_cast<uint8>(i >> 8);
        hash[2] = 0x5A;
        f->setFileHash(hash);
        f->setFileName(QStringLiteral("v1-%1.bin").arg(i));
        f->setFileSize(1000);
        knownFiles.safeAddKFile(f);
        shared.safeAddKFile(f);
    }
}
} // namespace

void tst_SharedFileList::offer_v1BatchHardAndSoftBudget()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    addNumberedFiles(knownFiles, shared, 300);
    QCOMPARE(shared.getCount(), 300);

    Server srv(0x01020304u, 4661);
    srv.setOfferFilesV1({/*soft*/ 250, /*hard*/ 20000, /*batch*/ 100, /*interval*/ 500});

    // batch 100, then 100, then the 50 the soft budget has left, then nothing.
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&srv).size()), 100);
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&srv).size()), 100);
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&srv).size()), 50);
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&srv).size()), 0);

    // Our own cap of 200 holds whatever the batch, and so does the hard limit minus one,
    // tightened by a later UDP status reply.
    shared.unpublishAllED2K();
    Server big(0x01020305u, 4661);
    big.setOfferFilesV1({10000, 20000, 1000, 500});
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&big).size()), 200);
    shared.unpublishAllED2K();
    big.setHardFiles(31);
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&big).size()), 30);
}

void tst_SharedFileList::offer_v1ReofferUsesNoBudget()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    addNumberedFiles(knownFiles, shared, 20);

    Server srv(0x01020304u, 4661);
    srv.setOfferFilesV1({/*soft*/ 10, 20000, /*batch*/ 10, 500});
    const auto first = shared.takeFilesToOffer(&srv);
    QCOMPARE(static_cast<int>(first.size()), 10);
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&srv).size()), 0);   // budget spent

    // A file offered on this connection comes back (renamed, completed): it is offered
    // again, and no new file gets in with it.
    first.front()->setPublishedED2K(false);
    const auto again = shared.takeFilesToOffer(&srv);
    QCOMPARE(static_cast<int>(again.size()), 1);
    QCOMPARE(again.front(), first.front());
}

void tst_SharedFileList::offer_v1IntervalHasAFloor()
{
    Server legacy(0x01020304u, 4661);
    QCOMPARE(SharedFileList::offerIntervalMs(&legacy), uint64{60000});
    QCOMPARE(SharedFileList::offerIntervalMs(nullptr), uint64{60000});

    Server fast(0x01020305u, 4661);
    fast.setOfferFilesV1({10000, 20000, 200, 100});
    QCOMPARE(SharedFileList::offerIntervalMs(&fast), uint64{500});   // never under 500 ms

    Server slow(0x01020306u, 4661);
    slow.setOfferFilesV1({10000, 20000, 200, 2000});
    QCOMPARE(SharedFileList::offerIntervalMs(&slow), uint64{2000});
}

void tst_SharedFileList::offer_newFilesAreGathered()
{
    Server fast(0x01020305u, 4661);
    fast.setOfferFilesV1({10000, 20000, /*batch*/ 10, 500});
    QCOMPARE(SharedFileList::offerSpacingMs(&fast, true), uint64{500});      // more waits: its pace
    QCOMPARE(SharedFileList::offerSpacingMs(&fast, false), uint64{30000});   // one packet for 30 s
    QCOMPARE(SharedFileList::offerSpacingMs(nullptr, false), uint64{60000});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    addNumberedFiles(knownFiles, shared, 15);
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&fast).size()), 10);
    QVERIFY(shared.m_lastOfferFull);
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&fast).size()), 5);
    QVERIFY(!shared.m_lastOfferFull);
}

void tst_SharedFileList::offer_skipsLargeFilesForServersThatCannotIndexThem()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    // OLD_MAX_EMULE_FILE_SIZE is 4290048000; anything above it is a "large" file.
    KnownFile* small = makeFile(knownFiles, 0xC1, QStringLiteral("small.bin"), 1000);
    KnownFile* large = makeFile(knownFiles, 0xC2, QStringLiteral("large.bin"), 5000000000ULL);
    QVERIFY(shared.safeAddKFile(small));
    QVERIFY(shared.safeAddKFile(large));
    QVERIFY2(large->isLargeFile(), "the fixture must actually be a large file");

    Server plain(0x01020304u, 4661);
    auto offered = shared.takeFilesToOffer(&plain);
    QCOMPARE(static_cast<int>(offered.size()), 1);
    QCOMPARE(offered.front(), small);
    QVERIFY2(!large->publishedED2K(),
             "a skipped file must not be marked published, or it never gets offered");

    // Same list, a server that advertises large-file support: both go.
    shared.forEachFile([](KnownFile* f) { f->setPublishedED2K(false); });
    Server big(0x01020305u, 4661);
    big.setTCPFlags(SrvTcpFlag::LargeFiles);
    QVERIFY(big.supportsLargeFilesTCP());
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&big).size()), 2);
}

// Archives and CD images are published as "Pro", and a server that takes integer types
// gets one. MFC SharedFileList.cpp:967-985.
void tst_SharedFileList::offer_usesThePublishedFileType()
{
    KnownFileList knownFiles;
    KnownFile* archive = makeFile(knownFiles, 0xD1, QStringLiteral("pack.zip"));
    KnownFile* video = makeFile(knownFiles, 0xD2, QStringLiteral("clip.avi"));
    KnownFile* coll = makeFile(knownFiles, 0xD3, QStringLiteral("set.emulecollection"));

    auto typeTag = [](const std::vector<Tag>& tags) -> const Tag* {
        for (const Tag& t : tags)
            if (t.nameId() == FT_FILETYPE)
                return &t;
        return nullptr;
    };

    Server plain(0x01020304u, 4661);
    QCOMPARE(typeTag(SharedFileList::offeredTags(*archive, &plain))->strValue(), QStringLiteral("Pro"));
    QCOMPARE(typeTag(SharedFileList::offeredTags(*video, &plain))->strValue(), QStringLiteral("Video"));

    Server typed(0x01020305u, 4661);
    typed.setTCPFlags(SrvTcpFlag::TypeTagInteger);
    const auto archiveTags = SharedFileList::offeredTags(*archive, &typed);
    QVERIFY(typeTag(archiveTags)->isInt());
    QCOMPARE(typeTag(archiveTags)->intValue(), uint32{4});   // Program
    QCOMPARE(typeTag(SharedFileList::offeredTags(*video, &typed))->intValue(), uint32{2});
    // No integer exists for a collection: it stays a string.
    QCOMPARE(typeTag(SharedFileList::offeredTags(*coll, &typed))->strValue(),
             QStringLiteral("EmuleCollection"));
}

// Length, bitrate and codec go to the server; without them no server can match the media
// constraints of a search. MFC SharedFileList.cpp:997-1056.
void tst_SharedFileList::offer_carriesTheMediaTagsServersCanSearch()
{
    KnownFileList knownFiles;
    KnownFile* file = makeFile(knownFiles, 0xC4, QStringLiteral("song.mp3"));
    file->addTagUnique(Tag(FT_MEDIA_LENGTH, uint32{3725}));
    file->addTagUnique(Tag(FT_MEDIA_BITRATE, uint32{192}));
    file->addTagUnique(Tag(FT_MEDIA_CODEC, QStringLiteral("mp3")));
    file->addTagUnique(Tag(FT_MEDIA_ARTIST, QStringLiteral("Somebody")));

    const auto find = [](const std::vector<Tag>& tags, uint8 id, const char* name) -> const Tag* {
        for (const Tag& t : tags) {
            if ((id != 0 && t.nameId() == id) || (name && t.name() == name))
                return &t;
        }
        return nullptr;
    };

    Server modern(0x01020304u, 4661);
    modern.setTCPFlags(SrvTcpFlag::NewTags | SrvTcpFlag::Compression);

    // No version, no media tags.
    QVERIFY(find(SharedFileList::offeredTags(*file, &modern), FT_MEDIA_LENGTH, nullptr) == nullptr);

    file->setMetaDataVer(1);
    const auto numeric = SharedFileList::offeredTags(*file, &modern);
    QVERIFY(find(numeric, FT_MEDIA_LENGTH, nullptr) != nullptr);
    QCOMPARE(find(numeric, FT_MEDIA_LENGTH, nullptr)->intValue(), uint32{3725});
    QCOMPARE(find(numeric, FT_MEDIA_BITRATE, nullptr)->intValue(), uint32{192});
    QCOMPARE(find(numeric, FT_MEDIA_CODEC, nullptr)->strValue(), QStringLiteral("mp3"));
    QVERIFY(find(numeric, FT_MEDIA_ARTIST, nullptr) == nullptr);   // clients only

    // An old server: names as text, the length as h:mm:ss.
    Server old(0x01020305u, 4661);
    const auto named = SharedFileList::offeredTags(*file, &old);
    QVERIFY(find(named, FT_MEDIA_LENGTH, nullptr) == nullptr);
    QCOMPARE(find(named, 0, FT_ED2K_MEDIA_LENGTH)->strValue(), QStringLiteral("1:02:05"));
    QCOMPARE(find(named, 0, FT_ED2K_MEDIA_BITRATE)->intValue(), uint32{192});
    QCOMPARE(find(named, 0, FT_ED2K_MEDIA_CODEC)->strValue(), QStringLiteral("mp3"));
}

void tst_SharedFileList::offer_marksPublishedSoTheNextPassIsEmpty()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    KnownFile* file = makeFile(knownFiles, 0xC3, QStringLiteral("once.bin"));
    QVERIFY(shared.safeAddKFile(file));

    Server srv(0x01020304u, 4661);
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&srv).size()), 1);
    QVERIFY(file->publishedED2K());

    // The offer is incremental: nothing changed, so there is nothing to send again.
    QVERIFY(shared.takeFilesToOffer(&srv).empty());

    // Reconnecting to a server clears the flags — and must re-arm the republish, or
    // the whole share is marked unpublished and then never offered.
    shared.clearED2KPublishFlags();
    QVERIFY(!file->publishedED2K());
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&srv).size()), 1);
}

void tst_SharedFileList::offer_knownFileSharedAgainArmsThePublisher()
{
    // Shared by hand and already hashed: nothing else would wake an idle publisher
    eMule::testing::TempDir tmp;
    const QString path = writeFile(tmp.path(), QStringLiteral("again.bin"), "again");
    const QFileInfo fi(path);

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    KnownFile* file = makeFile(knownFiles, 0xC5, fi.fileName(), static_cast<uint64>(fi.size()));
    file->setUtcFileDate(static_cast<time_t>(fi.lastModified().toSecsSinceEpoch()));
    shared.m_republishED2K = false;

    shared.addStattedSingleFile(path, {fi.absolutePath(), fi.fileName(), {}, static_cast<uint64>(fi.size()),
                                       static_cast<time_t>(fi.lastModified().toSecsSinceEpoch())}, false);
    QVERIFY(shared.isFilePtrInList(file));
    QVERIFY(shared.m_republishED2K);
}

void tst_SharedFileList::republishFile_offersACompletedFileAgain()
{
    // MFC RepublishFile: a file that completed is offered again so the server
    // swaps its partial marker for the complete one.
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    KnownFile* file = makeFile(knownFiles, 0xC4, QStringLiteral("done.bin"));
    QVERIFY(shared.safeAddKFile(file));

    Server srv(0x01020304u, 4661);
    srv.setTCPFlags(SrvTcpFlag::Compression);
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&srv).size()), 1);
    QVERIFY(shared.takeFilesToOffer(&srv).empty());

    // an old server has no marker to update
    Server old(0x01020305u, 4661);
    shared.republishFile(file, &old);
    QVERIFY(file->publishedED2K());

    shared.republishFile(file, &srv);
    QVERIFY(!file->publishedED2K());
    QCOMPARE(static_cast<int>(shared.takeFilesToOffer(&srv).size()), 1);
}

// ---------------------------------------------------------------------------
// Locking
// ---------------------------------------------------------------------------

void tst_SharedFileList::concurrentIterationWhileMutating()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    std::vector<KnownFile*> files;
    for (int i = 0; i < 64; ++i) {
        auto* f = new KnownFile();
        uint8 hash[16];
        std::memset(hash, 0, 16);
        hash[0] = static_cast<uint8>(i);
        hash[1] = 0xD1;
        f->setFileHash(hash);
        f->setFileName(QStringLiteral("c%1.bin").arg(i));
        f->setFileSize(1000);
        knownFiles.safeAddKFile(f);
        files.push_back(f);
    }

    // A reader on another thread, as AICHSyncThread is: it walks the map through
    // forEachFile() and also asks for the hashing count, which used to be guarded by a
    // *different* mutex than the map — so the two could run against each other.
    std::atomic<bool> stop{false};
    std::atomic<int> reads{0};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            int seen = 0;
            shared.forEachFile([&](KnownFile* f) {
                if (f && !f->fileName().isEmpty())
                    ++seen;
            });
            (void)shared.getHashingCount();
            (void)shared.getCount();
            reads.fetch_add(seen, std::memory_order_relaxed);
        }
    });

    for (int pass = 0; pass < 20; ++pass) {
        for (KnownFile* f : files)
            shared.safeAddKFile(f);
        for (KnownFile* f : files)
            shared.removeFile(f);
    }

    stop.store(true, std::memory_order_relaxed);
    reader.join();

    QCOMPARE(shared.getCount(), 0);
    QVERIFY2(reads.load() >= 0, "the reader must have run to completion without deadlocking");
}

void tst_SharedFileList::reloadDoesNotDeadlockAgainstTheScan()
{
    eMule::testing::TempDir tmp;
    const QString shareDir = tmp.filePath(QStringLiteral("share"));
    for (int i = 0; i < 8; ++i)
        QVERIFY(!writeFile(shareDir, QStringLiteral("r%1.bin").arg(i), QByteArray(64, 'x')).isEmpty());

    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({shareDir});

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    // reload() used to hold a lock across the whole scan. Now the scan feeds files back
    // in through safeAddKFile() -> addEntity(), which takes the map lock per file: with
    // one mutex that is a self-deadlock unless reload() releases first. Two passes,
    // because the second one also exercises the clear-then-refill path.
    shared.reload();
    shared.reload();

    // Getting here at all is the assertion; the count just confirms the scan ran.
    QVERIFY(shared.getHashingCount() >= 0);
}

// ---------------------------------------------------------------------------
// Fake-file verdicts — the sweep that keeps the IPC poll path off the disk
// ---------------------------------------------------------------------------

void tst_SharedFileList::theSweepSettlesVerdictsOffThePollPath()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    // Random padding named .wmv: not the ASF the extension promises, and not
    // anything else we can name either.
    const QByteArray junk("\xFF\xFB\x10\xC0\x0B\x0A\x07\x05\x00\x07\x07\x0A", 12);
    const QByteArray asf("\x30\x26\xB2\x75\x8E\x66\xCF\x11\xA6\xD9\x00\xAA", 12);

    auto* fake = makeFileOnDisk(knownFiles, shared, 0x21, dir.path(),
                                QStringLiteral("fake.wmv"), junk);
    auto* real = makeFileOnDisk(knownFiles, shared, 0x22, dir.path(),
                                QStringLiteral("real.wmv"), asf);

    // Nothing has looked yet, and nothing may: this is what the list payload reads.
    QVERIFY(!fake->containerCheckResolved());
    QVERIFY(!fake->containerCheckIfResolved().isSuspect());

    shared.process();

    // read on the pool, applied on this thread
    QTRY_VERIFY_WITH_TIMEOUT(fake->containerCheckResolved() && real->containerCheckResolved(), 10000);
    QVERIFY(fake->containerCheckIfResolved().isSuspect());
    QCOMPARE(fake->containerCheckIfResolved().expected, QStringLiteral("ASF"));

    // And the honest one is settled too, as not suspect — the sweep is not a
    // fake-detector, it is what makes the verdict available at all.
    QVERIFY(real->containerCheckResolved());
    QVERIFY(!real->containerCheckIfResolved().isSuspect());
}

void tst_SharedFileList::theSweepStopsAndANewFileRestartsIt()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    const QByteArray asf("\x30\x26\xB2\x75\x8E\x66\xCF\x11\xA6\xD9\x00\xAA", 12);
    auto* one = makeFileOnDisk(knownFiles, shared, 0x31, dir.path(), QStringLiteral("one.wmv"), asf);

    // First tick resolves it, the second finds nothing left and parks the sweep.
    shared.process();
    QTRY_VERIFY_WITH_TIMEOUT(one->containerCheckResolved(), 10000);
    shared.process();

    // A file joining the share afterwards must re-arm it. This is the whole of what
    // the idle flag can get wrong: park once and a file added later never gets a
    // verdict, so its mark never appears no matter how long the daemon runs.
    auto* late = makeFileOnDisk(knownFiles, shared, 0x32, dir.path(),
                                QStringLiteral("late.wmv"),
                                QByteArray("\xFF\xFB\x10\xC0\x0B\x0A\x07\x05\x00\x07\x07\x0A", 12));
    QVERIFY(!late->containerCheckResolved());
    shared.process();
    QTRY_VERIFY_WITH_TIMEOUT(late->containerCheckResolved(), 10000);
    QVERIFY(late->containerCheckIfResolved().isSuspect());
}

// The probe asks each file at most once per call and never a file past the first
// "yes" — due() marks a file as published, so asking and not publishing loses a turn.
void tst_SharedFileList::nextDueFile_isOneWalkAndRoundRobin()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    for (uint8 i = 1; i <= 5; ++i)
        shared.safeAddKFile(makeFile(knownFiles, i, QStringLiteral("f%1.bin").arg(i)));

    SharedFileList::PublishCursor cursor;
    int asked = 0;
    const auto always = [&asked](KnownFile*) { ++asked; return true; };

    // Everything due: five calls hand out five different files, one question each
    QSet<KnownFile*> seen;
    for (int i = 0; i < 5; ++i)
        seen.insert(shared.nextDueFile(cursor, always));
    QCOMPARE(seen.size(), 5);
    QCOMPARE(asked, 5);
    // ... and the sixth wraps around
    QVERIFY(seen.contains(shared.nextDueFile(cursor, always)));

    // Nothing due: every file is asked exactly once, wherever the cursor stands
    asked = 0;
    QVERIFY(!shared.nextDueFile(cursor, [&asked](KnownFile*) { ++asked; return false; }));
    QCOMPARE(asked, 5);

    // Only one file due, behind the cursor: found on the wrap, cursor stays on it
    KnownFile* only = *seen.begin();
    QCOMPARE(shared.nextDueFile(cursor, [only](KnownFile* f) { return f == only; }), only);
    const SharedFileList::PublishCursor after = cursor;
    QCOMPARE(shared.nextDueFile(cursor, [only](KnownFile* f) { return f == only; }), only);
    QVERIFY(cursor == after);

    // Cursor file left the share: the walk restarts at begin() and still asks each once
    QVERIFY(shared.removeFile(only));
    asked = 0;
    QVERIFY(!shared.nextDueFile(cursor, [&asked](KnownFile*) { ++asked; return false; }));
    QCOMPARE(asked, 4);
}

// A record with a stale tag and one with none both end with what the file says.
// MFC RebuildMetaData, srchybrid/SharedFileList.cpp:1381-1386.
void tst_SharedFileList::rebuildMetaData_rereadsSharedFilesOnly()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    // 2 s of 8 kHz mono 8-bit PCM
    QByteArray wav;
    QDataStream out(&wav, QIODevice::WriteOnly);
    out.setByteOrder(QDataStream::LittleEndian);
    const quint32 dataLen = 16000;
    out.writeRawData("RIFF", 4);
    out << quint32(36 + dataLen);
    out.writeRawData("WAVEfmt ", 8);
    out << quint32(16) << quint16(1) << quint16(1) << quint32(8000) << quint32(8000)
        << quint16(1) << quint16(8);
    out.writeRawData("data", 4);
    out << dataLen;
    wav.append(QByteArray(int(dataLen), '\x80'));

    auto* stale = makeFileOnDisk(knownFiles, shared, 0x41, dir.path(), QStringLiteral("a.wav"), wav);
    stale->addTagUnique(Tag(FT_MEDIA_LENGTH, uint32{999}));
    stale->addTagUnique(Tag(FT_MEDIA_CODEC, QStringLiteral("PCM (Old Display Name)")));
    auto* bare = makeFileOnDisk(knownFiles, shared, 0x42, dir.path(), QStringLiteral("b.wav"), wav);
    QVERIFY(!bare->hasMetaDataTags());

    QCOMPARE(shared.rebuildMetaData(), 2);
    shared.process();
    QTRY_VERIFY_WITH_TIMEOUT(!shared.isRebuildingMetaData(), 10000);

    for (KnownFile* f : {stale, bare}) {
        QCOMPARE(f->getIntTagValue(FT_MEDIA_LENGTH), uint32{2});
        QCOMPARE(f->metaDataVer(), KnownFile::kMetaDataVer);
        QVERIFY(f->getStrTagValue(FT_MEDIA_CODEC) != QStringLiteral("PCM (Old Display Name)"));
    }
}

// Rehash all files: nothing changes until the pass is done; then a file whose bytes
// changed under the same size and date is shared under its new hash, an unreadable one
// is unshared, and a record of a file that is not shared stays.
void tst_SharedFileList::rehashAllFiles_rebuildsKnownMetAtTheEnd()
{
    eMule::testing::TempDir tmp;
    const QString shareDir = tmp.filePath(QStringLiteral("share"));
    const QString keepPath = writeFile(shareDir, QStringLiteral("keep.bin"), QByteArray(4000, 'k'));
    const QString rotPath = writeFile(shareDir, QStringLiteral("rot.bin"), QByteArray(4000, 'r'));
    const QString badPath = writeFile(shareDir, QStringLiteral("bad.bin"), QByteArray(4000, 'b'));
    QVERIFY(!keepPath.isEmpty() && !rotPath.isEmpty() && !badPath.isEmpty());

    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(tmp.filePath(QStringLiteral("incoming")));
    thePrefs.setSharedDirs({shareDir});

    KnownFileList knownFiles;
    knownFiles.init(tmp.path());
    SharedFileList shared(&knownFiles);
    RESCAN(shared, reload());
    QTRY_COMPARE_WITH_TIMEOUT(shared.getCount(), 3, 10000);
    QTRY_COMPARE_WITH_TIMEOUT(shared.getHashingCount(), 0, 5000);

    const auto at = [&shared](const QString& path) { return sharedAt(shared, path); };
    KnownFile* keep = at(keepPath);
    KnownFile* rot = at(rotPath);
    QVERIFY(keep && rot && at(badPath));
    const MD4Key keepHash(keep->fileHash());
    const MD4Key rotHash(rot->fileHash());
    const MD4Key badHash(at(badPath)->fileHash());
    rot->setAutoUpPriority(false);
    rot->setUpPriority(kPrVeryHigh);
    KnownFile* history = makeFile(knownFiles, 0x77, QStringLiteral("gone.bin"));

    // Bit rot: other bytes, same size and date, which no rescan notices
    {
        const QDateTime mtime = QFileInfo(rotPath).lastModified();
        QFile f(rotPath);
        QVERIFY(f.open(QIODevice::ReadWrite));
        f.write("XYZ");
        QVERIFY(f.setFileTime(mtime, QFileDevice::FileModificationTime));
        f.close();
    }
#ifndef Q_OS_WIN
    QVERIFY(QFile::setPermissions(badPath, QFileDevice::Permissions{}));
    const auto restore = qScopeGuard([&] {
        QFile::setPermissions(badPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    });
    const bool badUnreadable = !QFile(badPath).open(QIODevice::ReadOnly);   // false as root
#else
    const bool badUnreadable = false;
#endif

    QCOMPARE(shared.rehashAllFiles(), 3);
    QCOMPARE(shared.rehashAllFiles(), -1);   // one pass at a time
    QVERIFY(shared.isRehashingAllFiles());
    QCOMPARE(at(rotPath), rot);              // the old record serves until the end
    QTRY_VERIFY_WITH_TIMEOUT(!shared.isRehashingAllFiles(), 10000);

    QCOMPARE(at(keepPath), keep);
    QVERIFY(md4equ(keep->fileHash(), keepHash.data.data()));

    KnownFile* fresh = at(rotPath);
    QVERIFY(fresh);
    QVERIFY(!md4equ(fresh->fileHash(), rotHash.data.data()));
    QCOMPARE(knownFiles.findKnownFileByID(fresh->fileHash()), fresh);
    QVERIFY(!knownFiles.findKnownFileByID(rotHash.data.data()));
    QCOMPARE(fresh->upPriority(), uint8{kPrVeryHigh});

    if (badUnreadable) {
        QVERIFY(!at(badPath));
        QVERIFY(!knownFiles.findKnownFileByID(badHash.data.data()));
    }

    QCOMPARE(knownFiles.findKnownFileByID(history->fileHash()), history);
    BackgroundFileWriter::instance().flush();   // saves are queued
    QVERIFY(QFileInfo::exists(tmp.filePath(QStringLiteral("known.met"))));
}

// One store search per KADEMLIAPUBLISHTIME, not one per tick for as long as files are due.
void tst_SharedFileList::publishDueNotes_probesAreSpacedTwoSeconds()
{
    eMule::testing::KadFixture kadFixture;
    const auto stop = qScopeGuard([] { kad::SearchManager::stopAllSearches(); });

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    std::vector<kad::UInt128> targets;
    for (uint8 i = 1; i <= 3; ++i) {
        KnownFile* f = makeFile(knownFiles, i, QStringLiteral("rated%1.bin").arg(i));
        f->setFileRating(4);
        shared.safeAddKFile(f);
        kad::UInt128 target;
        target.setValueBE(f->fileHash());
        targets.push_back(target);
    }
    const auto running = [&] {
        return std::count_if(targets.begin(), targets.end(), [](const kad::UInt128& t) {
            return kad::SearchManager::alreadySearchingFor(t);
        });
    };

    const time_t t0 = std::time(nullptr);
    shared.publishDueNotes(t0);
    QCOMPARE(running(), 1);
    shared.publishDueNotes(t0 + 1);
    QCOMPARE(running(), 1);
    shared.publishDueNotes(t0 + KADEMLIAPUBLISHTIME);
    QCOMPARE(running(), 2);
}

// One start per 2 s into 4 slots keeps under 3,000 files published; a larger share
// gets the pace it needs, up to a ceiling.
void tst_SharedFileList::sourcePublishBudget_followsTheShareSize()
{
    struct Row { int files; int starts; time_t spacing; uint32 searches; };
    const Row rows[] = {
        {0, 1, 2, 4}, {100, 1, 2, 4}, {2400, 1, 2, 4}, {2401, 1, 2, 5},
        {9000, 1, 2, 15}, {9001, 1, 1, 16}, {18000, 1, 1, 30}, {18001, 2, 1, 31},
        {36000, 2, 1, 60}, {36001, 3, 1, 61}, {44000, 3, 1, 74}, {54000, 3, 1, 90},
        {200000, 3, 1, 90},
    };
    for (const Row& row : rows) {
        const auto budget = SharedFileList::sourcePublishBudget(row.files);
        QCOMPARE(budget.startsPerProbe, row.starts);
        QCOMPARE(budget.spacingSecs, row.spacing);
        QCOMPARE(budget.maxSearches, row.searches);
    }
}

void tst_SharedFileList::publishDueSource_usesTheBudget()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
    kadFixture.kadPrefs().setLastContact();
    const auto stop = qScopeGuard([] { kad::SearchManager::stopAllSearches(); });

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    std::vector<kad::UInt128> targets;
    for (uint8 i = 1; i <= 3; ++i) {
        KnownFile* f = makeFile(knownFiles, i, QStringLiteral("src%1.bin").arg(i));
        shared.safeAddKFile(f);
        kad::UInt128 target;
        target.setValueBE(f->fileHash());
        targets.push_back(target);
    }
    const auto running = [&] {
        return std::count_if(targets.begin(), targets.end(), [](const kad::UInt128& t) {
            return kad::SearchManager::alreadySearchingFor(t);
        });
    };

    // A small share keeps the MFC pace: one start per KADEMLIAPUBLISHTIME
    const time_t t0 = std::time(nullptr);
    shared.publishDueSource(t0);
    QCOMPARE(running(), 1);
    shared.publishDueSource(t0 + 1);
    QCOMPARE(running(), 1);
    shared.publishDueSource(t0 + KADEMLIAPUBLISHTIME);
    QCOMPARE(running(), 2);
}

// MFC pace for a few thousand keyword publishes a day; more get more slots and
// probes, up to 2 starts/s and 60 slots.
void tst_SharedFileList::keywordPublishBudget_followsTheUnits()
{
    struct Row { int units; int starts; time_t spacing; uint32 searches; };
    const Row rows[] = {
        {0, 1, 2, 3}, {1000, 1, 2, 3}, {4320, 1, 2, 3}, {4321, 1, 2, 4},
        {43200, 1, 2, 30}, {43201, 1, 1, 31}, {86400, 1, 1, 60}, {86401, 2, 1, 60},
        {200000, 2, 1, 60},
    };
    for (const Row& row : rows) {
        const auto budget = SharedFileList::keywordPublishBudget(row.units);
        QCOMPARE(budget.startsPerProbe, row.starts);
        QCOMPARE(budget.spacingSecs, row.spacing);
        QCOMPARE(budget.maxSearches, row.searches);
    }
}

namespace {

/// Every keyword but @p due is published far in the future.
void onlyKeywordDue(PublishKeywordList& list, const QString& due, time_t notBefore)
{
    list.resetNextKeyword();
    while (PublishKeyword* kw = list.getNextKeyword()) {
        if (kw->keyword().compare(due, Qt::CaseInsensitive) != 0)
            kw->setNextPublishTime(notBefore);
    }
    list.resetNextKeyword();
}

} // namespace

// MFC spends a 2 s probe on every keyword, due or not, so one lap of a large list
// takes longer than the 24 h it has.
void tst_SharedFileList::publishDueKeyword_skipsNotDueKeywords()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
    kadFixture.kadPrefs().setLastContact();
    const auto stop = qScopeGuard([] { kad::SearchManager::stopAllSearches(); });

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    for (uint8 i = 1; i <= 20; ++i)
        shared.safeAddKFile(makeFile(knownFiles, i, QStringLiteral("word%1 filler%1.bin").arg(i)));
    const time_t t0 = std::time(nullptr);
    onlyKeywordDue(shared.m_keywords, QStringLiteral("word17"), t0 + HR2S(1));

    PublishKeyword* due = keywordNamed(shared.m_keywords, QStringLiteral("word17"));
    QVERIFY(due);
    shared.publishDueKeyword(t0);
    QVERIFY(kad::SearchManager::alreadySearchingFor(due->kadID()));
    QCOMPARE(due->publishedCount(), uint32{1});
    QCOMPARE(due->nextPublishTime(), t0 + KADEMLIAREPUBLISHTIMEK);

    // Nothing else due: the probe rests instead of walking every tick
    shared.publishDueKeyword(t0 + KADEMLIAPUBLISHTIME);
    QCOMPARE(shared.m_keyProbeRestUntil, t0 + KADEMLIAPUBLISHTIME + SharedFileList::kPublishProbeRestSecs);
}

// A keyword of more than 150 files publishes one batch per 24 h / batches, the next
// 150 files each time, so all of them stay on the storing nodes.
void tst_SharedFileList::publishDueKeyword_bigKeywordRepublishesPerBatch()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
    kadFixture.kadPrefs().setLastContact();
    const auto stop = qScopeGuard([] { kad::SearchManager::stopAllSearches(); });

    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    for (uint32 i = 1; i <= 301; ++i) {
        auto* f = new KnownFile();
        uint8 hash[16]{};
        std::memcpy(hash, &i, sizeof(i));
        hash[15] = 0xC5;
        f->setFileHash(hash);
        f->setFileName(QStringLiteral("common part%1.bin").arg(i));
        f->setFileSize(1000);
        knownFiles.safeAddKFile(f);
        shared.safeAddKFile(f);
    }
    PublishKeyword* common = keywordNamed(shared.m_keywords, QStringLiteral("common"));
    QVERIFY(common);
    QCOMPARE(common->refCount(), 301);
    QCOMPARE(common->batches(), 3);
    const KnownFile* firstOfBatch2 = common->fileRefs()[PublishKeyword::kMaxFilesPerPublish];

    const time_t t0 = std::time(nullptr);
    onlyKeywordDue(shared.m_keywords, QStringLiteral("common"), t0 + DAY2S(1));
    shared.publishDueKeyword(t0);
    QVERIFY(kad::SearchManager::alreadySearchingFor(common->kadID()));
    QCOMPARE(common->nextPublishTime(), t0 + KADEMLIAREPUBLISHTIMEK / 3);
    // The next publish starts where this one stopped
    QCOMPARE(common->fileRefs().front(), firstOfBatch2);
}

void tst_SharedFileList::unstoredSourcePublish_isDueAgain()
{
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    SharedFileList* const saved = theApp.sharedFileList;
    theApp.sharedFileList = &shared;
    const auto restore = qScopeGuard([saved] { theApp.sharedFileList = saved; });

    KnownFile* file = makeFile(knownFiles, 0x51, QStringLiteral("lonely.bin"));
    shared.safeAddKFile(file);
    kad::UInt128 target;
    target.setValueBE(file->fileHash());
    const time_t later = std::time(nullptr) + KADEMLIAREPUBLISHTIMES;

    // Another search type never touches the publish time
    kad::Search lookup;
    lookup.setTargetID(target);
    lookup.setSearchType(kad::SearchType::FindSource);
    file->setLastPublishTimeKadSrc(later, 0);
    lookup.retryUnstoredSource();
    QCOMPARE(file->lastPublishTimeKadSrc(), later);

    // A store nobody acknowledged: not published, due on the next probe
    kad::Search store;
    store.setTargetID(target);
    store.setSearchType(kad::SearchType::StoreFile);
    store.retryUnstoredSource();
    QCOMPARE(file->lastPublishTimeKadSrc(), time_t{0});
}

void tst_SharedFileList::canPublishToKad_firewalledNeedsABuddy()
{
    {
        eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
        kadFixture.kadPrefs().setLastContact();
        QVERIFY(SharedFileList::canPublishToKad());
    }
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Firewalled);
    kadFixture.kadPrefs().setLastContact();
    QVERIFY(!SharedFileList::canPublishToKad());

    ClientList list;
    ClientList* const saved = theApp.clientList;
    theApp.clientList = &list;
    const auto restore = qScopeGuard([saved] { theApp.clientList = saved; });
    UpDownClient buddy;
    list.setBuddy(&buddy, BuddyStatus::Connecting);
    QVERIFY(!SharedFileList::canPublishToKad());
    list.setBuddy(&buddy, BuddyStatus::Connected);
    QVERIFY(SharedFileList::canPublishToKad());
    list.setBuddy(nullptr, BuddyStatus::None);

    // not MFC: a public IPv6 is a way in too
    QVERIFY(!SharedFileList::canPublishToKad());
    eMule::testing::IPv6AdvertiseGuard v6;   // public IPv6, proven reachable
    QVERIFY(SharedFileList::canPublishToKad());
    v6.setUnproven();                        // unproven IPv6 is no way in
    QVERIFY(!SharedFileList::canPublishToKad());
}

// C56: a downloading .emulecollection is in the shared list long before its bytes
// are there, so safeAddKFile() at completion returns as a duplicate and never looks.
void tst_SharedFileList::attachCollection_parsesAFileSharedBeforeItWasComplete()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);

    const QString name = QStringLiteral("set.emulecollection");
    auto* file = makeFileOnDisk(knownFiles, shared, 0x51, dir.path(), name, QByteArray(64, '\0'));
    QVERIFY(file->collection() == nullptr);

    writeFile(dir.path(), name,
              "ed2k://|file|one.bin|1000|0123456789ABCDEF0123456789ABCDEF|/\n"
              "ed2k://|file|two.bin|2000|FEDCBA9876543210FEDCBA9876543210|/\n");
    shared.safeAddKFile(file);              // the completion path's call: a duplicate
    QVERIFY(file->collection() == nullptr);

    shared.attachCollection(file);
    QTRY_VERIFY(file->collection() != nullptr);   // read on the disk worker
    QCOMPARE(file->collection()->fileCount(), 2);

    // Not a collection by name: left alone.
    auto* other = makeFileOnDisk(knownFiles, shared, 0x52, dir.path(), QStringLiteral("x.txt"),
                                 "ed2k://|file|one.bin|1000|0123456789ABCDEF0123456789ABCDEF|/\n");
    shared.attachCollection(other);
    QTRY_VERIFY(!shared.diskJobsPending());
    QVERIFY(other->collection() == nullptr);
}

QTEST_MAIN(tst_SharedFileList)
#include "tst_SharedFileList.moc"
