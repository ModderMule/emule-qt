/// @file tst_Ed3kHide.cpp
/// @brief Hiding (hops.md §1), the global switch (Ed3kHide, batch 15): the prefs start and
/// stop the anonymous node live; one hop count for every use; new shares and downloads go
/// under the anonymous key while hiding, older ones keep theirs; keyed events reach only the
/// joins that know the anonymous key; moving a file asks nothing here (the GUI asks) and
/// closes it under one key first; the anonymous credit key follows each start; the status
/// (hide, kadOffline) over IPC. One node on loopback: no hop nodes, so paths stay unbuilt
/// ("waitingForHops").

#include "utils/BackgroundFileWriter.h"
#include "Ed3kBridge.h"
#include "Ed3kCredit.h"
#include "Ed3kDownloads.h"
#include "Ed3kHide.h"
#include "Ed3kHideBridge.h"
#include "Ed3kJoinBase.h"
#include "Ed3kSession.h"
#include "Ed3kShared.h"

#include "prefs/Preferences.h"

#include <QCborMap>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

using namespace eMule;
using namespace eMule::ed3k;

namespace {

QByteArray payload(int size, int seed)
{
    QByteArray data(size, Qt::Uninitialized);
    for (int i = 0; i < size; ++i)
        data[i] = char((i * 7 + seed * 31 + (i >> 9)) & 0xFF);
    return data;
}

bool writeFile(const QString& path, const QByteArray& data)
{
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
}

class FakeSource final : public SharedFileSource {
public:
    std::vector<SharedEntry> entries;
    std::vector<SharedEntry> files() const override { return entries; }
    std::optional<SharedEntry> find(const QByteArray& md4) const override
    {
        for (const auto& e : entries)
            if (e.md4 == md4)
                return e;
        return std::nullopt;
    }
};

/// A join of the node key only (not anonCapable): shares a blob, or a member file.
class NodeJoin final : public Ed3kJoinBase {
public:
    explicit NodeJoin(Ed3kSession& s, const QString& dir, const QString& tag = QStringLiteral("nodejoin"))
        : Ed3kJoinBase(s, dir, tag, nullptr) {}
    void start() override { beginStart(); }
    void stop() override { closeAll(); }
    std::optional<::ed3k::Root> share(const QByteArray& data) { return shareBlob(data, QStringLiteral("blob.bin"), std::nullopt); }
    static auto hash(const QString& path) { return hashNow(path); }
    bool setWithheld(const QString& owner, const std::vector<::ed3k::Root>& members) const { return withholdSet(owner, members); }
    using Ed3kJoinBase::anonCapable;
    using Ed3kJoinBase::blobKeyOf;
    using Ed3kJoinBase::isShared;
    using Ed3kJoinBase::keepBlob;
    using Ed3kJoinBase::keepMember;
    using Ed3kJoinBase::shareKept;
    QHash<int, QString> keptPaths;   ///< member files of the kept jobs
    using Ed3kJoinBase::setKeyOf;
    /// a verified member of job @p owner, as a torrent join shares it
    bool shareFile(const FileHash& h, const QString& owner, int member)
    {
        return shareMember(::ed3k::SharedFile{h.root, h.size, "member.bin", std::nullopt, std::nullopt, ::ed3k::Have::complete(),
                                              std::span{h.hashes}},
                           owner, member);
    }

protected:
    std::vector<std::uint64_t> wantedBlocks(const Download&) const override { return {}; }
    void onFileBlock(const Download&, const ::ed3k::event::Block&) override {}
    void onBlobFetched(const QString&, int, const ::ed3k::Root&, const QByteArray&) override {}
    std::optional<FileRead> sharedRead(const Shared&, std::uint64_t, std::uint32_t) const override { return std::nullopt; }
    bool hasOwner(const QString&) const override { return false; }
    bool keepsOwner(const QString&) const override { return !keptPaths.isEmpty(); }
    QString keptMemberPath(const QString&, int member) const override { return keptPaths.value(member); }
    void saveOwner(const QString&) override {}
};

Ed3kSettings loopback(const QString& dir)
{
    Ed3kSettings s;
    s.configDir = dir;
    s.udpPort = 0;
    s.bindAddress = QHostAddress::LocalHost;
    s.network = QStringLiteral("ed3k hide test");
    s.forceOpen = true;
    return s;
}

Ed3kHideSettings hidden(int hops = 1)
{
    Ed3kHideSettings h;
    h.on = true;
    h.hops = hops;
    return h;
}

QByteArray md4Of(char c)
{
    return QByteArray(16, c);
}

QString hexOf(const ::ed3k::Root& r)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(r.bytes.data()), 32).toHex());
}

} // namespace

class tst_Ed3kHide : public QObject {
    Q_OBJECT

private slots:
    void cleanup();
    void prefStartsAndStopsTheAnonymousNode();
    void forwardingWithoutHiding();
    void oneHopCountForEveryUse();
    void zeroHops();
    void newUsesFollowTheSwitch();
    void keyedEventsReachOnlyAnonCapableJoins();
    void newSharesGoAnonymousOldOnesKeepTheirKey();
    void sharesFallBackToTheNodeKeyLongAfterHidingWentOff();
    void movingAFileClosesItUnderTheOtherKey();
    void aNodeKeyJoinNeverTakesTheSharedFilesKey();
    void aWholeShareMovedTellsOnce();
    void anAnonymousShareIsNotToldOnEd2kWhileEd2kIsOff();
    void aJoinsAnonSwitchTakesItsFilesAndSetAlong();
    void aManifestNeverNamesAnonymousFilesUnderTheNodeKey();
    void downloadsFollowTheSwitch();
    void aDownloadBeforeTheAnonymousNodeRunsFollowsThePref();
    void anonymousHttpSourcesNeedTheProxy();
    void anonymousCreditKeyAfterEachStart();
    void newAnonymousKeyRestartsTheNode();
    void statusOverIpc();
};

void tst_Ed3kHide::cleanup()
{
    Ed3kHideBridge::setTargets(nullptr, nullptr, nullptr);
    Ed3kBridge::setSession(nullptr);
}

