/// @file tst_Ed3kProxyBuyer.cpp
/// @brief Buying hoster files through proxies (proxy.md §6-§8): the planner (split, samples, disputes,
/// saving) and the service on a fake engine (search, price and credit limits, whole pieces, pauses,
/// the daily cap, the single-proxy cap, independent roots, late receipts).

#include "Ed3kHosterJoin.h"
#include "Ed3kProxyBuyer.h"
#include "Ed3kSession.h"
#include "utils/HosterLinkPrivacy.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QHostAddress>
#include <QSignalSpy>
#include <QTimer>
#include <QTemporaryDir>
#include <QTest>

using namespace eMule;
using namespace eMule::ed3k;
namespace ev = ::ed3k::event;

namespace {

using Plan = Ed3kProxyPlan;
using Buyer = Ed3kProxyBuyer;
constexpr std::uint64_t kPiece = Plan::kPiece;
constexpr std::uint64_t kBlock = Plan::kBlock;
const QString kLink = QStringLiteral("https://hoster.example/f/abc");

Plan::Node node(std::uint8_t n)
{
    Plan::Node out{};
    out.fill(n);
    return out;
}

Plan::Key key(std::uint8_t n, std::uint32_t i = 0)
{
    Plan::Key out{};
    out.fill(n);
    out[0] = std::uint8_t(i);
    out[1] = std::uint8_t(i >> 8);
    return out;
}

Plan::Commit commit(std::uint32_t i, std::uint8_t v = 1)
{
    Plan::Commit c;
    c.index = i;
    c.day = 20000;
    c.cv = key(v, i);
    c.blocks = {key(v, i)};
    c.sig = QByteArray(64, char(v));
    return c;
}

void addProxy(Plan& p, std::uint8_t n, const QString& site, bool resumable = true)
{
    auto& x = p.proxy(node(n));
    x.site = site;
    x.ep4 = site;
    x.resumable = resumable;
}

/// @p n asks, commits and delivers its next piece; nullopt: nothing for it.
std::optional<std::uint32_t> step(Plan& p, std::uint8_t n, std::uint8_t v = 1, Plan::Outcome* out = nullptr)
{
    const auto i = p.next(node(n));
    if (!i)
        return std::nullopt;
    const bool writes = p.wantsBytes(node(n), *i);
    const auto o = p.commit(node(n), commit(*i, v));
    if (out)
        *out = o;
    if (!p.find(node(n))->dropped)
        p.got(node(n), *i, writes);
    return i;
}

class FakeEngine final : public Ed3kProxyEngine {
public:
    struct State {
        std::uint64_t next = 1;
        int searches = 0;
        std::vector<::ed3k::ProxyRequestInfo> requests;
        std::vector<std::uint64_t> streams;
        std::map<std::uint64_t, std::vector<::ed3k::Range>> asked;
        std::set<std::uint64_t> closed;
        std::vector<std::uint64_t> rooted;
        std::vector<std::uint64_t> late;
        std::vector<::ed3k::Key32> lateLinks;
        std::map<std::string, std::uint64_t> lookups;
        std::map<::ed3k::Key32, std::uint32_t> linkAliases;
        std::vector<std::string> hashAliases;
        std::vector<std::uint64_t> holds;   ///< MiB
        std::vector<::ed3k::NodeId> hashFrom;
        std::vector<Alias> aliases;
        int aliasSearches = 0;
        std::uint64_t lastAlias = 0;
        std::uint64_t lastSources = 0;
    };
    explicit FakeEngine(State& s) : m(s) {}
    [[nodiscard]] bool running() const override { return true; }
    std::optional<std::uint64_t> search(const std::string& host) override
    {
        ++m.searches;
        m.lookups[host] = m.next;
        return m.next++;
    }
    std::optional<std::uint64_t> request(const ::ed3k::ProxyRequestInfo& r) override
    {
        m.requests.push_back(r);
        m.streams.push_back(m.next);
        return m.next++;
    }
    bool ask(std::uint64_t s, std::span<const ::ed3k::Range> r) override
    {
        m.asked[s].insert(m.asked[s].end(), r.begin(), r.end());
        return true;
    }
    void close(std::uint64_t s) override { m.closed.insert(s); }
    bool rooted(std::uint64_t s, const ::ed3k::Root&, std::span<const ::ed3k::Key32>) override
    {
        m.rooted.push_back(s);
        return true;
    }
    std::optional<std::uint64_t> rootHashes(const ::ed3k::Source& s, const ::ed3k::Root&, std::uint64_t) override
    {
        m.hashFrom.push_back(s.id);
        return m.next++;
    }
    std::optional<std::uint64_t> lateReceipt(const ::ed3k::Source&, const ::ed3k::Key32& link, std::uint64_t bytes) override
    {
        m.lateLinks.push_back(link);
        m.late.push_back(bytes);
        return m.next++;
    }
    void holdBytes(const ::ed3k::Root&, std::uint64_t bytes) override { m.holds.push_back(bytes >> 20); }
    std::optional<std::uint32_t> aliasStartHash(std::string_view scheme, std::span<const std::uint8_t>) override
    {
        m.hashAliases.emplace_back(scheme);
        m.lastAlias = m.next++;
        return std::uint32_t(m.lastAlias);
    }
    std::optional<std::uint32_t> aliasStart(const ::ed3k::Key32& id) override
    {
        ++m.aliasSearches;
        m.lastAlias = m.next++;
        m.linkAliases[id] = std::uint32_t(m.lastAlias);
        return std::uint32_t(m.lastAlias);
    }
    std::vector<Alias> aliasTake(std::uint32_t) override { return m.aliases; }
    void aliasEnd(std::uint32_t) override {}
    std::optional<std::uint64_t> sources(const ::ed3k::Root&) override { return m.lastSources = m.next++; }

private:
    State& m;
};

/// A buyer on a fake engine with credits.
struct Rig {
    FakeEngine::State st;
    std::int64_t clock = 1'800'000'000;
    Buyer::Wallet wallet{true, 1'000'000'000'000ULL, false, false};
    std::unique_ptr<Buyer> b;
    std::map<std::uint64_t, QByteArray> file;

    explicit Rig(const QString& state = {}, const Buyer::Config& c = {})
    {
        b = std::make_unique<Buyer>(std::make_unique<FakeEngine>(st), state);
        b->setClock([this] { return clock; });
        b->setRandom([](std::uint32_t) { return 0U; });
        b->setWallet([this] { return wallet; });
        b->setConfig(c);
        QObject::connect(b.get(), &Buyer::blockReady, b.get(), [this](quint32, quint64 off, const QByteArray& d, bool) { file[off] = d; });
    }
    static ::ed3k::ProxyOfferInfo offer(std::uint8_t n, std::uint8_t net, std::uint64_t floor = 1'000'000, bool resumable = true)
    {
        ::ed3k::ProxyOfferInfo o;
        o.node = ::ed3k::NodeId{node(n)};
        o.source.id = o.node;
        o.source.ep4 = ::ed3k::Address::v4(198, 51, net, 7, 5662);
        o.ad = {floor, 0, 100ULL << 30, resumable};
        return o;
    }
    void found(std::vector<::ed3k::ProxyOfferInfo> offers)
    {
        b->onEvent(::ed3k::Event{ev::ProxyFound{st.next - 1, "hoster.example", std::move(offers)}});
    }
    void foundAt(const std::string& host, std::vector<::ed3k::ProxyOfferInfo> offers)
    {
        b->onEvent(::ed3k::Event{ev::ProxyFound{st.lookups.at(host), host, std::move(offers)}});
    }
    /// The record of @p link: @p root by @p sites sites.
    void record(const QString& link, const ::ed3k::Root& root, std::uint64_t size, std::uint32_t sites)
    {
        st.aliases = {{root, size, {::ed3k::NodeId{node(40)}}, sites}};
        b->onEvent(::ed3k::Event{ev::AliasFound{st.linkAliases.at(::ed3k::proxyLinkId(link.toStdString())->first), 1}});
        st.aliases.clear();
    }
    /// The stream of proxy @p n.
    [[nodiscard]] std::uint64_t streamOf(std::uint8_t n) const
    {
        for (std::size_t i = st.requests.size(); i > 0; --i)
            if (st.requests[i - 1].source.id.bytes == node(n))
                return st.streams[i - 1];
        return 0;
    }
    /// Proxy @p n commits and sends piece @p i.
    void piece(std::uint8_t n, std::uint32_t i, std::uint8_t v, std::uint64_t size)
    {
        commitOf(streamOf(n), i, v, size);
        blocks(streamOf(n), i, size);
    }
    void status(std::uint64_t s, std::uint32_t state, std::optional<std::uint64_t> size, std::uint32_t reason = 0,
                std::uint64_t resumeAt = 0, bool resumable = true, const std::string& checksum = {})
    {
        b->onEvent(::ed3k::Event{ev::ProxyStatus{s, state, reason, size, "file.bin", checksum, resumable, 100ULL << 30, resumeAt, std::nullopt}});
    }
    void slot(std::uint64_t s) { b->onEvent(::ed3k::Event{ev::QueueRank{s, 0, 0}}); }
    void commitOf(std::uint64_t s, std::uint32_t i, std::uint8_t v, std::uint64_t size)
    {
        ev::ProxyCommit c;
        c.stream = s;
        c.size = size;
        c.commit.index = i;
        c.commit.day = 20000;
        c.commit.cv = key(v, i);
        c.commit.blocks = {key(v, i)};
        c.commit.sig = ::ed3k::Bytes(64);
        b->onEvent(::ed3k::Event{c});
    }
    void blocks(std::uint64_t s, std::uint32_t i, std::uint64_t size, char fill = 'x')
    {
        for (std::uint64_t off = i * kPiece; off < std::min(size, (i + 1) * kPiece); off += kBlock) {
            ev::ProxyBlock p;
            p.stream = s;
            p.offset = off;
            p.data = ::ed3k::Bytes(std::size_t(std::min(kBlock, size - off)), std::byte(fill));
            b->onEvent(::ed3k::Event{p});
        }
    }
    void signedFor(std::uint8_t n, std::uint64_t spent)
    {
        b->onEvent(::ed3k::Event{ev::CreditSigned{::ed3k::NodeId{node(n)}, {}, 20000, 0, spent}});
    }
    [[nodiscard]] std::set<std::uint32_t> askedPieces(std::uint64_t s) const
    {
        std::set<std::uint32_t> out;
        if (const auto it = st.asked.find(s); it != st.asked.end())
            for (const auto& r : it->second)
                out.insert(std::uint32_t(r.offset / kPiece));
        return out;
    }
};

/// The own account, answered by the test.
struct FakeOwn final : Ed3kProxyOwn {
    bool able = true;
    std::vector<std::uint32_t> fetched;
    int cancelled = 0;
    [[nodiscard]] bool can(quint32) const override { return able; }
    bool fetch(quint32, std::uint32_t piece, std::uint64_t) override
    {
        fetched.push_back(piece);
        return able;
    }
    void cancel(quint32) override { ++cancelled; }
};

/// A hoster with an account: open() writes data's bytes from @p have on, held at the limit.
class FakeResolver final : public Ed3kResolver {
public:
    QByteArray data;
    QString hashType;
    QString hash;
    bool premium = true;
    qint64 trafficLeft = -1;
    bool resumes = true;
    QStringList opened;
    std::vector<std::uint64_t> haves;
    std::set<TaskId> cancelled;
    QStringList dirs;

    [[nodiscard]] bool available() const override { return true; }
    [[nodiscard]] QString unavailableReason() const override { return {}; }
    [[nodiscard]] QString description() const override { return {}; }
    TaskId match(const QString& url) override
    {
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Matched;
        e.host = QUrl(url).host();
        return later(e);
    }
    TaskId check(const QString&, const std::optional<ResolverAccount>&) override
    {
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Found;
        e.name = QStringLiteral("file.bin");
        e.size = std::uint64_t(data.size());
        e.hashType = hashType;
        e.hash = hash;
        return later(e);
    }
    TaskId expand(const QString&) override { return next++; }
    TaskId openContainer(const QString&) override { return next++; }
    TaskId open(const QString& url, const std::optional<ResolverAccount>&, const QString& dir, std::uint64_t have) override
    {
        opened << url;
        haves.push_back(have);
        dirs << dir;
        const std::uint64_t from = resumes ? have : 0;
        QFile f(QDir(dir).filePath(QStringLiteral("data.part")));
        if (f.open(QIODevice::ReadWrite) && f.seek(qint64(from)))
            f.write(data.mid(qsizetype(from)));
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Progress;
        e.path = f.fileName();
        e.from = from;
        e.bytes = e.total = std::uint64_t(data.size());
        return later(e);
    }
    TaskId accountCheck(const QString& host, const ResolverAccount&) override
    {
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Account;
        e.host = host;
        e.valid = true;
        e.premium = premium;
        e.trafficLeft = trafficLeft;
        return later(e);
    }
    TaskId sites(const QString& host) override
    {
        ResolverEvent e;
        e.kind = ResolverEvent::Kind::Sites;
        e.host = host;
        return later(e);
    }
    TaskId setSolverAccounts(const QList<SolverAccount>&) override { return next++; }
    TaskId solveTest(const QString&, const QString&, const QByteArray&) override { return next++; }
    void answerPuzzle(std::uint64_t, const QString&) override {}
    void cancel(TaskId t) override { cancelled.insert(t); }
    void setAskPuzzles(bool) override {}
    void setProxy(const QString&) override {}

private:
    TaskId later(const ResolverEvent& e)
    {
        const TaskId t = next++;
        QTimer::singleShot(0, this, [this, t, e] {
            if (!cancelled.contains(t))
                emit taskEvent(t, e);
        });
        return t;
    }
    TaskId next = 1;
};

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

} // namespace

