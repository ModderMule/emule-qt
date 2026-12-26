/// @file tst_Ed3kCandidates.cpp
/// @brief Candidate files (src/ed3k/Ed3kCandidates): what matches, a right candidate's bytes are
/// used, and the recovery from a wrong one: the hash the user added wins, the candidate's hidden
/// download and unproven bytes go, the download finishes with the right data. eD2K downloads with
/// ed3k roots and torrents, ed3k downloads with eD2K files and torrents. Loopback only; the
/// hidden eD2K download gets its bytes by hand (no eD2K peers here).

#include "Ed3kCandidates.h"
#include "Ed3kSession.h"
#include "Ed3kShared.h"

#include "BtSession.h"
#include "app/AppContext.h"
#include "client/ClientList.h"
#include "files/PartFile.h"
#include "prefs/Preferences.h"
#include "transfer/DownloadQueue.h"
#include "utils/Opcodes.h"

#include <libtorrent/create_torrent.hpp>
#include <libtorrent/load_torrent.hpp>

#include <QBitArray>
#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <array>
#include <cstring>
#include <memory>

namespace lt = libtorrent;
using namespace eMule;
using namespace eMule::ed3k;

namespace {

constexpr std::uint64_t kBlock = 256 * 1024;
/// a leech whose pieces are all here meets its seed again after a minute (libtorrent)
constexpr int kTimeoutMs = 180'000;
/// three eD2K parts, the last short
constexpr std::uint64_t kThreeParts = 2 * PARTSIZE + 5 * kBlock + 4321;
constexpr std::uint64_t kOnePart = 6 * kBlock + 777;
const QString kName = QStringLiteral("Some Long Movie 2026.bin");

QByteArray payload(std::uint64_t size, int seed)
{
    QByteArray data(qsizetype(size), Qt::Uninitialized);
    for (qsizetype i = 0; i < data.size(); ++i)
        data[i] = char((i * 13 + (i >> 7) * 3 + (i >> 18) * 7 + seed * 29) & 0xFF);
    return data;
}

QByteArray md4(const QByteArray& data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Md4);
}

struct Ed2k {
    QByteArray hash;
    std::vector<std::array<uint8, 16>> parts;
};

/// eD2K hash and hashset (an empty part hash at a whole number of parts: not used here)
Ed2k ed2kOf(const QByteArray& data)
{
    Ed2k out;
    QByteArray all;
    for (qsizetype at = 0; at < data.size(); at += qsizetype(PARTSIZE)) {
        const QByteArray h = md4(data.mid(at, qsizetype(PARTSIZE)));
        std::array<uint8, 16> a{};
        std::memcpy(a.data(), h.constData(), 16);
        out.parts.push_back(a);
        all += h;
    }
    out.hash = out.parts.size() == 1 ? all : md4(all);
    return out;
}

::ed3k::Root rootOfData(const QByteArray& data)
{
    ::ed3k::Hasher h;
    (void)h.update({reinterpret_cast<const std::byte*>(data.constData()), std::size_t(data.size())});
    auto done = h.finish();
    return done ? done->root : ::ed3k::Root{};
}

QByteArray bytesOf(const ::ed3k::Root& r)
{
    return QByteArray(reinterpret_cast<const char*>(r.bytes.data()), 32);
}

const uint8* u8(const QByteArray& b)
{
    return reinterpret_cast<const uint8*>(b.constData());
}

bool writeFile(const QString& path, const QByteArray& data)
{
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
}

QByteArray readFile(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

class FakeSource final : public SharedFileSource {
public:
    std::vector<SharedEntry> entries;
    std::vector<SharedEntry> files() const override { return entries; }
    std::optional<SharedEntry> find(const QByteArray& hash) const override
    {
        for (const auto& e : entries)
            if (e.md4 == hash)
                return e;
        return std::nullopt;
    }
};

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

::ed3k::Node nodeOf(const Ed3kSession& s)
{
    return ::ed3k::Node{*s.nodeId(), ::ed3k::Address::v4(127, 0, 0, 1, s.udpPort())};
}

::ed3k::Source sourceOf(const Ed3kSession& s)
{
    return ::ed3k::Source{*s.nodeId(), false, ::ed3k::Address::v4(127, 0, 0, 1, s.udpPort()), std::nullopt, {}};
}

bt::BtSettings btSettings(const QString& dir)
{
    bt::BtSettings s;
    s.listenPort = 0;
    s.bindAddresses = {QStringLiteral("127.0.0.1")};
    s.dht = false;
    s.lsd = false;
    s.seedRatioPercent = 0;
    s.stateDir = dir + QStringLiteral("/BT");
    s.downloadDir = dir + QStringLiteral("/Incoming");
    s.userAgent = QStringLiteral("eMuleQt-test/0.0.0");
    return s;
}

/// Asks ed3k for blocks only when told to: values, no bytes.
class HeldDownloads final : public Ed3kDownloads {
public:
    using Ed3kDownloads::Ed3kDownloads;
    bool held = false;
    void release(const ::ed3k::Root& root)
    {
        held = false;
        requestBlocks(root);
    }

protected:
    std::vector<std::uint64_t> wantedBlocks(const Download& d) const override
    {
        return held ? std::vector<std::uint64_t>{} : Ed3kDownloads::wantedBlocks(d);
    }
};

/// A shares over ed3k, B downloads, C is the Kad node between them.
struct World {
    QTemporaryDir da, db, dc;
    Ed3kSession a, b, c;
    FakeSource src;
    std::unique_ptr<Ed3kShared> shared;
    std::unique_ptr<HeldDownloads> downloads;
    std::unique_ptr<Ed3kEd2kJoin> join;
    std::unique_ptr<Ed3kCandidates> cand;
    /// what each step finds
    std::map<Ed3kCandidates::Step, Ed3kCandidates::Hits> finds;
    std::vector<Ed3kCandidates::Step> asked;
    /// serve(): blocks from here on wait for giveRest()
    std::uint64_t serveUpTo = ~std::uint64_t(0);
    std::uint64_t serveFrom = 0;   ///< and those before this
    struct Waiting {
        std::uint64_t id;
        std::uint64_t offset;
        std::uint32_t len;
        QByteArray data;
    };
    std::vector<Waiting> waiting;

    bool up(DownloadQueue* queue)
    {
        if (!da.isValid() || !db.isValid() || !dc.isValid())
            return false;
        if (!c.start(loopback(dc.path())) || !a.start(loopback(da.path())) || !b.start(loopback(db.path())))
            return false;
        const auto cNode = nodeOf(c);
        for (Ed3kSession* s : {&a, &b})
            s->post([cNode](::ed3k::Engine& e, ::ed3k::Now now) { (void)e.bootstrap(now, std::span<const ::ed3k::Node>{&cNode, 1}); });
        if (!QTest::qWaitFor([&] { return a.contactCount() > 0 && b.contactCount() > 0; }, 20000))
            return false;
        downloads = std::make_unique<HeldDownloads>(b, db.path());
        downloads->setSearchEnabled(false);
        downloads->setDirs(QDir(db.path()).filePath(QStringLiteral("temp")), QDir(db.path()).filePath(QStringLiteral("incoming")));
        downloads->start();
        join = std::make_unique<Ed3kEd2kJoin>(b, *queue, db.path());
        join->setSourceResearch(1000, 500);   // the uploader's record may come later than the search
        join->setRootTaken([this](const ::ed3k::Root& r) { return downloads->contains(r); });
        join->start();
        makeCandidates(queue);
        return true;
    }

    void makeCandidates(DownloadQueue* queue)
    {
        cand = std::make_unique<Ed3kCandidates>(b, queue, join.get(), *downloads, db.path(), hiddenDir());
        cand->setDelays(0, 60'000);
        cand->setOfflineRetryForTests(1000);
        cand->setSearch([this](Ed3kCandidates::Step step, const Ed3kCandidates::Query&, Ed3kCandidates::Found found) {
            asked.push_back(step);
            const auto it = finds.find(step);
            if (it == finds.end())
                return false;
            found(it->second);
            return true;
        });
        cand->setOpenFeed([queue](const CandidateHit& hit, const Ed3kCandidates::Query& q, const QString& dir) -> std::unique_ptr<Ed3kCandidateFeed> {
            if (hit.kind == CandidateHit::Kind::Ed2k)
                return std::make_unique<Ed2kCandidateFeed>(*queue, hit.id, q.size, hit.name, dir);
            return nullptr;
        });
        theApp.partVerdict = [this](PartFile& file, uint32 part, bool ok) {
            const QByteArray hash(reinterpret_cast<const char*>(file.fileHash()), 16);
            QMetaObject::invokeMethod(join.get(), [this, hash, part, ok] {
                join->onPartVerdict(hash, part, ok);
                if (cand)
                    cand->onPartVerdict(hash, part, ok);
            }, Qt::QueuedConnection);
        };
        cand->setEnabled(true);
    }

    [[nodiscard]] QString hiddenDir() const { return QDir(db.path()).filePath(QStringLiteral("temp/ed3k-candidates")); }
    [[nodiscard]] bool hiddenEmpty() const
    {
        QDirIterator it(hiddenDir(), QDir::Files, QDirIterator::Subdirectories);
        return !it.hasNext();
    }

    /// A serves @p data over ed3k and names no eD2K hash for it (nor an ALIAS): its root.
    ::ed3k::Root serve(const QByteArray& data)
    {
        ::ed3k::Hasher h;
        (void)h.update({reinterpret_cast<const std::byte*>(data.constData()), std::size_t(data.size())});
        auto hashed = h.finish();
        if (!hashed)
            return {};
        const auto blob = hashed->hashes.bytes();
        const auto root = hashed->root;
        a.post([root, size = std::uint64_t(data.size()), values = ::ed3k::Bytes(blob.begin(), blob.end())](::ed3k::Engine& e, ::ed3k::Now now) {
            (void)e.fileOpen(now, ::ed3k::SharedFile{root, size, "f.bin", std::nullopt, std::nullopt, ::ed3k::Have::complete(), std::span{values}});
            (void)e.publish(now, ::ed3k::FileInfo{root, size, "f.bin", std::nullopt, 1, 0, 0, 0, 0, 0}, ::ed3k::Publish::Source);
        });
        QObject::connect(&a, &Ed3kSession::eventPolled, downloads.get(), [this, data, root](const ::ed3k::Event& ev, bool* handled) {
            namespace event = ::ed3k::event;
            if (const auto* r = std::get_if<event::FileRequested>(&ev); r && r->root == root) {
                (void)a.engine()->queueSet(a.now(), r->node, 0, 0);
                *handled = true;
            } else if (const auto* w = std::get_if<event::WantBlock>(&ev); w && w->root == root) {
                const Waiting ask{w->id, w->offset, w->len, data};
                if (w->offset >= serveUpTo || w->offset < serveFrom)
                    waiting.push_back(ask);
                else
                    answer(ask);
                *handled = true;
            }
        });
        return root;
    }

    void answer(const Waiting& w)
    {
        auto buf = ::ed3k::Buffer::alloc(w.len);
        if (buf && w.offset + w.len <= std::uint64_t(w.data.size())) {
            std::memcpy(buf->bytes().data(), w.data.constData() + w.offset, w.len);
            (void)a.engine()->blockProvide(a.now(), w.id, std::move(*buf));
        } else {
            (void)a.engine()->blockFail(a.now(), w.id);
        }
    }

    void giveRest()
    {
        serveUpTo = ~std::uint64_t(0);
        serveFrom = 0;
        for (const Waiting& w : std::exchange(waiting, {}))
            answer(w);
        a.pump();
    }

    /// The root another node (A) finds in Kad for an eD2K hash and size.
    std::optional<::ed3k::Root> aliasSeen(const QByteArray& hash, std::uint64_t size, int ms = 20000)
    {
        std::vector<std::uint8_t> id(hash.begin(), hash.end());
        for (int i = 7; i >= 0; --i)
            id.push_back(std::uint8_t((size >> (8 * i)) & 0xff));
        std::optional<::ed3k::Root> found;
        for (QDeadlineTimer until(ms); !found && !until.hasExpired();) {
            auto search = a.engine()->aliasSearchStart(a.now(), "ed2k", id, ED3K_REL_SAME, size);
            if (!search)
                return std::nullopt;
            bool ended = false;
            const auto conn = QObject::connect(&a, &Ed3kSession::eventPolled, [&](const ::ed3k::Event& ev, bool*) {
                if (const auto* f = std::get_if<::ed3k::event::AliasFound>(&ev); f && f->search == *search)
                    ended = true;
            });
            a.pump();
            (void)QTest::qWaitFor([&] { return ended; }, 5000);
            QObject::disconnect(conn);
            if (auto next = a.engine()->aliasSearchNext(*search); next && *next)
                found = (*next)->root;
            (void)a.engine()->aliasSearchEnd(*search);
            if (!found)
                QTest::qWait(500);
        }
        return found;
    }

    /// Shares files of A over ed3k under made up eD2K hashes (no ALIAS for the real ones); roots.
    std::vector<::ed3k::Root> share(const std::vector<std::pair<QString, QByteArray>>& files)
    {
        char tag = 0x61;
        for (const auto& [name, data] : files) {
            const QString path = QDir(da.path()).filePath(name);
            if (!writeFile(path, data))
                return {};
            src.entries.push_back(SharedEntry{QByteArray(16, tag++), path, name, std::uint64_t(data.size())});
        }
        shared = std::make_unique<Ed3kShared>(a, src, da.path());
        QSignalSpy spy(shared.get(), &Ed3kShared::fileShared);
        shared->start();
        if (!QTest::qWaitFor([&] { return spy.count() >= qsizetype(files.size()); }, 30000))
            return {};
        std::vector<::ed3k::Root> roots;
        for (const auto& e : src.entries)
            if (const auto r = shared->rootOf(e.md4))
                roots.push_back(*r);
        return roots;
    }

    ~World()
    {
        theApp.partVerdict = {};
        cand.reset();
        if (join)
            join->stop();
        join.reset();
        if (downloads)
            downloads->stop();
        downloads.reset();
        if (shared)
            shared->stop();
    }
};

CandidateHit ed3kHit(const ::ed3k::Root& root, std::uint64_t size, int sources = 1)
{
    CandidateHit h;
    h.kind = CandidateHit::Kind::Ed3k;
    h.id = bytesOf(root);
    h.name = QStringLiteral("some.long.movie.2026.1080p.bin");
    h.size = size;
    h.sources = sources;
    return h;
}

CandidateHit ed2kHit(const QByteArray& hash, std::uint64_t size)
{
    CandidateHit h;
    h.kind = CandidateHit::Kind::Ed2k;
    h.id = hash;
    h.name = QStringLiteral("Some_Long_Movie_(2026).bin");
    h.size = size;
    h.sources = 5;
    return h;
}

/// A candidate file made by hand: @p ready of it is there.
class FakeFeed final : public Ed3kCandidateFeed {
public:
    FakeFeed(const QString& dir, const QByteArray& data, std::vector<CandidateRange> ready)
        : m_path(QDir(dir).filePath(QStringLiteral("f.bin"))), m_ready(std::move(ready)), m_size(data.size())
    {
        m_ok = QDir().mkpath(dir) && writeFile(m_path, data);
    }
    std::uint64_t unit() const override { return PARTSIZE; }
    void allow(const std::vector<CandidateRange>&) override {}
    std::vector<CandidateRange> ready() override { return m_ready; }
    QString path() const override { return m_path; }
    std::uint64_t received() const override { return std::uint64_t(m_size); }
    bool alive() const override { return m_ok; }

private:
    QString m_path;
    std::vector<CandidateRange> m_ready;
    qsizetype m_size;
    bool m_ok = false;
};

} // namespace

class tst_Ed3kCandidates : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void init();
    void cleanup();

    void namesMatchByWordsAndExtension();
    void onlyEqualSizesOfOtherNetworksAreTried();
    void theStepsRunInOrderUntilOneFinds();
    void theSweepRunsOncePerFileAndRun();
    void onlyDownloadsShortOfSourcesAreLookedUp();

    void aRightEd3kRootFeedsAnEd2kDownload();
    void aWrongEd3kRootIsDiscardedAndTheEd2kFileFinishes();
    void theNextCandidateFollowsAWrongOne();
    void anUploaderNamingAnotherEd2kHashEndsTheCandidate();
    void aDifferenceAfterTheProofIsFoundToo();
    void anEd2kPartHeldByOthersIsNotLostToAWrongRoot();

    void halfProvenTheAliasGoesOutBeforeTheEnd();
    void withoutAPercentNoAliasGoesOutEarly();
    void anAliasOfAPairProvenWrongIsTakenBack();
    void anEd2kPartFailingUnderTheRootEndsTheCandidate();
    void anUnprovenRootIsNotSharedOn();

    void aRightEd2kFileFeedsAnEd3kDownload();
    void anEd3kDownloadPublishesTheAliasToo();
    void aWrongEd2kFileFailsAtItsFirstBlock();
    void withoutBlockValuesTheRootJudgesTheWholeFile();
    void aWrongWholeFileIsDiscarded();

    void aRightTorrentFeedsAnEd2kDownload();
    void aWrongTorrentIsDiscardedAndTheEd2kFileFinishes();
    void aTorrentFeedsADownloadWhoseAliasHasNoSource();
    void aTorrentFeedsAnEd3kDownload();
    void aHiddenTorrentShowsNowhere();
    void aTorrentWithoutTrackersGetsTheRowsOrPublicOnes();
    void aRevivedCandidateIsNotKept();
    void aFeedOutlivesItsTorrentSession();

    void anEd2kFileFeedsATorrent();
    void aWrongEd2kFileFailsATorrentPiece();
    void openResultsAtOnceNetworksAfterTheWarmUp();

    void anEd2kPartNextToACandidateBlockProvesNothing();
    void anEd2kPartNextToAnEd3kBlockProvesNothing();
    void aHeldFileOfACandidateGoesLater();

    void aRefusedCandidateStaysRefusedAfterARestart();
    void theUserMayAddTheCandidateItself();
    void switchedOffNothingIsLeft();
    void openResultsComeAlsoWithEnoughSources();
    void aCandidateGetsOneOfAnotherNetworkBeside();
    void thousandsOfDownloadsAreLookedUpNotWalked();

private:
    PartFile* addPartFile(const QByteArray& data, const QString& name = kName);
    /// @p data's bytes [from, to) into @p pf's gaps, as from eD2K peers.
    static void give(PartFile* pf, const QByteArray& data, std::uint64_t from, std::uint64_t to);
    bool flushUntil(const std::function<bool()>& done, int ms = kTimeoutMs);
    /// The finished eD2K file's bytes.
    QByteArray finished(const QByteArray& hash);
    /// A torrent of one file with @p data, seeded; its .torrent.
    QByteArray seed(bt::BtSession& seeder, const QByteArray& data, const QString& tag, quint16& port);
    /// BitTorrent feeds over @p leech; the seeder is connected by @p magnetOf's x.pe.
    void useTorrents(World& w, bt::BtSession& leech);
    static CandidateHit torrentHit(const QByteArray& torrent, const QByteArray& hash, std::uint64_t size, quint16 port);
    /// A torrent of a readme and @p data (not at a piece start), 256 KiB pieces, nobody seeds it.
    QByteArray unseeded(const QByteArray& data, const QString& tag);
    /// The movie's index in the torrent's files (pad files count).
    static int movieIndex(const bt::BtSession& bt, const QString& id);
    /// A torrent of @p data added to @p bt to an empty folder, checked; its id.
    QString addUserTorrent(bt::BtSession& bt, const QByteArray& torrent);

    QTemporaryDir m_dir;
    std::unique_ptr<ClientList> m_clients;
    std::unique_ptr<DownloadQueue> m_queue;
    QList<QPair<QByteArray, QString>> m_done;
    int m_serial = 0;
};

