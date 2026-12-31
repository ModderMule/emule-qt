/// @file tst_BtShareGuard.cpp
/// @brief Unfinished torrents stay out of the eD2K / ed3k share (#124); with sharing
/// switched off finished torrents and hoster downloads do too (#177).

#include "utils/BackgroundFileWriter.h"
#include "BtFileIndex.h"
#include "BtShareGuard.h"
#include "LandedCategories.h"
#include "LandedFiles.h"
#include "SharedFileOrigins.h"
#include "files/SharedFileList.h"

#include "TestHelpers.h"

#include <QDir>
#include <QFile>
#include <QTest>

using namespace eMule;
using namespace eMule::bt;

class tst_BtShareGuard : public QObject {
    Q_OBJECT

private slots:
    void landedCategories_waitOverARestart();
    void fileIndex_folderTorrentCoversEachFile();
    void unfinished_blocksTheWholeContent();
    void magnetWithoutMetadata_blocksNothing();
    void done_releasesTheTreeAndKeepsSkippedFilesOut();
    void unfinished_completeFilesPassBelowTheRoot();
    void unfinished_filesNotListedYet();
    void removed_keepsItsBlocks();
    void finished_listsCompleteFilesOnce();
    void restart_completedStaysSharedWhileChecked();
    void shareFinishedOff_blocksDoneTorrents();
    void shareModePublic_blocksPrivateAndI2p();
    void shareModePublic_allowedRootWins();
    void oneFolder_judgedByItsFiles();
    void landedFiles_blockOnlyWhileOff();
    void landedFiles_followARename();
    void sharedFileOrigins_keptByHash();
};

namespace {

BtTorrentRow row(const QString& savePath, const QString& name, double progress, BtState state)
{
    BtTorrentRow r;
    r.id = QStringLiteral("bt:v1:AA");
    r.savePath = savePath;
    r.name = name;
    r.progress = progress;
    r.state = state;
    return r;
}

} // namespace

void tst_BtShareGuard::unfinished_blocksTheWholeContent()
{
    BtShareGuard guard;
    int asked = 0;
    const auto files = [&asked] { ++asked; return QList<BtFileRow>{}; };
    const auto c = guard.update(QStringLiteral("t"), row(QStringLiteral("/in"), QStringLiteral("Album"), 0.5, BtState::Downloading), files);
    QVERIFY(c.blockedMore);
    QVERIFY(c.released.isEmpty());
    QCOMPARE(asked, 1);   // its complete files, once
    QVERIFY(guard.blocks(QStringLiteral("/in/Album/CD1/01.mp3")));
    QVERIFY(guard.blocks(QStringLiteral("/IN/album/02.mp3")));   // any spelling (pathKey)
    QVERIFY(!guard.blocks(QStringLiteral("/in/Album 2/01.mp3")));
    QVERIFY(!guard.blocks(QStringLiteral("/in/other.mkv")));
    // a done torrent whose data is being checked is not done
    guard.update(QStringLiteral("t"), row(QStringLiteral("/in"), QStringLiteral("Album"), 1.0, BtState::CheckingFiles), files);
    QVERIFY(guard.blocks(QStringLiteral("/in/Album/02.mp3")));
    QCOMPARE(asked, 1);
}

void tst_BtShareGuard::magnetWithoutMetadata_blocksNothing()
{
    BtShareGuard guard;
    guard.setShareMode(BtShareMode::Off);
    const auto files = [] { return QList<BtFileRow>{}; };
    // no name yet: nothing on disk, the save dir stays shared
    const auto c = guard.update(QStringLiteral("t"), row(QStringLiteral("/in"), {}, 0, BtState::DownloadingMetadata), files);
    QVERIFY(!c.blockedMore);
    QVERIFY(!guard.blocks(QStringLiteral("/in/other.mkv")));
    QVERIFY(!guard.blocks(QStringLiteral("/in/Album/01.mp3")));
    // metadata came: its content is out
    const auto named = guard.update(QStringLiteral("t"), row(QStringLiteral("/in"), QStringLiteral("Album"), 0, BtState::Downloading), files);
    QVERIFY(named.blockedMore);
    QVERIFY(guard.blocks(QStringLiteral("/in/Album/01.mp3")));
    QVERIFY(!guard.blocks(QStringLiteral("/in/other.mkv")));
}

