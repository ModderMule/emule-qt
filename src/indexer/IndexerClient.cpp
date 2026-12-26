#include "IndexerClient.h"
#include "net/GuardedNetworkAccessManager.h"

#include "app/AppContext.h"
#include "net/HttpDefaults.h"
#include "net/HttpFileDownload.h"
#include "stats/Statistics.h"
#include "utils/Log.h"

#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>

#include <memory>

namespace eMule::indexer {

namespace {

/// Statistics: load we put on the indexers. A no-op without a daemon.
void countIndexer(uint64 IndexerCounters::* field)
{
    if (theApp.statistics)
        ++(theApp.statistics->indexerSession().*field);
}

[[nodiscard]] bool isHttpScheme(const QUrl& url)
{
    return url.isValid()
        && (url.scheme().compare(QLatin1String("http"), Qt::CaseInsensitive) == 0
            || url.scheme().compare(QLatin1String("https"), Qt::CaseInsensitive) == 0);
}

[[nodiscard]] bool isSchemeDowngrade(const QUrl& from, const QUrl& to)
{
    return from.scheme().compare(QLatin1String("https"), Qt::CaseInsensitive) == 0
        && to.scheme().compare(QLatin1String("http"), Qt::CaseInsensitive) == 0;
}

struct BoundedBuffer {
    QByteArray data;
    bool tooLarge = false;
    bool unsafeRedirect = false;
};

void attachGuards(QNetworkReply* reply, const QUrl& initialUrl,
                  const std::shared_ptr<BoundedBuffer>& buf)
{
    QObject::connect(reply, &QNetworkReply::redirected, reply,
                     [reply, initialUrl, buf](const QUrl& target) {
        if (!isHttpScheme(target) || isSchemeDowngrade(initialUrl, target)) {
            buf->unsafeRedirect = true;
            reply->abort();
        }
    });
    QObject::connect(reply, &QNetworkReply::readyRead, reply, [reply, buf]() {
        if (buf->tooLarge || buf->unsafeRedirect)
            return;
        const qint64 remaining = IndexerClient::kMaxResponseBytes - buf->data.size();
        const QByteArray chunk = reply->read(remaining + 1);
        if (buf->data.size() + chunk.size() > IndexerClient::kMaxResponseBytes) {
            buf->tooLarge = true;
            buf->data.clear();
            reply->abort();
            return;
        }
        buf->data.append(chunk);
    });
}

} // namespace

/// A row's id is `slug + '/' + guid`, so a feed with no account behind it still
/// needs one. Mirrors IndexerConfig::slug() rather than calling it, because the
/// input here is a display name and not a configured account.
QString slugForSource(const QString& name)
{
    QString out;
    out.reserve(name.size());
    for (const QChar ch : name.trimmed().toLower()) {
        if (ch.isLetterOrNumber())
            out.append(ch);
        else if (!out.endsWith(u'_'))
            out.append(u'_');
    }
    while (out.endsWith(u'_'))
        out.chop(1);
    return out.isEmpty() ? QStringLiteral("indexer") : out;
}

IndexerClient::IndexerClient(QObject* parent)
    : QObject(parent)
    , m_nam(new GuardedNetworkAccessManager(this))
    , m_flags(new PasswordFlagStore({}, this))
{
}

IndexerClient::~IndexerClient()
{
    abortAll();
}

void IndexerClient::setPasswordFlagStore(PasswordFlagStore* store)
{
    if (store)
        m_flags = store;
}

void IndexerClient::abortAll()
{
    // Copy first: abort() runs the finished handler synchronously for a reply
    // that has already errored, and that handler erases from m_pending.
    const auto pending = m_pending;
    m_pending.clear();
    for (QNetworkReply* reply : pending)
        reply->abort();
}

void IndexerClient::finish(QNetworkReply* reply, const QUrl& requestUrl,
                           QByteArray body, bool tooLarge,
                           const std::function<void(bool, const QByteArray&,
                                                    const QString&)>& done)
{
    // Gone from the set means abortAll() took it out before aborting: we
    // cancelled it, so it is neither a request the indexer served nor an error.
    const bool counted = m_pending.remove(reply);
    reply->deleteLater();

    if (!tooLarge) {
        const qint64 remaining = kMaxResponseBytes - body.size();
        const QByteArray rest = reply->read(remaining + 1);
        if (body.size() + rest.size() > kMaxResponseBytes) {
            tooLarge = true;
            body.clear();
        } else {
            body.append(rest);
        }
    }

    if (counted) {
        countIndexer(&IndexerCounters::apiRequests);
        if (tooLarge || reply->error() != QNetworkReply::NoError)
            countIndexer(&IndexerCounters::apiErrors);
    }

    if (tooLarge) {
        done(false, {},
             QStringLiteral("the indexer returned more than %1 MB")
                 .arg(kMaxResponseBytes / (1024 * 1024)));
        return;
    }

    if (reply->error() != QNetworkReply::NoError) {
        // Keep the body: an indexer commonly answers 4xx *and* explains itself
        // in an <error> document, and the explanation is the useful half.
        // redactApiKey on the error string is not optional — Qt embeds the
        // request URL in it, key and all.
        const QString transport = redactApiKey(reply->errorString());
        if (!body.isEmpty()) {
            done(false, body, transport);
            return;
        }
        logDebug([&]() -> QString { return QStringLiteral("Indexer request failed: %1 (%2)")
                       .arg(redactApiKey(requestUrl), transport); });
        done(false, {}, transport);
        return;
    }

    done(true, body, {});
}

void IndexerClient::probeCaps(const IndexerConfig& config, CapsCallback done)
{
    const QUrl url = buildIndexerCapsUrl(config);
    if (!isHttpScheme(url)) {
        done(false, {}, tr("\"%1\" is not a usable URL.").arg(config.url));
        return;
    }

    QNetworkRequest request = Http::makeRequest(url);
    request.setTransferTimeout(GuardedNetworkAccessManager::timeoutFor(url, config.timeoutMs));
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);

