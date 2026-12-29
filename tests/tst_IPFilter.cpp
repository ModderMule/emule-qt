/// @file tst_IPFilter.cpp
/// @brief Tests for ipfilter/IPFilter — loading, parsing, sort/merge, save/load roundtrip.

#include <random>
#include "TestHelpers.h"
#include "ipfilter/IPFilter.h"

#include "prefs/Preferences.h"

#include <QLoggingCategory>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#ifdef Q_OS_WIN
#include <winsock2.h>
#else
#include <arpa/inet.h>
#endif

using namespace eMule;

class tst_IPFilter : public QObject {
    Q_OBJECT

private slots:
    void shouldLogHit_oncePerAddress();
    void construct_default();
    void addIPRange_basic();
    void removeRanges_byStart();
    void loadFromFile_filterDat();
    void loadFromDefaultFileAsync_parsesOnAWorker();
    void importWhileTheDefaultFileLoads();
    void holdForEdit_loadsWhileSwitchedOff();
    void listAboveTheLimitIsRefused();
    void loadFromFile_peerGuardian();
    void loadFromFile_nonexistent();
    void loadFromFile_commentsIgnored();
    void loadFromFile_cidrAndSingleIPv4();
    void loadFromFile_linesAcrossBlocks();
    void loadFromFile_peerGuardian2();
    void sortAndMerge_overlapping();
    void descriptions_sharedAndPacked();
    void sortAndMerge_adjacent_sameLevel();
    void sortAndMerge_adjacent_differentLevel();
    void sortAndMerge_duplicate_keepsLowestLevel();
    void sortAndMerge_threeWayNestedStaysSorted();
    void sortAndMerge_matchesBruteForce();
    void sortAndMerge_rangeEndingAtTopAddress();
    void saveAndLoad_roundTrip();
    void loadFromFile_realWorld_filterDat();
    void loadFromFile_realWorld_peerGuardian();
    void logLastHit_followsLogFilteredIPs();
};

// One log line per filtered address and window, whatever protocol or port it came on
void tst_IPFilter::shouldLogHit_oncePerAddress()
{
    IPFilter filter;
    const Address a = Address::fromString(QStringLiteral("203.0.113.7"));
    const Address b = Address::fromString(QStringLiteral("203.0.113.8"));
    QVERIFY(filter.shouldLogHit(a));
    QVERIFY(!filter.shouldLogHit(a));
    QVERIFY(filter.shouldLogHit(b));
    QVERIFY(!filter.shouldLogHit(b));
}

void tst_IPFilter::construct_default()
{
    IPFilter filter;
    QCOMPARE(filter.entryCount(), 0);
    QVERIFY(filter.isEmpty());
    QVERIFY(!filter.isModified());
    QCOMPARE(filter.lastHitDescription(), QStringLiteral("Not available"));
}

void tst_IPFilter::addIPRange_basic()
{
    IPFilter filter;
    filter.addIPRange(0x0A000000, 0x0A0000FF, 100, "test range");
    QCOMPARE(filter.entryCount(), 1);
    QVERIFY(filter.isModified());

    filter.addIPRange(0x0B000000, 0x0B0000FF, 50, "another range");
    QCOMPARE(filter.entryCount(), 2);
}

void tst_IPFilter::removeRanges_byStart()
{
    IPFilter filter;
    filter.addIPRange(0x0A000000, 0x0A0000FF, 100, "a");
    filter.addIPRange(0x0B000000, 0x0B0000FF, 50, "b");
    filter.addIPRange(0x0C000000, 0x0C0000FF, 50, "c");
    std::array<uint8, 16> s6{0x20, 0x01, 0x0d, 0xb8};
    std::array<uint8, 16> e6 = s6;
    e6[15] = 0xff;
    filter.addIPRange6(s6, e6, 10, "v6");
    filter.sortAndMerge();
    QCOMPARE(filter.entryCount(), 4);

    QCOMPARE(filter.removeRanges({0x0C000000, 0x0A000000, 0x0D000000}, {s6}), 3);
    QCOMPARE(filter.entryCount(), 1);
    QCOMPARE(filter.entries().front().start, 0x0B000000u);
    QVERIFY(filter.isFiltered(htonl(0x0B000001), 127));
    QVERIFY(!filter.isFiltered(htonl(0x0A000001), 127));
}