void tst_BtShareGuard::done_releasesTheTreeAndKeepsSkippedFilesOut()
{
    eMule::testing::TempDir tmp;
    const QString save = tmp.path();
    QVERIFY(QDir().mkpath(save + QStringLiteral("/Album/CD1")));

    BtShareGuard guard;
    int asked = 0;
    const auto files = [&asked] {
        ++asked;
        BtFileRow done;
        done.path = QStringLiteral("Album/CD1/01.mp3");
        done.size = done.done = 100;
        BtFileRow skipped;
        skipped.path = QStringLiteral("Album/extras.zip");
        skipped.size = 100;
        skipped.done = 30;
        skipped.priority = 0;
        BtFileRow pad;
        pad.path = QStringLiteral(".pad/50");
        pad.size = 50;
        pad.pad = true;
        return QList<BtFileRow>{done, skipped, pad};
    };
    guard.update(QStringLiteral("t"), row(save, QStringLiteral("Album"), 0.9, BtState::Downloading), files);
    const auto c = guard.update(QStringLiteral("t"), row(save, QStringLiteral("Album"), 1.0, BtState::Seeding), files);
    QCOMPARE(asked, 2);
    QVERIFY(c.released.contains(QDir::cleanPath(save + QStringLiteral("/Album"))));
    QVERIFY2(c.released.contains(QDir::cleanPath(save)), "a single-file torrent's folder");
    QVERIFY(!guard.blocks(save + QStringLiteral("/Album/CD1/01.mp3")));
    QVERIFY(guard.blocks(save + QStringLiteral("/Album/extras.zip")));

    // seeding ticks: no file list each time
    const auto again = guard.update(QStringLiteral("t"), row(save, QStringLiteral("Album"), 1.0, BtState::Seeding), files);
    QCOMPARE(asked, 2);
    QVERIFY(again.released.isEmpty() && !again.blockedMore);

    // a skipped file picked again: the torrent is out once more, its complete files stay in
    const auto back = guard.update(QStringLiteral("t"), row(save, QStringLiteral("Album"), 0.95, BtState::Downloading), files);
    QVERIFY(back.blockedMore);
    QVERIFY(!guard.blocks(save + QStringLiteral("/Album/CD1/01.mp3")));
    QVERIFY(guard.blocks(save + QStringLiteral("/Album/extras.zip")));
    QVERIFY(guard.blocks(save + QStringLiteral("/Album/CD1/02.mp3")));
}

void tst_BtShareGuard::unfinished_completeFilesPassBelowTheRoot()
{
    bool firstDone = true;
    const auto files = [&firstDone] {
        BtFileRow done;
        done.path = QStringLiteral("Album/01.mp3");
        done.size = 100;
        done.done = firstDone ? 100 : 60;
        BtFileRow half;
        half.path = QStringLiteral("Album/02.mp3");
        half.size = 100;
        half.done = 40;
        return QList<BtFileRow>{done, half};
    };
    const QString id = QStringLiteral("t");
    BtShareGuard guard;
    const auto c = guard.update(id, row(QStringLiteral("/in"), QStringLiteral("Album"), 0.7, BtState::Paused), files);
    QVERIFY(c.blockedMore);
    QCOMPARE(c.completed, QStringList{QStringLiteral("/in/Album/01.mp3")});
    QVERIFY(!guard.blocks(QStringLiteral("/IN/album/01.mp3")));
    QVERIFY(guard.blocks(QStringLiteral("/in/Album/02.mp3")));
    // listed once: later ticks carry it
    QVERIFY(guard.update(id, row(QStringLiteral("/in"), QStringLiteral("Album"), 0.7, BtState::Downloading), files).completed.isEmpty());

    // one more done and on disk: let through once
    QVERIFY(guard.fileDone(id, QStringLiteral("/in/Album/02.mp3")));
    QVERIFY(!guard.fileDone(id, QStringLiteral("/in/Album/02.mp3")));
    QVERIFY(!guard.blocks(QStringLiteral("/in/Album/02.mp3")));
    QVERIFY(guard.blocks(QStringLiteral("/in/Album/03.mp3")));
    QVERIFY(!guard.fileDone(QStringLiteral("other"), QStringLiteral("/in/x.mkv")));

    // a check finds 01 incomplete: out again
    firstDone = false;
    guard.update(id, row(QStringLiteral("/in"), QStringLiteral("Album"), 0.7, BtState::CheckingFiles), files);
    const auto checked = guard.update(id, row(QStringLiteral("/in"), QStringLiteral("Album"), 0.6, BtState::Downloading), files);
    QVERIFY(checked.blockedMore);
    QVERIFY(guard.blocks(QStringLiteral("/in/Album/01.mp3")));

    // btShareMode Off keeps complete files out too
    firstDone = true;
    BtShareGuard off;
    off.setShareMode(BtShareMode::Off);
    off.update(id, row(QStringLiteral("/in"), QStringLiteral("Album"), 0.7, BtState::Paused), files);
    QVERIFY(off.blocks(QStringLiteral("/in/Album/01.mp3")));
    QVERIFY(off.fileDone(id, QStringLiteral("/in/Album/02.mp3")));
    QVERIFY(off.blocks(QStringLiteral("/in/Album/02.mp3")));
}

