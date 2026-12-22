/// @file tst_Ed3kSets.cpp
/// @brief Followed ed3k sets (src/ed3k/Ed3kSets) and their IPC (Ed3kSetsBridge): node A
/// publishes a signed set that changes (setPublish with a seed, as the joins publish theirs),
/// node B holds the records; node C follows it by its link and downloads every member into the
/// set's folder, node D only the part it chose; a new version under "ask" waits for the user,
/// under "download" comes at once, both across a restart. Also the website server's answers
/// for a set not held (name.md §6.3: wait, 504, 503) and a set that is no website (§6.1).
/// Batch 14: a paid catalogue's sealed member (subscription.md §8.1 `epoch`) downloaded sealed,
/// opened with the epoch key once a voucher's pass got it (Ed3kPaid), the sealed copy kept.

#include "utils/BackgroundFileWriter.h"
#include "Ed3kDownloads.h"
#include "Ed3kNames.h"
#include "Ed3kPlumbing.h"
#include "Ed3kSession.h"
#include "Ed3kSetManifest.h"
#include "Ed3kPlainCopies.h"
#include "Ed3kSets.h"
#include "utils/FileTypeFilter.h"
#include "Ed3kSetsBridge.h"
#include "Ed3kDownloadsBridge.h"
#include "Ed3kShared.h"
#include "Ed3kSiteServer.h"
#include "Ed3kStore.h"
#include "Ed3kPaid.h"

#include "IpcMessage.h"

#include <QCborArray>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QSignalSpy>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QUrl>

#include <openssl/evp.h>

using namespace eMule;
using namespace eMule::ed3k;

namespace {

Ed3kSettings loopback(const QString& dir)
{
    Ed3kSettings s;
    s.configDir = dir;
    s.bindAddress = QHostAddress::LocalHost;
    s.network = QStringLiteral("ed3k test");
    s.forceOpen = true;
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
        data[i] = char((i * 13 + (i >> 8) * 3 + seed * 41) & 0xFF);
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

QByteArray raw(std::span<const std::uint8_t> b)
{
    return QByteArray(reinterpret_cast<const char*>(b.data()), qsizetype(b.size()));
}

// -- protobuf by hand: a manifest signed by its author (file-set.md §1, §2.4) ------

void varint(QByteArray& out, std::uint64_t v)
{
    while (v >= 0x80) {
        out.append(char((v & 0x7F) | 0x80));
        v >>= 7;
    }
    out.append(char(v));
}

void bytesField(QByteArray& out, int field, const QByteArray& b)
{
    varint(out, std::uint64_t(field) << 3 | 2);
    varint(out, std::uint64_t(b.size()));
    out += b;
}

void varintField(QByteArray& out, int field, std::uint64_t v)
{
    varint(out, std::uint64_t(field) << 3);
    varint(out, v);
}

struct MemberSpec {
    QString name;
    std::uint32_t dir = 0;   // 0 top, else 1 + index into dirs
    QByteArray data;
};

/// An Ed25519 key of a seed (OpenSSL): public key and signatures.
struct Author {
    ::ed3k::Key32 seed{};

    QByteArray publicKey() const
    {
        EVP_PKEY* k = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size());
        QByteArray out(32, 0);
        std::size_t len = 32;
        EVP_PKEY_get_raw_public_key(k, reinterpret_cast<unsigned char*>(out.data()), &len);
        EVP_PKEY_free(k);
        return out;
    }
    QByteArray sign(const QByteArray& msg) const
    {
        EVP_PKEY* k = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size());
        EVP_MD_CTX* ctx = EVP_MD_CTX_new();
        QByteArray sig(64, 0);
        std::size_t len = 64;
        EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, k);
        EVP_DigestSign(ctx, reinterpret_cast<unsigned char*>(sig.data()), &len, reinterpret_cast<const unsigned char*>(msg.constData()),
                       std::size_t(msg.size()));
        EVP_MD_CTX_free(ctx);
        EVP_PKEY_free(k);
        return sig;
    }
    ::ed3k::Key32 key() const
    {
        ::ed3k::Key32 k{};
        const QByteArray p = publicKey();
        std::memcpy(k.data(), p.constData(), k.size());
        return k;
    }
};