// parsed on a worker, the ranges taken in on this thread with the same signals
void tst_IPFilter::loadFromDefaultFileAsync_parsesOnAWorker()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(QFile::copy(eMule::testing::testDataDir() + QStringLiteral("/ipfilter_sample.dat"),
                        dir.filePath(QStringLiteral("ipfilter.dat"))));
    IPFilter filter;
    QSignalSpy loaded(&filter, &IPFilter::filterLoaded);
    int entries = -1;
    filter.loadFromDefaultFileAsync(dir.path(), [&entries](int n) { entries = n; });
    QCOMPARE(filter.entryCount(), 0);   // not on this thread
    QTRY_COMPARE(entries, 3);
    QCOMPARE(filter.entryCount(), 3);
    QCOMPARE(loaded.count(), 1);
}

// Tools › IP Filter on a filter switched off: read for display, never filters, unloaded on release
void tst_IPFilter::holdForEdit_loadsWhileSwitchedOff()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(QFile::copy(eMule::testing::testDataDir() + QStringLiteral("/ipfilter_sample.dat"),
                        dir.filePath(QStringLiteral("ipfilter.dat"))));
    const bool wasOn = thePrefs.ipFilterEnabled();
    thePrefs.setIpFilterEnabled(false);
    IPFilter filter;
    filter.setFollowsEnableSwitch(true);
    int entries = -1;
    filter.loadFromDefaultFileAsync(dir.path(), [&entries](int n) { entries = n; });
    QTRY_COMPARE(entries, 0);   // off: not read

    entries = -1;
    filter.holdForEdit(dir.path(), [&entries](int n) { entries = n; });
    QTRY_COMPARE(entries, 3);
    QVERIFY(filter.isHeldForEdit());
    QVERIFY(!filter.isFiltered(Address::fromString(QStringLiteral("1.2.3.4")), 200));   // display only

    // a second dialog shares the list; the first release keeps it
    entries = -1;
    filter.holdForEdit(dir.path(), [&entries](int n) { entries = n; });
    QTRY_COMPARE(entries, 3);
    filter.releaseEdit();
    QCOMPARE(filter.entryCount(), 3);
    filter.releaseEdit();
    QCOMPARE(filter.entryCount(), 0);
    QVERIFY(!filter.isHeldForEdit());
    filter.releaseEdit();   // unpaired: no-op

    // switched on: the hold changes nothing, release keeps the list
    thePrefs.setIpFilterEnabled(true);
    entries = -1;
    filter.loadFromDefaultFileAsync(dir.path(), [&entries](int n) { entries = n; });
    QTRY_COMPARE(entries, 3);
    filter.holdForEdit(dir.path(), {});
    filter.releaseEdit();
    QCOMPARE(filter.entryCount(), 3);
    QVERIFY(filter.isFiltered(Address::fromString(QStringLiteral("1.2.3.4")), 200));
    thePrefs.setIpFilterEnabled(wasOn);
}

// a list imported by hand while the default one is still read: both count
void tst_IPFilter::importWhileTheDefaultFileLoads()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(QFile::copy(eMule::testing::testDataDir() + QStringLiteral("/ipfilter_sample.dat"),
                        dir.filePath(QStringLiteral("ipfilter.dat"))));
    const QString mine = dir.filePath(QStringLiteral("mine.dat"));
    QFile f(mine);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("11.22.33.0/24\n");
    f.close();

    IPFilter filter;
    int entries = -1;
    filter.loadFromDefaultFileAsync(dir.path(), [&entries](int n) { entries = n; });
    QCOMPARE(filter.loadFromFile(mine), 1);
    QTRY_COMPARE(entries, 4);
    QCOMPARE(filter.entryCount(), 4);
    QVERIFY(filter.isFiltered(htonl(0x0B162105), 127));
}

