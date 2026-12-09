#include "IndexerQuery.h"

#include <QRegularExpression>
#include <QUrlQuery>

#include <algorithm>
#include <array>

namespace eMule::indexer {

namespace {

constexpr QLatin1StringView kApiKeyParam{"apikey"};
constexpr QLatin1StringView kRedacted{"<redacted>"};

/// Every query parameter that has been seen carrying a credential.
///
/// `apikey` is what buildIndexerSearchUrl() writes, but a feed URL is *pasted*
/// from an indexer's own RSS page and those use whatever the installation
/// chose — `r` is the newznab default on the RSS endpoint, and Jackett and the
/// torrent trackers use the rest. Over-redacting a harmless parameter costs a
/// display artefact in a log line; under-redacting costs the key, and this is
/// the only layer.
constexpr std::array kSecretParams{
    QLatin1StringView{"apikey"}, QLatin1StringView{"api_key"},
    QLatin1StringView{"r"},      QLatin1StringView{"token"},
    QLatin1StringView{"passkey"}, QLatin1StringView{"rss_token"},
    QLatin1StringView{"key"},    QLatin1StringView{"auth"},
};

[[nodiscard]] bool isSecretParam(QStringView key)
{
    for (const auto param : kSecretParams) {
        if (key.compare(param, Qt::CaseInsensitive) == 0)
            return true;
    }
    return false;
}

/// Start from whatever the user configured, keeping any query they typed — a
/// self-hosted endpoint may need an extra parameter we know nothing about.
[[nodiscard]] QUrlQuery baseQuery(const QUrl& url)
{
    return QUrlQuery(url.query());
}

void applyApiKey(QUrlQuery& query, const IndexerConfig& config)
{
    if (config.apiKey.isEmpty())
        return;
    query.removeAllQueryItems(QString(kApiKeyParam));
    query.addQueryItem(QString(kApiKeyParam), config.apiKey);
}

} // namespace

QUrl buildIndexerCapsUrl(const IndexerConfig& config)
{
    QUrl url = config.apiUrl();
    if (!url.isValid())
        return {};

    QUrlQuery query = baseQuery(url);
    query.removeAllQueryItems(QStringLiteral("t"));
    query.addQueryItem(QStringLiteral("t"), QStringLiteral("caps"));

    // Several indexers refuse t=caps without a key even though the spec says it
    // is public, and none object to being given one.
    applyApiKey(query, config);

    url.setQuery(query);
    return url;
}

IndexerQuery queryForIndexer(const IndexerQuery& query, const IndexerCaps& caps)
{
    if (query.mode.isEmpty() || query.mode == kModeSearch || caps.isEmpty()
        || caps.supportsMode(capsModeFor(query.mode))) {
        return query;
    }

    IndexerQuery plain = query;
    plain.mode = kModeSearch.toString();
    QString tag;
    bool ok = false;
    if (const int season = query.season.toInt(&ok); ok && season > 0) {
        tag = QStringLiteral("S%1").arg(season, 2, 10, QLatin1Char('0'));
        if (const int ep = query.episode.toInt(&ok); ok && ep > 0)
            tag += QStringLiteral("E%1").arg(ep, 2, 10, QLatin1Char('0'));
    }
    if (!tag.isEmpty())
        plain.text = plain.text.isEmpty() ? tag : plain.text + u' ' + tag;
    plain.season.clear();
    plain.episode.clear();
    plain.imdbId.clear();
    return plain;
}

QUrl buildIndexerSearchUrl(const IndexerConfig& config, const IndexerQuery& query,
                           const IndexerCaps* caps)
{
    QUrl url = config.apiUrl();
    if (!url.isValid())
        return {};

    const QString mode = query.mode.isEmpty() ? kModeSearch.toString() : query.mode;
    const QString capsMode = capsModeFor(mode);   // caps keys differ from t= values
    const QStringView modeView(capsMode);

    QUrlQuery out = baseQuery(url);
    out.removeAllQueryItems(QStringLiteral("t"));
    out.addQueryItem(QStringLiteral("t"), mode);

    if (!query.text.isEmpty())
        out.addQueryItem(QStringLiteral("q"), query.text);

    if (!query.categories.isEmpty()) {
        QStringList ids;
        ids.reserve(query.categories.size());
        for (const int id : query.categories)
            ids.append(QString::number(id));
        out.addQueryItem(QStringLiteral("cat"), ids.join(u','));
    }

    // extended=1 is what turns on the newznab:attr elements. Without it the feed
    // carries a title and a link and nothing else worth showing.
    out.addQueryItem(QStringLiteral("extended"), QStringLiteral("1"));

    // Asking for more than the indexer allows is not an error — it silently
    // truncates, and then the offsets we page with no longer line up.
    int limit = std::max(1, query.limit);
    if (caps && caps->limitMax > 0)
        limit = std::min(limit, caps->limitMax);
    out.addQueryItem(QStringLiteral("limit"), QString::number(limit));

    if (query.offset > 0)
        out.addQueryItem(QStringLiteral("offset"), QString::number(query.offset));

    // Capability gating. A parameter the mode does not advertise is dropped
    // rather than sent and hoped for: some indexers ignore an unknown parameter,
    // and some reject the whole request.
    const auto allow = [caps, modeView](QStringView param) {
        return !caps || caps->isEmpty() || caps->supportsParam(modeView, param);
    };

    if (!query.season.isEmpty() && allow(u"season"))
        out.addQueryItem(QStringLiteral("season"), query.season);
    if (!query.episode.isEmpty() && allow(u"ep"))
        out.addQueryItem(QStringLiteral("ep"), query.episode);
    if (!query.imdbId.isEmpty() && allow(u"imdbid"))
        out.addQueryItem(QStringLiteral("imdbid"), query.imdbId);

    applyApiKey(out, config);

    url.setQuery(out);
    return url;
}

QString redactApiKey(const QUrl& url)
{
    if (!url.isValid())
        return redactApiKey(url.toString());

    QUrl copy = url;
    bool touched = false;

    if (!copy.password().isEmpty()) {
        copy.setPassword({});
        touched = true;
    }

    const QUrlQuery query(copy.query(QUrl::FullyEncoded));
    auto items = query.queryItems(QUrl::FullyEncoded);
    for (auto& [k, v] : items) {
        if (isSecretParam(QUrl::fromPercentEncoding(k.toUtf8()))) {
            v = QString(kRedacted);
            touched = true;
        }
    }

    if (!touched)
        return url.toString();

    QUrlQuery redacted;
    redacted.setQueryItems(items);
    copy.setQuery(redacted);
    return copy.toString();
}

QString redactApiKey(const QString& text)
{
    // Qt's network error strings embed the request URL verbatim, so the key
    // arrives inside prose that no QUrl parse will reach.
    static const QRegularExpression re(
        QStringLiteral("([?&](?:apikey|api_key|r|token|passkey|rss_token|key|auth)=)[^&\\s\"'<>]*"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression authRe(
        QStringLiteral("(https?://[^/\\s:@]*):[^/\\s@]+@"),
        QRegularExpression::CaseInsensitiveOption);

    QString out = text;
    out.replace(re, QStringLiteral("\\1") + QString(kRedacted));
    out.replace(authRe, QStringLiteral("\\1@"));
    return out;
}

} // namespace eMule::indexer
