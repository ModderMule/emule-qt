/// @file tst_Ed3kOwnSets.cpp
/// @brief My ed3k Sets (src/ed3k/Ed3kOwnSets) and their IPC (Ed3kOwnSetsBridge, SellEd3k kind 2
/// through Ed3kPaidSellerBridge): node A publishes a folder as a set, node B holds the records,
/// a follower C downloads it by its link and sees a new version; a hidden set's link only
/// through GetEd3kOwnSetLink, its sealed members opened by a follower with the link; a paid
/// catalogue's members sealed into .sealed/ (no plain root shared), a voucher holder opens one;
/// a restart publishes the version kept; unpublish ends the head (setUnpublish); hops.md §1: a set
/// goes under its files' key, mixed keys refused, a file of the other key offers that key, a set of
/// a hiding node goes out under the anonymous key. multi-author-set.md: a co-owner on B joins
/// with the invitation and publishes the set (seq the time), a follower takes it; open parts with
/// an issuer, a part made on B certified by A's issuer key, seen by a follower.

#include "Ed3kDownloads.h"
#include "Ed3kNames.h"
#include "Ed3kOwnSets.h"
#include "Ed3kOwnSetsBridge.h"
#include "Ed3kPaid.h"
#include "Ed3kPaidSeller.h"
#include "Ed3kPaidSellerBridge.h"
#include "Ed3kSession.h"
#include "Ed3kSetManifest.h"
#include "Ed3kSets.h"
#include "Ed3kStore.h"

#include "IpcMessage.h"

#include <QCborArray>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <cstring>

using namespace eMule;
using namespace eMule::ed3k;
using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

Ed3kSettings loopback(const QString& dir)
{
    Ed3kSettings s;
    s.configDir = dir;
    s.bindAddress = QHostAddress::LocalHost;
    s.network = QStringLiteral("ed3k test");
    s.forceOpen = true;
    s.smallNetS = 1;   // a few nodes: connected 1 s after the first answer, not 45 s
    return s;
}

::ed3k::Source sourceOf(const Ed3kSession& s)
{
    return ::ed3k::Source{*s.nodeId(), false, ::ed3k::Address::v4(127, 0, 0, 1, s.udpPort()), std::nullopt, {}};
}

::ed3k::Node nodeOf(const Ed3kSession& s)
{
    return ::ed3k::Node{*s.nodeId(), ::ed3k::Address::v4(127, 0, 0, 1, s.udpPort())};
}

QByteArray payload(int size, int seed)
{
    QByteArray data(size, Qt::Uninitialized);
    for (int i = 0; i < size; ++i)
        data[i] = char((i * 7 + (i >> 9) * 5 + seed * 29) & 0xFF);
    return data;
}

bool writeFile(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
}

QByteArray readFile(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

::ed3k::Root rootOf(const QByteArray& data)
{
    ::ed3k::Hasher h;
    (void)h.update({reinterpret_cast<const std::byte*>(data.constData()), std::size_t(data.size())});
    auto done = h.finish();
    return done ? done->root : ::ed3k::Root{};
}

/// A secret whose clock reading lags the least (hops.md §1 Clock: 30 s, others up to 270 s).
::ed3k::Key32 leastShiftedSecret()
{
    ::ed3k::Key32 seed{};
    for (std::uint32_t i = 1; i < 100000; ++i) {
        std::memcpy(seed.data(), &i, sizeof(i));
        // 30 s after a whole step only a shift of 30 s reads that step
        if (::ed3k::seedClockReading(seed, 3000030) == 3000000)
            return seed;
    }
    return {};
}

/// An IPC request answered at once by @p handle.
IpcMessage ask(bool (*handle)(const IpcMessage&, const std::function<void(const IpcMessage&)>&), IpcMessage req)
{
    IpcMessage out;
    (void)handle(req, [&](const IpcMessage& r) { out = r; });
    return out;
}

/// file-set.md §6: the sets whose MEMBER records name @p root, as a member search from @p s
/// finds them; -1: the search did not end.
int memberSets(Ed3kSession& s, const ::ed3k::Root& root)
{
    std::optional<std::uint32_t> search;
    std::optional<std::uint32_t> sets;
    const auto conn = QObject::connect(&s, &Ed3kSession::eventPolled, &s, [&](const ::ed3k::Event& ev, bool*) {
        if (const auto* m = std::get_if<::ed3k::event::MemberSets>(&ev); m && search && m->search == *search)
            sets = m->sets;
    }, Qt::DirectConnection);
    s.post([&](::ed3k::Engine& e, ::ed3k::Now now) {
        if (auto r = e.memberSearchStart(now, root))
            search = *r;
    });
    QElapsedTimer t;
    t.start();
    while (search && !sets && t.elapsed() < 30000)
        QTest::qWait(50);
    QObject::disconnect(conn);
    if (search)
        s.post([id = *search](::ed3k::Engine& e, ::ed3k::Now) { (void)e.memberSearchEnd(id); });
    return sets ? int(*sets) : -1;
}

/// A follower: its node, downloads, sets and paid subscriptions. Started with the node that
/// holds the records: a search that finds none is not repeated for minutes.
struct Follower {
    std::unique_ptr<Ed3kSession> session;
    std::unique_ptr<Ed3kDownloads> downloads;
    std::unique_ptr<Ed3kPaid> paid;
    std::unique_ptr<Ed3kSets> sets;
    QString dir;

    bool start(const QString& d, std::vector<::ed3k::Node> known)
    {
        dir = d;
        session = std::make_unique<Ed3kSession>();
        if (!session->start(loopback(dir)))
            return false;
        session->post([known](::ed3k::Engine& e, ::ed3k::Now now) { (void)e.bootstrap(now, known); });
        downloads = std::make_unique<Ed3kDownloads>(*session, dir);
        downloads->setSourceResearch(3000, 2000);
        downloads->setDirs(QDir(dir).filePath(QStringLiteral("temp")), incoming());
        downloads->start();
        paid = std::make_unique<Ed3kPaid>(*session, dir);
        sets = std::make_unique<Ed3kSets>(*session, *downloads, dir);
        sets->setIncomingDir(incoming());
        sets->setPaid(paid.get());
        return true;
    }
    void stop()
    {
        sets.reset();
        paid.reset();
        if (downloads)
            downloads->stop();
        downloads.reset();
        if (session)
            session->stop();
        session.reset();
    }
    QString incoming() const { return QDir(dir).filePath(QStringLiteral("incoming")); }
};

} // namespace

class tst_Ed3kOwnSets : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void aFolderIsPublishedAndFollowed();
    void aNewVersionIsSeenByTheFollower();
    void aRestartPublishesTheVersionKept();
    void aFixedFolderKeepsItsOneVersion();
    void aFolderIsADraftUntilItIsTaken();
    void aFolderFileOpensWithoutItsAuthor();
    void aHiddenSetsLinkComesOnlyFrom1148();
    void aPaidCatalogueIsSealedAndAPassHolderOpensIt();
    void theIpcListsPublishesAndRetitles();
    void unpublishEndsTheHead();
    void aSetOfFilesOfBothKeysIsRefused();
    void aFileOfTheOtherKeyOffersThatKey();
    void aHidingNodePublishesUnderTheAnonymousKey();
    void shareUnderKeyMovesTheFilesAlong();
    void aChangedFolderPublishesANewVersion();
    void foldersChangedTogetherAllPublish();
    void aCoOwnerPublishesTheSet();
    void aCertifiedPartIsSeenByAFollower();
    void aPostFromAWebsiteBecomesAPart();
    void aHandedOverFolderIsDownloadedAndTakenBack();
    void cleanupTestCase();
    void cleanup() { QTest::qWait(10); }

private:
    /// waits for a version of @p id (true: published)
    bool waitVersion(const QString& id, int timeoutMs = 60000);
    /// B publishes too: its stores wait until it is connected
    void connectB();
    /// A and B store no record any more: versionDone comes before the head is out, and a
    /// follower searching in between finds the version before
    bool storesDone();

    QTemporaryDir m_da, m_db, m_dc, m_dd, m_de, m_files;
    Ed3kSession m_a, m_b;
    std::unique_ptr<Ed3kPaidSeller> m_seller;
    std::unique_ptr<Ed3kOwnSets> m_own;
    Follower m_c;
    QString m_folder;
    QString m_openId;
    std::uint32_t m_cSet = 0;
    QString m_fixedId;      ///< the fixed folder
    QString m_fixedDir;
};