void tst_Ed3kHide::prefStartsAndStopsTheAnonymousNode()
{
    QTemporaryDir dir;
    Ed3kSession s;
    // before the start: kept, applied at start
    s.setHideSettings(hidden());
    QVERIFY(!s.hide().hiding());
    QSignalSpy started(&s.hide(), &Ed3kHide::started);
    QSignalSpy stopped(&s.hide(), &Ed3kHide::stopped);
    QVERIFY(s.start(loopback(dir.path())));
    QVERIFY(s.hide().hiding());
    QCOMPARE(started.count(), 1);
    const auto id = s.hide().anonId();
    QVERIFY(id.has_value());
    QVERIFY(*id != *s.nodeId());   // never the node key (§1)
    // the seed: a secret, owner-only
    const QString seed = QDir(s.stateDir()).filePath(Ed3kHide::kSeedFile);
    QVERIFY(QFile::exists(seed));
    QCOMPARE(QFile(seed).size(), 32);
#ifndef Q_OS_WIN
    QCOMPARE(QFile::permissions(seed) & (QFile::ReadGroup | QFile::ReadOther | QFile::WriteGroup | QFile::WriteOther),
             QFile::Permissions{});
#endif

    // off live: no restart of the node
    const QString nodeId = s.nodeIdHex();
    Ed3kHideSettings off = hidden();
    off.on = false;
    s.setHideSettings(off);
    QVERIFY(!s.hide().hiding());
    QVERIFY(!s.engine()->anonId()->has_value());
    QCOMPARE(stopped.count(), 1);
    QCOMPARE(s.nodeIdHex(), nodeId);

    // on again: the same anonymous key (anon.key kept)
    s.setHideSettings(hidden());
    QCOMPARE(s.hide().anonId(), id);
    QCOMPARE(started.count(), 2);
    s.stop();
    QVERIFY(!s.hide().hiding());
    QCOMPARE(stopped.count(), 2);
}

void tst_Ed3kHide::forwardingWithoutHiding()
{
    QTemporaryDir dir;
    Ed3kSession s;
    Ed3kHideSettings h;
    h.forward = true;
    s.setHideSettings(h);
    QVERIFY(!s.hide().forwarding());   // not started
    QVERIFY(s.start(loopback(dir.path())));
    QVERIFY(s.hide().forwarding());
    QVERIFY(!s.hide().hiding());
    h.forward = false;   // live
    s.setHideSettings(h);
    QVERIFY(!s.hide().forwarding());
    s.setHideSettings(hidden());   // always on while hiding
    QVERIFY(s.hide().forwarding());
    h.forward = true;
    s.setHideSettings(h);          // hiding off, forwarding stays
    QVERIFY(!s.hide().hiding());
    QVERIFY(s.hide().forwarding());
    s.stop();
    QVERIFY(!s.hide().forwarding());
}

void tst_Ed3kHide::oneHopCountForEveryUse()
{
    // HideCfg::uniform: out and in, every per-type count inherits (0); Ed3kHide names each (below)
    const auto cfg = ::ed3k::HideCfg::uniform(2);
    QCOMPARE(int(cfg.hopsOut), 2);
    QCOMPARE(int(cfg.hopsIn), 2);
    QCOMPARE(int(cfg.gates), 1);
    for (const auto per : {cfg.lookupHops, cfg.downloadHops, cfg.shareHops, cfg.publishHops, cfg.roomHops, cfg.paidHops})
        QCOMPARE(int(per), 0);

    QTemporaryDir dir;
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    for (const int hops : {1, 2, 3}) {
        s.setHideSettings(hidden(hops));
        QVERIFY2(s.hide().hiding(), qPrintable(QString::number(hops)));
        QCOMPARE(s.status().hide.hops, hops);
    }
    // out of range: 0 to 3 only
    s.setHideSettings(hidden(7));
    QCOMPARE(s.hide().settings().hops, 3);
    // was: hidden(0) gave 1 (now 0, zeroHops)
    s.stop();

    // what anonStart is given: every use at the one count (0 inherits), nothing under the node key
    const auto two = Ed3kHide::hideCfg(2);
    QCOMPARE(int(two.hopsOut), 2);
    QCOMPARE(int(two.hopsIn), 2);
    QCOMPARE(int(two.gates), 1);
    for (const auto per : {two.lookupHops, two.downloadHops, two.shareHops, two.publishHops, two.roomHops, two.paidHops})
        QCOMPARE(int(per), 0);
    QCOMPARE(int(two.nodeKeyUses), 0);
    QVERIFY(Ed3kHide::hideCfg(9).hopsOut != ::ed3k::HideCfg::kHopsOff);
}

// hops.md §2.6: 0 = deniable, not hidden; forwarding for others is always on while hiding
void tst_Ed3kHide::zeroHops()
{
    Ed3kHideSettings h = hidden(0);
    QCOMPARE(Ed3kHide::normalized(h).hops, 0);
    h.hops = -3;
    QCOMPARE(Ed3kHide::normalized(h).hops, 0);
    const auto zero = Ed3kHide::hideCfg(0);
    QCOMPARE(int(zero.hopsOut), 0);
    QCOMPARE(int(zero.hopsIn), 0);

    QTemporaryDir dir;
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    s.setHideSettings(hidden(0));
    QCOMPARE(s.hide().settings().hops, 0);
    // hiding runs (a core without 0 hops yet takes 1)
    QVERIFY(s.hide().hiding());
    s.stop();
}

// hops.md §1: a new use (search, live, set, room, paid) goes under the anonymous key while
// hiding runs, else the node key; nothing under the anonymous key while off
void tst_Ed3kHide::newUsesFollowTheSwitch()
{
    QTemporaryDir dir;
    Ed3kSession s;
    QCOMPARE(s.hide().keyForUse(), ::ed3k::KeyKind::Node);
    QVERIFY(s.start(loopback(dir.path())));
    QCOMPARE(s.hide().keyForUse(), ::ed3k::KeyKind::Node);
    s.setHideSettings(hidden());
    QCOMPARE(s.hide().keyForUse(), ::ed3k::KeyKind::Anon);
    Ed3kHideSettings off = hidden();
    off.on = false;
    s.setHideSettings(off);
    QCOMPARE(s.hide().keyForUse(), ::ed3k::KeyKind::Node);
    s.stop();
    QCOMPARE(s.hide().keyForUse(), ::ed3k::KeyKind::Node);
}

