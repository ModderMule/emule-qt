#include "pch.h"
/// @file ArrCompat.cpp
/// @brief Pure helpers of the Sonarr/Radarr bridge — implementation.

#include "webserver/ArrCompat.h"

#include "protocol/ED2KLink.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QLocale>
#include <QRegularExpression>
#include <QUrl>
#include <QXmlStreamWriter>

#include <algorithm>
#include <cmath>

namespace eMule::arr {

namespace {

using L = QLatin1StringView;

constexpr int kTvCategory = 5000;
constexpr int kMovieCategory = 2000;

[[nodiscard]] bool isHex(QStringView text)
{
    return std::ranges::all_of(text, [](QChar c) {
        return (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'f') || (c >= u'A' && c <= u'F');
    });
}

[[nodiscard]] QString hexOf(const std::array<uint8, 16>& hash)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(hash.data()), 16).toHex());
}

/// Lowercase words, every non-alnum a separator.
[[nodiscard]] QStringList words(const QString& text)
{
    static const QRegularExpression sep(QStringLiteral("[^\\p{L}\\p{N}]+"));
    return text.toLower().split(sep, Qt::SkipEmptyParts);
}

[[nodiscard]] int group(int cat) { return cat / 1000 * 1000; }

const QString kApostrophes = QStringLiteral("'\u2019\u2018`\u00B4");

[[nodiscard]] QString withoutApostrophes(QString text)
{
    text.removeIf([](QChar c) { return kApostrophes.contains(c); });
    return text;
}

/// Kad indexes no shorter word (bytes)
constexpr int kMinKeywordBytes = 3;
[[nodiscard]] bool isKeyword(const QString& word) { return word.toUtf8().size() >= kMinKeywordBytes; }

/// Title words as typed, apostrophes kept inside a word.
[[nodiscard]] QStringList titleTokens(const QString& title)
{
    static const QRegularExpression sep(QStringLiteral("[^\\p{L}\\p{N}%1]+").arg(kApostrophes));
    QStringList out;
    for (QString w : title.toLower().split(sep, Qt::SkipEmptyParts)) {
        while (!w.isEmpty() && kApostrophes.contains(w.front()))
            w.remove(0, 1);
        while (!w.isEmpty() && kApostrophes.contains(w.back()))
            w.chop(1);
        if (!w.isEmpty())
            out.append(w);
    }
    return out;
}

/// The words to ask the network for. Lower case: none reads as an AND/OR/NOT.
[[nodiscard]] QStringList searchWords(const QString& title)
{
    constexpr int kMaxWords = 4;   // the rest is matched here
    const QStringList tokens = titleTokens(title);
    QStringList plain, joined;
    for (const QString& w : tokens) {
        const QString bare = withoutApostrophes(w);
        // "ana's" is one Kad word, "anas" another: ask for neither while others do
        if (bare == w && isKeyword(w) && !plain.contains(w))
            plain.append(w);
        if (!joined.contains(bare))
            joined.append(bare);
    }
    if (plain.isEmpty())
        return joined;
    while (plain.size() > kMaxWords)
        plain.removeAt(std::ranges::min_element(plain, {}, [](const QString& w) { return w.size(); }) - plain.begin());
    return plain;
}

[[nodiscard]] bool hasKeyword(const QString& title)
{
    return std::ranges::any_of(searchWords(title), isKeyword);
}

[[nodiscard]] bool titleInName(const QString& fileName, const QString& title)
{
    const auto allIn = [](const QStringList& want, const QStringList& have) {
        return !want.isEmpty() && std::ranges::all_of(want, [&have](const QString& w) { return have.contains(w); });
    };
    return allIn(words(withoutApostrophes(title)), words(withoutApostrophes(fileName)))
        || allIn(words(title), words(fileName));
}