class tst_Ed3kProxyBuyer : public QObject {
    Q_OBJECT

private slots:
    // planner
    void splitGivesEachItsOwnPieces();
    void aHugeSizeIsNotTaken();
    void haveTellsOnlyThatProxysPieces();
    void aNotResumableProxyWorksAlone();
    void samplesAreChosenAtAnotherSite();
    void aThirdProxyDecidesADispute();
    void ownSamplesComeFirstAndDecide();
    void aLateOwnFetchBlamesNobody();
    void aSecondCommitmentDropsTheProxy();
    void planSurvivesSavingWithoutBlockValues();
    void rankingKeepsThePriceLimit();
    void siteKeys();
    void mirrorsAreShownFirst();
    void mirrorsAreComparedFirst();
    void mirrorsThatDifferAreSplit();
    void aThirdSourcePerLinkDecides();
    void aRootTriesAMirror();
    // service
    void nothingIsSpentWithoutCreditsOrWhileHiding();
    void overPriceOffersAreNotAsked();
    void lookHostCountsProxiesWithoutDownload();
    void downloadTakesLookedUpProxies();
    void holdsStayWithinTheBalance();
    void wholePiecesAreAskedAndWritten();
    void pausedComesBackAtItsTime();
    void resumeSendsCommitmentsAndOwnPieces();
    void theDailyCapStopsNewPieces();
    void aLedgerOutagePausesAndGoesOn();
    void aLedgerOutageLeavesANotResumableTurn();
    void aSingleProxyIsCappedWithoutARoot();
    void ownSamplesReplaceProxySamples();
    void ownSamplesLiftTheCap();
    void anOwnFetchDecidesOnARecord();
    void aLinkIsVouchedForAfterTheRoot();
    void anotherSizeIsAnotherFile();
    void aRefusedSizeIsAskedAnew();
    void changedIsNotBoughtAgain();
    void changedIsCheckedFirst();
    void aBadProxyIsNeverAskedAgain();
    void independentRootTellsRootedAndLateReceipts();
    void aliasOfAProxyIsNoProof();
    void aProxyThatWentAwayIsAskedAnew();
    void aLostStreamThatComesBackGoesOn();
    void aRecordOfTooFewSitesIsAHint();
    void mirrorsAreCombined();
    void kadMirrorsAreCheckedAtTheEnd();
    void aReplacedMirrorLeaves();
    void theHoldFollowsTheRestAndTheBalance();
    void lateReceiptsAreSpreadOverDays();
    void publicLinkDropsTheLogin();
    void privateLinks();
    // join
    void joinKeepsUnprovenFilesOutOfSharing();
    void joinSwitchAndPersistence();
    void joinFetchesOwnSamples();
    void joinGoesOnWithAMirror();
    void joinTakesNoCrcAsProof();
};

void tst_Ed3kProxyBuyer::aHugeSizeIsNotTaken()
{
    Plan p;
    p.setSize(Plan::kMaxSize + 1);
    QCOMPARE(p.size(), 0u);
    p.setSize(Plan::kMaxSize);
    QCOMPARE(p.size(), Plan::kMaxSize);
    QJsonObject o = p.toJson();
    o.insert(QStringLiteral("size"), qint64(1) << 61);
    QCOMPARE(Plan::fromJson(o).size(), 0u);
}

void tst_Ed3kProxyBuyer::splitGivesEachItsOwnPieces()
{
    Plan p;
    p.setSize(4 * kPiece - 5);
    addProxy(p, 1, QStringLiteral("4:a"));
    addProxy(p, 2, QStringLiteral("4:b"));
    const auto a = p.next(node(1));
    const auto b = p.next(node(2));
    QVERIFY(a && b && *a != *b);
    QVERIFY(p.inFlight(*a));
    p.release(node(1));
    QVERIFY(!p.inFlight(*a));
    // a player's position first
    QCOMPARE(p.next(node(1), 3).value(), 3U);
    QCOMPARE(p.pieceLen(3), kPiece - 5);
}

void tst_Ed3kProxyBuyer::haveTellsOnlyThatProxysPieces()
{
    Plan p;
    p.setSize(9 * kPiece);
    addProxy(p, 1, QStringLiteral("4:a"));
    addProxy(p, 2, QStringLiteral("4:b"));
    QCOMPARE(step(p, 1).value(), 0U);
    QCOMPARE(step(p, 2).value(), 1U);
    QCOMPARE(p.haveBits(node(1)), (std::vector<std::uint8_t>{0x01, 0x00}));
    QCOMPARE(p.haveBits(node(2)), (std::vector<std::uint8_t>{0x02, 0x00}));
    QCOMPARE(p.bytesFrom(node(1)), kPiece);
}

void tst_Ed3kProxyBuyer::aNotResumableProxyWorksAlone()
{
    Plan p;
    p.setSize(3 * kPiece);
    addProxy(p, 1, QStringLiteral("4:a"), false);
    QCOMPARE(p.next(node(1), 2).value(), 0U);   // in order from 0, whatever the player wants
    QCOMPARE(p.next(node(1)).value(), 1U);
    addProxy(p, 2, QStringLiteral("4:b"));
    p.release(node(1));
    QCOMPARE(step(p, 2).value(), 0U);
    QVERIFY(!p.next(node(1)));   // another's bytes are there
}

void tst_Ed3kProxyBuyer::samplesAreChosenAtAnotherSite()
{
    Plan p;
    p.setSize(2 * kPiece);
    addProxy(p, 1, QStringLiteral("4:a"));
    addProxy(p, 2, QStringLiteral("4:a"));   // the same site
    QVERIFY(step(p, 1));
    QVERIFY(step(p, 1));
    QVERIFY(p.whole());
    p.planSamples([](std::uint32_t) { return 0U; }, {node(1), node(2)});
    QVERIFY(p.samples().empty());
    addProxy(p, 3, QStringLiteral("4:c"));
    p.planSamples([](std::uint32_t) { return 0U; }, {node(1), node(2), node(3)});
    QCOMPARE(p.samples().size(), 1U);
    QVERIFY(!p.sampled(node(1)));
    const auto i = p.next(node(3));
    QVERIFY(i);
    QVERIFY(!p.wantsBytes(node(3), *i));   // compared, not written
    (void)p.commit(node(3), commit(*i));
    p.got(node(3), *i, false);
    QVERIFY(p.samples().empty());
    QVERIFY(p.sampled(node(1)));
    QCOMPARE(p.owner(*i).value(), node(1));
    // a checker gone: planned anew, nobody left: none
    Plan q;
    q.setSize(kPiece);
    addProxy(q, 1, QStringLiteral("4:a"));
    addProxy(q, 3, QStringLiteral("4:c"));
    QVERIFY(step(q, 1));
    q.planSamples([](std::uint32_t) { return 0U; }, {node(1), node(3)});
    QCOMPARE(q.samples().size(), 1U);
    q.planSamples([](std::uint32_t) { return 0U; }, {node(1)});
    QVERIFY(q.samples().empty());
}

void tst_Ed3kProxyBuyer::aThirdProxyDecidesADispute()
{
    Plan p;
    p.setSize(2 * kPiece);
    addProxy(p, 1, QStringLiteral("4:a"));   // lies
    addProxy(p, 2, QStringLiteral("4:b"));
    addProxy(p, 3, QStringLiteral("4:c"));
    QVERIFY(step(p, 1, 9));
    QVERIFY(step(p, 1, 9));
    p.planSamples([](std::uint32_t) { return 0U; }, {node(1), node(2)});
    Plan::Outcome o;
    QVERIFY(step(p, 2, 1, &o));
    QVERIFY(o.dropped.empty());
    QCOMPARE(p.disputes().size(), 1U);
    QVERIFY(p.whole());
    QVERIFY(step(p, 3, 1, &o));
    QCOMPARE(o.dropped, (std::vector<Plan::Node>{node(1)}));
    QCOMPARE(o.lost.size(), 2U);
    QVERIFY(p.disputes().empty());
    QVERIFY(!p.whole());
    QVERIFY(!p.next(node(1)));
    QVERIFY(!p.find(node(1))->commits.empty());   // evidence stays
    QVERIFY(step(p, 2));
}

void tst_Ed3kProxyBuyer::ownSamplesComeFirstAndDecide()
{
    const auto zero = [](std::uint32_t) { return 0U; };
    Plan p;
    p.setSize(3 * kPiece);
    addProxy(p, 1, QStringLiteral("4:a"));
    addProxy(p, 2, QStringLiteral("4:b"));
    QVERIFY(step(p, 1));
    // own wins over the other site; not asked of any proxy
    p.planSamples(zero, {node(1), node(2)}, true, 20000);
    QVERIFY(p.samples().empty());
    QCOMPARE(p.ownNext().value(), 0U);
    QVERIFY(p.own(0, {key(1, 0), 20000, true, true}).dropped.empty());
    QVERIFY(p.ownSampled(node(1)) && p.sampled(node(1)));
    QVERIFY(!p.ownSampled(node(2)));
    p.planSamples(zero, {node(1), node(2)}, true, 20000);
    QVERIFY(!p.ownNext());
    // the own account gone: at the other site again
    QVERIFY(step(p, 2));
    p.planSamples(zero, {node(1), node(2)}, true, 20000);
    QCOMPARE(p.ownNext().value(), 1U);
    p.planSamples(zero, {node(1), node(2)}, false, 20000);
    QVERIFY(!p.ownNext());
    QCOMPARE(p.samples().size(), 1U);
    // a dispute: the own piece decides
    Plan::Outcome o;
    QVERIFY(step(p, 1, 9, &o));   // the sample of piece 1
    QCOMPARE(p.disputes().size(), 1U);
    p.planSamples(zero, {node(1), node(2)}, true, 20000);
    QCOMPARE(p.ownNext().value(), 1U);
    o = p.own(1, {key(1, 1), 20001, true, true});
    QCOMPARE(o.dropped, (std::vector<Plan::Node>{node(1)}));
    QCOMPARE(o.lost, (std::vector<std::uint32_t>{0}));
    QVERIFY(p.disputes().empty());
    // saved
    const Plan q = Plan::fromJson(p.toJson());
    QCOMPARE(q.owns().size(), 2U);
    QVERIFY(q.ownSampled(node(2)));
    QVERIFY(!q.ownAgrees({key(9, 0), key(1, 1), key(1, 2)}).value());
    QVERIFY(q.ownAgrees({key(1, 0), key(1, 1), key(1, 2)}).value());
    // a wrong day of the proxy's own does not save it
    Plan d;
    d.setSize(kPiece);
    addProxy(d, 1, QStringLiteral("4:a"));
    QVERIFY(step(d, 1));
    QCOMPARE(d.own(0, {key(2, 0), 19999, true, true}).dropped.size(), 1U);
}

