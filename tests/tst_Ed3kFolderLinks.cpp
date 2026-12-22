/// @file tst_Ed3kFolderLinks.cpp
/// @brief SET records of folder links (hoster.md §4, §4.2): published once every link is held or
/// gone, found by another node (three loopback nodes, the middle one stores), ended when the
/// folder changes or links are held back, expanded again without asking the user. And the other
/// side (Ed3kFolderLookup): whose list wins, what is kept, who is blamed.

#include "Ed3kFolderLinks.h"
#include "Ed3kFolderLookup.h"
#include "Ed3kLocalSharer.h"
#include "Ed3kSession.h"
#include "utils/BackgroundFileWriter.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QSignalSpy>
#include <QTest>
#include <QUrl>

#include <deque>
#include <memory>
#include <set>

using namespace eMule;
using namespace eMule::ed3k;

namespace {

const QString kFolder = QStringLiteral("https://hoster.example/folder/1");

QString linkOf(int n)
{
    return QStringLiteral("https://hoster.example/file/%1").arg(n);
}

ResolverLink link(int n, const QString& name)
{
    return ResolverLink{linkOf(n), name, QStringLiteral("hoster.example"), 0, QStringLiteral("Show")};
}

Ed3kSettings loopback(const QString& dir)
{
    Ed3kSettings s;
    s.configDir = dir;
    s.udpPort = 0;
    s.bindAddress = QHostAddress::LocalHost;
    s.network = QStringLiteral("ed3k test");
    s.forceOpen = true;
    return s;
}

/// Answers expand() with the next of answers; none left: nothing comes.
class FakeResolver : public Ed3kResolver {
public:
    std::deque<QList<ResolverEvent>> answers;
    QStringList expanded;
    QStringList puzzles;   ///< what puzzles were answered with
    int codes = 0;

    bool available() const override { return true; }
    QString unavailableReason() const override { return {}; }
    QString description() const override { return QStringLiteral("fake"); }
    TaskId match(const QString&) override { return next++; }
    TaskId expand(const QString& url) override
    {
        expanded << url;
        const TaskId t = next++;
        if (!answers.empty()) {
            const QList<ResolverEvent> list = answers.front();
            answers.pop_front();
            QTimer::singleShot(0, this, [this, t, list] {
                for (const ResolverEvent& e : list)
                    emit taskEvent(t, e);
            });
        }
        return t;
    }
    TaskId check(const QString&, const std::optional<ResolverAccount>&) override { return next++; }
    TaskId openContainer(const QString&) override { return next++; }
    TaskId open(const QString&, const std::optional<ResolverAccount>&, const QString&, std::uint64_t) override { return next++; }
    TaskId accountCheck(const QString&, const ResolverAccount&) override { return next++; }
    TaskId sites(const QString&) override { return next++; }
    TaskId setSolverAccounts(const QList<SolverAccount>&) override { return next++; }
    TaskId solveTest(const QString&, const QString&, const QByteArray&) override { return next++; }
    void answerPuzzle(std::uint64_t, const QString& a) override { puzzles << QStringLiteral("[%1]").arg(a); }
    void answerCode(TaskId, const QString&) override { ++codes; }
    void cancel(TaskId) override {}
    void setAskPuzzles(bool) override {}
    void setProxy(const QString&) override {}

private:
    TaskId next = 1;
};

ResolverEvent eventOf(ResolverEvent::Kind kind, const QList<ResolverLink>& links = {})
{
    ResolverEvent e;
    e.kind = kind;
    e.links = links;
    return e;
}

/// A running node that holds two files, and the folder links on it.
struct Rig {
    QTemporaryDir dir;
    Ed3kSession node;
    std::unique_ptr<test::LocalSharer> local;
    std::unique_ptr<Ed3kFolderLinks> folders;
    QHash<QString, Ed3kHosterJoin::LinkFile> files;