/// Where the title at the start of @p name ends (after "[Group] "); -1: it does not start so.
[[nodiscard]] qsizetype titleEnd(const QString& name, const QString& title)
{
    static const QRegularExpression apostrophe(QStringLiteral("[%1]").arg(kApostrophes));
    QStringList parts;
    for (const QString& token : titleTokens(title)) {
        QStringList pieces = token.split(apostrophe, Qt::SkipEmptyParts);
        for (QString& piece : pieces)
            piece = QRegularExpression::escape(piece);
        parts.append(pieces.join(QStringLiteral("[^\\p{L}\\p{N}]?")));
    }
    if (parts.isEmpty())
        return -1;
    const QRegularExpression re(QStringLiteral("^(?:\\s*\\[[^\\]]*\\][\\s._-]*)*") + parts.join(QStringLiteral("[^\\p{L}\\p{N}]+"))
                                    + QStringLiteral("(?![\\p{L}\\p{N}])"),
                                QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
    const auto m = re.match(name);
    return m.hasMatch() ? m.capturedEnd() : -1;
}

/// "tt0123456" -> "0123456"
[[nodiscard]] QString imdbDigits(const QString& id)
{
    const QString digits = id.startsWith(L("tt")) ? id.mid(2) : id;
    const bool ok = !digits.isEmpty() && std::ranges::all_of(digits, [](QChar c) { return c >= u'0' && c <= u'9'; });
    return ok ? digits : QString();
}

} // namespace

QString btihForMd4(const QString& md4Hex)
{
    return md4Hex.toLower() + QStringLiteral("00000000");
}

QString md4FromBtih(const QString& btih)
{
    if (btih.size() != 40 || !isHex(btih) || !btih.endsWith(L("00000000")))
        return {};
    return btih.left(32).toLower();
}

QString magnetFor(const QString& md4Hex, const QString& name, quint64 size)
{
    return QStringLiteral("magnet:?xt=urn:btih:") + btihForMd4(md4Hex)
        + QStringLiteral("&dn=") + QString::fromLatin1(QUrl::toPercentEncoding(name))
        + QStringLiteral("&xl=") + QString::number(size);
}

QString ed2kLinkFor(const Ed2kRef& ref)
{
    QString name = ref.name;
    name.replace(u'|', u'_');
    return QStringLiteral("ed2k://|file|%1|%2|%3|/").arg(name, QString::number(ref.size), ref.hashHex.toUpper());
}

std::optional<Ed2kRef> parseArrLink(const QString& link)
{
    const QString text = link.trimmed();
    if (text.startsWith(L("magnet:"), Qt::CaseInsensitive)) {
        Ed2kRef ref;
        const QStringList pairs = text.mid(text.indexOf(u'?') + 1).split(u'&', Qt::SkipEmptyParts);
        for (const QString& pair : pairs) {
            const qsizetype eq = pair.indexOf(u'=');
            if (eq <= 0)
                continue;
            const QString key = pair.left(eq).toLower();
            QByteArray raw = pair.mid(eq + 1).toUtf8();
            raw.replace('+', ' ');
            const QString rawValue = QString::fromUtf8(QByteArray::fromPercentEncoding(raw));
            const QString value = rawValue.trimmed();
            if (key == L("xt")) {
                if (value.startsWith(L("urn:btih:"), Qt::CaseInsensitive)) {
                    if (const QString md4 = md4FromBtih(value.mid(9)); !md4.isEmpty())
                        ref.hashHex = md4;
                } else if (value.startsWith(L("urn:ed2k:"), Qt::CaseInsensitive)) {
                    const QString md4 = value.mid(9);
                    if (md4.size() == 32 && isHex(md4))
                        ref.hashHex = md4.toLower();
                }
            } else if (key == L("dn")) {
                ref.name = value;
            } else if (key == L("xl")) {
                ref.size = value.toULongLong();
            }
        }
        if (ref.hashHex.isEmpty() || ref.size == 0)
            return std::nullopt;
        if (ref.name.isEmpty())
            ref.name = ref.hashHex;
        return ref;
    }

    const auto parsed = parseED2KLink(normalizeEd2kLink(text));
    if (!parsed)
        return std::nullopt;
    const auto* file = std::get_if<ED2KFileLink>(&*parsed);
    if (!file || file->size == 0)
        return std::nullopt;
    return Ed2kRef{hexOf(file->hash), file->name, file->size};
}