void tst_Ed3kProxyBuyer::aLateOwnFetchBlamesNobody()
{
    const auto zero = [](std::uint32_t) { return 0U; };
    for (const bool late : {true, false}) {
        Plan p;
        p.setSize(2 * kPiece);
        addProxy(p, 1, QStringLiteral("4:a"));
        addProxy(p, 2, QStringLiteral("4:b"));
        QVERIFY(step(p, 1));
        // two days later, or a mirror that may be another file
        QVERIFY(p.own(0, {key(2, 0), late ? 20002U : 20000U, late, late}).dropped.empty());
        QCOMPARE(p.ownInconclusive(), 1);
        QVERIFY(!p.ownSampled(node(1)));
        QVERIFY(p.disputes().empty());
        // compared nothing: a proxy of another site instead
        p.planSamples(zero, {node(1), node(2)}, true, 20002);
        QVERIFY(!p.ownNext());
        QCOMPARE(p.samples().size(), 1U);
    }
    // §6.3: a store piece dated long ago; for this node its own fetch within 24 h of getting it decides
    for (const std::int64_t after : {3600LL, 25 * 3600LL}) {
        auto c = commit(0, 1);
        c.day = 19'000;
        c.at = 1'728'000'000;
        Plan q;
        q.setSize(kPiece);
        addProxy(q, 1, QStringLiteral("4:a"));
        (void)q.commit(node(1), c);
        q.got(node(1), 0, true);
        const std::vector<Plan::Own> own{{key(2, 0), 20'000, true, true, 0, c.at + after}};
        QCOMPARE(q.own(0, own[0]).dropped.size(), after <= 24 * 3600 ? 1U : 0U);
    }
}

void tst_Ed3kProxyBuyer::aSecondCommitmentDropsTheProxy()
{
    Plan p;
    p.setSize(2 * kPiece);
    addProxy(p, 1, QStringLiteral("4:a"));
    QVERIFY(step(p, 1));
    QVERIFY(p.commit(node(1), commit(0, 1)).dropped.empty());
    QCOMPARE(p.commit(node(1), commit(0, 7)).dropped.size(), 1U);
}

void tst_Ed3kProxyBuyer::planSurvivesSavingWithoutBlockValues()
{
    Plan p;
    p.setSize(3 * kPiece);
    addProxy(p, 1, QStringLiteral("4:a"));
    p.proxy(node(1)).ep4 = QStringLiteral("198.51.100.7:5662");
    QVERIFY(step(p, 1));
    (void)p.next(node(1));
    (void)p.commit(node(1), commit(1));   // committed, not here yet
    p.proxy(node(1)).paid = 42;
    p.proxy(node(1)).resumeAt = 1234;
    Plan q = Plan::fromJson(p.toJson());
    QCOMPARE(q.size(), p.size());
    QCOMPARE(q.bytesHere(), kPiece);
    QCOMPARE(q.owner(0).value(), node(1));
    const Plan::Proxy* x = q.find(node(1));
    QVERIFY(x);
    QCOMPARE(x->paid, 42U);
    QCOMPARE(x->resumeAt, 1234);
    QCOMPARE(x->site, Plan::siteKey(QStringLiteral("198.51.100.200:1")));
    QVERIFY(x->commits.at(0).blocks.empty());   // the piece is here
    QCOMPARE(x->commits.at(1).blocks.size(), 1U);
    QCOMPARE(x->commits.at(1).sig, QByteArray(64, char(1)));
    QCOMPARE(q.next(node(1)).value(), 1U);   // in-flight asks are not kept
}

void tst_Ed3kProxyBuyer::rankingKeepsThePriceLimit()
{
    const auto r = Plan::rank({{node(1), 500, 0, 1000, true, 0},
                               {node(2), 100, 0, 1000, false, 0},
                               {node(3), 900, 0, 1000, true, 0},
                               {node(4), 100, 10, 1000, true, 0},
                               {node(5), 200, 0, 1, true, 0}},
                              800, 50);
    QCOMPARE(r.size(), 3U);   // 3 above the price, 4 takes smaller files only
    QCOMPARE(r[0].node, node(1));
    QCOMPARE(r[1].node, node(5));   // its budget does not cover the file
    QCOMPARE(r[2].node, node(2));   // not resumable: last
}

void tst_Ed3kProxyBuyer::siteKeys()
{
    QCOMPARE(Plan::siteKey(QStringLiteral("198.51.100.7:1")), Plan::siteKey(QStringLiteral("198.51.100.250:2")));
    QVERIFY(Plan::siteKey(QStringLiteral("198.51.100.7:1")) != Plan::siteKey(QStringLiteral("198.51.101.7:1")));
    QCOMPARE(Plan::siteKey(QStringLiteral("[2001:db8:1:2::1]:1")), Plan::siteKey(QStringLiteral("[2001:db8:1:3::1]:1")));
    QVERIFY(Plan::siteKey(QString()).isEmpty());
}

void tst_Ed3kProxyBuyer::mirrorsAreShownFirst()
{
    const QString md5 = QString(32, QLatin1Char('a'));
    const QString md5b = QString(32, QLatin1Char('b'));
    Plan p;
    p.setSize(3 * kPiece);
    QCOMPARE(p.addLink(key(1)), 0U);
    QCOMPARE(p.addLink(key(2)), 1U);
    QCOMPARE(p.addLink(key(1)), 0U);
    QVERIFY(p.usable(0) && !p.usable(1));   // name and size alone show nothing
    // own Checks: the same strong checksum, a day apart at most
    (void)p.setCheck(0, 3 * kPiece, QStringLiteral("crc32"), QStringLiteral("01020304"), 1000);
    (void)p.setCheck(1, 3 * kPiece, QStringLiteral("crc32"), QStringLiteral("01020304"), 1000);
    QCOMPARE(p.shown(0, 1), Plan::Shown::No);
    (void)p.setCheck(0, 3 * kPiece, QStringLiteral("md5"), md5, 1000);
    (void)p.setCheck(1, 3 * kPiece, QStringLiteral("md5"), md5.toUpper(), 1001 + Plan::kChecksApartS);
    QCOMPARE(p.shown(0, 1), Plan::Shown::No);
    (void)p.setCheck(0, 3 * kPiece, QStringLiteral("md5"), md5, 2000);
    QCOMPARE(p.shown(0, 1), Plan::Shown::Checksum);
    QVERIFY(p.usable(1));
    // another size, another checksum of one type: no mirrors, whatever else agrees
    (void)p.setCheck(1, 3 * kPiece - 1, QStringLiteral("md5"), md5, 2000);
    QCOMPARE(p.shown(0, 1), Plan::Shown::No);
    (void)p.setCheck(1, 3 * kPiece, QStringLiteral("md5"), md5b, 2000);
    p.setKad(0, key(9), 5);
    p.setKad(1, key(9), 5);
    QCOMPARE(p.shown(0, 1), Plan::Shown::No);
    // Kad alone: one root, three sites each
    Plan k;
    k.setSize(kPiece);
    k.addLink(key(1));
    k.addLink(key(2));
    k.setKad(0, key(9), 3);
    k.setKad(1, key(9), 2);
    QCOMPARE(k.shown(0, 1), Plan::Shown::No);
    k.setKad(1, key(9), 3);
    QCOMPARE(k.shown(0, 1), Plan::Shown::Kad);
    k.setKad(1, key(8), 3);
    QCOMPARE(k.shown(0, 1), Plan::Shown::No);
    // a differing record undoes no checksum
    (void)k.setCheck(0, 0, QStringLiteral("md5"), md5, 10);
    (void)k.setCheck(1, 0, QStringLiteral("md5"), md5, 10);
    QCOMPARE(k.shown(0, 1), Plan::Shown::Checksum);
    const Plan q = Plan::fromJson(k.toJson());
    QCOMPARE(q.shown(0, 1), Plan::Shown::Checksum);
    QCOMPARE(q.links().size(), 2U);
}

/// Two links with one checksum, proxy 1 of link 0 has piece 0.
static Plan mirrored(std::uint32_t pieces)
{
    const QString md5 = QString(32, QLatin1Char('a'));
    Plan p;
    p.setSize(pieces * kPiece);
    p.addLink(key(1));
    p.addLink(key(2));
    (void)p.setCheck(0, 0, QStringLiteral("md5"), md5, 10);
    (void)p.setCheck(1, 0, QStringLiteral("md5"), md5, 10);
    const auto add = [&p](Plan::From f, const QString& site) {
        auto& x = p.proxy(f);
        x.site = site;
    };
    add({node(1), 0}, QStringLiteral("4:a"));
    add({node(2), 1}, QStringLiteral("4:b"));
    add({node(3), 1}, QStringLiteral("4:c"));
    (void)step(p, 1);
    return p;
}

void tst_Ed3kProxyBuyer::mirrorsAreComparedFirst()
{
    const auto zero = [](std::uint32_t) { return 0U; };
    Plan p = mirrored(4);
    const Plan::From b{node(2), 1};
    QCOMPARE(p.base().value(), 0U);
    QVERIFY(!p.compared(1));
    QVERIFY(!p.next(b));   // nothing before its sample
    p.planMirrors(zero, {{node(1), 0}, b});
    QCOMPARE(p.samples().size(), 1U);
    QCOMPARE(p.next(b).value(), 0U);
    QVERIFY(!p.wantsBytes(b, 0));
    QVERIFY(!p.next(b));   // no more of it meanwhile
    QVERIFY(p.commit(b, commit(0)).dropped.empty());
    QVERIFY(!p.compared(1));   // committed, not got
    p.got(b, 0, false);
    QVERIFY(p.compared(1));
    QCOMPARE(p.next(b).value(), 1U);
    (void)p.commit(b, commit(1));
    p.got(b, 1, true);
    QVERIFY(p.mixed());
    QVERIFY(!p.kadOnly());
    // have and bytes stay per link, the late receipt is one per node
    QCOMPARE(p.haveBits(b), (std::vector<std::uint8_t>{0x03}));
    QCOMPARE(p.haveBits({node(2), 0}), (std::vector<std::uint8_t>{0x00}));
    p.proxy({node(2), 0}).site = QStringLiteral("4:b");
    (void)p.commit({node(2), 0}, commit(2));
    p.got({node(2), 0}, 2, true);
    QCOMPARE(p.bytesFrom(node(2)), 3 * kPiece);
    QCOMPARE(p.bytesOf(b), 2 * kPiece);
    const Plan q = Plan::fromJson(p.toJson());
    QCOMPARE(q.ownerFrom(1).value(), b);
    QVERIFY(q.mixed() && q.compared(1));
    // a liar is dropped on every link
    const auto o = p.drop(node(2), QStringLiteral("x"));
    QCOMPARE(o.lost.size(), 2U);
    QVERIFY(p.find(b)->dropped && p.find({node(2), 0})->dropped);
}

void tst_Ed3kProxyBuyer::mirrorsThatDifferAreSplit()
{
    const auto zero = [](std::uint32_t) { return 0U; };
    Plan p = mirrored(2);
    const Plan::From b{node(2), 1};
    p.planMirrors(zero, {{node(1), 0}, b});
    (void)p.next(b);
    QVERIFY(p.commit(b, commit(0, 7)).dropped.empty());
    p.got(b, 0, false);
    QCOMPARE(p.linkConflicts(), (std::set<std::uint32_t>{0}));
    QVERIFY(!p.next(b));
    QVERIFY(!p.thirdSource(0, {{node(1), 0}, b}));
    QVERIFY(p.thirdSource(0, {{node(3), 1}}));
    const auto o = p.splitAt(0);
    QVERIFY(o.dropped.empty() && o.lost.empty());
    QCOMPARE(o.left, (std::vector<std::uint32_t>{1}));
    QVERIFY(p.disputes().empty());
    QVERIFY(!p.usable(1) && !p.next(b));
    QCOMPARE(step(p, 1).value(), 1U);
    QVERIFY(p.whole());
    QVERIFY(!Plan::fromJson(p.toJson()).usable(1));
    // the checksum kept from its Check changes: replaced at its hoster
    Plan c = mirrored(3);
    c.planMirrors(zero, {{node(1), 0}, b});
    (void)c.next(b);
    (void)c.commit(b, commit(0));
    c.got(b, 0, false);
    (void)c.next(b);
    (void)c.commit(b, commit(1));
    c.got(b, 1, true);
    (void)step(c, 1);
    const auto gone = c.setCheck(1, 0, QStringLiteral("md5"), QString(32, QLatin1Char('c')), 20);
    QCOMPARE(gone.lost, (std::vector<std::uint32_t>{1}));
    QVERIFY(gone.dropped.empty());
}

void tst_Ed3kProxyBuyer::aThirdSourcePerLinkDecides()
{
    const auto zero = [](std::uint32_t) { return 0U; };
    const Plan::From b{node(2), 1};
    const Plan::From c{node(3), 1};
    for (const std::uint8_t third : {std::uint8_t(1), std::uint8_t(7)}) {
        Plan p = mirrored(2);
        p.planMirrors(zero, {{node(1), 0}, b, c});
        const Plan::From first = p.samples().begin()->first;
        const Plan::From other = first == b ? c : b;
        (void)p.next(first);
        (void)p.commit(first, commit(0, 7));
        p.got(first, 0, false);
        QCOMPARE(p.linkConflicts().size(), 1U);
        // the link's other proxy is asked that piece
        QCOMPARE(p.next(other).value(), 0U);
        const auto o = p.commit(other, commit(0, third));
        p.got(other, 0, false);
        if (third == 1) {
            QCOMPARE(o.dropped, (std::vector<Plan::Node>{first.node}));   // its own link says it lied
            QVERIFY(p.disputes().empty() && p.compared(1));
        } else {
            QVERIFY(o.dropped.empty());   // both stand: no mirrors, nobody is blamed
            QCOMPARE(p.linkConflicts().size(), 1U);
            QCOMPARE(p.splitAt(0).left, (std::vector<std::uint32_t>{1}));
        }
    }
}

void tst_Ed3kProxyBuyer::aRootTriesAMirror()
{
    for (const bool same : {true, false}) {
        Plan p;
        p.setSize(4 * kPiece);
        p.addLink(key(1));
        p.addLink(key(2));   // nothing shows it
        addProxy(p, 1, QStringLiteral("4:a"));
        const Plan::From b{node(2), 1};
        p.proxy(b).site = QStringLiteral("4:b");
        (void)step(p, 1);
        QVERIFY(!p.usable(1));
        QVERIFY(p.applyVerified({key(1, 0), key(1, 1), key(1, 2), key(1, 3)}).dropped.empty());
        QCOMPARE(p.next(b).value(), 1U);
        QVERIFY(!p.next(b));   // one, until its commitment tells
        const auto o = p.commit(b, commit(1, same ? 1 : 9));
        QVERIFY(o.dropped.empty());
        QCOMPARE(o.left.size(), same ? 0U : 1U);
        QCOMPARE(p.compared(1), same);
        QCOMPARE(p.next(b).has_value(), same);
    }
}

void tst_Ed3kProxyBuyer::nothingIsSpentWithoutCreditsOrWhileHiding()
{
    for (const int which : {0, 1, 2, 3}) {
        Rig r;
        if (which == 0)
            r.wallet.configured = false;
        else if (which == 1)
            r.wallet.balance.reset();
        else if (which == 2)
            r.wallet.hiding = true;
        else
            r.wallet.balance = 1'000'000;   // less than one hold of 20 MiB
        QVERIFY(r.b->start(1, kLink, 0, {}));
        if (r.st.searches > 0)
            r.found({Rig::offer(1, 1)});
        QVERIFY(r.st.requests.empty());
        QCOMPARE(r.b->info(1).phase, which == 2 ? Buyer::Phase::Hiding : Buyer::Phase::NoCredits);
    }
}

/// links window: a Kad lookup of the hoster only counts proxies, asks none; fresh for 10 min
void tst_Ed3kProxyBuyer::lookHostCountsProxiesWithoutDownload()
{
    Rig r;
    QSignalSpy seen(r.b.get(), &Buyer::hostProxiesFound);
    QVERIFY(!r.b->hostProxies(kLink));
    r.b->lookHost(kLink);
    QCOMPARE(r.st.searches, 1);
    r.b->lookHost(kLink);   // running: not again
    QCOMPARE(r.st.searches, 1);
    QVERIFY(!r.b->hostProxies(kLink));
    r.foundAt("hoster.example", {Rig::offer(1, 1), Rig::offer(2, 2)});
    QCOMPARE(seen.size(), 1);
    QCOMPARE(seen.last().at(1).toInt(), 2);
    QCOMPARE(r.b->hostProxies(QStringLiteral("https://hoster.example/f/other")).value_or(-1), 2);
    QVERIFY(r.st.requests.empty());
    r.clock += 60;
    r.b->lookHost(kLink);
    QCOMPARE(r.st.searches, 1);
    // stale: none known, asked again
    r.clock += 3600;
    QVERIFY(!r.b->hostProxies(kLink));
    r.b->lookHost(kLink);
    QCOMPARE(r.st.searches, 2);
    r.foundAt("hoster.example", {});
    QCOMPARE(r.b->hostProxies(kLink).value_or(-1), 0);
}

/// a download soon after the links window's lookup starts from its offers: no second search
void tst_Ed3kProxyBuyer::downloadTakesLookedUpProxies()
{
    Rig r;
    r.b->lookHost(kLink);
    r.foundAt("hoster.example", {Rig::offer(1, 1)});
    QCOMPARE(r.st.searches, 1);
    QVERIFY(r.b->start(1, kLink, 0, {}));
    QTRY_VERIFY(!r.st.requests.empty());
    QCOMPARE(r.st.searches, 1);
}

void tst_Ed3kProxyBuyer::overPriceOffersAreNotAsked()
{
    Rig r;
    QSignalSpy phase(r.b.get(), &Buyer::phaseChanged);
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1, 4'000'000)});
    QVERIFY(r.st.requests.empty());
    QCOMPARE(r.b->info(1).phase, Buyer::Phase::OverPrice);
    QCOMPARE(phase.last().at(2).toString(), QStringLiteral("4000000"));
    // none at all; tried again after a while
    Rig e;
    QVERIFY(e.b->start(1, kLink, 0, {}));
    e.found({});
    QCOMPARE(e.b->info(1).phase, Buyer::Phase::NoProxies);
    e.clock += 3600;
    e.b->tick();
    QCOMPARE(e.st.searches, 2);
}