void tst_Ed3kOwnSets::initTestCase()
{
    QVERIFY(m_da.isValid() && m_db.isValid() && m_dc.isValid() && m_files.isValid());
    QVERIFY(m_a.start(loopback(m_da.path())));
    QVERIFY(m_b.start(loopback(m_db.path())));
    const ::ed3k::Node bNode = nodeOf(m_b);
    m_a.post([bNode](::ed3k::Engine& e, ::ed3k::Now now) { (void)e.bootstrap(now, std::span<const ::ed3k::Node>{&bNode, 1}); });
    QTRY_VERIFY_WITH_TIMEOUT(m_a.contactCount() > 0, 20000);
    m_seller = std::make_unique<Ed3kPaidSeller>(m_a, m_da.path());
    m_own = std::make_unique<Ed3kOwnSets>(m_a, m_da.path());
    m_own->setSeller(m_seller.get());
    QVERIFY(m_own->isStarted());
    Ed3kOwnSetsBridge::setOwnSets(m_own.get());
    Ed3kPaidSellerBridge::setSeller(m_seller.get(), nullptr);
    Ed3kPaidSellerBridge::setOwnSets(m_own.get());

    m_folder = QDir(m_files.path()).filePath(QStringLiteral("Holiday"));
    QVERIFY(writeFile(QDir(m_folder).filePath(QStringLiteral("a.bin")), payload(300 * 1024 + 5, 1)));
    QVERIFY(writeFile(QDir(m_folder).filePath(QStringLiteral("sub/b.bin")), payload(120 * 1024 + 9, 2)));
    // hidden files are left out
    QVERIFY(writeFile(QDir(m_folder).filePath(QStringLiteral(".hidden")), "x"));
}

void tst_Ed3kOwnSets::cleanupTestCase()
{
    Ed3kOwnSetsBridge::setOwnSets(nullptr);
    Ed3kPaidSellerBridge::setOwnSets(nullptr);
    Ed3kPaidSellerBridge::setSeller(nullptr, nullptr);
    m_c.stop();
    m_own.reset();
    m_seller.reset();
    m_a.stop();
    m_b.stop();
}

void tst_Ed3kOwnSets::connectB()
{
    const ::ed3k::Node aNode = nodeOf(m_a);
    m_b.post([aNode](::ed3k::Engine& e, ::ed3k::Now now) { (void)e.bootstrap(now, std::span<const ::ed3k::Node>{&aNode, 1}); });
    QTRY_VERIFY_WITH_TIMEOUT(m_b.status().kadConnected, 20000);
}

bool tst_Ed3kOwnSets::storesDone()
{
    const auto storing = [](Ed3kSession& s) {
        bool any = false;
        s.post([&any](::ed3k::Engine& e, ::ed3k::Now now) {
            if (const auto l = e.kadLookups(now))
                any = std::ranges::any_of(*l, [](const auto& i) { return i.store && !i.ended; });
        });
        return any;
    };
    QElapsedTimer t;
    t.start();
    for (int quiet = 0; t.elapsed() < 60000;) {
        QTest::qWait(50);
        quiet = storing(m_a) || storing(m_b) ? 0 : quiet + 1;
        if (quiet >= 5)
            return true;
    }
    return false;
}

bool tst_Ed3kOwnSets::waitVersion(const QString& id, int timeoutMs)
{
    QSignalSpy done(m_own.get(), &Ed3kOwnSets::versionDone);
    const auto seen = [&] {
        for (const auto& args : done)
            if (args.at(0).toString() == id)
                return true;
        return false;
    };
    QElapsedTimer t;
    t.start();
    while (!seen() && t.elapsed() < timeoutMs)
        QTest::qWait(50);
    for (const auto& args : done)
        if (args.at(0).toString() == id)
            return args.at(2).toBool();
    return false;
}

// file-set.md §5: a folder published as a set that changes; C follows its link
void tst_Ed3kOwnSets::aFolderIsPublishedAndFollowed()
{
    QSignalSpy done(m_own.get(), &Ed3kOwnSets::versionDone);
    // file-set.md §5.3: the file types suggested to followers, normalised
    const auto id = m_own->create(QStringLiteral("Holiday"), m_folder, {}, Ed3kOwnSets::Kind::Open, {QStringLiteral("*.BIN"), QStringLiteral("nfo")});
    QVERIFY2(id, qPrintable(id ? QString() : id.error()));
    m_openId = *id;
    QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 60000);
    QVERIFY(done.at(0).at(2).toBool());
    const auto info = m_own->info(m_openId);
    QVERIFY(info);
    QCOMPARE(info->seq, std::uint64_t(1));
    QCOMPARE(info->files, 2);
    QVERIFY(info->published);
    QVERIFY(info->link.startsWith(QStringLiteral("ed3k:set?key=")));
    QVERIFY(m_own->headOf(m_openId));
    // the manifest as a reader reads it: the paths, the directory from them
    const auto man = Ed3kSetManifest::parse(readBlob(QDir(QDir(stateDir(m_da.path())).filePath(QStringLiteral("own-sets"))).filePath(m_openId + QStringLiteral(".manifest"))));
    QVERIFY(man);
    QCOMPARE(int(man->files.size()), 2);
    QCOMPARE(man->exts, (QStringList{QStringLiteral("bin"), QStringLiteral("nfo")}));
    QCOMPARE(info->exts, (QStringList{QStringLiteral("bin"), QStringLiteral("nfo")}));
    // the set key is a secret file, owner-only
#ifndef Q_OS_WIN
    const QString key = QDir(m_own->setDir(QString())).filePath(m_openId + QStringLiteral(".key"));
    QVERIFY(QFileInfo::exists(key));
    QCOMPARE(QFile::permissions(key) & (QFileDevice::ReadGroup | QFileDevice::ReadOther), QFileDevice::Permissions{});
#endif

    QVERIFY(storesDone());
    QVERIFY(m_c.start(m_dc.path(), {nodeOf(m_b)}));
    QTRY_VERIFY_WITH_TIMEOUT(m_c.session->contactCount() > 0, 20000);
    const auto cid = m_c.sets->follow(info->link, Ed3kSets::Policy::Download, QStringList{});
    QVERIFY2(cid, qPrintable(cid ? QString() : cid.error()));
    m_cSet = *cid;
    QTRY_VERIFY_WITH_TIMEOUT(m_c.sets->info(m_cSet)->seq == std::uint64_t(1), 90000);
    const QString dir = m_c.sets->info(m_cSet)->dir;
    QTRY_VERIFY_WITH_TIMEOUT(readFile(QDir(dir).filePath(QStringLiteral("a.bin"))) == payload(300 * 1024 + 5, 1)
                                 && readFile(QDir(dir).filePath(QStringLiteral("sub/b.bin"))) == payload(120 * 1024 + 9, 2),
                             120000);
    // an open member: A's MEMBER record names the set (file-set.md §6)
    QTRY_VERIFY_WITH_TIMEOUT(memberSets(*m_c.session, rootOf(payload(300 * 1024 + 5, 1))) >= 1, 60000);
}

// a new version (seq + 1): the member kept keeps its root; the follower takes the new one
void tst_Ed3kOwnSets::aNewVersionIsSeenByTheFollower()
{
    QVERIFY(m_cSet != 0);
    QVERIFY(writeFile(QDir(m_folder).filePath(QStringLiteral("c.bin")), payload(80 * 1024 + 3, 3)));
    QSignalSpy done(m_own.get(), &Ed3kOwnSets::versionDone);
    QVERIFY(m_own->publishNewVersion(m_openId));
    QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 60000);
    QVERIFY(done.at(0).at(2).toBool());
    QCOMPARE(m_own->info(m_openId)->seq, std::uint64_t(2));
    QCOMPARE(m_own->info(m_openId)->files, 3);
    // a follower searches the head every 1 to 6 h (file-set.md §5.3): C starts again, under a
    // new node key (as tst_Ed3kSets::restartC: A and B still hold the old one's connection)
    m_c.stop();
    QVERIFY(QFile::remove(QDir(stateDir(m_dc.path())).filePath(QStringLiteral("node.key"))));
    QVERIFY(storesDone());
    QVERIFY(m_c.start(m_dc.path(), {nodeOf(m_b)}));
    QTRY_VERIFY_WITH_TIMEOUT(m_c.session->contactCount() > 0, 20000);
    QVERIFY(m_c.sets->info(m_cSet));
    QTRY_VERIFY_WITH_TIMEOUT(m_c.sets->info(m_cSet)->seq == std::uint64_t(2), 120000);
    const QString dir = m_c.sets->info(m_cSet)->dir;
    QTRY_VERIFY_WITH_TIMEOUT(readFile(QDir(dir).filePath(QStringLiteral("c.bin"))) == payload(80 * 1024 + 3, 3), 120000);
}

// at start the version kept is published again (same seq), its head signed again
void tst_Ed3kOwnSets::aRestartPublishesTheVersionKept()
{
    const auto before = m_own->manifestOf(m_openId);
    QVERIFY(before);
    m_own->stop();
    QVERIFY(!m_own->manifestOf(m_openId));
    QSignalSpy done(m_own.get(), &Ed3kOwnSets::versionDone);
    m_own->start();
    QTRY_VERIFY_WITH_TIMEOUT(done.count() >= 1, 60000);
    QVERIFY(done.at(0).at(2).toBool());
    QCOMPARE(m_own->info(m_openId)->seq, std::uint64_t(2));
    QCOMPARE(m_own->manifestOf(m_openId), before);
    QVERIFY(m_own->sharesRoot(*before));
    // and from its state file (a new object, the daemon's next start)
    m_own.reset();
    m_own = std::make_unique<Ed3kOwnSets>(m_a, m_da.path());
    m_own->setSeller(m_seller.get());
    Ed3kOwnSetsBridge::setOwnSets(m_own.get());
    Ed3kPaidSellerBridge::setOwnSets(m_own.get());
    QVERIFY(waitVersion(m_openId));
    QCOMPARE(m_own->info(m_openId)->seq, std::uint64_t(2));
    QCOMPARE(m_own->manifestOf(m_openId), before);
}

