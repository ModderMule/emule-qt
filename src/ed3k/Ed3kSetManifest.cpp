/// @file Ed3kSetManifest.cpp
/// @brief A set manifest read for the GUI and the downloads — implementation.

#include "Ed3kSetManifest.h"

#include "Ed3kProto.h"

#include <QDir>
#include <QRegularExpression>

#include <cstring>

namespace eMule::ed3k {

namespace {

// was: the reader here, now Ed3kProto.h (shared with Ed3kPaid)
using Reader = Ed3kProtoReader;

// // protobuf wire reading, just enough for SetFile / FileSet / Member
// class Reader {
// public:
//     explicit Reader(QByteArrayView data) : m_data(data) {}
//
//     [[nodiscard]] bool atEnd() const { return m_pos >= m_data.size(); }
//
//     bool varint(std::uint64_t& out)
//     {
//         out = 0;
//         for (int shift = 0; shift < 64; shift += 7) {
//             if (m_pos >= m_data.size())
//                 return false;
//             const auto b = std::uint8_t(m_data[m_pos++]);
//             out |= std::uint64_t(b & 0x7F) << shift;
//             if ((b & 0x80) == 0)
//                 return true;
//         }
//         return false;
//     }
//
//     /// field number and wire type of the next field
//     bool tag(std::uint32_t& field, std::uint32_t& wire)
//     {
//         std::uint64_t t = 0;
//         if (!varint(t) || (t >> 3) == 0 || (t >> 3) > 0x1FFFFFFF)
//             return false;
//         field = std::uint32_t(t >> 3);
//         wire = std::uint32_t(t & 7);
//         return true;
//     }
//
//     bool bytes(QByteArrayView& out)
//     {
//         std::uint64_t len = 0;
//         if (!varint(len) || len > std::uint64_t(m_data.size() - m_pos))
//             return false;
//         out = m_data.sliced(m_pos, qsizetype(len));
//         m_pos += qsizetype(len);
//         return true;
//     }
//
//     /// skips a field of wire type @p wire
//     bool skip(std::uint32_t wire)
//     {
//         std::uint64_t v = 0;
//         QByteArrayView b;
//         switch (wire) {
//         case 0: return varint(v);
//         case 1: return advance(8);
//         case 2: return bytes(b);
//         case 5: return advance(4);
//         default: return false;
//         }
//     }
//
// private:
//     bool advance(qsizetype n)
//     {
//         if (n > m_data.size() - m_pos)
//             return false;
//         m_pos += n;
//         return true;
//     }
//
//     QByteArrayView m_data;
//     qsizetype m_pos = 0;
// };

constexpr std::array<std::uint8_t, 32> kEmptyBlake3Root{
    0xaf, 0x13, 0x49, 0xb9, 0xf5, 0xf9, 0xa1, 0xa6, 0xa0, 0x40, 0x4d, 0xea, 0x36, 0xdc, 0xc9, 0x49,
    0x9b, 0xcb, 0x25, 0xc9, 0xad, 0xc1, 0x12, 0xb7, 0xcc, 0x9a, 0x93, 0xca, 0xe4, 0x1f, 0x32, 0x62};
constexpr std::uint32_t kInfoMax = 32u * 1024u * 1024u;        // torrent.md §3
constexpr std::uint32_t kArticleListMax = 32u * 1024u * 1024u; // usenet.md §3
constexpr qsizetype kMessageIdMax = 248;                       // usenet.md §1

bool validMessageId(QByteArrayView id)
{
    if (id.isEmpty() || id.size() > kMessageIdMax)
        return false;
    for (const char ch : id) {
        const auto c = std::uint8_t(ch);
        if (c < 0x21 || c > 0x7E || c == '<' || c == '>')
            return false;
    }
    return true;
}

struct RawMember {
    Ed3kSetEntry entry;
    QString name;
    std::uint32_t dir = 0;
};

std::optional<RawMember> parseMember(QByteArrayView data)
{
    Reader r(data);
    RawMember m;
    bool hasRoot = false;
    while (!r.atEnd()) {
        std::uint32_t field = 0;
        std::uint32_t wire = 0;
        if (!r.tag(field, wire))
            return std::nullopt;
        QByteArrayView b;
        std::uint64_t v = 0;
        if (wire == 2 && (field == 1 || field == 3 || field == 5 || field == 10 || field == 11)) {
            if (!r.bytes(b))
                return std::nullopt;
            if (field == 11) {
                // hoster.md §5: at most 4, each at most 1,024 B; others ignored
                if (m.entry.links.size() < 4 && b.size() <= 1024 && !b.isEmpty())
                    m.entry.links.append(QString::fromUtf8(b));
            } else if (field == 1) {
                if (b.size() != qsizetype(m.entry.root.bytes.size()))
                    return std::nullopt;
                std::memcpy(m.entry.root.bytes.data(), b.data(), m.entry.root.bytes.size());
                hasRoot = true;
            } else if (field == 3) {
                m.name = QString::fromUtf8(b);
            } else if (field == 5) {
                m.entry.ed2k = b.toByteArray();
            } else {
                m.entry.mount = true;
            }
        } else if (wire == 0 && (field == 2 || field == 4 || field == 6 || field == 7 || field == 8 || field == 9 || field == 12)) {
            if (!r.varint(v))
                return std::nullopt;
            if (field == 9)
                m.entry.sealed = v != 0;   // hidden-set.md §4.2
            else if (field == 12)
                m.entry.epoch = v;         // subscription.md §8.1
            else if (field == 2)
                m.entry.size = v;
            else if (field == 4)
                m.dir = std::uint32_t(v);
            else if (field == 6)
                m.entry.isSet = v != 0;
            else if (field == 7)
                m.entry.setFiles = std::uint32_t(v);
            else
                m.entry.setSize = v;
        } else if (!r.skip(wire)) {
            return std::nullopt;
        }
    }
    // file-set.md §2.3: size-0 member must carry BLAKE3(""); hidden-set.md §4.2: sealed >= 12 B
    if (!hasRoot || m.name.isEmpty())
        return std::nullopt;
    if (m.entry.size == 0 && m.entry.root.bytes != kEmptyBlake3Root)
        return std::nullopt;
    if (m.entry.sealed && m.entry.size < 12)
        return std::nullopt;
    return m;
}

std::optional<Ed3kSetTorrent> parseTorrent(QByteArrayView data)
{
    Reader r(data);
    Ed3kSetTorrent t;
    while (!r.atEnd()) {
        std::uint32_t field = 0;
        std::uint32_t wire = 0;
        if (!r.tag(field, wire))
            return std::nullopt;
        QByteArrayView b;
        std::uint64_t v = 0;
        if (wire == 2 && field >= 1 && field <= 3) {
            if (!r.bytes(b))
                return std::nullopt;
            (field == 1 ? t.btih : field == 2 ? t.btmh : t.info) = b.toByteArray();
        } else if (wire == 0 && field == 4) {
            if (!r.varint(v))
                return std::nullopt;
            t.infoSize = std::uint32_t(v);
        } else if (!r.skip(wire)) {
            return std::nullopt;
        }
    }
    // torrent.md §1 & §3: at least one infohash of its size; info (32 B) and info_size (<= 32 MiB)
    if ((t.btih.isEmpty() && t.btmh.isEmpty()) || (!t.btih.isEmpty() && t.btih.size() != 20)
        || (!t.btmh.isEmpty() && t.btmh.size() != 32))
        return std::nullopt;
    if (t.infoSize > kInfoMax || (!t.info.isEmpty() && (t.info.size() != 32 || t.infoSize == 0)))
        return std::nullopt;
    return t;
}

std::optional<Ed3kSetUsenet> parseUsenet(QByteArrayView data)
{
    Reader r(data);
    Ed3kSetUsenet u;
    QByteArray list;
    while (!r.atEnd()) {
        std::uint32_t field = 0;
        std::uint32_t wire = 0;
        if (!r.tag(field, wire))
            return std::nullopt;
        QByteArrayView b;
        std::uint64_t v = 0;
        if (wire == 2 && (field == 1 || field == 2)) {
            if (!r.bytes(b))
                return std::nullopt;
            (field == 1 ? u.id : list) = b.toByteArray();
        } else if (wire == 0 && field == 3) {
            if (!r.varint(v))
                return std::nullopt;
            u.listSize = std::uint32_t(v);
        } else if (!r.skip(wire)) {
            return std::nullopt;
        }
    }
    // usenet.md §3: post id 32 B, list root 32 B, list_size 1..=32 MiB
    if (u.id.size() != 32 || list.size() != qsizetype(u.list.bytes.size()) || u.listSize == 0 || u.listSize > kArticleListMax)
        return std::nullopt;
    std::memcpy(u.list.bytes.data(), list.constData(), u.list.bytes.size());
    return u;
}

std::optional<Ed3kArticlePost> parsePost(QByteArrayView data)
{
    Reader r(data);
    Ed3kArticlePost p;
    while (!r.atEnd()) {
        std::uint32_t field = 0;
        std::uint32_t wire = 0;
        if (!r.tag(field, wire))
            return std::nullopt;
        QByteArrayView b;
        std::uint64_t v = 0;
        if (wire == 2 && (field == 1 || field == 3)) {
            if (!r.bytes(b))
                return std::nullopt;
            if (field == 1) {
                p.name = QString::fromUtf8(b);
            } else {
                if (!validMessageId(b))
                    return std::nullopt;
                p.ids.append(QString::fromUtf8(b));
            }
        } else if (wire == 0 && field == 2) {
            if (!r.varint(v))
                return std::nullopt;
            p.size = v;
        } else if (!r.skip(wire)) {
            return std::nullopt;
        }
    }
    if (p.ids.isEmpty())
        return std::nullopt;
    return p;
}

bool parseBody(QByteArrayView body, Ed3kSetManifest& out)
{
    Reader r(body);
    std::vector<RawMember> members;
    while (!r.atEnd()) {
        std::uint32_t field = 0;
        std::uint32_t wire = 0;
        if (!r.tag(field, wire))
            return false;
        QByteArrayView b;
        std::uint64_t v = 0;
        if (wire == 2 && (field == 1 || field == 2 || field == 3 || field == 6 || field == 9 || field == 10 || field == 12 || field == 15)) {
            if (!r.bytes(b))
                return false;
            if (field == 9) {
                // torrent.md §1; a bad one: a plain set (§3)
                out.torrent = parseTorrent(b);
            } else if (field == 10) {
                out.usenet = parseUsenet(b);   // usenet.md §3
            } else if (field == 12) {
                // subscription.md §3: the SignedOffer of a paid catalogue
                out.offer = b.toByteArray();
            } else if (field == 15) {
                // §5.3: a bad entry is ignored, at most 64
                static const QRegularExpression kExt(QStringLiteral("^[a-z0-9]{1,16}$"));
                const QString e = QString::fromUtf8(b);
                if (out.exts.size() < 64 && kExt.match(e).hasMatch() && !out.exts.contains(e))
                    out.exts.append(e);
            } else if (field == 1) {
                out.title = QString::fromUtf8(b);
            } else if (field == 2) {
                out.dirs.append(QString::fromUtf8(b));
            } else if (field == 3) {
                auto m = parseMember(b);
                if (!m)
                    return false;
                members.push_back(std::move(*m));
            } else {
                out.id = b.toByteArray();
            }
        } else if (wire == 0 && field == 7) {
            if (!r.varint(v))
                return false;
            out.seq = v;
        } else if (!r.skip(wire)) {
            return false;
        }
    }
    for (RawMember& m : members) {
        if (m.dir > std::uint32_t(out.dirs.size()))
            return false;
        m.entry.path = m.dir == 0 ? m.name : out.dirs.at(qsizetype(m.dir) - 1) + QLatin1Char('/') + m.name;
        out.files.push_back(std::move(m.entry));
    }
    return true;
}

} // namespace

std::optional<Ed3kSetManifest> Ed3kSetManifest::parse(const QByteArray& file)
{
    static const QByteArray kMagic("ed3kset\x01", 8);
    if (!file.startsWith(kMagic))
        return std::nullopt;
    Reader r(QByteArrayView(file).sliced(kMagic.size()));
    Ed3kSetManifest out;
    bool body = false;
    while (!r.atEnd()) {
        std::uint32_t field = 0;
        std::uint32_t wire = 0;
        if (!r.tag(field, wire))
            return std::nullopt;
        QByteArrayView b;
        if (wire == 2 && (field == 1 || field == 2)) {
            if (!r.bytes(b))
                return std::nullopt;
            if (field == 2) {
                out.key = b.toByteArray();
            } else {
                if (!parseBody(b, out))
                    return std::nullopt;
                body = true;
            }
        } else if (!r.skip(wire)) {
            return std::nullopt;
        }
    }
    if (!body)
        return std::nullopt;
    return out;
}

std::optional<std::vector<Ed3kArticlePost>> parseEd3kArticleList(const QByteArray& file)
{
    static const QByteArray kMagic("ed3knzb\x01", 8);
    if (!file.startsWith(kMagic))
        return std::nullopt;
    Reader r(QByteArrayView(file).sliced(kMagic.size()));
    std::vector<Ed3kArticlePost> out;
    while (!r.atEnd()) {
        std::uint32_t field = 0;
        std::uint32_t wire = 0;
        if (!r.tag(field, wire))
            return std::nullopt;
        QByteArrayView b;
        if (wire == 2 && field == 1) {
            if (!r.bytes(b))
                return std::nullopt;
            auto post = parsePost(b);
            if (!post)
                return std::nullopt;
            out.push_back(std::move(*post));
        } else if (!r.skip(wire)) {
            return std::nullopt;
        }
    }
    return out;
}

QString ed3kSafeName(const QString& name)
{
    QString n = name;
    for (QChar& c : n)
        if (c.unicode() < 0x20 || QStringLiteral("<>:\"/\\|?*").contains(c))
            c = QLatin1Char('_');
    // a trailing dot or space is dropped by Windows
    while (n.endsWith(QLatin1Char('.')) || n.endsWith(QLatin1Char(' ')))
        n.chop(1);
    if (n.isEmpty() || n == QLatin1String(".") || n == QLatin1String(".."))
        n = QStringLiteral("_");
    static const QRegularExpression reserved(QStringLiteral("^(con|prn|aux|nul|com[0-9]|lpt[0-9])(\\..*)?$"),
                                             QRegularExpression::CaseInsensitiveOption);
    if (reserved.match(n).hasMatch())
        n.prepend(QLatin1Char('_'));
    // 255 bytes of UTF-8 at most per component
    while (n.toUtf8().size() > 240)
        n.chop(1);
    return n;
}

QString ed3kSetLocalPath(const QString& dir, const QString& path)
{
    QStringList parts;
    for (const QString& c : path.split(QLatin1Char('/'), Qt::SkipEmptyParts))
        parts.append(ed3kSafeName(c));
    if (parts.isEmpty())
        return {};
    const QString base = QDir::cleanPath(dir);
    const QString full = QDir::cleanPath(base + QLatin1Char('/') + parts.join(QLatin1Char('/')));
    // never out of the set's directory (§2.2)
    if (!full.startsWith(base + QLatin1Char('/')))
        return {};
    return full;
}

} // namespace eMule::ed3k