    bool start()
    {
        if (!dir.isValid() || !node.start(loopback(dir.path())))
            return false;
        local = std::make_unique<test::LocalSharer>(node, dir.path());
        local->start();
        make();
        return true;
    }
    void make()
    {
        folders = std::make_unique<Ed3kFolderLinks>(node, dir.path());
        folders->setFiles([this] { return files; });
        folders->setConfig(true, true);
        folders->loadAsync();
        folders->start();
    }
    /// Link @p n delivers a file held here.
    ::ed3k::Root hold(int n, const QString& name)
    {
        const QByteArray data(1000 + n, char('a' + n));
        const QString path = dir.filePath(name);
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size() || !local->shareFile(path, data))
            return {};
        const auto h = test::localHashOf(data);
        files.insert(linkOf(n), {h.root, h.size, name, false, false});
        return h.root;
    }
    QString saved() const { return dir.filePath(QStringLiteral("ed3k/hoster/folders.json")); }
    ~Rig()
    {
        if (folders)
            folders->stop();
        folders.reset();
        local.reset();
        node.stop();
        BackgroundFileWriter::instance().flush();
    }
};

} // namespace

class tst_Ed3kFolderLinks : public QObject {
    Q_OBJECT

private slots:
    void publishedOnceEveryLinkIsHeldOrGone();
    void ignoresWhatIsNoFolder();
    void endsWhenTheFolderChanges();
    void subfoldersKept();
    void endsWhenItIsNoFolderAnyMore();
    void heldBackLinksEndIt();
    void expandedAgainWithoutTheUser();
    void survivesARestart();
    void anotherNodeFindsTheFiles();
    void ownListWins();
    void laterListLeavesTheOwnOne();
    void bannedPublishersStayBanned();
    void publishedListWithoutAnOwnOne();
    void malformedListIsBlamed();
    void falseClaimIsBlamed();
    void foundFilesSurviveARestart();
};

void tst_Ed3kFolderLinks::publishedOnceEveryLinkIsHeldOrGone()
{
    Rig r;
    QVERIFY(r.start());
    r.folders->noteExpanded(kFolder, {link(1, QStringLiteral("a.bin")), link(2, QStringLiteral("b.bin")), link(3, QStringLiteral("c.bin"))});
    QVERIFY(r.hold(1, QStringLiteral("a.bin")) != ::ed3k::Root{});
    QVERIFY(r.hold(2, QStringLiteral("b.bin")) != ::ed3k::Root{});
    r.folders->touch();
    QTest::qWait(3000);
    QVERIFY(!r.folders->published(kFolder));   // the third is missing

    r.folders->onLinkChecked(linkOf(3), Ed3kHosterJoin::LinkStatus::Offline);
    QTRY_VERIFY_WITH_TIMEOUT(r.folders->published(kFolder), 10000);
    // §4.2: exactly the canonical manifest of the two
    std::vector<::ed3k::FolderMember> members;
    for (int n : {2, 1}) {
        const auto f = r.files.value(linkOf(n));
        members.push_back({::ed3k::ContentEntry{f.name.toStdString(), f.size, *f.root}, {linkOf(n).toStdString()}});
    }
    const auto manifest = ::ed3k::folderManifest(members);
    QVERIFY(manifest);
    QVERIFY(*r.folders->published(kFolder) == manifest->root);

    // §4: a member whose link is no longer confirmed
    r.files.remove(linkOf(1));
    r.folders->touch();
    QTRY_VERIFY_WITH_TIMEOUT(!r.folders->published(kFolder), 10000);
}

void tst_Ed3kFolderLinks::ignoresWhatIsNoFolder()
{
    Rig r;
    QVERIFY(r.start());
    r.folders->noteExpanded(linkOf(1), {link(1, QStringLiteral("a.bin"))});   // a file's own link
    r.folders->noteExpanded(kFolder, {});
    ResolverLink video = link(2, QStringLiteral("v.mp4"));
    video.variants.push_back({linkOf(2), QStringLiteral("1080p"), QStringLiteral("v.mp4"), 1080});
    r.folders->noteExpanded(kFolder, {video});
    r.folders->noteExpanded(QStringLiteral("https://user:secret@hoster.example/folder/2"), {link(1, QStringLiteral("a.bin"))});
    QCOMPARE(r.folders->folders(), 0);
    r.folders->save();
    BackgroundFileWriter::instance().flush();
    QVERIFY(!QFile::exists(r.saved()));   // nothing kept: no file made
}