// a fixed folder (as a torrent): one version, its link pins it, eD2K hashes in the manifest;
// a changed file is shared no longer, nothing new is published
void tst_Ed3kOwnSets::aFixedFolderKeepsItsOneVersion()
{
    m_fixedDir = QDir(m_files.path()).filePath(QStringLiteral("Album"));
    const QByteArray cover = payload(40 * 1024, 71);
    QVERIFY(writeFile(m_fixedDir + QStringLiteral("/cd1/01.bin"), payload(90 * 1024 + 1, 72)));
    QVERIFY(writeFile(m_fixedDir + QStringLiteral("/cd1/cover.bin"), cover));
    QVERIFY(writeFile(m_fixedDir + QStringLiteral("/cd2/01.bin"), payload(70 * 1024 + 2, 73)));
    QVERIFY(writeFile(m_fixedDir + QStringLiteral("/cd2/cover.bin"), cover));   // the same file twice
    QVERIFY(writeFile(m_fixedDir + QStringLiteral("/skip me.bin"), payload(50 * 1024, 74)));
    QSignalSpy done(m_own.get(), &Ed3kOwnSets::versionDone);
    const auto id = m_own->create(QStringLiteral("Album"), m_fixedDir, {}, Ed3kOwnSets::Kind::Open, {}, true);
    QVERIFY(id);
    m_fixedId = *id;
    // no link before there is a version to pin, no file either
    QVERIFY(m_own->linkOf(m_fixedId).isEmpty());
    QVERIFY(!m_own->fileOf(m_fixedId));
    QVERIFY(waitVersion(m_fixedId));
    const QString link = m_own->linkOf(m_fixedId);
    QVERIFY(link.contains(QStringLiteral("&b3=")) && link.contains(QStringLiteral("&sz=")));
    const auto file = m_own->fileOf(m_fixedId);
    QVERIFY(file);
    QCOMPARE(file->first, QStringLiteral("Album.ed3kset"));
    const auto man = Ed3kSetManifest::parse(file->second);
    QVERIFY(man);
    QCOMPARE(int(man->files.size()), 5);
    for (const auto& f : man->files)
        QCOMPARE(f.ed2k, QCryptographicHash::hash(readFile(QDir(m_fixedDir).filePath(f.path)), QCryptographicHash::Md4));

    // what would make another version is refused
    QVERIFY(!m_own->retitle(m_fixedId, QStringLiteral("Other")));
    QVERIFY(!m_own->setExts(m_fixedId, {QStringLiteral("bin")}));
    const auto root = m_own->manifestOf(m_fixedId);
    const auto changedRoot = rootOf(payload(50 * 1024, 74));
    QVERIFY(m_own->sharesRoot(changedRoot));
    QVERIFY(writeFile(m_fixedDir + QStringLiteral("/skip me.bin"), payload(50 * 1024, 75)));
    done.clear();
    QVERIFY(m_own->publishNewVersion(m_fixedId));
    QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 60000);
    QVERIFY(done.at(0).at(2).toBool());
    QCOMPARE(m_own->info(m_fixedId)->seq, std::uint64_t(1));
    QCOMPARE(m_own->manifestOf(m_fixedId), root);
    QCOMPARE(m_own->linkOf(m_fixedId), link);
    QVERIFY(!m_own->sharesRoot(changedRoot));
    QVERIFY(!m_own->info(m_fixedId)->error.isEmpty());
    // the file put back is shared again; a restart keeps link and version
    QVERIFY(writeFile(m_fixedDir + QStringLiteral("/skip me.bin"), payload(50 * 1024, 74)));
    m_own->stop();
    m_own.reset();
    m_own = std::make_unique<Ed3kOwnSets>(m_a, m_da.path());
    m_own->setSeller(m_seller.get());
    Ed3kOwnSetsBridge::setOwnSets(m_own.get());
    Ed3kPaidSellerBridge::setOwnSets(m_own.get());
    QCOMPARE(m_own->linkOf(m_fixedId), link);
    QVERIFY(waitVersion(m_fixedId));
    QTRY_COMPARE_WITH_TIMEOUT(m_own->manifestOf(m_fixedId), root, 60000);
    QVERIFY(m_own->sharesRoot(changedRoot));
    QVERIFY(m_own->info(m_fixedId)->error.isEmpty());
}

// the add dialog's way: open() shows the files, every one ticked, and downloads nothing;
// accept() takes it into the folder chosen, without what was unticked
void tst_Ed3kOwnSets::aFolderIsADraftUntilItIsTaken()
{
    QVERIFY(!m_fixedId.isEmpty());
    QVERIFY(storesDone());
    QSignalSpy news(m_c.sets.get(), &Ed3kSets::newVersion);
    const std::size_t listed = m_c.sets->list().size();
    const auto opened = m_c.sets->open(m_own->linkOf(m_fixedId));
    QVERIFY2(opened, qPrintable(opened ? QString() : opened.error()));
    QVERIFY(!opened->existed);
    QTRY_VERIFY_WITH_TIMEOUT(m_c.sets->info(opened->id)->members.size() == 5, 90000);
    const auto draft = m_c.sets->info(opened->id);
    QVERIFY(draft->draft && !draft->canUpdate);
    for (const auto& m : draft->members)
        QVERIFY(!m.skipped);
    QCOMPARE(m_c.sets->list().size(), listed);   // not followed yet
    QVERIFY(!m_c.sets->folder(opened->id));
    QCOMPARE(news.count(), 0);
    for (const auto& d : m_c.downloads->list())
        QVERIFY(d.owner != Ed3kSets::ownerOf(opened->id));

    Ed3kSets::Choice choice;
    choice.skipped = {QStringLiteral("skip me.bin")};
    choice.parentDir = QDir(m_files.path()).filePath(QStringLiteral("taken"));
    choice.category = 3;
    QVERIFY(m_c.sets->accept(opened->id, choice));
    QCOMPARE(m_c.sets->list().size(), listed + 1);
    const auto folder = m_c.sets->folder(opened->id);
    QVERIFY(folder);
    QCOMPARE(folder->files, 4);
    QCOMPARE(folder->size, std::uint64_t(90 * 1024 + 1 + 70 * 1024 + 2 + 40 * 1024));   // the cover once
    QCOMPARE(folder->dir, choice.parentDir + QStringLiteral("/Album"));
    for (const auto& d : m_c.downloads->list())
        if (d.owner == Ed3kSets::ownerOf(opened->id))
            QCOMPARE(d.category, 3);
    const auto here = [&](const QString& path) { return readFile(QDir(folder->dir).filePath(path)) == readFile(QDir(m_fixedDir).filePath(path)); };
    // the second cover is a copy of the first
    QTRY_VERIFY_WITH_TIMEOUT(here(QStringLiteral("cd1/01.bin")) && here(QStringLiteral("cd2/01.bin")) && here(QStringLiteral("cd1/cover.bin"))
                                 && here(QStringLiteral("cd2/cover.bin")),
                             120000);
    QVERIFY(!QFileInfo::exists(folder->dir + QStringLiteral("/skip me.bin")));
    // again: the one followed, no draft
    const auto again = m_c.sets->open(m_own->linkOf(m_fixedId));
    QVERIFY(again && again->existed && again->id == opened->id);
    // a draft dropped leaves nothing, the set that has the same manifest keeps it
    QVERIFY(m_c.sets->unfollow(opened->id));
}

// a .ed3kset file shows its files at once; by its root alone (a search row) it is fetched
void tst_Ed3kOwnSets::aFolderFileOpensWithoutItsAuthor()
{
    const auto file = m_own->fileOf(m_fixedId);
    QVERIFY(file);
    QVERIFY(!m_c.sets->openFile(QByteArray("ed3kset\x01junk", 12), QStringLiteral("x.ed3kset")));
    QByteArray broken = file->second;
    broken[broken.size() - 5] = char(broken[broken.size() - 5] ^ 1);   // its signature
    QVERIFY(!m_c.sets->openFile(broken, file->first));

    const auto opened = m_c.sets->openFile(file->second, file->first);
    QVERIFY2(opened, qPrintable(opened ? QString() : opened.error()));
    auto info = m_c.sets->info(opened->id);
    QCOMPARE(info->members.size(), std::size_t(5));
    QCOMPARE(info->title, QStringLiteral("Album"));
    QVERIFY(info->canUpdate);   // pinned here, its author may have newer ones
    // "Keep up to date": the changing link from then on
    Ed3kSets::Choice choice;
    choice.keepUpdated = true;
    choice.paused = true;
    QVERIFY(m_c.sets->accept(opened->id, choice));
    info = m_c.sets->info(opened->id);
    QVERIFY(!info->pinned && info->policy == Ed3kSets::Policy::Download && info->exts.isEmpty());
    for (const auto& d : m_c.downloads->list())
        if (d.owner == Ed3kSets::ownerOf(opened->id))
            QVERIFY(d.state == Ed3kDownloadInfo::State::Paused);
    QVERIFY(m_c.sets->unfollow(opened->id));

    // a fresh node knows root and size only
    QVERIFY(storesDone());
    ::ed3k::FileLink l;
    l.root = *m_own->manifestOf(m_fixedId);
    l.size = std::uint64_t(file->second.size());
    l.name = file->first.toStdString();
    const auto link = ::ed3k::writeFileLink(l);
    QVERIFY(link);
    const auto byRoot = m_c.sets->open(QString::fromStdString(*link));
    QVERIFY(byRoot);
    QTRY_VERIFY_WITH_TIMEOUT(m_c.sets->info(byRoot->id)->members.size() == 5, 90000);
    QVERIFY(m_c.sets->unfollow(byRoot->id));
}

