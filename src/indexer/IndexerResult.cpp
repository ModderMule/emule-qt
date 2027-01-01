#include "IndexerResult.h"

#include "IndexerCaps.h"

#include "media/MediaInfo.h"
#include "protocol/ED2KLink.h"
#include "utils/Base32.h"
#include "utils/OtherFunctions.h"

#include <QRegularExpression>
#include <QSet>
#include <QUrlQuery>
#include <QXmlStreamReader>

namespace eMule::indexer {

namespace {

/// Parse a feed date, tolerantly.
///
/// Qt's RFC2822Date parser validates the day-of-week name against the date and
/// returns an invalid QDateTime when they disagree — and feeds in the wild get
/// that wrong routinely, because the name is generated separately from the
/// timestamp. Rejecting the date over it would blank the Age column, which is
/// the single most useful thing about a Usenet result.
///
/// So: try it as written, then again with the day name dropped, then ISO 8601 —
/// a few indexers emit that instead.
[[nodiscard]] QDateTime parseFeedDate(const QString& text)
{
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty())
        return {};

    if (QDateTime dt = QDateTime::fromString(trimmed, Qt::RFC2822Date); dt.isValid())
        return dt;

    if (const qsizetype comma = trimmed.indexOf(u','); comma > 0) {
        const QString withoutDayName = trimmed.mid(comma + 1).trimmed();
        if (QDateTime dt = QDateTime::fromString(withoutDayName, Qt::RFC2822Date);
            dt.isValid()) {
            return dt;
        }
    }