void tst_Ed3kFolderLinks::endsWhenTheFolderChanges()
{
    Rig r;
    QVERIFY(r.start());
    r.hold(1, QStringLiteral("a.bin"));
    r.hold(2, QStringLiteral("b.bin"));
    r.folders->noteExpanded(kFolder, {link(1, QStringLiteral("a.bin")), link(2, QStringLiteral("b.bin"))});
    QTRY_VERIFY_WITH_TIMEOUT(r.folders->published(kFolder), 10000);
    const auto first = *r.folders->published(kFolder);
    // the same list: stays
    r.folders->noteExpanded(kFolder, {link(2, QStringLiteral("b.bin")), link(1, QStringLiteral("a.bin"))});
    QVERIFY(r.folders->published(kFolder) == first);
    // a file more: ended at once, the new one once that is held too
    r.folders->noteExpanded(kFolder, {link(1, QStringLiteral("a.bin")), link(2, QStringLiteral("b.bin")), link(3, QStringLiteral("c.bin"))});
    QVERIFY(!r.folders->published(kFolder));
    r.hold(3, QStringLiteral("c.bin"));
    r.folders->touch();
    QTRY_VERIFY_WITH_TIMEOUT(r.folders->published(kFolder), 10000);
    QVERIFY(*r.folders->published(kFolder) != first);
}

void tst_Ed3kFolderLinks::subfoldersKept()
{
    Rig r;
    QVERIFY(r.start());
    r.hold(1, QStringLiteral("a.bin"));
    r.hold(2, QStringLiteral("b.bin"));
    r.hold(3, QStringLiteral("c.bin"));
    // one name in two subfolders; a slash within a name or a level is none
    ResolverLink b = link(2, QStringLiteral("a.bin"));
    b.dir = {QStringLiteral("Disc 1"), QStringLiteral("Extras")};
    ResolverLink c = link(3, QStringLiteral("c/d.bin"));
    c.dir = {QStringLiteral("x/y"), QString()};
    r.folders->noteExpanded(kFolder, {link(1, QStringLiteral("a.bin")), b, c});
    QTRY_VERIFY_WITH_TIMEOUT(r.folders->published(kFolder), 10000);
    std::vector<::ed3k::FolderMember> members;
    for (const auto& [n, path] : {std::pair{1, "a.bin"}, {2, "Disc 1/Extras/a.bin"}, {3, "x_y/c_d.bin"}}) {
        const auto f = r.files.value(linkOf(n));
        members.push_back({::ed3k::ContentEntry{path, f.size, *f.root}, {linkOf(n).toStdString()}});
    }
    const auto manifest = ::ed3k::folderManifest(members);
    QVERIFY(manifest);
    QVERIFY(*r.folders->published(kFolder) == manifest->root);

    // kept over a restart
    r.folders->save();
    r.folders->stop();
    r.folders.reset();
    BackgroundFileWriter::instance().flush();
    r.make();
    QTRY_VERIFY_WITH_TIMEOUT(r.folders->published(kFolder), 10000);
    QVERIFY(*r.folders->published(kFolder) == manifest->root);

    // a level that leads out of the folder: no manifest
    b.dir = {QStringLiteral("..")};
    r.folders->noteExpanded(kFolder, {link(1, QStringLiteral("a.bin")), b, c});
    QTRY_VERIFY_WITH_TIMEOUT(!r.folders->published(kFolder), 10000);
}

void tst_Ed3kFolderLinks::endsWhenItIsNoFolderAnyMore()
{
    Rig r;
    QVERIFY(r.start());
    r.hold(1, QStringLiteral("a.bin"));
    ResolverLink video = link(1, QStringLiteral("a.bin"));
    video.variants.push_back({linkOf(1), QStringLiteral("1080p"), QStringLiteral("a.bin"), 1080});
    ResolverLink login = link(1, QStringLiteral("a.bin"));
    login.url = QStringLiteral("https://user:secret@hoster.example/file/1");
    for (const ResolverLink& now : {video, login}) {
        r.folders->noteExpanded(kFolder, {link(1, QStringLiteral("a.bin"))});
        QTRY_VERIFY_WITH_TIMEOUT(r.folders->published(kFolder), 10000);
        r.folders->noteExpanded(kFolder, {now});
        QVERIFY(!r.folders->published(kFolder));
        QCOMPARE(r.folders->folders(), 0);
    }
}