void tst_Ed3kProxyBuyer::holdsStayWithinTheBalance()
{
    Rig r;
    // 2 holds of 20 MiB at 3 credits fit 72 % of it
    r.wallet.balance = 170'000'000;
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1), Rig::offer(2, 2), Rig::offer(3, 3)});
    QCOMPARE(r.st.requests.size(), 2U);
    QCOMPARE(r.st.requests[0].maxPrice, 3'000'000U);
    QVERIFY(!r.st.requests[0].root);   // the bid stays on the link id
    QVERIFY(!r.st.requests[0].share);
}

void tst_Ed3kProxyBuyer::wholePiecesAreAskedAndWritten()
{
    Rig r;
    QSignalSpy whole(r.b.get(), &Buyer::whole);
    QSignalSpy sized(r.b.get(), &Buyer::sized);
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1)});
    QCOMPARE(r.st.streams.size(), 1U);
    const std::uint64_t s = r.st.streams[0];
    const std::uint64_t size = kPiece + 100'000;
    r.status(s, 1, std::nullopt);
    QCOMPARE(r.b->info(1).phase, Buyer::Phase::Checking);
    r.status(s, 2, size);
    QCOMPARE(sized.size(), 1);
    QVERIFY(r.st.asked.empty());   // no slot yet
    r.slot(s);
    QCOMPARE(r.st.asked[s].size(), 16U);
    QCOMPARE(r.askedPieces(s), (std::set<std::uint32_t>{0}));
    r.commitOf(s, 0, 1, size);
    r.blocks(s, 0, size);
    QCOMPARE(r.askedPieces(s), (std::set<std::uint32_t>{0, 1}));
    QCOMPARE(r.st.asked[s].back().len, 100'000U);
    QVERIFY(whole.isEmpty());
    r.signedFor(1, 8'000'000);
    r.commitOf(s, 1, 1, size);
    r.blocks(s, 1, size);
    QCOMPARE(whole.size(), 1);
    QCOMPARE(r.file.size(), 17U);
    QVERIFY(r.st.closed.contains(s));
    QCOMPARE(r.b->info(1).spent, 8'000'000U);
    QCOMPARE(r.b->spentToday(), 8'000'000U);
}

void tst_Ed3kProxyBuyer::pausedComesBackAtItsTime()
{
    Rig r;
    QSignalSpy phase(r.b.get(), &Buyer::phaseChanged);
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1)});
    const std::uint64_t s = r.st.streams[0];
    const std::uint64_t back = std::uint64_t(r.clock) + 40'000;
    r.status(s, 4, 10 * kPiece, 0, back);
    QCOMPARE(r.b->info(1).phase, Buyer::Phase::Paused);
    QCOMPARE(phase.last().at(3).toLongLong(), qint64(back));
    r.clock += 30'000;
    r.b->tick();
    QCOMPARE(r.st.requests.size(), 1U);
    r.clock += 10'001;
    r.b->tick();
    QCOMPARE(r.st.requests.size(), 2U);
    // BUSY without a hint: half an hour
    r.status(r.st.streams[1], 5, std::nullopt, 7, 0);
    r.clock += 1000;
    r.b->tick();
    QCOMPARE(r.st.requests.size(), 2U);
    r.clock += 900;
    r.b->tick();
    QCOMPARE(r.st.requests.size(), 3U);
}

void tst_Ed3kProxyBuyer::resumeSendsCommitmentsAndOwnPieces()
{
    Rig r;
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1)});
    const std::uint64_t s = r.st.streams[0];
    const std::uint64_t size = 3 * kPiece;
    r.status(s, 2, size);
    r.slot(s);
    r.commitOf(s, 0, 1, size);
    r.blocks(s, 0, size);
    r.commitOf(s, 1, 1, size);
    const QJsonObject saved = r.b->json(1);
    r.b->stop(1);
    QVERIFY(!r.b->active(1));
    // the next day, a new process: the proxy is known, asked without a search's answer
    Rig q;
    QVERIFY(q.b->start(5, kLink, 0, saved));
    QCOMPARE(q.st.requests.size(), 1U);
    const auto& req = q.st.requests[0];
    QCOMPARE(req.size.value(), size);
    QVERIFY(req.have.kind == ::ed3k::Have::Kind::Pieces);
    QCOMPARE(req.have.bits, (std::vector<std::uint8_t>{0x01}));
    QCOMPARE(req.commits.size(), 1U);   // the piece not here yet
    QCOMPARE(req.commits[0].index, 1U);
    QVERIFY(req.source.ep4.has_value());
    QCOMPARE(q.b->bytesHere(5), kPiece);
    QCOMPARE(q.b->heldFrom(5, 100), kPiece);
}

void tst_Ed3kProxyBuyer::theDailyCapStopsNewPieces()
{
    Buyer::Config c;
    c.maxPrice = 2'000'000;
    c.dayCap = 9'000'000;   // one piece at 2 credits per MiB (8), not two
    QTemporaryDir tmp;
    const QString state = tmp.filePath(QStringLiteral("hoster/proxy-buy.json"));
    Rig r(state, c);
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1)});
    const std::uint64_t s = r.st.streams[0];
    const std::uint64_t size = 3 * kPiece;
    r.status(s, 2, size);
    r.slot(s);
    QCOMPARE(r.askedPieces(s), (std::set<std::uint32_t>{0}));
    r.signedFor(1, 8'000'000);
    r.commitOf(s, 0, 1, size);
    r.blocks(s, 0, size);
    QCOMPARE(r.askedPieces(s), (std::set<std::uint32_t>{0}));
    QCOMPARE(r.b->info(1).phase, Buyer::Phase::SpendCap);
    // the next day it goes on
    r.clock += 86'400;
    r.b->tick();
    QCOMPARE(r.b->spentToday(), 0U);
    QVERIFY(r.b->info(1).phase != Buyer::Phase::SpendCap);
    // the spending is kept over a restart
    r.b->stop(1);
    QVERIFY(QFile::exists(state));
    Rig again(state, c);
    again.clock = 1'800'000'000;
    QCOMPARE(again.b->spentToday(), 8'000'000U);
}

void tst_Ed3kProxyBuyer::aLedgerOutagePausesAndGoesOn()
{
    Rig r;
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1)});
    const std::uint64_t s = r.st.streams[0];
    const std::uint64_t size = 12 * kPiece;
    r.status(s, 2, size);
    r.slot(s);
    const auto asked = r.askedPieces(s);
    QVERIFY(!asked.empty() && asked.size() < 12);
    r.wallet.ledgerDown = true;
    r.b->tick();
    QCOMPARE(r.b->info(1).phase, Buyer::Phase::LedgerDown);
    // what is under way still comes; then the stream closes, nothing new was asked
    QVERIFY(!r.st.closed.contains(s));
    for (const std::uint32_t i : asked) {
        r.commitOf(s, i, 1, size);
        r.blocks(s, i, size);
    }
    QCOMPARE(r.askedPieces(s), asked);
    QVERIFY(r.st.closed.contains(s));
    QCOMPARE(r.b->bytesHere(1), asked.size() * kPiece);
    r.b->tick();
    QCOMPARE(r.st.streams.size(), 1U);
    QCOMPARE(r.b->info(1).phase, Buyer::Phase::LedgerDown);
    // back: the same proxy, at once, with what is here
    r.wallet.ledgerDown = false;
    r.b->tick();
    QCOMPARE(r.st.streams.size(), 2U);
    QVERIFY(r.b->info(1).phase != Buyer::Phase::LedgerDown);
    // a start during an outage waits too
    Rig q;
    q.wallet.ledgerDown = true;
    q.wallet.balance.reset();
    QVERIFY(q.b->start(1, kLink, 0, {}));
    QCOMPARE(q.st.searches, 0);
    QCOMPARE(q.b->info(1).phase, Buyer::Phase::LedgerDown);
}

void tst_Ed3kProxyBuyer::aLedgerOutageLeavesANotResumableTurn()
{
    Rig r;
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1, 1'000'000, false)});
    const std::uint64_t s = r.st.streams[0];
    const std::uint64_t size = 12 * kPiece;
    r.status(s, 2, size, 0, 0, false);
    r.slot(s);
    const std::size_t before = r.askedPieces(s).size();
    r.wallet.ledgerDown = true;
    r.b->tick();
    QVERIFY(!r.st.closed.contains(s));
    r.commitOf(s, 0, 1, size);
    r.blocks(s, 0, size);
    QVERIFY(r.askedPieces(s).size() > before);   // ending the turn would lose the file
    // the proxy ends it: paused
    r.b->onEvent(::ed3k::Event{ev::QueueRank{s, 1, 0}});
    QCOMPARE(r.b->info(1).phase, Buyer::Phase::LedgerDown);
    QVERIFY(r.st.closed.contains(s));
}