    return QDateTime::fromString(trimmed, Qt::ISODate);
}

/// Read one `<newznab:attr name= value=/>` — or torznab's, or one whose prefix
/// the feed never bound.
///
/// Matching is by **local name plus the `name=` attribute**, not by prefix
/// string: a prefix is a document-local label, and Prowlarr, Jackett and
/// NZBHydra2 do not agree on it. Checking the namespace URI would be correct XML
/// but still too strict in practice — feeds exist that emit `<attr>` with no
/// declaration at all — and since the two vocabularies share no field name,
/// dispatching on `name=` cannot confuse them.
void applyAttr(IndexerResult& row, QStringView key, QStringView value)
{
    if (value.isEmpty())
        return;

    // -- shared --
    if (key == QLatin1String("size")) {
        row.size = value.toLongLong();
    } else if (key == QLatin1String("category")) {
        bool ok = false;
        if (const int id = value.toInt(&ok); ok)
            row.categoryIds.append(id);
    } else if (key == QLatin1String("language")) {
        row.audioLanguages = normalizedLanguages(row.audioLanguages + QStringList{value.toString()});
    } else if (key == QLatin1String("subs")) {
        row.subtitleLanguages = normalizedLanguages(row.subtitleLanguages + QStringList{value.toString()});
    } else if (key == QLatin1String("resolution")) {
        row.resolution = videoResolutionOf(value.toString());
    } else if (key == QLatin1String("guid")) {
        if (row.guid.isEmpty())
            row.guid = value.toString();

    // -- newznab --
    } else if (key == QLatin1String("grabs")) {
        row.grabs = value.toInt();
    } else if (key == QLatin1String("files")) {
        row.files = value.toInt();
    } else if (key == QLatin1String("poster")) {
        row.poster = value.toString();
    } else if (key == QLatin1String("group")) {
        row.group = value.toString();
    } else if (key == QLatin1String("coverurl")) {
        // http(s) only: the daemon fetches it
        if (const QUrl url(value.trimmed().toString());
            url.isValid()
            && (url.scheme().compare(QLatin1String("http"), Qt::CaseInsensitive) == 0
                || url.scheme().compare(QLatin1String("https"), Qt::CaseInsensitive) == 0))
            row.coverUrl = url;
    } else if (key == QLatin1String("password")) {
        // The field is specified as a flag — 0 none, 1 maybe, 2 yes — and "-1"
        // is common in the wild. But indexers also put the real passphrase here,
        // so the value has to be classified rather than just tested.
        //
        // Anything that parses as an integer is a flag and never a password: "1"
        // is not somebody's passphrase, and using it as one turns a release that
        // would have prompted the user into one that fails with "wrong
        // password". Everything else is a candidate, with a length floor for the
        // "n/a" and "?" placeholders — the same `size() < 5` idea ServerList and
        // IPFilter use for junk lines.
        //
        // Erring toward *protected* costs a colour in the results list; erring
        // the other way costs a download that cannot be unpacked. A value the
        // indexer sends on most rows is dropped later, see PasswordFlagTally.
        bool numeric = false;
        const int flag = value.toInt(&numeric);
        if (numeric) {
            row.passwordProtected = flag != 0;
            row.passwordStated = flag == 1 || flag == 10;
            if (flag != 0)
                row.passwordFlag = value.trimmed().toString();
        } else {
            row.passwordProtected = true;
            if (value.size() >= 4)
                row.password = value.toString();
            else
                row.passwordFlag = value.trimmed().toString();
        }
    } else if (key == QLatin1String("usenetdate")) {
        if (const QDateTime dt = parseFeedDate(value.toString()); dt.isValid())
            row.published = dt;

    // -- torznab --
    } else if (key == QLatin1String("seeders")) {
        row.seeders = value.toInt();
    } else if (key == QLatin1String("peers")) {
        row.peers = value.toInt();
    } else if (key == QLatin1String("magneturl")) {
        row.magnetUrl = QUrl(value.toString());
    } else if (key == QLatin1String("infohash")) {
        row.infoHash = value.toString();
    }
}

/// What readItem saw beside the row itself.
struct ItemExtras {
    qint64 enclosureLength = 0;
    qint64 elementSize = 0;        ///< <size>/<contentLength> element, plain tracker RSS
    bool torrentEnclosure = false; ///< enclosure type application/x-bittorrent
    bool hadEnclosure = false;     ///< downloadUrl came from <enclosure>, not <link>
    QString linkText;              ///< <link> and enclosure as written, for ed2k/ed3k links
    QString body;                  ///< <description> and <content:encoded>
};

[[nodiscard]] bool isInfoHashName(QStringView name)
{
    return name.compare(u"infohash", Qt::CaseInsensitive) == 0
        || name.compare(u"info_hash", Qt::CaseInsensitive) == 0;
}

[[nodiscard]] bool isMagnet(const QUrl& url)
{
    return url.scheme().compare(QLatin1StringView("magnet"), Qt::CaseInsensitive) == 0;
}

constexpr int kMaxXmlDepth = 16;

void readItem(QXmlStreamReader& xml, IndexerResult& row, ItemExtras& extras, int depth = 0)
{
    while (xml.readNextStartElement()) {
        const auto name = xml.name();

        if (name == QLatin1String("title")) {
            row.title = xml.readElementText().trimmed();
            // `Release{{secret}}` — the same marker NZBGet writes into a .nzb
            // filename, which some indexers carry in the title instead of in an
            // attribute. Taken out of the title as well as read, or the release
            // is queued under a name with the password showing.
            if (const QString braced = takeBracedPassword(row.title); !braced.isEmpty()) {
                row.password = braced;
                row.passwordProtected = true;
            }
            continue;
        }
        if (name == QLatin1String("guid")) {
            row.guid = xml.readElementText().trimmed();
            continue;
        }
        if (name == QLatin1String("pubDate")) {
            const QString text = xml.readElementText();
            if (!row.published.isValid())
                row.published = parseFeedDate(text);
            continue;
        }
        if (name == QLatin1String("link")) {
            const QString text = xml.readElementText().trimmed();
            extras.linkText += text + u'\n';
            if (row.downloadUrl.isEmpty())
                row.downloadUrl = QUrl(text);
            continue;
        }
        if (name == QLatin1String("enclosure")) {
            const auto attrs = xml.attributes();
            const QString url = attrs.value(QLatin1String("url")).toString();
            extras.linkText += url + u'\n';
            if (!url.isEmpty())
                row.downloadUrl = QUrl(url);   // wins over <link>, which is often an HTML page
            extras.enclosureLength = attrs.value(QLatin1String("length")).toLongLong();
            extras.hadEnclosure = !url.isEmpty();
            if (attrs.value(QLatin1String("type"))
                    .compare(QLatin1String("application/x-bittorrent"), Qt::CaseInsensitive) == 0) {
                extras.torrentEnclosure = true;
            }
            xml.skipCurrentElement();
            continue;
        }
        if (name == QLatin1String("attr")) {
            const auto attrs = xml.attributes();
            applyAttr(row, attrs.value(QLatin1String("name")),
                      attrs.value(QLatin1String("value")));
            xml.skipCurrentElement();
            continue;
        }

        if (name == QLatin1String("description") || name == QLatin1String("encoded")) {
            extras.body += xml.readElementText(QXmlStreamReader::IncludeChildElements) + u'\n';
            continue;
        }

        // -- plain tracker RSS (nyaa:, tv:, ezRSS torrent:) --
        if (name == QLatin1String("torrent")) {
            if (depth < kMaxXmlDepth)
                readItem(xml, row, extras, depth + 1);   // ezRSS nests infoHash/magnetURI here
            else
                xml.skipCurrentElement();
            continue;
        }
        if (isInfoHashName(name)) {
            if (const QString hash = xml.readElementText().trimmed(); !hash.isEmpty())
                row.infoHash = hash;
            continue;
        }
        if (name.compare(u"magnetURI", Qt::CaseInsensitive) == 0) {
            if (const QUrl magnet(xml.readElementText().trimmed()); isMagnet(magnet))
                row.magnetUrl = magnet;
            continue;
        }
        if (name == QLatin1String("contentLength") || name == QLatin1String("size")) {
            extras.elementSize = parseHumanSize(xml.readElementText());
            continue;
        }
        if (name == QLatin1String("seeders") || name == QLatin1String("seeds")) {
            if (row.seeders < 0)
                row.seeders = xml.readElementText().trimmed().toInt();
            else
                xml.skipCurrentElement();
            continue;
        }

        xml.skipCurrentElement();
    }
}

[[nodiscard]] QUrl magnetFromHash(const QString& infoHash, const QString& title)
{
    return QUrl(QStringLiteral("magnet:?xt=urn:btih:%1&dn=%2")
                    .arg(infoHash.trimmed(), QString::fromLatin1(QUrl::toPercentEncoding(title))));
}

/// Torrent hints a plain tracker feed gives instead of torznab attrs.
void classifyPayload(IndexerResult& row, const ItemExtras& extras)
{
    // some feeds put the magnet in <guid> only
    if (row.downloadUrl.isEmpty() && row.guid.startsWith(QLatin1String("magnet:"), Qt::CaseInsensitive))
        row.downloadUrl = QUrl(row.guid);

    if (isMagnet(row.downloadUrl)) {
        if (row.magnetUrl.isEmpty())
            row.magnetUrl = row.downloadUrl;
        row.payload = IndexerPayload::Torrent;
        return;
    }
    const bool torrentFile = extras.torrentEnclosure
        || row.downloadUrl.path().endsWith(QLatin1String(".torrent"), Qt::CaseInsensitive);
    if (!torrentFile && row.magnetUrl.isEmpty() && row.infoHash.isEmpty())
        return;
    row.payload = IndexerPayload::Torrent;

    // <link> without a torrent hint is a details page on tracker feeds (ezRSS):
    // the magnet is the download
    if (!torrentFile && !extras.hadEnclosure) {
        if (row.magnetUrl.isEmpty())
            row.magnetUrl = magnetFromHash(row.infoHash, row.title);
        row.downloadUrl = row.magnetUrl;
    }
}

/// The rows of an item that offers ed2k/ed3k files; none: it is something else.
[[nodiscard]] QList<IndexerResult> fileLinkRows(const IndexerResult& item, const ItemExtras& extras,
                                                const QString& slug)
{
    QList<FeedFileLink> links = feedFileLinksIn(extras.linkText + item.guid);
    const bool direct = !links.isEmpty();
    if (!direct) {
        // links in the text of a release are only extra
        const bool release = extras.hadEnclosure || !item.magnetUrl.isEmpty() || !item.infoHash.isEmpty()
            || isMagnet(item.downloadUrl)
            || item.guid.startsWith(QLatin1String("magnet:"), Qt::CaseInsensitive)
            || item.downloadUrl.path().endsWith(QLatin1String(".torrent"), Qt::CaseInsensitive)
            || item.downloadUrl.path().endsWith(QLatin1String(".nzb"), Qt::CaseInsensitive);
        if (release)
            return {};
        links = feedFileLinksIn(extras.body);
    }

    QList<IndexerResult> rows;
    for (const FeedFileLink& link : std::as_const(links)) {
        IndexerResult row = item;
        row.payload = link.payload;
        row.fileLink = link.link;
        row.downloadUrl.clear();
        row.size = link.size;
        if (links.size() > 1 || row.title.isEmpty())
            row.title = link.name;
        // a post can gain links later: each has its own guid
        if (!direct || links.size() > 1 || row.guid.isEmpty())
            row.guid += u'#' + link.hash;
        row.id = slug + u'/' + row.guid;
        rows.append(row);
    }
    return rows;
}

} // namespace

