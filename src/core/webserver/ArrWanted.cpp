#include "pch.h"
/// @file ArrWanted.cpp
/// @brief Sonarr/Radarr Wanted list poller — implementation.

#include "webserver/ArrWanted.h"

#include "prefs/Preferences.h"
#include "webserver/ArrSearchBridge.h"
#include "utils/Log.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUrlQuery>

#include <algorithm>

namespace eMule {

ArrWanted* theArrWanted = nullptr;

namespace {

constexpr int kRequestTimeoutMs = 30 * 1000;

/// http://host:8989/ + api/v3/… ; a URL base path (http://host/sonarr) is kept
[[nodiscard]] QUrl apiUrl(const QString& base, const QString& path, const QUrlQuery& query)
{
    QString root = base.trimmed();
    if (!root.contains(QLatin1StringView("://")))
        root.prepend(QStringLiteral("http://"));
    while (root.endsWith(u'/'))
        root.chop(1);
    QUrl url(root + path);
    url.setQuery(query);
    return url;
}

} // namespace

ArrWanted::ArrWanted(ArrSearchBridge* bridge, QObject* parent)
    : QObject(parent)
    , m_bridge(bridge)
    // Sonarr/Radarr sit on the LAN: never through the P2P proxy
    , m_nam(nullptr, GuardedNetworkAccessManager::Route::OwnService)
{
    connect(&m_timer, &QTimer::timeout, this, &ArrWanted::poll);
    theArrWanted = this;
}

ArrWanted::~ArrWanted()
{
    if (theArrWanted == this)
        theArrWanted = nullptr;
}

void ArrWanted::applyPreferences()
{
    const int minutes = thePrefs.arrWantedPollMinutes();
    const bool anyInstance = std::ranges::any_of(thePrefs.arrInstances(),
                                                 [](const ArrInstance& a) { return a.enabled; });
    const bool on = thePrefs.arrApiEnabled() && minutes > 0 && anyInstance;
    m_bridge->setBackgroundEnabled(on);
    if (!on) {
        m_timer.stop();
        m_on = false;
        return;
    }
    const int interval = minutes * 60 * 1000;
    if (m_timer.interval() != interval || !m_timer.isActive())
        m_timer.start(interval);
    const QList<ArrInstance> instances = thePrefs.arrInstances();
    if (!m_on || instances != m_instances) {
        // first poll a little after start-up (servers and Kad come up first) or an edit
        QTimer::singleShot(m_on ? 2 * 1000 : 30 * 1000, this, &ArrWanted::poll);
        m_on = true;
    }
    m_instances = instances;
}

bool ArrWanted::pollNow()
{
    if (!m_on)
        return false;
    m_timer.start();   // the next one a full interval from here
    poll();
    return true;
}

QList<ArrWanted::Source> ArrWanted::sources() const
{
    QList<Source> out;
    for (const ArrInstance& inst : m_instances) {
        if (inst.enabled && !inst.url.isEmpty())
            out.append(m_sources.value(inst.name, {.name = inst.name, .radarr = inst.isRadarr()}));
    }
    return out;
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void ArrWanted::poll()
{
    if (!m_on || m_pending > 0)
        return;
    m_round.clear();
    for (const ArrInstance& inst : thePrefs.arrInstances()) {
        if (!inst.enabled || inst.url.isEmpty())
            continue;
        m_sources[inst.name] = {.name = inst.name, .radarr = inst.isRadarr(),
                                .lastPolled = QDateTime::currentDateTimeUtc()};
        ask(inst, 1);
    }
}

void ArrWanted::ask(const ArrInstance& inst, int page)
{
    QUrlQuery q;
    QString path;
    if (inst.isRadarr()) {
        // /movie: every Radarr v3+, unpaged; filtered to monitored, missing, available
        path = QStringLiteral("/api/v3/movie");
    } else {
        path = QStringLiteral("/api/v3/wanted/missing");
        q.addQueryItem(QStringLiteral("page"), QString::number(page));
        q.addQueryItem(QStringLiteral("pageSize"), QString::number(kPageSize));
        q.addQueryItem(QStringLiteral("sortKey"), QStringLiteral("airDateUtc"));
        q.addQueryItem(QStringLiteral("sortDirection"), QStringLiteral("descending"));
        q.addQueryItem(QStringLiteral("includeSeries"), QStringLiteral("true"));
        q.addQueryItem(QStringLiteral("monitored"), QStringLiteral("true"));
    }
    QNetworkRequest req(apiUrl(inst.url, path, q));
    req.setRawHeader("X-Api-Key", inst.apiKey.toUtf8());
    req.setRawHeader("Accept", "application/json");
    req.setTransferTimeout(kRequestTimeoutMs);
    QNetworkReply* reply = m_nam.get(req);
    ++m_pending;
    connect(reply, &QNetworkReply::finished, this, [this, reply, inst, page] {
        reply->deleteLater();
        --m_pending;
        Source& source = m_sources[inst.name];
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (reply->error() != QNetworkReply::NoError || status != 200) {
            source.error = status == 401 ? QStringLiteral("wrong API key") : reply->errorString();
            logWarning(QStringLiteral("Arr: %1 Wanted list failed: %2").arg(inst.name, source.error));
        } else {
            const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
            if (inst.isRadarr()) {
                const auto movies = arr::parseRadarrMovies(doc, inst.name, kItemsPerInstance);
                source.wanted = int(movies.size());
                arr::mergeWanted(m_round, movies);
            } else {
                arr::mergeWanted(m_round, arr::parseSonarrMissing(doc, inst.name));
                const int total = doc.object().value(QLatin1StringView("totalRecords")).toInt();
                source.wanted = total;
                if (page * kPageSize < std::min(total, kItemsPerInstance)
                    && !doc.object().value(QLatin1StringView("records")).toArray().isEmpty())
                    ask(inst, page + 1);
            }
        }
        if (m_pending == 0)
            finishRound();
    });
}

void ArrWanted::finishRound()
{
    // an instance that did not answer keeps its titles
    QList<arr::WantedTerm> kept;
    for (const arr::WantedTerm& t : std::as_const(m_last)) {
        const auto it = m_sources.constFind(t.source);
        if (it != m_sources.cend() && !it->error.isEmpty())
            kept.append(t);
    }
    arr::mergeWanted(m_round, kept);
    m_last = m_round;
    logDebug(QStringLiteral("Arr: %1 wanted titles from the Arr instances").arg(m_round.size()));
    if (m_on)
        m_bridge->setWanted(m_round);
}

} // namespace eMule