// hidden-set.md: the link with `s` only from GetEd3kOwnSetLink; members sealed (§4.2)
void tst_Ed3kOwnSets::aHiddenSetsLinkComesOnlyFrom1148()
{
    const QString folder = QDir(m_files.path()).filePath(QStringLiteral("Private"));
    const QByteArray plain = payload(90 * 1024 + 1, 5);
    QVERIFY(writeFile(QDir(folder).filePath(QStringLiteral("p.bin")), plain));
    IpcMessage req(IpcMsgType::PublishEd3kOwnSet);
    req.append(folder);
    req.append(QCborArray{});
    req.append(QStringLiteral("Private"));
    req.append(qint64(2));
    QSignalSpy done(m_own.get(), &Ed3kOwnSets::versionDone);
    const IpcMessage r = ask(&Ed3kOwnSetsBridge::handleRequest, std::move(req));
    QVERIFY2(r.fieldBool(0), qPrintable(r.fieldMap(1).value(QStringLiteral("error")).toString()));
    const QString id = r.fieldMap(1).value(QStringLiteral("id")).toString();
    QVERIFY(r.fieldMap(1).value(QStringLiteral("link")).toString().isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 60000);
    QVERIFY(done.at(0).at(2).toBool());
    // the list carries no link for it
    const IpcMessage list = ask(&Ed3kOwnSetsBridge::handleRequest, IpcMessage(IpcMsgType::GetEd3kOwnSets));
    bool listed = false;
    for (const auto& v : list.fieldMap(1).value(QStringLiteral("sets")).toArray()) {
        const QCborMap m = v.toMap();
        if (m.value(QStringLiteral("id")).toString() != id)
            continue;
        listed = true;
        QCOMPARE(m.value(QStringLiteral("kind")).toInteger(), 2);
        QVERIFY(m.value(QStringLiteral("link")).toString().isEmpty());
    }
    QVERIFY(listed);
    IpcMessage linkReq(IpcMsgType::GetEd3kOwnSetLink);
    linkReq.append(id);
    const IpcMessage l = ask(&Ed3kOwnSetsBridge::handleRequest, std::move(linkReq));
    QVERIFY(l.fieldBool(0));
    const QString link = l.fieldMap(1).value(QStringLiteral("link")).toString();
    QVERIFY(link.contains(QStringLiteral("&s=")));
    QVERIFY(l.fieldMap(1).value(QStringLiteral("hidden")).toBool());
    // the member is shared sealed only, under its wire name
    QVERIFY(!m_own->sharesRoot(rootOf(plain)));
    const QDir sealedDir(QDir(m_own->setDir(id)).filePath(QStringLiteral(".sealed")));
    const QStringList sealed = sealedDir.entryList(QDir::Files);
    QCOMPARE(sealed.size(), 1);
    const QByteArray sealedBytes = readFile(sealedDir.filePath(sealed.at(0)));
    QCOMPARE(sealedBytes.size(), plain.size() + 12);
    QCOMPARE(QString::fromStdString(*::ed3k::sealedName(rootOf(sealedBytes))), sealed.at(0));
    QVERIFY(m_own->sharesRoot(rootOf(sealedBytes)));

    // a follower with the link opens it
    Follower d;
    QVERIFY(storesDone());
    QVERIFY(d.start(m_dd.path(), {nodeOf(m_b)}));
    QTRY_VERIFY_WITH_TIMEOUT(d.session->contactCount() > 0, 20000);
    const auto did = d.sets->follow(link, Ed3kSets::Policy::Download, QStringList{});
    QVERIFY2(did, qPrintable(did ? QString() : did.error()));
    QTRY_VERIFY_WITH_TIMEOUT(d.sets->info(*did)->seq == std::uint64_t(1), 90000);
    QTRY_VERIFY_WITH_TIMEOUT(readFile(QDir(d.sets->info(*did)->dir).filePath(QStringLiteral("p.bin"))) == plain, 120000);
    d.stop();
}

// subscription.md §8.1, §8.2: sold through SellEd3k kind 2 (target = the set id); members sealed
// into .sealed/, no plain root shared; a voucher holder opens one
void tst_Ed3kOwnSets::aPaidCatalogueIsSealedAndAPassHolderOpensIt()
{
    const QString folder = QDir(m_files.path()).filePath(QStringLiteral("Season"));
    const QByteArray plain = payload(150 * 1024 + 7, 9);
    QVERIFY(writeFile(QDir(folder).filePath(QStringLiteral("e.bin")), plain));
    const auto id = m_own->create(QStringLiteral("Season"), folder, {}, Ed3kOwnSets::Kind::Paid);
    QVERIFY2(id, qPrintable(id ? QString() : id.error()));
    // not published before it is sold
    QTest::qWait(200);
    QCOMPARE(m_own->info(*id)->seq, std::uint64_t(0));
    QVERIFY(!m_own->info(*id)->published);
    QVERIFY(!m_own->publishNewVersion(*id));

    IpcMessage sell(IpcMsgType::SellEd3k);
    sell.append(qint64(2));
    sell.append(*id);
    sell.append(QStringLiteral("Season"));
    sell.append(QCborMap{{QStringLiteral("price"), QStringLiteral("2 EUR")}});
    QSignalSpy done(m_own.get(), &Ed3kOwnSets::versionDone);
    const IpcMessage r = ask(&Ed3kPaidSellerBridge::handleRequest, std::move(sell));
    QVERIFY2(r.fieldBool(0), qPrintable(r.fieldMap(1).value(QStringLiteral("error")).toString()));
    const QString scope = r.fieldMap(1).value(QStringLiteral("scope")).toString();
    QCOMPARE(scope.size(), 32);
    QTRY_VERIFY_WITH_TIMEOUT(done.count() >= 1, 60000);
    QVERIFY(done.at(0).at(2).toBool());
    const auto info = m_own->info(*id);
    QCOMPARE(info->scope, scope);
    QVERIFY(info->sold);
    QCOMPARE(info->kind, Ed3kOwnSets::Kind::Paid);
    // the manifest: every member with the epoch, the offer in it (§8.2)
    const auto man = Ed3kSetManifest::parse(readBlob(QDir(QDir(stateDir(m_da.path())).filePath(QStringLiteral("own-sets"))).filePath(*id + QStringLiteral(".manifest"))));
    QVERIFY(man);
    QCOMPARE(int(man->files.size()), 1);
    QVERIFY(man->files.at(0).epoch.has_value());
    QCOMPARE(man->offer, m_seller->offerOf(scope));
    // sealed into .sealed/<wire name>; the plain file is not shared (SOURCE of the sealed one only)
    const QDir sealedDir(QDir(m_own->setDir(*id)).filePath(QStringLiteral(".sealed")));
    QCOMPARE(sealedDir.entryList(QDir::Files).size(), 1);
    const QByteArray sealedBytes = readFile(sealedDir.filePath(sealedDir.entryList(QDir::Files).at(0)));
    QCOMPARE(man->files.at(0).root, rootOf(sealedBytes));
    QVERIFY(m_own->sharesRoot(rootOf(sealedBytes)));
    QVERIFY(!m_own->sharesRoot(rootOf(plain)));

    // a stop is a newer offer: a new version carries it, the member kept (epoch, root)
    QSignalSpy again(m_own.get(), &Ed3kOwnSets::versionDone);
    QVERIFY(m_seller->stopSale(scope));
    QTRY_VERIFY_WITH_TIMEOUT(again.count() >= 1, 30000);
    QCOMPARE(m_own->info(*id)->seq, std::uint64_t(2));
    QVERIFY(m_own->info(*id)->stopped);
    const auto man2 = Ed3kSetManifest::parse(readBlob(QDir(QDir(stateDir(m_da.path())).filePath(QStringLiteral("own-sets"))).filePath(*id + QStringLiteral(".manifest"))));
    QVERIFY(man2);
    QCOMPARE(man2->files.at(0).root, man->files.at(0).root);
    QCOMPARE(man2->files.at(0).epoch, man->files.at(0).epoch);
    QCOMPARE(man2->offer, m_seller->offerOf(scope));
    QVERIFY(m_seller->resumeSale(scope));
    QTRY_VERIFY_WITH_TIMEOUT(m_own->info(*id)->seq == std::uint64_t(3), 30000);

    // E: a voucher (by hand, §9.3), then the catalogue's ordinary link
    Follower e;
    QVERIFY(storesDone());
    QVERIFY(e.start(m_de.path(), {nodeOf(m_b)}));
    QTRY_VERIFY_WITH_TIMEOUT(e.session->contactCount() > 0, 20000);
    const auto pass = m_seller->issuePass({scope}, std::nullopt, m_a.now().unixS + 7 * 86400);
    QVERIFY2(pass, qPrintable(pass ? QString() : pass.error()));
    QVERIFY(e.paid->addPassLink(*pass));
    const auto setId = e.sets->follow(info->link, Ed3kSets::Policy::Download, QStringList{});
    QVERIFY(setId);
    QTRY_VERIFY_WITH_TIMEOUT(e.sets->info(*setId)->seq == std::uint64_t(3), 90000);
    QCOMPARE(e.sets->info(*setId)->paidScope, scope);
    QVERIFY(e.paid->requestKeys(scope, sourceOf(m_a)));
    QTRY_VERIFY_WITH_TIMEOUT(readFile(QDir(e.sets->info(*setId)->dir).filePath(QStringLiteral("e.bin"))) == plain, 120000);
    // §8.1, hidden-set.md §4.3: no MEMBER record for a sealed member
    QCOMPARE(memberSets(*e.session, rootOf(sealedBytes)), 0);
    e.stop();
}

