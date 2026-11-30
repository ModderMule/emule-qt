/// @file tst_PowerShare.cpp
/// @brief Tests for transfer/PowerShare, files/SourceAvailability and files/AvailabilityLookup.

#include "TestHelpers.h"
#include "app/AppContext.h"
#include "client/ClientCredits.h"
#include "client/UpDownClient.h"
#include "files/AvailabilityLookup.h"
#include "files/KnownFile.h"
#include "files/KnownFileList.h"
#include "files/SharedFileList.h"
#include "files/SourceAvailability.h"
#include "kademlia/KadSearch.h"
#include "kademlia/Kademlia.h"
#include "prefs/Preferences.h"
#include "transfer/PowerShare.h"
#include "transfer/UploadQueue.h"
#include "utils/Opcodes.h"
#include "utils/SafeFile.h"

#include <QScopeGuard>
#include <QTest>

#include <ctime>
#include <optional>
#include <set>

using namespace eMule;

namespace {

constexpr int64 kNow = 1'800'000'000;
constexpr int64 kHour = 3600;

SourceAvailability::Answer answer(uint32 sources, uint32 complete, int64 at = kNow)
{
    return {static_cast<uint32>(at), static_cast<uint32>(at), sources, complete};
}

/// A lookup whose networks the test plays.
struct FakeNet {
    bool server = true;
    bool kad = true;
    int serverAsks = 0;
    int kadAsks = 0;
    AvailabilityLookup::ServerDone serverDone;
    AvailabilityLookup::KadDone kadDone;

    AvailabilityLookup::Backend backend()
    {
        AvailabilityLookup::Backend b;
        b.serverReady = [this] { return server; };
        b.kadReady = [this] { return kad; };
        b.askServer = [this](const QByteArray&, uint64, AvailabilityLookup::ServerDone done) -> std::function<void()> {
            ++serverAsks;
            serverDone = std::move(done);
            return [] {};
        };
        b.askKad = [this](const QByteArray&, uint64, AvailabilityLookup::KadDone done) -> std::function<void()> {
            ++kadAsks;
            kadDone = std::move(done);
            return [] {};
        };
        return b;
    }
};

/// One shared file and a requester waiting for it.
class Env {
public:
    Env()
        : shared(&known)
    {
        theApp.sharedFileList = &shared;
        file = new KnownFile();
        uint8 hash[16];
        std::memset(hash, 0x77, sizeof(hash));
        file->setFileHash(hash);
        file->setFileName(QStringLiteral("release.bin"));
        file->setFileSize(1000);
        file->setPowerShareOverride(static_cast<int>(PowerShareMode::Auto));
        shared.safeAddKFile(file);
        queue.setSharedFileList(&shared);

        // more than the empty queue's free slots take
        for (int i = 0; i < 2; ++i) {
            auto& c = clients.emplace_back(std::make_unique<UpDownClient>());
            c->setUserAddress(Address::fromString(QStringLiteral("10.0.%1.1").arg(i + 1)));
            c->setUserPort(4662);
            uint8 user[16]{};
            user[0] = static_cast<uint8>(i + 1);
            c->setUserHash(user);
            credits.push_back(std::make_unique<ClientCredits>(user));
            c->setCredits(credits.back().get());
            c->setUploadFileID(file);
            c->setReqUpFileId(hash);
            queue.addClientToQueue(c.get());
        }
    }
    ~Env() { theApp.sharedFileList = prevShared; }

    SharedFileList* prevShared = theApp.sharedFileList;
    KnownFileList known;
    SharedFileList shared;
    UploadQueue queue;
    KnownFile* file = nullptr;
    std::vector<std::unique_ptr<ClientCredits>> credits;
    std::vector<std::unique_ptr<UpDownClient>> clients;
};

} // namespace

class tst_PowerShare : public QObject {
    Q_OBJECT

private slots:
    void offByDefault();
    void rule_hysteresisAndCopies();
    void rule_unknownIsNotRare();
    void estimate_takesTheHighestNotTheSum();
    void estimate_kadPartialHoldersAreNotComplete();
    void estimate_oldAnswersAreUnknown();
    void availability_roundTrip();
    void knownFile_tagsRoundTrip();
    void knownFile_modeOverridesTheOptions();
    void localView_needsAReport();
    void evaluate_holdsItsState();
    void evaluate_waitsForTheCount();
    void evaluate_guessHasNoSayInTheFirstCount();
    void lookup_noneCompleteWhereWePublished();
    void lookup_onlyConnectedNetworks();
    void lookup_oncePerTwelveHours();
    void lookup_noAnswerStaysUnknown();
    void lookup_onlyForAutomaticFiles();
    void lookup_timesOut();
    void kadCount_distinctSourcesNoneAdded();
};

