#pragma once

/// @file HexId.h
/// @brief A hash or root kept as raw bytes, read and written as hex text.

#include <QByteArray>
#include <QHashFunctions>
#include <QString>

#include <array>
#include <cstdint>

namespace eMule {

enum class HexCase { Upper, Lower };

/// N bytes instead of a string of 2N characters: a list row holds one or two, for tens of
/// thousands of rows. Always shown in the case the core sends it in. Text that is not
/// exactly 2N hex digits reads as none.
template<std::size_t N, HexCase Case>
class HexId {
public:
    using Bytes = std::array<std::uint8_t, N>;

    HexId() = default;
    // assignment only: a converting constructor makes `cond ? QString() : id` ambiguous
    HexId& operator=(const QString& hex) { *this = fromHex(hex); return *this; }

    [[nodiscard]] static HexId fromHex(const QString& hex)
    {
        HexId id;
        if (hex.size() != qsizetype(2 * N))
            return id;
        for (std::size_t i = 0; i < N; ++i) {
            const int hi = digit(hex.at(qsizetype(2 * i)));
            const int lo = digit(hex.at(qsizetype(2 * i + 1)));
            if (hi < 0 || lo < 0)
                return {};
            id.m_bytes[i] = static_cast<std::uint8_t>(hi << 4 | lo);
        }
        id.m_set = true;
        return id;
    }

    [[nodiscard]] bool isEmpty() const { return !m_set; }
    [[nodiscard]] const Bytes& bytes() const { return m_bytes; }
    [[nodiscard]] QString toString() const
    {
        if (!m_set)
            return {};
        const char* digits = Case == HexCase::Upper ? "0123456789ABCDEF" : "0123456789abcdef";
        QString s(qsizetype(2 * N), Qt::Uninitialized);
        QChar* out = s.data();
        for (const std::uint8_t b : m_bytes) {
            *out++ = QLatin1Char(digits[b >> 4]);
            *out++ = QLatin1Char(digits[b & 15]);
        }
        return s;
    }
    operator QString() const { return toString(); }   // NOLINT: reads as the text it stands for

    bool operator==(const HexId&) const = default;

    friend size_t qHash(const HexId& id, size_t seed = 0) noexcept
    {
        return qHashBits(id.m_bytes.data(), N, seed);
    }

private:
    [[nodiscard]] static int digit(QChar c)
    {
        const char16_t u = c.unicode();
        if (u >= u'0' && u <= u'9')
            return u - u'0';
        if (u >= u'A' && u <= u'F')
            return u - u'A' + 10;
        if (u >= u'a' && u <= u'f')
            return u - u'a' + 10;
        return -1;
    }

    Bytes m_bytes{};
    bool m_set = false;
};

/// An MD4 file hash, as md4str() writes it
using Md4Id = HexId<16, HexCase::Upper>;
/// An ed3k root
using RootId = HexId<32, HexCase::Lower>;

} // namespace eMule