void tst_Ed3kOwnSets::theIpcListsPublishesAndRetitles()
{
    const QString file = QDir(m_files.path()).filePath(QStringLiteral("loose/one.bin"));
    QVERIFY(writeFile(file, payload(10 * 1024, 11)));
    IpcMessage req(IpcMsgType::PublishEd3kOwnSet);
    req.append(QString());
    req.append(QCborArray{file});
    req.append(QStringLiteral("Loose"));
    req.append(qint64(1));
    QSignalSpy done(m_own.get(), &Ed3kOwnSets::versionDone);
    const IpcMessage r = ask(&Ed3kOwnSetsBridge::handleRequest, std::move(req));
    QVERIFY(r.fieldBool(0));
    const QString id = r.fieldMap(1).value(QStringLiteral("id")).toString();
    QVERIFY(r.fieldMap(1).value(QStringLiteral("link")).toString().startsWith(QStringLiteral("ed3k:set?")));
    QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 60000);
    IpcMessage ctl(IpcMsgType::Ed3kOwnSetControl);
    ctl.append(qint64(3));
    ctl.append(id);
    ctl.append(QStringLiteral("Loose files"));
    QVERIFY(ask(&Ed3kOwnSetsBridge::handleRequest, std::move(ctl)).fieldBool(0));
    QTRY_COMPARE_WITH_TIMEOUT(done.count(), 2, 60000);
    const IpcMessage list = ask(&Ed3kOwnSetsBridge::handleRequest, IpcMessage(IpcMsgType::GetEd3kOwnSets));
    QVERIFY(list.fieldMap(1).value(QStringLiteral("running")).toBool());
    bool seen = false;
    for (const auto& v : list.fieldMap(1).value(QStringLiteral("sets")).toArray()) {
        const QCborMap m = v.toMap();
        if (m.value(QStringLiteral("id")).toString() == id) {
            seen = true;
            QCOMPARE(m.value(QStringLiteral("title")).toString(), QStringLiteral("Loose files"));
            QCOMPARE(m.value(QStringLiteral("seq")).toInteger(), 2);
            QCOMPARE(m.value(QStringLiteral("files")).toInteger(), 1);
        }
    }
    QVERIFY(seen);
    // an unknown id, an unknown action
    IpcMessage bad(IpcMsgType::Ed3kOwnSetControl);
    // was: bad.append(qint64(9)); (9 is now "remove a mount", multi-author-set.md)
    bad.append(qint64(99));
    bad.append(id);
    QVERIFY(!ask(&Ed3kOwnSetsBridge::handleRequest, std::move(bad)).fieldBool(0));
    IpcMessage none(IpcMsgType::GetEd3kOwnSetLink);
    none.append(QStringLiteral("00"));
    QVERIFY(!ask(&Ed3kOwnSetsBridge::handleRequest, std::move(none)).fieldBool(0));
}

// ed3k_set_unpublish: the head no longer signed, the files no longer shared; listed still
void tst_Ed3kOwnSets::unpublishEndsTheHead()
{
    const auto manifest = m_own->manifestOf(m_openId);
    QVERIFY(manifest);
    IpcMessage ctl(IpcMsgType::Ed3kOwnSetControl);
    ctl.append(qint64(2));
    ctl.append(m_openId);
    QVERIFY(ask(&Ed3kOwnSetsBridge::handleRequest, std::move(ctl)).fieldBool(0));
    QVERIFY(!m_own->info(m_openId)->published);
    QVERIFY(!m_own->manifestOf(m_openId));
    QVERIFY(!m_own->sharesRoot(*manifest));
    // the engine publishes it no more: a second unpublish finds nothing
    std::optional<::ed3k::Error> err;
    m_a.post([&](::ed3k::Engine& e, ::ed3k::Now now) {
        if (auto r = e.setUnpublish(now, *manifest); !r)
            err = r.error();
    });
    QCOMPARE(err, std::optional(::ed3k::Error::NotFound));
    // a new version brings it back
    QSignalSpy done(m_own.get(), &Ed3kOwnSets::versionDone);
    QVERIFY(m_own->publishNewVersion(m_openId));
    QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 60000);
    QVERIFY(m_own->info(m_openId)->published);
    QCOMPARE(m_own->info(m_openId)->seq, std::uint64_t(3));
}

// hops.md §1: an own set never lists files of both keys
void tst_Ed3kOwnSets::aSetOfFilesOfBothKeysIsRefused()
{
    const QString folder = QDir(m_files.path()).filePath(QStringLiteral("Mixed"));
    const QByteArray x = payload(70 * 1024 + 1, 11);
    const QByteArray y = payload(90 * 1024 + 2, 12);
    QVERIFY(writeFile(QDir(folder).filePath(QStringLiteral("x.bin")), x));
    QVERIFY(writeFile(QDir(folder).filePath(QStringLiteral("y.bin")), y));
    m_a.hide().record(rootOf(x), ::ed3k::KeyKind::Anon);
    m_a.hide().record(rootOf(y), ::ed3k::KeyKind::Node);
    const auto id = m_own->create(QStringLiteral("Mixed"), folder, {}, Ed3kOwnSets::Kind::Open);
    QVERIFY(id);
    QVERIFY(!waitVersion(*id));
    const auto info = m_own->info(*id);
    QVERIFY(info);
    QVERIFY(!info->published);
    QVERIFY(info->error.contains(QStringLiteral("anonymous key")));
    QVERIFY(info->offerKey.isEmpty());   // nothing to offer: move the files first
    QVERIFY(info->key.isEmpty());
}

// a published set (node key) whose new version lists a file of the anonymous key: refused, the
// anonymous key offered; moving there needs hiding (§1: nothing under it while off)
void tst_Ed3kOwnSets::aFileOfTheOtherKeyOffersThatKey()
{
    QCOMPARE(m_own->info(m_openId)->key, QStringLiteral("Node"));
    const QByteArray d = payload(60 * 1024 + 7, 13);
    QVERIFY(writeFile(QDir(m_folder).filePath(QStringLiteral("d.bin")), d));
    m_a.hide().record(rootOf(d), ::ed3k::KeyKind::Anon);
    const auto seq = m_own->info(m_openId)->seq;
    QVERIFY(m_own->publishNewVersion(m_openId));
    QVERIFY(!waitVersion(m_openId));
    auto info = m_own->info(m_openId);
    QCOMPARE(info->seq, seq);
    QCOMPARE(info->offerKey, QStringLiteral("Anonymous"));
    QVERIFY(info->error.contains(QStringLiteral("anonymous key")));
    // the offer over IPC: refused while hiding is off
    IpcMessage ctl(IpcMsgType::Ed3kOwnSetControl);
    ctl.append(qint64(4));
    ctl.append(m_openId);
    ctl.append(QStringLiteral("Anonymous"));
    const IpcMessage r = ask(&Ed3kOwnSetsBridge::handleRequest, std::move(ctl));
    QVERIFY(!r.fieldBool(0));
    // the file taken out again: published under the node key as before
    QVERIFY(QFile::remove(QDir(m_folder).filePath(QStringLiteral("d.bin"))));
    QVERIFY(m_own->publishNewVersion(m_openId));
    QVERIFY(waitVersion(m_openId));
    info = m_own->info(m_openId);
    QCOMPARE(info->seq, seq + 1);
    QVERIFY(info->offerKey.isEmpty());
}

// hiding: a new set of new files goes under the anonymous key (Ed3kHide::keyForUse): its
// manifest and members held there, none under the node key
void tst_Ed3kOwnSets::aHidingNodePublishesUnderTheAnonymousKey()
{
    QVERIFY(m_dd.isValid());
    Ed3kSession d;
    d.setHideSettings(Ed3kHideSettings{true, 1, 25});
    QVERIFY(d.start(loopback(m_dd.path())));
    QVERIFY(d.hide().hiding());
    Ed3kOwnSets own(d, m_dd.path());
    QVERIFY(own.isStarted());
    const QString folder = QDir(m_files.path()).filePath(QStringLiteral("Hidden"));
    const QByteArray z = payload(50 * 1024 + 3, 14);
    QVERIFY(writeFile(QDir(folder).filePath(QStringLiteral("z.bin")), z));
    QSignalSpy done(&own, &Ed3kOwnSets::versionDone);
    const auto id = own.create(QStringLiteral("Hidden"), folder, {}, Ed3kOwnSets::Kind::Open);
    QVERIFY(id);
    QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 60000);
    const auto info = own.info(*id);
    QVERIFY2(done.at(0).at(2).toBool(), qPrintable(info ? info->error : QString()));
    QCOMPARE(info->key, QStringLiteral("Anonymous"));
    const auto manifest = own.manifestOf(*id);
    QVERIFY(manifest);
    QCOMPARE(d.engine()->fileKey(*manifest).value_or(std::nullopt), std::optional(::ed3k::KeyKind::Anon));
    QCOMPARE(d.engine()->fileKey(rootOf(z)).value_or(std::nullopt), std::optional(::ed3k::KeyKind::Anon));
    QCOMPARE(d.hide().recorded(rootOf(z)), std::optional(::ed3k::KeyKind::Anon));
    // hiding off: the anonymous node took the set's shares along; nothing under the node key
    d.setHideSettings(Ed3kHideSettings{false, 1, 25});
    QVERIFY(!own.manifestOf(*id));
    QVERIFY(!d.engine()->fileKey(rootOf(z)).value_or(std::nullopt));
    own.stop();
    d.stop();
}