QList<FeedFileLink> feedFileLinksIn(QString text)
{
    constexpr int kMaxLinks = 200;   // per item
    if (!text.contains(QLatin1String("ed2k:"), Qt::CaseInsensitive)
        && !text.contains(QLatin1String("ed3k:"), Qt::CaseInsensitive))
        return {};
    text.replace(QLatin1String("&amp;"), QLatin1String("&"));
    static const QRegularExpression any(
        QStringLiteral(R"((ed2k://(?:\||%7C)file(?:\||%7C)[^<>"\r\n]+?(?:\||%7C)/(?:\|sources,[^|<>"\s]*\|/)?))"
                       R"(|(ed3k:file\?[^\s<>"']+))"),
        QRegularExpression::CaseInsensitiveOption);
    QList<FeedFileLink> out;
    QSet<QString> seen;
    for (auto it = any.globalMatch(text); it.hasNext() && out.size() < kMaxLinks;) {
        const auto m = it.next();
        FeedFileLink found;
        if (m.hasCaptured(1)) {
            found.link = normalizeEd2kLink(m.captured(1));
            const auto parsed = parseED2KLink(found.link);
            const auto* file = parsed ? std::get_if<ED2KFileLink>(&*parsed) : nullptr;
            if (!file)
                continue;
            found.hash = QString::fromLatin1(
                QByteArray(reinterpret_cast<const char*>(file->hash.data()), 16).toHex());
            found.name = file->name;
            found.size = qint64(file->size);
        } else {
            found.payload = IndexerPayload::Ed3k;
            found.link = m.captured(2);
            while (!found.link.isEmpty() && QStringLiteral(".,;)]").contains(found.link.back()))
                found.link.chop(1);   // the sentence around it
            const QUrlQuery query = ed3kLinkQuery(found.link);
            QString b3 = query.queryItemValue(QStringLiteral("b3"));
            while (b3.endsWith(u'='))
                b3.chop(1);
            uint8 root[32]{};
            if (query.hasQueryItem(QStringLiteral("bt")) || b3.size() != 52
                || decodeBase32(b3, root, sizeof root) != sizeof root)
                continue;
            found.hash = QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(root), sizeof root).toHex());
            found.name = query.queryItemValue(QStringLiteral("dn"), QUrl::FullyDecoded);
            found.size = query.queryItemValue(QStringLiteral("sz")).toLongLong();
        }
        found.link.replace(0, 4, found.link.first(4).toLower());   // scheme
        if (seen.contains(found.hash))
            continue;
        seen.insert(found.hash);
        if (found.name.isEmpty())
            found.name = found.hash;
        out.append(found);
    }
    return out;
}