void tst_Ed3kFolderLinks::heldBackLinksEndIt()
{
    Rig r;
    QVERIFY(r.start());
    r.hold(1, QStringLiteral("a.bin"));
    r.folders->setConfig(false, true);
    r.folders->noteExpanded(kFolder, {link(1, QStringLiteral("a.bin"))});
    QTest::qWait(3000);
    QVERIFY(!r.folders->published(kFolder));
    r.folders->setConfig(true, true);
    QTRY_VERIFY_WITH_TIMEOUT(r.folders->published(kFolder), 10000);
    r.folders->setConfig(false, true);
    QVERIFY(!r.folders->published(kFolder));
    QCOMPARE(r.folders->folders(), 1);
}

void tst_Ed3kFolderLinks::expandedAgainWithoutTheUser()
{
    using K = ResolverEvent::Kind;
    Rig r;
    QVERIFY(r.start());
    FakeResolver resolver;
    r.folders->setResolver(&resolver);
    r.hold(1, QStringLiteral("a.bin"));
    r.folders->noteExpanded(kFolder, {link(1, QStringLiteral("a.bin"))});
    QTRY_VERIFY_WITH_TIMEOUT(r.folders->published(kFolder), 10000);
    QVERIFY(resolver.expanded.isEmpty());   // not due

    // a puzzle: turned down, can't tell, the record stays
    ResolverEvent puzzle = eventOf(K::Puzzle);
    puzzle.puzzle = 7;
    ResolverEvent needs = eventOf(K::NeedsUser);
    needs.text = QStringLiteral("puzzle");
    resolver.answers.push_back({puzzle, needs});
    r.folders->setTimesForTests(0, 3600 * 1000);
    r.folders->touch();
    QTRY_COMPARE_WITH_TIMEOUT(resolver.puzzles, QStringList{QStringLiteral("[]")}, 10000);
    QCOMPARE(resolver.expanded, QStringList{kFolder});
    QTest::qWait(3000);
    QCOMPARE(resolver.expanded.size(), 1);   // not at once again
    QVERIFY(r.folders->published(kFolder));

    // gone at the hoster: ended and forgotten
    resolver.answers.push_back({eventOf(K::Gone)});
    r.folders->setTimesForTests(0, 0);
    r.folders->noteExpanded(kFolder, {link(1, QStringLiteral("a.bin"))});   // clears the wait
    QTRY_COMPARE_WITH_TIMEOUT(r.folders->folders(), 0, 10000);
    QVERIFY(!r.folders->published(kFolder));
}

void tst_Ed3kFolderLinks::survivesARestart()
{
    Rig r;
    QVERIFY(r.start());
    r.hold(1, QStringLiteral("a.bin"));
    r.folders->noteExpanded(kFolder, {link(1, QStringLiteral("a.bin")), link(2, QStringLiteral("b.bin"))});
    r.folders->onLinkChecked(linkOf(2), Ed3kHosterJoin::LinkStatus::Offline);
    QTRY_VERIFY_WITH_TIMEOUT(r.folders->published(kFolder), 10000);
    const auto root = *r.folders->published(kFolder);
    r.folders->save();
    r.folders->stop();
    r.folders.reset();
    BackgroundFileWriter::instance().flush();
    QVERIFY(QFile::exists(r.saved()));
    r.make();
    QTRY_VERIFY_WITH_TIMEOUT(r.folders->published(kFolder), 10000);
    QVERIFY(*r.folders->published(kFolder) == root);
}