QString qbitState(const DownloadState& s)
{
    if (s.missing)
        return QStringLiteral("missingFiles");
    if (s.error)
        return QStringLiteral("error");
    if (s.complete)
        return QStringLiteral("pausedUP");   // done; ratio_limit 0 lets Arr remove it
    if (s.completing)
        return QStringLiteral("moving");
    if (s.hashing)
        return QStringLiteral("checkingDL");
    if (s.paused)
        return QStringLiteral("pausedDL");
    if (s.datarate > 0)
        return QStringLiteral("downloading");
    return s.sources > 0 ? QStringLiteral("queuedDL") : QStringLiteral("stalledDL");
}

QString qbitTorrentState(const TorrentState& s)
{
    // qBittorrent 4.x names (paused*, not stopped*): what kQBitVersion claims
    const auto up = [&s](const char* down, const char* seed) {
        return QString::fromLatin1(s.complete ? seed : down);
    };
    if (s.error || s.btState == 8)
        return QStringLiteral("error");
    if (s.btState == 9)
        return QStringLiteral("moving");
    if (s.btState == 1 || s.btState == 6)
        return up("checkingDL", "checkingUP");
    if (s.paused || s.btState == 7)
        return up("pausedDL", "pausedUP");
    if (s.btState == 2)
        return QStringLiteral("metaDL");
    if (s.btState == 0)
        return up("queuedDL", "queuedUP");
    if (s.complete)
        return s.rateUp > 0 ? QStringLiteral("uploading") : QStringLiteral("stalledUP");
    return s.rateDown > 0 ? QStringLiteral("downloading") : QStringLiteral("stalledDL");
}

QString qbitTorrentHash(const QString& hashV1, const QString& hashV2)
{
    return (hashV1.isEmpty() ? hashV2.left(40) : hashV1).toLower();
}

double qbitLimit(int mode, double custom)
{
    return mode == 1 ? -1.0 : mode == 2 ? custom : -2.0;
}

std::pair<int, int> btLimit(double qbit, double scale, int least)
{
    if (qbit <= -2.0)
        return {0, 0};
    if (qbit < 0)
        return {1, 0};
    return {2, std::max(least, int(std::lround(qbit * scale)))};
}

// --- Torznab -------------------------------------------------------------------

QByteArray torznabCaps()
{
    QByteArray out;
    QXmlStreamWriter w(&out);
    w.writeStartDocument();
    w.writeStartElement(QStringLiteral("caps"));
    w.writeEmptyElement(QStringLiteral("server"));
    w.writeAttribute(QStringLiteral("title"), QStringLiteral("eMule Qt (eD2K)"));
    w.writeEmptyElement(QStringLiteral("limits"));
    w.writeAttribute(QStringLiteral("default"), QStringLiteral("100"));
    w.writeAttribute(QStringLiteral("max"), QStringLiteral("100"));

    w.writeStartElement(QStringLiteral("searching"));
    const auto mode = [&w](const char* name, const char* params) {
        w.writeEmptyElement(QString::fromLatin1(name));
        w.writeAttribute(QStringLiteral("available"), QStringLiteral("yes"));
        w.writeAttribute(QStringLiteral("supportedParams"), QString::fromLatin1(params));
    };
    mode("search", "q");
    mode("tv-search", "q,season,ep");
    mode("movie-search", "q");
    mode("music-search", "q");
    mode("book-search", "q");
    w.writeEndElement();

    w.writeStartElement(QStringLiteral("categories"));
    const auto category = [&w](int id, const char* name, std::initializer_list<std::pair<int, const char*>> subs) {
        w.writeStartElement(QStringLiteral("category"));
        w.writeAttribute(QStringLiteral("id"), QString::number(id));
        w.writeAttribute(QStringLiteral("name"), QString::fromLatin1(name));
        for (const auto& [subId, subName] : subs) {
            w.writeEmptyElement(QStringLiteral("subcat"));
            w.writeAttribute(QStringLiteral("id"), QString::number(subId));
            w.writeAttribute(QStringLiteral("name"), QString::fromLatin1(subName));
        }
        w.writeEndElement();
    };
    category(2000, "Movies", {{2030, "Movies/SD"}, {2040, "Movies/HD"}});
    category(3000, "Audio", {{3010, "Audio/MP3"}, {3040, "Audio/Lossless"}});
    category(4000, "PC", {});
    category(5000, "TV", {{5030, "TV/SD"}, {5040, "TV/HD"}});
    category(7000, "Books", {{7020, "Books/EBook"}});
    category(8000, "Other", {});
    w.writeEndElement();

    w.writeEndElement();
    w.writeEndDocument();
    return out;
}