/// "ed3kset" ‖ 0x01 ‖ SetFile{body = FileSet{title, dirs, files, id, seq}, key, sigs}
QByteArray signedManifest(const Author& a, const QString& title, const QStringList& dirs, const std::vector<MemberSpec>& members,
                          const QByteArray& id, std::uint64_t seq, const QByteArray& offer = {},
                          std::optional<std::uint64_t> epoch = {}, const QStringList& exts = {})
{
    QByteArray set;
    bytesField(set, 1, title.toUtf8());
    for (const QString& d : dirs)
        bytesField(set, 2, d.toUtf8());
    for (const MemberSpec& m : members) {
        QByteArray member;
        bytesField(member, 1, raw(rootOf(m.data).bytes));
        varintField(member, 2, std::uint64_t(m.data.size()));
        bytesField(member, 3, m.name.toUtf8());
        if (m.dir != 0)
            varintField(member, 4, m.dir);
        // subscription.md §8.1: every member sealed with this epoch's key (data: the sealed file)
        if (epoch)
            varintField(member, 12, *epoch);
        bytesField(set, 3, member);
    }
    bytesField(set, 6, id);
    varintField(set, 7, seq);
    if (!offer.isEmpty())
        bytesField(set, 12, offer);   // subscription.md §3: a paid catalogue
    for (const QString& e : exts)
        bytesField(set, 15, e.toUtf8());   // file-set.md §5.3: the author's file types
    QByteArray sig;
    varintField(sig, 1, 1);   // Ed25519
    bytesField(sig, 2, a.sign(QByteArray("ed3k v1 set manifest") + set));
    QByteArray file("ed3kset\x01", 8);
    bytesField(file, 1, set);
    bytesField(file, 2, a.publicKey());
    bytesField(file, 3, sig);
    return file;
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

struct Http {
    int status = 0;
    QByteArray headers;
    QByteArray body;
};

/// One HTTP/1.1 request to 127.0.0.1:@p port; the raw body (chunks not decoded) up to
/// Content-Length, the end of the connection, @p until found in it, or the timeout.
Http request(std::uint16_t port, const QByteArray& host, const QByteArray& path, const QByteArray& extra, int timeoutMs = 30000,
             const QByteArray& until = {})
{
    QTcpSocket s;
    s.connectToHost(QHostAddress::LocalHost, port);
    if (!s.waitForConnected(5000))
        return {};
    s.write("GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\n" + extra + "Connection: close\r\n\r\n");
    QByteArray rawIn;
    Http out;
    QDeadlineTimer deadline(timeoutMs);
    while (!deadline.hasExpired()) {
        QTest::qWait(20);
        rawIn += s.readAll();
        const qsizetype end = rawIn.indexOf("\r\n\r\n");
        if (end >= 0) {
            out.headers = rawIn.left(end);
            out.status = rawIn.mid(9, 3).toInt();
            out.body = rawIn.mid(end + 4);
            qsizetype length = -1;
            for (const QByteArray& line : out.headers.split('\n'))
                if (line.toLower().startsWith("content-length:"))
                    length = line.mid(15).trimmed().toLongLong();
            if (length >= 0 && out.body.size() >= length)
                return out;
            if (!until.isEmpty() && out.body.contains(until))
                return out;
        }
        if (s.state() == QAbstractSocket::UnconnectedState)
            break;
    }
    return out;
}

const QByteArray kUser = "Sec-Fetch-Site: none\r\nSec-Fetch-Mode: navigate\r\nSec-Fetch-User: ?1\r\n";
const QByteArray kSameOrigin = "Sec-Fetch-Site: same-origin\r\n";

/// A follower: its node, downloads and sets, in a directory kept across restarts.
struct Follower {
    QString dir;
    std::unique_ptr<Ed3kSession> session;
    std::unique_ptr<Ed3kDownloads> downloads;
    std::unique_ptr<Ed3kSets> sets;
    std::unique_ptr<Ed3kPaid> paid;   // paid sets only (setPaid)
    ::ed3k::Source seeder;
    /// the topic the engine follows the set under (from its first SetManifest)
    std::optional<::ed3k::Topic> topic;

    bool start(const QString& d, const ::ed3k::Node& known, const ::ed3k::Source& from)
    {
        dir = d;
        seeder = from;
        session = std::make_unique<Ed3kSession>();
        if (!session->start(loopback(dir)))
            return false;
        session->post([known](::ed3k::Engine& e, ::ed3k::Now now) { (void)e.bootstrap(now, std::span<const ::ed3k::Node>{&known, 1}); });
        downloads = std::make_unique<Ed3kDownloads>(*session, dir);
        // Kad sources as in use (A publishes them at B, also for names without a keyword:
        // Ed3kJoinBase::publishShared); the members of one source take turns at it
        // (Ed3kJoinBase's turns, Protocol.md §12.5)
        downloads->setSourceResearch(3000, 2000);
        downloads->setDirs(QDir(dir).filePath(QStringLiteral("temp")), incoming());
        downloads->start();
        // was: the publisher by hand at once (the members' SOURCE records were not published:
        // "a.bin" has no keyword, and Publish::Both failed before the source record)
        // const auto feed = [this] {
        //     for (const auto& d : downloads->list())
        //         if (d.state == Ed3kDownloadInfo::State::Downloading)
        //             downloads->addSourceTo(d.root, seeder);
        // };
        // QObject::connect(downloads.get(), &Ed3kDownloads::added, downloads.get(), feed);
        // QObject::connect(downloads.get(), &Ed3kDownloads::changed, downloads.get(), feed);
        // before the sets: the topic of their manifests
        QObject::connect(session.get(), &Ed3kSession::eventPolled, session.get(), [this](const ::ed3k::Event& ev, bool*) {
            if (const auto* m = std::get_if<::ed3k::event::SetManifest>(&ev); m && !topic)
                topic = m->set;
        }, Qt::DirectConnection);
        sets = std::make_unique<Ed3kSets>(*session, *downloads, dir);
        sets->setIncomingDir(incoming());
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

class tst_Ed3kSets : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void aManifestIsReadWithLocalNames();
    void linksAreCheckedBeforeFollowing();
    void aSetFollowedWhileHidingKeepsTheAnonymousKey();
    void aFollowedSetIsDownloadedWhole();
    void aChosenPartIsDownloaded();
    void aNewVersionWaitsUnderBrowseAcrossARestart();
    void aNewVersionComesUnderDownloadAcrossARestart();
    void aMountsNewVersionWaitsUnderBrowse();
    void theIpcListsAndFollows();
    void aSetNotHeldWaitsThen504Or503();
    void aSetThatIsNoWebsiteIsOffered();
    void aSealedMemberOfAPaidCatalogueIsOpened();
    void theFilterChoosesNewFilesUnderDownload();
    void aTakenSetWithoutItsListHasARow();
    void aDroppedSetStaysFollowedForItsWebsite();
    void aVersionForTheMediaServerLeavesTheFollowAlone();
    void cleanupTestCase();
    void cleanup() { QTest::qWait(10); }

private:
    bool publish(const QByteArray& manifest);
    /// Stops C and starts it again under a new node key (see there).
    bool restartC();

    QTemporaryDir m_da, m_db, m_dc, m_dd, m_de;
    Ed3kSession m_a, m_b;
    FakeSource m_src;
    std::unique_ptr<Ed3kShared> m_shared;
    Author m_author;
    const QByteArray m_id = "season";
    std::vector<MemberSpec> m_members;   // a.bin, sub/b.bin, sub/c.bin (v2), d.bin (v3)
    QByteArray m_v1, m_v2, m_v3;
    QString m_link;
    Follower m_c;
    std::uint32_t m_cSet = 0;
};

void tst_Ed3kSets::initTestCase()
{
    QVERIFY(m_da.isValid() && m_db.isValid() && m_dc.isValid() && m_dd.isValid());
    m_author.seed.fill(0x21);
    m_members = {
        {QStringLiteral("a.bin"), 0, payload(300 * 1024 + 5, 1)},
        {QStringLiteral("b.bin"), 1, payload(200 * 1024 + 9, 2)},
        {QStringLiteral("c.bin"), 1, payload(100 * 1024 + 3, 3)},
        {QStringLiteral("d.bin"), 0, payload(50 * 1024 + 1, 4)},
    };
    const QStringList dirs{QStringLiteral("sub")};
    m_v1 = signedManifest(m_author, QStringLiteral("Season one"), dirs, {m_members[0], m_members[1]}, m_id, 1);
    m_v2 = signedManifest(m_author, QStringLiteral("Season one"), dirs, {m_members[0], m_members[1], m_members[2]}, m_id, 2);
    m_v3 = signedManifest(m_author, QStringLiteral("Season one"), dirs, m_members, m_id, 3);
    QVERIFY(Ed3kSetManifest::parse(m_v1));

    QVERIFY(m_a.start(loopback(m_da.path())));
    QVERIFY(m_b.start(loopback(m_db.path())));
    const ::ed3k::Node bNode = nodeOf(m_b);
    m_a.post([bNode](::ed3k::Engine& e, ::ed3k::Now now) { (void)e.bootstrap(now, std::span<const ::ed3k::Node>{&bNode, 1}); });
    QTRY_VERIFY_WITH_TIMEOUT(m_a.contactCount() > 0, 20000);

    // A shares the members and the three manifests (eMule's share list, faked)
    int n = 0;
    const auto addFile = [&](const QString& name, const QByteArray& data) {
        const QString path = QDir(m_da.path()).filePath(QStringLiteral("share/") + name);
        QVERIFY(writeFile(path, data));
        m_src.entries.push_back(SharedEntry{QByteArray(16, char(0x30 + n++)), path, name, std::uint64_t(data.size())});
    };
    for (const auto& m : m_members)
        addFile(m.name, m.data);
    addFile(QStringLiteral("v1.ed3kset"), m_v1);
    addFile(QStringLiteral("v2.ed3kset"), m_v2);
    addFile(QStringLiteral("v3.ed3kset"), m_v3);
    m_shared = std::make_unique<Ed3kShared>(m_a, m_src, m_da.path());
    QSignalSpy shared(m_shared.get(), &Ed3kShared::fileShared);
    m_shared->start();
    QTRY_COMPARE_WITH_TIMEOUT(shared.count(), int(m_src.entries.size()), 30000);
    QVERIFY(publish(m_v1));
    m_link = Ed3kSets::setLink(m_author.key(), m_id, QStringLiteral("Season one"));
}

// file-set.md §5.3: under Download the filter chooses the new files: the author's types
// (FileSet.exts) unless the user set others; the files of before keep their choice
void tst_Ed3kSets::theFilterChoosesNewFilesUnderDownload()
{
    QVERIFY(m_c.sets && m_c.topic && m_cSet != 0);
    QVERIFY(m_c.sets->setPolicy(m_cSet, Ed3kSets::Policy::Download));
    QVERIFY(m_c.sets->setFilter(m_cSet, std::nullopt));
    const auto version = [&](std::uint64_t seq, const std::vector<MemberSpec>& extra) {
        std::vector<MemberSpec> members = m_members;
        members.insert(members.end(), extra.begin(), extra.end());
        const QByteArray f = signedManifest(m_author, QStringLiteral("Season one"), {QStringLiteral("sub")}, members, m_id, seq, {}, {},
                                            {QStringLiteral("txt")});
        ::ed3k::event::SetManifest m{*m_c.topic, rootOf(f), {}, seq, std::nullopt};
        for (char c : f)
            m.file.push_back(std::byte(c));
        bool handled = false;
        emit m_c.session->eventPolled(::ed3k::Event{m}, &handled);
        return handled;
    };
    const auto skippedOf = [&](const QString& path) {
        const auto info = m_c.sets->info(m_cSet);
        const auto it = std::ranges::find_if(info->members, [&](const auto& m) { return m.path == path; });
        return it == info->members.end() ? std::optional<bool>() : std::optional<bool>(it->skipped);
    };
    QVERIFY(version(4, {{QStringLiteral("e.bin"), 0, payload(1000, 5)}, {QStringLiteral("e.txt"), 0, payload(1000, 6)}}));
    QTRY_COMPARE(m_c.sets->info(m_cSet)->seq, std::optional<std::uint64_t>(4));
    QCOMPARE(m_c.sets->info(m_cSet)->authorExts, QStringList{QStringLiteral("txt")});
    QCOMPARE(m_c.sets->info(m_cSet)->exts, QStringList{QStringLiteral("txt")});
    QCOMPARE(skippedOf(QStringLiteral("e.txt")), std::optional<bool>(false));
    QCOMPARE(skippedOf(QStringLiteral("e.bin")), std::optional<bool>(true));
    // downloaded already: stays chosen though .bin is not among the types
    QCOMPARE(skippedOf(QStringLiteral("a.bin")), std::optional<bool>(false));
    // the user's types win over the author's
    QVERIFY(m_c.sets->setFilter(m_cSet, QStringList{QStringLiteral("bin")}));
    QVERIFY(version(5, {{QStringLiteral("f.bin"), 0, payload(1000, 7)}, {QStringLiteral("f.txt"), 0, payload(1000, 8)}}));
    QTRY_COMPARE(m_c.sets->info(m_cSet)->seq, std::optional<std::uint64_t>(5));
    QCOMPARE(skippedOf(QStringLiteral("f.bin")), std::optional<bool>(false));
    QCOMPARE(skippedOf(QStringLiteral("f.txt")), std::optional<bool>(true));
    // a file downloaded: the folder stays
    QVERIFY(!m_c.sets->setFolder(m_cSet, m_dc.path()));
    // browse only: a new file waits unticked
    QVERIFY(m_c.sets->setPolicy(m_cSet, Ed3kSets::Policy::Browse));
    QVERIFY(version(6, {{QStringLiteral("f.bin"), 0, payload(1000, 7)}, {QStringLiteral("f.txt"), 0, payload(1000, 8)},
                        {QStringLiteral("g.bin"), 0, payload(1000, 9)}}));
    QTRY_COMPARE(m_c.sets->info(m_cSet)->pendingSeq, std::optional<std::uint64_t>(6));
    QCOMPARE(skippedOf(QStringLiteral("g.bin")), std::optional<bool>(true));
    QCOMPARE(skippedOf(QStringLiteral("f.bin")), std::optional<bool>(false));
}

// A set taken whose head nobody has: a row in Transfers that says so, also when a website
// followed it before (one follow in the engine: no check of its own for hours)
void tst_Ed3kSets::aTakenSetWithoutItsListHasARow()
{
    QTemporaryDir dir;
    Follower f;
    QVERIFY(f.start(dir.path(), nodeOf(m_b), sourceOf(m_a)));
    Ed3kDownloadsBridge::setDownloads(f.downloads.get());
    Ed3kDownloadsBridge::setSets(f.sets.get());
    const auto reset = qScopeGuard([&] {
        Ed3kDownloadsBridge::setSets(nullptr);
        Ed3kDownloadsBridge::setDownloads(nullptr);
        f.stop();
    });
    int pushes = 0, checks = 0;
    Ed3kDownloadsBridge::connectSetPushes(*f.sets, [&](const Ipc::IpcMessage&) { ++pushes; }, {});
    connect(f.session.get(), &Ed3kSession::eventPolled, this, [&](const ::ed3k::Event& ev, bool*) {
        checks += std::holds_alternative<::ed3k::event::SetHeadChecked>(ev);
    }, Qt::DirectConnection);
    const auto rows = [] { return Ed3kDownloadsBridge::listToCbor().value(QStringLiteral("downloads")).toArray(); };
    const auto control = [](const QString& key, int action) {
        Ipc::IpcMessage m(Ipc::IpcMsgType::Ed3kDownloadControl, 1);
        m.append(key);
        m.append(qint64(action));
        bool ok = false;
        Ed3kDownloadsBridge::handleRequest(m, [&](const Ipc::IpcMessage& r) { ok = r.fieldBool(0); });
        return ok;
    };
    QTRY_VERIFY_WITH_TIMEOUT(f.session->contactCount() > 0, 20000);

    // a check begun before that is done again once connected
    QTRY_VERIFY_WITH_TIMEOUT(f.session->status().kadConnected, 20000);

    // the website's follow, its check without an answer
    const QByteArray id("nobody has it");
    f.session->post([&](::ed3k::Engine& e, ::ed3k::Now now) {
        (void)e.setFollow(now, m_author.key(), {reinterpret_cast<const std::byte*>(id.constData()), std::size_t(id.size())}, {}, nullptr,
                          ::ed3k::SetPolicy::Ask);
    });
    QTRY_VERIFY_WITH_TIMEOUT(checks > 0, 60000);
    const int before = checks;

    const auto opened = f.sets->open(Ed3kSets::setLink(m_author.key(), id, QStringLiteral("Nobody")));
    QVERIFY(opened);
    QTRY_VERIFY(f.sets->info(opened->id)->followed);   // just after the first contact
    QCOMPARE(f.sets->info(opened->id)->listState, int(Ed3kSets::ListState::NotFound));
    QVERIFY(rows().isEmpty());   // a draft
    QVERIFY(f.sets->accept(opened->id, {}));
    QCOMPARE(rows().size(), 1);
    QCborMap row = rows().at(0).toMap();
    const QString key = row.value(QStringLiteral("root")).toString();
    QCOMPARE(row.value(QStringLiteral("name")).toString(), QStringLiteral("Nobody"));
    QCOMPARE(row.value(QStringLiteral("listState")).toInteger(), 2);
    QCOMPARE(row.value(QStringLiteral("state")).toInteger(), 0);
    QVERIFY(row.value(QStringLiteral("addedOn")).toInteger() > 0);
    QTRY_COMPARE(pushes, 1);
    QCOMPARE(checks, before);   // hourly at most: not searched again

    QVERIFY(control(key, 0));
    QCOMPARE(rows().at(0).toMap().value(QStringLiteral("state")).toInteger(), 1);
    QVERIFY(control(key, 1));
    QVERIFY(control(key, 2));
    QVERIFY(rows().isEmpty());
    QVERIFY(!f.sets->info(opened->id));

    // one of its own: searched for, then not found
    const auto own = f.sets->open(Ed3kSets::setLink(m_author.key(), QByteArray("nor this"), QStringLiteral("Nor this")));
    QVERIFY(own);
    QVERIFY(f.sets->accept(own->id, {}));
    QCOMPARE(rows().at(0).toMap().value(QStringLiteral("listState")).toInteger(), 1);
    QTRY_COMPARE_WITH_TIMEOUT(rows().at(0).toMap().value(QStringLiteral("listState")).toInteger(), 2, 60000);
}

// The engine has one follow per set: a set dropped while its website is open keeps it, until
// the website is neither shown nor held (name.md §6.1)
void tst_Ed3kSets::aDroppedSetStaysFollowedForItsWebsite()
{
    QTemporaryDir dir;
    Follower f;
    QVERIFY(f.start(dir.path(), nodeOf(m_b), sourceOf(m_a)));
    const auto stop = qScopeGuard([&] { f.stop(); });
    Ed3kNames names(*f.session, dir.path());
    names.keepUserSets(f.sets.get());
    QTRY_VERIFY_WITH_TIMEOUT(f.session->contactCount() > 0, 20000);
    const auto key = m_author.key();
    // the engine tells only by ending it
    const auto endFollow = [&](const ::ed3k::Topic& topic) { return f.session->engine()->setUnfollow(topic).has_value(); };
    const auto take = [&](const QByteArray& id, ::ed3k::Topic& topic) {
        const auto set = f.sets->follow(Ed3kSets::setLink(key, id), Ed3kSets::Policy::Browse);
        if (!set || !QTest::qWaitFor([&] { return f.sets->info(*set)->followed; }, 30000))   // joins with the next status
            return 0U;
        // following again only names its topic
        const auto t = f.session->engine()->setFollow(f.session->now(), key,
                                                      {reinterpret_cast<const std::byte*>(id.constData()), std::size_t(id.size())}, {},
                                                      nullptr, ::ed3k::SetPolicy::Ask);
        if (t)
            topic = *t;
        return t ? *set : 0U;
    };

    // no website: gone with the set
    ::ed3k::Topic plain{}, open{}, closed{};
    const std::uint32_t plainSet = take("no website", plain);
    QVERIFY(plainSet != 0);
    QVERIFY(f.sets->unfollow(plainSet));
    QVERIFY(!endFollow(plain));

    // open as a website: stays
    const std::uint32_t openSet = take("open", open);
    QVERIFY(openSet != 0);
    QVERIFY(names.followSite(key, "open"));
    QVERIFY(f.sets->unfollow(openSet));
    names.expireSites();   // shown a moment ago
    QVERIFY(names.siteFollowed(key, "open"));
    QVERIFY(endFollow(open));

    // closed since: goes
    const std::uint32_t closedSet = take("closed", closed);
    QVERIFY(closedSet != 0);
    QVERIFY(names.followSite(key, "closed"));
    QVERIFY(f.sets->unfollow(closedSet));
    names.setSiteShownMs(1);
    QTRY_VERIFY_WITH_TIMEOUT(!names.siteFollowed(key, "closed"), 5000);
    QVERIFY(!endFollow(closed));

    // pinned to a version nobody has: followed anew, the website gets the newest
    names.setSiteShownMs(Ed3kNames::kSiteShownMs);
    const auto pinned = f.sets->follow(Ed3kSets::pinnedLink(key, m_id, rootOf("no such version"), 100), Ed3kSets::Policy::Browse);
    QVERIFY(pinned);
    QVERIFY(f.sets->info(*pinned)->followed);
    QVERIFY(names.followSite(key, m_id));
    QVERIFY(f.sets->unfollow(*pinned));
    QVERIFY(names.siteFollowed(key, m_id));
    QTRY_VERIFY_WITH_TIMEOUT(!names.siteManifest(key, m_id).isEmpty(), 60000);
    names.stop();
}

// the media server fetches one version of a set the user follows: the engine's one follow per
// set stays the user's, neither pinned meanwhile nor ended after
void tst_Ed3kSets::aVersionForTheMediaServerLeavesTheFollowAlone()
{
    QTemporaryDir dir;
    Follower f;
    QVERIFY(f.start(dir.path(), nodeOf(m_b), sourceOf(m_a)));
    const auto stop = qScopeGuard([&] { f.stop(); });
    Ed3kNames names(*f.session, dir.path());
    names.keepUserSets(f.sets.get());
    QTRY_VERIFY_WITH_TIMEOUT(f.session->contactCount() > 0, 20000);
    const auto key = m_author.key();

    // a version nobody has, waited for: the set still gets its newest
    const auto nobody = rootOf("no such version");
    QVERIFY(names.fetchPinned(key, m_id, nobody, 100));
    QVERIFY(names.pinnedPending(nobody));
    const auto set = f.sets->follow(Ed3kSets::setLink(key, m_id), Ed3kSets::Policy::Download);
    QVERIFY(set);
    QTRY_VERIFY_WITH_TIMEOUT(f.sets->heldVersion(key, m_id).has_value(), 60000);
    QVERIFY(names.pinnedPending(nobody));

    // one that comes: the follow is still there after
    const auto held = *f.sets->heldVersion(key, m_id);
    QSignalSpy ready(&names, &Ed3kNames::pinnedReady);
    QSignalSpy refused(&names, &Ed3kNames::pinnedRefused);
    const auto fetched = [&](const QByteArray& id, QSignalSpy& spy) {
        if (!names.fetchPinned(key, id, held.root, held.size))
            return false;
        names.addSiteSource(held.root, sourceOf(m_a));
        return QTest::qWaitFor([&] { return spy.count() == 1; }, 30000);
    };
    QVERIFY(fetched("another set", refused));
    QVERIFY(!names.hasPinnedManifest(held.root));
    QVERIFY(fetched(m_id, ready));
    QVERIFY(names.hasPinnedManifest(held.root));
    QTest::qWait(50);   // was ended from the event loop
    QVERIFY(f.topic);
    QVERIFY(f.session->engine()->setUnfollow(*f.topic).has_value());
    names.stop();
}

void tst_Ed3kSets::cleanupTestCase()
{
    m_c.stop();
    if (m_shared)
        m_shared->stop();
    m_shared.reset();
    m_a.stop();
    m_b.stop();
}

bool tst_Ed3kSets::publish(const QByteArray& manifest)
{
    const ::ed3k::Root root = rootOf(manifest);
    bool ok = false;
    const ::ed3k::Key32 seed = m_author.seed;
    m_a.post([&](::ed3k::Engine& e, ::ed3k::Now now) {
        const auto r = e.setPublish(now, {reinterpret_cast<const std::byte*>(manifest.constData()), std::size_t(manifest.size())}, root,
                                    "Season one.ed3kset", ::ed3k::SetSigner::Seed, &seed);
        ok = r.has_value() && r->has_value();
    });
    return ok;
}

bool tst_Ed3kSets::restartC()
{
    const auto old = m_c.session->nodeId();
    m_c.stop();
    // C comes back under a new node key; its sets.json, downloads and files stay. The same
    // node would be held off by what A and B still keep of its run before: their connections
    // to it until IDLE_TIMEOUT_S (30 s; a new one of the same node is closed meanwhile), and
    // A's upload queue entry of it for QUEUE_ENTRY_GRACE_S (30 min), under which a C asking for
    // another file again within 30 min is BUSY (§12.5 early return). A 35 s sleep passed only
    // when A happened to drop the entry first; under a loaded ctest -j8 it ran into the 300 s
    // watchdog.
    // QTest::qWait(35000);
    if (!QFile::remove(QDir(stateDir(m_dc.path())).filePath(QStringLiteral("node.key"))))
        return false;
    return m_c.start(m_dc.path(), nodeOf(m_b), sourceOf(m_a)) && m_c.session->nodeId() != old;
}

// file-set.md §1: the reader of the GUI; §2.2: local names
void tst_Ed3kSets::aManifestIsReadWithLocalNames()
{
    const auto m = Ed3kSetManifest::parse(m_v2);
    QVERIFY(m);
    QCOMPARE(m->title, QStringLiteral("Season one"));
    QCOMPARE(m->id, m_id);
    QCOMPARE(m->seq, std::uint64_t(2));
    QCOMPARE(m->key, m_author.publicKey());
    QCOMPARE(m->files.size(), std::size_t(3));
    QCOMPARE(m->files[1].path, QStringLiteral("sub/b.bin"));
    QCOMPARE(m->files[1].size, std::uint64_t(m_members[1].data.size()));
    QVERIFY(m->files[1].root == rootOf(m_members[1].data));
    QVERIFY(!Ed3kSetManifest::parse("ed3kset\x02xx"));
    QVERIFY(!Ed3kSetManifest::parse(m_v2.left(m_v2.size() - 7)));

    QCOMPARE(ed3kSafeName(QStringLiteral("a:b?.")), QStringLiteral("a_b_"));
    QCOMPARE(ed3kSafeName(QStringLiteral("CON.txt")), QStringLiteral("_CON.txt"));
    QCOMPARE(ed3kSafeName(QStringLiteral("..")), QStringLiteral("_"));
    QCOMPARE(ed3kSetLocalPath(QStringLiteral("/x/set"), QStringLiteral("sub/b.bin")), QStringLiteral("/x/set/sub/b.bin"));
    QCOMPARE(ed3kSetLocalPath(QStringLiteral("/x/set"), QStringLiteral("../../etc/passwd")), QStringLiteral("/x/set/_/_/etc/passwd"));

    // file-set.md §5.3: the author's file types; bad entries ignored
    const QByteArray withExts = signedManifest(m_author, QStringLiteral("t"), {}, {m_members[0]}, m_id, 1, {}, {},
                                               {QStringLiteral("mkv"), QStringLiteral(".EXE"), QStringLiteral("nfo"), QStringLiteral("mkv")});
    QCOMPARE(Ed3kSetManifest::parse(withExts)->exts, (QStringList{QStringLiteral("mkv"), QStringLiteral("nfo")}));
    QVERIFY(m->exts.isEmpty());
    QCOMPARE(normalizeFileTypes({QStringLiteral("*.MKV"), QStringLiteral(".mp3"), QStringLiteral("a b"), QStringLiteral("mkv")}),
             (QStringList{QStringLiteral("mkv"), QStringLiteral("mp3")}));
    const QStringList types{QStringLiteral("rar"), QStringLiteral("nfo")};
    QVERIFY(fileTypeMatches(QStringLiteral("x.part01.RAR"), types));
    QVERIFY(fileTypeMatches(QStringLiteral("x.r07"), types));
    QVERIFY(fileTypeMatches(QStringLiteral("x.7z.001"), types));
    QVERIFY(!fileTypeMatches(QStringLiteral("setup.exe"), types));
    QVERIFY(!fileTypeMatches(QStringLiteral("README"), types));
    QVERIFY(fileTypeMatches(QStringLiteral("README"), {}));
    // the default: media, archives, images, text; no programs or scripts
    for (const char* ok : {"a.mkv", "a.flac", "a.zip", "a.jpg", "a.nfo", "a.txt", "a.srt"})
        QVERIFY2(fileTypeMatches(QString::fromLatin1(ok), defaultSetFileTypes()), ok);
    for (const char* no : {"a.exe", "a.bat", "a.sh", "a.js", "a.ps1", "a.scr", "a.dll", "a.msi", "a.lnk", "a.vbs"})
        QVERIFY2(!fileTypeMatches(QString::fromLatin1(no), defaultSetFileTypes()), no);
}

// file-set.md §5.4: key 32 bytes, id 1 to 32, not with s; repeats refused
void tst_Ed3kSets::linksAreCheckedBeforeFollowing()
{
    QTemporaryDir d;
    Ed3kSession off;
    Ed3kDownloads dl(off, d.path());
    Ed3kSets sets(off, dl, d.path());
    QVERIFY(!sets.follow(QStringLiteral("ed3k:set?key=abc&id=aa"), Ed3kSets::Policy::Browse));
    QVERIFY(!sets.follow(m_link + QStringLiteral("&id=aaaa"), Ed3kSets::Policy::Browse));
    QVERIFY(!sets.follow(m_link + QStringLiteral("&s=aaaa"), Ed3kSets::Policy::Browse));
    QVERIFY(!sets.follow(QStringLiteral("ed3k:file?b3=x"), Ed3kSets::Policy::Browse));
    const auto id = sets.follow(m_link, Ed3kSets::Policy::Browse);
    QVERIFY(id);
    // once; the policy given again holds
    QCOMPARE(*sets.follow(m_link, Ed3kSets::Policy::Download), *id);
    QCOMPARE(sets.info(*id)->policy, Ed3kSets::Policy::Download);
    QCOMPARE(sets.info(*id)->title, QStringLiteral("Season one"));
    QVERIFY(!sets.info(*id)->followed);   // no node
    // hidden: kept, its link never shown
    const auto hidden = sets.follow(QStringLiteral("ed3k:set?key=%1&s=%2").arg(base32(m_author.key()), base32(m_author.key())),
                                    Ed3kSets::Policy::Browse);
    QVERIFY(hidden);
    QVERIFY(sets.info(*hidden)->hidden);
    QVERIFY(sets.info(*hidden)->link.isEmpty());
    QVERIFY(sets.info(*hidden)->paidScope.isEmpty());
    // subscription.md §8.3: paid=1 with s refused; a paid one has its scope (kind 3)
    QVERIFY(!sets.follow(QStringLiteral("ed3k:set?key=%1&paid=1&s=%1").arg(base32(m_author.key())), Ed3kSets::Policy::Browse));
    const auto paidSet = sets.follow(QStringLiteral("ed3k:set?key=%1&paid=1").arg(base32(m_author.key())), Ed3kSets::Policy::Browse);
    QVERIFY(paidSet);
    QCOMPARE(sets.info(*paidSet)->paidScope, Ed3kPaid::hexOf(*::ed3k::paidScope(3, m_author.key(), {})));
    QVERIFY(sets.unfollow(*paidSet));
    // kept owner-only (the hidden link is a credential)
    eMule::BackgroundFileWriter::instance().flush();   // saves are queued (report 43)
    QVERIFY(QFile::exists(sets.statePath()));
#ifndef Q_OS_WIN
    QCOMPARE(QFile::permissions(sets.statePath()) & (QFile::ReadGroup | QFile::ReadOther), QFileDevice::Permissions{});
#endif
    QVERIFY(sets.unfollow(*hidden));
    QVERIFY(!sets.info(*hidden));

    // file-set.md §5.3: the default filter until the user or the author gives one
    const auto f = sets.follow(Ed3kSets::setLink(m_author.key(), "filters"), Ed3kSets::Policy::Download);
    QVERIFY(f);
    QCOMPARE(sets.info(*f)->exts, defaultSetFileTypes());
    QVERIFY(!sets.info(*f)->extsByUser);
    QVERIFY(sets.setFilter(*f, QStringList{QStringLiteral("*.MKV"), QStringLiteral("srt")}));
    QCOMPARE(sets.info(*f)->exts, (QStringList{QStringLiteral("mkv"), QStringLiteral("srt")}));
    QVERIFY(sets.info(*f)->extsByUser);
    QVERIFY(sets.setFilter(*f, std::nullopt));
    QVERIFY(!sets.info(*f)->extsByUser);
    // the folder: chosen before any download, the default again with ""
    const QString mine = QDir(d.path()).filePath(QStringLiteral("mine"));
    QVERIFY(sets.setFolder(*f, mine));
    QCOMPARE(sets.info(*f)->dir, mine);
    QVERIFY(sets.info(*f)->dirByUser);
    QVERIFY(sets.setFolder(*f, {}));
    QVERIFY(!sets.info(*f)->dirByUser);
    QVERIFY(!sets.setFolder(9999, mine));
    // kept in sets.json
    QVERIFY(sets.setFilter(*f, QStringList{QStringLiteral("nfo")}));
    QVERIFY(sets.setFolder(*f, mine));
    flushBlobWrites();   // saves are queued
    {
        Ed3kSets again(off, dl, d.path());
        QCOMPARE(again.info(*f)->exts, QStringList{QStringLiteral("nfo")});
        QCOMPARE(again.info(*f)->dir, mine);
        QCOMPARE(again.info(*f)->policy, Ed3kSets::Policy::Download);
    }
}

// hops.md §1: a set followed while hiding goes under the anonymous key (keyForUse) and keeps it
// across a restart (sets.json); hiding off follows nothing under it
void tst_Ed3kSets::aSetFollowedWhileHidingKeepsTheAnonymousKey()
{
    QTemporaryDir d;
    std::uint32_t id = 0;
    {
        Ed3kSession s;
        s.setHideSettings(Ed3kHideSettings{true, 1, 25});
        QVERIFY(s.start(loopback(d.path())));
        QVERIFY(s.hide().hiding());
        Ed3kDownloads dl(s, d.path());
        Ed3kSets sets(s, dl, d.path());
        const auto r = sets.follow(m_link, Ed3kSets::Policy::Browse);
        QVERIFY(r);
        id = *r;
        QCOMPARE(sets.info(id)->key, ::ed3k::KeyKind::Anon);
        // a set followed before hiding: node key
        s.setHideSettings(Ed3kHideSettings{false, 1, 25});
        const auto node = sets.follow(Ed3kSets::setLink(m_author.key(), "other"), Ed3kSets::Policy::Browse);
        QVERIFY(node);
        QCOMPARE(sets.info(*node)->key, ::ed3k::KeyKind::Node);
        s.stop();
    }
    Ed3kSession off;
    Ed3kDownloads dl(off, d.path());
    Ed3kSets sets(off, dl, d.path());
    QVERIFY(sets.info(id));
    QCOMPARE(sets.info(id)->key, ::ed3k::KeyKind::Anon);
    QVERIFY(!sets.info(id)->followed);
}

// file-set.md §5.3: followed by its link; every member downloaded below the set's folder
// (an empty filter: every file type, .bin too)
void tst_Ed3kSets::aFollowedSetIsDownloadedWhole()
{
    QVERIFY(m_c.start(m_dc.path(), nodeOf(m_b), sourceOf(m_a)));
    QTRY_VERIFY_WITH_TIMEOUT(m_c.session->contactCount() > 0, 20000);
    const auto id = m_c.sets->follow(m_link, Ed3kSets::Policy::Download, QStringList{});
    QVERIFY(id);
    m_cSet = *id;
    QTRY_VERIFY_WITH_TIMEOUT(m_c.sets->info(m_cSet)->followed, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(m_c.sets->info(m_cSet)->seq == std::uint64_t(1), 90000);
    const auto info = m_c.sets->info(m_cSet);
    QCOMPARE(info->members.size(), std::size_t(2));
    QCOMPARE(info->dir, QDir(m_c.incoming()).filePath(QStringLiteral("Season one")));
    const QString a = QDir(info->dir).filePath(QStringLiteral("a.bin"));
    const QString b = QDir(info->dir).filePath(QStringLiteral("sub/b.bin"));
    QTRY_VERIFY_WITH_TIMEOUT(readFile(a) == m_members[0].data && readFile(b) == m_members[1].data, 90000);
    QTRY_VERIFY_WITH_TIMEOUT(std::ranges::all_of(m_c.sets->info(m_cSet)->members,
                                                 [](const auto& m) { return m.state == Ed3kSets::MemberState::Complete; }),
                             10000);
    // the downloads are the set's
    QCOMPARE(m_c.downloads->info(rootOf(m_members[0].data))->owner, Ed3kSets::ownerOf(m_cSet));
}

// file-set.md §2.3: the user chooses members before the downloads start
void tst_Ed3kSets::aChosenPartIsDownloaded()
{
    Follower d;
    QVERIFY(d.start(m_dd.path(), nodeOf(m_b), sourceOf(m_a)));
    QTRY_VERIFY_WITH_TIMEOUT(d.session->contactCount() > 0, 20000);
    QSignalSpy asked(d.sets.get(), &Ed3kSets::newVersion);
    const auto id = d.sets->follow(m_link, Ed3kSets::Policy::Browse);
    QVERIFY(id);
    QTRY_COMPARE_WITH_TIMEOUT(asked.count(), 1, 90000);
    auto info = d.sets->info(*id);
    QVERIFY(!info->seq);
    QCOMPARE(info->pendingSeq, std::optional<std::uint64_t>(1));
    QCOMPARE(info->members.size(), std::size_t(2));
    QCOMPARE(d.downloads->list().size(), std::size_t(0));   // nothing before the user's word
    // browse only: every new file unticked
    QVERIFY(std::ranges::all_of(info->members, [](const auto& m) { return m.skipped; }));
    // the folder "sub" left out
    QVERIFY(d.sets->setSkipped(*id, {QStringLiteral("sub")}));
    QVERIFY(d.sets->applyVersion(*id));
    const QString a = QDir(d.sets->info(*id)->dir).filePath(QStringLiteral("a.bin"));
    const QString b = QDir(d.sets->info(*id)->dir).filePath(QStringLiteral("sub/b.bin"));
    QTRY_VERIFY_WITH_TIMEOUT(readFile(a) == m_members[0].data, 90000);
    QVERIFY(!QFile::exists(b));
    QCOMPARE(d.downloads->list().size(), std::size_t(1));
    info = d.sets->info(*id);
    QCOMPARE(info->seq, std::optional<std::uint64_t>(1));
    const auto skipped = std::ranges::find_if(info->members, [](const auto& m) { return m.path == QLatin1String("sub/b.bin"); });
    QVERIFY(skipped != info->members.end() && skipped->skipped && skipped->state == Ed3kSets::MemberState::Skipped);
    // taken in again
    QVERIFY(d.sets->setSkipped(*id, {}));
    QVERIFY(d.sets->applyVersion(*id));
    QTRY_VERIFY_WITH_TIMEOUT(readFile(b) == m_members[1].data, 90000);
    d.stop();
}

// §5.3: ask keeps a new version until the user takes it. Across restarts: the followed set,
// its version and policy come back from sets.json
void tst_Ed3kSets::aNewVersionWaitsUnderBrowseAcrossARestart()
{
    QVERIFY(m_cSet != 0);
    QVERIFY(m_c.sets->setPolicy(m_cSet, Ed3kSets::Policy::Browse));
    QVERIFY(publish(m_v2));
    QVERIFY(restartC());
    auto info = m_c.sets->info(m_cSet);
    QVERIFY(!info->followed || m_c.session->contactCount() > 0);   // followed once there are contacts
    QVERIFY(info);
    QCOMPARE(info->seq, std::optional<std::uint64_t>(1));
    QCOMPARE(info->policy, Ed3kSets::Policy::Browse);
    QSignalSpy asked(m_c.sets.get(), &Ed3kSets::newVersion);
    // followed again with version 1 held: the head of version 2 is newer
    QTRY_COMPARE_WITH_TIMEOUT(asked.count(), 1, 90000);
    QCOMPARE(asked.first().at(2).toULongLong(), 2ull);
    QCOMPARE(asked.first().at(3).toStringList(), QStringList{QStringLiteral("sub/c.bin")});
    info = m_c.sets->info(m_cSet);
    QCOMPARE(info->pendingSeq, std::optional<std::uint64_t>(2));
    const QString c = QDir(info->dir).filePath(QStringLiteral("sub/c.bin"));
    QTest::qWait(1000);
    QVERIFY(!QFile::exists(c));
    // browse only: the new file unticked, the ones of before as they were
    const auto newOne = std::ranges::find_if(info->members, [](const auto& m) { return m.path == QLatin1String("sub/c.bin"); });
    QVERIFY(newOne != info->members.end() && newOne->skipped);
    QVERIFY(std::ranges::count_if(info->members, [](const auto& m) { return m.skipped; }) == 1);
    QVERIFY(m_c.sets->setSkipped(m_cSet, {}));
    QVERIFY(m_c.sets->applyVersion(m_cSet));
    QTRY_VERIFY_WITH_TIMEOUT(readFile(c) == m_members[2].data, 90000);
    QCOMPARE(m_c.sets->info(m_cSet)->seq, std::optional<std::uint64_t>(2));
}

// §5.3: under download a new version comes at once, across a restart too.
// Split from the ask case: each restart waits ~30 s, both in one ran into QtTest's 300 s watchdog
void tst_Ed3kSets::aNewVersionComesUnderDownloadAcrossARestart()
{
    QVERIFY(m_cSet != 0);
    QCOMPARE(m_c.sets->info(m_cSet)->seq, std::optional<std::uint64_t>(2));
    const auto info = m_c.sets->info(m_cSet);
    QVERIFY(m_c.sets->setPolicy(m_cSet, Ed3kSets::Policy::Download));
    QVERIFY(publish(m_v3));
    QVERIFY(restartC());
    QSignalSpy asked3(m_c.sets.get(), &Ed3kSets::newVersion);
    const QString d = QDir(info->dir).filePath(QStringLiteral("d.bin"));
    QTRY_VERIFY_WITH_TIMEOUT(readFile(d) == m_members[3].data, 90000);
    QCOMPARE(m_c.sets->info(m_cSet)->seq, std::optional<std::uint64_t>(3));
    QCOMPARE(asked3.count(), 0);
    // the members of before were not downloaded again (nothing overwritten, §5.3)
    QVERIFY(!m_c.downloads->contains(rootOf(m_members[0].data)) || m_c.downloads->info(rootOf(m_members[0].data))->state
                                                                       == Ed3kDownloadInfo::State::Complete);
    QVERIFY(!QFile::exists(QDir(info->dir).filePath(QStringLiteral("a (1).bin"))));
}

void tst_Ed3kSets::aMountsNewVersionWaitsUnderBrowse()
{
    // multi-author-set.md §2: a mount's versions come as SetMount, then the mounted set's
    // SetManifest; under Ask a newer one waits for the user like a version (was: taken at once)
    QVERIFY(m_c.sets && m_c.topic);
    QVERIFY(m_c.sets->setPolicy(m_cSet, Ed3kSets::Policy::Browse));
    ::ed3k::Topic mounted;
    mounted.bytes.fill(0x77);
    bool handled = false;
    emit m_c.session->eventPolled(::ed3k::Event{::ed3k::event::SetMount{*m_c.topic, "extras", "extras", mounted}}, &handled);
    QVERIFY(handled);
    const auto manifestOf = [&](const QByteArray& data, std::uint64_t seq) {
        const QByteArray f = signedManifest(m_author, QStringLiteral("Extras"), {}, {{QStringLiteral("x.bin"), 0, data}}, "extras", seq);
        ::ed3k::event::SetManifest m{mounted, rootOf(f), {}, seq, std::nullopt};
        for (char c : f)
            m.file.push_back(std::byte(c));
        return m;
    };
    // the first version of the mount is taken
    handled = false;
    emit m_c.session->eventPolled(::ed3k::Event{manifestOf("extra one", 1)}, &handled);
    QVERIFY(handled);
    QVERIFY(m_c.sets->info(m_cSet)->pendingMounts.isEmpty());
    // a newer one under Ask: offered, nothing taken
    QSignalSpy asked(m_c.sets.get(), &Ed3kSets::newVersion);
    emit m_c.session->eventPolled(::ed3k::Event{manifestOf("extra two", 2)}, &handled);
    QCOMPARE(asked.count(), 1);
    QCOMPARE(m_c.sets->info(m_cSet)->pendingMounts, QStringList{QStringLiteral("extras")});
    // the same again: still one offer
    emit m_c.session->eventPolled(::ed3k::Event{manifestOf("extra two", 2)}, &handled);
    QCOMPARE(m_c.sets->info(m_cSet)->pendingMounts.size(), 1);
    QCOMPARE(asked.count(), 1);
    // kept in sets.json, taken by "Download Selected"
    QVERIFY(readBlob(m_c.sets->statePath()).contains("pendingMounts"));
    QVERIFY(m_c.sets->applyVersion(m_cSet));
    QVERIFY(m_c.sets->info(m_cSet)->pendingMounts.isEmpty());
    QVERIFY(m_c.sets->setPolicy(m_cSet, Ed3kSets::Policy::Download));
    // under Download a newer one is taken at once
    emit m_c.session->eventPolled(::ed3k::Event{manifestOf("extra three", 3)}, &handled);
    QVERIFY(m_c.sets->info(m_cSet)->pendingMounts.isEmpty());
}

void tst_Ed3kSets::theIpcListsAndFollows()
{
    QVERIFY(m_c.sets);
    Ed3kSetsBridge::setSets(m_c.sets.get(), nullptr, nullptr);
    std::vector<Ipc::IpcMessage> replies;
    const auto reply = [&](const Ipc::IpcMessage& m) { replies.push_back(m); };

    Ipc::IpcMessage list(Ipc::IpcMsgType::GetEd3kSets, 1);
    QVERIFY(Ed3kSetsBridge::handleRequest(list, reply));
    QVERIFY(replies.back().fieldBool(0));
    const QCborArray sets = replies.back().fieldMap(1).value(QStringLiteral("sets")).toArray();
    QCOMPARE(sets.size(), 1);
    const QCborMap s = sets.at(0).toMap();
    QCOMPARE(s.value(QStringLiteral("id")).toInteger(), qint64(m_cSet));
    QCOMPARE(s.value(QStringLiteral("title")).toString(), QStringLiteral("Season one"));
    QCOMPARE(s.value(QStringLiteral("seq")).toInteger(), 3);
    QCOMPARE(s.value(QStringLiteral("members")).toArray().size(), 4);
    QCOMPARE(s.value(QStringLiteral("author")).toString(), QString::fromLatin1(m_author.publicKey().toHex()));
    // hops.md §1: the key it is followed under, as live and broadcast rows say it
    QCOMPARE(s.value(QStringLiteral("key")).toString(), QStringLiteral("Node"));

    Ipc::IpcMessage bad(Ipc::IpcMsgType::FollowEd3kSet, 2);
    bad.append(QStringLiteral("ed3k:set?nothing"));
    bad.append(qint64(0));
    QVERIFY(Ed3kSetsBridge::handleRequest(bad, reply));
    QVERIFY(!replies.back().fieldBool(0));
    QVERIFY(!replies.back().fieldMap(1).value(QStringLiteral("error")).toString().isEmpty());

    Ipc::IpcMessage policy(Ipc::IpcMsgType::SetEd3kSetPolicy, 3);
    policy.append(qint64(m_cSet));
    policy.append(qint64(0));
    QVERIFY(Ed3kSetsBridge::handleRequest(policy, reply));
    QVERIFY(replies.back().fieldBool(0));
    QCOMPARE(m_c.sets->info(m_cSet)->policy, Ed3kSets::Policy::Browse);

    // live without a live object: refused, not crashed
    Ipc::IpcMessage watch(Ipc::IpcMsgType::WatchEd3kLive, 4);
    watch.append(QStringLiteral("ed3k:live?key=x&id=y"));
    QVERIFY(Ed3kSetsBridge::handleRequest(watch, reply));
    QVERIFY(!replies.back().fieldBool(0));
    // 1144 is ours, 1140 the downloads'
    QVERIFY(Ed3kSetsBridge::isSetsRequest(Ipc::IpcMsgType::GetEd3kSetSite));
    QVERIFY(!Ed3kSetsBridge::isSetsRequest(Ipc::IpcMsgType::GetEd3kDownloads));
    Ed3kSetsBridge::setSets(nullptr, nullptr, nullptr);
}

// name.md §6.3 (batch 11 ruling #9): a set not held and not fetched is 503; one fetched for the
// user waits for its manifest (served when it comes), else 504
void tst_Ed3kSets::aSetNotHeldWaitsThen504Or503()
{
    // the core's helper itself
    QCOMPARE(::ed3k::siteSetStatus(true, std::nullopt, 1000)->status, 0);
    QCOMPARE(::ed3k::siteSetStatus(true, std::nullopt, 1000)->waitS, 0u);
    QCOMPARE(::ed3k::siteSetStatus(false, std::nullopt, 1000)->status, 503);
    QCOMPARE(::ed3k::siteSetStatus(false, 1000, 1010)->status, 0);
    QVERIFY(::ed3k::siteSetStatus(false, 1000, 1010)->waitS > 0);
    QCOMPARE(::ed3k::siteSetStatus(false, 1000, 1000 + ED3K_SITE_SET_WAIT_S)->status, 504);

    QTemporaryDir dir;
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    Ed3kNames names(s, dir.path());
    names.setSearchEnabled(false);
    names.start();
    Ed3kSiteServer sites(s, names);
    sites.setWaitMs(1500);
    QTRY_VERIFY_WITH_TIMEOUT(sites.isListening(), 5000);
    const std::uint16_t port = sites.port();
    ::ed3k::Key32 key{};
    key.fill(9);
    const auto hostOf = [&](const QByteArray& id) { return QUrl(sites.originUrl(key, id)).host().toLatin1() + ':' + QByteArray::number(port); };

    // not held, not fetched: 503 (was 404)
    QCOMPARE(request(port, hostOf("one"), "/", kSameOrigin).status, 503);
    // fetched for the user: waits, then 504 (the local wait here is 1.5 s)
    QElapsedTimer t;
    t.start();
    QCOMPARE(request(port, hostOf("two"), "/", kUser).status, 504);
    QVERIFY(t.elapsed() >= 1000);
    // fetched for longer than ED3K_SITE_SET_WAIT_S: 504 at once, also for a page's own request
    sites.setFetchingSince(key, "two", QDateTime::currentSecsSinceEpoch() - ED3K_SITE_SET_WAIT_S - 1);
    t.restart();
    QCOMPARE(request(port, hostOf("two"), "/", kSameOrigin).status, 504);
    QVERIFY(t.elapsed() < 1000);
    // the manifest comes while it waits: answered from it (a set without index.html: 404, §6.1)
    t.restart();
    QTimer::singleShot(300, &names, [&] { names.setSiteManifest(key, "three", m_v1); });
    QCOMPARE(request(port, hostOf("three"), "/", kUser).status, 404);
    QVERIFY(t.elapsed() >= 250 && t.elapsed() < 1400);
    names.stop();
    s.stop();
}

// name.md §6.1: a set without index.html is shown as a set, for download: offered to the GUI
void tst_Ed3kSets::aSetThatIsNoWebsiteIsOffered()
{
    QTemporaryDir dir;
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    Ed3kNames names(s, dir.path());
    names.setSearchEnabled(false);
    names.start();
    Ed3kSiteServer sites(s, names);
    QTRY_VERIFY_WITH_TIMEOUT(sites.isListening(), 5000);
    names.setSiteManifest(m_author.key(), m_id, m_v1);
    QSignalSpy offered(&sites, &Ed3kSiteServer::setOffered);
    const QByteArray host = QUrl(sites.originUrl(m_author.key(), m_id)).host().toLatin1() + ':' + QByteArray::number(sites.port());
    QCOMPARE(request(sites.port(), host, "/", kUser).status, 404);
    QCOMPARE(offered.count(), 1);
    const QString link = offered.first().at(0).toString();
    QVERIFY(link.startsWith(QStringLiteral("ed3k:set?key=") + base32(m_author.key())));
    // a page's own request offers nothing
    QCOMPARE(request(sites.port(), host, "/", kSameOrigin).status, 404);
    QCOMPARE(offered.count(), 1);
    names.stop();
    s.stop();
}

// subscription.md §8.1: a sealed member is downloaded and shared sealed, opened with k_data of
// its epoch once the pass (a voucher, §9.3) got the key; the plain file in the member's path
void tst_Ed3kSets::aSealedMemberOfAPaidCatalogueIsOpened()
{
    const QByteArray id("paid season");
    const auto scope = ::ed3k::paidScope(2, m_author.key(), {reinterpret_cast<const std::byte*>(id.constData()), std::size_t(id.size())});
    QVERIFY(scope);
    const std::uint64_t now = m_a.now().unixS;
    const std::uint32_t period = 3600;
    const std::uint64_t t0 = now - 10 * period;
    const std::uint64_t epoch = (now - t0) / period;
    ::ed3k::Key32 seasonSeed{};
    seasonSeed.fill(0x5A);
    auto chain = ::ed3k::paidChainNew(m_author.seed, *scope, epoch, 24, seasonSeed);
    QVERIFY(chain);
    ::ed3k::PaidOfferFields f;
    f.scope = *scope;
    f.issued = now - 60;
    f.t0 = t0;
    f.period = period;
    f.chain.assign(chain->bytes().begin(), chain->bytes().end());
    f.price = "1 EUR";
    f.payUrl = "https://shop.example/pay";
    f.passUrl = "https://shop.example/pass";
    auto offer = ::ed3k::paidOfferSign(m_author.seed, f);
    QVERIFY(offer);
    const QByteArray offerBytes(reinterpret_cast<const char*>(offer->bytes().data()), qsizetype(offer->bytes().size()));
    const std::uint64_t until = now + 7 * 86400;

    // A: the publisher's node, a key holder (its own pass, §5)
    ::ed3k::Key32 aHolder{};
    aHolder.fill(0x4A);
    std::optional<::ed3k::Key32> kEpoch;
    m_a.post([&](::ed3k::Engine& e, ::ed3k::Now n) {
        (void)e.paidFollow(m_author.key(), *scope);
        (void)e.paidSetOffer(n, *scope, offer->bytes());
        (void)e.paidPublish(*scope, chain->bytes(), seasonSeed);
        const auto pass = ::ed3k::paidSignPass(m_author.seed, std::span<const ::ed3k::Scope>{&*scope, 1}, *::ed3k::keyPublic(aHolder), n.unixS - 60, until);
        if (pass)
            (void)e.paidSetPass(n, *scope, pass->bytes(), aHolder);
        if (const auto k = e.paidKey(*scope, epoch); k && *k)
            kEpoch = **k;
    });
    QVERIFY(kEpoch);
    // the member sealed with k_data of the epoch: nonce ‖ ChaCha20 (subscription.md §8.1)
    const auto kData = ::ed3k::paidDataKey(*scope, *kEpoch);
    QVERIFY(kData);
    const QByteArray plain = payload(150 * 1024 + 7, 9);
    QByteArray cipher = plain;
    std::array<std::uint8_t, 12> nonce{};
    nonce.fill(0x0C);
    QVERIFY(::ed3k::sealedReadAt(*kData, nonce, 0, {reinterpret_cast<std::byte*>(cipher.data()), std::size_t(cipher.size())}));
    const QByteArray sealed = QByteArray(reinterpret_cast<const char*>(nonce.data()), 12) + cipher;
    QVERIFY(cipher != plain);
    const QByteArray manifest = signedManifest(m_author, QStringLiteral("Paid season"), {}, {MemberSpec{QStringLiteral("e.bin"), 0, sealed}}, id, 1,
                                               offerBytes, epoch);
    QCOMPARE(Ed3kSetManifest::parse(manifest)->files.at(0).epoch, std::optional<std::uint64_t>(epoch));
    QCOMPARE(Ed3kSetManifest::parse(manifest)->offer, offerBytes);
    // A shares the sealed file and the manifest, publishes the head
    QSignalSpy shared(m_shared.get(), &Ed3kShared::fileShared);
    int n = 0;
    for (const auto& [name, data] : {std::pair{QStringLiteral("sealed.bin"), sealed}, std::pair{QStringLiteral("paid.ed3kset"), manifest}}) {
        const QString path = QDir(m_da.path()).filePath(QStringLiteral("share/") + name);
        QVERIFY(writeFile(path, data));
        const SharedEntry entry{QByteArray(16, char(0x50 + n++)), path, name, std::uint64_t(data.size())};
        m_src.entries.push_back(entry);
        m_shared->onFileAdded(entry);
    }
    QTRY_COMPARE_WITH_TIMEOUT(shared.count(), 2, 30000);
    const ::ed3k::Root root = rootOf(manifest);
    bool published = false;
    const ::ed3k::Key32 seed = m_author.seed;
    m_a.post([&](::ed3k::Engine& e, ::ed3k::Now n2) {
        const auto r = e.setPublish(n2, {reinterpret_cast<const std::byte*>(manifest.constData()), std::size_t(manifest.size())}, root,
                                    "Paid season.ed3kset", ::ed3k::SetSigner::Seed, &seed);
        published = r.has_value() && r->has_value();
    });
    QVERIFY(published);

    // E: a voucher first (its scope not followed yet: it waits), then the catalogue's link
    Follower e;
    QVERIFY(e.start(m_de.path(), nodeOf(m_b), sourceOf(m_a)));
    e.paid = std::make_unique<Ed3kPaid>(*e.session, e.dir);
    e.sets->setPaid(e.paid.get());
    QTRY_VERIFY_WITH_TIMEOUT(e.session->contactCount() > 0, 20000);
    ::ed3k::Key32 voucher{};
    voucher.fill(0x7E);
    const auto pass = ::ed3k::paidSignPass(m_author.seed, std::span<const ::ed3k::Scope>{&*scope, 1}, *::ed3k::keyPublic(voucher), now - 60, until);
    QVERIFY(pass);
    const auto passLink = ::ed3k::passLink(pass->bytes(), voucher);
    QVERIFY(passLink);
    QVERIFY(e.paid->addPassLink(QString::fromStdString(*passLink)));
    // an empty filter: .bin too
    const auto setId = e.sets->follow(Ed3kSets::setLink(m_author.key(), id, QStringLiteral("Paid season")), Ed3kSets::Policy::Download,
                                      QStringList{});
    QVERIFY(setId);
    QTRY_VERIFY_WITH_TIMEOUT(e.sets->info(*setId)->seq == std::uint64_t(1), 90000);
    const QString hex = Ed3kPaid::hexOf(*scope);
    QCOMPARE(e.sets->info(*setId)->paidScope, hex);
    QTRY_VERIFY_WITH_TIMEOUT(e.paid->holdsPass(*scope), 5000);
    // the keys from A (the core asks the manifest's sources as well)
    QVERIFY(e.paid->requestKeys(hex, sourceOf(m_a)));
    const QString dir = e.sets->info(*setId)->dir;
    const QString plainPath = QDir(dir).filePath(QStringLiteral("e.bin"));
    QTRY_VERIFY_WITH_TIMEOUT(readFile(plainPath) == plain, 120000);
    QTRY_VERIFY_WITH_TIMEOUT(e.sets->info(*setId)->members.at(0).state == Ed3kSets::MemberState::Complete, 10000);
    // the sealed copy stays, under its wire name, shared as downloaded (§8.1 "anyone may seed")
    const auto wire = ::ed3k::sealedName(rootOf(sealed));
    QVERIFY(wire);
    QCOMPARE(readFile(QDir(dir).filePath(QStringLiteral(".sealed/") + QString::fromStdString(*wire))), sealed);
    // batch 15 #12 (hidden-set.md §4.2 MUST): the opened plain copy is never shared; the sealed one is
    const QString sealedPath = QDir(dir).filePath(QStringLiteral(".sealed/") + QString::fromStdString(*wire));
    QVERIFY(e.sets->plainCopies().contains(plainPath));
    QVERIFY(!e.sets->plainCopies().contains(sealedPath));
    {
        Ed3kPlainCopies again(e.dir);   // kept in plain.json (owner-only)
        QVERIFY(again.contains(plainPath));
#ifndef Q_OS_WIN
        QCOMPARE(QFile::permissions(again.statePath()) & (QFileDevice::ReadGroup | QFileDevice::ReadOther), QFileDevice::Permissions{});
#endif
    }
    // Ed3kShared refuses it, even when a share list names it (a shared incoming dir)
    m_shared->setNeverShared([&e](const QString& p) { return e.sets->plainCopies().contains(p); });
    const SharedEntry plainEntry{QByteArray(16, char(0x6E)), plainPath, QStringLiteral("e.bin"), std::uint64_t(plain.size())};
    m_src.entries.push_back(plainEntry);
    m_shared->onFileAdded(plainEntry);
    QTest::qWait(1500);
    QVERIFY(!m_shared->rootOf(plainEntry.md4));
    m_shared->setNeverShared({});
    e.stop();
}

QTEST_GUILESS_MAIN(tst_Ed3kSets)
#include "tst_Ed3kSets.moc"