void tst_Ed3kCandidates::initTestCase()
{
    QVERIFY(m_dir.isValid());
    thePrefs.load(m_dir.filePath(QStringLiteral("prefs.yaml")));
    thePrefs.setConfigDir(m_dir.path());
    QDir().mkpath(m_dir.filePath(QStringLiteral("temp")));
    thePrefs.setTempDirs({m_dir.filePath(QStringLiteral("temp"))});
    QDir().mkpath(m_dir.filePath(QStringLiteral("incoming")));
    thePrefs.setIncomingDir(m_dir.filePath(QStringLiteral("incoming")));
}

void tst_Ed3kCandidates::init()
{
    m_clients = std::make_unique<ClientList>();
    theApp.clientList = m_clients.get();
    m_queue = std::make_unique<DownloadQueue>();
    theApp.downloadQueue = m_queue.get();
    m_done.clear();
    connect(m_queue.get(), &DownloadQueue::fileCompleted, this, [this](PartFile* f) {
        m_done.append({QByteArray(reinterpret_cast<const char*>(f->fileHash()), 16), f->filePath()});
    });
}

void tst_Ed3kCandidates::cleanup()
{
    theApp.partVerdict = {};
    m_queue.reset();
    theApp.downloadQueue = nullptr;
    m_clients.reset();
    theApp.clientList = nullptr;
    QTest::qWait(10);
}

// -- matching and steps ------------------------------------------------------

void tst_Ed3kCandidates::namesMatchByWordsAndExtension()
{
    QVERIFY(candidateNameMatches(QStringLiteral("Some Movie 2026.avi"), QStringLiteral("some.movie.(2026).1080p.group.AVI")));
    QVERIFY(candidateNameMatches(QStringLiteral("a b c d e.mkv"), QStringLiteral("a b c x y.mkv")));   // 3 of 5
    QVERIFY(!candidateNameMatches(QStringLiteral("a b c d e.mkv"), QStringLiteral("a b w x y.mkv")));  // 2 of 5
    QVERIFY(!candidateNameMatches(QStringLiteral("Some Movie.avi"), QStringLiteral("Some Movie.mkv")));
    QVERIFY(!candidateNameMatches(QStringLiteral("....avi"), QStringLiteral("....avi")));
}

void tst_Ed3kCandidates::onlyEqualSizesOfOtherNetworksAreTried()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kOnePart, 1);
    PartFile* pf = addPartFile(data);
    QVERIFY(pf);
    const QByteArray hash = ed2kOf(data).hash;
    auto otherSize = ed3kHit(rootOfData(payload(kOnePart, 2)), kOnePart + 1);
    auto otherName = ed3kHit(rootOfData(payload(kOnePart, 3)), kOnePart);
    otherName.name = QStringLiteral("holiday pictures.bin");
    auto otherEd2k = ed3kHit(rootOfData(payload(kOnePart, 4)), kOnePart);
    otherEd2k.md4 = QByteArray(16, char(9));   // its publisher names another eD2K file
    const auto ownKind = ed2kHit(QByteArray(16, char(7)), kOnePart);
    w.finds[Ed3kCandidates::Step::Memory] = {otherSize, otherName, otherEd2k, ownKind};
    w.cand->tick();
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), w.cand->stepOf(hash) == Ed3kCandidates::Step::Done
                                                  && !w.asked.empty() && w.asked.back() == Ed3kCandidates::Step::Server), 30000);
    QVERIFY(!w.cand->current(hash));
    QVERIFY(!w.join->rootOf(hash));
    QVERIFY(w.hiddenEmpty());
    // below 1 MiB equal sizes mean little: not looked up at all
    const auto before = w.asked.size();
    const QByteArray little = payload(700'000, 5);
    QVERIFY(addPartFile(little, QStringLiteral("little.bin")));
    QTest::qWait(500);
    w.cand->tick();
    QCOMPARE(w.asked.size(), before);
}