QByteArray torznabFeed(const QList<TorznabItem>& items, const QString& selfUrl, int offset, int total)
{
    const QString newznabNs = QStringLiteral("http://www.newznab.com/DTD/2010/feeds/attributes/");
    const QString torznabNs = QStringLiteral("http://torznab.com/schemas/2015/feed");
    QByteArray out;
    QXmlStreamWriter w(&out);
    w.writeStartDocument();
    w.writeStartElement(QStringLiteral("rss"));
    w.writeAttribute(QStringLiteral("version"), QStringLiteral("2.0"));
    w.writeNamespace(QStringLiteral("http://www.w3.org/2005/Atom"), QStringLiteral("atom"));
    w.writeNamespace(torznabNs, QStringLiteral("torznab"));
    w.writeNamespace(newznabNs, QStringLiteral("newznab"));
    w.writeStartElement(QStringLiteral("channel"));
    w.writeEmptyElement(QStringLiteral("http://www.w3.org/2005/Atom"), QStringLiteral("link"));
    w.writeAttribute(QStringLiteral("href"), selfUrl);
    w.writeAttribute(QStringLiteral("rel"), QStringLiteral("self"));
    w.writeAttribute(QStringLiteral("type"), QStringLiteral("application/rss+xml"));
    w.writeTextElement(QStringLiteral("title"), QStringLiteral("eMule Qt"));
    w.writeTextElement(QStringLiteral("description"), QStringLiteral("eD2K and Kad search results"));
    if (total >= 0) {
        w.writeEmptyElement(newznabNs, QStringLiteral("response"));
        w.writeAttribute(QStringLiteral("offset"), QString::number(offset));
        w.writeAttribute(QStringLiteral("total"), QString::number(total));
    }

    for (const TorznabItem& item : items) {
        const QString magnet = magnetFor(item.hashHex, item.fileName, item.size);
        w.writeStartElement(QStringLiteral("item"));
        w.writeTextElement(QStringLiteral("title"), item.title);
        w.writeStartElement(QStringLiteral("guid"));
        w.writeAttribute(QStringLiteral("isPermaLink"), QStringLiteral("false"));
        w.writeCharacters(item.guid.isEmpty() ? item.hashHex.toLower() : item.guid);
        w.writeEndElement();
        w.writeTextElement(QStringLiteral("link"), magnet);
        // comments is a details URL to Arr: the ed2k link goes in the description
        w.writeTextElement(QStringLiteral("description"), ed2kLinkFor({item.hashHex, item.fileName, item.size}));
        w.writeTextElement(QStringLiteral("pubDate"),
                           QLocale::c().toString(item.published.toUTC(),
                                                 QStringLiteral("ddd, dd MMM yyyy HH:mm:ss +0000")));
        w.writeTextElement(QStringLiteral("size"), QString::number(item.size));
        w.writeTextElement(QStringLiteral("category"), QString::number(item.category));
        w.writeEmptyElement(QStringLiteral("enclosure"));
        w.writeAttribute(QStringLiteral("url"), magnet);
        w.writeAttribute(QStringLiteral("length"), QString::number(item.size));
        w.writeAttribute(QStringLiteral("type"), QStringLiteral("application/x-bittorrent"));
        const auto attr = [&w, &torznabNs](const QString& name, const QString& value) {
            w.writeEmptyElement(torznabNs, QStringLiteral("attr"));
            w.writeAttribute(QStringLiteral("name"), name);
            w.writeAttribute(QStringLiteral("value"), value);
        };
        attr(QStringLiteral("category"), QString::number(item.category));
        if (const int g = group(item.category); g != item.category)
            attr(QStringLiteral("category"), QString::number(g));
        attr(QStringLiteral("size"), QString::number(item.size));
        attr(QStringLiteral("seeders"), QString::number(item.seeders));
        attr(QStringLiteral("peers"), QString::number(std::max(item.peers, item.seeders)));
        attr(QStringLiteral("infohash"), btihForMd4(item.hashHex));
        attr(QStringLiteral("magneturl"), magnet);
        attr(QStringLiteral("files"), QStringLiteral("1"));
        if (!item.imdbId.isEmpty())
            attr(QStringLiteral("imdb"), item.imdbId);   // digits: both Arrs parse a number
        attr(QStringLiteral("downloadvolumefactor"), QStringLiteral("1"));
        attr(QStringLiteral("uploadvolumefactor"), QStringLiteral("1"));
        w.writeEndElement();
    }

    w.writeEndElement();
    w.writeEndElement();
    w.writeEndDocument();
    return out;
}