bool looksLikeTorrentFile(const QByteArray& body)
{
    // bencoded dict with an info key; an NZB starts with '<' or a BOM
    return body.startsWith('d') && body.contains("4:info");
}

qint64 parseHumanSize(QStringView text)
{
    const QStringView t = text.trimmed();
    qsizetype i = 0;
    while (i < t.size() && (t[i].isDigit() || t[i] == u'.' || t[i] == u','))
        ++i;
    if (i == 0)
        return 0;
    QString number = t.first(i).toString();
    number.remove(u',');
    bool ok = false;
    const double value = number.toDouble(&ok);
    if (!ok || value < 0)
        return 0;

    const QString unit = t.sliced(i).trimmed().toString().toLower();
    double mul = 1;
    if (unit.isEmpty() || unit == u"b" || unit == u"bytes")
        mul = 1;
    else if (unit.startsWith(u'k'))
        mul = 1024.0;
    else if (unit.startsWith(u'm'))
        mul = 1024.0 * 1024;
    else if (unit.startsWith(u'g'))
        mul = 1024.0 * 1024 * 1024;
    else if (unit.startsWith(u't'))
        mul = 1024.0 * 1024 * 1024 * 1024;
    else
        return 0;
    return qint64(value * mul);
}

QByteArray IndexerResult::btInfoHash() const
{
    QString text = infoHash.trimmed();
    if (text.isEmpty() && isMagnet(magnetUrl)) {
        const QStringList topics = QUrlQuery(magnetUrl).allQueryItemValues(QStringLiteral("xt"));
        for (const QString& xt : topics)
            if (xt.startsWith(QLatin1StringView("urn:btih:"), Qt::CaseInsensitive))
                text = xt.mid(9);
    }
    QByteArray raw;
    if (text.size() == 40)
        raw = QByteArray::fromHex(text.toLatin1());
    else if (text.size() == 32)
        raw = decodeBase32(QStringView(text)).value_or(QByteArray());
    return raw.size() == 20 ? raw : QByteArray();
}

