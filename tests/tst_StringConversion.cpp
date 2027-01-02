#include <QTest>

#include "TestHelpers.h"
#include "utils/StringUtils.h"

#include <chrono>
#include <string>
#include <vector>

using namespace std::chrono_literals;

/// @brief Tests for StringUtils.h string conversion utilities.
class StringConversionTest : public QObject {
    Q_OBJECT

private slots:
    // ---- fromStdString / toStdString roundtrip ----

    void testRoundtripAscii()
    {
        const std::string orig = "Hello, eMule!";
        const QString q = eMule::fromStdString(orig);
        const std::string back = eMule::toStdString(q);
        QCOMPARE(back, orig);
    }

    void testRoundtripUtf8()
    {
        // German umlauts + Chinese characters
        const std::string orig = "Ä Ö Ü ß 你好世界";
        const QString q = eMule::fromStdString(orig);
        const std::string back = eMule::toStdString(q);
        QCOMPARE(back, orig);
    }

    void testEmptyString()
    {
        const QString q = eMule::fromStdString("");
        QVERIFY(q.isEmpty());
        const std::string s = eMule::toStdString(QStringView());
        QVERIFY(s.empty());
    }

    // Report 102: a log cut by characters outgrew the server's column with CJK names
    void testUtf8HeadAndTail()
    {
        const QString cjk = QString(100, QChar(0x4F60));   // 3 bytes each
        QCOMPARE(eMule::utf8Tail(cjk, 300), cjk);
        QCOMPARE(eMule::utf8Tail(cjk, 100).size(), 33);    // whole characters only
        QCOMPARE(eMule::utf8Head(cjk, 100).size(), 33);
        QVERIFY(!eMule::utf8Tail(cjk, 100).contains(QChar::ReplacementCharacter));
        QVERIFY(!eMule::utf8Head(cjk, 100).contains(QChar::ReplacementCharacter));

        const QString lines = QStringLiteral("first\nsecond\nthird");
        QCOMPARE(eMule::utf8Tail(lines, 8), QStringLiteral("third"));
        QCOMPARE(eMule::utf8Head(lines, 8), QStringLiteral("first"));
        QCOMPARE(eMule::utf8Head(lines, 0), QString());
        QCOMPARE(eMule::utf8Tail(lines, 0), QString());
    }

    // ---- Hex conversion ----

    void testToHexString()
    {
        const std::vector<eMule::uint8> data = {0xDE, 0xAD, 0xBE, 0xEF};
        const QString hex = eMule::toHexString(data);
        QCOMPARE(hex, QStringLiteral("deadbeef"));
    }

    void testFromHexString()
    {
        const QByteArray result = eMule::fromHexString(QStringLiteral("DEADBEEF"));
        QCOMPARE(result.size(), 4);
        QCOMPARE(static_cast<unsigned char>(result[0]), 0xDE);
        QCOMPARE(static_cast<unsigned char>(result[1]), 0xAD);
        QCOMPARE(static_cast<unsigned char>(result[2]), 0xBE);
        QCOMPARE(static_cast<unsigned char>(result[3]), 0xEF);
    }

    void testHexRoundtrip()
    {
        const std::vector<eMule::uint8> original = {0x00, 0xFF, 0x42, 0x7F};
        const QString hex = eMule::toHexString(original);
        const QByteArray back = eMule::fromHexString(hex);
        QCOMPARE(back.size(), static_cast<qsizetype>(original.size()));
        for (std::size_t i = 0; i < original.size(); ++i) {
            QCOMPARE(static_cast<unsigned char>(back[static_cast<qsizetype>(i)]),
                     original[i]);
        }
    }

    void testFromHexStringInvalid()
    {
        // Odd length
        QVERIFY(eMule::fromHexString(QStringLiteral("ABC")).isEmpty());
        // Invalid character
        QVERIFY(eMule::fromHexString(QStringLiteral("ZZZZ")).isEmpty());
    }

    // ---- formatByteSize / formatByteRate: MFC CastItoXBytes ----

    void testFormatByteSizeZero()
    {
        QCOMPARE(eMule::formatByteSize(0), QStringLiteral("0 Bytes"));
    }

    void testFormatByteSizeNegativeIsZero()
    {
        QCOMPARE(eMule::formatByteSize(qint64{-5}), QStringLiteral("0 Bytes"));
        QCOMPARE(eMule::formatByteSize(-1.5), QStringLiteral("0 Bytes"));
    }

