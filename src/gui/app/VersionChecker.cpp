#include "pch.h"
/// @file VersionChecker.cpp
/// @brief HTTP-based version checker implementation.

#include "app/VersionChecker.h"
#include "net/GuardedNetworkAccessManager.h"
#include "net/HttpDefaults.h"   // src/core/net
#include "prefs/Preferences.h"
#include "utils/Log.h"

#include <QCborMap>
#include <QCoreApplication>
#include <QDateTime>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimer>
#include <QUrl>
#include <QVersionNumber>

#include <algorithm>
#include <map>
#include <vector>

namespace eMule {

namespace {

/// How often the periodic timer wakes up to ask whether a check is due. The interval
/// itself is 1-14 days, so hourly is plenty; the comparison is against wall-clock
/// seconds, so a suspended machine simply finds the check overdue when it wakes.
constexpr int kPeriodicTickMs = 60 * 60 * 1000;

} // namespace

// ---------------------------------------------------------------------------

VersionChecker::VersionChecker(QObject* parent)
    : QObject(parent)
    , m_nam(new GuardedNetworkAccessManager(this))
{
    connect(m_nam, &QNetworkAccessManager::finished,
            this, &VersionChecker::onReplyFinished);
}

QString VersionChecker::newerPeerVersion(const QCborArray& contacts, const QString& current)
{
    const QVersionNumber own = QVersionNumber::fromString(current);
    if (own.isNull())
        return {};
    // highest per address: many nodes on one host count once
    std::map<QString, QVersionNumber> byHost;
    for (const auto& v : contacts) {
        const QCborMap row = v.toMap();
        const QVersionNumber version = QVersionNumber::fromString(
            VersionManifest::versionOfAgent(row.value(QStringLiteral("agent")).toString()));
        if (version <= own)
            continue;
        QVersionNumber& seen = byHost[row.value(QStringLiteral("ip")).toString()];
        seen = std::max(seen, version);
    }
    if (byHost.size() < std::size_t(kPeerNoticeNodes))
        return {};
    std::vector<QVersionNumber> versions;
    for (const auto& [host, version] : byHost)
        versions.push_back(version);
    std::sort(versions.rbegin(), versions.rend());
    return versions[kPeerNoticeNodes - 1].toString();
}

bool VersionChecker::isPeerNoticeDue(const QDate& built, int64_t lastCheck, int64_t lastNotice, int64_t now)
{
    constexpr int64_t kWait = int64_t(kPeerNoticeDays) * 86400;
    if (!built.isValid() || now - built.startOfDay().toSecsSinceEpoch() < kWait)
        return false;
    // a stamp in the future (clock moved back) does not count
    return std::ranges::all_of(std::initializer_list<int64_t>{lastCheck, lastNotice},
                               [now](int64_t t) { return t > now || now - t >= kWait; });
}

void VersionChecker::checkNow()
{
    start(Mode::Manual);
}

void VersionChecker::fetchManifest()
{
    start(Mode::Quiet);
}

void VersionChecker::checkIfDue()
{
    // Off = no request at all, not even for a required update
    if (!thePrefs.versionCheckEnabled())
        return;

    const int64_t now = QDateTime::currentSecsSinceEpoch();
    const int64_t intervalSecs = static_cast<int64_t>(thePrefs.versionCheckDays()) * 86400;

    // m_lastCheck > now means the clock moved backwards (or the file was edited);
    // treat that as due rather than never checking again.
    if (m_lastCheck > 0 && m_lastCheck <= now && (now - m_lastCheck) < intervalSecs)
        return;

    start(Mode::Auto);
}

void VersionChecker::startPeriodicChecks()
{
    if (m_periodicTimer)
        return;   // already running — this is called again on every IPC reconnect

    m_periodicTimer = new QTimer(this);
    m_periodicTimer->setInterval(kPeriodicTickMs);
    connect(m_periodicTimer, &QTimer::timeout, this, &VersionChecker::checkIfDue);
    m_periodicTimer->start();

    checkIfDue();
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void VersionChecker::start(Mode mode)
{
    if (m_inFlight)
        return;   // an hourly tick must not stack requests behind a slow reply

    QNetworkRequest req = eMule::Http::makeRequest(QUrl(manifestUrl()));

    QNetworkReply* reply = m_nam->get(req);
    // Per-reply, not a member: a menu check firing while an hourly one is in flight
    // would otherwise relabel it and pop a dialog nobody asked for.
    reply->setProperty("emuleManualCheck", mode == Mode::Manual);
    reply->setProperty("emuleQuietFetch", mode == Mode::Quiet);
    m_inFlight = true;
}

void VersionChecker::onReplyFinished(QNetworkReply* reply)
{
    reply->deleteLater();
    m_inFlight = false;

    const bool manual = reply->property("emuleManualCheck").toBool();
    const bool quiet = reply->property("emuleQuietFetch").toBool();

    if (reply->error() != QNetworkReply::NoError) {
        logWarning(QStringLiteral("Version check failed: %1").arg(reply->errorString()));
        emit manifestFetchFailed(reply->errorString());
        if (!quiet)
            emit checkFailed(reply->errorString(), manual);
        return;
    }

    const Manifest info = parse(reply->readAll());
    if (!info.isValid()) {
        logWarning(QStringLiteral("Version check: %1").arg(info.error));
        emit manifestFetchFailed(info.error);
        if (!quiet)
            emit checkFailed(info.error, manual);
        return;
    }

    m_lastManifest = info;
    m_hasManifest = true;
    emit manifestReceived(info);
    // skin list only: no dialogs, the version interval stays as it is
    if (quiet)
        return;

    // Only a usable manifest resets the interval. A network failure deliberately does
    // not, so an offline session retries on the next tick.
    m_lastCheck = QDateTime::currentSecsSinceEpoch();
    emit checkCompleted(m_lastCheck);

    const QString current = QCoreApplication::applicationVersion();
    if (info.isBelowMinimum(current)) {
        logWarning(QStringLiteral("eMule Qt %1 is below the minimum version %2, update required (latest: %3)")
                       .arg(current, info.minVersion, info.latest));
        emit newVersionAvailable(info, manual);
    } else if (isNewer(info.latest, current)) {
        logInfo(QStringLiteral("New version available: %1 (current: %2)")
                    .arg(info.latest, current));
        emit newVersionAvailable(info, manual);
    } else {
        if (manual)
            logInfo(QStringLiteral("eMule Qt is up to date (v%1)").arg(current));
        emit upToDate(current, manual);
    }
}

} // namespace eMule
