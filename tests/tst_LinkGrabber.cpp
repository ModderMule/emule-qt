/// @file tst_LinkGrabber.cpp
/// @brief The Link Grabber (Ed3kLinkGrabber, hoster.md "Link Grabber"): crawls through a fake
/// resolver, checks and downloads through a fake backend; grouping, edits, confirm, saving.

#include "utils/BackgroundFileWriter.h"
#include "Ed3kJdResolver.h"
#include "Ed3kLinkGrabber.h"
#include "Ed3kResolver.h"

#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QUrl>

using namespace eMule::ed3k;

namespace {

/// expand: the links of folders (folders[url]); a url not there is gone. match: hosts.
class FakeResolver : public Ed3kResolver {
public:
    QHash<QString, QList<ResolverLink>> folders;
    QSet<QString> hosts{QStringLiteral("files.example")};
    QSet<QString> genericSites;   ///< match: only DirectHTTP takes these ("file" when the path has a dot)
    QStringList expanded;   ///< urls expand() was asked for
    QStringList deepExpanded;
    bool deep = true;

    bool available() const override { return true; }
    QString unavailableReason() const override { return {}; }
    QString description() const override { return QStringLiteral("fake"); }
    bool canDeepCrawl() const override { return deep; }

    TaskId match(const QString& url) override
    {
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Matched;
        if (hosts.contains(QUrl(url).host())) {
            e.host = QUrl(url).host();
        } else if (genericSites.contains(QUrl(url).host())) {
            e.host = QStringLiteral("DirectHTTP");
            e.generic = QUrl(url).path().contains(u'.') ? QStringLiteral("file") : QStringLiteral("any");
        }
        return later(e);
    }
    TaskId expand(const QString& url) override
    {
        expanded << url;
        ResolverEvent e;
        if (const auto it = folders.constFind(url); it != folders.cend()) {
            e.kind = ResolverEvent::Kind::Links;
            e.links = *it;
        } else {
            e.kind = ResolverEvent::Kind::Gone;
        }
        return later(e);
    }
    TaskId expandDeep(const QString& url) override
    {
        deepExpanded << url;
        return expand(url);
    }
    TaskId check(const QString&, const std::optional<ResolverAccount>&) override { return failed(); }
    TaskId openContainer(const QString&) override { return failed(); }
    TaskId open(const QString&, const std::optional<ResolverAccount>&, const QString&, std::uint64_t) override
    {
        return failed();
    }
    TaskId accountCheck(const QString&, const ResolverAccount&) override { return failed(); }
    TaskId sites(const QString&) override { return failed(); }
    TaskId setSolverAccounts(const QList<SolverAccount>&) override { return failed(); }
    TaskId solveTest(const QString&, const QString&, const QByteArray&) override { return failed(); }
    void answerPuzzle(std::uint64_t, const QString&) override {}
    void cancel(TaskId) override {}
    void setAskPuzzles(bool) override {}
    void setProxy(const QString&) override {}

private:
    TaskId next = 1;
    TaskId later(const ResolverEvent& e)
    {
        const TaskId t = next++;
        QTimer::singleShot(0, this, [this, t, e] { emit taskEvent(t, e); });
        return t;
    }
    TaskId failed()
    {
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Failed;
        e.code = QStringLiteral("failed");
        return later(e);
    }
};

ResolverLink link(const QString& name, std::uint64_t size = 1000, const QString& host = QStringLiteral("files.example"))
{
    return ResolverLink{QStringLiteral("https://%1/%2").arg(host, name), name, host, size};
}

/// The join's part: checks answered at once (offline: offline[url]), downloads recorded.
struct Backend {
    QSet<QString> offline;
    QSet<QString> items;   ///< hoster downloads there are
    QSet<QString> removed; ///< removed by the user
    QList<std::tuple<QList<QStringList>, QString, QStringList>> added;
    QList<bool> addedPaused;
    QStringList addedDirs;
    bool answer = true;
    qsizetype room = 1000;   ///< hoster list space; more are refused
    Ed3kLinkGrabber* grabber = nullptr;

    Ed3kLinkGrabber::Backend make()
    {
        Ed3kLinkGrabber::Backend b;
        b.check = [this](const QStringList& urls) {
            if (answer)
                for (const QString& u : urls)
                    grabber->onLinkChecked(u, offline.contains(u) ? 2 : 1, QUrl(u).host(),
                                           offline.contains(u) ? QString() : QUrl(u).fileName(), 0);
            return true;
        };
        b.add = [this](const QList<QStringList>& files, const QString& package, const QStringList& passwords,
                       bool paused, const QString& destDir) {
            added.append({files, package, passwords});
            addedPaused.append(paused);
            addedDirs.append(destDir);
            QList<quint32> ids;
            for (qsizetype i = 0; i < files.size() && i < room; ++i) {
                ids << quint32(100 + i);
                items.insert(files[i].first());
            }
            return ids;
        };
        b.isItem = [this](const QString& url) { return items.contains(url); };
        b.wasRemoved = [this](const QString& url) { return removed.contains(url); };
        return b;
    }
};

const Ed3kLinkGrabber::Link* byName(const Ed3kLinkGrabber& g, const QString& name)
{
    for (const auto& k : g.links())
        if (k.name == name)
            return g.link(k.id);
    return nullptr;
}

QString packageOf(const Ed3kLinkGrabber& g, const QString& name)
{
    const auto* k = byName(g, name);
    const auto* p = k ? g.package(k->packageId) : nullptr;
    return p ? p->name : QString();
}

} // namespace

class tst_LinkGrabber : public QObject {
    Q_OBJECT

private slots:
    /// a folder added uncrawled (Click'n'Load): its check says so, its links take its place
    void folderLink_replaced()
    {
        QTemporaryDir dir;
        FakeResolver res;
        Backend be;
        be.answer = false;
        Ed3kLinkGrabber g(dir.path());
        be.grabber = &g;
        g.setResolver(&res);
        g.setBackend(be.make());
        g.setEnabled(true, true);
        ResolverLink f = link(QStringLiteral("folder"), 0);
        f.package = QStringLiteral("From CNL");
        res.folders[f.url] = {link(QStringLiteral("a.rar")), link(QStringLiteral("b.rar")), f};
        QCOMPARE(g.add({f}, QStringLiteral("cnl"), {}, {}, true, dir.path()), 1);
        const auto pkg = g.links().first().packageId;
        g.setPriority({}, {g.links().first().id}, 2);
        g.onLinkChecked(f.url, 1, QStringLiteral("files.example"), {}, 0, true);
        g.onLinkChecked(f.url, 1, QStringLiteral("files.example"), {}, 0, true);   // one crawl only
        QTRY_COMPARE(g.links().size(), 2);
        QCOMPARE(res.expanded, QStringList{f.url});
        for (const auto& k : g.links()) {
            QVERIFY(k.url != f.url);
            QCOMPARE(k.packageId, pkg);
            QCOMPARE(k.priority, 2);
        }
        QCOMPARE(g.packages().size(), 1);
        QVERIFY(g.package(pkg)->paused);

        // no list: the link stays
        const ResolverLink none = link(QStringLiteral("none"), 0);
        g.add({none}, QStringLiteral("cnl"));
        g.onLinkChecked(none.url, 1, {}, {}, 0, true);
        QTRY_COMPARE(g.crawling(), 0);
        QCOMPARE(g.links().size(), 3);
    }