void tst_BtShareGuard::unfinished_filesNotListedYet()
{
    const QString id = QStringLiteral("t");
    BtShareGuard guard;
    bool ready = false;
    const auto files = [&ready]() -> std::optional<QList<BtFileRow>> {
        if (!ready)
            return std::nullopt;
        BtFileRow done;
        done.path = QStringLiteral("Album/01.mp3");
        done.size = done.done = 100;
        return QList<BtFileRow>{done};
    };
    // new: the whole root blocked until the list comes
    QVERIFY(guard.update(id, row(QStringLiteral("/in"), QStringLiteral("Album"), 0.5, BtState::Downloading), files).blockedMore);
    QVERIFY(guard.blocks(QStringLiteral("/in/Album/01.mp3")));
    ready = true;
    const auto c = guard.update(id, row(QStringLiteral("/in"), QStringLiteral("Album"), 0.5, BtState::Downloading), files);
    QVERIFY(!c.blockedMore);
    QCOMPARE(c.completed, QStringList{QStringLiteral("/in/Album/01.mp3")});
    QVERIFY(!guard.blocks(QStringLiteral("/in/Album/01.mp3")));
}

void tst_BtShareGuard::removed_keepsItsBlocks()
{
    BtShareGuard guard;
    guard.update(QStringLiteral("t"), row(QStringLiteral("/in"), QStringLiteral("movie.mkv"), 0.2, BtState::Paused), {});
    QVERIFY(guard.blocks(QStringLiteral("/in/movie.mkv")));
    const auto c = guard.update(QStringLiteral("t"), std::nullopt, {});
    QVERIFY(c.released.isEmpty());
    QVERIFY2(guard.blocks(QStringLiteral("/in/movie.mkv")), "its partial file stays out");
}

// #131: finished files are listed for one-by-one sharing, once, and only after a download
void tst_BtShareGuard::finished_listsCompleteFilesOnce()
{
    const auto files = [] {
        BtFileRow done;
        done.path = QStringLiteral("Album/01.mp3");
        done.size = done.done = 100;
        BtFileRow skipped;
        skipped.path = QStringLiteral("Album/extras.zip");
        skipped.size = 100;
        BtFileRow pad;
        pad.path = QStringLiteral(".pad/50");
        pad.size = pad.done = 50;
        pad.pad = true;
        return QList<BtFileRow>{done, skipped, pad};
    };
    const QString id = QStringLiteral("t");
    const QString save = QStringLiteral("/bt");
    const QString album = QStringLiteral("Album");

    BtShareGuard guard;
    QVERIFY(guard.update(id, row(save, album, 0.5, BtState::Downloading), files).finished.isEmpty());
    // a move between done and seeding keeps it "downloaded this session"
    QVERIFY(guard.update(id, row(save, album, 1.0, BtState::Moving), files).finished.isEmpty());
    const auto c = guard.update(id, row(save, album, 1.0, BtState::Seeding), files);
    QCOMPARE(c.finished, QStringList{QStringLiteral("/bt/Album/01.mp3")});
    QVERIFY(guard.update(id, row(save, album, 1.0, BtState::Seeding), files).finished.isEmpty());

    // loaded complete (a restart): nothing listed, an unshared file stays unshared
    BtShareGuard restart;
    QVERIFY(restart.update(id, row(save, album, 0.0, BtState::CheckingResume), files).finished.isEmpty());
    QVERIFY(restart.update(id, row(save, album, 1.0, BtState::Seeding), files).finished.isEmpty());
}

