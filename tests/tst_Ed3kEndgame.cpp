/// @file tst_Ed3kEndgame.cpp
/// @brief Endgame trim of ed3k downloads (Ed3kJoinBase::endgameDrops): slow and incomplete
/// streams go, the fast ones finish alone.

#include "Ed3kJoinBase.h"

#include <QTest>

#include <optional>
#include <set>
#include <vector>

using namespace eMule;
using namespace eMule::ed3k;

namespace {

/// Reaches the protected download state; never instantiated.
class Probe : public Ed3kJoinBase {
public:
    using Dl = Download;
    static std::set<std::uint64_t> drops(const Dl& d, const std::vector<std::uint64_t>& wanted, qint64 now)
    {
        const auto v = endgameDrops(d, wanted, now);
        return {v.begin(), v.end()};
    }
    static constexpr std::uint64_t block = kBlock;
    static std::size_t play(std::uint64_t streamRate, std::uint64_t rate, std::uint64_t mediaRate, std::size_t depth)
    {
        return playRanges(streamRate, rate, mediaRate, depth);
    }
};

constexpr qint64 kNow = 1'000'000;

/// A stream with a slot for 20 s (or @p slotAgeMs), delivering @p rate B/s; @p have as told
/// (bit set: piece held), none: not told.
void stream(Probe::Dl& d, std::uint64_t id, std::uint64_t rate, std::optional<std::vector<std::uint8_t>> have,
            qint64 slotAgeMs = 20'000)
{
    d.streams[id] = true;
    auto& r = d.rates[id];
    r.slotSince = kNow - slotAgeMs;
    r.got.emplace_back(kNow - 500, rate * 3);   // 3 s window
    if (have)
        d.sourceHave[id] = *have;
}

Probe::Dl fileOf(std::uint64_t blocks)
{
    Probe::Dl d;
    d.size = blocks * Probe::block;
    return d;
}

const std::vector<std::uint64_t> kLastTwo{0, Probe::block};   // two blocks of piece 0

} // namespace

class tst_Ed3kEndgame : public QObject {
    Q_OBJECT

private slots:
    void slowAndIncompleteStreamsGo();
    void youngAndUntoldStreamsStay();
    void notInTheEndgameNothingGoes();
    void playRangesFollowRates();
};

void tst_Ed3kEndgame::slowAndIncompleteStreamsGo()
{
    auto d = fileOf(64);   // 4 pieces
    stream(d, 1, 100'000, std::vector<std::uint8_t>{});        // whole file
    stream(d, 2, 50'000, std::vector<std::uint8_t>{});         // backup
    stream(d, 3, 10'000, std::vector<std::uint8_t>{});         // five times slower
    stream(d, 4, 200'000, std::vector<std::uint8_t>{0xFE});    // fast, lacks piece 0
    stream(d, 5, 30'000, std::vector<std::uint8_t>{0xFD});     // has piece 0: one too many
    QCOMPARE(Probe::drops(d, kLastTwo, kNow), (std::set<std::uint64_t>{3, 4, 5}));
}

void tst_Ed3kEndgame::youngAndUntoldStreamsStay()
{
    auto d = fileOf(64);
    stream(d, 1, 100'000, std::vector<std::uint8_t>{});
    stream(d, 2, 50'000, std::vector<std::uint8_t>{});
    stream(d, 3, 1'000, std::vector<std::uint8_t>{}, 5'000);   // slot 5 s old
    stream(d, 4, 1'000, std::nullopt);                          // bitmap not told
    stream(d, 5, 1'000, std::vector<std::uint8_t>{});
    QCOMPARE(Probe::drops(d, kLastTwo, kNow), (std::set<std::uint64_t>{5}));

    // nobody with every wanted piece delivers: all stay
    auto idle = fileOf(64);
    stream(idle, 1, 0, std::vector<std::uint8_t>{});
    stream(idle, 2, 200'000, std::vector<std::uint8_t>{0xFE});
    QVERIFY(Probe::drops(idle, kLastTwo, kNow).empty());
}

void tst_Ed3kEndgame::notInTheEndgameNothingGoes()
{
    auto d = fileOf(64);
    stream(d, 1, 100'000, std::vector<std::uint8_t>{});
    stream(d, 2, 1'000, std::vector<std::uint8_t>{});
    std::vector<std::uint64_t> wanted;
    for (std::uint64_t b = 0; b < 40; ++b)   // 10 MiB left: 100 s at 100 kB/s
        wanted.push_back(b * Probe::block);
    QVERIFY(Probe::drops(d, wanted, kNow).empty());
}

/// While a player waits (§12.6): about a stream's rate × lag, the lag longer as the
/// download nears the media rate; 2 to the normal depth.
void tst_Ed3kEndgame::playRangesFollowRates()
{
    constexpr std::uint64_t MB = 1'000'000;
    QCOMPARE(Probe::play(0, 0, 0, 16), std::size_t(2));                  // new slot: not measured
    QCOMPARE(Probe::play(MB, MB, 0, 16), std::size_t(3));                // 0.75 s unknown media rate
    QCOMPARE(Probe::play(MB, MB, MB / 4, 16), std::size_t(2));           // 4x headroom: 0.5 s
    QCOMPARE(Probe::play(MB, MB, MB, 16), std::size_t(6));               // 1x: 1.5 s
    QCOMPARE(Probe::play(MB, MB, MB * 2 / 3, 16), std::size_t(4));       // 1.5x: 1 s
    QCOMPARE(Probe::play(20 * MB, 20 * MB, 19 * MB, 16), std::size_t(16));   // capped by the depth
    QCOMPARE(Probe::play(MB, MB, 0, 1), std::size_t(1));                 // depth below 2 stays
    QCOMPARE(Probe::play(50'000, 50'000, 0, 16), std::size_t(2));        // slow source: 2
}

QTEST_GUILESS_MAIN(tst_Ed3kEndgame)
#include "tst_Ed3kEndgame.moc"