void tst_PowerShare::offByDefault()
{
    // Nothing gets PowerShare until the user says so
    QCOMPARE(thePrefs.powerShareMode(), 0u);
    KnownFile file;
    QCOMPARE(file.powerShareOverride(), kPowerShareDefault);
    QCOMPARE(file.powerShareMode(), PowerShareMode::Off);
    QVERIFY(!file.isPowerShared());
    file.setPowerShareAutoOn(true, 1);
    QVERIFY(!file.isPowerShared());
}

void tst_PowerShare::rule_hysteresisAndCopies()
{
    const PowerShareRule r{2, 5, 3};
    QVERIFY(r.wanted(false, 2, 0.0));
    QVERIFY(!r.wanted(false, 3, 0.0));   // not on yet: stays off
    QVERIFY(r.wanted(true, 4, 0.0));     // on: stays on
    QVERIFY(!r.wanted(true, 5, 0.0));
    QVERIFY(!r.wanted(true, 1, 3.0));    // copies end it whatever the sources
    QVERIFY(r.wanted(true, 1, 2.99));
    // limits the wrong way round leave no gap to flip in
    const PowerShareRule inverted{5, 2, 0};
    QVERIFY(inverted.wanted(true, 5, 0.0));
    QVERIFY(!inverted.wanted(true, 6, 0.0));
}

void tst_PowerShare::rule_unknownIsNotRare()
{
    QVERIFY((PowerShareRule{2, 5, 3}.wanted(false, std::nullopt, 1.0)));
    QVERIFY((!PowerShareRule{2, 5, 3}.wanted(true, std::nullopt, 3.0)));
    // nothing would ever end it
    QVERIFY((!PowerShareRule{2, 5, 0}.wanted(false, std::nullopt, 0.0)));
}

void tst_PowerShare::estimate_takesTheHighestNotTheSum()
{
    SourceAvailability a;
    QVERIFY(!a.estimate({}, kNow));
    QCOMPARE(a.estimate({3, 0}, kNow), 3u);
    a.server = answer(6, 4);
    QCOMPARE(a.estimate({3, 0}, kNow), 4u);
    QCOMPARE(a.estimate({7, 0}, kNow), 7u);
    a.server = {};
    a.kad = answer(5, 0);
    QCOMPARE(a.estimate({3, 0}, kNow), 5u);
}

void tst_PowerShare::estimate_kadPartialHoldersAreNotComplete()
{
    SourceAvailability a;
    a.kad = answer(50, 0);
    // a hot release: our requesters are Kad's other holders
    QCOMPARE(a.estimate({std::nullopt, 48}, kNow), 2u);
    QCOMPARE(a.estimate({std::nullopt, 90}, kNow), 1u);   // we are one at least
    // the server's share: a tenth complete
    a.server = answer(20, 2);
    QCOMPARE(a.estimate({}, kNow), 5u);
    // too few sources on the server for a share
    a.server = answer(1, 1);
    QCOMPARE(a.estimate({}, kNow), 50u);
}

void tst_PowerShare::estimate_oldAnswersAreUnknown()
{
    SourceAvailability a;
    a.server = answer(9, 9, kNow - 37 * kHour);
    QVERIFY(!a.estimate({}, kNow));
    a.server = answer(9, 9, kNow - 35 * kHour);
    QCOMPARE(a.estimate({}, kNow), 9u);

    QVERIFY(SourceAvailability::due({}, kNow));
    QVERIFY(!SourceAvailability::due(answer(0, 0, kNow - 12 * kHour + 1), kNow));
    QVERIFY(SourceAvailability::due(answer(0, 0, kNow - 12 * kHour), kNow));
    QVERIFY(SourceAvailability::due(answer(0, 0, kNow + kHour), kNow));   // clock set back
}

