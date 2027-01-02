/// @file tst_KadIO.cpp
/// @brief Tests for KadIO.h — Kad-specific I/O serialization.

#include "TestHelpers.h"

#include "kademlia/KadIO.h"
#include "kademlia/KadUInt128.h"
#include "protocol/Tag.h"
#include "utils/SafeFile.h"
#include "utils/Opcodes.h"

#include <QTest>
#include <QtEndian>

using namespace eMule;
using namespace eMule::kad;

class tst_KadIO : public QObject {
    Q_OBJECT

private slots:
    void fileSizeTagValue_acceptsIntAndBsob8();
    void readWriteUInt128_roundTrip();
    void readWriteKadTag_string();
    void readWriteKadTag_uint64();
    void readWriteKadTag_uint32();
    void readWriteKadTag_uint8_autosize();
    void readWriteKadTag_float();
    void readKadTag_unknownTypeThrows();
    void readWriteKadTag_bsobRoundTrip();
    void readWriteKadTagList_roundTrip();
    void readWriteBsob_roundTrip();
    void readStringUTF8_bomMojibakeAndLegacyFallback();
};

void tst_KadIO::readWriteUInt128_roundTrip()
{
    UInt128 original;
    original.setValueRandom();

    SafeMemFile file;
    io::writeUInt128(file, original);

    file.seek(0, SEEK_SET);
    UInt128 read = io::readUInt128(file);
    QCOMPARE(read, original);
}

void tst_KadIO::readWriteKadTag_string()
{
    Tag original(QByteArrayLiteral("filename"), QStringLiteral("test_file.mp3"));

    SafeMemFile file;
    io::writeKadTag(file, original);

    file.seek(0, SEEK_SET);
    Tag read = io::readKadTag(file);

    QVERIFY(read.isStr());
    QCOMPARE(read.name(), QByteArrayLiteral("filename"));
    QCOMPARE(read.strValue(), QStringLiteral("test_file.mp3"));
}

void tst_KadIO::readWriteKadTag_uint64()
{
    Tag original(QByteArrayLiteral("filesize"), uint64{0x123456789ABCDEF0ULL});

    SafeMemFile file;
    io::writeKadTag(file, original);

    file.seek(0, SEEK_SET);
    Tag read = io::readKadTag(file);

    QVERIFY(read.isInt64());
    QCOMPARE(read.int64Value(), uint64{0x123456789ABCDEF0ULL});
}

void tst_KadIO::readWriteKadTag_uint32()
{
    Tag original(QByteArrayLiteral("type"), uint32{42000});

    SafeMemFile file;
    io::writeKadTag(file, original);

    file.seek(0, SEEK_SET);
    Tag read = io::readKadTag(file);

    QVERIFY(read.isInt());
    QCOMPARE(read.intValue(), uint32{42000});
}

void tst_KadIO::readWriteKadTag_uint8_autosize()
{
    // Value fits in uint8, should auto-size on write
    Tag original(QByteArrayLiteral("rating"), uint32{5});

    SafeMemFile file;
    io::writeKadTag(file, original);

    file.seek(0, SEEK_SET);
    Tag read = io::readKadTag(file);

    // Auto-sized to uint8 on write, normalized back to uint32 on read
    QVERIFY(read.isInt());
    QCOMPARE(read.intValue(), uint32{5});
}

void tst_KadIO::readWriteKadTag_float()
{
    // A FLOAT32 tag must round-trip as a real float, not be reinterpreted as the
    // integer holding its IEEE-754 bits (which the old reader did, so a rating of
    // 3.0 came back as 1077936128).
    Tag original(QByteArrayLiteral("trust"), 3.5f);

    SafeMemFile file;
    io::writeKadTag(file, original);

    file.seek(0, SEEK_SET);
    Tag read = io::readKadTag(file);

    QVERIFY(read.isFloat());
    QVERIFY(!read.isInt());
    QCOMPARE(read.floatValue(), 3.5f);
}

void tst_KadIO::readKadTag_unknownTypeThrows()
{
    // An unsupported tag type must throw FileException (which the packet handlers
    // catch and drop), NOT log-and-return a dummy value that leaves the value
    // bytes unread and desyncs the rest of the stream.
    SafeMemFile file;
    file.writeUInt8(0x99);         // bogus tag type
    file.writeUInt16(1);           // 1-byte name
    file.writeUInt8(0x01);
    file.seek(0, SEEK_SET);

    QVERIFY_THROWS_EXCEPTION(FileException, io::readKadTag(file));
}

void tst_KadIO::readWriteKadTag_bsobRoundTrip()
{
    // A BSOB tag must survive a write→read cycle as BSOB and must NOT be re-emitted
    // as an (illegal-in-Kad) BLOB. The old code collapsed BSOB onto TAGTYPE_BLOB.
    const QByteArray payload = QByteArrayLiteral("\x0A\x0B\x0C\x0D");
    Tag original = Tag::makeBsob(QByteArrayLiteral("aich"), payload);

    SafeMemFile file;
    io::writeKadTag(file, original);

    // The wire type byte must be BSOB (0x0A), never BLOB (0x07).
    file.seek(0, SEEK_SET);
    QCOMPARE(file.readUInt8(), static_cast<uint8>(TAGTYPE_BSOB));

    file.seek(0, SEEK_SET);
    Tag read = io::readKadTag(file);
    QVERIFY(read.isBsob());
    QVERIFY(!read.isBlob());
    QCOMPARE(read.blobValue(), payload);
}