void tst_Ed3kHide::keyedEventsReachOnlyAnonCapableJoins()
{
    namespace e = ::ed3k::event;
    QTemporaryDir dir;
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    s.setHideSettings(hidden());
    NodeJoin node(s, dir.path());
    node.start();
    const auto blob = node.share(payload(5000, 1));
    QVERIFY(blob);

    // the anonymous node's FileRequested of a root the node key shares: never taken for it
    // as the session dispatches: every event keyed, the node key's also on eventPolled
    const auto send = [&s](const ::ed3k::Event& ev, ::ed3k::KeyKind key) {
        bool handled = false;
        emit s.keyedEventPolled(ev, key, &handled);
        if (key == ::ed3k::KeyKind::Node)
            emit s.eventPolled(ev, &handled);
        return handled;
    };
    ::ed3k::NodeId asker;
    asker.bytes.fill(9);
    QVERIFY(!send(e::FileRequested{asker, *blob, std::nullopt, true, false, true}, ::ed3k::KeyKind::Anon));
    QVERIFY(send(e::FileRequested{asker, *blob, std::nullopt, true, false, true}, ::ed3k::KeyKind::Node));

    // the share list (anonCapable) answers its anonymous file's request (anonQueueSet)
    FakeSource src;
    const QByteArray data = payload(300 * 1024, 2);
    const QString path = QDir(dir.path()).filePath(QStringLiteral("anon.bin"));
    QVERIFY(writeFile(path, data));
    src.entries.push_back(SharedEntry{md4Of('a'), path, QStringLiteral("anon.bin"), std::uint64_t(data.size())});
    Ed3kShared shared(s, src, dir.path());
    shared.start();
    QTRY_VERIFY_WITH_TIMEOUT(shared.rootOf(md4Of('a')).has_value(), 20000);
    const auto root = *shared.rootOf(md4Of('a'));
    QCOMPARE(*s.engine()->fileKey(root), std::optional(::ed3k::KeyKind::Anon));
    QVERIFY(send(e::FileRequested{asker, root, std::nullopt, true, false, false}, ::ed3k::KeyKind::Anon));

    // a slot of eventPolled never sees an event of the anonymous node
    int anonSeen = 0;
    int mixed = 0;
    connect(&s, &Ed3kSession::keyedEventPolled, this, [&](const ::ed3k::Event&, ::ed3k::KeyKind key, bool*) {
        if (key == ::ed3k::KeyKind::Anon)
            ++anonSeen;
    });
    connect(&s, &Ed3kSession::eventPolled, this, [&](const ::ed3k::Event&, bool*) {
        if (s.eventKey() == ::ed3k::KeyKind::Anon)
            ++mixed;
    });
    QTest::qWait(1500);
    s.pump();
    QCOMPARE(mixed, 0);
    qInfo("anonymous events seen: %d", anonSeen);
    shared.stop();
    node.stop();
    s.stop();
}

void tst_Ed3kHide::newSharesGoAnonymousOldOnesKeepTheirKey()
{
    QTemporaryDir dir;
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    FakeSource src;
    const QByteArray old = payload(260 * 1024, 3);
    const QString oldPath = QDir(dir.path()).filePath(QStringLiteral("old.bin"));
    QVERIFY(writeFile(oldPath, old));
    src.entries.push_back(SharedEntry{md4Of('o'), oldPath, QStringLiteral("old.bin"), std::uint64_t(old.size())});
    Ed3kShared shared(s, src, dir.path());
    shared.start();
    QTRY_VERIFY_WITH_TIMEOUT(shared.rootOf(md4Of('o')).has_value(), 20000);
    QCOMPARE(shared.keyOfFile(md4Of('o')), std::optional(::ed3k::KeyKind::Node));
    QTRY_VERIFY_WITH_TIMEOUT(shared.aliasPublished(md4Of('o')), 5000);   // ALIAS queued

    // hiding on: the shared file keeps its key; a new one goes under the anonymous key
    s.setHideSettings(hidden());
    QCOMPARE(shared.keyOfFile(md4Of('o')), std::optional(::ed3k::KeyKind::Node));
    const QByteArray fresh = payload(270 * 1024, 4);
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("new.bin"));
    QVERIFY(writeFile(freshPath, fresh));
    const SharedEntry entry{md4Of('n'), freshPath, QStringLiteral("new.bin"), std::uint64_t(fresh.size())};
    src.entries.push_back(entry);
    shared.onFileAdded(entry);
    QTRY_VERIFY_WITH_TIMEOUT(shared.rootOf(md4Of('n')).has_value(), 20000);
    const auto anonRoot = *shared.rootOf(md4Of('n'));
    QCOMPARE(shared.keyOfFile(md4Of('n')), std::optional(::ed3k::KeyKind::Anon));
    QCOMPARE(*s.engine()->fileKey(anonRoot), std::optional(::ed3k::KeyKind::Anon));
    // eD2K is never anonymous: no ed2k ALIAS for it
    QVERIFY(!shared.aliasPublished(md4Of('n')));
    QCOMPARE(s.status().hide.anonFiles, 1);

    // hiding off: the anonymous file is not served by the node key
    Ed3kHideSettings off;
    s.setHideSettings(off);
    QVERIFY(!shared.rootOf(md4Of('n')).has_value());
    QVERIFY(!shared.sharesRoot(anonRoot));
    QCOMPARE(shared.keyOfFile(md4Of('n')), std::optional(::ed3k::KeyKind::Anon));
    QVERIFY(shared.rootOf(md4Of('o')).has_value());
    // back on: shared again under the anonymous key
    s.setHideSettings(hidden());
    QVERIFY(shared.rootOf(md4Of('n')).has_value());
    QCOMPARE(*s.engine()->fileKey(anonRoot), std::optional(::ed3k::KeyKind::Anon));

    // a restart keeps each key (keys.json)
    shared.stop();
    s.stop();
    eMule::BackgroundFileWriter::instance().flush();   // saves are queued (report 43)
    QVERIFY(QFile::exists(QDir(dir.path()).filePath(QStringLiteral("ed3k/") + Ed3kHide::kKeysFile)));
    QVERIFY(s.start(loopback(dir.path())));
    shared.start();
    QTRY_VERIFY_WITH_TIMEOUT(shared.rootOf(md4Of('n')).has_value() && shared.rootOf(md4Of('o')).has_value(), 20000);
    QCOMPARE(shared.keyOfFile(md4Of('n')), std::optional(::ed3k::KeyKind::Anon));
    QCOMPARE(shared.keyOfFile(md4Of('o')), std::optional(::ed3k::KeyKind::Node));
    shared.stop();
    s.stop();
}