void tst_Ed3kProxyBuyer::aSingleProxyIsCappedWithoutARoot()
{
    Buyer::Config c;
    c.rootlessCap = kPiece;
    Rig r({}, c);
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1)});
    // only one proxy of the two that answered: another search runs first
    const std::uint64_t s = r.st.streams[0];
    r.status(s, 2, 2 * kPiece);
    r.slot(s);
    QVERIFY(r.st.asked.empty());
    if (r.b->info(1).phase != Buyer::Phase::TooLarge) {
        r.found({});
        r.b->tick();
    }
    QCOMPARE(r.b->info(1).phase, Buyer::Phase::TooLarge);
    // two sites: compared, so bought
    Rig t({}, c);
    QVERIFY(t.b->start(1, kLink, 0, {}));
    t.found({Rig::offer(1, 1), Rig::offer(2, 2)});
    t.status(t.st.streams[0], 2, 2 * kPiece);
    t.status(t.st.streams[1], 2, 2 * kPiece);
    t.slot(t.st.streams[0]);
    QVERIFY(!t.st.asked.empty());
}

void tst_Ed3kProxyBuyer::ownSamplesReplaceProxySamples()
{
    Rig r;
    FakeOwn own;
    r.clock = 20000LL * 86'400;
    r.b->setOwn(&own);
    QSignalSpy whole(r.b.get(), &Buyer::whole);
    QSignalSpy lost(r.b.get(), &Buyer::piecesLost);
    const std::uint64_t size = kPiece;
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1)});
    const std::uint64_t s = r.st.streams[0];
    r.status(s, 2, size);
    r.slot(s);
    QVERIFY(own.fetched.empty());   // chosen after the commitment, and the piece
    r.commitOf(s, 0, 1, size);
    r.blocks(s, 0, size);
    QCOMPARE(own.fetched, (std::vector<std::uint32_t>{0}));
    QCOMPARE(whole.size(), 0);   // waits for it
    r.b->ownFetched(1, 0, key(2, 0), 20000, true, true);
    QCOMPARE(lost.size(), 1);
    QCOMPARE(whole.size(), 0);
    QVERIFY(r.b->droppedForGood(node(1)));
    // an honest one
    r.clock += 11 * 60;
    r.b->tick();
    r.found({Rig::offer(3, 3)});
    const std::uint64_t t = r.st.streams.back();
    QVERIFY(t != s);
    r.status(t, 2, size);
    r.slot(t);
    r.commitOf(t, 0, 2, size);
    r.blocks(t, 0, size);
    QCOMPARE(whole.size(), 1);   // piece 0 is compared already
    QVERIFY(r.b->info(1).proxies.back().ownSampled);
    QCOMPARE(r.b->info(1).ownChecked, 1);
    QCOMPARE(r.b->lateReceipts(), 0);   // no independent root
    // a failed fetch falls back; stop cancels a running one
    Rig f;
    FakeOwn o2;
    f.b->setOwn(&o2);
    f.clock = r.clock;
    QVERIFY(f.b->start(1, kLink, 0, {}));
    f.found({Rig::offer(1, 1), Rig::offer(2, 2)});
    f.status(f.st.streams[0], 2, 2 * kPiece);
    f.status(f.st.streams[1], 2, 2 * kPiece);
    f.slot(f.st.streams[0]);
    f.commitOf(f.st.streams[0], 0, 1, 2 * kPiece);
    f.blocks(f.st.streams[0], 0, 2 * kPiece);
    QCOMPARE(o2.fetched.size(), 1U);
    f.b->ownFailed(1);
    QCOMPARE(f.b->info(1).samplesOpen, 1);   // at the other proxy now
    f.clock += 31 * 60;
    f.b->stop(1);
    QCOMPARE(o2.cancelled, 0);
}

void tst_Ed3kProxyBuyer::ownSamplesLiftTheCap()
{
    Buyer::Config c;
    c.rootlessCap = kPiece;
    Rig r({}, c);
    FakeOwn own;
    r.clock = 20000LL * 86'400;
    r.b->setOwn(&own);
    const std::uint64_t size = 4 * kPiece;
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1)});
    r.found({});
    const std::uint64_t s = r.st.streams[0];
    r.status(s, 2, size);
    r.slot(s);
    QCOMPARE(r.askedPieces(s), (std::set<std::uint32_t>{0}));   // one, to compare
    r.commitOf(s, 0, 1, size);
    r.blocks(s, 0, size);
    r.b->tick();
    QCOMPARE(own.fetched.size(), 1U);
    QCOMPARE(r.askedPieces(s).size(), 1U);
    r.b->ownFetched(1, 0, key(1, 0), 20000, true, true);
    QVERIFY(r.askedPieces(s).size() > 1U);
    QVERIFY(r.b->info(1).phase != Buyer::Phase::TooLarge);
    r.b->stop(1);
    QCOMPARE(own.cancelled, 0);
}

void tst_Ed3kProxyBuyer::anOwnFetchDecidesOnARecord()
{
    // the proxy's file does not match the ALIAS record: which of the two is false
    for (const bool proxyLies : {true, false}) {
        Rig r;
        FakeOwn own;
        own.able = false;   // no sample before
        r.clock = 20000LL * 86'400;
        r.b->setOwn(&own);
        QSignalSpy verified(r.b.get(), &Buyer::verified);
        QSignalSpy lost(r.b.get(), &Buyer::piecesLost);
        const ::ed3k::Root root{key(5)};
        const std::uint64_t size = 2 * kPiece;
        QVERIFY(r.b->start(1, kLink, 0, {}));
        r.found({Rig::offer(1, 1)});
        const std::uint64_t s = r.st.streams[0];
        r.status(s, 2, size);
        r.slot(s);
        r.commitOf(s, 0, 1, size);
        r.blocks(s, 0, size);
        own.able = true;
        r.st.aliases = {{root, size, {::ed3k::NodeId{node(40)}}, 3}};
        r.clock += 31 * 60;
        r.b->tick();
        own.fetched.clear();
        r.b->ownFailed(1);   // the sample the tick started
        r.clock += 31 * 60;
        r.b->onEvent(::ed3k::Event{ev::AliasFound{std::uint32_t(r.st.lastAlias), 1}});
        ev::KadFound kf{};
        kf.lookup = r.st.lastSources;
        ::ed3k::Source other{};
        other.id = ::ed3k::NodeId{node(51)};
        other.ep4 = ::ed3k::Address::v4(203, 0, 113, 9, 1);
        kf.sources = {other};
        r.b->onEvent(::ed3k::Event{kf});
        r.b->onEvent(::ed3k::Event{ev::ProxyRootHashes{r.st.next - 1, root, size, ::ed3k::NodeId{node(51)}, {key(7, 0), key(7, 1)}}});
        QCOMPARE(verified.size(), 0);
        QCOMPARE(own.fetched, (std::vector<std::uint32_t>{0}));
        r.b->ownFetched(1, 0, proxyLies ? key(7, 0) : key(1, 0), 20000, true, true);
        QCOMPARE(verified.size(), proxyLies ? 1 : 0);
        QCOMPARE(lost.size(), proxyLies ? 1 : 0);
        QCOMPARE(r.b->droppedForGood(node(1)), proxyLies);
        // §6.3 "Publishing the link": a piece fetched before the root was proven is not enough,
        // another one is picked after it
        QVERIFY(!r.b->ownVouched(1));
        QCOMPARE(own.fetched.size(), proxyLies ? 2U : 1U);
        if (proxyLies) {
            r.b->ownFetched(1, own.fetched.back(), key(7, own.fetched.back()), 20000, true, true);
            QVERIFY(r.b->ownVouched(1));
            QCOMPARE(own.fetched.size(), 2U);   // one is enough
        }
    }
}

/// §6.3 "Publishing the link" of a whole file: the root is told once a piece picked after it is here.
void tst_Ed3kProxyBuyer::aLinkIsVouchedForAfterTheRoot()
{
    enum { Fits, Differs, Fails, Late, NoAccount };
    for (const int how : {Fits, Differs, Fails, Late, NoAccount}) {
        Rig r;
        FakeOwn own;
        own.able = false;
        r.clock = 20000LL * 86'400;
        r.b->setOwn(&own);
        QSignalSpy verified(r.b.get(), &Buyer::verified);
        const std::uint64_t size = 2 * kPiece;
        QVERIFY(r.b->start(1, kLink, 0, {}));
        r.found({Rig::offer(1, 1)});
        const std::uint64_t s = r.st.streams[0];
        r.status(s, 2, size);
        r.slot(s);
        r.piece(1, 0, 1, size);
        r.piece(1, 1, 1, size);
        r.b->verify(1);
        own.able = how != NoAccount;
        r.b->setRandom([](std::uint32_t n) { return n - 1; });
        const auto root = r.b->computedRoot(1);
        QVERIFY(root);
        r.st.aliases = {{*root, size, {::ed3k::NodeId{node(40)}}, 3}};
        r.b->onEvent(::ed3k::Event{ev::AliasFound{std::uint32_t(r.st.lastAlias), 1}});
        ev::KadFound kf{};
        kf.lookup = r.st.lastSources;
        ::ed3k::Source other{};
        other.id = ::ed3k::NodeId{node(51)};
        other.ep4 = ::ed3k::Address::v4(203, 0, 113, 9, 1);
        kf.sources = {other};
        r.b->onEvent(::ed3k::Event{kf});
        own.fetched.clear();
        r.b->onEvent(::ed3k::Event{ev::ProxyRootHashes{r.st.next - 1, *root, size, ::ed3k::NodeId{node(51)}, {key(1, 0), key(1, 1)}}});
        if (how == NoAccount) {
            QCOMPARE(verified.size(), 1);   // nothing to wait for
            QVERIFY(!r.b->ownVouched(1));
            continue;
        }
        QCOMPARE(own.fetched, (std::vector<std::uint32_t>{1}));   // the random one, not the first
        QCOMPARE(verified.size(), 0);
        r.b->verify(1);   // asked again meanwhile: no new search
        QCOMPARE(verified.size(), 0);
        if (how == Fits)
            r.b->ownFetched(1, 1, key(1, 1), 20000, true, true);
        else if (how == Differs)
            r.b->ownFetched(1, 1, key(8, 1), 20000, true, true);
        else if (how == Fails)
            r.b->ownFailed(1);
        else {
            r.clock += 121;
            r.b->tick();
            QCOMPARE(own.cancelled, 1);
        }
        QCOMPARE(verified.size(), 1);
        QCOMPARE(r.b->ownVouched(1), how == Fits);
        QVERIFY(!r.b->droppedForGood(node(1)));   // its pieces fit the root: the link changed, not the proxy
    }
}

void tst_Ed3kProxyBuyer::anotherSizeIsAnotherFile()
{
    Rig r;
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1), Rig::offer(2, 2)});
    r.status(r.st.streams[0], 2, 2 * kPiece);
    r.status(r.st.streams[1], 2, 2 * kPiece + 1);
    QVERIFY(r.st.closed.contains(r.st.streams[1]));
    QVERIFY(!r.st.closed.contains(r.st.streams[0]));
    // §8: replaced while nothing of it is here: the same stream goes on with the new size
    Rig n;
    QSignalSpy sized(n.b.get(), &Buyer::sized);
    QVERIFY(n.b->start(1, kLink, 0, {}));
    n.found({Rig::offer(1, 1)});
    n.status(n.st.streams[0], 2, 2 * kPiece);
    n.status(n.st.streams[0], 2, kPiece);
    QCOMPARE(sized.size(), 2);
    QVERIFY(!n.st.closed.contains(n.st.streams[0]));
    n.slot(n.st.streams[0]);
    QCOMPARE(n.askedPieces(n.st.streams[0]), (std::set<std::uint32_t>{0}));
}

void tst_Ed3kProxyBuyer::aRefusedSizeIsAskedAnew()
{
    // §4 REFUSED{SIZE}: nothing is here, so the file is the one the proxy's Check told
    Rig r;
    QSignalSpy sized(r.b.get(), &Buyer::sized);
    QVERIFY(r.b->start(1, kLink, 3 * kPiece, {}));
    r.found({Rig::offer(1, 1)});
    QCOMPARE(r.st.streams.size(), 1U);
    r.status(r.st.streams[0], 5, 2 * kPiece, 10);
    QCOMPARE(sized.size(), 1);
    QCOMPARE(sized[0][1].toULongLong(), 2 * kPiece);
    QVERIFY(r.st.closed.contains(r.st.streams[0]));
    QCOMPARE(r.st.streams.size(), 2U);
    // the size given up isn't taken back: two proxies don't send it round and round
    r.status(r.st.streams[1], 5, 3 * kPiece, 10);
    QCOMPARE(sized.size(), 1);
    QCOMPARE(r.st.streams.size(), 2U);
    QCOMPARE(r.b->info(1).proxies.size(), 1);
    // the own Check told the size: another one is another file
    Rig o;
    QSignalSpy other(o.b.get(), &Buyer::sized);
    QVERIFY(o.b->start(1, kLink, 3 * kPiece, {}));
    o.b->ownCheck(1, kLink, 3 * kPiece, {}, {});
    o.found({Rig::offer(1, 1)});
    o.status(o.st.streams[0], 5, 2 * kPiece, 10);
    QCOMPARE(other.size(), 0);
    QCOMPARE(o.st.streams.size(), 1U);
}