// hops.md §1: the set moves to its files' key with its files (unless held elsewhere)
void tst_Ed3kOwnSets::shareUnderKeyMovesTheFilesAlong()
{
    QTemporaryDir dir;
    Ed3kSession e;
    QVERIFY(e.start(loopback(dir.path())));
    Ed3kOwnSets own(e, dir.path());
    QVERIFY(own.isStarted());
    const QString folder = QDir(m_files.path()).filePath(QStringLiteral("Move"));
    const QByteArray x = payload(40 * 1024 + 5, 21);
    QVERIFY(writeFile(QDir(folder).filePath(QStringLiteral("x.bin")), x));
    QSignalSpy done(&own, &Ed3kOwnSets::versionDone);
    const auto id = own.create(QStringLiteral("Move"), folder, {}, Ed3kOwnSets::Kind::Open);
    QVERIFY(id);
    QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 60000);
    QVERIFY(done.at(0).at(2).toBool());
    QCOMPARE(own.info(*id)->key, QStringLiteral("Node"));
    QCOMPARE(e.hide().recorded(rootOf(x)), std::optional(::ed3k::KeyKind::Node));
    // hiding; a file of the anonymous key added: refused, that key offered
    e.setHideSettings(Ed3kHideSettings{true, 1, 25});
    QVERIFY(e.hide().hiding());
    const QByteArray y = payload(30 * 1024 + 9, 22);
    QVERIFY(writeFile(QDir(folder).filePath(QStringLiteral("y.bin")), y));
    e.hide().record(rootOf(y), ::ed3k::KeyKind::Anon);
    QVERIFY(own.publishNewVersion(*id));
    QTRY_COMPARE_WITH_TIMEOUT(done.count(), 2, 60000);
    QVERIFY(!done.at(1).at(2).toBool());
    QCOMPARE(own.info(*id)->offerKey, QStringLiteral("Anonymous"));
    // x.bin held elsewhere (Shared Files) under the node key: not moved
    own.setHeldElsewhere([&](const ::ed3k::Root& r) { return r == rootOf(x); });
    const auto refused = own.shareUnderKey(*id, ::ed3k::KeyKind::Anon);
    QVERIFY(!refused);
    QVERIFY(refused.error().contains(QStringLiteral("Shared Files")));
    QCOMPARE(own.info(*id)->key, QStringLiteral("Node"));
    // held nowhere else: x.bin moves along, the version goes out under the anonymous key
    own.setHeldElsewhere({});
    QVERIFY(own.shareUnderKey(*id, ::ed3k::KeyKind::Anon));
    QTRY_COMPARE_WITH_TIMEOUT(done.count(), 3, 60000);
    const auto info = own.info(*id);
    QVERIFY2(done.at(2).at(2).toBool(), qPrintable(info->error));
    QCOMPARE(info->key, QStringLiteral("Anonymous"));
    QCOMPARE(e.hide().recorded(rootOf(x)), std::optional(::ed3k::KeyKind::Anon));
    QCOMPARE(e.engine()->fileKey(rootOf(x)).value_or(std::nullopt), std::optional(::ed3k::KeyKind::Anon));
    QCOMPARE(e.engine()->fileKey(rootOf(y)).value_or(std::nullopt), std::optional(::ed3k::KeyKind::Anon));
    own.stop();
    e.stop();
}

// Ed3kOwnSets::setWatchFolders: a file added to the folder (or a new subfolder) publishes a
// new version; nothing while not watched
void tst_Ed3kOwnSets::aChangedFolderPublishesANewVersion()
{
    QTemporaryDir dir;
    Ed3kSession e;
    QVERIFY(e.start(loopback(dir.path())));
    Ed3kOwnSets own(e, dir.path());
    own.setWatchTimings(100, 500);
    own.setWatchFolders(true);
    const QString folder = QDir(m_files.path()).filePath(QStringLiteral("Watched"));
    QVERIFY(writeFile(QDir(folder).filePath(QStringLiteral("sub/w1.bin")), payload(20 * 1024 + 1, 31)));
    QVERIFY(writeFile(QDir(folder).filePath(QStringLiteral(".hidden/no.bin")), payload(1024, 32)));
    const auto id = own.create(QStringLiteral("Watched"), folder, {}, Ed3kOwnSets::Kind::Open);
    QVERIFY(id);
    QTRY_COMPARE_WITH_TIMEOUT(own.info(*id)->seq, std::uint64_t(1), 60000);
    QTRY_VERIFY_WITH_TIMEOUT(own.watchedDirs().contains(QDir(folder).filePath(QStringLiteral("sub"))), 5000);
    QVERIFY(own.watchedDirs().contains(QDir(folder).absolutePath()));
    QVERIFY(!own.watchedDirs().contains(QDir(folder).filePath(QStringLiteral(".hidden"))));
    QTest::qWait(1500);   // the watches settle (fseventsd)
    // a file added in a subfolder: version 2
    QVERIFY(writeFile(QDir(folder).filePath(QStringLiteral("sub/w2.bin")), payload(21 * 1024 + 2, 33)));
    QTRY_COMPARE_WITH_TIMEOUT(own.info(*id)->seq, std::uint64_t(2), 60000);
    QCOMPARE(own.info(*id)->files, 2);
    // a new subfolder: watched from now on, its file in version 3
    QVERIFY(writeFile(QDir(folder).filePath(QStringLiteral("new/w3.bin")), payload(22 * 1024 + 3, 34)));
    QTRY_COMPARE_WITH_TIMEOUT(own.info(*id)->seq, std::uint64_t(3), 60000);
    QTRY_VERIFY_WITH_TIMEOUT(own.watchedDirs().contains(QDir(folder).filePath(QStringLiteral("new"))), 5000);
    QCOMPARE(own.info(*id)->files, 3);
    // a change in a hidden folder: no version
    QVERIFY(writeFile(QDir(folder).filePath(QStringLiteral(".hidden/no2.bin")), payload(1024, 35)));
    QTest::qWait(2000);
    QCOMPARE(own.info(*id)->seq, std::uint64_t(3));
    // not watched: nothing
    own.setWatchFolders(false);
    QVERIFY(own.watchedDirs().isEmpty());
    QVERIFY(QFile::remove(QDir(folder).filePath(QStringLiteral("sub/w2.bin"))));
    QTest::qWait(2000);
    QCOMPARE(own.info(*id)->seq, std::uint64_t(3));
    // watched again: what changed meanwhile goes out
    own.setWatchFolders(true);
    QTRY_COMPARE_WITH_TIMEOUT(own.info(*id)->seq, std::uint64_t(4), 60000);
    QCOMPARE(own.info(*id)->files, 2);
    own.stop();
    e.stop();
}

// events of several sets at once: the scan of one does not drop the change found in another
void tst_Ed3kOwnSets::foldersChangedTogetherAllPublish()
{
    QTemporaryDir dir;
    Ed3kSession e;
    QVERIFY(e.start(loopback(dir.path())));
    Ed3kOwnSets own(e, dir.path());
    own.setWatchTimings(300, 1000);
    own.setWatchFolders(true);
    QStringList folders, ids;
    for (int i = 0; i < 4; ++i) {
        folders << QDir(m_files.path()).filePath(QStringLiteral("Together%1").arg(i));
        QVERIFY(writeFile(QDir(folders[i]).filePath(QStringLiteral("a.bin")), payload(20 * 1024 + i, char(61 + i))));
        const auto id = own.create(QStringLiteral("Together%1").arg(i), folders[i], {}, Ed3kOwnSets::Kind::Open);
        QVERIFY(id);
        ids << *id;
    }
    for (const QString& id : ids)
        QTRY_COMPARE_WITH_TIMEOUT(own.info(id)->seq, std::uint64_t(1), 60000);
    for (const QString& f : folders)
        QTRY_VERIFY_WITH_TIMEOUT(own.watchedDirs().contains(QDir(f).absolutePath()), 5000);
    QTest::qWait(1500);   // the watches settle (fseventsd)
    for (int i = 0; i < 4; ++i)
        QVERIFY(writeFile(QDir(folders[i]).filePath(QStringLiteral("b.bin")), payload(21 * 1024 + i, char(71 + i))));
    for (const QString& id : ids)
        QTRY_COMPARE_WITH_TIMEOUT(own.info(id)->seq, std::uint64_t(2), 10000);
    own.stop();
    e.stop();
}