// ed3k.hideFallbackDays: hiding turned off by accident ends no share for good. 14 days + 0 to 7
// random ones per file; reset by hiding on; the time kept over a restart; 0 = never; an
// unfinished download stays anonymous
void tst_Ed3kHide::sharesFallBackToTheNodeKeyLongAfterHidingWentOff()
{
    constexpr qint64 kDay = 24 * 3600;
    constexpr int kFiles = 40;
    QTemporaryDir dir;
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    s.setHideSettings(hidden());
    FakeSource src;
    const auto md4 = [](int i) { return QByteArray::number(i).rightJustified(16, '0'); };
    for (int i = 0; i < kFiles; ++i) {
        const QString path = QDir(dir.path()).filePath(QStringLiteral("f%1.bin").arg(i));
        const QByteArray data = payload(700, i);
        QVERIFY(writeFile(path, data));
        src.entries.push_back(SharedEntry{md4(i), path, QFileInfo(path).fileName(), std::uint64_t(data.size())});
    }
    Ed3kShared shared(s, src, dir.path());
    shared.start();
    const auto on = [&](::ed3k::KeyKind key) {
        return int(std::ranges::count_if(src.entries, [&](const auto& e) { return shared.rootOf(e.md4) && shared.keyOfFile(e.md4) == key; }));
    };
    QTRY_COMPARE_WITH_TIMEOUT(on(::ed3k::KeyKind::Anon), kFiles, 20000);
    Ed3kDownloads d(s, dir.path());
    d.setSearchEnabled(false);
    d.setDirs(QDir(dir.path()).filePath(QStringLiteral("temp")), QDir(dir.path()).filePath(QStringLiteral("incoming")));
    d.start();
    Ed3kDownloadSpec spec;
    spec.root.bytes.fill(0x44);
    spec.size = 600 * 1024;
    spec.name = QStringLiteral("unfinished.bin");
    QVERIFY(d.add(spec));

    s.hide().setFallbackClockAhead(100 * kDay);
    QCOMPARE(shared.fallBackKeys(), 0);   // hiding: never
    s.hide().setFallbackClockAhead(0);
    Ed3kHideSettings off;
    QCOMPARE(off.fallbackDays, 14);
    s.setHideSettings(off);
    s.hide().setFallbackClockAhead(14 * kDay - 60);
    QCOMPARE(shared.fallBackKeys(), 0);
    // on and off again: counted anew
    s.setHideSettings(hidden());
    s.setHideSettings(off);   // off since day 14
    s.hide().setFallbackClockAhead(22 * kDay);
    QCOMPARE(shared.fallBackKeys(), 0);

    // the time is kept over a restart
    d.stop();
    shared.stop();
    s.stop();
    eMule::BackgroundFileWriter::instance().flush();
    Ed3kSession s2;
    s2.setHideSettings(off);
    QVERIFY(s2.start(loopback(dir.path())));
    Ed3kDownloads d2(s2, dir.path());
    d2.setSearchEnabled(false);
    d2.setDirs(QDir(dir.path()).filePath(QStringLiteral("temp")), QDir(dir.path()).filePath(QStringLiteral("incoming")));
    d2.start();
    Ed3kShared again(s2, src, dir.path());
    again.start();
    QTRY_VERIFY_WITH_TIMEOUT(std::ranges::all_of(src.entries, [&](const auto& e) { return again.hashedRootOf(e.md4).has_value(); }), 20000);
    // spread over the week: some at its middle, not all
    s2.hide().setFallbackClockAhead(28 * kDay + 3 * kDay + kDay / 2);
    const int first = again.fallBackKeys();
    QVERIFY2(first > 0 && first < kFiles, qPrintable(QString::number(first)));
    // 0 = never
    Ed3kHideSettings never = off;
    never.fallbackDays = 0;
    s2.setHideSettings(never);
    s2.hide().setFallbackClockAhead(1000 * kDay);
    QCOMPARE(again.fallBackKeys(), 0);
    s2.setHideSettings(off);
    s2.hide().setFallbackClockAhead(36 * kDay);
    QCOMPARE(again.fallBackKeys(), kFiles - first);
    for (const auto& e : src.entries) {
        QVERIFY(again.rootOf(e.md4).has_value());
        QCOMPARE(*s2.engine()->fileKey(*again.rootOf(e.md4)), std::optional(::ed3k::KeyKind::Node));
    }
    QCOMPARE(d2.keyOfRoot(spec.root), ::ed3k::KeyKind::Anon);
    // hiding on again: a moved file stays under the node key
    s2.setHideSettings(hidden());
    QCOMPARE(again.keyOfFile(md4(0)), std::optional(::ed3k::KeyKind::Node));
    again.stop();
    d2.stop();
    s2.stop();
}

void tst_Ed3kHide::movingAFileClosesItUnderTheOtherKey()
{
    QTemporaryDir dir;
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    Ed3kBridge::setSession(&s);
    FakeSource src;
    const QByteArray data = payload(280 * 1024, 5);
    const QString path = QDir(dir.path()).filePath(QStringLiteral("m.bin"));
    QVERIFY(writeFile(path, data));
    src.entries.push_back(SharedEntry{md4Of('m'), path, QStringLiteral("m.bin"), std::uint64_t(data.size())});
    Ed3kShared shared(s, src, dir.path());
    Ed3kHideBridge::setTargets(&s, &shared, nullptr);
    shared.start();
    QTRY_VERIFY_WITH_TIMEOUT(shared.rootOf(md4Of('m')).has_value(), 20000);
    const auto root = *shared.rootOf(md4Of('m'));

    const auto move = [](const QString& what, bool toAnon) {
        Ipc::IpcMessage msg(Ipc::IpcMsgType::MoveEd3kFileKey, 3);
        msg.append(what);
        msg.append(toAnon);
        Ipc::IpcMessage reply;
        thePrefs.setEd3kEnabled(true);
        if (!Ed3kHideBridge::handleRequest(msg, [&](const Ipc::IpcMessage& r) { reply = r; }))
            return Ipc::IpcMessage{};
        return reply;
    };
    // not hiding: nothing goes to the anonymous key
    QVERIFY(!move(hexOf(root), true).fieldBool(0));
    QCOMPARE(*s.engine()->fileKey(root), std::optional(::ed3k::KeyKind::Node));

    s.setHideSettings(hidden());
    // by the MD4 of the shared file (the Shared Files list has no root)
    const auto r = move(QString::fromLatin1(md4Of('m').toHex()), true);
    QVERIFY(r.fieldBool(0));
    QCOMPARE(r.fieldMap(1).value(QStringLiteral("key")).toString(), QStringLiteral("Anonymous"));
    QCOMPARE(*s.engine()->fileKey(root), std::optional(::ed3k::KeyKind::Anon));
    QVERIFY(!shared.aliasPublished(md4Of('m')));
    // the same key again: refused
    QVERIFY(!move(hexOf(root), true).fieldBool(0));
    // back to the node key by root
    QVERIFY(move(hexOf(root), false).fieldBool(0));
    QCOMPARE(*s.engine()->fileKey(root), std::optional(::ed3k::KeyKind::Node));
    QTRY_VERIFY_WITH_TIMEOUT(shared.aliasPublished(md4Of('m')), 5000);   // ALIAS queued
    shared.stop();
    s.stop();
}