void tst_Ed3kCandidates::theStepsRunInOrderUntilOneFinds()
{
    using Step = Ed3kCandidates::Step;
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kOnePart, 1);
    QVERIFY(addPartFile(data));
    const QByteArray hash = ed2kOf(data).hash;
    // an ALIAS search first: no step while it runs
    w.cand->tick();
    if (!w.join->wantsCandidate(hash))
        QVERIFY(w.asked.empty());
    w.finds[Step::Torrents] = {};
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), w.asked.size() >= 5), 30000);
    // an eD2K download: no eD2K Kad (another MD4 is another file); no sweep ran, so Server
    QCOMPARE(w.asked, (std::vector<Step>{Step::Memory, Step::Ed3kKad, Step::Torrents, Step::Global, Step::Server}));
    // a day until the next lookup
    QTest::qWait(300);
    w.cand->tick();
    QCOMPARE(w.asked.size(), std::size_t(5));
}

void tst_Ed3kCandidates::theSweepRunsOncePerFileAndRun()
{
    using Step = Ed3kCandidates::Step;
    World w;
    QVERIFY(w.up(m_queue.get()));
    w.cand->setSearchGap(0);
    const QByteArray data = payload(kOnePart, 1);
    QVERIFY(addPartFile(data));
    w.finds[Step::Global] = {};
    w.finds[Step::Server] = {};
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), std::ranges::count(w.asked, Step::Server) >= 1), 30000);
    // the first lookup swept (with our server's request): no Server step in it
    const auto global = std::ranges::find(w.asked, Step::Global);
    QVERIFY(global != w.asked.end());
    QVERIFY(std::next(global) != w.asked.end() && *std::next(global) != Step::Server);
    // the later ones ask our server only
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), std::ranges::count(w.asked, Step::Server) >= 2), 30000);
    QCOMPARE(std::ranges::count(w.asked, Step::Global), 1);

    // a restart sweeps again
    w.cand.reset();
    w.asked.clear();
    w.makeCandidates(m_queue.get());
    w.cand->setSearchGap(0);
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), std::ranges::count(w.asked, Step::Global) == 1), 30000);

    // another file sweeps too, right after
    const QByteArray second = payload(kOnePart, 2);
    QVERIFY(addPartFile(second, QStringLiteral("second file.bin")));
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), std::ranges::count(w.asked, Step::Global) == 2), 30000);
    w.cand.reset();
}

void tst_Ed3kCandidates::onlyDownloadsShortOfSourcesAreLookedUp()
{
    QCOMPARE(Ed3kCandidates::kEnoughSources, 100);
    World w;
    QVERIFY(w.up(m_queue.get()));
    const auto root = w.serve(payload(kThreeParts, 1));
    w.downloads->held = true;
    QVERIFY(w.downloads->add(Ed3kDownloadSpec{.root = root, .size = kThreeParts, .name = kName}).has_value());
    w.downloads->addSourceTo(root, sourceOf(w.a));
    w.cand->setLimits(1, 50);
    w.asked.clear();
    // #320: the open search results also with enough sources; no network
    const auto networkAsked = [&w] {
        return std::ranges::any_of(w.asked, [](Ed3kCandidates::Step s) { return s != Ed3kCandidates::Step::Memory; });
    };
    QTRY_VERIFY_WITH_TIMEOUT(w.downloads->info(root)->sources >= 1, 30000);
    QTest::qWait(300);
    w.cand->tick();
    QVERIFY(!networkAsked());   // one source, one is enough
    w.cand->setLimits(2, 50);
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), networkAsked()), 10000);
}

// -- eD2K download, ed3k root ------------------------------------------------

void tst_Ed3kCandidates::aRightEd3kRootFeedsAnEd2kDownload()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    const auto roots = std::vector{w.serve(data)};
    PartFile* pf = addPartFile(data);
    QVERIFY(pf);
    const QByteArray hash = ed2kOf(data).hash;
    w.finds[Ed3kCandidates::Step::Ed3kKad] = {ed3kHit(roots[0], kThreeParts)};
    QSignalSpy pairs(w.join.get(), &Ed3kEd2kJoin::pairChanged);
    QVERIFY(flushUntil([&] { w.cand->tick(); return !m_done.isEmpty(); }));
    QVERIFY(!pairs.isEmpty());
    QCOMPARE(pairs.first().at(1).value<Ed3kEd2kJoin::Pair>(), Ed3kEd2kJoin::Pair::Trusted);
    QCOMPARE(md4(finished(hash)), md4(data));
}

void tst_Ed3kCandidates::aWrongEd3kRootIsDiscardedAndTheEd2kFileFinishes()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    const QByteArray other = payload(kThreeParts, 2);   // same size, like name, another file
    const auto roots = std::vector{w.serve(other)};
    PartFile* pf = addPartFile(data);
    QVERIFY(pf);
    const QByteArray hash = ed2kOf(data).hash;
    const auto hit = ed3kHit(roots[0], kThreeParts);
    w.finds[Ed3kCandidates::Step::Ed3kKad] = {hit};
    QSignalSpy refused(w.cand.get(), &Ed3kCandidates::refused);
    std::uint64_t most = 0;
    QVERIFY(flushUntil([&] {
        w.cand->tick();
        if (refused.isEmpty())
            most = std::max(most, kThreeParts - pf->totalGapSize());
        return !refused.isEmpty();
    }));
    // the waste cap: two parts, never more
    QVERIFY2(most > 0 && most <= 2 * PARTSIZE, qPrintable(QString::number(most)));
    QVERIFY(w.cand->isRefused(hash, hit));
    QVERIFY(!w.join->rootOf(hash));
    QCOMPARE(w.join->pairOf(hash), Ed3kEd2kJoin::Pair::False);
    // the download is there as before it: every byte missing, not failed, not paused
    QCOMPARE(m_queue->userFileByID(u8(hash)), pf);
    QCOMPARE(pf->totalGapSize(), kThreeParts);
    QVERIFY(pf->status() == PartFileStatus::Empty || pf->status() == PartFileStatus::Ready);
    // told to the GUI, with the reason; the lookup goes on
    const auto dropped = w.cand->droppedOf(hash);
    QCOMPARE(dropped.size(), std::size_t(1));
    QCOMPARE(dropped.front().reason, CandidateDrop::Part);
    QCOMPARE(dropped.front().id, hit.id);
    const auto lookup = w.cand->lookupOf(hash);
    QVERIFY(lookup);
    QVERIFY(lookup->lookups >= 1 && lookup->searchedAt > 0);
    QVERIFY(!w.cand->lookupOf(QByteArray(16, 'x')));
    // not tried again
    QTest::qWait(300);
    w.cand->tick();
    QVERIFY(!w.cand->current(hash) && !w.join->rootOf(hash));
    // its eD2K peers give the real file
    give(pf, data, 0, kThreeParts);
    QVERIFY(flushUntil([&] { return !m_done.isEmpty(); }));
    QCOMPARE(md4(finished(hash)), md4(data));
}

void tst_Ed3kCandidates::theNextCandidateFollowsAWrongOne()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kOnePart, 1);
    const QByteArray other = payload(kOnePart, 2);
    const auto roots = std::vector{w.serve(other), w.serve(data)};
    QVERIFY(addPartFile(data));
    const QByteArray hash = ed2kOf(data).hash;
    // the wrong one has more sources: it comes first
    w.finds[Ed3kCandidates::Step::Ed3kKad] = {ed3kHit(roots[1], kOnePart, 1), ed3kHit(roots[0], kOnePart, 9)};
    w.cand->setSearchGap(1000);   // the next lookup: 2 min otherwise
    QSignalSpy refused(w.cand.get(), &Ed3kCandidates::refused);
    QVERIFY(flushUntil([&] { w.cand->tick(); return !m_done.isEmpty(); }));
    QCOMPARE(refused.count(), 1);
    QCOMPARE(refused.first().at(1).toString(), ed3kHit(roots[0], kOnePart).key());
    QCOMPARE(md4(finished(hash)), md4(data));
}

void tst_Ed3kCandidates::anUploaderNamingAnotherEd2kHashEndsTheCandidate()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kOnePart, 1);
    const auto roots = w.share({{QStringLiteral("other.bin"), payload(kOnePart, 2)}});   // under a hash of its own
    QCOMPARE(roots.size(), std::size_t(1));
    PartFile* pf = addPartFile(data);
    QVERIFY(pf);
    const auto hit = ed3kHit(roots[0], kOnePart);
    w.finds[Ed3kCandidates::Step::Ed3kKad] = {hit};
    QSignalSpy refused(w.cand.get(), &Ed3kCandidates::refused);
    QVERIFY(flushUntil([&] { w.cand->tick(); return !refused.isEmpty(); }));
    QCOMPARE(pf->totalGapSize(), kOnePart);   // before a byte of it came
    QVERIFY(w.cand->isRefused(ed2kOf(data).hash, hit));
}

// a remux, a changed tail: the first parts are the same, the last is not
void tst_Ed3kCandidates::aDifferenceAfterTheProofIsFoundToo()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    QByteArray other = data;
    for (qsizetype i = qsizetype(2 * PARTSIZE + 3 * kBlock); i < other.size(); ++i)
        other[i] = char(~other[i]);
    const auto roots = std::vector{w.serve(other)};
    PartFile* pf = addPartFile(data);
    QVERIFY(pf);
    const QByteArray hash = ed2kOf(data).hash;
    w.finds[Ed3kCandidates::Step::Ed3kKad] = {ed3kHit(roots[0], kThreeParts)};
    QSignalSpy pairs(w.join.get(), &Ed3kEd2kJoin::pairChanged);
    QSignalSpy refused(w.cand.get(), &Ed3kCandidates::refused);
    QVERIFY(flushUntil([&] { w.cand->tick(); return !refused.isEmpty(); }));
    QCOMPARE(pairs.first().at(1).value<Ed3kEd2kJoin::Pair>(), Ed3kEd2kJoin::Pair::Trusted);
    QCOMPARE(w.join->pairOf(hash), Ed3kEd2kJoin::Pair::False);
    // what passed the eD2K hash stays, the rest is missing
    QVERIFY(pf->isPartVerified(0) && pf->isPartVerified(1));
    QCOMPARE(pf->totalGapSizeInPart(2), kThreeParts - 2 * PARTSIZE);
    give(pf, data, 0, kThreeParts);
    QVERIFY(flushUntil([&] { return !m_done.isEmpty(); }));
    QCOMPARE(md4(finished(hash)), md4(data));
}

void tst_Ed3kCandidates::anEd2kPartHeldByOthersIsNotLostToAWrongRoot()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    const auto roots = std::vector{w.serve(payload(kThreeParts, 2))};
    PartFile* pf = addPartFile(data);
    QVERIFY(pf);
    // eD2K has part 0 whole and a bit of part 1
    give(pf, data, 0, PARTSIZE + 2 * kBlock);
    QVERIFY(flushUntil([&] { return pf->isPartVerified(0); }, 10000));
    const QByteArray hash = ed2kOf(data).hash;
    w.cand->setSearchGap(0);   // the timer may have looked before
    w.finds[Ed3kCandidates::Step::Ed3kKad] = {ed3kHit(roots[0], kThreeParts)};
    QSignalSpy refused(w.cand.get(), &Ed3kCandidates::refused);
    QVERIFY(flushUntil([&] { w.cand->tick(); return !refused.isEmpty(); }));
    QVERIFY(pf->isPartVerified(0));
    give(pf, data, 0, kThreeParts);
    QVERIFY(flushUntil([&] { return !m_done.isEmpty(); }));
    QCOMPARE(md4(finished(hash)), md4(data));
}

// -- early ALIAS ---------------------------------------------------------------