void tst_PowerShare::availability_roundTrip()
{
    SourceAvailability a;
    QVERIFY(a.isEmpty());
    a.server = answer(6, 4);
    a.kad = answer(11, 0, kNow - 5);
    QByteArray blob;
    a.serialize(blob);
    SourceAvailability b;
    QVERIFY(b.deserialize(blob));
    QCOMPARE(b.server.complete, 4u);
    QCOMPARE(b.kad.sources, 11u);
    QCOMPARE(b.kad.askedAt, a.kad.askedAt);
    QVERIFY(!b.deserialize(blob.left(10)));
    QVERIFY(b.isEmpty());
}

void tst_PowerShare::knownFile_tagsRoundTrip()
{
    KnownFile file;
    file.setFileName(QStringLiteral("x.bin"));
    file.setFileSize(1000);
    uint8 hash[16]{1, 2, 3};
    file.setFileHash(hash);
    file.setPowerShareOverride(static_cast<int>(PowerShareMode::Auto));
    SourceAvailability a;
    a.server = answer(6, 4);
    file.setSourceAvailability(a);
    SafeMemFile mem;
    QVERIFY(file.writeToFile(mem));
    mem.seek(0, 0);
    KnownFile back;
    QVERIFY(back.loadFromFile(mem));
    QCOMPARE(back.powerShareOverride(), static_cast<int>(PowerShareMode::Auto));
    QCOMPARE(back.sourceAvailability().server.complete, 4u);
    QCOMPARE(back.fileName(), file.fileName());

    // an explicit Off is not the default
    file.setPowerShareOverride(static_cast<int>(PowerShareMode::Off));
    SafeMemFile off;
    QVERIFY(file.writeToFile(off));
    off.seek(0, 0);
    KnownFile backOff;
    QVERIFY(backOff.loadFromFile(off));
    QCOMPARE(backOff.powerShareOverride(), static_cast<int>(PowerShareMode::Off));
}

void tst_PowerShare::knownFile_modeOverridesTheOptions()
{
    const auto restore = qScopeGuard([] { thePrefs.setPowerShareMode(0); });
    KnownFile file;
    thePrefs.setPowerShareMode(1);
    QVERIFY(file.isPowerShared());
    file.setPowerShareOverride(static_cast<int>(PowerShareMode::Off));
    QVERIFY(!file.isPowerShared());
    file.setPowerShareOverride(static_cast<int>(PowerShareMode::Auto));
    QVERIFY(!file.isPowerShared());
    file.setPowerShareAutoOn(true, 1);
    QVERIFY(file.isPowerShared());
    file.setPowerShareOverride(99);
    QCOMPARE(file.powerShareOverride(), kPowerShareDefault);
}

void tst_PowerShare::localView_needsAReport()
{
    Env env;
    // completeSourcesCount() says 1 by default; nobody told us that
    QVERIFY(!env.file->localSourceView().complete);
}

void tst_PowerShare::evaluate_holdsItsState()
{
    Env env;
    const PowerShareRule r{2, 5, 3};
    constexpr uint64 t = 1'000'000;
    PowerShare::evaluate(*env.file, r, t - 2, kNow);
    QVERIFY(env.file->isPowerShared());   // unknown, nothing uploaded yet

    // a guess gives way to the first count at once
    SourceAvailability a;
    a.server = answer(9, 9);
    env.file->setSourceAvailability(a);
    PowerShare::evaluate(*env.file, r, t - 1, kNow);
    QVERIFY(!env.file->isPowerShared());
    env.file->setPowerShareAutoOn(true, t);   // as by a count
    PowerShare::evaluate(*env.file, r, t + PowerShare::kHoldMs - 1, kNow);
    QVERIFY(env.file->isPowerShared());
    PowerShare::evaluate(*env.file, r, t + PowerShare::kHoldMs, kNow);
    QVERIFY(!env.file->isPowerShared());

    // the copies limit does not wait
    a.server = answer(1, 1);
    env.file->setSourceAvailability(a);
    PowerShare::evaluate(*env.file, r, t + 2 * PowerShare::kHoldMs, kNow);
    QVERIFY(env.file->isPowerShared());
    env.file->statistic.setAllTimeTransferred(3000);
    PowerShare::evaluate(*env.file, r, t + 2 * PowerShare::kHoldMs + 1, kNow);
    QVERIFY(!env.file->isPowerShared());
}