void tst_KadIO::readWriteKadTagList_roundTrip()
{
    std::vector<Tag> tags;
    tags.emplace_back(QByteArrayLiteral("name"), QStringLiteral("hello.txt"));
    tags.emplace_back(QByteArrayLiteral("size"), uint32{1024});
    tags.emplace_back(QByteArrayLiteral("big"), uint64{0xFFFFFFFFFFULL});

    SafeMemFile file;
    io::writeKadTagList(file, tags);

    file.seek(0, SEEK_SET);
    auto readTags = io::readKadTagList(file);

    QCOMPARE(readTags.size(), tags.size());
    QVERIFY(readTags[0].isStr());
    QCOMPARE(readTags[0].strValue(), QStringLiteral("hello.txt"));
    QVERIFY(readTags[1].isInt());
    QCOMPARE(readTags[1].intValue(), uint32{1024});
}

void tst_KadIO::readWriteBsob_roundTrip()
{
    QByteArray original = QByteArrayLiteral("\x01\x02\x03\x04\x05");

    SafeMemFile file;
    io::writeBsob(file, original);

    file.seek(0, SEEK_SET);
    QByteArray read = io::readBsob(file);

    QCOMPARE(read, original);
}

// 0.50a sends > 4 GiB sizes as BSOB(8) LE (MFC Search.cpp:1082).
void tst_KadIO::fileSizeTagValue_acceptsIntAndBsob8()
{
    constexpr uint64 kBig = 0x0000000140000123ull;
    QByteArray le(8, '\0');
    qToLittleEndian<quint64>(kBig, le.data());

    QCOMPARE(io::fileSizeTagValue(Tag(uint8{FT_FILESIZE}, uint32{1000})), uint64{1000});
    QCOMPARE(io::fileSizeTagValue(Tag(uint8{FT_FILESIZE}, kBig)), kBig);
    QCOMPARE(io::fileSizeTagValue(Tag::makeBsob(uint8{FT_FILESIZE}, le)), kBig);

    // Round trip through the wire reader too
    SafeMemFile f;
    io::writeKadTagBsob(f, QByteArray(1, char(FT_FILESIZE)), le);
    f.seek(0, SEEK_SET);
    QCOMPARE(io::fileSizeTagValue(io::readKadTag(f)), kBig);

    QCOMPARE(io::fileSizeTagValue(Tag::makeBsob(uint8{FT_FILESIZE}, le.left(7))), uint64{0});
    QCOMPARE(io::fileSizeTagValue(Tag(uint8{FT_FILESIZE}, QStringLiteral("x"))), uint64{0});
}

void tst_KadIO::readStringUTF8_bomMojibakeAndLegacyFallback()
{
    const QString cleanJp = QStringLiteral("sample_\u30C6\u30B9\u30C8\u7D20\u6750 (\u65E5\u672C\u8A9E3).zip");

    // BOM + UTF-8: BOM must be stripped cleanly
    {
        const QByteArray payload = QByteArrayLiteral("\xEF\xBB\xBF") + cleanJp.toUtf8();
        SafeMemFile f;
        f.writeUInt16(static_cast<uint16>(payload.size()));
        f.write(payload.constData(), payload.size());
        f.seek(0, SEEK_SET);
        QCOMPARE(io::readStringUTF8(f, true), cleanJp);
    }

    // Double-encoded UTF-8 (Latin-1 -> UTF-8) must be repaired
    {
        const QString mojibake = QString::fromLatin1(cleanJp.toUtf8());
        SafeMemFile f;
        io::writeStringUTF8(f, mojibake);
        f.seek(0, SEEK_SET);
        QCOMPARE(io::readStringUTF8(f, true), cleanJp);
    }

    // Invalid UTF-8 bytes fall back via optACP/CP1252 instead of U+FFFD
    {
        SafeMemFile f;
        f.writeUInt16(2);
        f.writeUInt8(0x80);
        f.writeUInt8(0x97);
        f.seek(0, SEEK_SET);
        const QString decoded = io::readStringUTF8(f, false);
        QCOMPARE(decoded, QStringLiteral("\u20AC\u2014"));
    }

    // Declared length exceeding remaining data must throw FileException
    {
        SafeMemFile f;
        f.writeUInt16(10);
        f.writeUInt8('a');
        f.writeUInt8('b');
        f.seek(0, SEEK_SET);
        QVERIFY_THROWS_EXCEPTION(FileException, (void)io::readStringUTF8(f, true));
    }
}

QTEST_GUILESS_MAIN(tst_KadIO)
#include "tst_KadIO.moc"