void tst_Ed3kCandidates::halfProvenTheAliasGoesOutBeforeTheEnd()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    w.serveUpTo = 38 * kBlock;   // part 0: 47 %
    const auto root = w.serve(data);
    PartFile* pf = addPartFile(data);
    QVERIFY(pf);
    const QByteArray hash = ed2kOf(data).hash;
    // the last part from eD2K: 6 %, checked under the root too
    give(pf, data, 2 * PARTSIZE, kThreeParts);
    QVERIFY(flushUntil([&] { return pf->isPartVerified(2); }, 10000));
    QVERIFY(!w.aliasSeen(hash, kThreeParts, 1000));
    w.cand->setSearchGap(0);   // the timer may have looked before
    w.finds[Ed3kCandidates::Step::Ed3kKad] = {ed3kHit(root, kThreeParts)};
    QVERIFY(flushUntil([&] { w.cand->tick(); return w.join->candidateAliasOut(hash); }));
    QVERIFY(pf->totalGapSize() > 0);
    QVERIFY(w.join->provenBytes(hash) * 2 >= kThreeParts);
    // others find the root by the eD2K hash now
    QCOMPARE(w.aliasSeen(hash, kThreeParts), std::optional(root));
    w.giveRest();
    QVERIFY(flushUntil([&] { return !m_done.isEmpty(); }));
    QCOMPARE(md4(finished(hash)), md4(data));
}

void tst_Ed3kCandidates::withoutAPercentNoAliasGoesOutEarly()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    w.serveUpTo = 38 * kBlock;
    const auto root = w.serve(data);
    PartFile* pf = addPartFile(data);
    QVERIFY(pf);
    w.cand->setLimits(100, 0);
    const QByteArray hash = ed2kOf(data).hash;
    w.finds[Ed3kCandidates::Step::Ed3kKad] = {ed3kHit(root, kThreeParts)};
    QVERIFY(flushUntil([&] { w.cand->tick(); return pf->isPartVerified(0); }));
    for (int i = 0; i < 5; ++i) {
        w.join->sync();
        QTest::qWait(200);
    }
    QVERIFY(!w.join->candidateAliasOut(hash));
    QCOMPARE(w.join->provenBytes(hash), std::uint64_t(0));
    QVERIFY(!w.aliasSeen(hash, kThreeParts, 1000));
}

void tst_Ed3kCandidates::anAliasOfAPairProvenWrongIsTakenBack()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    QByteArray other = data;
    for (qsizetype i = qsizetype(2 * PARTSIZE + 3 * kBlock); i < other.size(); ++i)
        other[i] = char(~other[i]);
    w.serveUpTo = 38 * kBlock;
    w.cand->setLimits(100, 40);   // part 0 is 47 %
    const auto root = w.serve(other);
    PartFile* pf = addPartFile(data);
    QVERIFY(pf);
    const QByteArray hash = ed2kOf(data).hash;
    w.finds[Ed3kCandidates::Step::Ed3kKad] = {ed3kHit(root, kThreeParts)};
    QSignalSpy refused(w.cand.get(), &Ed3kCandidates::refused);
    QVERIFY(flushUntil([&] { w.cand->tick(); return w.join->candidateAliasOut(hash); }));
    // the last part differs
    w.giveRest();
    QVERIFY(flushUntil([&] { w.cand->tick(); return !refused.isEmpty(); }));
    QVERIFY(!w.join->candidateAliasOut(hash));
    // not kept in the engine either
    const auto record = Ed3kShared::ed2kAlias(hash, kThreeParts, root, kName);
    QCOMPARE(w.b.engine()->unpublishAlias(w.b.now(), std::span{&record, 1}).value_or(true), false);
    give(pf, data, 0, kThreeParts);
    QVERIFY(flushUntil([&] { return !m_done.isEmpty(); }));
    QCOMPARE(md4(finished(hash)), md4(data));
}

// the candidate's own bytes are right, a part eD2K peers gave is another one under the root
void tst_Ed3kCandidates::anEd2kPartFailingUnderTheRootEndsTheCandidate()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    QByteArray other = data;
    for (qsizetype i = qsizetype(PARTSIZE + 3 * kBlock); i < qsizetype(2 * PARTSIZE); ++i)
        other[i] = char(~other[i]);
    w.serveUpTo = 38 * kBlock;   // part 0
    const auto root = w.serve(other);
    PartFile* pf = addPartFile(data);
    QVERIFY(pf);
    const QByteArray hash = ed2kOf(data).hash;
    give(pf, data, PARTSIZE, 2 * PARTSIZE);
    QVERIFY(flushUntil([&] { return pf->isPartVerified(1); }, 10000));
    const auto hit = ed3kHit(root, kThreeParts);
    w.cand->setSearchGap(0);   // the timer may have looked before
    w.finds[Ed3kCandidates::Step::Ed3kKad] = {hit};
    QSignalSpy pairs(w.join.get(), &Ed3kEd2kJoin::pairChanged);
    QSignalSpy refused(w.cand.get(), &Ed3kCandidates::refused);
    QVERIFY(flushUntil([&] { w.cand->tick(); return !refused.isEmpty(); }));
    QCOMPARE(pairs.first().at(1).value<Ed3kEd2kJoin::Pair>(), Ed3kEd2kJoin::Pair::Trusted);
    QCOMPARE(w.join->pairOf(hash), Ed3kEd2kJoin::Pair::False);
    QVERIFY(!w.join->candidateAliasOut(hash));
    QVERIFY(w.cand->isRefused(hash, hit));
    QVERIFY(pf->isPartVerified(0) && pf->isPartVerified(1));   // what passed the eD2K hash stays
}

void tst_Ed3kCandidates::anUnprovenRootIsNotSharedOn()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    w.serveUpTo = 32 * kBlock;   // two whole pieces, no whole part
    const auto root = w.serve(data);
    PartFile* pf = addPartFile(data);
    QVERIFY(pf);
    const QByteArray hash = ed2kOf(data).hash;
    w.finds[Ed3kCandidates::Step::Ed3kKad] = {ed3kHit(root, kThreeParts)};
    QVERIFY(flushUntil([&] { w.cand->tick(); return w.join->ed3kBytes(hash) >= 32 * kBlock; }));
    for (int i = 0; i < 3; ++i) {
        w.join->sync();
        QTest::qWait(100);
    }
    QCOMPARE(w.join->pairOf(hash), Ed3kEd2kJoin::Pair::Unknown);
    // was shared under the guessed eD2K hash
    QVERIFY(!w.b.engine()->fileClose(w.b.now(), root));
}

// -- ed3k download, eD2K file --------------------------------------------------

void tst_Ed3kCandidates::aRightEd2kFileFeedsAnEd3kDownload()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    const auto roots = w.share({{QStringLiteral("same.bin"), data}});
    QCOMPARE(roots.size(), std::size_t(1));
    w.downloads->held = true;   // block values, no blocks
    QVERIFY(w.downloads->add(Ed3kDownloadSpec{.root = roots[0], .size = kThreeParts, .name = kName}).has_value());
    w.downloads->addSourceTo(roots[0], sourceOf(w.a));
    QTRY_VERIFY_WITH_TIMEOUT(w.downloads->hasBlockValues(roots[0]), 30000);
    const QByteArray target = bytesOf(roots[0]);
    const Ed2k ed2k = ed2kOf(data);
    const auto hit = ed2kHit(ed2k.hash, kThreeParts);
    w.cand->setSearchGap(0);   // the timer may have looked before
    w.finds[Ed3kCandidates::Step::Ed2kKad] = {hit};
    QSignalSpy added(m_queue.get(), &DownloadQueue::fileAdded);
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), w.cand->current(target).has_value()), 30000);
    // hidden: in no list, no signal, shared nowhere; found by its hash for the sources
    PartFile* hidden = m_queue->fileByID(u8(ed2k.hash));
    QVERIFY(hidden && hidden->isCandidate());
    QVERIFY(m_queue->files().empty());
    QVERIFY(!m_queue->userFileByID(u8(ed2k.hash)));
    QVERIFY(!m_queue->isFileExisting(u8(ed2k.hash)));
    QVERIFY(added.isEmpty());
    QVERIFY(hidden->fileIdentifier().setMD4HashSet(ed2k.parts));
    // unproven: two parts
    int allowed = 0;
    for (uint32 p = 0; p < hidden->partCount(); ++p)
        allowed += hidden->isPartAllowed(p) ? 1 : 0;
    QCOMPARE(allowed, 2);
    QSignalSpy confirmed(w.cand.get(), &Ed3kCandidates::confirmed);
    const uint32 first = hidden->isPartAllowed(0) ? 0 : 1;
    give(hidden, data, first * PARTSIZE, std::min<std::uint64_t>((first + 1) * PARTSIZE, kThreeParts));
    QVERIFY(flushUntil([&] { w.cand->tick(); return !confirmed.isEmpty(); }));
    QVERIFY(w.downloads->info(roots[0])->done > 0);
    // proven: all of it
    w.cand->tick();
    for (uint32 p = 0; p < hidden->partCount(); ++p)
        QVERIFY(hidden->isPartAllowed(p) || hidden->isPartVerified(p));
    QSignalSpy done(w.downloads.get(), &Ed3kDownloads::completed);
    give(hidden, data, 0, kThreeParts);
    QVERIFY(flushUntil([&] { w.cand->tick(); return !done.isEmpty(); }));
    QCOMPARE(md4(readFile(done.first().at(1).toString())), md4(data));
    // the hidden download is gone, never finished on its own
    w.cand->tick();
    QVERIFY(!m_queue->fileByID(u8(ed2k.hash)));
    QVERIFY(m_done.isEmpty());
    QVERIFY(w.hiddenEmpty());
}

void tst_Ed3kCandidates::anEd3kDownloadPublishesTheAliasToo()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    const auto root = w.serve(data);
    w.downloads->held = true;
    QVERIFY(w.downloads->add(Ed3kDownloadSpec{.root = root, .size = kThreeParts, .name = kName}).has_value());
    w.downloads->addSourceTo(root, sourceOf(w.a));
    QTRY_VERIFY_WITH_TIMEOUT(w.downloads->hasBlockValues(root), 30000);
    const Ed2k ed2k = ed2kOf(data);
    w.cand->setSearchGap(0);   // the timer may have looked before
    w.finds[Ed3kCandidates::Step::Ed2kKad] = {ed2kHit(ed2k.hash, kThreeParts)};
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), w.cand->current(bytesOf(root)).has_value()), 30000);
    PartFile* hidden = m_queue->fileByID(u8(ed2k.hash));
    QVERIFY(hidden && hidden->fileIdentifier().setMD4HashSet(ed2k.parts));
    const uint32 first = hidden->isPartAllowed(0) ? 0 : 1;
    QSignalSpy confirmed(w.cand.get(), &Ed3kCandidates::confirmed);
    give(hidden, data, first * PARTSIZE, (first + 1) * PARTSIZE);
    QVERIFY(flushUntil([&] { w.cand->tick(); return !confirmed.isEmpty(); }));
    give(hidden, data, 0, 2 * PARTSIZE);
    QVERIFY(flushUntil([&] { w.cand->tick(); return w.downloads->ed2kAliasOut(root); }));
    QCOMPARE(w.downloads->info(root)->state, Ed3kDownloadInfo::State::Downloading);
    QVERIFY(w.downloads->info(root)->done * 2 >= kThreeParts);
    QCOMPARE(w.aliasSeen(ed2k.hash, kThreeParts), std::optional(root));
    // cancelled: no longer shared, no record kept
    QVERIFY(w.downloads->cancel(root));
    QVERIFY(!w.downloads->ed2kAliasOut(root));
    const auto record = Ed3kShared::ed2kAlias(ed2k.hash, kThreeParts, root, kName);
    QCOMPARE(w.b.engine()->unpublishAlias(w.b.now(), std::span{&record, 1}).value_or(true), false);
}

