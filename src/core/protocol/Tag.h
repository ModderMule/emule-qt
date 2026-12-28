#pragma once

/// @file Tag.h
/// @brief ED2K tag system — modern C++23 replacement for MFC CTag.
///
/// Replaces the CTag class from the original Packets.h. Uses std::variant
/// instead of raw union + manual memory management for type-safe storage.

#include "utils/SafeFile.h"
#include "utils/Types.h"
#include "utils/Opcodes.h"

#include <QByteArray>
#include <QString>

#include <array>
#include <variant>

namespace eMule {

class Tag {
public:
    // Construction from numeric name ID + value
    Tag(uint8 nameId, uint32 value);
    Tag(uint8 nameId, uint64 value);
    Tag(uint8 nameId, const QString& value);
    Tag(uint8 nameId, float value);
    Tag(uint8 nameId, const uint8* hash16);
    Tag(uint8 nameId, QByteArray blobData);

    // Construction from string name + value
    Tag(QByteArray name, uint32 value);
    Tag(QByteArray name, uint64 value);
    Tag(QByteArray name, const QString& value);
    Tag(QByteArray name, float value);
    Tag(QByteArray name, QByteArray blobData);
    Tag(QByteArray name, const uint8* hash16);

    // BSOB (Kad binary small object) — a distinct wire type from BLOB. Kad has
    // no BLOB type, so BSOB must never be collapsed onto TAGTYPE_BLOB or it
    // would be re-serialized as an (illegal) BLOB that official peers reject.
    static Tag makeBsob(uint8 nameId, QByteArray data);
    static Tag makeBsob(QByteArray name, QByteArray data);

    // Deserialization constructor (reads from stream)
    Tag(FileDataIO& data, bool optUTF8);

    // Copy/move
    Tag(const Tag& other) = default;
    Tag& operator=(const Tag& other) = default;
    Tag(Tag&&) noexcept = default;
    Tag& operator=(Tag&&) noexcept = default;
    ~Tag() = default;

    // Type queries
    [[nodiscard]] uint8 type() const;
    [[nodiscard]] uint8 nameId() const;
    [[nodiscard]] const QByteArray& name() const;
    [[nodiscard]] bool hasName() const;

    [[nodiscard]] bool isStr() const;
    [[nodiscard]] bool isInt() const;
    [[nodiscard]] bool isInt64(bool orInt32 = true) const;
    [[nodiscard]] bool isFloat() const;
    [[nodiscard]] bool isHash() const;
    [[nodiscard]] bool isBlob() const;
    [[nodiscard]] bool isBsob() const;
    /// Can the ed2k writers store it? Not a skipped (bool, unknown) or a Kad-only (BSOB) type.
    [[nodiscard]] bool isWritable() const;

    // Value access
    [[nodiscard]] uint32 intValue() const;
    [[nodiscard]] uint64 int64Value() const;
    [[nodiscard]] const QString& strValue() const;
    [[nodiscard]] float floatValue() const;
    [[nodiscard]] const uint8* hashValue() const;
    [[nodiscard]] const QByteArray& blobValue() const;
    /// RAM held outside sizeof(Tag): name and string/blob payloads (estimate).
    [[nodiscard]] std::size_t heapBytes() const;

    // Mutators
    void setInt(uint32 val);
    void setInt64(uint64 val);
    void setStr(const QString& val);

    // Serialization
    bool writeTagToFile(FileDataIO& file, UTF8Mode encode = UTF8Mode::None) const;
    bool writeNewEd2kTag(FileDataIO& data, UTF8Mode encode = UTF8Mode::None) const;

private:
    using HashArray = std::array<uint8, 16>;
    using Value = std::variant<std::monostate, uint64, QString, float, HashArray, QByteArray>;

    Value m_value;
    QByteArray m_name;
    uint8 m_type = TAGTYPE_NONE;
    uint8 m_nameId = 0;
};

/// Most tags a packet from the network may carry.
inline constexpr uint32 kMaxWireTags = 256;
/// Our own files (a part.met holds two tags per gap): bounded by the bytes left only.
inline constexpr uint32 kMaxFileTags = UINT32_MAX;

/// Throws unless @p count fits @p maxTags and the bytes left in @p data.
inline void checkTagCount(const FileDataIO& data, uint32 count, uint32 maxTags)
{
    if (count > maxTags || static_cast<qint64>(count) > data.length() - data.position())
        throw FileException("Implausible tag count");
}

/// Reads a uint32 tag count and validates it before any tag is built.
[[nodiscard]] inline uint32 readTagCount(FileDataIO& data, uint32 maxTags)
{
    const uint32 count = data.readUInt32();
    checkTagCount(data, count, maxTags);
    return count;
}

} // namespace eMule