    void packageNames()
    {
        QCOMPARE(Ed3kLinkGrabber::packageNameFor(QStringLiteral("Movie.part1.rar")), QStringLiteral("Movie"));
        QCOMPARE(Ed3kLinkGrabber::packageNameFor(QStringLiteral("Movie.part12.rar")), QStringLiteral("Movie"));
        QCOMPARE(Ed3kLinkGrabber::packageNameFor(QStringLiteral("Set.r01")), QStringLiteral("Set"));
        QCOMPARE(Ed3kLinkGrabber::packageNameFor(QStringLiteral("Set.rar")), QStringLiteral("Set"));
        QCOMPARE(Ed3kLinkGrabber::packageNameFor(QStringLiteral("Big.7z.001")), QStringLiteral("Big"));
        QCOMPARE(Ed3kLinkGrabber::packageNameFor(QStringLiteral("Big.zip.002")), QStringLiteral("Big"));
        QCOMPARE(Ed3kLinkGrabber::packageNameFor(QStringLiteral("Clip.mkv")), QStringLiteral("Clip"));
        QCOMPARE(Ed3kLinkGrabber::packageNameFor(QStringLiteral("a/b\\c.txt")), QStringLiteral("a_b_c"));
        QCOMPARE(Ed3kLinkGrabber::packageNameFor(QString()), QString());
    }