/// proxy.md §6.3: CHANGED where the own Check told a checksum: the same one still, and the download goes
/// on without that proxy; another one, or no Check, and it stops.
void tst_Ed3kProxyBuyer::changedIsCheckedFirst()
{
    const QString md5(32, u'a');
    for (const int how : {0, 1, 2}) {
        Rig r;
        int rechecks = 0;
        r.b->setRecheck([&](quint32) { ++rechecks; });
        QSignalSpy lost(r.b.get(), &Buyer::piecesLost);
        QVERIFY(r.b->start(1, kLink, 0, {}));
        r.b->ownCheck(1, kLink, 2 * kPiece, QStringLiteral("md5"), md5);
        r.foundAt("hoster.example", {Rig::offer(1, 1)});
        const std::uint64_t s = r.st.streams[0];
        r.status(s, 2, 2 * kPiece);
        r.slot(s);
        r.commitOf(s, 0, 1, 2 * kPiece);
        r.blocks(s, 0, 2 * kPiece);
        const std::uint64_t before = r.b->bytesHere(1);
        QCOMPARE(before, kPiece);
        r.status(s, 6, std::nullopt);
        QCOMPARE(rechecks, 1);
        QCOMPARE(lost.size(), 0);
        QVERIFY(r.b->info(1).phase != Buyer::Phase::Changed);
        if (how == 0)
            r.b->ownCheck(1, kLink, 2 * kPiece, QStringLiteral("md5"), md5);
        else if (how == 1)
            r.b->ownCheck(1, kLink, 2 * kPiece, QStringLiteral("md5"), QString(32, u'b'));
        r.clock += 200;
        r.b->tick();
        QCOMPARE(r.b->bytesHere(1), how == 0 ? before : 0U);
        QCOMPARE(lost.size(), how == 0 ? 0 : 1);
        QCOMPARE(r.b->info(1).phase == Buyer::Phase::Changed, how != 0);
        QCOMPARE(r.st.requests.size(), 1U);   // its store is gone: not asked again soon
    }
}

void tst_Ed3kProxyBuyer::changedIsNotBoughtAgain()
{
    Rig r;
    QSignalSpy lost(r.b.get(), &Buyer::piecesLost);
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1)});
    const std::uint64_t s = r.st.streams[0];
    r.status(s, 2, 2 * kPiece);
    r.slot(s);
    r.commitOf(s, 0, 1, 2 * kPiece);
    r.blocks(s, 0, 2 * kPiece);
    r.status(s, 6, std::nullopt);
    QCOMPARE(r.b->info(1).phase, Buyer::Phase::Changed);
    QCOMPARE(lost.size(), 1);
    r.clock += 100'000;
    r.b->tick();
    QCOMPARE(r.st.requests.size(), 1U);
}

void tst_Ed3kProxyBuyer::aBadProxyIsNeverAskedAgain()
{
    QTemporaryDir tmp;
    const QString state = tmp.filePath(QStringLiteral("hoster/proxy-buy.json"));
    Rig r(state);
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1)});
    const std::uint64_t s = r.st.streams[0];
    r.status(s, 2, 2 * kPiece);
    r.slot(s);
    r.commitOf(s, 0, 1, 2 * kPiece);
    r.blocks(s, 0, 2 * kPiece);
    r.b->onEvent(::ed3k::Event{ev::ProxyBad{s, 1}});
    QVERIFY(r.b->droppedForGood(node(1)));
    QCOMPARE(r.b->bytesHere(1), 0U);
    r.b->stop(1);
    Rig q(state);
    QVERIFY(q.b->droppedForGood(node(1)));
    QVERIFY(q.b->start(2, kLink, 0, {}));
    q.found({Rig::offer(1, 1), Rig::offer(2, 2)});
    QCOMPARE(q.st.requests.size(), 1U);
    QCOMPARE(q.st.requests[0].source.id.bytes, node(2));
    QFile f(state);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QVERIFY(f.readAll().contains("evidence"));
}

void tst_Ed3kProxyBuyer::independentRootTellsRootedAndLateReceipts()
{
    Rig r;
    QSignalSpy verified(r.b.get(), &Buyer::verified);
    const ::ed3k::Root root{key(5)};
    const std::uint64_t size = 2 * kPiece;
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1)});
    const std::uint64_t s = r.st.streams[0];
    r.status(s, 2, size);
    r.slot(s);
    r.commitOf(s, 0, 1, size);
    r.blocks(s, 0, size);
    // §6.4: an ALIAS record comes while it downloads
    r.st.aliases = {{root, size, {::ed3k::NodeId{node(40)}}, 3}};
    r.clock += 31 * 60;
    r.b->tick();
    QCOMPARE(r.st.aliasSearches, 1);
    r.b->onEvent(::ed3k::Event{ev::AliasFound{std::uint32_t(r.st.lastAlias), 1}});
    // sources: one at the proxy's site is not asked, the other is
    ev::KadFound kf{};
    kf.lookup = r.st.lastSources;
    ::ed3k::Source same{};
    same.id = ::ed3k::NodeId{node(50)};
    same.ep4 = ::ed3k::Address::v4(198, 51, 1, 99, 1);
    ::ed3k::Source other{};
    other.id = ::ed3k::NodeId{node(51)};
    other.ep4 = ::ed3k::Address::v4(203, 0, 113, 9, 1);
    kf.sources = {same, other};
    r.b->onEvent(::ed3k::Event{kf});
    QCOMPARE(r.st.hashFrom.size(), 1U);
    QCOMPARE(r.st.hashFrom[0].bytes, node(51));
    r.b->onEvent(::ed3k::Event{ev::ProxyRootHashes{r.st.next - 1, root, size, ::ed3k::NodeId{node(51)}, {key(1, 0), key(1, 1)}}});
    QCOMPARE(verified.size(), 1);
    QCOMPARE(r.st.rooted, (std::vector<std::uint64_t>{s}));
    QCOMPARE(r.b->lateReceipts(), 1);
    QVERIFY(r.st.late.empty());   // the proxy's stream is in use
    r.b->onEvent(::ed3k::Event{ev::StreamClosed{s, {}, std::nullopt, ::ed3k::Closed::Lost, 0}});
    r.b->stop(1);
    r.clock += 3700;
    r.b->tick();
    QCOMPARE(r.st.late, (std::vector<std::uint64_t>{kPiece}));
    r.b->onEvent(::ed3k::Event{ev::ProxyLateReceipt{r.st.next - 1, {}, true}});
    QCOMPARE(r.b->lateReceipts(), 0);
}

/// A proxy goes away in the middle of a piece: the piece is another one's to fetch, the download says
/// so, and the proxy is asked anew after the core's first try, with what it sent.
void tst_Ed3kProxyBuyer::aProxyThatWentAwayIsAskedAnew()
{
    constexpr std::uint32_t kNone = std::numeric_limits<std::uint32_t>::max();
    const std::uint64_t size = 4 * kPiece;
    Rig r;
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1)});
    const std::uint64_t s = r.streamOf(1);
    r.status(s, 2, size);
    r.slot(s);
    r.piece(1, 0, 1, size);
    QCOMPARE(r.b->info(1).phase, Buyer::Phase::Downloading);
    QVERIFY(r.b->fetching(1, 1));
    r.b->onEvent(::ed3k::Event{ev::QueueRank{s, kNone, 30}});
    QCOMPARE(r.b->info(1).phase, Buyer::Phase::Unreachable);
    QVERIFY(!r.b->fetching(1, 1));
    QCOMPARE(r.b->bytesHere(1), kPiece);
    r.clock += 40;
    r.b->tick();
    QVERIFY(!r.st.closed.contains(s));   // the core's own try
    r.clock += 11;
    r.b->tick();
    QVERIFY(r.st.closed.contains(s));
    const std::uint64_t again = r.streamOf(1);
    QVERIFY(again != s);
    QCOMPARE(r.st.requests.back().have.bits, (std::vector<std::uint8_t>{0x01}));
    QCOMPARE(r.b->info(1).phase, Buyer::Phase::Unreachable);
    // out of reach still: every minute, and Kad is asked whether it is elsewhere
    const int searches = r.st.searches;
    r.b->onEvent(::ed3k::Event{ev::StreamClosed{again, {}, std::nullopt, ::ed3k::Closed::Unreachable, 0}});
    QCOMPARE(r.b->info(1).phase, Buyer::Phase::Unreachable);
    r.clock += 61;
    r.b->tick();
    QVERIFY(r.streamOf(1) != again);
    r.clock += 120;
    r.b->tick();
    QVERIFY(r.st.searches > searches);
    // back: goes on
    r.status(r.streamOf(1), 2, size);
    r.slot(r.streamOf(1));
    QCOMPARE(r.b->info(1).phase, Buyer::Phase::Downloading);
    r.piece(1, 1, 1, size);
    QCOMPARE(r.b->bytesHere(1), 2 * kPiece);
}

/// The core's own try finds the proxy again: the same stream goes on.
void tst_Ed3kProxyBuyer::aLostStreamThatComesBackGoesOn()
{
    const std::uint64_t size = 4 * kPiece;
    Rig r;
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1)});
    const std::uint64_t s = r.streamOf(1);
    r.status(s, 2, size);
    r.slot(s);
    r.piece(1, 0, 1, size);
    r.b->onEvent(::ed3k::Event{ev::QueueRank{s, std::numeric_limits<std::uint32_t>::max(), 30}});
    r.clock += 32;
    r.status(s, 2, size);
    r.slot(s);
    QCOMPARE(r.b->info(1).phase, Buyer::Phase::Downloading);
    r.clock += 60;
    r.b->tick();
    QVERIFY(!r.st.closed.contains(s));
    r.piece(1, 1, 1, size);
    QCOMPARE(r.b->bytesHere(1), 2 * kPiece);
    // no position while the link is checked is no loss
    r.b->onEvent(::ed3k::Event{ev::QueueRank{s, std::numeric_limits<std::uint32_t>::max(), 1800}});
    r.clock += 60;
    r.b->tick();
    QVERIFY(!r.st.closed.contains(s));
}

void tst_Ed3kProxyBuyer::aliasOfAProxyIsNoProof()
{
    Rig r;
    QSignalSpy unverified(r.b.get(), &Buyer::unverified);
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.found({Rig::offer(1, 1)});
    const std::uint64_t s = r.st.streams[0];
    r.status(s, 2, kPiece);
    r.slot(s);
    r.commitOf(s, 0, 1, kPiece);
    r.blocks(s, 0, kPiece);
    r.b->verify(1);
    r.st.aliases = {{*r.b->computedRoot(1), kPiece, {::ed3k::NodeId{node(1)}}, 9}};   // published by the proxy itself
    r.b->onEvent(::ed3k::Event{ev::AliasFound{std::uint32_t(r.st.lastAlias), 1}});
    QCOMPARE(unverified.size(), 1);
    QCOMPARE(r.b->lateReceipts(), 0);
}

void tst_Ed3kProxyBuyer::aRecordOfTooFewSitesIsAHint()
{
    for (const int which : {0, 1, 2}) {   // two sites; then an own piece fits, or not
        Rig r;
        FakeOwn own;
        own.able = false;
        r.clock = 20000LL * 86'400;
        r.b->setOwn(&own);
        QSignalSpy verified(r.b.get(), &Buyer::verified);
        const ::ed3k::Root root{key(5)};
        const std::uint64_t size = 3 * kPiece;
        QVERIFY(r.b->start(1, kLink, 0, {}));
        r.found({Rig::offer(1, 1)});
        const std::uint64_t s = r.st.streams[0];
        r.status(s, 2, size);
        r.slot(s);
        r.piece(1, 0, 1, size);
        r.clock += 31 * 60;
        r.b->tick();
        own.able = which > 0;
        r.st.aliases = {{root, size, {::ed3k::NodeId{node(40)}}, 2}};
        r.b->onEvent(::ed3k::Event{ev::AliasFound{std::uint32_t(r.st.lastAlias), 1}});
        ev::KadFound kf{};
        kf.lookup = r.st.lastSources;
        ::ed3k::Source other{};
        other.id = ::ed3k::NodeId{node(51)};
        other.ep4 = ::ed3k::Address::v4(203, 0, 113, 9, 1);
        kf.sources = {other};
        r.b->onEvent(::ed3k::Event{kf});
        r.b->onEvent(::ed3k::Event{ev::ProxyRootHashes{r.st.next - 1, root, size, ::ed3k::NodeId{node(51)}, {key(1, 0), key(1, 1), key(1, 2)}}});
        QCOMPARE(verified.size(), 0);
        QVERIFY(r.st.rooted.empty());
        QCOMPARE(own.fetched.size(), which > 0 ? 1U : 0U);
        if (which > 0)
            r.b->ownFetched(1, 0, key(which == 1 ? 1 : 8, 0), 20000, true, true);
        QCOMPARE(verified.size(), which == 1 ? 1 : 0);
        QCOMPARE(r.b->lateReceipts(), which == 1 ? 1 : 0);
    }
    // no record of the link: one of its checksum, which needs an own piece
    Rig r;
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.b->ownCheck(1, kLink, kPiece, QStringLiteral("md5"), QString(32, QLatin1Char('a')));
    QCOMPARE(r.st.hashAliases, (std::vector<std::string>{"md5"}));
    r.b->ownCheck(1, kLink, kPiece, QStringLiteral("md5"), QString(32, QLatin1Char('a')));
    QCOMPARE(r.st.hashAliases.size(), 1U);
}

