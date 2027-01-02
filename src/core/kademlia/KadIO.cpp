#include "pch.h"
/// @file KadIO.cpp
/// @brief Kad-specific I/O implementation.

#include "kademlia/KadIO.h"
#include "kademlia/KadLog.h"
#include "utils/StringUtils.h"

#include <QtEndian>


namespace eMule::kad::io {

// ---------------------------------------------------------------------------
// UInt128
// ---------------------------------------------------------------------------

UInt128 readUInt128(FileDataIO& f)
{
    // MFC format: 4 × uint32 in host byte order (little-endian on x86)
    UInt128 val;
    f.read(val.getDataPtr(), 16);
    return val;
}

void writeUInt128(FileDataIO& f, const UInt128& val)
{
    f.write(val.getData(), 16);
}

// ---------------------------------------------------------------------------
// BSOB (binary small object)
// ---------------------------------------------------------------------------

QByteArray readBsob(FileDataIO& f)
{
    uint8 len = f.readUInt8();
    QByteArray data(len, Qt::Uninitialized);
    if (len > 0)
        f.read(data.data(), len);
    return data;
}

void writeBsob(FileDataIO& f, const QByteArray& data)
{
    auto len = static_cast<uint8>(data.size());
    f.writeUInt8(len);
    if (len > 0)
        f.write(data.constData(), len);
}

// ---------------------------------------------------------------------------
// Float
// ---------------------------------------------------------------------------

float readFloat(FileDataIO& f)
{
    float val = 0.0f;
    f.read(&val, sizeof(val));
    return val;
}

void writeFloat(FileDataIO& f, float val)
{
    f.write(&val, sizeof(val));
}

// ---------------------------------------------------------------------------
// UTF-8 strings
// ---------------------------------------------------------------------------

QString readStringUTF8(FileDataIO& f, bool optACP)
{
    uint16 len = f.readUInt16();
    if (len == 0)
        return {};
    // before the buffer: the length is the peer's word
    if (static_cast<qint64>(len) > f.length() - f.position())
        throw FileException("Kad string length exceeds remaining data");
    QByteArray raw(len, Qt::Uninitialized);
    f.read(raw.data(), len);
    if (optACP && !raw.isValidUtf8())
        return decodeCp1252(raw);
    return QString::fromUtf8(raw);   // drops a leading BOM
}

void writeStringUTF8(FileDataIO& f, const QString& str)
{
    QByteArray utf8 = str.toUtf8();
    f.writeUInt16(static_cast<uint16>(utf8.size()));
    if (!utf8.isEmpty())
        f.write(utf8.constData(), utf8.size());
}

// ---------------------------------------------------------------------------
// Kad tag read
// ---------------------------------------------------------------------------

Tag readKadTag(FileDataIO& f, bool optACP)
{
    // Kad tag format:
    //   1 byte  — type
    //   2 bytes — name length
    //   N bytes — name (UTF-8 string, no 0x80 shortcut like ED2K)
    //   value   — depends on type

    uint8 type = f.readUInt8();
    uint16 nameLen = f.readUInt16();
    QByteArray name(nameLen, Qt::Uninitialized);
    if (nameLen > 0)
        f.read(name.data(), nameLen);

    // When the name is a single byte, it represents a numeric tag ID
    // (e.g. FT_FILENAME = 0x01).  Use the nameId-based Tag constructors
    // so that tag.nameId() returns the correct value for switch dispatch.
    const bool hasNumericId = (nameLen == 1);
    const uint8 numericId = hasNumericId ? static_cast<uint8>(name[0]) : 0;

    switch (type) {
    case TAGTYPE_STRING: {
        QString val = readStringUTF8(f, optACP);
        if (hasNumericId) return Tag(numericId, val);
        return Tag(std::move(name), val);
    }
    case TAGTYPE_UINT64: {
        uint64 val = f.readUInt64();
        if (hasNumericId) return Tag(numericId, val);
        return Tag(std::move(name), val);
    }
    case TAGTYPE_UINT32: {
        uint32 val = f.readUInt32();
        if (hasNumericId) return Tag(numericId, val);
        return Tag(std::move(name), val);
    }
    case TAGTYPE_UINT16: {
        // Normalize to uint32 on read
        uint32 val = f.readUInt16();
        if (hasNumericId) return Tag(numericId, val);
        return Tag(std::move(name), val);
    }
    case TAGTYPE_UINT8: {
        // Normalize to uint32 on read
        uint32 val = f.readUInt8();
        if (hasNumericId) return Tag(numericId, val);
        return Tag(std::move(name), val);
    }
    case TAGTYPE_FLOAT32: {
        // Read into a real float tag. The prior code reinterpreted the IEEE-754
        // bits as a uint32, so a rating of 3.0 became 1077936128 and was
        // re-serialized as an int (MFC reads a proper CKadTagFloat, DataIO.cpp:199).
        float val = readFloat(f);
        if (hasNumericId) return Tag(numericId, val);
        return Tag(std::move(name), val);
    }
    case TAGTYPE_HASH: {
        uint8 hash[16];
        f.read(hash, 16);
        if (hasNumericId) return Tag(numericId, hash);
        return Tag(std::move(name), hash);
    }
    case TAGTYPE_BSOB: {
        QByteArray bsob = readBsob(f);
        if (hasNumericId) return Tag::makeBsob(numericId, std::move(bsob));
        return Tag::makeBsob(std::move(name), std::move(bsob));
    }
    // No TAGTYPE_BLOB case: Kad has no BLOB type (0x07). STR1–STR22 compact
    // strings are an ED2K-only encoding and never appear on the Kad wire. Both
    // fall through to the unsupported-type throw, matching official
    // DataIO.cpp:219-220 (throw CNotSupportedException) which drops the packet.
    default:
        // Must be FileException so the per-handler catch(const FileException&)
        // sites drop the packet; any other exception type escapes them and
        // terminates the daemon via the (uncaught) Qt slot dispatch.
        logKad(QStringLiteral("Kad: unsupported tag type 0x%1").arg(type, 2, 16, QChar(u'0')));
        throw FileException("Kad: unsupported tag type");
    }
}

// ---------------------------------------------------------------------------
// Kad tag write
// ---------------------------------------------------------------------------

void writeKadTag(FileDataIO& f, const Tag& tag)
{
    // Kad format: type byte, uint16 name length, name bytes, value
    // TAGTYPE_UINT auto-sizes to smallest uint type

    // Numeric-ID tags (created via Tag(uint8, ...)) have m_name empty but
    // m_nameId set.  Kad wire format requires the ID as a 1-byte name.
    // MFC always stores the ID byte in m_name; we reconstruct it here.
    QByteArray tagName = tag.name();
    if (tagName.isEmpty() && tag.nameId() > 0)
        tagName = QByteArray(1, static_cast<char>(tag.nameId()));

    if (tag.isStr()) {
        f.writeUInt8(TAGTYPE_STRING);
        f.writeUInt16(static_cast<uint16>(tagName.size()));
        if (!tagName.isEmpty())
            f.write(tagName.constData(), tagName.size());
        writeStringUTF8(f, tag.strValue());
    } else if (tag.isInt64(true)) {
        uint64 val = tag.int64Value();
        // Auto-size: pick smallest representation
        if (val <= 0xFF) {
            f.writeUInt8(TAGTYPE_UINT8);
            f.writeUInt16(static_cast<uint16>(tagName.size()));
            if (!tagName.isEmpty())
                f.write(tagName.constData(), tagName.size());
            f.writeUInt8(static_cast<uint8>(val));
        } else if (val <= 0xFFFF) {
            f.writeUInt8(TAGTYPE_UINT16);
            f.writeUInt16(static_cast<uint16>(tagName.size()));
            if (!tagName.isEmpty())
                f.write(tagName.constData(), tagName.size());
            f.writeUInt16(static_cast<uint16>(val));
        } else if (val <= 0xFFFFFFFF) {
            f.writeUInt8(TAGTYPE_UINT32);
            f.writeUInt16(static_cast<uint16>(tagName.size()));
            if (!tagName.isEmpty())
                f.write(tagName.constData(), tagName.size());
            f.writeUInt32(static_cast<uint32>(val));
        } else {
            f.writeUInt8(TAGTYPE_UINT64);
            f.writeUInt16(static_cast<uint16>(tagName.size()));
            if (!tagName.isEmpty())
                f.write(tagName.constData(), tagName.size());
            f.writeUInt64(val);
        }
    } else if (tag.isFloat()) {
        f.writeUInt8(TAGTYPE_FLOAT32);
        f.writeUInt16(static_cast<uint16>(tagName.size()));
        if (!tagName.isEmpty())
            f.write(tagName.constData(), tagName.size());
        writeFloat(f, tag.floatValue());
    } else if (tag.isHash()) {
        f.writeUInt8(TAGTYPE_HASH);
        f.writeUInt16(static_cast<uint16>(tagName.size()));
        if (!tagName.isEmpty())
            f.write(tagName.constData(), tagName.size());
        f.write(tag.hashValue(), 16);
    } else if (tag.isBsob()) {
        // Kad has no BLOB type — binary payloads go on the wire as BSOB.
        writeKadTagBsob(f, tagName, tag.blobValue());
    } else {
        // Fallback: write as uint32 0
        f.writeUInt8(TAGTYPE_UINT32);
        f.writeUInt16(static_cast<uint16>(tagName.size()));
        if (!tagName.isEmpty())
            f.write(tagName.constData(), tagName.size());
        f.writeUInt32(0);
    }
}

void writeKadTagBsob(FileDataIO& f, const QByteArray& tagName, const QByteArray& bsobData)
{
    f.writeUInt8(TAGTYPE_BSOB);
    f.writeUInt16(static_cast<uint16>(tagName.size()));
    if (!tagName.isEmpty())
        f.write(tagName.constData(), tagName.size());
    writeBsob(f, bsobData);
}

// ---------------------------------------------------------------------------
// Kad tag list
// ---------------------------------------------------------------------------

std::vector<Tag> readKadTagList(FileDataIO& f, bool optACP)
{
    // MFC ReadTagList uses ReadByte() — single uint8 for tag count
    uint8 count = f.readUInt8();
    std::vector<Tag> tags;
    tags.reserve(count);
    for (uint8 i = 0; i < count; ++i)
        tags.push_back(readKadTag(f, optACP));
    return tags;
}

void writeKadTagList(FileDataIO& f, const std::vector<Tag>& tags)
{
    // MFC WriteTagList uses WriteByte() — single uint8 for tag count
    f.writeUInt8(static_cast<uint8>(tags.size()));
    for (const auto& tag : tags)
        writeKadTag(f, tag);
}

uint64 fileSizeTagValue(const Tag& tag)
{
    if (tag.isInt())
        return tag.intValue();
    if (tag.isInt64(false))
        return tag.int64Value();
    if (tag.isBsob() && tag.blobValue().size() == 8)
        return qFromLittleEndian<quint64>(tag.blobValue().constData());
    return 0;
}

} // namespace eMule::kad::io
