/// @file tst_Ed3kBrowse.cpp
/// @brief Browsing shared files over ed3k (src/ed3k/Ed3kBrowse): two nodes on loopback, B shows
/// its files by the pref (nobody, friends, everybody), A lists them in a Search tab.

#include "Ed3kBrowse.h"
#include "Ed3kFriends.h"
#include "Ed3kSearch.h"
#include "Ed3kSession.h"

#include "app/AppContext.h"
#include "files/SharedFileList.h"
#include "search/SearchFile.h"
#include "search/SearchList.h"

#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

using namespace eMule;
using eMule::ed3k::Ed3kBrowse;
using eMule::ed3k::Ed3kFriends;
using eMule::ed3k::Ed3kSession;
using eMule::ed3k::Ed3kSettings;
using Access = Ed3kBrowse::Access;

namespace {

Ed3kSettings loopback(const QString& dir)
{
    Ed3kSettings s;
    s.configDir = dir;
    s.udpPort = 0;
    s.bindAddress = QHostAddress::LocalHost;
    s.network = QStringLiteral("ed3k test");
    s.forceOpen = true;
    s.smallNetS = 1;
    return s;
}

Ed3kBrowse::Item item(const QString& path, char seed)
{
    Ed3kBrowse::Item i;
    i.path = path;
    i.info.root.bytes.fill(decltype(i.info.root.bytes)::value_type(seed));
    i.info.size = 1000 + std::uint64_t(seed);
    i.info.name = path.section(QLatin1Char('/'), -1).toStdString();
    i.info.sources = 1;
    return i;
}

/// Name -> folder shown, of the files of tab @p id.
QMap<QString, QString> rowsOf(const SearchList& list, uint32 id, const std::vector<Ed3kBrowse::Item>& items)
{
    QMap<QString, QString> rows;
    for (const auto& i : items) {
        ::ed3k::FoundFile f;
        f.root = i.info.root;
        f.size = i.info.size;
        f.name = i.info.name;
        const auto key = eMule::ed3k::Ed3kSearch::toSearchFile(f);
        if (const SearchFile* row = key ? list.searchFileByHash(key->fileHash(), id) : nullptr)
            rows.insert(row->fileName(), row->directory());
    }
    return rows;
}

} // namespace

class tst_Ed3kBrowse : public QObject {
    Q_OBJECT

private slots:
    void folderNamesAreClean();
    void theViewHasNoLocalPaths();
    void onlyWhoMayBrowseSeesTheList();
};

void tst_Ed3kBrowse::folderNamesAreClean()
{
    QCOMPARE(Ed3kBrowse::cleanFolder(QStringLiteral("/music//live/")), QStringLiteral("music/live"));
    QCOMPARE(Ed3kBrowse::cleanFolder(QStringLiteral("a/../b\\c\n/.")), QStringLiteral("a/_/b_c_/_"));
    QVERIFY(Ed3kBrowse::cleanFolder(QStringLiteral("/")).isEmpty());
    QCOMPARE(Ed3kBrowse::cleanFolder(QStringLiteral("x/").repeated(50)).count(u'/'), 31);
    QVERIFY(Ed3kBrowse::cleanFolder(QString(400, QChar(0xE4))).toUtf8().size() <= 255);
}

// the shown names only: folders above lead to each, a single shared file is in "!Other"
void tst_Ed3kBrowse::theViewHasNoLocalPaths()
{
    const QHash<QString, QString> names{{SharedFileList::pathKey(QStringLiteral("/home/secret/m/live")), QStringLiteral("m/live")}};
    const auto view = Ed3kBrowse::viewOf({item(QStringLiteral("/home/secret/m/live/a.mp3"), 1), item(QStringLiteral("/home/secret/x/b.txt"), 2)}, names);
    QCOMPARE(view.size(), std::size_t(4));
    for (const auto& [name, content] : view) {
        QVERIFY(!name.contains(QLatin1String("secret")));
        QVERIFY(!content.contains("secret"));
    }
    const auto top = Ed3kBrowse::parse(view.at(QString()));
    QVERIFY(top && top->files.empty());
    QCOMPARE(top->folders, (QStringList{Ed3kBrowse::kOtherFolder, QStringLiteral("m")}));
    const auto live = Ed3kBrowse::parse(view.at(QStringLiteral("m/live")));
    QVERIFY(live && live->files.size() == 1);
    QCOMPARE(live->files[0].name, std::string("a.mp3"));
    QCOMPARE(live->files[0].size, std::uint64_t(1001));
    QCOMPARE(Ed3kBrowse::viewOf({}, {}).size(), std::size_t(1));
    QVERIFY(!Ed3kBrowse::parse(QByteArrayLiteral("\x12\x7f")));
}