QTEST_GUILESS_MAIN(tst_Ed3kOwnSets)
// multi-author-set.md §1: the owner names B's co-owner key; B joins with the invitation and
// publishes its own folder as the set (one signature, required 1); a follower takes B's version
void tst_Ed3kOwnSets::aCoOwnerPublishesTheSet()
{
    // B publishes here: its lookups need it connected (it only held records so far)
    connectB();
    QVERIFY(m_b.status().kadConnected);
    QTemporaryDir coDir;
    // seq is the key's clock reading (multi-author-set.md §1.1): with a random key B's version
    // is above A's for sure only ~5 min later
    const ::ed3k::Key32 coSeed = leastShiftedSecret();
    QVERIFY(coSeed != ::ed3k::Key32{});
    QVERIFY(replaceSecret(QDir(stateDir(coDir.path())).filePath(QStringLiteral("own-sets")), QStringLiteral("coowner.key"), coSeed));
    Ed3kOwnSets co(m_b, coDir.path());
    QVERIFY(co.isStarted());
    const QString coKey = co.coOwnerKey();
    QCOMPARE(coKey.size(), 52);
    QCOMPARE(co.coOwnerKey(), coKey);   // made once
    const auto coPublic = ::ed3k::keyPublic(coSeed);
    QVERIFY(coPublic);
    QCOMPARE(Ed3kNames::keyFromText(coKey), std::optional(*coPublic));   // the key put there
    const QString link = m_own->info(m_openId)->link;
    QVERIFY(!link.isEmpty());
    const std::uint64_t before = m_own->info(m_openId)->seq;
    auto r = m_own->setCoOwners(m_openId, {coKey});
    QVERIFY2(r, qPrintable(r ? QString() : r.error()));
    QVERIFY(waitVersion(m_openId));
    auto info = m_own->info(m_openId);
    QCOMPARE(info->coOwners.size(), 2);
    QVERIFY(!info->coOwned);
    // the link still names the owner; the version is at least the time
    QCOMPARE(info->link, link);
    QVERIFY(info->seq > before);
    const auto invite = m_own->coOwnerInvite(m_openId);
    QVERIFY(invite && invite->startsWith(QStringLiteral("ed3kgrant:")));
    // an invitation naming another key is refused
    QTemporaryDir otherDir;
    Ed3kOwnSets other(m_b, otherDir.path());
    QVERIFY(!other.joinCoOwner(*invite, QStringLiteral("x"), m_folder, {}));
    QVERIFY(!co.joinCoOwner(QStringLiteral("ed3kgrant:abc"), QStringLiteral("x"), m_folder, {}));

    const QString coFolder = QDir(m_files.path()).filePath(QStringLiteral("CoOwned"));
    QVERIFY(writeFile(QDir(coFolder).filePath(QStringLiteral("co.bin")), payload(40 * 1024 + 7, 41)));
    QSignalSpy done(&co, &Ed3kOwnSets::versionDone);
    // was: QTest::qWait(1100) (seq was the exact time); a reading goes on in steps of 30 s
    QTRY_VERIFY_WITH_TIMEOUT(::ed3k::seedClockReading(coSeed, m_b.now().unixS) > info->seq, 65000);
    const auto joined = co.joinCoOwner(*invite, QStringLiteral("Holiday"), coFolder, {});
    QVERIFY2(joined, qPrintable(joined ? QString() : joined.error()));
    QCOMPARE(*joined, m_openId);
    QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), 60000);
    QVERIFY(done.at(0).at(2).toBool());
    const auto coInfo = co.info(*joined);
    QVERIFY(coInfo && coInfo->coOwned && coInfo->published);
    QCOMPARE(coInfo->link, link);
    QVERIFY(coInfo->seq > info->seq);
    QCOMPARE(coInfo->files, 1);

    Follower d;
    QVERIFY(storesDone());
    QVERIFY(d.start(m_dd.path(), {nodeOf(m_a), nodeOf(m_b)}));
    QTRY_VERIFY_WITH_TIMEOUT(d.session->contactCount() > 1, 20000);
    const auto did = d.sets->follow(link, Ed3kSets::Policy::Download, QStringList{});
    QVERIFY2(did, qPrintable(did ? QString() : did.error()));
    // the newest version of either author: B's
    QTRY_VERIFY_WITH_TIMEOUT(d.sets->info(*did)->seq == coInfo->seq, 120000);
    QTRY_VERIFY_WITH_TIMEOUT(readFile(QDir(d.sets->info(*did)->dir).filePath(QStringLiteral("co.bin"))) == payload(40 * 1024 + 7, 41),
                             120000);
    d.stop();
    // one author again: the owner publishes without a grant next
    r = m_own->setCoOwners(m_openId, {});
    QVERIFY(r);
}

// §3: rules of open parts naming A's issuer key; a part made on B, certified by A, a follower
// finds it below the parts' folder
void tst_Ed3kOwnSets::aCertifiedPartIsSeenByAFollower()
{
    // a new set of A's with open parts
    const QString folder = QDir(m_files.path()).filePath(QStringLiteral("Guestbook"));
    QVERIFY(writeFile(QDir(folder).filePath(QStringLiteral("index.html")), payload(2 * 1024 + 1, 51)));
    const auto id = m_own->create(QStringLiteral("Guestbook"), folder, {}, Ed3kOwnSets::Kind::Open);
    QVERIFY(id);
    QVERIFY(waitVersion(*id));
    const QString issuer = m_own->issuerKey();
    QCOMPARE(issuer.size(), 52);
    Ed3kOwnSets::OpenRules rules;
    rules.dir = QStringLiteral("/guests/");
    rules.maxFiles = 4;
    rules.issuers.push_back(Ed3kOwnSets::IssuerRule{*Ed3kNames::keyFromText(issuer), QStringLiteral("club"), 0, 0});
    auto r = m_own->setOpen(*id, rules);
    QVERIFY2(r, qPrintable(r ? QString() : r.error()));
    QVERIFY(waitVersion(*id));
    QCOMPARE(m_own->info(*id)->open->dir, QStringLiteral("guests"));
    // a hidden set takes no parts
    const QString link = m_own->info(*id)->link;

    connectB();
    QVERIFY(m_b.status().kadConnected);
    // the part on B: its own key, then the certificate of that key
    QTemporaryDir partDir;
    Ed3kOwnSets author(m_b, partDir.path());
    const QString partFolder = QDir(m_files.path()).filePath(QStringLiteral("Visitor"));
    QVERIFY(writeFile(QDir(partFolder).filePath(QStringLiteral("hello.txt")), payload(1024 + 3, 52)));
    QVERIFY(!author.createPart(QStringLiteral("ed3k:set?s=abc"), {}, partFolder, {}));
    QSignalSpy done(&author, &Ed3kOwnSets::versionDone);
    const auto part = author.createPart(link, QStringLiteral("Hello"), partFolder, {});
    QVERIFY2(part, qPrintable(part ? QString() : part.error()));
    QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), 60000);
    QVERIFY(done.at(0).at(2).toBool());
    const QString authorKey = author.info(*part)->authorKey;
    QCOMPARE(authorKey.size(), 52);
    QCOMPARE(author.info(*part)->kind, Ed3kOwnSets::Kind::Part);
    // a certificate of another key is refused
    const auto wrong = m_own->issueCert(issuer, QStringLiteral("Alice"), 30);
    QVERIFY(wrong);
    QVERIFY(!author.setPartCert(*part, *wrong));
    const auto cert = m_own->issueCert(authorKey, QStringLiteral("Alice"), 30);
    QVERIFY2(cert, qPrintable(cert ? QString() : cert.error()));
    QVERIFY(cert->startsWith(QStringLiteral("ed3kcert:")));
    done.clear();
    r = author.setPartCert(*part, *cert);
    QVERIFY2(r, qPrintable(r ? QString() : r.error()));
    QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), 60000);
    QVERIFY(done.at(0).at(2).toBool());
    QCOMPARE(author.info(*part)->certName, QStringLiteral("Alice"));
    QCOMPARE(author.info(*part)->seq, std::uint64_t(2));

    // a follower of the set finds the part (its first version with rules searches them)
    QTemporaryDir followDir;
    Follower f;
    QVERIFY(storesDone());
    QVERIFY(f.start(followDir.path(), {nodeOf(m_a), nodeOf(m_b)}));
    QTRY_VERIFY_WITH_TIMEOUT(f.session->contactCount() > 1, 20000);
    const auto fid = f.sets->follow(link, Ed3kSets::Policy::Browse);
    QVERIFY2(fid, qPrintable(fid ? QString() : fid.error()));
    QTRY_VERIFY_WITH_TIMEOUT(!f.sets->info(*fid)->parts.empty(), 120000);
    const auto p = f.sets->info(*fid)->parts.front();
    QCOMPARE(p.seq, std::uint64_t(2));
    QCOMPARE(p.files, 1);
    f.stop();
}

