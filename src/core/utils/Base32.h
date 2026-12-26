#pragma once

/// @file Base32.h
/// @brief RFC 4648 base32, lower case, no padding (ed3k links and keys).
/// Qt Core only: the phone app (libs/qDonkey) uses it too.

#include <QByteArray>
#include <QByteArrayView>
#include <QString>

#include <optional>

namespace eMule {

[[nodiscard]] inline QString toBase32(QByteArrayView bytes)
{
    static constexpr char kAlphabet[] = "abcdefghijklmnopqrstuvwxyz234567";
    QString out;
    quint32 acc = 0;
    int bits = 0;
    for (const char c : bytes) {
        acc = (acc << 8) | quint8(c);
        bits += 8;
        while (bits >= 5) {
            bits -= 5;
            out.append(QLatin1Char(kAlphabet[(acc >> bits) & 0x1f]));
        }
    }
    if (bits > 0)
        out.append(QLatin1Char(kAlphabet[(acc << (5 - bits)) & 0x1f]));
    return out;
}

/// nullopt on a character outside the alphabet (case ignored)
[[nodiscard]] inline std::optional<QByteArray> decodeBase32(QStringView text)
{
    QByteArray out;
    quint64 acc = 0;
    int bits = 0;
    for (const QChar ch : text) {
        const QChar c = ch.toLower();
        int v = -1;
        if (c >= u'a' && c <= u'z')
            v = c.unicode() - u'a';
        else if (c >= u'2' && c <= u'7')
            v = c.unicode() - u'2' + 26;
        if (v < 0)
            return std::nullopt;
        acc = (acc << 5) | quint64(v);
        bits += 5;
        if (bits >= 8) {
            bits -= 8;
            out.append(char((acc >> bits) & 0xFF));
        }
    }
    return out;
}

} // namespace eMule