// #122: a torrent completed before is not blocked while its resume data is checked
void tst_BtShareGuard::restart_completedStaysSharedWhileChecked()
{
    const auto files = [] {
        BtFileRow done;
        done.path = QStringLiteral("Album/01.mp3");
        done.size = done.done = 100;
        BtFileRow skipped;
        skipped.path = QStringLiteral("Album/extras.zip");
        skipped.size = 100;
        return QList<BtFileRow>{done, skipped};
    };
    const QString id = QStringLiteral("t");
    BtTorrentRow checking = row(QStringLiteral("/bt"), QStringLiteral("Album"), 0.0, BtState::CheckingResume);
    checking.completedAt = 1'700'000'000;

    BtShareGuard guard;
    const auto c = guard.update(id, checking, files);
    QVERIFY(!c.blockedMore);
    QVERIFY(!guard.blocks(QStringLiteral("/bt/Album/01.mp3")));
    checking.state = BtState::CheckingFiles;
    QVERIFY(!guard.update(id, checking, files).blockedMore);

    // settled: only the skipped file goes out, nothing counts as just finished
    BtTorrentRow seeding = checking;
    seeding.state = BtState::Seeding;
    seeding.progress = 1.0;
    const auto s = guard.update(id, seeding, files);
    QVERIFY(s.blockedMore);
    QVERIFY(s.finished.isEmpty());
    QVERIFY(!guard.blocks(QStringLiteral("/bt/Album/01.mp3")));
    QVERIFY(guard.blocks(QStringLiteral("/bt/Album/extras.zip")));

    // never completed: blocked from the start, as before
    BtShareGuard fresh;
    QVERIFY(fresh.update(id, row(QStringLiteral("/bt"), QStringLiteral("Album"), 0.0, BtState::CheckingResume), files).blockedMore);
    QVERIFY(fresh.blocks(QStringLiteral("/bt/Album/01.mp3")));
}

void tst_BtShareGuard::shareFinishedOff_blocksDoneTorrents()
{
    const auto files = [] {
        BtFileRow f;
        f.path = QStringLiteral("Album/01.mp3");
        f.size = f.done = 100;
        return QList<BtFileRow>{f};
    };
    BtShareGuard guard;
    const QString id = QStringLiteral("t");
    guard.update(id, row(QStringLiteral("/in"), QStringLiteral("Album"), 0.5, BtState::Downloading), files);
    const auto done = guard.update(id, row(QStringLiteral("/in"), QStringLiteral("Album"), 1.0, BtState::Seeding), files);
    QCOMPARE(done.finished, QStringList{QStringLiteral("/in/Album/01.mp3")});
    QVERIFY(!guard.blocks(QStringLiteral("/in/Album/01.mp3")));

    QVERIFY(guard.setShareMode(BtShareMode::Off));
    QVERIFY(!guard.setShareMode(BtShareMode::Off));   // unchanged
    QVERIFY(guard.blocks(QStringLiteral("/in/Album/01.mp3")));
    QVERIFY(guard.blocks(QStringLiteral("/in/Album/new/02.mp3")));
    QVERIFY(!guard.blocks(QStringLiteral("/in/Album 2/01.mp3")));
    QVERIFY(!guard.blocks(QStringLiteral("/in/other.mkv")));

    // a single-file torrent, and one loaded complete at a restart (no entry: checking)
    BtTorrentRow checking = row(QStringLiteral("/in"), QStringLiteral("movie.mkv"), 0.0, BtState::CheckingResume);
    checking.completedAt = 1'700'000'000;
    guard.update(QStringLiteral("u"), checking, files);
    QVERIFY(guard.blocks(QStringLiteral("/in/movie.mkv")));
    // removed: still out for the session
    guard.update(id, std::nullopt, files);
    QVERIFY(guard.blocks(QStringLiteral("/in/Album/01.mp3")));

    QVERIFY(guard.setShareMode(BtShareMode::All));
    QVERIFY(!guard.blocks(QStringLiteral("/in/Album/01.mp3")));
    QVERIFY(!guard.blocks(QStringLiteral("/in/movie.mkv")));
}