    void testFormatByteSizeBytes()
    {
        QCOMPARE(eMule::formatByteSize(512), QStringLiteral("512 Bytes"));
        QCOMPARE(eMule::formatByteSize(1023), QStringLiteral("1023 Bytes"));
    }

    void testFormatByteSizeKB()
    {
        QCOMPARE(eMule::formatByteSize(1024), QStringLiteral("1.00 KB"));
        QCOMPARE(eMule::formatByteSize(1536), QStringLiteral("1.50 KB"));
    }

    void testFormatByteSizeMB()
    {
        QCOMPARE(eMule::formatByteSize(1024ULL * 1024 * 5 + 1024 * 512),
                 QStringLiteral("5.50 MB"));
    }

    void testFormatByteSizeGB()
    {
        QCOMPARE(eMule::formatByteSize(1024ULL * 1024 * 1024 * 2), QStringLiteral("2.00 GB"));
    }

    void testFormatByteSizeTB()
    {
        QCOMPARE(eMule::formatByteSize(1024ULL * 1024 * 1024 * 1024), QStringLiteral("1.00 TB"));
    }

    /// A unit runs to 1000 of itself, not 1024: MFC never shows "1010.00 KB".
    void testFormatByteSizeStepsAtThousand()
    {
        QCOMPARE(eMule::formatByteSize(1023999), QStringLiteral("1000.00 KB"));
        QCOMPARE(eMule::formatByteSize(1024000), QStringLiteral("0.98 MB"));
        QCOMPARE(eMule::formatByteSize(1048576000ULL), QStringLiteral("0.98 GB"));
        QCOMPARE(eMule::formatByteSize(1073741824000ULL), QStringLiteral("0.98 TB"));
    }

    void testFormatByteSizeDecimals()
    {
        QCOMPARE(eMule::formatByteSize(1536, 1), QStringLiteral("1.5 KB"));
        QCOMPARE(eMule::formatByteSize(1536, 0), QStringLiteral("2 KB"));
        QCOMPARE(eMule::formatByteSize(1000, 1), QStringLiteral("1000 Bytes"));
    }

    void testFormatByteRate()
    {
        QCOMPARE(eMule::formatByteRate(0), QStringLiteral("0 B/s"));
        QCOMPARE(eMule::formatByteRate(500), QStringLiteral("500 B/s"));
        QCOMPARE(eMule::formatByteRate(1536), QStringLiteral("1.50 KB/s"));
        QCOMPARE(eMule::formatByteRate(2 * 1024 * 1024), QStringLiteral("2.00 MB/s"));
        QCOMPARE(eMule::formatByteRate(612.3 * 1024.0), QStringLiteral("612.30 KB/s"));
    }

    // ---- formatShortNumber (MFC CastItoIShort) ----