void tst_PowerShare::evaluate_waitsForTheCount()
{
    Env env;
    FakeNet net;
    PowerShare ps(&env.queue, &env.shared, std::make_unique<AvailabilityLookup>(net.backend()));
    ps.process(1'000'000, kNow);
    QVERIFY(!env.file->isPowerShared());   // the lookup was due: no guess
    net.serverDone(AvailabilityLookup::ServerCount{1, 1});
    QTRY_VERIFY(env.file->sourceAvailability().server.answeredAt != 0);
    ps.process(1'000'000 + PowerShare::kEvaluateMs, kNow + 10);
    QVERIFY(!env.file->isPowerShared());   // rare on the server, but Kad is still asked
    net.kadDone(std::nullopt);
    QCoreApplication::processEvents();
    // real time: the answers are stamped with it
    ps.process(1'000'000 + 2 * PowerShare::kEvaluateMs, kNow + 20);
    QVERIFY(env.file->isPowerShared());

    // nothing connected: the guess
    Env alone;
    FakeNet off;
    off.server = off.kad = false;
    PowerShare ps2(&alone.queue, &alone.shared, std::make_unique<AvailabilityLookup>(off.backend()));
    ps2.process(1'000'000, kNow);
    QVERIFY(alone.file->isPowerShared());
}

void tst_PowerShare::evaluate_guessHasNoSayInTheFirstCount()
{
    Env env;
    const PowerShareRule r{2, 5, 3};
    PowerShare::evaluate(*env.file, r, 1'000'000, kNow);
    QVERIFY(env.file->isPowerShared() && env.file->powerShareGuessed());
    SourceAvailability a;
    a.server = answer(3, 3);   // between the limits: not enough to switch on
    env.file->setSourceAvailability(a);
    PowerShare::evaluate(*env.file, r, 1'000'001, kNow);
    QVERIFY(!env.file->isPowerShared());

    Env rare;
    PowerShare::evaluate(*rare.file, r, 1'000'000, kNow);
    a.server = answer(1, 1);
    rare.file->setSourceAvailability(a);
    PowerShare::evaluate(*rare.file, r, 1'000'001, kNow);
    QVERIFY(rare.file->isPowerShared() && !rare.file->powerShareGuessed());
}

void tst_PowerShare::lookup_noneCompleteWhereWePublished()
{
    Env env;
    env.file->setPublishedED2K(true);
    FakeNet net;
    net.kad = false;
    PowerShare ps(&env.queue, &env.shared, std::make_unique<AvailabilityLookup>(net.backend()));
    ps.process(1'000'000, kNow);
    net.serverDone(AvailabilityLookup::ServerCount{9, 0});
    QCoreApplication::processEvents();
    QCOMPARE(env.file->sourceAvailability().server.answeredAt, 0u);
}

void tst_PowerShare::lookup_onlyConnectedNetworks()
{
    Env env;
    FakeNet net;
    net.server = false;
    PowerShare ps(&env.queue, &env.shared, std::make_unique<AvailabilityLookup>(net.backend()));
    ps.process(1'000'000, kNow);
    QCOMPARE(net.serverAsks, 0);
    QCOMPARE(net.kadAsks, 1);
    // not asked: not charged for 12 h
    QCOMPARE(env.file->sourceAvailability().server.askedAt, 0u);
    QCOMPARE(env.file->sourceAvailability().kad.askedAt, static_cast<uint32>(kNow));

    // the server comes up later: only it is asked
    net.kadDone(AvailabilityLookup::KadCount{4, true});
    QTRY_VERIFY(env.file->sourceAvailability().kad.answeredAt != 0);
    QCOMPARE(env.file->sourceAvailability().kad.sources, 5u);   // and us
    net.server = true;
    ps.process(1'000'000 + PowerShare::kLookupPaceMs, kNow + 60);
    QCOMPARE(net.serverAsks, 1);
    QCOMPARE(net.kadAsks, 1);
    net.serverDone(AvailabilityLookup::ServerCount{3, 2});
    QTRY_VERIFY(env.file->sourceAvailability().server.answeredAt != 0);
    QCOMPARE(env.file->sourceAvailability().server.complete, 3u);   // not published there: plus us
}

