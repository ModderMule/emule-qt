/// @file RoomIdentity.cpp
/// @brief A room member key as link and code — implementation.

#include "utils/RoomIdentity.h"

#include "utils/Base32.h"

#include <QCborArray>
#include <QCborValue>
#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>

namespace eMule {

namespace {

constexpr int kVersion = 1;
constexpr qsizetype kMaxText = 64;      // nick, title: the code stays small
constexpr qsizetype kMaxAdmit = 4096;
const QString kPrefix = QStringLiteral("ed3k:member?");
const QString kRoomPrefix = QStringLiteral("ed3k:room?");

// ToDo: drop old rooms (32-byte s) by February 2027: kSecretSize, isSecret(), sealedFromGateway()
constexpr qsizetype kSecretSize = 32;    // s, first form: a gateway could read the posts
constexpr qsizetype kSecret2Size = 33;   // 0x02 + 32 random bytes: it can't

bool isSecret(const QByteArray& s)
{
    return s.size() == kSecretSize || (s.size() == kSecret2Size && s.front() == '\x02');
}

/// key, id, s of a room link as bytes; key empty: no room link
struct RoomParts {
    QByteArray key, id, secret;
};

RoomParts partsOf(const QString& link)
{
    RoomParts p;
    if (!link.startsWith(kRoomPrefix, Qt::CaseInsensitive))
        return p;
    const QUrlQuery q(link.mid(kRoomPrefix.size()));
    const auto bytes = [&q](const QString& name) {
        return decodeBase32(q.queryItemValue(name).toLower()).value_or(QByteArray());
    };
    const QByteArray key = bytes(QStringLiteral("key"));
    const QByteArray id = bytes(QStringLiteral("id"));
    const QByteArray secret = bytes(QStringLiteral("s"));
    // room.md §1.3
    if (key.size() != 32 || id.isEmpty() || id.size() > 16 || (q.hasQueryItem(QStringLiteral("s")) && !isSecret(secret)))
        return p;
    return {key, id, secret};
}

} // namespace

bool RoomIdentity::isPrivate() const
{
    return !partsOf(link).secret.isEmpty();
}

bool RoomIdentity::sealedFromGateway(const QString& link)
{
    return partsOf(link).secret.size() == kSecret2Size;
}

bool RoomIdentity::isValid() const
{
    return seed.size() == 32 && !partsOf(link).key.isEmpty();
}

QString RoomIdentity::toCode() const
{
    if (!isValid())
        return {};
    const RoomParts p = partsOf(link);
    const QCborArray a{kVersion, p.key, p.id, p.secret, seed, nick.left(kMaxText), title.left(kMaxText), admit};
    return QString::fromLatin1(a.toCborValue().toCbor().toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
}

std::optional<RoomIdentity> RoomIdentity::fromCode(const QString& code)
{
    const auto raw = QByteArray::fromBase64Encoding(code.toLatin1(), QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals
                                                                         | QByteArray::AbortOnBase64DecodingErrors);
    if (!raw)
        return std::nullopt;
    const QCborArray a = QCborValue::fromCbor(*raw).toArray();
    if (a.size() < 8 || a.at(0).toInteger() != kVersion)
        return std::nullopt;
    const QByteArray key = a.at(1).toByteArray(), id = a.at(2).toByteArray(), secret = a.at(3).toByteArray();
    RoomIdentity r;
    r.seed = a.at(4).toByteArray();
    r.nick = a.at(5).toString().left(kMaxText);
    r.title = a.at(6).toString().left(kMaxText);
    r.admit = a.at(7).toByteArray();
    if (r.admit.size() > kMaxAdmit || (!secret.isEmpty() && !isSecret(secret)))
        return std::nullopt;
    r.link = kRoomPrefix + QStringLiteral("key=") + toBase32(key) + QStringLiteral("&id=") + toBase32(id);
    if (!secret.isEmpty())
        r.link += QStringLiteral("&s=") + toBase32(secret);
    if (!r.title.isEmpty())
        r.link += QStringLiteral("&dn=") + QString::fromLatin1(QUrl::toPercentEncoding(r.title));
    return r.isValid() ? std::optional(r) : std::nullopt;
}

QString RoomIdentity::toLink() const
{
    const QString code = toCode();
    return code.isEmpty() ? QString() : QString(kPrefix + QStringLiteral("c=") + code);
}

std::optional<RoomIdentity> RoomIdentity::fromLink(const QString& text)
{
    static const QRegularExpression blanks(QStringLiteral("\\s"));
    QString t = text;
    t.remove(blanks);
    if (!isLink(t))
        return std::nullopt;
    return fromCode(QUrlQuery(t.mid(kPrefix.size())).queryItemValue(QStringLiteral("c")));
}

bool RoomIdentity::isLink(const QString& text)
{
    return text.trimmed().startsWith(kPrefix, Qt::CaseInsensitive);
}

} // namespace eMule