void tst_Ed3kFolderLinks::anotherNodeFindsTheFiles()
{
    Rig a;
    QVERIFY(a.start());
    QTemporaryDir db, dc;
    Ed3kSession b, c;
    QVERIFY(b.start(loopback(db.path())));
    QVERIFY(c.start(loopback(dc.path())));
    // A and C know B: the record is stored there, the lookup asks there
    const ::ed3k::Node bNode{*b.nodeId(), ::ed3k::Address::v4(127, 0, 0, 1, b.udpPort())};
    for (Ed3kSession* s : {&a.node, &c})
        s->post([&](::ed3k::Engine& e, ::ed3k::Now now) { (void)e.bootstrap(now, std::span<const ::ed3k::Node>{&bNode, 1}); });
    QTRY_VERIFY_WITH_TIMEOUT(a.node.contactCount() > 0 && c.contactCount() > 0, 20000);

    a.hold(1, QStringLiteral("a.bin"));
    a.hold(2, QStringLiteral("b.bin"));
    a.folders->noteExpanded(kFolder, {link(1, QStringLiteral("a.bin")), link(2, QStringLiteral("b.bin"))});
    QTRY_VERIFY_WITH_TIMEOUT(a.folders->published(kFolder), 10000);

    const auto id = ::ed3k::linkId(kFolder.toStdString());
    QVERIFY(id);
    std::uint32_t search = 0;
    std::uint32_t roots = 0;
    bool answered = false;
    connect(&c, &Ed3kSession::eventPolled, this, [&](const PolledEvent& ev, bool*) {
        if (const auto* f = std::get_if<::ed3k::event::AliasFound>(ev.ev); f && f->search == search) {
            roots = f->roots;
            answered = true;
        }
    });
    // the record needs a moment to be stored at B: ask again until found
    for (int attempt = 0; attempt < 8 && roots == 0; ++attempt) {
        answered = false;
        c.post([&](::ed3k::Engine& e, ::ed3k::Now now) {
            search = e.aliasSearchStart(now, "url", std::span<const std::uint8_t>{id->data(), id->size()}, ED3K_REL_SET).value_or(0);
        });
        QTRY_VERIFY_WITH_TIMEOUT(answered, 90000);   // a tiny network starts lookups after ~45 s
        if (roots == 0)
            QTest::qWait(1000);
    }
    QCOMPARE(roots, 1u);
    const auto hit = c.engine()->aliasSearchNext(search);
    QVERIFY(hit && *hit);
    QVERIFY((*hit)->root == *a.folders->published(kFolder));
    QCOMPARE((*hit)->setFiles, 2u);

    // the same through the lookup: the manifest is fetched from A, the hoster gave no list
    Ed3kFolderLookup lookup(c, dc.path());
    lookup.setEnabled(true);
    lookup.start();
    lookup.setTimesForTests(1500, 90000, 60000);
    std::optional<QList<ResolverLink>> links;
    QVERIFY(lookup.listFor(kFolder, [&links](const QList<ResolverLink>& l) { links = l; }));
    QTRY_VERIFY_WITH_TIMEOUT(links, 150000);
    QCOMPARE(links->size(), 2);
    QCOMPARE(links->at(0).url, linkOf(1));
    QCOMPARE(links->at(0).name, QStringLiteral("a.bin"));
    QCOMPARE(links->at(1).package, QStringLiteral("Show"));
    const auto known = lookup.knownFile(linkOf(2));
    QVERIFY(known);
    QVERIFY(known->root == *a.files.value(linkOf(2)).root);
    QVERIFY(!known->publishers.empty());
    lookup.stop();
    c.stop();
    b.stop();
}

namespace {

/// A node with a lookup on it; the records come from the test.
struct LookupRig {
    QTemporaryDir dir;
    Ed3kSession node;
    std::unique_ptr<Ed3kFolderLookup> lookup;

    bool start()
    {
        if (!dir.isValid() || !node.start(loopback(dir.path())))
            return false;
        make();
        return true;
    }
    void make()
    {
        lookup = std::make_unique<Ed3kFolderLookup>(node, dir.path());
        lookup->setEnabled(true);
        lookup->loadAsync();
        lookup->start();
    }
    [[nodiscard]] bool banned(const ::ed3k::Key32& key) { return node.engine()->aliasUnban(key); }
    ~LookupRig()
    {
        lookup.reset();
        node.stop();
        BackgroundFileWriter::instance().flush();
    }
};

::ed3k::Key32 keyOf(int n)
{
    ::ed3k::Key32 key{};
    key.fill(std::uint8_t(n));
    return key;
}

/// A folder manifest: file n has the links of @p files[n].
QByteArray manifestOf(const QList<QStringList>& files)
{
    std::vector<::ed3k::FolderMember> members;
    for (int i = 0; i < files.size(); ++i) {
        ::ed3k::FolderMember m;
        m.entry.path = "f" + std::to_string(i) + ".bin";
        m.entry.size = std::uint64_t(1000 + i);
        m.entry.root.bytes[0] = std::uint8_t(i + 1);
        for (const QString& l : files[i])
            m.links.push_back(l.toStdString());
        members.push_back(std::move(m));
    }
    const auto manifest = ::ed3k::folderManifest(members);
    return manifest ? QByteArray(reinterpret_cast<const char*>(manifest->file.data()), qsizetype(manifest->file.size())) : QByteArray();
}

} // namespace