void tst_Ed3kBrowse::onlyWhoMayBrowseSeesTheList()
{
    QTemporaryDir da, db;
    SearchList list;
    theApp.searchList = &list;
    const auto restore = qScopeGuard([] { theApp.searchList = nullptr; });
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    Ed3kFriends fa(a), fb(b);
    Ed3kBrowse ba(a, fa), bb(b, fb);
    bb.setPushDelay(20);
    const auto open = item(QStringLiteral("/share/m/open.mp3"), 1);
    const auto deep = item(QStringLiteral("/share/m/live/deep.mp3"), 2);
    const auto anon = item(QStringLiteral("/share/m/anon.mp3"), 3);
    const std::vector<Ed3kBrowse::Item> all{open, deep, anon};
    bb.setSources([&](bool anonFiles) { return anonFiles ? all : std::vector<Ed3kBrowse::Item>{open, deep}; },
                  [] {
                      return QHash<QString, QString>{{SharedFileList::pathKey(QStringLiteral("/share/m")), QStringLiteral("m")},
                                                     {SharedFileList::pathKey(QStringLiteral("/share/m/live")), QStringLiteral("m/live")}};
                  });
    const auto bNode = *b.nodeId();
    const auto bAddr = ::ed3k::Address::v4(127, 0, 0, 1, b.udpPort());
    QSignalSpy listed(&ba, &Ed3kBrowse::listed);

    // friends only by default: no friend, nothing held; a stranger gets no list
    QCOMPARE(bb.options().access, Access::Friends);
    QTest::qWait(100);
    QCOMPARE(bb.shownFolders(), std::size_t(0));
    QVERIFY(!ba.browse(bNode, QStringLiteral("Bob"), bAddr));
    QCOMPARE(ba.browse(bNode, QStringLiteral("Bob"), bAddr), Ed3kBrowse::Refusal::Running);
    // starts a browse; its end is waited for apart (QTRY_VERIFY runs its expression twice)
    const auto start = [&] { return !ba.browse(bNode, QStringLiteral("Bob"), bAddr); };
    QTRY_VERIFY_WITH_TIMEOUT(!ba.isBrowsing(bNode), 30000);
    QCOMPARE(listed.count(), 0);

    // A on B's friend list, on the same connection: the list, each folder in one tab
    const auto aLink = fa.myLink(false, QStringLiteral("Al"));
    QVERIFY(aLink);
    QVERIFY(fb.add(*aLink, QString()));
    QVERIFY(fb.isFriend(*a.nodeId()));
    QTRY_COMPARE_WITH_TIMEOUT(bb.shownFolders(), std::size_t(3), 5000);
    QVERIFY(start());
    QTRY_VERIFY_WITH_TIMEOUT(!ba.isBrowsing(bNode), 30000);
    QCOMPARE(listed.count(), 3);
    QVERIFY(listed[0].at(3).toBool());
    QVERIFY(!listed[1].at(3).toBool());
    const uint32 tab = listed[0].at(2).value<uint32>();
    QCOMPARE(listed[2].at(2).value<uint32>(), tab);
    const QMap<QString, QString> shown{{QStringLiteral("open.mp3"), QStringLiteral("m")}, {QStringLiteral("deep.mp3"), QStringLiteral("m/live")}};
    QCOMPARE(rowsOf(list, tab, all), shown);

    // files of the anonymous key by their own switch, in the same tab
    bb.setOptions({Access::Everybody, true});
    listed.clear();
    QVERIFY(start());
    QTRY_VERIFY_WITH_TIMEOUT(!ba.isBrowsing(bNode), 30000);
    QCOMPARE(listed.count(), 3);
    QCOMPARE(listed[0].at(2).value<uint32>(), tab);
    QCOMPARE(rowsOf(list, tab, all).size(), 3);

    // nobody: at once, also for the friend
    bb.setOptions({Access::Nobody, true});
    QCOMPARE(bb.shownFolders(), std::size_t(0));
    listed.clear();
    QVERIFY(start());
    QTRY_VERIFY_WITH_TIMEOUT(!ba.isBrowsing(bNode), 30000);
    QCOMPARE(listed.count(), 0);
}

QTEST_GUILESS_MAIN(tst_Ed3kBrowse)
#include "tst_Ed3kBrowse.moc"