// a file put into the config folder by hand has the limit of a downloaded one
void tst_IPFilter::listAboveTheLimitIsRefused()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("ipfilter.dat"));
    const auto put = [&path](const QByteArray& data) {
        QFile f(path);
        return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
    };
    const QByteArray small = "11.22.33.0/24\n";
    const QByteArray large = "44.55.66.0/24\n" + QByteArray(1024, '\n');

    IPFilter filter;
    filter.setListLimit(256);
    QVERIFY(put(large));
    QCOMPARE(filter.loadFromFile(path), 0);
    QCOMPARE(filter.loadFromDefaultFile(dir.path()), 0);
    int entries = -1;
    filter.loadFromDefaultFileAsync(dir.path(), [&entries](int n) { entries = n; });
    QTRY_COMPARE(entries, 0);
    QCOMPARE(filter.refusedBytes(), uint64(large.size()));

    // exactly at the limit it loads
    QVERIFY(put(small + QByteArray(256 - small.size(), '\n')));
    QCOMPARE(filter.loadFromDefaultFile(dir.path()), 1);
    QCOMPARE(filter.refusedBytes(), uint64(0));

    // refused on a reload: the ranges in use stay, nothing is reported as changed
    QVERIFY(put(large));
    QSignalSpy changed(&filter, &IPFilter::filterChanged);
    entries = -1;
    filter.loadFromDefaultFileAsync(dir.path(), [&entries](int n) { entries = n; });
    QTRY_COMPARE(entries, 1);
    QCOMPARE(filter.refusedBytes(), uint64(large.size()));
    QCOMPARE(filter.loadFromDefaultFile(dir.path()), 1);
    QCOMPARE(changed.count(), 0);
    QVERIFY(filter.isFiltered(htonl(0x0B162105), 127));
    QVERIFY(!filter.isFiltered(htonl(0x2C374205), 127));

    // nor is a list saved that the next start would refuse
    filter.setListLimit(16);
    QVERIFY(!filter.saveToFile(path));
    QCOMPARE(QFileInfo(path).size(), large.size());
}

void tst_IPFilter::loadFromFile_filterDat()
{
    IPFilter filter;
    QSignalSpy spy(&filter, &IPFilter::filterLoaded);

    const QString path = eMule::testing::testDataDir()
                         + QStringLiteral("/ipfilter_sample.dat");
    const int count = filter.loadFromFile(path);

    QCOMPARE(count, 3);
    QCOMPARE(filter.entryCount(), 3);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toInt(), 3);

    // Verify entries are sorted by start IP
    const auto& entries = filter.entries();
    QVERIFY(entries[0].start < entries[1].start);
    QVERIFY(entries[1].start < entries[2].start);

    // Check the level=50 entry
    bool foundLevel50 = false;
    for (const auto& e : entries) {
        if (e.level == 50) {
            foundLevel50 = true;
            QCOMPARE(std::string(filter.description(e)), std::string("Test range 2 low level"));
        }
    }
    QVERIFY(foundLevel50);
}

void tst_IPFilter::loadFromFile_peerGuardian()
{
    IPFilter filter;
    const QString path = eMule::testing::testDataDir()
                         + QStringLiteral("/ipfilter_peerguardian.txt");
    const int count = filter.loadFromFile(path);

    QCOMPARE(count, 2);

    // PeerGuardian lines all get level=100
    for (const auto& e : filter.entries()) {
        QCOMPARE(e.level, static_cast<uint32>(100));
    }

    // Check first entry description
    const auto& first = filter.entries().front();
    QCOMPARE(std::string(filter.description(first)), std::string("Bogon range"));
}

void tst_IPFilter::loadFromFile_nonexistent()
{
    IPFilter filter;
    const int count = filter.loadFromFile(QStringLiteral("/nonexistent/ipfilter.dat"));
    QCOMPARE(count, 0);
    QCOMPARE(filter.entryCount(), 0);
}

void tst_IPFilter::loadFromFile_commentsIgnored()
{
    eMule::testing::TempDir tmpDir;
    const QString path = tmpDir.filePath(QStringLiteral("comments.dat"));

    // Write a file with comments and one valid line
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
    f.write("# This is a comment\n");
    f.write("// Another comment\n");
    f.write("# short\n");
    f.write("001.002.003.000 - 001.002.003.255 , 100 , Valid entry\n");
    f.close();

    IPFilter filter;
    const int count = filter.loadFromFile(path);
    QCOMPARE(count, 1);
}

