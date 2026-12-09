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
#include "utils/TimeUtils.h"

#include <QScopeGuard>
#include <QTest>

#include <cstdlib>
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
    bool ed3k = false;
    int ed3kAsks = 0;
    AvailabilityLookup::Ed3kDone ed3kDone;
    std::vector<PowerShareEd3k::Requester> ed3kRequesters;

    PowerShareEd3k ed3kSide()
    {
        PowerShareEd3k s;
        s.requesters = [this] { return ed3kRequesters; };
        s.ready = [this](const QByteArray&) { return ed3k; };
        s.ask = [this](const QByteArray&, uint64, AvailabilityLookup::Ed3kDone done) -> std::function<void()> {
            ++ed3kAsks;
            ed3kDone = std::move(done);
            return [] {};
        };
        return s;
    }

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
    void knownFile_autoStateKeptWithTheQueue();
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
    void keywords_parsed();
    void keywords_onlyMatchingFilesInAutomatic();
    void keywords_changedListEndsItAtOnce();
    void keywords_noLookupWithout();
    void ed3k_countIsMergedByMax();
    void ed3k_requestersCountToo();
    void ed3k_onlyFileAsksNoServer();
    void ed3k_uploadedCopiesCount();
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

void tst_PowerShare::knownFile_autoStateKeptWithTheQueue()
{
    const bool saved = thePrefs.rememberUploadQueue();
    const auto restore = qScopeGuard([saved] {
        thePrefs.setRememberUploadQueue(saved);
        thePrefs.setPowerShareMode(0);
    });
    thePrefs.setPowerShareMode(static_cast<int>(PowerShareMode::Auto));
    KnownFile file;
    file.setFileName(QStringLiteral("x.bin"));
    file.setFileSize(1000);
    uint8 hash[16]{1, 2, 3};
    file.setFileHash(hash);
    const auto reload = [&file](KnownFile& back, bool saveIt, bool loadIt) {
        SafeMemFile mem;
        thePrefs.setRememberUploadQueue(saveIt);
        if (!file.writeToFile(mem))
            return false;
        mem.seek(0, 0);
        thePrefs.setRememberUploadQueue(loadIt);
        return back.loadFromFile(mem) && back.fileName() == file.fileName() && back.tags().empty();
    };

    {   // never switched
        KnownFile back;
        QVERIFY(reload(back, true, true));
        QVERIFY(!back.powerShareAutoOn());
        QCOMPARE(back.powerShareAutoSince(), uint64{0});
    }
    const uint64 since = getTickCount() - 10 * 60 * 1000;
    file.setPowerShareAutoOn(true, since, true);
    {
        KnownFile back;
        QVERIFY(reload(back, true, true));
        QVERIFY(back.isPowerShared());
        QVERIFY(back.powerShareGuessed());
        // whole seconds on disk
        QVERIFY(std::abs(static_cast<int64>(back.powerShareAutoSince() - since)) < 5000);

        // the hold goes on where it was
        SourceAvailability a;
        a.server = answer(9, 9);
        back.setPowerShareAutoOn(true, back.powerShareAutoSince());   // as by a count
        back.setSourceAvailability(a);
        const PowerShareRule r{2, 5, 3};
        PowerShare::evaluate(back, r, since + PowerShare::kHoldMs - 10'000, kNow);
        QVERIFY(back.isPowerShared());
        PowerShare::evaluate(back, r, since + PowerShare::kHoldMs + 10'000, kNow);
        QVERIFY(!back.isPowerShared());
    }
    {   // saved without the option
        KnownFile back;
        QVERIFY(reload(back, false, true));
        QVERIFY(!back.powerShareAutoOn());
    }
    {   // loaded without it
        KnownFile back;
        QVERIFY(reload(back, true, false));
        QVERIFY(!back.powerShareAutoOn());
        QCOMPARE(back.powerShareAutoSince(), uint64{0});
    }
    // a fresh off state is held too
    file.setPowerShareAutoOn(false, since);
    KnownFile back;
    QVERIFY(reload(back, true, true));
    QVERIFY(!back.isPowerShared());
    QVERIFY(back.powerShareAutoSince() != 0);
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
    QVERIFY(lookup.start(QByteArray(16, 'x'), 1000, {.server = true}, 5).server);
    QVERIFY(lookup.isBusy());
    QVERIFY(!lookup.start(QByteArray(16, 'y'), 1000, {.server = true, .kad = true}, 5).server);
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

void tst_PowerShare::keywords_parsed()
{
    QCOMPARE(PowerShareRule::parseKeywords(QStringLiteral(" Linux, my release ,,ISO, ")),
             (QStringList{QStringLiteral("Linux"), QStringLiteral("my release"), QStringLiteral("ISO")}));
    QVERIFY(PowerShareRule::parseKeywords(QStringLiteral(" , ")).isEmpty());
    PowerShareRule r;
    QVERIFY(r.nameMatches(QStringLiteral("anything.bin")));
    r.keywords = {QStringLiteral("release"), QStringLiteral("iso")};
    QVERIFY(r.nameMatches(QStringLiteral("My.RELEASE.bin")));
    QVERIFY(!r.nameMatches(QStringLiteral("other.bin")));
}

void tst_PowerShare::keywords_onlyMatchingFilesInAutomatic()
{
    Env env;   // release.bin, Automatic by hand
    PowerShareRule r{2, 5, 3, {QStringLiteral("linux")}};
    PowerShare::evaluate(*env.file, r, 1'000'000, kNow);
    QVERIFY(!env.file->isPowerShared());
    r.keywords = {QStringLiteral("linux"), QStringLiteral("RELEASE")};
    PowerShare::evaluate(*env.file, r, 1'000'000, kNow);
    QVERIFY(env.file->isPowerShared());
    // gone from the list: off at once, no hold time
    r.keywords = {QStringLiteral("linux")};
    PowerShare::evaluate(*env.file, r, 1'000'001, kNow);
    QVERIFY(!env.file->isPowerShared());
    // and the other way round
    r.keywords.clear();
    PowerShare::evaluate(*env.file, r, 1'000'002, kNow);
    QVERIFY(env.file->isPowerShared());
    // On by hand needs no keyword
    r.keywords = {QStringLiteral("linux")};
    env.file->setPowerShareOverride(static_cast<int>(PowerShareMode::On));
    PowerShare::evaluate(*env.file, r, 1'000'003, kNow);
    QVERIFY(env.file->isPowerShared());
}

void tst_PowerShare::keywords_changedListEndsItAtOnce()
{
    const auto restore = qScopeGuard([] { thePrefs.setPowerShareKeywords({}); });
    Env env;
    FakeNet net;
    PowerShare power(&env.queue, &env.shared, std::make_unique<AvailabilityLookup>(net.backend()));
    // nobody asks for it
    auto* idle = new KnownFile();
    uint8 hash[16];
    std::memset(hash, 0x55, sizeof(hash));
    idle->setFileHash(hash);
    idle->setFileName(QStringLiteral("idle.bin"));
    idle->setFileSize(1000);
    idle->setPowerShareOverride(static_cast<int>(PowerShareMode::Auto));
    env.shared.safeAddKFile(idle);
    idle->setPowerShareAutoOn(true, 1);
    power.process(1'000'000, kNow);
    QVERIFY(idle->isPowerShared());
    thePrefs.setPowerShareKeywords(QStringLiteral("linux, idle"));
    power.process(1'100'000, kNow);
    QVERIFY(idle->isPowerShared());
    thePrefs.setPowerShareKeywords(QStringLiteral("linux"));
    power.process(1'200'000, kNow);
    QVERIFY(!idle->isPowerShared());
}

void tst_PowerShare::keywords_noLookupWithout()
{
    const auto restore = qScopeGuard([] { thePrefs.setPowerShareKeywords({}); });
    Env env;
    FakeNet net;
    PowerShare power(&env.queue, &env.shared, std::make_unique<AvailabilityLookup>(net.backend()));
    thePrefs.setPowerShareKeywords(QStringLiteral("linux"));
    power.process(1'000'000, kNow);
    QCOMPARE(net.serverAsks + net.kadAsks, 0);
    thePrefs.setPowerShareKeywords(QStringLiteral("linux,release"));
    power.process(1'100'000, kNow);
    QCOMPARE(net.serverAsks, 1);
}

void tst_PowerShare::ed3k_countIsMergedByMax()
{
    SourceAvailability a;
    a.ed3k = answer(7, 0);
    QCOMPARE(a.estimate({}, kNow).value_or(0), 7u);
    QCOMPARE(a.estimate({.ed3kPartialPeers = 3}, kNow).value_or(0), 4u);
    // eD2K's partial requesters are none of ed3k's
    QCOMPARE(a.estimate({.partialPeers = 3}, kNow).value_or(0), 7u);
    a.server = answer(20, 5);
    a.kad = answer(8, 0);
    QCOMPARE(a.estimate({}, kNow).value_or(0), 5u);   // ed3k and Kad by the server's quarter: 2
    a.server = answer(2, 2);
    QCOMPARE(a.estimate({}, kNow).value_or(0), 8u);   // too few for a share; the highest, no sum

    QByteArray blob;
    a.serialize(blob);
    SourceAvailability b;
    QVERIFY(b.deserialize(blob));
    QCOMPARE(b.ed3k.sources, 7u);
    // version 1: without ed3k
    QByteArray old = blob.left(1 + 2 * 16);
    old[0] = 1;
    QVERIFY(b.deserialize(old));
    QCOMPARE(b.kad.sources, 8u);
    QCOMPARE(b.ed3k.askedAt, 0u);
}

void tst_PowerShare::ed3k_requestersCountToo()
{
    Env env;
    FakeNet net;
    net.server = net.kad = false;
    net.ed3k = true;
    // asked for on ed3k alone
    auto* file = new KnownFile();
    uint8 hash[16];
    std::memset(hash, 0x55, sizeof(hash));
    file->setFileHash(hash);
    file->setFileName(QStringLiteral("other.bin"));
    file->setFileSize(1000);
    file->setPowerShareOverride(static_cast<int>(PowerShareMode::Auto));
    env.shared.safeAddKFile(file);
    const QByteArray key(reinterpret_cast<const char*>(hash), 16);
    net.ed3kRequesters = {{key, true, true}, {key, true, false}, {key, true, false}, {key, false, true}};

    PowerShare power(&env.queue, &env.shared, std::make_unique<AvailabilityLookup>(net.backend()));
    power.setEd3k(net.ed3kSide());
    power.process(1'000'000, kNow);
    QCOMPARE(net.ed3kAsks, 1);
    QVERIFY(!file->isPowerShared());   // its count is pending
    QCOMPARE(file->localSourceView().ed3kPartialPeers, 2u);
    QCOMPARE(file->sourceAvailability().ed3k.askedAt, static_cast<uint32>(kNow));

    net.ed3kDone(AvailabilityLookup::Ed3kCount{3});   // 4 with us, 2 of them partial
    QTRY_VERIFY(file->sourceAvailability().ed3k.answeredAt != 0);
    QCOMPARE(file->sourceAvailability().ed3k.sources, 4u);
    SourceAvailability a = file->sourceAvailability();
    a.ed3k.answeredAt = static_cast<uint32>(kNow);
    file->setSourceAvailability(a);
    power.process(1'020'000, kNow + 20);
    QVERIFY(file->isPowerShared());
    // once per 12 h
    power.process(2'000'000, kNow + 11 * kHour);
    power.process(3'000'000, kNow + 13 * kHour);
    QVERIFY(net.ed3kAsks >= 2);

    // requesters gone
    net.ed3kRequesters.clear();
    power.process(4'000'000, kNow + 13 * kHour);
    QCOMPARE(file->localSourceView().ed3kPartialPeers, 0u);
    // and ed3k itself
    power.setEd3k({});
    power.process(5'000'000, kNow + 40 * kHour);
}

void tst_PowerShare::ed3k_onlyFileAsksNoServer()
{
    Env env;
    FakeNet net;
    net.ed3k = true;
    auto* file = new KnownFile();
    uint8 root[32];
    std::memset(root, 0x33, sizeof(root));
    file->setEd3kOnlyRoot(QByteArray(reinterpret_cast<const char*>(root), 32));
    file->setFileName(QStringLiteral("only.bin"));
    file->setFileSize(1000);
    file->setPowerShareOverride(static_cast<int>(PowerShareMode::Auto));
    env.file->setPowerShareOverride(static_cast<int>(PowerShareMode::Off));
    env.shared.safeAddKFile(file);
    const QByteArray key(reinterpret_cast<const char*>(file->fileHash()), 16);
    net.ed3kRequesters = {{key, true, false}};
    PowerShare power(&env.queue, &env.shared, std::make_unique<AvailabilityLookup>(net.backend()));
    power.setEd3k(net.ed3kSide());
    power.process(1'000'000, kNow);
    QCOMPARE(net.ed3kAsks, 1);
    QCOMPARE(net.serverAsks + net.kadAsks, 0);
}

void tst_PowerShare::ed3k_uploadedCopiesCount()
{
    Env env;
    const PowerShareRule r{2, 5, 3};
    PowerShare::evaluate(*env.file, r, 1'000'000, kNow);
    QVERIFY(env.file->isPowerShared());
    env.file->addEd3kUploaded(2000);
    env.file->statistic.addTransferred(1000);
    QCOMPARE(env.file->uploadedCopies(), 3.0);
    PowerShare::evaluate(*env.file, r, 1'000'001, kNow);
    QVERIFY(!env.file->isPowerShared());   // the limit holds no state

    SafeMemFile mem;
    QVERIFY(env.file->writeToFile(mem));
    mem.seek(0, 0);
    KnownFile back;
    QVERIFY(back.loadFromFile(mem));
    QCOMPARE(back.ed3kUploaded(), uint64{2000});
}

QTEST_MAIN(tst_PowerShare)
#include "tst_PowerShare.moc"