// report 100: a share of 44000 files moved to the anonymous key (and each start after it) blocked
// the core for minutes and sent a warning and a pop-up per file
void tst_Ed3kHide::aWholeShareMovedTellsOnce()
{
    const int n = std::max(3, qEnvironmentVariableIsSet("EMULE_STRESS_KEYMOVE") ? qEnvironmentVariableIntValue("EMULE_STRESS_KEYMOVE") : 200);
    QTemporaryDir dir;
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    FakeSource src;
    const auto md4 = [](int i) { return QByteArray::number(i).rightJustified(16, '0'); };
    for (int i = 0; i < n; ++i) {
        const QString name = QStringLiteral("Series part%1 common.bin").arg(i);
        const QByteArray data = QByteArray::number(i).leftJustified(600, 'x');
        QVERIFY(writeFile(QDir(dir.path()).filePath(name), data));
        src.entries.push_back(SharedEntry{md4(i), QDir(dir.path()).filePath(name), name, std::uint64_t(data.size())});
    }
    auto shared = std::make_unique<Ed3kShared>(s, src, dir.path());
    shared->start();   // hiding off: under the node key
    QTRY_VERIFY_WITH_TIMEOUT(std::ranges::all_of(src.entries, [&](const auto& e) { return shared->rootOf(e.md4).has_value(); }), 200000);
    s.setHideSettings(hidden());
    QSignalSpy told(shared.get(), &Ed3kShared::anonExposed);
    QElapsedTimer t;
    t.start();
    for (int i = 0; i < n; ++i)
        QVERIFY(shared->moveFileKey(*shared->rootOf(md4(i)), ::ed3k::KeyKind::Anon, md4(i)));
    qInfo("%d files moved in %lld ms", n, static_cast<long long>(t.elapsed()));
    for (int i = 0; i < n; ++i)
        QCOMPARE(shared->keyOfFile(md4(i)), std::optional(::ed3k::KeyKind::Anon));
    // the first by name at once, the rest as one
    QCOMPARE(told.count(), 1);
    QCOMPARE(told.at(0).at(2).toInt(), 0);
    QTRY_COMPARE_WITH_TIMEOUT(told.count(), 2, 10000);
    QCOMPARE(told.at(1).at(1).toString(), QStringLiteral("eD2K/Kad"));
    QCOMPARE(told.at(1).at(2).toInt(), n - 2);
    // the restart: every file taken back, then shared again in one pass
    t.start();
    shared->stop();
    qInfo("stopped in %lld ms", static_cast<long long>(t.restart()));
    shared->start();
    qInfo("started in %lld ms", static_cast<long long>(t.elapsed()));
    QVERIFY(std::ranges::all_of(src.entries, [&](const auto& e) { return shared->rootOf(e.md4).has_value(); }));
    QCOMPARE(shared->keyOfFile(md4(n - 1)), std::optional(::ed3k::KeyKind::Anon));
    shared.reset();
    s.stop();
}

// report: a finished torrent in Incoming flipped the shared file to the node key. A join of
// another network opening the root first under the node key must neither decide the shared
// file's key nor keep the root: it gives it up and is listed skipped (File Details).
void tst_Ed3kHide::aNodeKeyJoinNeverTakesTheSharedFilesKey()
{
    QTemporaryDir dir;
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    s.setHideSettings(hidden());
    const QByteArray data = payload(290 * 1024, 6);
    const QString path = QDir(dir.path()).filePath(QStringLiteral("t.bin"));
    QVERIFY(writeFile(path, data));
    const auto h = NodeJoin::hash(path);
    QVERIFY(h);

    // the torrent's member first: nothing claims the root yet, opened under the node key
    NodeJoin torrent(s, dir.path(), QStringLiteral("torrent"));
    torrent.start();
    QVERIFY(torrent.shareFile(*h, QStringLiteral("t1"), 0));
    QCOMPARE(*s.engine()->fileKey(h->root), std::optional(::ed3k::KeyKind::Node));

    // the share list of the same file: the anonymous key (hiding), the torrent gives it up
    FakeSource src;
    src.entries.push_back(SharedEntry{md4Of('t'), path, QStringLiteral("t.bin"), std::uint64_t(data.size())});
    Ed3kShared shared(s, src, dir.path());
    shared.start();
    QTRY_VERIFY_WITH_TIMEOUT(shared.rootOf(md4Of('t')).has_value(), 20000);
    QCOMPARE(*shared.rootOf(md4Of('t')), h->root);
    QCOMPARE(shared.keyOfFile(md4Of('t')), std::optional(::ed3k::KeyKind::Anon));
    QCOMPARE(s.hide().recorded(h->root), std::optional(::ed3k::KeyKind::Anon));
    QCOMPARE(*s.engine()->fileKey(h->root), std::optional(::ed3k::KeyKind::Anon));
    QVERIFY(!torrent.sharesRoot(h->root));
    QVERIFY(torrent.skipped(h->root));

    // File Details: the torrent row says why
    const auto states = Ed3kJoinBase::joinStatesAt(s, h->root);
    const auto row = std::ranges::find(states, QStringLiteral("torrent"), &Ed3kJoinBase::JoinState::tag);
    QVERIFY(row != states.end());
    QCOMPARE(row->kind, Ed3kJoinBase::JoinState::Kind::Skipped);
    QCOMPARE(row->reason, QStringLiteral("anonKey"));
    QCOMPARE(row->owners, QStringList{QStringLiteral("t1")});
    // its set (MEMBER rows under the node key) would name the anonymous root: left out
    QVERIFY(torrent.setWithheld(QStringLiteral("t1"), {}));
    QVERIFY(!torrent.setWithheld(QStringLiteral("t2"), {}));
    QVERIFY(torrent.setWithheld(QStringLiteral("t2"), {h->root}));

    // the other order (the shared file first, as after the fix's first start): left out
    torrent.stop();
    torrent.start();
    QVERIFY(!torrent.shareFile(*h, QStringLiteral("t1"), 0));
    QVERIFY(torrent.skipped(h->root));
    QCOMPARE(*s.engine()->fileKey(h->root), std::optional(::ed3k::KeyKind::Anon));
    QCOMPARE(shared.keyOfFile(md4Of('t')), std::optional(::ed3k::KeyKind::Anon));

    // the user moves it to the node key: the torrent may join again, the key stays the user's
    // browsing names it only when the user says so, and then without its eD2K hash
    QVERIFY(shared.browsable(false).empty());
    QCOMPARE(shared.browsable(true).size(), std::size_t(1));
    QVERIFY(!shared.browsable(true)[0].info.ed2k);
    QVERIFY(shared.moveFileKey(h->root, ::ed3k::KeyKind::Node));
    QCOMPARE(shared.browsable(false).size(), std::size_t(1));
    QVERIFY(!torrent.skipped(h->root));
    QVERIFY(torrent.shareFile(*h, QStringLiteral("t1"), 0));
    QCOMPARE(shared.keyOfFile(md4Of('t')), std::optional(::ed3k::KeyKind::Node));
    QCOMPARE(s.hide().recorded(h->root), std::optional(::ed3k::KeyKind::Node));
    const auto again = Ed3kJoinBase::joinStatesAt(s, h->root);
    QCOMPARE(std::ranges::find(again, QStringLiteral("torrent"), &Ed3kJoinBase::JoinState::tag)->kind,
             Ed3kJoinBase::JoinState::Kind::Joined);
    QVERIFY(!torrent.setWithheld(QStringLiteral("t1"), {h->root}));
    // by MD4 (the GUI's id): looked up; another file's MD4 moves nothing
    QVERIFY(!shared.moveFileKey(h->root, ::ed3k::KeyKind::Anon, md4Of('x')));
    QVERIFY(shared.moveFileKey(h->root, ::ed3k::KeyKind::Anon, md4Of('t')));
    QCOMPARE(shared.keyOfFile(md4Of('t')), std::optional(::ed3k::KeyKind::Anon));
    shared.stop();
    torrent.stop();
    s.stop();
}