QString IndexerResult::torrentId() const
{
    const QByteArray hash = isUsenet() ? QByteArray() : btInfoHash();
    return hash.isEmpty() ? QString() : QStringLiteral("bt:v1:") + QString::fromLatin1(hash.toHex().toUpper());
}

int IndexerResult::ageDays() const
{
    if (!published.isValid())
        return -1;
    return int(published.daysTo(QDateTime::currentDateTimeUtc()));
}

QString IndexerResult::dedupKey() const
{
    return title.trimmed().toCaseFolded() + u'|' + QString::number(size);
}

IndexerSearchPage parseIndexerSearch(const QByteArray& xml, const QString& indexerName,
                                     const QString& slug, bool fileLinks)
{
    IndexerSearchPage page;

    // Errors arrive with HTTP 200, so this check is not an optimisation — it is
    // the only thing standing between "wrong API key" and "0 results".
    page.error = parseIndexerError(xml);
    if (!page.error.isEmpty())
        return page;

    QXmlStreamReader reader(xml);
    if (!reader.readNextStartElement()) {
        page.error = reader.errorString().isEmpty() ? QStringLiteral("empty response")
                                                    : reader.errorString();
        return page;
    }
    if (reader.name() != QLatin1String("rss")) {
        page.error = QStringLiteral("not an RSS document (root is <%1>)")
                         .arg(reader.name().toString());
        return page;
    }

    while (reader.readNextStartElement()) {
        if (reader.name() != QLatin1String("channel")) {
            reader.skipCurrentElement();
            continue;
        }

        while (reader.readNextStartElement()) {
            const auto name = reader.name();

            if (name == QLatin1String("response")) {
                const auto attrs = reader.attributes();
                page.offset = attrs.value(QLatin1String("offset")).toInt();
                page.total = attrs.value(QLatin1String("total")).toInt();
                reader.skipCurrentElement();
                continue;
            }

            if (name != QLatin1String("item")) {
                reader.skipCurrentElement();
                continue;
            }

            IndexerResult row;
            row.indexerName = indexerName;
            ItemExtras extras;
            readItem(reader, row, extras);

            if (fileLinks) {
                if (const auto rows = fileLinkRows(row, extras, slug); !rows.isEmpty()) {
                    page.results.append(rows);
                    continue;
                }
            }

            // The attr and the enclosure disagree on several indexers. The attr
            // is the one the indexer computed for the release; the enclosure
            // length is sometimes the size of the .nzb file itself.
            if (row.size <= 0)
                row.size = extras.elementSize;
            if (row.size <= 0)
                row.size = extras.enclosureLength;

            // magnet-only torznab row: the magnet (or one built from the infohash) is the download
            if (row.downloadUrl.isEmpty() && row.magnetUrl.isValid() && !row.magnetUrl.isEmpty())
                row.downloadUrl = row.magnetUrl;
            if (row.downloadUrl.isEmpty() && !row.infoHash.isEmpty()) {
                row.downloadUrl = magnetFromHash(row.infoHash, row.title);
                row.magnetUrl = row.downloadUrl;
            }
            classifyPayload(row, extras);

            if (row.title.isEmpty() || row.downloadUrl.isEmpty())
                continue;

            if (row.guid.isEmpty())
                row.guid = row.downloadUrl.toString(QUrl::RemoveQuery);
            row.id = slug + u'/' + row.guid;

            page.results.append(row);
        }
    }

    if (reader.hasError() && page.results.isEmpty())
        page.error = reader.errorString();

    return page;
}