    QNetworkReply* reply = m_nam->get(request);
    m_pending.insert(reply);
    auto buf = std::make_shared<BoundedBuffer>();
    attachGuards(reply, url, buf);

    connect(reply, &QNetworkReply::finished, this,
            [this, reply, url, buf, done = std::move(done)]() {
        if (buf->unsafeRedirect) {
            if (m_pending.remove(reply)) {
                countIndexer(&IndexerCounters::apiRequests);
                countIndexer(&IndexerCounters::apiErrors);
            }
            reply->deleteLater();
            done(false, {}, tr("Refused unsafe redirect."));
            return;
        }
        finish(reply, url, std::move(buf->data), buf->tooLarge,
               [&done](bool ok, const QByteArray& body, const QString& error) {
            if (!ok && body.isEmpty()) {
                done(false, {}, error);
                return;
            }

            QString parseError;
            const IndexerCaps caps = parseIndexerCaps(body, parseError);
            if (!parseError.isEmpty()) {
                // An error document sent as 200. A 4xx one was counted in finish().
                if (ok)
                    countIndexer(&IndexerCounters::apiErrors);
                // The indexer's own words beat the transport's every time:
                // "Incorrect user credentials" tells a user which field to fix,
                // "Unauthorized" does not.
                done(false, {}, parseError);
                return;
            }
            done(true, caps, {});
        });
    });
}

void IndexerClient::search(const IndexerConfig& config, const IndexerQuery& query,
                           const IndexerCaps* caps, SearchCallback done)
{
    const QUrl url = buildIndexerSearchUrl(config, query, caps);
    if (!isHttpScheme(url)) {
        done(false, {}, tr("\"%1\" is not a usable URL.").arg(config.url));
        return;
    }
    searchUrl(url, config.timeoutMs, config.displayName(), std::move(done));
}