// #232: a file of the anonymous key is in eD2K's share list too: told, unless eD2K is off
void tst_Ed3kHide::anAnonymousShareIsNotToldOnEd2kWhileEd2kIsOff()
{
    for (const bool ed2kOff : {true, false}) {
        QTemporaryDir dir;
        Ed3kSession s;
        QVERIFY(s.start(loopback(dir.path())));
        s.setHideSettings(hidden());
        const QByteArray data = payload(260 * 1024, ed2kOff ? 11 : 12);
        const QString path = QDir(dir.path()).filePath(QStringLiteral("x.bin"));
        QVERIFY(writeFile(path, data));
        FakeSource src;
        src.entries.push_back(SharedEntry{md4Of('x'), path, QStringLiteral("x.bin"), std::uint64_t(data.size())});
        Ed3kShared shared(s, src, dir.path());
        shared.setEd2kHashing(!ed2kOff);   // DaemonApp: !thePrefs.disableEd2k()
        QSignalSpy told(&shared, &Ed3kShared::anonExposed);
        QSignalSpy spy(&shared, &Ed3kShared::fileShared);
        shared.start();
        QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 20000);
        QCOMPARE(shared.keyOfFile(md4Of('x')), std::optional(::ed3k::KeyKind::Anon));
        QCOMPARE(told.count(), ed2kOff ? 0 : 1);
        if (!ed2kOff)
            QCOMPARE(told.at(0).at(1).toString(), QStringLiteral("eD2K/Kad"));
        shared.stop();
        s.stop();
    }
}

// Options › ed3k › Extended › Kad publishing: a network's join with its switch on holds its
// files and set under the anonymous key while hiding (hops.md §1: a set under its files' key);
// switched off again, a file of the anonymous key is left out as before.
void tst_Ed3kHide::aJoinsAnonSwitchTakesItsFilesAndSetAlong()
{
    QTemporaryDir dir;
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    const QByteArray oldData = payload(270 * 1024, 7);
    const QByteArray newData = payload(280 * 1024, 8);
    const QString oldPath = QDir(dir.path()).filePath(QStringLiteral("old.bin"));
    const QString newPath = QDir(dir.path()).filePath(QStringLiteral("new.bin"));
    QVERIFY(writeFile(oldPath, oldData));
    QVERIFY(writeFile(newPath, newData));
    const auto oldHash = NodeJoin::hash(oldPath);
    const auto newHash = NodeJoin::hash(newPath);
    QVERIFY(oldHash && newHash);

    NodeJoin usenet(s, dir.path(), QStringLiteral("usenet"));
    usenet.setAnonKey(true);
    QVERIFY(usenet.anonCapable());
    usenet.start();
    // not hiding: the node key, recorded
    QVERIFY(usenet.shareFile(*oldHash, QStringLiteral("u0"), 0));
    QCOMPARE(s.hide().recorded(oldHash->root), std::optional(::ed3k::KeyKind::Node));
    QCOMPARE(usenet.setKeyOf(QStringLiteral("u0"), std::vector{oldHash->root}), std::optional(::ed3k::KeyKind::Node));

    // hiding: a new file goes under the anonymous key, its set too
    s.setHideSettings(hidden());
    QVERIFY(s.hide().hiding());
    QVERIFY(usenet.shareFile(*newHash, QStringLiteral("u1"), 0));
    QCOMPARE(*s.engine()->fileKey(newHash->root), std::optional(::ed3k::KeyKind::Anon));
    QCOMPARE(s.hide().recorded(newHash->root), std::optional(::ed3k::KeyKind::Anon));
    QCOMPARE(usenet.setKeyOf(QStringLiteral("u1"), std::vector{newHash->root}), std::optional(::ed3k::KeyKind::Anon));
    QVERIFY(!usenet.setWithheld(QStringLiteral("u1"), {newHash->root}));
    QCOMPARE(usenet.blobKeyOf(QStringLiteral("u1")), std::optional(::ed3k::KeyKind::Anon));
    // the old one keeps its key (§1: moved only when the user asks)
    QCOMPARE(s.hide().recorded(oldHash->root), std::optional(::ed3k::KeyKind::Node));
    // a set of both keys is left out (§1: one key per set)
    QVERIFY(!usenet.setKeyOf(QStringLiteral("u2"), std::vector{oldHash->root, newHash->root}));
    QVERIFY(usenet.setWithheld(QStringLiteral("u2"), {oldHash->root, newHash->root}));

    // File Details: joined, under the anonymous key
    const auto states = Ed3kJoinBase::joinStatesAt(s, newHash->root);
    const auto row = std::ranges::find(states, QStringLiteral("usenet"), &Ed3kJoinBase::JoinState::tag);
    QVERIFY(row != states.end());
    QCOMPARE(row->kind, Ed3kJoinBase::JoinState::Kind::Joined);
    QVERIFY(row->anon);

    // switched off: restarted, the file of the anonymous key is left out (nothing falls back)
    usenet.setAnonKey(false);
    QVERIFY(usenet.isStarted());
    QVERIFY(!usenet.anonCapable());
    QVERIFY(!usenet.shareFile(*newHash, QStringLiteral("u1"), 0));
    QVERIFY(usenet.skipped(newHash->root));
    QVERIFY(usenet.setWithheld(QStringLiteral("u1"), {newHash->root}));
    const auto off = Ed3kJoinBase::joinStatesAt(s, newHash->root);
    const auto offRow = std::ranges::find(off, QStringLiteral("usenet"), &Ed3kJoinBase::JoinState::tag);
    QCOMPARE(offRow->kind, Ed3kJoinBase::JoinState::Kind::Skipped);
    QCOMPARE(offRow->reason, QStringLiteral("anonKey"));
    QVERIFY(usenet.shareFile(*oldHash, QStringLiteral("u0"), 0));
    usenet.stop();
    s.stop();
}