void PasswordFlagTally::apply(IndexerSearchPage& page, const KeyFn& keyFor)
{
    const auto keyOf = [&keyFor](const QString& flag) { return keyFor ? keyFor(flag) : flag; };

    for (const IndexerResult& row : std::as_const(page.results)) {
        ++m_rows;
        if (row.passwordFlag.isEmpty())
            continue;
        const QString key = keyOf(row.passwordFlag);
        if (auto it = m_counts.find(key); it != m_counts.end())
            ++*it;
        else if (m_counts.size() < kMaxFlagValues)
            m_counts.insert(key, 1);
    }

    for (IndexerResult& row : page.results) {
        // A passphrase (attribute or title) is a fact about the release, not a flag
        if (row.passwordFlag.isEmpty() || !row.password.isEmpty())
            continue;
        if (isSkipped(row.passwordFlag, keyOf(row.passwordFlag))) {
            row.passwordProtected = false;
            row.passwordStated = false;
        }
    }

    if (m_rows > kMaxRows) {
        m_rows /= 2;
        for (int& count : m_counts)
            count /= 2;
        m_counts.removeIf([](const auto& it) { return it.value() <= 0; });
    }
}

void PasswordFlagTally::restore(int rows, const QHash<QString, int>& counts)
{
    m_rows = 0;
    m_counts.clear();
    if (rows <= 0 || rows > kMaxRows)
        return;
    m_rows = rows;
    for (auto it = counts.cbegin(); it != counts.cend(); ++it) {
        if (it.value() > 0 && it.value() <= rows && m_counts.size() < kMaxFlagValues)
            m_counts.insert(it.key(), it.value());
    }
}

bool PasswordFlagTally::isSkipped(const QString& flag, const QString& key) const
{
    const auto counted = m_counts.constFind(key);
    if (m_rows < kFlagMinRows || counted == m_counts.constEnd()) {
        return flag != QLatin1String("1") && flag != QLatin1String("2")
               && flag != QLatin1String("10");
    }
    return qint64(*counted) * 100 > qint64(m_rows) * kFlagSkipPercent;
}

} // namespace eMule::indexer
