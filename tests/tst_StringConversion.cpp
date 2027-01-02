#include <QTest>

#include "FileNameSamples.h"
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

    // ---- Windows-1252 and the UTF-8 guess ----

    void testCp1252KeepsEveryByte()
    {
        QByteArray all;
        for (int b = 0; b < 256; ++b)
            all.append(static_cast<char>(b));
        const QString text = eMule::decodeCp1252(all);
        QCOMPARE(text.size(), 256);
        QCOMPARE(eMule::encodeCp1252(text), all);
        QCOMPARE(text.at(0x80), QChar(0x20AC));
        QCOMPARE(text.at(0x81), QChar(0x0081));   // undefined
        QCOMPARE(text.at(0x96), QChar(0x2013));
        QCOMPARE(text.at(0xFC), QChar(0x00FC));
        QCOMPARE(eMule::encodeCp1252(QStringLiteral("한a")), QByteArray("?a"));
    }

    void testCp1252WesternNames()
    {
        QCOMPARE(eMule::decodeCp1252(QByteArray("Gro\xDF\x96Klein")), QStringLiteral("Groß–Klein"));
        QCOMPARE(eMule::decodeCp1252(QByteArray("Ni\xF1o \x93""A\x94")), QStringLiteral("Niño “A”"));
        for (const QString& name : eMule::testing::westernFileNames()) {
            const QByteArray raw = eMule::encodeCp1252(name);
            QVERIFY2(raw.count('?') == name.count(u'?'), qPrintable(name));
            QCOMPARE(eMule::decodeCp1252(raw), name);
        }
    }

    void testLooksLikeUtf8()
    {
        for (const QString& name : eMule::testing::westernFileNames()) {
            QVERIFY2(eMule::looksLikeUtf8(name.toUtf8()), qPrintable(name));
            QVERIFY2(!eMule::looksLikeUtf8(eMule::encodeCp1252(name)), qPrintable(name));
        }
        for (const QString& name : eMule::testing::unicodeFileNames()) {
            if (name == QStringLiteral("Männer.mp3").normalized(QString::NormalizationForm_D))
                continue;   // one lone combining mark: too little to tell
            QVERIFY2(eMule::looksLikeUtf8(name.toUtf8()), qPrintable(name));
        }
        for (const QByteArray& raw : eMule::testing::legacyCodepageNames())
            QVERIFY2(!eMule::looksLikeUtf8(raw), raw.toHex().constData());
        QVERIFY(!eMule::looksLikeUtf8("plain.mp3"));   // ASCII reads the same either way
        QVERIFY(!eMule::looksLikeUtf8({}));
    }

    // ---- EMUSTR macro ----

    void testEmustrMacro()
    {
        const QString s = EMUSTR("test string");
        QCOMPARE(s, QStringLiteral("test string"));
    }
};

QTEST_MAIN(StringConversionTest)
#include "tst_StringConversion.moc"