QByteArray torznabError(int code, const QString& description)
{
    QByteArray out;
    QXmlStreamWriter w(&out);
    w.writeStartDocument();
    w.writeEmptyElement(QStringLiteral("error"));
    w.writeAttribute(QStringLiteral("code"), QString::number(code));
    w.writeAttribute(QStringLiteral("description"), description);
    w.writeEndDocument();
    return out;
}

QString ed2kTypeForCategories(const QList<int>& cats)
{
    bool video = false, audio = false, books = false, pc = false, other = false;
    for (const int cat : cats) {
        switch (group(cat)) {
        case 2000: case 5000: video = true; break;
        case 3000: audio = true; break;
        case 7000: books = true; break;
        case 4000: pc = true; break;
        default: other = true; break;
        }
    }
    // one network type per search: mixed asks leave it open
    const int kinds = int(video) + int(audio) + int(books) + int(pc) + int(other);
    if (kinds != 1)
        return {};
    if (video) return QStringLiteral("Video");
    if (audio) return QStringLiteral("Audio");
    if (books) return QStringLiteral("Doc");
    if (pc) return QStringLiteral("Pro");
    return {};
}

int categoryForResult(const QString& fileName, const QList<int>& requested)
{
    const bool tv = !episodesInName(fileName).isEmpty();
    const int guess = tv ? kTvCategory : kMovieCategory;
    for (const int cat : requested) {
        if (group(cat) == guess)
            return cat;
    }
    // asked for one group only: the row answers that ask
    return requested.isEmpty() ? guess : requested.first();
}

QList<int> parseCategories(const QString& text)
{
    QList<int> out;
    for (const QString& part : text.split(u',', Qt::SkipEmptyParts)) {
        bool ok = false;
        const int v = part.trimmed().toInt(&ok);
        if (ok && v > 0 && !out.contains(v))
            out.append(v);
    }
    return out;
}

QString tvQuery(const QString& q, const QString& season, const QString& episode)
{
    QString out = q.trimmed();
    bool okS = false, okE = false;
    const int s = season.toInt(&okS);
    const int e = episode.toInt(&okE);
    if (okS && s >= 0) {
        out += QStringLiteral(" S%1").arg(s, 2, 10, QLatin1Char('0'));
        if (okE && e >= 0)
            out += QStringLiteral("E%1").arg(e, 2, 10, QLatin1Char('0'));
    }
    return out.trimmed();
}