void tst_Ed3kFolderLinks::ownListWins()
{
    LookupRig r;
    QVERIFY(r.start());
    const auto key = keyOf(1);
    QSignalSpy spy(r.lookup.get(), &Ed3kFolderLookup::filesKnown);
    // lists link 1 (spelled otherwise), and link 9 the hoster does not show
    r.lookup->manifestForTests(kFolder, manifestOf({{QStringLiteral("http://www.hoster.example/file/1")}, {linkOf(9)}}), {key});
    r.lookup->expanded(kFolder, {link(1, QStringLiteral("a.bin")), link(2, QStringLiteral("b.bin"))});
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.first().first().toStringList(), QStringList{linkOf(1)});
    const auto known = r.lookup->knownFile(linkOf(1));
    QVERIFY(known && known->ownLink);
    QCOMPARE(known->size, 1000u);
    QVERIFY(!r.lookup->knownFile(linkOf(2)));
    QVERIFY(!r.lookup->knownFile(linkOf(9)));   // not of the hoster's list: not used
    QVERIFY(!r.banned(key));                    // and nobody blamed for it
    QCOMPARE(r.lookup->jobs(), 0);
}

void tst_Ed3kFolderLinks::laterListLeavesTheOwnOne()
{
    LookupRig r;
    QVERIFY(r.start());
    r.lookup->manifestForTests(kFolder, manifestOf({{linkOf(1)}}), {keyOf(1)});
    r.lookup->expanded(kFolder, {link(1, QStringLiteral("a.bin"))});
    const auto own = r.lookup->knownFile(linkOf(1));
    QVERIFY(own && own->ownLink);
    // a dead folder's list names the same link with another file
    const QString dead = QStringLiteral("https://hoster.example/folder/9");
    r.lookup->manifestForTests(dead, manifestOf({{linkOf(5)}, {linkOf(1)}}), {keyOf(2)});
    bool done = false;
    QVERIFY(r.lookup->listFor(dead, [&done](const QList<ResolverLink>&) { done = true; }));
    QTRY_VERIFY(done);
    const auto after = r.lookup->knownFile(linkOf(1));
    QVERIFY(after && after->ownLink);
    QVERIFY(after->root == own->root);
    QVERIFY(after->publishers == own->publishers);
    QVERIFY(r.lookup->knownFile(linkOf(5)));
}

void tst_Ed3kFolderLinks::bannedPublishersStayBanned()
{
    LookupRig r;
    QVERIFY(r.start());
    const auto key = keyOf(1);
    r.lookup->manifestForTests(kFolder, manifestOf({{linkOf(1)}}), {key});
    r.lookup->expanded(kFolder, {link(1, QStringLiteral("a.bin"))});
    QVERIFY(r.lookup->knownFile(linkOf(1)));
    r.lookup->save();
    r.lookup.reset();
    BackgroundFileWriter::instance().flush();
    // found false while no lookup ran, then a restart: kept, and the saved list not used
    QVERIFY(r.node.engine()->aliasBan(r.node.now(), std::vector<::ed3k::Key32>{key}));
    r.node.stop();
    BackgroundFileWriter::instance().flush();
    QVERIFY(r.node.start(loopback(r.dir.path())));
    QVERIFY(r.node.bannedPublishers() == std::set<::ed3k::Key32>{key});
    r.make();
    QTest::qWait(500);
    QVERIFY(!r.lookup->knownFile(linkOf(1)));
}