void tst_BtShareGuard::shareModePublic_blocksPrivateAndI2p()
{
    const auto files = [] { return QList<BtFileRow>{}; };
    BtShareGuard guard;
    QVERIFY(guard.setShareMode(BtShareMode::Public));
    BtTorrentRow pub = row(QStringLiteral("/in"), QStringLiteral("Public"), 1.0, BtState::Seeding);
    BtTorrentRow priv = row(QStringLiteral("/in"), QStringLiteral("Private"), 1.0, BtState::Seeding);
    priv.isPrivate = true;
    BtTorrentRow i2p = row(QStringLiteral("/in"), QStringLiteral("Anon.mkv"), 1.0, BtState::Seeding);
    i2p.i2p = true;
    QVERIFY(!guard.update(QStringLiteral("a"), pub, files).blockedMore);
    QVERIFY(guard.update(QStringLiteral("b"), priv, files).blockedMore);   // shared before: drop now
    QVERIFY(guard.update(QStringLiteral("c"), i2p, files).blockedMore);
    QVERIFY(!guard.update(QStringLiteral("b"), priv, files).blockedMore);  // no news
    QVERIFY(!guard.blocks(QStringLiteral("/in/Public/01.mp3")));
    QVERIFY(guard.blocks(QStringLiteral("/in/Private/01.mp3")));
    QVERIFY(guard.blocks(QStringLiteral("/in/Anon.mkv")));

    QVERIFY(guard.setShareMode(BtShareMode::Off));
    QVERIFY(guard.blocks(QStringLiteral("/in/Public/01.mp3")));
    QVERIFY(guard.setShareMode(BtShareMode::All));
    QVERIFY(!guard.blocks(QStringLiteral("/in/Private/01.mp3")));
    QVERIFY(!guard.blocks(QStringLiteral("/in/Anon.mkv")));
}

// the same files as a private and a public torrent: public, so shared (Off still blocks)
void tst_BtShareGuard::shareModePublic_allowedRootWins()
{
    const auto files = [] { return QList<BtFileRow>{}; };
    BtShareGuard guard;
    QVERIFY(guard.setShareMode(BtShareMode::Public));
    BtTorrentRow priv = row(QStringLiteral("/in"), QStringLiteral("Album"), 1.0, BtState::Seeding);
    priv.isPrivate = true;
    QVERIFY(guard.update(QStringLiteral("priv"), priv, files).blockedMore);
    QVERIFY(guard.blocks(QStringLiteral("/in/Album/01.mp3")));

    // one public track inside the private folder: that file only
    const BtTorrentRow track = row(QStringLiteral("/in/Album"), QStringLiteral("01.mp3"), 1.0, BtState::Seeding);
    const auto c1 = guard.update(QStringLiteral("track"), track, files);
    QVERIFY(c1.released.contains(QStringLiteral("/in/Album/01.mp3")));
    QVERIFY(!guard.blocks(QStringLiteral("/in/Album/01.mp3")));
    QVERIFY(guard.blocks(QStringLiteral("/in/Album/02.mp3")));
    QVERIFY(guard.update(QStringLiteral("track"), track, files).released.isEmpty());   // no news

    // the whole folder public too
    const BtTorrentRow pub = row(QStringLiteral("/in"), QStringLiteral("Album"), 1.0, BtState::Seeding);
    QVERIFY(guard.update(QStringLiteral("pub"), pub, files).released.contains(QStringLiteral("/in/Album")));
    QVERIFY(!guard.blocks(QStringLiteral("/in/Album/02.mp3")));
    QVERIFY(!guard.blocks(QStringLiteral("/in/Album/sub/03.mp3")));

    QVERIFY(guard.setShareMode(BtShareMode::Off));
    QVERIFY(guard.blocks(QStringLiteral("/in/Album/02.mp3")));
}

// a torrent renamed into another one's folder: each file as its own torrent says
void tst_BtShareGuard::oneFolder_judgedByItsFiles()
{
    const auto files = [] { return QList<BtFileRow>{}; };
    const QString s1 = QStringLiteral("/in/Show/s1.mkv"), s2 = QStringLiteral("/in/Show/s2.mkv"), both = QStringLiteral("/in/Show/both.mkv");
    BtShareGuard guard;
    QVERIFY(guard.setShareMode(BtShareMode::Public));
    const BtTorrentRow pub = row(QStringLiteral("/in"), QStringLiteral("Show"), 1.0, BtState::Seeding);
    BtTorrentRow priv = pub;
    priv.isPrivate = true;
    guard.setFiles(QStringLiteral("pub"), {s1, both});
    (void)guard.update(QStringLiteral("pub"), pub, files);
    guard.setFiles(QStringLiteral("priv"), {s2, both});
    QVERIFY(guard.update(QStringLiteral("priv"), priv, files).blockedMore);
    QVERIFY(!guard.blocks(s1));
    QVERIFY(guard.blocks(s2));
    QVERIFY(!guard.blocks(both));

    // unfinished: its own files only, not the finished torrent's next to them
    QVERIFY(guard.setShareMode(BtShareMode::All));
    BtTorrentRow half = pub;
    half.progress = 0.5;
    half.state = BtState::Downloading;
    const QString s3 = QStringLiteral("/in/Show/s3.mkv");
    guard.setFiles(QStringLiteral("half"), {s3});
    (void)guard.update(QStringLiteral("half"), half, files);
    QVERIFY(guard.blocks(s3));
    QVERIFY(!guard.blocks(s1));
    QVERIFY(guard.blocks(QStringLiteral("/in/Show/unknown.tmp")));
}