void IndexerClient::searchUrl(const QUrl& url, int timeoutMs, const QString& sourceName,
                              SearchCallback done, bool fileLinks)
{
    if (!isHttpScheme(url)) {
        done(false, {}, tr("That is not a usable URL."));
        return;
    }

    QNetworkRequest request = Http::makeRequest(url);
    request.setTransferTimeout(GuardedNetworkAccessManager::timeoutFor(url, timeoutMs));
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);

    QNetworkReply* reply = m_nam->get(request);
    m_pending.insert(reply);
    auto buf = std::make_shared<BoundedBuffer>();
    attachGuards(reply, url, buf);

    const QString name = sourceName;
    const QString slug = slugForSource(sourceName);

    connect(reply, &QNetworkReply::finished, this,
            [this, reply, url, buf, name, slug, fileLinks, done = std::move(done)]() {
        if (buf->unsafeRedirect) {
            if (m_pending.remove(reply)) {
                countIndexer(&IndexerCounters::apiRequests);
                countIndexer(&IndexerCounters::apiErrors);
            }
            reply->deleteLater();
            done(false, {}, tr("Refused unsafe redirect."));
            return;
        }
        finish(reply, url, std::move(buf->data), buf->tooLarge,
               [&](bool ok, const QByteArray& body, const QString& error) {
            if (!ok && body.isEmpty()) {
                done(false, {}, error);
                return;
            }

            IndexerSearchPage page = parseIndexerSearch(body, name, slug, fileLinks);
            if (!page.error.isEmpty()) {
                // An error document sent as 200. A 4xx one was counted in finish().
                if (ok)
                    countIndexer(&IndexerCounters::apiErrors);
                done(false, page, page.error);
                return;
            }
            if (m_flags)
                m_flags->apply(slug, page);
            done(true, page, {});
        });
    });
}

namespace {

/// downloadUrl -> X-DNZB-Failure, oldest dropped first
struct FailureUrls {
    QHash<QString, QUrl> byUrl;
    QStringList order;
};

FailureUrls& failureUrls()
{
    static FailureUrls f;
    return f;
}

void rememberFailureUrl(const QUrl& downloadUrl, const QUrl& failure)
{
    constexpr qsizetype kMax = 500;
    FailureUrls& f = failureUrls();
    const QString key = downloadUrl.toString(QUrl::FullyEncoded);
    if (!f.byUrl.contains(key))
        f.order.append(key);
    f.byUrl.insert(key, failure);
    while (f.order.size() > kMax)
        f.byUrl.remove(f.order.takeFirst());
}

} // namespace

QUrl IndexerClient::failureUrlFor(const QUrl& downloadUrl)
{
    return failureUrls().byUrl.value(downloadUrl.toString(QUrl::FullyEncoded));
}

void IndexerClient::fetch(const IndexerConfig& config, const QUrl& url, FetchCallback done)
{
    fetchUrl(url, config.timeoutMs, std::move(done));
}

// Accepted (user decision 2026-12-22): links, redirects and X-DNZB-Failure of a public indexer
// or feed may name a LAN address, which goes around the proxy. Local Jackett/Prowlarr need it.
void IndexerClient::fetchUrl(const QUrl& url, int timeoutMs, FetchCallback done)
{
    if (!isHttpScheme(url)) {
        done(false, {}, tr("The result carries no usable download URL."));
        return;
    }

    // The one place HttpFileDownload is the right tool: a single shot with a
    // size cap and transparent unwrapping of a gzipped .nzb.
    HttpFileDownload::Options opts;
    opts.timeoutMs = GuardedNetworkAccessManager::timeoutFor(url, timeoutMs);
    opts.maxBytes = kMaxResponseBytes;

    HttpFileDownload::fetch(this, url, opts,
                            [url, done = std::move(done)](const HttpFileDownload::Result& r) {
        countIndexer(&IndexerCounters::nzbFetches);
        if (const QByteArray failure = r.headers.value("x-dnzb-failure"); r.ok && !failure.isEmpty()) {
            const QUrl resolved = url.resolved(QUrl(QString::fromUtf8(failure.trimmed())));
            if (isHttpScheme(resolved) && !isSchemeDowngrade(url, resolved))
                rememberFailureUrl(url, resolved);
        }
        // Jackett's /dl answers 302 -> magnet: when the tracker has no .torrent
        if (!r.ok && r.refusedRedirect.scheme().compare(QLatin1StringView("magnet"), Qt::CaseInsensitive) == 0) {
            done(true, r.refusedRedirect.toString(QUrl::FullyEncoded).toUtf8(), {});
            return;
        }
        if (!r.ok)
            countIndexer(&IndexerCounters::nzbFetchErrors);
        done(r.ok, r.data, redactApiKey(r.error));
    });
}

} // namespace eMule::indexer