void tst_PowerShare::lookup_oncePerTwelveHours()
{
    Env env;
    FakeNet net;
    PowerShare ps(&env.queue, &env.shared, std::make_unique<AvailabilityLookup>(net.backend()));
    uint64 ms = 1'000'000;
    ps.process(ms, kNow);
    net.serverDone(AvailabilityLookup::ServerCount{1, 1});
    net.kadDone(std::nullopt);
    QTRY_VERIFY(env.file->sourceAvailability().server.answeredAt != 0);
    QCoreApplication::processEvents();
    for (int64 h = 1; h < 12; ++h)
        ps.process(ms += 3'600'000, kNow + h * kHour);
    QCOMPARE(net.serverAsks, 1);
    QCOMPARE(net.kadAsks, 1);   // no answer is an ask all the same
    ps.process(ms += 3'600'000, kNow + 12 * kHour);
    QCOMPARE(net.serverAsks, 2);
    QCOMPARE(net.kadAsks, 2);
}

void tst_PowerShare::lookup_noAnswerStaysUnknown()
{
    Env env;
    FakeNet net;
    PowerShare ps(&env.queue, &env.shared, std::make_unique<AvailabilityLookup>(net.backend()));
    ps.process(1'000'000, kNow);
    net.serverDone(std::nullopt);
    net.kadDone(std::nullopt);
    QCoreApplication::processEvents();
    QVERIFY(!env.file->sourceAvailability().estimate({}, kNow));
}

void tst_PowerShare::lookup_onlyForAutomaticFiles()
{
    Env env;
    FakeNet net;
    PowerShare ps(&env.queue, &env.shared, std::make_unique<AvailabilityLookup>(net.backend()));
    env.file->setPowerShareOverride(kPowerShareDefault);   // off in the options
    ps.process(1'000'000, kNow);
    env.file->setPowerShareOverride(static_cast<int>(PowerShareMode::On));
    ps.process(2'000'000, kNow);
    // copies already end it: the sources do not matter
    env.file->setPowerShareOverride(static_cast<int>(PowerShareMode::Auto));
    env.file->statistic.setAllTimeTransferred(3000);
    ps.process(3'000'000, kNow);
    QCOMPARE(net.serverAsks + net.kadAsks, 0);
}

void tst_PowerShare::lookup_timesOut()
{
    FakeNet net;
    AvailabilityLookup lookup(net.backend());
    int answers = 0;
    connect(&lookup, &AvailabilityLookup::serverAnswered, this, [&] { ++answers; });
    QVERIFY(lookup.start(QByteArray(16, 'x'), 1000, true, false, 5).server);
    QVERIFY(lookup.isBusy());
    QVERIFY(!lookup.start(QByteArray(16, 'y'), 1000, true, true, 5).server);
    lookup.expire(5 + AvailabilityLookup::kTimeoutMs);
    QVERIFY(!lookup.isBusy());
    net.serverDone(AvailabilityLookup::ServerCount{1, 1});   // too late
    QCoreApplication::processEvents();
    QCOMPARE(answers, 0);
}

void tst_PowerShare::kadCount_distinctSourcesNoneAdded()
{
    int sources = 0;
    kad::Kademlia::setKadSourceResultCallback([&sources](const auto&) { ++sources; });
    std::optional<std::size_t> got;
    {
        kad::Search search;
        search.setSearchType(kad::SearchType::File);
        search.setSourceCount(1000, [&got](const std::set<kad::UInt128>& ids) { got = ids.size(); });
        const auto tags = [](uint32 type) {
            kad::TagList t;
            t.emplace_back(FT_SOURCETYPE, type);
            return t;
        };
        auto open = tags(1);
        auto buddy = tags(3);
        auto unused = tags(2);
        search.processResultFile(kad::UInt128(1u), open);
        search.processResultFile(kad::UInt128(1u), open);   // stored on several nodes
        search.processResultFile(kad::UInt128(2u), buddy);
        search.processResultFile(kad::UInt128(3u), unused);
        QCOMPARE(search.getAnswers(), 2u);
        QVERIFY(!got);
    }
    kad::Kademlia::setKadSourceResultCallback(nullptr);
    QCOMPARE(got, std::size_t{2});
    QCOMPARE(sources, 0);
}

QTEST_MAIN(tst_PowerShare)
#include "tst_PowerShare.moc"