void tst_BtShareGuard::landedFiles_blockOnlyWhileOff()
{
    eMule::testing::TempDir tmp;
    const QString list = tmp.path() + QStringLiteral("/ed3k/hoster/landed.txt");
    {
        LandedFiles landed(list);
        landed.load();   // no file yet
        QCOMPARE(landed.size(), 0);
        landed.add({QStringLiteral("/in/pkg/a.bin"), QStringLiteral("/in/b.bin"), QStringLiteral("/IN/B.BIN"), QString()});
        eMule::BackgroundFileWriter::instance().flush();   // saves are queued (report 43)
        QVERIFY(QFile::exists(list));
        QVERIFY(landed.contains(QStringLiteral("/in/b.bin")));
        QVERIFY(!landed.blocks(QStringLiteral("/in/b.bin")));   // sharing on by default
        QVERIFY(landed.setBlocking(true));
        QVERIFY(landed.blocks(QStringLiteral("/in/pkg/a.bin")));
        QVERIFY(!landed.blocks(QStringLiteral("/in/pkg/c.bin")));
    }
    LandedFiles again(list);
    again.load();
    QVERIFY(again.contains(QStringLiteral("/in/pkg/a.bin")));
    QVERIFY(again.contains(QStringLiteral("/in/b.bin")));
    QCOMPARE(again.size(), SharedFileList::pathKey(QStringLiteral("/in/b.bin")) == SharedFileList::pathKey(QStringLiteral("/IN/B.BIN")) ? 2 : 3);
}

void tst_BtShareGuard::landedFiles_followARename()
{
    eMule::testing::TempDir tmp;
    const QString list = tmp.path() + QStringLiteral("/landed.txt");
    LandedFiles landed(list);
    landed.add({QStringLiteral("/in/a.bin"), QStringLiteral("/in/b.bin")});
    landed.rename(QStringLiteral("/in/a.bin"), QStringLiteral("/share/new.bin"));
    landed.rename(QStringLiteral("/in/own.bin"), QStringLiteral("/share/own.bin"));   // not listed
    landed.rename(QStringLiteral("/in/b.bin"), QStringLiteral("/share/new.bin"));     // both are one now
    QVERIFY(!landed.contains(QStringLiteral("/in/a.bin")));
    QVERIFY(landed.contains(QStringLiteral("/share/new.bin")));
    QVERIFY(!landed.contains(QStringLiteral("/share/own.bin")));
    LandedFiles again(list);
    again.load();
    QCOMPARE(again.paths(), QStringList{QStringLiteral("/share/new.bin")});

    // several at once, as given and in another form; the rest keeps its order
    const QString umlaut = QStringLiteral("/in/\u00dcber.bin");
    again.add({umlaut, QStringLiteral("/in/c.bin"), QStringLiteral("/in/d.bin"), QStringLiteral("/in/e.bin")});
    again.remove({QStringLiteral("/in/c.bin"), QStringLiteral("/in//sub/../d.bin"), QStringLiteral("/in/none.bin")});
    QCOMPARE(again.paths(), (QStringList{QStringLiteral("/share/new.bin"), umlaut, QStringLiteral("/in/e.bin")}));
    QCOMPARE(again.size(), 3);
    QVERIFY(again.contains(umlaut));
    again.rename(QStringLiteral("/in/./e.bin"), QStringLiteral("/in/f.bin"));
    QCOMPARE(again.paths().last(), QStringLiteral("/in/f.bin"));
}