// name.md §6.6: the user's yes to a post from a website: the files go into this node's part
// of the set (a new one at the first post, its own folder and key), a new version each time
void tst_Ed3kOwnSets::aPostFromAWebsiteBecomesAPart()
{
    const QString folder = QDir(m_files.path()).filePath(QStringLiteral("Board"));
    QVERIFY(writeFile(QDir(folder).filePath(QStringLiteral("index.html")), payload(1024 + 7, 61)));
    const auto id = m_own->create(QStringLiteral("Board"), folder, {}, Ed3kOwnSets::Kind::Open);
    QVERIFY(id);
    QVERIFY(waitVersion(*id));
    const auto set = Ed3kSets::openSetOf(m_own->info(*id)->link);
    QVERIFY(set);

    QTemporaryDir postDir;
    Ed3kOwnSets author(m_b, postDir.path());
    auto a = author.postAuthor(set->first, set->second);
    QVERIFY(a.canPost);
    QVERIFY(a.partId.isEmpty());
    QVERIFY(!a.key);
    // a path out of the folder is refused, nothing made
    QVERIFY(!author.post(set->first, set->second, QStringLiteral("My posts"), {{QStringLiteral("../evil.md"), "x"}}));
    QSignalSpy done(&author, &Ed3kOwnSets::versionDone);
    const auto part = author.post(set->first, set->second, QStringLiteral("My posts on Board"), {{QStringLiteral("notes/a.md"), "hi"}});
    QVERIFY2(part, qPrintable(part ? QString() : part.error()));
    QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), 60000);
    QVERIFY(done.at(0).at(2).toBool());
    QCOMPARE(author.info(*part)->kind, Ed3kOwnSets::Kind::Part);
    a = author.postAuthor(set->first, set->second);
    QCOMPARE(a.partId, *part);
    QVERIFY(a.key);
    QCOMPARE(a.keyText, author.info(*part)->authorKey);
    QCOMPARE(a.nextSeq, std::uint64_t(2));
    QCOMPARE(a.files.size(), std::size_t(1));
    QCOMPARE(a.files.at(QStringLiteral("notes/a.md")), std::uint64_t(2));
    // a second post adds to it (a posted path replacing the file there)
    done.clear();
    const auto again = author.post(set->first, set->second, {}, {{QStringLiteral("notes/a.md"), "hey"}, {QStringLiteral("b.md"), "b"}});
    QVERIFY2(again, qPrintable(again ? QString() : again.error()));
    QCOMPARE(*again, *part);
    QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), 60000);
    QVERIFY(done.at(0).at(2).toBool());
    a = author.postAuthor(set->first, set->second);
    QCOMPARE(a.files.size(), std::size_t(2));
    QCOMPARE(a.files.at(QStringLiteral("notes/a.md")), std::uint64_t(3));
    QCOMPARE(author.info(*part)->seq, std::uint64_t(2));
}

// multi-author-set.md §2: A hands the folder "photos" of its set to B's set (a version A's
// follower holds); a follower of A's set downloads B's file there; taken back: gone again
void tst_Ed3kOwnSets::aHandedOverFolderIsDownloadedAndTakenBack()
{
    connectB();
    QVERIFY(m_b.status().kadConnected);
    // B's set
    QTemporaryDir subDir;
    Ed3kOwnSets sub(m_b, subDir.path());
    const QString subFolder = QDir(m_files.path()).filePath(QStringLiteral("Photos"));
    QVERIFY(writeFile(QDir(subFolder).filePath(QStringLiteral("p1.bin")), payload(30 * 1024 + 9, 71)));
    QSignalSpy subDone(&sub, &Ed3kOwnSets::versionDone);
    const auto subId = sub.create(QStringLiteral("Photos"), subFolder, {}, Ed3kOwnSets::Kind::Open);
    QVERIFY(subId);
    QTRY_VERIFY_WITH_TIMEOUT(!subDone.isEmpty(), 60000);
    QVERIFY(subDone.at(0).at(2).toBool());
    const QString subLink = sub.info(*subId)->link;

    // A's set
    const QString hubFolder = QDir(m_files.path()).filePath(QStringLiteral("Hub"));
    QVERIFY(writeFile(QDir(hubFolder).filePath(QStringLiteral("readme.txt")), payload(2 * 1024 + 5, 72)));
    const auto hub = m_own->create(QStringLiteral("Hub"), hubFolder, {}, Ed3kOwnSets::Kind::Open);
    QVERIFY(hub);
    QVERIFY(waitVersion(*hub));
    const std::uint64_t before = m_own->info(*hub)->seq;

    // refused: no version of B's set held here, no name, no open set's link, not A's set
    m_own->setHeldVersion({});
    QVERIFY(!m_own->addMount(*hub, QStringLiteral("photos"), subLink, 0, 0));
    QVERIFY(!m_own->addMount(*hub, QStringLiteral("photos"), QStringLiteral("ed3k:set?s=abc"), 0, 0));
    QVERIFY(!m_own->addMount(QStringLiteral("00"), QStringLiteral("photos"), subLink, 0, 0));
    // A follows B's set (its own follower stands in for A's Ed3kSets: the version is the same)
    QTemporaryDir heldDir;
    Follower held;
    QVERIFY(storesDone());
    QVERIFY(held.start(heldDir.path(), {nodeOf(m_a), nodeOf(m_b)}));
    QTRY_VERIFY_WITH_TIMEOUT(held.session->contactCount() > 1, 20000);
    const auto heldId = held.sets->follow(subLink, Ed3kSets::Policy::Browse);
    QVERIFY2(heldId, qPrintable(heldId ? QString() : heldId.error()));
    // Browse: the version waits for the user's yes
    QTRY_VERIFY_WITH_TIMEOUT(held.sets->info(*heldId)->pendingSeq.has_value(), 120000);
    QVERIFY(held.sets->applyVersion(*heldId));
    QTRY_VERIFY_WITH_TIMEOUT(held.sets->info(*heldId)->seq.has_value(), 60000);
    m_own->setHeldVersion([&held](const ::ed3k::Key32& key, const QByteArray& id) -> std::optional<Ed3kOwnSets::HeldVersion> {
        const auto v = held.sets->heldVersion(key, id);
        if (!v)
            return std::nullopt;
        return Ed3kOwnSets::HeldVersion{v->root, v->size, v->files, v->total};
    });
    QVERIFY(!m_own->addMount(*hub, QStringLiteral("//"), subLink, 0, 0));
    auto r = m_own->addMount(*hub, QStringLiteral("/photos/"), subLink, 0, 0);
    QVERIFY2(r, qPrintable(r ? QString() : r.error()));
    QVERIFY(waitVersion(*hub));
    auto info = m_own->info(*hub);
    QVERIFY(info->seq > before);
    QCOMPARE(info->mounts.size(), std::size_t(1));
    QCOMPARE(info->mounts.front().path, QStringLiteral("photos"));
    QCOMPARE(info->files, 1);   // A's own; B's are B's

    // a follower of A's set gets B's file below photos/
    QTemporaryDir followDir;
    Follower f;
    QVERIFY(storesDone());
    QVERIFY(f.start(followDir.path(), {nodeOf(m_a), nodeOf(m_b)}));
    QTRY_VERIFY_WITH_TIMEOUT(f.session->contactCount() > 1, 20000);
    const auto fid = f.sets->follow(info->link, Ed3kSets::Policy::Download, QStringList{});
    QVERIFY2(fid, qPrintable(fid ? QString() : fid.error()));
    QTRY_VERIFY_WITH_TIMEOUT(f.sets->info(*fid)->seq == info->seq, 120000);
    const QString dir = f.sets->info(*fid)->dir;
    QTRY_VERIFY_WITH_TIMEOUT(readFile(QDir(dir).filePath(QStringLiteral("readme.txt"))) == payload(2 * 1024 + 5, 72), 120000);
    QTRY_VERIFY_WITH_TIMEOUT(readFile(QDir(dir).filePath(QStringLiteral("photos/p1.bin"))) == payload(30 * 1024 + 9, 71), 120000);

    // taken back: a new version without it; the follower's member list loses B's file
    r = m_own->removeMount(*hub, QStringLiteral("photos"));
    QVERIFY2(r, qPrintable(r ? QString() : r.error()));
    QVERIFY(waitVersion(*hub));
    info = m_own->info(*hub);
    QVERIFY(info->mounts.empty());
    // a follower searches the head every 1 to 6 h: it starts again under a new node key (as
    // aNewVersionIsSeenByTheFollower)
    f.stop();
    QVERIFY(QFile::remove(QDir(stateDir(followDir.path())).filePath(QStringLiteral("node.key"))));
    QVERIFY(storesDone());
    QVERIFY(f.start(followDir.path(), {nodeOf(m_a), nodeOf(m_b)}));
    QTRY_VERIFY_WITH_TIMEOUT(f.session->contactCount() > 1, 20000);
    QTRY_VERIFY_WITH_TIMEOUT(f.sets->info(*fid)->seq == info->seq, 120000);
    const auto members = f.sets->info(*fid)->members;
    QVERIFY(std::ranges::none_of(members, [](const auto& m) { return m.path.startsWith(QStringLiteral("photos/")); }));
    QVERIFY(m_own->removeMount(*hub, QStringLiteral("photos")));   // none there: nothing to do
    m_own->setHeldVersion({});
    f.stop();
    held.stop();
    sub.stop();
}

#include "tst_Ed3kOwnSets.moc"

