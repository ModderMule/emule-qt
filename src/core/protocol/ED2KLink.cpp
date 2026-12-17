#include "pch.h"
/// @file ED2KLink.cpp
/// @brief ED2K link parsing implementation — port of CED2KLink from MFC.

#include "ED2KLink.h"

#include "app/AppContext.h"
#include "prefs/Preferences.h"
#include "utils/Opcodes.h"
#include "utils/ArgStr.h"

#include <QDate>
#include <QDateTime>
#include <QHostAddress>
#include <QRegularExpression>
#include <QUrl>

#include <algorithm>

namespace eMule {

namespace {

/// Textual form of one source hint, bracketing an IPv6 literal.
QString sourceToken(const ED2KLinkSource& src)
{
    const QString host = src.address.isNull() ? src.hostname : src.address.toString();
    return formatHostPort(host, src.port);
}

/// Parse a comma-separated `host:port` list into @p link.
/// @param ipv6Only  true for the `s6=` parameter, which may only carry IPv6 literals.
/// A malformed entry is skipped without discarding the rest of the list.
void appendLinkSources(ED2KFileLink& link, QStringView list, bool ipv6Only)
{
    for (const auto token : list.split(QChar(u','), Qt::SkipEmptyParts)) {
        if (static_cast<int>(link.hostnameSources.size()) >= kMaxLinkSources)
            return;

        // Only an IPv6 literal may omit the port (a bare one cannot carry it). An IPv4
        // or named source without one is skipped, as MFC ED2KLink.cpp:280-285.
        auto hp = parseHostPort(token, 0);
        if (!hp) {
            hp = parseHostPort(token, 4662);
            if (!hp || !Address::fromString(hp->host).isIPv6())
                continue;
        }

        ED2KLinkSource src;
        src.hostname = hp->host;
        src.port = hp->port;
        src.address = Address::fromString(hp->host);   // null => DNS name

        if (ipv6Only && !src.address.isIPv6())
            continue;   // a v4 or hostname entry in s6= is a malformed link

        // MFC drops *.*.*.0 sources as LowIDs (srchybrid/ED2KLink.cpp:305). That test
        // only means anything for IPv4 — an IPv6 literal has no ED2K ID, and running
        // it through toNetworkUint32() (which is 0 for IPv6) is what silently dropped
        // every IPv6 source before.
        if (src.address.isIPv4() && isLowID(src.address.toNetworkUint32()))
            continue;

        link.hostnameSources.push_back(std::move(src));
    }
}

/// MFC ED2KLink.cpp:117-121: a file link names a file of 1 byte to 256 GB.
bool isValidLinkFileSize(uint64 size)
{
    return size > 0 && size <= MAX_EMULE_FILE_SIZE;
}

/// `s=` of a file link, `as=`/`ws=` of a magnet: an http(s) URL source.
void appendUrlSource(ED2KFileLink& link, const QString& sourceUrl)
{
    if (static_cast<int>(link.hostnameSources.size()) >= kMaxLinkSources)
        return;
    const QUrl url(sourceUrl);
    const QString scheme = url.scheme().toLower();
    // URLClient only speaks HTTP; anything else is not a usable source.
    if (!url.isValid() || url.host().isEmpty()
        || (scheme != QStringLiteral("http") && scheme != QStringLiteral("https")))
        return;

    ED2KLinkSource src;
    src.hostname = url.host();      // QUrl already strips [] from an IPv6 host
    // only read as "has a port"; URLClient takes its own from the URL
    src.port = static_cast<uint16>(url.port(scheme == QStringLiteral("https") ? 443 : 80));
    src.address = Address::fromString(src.hostname);
    src.url = sourceUrl;
    link.hostnameSources.push_back(std::move(src));
}

/// `sources@YYMMDD`: the block is void from local midnight of that day, and when
/// the date is not one (MFC ED2KLink.cpp:237-259). Plain `sources` never expires.
bool sourcesBlockExpired(QStringView head)
{
    const qsizetype at = head.indexOf(u'@');
    if (at < 0)
        return false;
    const QStringView digits = head.sliced(at + 1);
    if (digits.size() != 6)
        return true;
    bool ok[3] = {};
    const int yy = digits.sliced(0, 2).toInt(&ok[0]);
    const int mm = digits.sliced(2, 2).toInt(&ok[1]);
    const int dd = digits.sliced(4, 2).toInt(&ok[2]);
    const QDate date(2000 + yy, mm, dd);
    if (!ok[0] || !ok[1] || !ok[2] || !date.isValid())
        return true;
    return date.startOfDay() <= QDateTime::currentDateTime();
}

/// Value of one hex digit, or -1. QString::toUInt(&ok, 16) is not usable here:
/// it accepts surrounding whitespace and a sign, so " 1" would pass for 0x01.
int hexValue(char16_t ch)
{
    if (ch >= u'0' && ch <= u'9') return ch - u'0';
    if (ch >= u'a' && ch <= u'f') return ch - u'a' + 10;
    if (ch >= u'A' && ch <= u'F') return ch - u'A' + 10;
    return -1;
}

/// Percent-decode one field of a config link (docs/protocol/http-cache-spec.md §8.1).
/// False means the link is invalid and must be refused whole.
///
/// Stricter than urlDecode(): QUrl::fromPercentEncoding() passes a broken "%ZZ"
/// through as literal text, and the spec makes that invalidate the link — one
/// nobody can be sure how to read must never be half-applied. Decoded control
/// octets are refused as well, which is what keeps a "%0A" out of a log line or
/// a message box.
///
/// More liberal than the grammar in one place: a raw octet above ASCII is read as
/// UTF-8 rather than rejected. A producer must encode it, but refusing to read a
/// cache someone called "Zwischenspeicher für eMule" in the clear buys nothing,
/// and it is not in the spec's rejection list.
bool decodeLinkField(QStringView field, QString* out)
{
    QByteArray octets;
    octets.reserve(field.size());
    QString run;   // literal text between escapes, converted to UTF-8 in one go

    for (qsizetype i = 0; i < field.size(); ++i) {
        const char16_t ch = field[i].unicode();
        if (ch != u'%') {
            run += field[i];
            continue;
        }

        if (i + 2 >= field.size())
            return false;
        const int hi = hexValue(field[i + 1].unicode());
        const int lo = hexValue(field[i + 2].unicode());
        if (hi < 0 || lo < 0)
            return false;

        octets += run.toUtf8();
        run.clear();
        octets.append(static_cast<char>((hi << 4) | lo));
        i += 2;
    }
    octets += run.toUtf8();

    const QString decoded = QString::fromUtf8(octets);
    for (const QChar c : decoded) {
        if (c.unicode() < 0x20 || c.unicode() == 0x7F)
            return false;
    }

    *out = decoded;
    return true;
}

/// Percent-encode one field: the two syntax octets plus everything outside
/// printable ASCII. ':' and '/' stay literal, which is what keeps a base URL
/// readable in the link.
QString encodeLinkField(const QString& field)
{
    QString out;
    for (const char raw : field.toUtf8()) {
        const auto b = static_cast<uint8>(raw);
        if (b < 0x21 || b > 0x7E || b == '%' || b == '|') {
            out += QChar(u'%');
            out += QString::number(b, 16).rightJustified(2, QLatin1Char('0')).toUpper();
        } else {
            out += QLatin1Char(static_cast<char>(b));
        }
    }
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// toLink() — reconstruct ed2k:// URLs from parsed data
// ---------------------------------------------------------------------------

QString ED2KServerLink::toLink() const
{
    // Bracket an IPv6 literal so our own parser round-trips it unambiguously. A
    // legacy client runs inet_addr() on the address and falls back to treating the
    // failure as a dynIP hostname, so a bracketed literal degrades to an
    // unresolvable server entry rather than a mis-dialed one.
    const bool isIPv6Literal = Address::fromString(address).isIPv6();
    QString out = QStringLiteral("ed2k://|server|%1|%2|/")
        .arg(argStr(isIPv6Literal ? QStringLiteral("[%1]").arg(address) : address),
             argStr(port));
    // A dual-stack server's IPv6 goes after the closing "/": stock eMule returns the
    // server link at that "/" and never reads further (srchybrid/ED2KLink.cpp:390-395).
    if (!isIPv6Literal && Address::fromString(address6).isIPv6())
        out += QStringLiteral("|v6=[%1]|/").arg(address6);
    return out;
}

QString ED2KFileLink::toLink(const ED2KLinkFormat& fmt) const
{
    QString out;
    if (fmt.html)
        out = QStringLiteral("<a href=\"");

    // one-pass arg: encoded name holds "%2C" etc., a chained .arg would eat it (#272)
    out += QStringLiteral("ed2k://|file|%1|%2|%3|")
               .arg(urlEncode(stripInvalidFilenameChars(name)), QString::number(size), md4str(hash.data()));

    if (fmt.partHashes && !partHashes.empty()) {
        out += QStringLiteral("p=");
        for (std::size_t i = 0; i < partHashes.size(); ++i) {
            if (i > 0)
                out += QChar(u':');
            out += encodeBase16({partHashes[i].data(), 16});
        }
        out += QChar(u'|');
    }

    if (fmt.aichHash && hasValidAICHHash)
        out += QStringLiteral("h=%1|").arg(aichHash.getString());

    // The '/' terminates the ed2k parameter section. MFC emits it BEFORE any source
    // block (srchybrid/AbstractFile.cpp:439-443) and its tokenizer stops at the first
    // empty token (srchybrid/ED2KLink.cpp:365), so omitting it here would make every
    // link carrying a source hint unparseable to stock eMule.
    out += QChar(u'/');

    if (fmt.sources && !hostnameSources.empty()) {
        QStringList v4Tokens;
        QStringList v6Tokens;
        for (const auto& src : hostnameSources) {
            // URL sources are not re-emitted: `s=` is an inbound-only hint here, since
            // we never publish ourselves as an HTTP source.
            if (src.port == 0 || !src.url.isEmpty())
                continue;
            if (src.address.isIPv6())
                v6Tokens << sourceToken(src);
            else
                v4Tokens << sourceToken(src);
        }

        // IPv6 goes into its own `s6=` token, placed BEFORE the classic block: a
        // legacy parser starts scanning at the first "sources" occurrence, so
        // anything earlier is never tokenized and our v6 hints stay invisible to it.
        // Inside `sources,` they would not be: MFC splits at the FIRST colon, which
        // can yield a valid-looking port and an inet_addr()-acceptable first segment,
        // i.e. a bogus source at the wrong address.
        if (!v6Tokens.isEmpty())
            out += QStringLiteral("|s6=%1").arg(v6Tokens.join(QChar(u',')));
        if (!v4Tokens.isEmpty())
            out += QStringLiteral("|sources,%1").arg(v4Tokens.join(QChar(u',')));
        if (!v6Tokens.isEmpty() || !v4Tokens.isEmpty())
            out += QStringLiteral("|/");
    }

    if (fmt.html)
        out += QStringLiteral("\">%1</a>").arg(stripInvalidFilenameChars(name));

    return out;
}

QString ED2KServerListLink::toLink() const
{
    return QStringLiteral("ed2k://|serverlist|%1|/").arg(address);
}

QString ED2KNodesListLink::toLink() const
{
    return QStringLiteral("ed2k://|nodeslist|%1|/").arg(address);
}

QString ED2KSearchLink::toLink() const
{
    return QStringLiteral("ed2k://|search|%1|/").arg(searchTerm);
}

QString ED2KHttpCacheLink::toLink() const
{
    QString out = QStringLiteral("ed2k://|httpcache|%1|%2|%3")
                      .arg(encodeLinkField(name),
                           encodeLinkField(baseUrl),
                           encodeLinkField(secret));

    if (!keyId.isEmpty())
        out += QStringLiteral("|k=%1").arg(encodeLinkField(keyId));

    out += QStringLiteral("|/");
    return out;
}

// ---------------------------------------------------------------------------
// linkType()
// ---------------------------------------------------------------------------

ED2KLinkType linkType(const ED2KLink& link)
{
    return std::visit([](const auto& l) -> ED2KLinkType {
        using T = std::decay_t<decltype(l)>;
        if constexpr (std::is_same_v<T, ED2KFileLink>)
            return ED2KLinkType::File;
        else if constexpr (std::is_same_v<T, ED2KServerLink>)
            return ED2KLinkType::Server;
        else if constexpr (std::is_same_v<T, ED2KServerListLink>)
            return ED2KLinkType::ServerList;
        else if constexpr (std::is_same_v<T, ED2KNodesListLink>)
            return ED2KLinkType::NodesList;
        else if constexpr (std::is_same_v<T, ED2KHttpCacheLink>)
            return ED2KLinkType::HttpCache;
        else
            return ED2KLinkType::Search;
    }, link);
}

// ---------------------------------------------------------------------------
// File link parameter parsing helpers
// ---------------------------------------------------------------------------

static std::optional<ED2KFileLink> parseFileLink(const QStringList& parts)
{
    // ed2k://|file|<name>|<size>|<hash>|/  (minimum 5 pipe-separated parts)
    // parts[0] = "file", parts[1] = name, parts[2] = size, parts[3] = hash
    // Additional parts are optional parameters or source info
    if (parts.size() < 4)
        return std::nullopt;

    ED2KFileLink link;

    // Name (URL-decoded)
    link.name = urlDecode(parts[1]);
    if (link.name.isEmpty())
        return std::nullopt;

    // Size
    bool sizeOk = false;
    link.size = parts[2].toULongLong(&sizeOk);
    if (!sizeOk || !isValidLinkFileSize(link.size))
        return std::nullopt;

    // Hash (32 hex chars = 16 bytes MD4)
    if (parts[3].size() != 32)
        return std::nullopt;
    if (!strmd4(parts[3], link.hash.data()))
        return std::nullopt;

    // Parse optional parameters after the hash
    for (int i = 4; i < parts.size(); ++i) {
        const QString& param = parts[i];
        if (param.isEmpty() || param == QStringLiteral("/"))
            continue;

        // Part hashes: p=hash1:hash2:...
        if (param.startsWith(QStringLiteral("p="), Qt::CaseInsensitive)) {
            const QString hashStr = param.mid(2);
            const QStringList hashes = hashStr.split(QChar(u':'), Qt::SkipEmptyParts);

            // Collect the valid hashes first: writing the declared count before
            // validating would leave a hashset claiming more parts than it holds,
            // and loadMD4HashsetFromFile() would then read past the data.
            link.partHashes.clear();
            for (const auto& h : hashes) {
                std::array<uint8, 16> partHash{};
                if (h.size() == 32 && strmd4(h, partHash.data()))
                    link.partHashes.push_back(partHash);
            }

            if (!link.partHashes.empty()) {
                link.hashset = std::make_unique<SafeMemFile>();
                link.hashset->writeHash16(link.hash.data());
                link.hashset->writeUInt16(static_cast<uint16>(link.partHashes.size()));
                for (const auto& partHash : link.partHashes)
                    link.hashset->writeHash16(partHash.data());
                link.hashset->seek(0, 0);
            }
        }
        // AICH hash: h=<base32 hash>
        else if (param.startsWith(QStringLiteral("h="), Qt::CaseInsensitive)) {
            const QString hashB32 = param.mid(2);
            std::array<uint8, 20> aichRaw{};
            const auto decoded = decodeBase32(hashB32, aichRaw.data(), aichRaw.size());
            if (decoded == kAICHHashSize) {
                link.aichHash = AICHHash(aichRaw.data());
                link.hasValidAICHHash = true;
            }
        }
        // HTTP source: s=url
        else if (param.startsWith(QStringLiteral("s="), Qt::CaseInsensitive)) {
            appendUrlSource(link, param.mid(2));
        }
        // IPv6 sources: s6=[v6]:port,[v6]:port,...
        else if (param.startsWith(QStringLiteral("s6="), Qt::CaseInsensitive)) {
            appendLinkSources(link, param.mid(3), /*ipv6Only=*/true);
        }
        // IPv4 / hostname sources: sources,ip:port,ip:port,...
        else if (param.startsWith(QStringLiteral("sources"), Qt::CaseInsensitive)) {
            // Format: sources@YYMMDD,ip:port,ip:port,...  or  sources,ip:port,...
            // Find the first comma to skip past the "sources" or "sources@date" part
            const auto commaPos = param.indexOf(QChar(u','));
            if (commaPos >= 0 && !sourcesBlockExpired(QStringView(param).left(commaPos)))
                appendLinkSources(link, param.mid(commaPos + 1), /*ipv6Only=*/false);
        }
    }

    return link;
}

// ---------------------------------------------------------------------------
// Server link parsing
// ---------------------------------------------------------------------------

/// The `v6=` value of a server link: "[v6]", "[v6]:port" or a bare literal. Returns the
/// bare literal, or empty when malformed or when its port differs from @p linkPort —
/// a server entry has one port for both families.
static QString parseServerV6Field(QStringView value, uint16 linkPort)
{
    QStringView host = value;
    if (value.startsWith(u'[')) {
        const qsizetype close = value.indexOf(u']');
        if (close < 0)
            return {};
        host = value.mid(1, close - 1);
        const QStringView rest = value.mid(close + 1);
        if (!rest.isEmpty()) {
            bool ok = false;
            if (!rest.startsWith(u':') || rest.mid(1).toUInt(&ok) != linkPort || !ok)
                return {};
        }
    }
    // A bare literal must parse whole: "2001:db8::1:4661" is itself an address (§6.2).
    const Address addr = Address::fromString(host.toString());
    return addr.isIPv6() ? addr.toString() : QString();
}

static std::optional<ED2KServerLink> parseServerLink(const QStringList& parts)
{
    // ed2k://|server|<address>|<port>|/[|v6=[<ipv6>]|/]
    if (parts.size() < 3)
        return std::nullopt;

    ED2KServerLink link;
    link.address = parts[1].trimmed();

    // Accept a bracketed IPv6 literal and store the bare form — Server keeps the
    // unbracketed string as its dedup key and display address.
    if (link.address.size() > 2 && link.address.startsWith(u'[') && link.address.endsWith(u']'))
        link.address = link.address.mid(1, link.address.size() - 2);

    if (link.address.isEmpty())
        return std::nullopt;

    // No hostname or IPv4 literal contains a colon, so an unbracketed address with one
    // is either an IPv6 literal or a "host:port" pasted into the address field.
    if (link.address.contains(u':') && !Address::fromString(link.address).isIPv6())
        return std::nullopt;

    bool portOk = false;
    const uint port = parts[2].toUInt(&portOk);
    if (!portOk || port == 0 || port > 65535)   // MFC ED2KLink.cpp:66-68
        return std::nullopt;
    link.port = static_cast<uint16>(port);

    // Optional fields after the closing "/" (§6.4). Unknown ones are ignored, and a
    // malformed v6= drops only the hint, never the link. An IPv6 primary needs none.
    if (!Address::fromString(link.address).isIPv6()) {
        for (qsizetype i = 3; i < parts.size(); ++i) {
            const QString tok = parts[i].trimmed();
            if (tok.startsWith(QStringLiteral("v6="), Qt::CaseInsensitive)) {
                link.address6 = parseServerV6Field(QStringView(tok).mid(3), link.port);
                break;
            }
        }
    }

    return link;
}

// ---------------------------------------------------------------------------
// HTTP Cache configuration link parsing
// ---------------------------------------------------------------------------

/// ed2k://|httpcache|<name>|<baseUrl>|<secret>[|k=<id>][|<opt>=<val>]|/
///
/// Every failure returns nullopt rather than a partially populated link: the
/// spec's step 1 is "on any failure, stop", because this link carries an upload
/// credential and half of one is not a thing a client may act on.
///
/// @p parts is the raw '|' split — fields are decoded here, afterwards, and never
/// before. Decoding first would let a "%7C" inside a name re-split the link into
/// the wrong number of fields, which is the classic way a link format grows an
/// injection bug.
static std::optional<ED2KHttpCacheLink> parseHttpCacheLink(const QStringList& parts)
{
    // parts[0]="httpcache", [1]=name, [2]=baseUrl, [3]=secret, then options, then "/".
    // The terminator is mandatory: without it the link may have been truncated by
    // whatever carried it here, and a truncated secret is indistinguishable from a
    // short one.
    if (parts.size() < 5 || parts.back() != QStringLiteral("/"))
        return std::nullopt;

    ED2KHttpCacheLink link;
    if (!decodeLinkField(parts[1], &link.name)
        || !decodeLinkField(parts[2], &link.baseUrl)
        || !decodeLinkField(parts[3], &link.secret))
        return std::nullopt;

    // The base URL is the whole point of the handshake that follows, so anything
    // ambiguous about where it points is refused here rather than resolved later.
    const QUrl url(link.baseUrl, QUrl::StrictMode);
    const QString scheme = url.scheme().toLower();
    if (!url.isValid() || url.isRelative() || url.host().isEmpty()
        || (scheme != QStringLiteral("http") && scheme != QStringLiteral("https"))
        || !url.userInfo().isEmpty() || url.hasQuery() || url.hasFragment())
        return std::nullopt;

    // Opaque, but bounded and free of anything that cannot survive a header.
    if (link.secret.isEmpty() || link.secret.size() > 512)
        return std::nullopt;
    for (const QChar c : link.secret) {
        if (c.unicode() < 0x21 || c.unicode() > 0x7E)
            return std::nullopt;
    }

    static const QRegularExpression keyIdRe(QStringLiteral("\\A[A-Za-z0-9._-]{1,32}\\z"));

    // Tail fields. An unknown key=value is skipped — that is the format's
    // extension point — but one without '=' is refused: silently ignoring
    // "k-default" would let a typo swallow a real option, and the user would
    // never learn why their key id vanished.
    for (int i = 4; i + 1 < parts.size(); ++i) {
        const QString& option = parts[i];
        const auto eq = option.indexOf(QChar(u'='));
        if (eq <= 0)
            return std::nullopt;

        if (option.left(eq).compare(QStringLiteral("k"), Qt::CaseInsensitive) != 0)
            continue;

        if (!decodeLinkField(QStringView(option).mid(eq + 1), &link.keyId))
            return std::nullopt;
        if (!keyIdRe.match(link.keyId).hasMatch())
            return std::nullopt;
    }

    return link;
}

// ---------------------------------------------------------------------------
// Magnet link parsing
// ---------------------------------------------------------------------------

static std::optional<ED2KLink> parseMagnetLink(const QString& uri)
{
    // magnet:?xt=urn:ed2k:HASH&dn=name&xl=size
    const auto queryStart = uri.indexOf(QChar(u'?'));
    if (queryStart < 0)
        return std::nullopt;

    const QString query = uri.mid(queryStart + 1);
    const QStringList params = query.split(QChar(u'&'), Qt::SkipEmptyParts);

    QString hash;
    QString name;
    QString aich;
    QStringList urlSources;
    uint64 size = 0;

    for (const auto& param : params) {
        const auto eqPos = param.indexOf(QChar(u'='));
        if (eqPos < 0)
            continue;
        const QString key = param.left(eqPos).toLower();
        const QString val = param.mid(eqPos + 1);

        if (key == QStringLiteral("xt")) {
            // xt=urn:ed2k:HASH or xt=urn:ed2khash:HASH
            const auto ed2kPrefix = QStringLiteral("urn:ed2k:");
            const auto ed2kHashPrefix = QStringLiteral("urn:ed2khash:");
            if (val.startsWith(ed2kPrefix, Qt::CaseInsensitive))
                hash = val.mid(ed2kPrefix.size());
            else if (val.startsWith(ed2kHashPrefix, Qt::CaseInsensitive))
                hash = val.mid(ed2kHashPrefix.size());
            else if (const auto aichPrefix = QStringLiteral("urn:aich:");
                     val.startsWith(aichPrefix, Qt::CaseInsensitive))
                aich = val.mid(aichPrefix.size());
        } else if (key == QStringLiteral("dn")) {
            name = urlDecode(val);
        } else if (key == QStringLiteral("xl")) {
            bool ok = false;
            size = val.toULongLong(&ok);
            if (!ok) size = 0;
        } else if (key == QStringLiteral("as") || key == QStringLiteral("xs")) {
            // Alternative/exact source — parse as ed2k link if present
            if (val.startsWith(QStringLiteral("ed2k://"), Qt::CaseInsensitive) ||
                val.startsWith(QStringLiteral("ed2k%3A%2F%2F"), Qt::CaseInsensitive)) {
                // Try to extract file link info from embedded ed2k URL
                const QString decoded = urlDecode(val);
                auto result = parseED2KLink(decoded);
                if (result && std::holds_alternative<ED2KFileLink>(*result))
                    return result;
            } else if (key == QStringLiteral("as")) {
                // MFC ED2KLink.cpp:421-424: an http alternative source is a URL source
                urlSources << urlDecode(val);
            }
        } else if (key == QStringLiteral("ws")) {
            urlSources << urlDecode(val);   // web seed, as in BitTorrent magnets
        }
    }

    // Need at least the hash to create a file link
    if (hash.size() != 32)
        return std::nullopt;

    ED2KFileLink link;
    if (!strmd4(hash, link.hash.data()))
        return std::nullopt;

    // MFC also refuses a magnet without dn; a hash and a size are enough to download,
    // so the name falls back to the hash. Without a usable size there is no file.
    if (!isValidLinkFileSize(size))
        return std::nullopt;
    link.name = name.isEmpty() ? hash : name;
    link.size = size;

    if (!aich.isEmpty()) {
        std::array<uint8, 20> aichRaw{};
        if (decodeBase32(aich, aichRaw.data(), aichRaw.size()) == kAICHHashSize) {
            link.aichHash = AICHHash(aichRaw.data());
            link.hasValidAICHHash = true;
        }
    }
    for (const QString& url : urlSources)
        appendUrlSource(link, url);

    return ED2KLink{std::move(link)};
}

// ---------------------------------------------------------------------------
// parseED2KLink — main entry point
// ---------------------------------------------------------------------------

QString normalizeEd2kLink(const QString& text)
{
    // Only a link whose own separators are encoded: a raw-pipe link keeps "%7C" in a
    // name for the field decoder, which runs after the split
    if (!text.contains(QStringLiteral("ed2k://%7C"), Qt::CaseInsensitive))
        return text;
    QString out = text;
    out.replace(QStringLiteral("%7C"), QStringLiteral("|"), Qt::CaseInsensitive);
    return out;
}

std::optional<ED2KLink> parseED2KLink(const QString& rawUri)
{
    if (rawUri.isEmpty())
        return std::nullopt;
    const QString uri = normalizeEd2kLink(rawUri.trimmed());

    // Handle magnet links
    if (uri.startsWith(QStringLiteral("magnet:"), Qt::CaseInsensitive))
        return parseMagnetLink(uri);

    // Must start with ed2k://|
    if (!uri.startsWith(QStringLiteral("ed2k://|"), Qt::CaseInsensitive))
        return std::nullopt;

    // Strip the "ed2k://|" prefix and split by "|"
    const QString body = uri.mid(8);  // skip "ed2k://|"
    const QStringList parts = body.split(QChar(u'|'), Qt::KeepEmptyParts);
    if (parts.isEmpty())
        return std::nullopt;

    const QString type = parts[0].toLower();

    if (type == QStringLiteral("file")) {
        auto result = parseFileLink(parts);
        if (result)
            return ED2KLink{std::move(*result)};
    } else if (type == QStringLiteral("server")) {
        auto result = parseServerLink(parts);
        if (result)
            return ED2KLink{std::move(*result)};
    } else if (type == QStringLiteral("serverlist")) {
        if (parts.size() >= 2 && !parts[1].isEmpty()) {
            ED2KServerListLink link;
            link.address = parts[1];
            return ED2KLink{std::move(link)};
        }
    } else if (type == QStringLiteral("nodeslist")) {
        if (parts.size() >= 2 && !parts[1].isEmpty()) {
            ED2KNodesListLink link;
            link.address = parts[1];
            return ED2KLink{std::move(link)};
        }
    } else if (type == QStringLiteral("httpcache")) {
        // The size bound is the format's own, and it is checked before anything
        // parses: a config link is something a user pastes, not something a page
        // streams at us.
        if (uri.toUtf8().size() <= kMaxHttpCacheLinkBytes) {
            auto result = parseHttpCacheLink(parts);
            if (result)
                return ED2KLink{std::move(*result)};
        }
    } else if (type == QStringLiteral("search")) {
        if (parts.size() >= 2 && !parts[1].isEmpty()) {
            ED2KSearchLink link;
            link.searchTerm = urlDecode(parts[1]);
            return ED2KLink{std::move(link)};
        }
    }

    return std::nullopt;
}

// ---------------------------------------------------------------------------
// ed3kLinkQuery
// ---------------------------------------------------------------------------

QUrlQuery ed3kLinkQuery(const QString& link)
{
    const qsizetype q = link.indexOf(QChar(u'?'));
    if (q < 0)
        return {};
    QStringList params = link.mid(q + 1).split(QChar(u'&'), Qt::SkipEmptyParts);
    params.removeIf([](const QString& p) { return !p.contains(QChar(u'=')); });
    return QUrlQuery(params.join(QChar(u'&')));
}

// ---------------------------------------------------------------------------
// redactLinkSecret
// ---------------------------------------------------------------------------

QString redactLinkSecret(const QString& uri)
{
    // ed3k links: the credentials s (set, room, live, friend), p and k (pass, subscription.md
    // §9.3) and the upload key of an ed3k:cache link (http-source.md §4.1)
    if (uri.startsWith(QStringLiteral("ed3k:"), Qt::CaseInsensitive)) {
        const qsizetype q = uri.indexOf(QChar(u'?'));
        if (q < 0)
            return uri;
        const bool cache = uri.left(q).compare(QStringLiteral("ed3k:cache"), Qt::CaseInsensitive) == 0;
        QStringList params = uri.mid(q + 1).split(QChar(u'&'));
        for (QString& param : params) {
            const qsizetype eq = param.indexOf(QChar(u'='));
            const QString name = eq < 0 ? param : param.left(eq);
            const bool secret = name == QLatin1String("s") || name == QLatin1String("p") || name == QLatin1String("k")
                                || (cache && name == QLatin1String("key"));
            if (secret && eq >= 0 && eq + 1 < param.size())
                param = name + QStringLiteral("=…");
        }
        return uri.left(q + 1) + params.join(QChar(u'&'));
    }
    const QString prefix = QStringLiteral("ed2k://|");
    if (!uri.startsWith(prefix, Qt::CaseInsensitive))
        return uri;

    QStringList parts = uri.mid(prefix.size()).split(QChar(u'|'), Qt::KeepEmptyParts);
    if (parts.size() < 4
        || parts[0].compare(QStringLiteral("httpcache"), Qt::CaseInsensitive) != 0)
        return uri;

    // An empty field is left alone: putting an ellipsis where nothing was would
    // report "invalid link" while showing a secret that was never there, and the
    // missing secret is usually the reason the link was refused.
    if (parts[3].isEmpty())
        return uri;

    parts[3] = QStringLiteral("…");
    return uri.left(prefix.size()) + parts.join(QChar(u'|'));
}

// ---------------------------------------------------------------------------
// ownLinkSourceHints
// ---------------------------------------------------------------------------

std::optional<ED2KLinkSource> ownIPv4LinkSource(uint32 publicIpNetOrder, bool firewalled, uint16 port)
{
    if (publicIpNetOrder == 0 || firewalled || port == 0)
        return std::nullopt;
    const Address addr = Address::fromNetworkOrder(publicIpNetOrder);
    return ED2KLinkSource{addr.toString(), port, addr, {}};
}

std::vector<ED2KLinkSource> ownIpLinkSourceHints()
{
    std::vector<ED2KLinkSource> hints;
    if (auto own = ownIPv4LinkSource(theApp.publicIP(), theApp.isFirewalled(),
                                     theApp.advertisedTcpPort()))
        hints.push_back(std::move(*own));
    return hints;
}

std::vector<ED2KLinkSource> ownLinkSourceHints()
{
    std::vector<ED2KLinkSource> hints;
    const uint16 port = theApp.advertisedTcpPort();
    if (port == 0)
        return hints;

    // Configured hostname: an IP literal of either family, or a DNS name — which still
    // has to look like one, as MFC's `Find('.') >= 0` test did.
    const QString configured = thePrefs.ed2kHostname().trimmed();
    if (!configured.isEmpty()) {
        const Address literal = Address::fromString(configured);
        if (!literal.isNull() || configured.contains(u'.'))
            hints.push_back({configured, port, literal, {}});
    }

    // Our public IPv6, but only when the advertise gate is satisfied: the same gate
    // every other IPv6 advertisement uses, so a probed-unreachable address is never
    // published. Unlike a pref literal this cannot go stale on prefix rotation.
    if (thePrefs.ed2kLinkAdvertiseIPv6() && theApp.shouldAdvertisePublicIPv6()) {
        const Address v6 = theApp.publicIPv6();
        const bool alreadyListed = std::any_of(hints.begin(), hints.end(),
            [&v6](const ED2KLinkSource& src) { return src.address == v6; });
        if (v6.isIPv6() && !alreadyListed)
            hints.push_back({v6.toString(), port, v6, {}});
    }

    return hints;
}

// ---------------------------------------------------------------------------
// ed2kFileLink
// ---------------------------------------------------------------------------

QString ed2kFileLink(const QString& name, uint64 size, const QString& hexHash)
{
    // one-pass arg: encoded name holds "%2C" etc.
    return QStringLiteral("ed2k://|file|%1|%2|%3|/")
        .arg(urlEncode(stripInvalidFilenameChars(name)), QString::number(size), hexHash);
}

} // namespace eMule