void tst_Ed3kProxyBuyer::mirrorsAreCombined()
{
    const QString mirror = QStringLiteral("https://other.example/f/abc");
    const QString md5 = QString(32, QLatin1Char('a'));
    const std::uint64_t size = 6 * kPiece;
    Rig r;
    std::map<::ed3k::Key32, int> guard;
    r.b->setBidGuard([&guard](const ::ed3k::Root& root, bool on) { guard[root.bytes] += on ? 1 : -1; });
    QSignalSpy whole(r.b.get(), &Buyer::whole);
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.b->setMirrors(1, {mirror});
    r.foundAt("hoster.example", {Rig::offer(1, 1)});
    QVERIFY(!r.st.lookups.contains("other.example"));   // nothing shows it yet
    QCOMPARE(r.b->info(1).mirrors.size(), 1U);
    QCOMPARE(r.b->info(1).mirrors[0].state, QStringLiteral("no"));
    r.b->ownCheck(1, kLink, size, QStringLiteral("md5"), md5);
    r.b->ownCheck(1, mirror, size, QStringLiteral("md5"), md5);
    QVERIFY(r.st.lookups.contains("other.example"));
    // node 1 sells both hosters: one stream
    r.foundAt("other.example", {Rig::offer(1, 1), Rig::offer(2, 2)});
    QCOMPARE(r.st.requests.size(), 2U);
    QCOMPARE(r.st.requests[1].link, mirror.toStdString());
    QVERIFY(r.st.requests[1].linkId == ::ed3k::proxyLinkId(mirror.toStdString())->first);
    r.status(r.streamOf(1), 2, size);
    r.slot(r.streamOf(1));
    r.piece(1, 0, 1, size);
    r.status(r.streamOf(2), 2, size);
    r.slot(r.streamOf(2));
    r.b->tick();
    QCOMPARE(r.askedPieces(r.streamOf(2)), (std::set<std::uint32_t>{0}));   // the compare piece
    QCOMPARE(r.b->info(1).mirrors[0].state, QStringLiteral("waiting"));
    r.piece(2, 0, 1, size);
    QVERIFY(r.askedPieces(r.streamOf(2)).size() > 1);
    QCOMPARE(r.b->info(1).mirrors[0].state, QStringLiteral("used"));
    QCOMPARE(r.b->info(1).mirrors[0].by, QStringLiteral("checksum"));
    for (int k = 0; k < 8 && whole.isEmpty(); ++k)
        for (const std::uint8_t n : {std::uint8_t(1), std::uint8_t(2)})
            for (const std::uint32_t i : r.askedPieces(r.streamOf(n)))
                r.piece(n, i, 1, size);
    QCOMPARE(whole.size(), 1);
    QVERIFY(!r.b->info(1).kadOnly);
    // §7.1: one late receipt per proxy, under a link it fetched
    r.b->independent(1);
    QCOMPARE(r.st.late.size(), 2U);
    QVERIFY(std::ranges::count(r.st.lateLinks, ::ed3k::proxyLinkId(mirror.toStdString())->first) == 1);
    r.b->stop(1);
    QCOMPARE(guard.size(), 2U);
    QVERIFY(std::ranges::all_of(guard, [](const auto& g) { return g.second == 0; }));
}

void tst_Ed3kProxyBuyer::kadMirrorsAreCheckedAtTheEnd()
{
    const QString mirror = QStringLiteral("https://other.example/f/abc");
    const std::uint64_t size = 2 * kPiece;
    Rig r;
    QVERIFY(r.b->start(1, kLink, 0, {}));
    r.b->setMirrors(1, {mirror});
    const ::ed3k::Root named{key(5)};
    r.record(kLink, named, size, 3);
    r.record(mirror, named, size, 3);
    r.foundAt("hoster.example", {Rig::offer(1, 1)});
    r.foundAt("other.example", {Rig::offer(2, 2)});
    r.status(r.streamOf(1), 2, size);
    r.status(r.streamOf(2), 2, size);
    r.slot(r.streamOf(1));
    r.piece(1, 0, 1, size);
    // the rest of its asks is void: the mirror takes it after the compare piece
    r.b->onEvent(::ed3k::Event{::ed3k::event::RangesVoid{r.streamOf(1), {kPiece}}});
    r.b->onEvent(::ed3k::Event{ev::QueueRank{r.streamOf(1), 5, 0}});
    r.slot(r.streamOf(2));
    r.piece(2, 0, 1, size);
    QCOMPARE(r.b->info(1).mirrors[0].by, QStringLiteral("kad"));
    r.piece(2, 1, 1, size);
    const auto info = r.b->info(1);
    QCOMPARE(info.mirrors[0].by, QString());   // the records are false: Kad pairs nothing any more
    QVERIFY(r.b->info(1).proxies.front().state != QStringLiteral("dropped"));
}

void tst_Ed3kProxyBuyer::aReplacedMirrorLeaves()
{
    const QString mirror = QStringLiteral("https://other.example/f/abc");
    const QString md5 = QString(32, QLatin1Char('a'));
    const std::uint64_t size = 8 * kPiece;
    for (const bool told : {true, false}) {
        Rig r;
        int rechecks = 0;
        r.b->setRecheck([&rechecks](quint32) { ++rechecks; });
        QSignalSpy lost(r.b.get(), &Buyer::piecesLost);
        QVERIFY(r.b->start(1, kLink, 0, {}));
        r.b->setMirrors(1, {mirror});
        r.b->ownCheck(1, kLink, size, QStringLiteral("md5"), md5);
        r.b->ownCheck(1, mirror, size, QStringLiteral("md5"), md5);
        r.foundAt("hoster.example", {Rig::offer(1, 1)});
        r.foundAt("other.example", {Rig::offer(2, 2)});
        r.status(r.streamOf(1), 2, size);
        r.status(r.streamOf(2), 2, size);
        r.slot(r.streamOf(1));
        r.piece(1, 0, 1, size);
        r.slot(r.streamOf(2));
        r.piece(2, 0, 1, size);
        const auto mine = r.askedPieces(r.streamOf(2));
        for (const std::uint32_t i : mine)
            if (i != 0)
                r.piece(2, i, 1, size);
        const std::uint64_t before = r.b->bytesHere(1);
        QVERIFY(before > kPiece);
        r.clock += 100;
        r.status(r.streamOf(1), 6, std::nullopt);
        QCOMPARE(rechecks, 1);
        QVERIFY(r.b->info(1).phase != Buyer::Phase::Changed);
        QCOMPARE(lost.size(), 0);   // until the Check of the mirror
        if (told)
            r.b->ownCheck(1, mirror, size, QStringLiteral("md5"), md5);
        r.clock += 200;
        r.b->tick();
        QCOMPARE(lost.size(), told ? 0 : 1);
        QCOMPARE(r.b->bytesHere(1), told ? before : before - kPiece);
        QVERIFY(!r.b->droppedForGood(node(1)));
    }
}

void tst_Ed3kProxyBuyer::theHoldFollowsTheRestAndTheBalance()
{
    Rig r;
    QVERIFY(r.b->start(1, kLink, 100ULL << 20, {}));
    QCOMPARE(r.st.holds, (std::vector<std::uint64_t>{100}));
    Rig big;
    QVERIFY(big.b->start(1, kLink, 100ULL << 30, {}));
    QCOMPARE(big.st.holds, (std::vector<std::uint64_t>{256}));
    // 72 % of the balance, shared by the proxies; 20 MiB at least
    Rig poor;
    Buyer::Config c;
    poor.wallet.balance = c.maxPrice * 200;   // 144 MiB within the 72 %
    QVERIFY(poor.b->start(1, kLink, 100ULL << 30, {}));
    QCOMPARE(poor.st.holds, (std::vector<std::uint64_t>{144 / std::uint64_t(c.maxProxies)}));
    Rig least;
    least.wallet.balance = c.maxPrice * 30;
    QVERIFY(least.b->start(1, kLink, 100ULL << 30, {}));
    QCOMPARE(least.st.holds, (std::vector<std::uint64_t>{20}));
    least.found({Rig::offer(1, 1), Rig::offer(2, 2)});
    QCOMPARE(least.st.requests.size(), 1U);   // one hold is all that fits
}

void tst_Ed3kProxyBuyer::lateReceiptsAreSpreadOverDays()
{
    // a saved file of 25 GiB from one proxy
    const std::uint64_t size = 25ULL << 30;
    Plan p;
    p.setSize(size);
    addProxy(p, 1, QStringLiteral("4:a"));
    p.proxy(node(1)).ep4 = QStringLiteral("198.51.100.7:5662");
    while (step(p, 1)) {
    }
    QVERIFY(p.whole());
    QTemporaryDir tmp;
    const QString state = tmp.filePath(QStringLiteral("s.json"));
    {
        Rig r(state);
        QVERIFY(r.b->start(1, kLink, 0, p.toJson(), {}, {}, true));
        r.b->independent(1);
        QCOMPARE(r.b->lateReceipts(), 3);
        QCOMPARE(r.st.late, (std::vector<std::uint64_t>{10ULL << 30}));
        // not taken: tried again, the others not before their day
        r.b->onEvent(::ed3k::Event{ev::ProxyLateReceipt{r.st.next - 1, {}, false}});
        QCOMPARE(r.b->lateReceipts(), 3);
        r.clock += 3700;
        r.b->tick();
        QCOMPARE(r.st.late.size(), 2U);
        r.b->onEvent(::ed3k::Event{ev::ProxyLateReceipt{r.st.next - 1, {}, true}});
        QCOMPARE(r.b->lateReceipts(), 2);
        r.b->tick();
        QCOMPARE(r.st.late.size(), 2U);
        r.b->stop(1);
    }
    Rig q(state);
    q.clock += 86'400 + 10;
    q.b->tick();
    QCOMPARE(q.st.late, (std::vector<std::uint64_t>{10ULL << 30}));
    q.b->onEvent(::ed3k::Event{ev::ProxyLateReceipt{q.st.next - 1, {}, true}});
    q.clock += 86'400;
    q.b->tick();
    QCOMPARE(q.st.late.back(), 5ULL << 30);
    q.b->onEvent(::ed3k::Event{ev::ProxyLateReceipt{q.st.next - 1, {}, true}});
    QCOMPARE(q.b->lateReceipts(), 0);
}

void tst_Ed3kProxyBuyer::publicLinkDropsTheLogin()
{
    QCOMPARE(Buyer::publicLink(QStringLiteral("https://me:pw@hoster.example/f/a#key")), QStringLiteral("https://hoster.example/f/a#key"));
    QVERIFY(Buyer::publicLink(QStringLiteral("ftp://hoster.example/f")).isEmpty());
    Rig r;
    QVERIFY(r.b->start(1, QStringLiteral("https://me:pw@hoster.example/f/a"), 0, {}));
    r.found({Rig::offer(1, 1)});
    QCOMPARE(r.st.requests.size(), 1U);
    QVERIFY(r.st.requests[0].link.find("pw") == std::string::npos);
}

void tst_Ed3kProxyBuyer::privateLinks()
{
    QVERIFY(linkLooksPrivate(QStringLiteral("https://a:b@h.example/f")));
    QVERIFY(linkLooksPrivate(QStringLiteral("https://h.example/f?PHPSESSID=1")));
    QVERIFY(linkLooksPrivate(QStringLiteral("https://h.example/f?auth_token=1")));
    QVERIFY(linkLooksPrivate(QStringLiteral("https://h.example/f?ref=9")));
    QVERIFY(!linkLooksPrivate(QStringLiteral("https://h.example/f?preface=9&id=7")));
    QVERIFY(!linkLooksPrivate(QStringLiteral("https://h.example/f/abc#key")));
}