QString releaseTitle(const QString& fileName)
{
    static const QRegularExpression ext(QStringLiteral("\\.[A-Za-z0-9]{2,4}$"));
    QString title = fileName;
    title.remove(ext);
    return title.trimmed();
}

bool nameMatchesQuery(const QString& fileName, const QString& query)
{
    const QStringList have = words(fileName);
    const QStringList want = words(query);
    return !want.isEmpty() && std::ranges::all_of(want, [&have](const QString& w) { return have.contains(w); });
}

// --- Arr Wanted lists ----------------------------------------------------------

QString episodeCode(const Episode& e)
{
    return QStringLiteral("S%1E%2").arg(e.season, 2, 10, QLatin1Char('0')).arg(e.number, 2, 10, QLatin1Char('0'));
}

QList<Episode> episodesInName(const QString& fileName)
{
    static const QRegularExpression sxe(
        QStringLiteral("(?<![\\p{L}\\p{N}])S(\\d{1,2})[\\s._-]*E(\\d{1,3})((?:[\\s._-]*E\\d{1,3})*)"
                       "(?:-(\\d{2,3})(?![\\p{L}\\p{N}]))?(?!\\d)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression nxn(QStringLiteral("(?<![\\p{L}\\p{N}])(\\d{1,2})x(\\d{2,3})(?!\\d)"),
                                        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression number(QStringLiteral("\\d+"));
    QList<Episode> out;
    const auto add = [&out](int season, int episode) {
        if (const Episode e{season, episode}; !out.contains(e))
            out.append(e);
    };
    for (auto it = sxe.globalMatch(fileName); it.hasNext();) {
        const auto m = it.next();
        const int season = m.captured(1).toInt();
        const int first = m.captured(2).toInt();
        add(season, first);
        for (auto more = number.globalMatch(m.captured(3)); more.hasNext();)
            add(season, more.next().captured().toInt());
        const int last = m.captured(4).toInt();
        for (int e = first + 1; e <= last && last - first <= 20; ++e)
            add(season, e);
    }
    for (auto it = nxn.globalMatch(fileName); it.hasNext();) {
        const auto m = it.next();
        add(m.captured(1).toInt(), m.captured(2).toInt());
    }
    return out;
}

QString WantedTerm::key() const
{
    QString out = QString::number(group(category)) + u'|' + title.toLower() + u'|' + QString::number(year);
    if (!episodes.isEmpty() && !hasKeyword(title))
        out += u'|' + episodeCode(episodes.first());
    return out;
}

QString searchExpression(const WantedTerm& term)
{
    constexpr int kMaxOperators = 10;   // SearchExprParser's limit
    QStringList ask = searchWords(term.title);
    if (term.episodes.isEmpty()) {
        if (term.year > 0)
            ask.append(QString::number(term.year));
        return ask.join(u' ');
    }
    // "24": the episode code is the only Kad keyword, and no OR branch can be one
    if (!hasKeyword(term.title))
        return (ask << episodeCode(term.episodes.first())).join(u' ');
    // n words and e episodes: n ANDs, 2e - 1 ORs
    if (ask.size() + 2 * term.episodes.size() - 1 > kMaxOperators)
        return ask.join(u' ');
    QStringList codes;
    for (const Episode& e : term.episodes) {
        codes.append(episodeCode(e));
        codes.append(QStringLiteral("%1x%2").arg(e.season).arg(e.number, 2, 10, QLatin1Char('0')));
    }
    return ask.join(u' ') + QStringLiteral(" (") + codes.join(QStringLiteral(" OR ")) + u')';
}

bool nameMatchesWanted(const QString& fileName, const WantedTerm& term)
{
    if (!titleInName(fileName, term.title))
        return false;
    if (term.episodes.isEmpty())
        return term.year <= 0 || words(fileName).contains(QString::number(term.year));
    return std::ranges::any_of(episodesInName(fileName),
                               [&term](const Episode& e) { return term.episodes.contains(e); });
}

bool nameIsCertain(const QString& fileName, const WantedTerm& term)
{
    if (!nameMatchesWanted(fileName, term))
        return false;
    const qsizetype end = titleEnd(fileName, term.title);
    if (end < 0)
        return false;
    const QString rest = fileName.mid(end);
    if (term.episodes.isEmpty()) {
        // the year next, or in the first bracket: My.Movie.(Director,2009)
        if (term.year <= 0)
            return false;
        const QRegularExpression next(QStringLiteral("^[\\s._-]*(?:[(\\[][^()\\[\\]]*)?(?<!\\d)%1(?!\\d)").arg(term.year));
        return next.match(rest).hasMatch();
    }
    static const QRegularExpression next(
        QStringLiteral("^[\\s._-]*(?:[(\\[]?((?:19|20)\\d{2})[)\\]]?[\\s._-]*)?[(\\[]?(?:S\\d{1,2}[\\s._-]*E\\d|\\d{1,2}x\\d)"),
        QRegularExpression::CaseInsensitiveOption);
    const auto m = next.match(rest);
    if (!m.hasMatch())
        return false;
    const int year = m.captured(1).toInt();
    return year == 0 || term.year == 0 || year == term.year;   // another year: the other series of that name
}

QString withYearAfterTitle(const QString& releaseTitle, const WantedTerm& term)
{
    if (term.year <= 0 || !term.episodes.isEmpty())
        return releaseTitle;
    const qsizetype end = titleEnd(releaseTitle, term.title);
    if (end < 0)
        return releaseTitle;
    static const QRegularExpression bracket(QStringLiteral("^([\\s._-]*)[(\\[]([^()\\[\\]]*)[)\\]]"));
    const auto m = bracket.match(releaseTitle.mid(end));
    if (!m.hasMatch())
        return releaseTitle;
    const QRegularExpression year(QStringLiteral("(?<!\\d)%1(?!\\d)").arg(term.year));
    if (!m.captured(2).contains(year))
        return releaseTitle;

    static const QRegularExpression comma(QStringLiteral("[,;]"));
    static const QRegularExpression edges(QStringLiteral("^[\\s._-]+|[\\s._-]+$"));
    QStringList kept;
    for (QString part : m.captured(2).split(comma)) {
        part.remove(year);
        part.remove(edges);
        if (!part.isEmpty())
            kept.append(part);
    }
    if (kept.isEmpty())
        return releaseTitle;   // "(2009)" already
    const QString gap = m.captured(1).isEmpty() ? QStringLiteral(" ") : m.captured(1);
    return releaseTitle.left(end) + gap + u'(' + QString::number(term.year) + u')' + gap + u'('
        + kept.join(QStringLiteral(", ")) + u')' + releaseTitle.mid(end + m.capturedEnd());
}

std::optional<WantedTerm> termForEpisode(const QString& q, const QString& season, const QString& episode)
{
    bool okS = false, okE = false;
    const Episode e{season.toInt(&okS), episode.toInt(&okE)};
    if (!okS || !okE || e.season < 0 || e.number < 0 || words(q).isEmpty())
        return std::nullopt;
    // not 19xx: "Space 1999" is a name
    static const QRegularExpression tail(QStringLiteral("^(.*\\S)\\s+\\(?(20\\d{2})\\)?$"));
    WantedTerm term{.title = q.trimmed(), .category = kTvCategory, .episodes = {e}};
    if (const auto m = tail.match(term.title); m.hasMatch() && hasKeyword(m.captured(1))) {
        term.year = m.captured(2).toInt();
        term.title = m.captured(1);
    }
    return term;
}

std::optional<WantedTerm> termForMovie(const QString& q)
{
    static const QRegularExpression tail(QStringLiteral("^(.*\\S)\\s+\\(?((?:19|20)\\d{2})\\)?$"));
    const auto m = tail.match(q.trimmed());
    if (!m.hasMatch())
        return std::nullopt;
    return WantedTerm{.title = m.captured(1), .category = kMovieCategory, .year = m.captured(2).toInt()};
}

QList<WantedTerm> parseSonarrMissing(const QJsonDocument& doc, const QString& source)
{
    static const QRegularExpression year(QStringLiteral("\\s*\\(((?:19|20)\\d{2})\\)$"));
    QList<WantedTerm> out;
    for (const QJsonValue& v : doc.object().value(L("records")).toArray()) {
        const QJsonObject rec = v.toObject();
        if (rec.contains(L("monitored")) && !rec.value(L("monitored")).toBool())
            continue;
        const QJsonObject series = rec.value(L("series")).toObject();
        QString title = series.value(L("title")).toString().trimmed();
        const int season = rec.value(L("seasonNumber")).toInt(-1);
        const int episode = rec.value(L("episodeNumber")).toInt(-1);
        // file names lack the "(2005)" that tells two series of one name apart
        if (const auto m = year.match(title); m.hasMatch() && m.capturedStart() > 0)
            title.truncate(m.capturedStart());
        if (title.isEmpty() || season < 0 || episode < 0)
            continue;
        mergeWanted(out, {{.title = title, .category = kTvCategory, .source = source,
                           .year = series.value(L("year")).toInt(), .episodes = {{season, episode}},
                           .imdbId = imdbDigits(series.value(L("imdbId")).toString())}});
    }
    return out;
}

QList<WantedTerm> parseRadarrMovies(const QJsonDocument& doc, const QString& source, int max)
{
    QList<WantedTerm> out;
    // Radarr v5 wanted/missing pages "records"; /movie is a plain array
    const QJsonArray rows = doc.isArray() ? doc.array() : doc.object().value(L("records")).toArray();
    for (const QJsonValue& v : rows) {
        if (out.size() >= max)
            break;
        const QJsonObject movie = v.toObject();
        if (!movie.value(L("monitored")).toBool(true) || movie.value(L("hasFile")).toBool(false))
            continue;
        if (movie.contains(L("isAvailable")) && !movie.value(L("isAvailable")).toBool())
            continue;
        const QString title = movie.value(L("title")).toString().trimmed();
        if (title.isEmpty())
            continue;
        out.append({.title = title, .category = kMovieCategory, .source = source,
                    .year = movie.value(L("year")).toInt(), .episodes = {},
                    .imdbId = imdbDigits(movie.value(L("imdbId")).toString())});
    }
    return out;
}

void mergeWanted(QList<WantedTerm>& list, const QList<WantedTerm>& terms)
{
    QHash<QString, qsizetype> at;
    for (qsizetype i = 0; i < list.size(); ++i)
        at.insert(list.at(i).key(), i);
    for (const WantedTerm& term : terms) {
        const QString key = term.key();
        const auto it = at.constFind(key);
        if (it == at.cend()) {
            at.insert(key, list.size());
            list.append(term);
            continue;
        }
        for (const Episode& e : term.episodes) {
            if (!list[*it].episodes.contains(e))
                list[*it].episodes.append(e);
        }
    }
}

// --- Gluetun -------------------------------------------------------------------

quint16 parseGluetunPort(const QByteArray& json)
{
    const QJsonObject o = QJsonDocument::fromJson(json).object();
    int port = o.value(L("port")).toInt();
    if (port <= 0) {
        const QJsonArray ports = o.value(L("ports")).toArray();
        if (!ports.isEmpty())
            port = ports.first().toInt();
    }
    return port > 0 && port <= 65535 ? quint16(port) : quint16(0);
}

QString parseGluetunStatus(const QByteArray& json)
{
    return QJsonDocument::fromJson(json).object().value(L("status")).toString();
}

QString parseGluetunPublicIp(const QByteArray& json)
{
    return QJsonDocument::fromJson(json).object().value(L("public_ip")).toString();
}

} // namespace eMule::arr