void tst_Ed3kCandidates::aWrongEd2kFileFailsAtItsFirstBlock()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    const QByteArray other = payload(kThreeParts, 2);
    const auto roots = w.share({{QStringLiteral("same.bin"), data}});
    QCOMPARE(roots.size(), std::size_t(1));
    w.downloads->held = true;
    QVERIFY(w.downloads->add(Ed3kDownloadSpec{.root = roots[0], .size = kThreeParts, .name = kName}).has_value());
    w.downloads->addSourceTo(roots[0], sourceOf(w.a));
    QTRY_VERIFY_WITH_TIMEOUT(w.downloads->hasBlockValues(roots[0]), 30000);
    const QByteArray target = bytesOf(roots[0]);
    const Ed2k ed2k = ed2kOf(other);
    const auto hit = ed2kHit(ed2k.hash, kThreeParts);
    w.cand->setSearchGap(0);   // the timer may have looked before
    w.finds[Ed3kCandidates::Step::Ed2kKad] = {hit};
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), w.cand->current(target).has_value()), 30000);
    PartFile* hidden = m_queue->fileByID(u8(ed2k.hash));
    QVERIFY(hidden);
    QVERIFY(hidden->fileIdentifier().setMD4HashSet(ed2k.parts));
    const uint32 first = hidden->isPartAllowed(0) ? 0 : 1;
    give(hidden, other, first * PARTSIZE, std::min<std::uint64_t>((first + 1) * PARTSIZE, kThreeParts));
    QSignalSpy refused(w.cand.get(), &Ed3kCandidates::refused);
    QVERIFY(flushUntil([&] { w.cand->tick(); return !refused.isEmpty(); }));
    // discarded: the hidden download and its files; nothing of it in the ed3k download
    QVERIFY(!m_queue->fileByID(u8(ed2k.hash)));
    QVERIFY(w.hiddenEmpty());
    QVERIFY(w.cand->isRefused(target, hit));
    QCOMPARE(w.downloads->info(roots[0])->done, std::uint64_t(0));
    QCOMPARE(w.downloads->info(roots[0])->state, Ed3kDownloadInfo::State::Downloading);
    // ed3k goes on
    QSignalSpy done(w.downloads.get(), &Ed3kDownloads::completed);
    w.downloads->release(roots[0]);
    QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), kTimeoutMs);
    QCOMPARE(md4(readFile(done.first().at(1).toString())), md4(data));
}

void tst_Ed3kCandidates::withoutBlockValuesTheRootJudgesTheWholeFile()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    w.cand->setDelays(0, 0);
    const QByteArray data = payload(kOnePart, 1);
    const auto root = rootOfData(data);   // nobody has it on ed3k
    QVERIFY(w.downloads->add(Ed3kDownloadSpec{.root = root, .size = kOnePart, .name = kName}).has_value());
    const Ed2k ed2k = ed2kOf(data);
    w.finds[Ed3kCandidates::Step::Server] = {ed2kHit(ed2k.hash, kOnePart)};
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), w.cand->current(bytesOf(root)).has_value()), 30000);
    PartFile* hidden = m_queue->fileByID(u8(ed2k.hash));
    QVERIFY(hidden);
    QSignalSpy done(w.downloads.get(), &Ed3kDownloads::completed);
    give(hidden, data, 0, kOnePart);
    QVERIFY(flushUntil([&] { w.cand->tick(); return !done.isEmpty(); }));
    QCOMPARE(md4(readFile(done.first().at(1).toString())), md4(data));
}

void tst_Ed3kCandidates::aWrongWholeFileIsDiscarded()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    w.cand->setDelays(0, 0);
    const QByteArray data = payload(kOnePart, 1);
    const QByteArray other = payload(kOnePart, 2);
    const auto root = rootOfData(data);
    QVERIFY(w.downloads->add(Ed3kDownloadSpec{.root = root, .size = kOnePart, .name = kName}).has_value());
    const Ed2k ed2k = ed2kOf(other);
    const auto hit = ed2kHit(ed2k.hash, kOnePart);
    w.finds[Ed3kCandidates::Step::Server] = {hit};
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), w.cand->current(bytesOf(root)).has_value()), 30000);
    PartFile* hidden = m_queue->fileByID(u8(ed2k.hash));
    QVERIFY(hidden);
    QSignalSpy refused(w.cand.get(), &Ed3kCandidates::refused);
    give(hidden, other, 0, kOnePart);
    QVERIFY(flushUntil([&] { w.cand->tick(); return !refused.isEmpty(); }));
    QVERIFY(!m_queue->fileByID(u8(ed2k.hash)));
    QVERIFY(w.hiddenEmpty());
    const auto info = w.downloads->info(root);
    QVERIFY(info);
    QCOMPARE(info->state, Ed3kDownloadInfo::State::Downloading);
    QCOMPARE(info->done, std::uint64_t(0));
}

// -- torrents ------------------------------------------------------------------

void tst_Ed3kCandidates::aRightTorrentFeedsAnEd2kDownload()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    bt::BtSession seeder, leech;
    quint16 port = 0;
    const QByteArray torrent = seed(seeder, data, QStringLiteral("right"), port);
    QVERIFY(!torrent.isEmpty());
    useTorrents(w, leech);
    PartFile* pf = addPartFile(data);
    QVERIFY(pf);
    const QByteArray hash = ed2kOf(data).hash;
    w.finds[Ed3kCandidates::Step::Torrents] = {torrentHit(torrent, QByteArray(16, char(1)), kThreeParts, port)};
    QSignalSpy confirmed(w.cand.get(), &Ed3kCandidates::confirmed);
    QVERIFY(flushUntil([&] { w.cand->tick(); return !m_done.isEmpty(); }));
    QCOMPARE(confirmed.count(), 1);
    QCOMPARE(md4(finished(hash)), md4(data));
    w.cand->tick();
    QVERIFY(leech.torrents().isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(w.hiddenEmpty(), 10000);
    w.cand.reset();
    leech.stop();
    seeder.stop();
}

void tst_Ed3kCandidates::aWrongTorrentIsDiscardedAndTheEd2kFileFinishes()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    bt::BtSession seeder, leech;
    quint16 port = 0;
    const QByteArray torrent = seed(seeder, payload(kThreeParts, 2), QStringLiteral("wrong"), port);
    QVERIFY(!torrent.isEmpty());
    useTorrents(w, leech);
    PartFile* pf = addPartFile(data);
    QVERIFY(pf);
    const QByteArray hash = ed2kOf(data).hash;
    const auto hit = torrentHit(torrent, QByteArray(16, char(2)), kThreeParts, port);
    w.finds[Ed3kCandidates::Step::Torrents] = {hit};
    QSignalSpy refused(w.cand.get(), &Ed3kCandidates::refused);
    QVERIFY(flushUntil([&] { w.cand->tick(); return !refused.isEmpty(); }));
    QVERIFY(w.cand->isRefused(hash, hit));
    QCOMPARE(pf->totalGapSize(), kThreeParts);
    QTRY_VERIFY_WITH_TIMEOUT(w.hiddenEmpty(), 10000);
    give(pf, data, 0, kThreeParts);
    QVERIFY(flushUntil([&] { return !m_done.isEmpty(); }));
    QCOMPARE(md4(finished(hash)), md4(data));
    w.cand.reset();
    leech.stop();
    seeder.stop();
}

// its publisher is gone: the record alone must not keep the candidates away
void tst_Ed3kCandidates::aTorrentFeedsADownloadWhoseAliasHasNoSource()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    const QByteArray hash = ed2kOf(data).hash;
    const auto root = w.serve(data);
    const auto record = Ed3kShared::ed2kAlias(hash, kThreeParts, root, kName);
    w.a.post([record](::ed3k::Engine& e, ::ed3k::Now now) { (void)e.publishAlias(now, std::span{&record, 1}); });
    QCOMPARE(w.aliasSeen(hash, kThreeParts), std::optional(root));
    w.a.stop();
    bt::BtSession seeder, leech;
    quint16 port = 0;
    const QByteArray torrent = seed(seeder, data, QStringLiteral("gone"), port);
    QVERIFY(!torrent.isEmpty());
    useTorrents(w, leech);
    w.join->setSearchGap(500);
    PartFile* pf = addPartFile(data);
    QVERIFY(pf);
    QTRY_VERIFY_WITH_TIMEOUT((w.join->sync(), w.join->rootOf(hash) == std::optional(root)), 30000);
    w.finds[Ed3kCandidates::Step::Torrents] = {torrentHit(torrent, QByteArray(16, char(1)), kThreeParts, port)};
    QVERIFY(flushUntil([&] { w.cand->tick(); return !m_done.isEmpty(); }));
    QCOMPARE(md4(finished(hash)), md4(data));
    using Step = Ed3kCandidates::Step;
    QVERIFY(std::ranges::find(w.asked, Step::Torrents) != w.asked.end());
    w.cand.reset();
    leech.stop();
    seeder.stop();
}

void tst_Ed3kCandidates::aTorrentFeedsAnEd3kDownload()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    const auto roots = w.share({{QStringLiteral("same.bin"), data}});
    QCOMPARE(roots.size(), std::size_t(1));
    bt::BtSession seeder, leech;
    quint16 port = 0;
    const QByteArray wrong = seed(seeder, payload(kThreeParts, 2), QStringLiteral("ed3k-wrong"), port);
    const QByteArray right = seed(seeder, data, QStringLiteral("ed3k-right"), port);
    QVERIFY(!wrong.isEmpty() && !right.isEmpty());
    useTorrents(w, leech);
    w.downloads->held = true;
    QVERIFY(w.downloads->add(Ed3kDownloadSpec{.root = roots[0], .size = kThreeParts, .name = kName}).has_value());
    w.downloads->addSourceTo(roots[0], sourceOf(w.a));
    QTRY_VERIFY_WITH_TIMEOUT(w.downloads->hasBlockValues(roots[0]), 30000);
    auto first = torrentHit(wrong, QByteArray(16, char(3)), kThreeParts, port);
    first.sources = 50;
    const auto second = torrentHit(right, QByteArray(16, char(4)), kThreeParts, port);
    w.cand->setSearchGap(0);   // the timer may have looked before
    w.finds[Ed3kCandidates::Step::Torrents] = {second, first};
    QSignalSpy refused(w.cand.get(), &Ed3kCandidates::refused);
    QSignalSpy done(w.downloads.get(), &Ed3kDownloads::completed);
    QVERIFY(flushUntil([&] { w.cand->tick(); return !done.isEmpty(); }));
    QCOMPARE(refused.count(), 1);
    QCOMPARE(refused.first().at(1).toString(), first.key());
    QCOMPARE(md4(readFile(done.first().at(1).toString())), md4(data));
    w.cand.reset();
    leech.stop();
    seeder.stop();
}