// CIDR lists (BTN-Collected-Rules), alone and mixed with ranges
void tst_IPFilter::loadFromFile_cidrAndSingleIPv4()
{
    eMule::testing::TempDir tmpDir;
    const QString path = tmpDir.filePath(QStringLiteral("cidr.txt"));
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
    f.write("# Generated at 2026-12-11 14:31:14 UTC.\n"
            "1.2.3.77/24\n"          // host bits are cut
            "5.6.7.8\n"
            "9.0.0.0/8 , 50 , big one\n"
            "20.1.1.1 # note\n"
            "2001:db8::/32\n"
            "2001:dba::/32 # note\n"   // not adjacent: would be merged
            "030.000.000.000 - 030.000.000.009 , 100 , a range\n"
            "1.2.3.4/33\n"           // no such prefix
            "300.1.1.1\n"
            "1.2.3\n"
            "40.0.0.1 words\n");
    f.close();

    IPFilter filter;
    QCOMPARE(filter.loadFromFile(path), 7);
    QCOMPARE(filter.entryCountV6(), 2);
    const auto& e = filter.entries();
    QCOMPARE(e.size(), std::size_t{5});
    QCOMPARE(e[0].start, 0x01020300u);
    QCOMPARE(e[0].end, 0x010203FFu);
    QCOMPARE(e[0].level, kDefaultFilterLevel);
    QCOMPARE(e[1].start, 0x05060708u);
    QCOMPARE(e[1].end, 0x05060708u);
    QCOMPARE(e[2].end, 0x09FFFFFFu);
    QCOMPARE(e[2].level, uint32{50});
    QCOMPARE(std::string(filter.description(e[2])), std::string("big one"));
    QCOMPARE(e[3].start, 0x14010101u);
    QCOMPARE(e[4].end, 0x1E000009u);
}

// read in blocks of 256 KiB: no line lost or cut where one ends, CRLF, no newline at the end
void tst_IPFilter::loadFromFile_linesAcrossBlocks()
{
    eMule::testing::TempDir tmpDir;
    const QString path = tmpDir.filePath(QStringLiteral("big.p2p"));
    constexpr int kCount = 40'000;   // about 1.5 MB
    QByteArray data = "\r\n  \t\r\n# comment\r\n";
    for (int i = 0; i < kCount; ++i) {
        const QByteArray net = QByteArray::number(1 + i / 65536) + '.' + QByteArray::number(i / 256 % 256) + '.'
                               + QByteArray::number(i % 256);
        data += " Org " + QByteArray::number(i) + ':' + net + ".1-" + net + ".9\r\n";
    }
    data += "Six:2001:db8::/32\r\nLast: one:9.9.9.1-9.9.9.9";
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    QCOMPARE(f.write(data), data.size());
    f.close();

    IPFilter filter;
    QCOMPARE(filter.loadFromFile(path), kCount + 2);
    QCOMPARE(filter.entries6().size(), size_t(1));
    QCOMPARE(filter.entries().size(), size_t(kCount + 1));
    for (int i = 0; i < kCount; ++i) {
        const auto& e = filter.entries()[size_t(i)];
        const uint32 net = (uint32(1 + i / 65536) << 24) | (uint32(i % 65536) << 8);
        if (e.start != net + 1 || e.end != net + 9 || filter.description(e) != "Org " + std::to_string(i))
            QFAIL(qPrintable(QStringLiteral("range %1 is wrong").arg(i)));
    }
    QCOMPARE(std::string(filter.description(filter.entries().back())), std::string("Last: one"));
}