void tst_Ed3kProxyBuyer::joinKeepsUnprovenFilesOutOfSharing()
{
    QTemporaryDir tmp;
    const QString cfg = tmp.filePath(QStringLiteral("cfg"));
    Ed3kSession session;
    QVERIFY(session.start(loopback(cfg)));
    Ed3kHosterJoin join(session, cfg);
    Rig r;
    join.setProxyBuyer(r.b.get());
    QStringList shared;
    QStringList held;
    join.setPublishedHook([&shared](const QStringList& f) { shared += f; });
    join.setHoldHook([&held](const QStringList& f, bool on) {
        for (const QString& x : f)
            on ? held.append(x) : void(held.removeAll(x));
    });
    Ed3kHosterPrefs prefs;
    join.setConfig(prefs, tmp.filePath(QStringLiteral("temp")), tmp.filePath(QStringLiteral("incoming")));
    join.start();
    const auto ids = join.addLinks(kLink);
    QCOMPARE(ids.size(), 1);
    QCOMPARE(join.setViaProxy(ids[0], true), QString());
    r.found({Rig::offer(1, 1)});
    const std::uint64_t s = r.st.streams[0];
    const std::uint64_t size = kPiece;
    r.status(s, 2, size);
    QCOMPARE(join.item(ids[0])->size, size);
    QCOMPARE(join.item(ids[0])->name, QStringLiteral("file.bin"));
    r.slot(s);
    QCOMPARE(join.item(ids[0])->state, Ed3kHosterJoin::State::Downloading);
    QCOMPARE(join.item(ids[0])->reason, Ed3kHosterJoin::Reason::ViaProxy);
    r.commitOf(s, 0, 1, size);
    r.blocks(s, 0, size, 'y');
    // whole; no hoster checksum, no ALIAS record: not proven
    QTRY_COMPARE(r.st.aliasSearches, 1);
    r.b->onEvent(::ed3k::Event{ev::AliasFound{std::uint32_t(r.st.lastAlias), 0}});
    QTRY_COMPARE(join.item(ids[0])->state, Ed3kHosterJoin::State::Complete);
    const auto item = *join.item(ids[0]);
    QVERIFY(item.unverified);
    QVERIFY(item.rootHex.isEmpty());
    QVERIFY(shared.isEmpty());
    QCOMPARE(held, QStringList{item.file});
    QVERIFY(join.sharedLinks(ids[0]).isEmpty());
    QFile f(item.file);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QCOMPARE(f.readAll(), QByteArray(qsizetype(size), 'y'));
    QVERIFY(join.proxyInfo(ids[0]).has_value());
    join.stop();
    join.setProxyBuyer(nullptr);
    // after a restart it is still unproven
    Ed3kHosterJoin again(session, cfg);
    QVERIFY(again.item(ids[0]).has_value());
    QVERIFY(again.item(ids[0])->unverified);
    QVERIFY(!again.item(ids[0])->verified);
}

void tst_Ed3kProxyBuyer::joinSwitchAndPersistence()
{
    QTemporaryDir tmp;
    const QString cfg = tmp.filePath(QStringLiteral("cfg"));
    Ed3kSession session;
    QVERIFY(session.start(loopback(cfg)));
    Ed3kHosterPrefs prefs;
    QString link = kLink;
    {
        Ed3kHosterJoin join(session, cfg);
        Rig r;
        join.setProxyBuyer(r.b.get());
        join.setConfig(prefs, tmp.filePath(QStringLiteral("temp")), tmp.filePath(QStringLiteral("incoming")));
        join.start();
        const auto id = join.addLinks(link).first();
        // off: refused
        prefs.proxyBuy = 0;
        join.setConfig(prefs, tmp.filePath(QStringLiteral("temp")), tmp.filePath(QStringLiteral("incoming")));
        QVERIFY(!join.setViaProxy(id, true).isEmpty());
        prefs.proxyBuy = 1;
        join.setConfig(prefs, tmp.filePath(QStringLiteral("temp")), tmp.filePath(QStringLiteral("incoming")));
        QCOMPARE(join.setViaProxy(id, true), QString());
        r.found({Rig::offer(1, 1)});
        const std::uint64_t s = r.st.streams[0];
        r.status(s, 2, 3 * kPiece);
        r.slot(s);
        r.commitOf(s, 0, 1, 3 * kPiece);
        r.blocks(s, 0, 3 * kPiece);
        QTRY_COMPARE(join.item(id)->done, kPiece);
        QCOMPARE(join.playFrom(id, 0).value(), kPiece);
        join.stop();
        join.setProxyBuyer(nullptr);
    }
    Ed3kHosterJoin join(session, cfg);
    Rig r;
    join.setProxyBuyer(r.b.get());
    join.setConfig(prefs, tmp.filePath(QStringLiteral("temp")), tmp.filePath(QStringLiteral("incoming")));
    join.start();
    QCOMPARE(join.items().size(), 1);
    const auto id = join.items().first().id;
    QVERIFY(join.item(id)->viaProxy);
    QCOMPARE(join.item(id)->done, kPiece);
    QTRY_COMPARE(r.st.requests.size(), 1U);   // the known proxy, with what came from it
    QCOMPARE(r.st.requests[0].have.bits, (std::vector<std::uint8_t>{0x01}));
    // by hand off again: the unverified bytes go
    QCOMPARE(join.setViaProxy(id, false), QString());
    QVERIFY(!join.item(id)->viaProxy);
    QCOMPARE(join.item(id)->done, 0U);
    QVERIFY(!r.b->active(id));
    join.stop();
    join.setProxyBuyer(nullptr);
}

void tst_Ed3kProxyBuyer::joinFetchesOwnSamples()
{
    QTemporaryDir tmp;
    const QString cfg = tmp.filePath(QStringLiteral("cfg"));
    Ed3kSession session;
    QVERIFY(session.start(loopback(cfg)));
    for (const bool lies : {false, true}) {
        FakeResolver res;
        const std::uint64_t size = 2 * kPiece + 1000;
        res.data = QByteArray(qsizetype(size), 'h');
        res.trafficLeft = 100 << 20;
        Rig r;
        Ed3kHosterJoin join(session, cfg + QString::number(lies));
        join.setResolver(&res);
        join.setProxyBuyer(r.b.get());
        Ed3kHosterPrefs prefs;
        Ed3kHosterAccount acc;
        acc.host = QStringLiteral("hoster.example");
        acc.user = QStringLiteral("u");
        acc.password = QStringLiteral("p");
        prefs.accounts = {acc};
        prefs.proxyBuy = 1;
        const QString temp = tmp.filePath(QStringLiteral("temp%1").arg(lies));
        join.setConfig(prefs, temp, tmp.filePath(QStringLiteral("incoming")));
        join.start();
        QTRY_VERIFY(join.ownAccount(acc.host) && join.ownAccount(acc.host)->premium);
        const auto id = join.addLinks(kLink).first();
        QCOMPARE(join.setViaProxy(id, true), QString());
        const auto cvOf = [&](std::uint32_t i, char c) {
            const QByteArray d(qsizetype(std::min(kPiece, size - i * kPiece)), c);
            return ::ed3k::proxyPieceCv(size, i, std::as_bytes(std::span{d.constData(), std::size_t(d.size())})).value();
        };
        r.clock = QDateTime::currentSecsSinceEpoch();
        r.found({Rig::offer(1, 1)});
        const std::uint64_t s = r.st.streams[0];
        r.status(s, 2, size);
        r.slot(s);
        ev::ProxyCommit c;
        c.stream = s;
        c.size = size;
        c.commit.index = 0;
        c.commit.day = std::uint32_t(r.clock / 86'400);
        c.commit.cv = cvOf(0, lies ? 'z' : 'h');
        c.commit.blocks = {key(1)};
        c.commit.sig = ::ed3k::Bytes(64);
        r.b->onEvent(::ed3k::Event{c});
        r.blocks(s, 0, size, lies ? 'z' : 'h');
        QTRY_COMPARE(res.opened, QStringList{kLink});
        if (lies) {
            QTRY_VERIFY(r.b->droppedForGood(node(1)));
            QTRY_COMPARE(join.item(id)->done, 0U);
        } else {
            QTRY_COMPARE(r.b->info(id).ownChecked, 1);
            QVERIFY(r.b->info(id).proxies.front().ownSampled);
            QCOMPARE(join.ownAccount(acc.host)->trafficLeft, qint64((100 << 20) - kPiece));
        }
        QVERIFY(!QFileInfo::exists(res.dirs.first()));   // its files are gone
        QCOMPARE(join.runningOpens(acc.host), 0);
        join.stop();
        join.setProxyBuyer(nullptr);
        join.setResolver(nullptr);
    }
    // the user's reserve holds; a hoster that starts over from 0 is not asked again
    FakeResolver res;
    res.data = QByteArray(qsizetype(2 * kPiece), 'h');
    res.trafficLeft = qint64(kPiece) + 5;
    Rig r;
    Ed3kHosterJoin join(session, cfg + QStringLiteral("r"));
    join.setResolver(&res);
    join.setProxyBuyer(r.b.get());
    Ed3kHosterPrefs prefs;
    Ed3kHosterAccount acc;
    acc.host = QStringLiteral("hoster.example");
    acc.user = QStringLiteral("u");
    acc.password = QStringLiteral("p");
    acc.proxyReserve = 6;
    prefs.accounts = {acc};
    join.setConfig(prefs, tmp.filePath(QStringLiteral("tempr")), tmp.filePath(QStringLiteral("incoming")));
    join.start();
    QTRY_VERIFY(join.ownAccount(acc.host) && join.ownAccount(acc.host)->premium);
    const auto id = join.addLinks(kLink).first();
    QCOMPARE(join.setViaProxy(id, true), QString());
    r.found({Rig::offer(1, 1)});
    const std::uint64_t s = r.st.streams[0];
    r.status(s, 2, 2 * kPiece);
    r.slot(s);
    r.commitOf(s, 0, 1, 2 * kPiece);
    r.blocks(s, 0, 2 * kPiece);
    QTest::qWait(50);
    QVERIFY(res.opened.isEmpty());
    join.stop();
    join.setProxyBuyer(nullptr);
    join.setResolver(nullptr);
}

void tst_Ed3kProxyBuyer::joinGoesOnWithAMirror()
{
    QTemporaryDir tmp;
    const QString cfg = tmp.filePath(QStringLiteral("cfg"));
    Ed3kSession session;
    QVERIFY(session.start(loopback(cfg)));
    Ed3kHosterJoin join(session, cfg);
    Rig r;
    join.setProxyBuyer(r.b.get());
    join.setConfig(Ed3kHosterPrefs{}, tmp.filePath(QStringLiteral("temp")), tmp.filePath(QStringLiteral("incoming")));
    join.start();
    const QString mirror = QStringLiteral("https://other.example/f/abc");
    const auto ids = join.addMirrored({{kLink, mirror}});
    QCOMPARE(ids.size(), 1);
    const quint32 id = ids.first();
    QVERIFY(!join.item(id)->mirrors.isEmpty());
    const QString first = join.item(id)->url;
    QCOMPARE(join.setViaProxy(id, true), QString());
    r.foundAt(QUrl(first).host().toStdString(), {});   // nobody sells the first hoster
    QTRY_VERIFY_WITH_TIMEOUT(join.item(id)->url != first, 10'000);
    QVERIFY(join.item(id)->viaProxy);
    QVERIFY(join.item(id)->mirrors.isEmpty());
    // the last one stays
    r.foundAt(QUrl(join.item(id)->url).host().toStdString(), {});
    QTest::qWait(1500);
    QVERIFY(join.item(id)->url != first);
    join.stop();
    join.setProxyBuyer(nullptr);
}

void tst_Ed3kProxyBuyer::joinTakesNoCrcAsProof()
{
    QTemporaryDir tmp;
    for (const bool crc : {true, false}) {
        const QString cfg = tmp.filePath(QStringLiteral("cfg%1").arg(crc));
        Ed3kSession session;
        QVERIFY(session.start(loopback(cfg)));
        FakeResolver res;
        res.data = QByteArray(qsizetype(kPiece), 'y');
        QFile f(tmp.filePath(QStringLiteral("f")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(res.data);
        f.close();
        res.hashType = crc ? QStringLiteral("crc32") : QStringLiteral("md5");
        res.hash = Ed3kHosterJoin::fileDigest(f.fileName(), res.hashType);
        Ed3kHosterJoin join(session, cfg);
        Rig r;
        join.setResolver(&res);
        join.setProxyBuyer(r.b.get());
        join.setConfig(Ed3kHosterPrefs{}, tmp.filePath(QStringLiteral("temp%1").arg(crc)), tmp.filePath(QStringLiteral("incoming")));
        join.start();
        const auto id = join.addLinks(kLink).first();
        QCOMPARE(join.setViaProxy(id, true), QString());
        r.foundAt("hoster.example", {Rig::offer(1, 1)});
        QTest::qWait(50);   // the own Check
        const std::uint64_t s = r.streamOf(1);
        r.status(s, 2, kPiece);
        r.slot(s);
        r.commitOf(s, 0, 1, kPiece);
        r.blocks(s, 0, kPiece, 'y');
        if (crc) {
            QTRY_VERIFY(r.st.aliasSearches > 0);   // it matched, and proves nothing
            r.b->onEvent(::ed3k::Event{ev::AliasFound{std::uint32_t(r.st.lastAlias), 0}});
        }
        QTRY_COMPARE(join.item(id)->state, Ed3kHosterJoin::State::Complete);
        QCOMPARE(join.item(id)->unverified, crc);
        QCOMPARE(join.sharedLinks(id).isEmpty(), crc);
        QCOMPARE(r.b->lateReceipts(), crc ? 0 : 1);
        join.stop();
        join.setProxyBuyer(nullptr);
        join.setResolver(nullptr);
    }
}

QTEST_GUILESS_MAIN(tst_Ed3kProxyBuyer)
#include "tst_Ed3kProxyBuyer.moc"