void tst_Ed3kCandidates::aHiddenTorrentShowsNowhere()
{
    const QByteArray data = payload(kOnePart, 1);
    bt::BtSession seeder, leech;
    quint16 port = 0;
    const QByteArray torrent = seed(seeder, data, QStringLiteral("hidden"), port);
    QVERIFY(!torrent.isEmpty());
    const QString dir = m_dir.filePath(QStringLiteral("hidden-leech"));
    leech.start(btSettings(dir));
    QSignalSpy added(&leech, &bt::BtSession::torrentAdded);
    QSignalSpy changed(&leech, &bt::BtSession::torrentChanged);
    QSignalSpy gone(&leech, &bt::BtSession::candidateRemoved);
    const auto r = leech.addCandidate(torrent, dir + QStringLiteral("/c"));
    QCOMPARE(r.outcome, bt::BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(leech.setCandidatePieces(r.id, {0, 1}), 10000);
    QTest::qWait(2500);   // status updates
    QVERIFY(leech.torrents().isEmpty());
    QVERIFY(added.isEmpty() && changed.isEmpty());
    // a private torrent or one the user has is not taken; the user's add takes it over
    QCOMPARE(leech.addCandidate(torrent, dir).outcome, bt::BtAddOutcome::Duplicate);
    QCOMPARE(leech.addTorrentFile(torrent, dir + QStringLiteral("/u")).outcome, bt::BtAddOutcome::Added);
    QCOMPARE(gone.count(), 1);
    QCOMPARE(leech.torrents().size(), qsizetype(1));
    QTRY_VERIFY_WITH_TIMEOUT(!added.isEmpty(), 10000);
    QVERIFY(!leech.isCandidate(r.id));
    leech.stop();
    // no resume data of a candidate: not there at the next start
    bt::BtSession again;
    QCOMPARE(QDir(dir + QStringLiteral("/BT")).exists(), true);
    QCOMPARE(bt::BtSession::savedTorrents(dir + QStringLiteral("/BT"), dir).size(), qsizetype(1));   // the user's
    seeder.stop();
}

// the resume data a revive asks for is not written, whether stopped or removed first
void tst_Ed3kCandidates::aTorrentWithoutTrackersGetsTheRowsOrPublicOnes()
{
    // report 87: a Meta API .torrent has no announce list, DHT had no nodes: no peer ever
    const QByteArray data = payload(kOnePart, 3);
    const QString dir = m_dir.filePath(QStringLiteral("trackers-leech"));
    const QString def = QStringLiteral("udp://127.0.0.1:9/announce");
    const QString row = QStringLiteral("http://127.0.0.1:7/announce");
    bt::BtSettings settings = btSettings(dir);
    settings.defaultTrackers = {def};
    bt::BtSession leech;
    leech.start(settings);
    const auto urls = [&leech](const QString& id) {
        QStringList out;
        for (const bt::BtTrackerRow& t : leech.trackers(id))
            out << t.url;
        out.sort();
        return out;
    };
    const QString rowMagnet = QStringLiteral("magnet:?xt=urn:btih:%1&tr=%2").arg(QStringLiteral("ab").repeated(20), QStringLiteral("http%3A%2F%2F127.0.0.1%3A7%2Fannounce"));
    // the row's magnet names a tracker: that one and the default list
    const QByteArray withRow = unseeded(data, QStringLiteral("row"));
    QVERIFY(!withRow.isEmpty());
    const auto a = leech.addCandidate(withRow, dir + QStringLiteral("/a"), rowMagnet);
    QCOMPARE(a.outcome, bt::BtAddOutcome::Added);
    QTRY_COMPARE_WITH_TIMEOUT(urls(a.id), (QStringList{row, def}), 10000);
    // none at all: the default list (was: none for candidates)
    const QByteArray bare = unseeded(payload(kOnePart, 4), QStringLiteral("bare"));
    const auto b = leech.addCandidate(bare, dir + QStringLiteral("/b"));
    QCOMPARE(b.outcome, bt::BtAddOutcome::Added);
    QTRY_COMPARE_WITH_TIMEOUT(urls(b.id), QStringList{def}, 10000);
    // a bare magnet is no private torrent's (no DHT there): the default list at once
    const QString hash = QString::fromLatin1(QByteArray(20, '\x5a').toHex());
    const auto c = leech.addCandidate(QStringLiteral("magnet:?xt=urn:btih:%1").arg(hash).toUtf8(), dir + QStringLiteral("/c"));
    QCOMPARE(c.outcome, bt::BtAddOutcome::Added);
    QTRY_COMPARE_WITH_TIMEOUT(urls(c.id), QStringList{def}, 10000);
    // a magnet with its own tracker may be private: the default list waits for its metadata
    const auto e = leech.addCandidate(rowMagnet.toUtf8(), dir + QStringLiteral("/e"));
    QCOMPARE(e.outcome, bt::BtAddOutcome::Added);
    QTRY_COMPARE_WITH_TIMEOUT(urls(e.id), QStringList{row}, 10000);
    QTest::qWait(500);
    QCOMPARE(urls(e.id), QStringList{row});
    // an I2P magnet: never announced in the clear, also while the session mixes
    const QString i2p = QStringLiteral("http://tracker.i2p/announce");
    const auto f = leech.addCandidate(QStringLiteral("magnet:?xt=urn:btih:%1&tr=http%3A%2F%2Ftracker.i2p%2Fannounce")
                                          .arg(QStringLiteral("cd").repeated(20)).toUtf8(), dir + QStringLiteral("/f"));
    QCOMPARE(f.outcome, bt::BtAddOutcome::Added);
    QTRY_COMPARE_WITH_TIMEOUT(urls(f.id), QStringList{i2p}, 10000);
    leech.stop();
}

void tst_Ed3kCandidates::aRevivedCandidateIsNotKept()
{
    const QByteArray data = payload(kOnePart, 1);
    bt::BtSession seeder;
    quint16 port = 0;
    const QByteArray torrent = seed(seeder, data, QStringLiteral("revived"), port);
    QVERIFY(!torrent.isEmpty());
    for (const bool removedFirst : {false, true}) {
        const QString dir = m_dir.filePath(QStringLiteral("revived-leech-%1").arg(int(removedFirst)));
        bt::BtSession leech;
        leech.start(btSettings(dir));
        const auto r = leech.addCandidate(torrent, dir + QStringLiteral("/c"));
        QCOMPARE(r.outcome, bt::BtAddOutcome::Added);
        QTRY_VERIFY_WITH_TIMEOUT(leech.setCandidatePieces(r.id, {}), 10000);
        QTest::qWait(3000);   // nothing wanted: finished, and seen as such
        QVERIFY(leech.setCandidatePieces(r.id, {-1, 0, 1, 1 << 20}));   // out of range is ignored
        if (removedFirst)
            QVERIFY(leech.remove(r.id, true));
        leech.stop();
        QVERIFY(QDir(dir + QStringLiteral("/BT/resume")).entryList(QDir::Files).isEmpty());
    }
    // a user's torrent still being added at the stop is kept
    const QString dir = m_dir.filePath(QStringLiteral("revived-user"));
    bt::BtSession user;
    user.start(btSettings(dir));
    QCOMPARE(user.addTorrentFile(torrent, dir + QStringLiteral("/u")).outcome, bt::BtAddOutcome::Added);
    user.stop();
    QCOMPARE(bt::BtSession::savedTorrents(dir + QStringLiteral("/BT"), dir).size(), qsizetype(1));
    seeder.stop();
}

// a crash of an earlier version: the feed asked the destroyed session
void tst_Ed3kCandidates::aFeedOutlivesItsTorrentSession()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    bt::BtSession seeder;
    quint16 port = 0;
    const QByteArray data = payload(kThreeParts, 1);
    const QByteArray torrent = seed(seeder, payload(kThreeParts, 2), QStringLiteral("outlive"), port);
    QVERIFY(!torrent.isEmpty());
    auto leech = std::make_unique<bt::BtSession>();
    useTorrents(w, *leech);
    QVERIFY(addPartFile(data));
    const QByteArray hash = ed2kOf(data).hash;
    w.finds[Ed3kCandidates::Step::Torrents] = {torrentHit(torrent, QByteArray(16, char(5)), kThreeParts, port)};
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), w.cand->current(hash).has_value()), 30000);
    leech.reset();
    w.cand->tick();   // notices it
    QVERIFY(!w.cand->current(hash));
    w.cand.reset();
    seeder.stop();
}

// -- a torrent as the download (#300) --------------------------------------------

void tst_Ed3kCandidates::anEd2kFileFeedsATorrent()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    bt::BtSession leech;
    leech.start(btSettings(m_dir.filePath(QStringLiteral("feeds-torrent"))));
    const QString id = addUserTorrent(leech, unseeded(data, QStringLiteral("feeds")));
    QVERIFY(!id.isEmpty());
    w.cand->setTorrents(&leech);
    const Ed2k ed2k = ed2kOf(data);
    w.finds[Ed3kCandidates::Step::Memory] = {ed2kHit(ed2k.hash, kThreeParts)};
    const QByteArray target = Ed3kCandidates::torrentTarget(id, movieIndex(leech, id));
    QSignalSpy confirmed(w.cand.get(), &Ed3kCandidates::confirmed);
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), w.cand->current(target).has_value()), 30000);
    PartFile* hidden = m_queue->fileByID(u8(ed2k.hash));
    QVERIFY(hidden && hidden->isCandidate());
    QVERIFY(hidden->fileIdentifier().setMD4HashSet(ed2k.parts));
    // unproven: the parts of two pieces
    int allowed = 0;
    uint32 first = hidden->partCount();
    for (uint32 p = 0; p < hidden->partCount(); ++p)
        if (hidden->isPartAllowed(p)) {
            ++allowed;
            first = std::min(first, p);
        }
    QVERIFY(allowed >= 1 && allowed <= 2);
    give(hidden, data, std::uint64_t(first) * PARTSIZE, std::min<std::uint64_t>((std::uint64_t(first) + std::uint64_t(allowed)) * PARTSIZE, kThreeParts));
    QVERIFY(flushUntil([&] { w.cand->tick(); return !confirmed.isEmpty(); }));
    QCOMPARE(confirmed.first().at(0).toByteArray(), target);
    // proven: every piece wholly inside the file, judged by libtorrent
    give(hidden, data, 0, kThreeParts);
    const auto layout = leech.layout(id);
    QVERIFY(layout);
    const auto& file = layout->files[movieIndex(leech, id)];
    const qint64 L = layout->pieceLength;
    const qint64 end = file.offset + file.size;
    const int firstWhole = int((file.offset + L - 1) / L);
    const int last = end == layout->total ? layout->pieces - 1 : int(end / L) - 1;
    QVERIFY(flushUntil([&] {
        w.cand->tick();
        const QBitArray have = leech.havePieces(id);
        for (int p = firstWhole; p <= last; ++p)
            if (p >= have.size() || !have.testBit(p))
                return false;
        return true;
    }));
    // the piece shared with the readme needs BitTorrent peers
    QVERIFY(firstWhole == 0 || !leech.havePieces(id).testBit(firstWhole - 1));
    QVERIFY(last == layout->pieces - 1 || !leech.havePieces(id).testBit(last + 1));
    QVERIFY(w.cand->bytesOf(target) > 0);
    QVERIFY(m_done.isEmpty());   // the hidden eD2K download never finishes on its own
    w.cand.reset();
    leech.stop();
}

void tst_Ed3kCandidates::aWrongEd2kFileFailsATorrentPiece()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    const QByteArray other = payload(kThreeParts, 2);
    bt::BtSession leech;
    leech.start(btSettings(m_dir.filePath(QStringLiteral("wrong-torrent"))));
    const QString id = addUserTorrent(leech, unseeded(data, QStringLiteral("wrong")));
    QVERIFY(!id.isEmpty());
    w.cand->setTorrents(&leech);
    const Ed2k ed2k = ed2kOf(other);
    const auto hit = ed2kHit(ed2k.hash, kThreeParts);
    w.finds[Ed3kCandidates::Step::Memory] = {hit};
    const QByteArray target = Ed3kCandidates::torrentTarget(id, movieIndex(leech, id));
    QSignalSpy refused(w.cand.get(), &Ed3kCandidates::refused);
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), w.cand->current(target).has_value()), 30000);
    PartFile* hidden = m_queue->fileByID(u8(ed2k.hash));
    QVERIFY(hidden && hidden->isCandidate());
    QVERIFY(hidden->fileIdentifier().setMD4HashSet(ed2k.parts));
    give(hidden, other, 0, kThreeParts);   // passes its own MD4s
    QVERIFY(flushUntil([&] { w.cand->tick(); return !refused.isEmpty(); }));
    QVERIFY(w.cand->isRefused(target, hit));
    QVERIFY(!w.cand->current(target));
    QCOMPARE(leech.havePieces(id).count(true), 0);
    w.cand->tick();
    QVERIFY(!m_queue->fileByID(u8(ed2k.hash)));
    QTRY_VERIFY_WITH_TIMEOUT(w.hiddenEmpty(), 10000);
    w.cand.reset();
    leech.stop();
}