// Binary list: records across the reader's blocks, one long name, a cut-off tail
void tst_IPFilter::loadFromFile_peerGuardian2()
{
    eMule::testing::TempDir tmpDir;
    const QString path = tmpDir.filePath(QStringLiteral("big.p2b"));
    constexpr uint32 kCount = 40'000;   // about 0.8 MB
    QByteArray data("\xFF\xFF\xFF\xFFP2B\x02", 8);
    const auto add = [&data](const QByteArray& name, uint32 start, uint32 end) {
        data += name;
        data += '\0';
        for (const uint32 v : {start, end}) {
            for (int shift = 24; shift >= 0; shift -= 8)
                data += static_cast<char>(v >> shift);
        }
    };
    for (uint32 i = 0; i < kCount; ++i)
        add("Org " + QByteArray::number(i), 0x01000000 + i * 256, 0x01000009 + i * 256);
    add(QByteArray(600'000, 'x'), 0x09090901, 0x09090909);   // longer than a block
    add({}, 0x0A000000, 0x0A0000FF);
    data += QByteArray("cut off\0\x0B\0\0\0\x0B\0", 14);   // 6 of 8 bytes

    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    QCOMPARE(f.write(data), data.size());
    f.close();

    IPFilter filter;
    QCOMPARE(filter.loadFromFile(path), int(kCount) + 2);
    const auto& entries = filter.entries();
    for (uint32 i = 0; i < kCount; ++i) {
        const auto& e = entries[i];
        if (e.start != 0x01000000 + i * 256 || e.end != 0x01000009 + i * 256 || filter.description(e) != "Org " + std::to_string(i))
            QFAIL(qPrintable(QStringLiteral("range %1 is wrong").arg(i)));
    }
    QCOMPARE(filter.description(entries[kCount]).size(), size_t(600'000));
    QCOMPARE(entries[kCount].start, uint32(0x09090901));
    QCOMPARE(entries[kCount + 1].end, uint32(0x0A0000FF));
    QVERIFY(filter.description(entries[kCount + 1]).empty());
}

void tst_IPFilter::sortAndMerge_overlapping()
{
    IPFilter filter;
    // Two overlapping ranges: [10-20] and [15-30]
    filter.addIPRange(10, 20, 100, "range A");
    filter.addIPRange(15, 30, 100, "range B");
    filter.sortAndMerge();

    QCOMPARE(filter.entryCount(), 1);
    QCOMPARE(filter.entries()[0].start, static_cast<uint32>(10));
    QCOMPARE(filter.entries()[0].end, static_cast<uint32>(30));
}

// One block for all texts: equal ones once, and none left of ranges that went
void tst_IPFilter::descriptions_sharedAndPacked()
{
    static_assert(sizeof(IPFilterEntry) == 20);
    const std::string isp(200, 'x');
    IPFilter filter;
    constexpr uint32 kCount = 1000;
    for (uint32 i = 0; i < kCount; ++i)
        filter.addIPRange(i * 256, i * 256 + 9, 50, i % 2 ? isp : "Org " + std::to_string(i));
    std::array<uint8, 16> v6{0x20, 0x01};
    filter.addIPRange6(v6, v6, 50, isp);
    filter.sortAndMerge();
    QVERIFY(filter.memoryBytes() < 40'000);   // 20 KB ranges, 500 short texts, isp once
    const auto check = [&](const IPFilter& f) {
        for (const auto& e : f.entries()) {
            const uint32 i = e.start / 256;
            if (f.description(e) != (i % 2 ? isp : "Org " + std::to_string(i)))
                return false;
        }
        return f.description(f.entries6().front()) == isp;
    };
    QVERIFY(check(filter));

    const std::size_t before = filter.memoryBytes();
    for (int round = 0; round < 5; ++round) {   // the same list again: merged, no text piles up
        for (uint32 i = 0; i < kCount; ++i)
            filter.addIPRange(i * 256, i * 256 + 9, 50, i % 2 ? isp : "Org " + std::to_string(i));
        filter.sortAndMerge();
    }
    QCOMPARE(filter.entryCountV4(), int(kCount));
    QVERIFY(filter.memoryBytes() <= before);
    QVERIFY(check(filter));

    std::vector<uint32> gone;
    for (uint32 i = 0; i < kCount; i += 4)
        gone.push_back(i * 256);
    QCOMPARE(filter.removeRanges(gone, {}), int(kCount / 4));
    QVERIFY(check(filter));

    eMule::testing::TempDir tmpDir;
    const QString path = tmpDir.filePath(QStringLiteral("saved.dat"));
    QVERIFY(filter.saveToFile(path));
    IPFilter loaded;
    QCOMPARE(loaded.loadFromFile(path), filter.entryCount());
    QVERIFY(check(loaded));

    filter.removeAllFilters();
    QVERIFY(filter.memoryBytes() < 64);   // an empty string counts its own buffer
}

void tst_IPFilter::sortAndMerge_adjacent_sameLevel()
{
    IPFilter filter;
    // Adjacent ranges with same level: [10-20] and [21-30]
    filter.addIPRange(10, 20, 100, "range A");
    filter.addIPRange(21, 30, 100, "range B");
    filter.sortAndMerge();

    QCOMPARE(filter.entryCount(), 1);
    QCOMPARE(filter.entries()[0].start, static_cast<uint32>(10));
    QCOMPARE(filter.entries()[0].end, static_cast<uint32>(30));
}

void tst_IPFilter::sortAndMerge_adjacent_differentLevel()
{
    IPFilter filter;
    // Adjacent ranges with different levels: should NOT merge
    filter.addIPRange(10, 20, 100, "range A");
    filter.addIPRange(21, 30, 50, "range B");
    filter.sortAndMerge();

    QCOMPARE(filter.entryCount(), 2);
}

void tst_IPFilter::sortAndMerge_duplicate_keepsLowestLevel()
{
    IPFilter filter;
    // Identical ranges with different levels
    filter.addIPRange(10, 20, 100, "range A");
    filter.addIPRange(10, 20, 50, "range B");
    filter.sortAndMerge();

    QCOMPARE(filter.entryCount(), 1);
    QCOMPARE(filter.entries()[0].level, static_cast<uint32>(50));
}

void tst_IPFilter::sortAndMerge_threeWayNestedStaysSorted()
{
    IPFilter filter;
    filter.addIPRange(0, 100, 50, "outer");
    filter.addIPRange(10, 20, 200, "inner A");
    filter.addIPRange(15, 30, 200, "inner B");
    filter.sortAndMerge();

    // The strict outer range covers everything, so the weaker inner ones vanish.
    QCOMPARE(filter.entryCount(), 1);
    QCOMPARE(filter.entries()[0].start, uint32{0});
    QCOMPARE(filter.entries()[0].end, uint32{100});
    QCOMPARE(filter.entries()[0].level, uint32{50});
}

void tst_IPFilter::sortAndMerge_matchesBruteForce()
{
    struct Range { uint32 start, end, level; };
    std::mt19937 rng(20261006);

    for (int round = 0; round < 300; ++round) {
        std::vector<Range> ranges;
        IPFilter filter;
        const int n = 2 + static_cast<int>(rng() % 9);
        for (int i = 0; i < n; ++i) {
            uint32 a = rng() % 64, b = rng() % 64;
            if (a > b)
                std::swap(a, b);
            const uint32 level = 10 * (1 + rng() % 4);
            ranges.push_back({a, b, level});
            filter.addIPRange(a, b, level, "r");
        }
        filter.sortAndMerge();

        const auto& out = filter.entries();
        for (size_t i = 1; i < out.size(); ++i)
            QVERIFY2(out[i - 1].end < out[i].start, "segments must be sorted and disjoint");

        for (uint32 addr = 0; addr < 66; ++addr) {
            uint32 want = UINT32_MAX;
            for (const Range& r : ranges)
                if (addr >= r.start && addr <= r.end)
                    want = std::min(want, r.level);
            uint32 got = UINT32_MAX;
            for (const auto& e : out)
                if (addr >= e.start && addr <= e.end)
                    got = e.level;
            QCOMPARE(got, want);
        }
    }
}

void tst_IPFilter::sortAndMerge_rangeEndingAtTopAddress()
{
    IPFilter filter;
    filter.addIPRange(0xFFFFFF00u, 0xFFFFFFFFu, 100, "top");
    filter.addIPRange(0xFFFFFF80u, 0xFFFFFFFFu, 50, "top half");
    filter.sortAndMerge();

    QCOMPARE(filter.entryCount(), 2);
    QCOMPARE(filter.entries()[0].end, 0xFFFFFF7Fu);
    QCOMPARE(filter.entries()[1].start, 0xFFFFFF80u);
    QCOMPARE(filter.entries()[1].end, 0xFFFFFFFFu);
    QCOMPARE(filter.entries()[1].level, uint32{50});
}

void tst_IPFilter::saveAndLoad_roundTrip()
{
    eMule::testing::TempDir tmpDir;
    const QString path = tmpDir.filePath(QStringLiteral("roundtrip.dat"));

    // Create and save
    {
        IPFilter filter;
        filter.addIPRange(0x01020300, 0x010203FF, 100, "Range 1");
        filter.addIPRange(0x0A000000, 0x0A0000FF, 50, "Range 2");
        filter.sortAndMerge();
        QVERIFY(filter.saveToFile(path));
    }

    // Reload and verify
    {
        IPFilter filter;
        const int count = filter.loadFromFile(path);
        QCOMPARE(count, 2);

        const auto& entries = filter.entries();
        // First entry: 1.2.3.0 - 1.2.3.255
        QCOMPARE(entries[0].start, static_cast<uint32>(0x01020300));
        QCOMPARE(entries[0].end, static_cast<uint32>(0x010203FF));
        QCOMPARE(entries[0].level, static_cast<uint32>(100));

        // Second entry: 10.0.0.0 - 10.0.0.255
        QCOMPARE(entries[1].start, static_cast<uint32>(0x0A000000));
        QCOMPARE(entries[1].end, static_cast<uint32>(0x0A0000FF));
        QCOMPARE(entries[1].level, static_cast<uint32>(50));
    }
}

void tst_IPFilter::loadFromFile_realWorld_filterDat()
{
    const QString path = eMule::testing::projectDataDir()
                         + QStringLiteral("/ipfilter.dat");
    QVERIFY2(QFile::exists(path), qPrintable(QStringLiteral("Missing: %1").arg(path)));

    IPFilter filter;
    const int count = filter.loadFromFile(path);
    // Floor, not an exact count: the bundled list is refreshed (172k as of 0.5.5).
    QVERIFY2(count > 150000,
             qPrintable(QStringLiteral("Expected >150000 entries, got %1").arg(count)));
}

void tst_IPFilter::loadFromFile_realWorld_peerGuardian()
{
    const QString path = eMule::testing::projectDataDir()
                         + QStringLiteral("/guarding.p2p");
    QVERIFY2(QFile::exists(path), qPrintable(QStringLiteral("Missing: %1").arg(path)));

    IPFilter filter;
    const int count = filter.loadFromFile(path);
    QVERIFY2(count > 150000,
             qPrintable(QStringLiteral("Expected >150000 entries, got %1").arg(count)));
}

// A drop that only bumps a counter is invisible: every filter site reports
// through logLastHit, into the verbose log, and only while the pref is on.
void tst_IPFilter::logLastHit_followsLogFilteredIPs()
{
    static QStringList captured;
    captured.clear();
    QLoggingCategory::setFilterRules(QStringLiteral("emule.*.debug=true"));
    const QtMessageHandler previous = qInstallMessageHandler(
        [](QtMsgType type, const QMessageLogContext&, const QString& msg) {
            if (type == QtDebugMsg)
                captured.append(msg);
        });

    IPFilter filter;
    filter.addIPRange(0x0A141E00, 0x0A141EFF, 50, "test range");   // 10.20.30.0/24
    const Address hit = Address::fromNetworkOrder(htonl(0x0A141E28));   // 10.20.30.40

    const bool wasOn = thePrefs.logFilteredIPs();
    thePrefs.setLogFilteredIPs(true);
    QVERIFY(filter.isFiltered(hit, 127));
    filter.logLastHit(u"unit test");

    thePrefs.setLogFilteredIPs(false);
    QVERIFY(filter.isFiltered(hit, 127));
    filter.logLastHit(u"unit test");

    thePrefs.setLogFilteredIPs(wasOn);
    qInstallMessageHandler(previous);
    QLoggingCategory::setFilterRules(QString());

    QCOMPARE(captured.size(), 1);
    QCOMPARE(captured.first(),
             QStringLiteral("IPFilter: filtered 10.20.30.40 (test range) — unit test; more from it are not logged for 15 min"));
}

QTEST_GUILESS_MAIN(tst_IPFilter)
#include "tst_IPFilter.moc"