void tst_BtShareGuard::sharedFileOrigins_keptByHash()
{
    using O = SharedFileOrigins;
    eMule::testing::TempDir tmp;
    const QString list = tmp.path() + QStringLiteral("/shared_origins.txt");
    const QByteArray a(16, 'a'), b(16, 'b');
    O origins(list);
    origins.load();   // no file yet
    QVERIFY(!origins.note(a, O::None));
    QVERIFY(!origins.note(QByteArray(16, '\0'), O::Usenet));   // no hash yet
    QVERIFY(!origins.note({}, O::Usenet));
    origins.save();
    eMule::BackgroundFileWriter::instance().flush();
    QVERIFY(!QFile::exists(list));
    QVERIFY(origins.note(a, O::Usenet));
    QVERIFY(!origins.note(a, O::Usenet));
    QVERIFY(origins.note(a, O::Torrent));
    QVERIFY(origins.note(b, O::Hoster));
    origins.save();
    O again(list);
    again.load();
    QCOMPARE(again.size(), 2);
    QCOMPARE(again.of(a), O::Usenet | O::Torrent);
    QCOMPARE(again.of(b), O::Origins(O::Hoster));
    QCOMPARE(again.of(QByteArray(16, 'c')), O::Origins());
}

// #212: a file of a folder torrent is covered; removal and a move clear the old keys
void tst_BtShareGuard::fileIndex_folderTorrentCoversEachFile()
{
    BtFileIndex idx;
    const QString root = QStringLiteral("/data/Show");
    const QStringList files{root + QStringLiteral("/a.mkv"), root + QStringLiteral("/sub/b.mkv")};
    QCOMPARE(idx.update(QStringLiteral("t1"), QStringLiteral("Show"), root, files).size(), 2);
    QVERIFY(idx.isCurrent(QStringLiteral("t1"), root));
    QVERIFY(idx.update(QStringLiteral("t1"), QStringLiteral("Show"), root, files).isEmpty());
    QCOMPARE(idx.torrentsOf(files.at(1)).size(), 1);
    QCOMPARE(idx.torrentsOf(files.at(1)).constFirst().name, QStringLiteral("Show"));
    QVERIFY(idx.torrentsOf(root).isEmpty());   // the folder itself is no shared file

    // a second torrent over the same file: both listed
    idx.update(QStringLiteral("t2"), QStringLiteral("a.mkv"), files.at(0), {files.at(0)});
    QCOMPARE(idx.torrentsOf(files.at(0)).size(), 2);

    // moved: the old paths are free
    const QString moved = QStringLiteral("/other/Show");
    QVERIFY(!idx.isCurrent(QStringLiteral("t1"), moved));
    idx.update(QStringLiteral("t1"), QStringLiteral("Show"), moved, {moved + QStringLiteral("/a.mkv")});
    QVERIFY(idx.torrentsOf(files.at(1)).isEmpty());
    QCOMPARE(idx.torrentsOf(files.at(0)).size(), 1);

    QCOMPARE(idx.remove(QStringLiteral("t2")).size(), 1);
    QVERIFY(idx.torrentsOf(files.at(0)).isEmpty());
    QVERIFY(idx.remove(QStringLiteral("t2")).isEmpty());
}

void tst_BtShareGuard::landedCategories_waitOverARestart()
{
    eMule::testing::TempDir dir;
    const QString list = dir.filePath(QStringLiteral("landed_categories.txt"));
    const QString a = QStringLiteral("/data/My Show/a b.mkv"), b = QStringLiteral("/data/b.mkv"), c = QStringLiteral("/data/c.mkv");
    {
        LandedCategories cats;
        cats.load(list);
        cats.note({a, b}, 2);
        cats.note({c}, 1);
        cats.note({QStringLiteral("/data/none.mkv")}, 0);
        QCOMPARE(cats.size(), 3);
        QCOMPARE(cats.take(b), 2);
        QCOMPARE(cats.take(b), 0);   // once
        cats.save();
        BackgroundFileWriter::instance().flush();
    }
    LandedCategories cats;
    cats.load(list);
    QCOMPARE(cats.size(), 2);
    cats.remap({{0, 0}, {2, 1}});   // 1 deleted, 2 is 1 now
    QCOMPARE(cats.take(a), 1);
    QCOMPARE(cats.take(c), 0);
    BackgroundFileWriter::instance().flush();
}

QTEST_GUILESS_MAIN(tst_BtShareGuard)
#include "tst_BtShareGuard.moc"