void tst_Ed3kCandidates::openResultsAtOnceNetworksAfterTheWarmUp()
{
    using Step = Ed3kCandidates::Step;
    World w;
    QVERIFY(w.up(m_queue.get()));
    w.cand->setDelays(60'000, 60'000);
    const QByteArray data = payload(kThreeParts, 1);
    bt::BtSession leech;
    leech.start(btSettings(m_dir.filePath(QStringLiteral("warmup-torrent"))));
    const QString id = addUserTorrent(leech, unseeded(data, QStringLiteral("warmup")));
    QVERIFY(!id.isEmpty());
    // the torrent's set search first
    bool setSearching = true;
    w.cand->setTorrents(&leech, {}, [&](const QString&) { return setSearching; });
    w.finds[Step::Torrents] = {};
    QTest::qWait(300);
    w.cand->tick();
    QVERIFY(w.asked.empty());
    setSearching = false;
    // the open results at once, a torrent's file asks eD2K Kad, never ed3k Kad
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), !w.asked.empty()), 10000);
    QCOMPARE(w.asked, std::vector<Step>{Step::Memory});
    QTest::qWait(300);
    w.cand->tick();
    QCOMPARE(w.asked, std::vector<Step>{Step::Memory});
    w.cand->setDelays(0, 60'000);
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), w.asked.size() >= 5), 10000);
    QCOMPARE(w.asked, (std::vector<Step>{Step::Memory, Step::Ed2kKad, Step::Torrents, Step::Global, Step::Server}));
    // the next lookup after the ladder's first step, not at once
    QTest::qWait(300);
    w.cand->tick();
    QCOMPARE(w.asked.size(), std::size_t(5));
    w.cand.reset();
    leech.stop();
}

// -- the rest --------------------------------------------------------------------

void tst_Ed3kCandidates::anEd2kPartNextToACandidateBlockProvesNothing()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    PartFile* pf = addPartFile(data);
    QVERIFY(pf);
    const QByteArray hash = ed2kOf(data).hash;
    // the block over the border of parts 1 and 2; unproven it may fill only 0 and 1
    const std::uint64_t border = 2 * PARTSIZE;
    const std::uint64_t block = border - border % kBlock;
    w.cand->setOpenFeed([&](const CandidateHit&, const Ed3kCandidates::Query&, const QString& dir) {
        return std::make_unique<FakeFeed>(dir, payload(kThreeParts, 2), std::vector<CandidateRange>{{block, block + kBlock}});
    });
    CandidateHit hit = ed3kHit({}, kThreeParts);
    hit.kind = CandidateHit::Kind::Torrent;
    hit.id = QByteArray(16, char(7));
    hit.fetch = [](const auto&) {};
    w.finds[Ed3kCandidates::Step::Torrents] = {hit};
    QSignalSpy confirmed(w.cand.get(), &Ed3kCandidates::confirmed);
    QVERIFY(flushUntil([&] { w.cand->tick(); return w.cand->bytesOf(hash) > 0; }));
    QCOMPARE(w.cand->bytesOf(hash), border - block);
    QVERIFY(pf->totalGapSizeInPart(2) == kThreeParts - border);
    give(pf, data, border, kThreeParts);
    QVERIFY(flushUntil([&] { return pf->isPartVerified(2); }));
    QTest::qWait(200);
    QCOMPARE(confirmed.count(), 0);
    QVERIFY(!w.cand->isConfirmed(hash));
    QVERIFY(w.cand->current(hash));
    // given up: its bytes go, those of part 2 stay
    w.cand->setEnabled(false);
    QCOMPARE(pf->totalGapSize(), border);
    QVERIFY(pf->isPartVerified(2));
}

void tst_Ed3kCandidates::anEd2kPartNextToAnEd3kBlockProvesNothing()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    const std::uint64_t border = 2 * PARTSIZE;
    const std::uint64_t block = border - border % kBlock;
    w.serveFrom = block;   // of parts 0 and 1 only the block over the border to part 2
    const auto root = w.serve(payload(kThreeParts, 2));
    PartFile* pf = addPartFile(data);
    QVERIFY(pf);
    const QByteArray hash = ed2kOf(data).hash;
    // part 1 closest to done: asked first. Its start is in a block of part 0's, so it stays open
    give(pf, data, 38 * kBlock, block);
    w.cand->setSearchGap(0);
    w.finds[Ed3kCandidates::Step::Ed3kKad] = {ed3kHit(root, kThreeParts)};
    QVERIFY(flushUntil([&] { w.cand->tick(); return w.join->ed3kBytes(hash) > 0; }));
    QCOMPARE(w.join->ed3kBytes(hash), border - block);
    give(pf, data, border, kThreeParts);
    QVERIFY(flushUntil([&] { return pf->isPartVerified(2); }));
    QTest::qWait(200);
    QVERIFY(w.join->pairOf(hash) == Ed3kEd2kJoin::Pair::Unknown);
    QVERIFY(!w.cand->isConfirmed(hash));
    // its own parts judge it
    QSignalSpy refused(w.cand.get(), &Ed3kCandidates::refused);
    w.giveRest();
    QVERIFY(flushUntil([&] { return !refused.isEmpty(); }));
    QVERIFY(pf->isPartVerified(2));
}

void tst_Ed3kCandidates::aHeldFileOfACandidateGoesLater()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kOnePart, 1);
    QVERIFY(addPartFile(data));
    const QByteArray hash = ed2kOf(data).hash;
    QString dir;
    w.cand->setOpenFeed([&](const CandidateHit&, const Ed3kCandidates::Query&, const QString& d) {
        dir = d;
        return std::make_unique<FakeFeed>(d, payload(kOnePart, 2), std::vector<CandidateRange>{});
    });
    CandidateHit hit = ed3kHit({}, kOnePart);
    hit.kind = CandidateHit::Kind::Torrent;
    hit.id = QByteArray(16, char(8));
    hit.fetch = [](const auto&) {};
    w.finds[Ed3kCandidates::Step::Torrents] = {hit};
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), w.cand->current(hash).has_value()), 30000);
    QVERIFY(QFileInfo::exists(dir));
    QFile reader(QDir(dir).filePath(QStringLiteral("f.bin")));   // Windows: no shared delete
    QVERIFY(reader.open(QIODevice::ReadOnly));
    w.cand->setEnabled(false);
    QTest::qWait(200);
    reader.close();
    QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(dir), 15000);
}

void tst_Ed3kCandidates::aRefusedCandidateStaysRefusedAfterARestart()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kOnePart, 1);
    const auto roots = std::vector{w.serve(payload(kOnePart, 2))};
    QVERIFY(addPartFile(data));
    const QByteArray hash = ed2kOf(data).hash;
    const auto hit = ed3kHit(roots[0], kOnePart);
    w.finds[Ed3kCandidates::Step::Memory] = {hit};
    QSignalSpy refused(w.cand.get(), &Ed3kCandidates::refused);
    QVERIFY(flushUntil([&] { w.cand->tick(); return !refused.isEmpty(); }));
    w.cand.reset();
    QTest::qWait(500);   // the state is written on a worker
    w.makeCandidates(m_queue.get());
    w.cand->setSearchGap(0);
    QVERIFY(w.cand->isRefused(hash, hit));
    w.asked.clear();
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), !w.asked.empty()), 30000);
    w.cand->tick();
    QVERIFY(!w.cand->current(hash));
}

void tst_Ed3kCandidates::theUserMayAddTheCandidateItself()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    w.cand->setDelays(0, 0);
    const QByteArray data = payload(kOnePart, 1);
    const auto root = rootOfData(payload(kOnePart, 9));
    QVERIFY(w.downloads->add(Ed3kDownloadSpec{.root = root, .size = kOnePart, .name = kName}).has_value());
    const QByteArray hash = ed2kOf(data).hash;
    w.finds[Ed3kCandidates::Step::Memory] = {ed2kHit(hash, kOnePart)};
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), m_queue->fileByID(u8(hash)) != nullptr), 30000);
    QSignalSpy added(m_queue.get(), &DownloadQueue::fileAdded);
    const QString link = QStringLiteral("ed2k://|file|mine.bin|%1|%2|/").arg(kOnePart).arg(QString::fromLatin1(hash.toHex()));
    QVERIFY(m_queue->addDownloadFromED2KLink(link, {}));
    QCOMPARE(added.count(), 1);
    PartFile* mine = m_queue->userFileByID(u8(hash));
    QVERIFY(mine && !mine->isCandidate());
    QCOMPARE(m_queue->files().size(), std::size_t(1));
    w.cand->tick();
    QVERIFY(!w.cand->current(bytesOf(root)));
    QCOMPARE(m_queue->userFileByID(u8(hash)), mine);   // not touched
}

void tst_Ed3kCandidates::switchedOffNothingIsLeft()
{
    World w;
    QVERIFY(w.up(m_queue.get()));
    w.cand->setDelays(0, 0);
    const auto root = rootOfData(payload(kOnePart, 9));
    QVERIFY(w.downloads->add(Ed3kDownloadSpec{.root = root, .size = kOnePart, .name = kName}).has_value());
    const QByteArray hash = ed2kOf(payload(kOnePart, 1)).hash;
    w.finds[Ed3kCandidates::Step::Memory] = {ed2kHit(hash, kOnePart)};
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), m_queue->fileByID(u8(hash)) != nullptr), 30000);
    w.cand->setEnabled(false);
    QVERIFY(!m_queue->fileByID(u8(hash)));
    QVERIFY(w.hiddenEmpty());
    w.asked.clear();
    w.cand->setSearchGap(0);
    QTest::qWait(3000);
    QVERIFY(w.asked.empty());
    QCOMPARE(w.downloads->info(root)->state, Ed3kDownloadInfo::State::Downloading);
}

// #320: a row of another network the same search found costs nothing: taken with enough sources
void tst_Ed3kCandidates::openResultsComeAlsoWithEnoughSources()
{
    using Step = Ed3kCandidates::Step;
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    const auto root = w.serve(data);
    w.cand->setEnabled(false);   // its job starts with the source there
    w.downloads->held = true;
    QVERIFY(w.downloads->add(Ed3kDownloadSpec{.root = root, .size = kThreeParts, .name = kName}).has_value());
    w.downloads->addSourceTo(root, sourceOf(w.a));
    QTRY_VERIFY_WITH_TIMEOUT(w.downloads->info(root)->sources >= 1, 30000);
    w.cand->setLimits(1, 50);
    const QByteArray hash = ed2kOf(data).hash;
    w.finds[Step::Memory] = {ed2kHit(hash, kThreeParts)};
    w.asked.clear();
    w.cand->setEnabled(true);
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), m_queue->fileByID(u8(hash)) != nullptr), 30000);
    QVERIFY(w.cand->current(bytesOf(root)).has_value());
    // the networks not asked: enough sources
    QVERIFY(std::ranges::all_of(w.asked, [](Step s) { return s == Step::Memory; }));
}