void tst_Ed3kFolderLinks::publishedListWithoutAnOwnOne()
{
    LookupRig r;
    QVERIFY(r.start());
    r.lookup->manifestForTests(kFolder, manifestOf({{linkOf(2), linkOf(1)}, {linkOf(3)}}), {keyOf(1)});
    std::optional<QList<ResolverLink>> links;
    QVERIFY(r.lookup->listFor(kFolder, [&links](const QList<ResolverLink>& l) { links = l; }));
    QVERIFY(!links);   // never inside the call
    QTRY_VERIFY(links);
    QCOMPARE(links->size(), 2);
    QCOMPARE(links->at(0).url, linkOf(1));
    QCOMPARE(links->at(0).size, 1000u);
    QCOMPARE(links->at(0).package, QStringLiteral("folder"));
    QCOMPARE(r.lookup->otherLinks(linkOf(1)), QStringList{linkOf(2)});
    QVERIFY(r.lookup->otherLinks(linkOf(3)).isEmpty());
    const auto known = r.lookup->knownFile(linkOf(3));
    QVERIFY(known && !known->ownLink);
    // no contacts: not looked up, the caller goes on at once
    QVERIFY(!r.lookup->listFor(QStringLiteral("https://hoster.example/folder/2"), [](const QList<ResolverLink>&) {}));
}

void tst_Ed3kFolderLinks::malformedListIsBlamed()
{
    LookupRig r;
    QVERIFY(r.start());
    const auto bad = keyOf(1);
    const auto good = keyOf(2);
    r.lookup->manifestForTests(kFolder, manifestOf({{linkOf(1)}}).chopped(1), {bad});
    r.lookup->manifestForTests(kFolder, manifestOf({{linkOf(1)}}), {good});
    std::optional<QList<ResolverLink>> links;
    QVERIFY(r.lookup->listFor(kFolder, [&links](const QList<ResolverLink>& l) { links = l; }));
    QTRY_VERIFY(links);
    QCOMPARE(links->size(), 1);   // the next record's
    QVERIFY(r.banned(bad));
    QVERIFY(!r.banned(good));
}

void tst_Ed3kFolderLinks::falseClaimIsBlamed()
{
    LookupRig r;
    QVERIFY(r.start());
    const auto a = keyOf(1);
    const auto b = keyOf(2);
    r.lookup->manifestForTests(kFolder, manifestOf({{linkOf(1)}, {linkOf(2)}}), {a, b});
    r.lookup->expanded(kFolder, {link(1, QStringLiteral("a.bin")), link(2, QStringLiteral("b.bin"))});
    QCOMPARE(r.lookup->known(), 2);
    r.lookup->claimFalse(linkOf(1));
    QCOMPARE(r.lookup->known(), 0);   // nothing else of that list is used
    QVERIFY(r.banned(a));
    QVERIFY(r.banned(b));
}

void tst_Ed3kFolderLinks::foundFilesSurviveARestart()
{
    LookupRig r;
    QVERIFY(r.start());
    const auto key = keyOf(1);
    r.lookup->manifestForTests(kFolder, manifestOf({{linkOf(1), linkOf(2)}}), {key});
    bool done = false;
    QVERIFY(r.lookup->listFor(kFolder, [&done](const QList<ResolverLink>&) { done = true; }));
    QTRY_VERIFY(done);
    const auto before = r.lookup->knownFile(linkOf(1));
    QVERIFY(before);
    r.lookup->save();
    r.lookup.reset();
    BackgroundFileWriter::instance().flush();
    r.make();
    QTRY_VERIFY(r.lookup->knownFile(linkOf(1)));
    const auto after = r.lookup->knownFile(linkOf(1));
    QVERIFY(after->root == before->root);
    QCOMPARE(after->size, before->size);
    QCOMPARE(after->name, before->name);
    QCOMPARE(after->ownLink, false);
    QVERIFY(after->publishers == std::vector<::ed3k::Key32>{key});
    QCOMPARE(r.lookup->otherLinks(linkOf(2)), QStringList{linkOf(1)});
}

QTEST_GUILESS_MAIN(tst_Ed3kFolderLinks)
#include "tst_Ed3kFolderLinks.moc"