// hops.md §1: a kept manifest names its files: started with hiding off it is not shared (was:
// under the node key), until its files fell back.
void tst_Ed3kHide::aManifestNeverNamesAnonymousFilesUnderTheNodeKey()
{
    constexpr qint64 kDay = 24 * 3600;
    const QString owner = QStringLiteral("u1");
    QTemporaryDir dir;
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    s.setHideSettings(hidden());
    const QString path = QDir(dir.path()).filePath(QStringLiteral("a.bin"));
    QVERIFY(writeFile(path, payload(270 * 1024, 21)));
    const auto h = NodeJoin::hash(path);
    QVERIFY(h);
    const QByteArray manifest = payload(900, 22);
    ::ed3k::Hasher hasher;
    QVERIFY(hasher.update({reinterpret_cast<const std::byte*>(manifest.constData()), std::size_t(manifest.size())}));
    const ::ed3k::Root blob = hasher.finish()->root;

    NodeJoin join(s, dir.path(), QStringLiteral("usenet"));
    join.setAnonKey(true);
    join.keptPaths.insert(0, path);
    join.start();
    QVERIFY(join.shareFile(*h, owner, 0));
    join.keepMember(owner, 0, h->root, h->size, QStringLiteral("a.bin"));
    join.keepBlob(owner, manifest, QStringLiteral("a.ed3kset"), blob);
    QVERIFY(join.isShared(blob));
    QCOMPARE(*s.engine()->fileKey(blob), std::optional(::ed3k::KeyKind::Anon));

    const auto restart = [&] {
        join.stop();
        eMule::BackgroundFileWriter::instance().flush();
        QSignalSpy done(&join, &Ed3kJoinBase::keptRecordsPublished);
        join.start();
        join.shareKept();
        return done.wait(20000);
    };
    // hiding off: neither the file nor what names it
    s.setHideSettings(Ed3kHideSettings{});
    QVERIFY(restart());
    QVERIFY(!join.blobKeyOf(owner));
    QVERIFY(!join.isShared(h->root));
    QVERIFY(!join.isShared(blob));
    join.keepBlob(owner, manifest, QStringLiteral("a.ed3kset"), blob);
    QVERIFY(!join.isShared(blob));
    // nor by a join that is not anonymous
    join.setAnonKey(false);
    QVERIFY(restart());
    QVERIFY(!join.isShared(blob));
    join.setAnonKey(true);
    // on again: both back under the anonymous key
    s.setHideSettings(hidden());
    QVERIFY(restart());
    QCOMPARE(*s.engine()->fileKey(blob), std::optional(::ed3k::KeyKind::Anon));
    // the file fell back: its manifest follows in the same start
    s.setHideSettings(Ed3kHideSettings{});
    s.hide().setFallbackClockAhead(22 * kDay);
    QVERIFY(restart());
    QCOMPARE(s.hide().recorded(h->root), std::optional(::ed3k::KeyKind::Node));
    QVERIFY(join.isShared(h->root));
    QVERIFY(join.isShared(blob));
    QCOMPARE(*s.engine()->fileKey(blob), std::optional(::ed3k::KeyKind::Node));
    join.stop();
    s.stop();
}

void tst_Ed3kHide::downloadsFollowTheSwitch()
{
    QTemporaryDir dir;
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    Ed3kDownloads d(s, dir.path());
    d.setSearchEnabled(false);
    d.setDirs(QDir(dir.path()).filePath(QStringLiteral("temp")), QDir(dir.path()).filePath(QStringLiteral("incoming")));
    d.start();
    Ed3kDownloadSpec node;
    node.root.bytes.fill(0x11);
    node.size = 600 * 1024;
    node.name = QStringLiteral("node.bin");
    QVERIFY(d.add(node));
    QCOMPARE(d.keyOfRoot(node.root), ::ed3k::KeyKind::Node);

    s.setHideSettings(hidden());
    Ed3kDownloadSpec anon = node;
    anon.root.bytes.fill(0x22);
    anon.name = QStringLiteral("anon.bin");
    QVERIFY(d.add(anon));
    QCOMPARE(d.keyOfRoot(anon.root), ::ed3k::KeyKind::Anon);
    QCOMPARE(d.keyOfRoot(node.root), ::ed3k::KeyKind::Node);   // kept

    // moved (the GUI asked): opened again under the other key
    QVERIFY(d.moveKey(node.root, ::ed3k::KeyKind::Anon));
    QCOMPARE(d.keyOfRoot(node.root), ::ed3k::KeyKind::Anon);
    QVERIFY(!d.moveKey(node.root, ::ed3k::KeyKind::Anon));
    QVERIFY(d.moveKey(anon.root, ::ed3k::KeyKind::Node));
    QCOMPARE(*s.engine()->fileKey(anon.root), std::optional(::ed3k::KeyKind::Node));
    d.stop();
    s.stop();
}

// hops.md §1: hiding on, its node not yet running (no connect, a link at start-up): a new
// download still goes under the anonymous key, never the node key for good
void tst_Ed3kHide::aDownloadBeforeTheAnonymousNodeRunsFollowsThePref()
{
    QTemporaryDir dir;
    Ed3kSession s;
    s.setHideSettings(hidden());
    QVERIFY(!s.hide().hiding());
    QVERIFY(s.hide().hidingWanted());
    QCOMPARE(s.hide().keyForUse(), ::ed3k::KeyKind::Anon);
    Ed3kDownloads d(s, dir.path());
    d.setSearchEnabled(false);
    d.setDirs(QDir(dir.path()).filePath(QStringLiteral("temp")), QDir(dir.path()).filePath(QStringLiteral("incoming")));
    Ed3kDownloadSpec spec;
    spec.root.bytes.fill(0x33);
    spec.size = 600 * 1024;
    spec.name = QStringLiteral("early.bin");
    QVERIFY(d.add(spec));
    QCOMPARE(d.keyOfRoot(spec.root), ::ed3k::KeyKind::Anon);
    QVERIFY(s.start(loopback(dir.path())));
    d.start();
    QCOMPARE(d.keyOfRoot(spec.root), ::ed3k::KeyKind::Anon);   // kept once it runs
    d.stop();
    s.stop();
}