// #320: one candidate per network; was: another only beside a proven one, now beside one under
// test too (each one's units its own)
void tst_Ed3kCandidates::aCandidateGetsOneOfAnotherNetworkBeside()
{
    using Step = Ed3kCandidates::Step;
    World w;
    QVERIFY(w.up(m_queue.get()));
    const QByteArray data = payload(kThreeParts, 1);
    const auto roots = w.share({{QStringLiteral("same.bin"), data}});
    QCOMPARE(roots.size(), std::size_t(1));
    w.downloads->held = true;   // block values, no blocks
    QVERIFY(w.downloads->add(Ed3kDownloadSpec{.root = roots[0], .size = kThreeParts, .name = kName}).has_value());
    w.downloads->addSourceTo(roots[0], sourceOf(w.a));
    QTRY_VERIFY_WITH_TIMEOUT(w.downloads->hasBlockValues(roots[0]), 30000);
    const QByteArray target = bytesOf(roots[0]);
    const Ed2k ed2k = ed2kOf(data);
    // eD2K: a real hidden download; the torrent: the whole file at hand
    DownloadQueue* queue = m_queue.get();
    w.cand->setOpenFeed([queue, data](const CandidateHit& hit, const Ed3kCandidates::Query& q,
                                      const QString& dir) -> std::unique_ptr<Ed3kCandidateFeed> {
        if (hit.kind == CandidateHit::Kind::Ed2k)
            return std::make_unique<Ed2kCandidateFeed>(*queue, hit.id, q.size, hit.name, dir);
        return std::make_unique<FakeFeed>(dir, data, std::vector<CandidateRange>{{0, std::uint64_t(data.size())}});
    });
    CandidateHit torrent = ed3kHit({}, kThreeParts);
    torrent.kind = CandidateHit::Kind::Torrent;
    torrent.id = QByteArray(16, char(7));
    torrent.fetch = [](const auto&) {};
    w.cand->setSearchGap(0);   // the timer may have looked before
    w.finds[Step::Ed2kKad] = {ed2kHit(ed2k.hash, kThreeParts)};
    w.finds[Step::Torrents] = {torrent};
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), w.cand->current(target).has_value()), 30000);
    QCOMPARE(w.cand->candidatesOf(target).front().kind, CandidateHit::Kind::Ed2k);
    QSignalSpy confirmed(w.cand.get(), &Ed3kCandidates::confirmed);
    // the eD2K one under test: the torrent beside it all the same
    QVERIFY(flushUntil([&] { w.cand->tick(); return w.cand->candidatesOf(target).size() == 2; }));
    QVERIFY(std::ranges::any_of(w.cand->candidatesOf(target), [](const CandidateInfo& i) { return i.kind == CandidateHit::Kind::Torrent; }));
    PartFile* hidden = m_queue->fileByID(u8(ed2k.hash));
    QVERIFY(hidden && hidden->fileIdentifier().setMD4HashSet(ed2k.parts));
    uint32 first = 0;
    while (first + 1 < hidden->partCount() && !hidden->isPartAllowed(first))
        ++first;
    give(hidden, data, first * PARTSIZE, (first + 1) * PARTSIZE);
    QVERIFY(flushUntil([&] { w.cand->tick(); return std::ranges::any_of(w.cand->candidatesOf(target), [](const CandidateInfo& i) {
        return i.kind == CandidateHit::Kind::Ed2k && i.proven;
    }); }));
    QSignalSpy done(w.downloads.get(), &Ed3kDownloads::completed);
    QVERIFY(flushUntil([&] { w.cand->tick(); return !done.isEmpty(); }));
    QCOMPARE(md4(readFile(done.first().at(1).toString())), md4(data));
    QCOMPARE(confirmed.count(), 2);
    // the hidden downloads gone with the job
    w.cand->tick();
    QVERIFY(w.hiddenEmpty());
}

// 6000 downloads: each list row walked every download for its candidates, the core stalled
// for seconds at each refresh of Transfers
void tst_Ed3kCandidates::thousandsOfDownloadsAreLookedUpNotWalked()
{
    using Step = Ed3kCandidates::Step;
    constexpr int kDownloads = 6000;
    World w;
    QVERIFY(w.up(m_queue.get()));
    w.cand->setEnabled(false);
    std::vector<QByteArray> targets;
    for (int i = 0; i < kDownloads; ++i) {
        const QByteArray hash = QCryptographicHash::hash(QByteArray::number(i), QCryptographicHash::Md5);
        auto* file = new PartFile;   // no part file on disk: only listed
        file->setFileName(kName);
        file->setFileSize(EMFileSize(uint64(kThreeParts)));
        file->setFileHash(u8(hash));
        m_queue->addDownload(file, /*paused=*/false);
        targets.push_back(hash);
    }
    CandidateHit torrent = ed3kHit({}, kThreeParts);
    torrent.kind = CandidateHit::Kind::Torrent;
    torrent.id = QByteArray(16, char(7));
    torrent.fetch = [](const auto&) {};
    w.finds[Step::Memory] = {torrent};
    w.cand->setOpenFeed([](const CandidateHit&, const Ed3kCandidates::Query&, const QString& dir) -> std::unique_ptr<Ed3kCandidateFeed> {
        return std::make_unique<FakeFeed>(dir, QByteArray("x"), std::vector<CandidateRange>{});
    });
    w.cand->setEnabled(true);
    const auto withCandidate = [&] {
        std::map<QByteArray, int> all;
        w.cand->forEachCandidate([&all](const QByteArray& t, const QString&, const CandidateInfo&) { ++all[t]; });
        return all;
    };
    QElapsedTimer clock;
    clock.start();
    w.cand->tick();
    const qint64 tickMs = clock.elapsed();
    QTRY_VERIFY_WITH_TIMEOUT((w.cand->tick(), !withCandidate().empty()), 60000);

    // a list: every row asks for its own
    const auto all = withCandidate();
    std::map<QByteArray, int> looked;
    clock.start();
    for (const QByteArray& t : targets)
        w.cand->forCandidatesOf(t, [&](const QByteArray& of, const QString&, const CandidateInfo&) { ++looked[of]; });
    const qint64 listMs = clock.elapsed();
    QCOMPARE(looked, all);
    qInfo("%d downloads: tick %lld ms, candidates of all rows %lld ms", kDownloads, tickMs, listMs);
    QVERIFY2(listMs < 500, qPrintable(QString::number(listMs)));
    w.cand->setEnabled(false);
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

PartFile* tst_Ed3kCandidates::addPartFile(const QByteArray& data, const QString& name)
{
    const Ed2k ed2k = ed2kOf(data);
    auto file = std::make_unique<PartFile>();
    const QString temp = m_dir.filePath(QStringLiteral("temp"));
    file->setFileName(name);
    file->setFileSize(EMFileSize(uint64(data.size())));
    file->setTmpPath(temp);
    file->setFileHash(u8(ed2k.hash));
    if ((ed2k.parts.size() > 1 && !file->fileIdentifier().setMD4HashSet(ed2k.parts)) || !file->createPartFile(temp))
        return nullptr;
    PartFile* raw = file.release();
    m_queue->addDownload(raw);
    return raw;
}

void tst_Ed3kCandidates::give(PartFile* pf, const QByteArray& data, std::uint64_t from, std::uint64_t to)
{
    const std::vector<Gap> gaps(pf->gapList().begin(), pf->gapList().end());
    for (const Gap& g : gaps)
        for (std::uint64_t s = std::max<std::uint64_t>(g.start, from); s <= g.end && s < to;) {
            const std::uint64_t e = std::min({std::uint64_t(g.end), to - 1, s - s % PARTSIZE + PARTSIZE - 1, s + kBlock - 1});
            pf->writeToBuffer(e - s + 1, u8(data) + s, s, e, nullptr, Address{});
            s = e + 1;
        }
    pf->flushBuffer();
}

bool tst_Ed3kCandidates::flushUntil(const std::function<bool()>& done, int ms)
{
    return QTest::qWaitFor(
        [&] {
            const std::vector<PartFile*> all = m_queue->items();   // hidden ones too
            for (PartFile* f : all)
                if (f && m_queue->contains(f))
                    f->flushBuffer();
            return done();
        },
        ms);
}

QByteArray tst_Ed3kCandidates::finished(const QByteArray& hash)
{
    for (const auto& [h, path] : m_done)
        if (h == hash)
            return readFile(path);
    return {};
}

QByteArray tst_Ed3kCandidates::seed(bt::BtSession& seeder, const QByteArray& data, const QString& tag, quint16& port)
{
    // inside a folder with another file: a member, not at the start of a piece
    const QString dir = m_dir.filePath(QStringLiteral("seed-%1-%2").arg(tag).arg(++m_serial));
    const QString set = dir + QStringLiteral("/Release.%1").arg(tag);
    if (!QDir().mkpath(set) || !writeFile(set + QStringLiteral("/a readme.txt"), QByteArray(12345, 'x'))
        || !writeFile(set + QStringLiteral("/some.long.movie.2026.bin"), data))
        return {};
    lt::create_torrent t(lt::list_files(set.toStdString()), 64 * 1024, lt::create_torrent::v1_only);
    lt::set_piece_hashes(t, dir.toStdString());
    const std::vector<char> buf = t.generate_buf();
    const QByteArray torrent(buf.data(), qsizetype(buf.size()));
    if (!seeder.isRunning())
        seeder.start(btSettings(dir));
    const auto r = seeder.addTorrentFile(torrent, dir);
    if (r.outcome != bt::BtAddOutcome::Added
        || !QTest::qWaitFor([&] {
               const auto row = seeder.torrent(r.id);
               return row && row->state == bt::BtState::Seeding && seeder.status().listenPort > 0;
           }, 30000))
        return {};
    port = quint16(seeder.status().listenPort);
    return torrent;
}

void tst_Ed3kCandidates::useTorrents(World& w, bt::BtSession& leech)
{
    leech.start(btSettings(m_dir.filePath(QStringLiteral("leech-%1").arg(++m_serial))));
    w.cand->setOpenFeed([&leech](const CandidateHit& hit, const Ed3kCandidates::Query& q, const QString& dir) -> std::unique_ptr<Ed3kCandidateFeed> {
        if (hit.kind != CandidateHit::Kind::Torrent)
            return nullptr;
        return std::make_unique<BtCandidateFeed>(leech, hit.fetch, q.size, q.name, dir);
    });
}

CandidateHit tst_Ed3kCandidates::torrentHit(const QByteArray& torrent, const QByteArray& hash, std::uint64_t size, quint16 port)
{
    CandidateHit h;
    h.kind = CandidateHit::Kind::Torrent;
    h.id = hash;
    h.name = QStringLiteral("some.long.movie.2026.bin");
    h.size = size;
    h.sources = 3;
    // a magnet: the metadata comes from the seeder too
    const auto ti = lt::load_torrent_buffer(lt::span<char const>(torrent.constData(), torrent.size())).ti;
    const auto v1 = ti->info_hashes().v1;
    h.magnet = QStringLiteral("magnet:?xt=urn:btih:%1&x.pe=127.0.0.1:%2")
                   .arg(QString::fromLatin1(QByteArray(v1.data(), v1.size()).toHex())).arg(port);
    h.fetch = [magnet = h.magnet.toUtf8()](const auto& done) { done(magnet); };
    return h;
}

QByteArray tst_Ed3kCandidates::unseeded(const QByteArray& data, const QString& tag)
{
    const QString dir = m_dir.filePath(QStringLiteral("unseeded-%1-%2").arg(tag).arg(++m_serial));
    const QString set = dir + QStringLiteral("/Release.%1").arg(tag);
    if (!QDir().mkpath(set) || !writeFile(set + QStringLiteral("/a readme.txt"), QByteArray(12345, 'x'))
        || !writeFile(set + QStringLiteral("/some.long.movie.2026.bin"), data))
        return {};
    lt::create_torrent t(lt::list_files(set.toStdString()), 256 * 1024, lt::create_torrent::v1_only);
    lt::set_piece_hashes(t, dir.toStdString());
    const std::vector<char> buf = t.generate_buf();
    return QByteArray(buf.data(), qsizetype(buf.size()));
}

int tst_Ed3kCandidates::movieIndex(const bt::BtSession& bt, const QString& id)
{
    const auto layout = bt.layout(id);
    for (int i = 0; layout && i < layout->files.size(); ++i)
        if (layout->files[i].path.endsWith(QStringLiteral("some.long.movie.2026.bin")))
            return i;
    return -1;
}

QString tst_Ed3kCandidates::addUserTorrent(bt::BtSession& bt, const QByteArray& torrent)
{
    if (torrent.isEmpty())
        return {};
    const QString save = m_dir.filePath(QStringLiteral("user-%1").arg(++m_serial));
    QDir().mkpath(save);
    const auto r = bt.addTorrentFile(torrent, save);
    if (r.outcome != bt::BtAddOutcome::Added)
        return {};
    if (!QTest::qWaitFor([&] {
            const auto row = bt.torrent(r.id);
            return row && row->state == bt::BtState::Downloading && bt.filesChecked(r.id) && bt.layout(r.id).has_value();
        }, 30000))
        return {};
    return r.id;
}

QTEST_MAIN(tst_Ed3kCandidates)
#include "tst_Ed3kCandidates.moc"