    void addGroupsAndChecks()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        Backend b;
        b.grabber = &g;
        b.offline.insert(QStringLiteral("https://files.example/Movie.part2.rar"));
        g.setBackend(b.make());
        const int n = g.add({link(QStringLiteral("Movie.part1.rar")), link(QStringLiteral("Movie.part2.rar")),
                             link(QStringLiteral("Clip.mkv"))},
                            QStringLiteral("test"));
        QCOMPARE(n, 3);
        QCOMPARE(g.packages().size(), 2);
        QCOMPARE(packageOf(g, QStringLiteral("Movie.part1.rar")), QStringLiteral("Movie"));
        QCOMPARE(packageOf(g, QStringLiteral("Movie.part2.rar")), QStringLiteral("Movie"));
        QCOMPARE(packageOf(g, QStringLiteral("Clip.mkv")), QStringLiteral("Clip"));
        // checked: online / offline
        QCOMPARE(byName(g, QStringLiteral("Movie.part1.rar"))->status, Ed3kLinkGrabber::Status::Online);
        QCOMPARE(byName(g, QStringLiteral("Movie.part2.rar"))->status, Ed3kLinkGrabber::Status::Offline);
        // the same link again: skipped
        QCOMPARE(g.add({link(QStringLiteral("Clip.mkv"))}, QStringLiteral("again")), 0);
        QCOMPARE(g.links().size(), 3);
    }

    void taggedFilesOfOneLinkShareAPackage()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        Backend b;
        b.grabber = &g;
        g.setBackend(b.make());
        // one video link, no package from the plugin: video, audio, subtitles, cover → "Talk 5"
        g.add({link(QStringLiteral("Talk 5 (1080p_30fps_H264).mp4")), link(QStringLiteral("Talk 5 (152kbit_Opus).opus")),
               link(QStringLiteral("Talk 5 (English).srt")), link(QStringLiteral("Talk 5 (BQ).jpg"))},
              QStringLiteral("test"));
        QCOMPARE(g.packages().size(), 1);
        QCOMPARE(packageOf(g, QStringLiteral("Talk 5 (English).srt")), QStringLiteral("Talk 5"));
        // a single tagged file keeps its whole name
        g.add({link(QStringLiteral("Movie (2020).mkv"))}, QStringLiteral("test"));
        QCOMPARE(packageOf(g, QStringLiteral("Movie (2020).mkv")), QStringLiteral("Movie (2020)"));
    }

    void givenPackageAndPasswordsWin()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        Backend b;
        b.grabber = &g;
        g.setBackend(b.make());
        ResolverLink own = link(QStringLiteral("a.rar"));
        own.package = QStringLiteral("From DLC");
        own.passwords = {QStringLiteral("pw1")};
        g.add({own, link(QStringLiteral("b.rar"))}, QStringLiteral("src"), QStringLiteral("Given"), {QStringLiteral("pw2")});
        QCOMPARE(packageOf(g, QStringLiteral("a.rar")), QStringLiteral("From DLC"));
        QCOMPARE(packageOf(g, QStringLiteral("b.rar")), QStringLiteral("Given"));
        const auto* p = g.package(byName(g, QStringLiteral("a.rar"))->packageId);
        QCOMPARE(p->passwords, (QStringList{QStringLiteral("pw1"), QStringLiteral("pw2")}));
    }

    void itemDupeFlagged()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        Backend b;
        b.grabber = &g;
        b.items.insert(link(QStringLiteral("x.bin")).url);
        g.setBackend(b.make());
        g.add({link(QStringLiteral("x.bin")), link(QStringLiteral("y.bin"))}, {});
        QVERIFY(byName(g, QStringLiteral("x.bin"))->dupe);
        QVERIFY(!byName(g, QStringLiteral("y.bin"))->dupe);
        QVERIFY(g.cleanup(QStringLiteral("dupes")));
        QCOMPARE(g.links().size(), 1);
        QVERIFY(!g.cleanup(QStringLiteral("nonsense")));
    }

    void unnamedLinkFollowsItsCheckedName()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        Backend b;
        b.grabber = &g;
        b.answer = false;
        g.setBackend(b.make());
        ResolverLink l{QStringLiteral("https://files.example/abc123"), {}, QStringLiteral("files.example"), 0};
        g.add({l}, {});
        QCOMPARE(g.links().first().status, Ed3kLinkGrabber::Status::Checking);
        QCOMPARE(g.packages().first().name, QStringLiteral("abc123"));
        g.onLinkChecked(l.url, 1, QStringLiteral("files.example"), QStringLiteral("Real.Name.part1.rar"), 5000);
        QCOMPARE(g.links().first().name, QStringLiteral("Real.Name.part1.rar"));
        QCOMPARE(g.links().first().size, std::uint64_t(5000));
        QCOMPARE(g.packages().size(), 1);
        QCOMPARE(g.packages().first().name, QStringLiteral("Real.Name"));
    }

    void edits()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        Backend b;
        b.grabber = &g;
        g.setBackend(b.make());
        g.add({link(QStringLiteral("s.part1.rar")), link(QStringLiteral("s.part2.rar"), 1000, QStringLiteral("other.example")),
               link(QStringLiteral("t.mkv"))},
              {});
        const quint32 s = byName(g, QStringLiteral("s.part1.rar"))->packageId;
        QVERIFY(g.editPackages({s}, QStringLiteral("Renamed"), QStringList{QStringLiteral("secret")}));
        QCOMPARE(g.package(s)->name, QStringLiteral("Renamed"));
        QCOMPARE(g.package(s)->passwords, QStringList{QStringLiteral("secret")});
        // name only: passwords kept
        QVERIFY(g.editPackages({s}, QStringLiteral("Again"), std::nullopt));
        QCOMPARE(g.package(s)->passwords, QStringList{QStringLiteral("secret")});

        // split: the second hoster gets its own package
        g.splitByHost({s});
        QCOMPARE(g.packages().size(), 3);
        QCOMPARE(packageOf(g, QStringLiteral("s.part2.rar")), QStringLiteral("Again (other.example)"));

        // merge everything into a new package; the empty ones go
        QList<quint32> all;
        for (const auto& k : g.links())
            all << k.id;
        const quint32 merged = g.moveLinks(all, 0, QStringLiteral("All"));
        QVERIFY(merged != 0);
        QCOMPARE(g.packages().size(), 1);
        QCOMPARE(g.package(merged)->passwords, QStringList{QStringLiteral("secret")});

        // disable one, remove one
        const quint32 t = byName(g, QStringLiteral("t.mkv"))->id;
        g.setLinksEnabled({t}, false);
        QVERIFY(!g.link(t)->enabled);
        QVERIFY(g.cleanup(QStringLiteral("disabled")));
        QVERIFY(!g.link(t));
        g.remove({byName(g, QStringLiteral("s.part1.rar"))->id}, {});
        QCOMPARE(g.links().size(), 1);
        g.remove({}, {merged});
        QVERIFY(g.links().isEmpty());
        QVERIFY(g.packages().isEmpty());
    }

    void confirmPerPackage()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        Backend b;
        b.grabber = &g;
        b.offline.insert(link(QStringLiteral("m.part3.rar")).url);
        g.setBackend(b.make());
        g.add({link(QStringLiteral("m.part1.rar")), link(QStringLiteral("m.part2.rar")), link(QStringLiteral("m.part3.rar")),
               link(QStringLiteral("o.mkv"))},
              {}, {}, {QStringLiteral("pw")});
        g.setLinksEnabled({byName(g, QStringLiteral("m.part2.rar"))->id}, false);
        const quint32 m = byName(g, QStringLiteral("m.part1.rar"))->packageId;
        const auto ids = g.confirm({m}, {}, false);
        // one package: only the enabled online link
        QCOMPARE(b.added.size(), 1);
        QCOMPARE(std::get<0>(b.added[0]), (QList<QStringList>{{link(QStringLiteral("m.part1.rar")).url}}));
        QCOMPARE(std::get<1>(b.added[0]), QStringLiteral("m"));
        QCOMPARE(std::get<2>(b.added[0]), QStringList{QStringLiteral("pw")});
        QCOMPARE(ids.size(), 1);
        // started links leave; the disabled and offline ones stay, o.mkv untouched
        QVERIFY(!byName(g, QStringLiteral("m.part1.rar")));
        QVERIFY(byName(g, QStringLiteral("m.part2.rar")));
        QVERIFY(byName(g, QStringLiteral("m.part3.rar")));
        QVERIFY(byName(g, QStringLiteral("o.mkv")));
        // offline included on request
        g.confirm({m}, {}, true);
        QVERIFY(!byName(g, QStringLiteral("m.part3.rar")));
        // a single link
        g.confirm({}, {byName(g, QStringLiteral("o.mkv"))->id}, false);
        QCOMPARE(std::get<1>(b.added.last()), QStringLiteral("o"));
    }

    void confirmKeepsRefusedLinks()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        Backend b;
        b.grabber = &g;
        b.room = 1;   // the hoster list takes one more
        g.setBackend(b.make());
        g.add({link(QStringLiteral("k.part1.rar")), link(QStringLiteral("k.part2.rar")), link(QStringLiteral("k.part3.rar"))},
              {}, {}, {});
        b.items.insert(link(QStringLiteral("k.part3.rar")).url);   // a download meanwhile
        const quint32 k = byName(g, QStringLiteral("k.part1.rar"))->packageId;
        int kept = -1;
        const auto ids = g.confirm({k}, {}, false, &kept);
        QCOMPARE(ids.size(), 1);
        QCOMPARE(kept, 1);
        // the started one and the known one leave; the refused one stays
        QVERIFY(!byName(g, QStringLiteral("k.part1.rar")));
        QVERIFY(byName(g, QStringLiteral("k.part2.rar")));
        QVERIFY(!byName(g, QStringLiteral("k.part3.rar")));
    }

    void pausedPackageStartsPaused()
    {
        QTemporaryDir tmp;
        quint32 pid = 0;
        {
            Ed3kLinkGrabber g(tmp.path());
            Backend b;
            b.grabber = &g;
            g.setBackend(b.make());
            g.add({link(QStringLiteral("p.part1.rar"))}, {}, {}, {}, true);
            g.add({link(QStringLiteral("q.mkv"))}, {});
            pid = byName(g, QStringLiteral("p.part1.rar"))->packageId;
            QVERIFY(g.package(pid)->paused);
            QVERIFY(!g.package(byName(g, QStringLiteral("q.mkv"))->packageId)->paused);
            // an unpaused add to the paused package keeps it paused
            g.add({link(QStringLiteral("p.part2.rar"))}, {});
            QVERIFY(g.package(pid)->paused);
        }
        eMule::BackgroundFileWriter::instance().flush();
        Ed3kLinkGrabber g(tmp.path());
        Backend b;
        b.grabber = &g;
        g.setBackend(b.make());
        g.load();
        QVERIFY(g.package(pid) && g.package(pid)->paused);
        g.confirm({pid}, {}, true);
        g.confirm({}, {byName(g, QStringLiteral("q.mkv"))->id}, true);
        QCOMPARE(b.addedPaused, (QList<bool>{true, false}));
    }

    /// JD's Priority: kept over a restart, moved with the links, handed to the downloads
    void priorityGoesToDownloads()
    {
        QTemporaryDir tmp;
        quint32 pid = 0;
        {
            Ed3kLinkGrabber g(tmp.path());
            Backend b;
            b.grabber = &g;
            g.setBackend(b.make());
            g.add({link(QStringLiteral("r.part1.rar")), link(QStringLiteral("r.part2.rar")), link(QStringLiteral("s.mkv"))}, {});
            pid = byName(g, QStringLiteral("r.part1.rar"))->packageId;
            g.setPriority({pid}, {byName(g, QStringLiteral("r.part2.rar"))->id}, 9);   // clamped
            QCOMPARE(g.package(pid)->priority, 3);
            QCOMPARE(byName(g, QStringLiteral("r.part2.rar"))->priority, 3);
            g.setPriority({}, {byName(g, QStringLiteral("r.part2.rar"))->id}, -1);
            QCOMPARE(byName(g, QStringLiteral("r.part1.rar"))->priority, 0);
            // a new package of moved links takes the priority of the one they left
            const quint32 moved = g.moveLinks({byName(g, QStringLiteral("r.part1.rar"))->id}, 0, QStringLiteral("Moved"));
            QCOMPARE(g.package(moved)->priority, 3);
            g.moveLinks({byName(g, QStringLiteral("r.part1.rar"))->id}, pid, {});
            g.save();
        }
        eMule::BackgroundFileWriter::instance().flush();
        Ed3kLinkGrabber g(tmp.path());
        Backend b;
        b.grabber = &g;
        auto backend = b.make();
        QList<std::tuple<QList<quint32>, int, QHash<QString, int>>> given;
        backend.prioritize = [&given](const QList<quint32>& ids, int pkgPrio, const QHash<QString, int>& own) {
            given.append({ids, pkgPrio, own});
        };
        g.setBackend(std::move(backend));
        g.load();
        QVERIFY(g.package(pid));
        QCOMPARE(g.package(pid)->priority, 3);
        QCOMPARE(byName(g, QStringLiteral("r.part2.rar"))->priority, -1);
        g.confirm({pid}, {}, true);
        QCOMPARE(given.size(), 1);
        QCOMPARE(std::get<0>(given[0]).size(), 2);
        QCOMPARE(std::get<1>(given[0]), 3);
        QCOMPARE(std::get<2>(given[0]), (QHash<QString, int>{{link(QStringLiteral("r.part2.rar")).url, -1}}));
        // all at Default: not asked
        g.confirm({}, {byName(g, QStringLiteral("s.mkv"))->id}, true);
        QCOMPARE(given.size(), 1);
    }

    /// "Find links on ed3k" of a package or link: kept over a restart, told before the add, no
    /// mirrors of a published list for a link that is not looked up
    void findGoesToDownloads()
    {
        QTemporaryDir tmp;
        quint32 pid = 0;
        const QString p1 = link(QStringLiteral("r.part1.rar")).url;
        const QString p2 = link(QStringLiteral("r.part2.rar")).url;
        {
            Ed3kLinkGrabber g(tmp.path());
            Backend b;
            b.grabber = &g;
            g.setBackend(b.make());
            g.add({link(QStringLiteral("r.part1.rar")), link(QStringLiteral("r.part2.rar"))}, {});
            pid = byName(g, QStringLiteral("r.part1.rar"))->packageId;
            g.setFind({pid}, {byName(g, QStringLiteral("r.part2.rar"))->id}, 9);   // clamped
            g.setFind({pid}, {}, -1);
            const quint32 moved = g.moveLinks({byName(g, QStringLiteral("r.part1.rar"))->id}, 0, QStringLiteral("Moved"));
            QCOMPARE(g.package(moved)->find, -1);
            g.moveLinks({byName(g, QStringLiteral("r.part1.rar"))->id}, pid, {});
            g.save();
        }
        eMule::BackgroundFileWriter::instance().flush();
        Ed3kLinkGrabber g(tmp.path());
        Backend b;
        b.grabber = &g;
        auto backend = b.make();
        QList<std::pair<int, QHash<QString, int>>> told;
        backend.findNext = [&](int pkg, const QHash<QString, int>& own) {
            QVERIFY(b.added.isEmpty());   // before the add
            told.append({pkg, own});
        };
        backend.mirrorsOf = [](const QString& url) { return QStringList{url + QStringLiteral("?mirror")}; };
        g.setBackend(std::move(backend));
        g.load();
        QVERIFY(g.package(pid));
        QCOMPARE(g.package(pid)->find, -1);
        g.confirm({pid}, {}, true);
        QCOMPARE(told.size(), 1);
        QCOMPARE(told[0].first, -1);
        QCOMPARE(told[0].second, (QHash<QString, int>{{p2, 1}}));
        QCOMPARE(std::get<0>(b.added.first()), (QList<QStringList>{{p1}, {p2, p2 + QStringLiteral("?mirror")}}));
    }

    /// loadAsync(): links added while the read is out keep their ids, saved ones that clash
    /// get new ones; a save() before the read is back reads first (nothing lost)
    void loadAsyncKeepsNewLinks()
    {
        QTemporaryDir tmp;
        {
            Ed3kLinkGrabber g(tmp.path());
            Backend b;
            b.grabber = &g;
            g.setBackend(b.make());
            g.add({link(QStringLiteral("a.mkv"))}, {});
            g.add({link(QStringLiteral("b.mkv"))}, {});
        }
        eMule::BackgroundFileWriter::instance().flush();
        {
            Ed3kLinkGrabber g(tmp.path());
            Backend b;
            b.grabber = &g;
            g.setBackend(b.make());
            g.loadAsync();
            g.add({link(QStringLiteral("c.mkv"))}, {});
            const quint32 cId = byName(g, QStringLiteral("c.mkv"))->id;
            QTRY_COMPARE(g.links().size(), 3);
            QCOMPARE(byName(g, QStringLiteral("c.mkv"))->id, cId);
            QSet<quint32> ids, pkgs;
            for (const auto& k : g.links()) {
                ids.insert(k.id);
                pkgs.insert(k.packageId);
            }
            QCOMPARE(ids.size(), 3);
            QCOMPARE(pkgs.size(), 3);
            QCOMPARE(g.packages().size(), 3);
        }
        eMule::BackgroundFileWriter::instance().flush();
        {
            Ed3kLinkGrabber g(tmp.path());
            Backend b;
            b.grabber = &g;
            g.setBackend(b.make());
            g.loadAsync();
            g.add({link(QStringLiteral("d.mkv"))}, {});
            g.save();   // shutdown before the read came back
            QCOMPARE(g.links().size(), 4);
        }
        eMule::BackgroundFileWriter::instance().flush();
        Ed3kLinkGrabber g(tmp.path());
        g.load();
        QCOMPARE(g.links().size(), 4);
        for (const char* n : {"a.mkv", "b.mkv", "c.mkv", "d.mkv"})
            QVERIFY(byName(g, QString::fromLatin1(n)));
    }

    /// "Download to": kept with the package (over a load too), handed on at Start Downloads;
    /// a later add with a folder moves the package there
    void packageDownloadDir()
    {
        QTemporaryDir tmp;
        const QString dir = QStringLiteral("/data/dl");
        quint32 pid = 0;
        {
            Ed3kLinkGrabber g(tmp.path());
            Backend b;
            b.grabber = &g;
            g.setBackend(b.make());
            g.add({link(QStringLiteral("d.part1.rar"))}, {}, {}, {}, false, dir);
            g.add({link(QStringLiteral("e.mkv"))}, {});
            pid = byName(g, QStringLiteral("d.part1.rar"))->packageId;
            QCOMPARE(g.package(pid)->destDir, dir);
            QVERIFY(g.package(byName(g, QStringLiteral("e.mkv"))->packageId)->destDir.isEmpty());
            g.add({link(QStringLiteral("d.part2.rar"))}, {});   // no folder: keeps the package's
            QCOMPARE(g.package(pid)->destDir, dir);
        }
        eMule::BackgroundFileWriter::instance().flush();
        Ed3kLinkGrabber g(tmp.path());
        Backend b;
        b.grabber = &g;
        g.setBackend(b.make());
        g.load();
        QVERIFY(g.package(pid) && g.package(pid)->destDir == dir);
        g.confirm({pid}, {}, true);
        g.confirm({}, {byName(g, QStringLiteral("e.mkv"))->id}, true);
        QCOMPARE(b.addedDirs, (QStringList{dir, QString()}));
    }

    /// "Download to..." on packages and single files: part of a package gets one of the same name,
    /// volumes of one archive stay together
    void changeDownloadDir()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        Backend b;
        b.grabber = &g;
        g.setBackend(b.make());
        const QString pkg = QStringLiteral("Set");
        g.add({link(QStringLiteral("a.mkv")), link(QStringLiteral("b.mkv")), link(QStringLiteral("c.mkv")),
               link(QStringLiteral("v.part1.rar")), link(QStringLiteral("v.part2.rar")),
               link(QStringLiteral("o.rar")), link(QStringLiteral("o.r00"))},
              {}, pkg, {QStringLiteral("pw")});
        const auto idOf = [&g](const char* n) { return byName(g, QString::fromLatin1(n))->id; };
        const auto pkgOf = [&g](const char* n) { return g.package(byName(g, QString::fromLatin1(n))->packageId); };
        const quint32 pid = pkgOf("a.mkv")->id;
        const QString one = QDir::rootPath() + QStringLiteral("one");
        const QString two = QDir::rootPath() + QStringLiteral("two");

        QVERIFY(!g.setDestDir({pid}, {}, QStringLiteral("relative")));
        QVERIFY(!g.setDestDir({999}, {999}, one));
        QVERIFY(g.package(pid)->destDir.isEmpty());

        // a whole package
        QVERIFY(g.setDestDir({pid}, {}, one));
        QCOMPARE(g.packages().size(), 1);
        QCOMPARE(g.package(pid)->destDir, one);

        // one file: split off, name and passwords kept
        QVERIFY(g.setDestDir({}, {idOf("a.mkv")}, two));
        QCOMPARE(g.packages().size(), 2);
        QVERIFY(pkgOf("a.mkv")->id != pid);
        QCOMPARE(pkgOf("a.mkv")->name, pkg);
        QCOMPARE(pkgOf("a.mkv")->passwords, QStringList{QStringLiteral("pw")});
        QCOMPARE(pkgOf("a.mkv")->destDir, two);
        QCOMPARE(pkgOf("b.mkv")->destDir, one);

        // the next ones join it, with their volumes
        QVERIFY(g.setDestDir({}, {idOf("v.part2.rar"), idOf("o.r00")}, two));
        QCOMPARE(g.packages().size(), 2);
        for (const char* n : {"v.part1.rar", "v.part2.rar", "o.rar", "o.r00"})
            QCOMPARE(pkgOf(n)->destDir, two);
        QCOMPARE(pkgOf("c.mkv")->id, pid);

        // every file of a package: no split
        QVERIFY(g.setDestDir({}, {idOf("b.mkv"), idOf("c.mkv")}, two));
        QCOMPARE(g.packages().size(), 2);
        QCOMPARE(g.package(pid)->destDir, two);
    }

    /// The remembered "Download to": new packages without a folder take it; a package without
    /// one (made before) gets it at Start Downloads; one given wins
    void defaultDownloadDir()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        Backend b;
        b.grabber = &g;
        auto backend = b.make();
        QString remembered;
        backend.defaultDestDir = [&remembered] { return remembered; };
        g.setBackend(std::move(backend));
        g.add({link(QStringLiteral("old.mkv"))}, {});   // nothing remembered yet
        const quint32 oldPid = byName(g, QStringLiteral("old.mkv"))->packageId;
        QVERIFY(g.package(oldPid)->destDir.isEmpty());
        remembered = QStringLiteral("/data/last");
        g.add({link(QStringLiteral("new.mkv"))}, {});
        g.add({link(QStringLiteral("own.mkv"))}, {}, {}, {}, false, QStringLiteral("/data/own"));
        const quint32 newPid = byName(g, QStringLiteral("new.mkv"))->packageId;
        const quint32 ownPid = byName(g, QStringLiteral("own.mkv"))->packageId;
        QCOMPARE(g.package(newPid)->destDir, remembered);
        QCOMPARE(g.package(ownPid)->destDir, QStringLiteral("/data/own"));
        g.confirm({oldPid}, {}, true);
        g.confirm({newPid}, {}, true);
        g.confirm({ownPid}, {}, true);
        QCOMPARE(b.addedDirs, (QStringList{remembered, remembered, QStringLiteral("/data/own")}));
    }

    void grabCrawlsIntoList()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        FakeResolver r;
        r.folders.insert(QStringLiteral("https://files.example/folder/1"),
                         {link(QStringLiteral("f.part1.rar")), link(QStringLiteral("f.part2.rar"))});
        Backend b;
        b.grabber = &g;
        g.setResolver(&r);
        g.setBackend(b.make());
        g.setEnabled(true, false);
        const quint64 token = g.grab(QStringLiteral("look: https://files.example/folder/1 and https://nowhere.example/x"),
                                     QStringLiteral("test"), false, QStringLiteral("Pack"), {QStringLiteral("pw")},
                                     Ed3kLinkGrabber::Mode::List);
        QVERIFY(token != 0);
        QVERIFY(g.crawling() > 0);
        QTRY_COMPARE(g.links().size(), 2);
        QTRY_COMPARE(g.crawling(), 0);
        QCOMPARE(packageOf(g, QStringLiteral("f.part1.rar")), QStringLiteral("Pack"));
        QCOMPARE(g.packages().first().passwords, QStringList{QStringLiteral("pw")});
        QCOMPARE(r.expanded.size(), 2);
        QVERIFY(r.deepExpanded.isEmpty());
        // nothing new in the text: no token
        QString why;
        QCOMPARE(g.grab(QStringLiteral("no links here"), {}, false, {}, {}, Ed3kLinkGrabber::Mode::List, false, false,
                        {}, &why),
                 quint64(0));
        QCOMPARE(why, QStringLiteral("no new links"));
    }

    /// hoster.md §4: what a folder link stands for is told on, a page crawled deep is no folder
    void expandedFoldersAreTold()
    {
        for (const auto mode : {Ed3kLinkGrabber::Mode::List, Ed3kLinkGrabber::Mode::Ask}) {
            QTemporaryDir tmp;
            Ed3kLinkGrabber g(tmp.path());
            FakeResolver r;
            const QString folder = QStringLiteral("https://files.example/folder/1");
            const QString page = QStringLiteral("https://blog.example/post");
            r.folders.insert(folder, {link(QStringLiteral("a.bin")), link(QStringLiteral("b.bin"))});
            r.folders.insert(page, {link(QStringLiteral("c.bin"))});
            Backend b;
            b.grabber = &g;
            QHash<QString, qsizetype> told;
            auto backend = b.make();
            backend.expanded = [&told](const QString& url, const QList<ResolverLink>& links) { told.insert(url, links.size()); };
            g.setResolver(&r);
            g.setBackend(std::move(backend));
            g.setEnabled(true, false);
            QVERIFY(g.grab(folder, {}, false, {}, {}, mode) != 0);
            QVERIFY(g.grab(page, {}, true, {}, {}, mode) != 0);
            QTRY_COMPARE(g.crawling(), 0);
            QCOMPARE(told, (QHash<QString, qsizetype>{{folder, 2}}));
        }
    }

    /// hoster.md §4: the hoster gives no list, the one published in ed3k is taken; its files are
    /// tried though their links are dead, with their other links as mirrors
    void publishedListWhenTheHosterHasNone()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        FakeResolver r;
        const QString gone = QStringLiteral("https://files.example/folder/gone");
        const QString unknown = QStringLiteral("https://files.example/folder/unknown");
        const QString file = QStringLiteral("https://files.example/a.bin");
        Backend b;
        b.grabber = &g;
        b.offline.insert(file);
        auto backend = b.make();
        QStringList crawled;
        std::function<void(const QList<ResolverLink>&)> waiting;
        backend.crawling = [&crawled](const QString& url) { crawled << url; };
        backend.published = [&](const QString& url, std::function<void(const QList<ResolverLink>&)> done) {
            if (url == gone)
                waiting = std::move(done);
            return url == gone;
        };
        bool known = false;
        backend.knownInEd3k = [&](const QString& url) { return known && url == file; };
        backend.mirrorsOf = [&](const QString& url) { return url == file ? QStringList{QStringLiteral("https://other.example/a")} : QStringList{}; };
        g.setResolver(&r);
        g.setBackend(std::move(backend));
        g.setEnabled(true, false);
        QVERIFY(g.grab(gone, {}, false, {}, {}, Ed3kLinkGrabber::Mode::List) != 0);
        QTRY_VERIFY(waiting);
        QCOMPARE(crawled, QStringList{gone});
        QCOMPARE(g.crawling(), 1);   // still at it
        known = true;
        waiting({link(QStringLiteral("a.bin"))});
        QCOMPARE(g.crawling(), 0);
        QCOMPARE(g.links().size(), 1);
        QCOMPARE(g.links().first().status, Ed3kLinkGrabber::Status::Unknown);   // not Offline
        QCOMPARE(g.confirm({g.packages().first().id}, {}, false).size(), 1);
        QCOMPARE(std::get<0>(b.added.first()), (QList<QStringList>{{file, QStringLiteral("https://other.example/a")}}));

        // nothing looked for: the hoster's answer at once
        QSignalSpy spy(&g, &Ed3kLinkGrabber::grabbed);
        QVERIFY(g.grab(unknown, {}, false, {}, {}, Ed3kLinkGrabber::Mode::Ask) != 0);
        QTRY_COMPARE(spy.count(), 1);
        QCOMPARE(spy.first().at(3).toString(), QStringLiteral("gone"));

        // aborted while waiting: the late answer is dropped
        waiting = {};
        QVERIFY(g.grab(gone, {}, false, {}, {}, Ed3kLinkGrabber::Mode::List) != 0);
        QTRY_VERIFY(waiting);
        g.abortCrawls();
        QCOMPARE(g.crawling(), 0);
        waiting({link(QStringLiteral("z.bin"))});
        QVERIFY(g.links().isEmpty());
    }

    /// a file named in ed3k after its link was found offline is tried too
    void offlineLinkKnownLater()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        FakeResolver r;
        Backend b;
        b.grabber = &g;
        const ResolverLink a = link(QStringLiteral("a.bin"));
        b.offline.insert(a.url);
        g.setResolver(&r);
        g.setBackend(b.make());
        g.setEnabled(true, false);
        QCOMPARE(g.add({a}, {}), 1);
        QCOMPARE(g.links().first().status, Ed3kLinkGrabber::Status::Offline);
        g.onKnownInEd3k({a.url, QStringLiteral("https://files.example/not-listed")});
        QCOMPARE(g.links().first().status, Ed3kLinkGrabber::Status::Unknown);
    }

    void grabManyLinks()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        FakeResolver r;
        Backend b;
        b.grabber = &g;
        g.setResolver(&r);
        g.setBackend(b.make());
        g.setEnabled(true, false);
        // a pasted list of thousands: crawled whole (was refused as "no new links" past 1000)
        QStringList lines;
        for (int i = 0; i < 3700; ++i)
            lines << QStringLiteral("https://files.example/f/%1").arg(i);
        QString why;
        QVERIFY(g.grab(lines.join(QLatin1Char('\n')), QStringLiteral("test"), false, {}, {},
                       Ed3kLinkGrabber::Mode::List, false, false, {}, &why) != 0);
        QVERIFY(why.isEmpty());
        // past the queue: refused with its own reason
        lines.clear();
        for (int i = 0; i < Ed3kLinkGrabber::kMaxQueuedCrawls; ++i)
            lines << QStringLiteral("https://other.example/f/%1").arg(i);
        QCOMPARE(g.grab(lines.join(QLatin1Char('\n')), QStringLiteral("test"), false, {}, {},
                        Ed3kLinkGrabber::Mode::List, false, false, {}, &why),
                 quint64(0));
        QVERIFY2(why.startsWith(QStringLiteral("too many links")), qPrintable(why));
    }

    void grabDeep()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        FakeResolver r;
        r.folders.insert(QStringLiteral("https://blog.example/post"), {link(QStringLiteral("d.bin"))});
        Backend b;
        b.grabber = &g;
        g.setResolver(&r);
        g.setBackend(b.make());
        QVERIFY(g.canDeepCrawl());
        QVERIFY(g.grab(QStringLiteral("https://blog.example/post"), {}, true, {}, {}, Ed3kLinkGrabber::Mode::List) != 0);
        QTRY_COMPARE(g.links().size(), 1);
        QCOMPARE(r.deepExpanded, QStringList{QStringLiteral("https://blog.example/post")});
    }

    /// #202: a copied page URL only the generic plugin takes is dropped; a file link is crawled
    void clipboardSkipsGenericPages()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        FakeResolver r;
        r.genericSites = {QStringLiteral("web.example")};
        r.folders.insert(QStringLiteral("https://web.example/a.epub"), {link(QStringLiteral("a.epub"))});
        Backend b;
        b.grabber = &g;
        g.setResolver(&r);
        g.setBackend(b.make());
        QSignalSpy spy(&g, &Ed3kLinkGrabber::grabbed);
        QVERIFY(g.grab(QStringLiteral("https://web.example/news/today\nhttps://web.example/a.epub"), {}, false, {}, {},
                       Ed3kLinkGrabber::Mode::Ask, true) != 0);
        QTRY_COMPARE(spy.size(), 1);
        QCOMPARE(r.expanded, QStringList{QStringLiteral("https://web.example/a.epub")});
    }

    void clipboardAskDropsUnmatched()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        FakeResolver r;
        r.folders.insert(QStringLiteral("https://files.example/a"), {link(QStringLiteral("a.bin"))});
        Backend b;
        b.grabber = &g;
        g.setResolver(&r);
        g.setBackend(b.make());
        QSignalSpy spy(&g, &Ed3kLinkGrabber::grabbed);
        const quint64 token = g.grab(QStringLiteral("https://files.example/a\nhttps://news.example/article"),
                                     QStringLiteral("clipboard"), false, {}, {}, Ed3kLinkGrabber::Mode::Ask, true);
        QVERIFY(token != 0);
        QTRY_COMPARE(spy.size(), 1);
        QCOMPARE(spy[0][0].toULongLong(), token);
        const auto links = spy[0][2].value<QList<ResolverLink>>();
        QCOMPARE(links.size(), 1);
        QCOMPARE(links[0].name, QStringLiteral("a.bin"));
        // the unmatched one never reached expand; nothing went into the list
        QCOMPARE(r.expanded, QStringList{QStringLiteral("https://files.example/a")});
        QVERIFY(g.links().isEmpty());

        // nothing a plugin takes: an empty answer with a reason
        spy.clear();
        QVERIFY(g.grab(QStringLiteral("https://news.example/b"), {}, false, {}, {}, Ed3kLinkGrabber::Mode::Ask, true) != 0);
        QTRY_COMPARE(spy.size(), 1);
        QVERIFY(spy[0][2].value<QList<ResolverLink>>().isEmpty());
        QCOMPARE(spy[0][3].toString(), QStringLiteral("noPlugin"));
    }

    /// #307: a link still on the clipboard after a restart is not offered again when it is a
    /// download or was removed; a folder's listed/removed files stay out, the new one is offered
    void clipboardSkipsListedAndRemoved()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        FakeResolver r;
        r.folders.insert(QStringLiteral("https://files.example/dir"),
                         {link(QStringLiteral("x.bin")), link(QStringLiteral("y.bin")), link(QStringLiteral("z.bin"))});
        Backend b;
        b.grabber = &g;
        b.items = {QStringLiteral("https://files.example/a"), QStringLiteral("https://files.example/x.bin")};
        b.removed = {QStringLiteral("https://files.example/b"), QStringLiteral("https://files.example/y.bin")};
        g.setResolver(&r);
        g.setBackend(b.make());
        QSignalSpy spy(&g, &Ed3kLinkGrabber::grabbed);
        // nothing new: no crawl at all
        QCOMPARE(g.grab(QStringLiteral("https://files.example/a\nhttps://files.example/b"), {}, false, {}, {},
                        Ed3kLinkGrabber::Mode::Ask, true), quint64(0));
        QVERIFY(r.expanded.isEmpty());

        QVERIFY(g.grab(QStringLiteral("https://files.example/dir"), {}, false, {}, {}, Ed3kLinkGrabber::Mode::Ask, true) != 0);
        QTRY_COMPARE(spy.size(), 1);
        const auto links = spy[0][2].value<QList<ResolverLink>>();
        QCOMPARE(links.size(), 1);
        QCOMPARE(links[0].name, QStringLiteral("z.bin"));

        // a paste is no clipboard watch: removed links are crawled
        spy.clear();
        QVERIFY(g.grab(QStringLiteral("https://files.example/dir"), {}, false, {}, {}, Ed3kLinkGrabber::Mode::Ask, false) != 0);
        QTRY_COMPARE(spy.size(), 1);
        QCOMPARE(spy[0][2].value<QList<ResolverLink>>().size(), 3);
    }

    void changesCoalesced()
    {
        QTemporaryDir tmp;
        Ed3kLinkGrabber g(tmp.path());
        Backend b;
        b.grabber = &g;
        g.setBackend(b.make());
        QSignalSpy spy(&g, &Ed3kLinkGrabber::changed);
        g.add({link(QStringLiteral("a.bin")), link(QStringLiteral("b.bin"))}, {});
        QTRY_COMPARE(spy.size(), 1);
        const auto d = spy[0][0].value<Ed3kLinkGrabber::Delta>();
        QCOMPARE(d.links.size(), 2);
        QCOMPARE(d.packages.size(), 2);
        spy.clear();
        g.remove({byName(g, QStringLiteral("a.bin"))->id}, {});
        QTRY_COMPARE(spy.size(), 1);
        const auto r = spy[0][0].value<Ed3kLinkGrabber::Delta>();
        QCOMPARE(r.removedLinks.size(), 1);
        QCOMPARE(r.removedPackages.size(), 1);
    }

    void hdVariantPicked()
    {
        const auto v = [](int h) { return ResolverVariant{QStringLiteral("u%1").arg(h), QStringLiteral("%1p").arg(h), {}, h}; };
        // best of at most 1080 lines; first of a height wins
        QCOMPARE(hdVariant({v(2160), v(1440), v(1080), v(1080), v(720)}, 0), 2);
        QCOMPARE(hdVariant({v(360), v(720), v(480)}, 0), 1);
        // only above HD: the smallest of those
        QCOMPARE(hdVariant({v(4320), v(1440), v(2160)}, 0), 1);
        // no video (audio, subtitles): the resolver's pick
        QCOMPARE(hdVariant({v(0), v(0), v(0)}, 2), 2);
        QCOMPARE(hdVariant({v(0), v(0)}, 7), 0);
        QCOMPARE(hdVariant({}, 0), -1);
    }

    void resolverLinksTakeHdVariant()
    {
        // #344: JD's youtubev2:// pattern never reaches the core, the variants' http urls do
        const auto variant = [](const char* q, const char* name, int h) {
            const QString n = QString::fromLatin1(name);
            return QJsonObject{{QStringLiteral("url"), QString(QStringLiteral("https://www.youtube.com/watch?v=a#variant=") + QString::fromLatin1(q))},
                               {QStringLiteral("name"), n},
                               {QStringLiteral("file"), QString(QStringLiteral("T (") + n + QStringLiteral(").mp4"))},
                               {QStringLiteral("height"), h}};
        };
        QJsonObject bad = variant("x", "720p", 720);
        bad.insert(QStringLiteral("url"), QStringLiteral("youtubev2://a/x"));
        const QJsonObject media{{QStringLiteral("url"), variant("Yg", "2160p", 2160).value(QStringLiteral("url"))},
                                {QStringLiteral("name"), QStringLiteral("T (2160p).mp4")},
                                {QStringLiteral("host"), QStringLiteral("youtube.com")},
                                {QStringLiteral("package"), QStringLiteral("T")},
                                {QStringLiteral("variant"), 0},
                                {QStringLiteral("variants"), QJsonArray{variant("Yg", "2160p", 2160), variant("Yw", "1080p", 1080), bad}}};
        const QJsonObject plain{{QStringLiteral("url"), QStringLiteral("https://files.example/a.bin")},
                                {QStringLiteral("name"), QStringLiteral("a.bin")},
                                {QStringLiteral("dir"), QJsonArray{QStringLiteral("Disc 1"), QStringLiteral("x/y")}},
                                {QStringLiteral("host"), QStringLiteral("files.example")}};
        const QByteArray line = QJsonDocument(QJsonObject{{QStringLiteral("ev"), QStringLiteral("links")},
                                                          {QStringLiteral("id"), 5},
                                                          {QStringLiteral("links"), QJsonArray{media, plain}}})
                                    .toJson(QJsonDocument::Compact);
        const auto ev = Ed3kJdResolver::parseEvent(line);
        QVERIFY(ev);
        const QList<ResolverLink>& links = ev->second.links;
        QCOMPARE(links.size(), 2);
        QCOMPARE(links[0].variants.size(), 2);   // the non-http one dropped
        QCOMPARE(links[0].variant, 1);
        QCOMPARE(links[0].url, QStringLiteral("https://www.youtube.com/watch?v=a#variant=Yw"));
        QCOMPARE(links[0].name, QStringLiteral("T (1080p).mp4"));
        QCOMPARE(links[0].package, QStringLiteral("T"));
        QVERIFY(links[0].dir.isEmpty());   // an older resolver, or none told
        QCOMPARE(links[1].dir, (QStringList{QStringLiteral("Disc 1"), QStringLiteral("x/y")}));
        QVERIFY(links[1].variants.isEmpty());
        QCOMPARE(links[1].variant, -1);
    }

    void variantSwitchedAndSaved()
    {
        QTemporaryDir tmp;
        const auto make = [](const QString& tag, int h) {
            return ResolverVariant{QStringLiteral("https://media.example/v.mp4?q=") + tag, tag, tag + QStringLiteral(".mp4"), h};
        };
        ResolverLink video = link(QStringLiteral("v.mp4?q=1080p"), 0, QStringLiteral("media.example"));
        video.name = QStringLiteral("1080p.mp4");
        video.variants = {make(QStringLiteral("2160p"), 2160), make(QStringLiteral("1080p"), 1080), make(QStringLiteral("720p"), 720)};
        video.variant = 1;
        quint32 id = 0;
        {
            Ed3kLinkGrabber g(tmp.path());
            Backend b;
            b.grabber = &g;
            g.setBackend(b.make());
            QCOMPARE(g.add({video, link(QStringLiteral("plain.bin"))}, QStringLiteral("src")), 2);
            id = g.links().first().id;
            QCOMPARE(g.link(id)->variant, 1);
            // a name no link has, or a link without qualities: nothing
            QCOMPARE(g.setVariant({id}, QStringLiteral("480p")), 0);
            QCOMPARE(g.setVariant({byName(g, QStringLiteral("plain.bin"))->id}, QStringLiteral("720p")), 0);
            QCOMPARE(g.setVariant({id, byName(g, QStringLiteral("plain.bin"))->id}, QStringLiteral("720p")), 1);
            const auto* k = g.link(id);
            QCOMPARE(k->variant, 2);
            QCOMPARE(k->url, QStringLiteral("https://media.example/v.mp4?q=720p"));
            QCOMPARE(k->status, Ed3kLinkGrabber::Status::Online);   // checked again
            // the same again: no change
            QCOMPARE(g.setVariant({id}, QStringLiteral("720p")), 0);
            // confirmed: the chosen quality's url downloads
            g.confirm({}, {id}, false);
            QCOMPARE(b.added.size(), 1);
            QCOMPARE(std::get<0>(b.added.first()).first().first(), QStringLiteral("https://media.example/v.mp4?q=720p"));
            // added once more: saved with its qualities
            QCOMPARE(g.add({video}, QStringLiteral("src")), 1);
        }
        eMule::BackgroundFileWriter::instance().flush();
        Ed3kLinkGrabber g(tmp.path());
        g.load();
        bool found = false;
        for (const auto& k : g.links())
            if (k.variants.size() == 3) {
                found = true;
                QCOMPARE(k.variant, 1);
                QCOMPARE(k.variants[2].file, QStringLiteral("720p.mp4"));
                QCOMPARE(k.variants[0].height, 2160);
            }
        QVERIFY(found);
    }

    void savedAndLoaded()
    {
        QTemporaryDir tmp;
        {
            Ed3kLinkGrabber g(tmp.path());
            // nothing: no file under config/ed3k
            g.save();
            QVERIFY(!QFileInfo::exists(tmp.filePath(QStringLiteral("ed3k/hoster/linkgrabber.json"))));
            Backend b;
            b.grabber = &g;
            b.offline.insert(link(QStringLiteral("gone.bin")).url);
            g.setBackend(b.make());
            g.add({link(QStringLiteral("keep.part1.rar")), link(QStringLiteral("gone.bin"))}, QStringLiteral("src"), {},
                  {QStringLiteral("pw")});
            g.setLinksEnabled({byName(g, QStringLiteral("gone.bin"))->id}, false);
        }   // the destructor writes what waits
        eMule::BackgroundFileWriter::instance().flush();   // saves are queued (report 43)
        QVERIFY(QFileInfo::exists(tmp.filePath(QStringLiteral("ed3k/hoster/linkgrabber.json"))));
        Ed3kLinkGrabber g(tmp.path());
        g.load();
        QCOMPARE(g.links().size(), 2);
        QCOMPARE(g.packages().size(), 2);
        const auto* keep = byName(g, QStringLiteral("keep.part1.rar"));
        QVERIFY(keep);
        QCOMPARE(keep->status, Ed3kLinkGrabber::Status::Online);
        QCOMPARE(g.package(keep->packageId)->name, QStringLiteral("keep"));
        QCOMPARE(g.package(keep->packageId)->passwords, QStringList{QStringLiteral("pw")});
        QCOMPARE(g.package(keep->packageId)->source, QStringLiteral("src"));
        const auto* gone = byName(g, QStringLiteral("gone.bin"));
        QVERIFY(gone && !gone->enabled && gone->status == Ed3kLinkGrabber::Status::Offline);
        // new ids go on after the loaded ones
        Backend b;
        b.grabber = &g;
        g.setBackend(b.make());
        g.add({link(QStringLiteral("new.bin"))}, {});
        QVERIFY(byName(g, QStringLiteral("new.bin"))->id > keep->id);
    }
};

QTEST_GUILESS_MAIN(tst_LinkGrabber)
#include "tst_LinkGrabber.moc"