// hops.md §1: ws= of an anonymous download is dropped (and shown so) without the anonymous
// proxy and its switch; a node-key download shows nothing
void tst_Ed3kHide::anonymousHttpSourcesNeedTheProxy()
{
    QTemporaryDir dir;
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    Ed3kDownloads d(s, dir.path());
    d.setSearchEnabled(false);
    d.setDirs(QDir(dir.path()).filePath(QStringLiteral("temp")), QDir(dir.path()).filePath(QStringLiteral("incoming")));
    d.start();
    const QString url = QStringLiteral("https://ws.example/file.bin");
    Ed3kDownloadSpec node;
    node.root.bytes.fill(0x44);
    node.size = 600 * 1024;
    node.name = QStringLiteral("node.bin");
    node.webUrls = {url + QStringLiteral("?node")};
    QVERIFY(d.add(node));
    QCOMPARE(d.info(node.root)->webDropped, 0);

    Ed3kHideSettings hide = hidden();
    s.setHideSettings(hide);
    Ed3kDownloadSpec anon = node;
    anon.root.bytes.fill(0x55);
    anon.name = QStringLiteral("anon.bin");
    anon.webUrls = {url};
    Ed3kDownloadSpec plain = anon;   // no ws=: nothing to tell
    plain.root.bytes.fill(0x66);
    plain.webUrls.clear();
    QVERIFY(d.add(anon));
    QVERIFY(d.add(plain));
    QCOMPARE(d.keyOfRoot(anon.root), ::ed3k::KeyKind::Anon);
    QCOMPARE(d.info(anon.root)->webDropped, 1);
    QCOMPARE(d.info(plain.root)->webDropped, 0);
    QCOMPARE(d.info(node.root)->webDropped, 0);
    QVERIFY(!d.webSourceOf(anon.root));

    // the switch alone is not enough: no proxy
    hide.anonHttp = true;
    s.setHideSettings(hide);
    QCOMPARE(d.info(anon.root)->webDropped, 1);
    QVERIFY(!d.webSourceOf(anon.root));
    // with the proxy: the anonymous node's fetcher takes it (its requests: via ANON_REPORT_PROXY)
    hide.reportProxy = QNetworkProxy(QNetworkProxy::Socks5Proxy, QStringLiteral("127.0.0.1"), 9);
    s.setHideSettings(hide);
    QCOMPARE(d.info(anon.root)->webDropped, 0);
    QTRY_VERIFY(d.webSourceOf(anon.root));
    // the proxy gone: the source is dropped again, never fetched another way
    hide.reportProxy.reset();
    s.setHideSettings(hide);
    QTRY_VERIFY(!d.webSourceOf(anon.root));
    QCOMPARE(d.info(anon.root)->webDropped, 1);
    d.stop();
    s.stop();
}

void tst_Ed3kHide::anonymousCreditKeyAfterEachStart()
{
    QTemporaryDir dir;
    Ed3kSession s;
    Ed3kCredit c(s, dir.path());
    QVERIFY(s.start(loopback(dir.path())));
    Ed3kCreditPrefs p;
    p.chainId = 31337;
    p.contract = QStringLiteral("0x") + QString(40, QLatin1Char('1'));
    p.quorum = 1;
    c.setConfig(p, 0);
    QTRY_VERIFY(c.status().configured);
    QVERIFY(!c.status().anonSet);
    // was: ToDo at Ed3kCredit.h (no anonStart caller); now each start hands the key in
    s.setHideSettings(hidden());
    QVERIFY(c.status().anonSet);
    const QString anon = c.status().anonAddress;
    QVERIFY(!anon.isEmpty());
    // a new anonymous key: a new anonymous credit address (§9.1)
    QVERIFY(s.hide().newAnonKey());
    QVERIFY(c.status().anonSet);
    QVERIFY(c.status().anonAddress != anon);
    s.stop();
}

void tst_Ed3kHide::newAnonymousKeyRestartsTheNode()
{
    QTemporaryDir dir;
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    s.setHideSettings(hidden());
    const auto before = s.hide().anonId();
    QSignalSpy stopped(&s.hide(), &Ed3kHide::stopped);
    QSignalSpy started(&s.hide(), &Ed3kHide::started);
    QVERIFY(s.hide().newAnonKey());
    QCOMPARE(stopped.count(), 1);
    QCOMPARE(started.count(), 1);
    QVERIFY(s.hide().anonId().has_value());
    QVERIFY(s.hide().anonId() != before);
    // not hiding: only the file is replaced
    Ed3kHideSettings off;
    s.setHideSettings(off);
    QVERIFY(s.hide().newAnonKey());
    QCOMPARE(started.count(), 1);
    QVERIFY(!s.hide().hiding());
    s.stop();
}

void tst_Ed3kHide::statusOverIpc()
{
    QTemporaryDir dir;
    Ed3kSession s;
    Ed3kBridge::setSession(&s);
    QVERIFY(s.start(loopback(dir.path())));
    QCborMap st = Ed3kBridge::statusToCbor();
    QVERIFY(st.contains(QStringLiteral("kadOffline")));
    QCOMPARE(st.value(QStringLiteral("hide")).toMap().value(QStringLiteral("running")).toBool(), false);

    s.setHideSettings(hidden(2));
    st = Ed3kBridge::statusToCbor();
    const QCborMap h = st.value(QStringLiteral("hide")).toMap();
    QVERIFY(h.value(QStringLiteral("on")).toBool());
    QVERIFY(h.value(QStringLiteral("running")).toBool());
    QCOMPARE(h.value(QStringLiteral("hops")).toInteger(), 2);
    QCOMPARE(h.value(QStringLiteral("nodeId")).toString().size(), 8);
    // one node, no hop nodes: no path is built
    QCOMPARE(h.value(QStringLiteral("built")).toInteger(), 0);
    QVERIFY(h.value(QStringLiteral("waitingForHops")).toBool());
    QCOMPARE(Ed3kHideBridge::statusToCbor(), h);
    // anonState(): HOP, ROUTER, whether its files can be found (§2.6 Inwards)
    const auto a = s.engine()->anonState();
    QVERIFY(a && a->running);
    QCOMPARE(h.value(QStringLiteral("hop")).toBool(), a->hop);
    QCOMPARE(h.value(QStringLiteral("router")).toBool(), a->router);
    QCOMPARE(h.value(QStringLiteral("shares")).toBool(), a->shares);
    // the status of the session carries the engine's kad_offline bits
    QCOMPARE(qint64(s.status().kadOffline), st.value(QStringLiteral("kadOffline")).toInteger());

    // PushEd3kHideChanged after a change (debounced)
    std::vector<Ipc::IpcMessage> pushes;
    Ed3kHideBridge::connectPushes(s, [&](const Ipc::IpcMessage& m) { pushes.push_back(m); });
    Ed3kHideSettings off;
    s.setHideSettings(off);
    QTRY_VERIFY(!pushes.empty());
    QCOMPARE(pushes.front().type(), Ipc::IpcMsgType::PushEd3kHideChanged);
    QVERIFY(!pushes.front().fieldMap(0).value(QStringLiteral("running")).toBool());
    s.stop();
}

QTEST_GUILESS_MAIN(tst_Ed3kHide)
#include "tst_Ed3kHide.moc"