    void testFormatShortNumber()
    {
        QCOMPARE(eMule::formatShortNumber(0), QStringLiteral("0"));
        QCOMPARE(eMule::formatShortNumber(-5), QStringLiteral("0"));
        QCOMPARE(eMule::formatShortNumber(999), QStringLiteral("999"));
        QCOMPARE(eMule::formatShortNumber(1000), QStringLiteral("1.00 k"));   // 1000-based, not 1024
        QCOMPARE(eMule::formatShortNumber(1'234'567), QStringLiteral("1.23 M"));
        QCOMPARE(eMule::formatShortNumber(int64_t{5'000'000'000}), QStringLiteral("5.00 G"));
        QCOMPARE(eMule::formatShortNumber(int64_t{2'500'000'000'000}), QStringLiteral("2.50 T"));
    }

    // ---- formatSecondsLongHM (MFC CastSecondsToLngHM) ----

    void testFormatSecondsLongHM()
    {
        QCOMPARE(eMule::formatSecondsLongHM(-1), QStringLiteral("?"));
        QCOMPARE(eMule::formatSecondsLongHM(12), QStringLiteral("12 Seconds"));
        QCOMPARE(eMule::formatSecondsLongHM(185), QStringLiteral("3:05 Minutes"));
        QCOMPARE(eMule::formatSecondsLongHM(2 * 3600 + 10 * 60 + 59), QStringLiteral("2:10 Hours"));
        QCOMPARE(eMule::formatSecondsLongHM(86400 + 2 * 3600 + 10 * 60), QStringLiteral("1 Days 2:10 Hours"));
        QCOMPARE(eMule::formatSecondsLongHM(86400 + 5 * 60), QStringLiteral("1 Days 5 Minutes"));
    }

    // ---- formatSecondsHM (MFC CastSecondsToHM) ----

    void testFormatSecondsHM()
    {
        QCOMPARE(eMule::formatSecondsHM(-1), QStringLiteral("?"));
        QCOMPARE(eMule::formatSecondsHM(59), QStringLiteral("59 secs"));
        QCOMPARE(eMule::formatSecondsHM(60), QStringLiteral("1:00 mins"));
        QCOMPARE(eMule::formatSecondsHM(3599), QStringLiteral("59:59 mins"));
        QCOMPARE(eMule::formatSecondsHM(3600), QStringLiteral("1:00 h"));
        QCOMPARE(eMule::formatSecondsHM(86399), QStringLiteral("23:59 h"));
        QCOMPARE(eMule::formatSecondsHM(90000), QStringLiteral("1 d 1 h"));
    }

    // ---- formatDuration ----

    // #260: rounds down, an unfinished file never reads 100.0
    void testFormatPercent()
    {
        QCOMPARE(eMule::formatPercent(0.0), QStringLiteral("0.0"));
        QCOMPARE(eMule::formatPercent(-1.0), QStringLiteral("0.0"));
        QCOMPARE(eMule::formatPercent(57.3), QStringLiteral("57.3"));
        QCOMPARE(eMule::formatPercent(12.39), QStringLiteral("12.3"));
        QCOMPARE(eMule::formatPercent(99.96), QStringLiteral("99.9"));
        QCOMPARE(eMule::formatPercent(100.0 * (1.0 - 1.0 / 1e12)), QStringLiteral("99.9"));
        QCOMPARE(eMule::formatPercent(100.0), QStringLiteral("100.0"));
    }

    void testFormatDurationZero()
    {
        QCOMPARE(eMule::formatDuration(0s), QStringLiteral("0s"));
    }

    void testFormatDurationSeconds()
    {
        QCOMPARE(eMule::formatDuration(45s), QStringLiteral("45s"));
    }

    void testFormatDurationMinutes()
    {
        QCOMPARE(eMule::formatDuration(125s), QStringLiteral("2m 5s"));
    }

    void testFormatDurationHours()
    {
        QCOMPARE(eMule::formatDuration(3661s), QStringLiteral("1h 1m 1s"));
    }

    void testFormatDurationDays()
    {
        QCOMPARE(eMule::formatDuration(std::chrono::seconds(90061)),
                 QStringLiteral("1d 1h 1m 1s"));
    }

    void testFormatDurationNegative()
    {
        QCOMPARE(eMule::formatDuration(std::chrono::seconds(-5)),
                 QStringLiteral("0s"));
    }

    // ---- EMUSTR macro ----

    void testEmustrMacro()
    {
        const QString s = EMUSTR("test string");
        QCOMPARE(s, QStringLiteral("test string"));
    }

    // ---- Mojibake repair & wire decoding ----

    void testRepairUtf8Mojibake()
    {
        const QString cleanJp = QStringLiteral("sample_\u30C6\u30B9\u30C8\u7D20\u6750 (\u65E5\u672C\u8A9E3).zip");
        // UTF-8 -> Latin-1 -> UTF-8 (includes C1 control code points 0x80..0x9F)
        const QString latin1Moji = QString::fromLatin1(cleanJp.toUtf8());
        QCOMPARE(eMule::repairUtf8Mojibake(latin1Moji), cleanJp);

        // UTF-8 -> CP1252 -> UTF-8 (includes mapped CP1252 bytes and undefined 0x90/0x9D)
        const QByteArray cp1252MojiUtf8(
            "sample_"
            "\xC3\xA3\xC6\x92\xE2\x80\xA0\xC3\xA3\xE2\x80\x9A\xC2\xB9\xC3\xA3\xC6\x92\xCB\x86"
            "\xC3\xA7\xC2\xB4\xC2\xA0\xC3\xA6\xC2\x9D\xC2\x90 "
            "(\xC3\xA6\xE2\x80\x94\xC2\xA5\xC3\xA6\xC5\x93\xC2\xAC\xC3\xA8\xC2\xAA\xC5\xBE" "3).zip");
        QCOMPARE(eMule::repairUtf8Mojibake(QString::fromUtf8(cp1252MojiUtf8)), cleanJp);

        // Chinese, Korean, European, and Cyrillic double-encoded UTF-8
        const QString chinese = QStringLiteral("\u4E2D\u6587\u6E2C\u8A66\u6A94\u6848.zip");
        QCOMPARE(eMule::repairUtf8Mojibake(QString::fromLatin1(chinese.toUtf8())), chinese);
        const QString korean = QStringLiteral("\uD55C\uAD6D\uC5B4\uD14C\uC2A4\uD2B8.mp3");
        QCOMPARE(eMule::repairUtf8Mojibake(QString::fromLatin1(korean.toUtf8())), korean);
        const QString cafe = QStringLiteral("caf\u00E9.mp3");
        QCOMPARE(eMule::repairUtf8Mojibake(QString::fromLatin1(cafe.toUtf8())), cafe);
        const QString munich = QStringLiteral("M\u00FCnchen.mkv");
        QCOMPARE(eMule::repairUtf8Mojibake(QString::fromLatin1(munich.toUtf8())), munich);
        const QString cyrillic = QStringLiteral("\u041F\u0440\u0438\u0432\u0435\u0442.txt");
        QCOMPARE(eMule::repairUtf8Mojibake(QString::fromLatin1(cyrillic.toUtf8())), cyrillic);

        // Triple-encoded UTF-8 (2 repair passes)
        const QString tripleCafe = QString::fromLatin1(QString::fromLatin1(cafe.toUtf8()).toUtf8());
        QCOMPARE(eMule::repairUtf8Mojibake(tripleCafe), cafe);

        // BOM decoded as Latin-1 ("ï»¿") should be stripped on repair
        const QByteArray bomPlusCafe = QByteArrayLiteral("\xEF\xBB\xBF") + cafe.toUtf8();
        QCOMPARE(eMule::repairUtf8Mojibake(QString::fromLatin1(bomPlusCafe)), cafe);

        // Single 2-byte C2/C3 Latin-1 mojibake (degree sign) must still repair
        QCOMPARE(eMule::repairUtf8Mojibake(QStringLiteral("20\u00C2\u00B0C.txt")),
                 QStringLiteral("20\u00B0C.txt"));

        // Clean Unicode and ambiguous Latin-1 strings must stay unchanged
        for (const QString& keep : {
                 cleanJp,
                 cafe,
                 QStringLiteral("\u00FC\u00F6\u00E4"),
                 QStringLiteral("\u00AB\u00C9t\u00E9\u00BB"),
                 QStringLiteral("Am\u00E9lie \u2014 OST"),
                 QStringLiteral("2\u00D7\u00A3"),
                 QStringLiteral("\u00DF\u00B2"),
                 QStringLiteral("CAF\u00C9\u00AE.zip"),
                 QStringLiteral("ROS\u00C9\u00A9.mp3"),
                 QStringLiteral("\u00D8\u00B2_spec.pdf"),
                 QStringLiteral("\u00D8\u00B15mm.dwg"),
                 QStringLiteral("\u00C5\u00B2.txt"),
                 QStringLiteral("\u00DC\u00B0.txt"),
                 QStringLiteral("\u4E2D\u6587\u6A94\u540D.zip"),
             }) {
            QCOMPARE(eMule::repairUtf8Mojibake(keep), keep);
        }
    }

    void testDecodeWireString()
    {
        const QString cleanJp = QStringLiteral("sample_\u30C6\u30B9\u30C8\u7D20\u6750 (\u65E5\u672C\u8A9E3).zip");

        // UTF-8 BOM
        const QByteArray bomUtf8 = QByteArrayLiteral("\xEF\xBB\xBF") + cleanJp.toUtf8();
        QCOMPARE(eMule::decodeWireString(bomUtf8, false, true), cleanJp);

        // Raw UTF-8
        QCOMPARE(eMule::decodeWireString(cleanJp.toUtf8(), true, true), cleanJp);

        // Double-encoded UTF-8
        const QByteArray doubleUtf8 = QString::fromLatin1(cleanJp.toUtf8()).toUtf8();
        QCOMPARE(eMule::decodeWireString(doubleUtf8, true, true), cleanJp);

        // CP1252 fallback (disable ACP so assertion is deterministic on all Windows locales)
        QCOMPARE(eMule::decodeWireString(QByteArrayLiteral("\x80\x97" "ok"), false, false),
                 QStringLiteral("\u20AC\u2014ok"));
    }

    void testFileNameSelectionHelpers()
    {
        const QString cleanJp = QStringLiteral("sample_\u30C6\u30B9\u30C8\u7D20\u6750 (\u65E5\u672C\u8A9E3).zip");
        const QString replacementCorrupt = QStringLiteral("broken_\uFFFD\uFFFD.zip");
        const QString c1Corrupt = QStringLiteral("bad_") + QChar(0x0083) + QStringLiteral(".zip");
        const QString lossyDash = QStringLiteral("sample_----- (---3).zip");
        const QString lossyQ = QStringLiteral("sample_????? (???3).zip");

        QCOMPARE(eMule::fileNameEncodingCorruptionCount(cleanJp), 0);
        QCOMPARE(eMule::fileNameEncodingCorruptionCount(QStringLiteral("Am\u00E9lie \u2014 OST.mp3")), 0);
        QCOMPARE(eMule::fileNameEncodingCorruptionCount(QStringLiteral("L'\u00C9t\u00E9\u00A0: Caf\u00E9\u00A0!.mkv")), 0);
        QCOMPARE(eMule::fileNameEncodingCorruptionCount(replacementCorrupt), 2);
        QCOMPARE(eMule::fileNameEncodingCorruptionCount(c1Corrupt), 1);

        QVERIFY(eMule::isLossyAsciiDegradationOf(lossyDash, cleanJp));
        QVERIFY(eMule::isLossyAsciiDegradationOf(lossyQ, cleanJp));
        QVERIFY(!eMule::isLossyAsciiDegradationOf(cleanJp, lossyDash));
        QVERIFY(!eMule::isLossyAsciiDegradationOf(QStringLiteral("other_file.zip"), cleanJp));
        // Punctuation-only substitutions must not beat high-count clean ASCII names
        QVERIFY(!eMule::isLossyAsciiDegradationOf(QStringLiteral("01_Track_01.mp3"),
                                                  QStringLiteral("01\u30FBTrack\u30FB01.mp3")));
        QVERIFY(!eMule::isLossyAsciiDegradationOf(QStringLiteral("Movie_-_2024.mkv"),
                                                  QStringLiteral("Movie\u2014\u20132024.mkv")));

        // Clean beats corrupted even with lower source count
        QVERIFY(eMule::isBetterFileNameCandidate(cleanJp, 0, replacementCorrupt, 10));
        QVERIFY(!eMule::isBetterFileNameCandidate(replacementCorrupt, 10, cleanJp, 0));

        // Unicode beats its own lossy ASCII degradation even with lower source count
        QVERIFY(eMule::isBetterFileNameCandidate(cleanJp, 0, lossyDash, 5));
        QVERIFY(!eMule::isBetterFileNameCandidate(lossyDash, 5, cleanJp, 0));

        // Between two clean unrelated names, higher count wins
        QVERIFY(eMule::isBetterFileNameCandidate(QStringLiteral("a.zip"), 3, QStringLiteral("b.zip"), 2));
        QVERIFY(!eMule::isBetterFileNameCandidate(QStringLiteral("a.zip"), 2, QStringLiteral("b.zip"), 3));

        // Order-independent set selection across all 6 permutations of a cyclic trio
        const QString other = QStringLiteral("other.zip");
        const eMule::FileNameCandidate a{lossyDash, 10};
        const eMule::FileNameCandidate b{cleanJp, 1};
        const eMule::FileNameCandidate c{other, 5};
        const eMule::FileNameCandidate perms[6][3] = {
            {a, b, c}, {a, c, b}, {b, a, c}, {b, c, a}, {c, a, b}, {c, b, a},
        };
        for (const auto& perm : perms) {
            const std::size_t idx = eMule::selectBestFileNameCandidate(perm);
            QCOMPARE(perm[idx].name, QStringView(other));
        }

        // Lossy pair alone always selects full Unicode regardless of arrival order
        const eMule::FileNameCandidate pair1[2] = {a, b};
        const eMule::FileNameCandidate pair2[2] = {b, a};
        QCOMPARE(pair1[eMule::selectBestFileNameCandidate(pair1)].name, QStringView(cleanJp));
        QCOMPARE(pair2[eMule::selectBestFileNameCandidate(pair2)].name, QStringView(cleanJp));
    }
};

QTEST_MAIN(StringConversionTest)
#include "tst_StringConversion.moc"
