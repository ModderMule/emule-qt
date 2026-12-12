#include "pch.h"
/// @file GeoIpUpdater.cpp
/// @brief Scheduled GeoLite2-Country / DB-IP Country Lite download.

#include "geo/GeoIpUpdater.h"
#include "geo/IP2Country.h"
#include "app/AppConfig.h"
#include "prefs/Preferences.h"
#include "utils/Log.h"

#include <QPointer>
#include <QThreadPool>
#include <QCoreApplication>
#include <QLocale>
#include <QTimeZone>

#include <filesystem>
#include <system_error>
#include <utility>

namespace eMule {

namespace {

constexpr auto kDownloadUrl =
    "https://download.maxmind.com/geoip/databases/GeoLite2-Country/download?suffix=tar.gz";
constexpr auto kDbIpUrlTemplate = "https://download.db-ip.com/free/dbip-country-lite-%1.mmdb.gz";
constexpr qint64 kRefreshSecs = 7 * 24 * 60 * 60;
constexpr int kTimeoutMs = 120000;
/// Key of the DB-IP validators in Preferences::downloadValidators()
constexpr auto kDbIpValidatorKey = "geoip-dbip";

[[nodiscard]] QByteArray httpDate(const QDateTime& dt)
{
    return QLocale::c()
        .toString(dt.toUTC(), QStringLiteral("ddd, dd MMM yyyy hh:mm:ss 'GMT'"))
        .toLatin1();
}

[[nodiscard]] GeoIpSource selectedSource()
{
    return thePrefs.geoIpSource() == static_cast<int>(GeoIpSource::DbIp) ? GeoIpSource::DbIp
                                                                          : GeoIpSource::MaxMind;
}

[[nodiscard]] QString sourceName(GeoIpSource source)
{
    return source == GeoIpSource::DbIp ? QStringLiteral("DB-IP Country Lite")
                                       : QStringLiteral("GeoLite2-Country");
}

[[nodiscard]] bool haveCredentials()
{
    return !thePrefs.geoIpAccountId().trimmed().isEmpty()
           && !thePrefs.geoIpLicenseKey().trimmed().isEmpty();
}

} // namespace

GeoIpUpdater::GeoIpUpdater(IP2Country* ip2Country, const QString& configDir, QObject* parent)
    : ScheduledUpdater(parent)
    , m_ip2Country(ip2Country)
    , m_configDir(configDir)
    , m_url(QString::fromLatin1(kDownloadUrl))
    , m_dbIpUrlTemplate(QString::fromLatin1(kDbIpUrlTemplate))
{
}

QString GeoIpUpdater::databasePath() const
{
    return databasePathFor(selectedSource());
}

QString GeoIpUpdater::databasePathFor(GeoIpSource source) const
{
    return QDir(m_configDir).filePath(QString::fromLatin1(
        source == GeoIpSource::DbIp ? kDbIpDatabaseFilename : kGeoIpDatabaseFilename));
}

void GeoIpUpdater::reloadForSource()
{
    clearBackoff();
    openNewest();
}

void GeoIpUpdater::start()
{
    adoptBundledDatabase();
    openNewest();
    ScheduledUpdater::start();
}

void GeoIpUpdater::updateNow(Callback done)
{
    if (done)
        m_waiting.push_back(std::move(done));
    if (isRunning())
        return;   // joins the running download

    m_activeSource = selectedSource();
    if (m_activeSource == GeoIpSource::DbIp) {
        logDebug(QStringLiteral("IP2Country: checking for a DB-IP Country Lite update"));
        m_dbIpMonthsBack = 0;
        startRequest(dbIpUrl(0));
        return;
    }

    if (!haveCredentials()) {
        finish(false, QStringLiteral("no MaxMind account ID / license key configured"));
        return;
    }
    logDebug(QStringLiteral("IP2Country: checking for a GeoLite2-Country update"));
    startRequest(m_url);
}

void GeoIpUpdater::checkSchedule()
{
    if (isRunning() || !thePrefs.geoIpAutoUpdate())
        return;
    if (selectedSource() == GeoIpSource::MaxMind && !haveCredentials())
        return;
    if (backingOff())
        return;

    const QDateTime now = QDateTime::currentDateTimeUtc();

    // The other source's file doesn't count, even while it is the newer one in use
    const bool haveDb = m_ip2Country->isLoaded() && QFileInfo::exists(databasePath());
    const qint64 lastCheck = thePrefs.geoIpLastCheck();
    if (haveDb && lastCheck > 0 && now.toSecsSinceEpoch() - lastCheck < kRefreshSecs)
        return;

    updateNow();
}

bool GeoIpUpdater::adoptBundledDatabase()
{
    if (!m_bundleDir) {
        m_bundleDir = QString();
        for (const QString& c : AppConfig::bundleCandidates(QCoreApplication::applicationDirPath()))
            if (QDir(c).exists()) {
                m_bundleDir = c;
                break;
            }
    }
    if (m_bundleDir->isEmpty())
        return false;

    const QString bundled = QDir(*m_bundleDir).filePath(QString::fromLatin1(kGeoIpDatabaseFilename));
    const QString target = databasePathFor(GeoIpSource::MaxMind);   // only GeoLite2 is bundled
    const QFileInfo bundledInfo(bundled);
    // Windows portable mode: the bundle is the config dir
    if (!bundledInfo.exists() || bundledInfo.canonicalFilePath() == QFileInfo(target).canonicalFilePath())
        return false;

    const QDateTime bundledBuilt = IP2Country::buildDateOf(bundled);
    if (!bundledBuilt.isValid()) {
        logWarning(QStringLiteral("IP2Country: bundled %1 is invalid, ignored").arg(bundled));
        return false;
    }
    // Newest build wins: never roll back a database the updater downloaded
    if (const QDateTime liveBuilt = IP2Country::buildDateOf(target);
        liveBuilt.isValid() && liveBuilt >= bundledBuilt)
        return false;

    QFile in(bundled);
    if (!in.open(QIODevice::ReadOnly)) {
        logWarning(QStringLiteral("IP2Country: cannot read %1").arg(bundled));
        return false;
    }
    QString error;
    m_activeSource = GeoIpSource::MaxMind;
    if (!installDatabase(in.readAll(), error)) {
        logWarning(QStringLiteral("IP2Country: cannot adopt the bundled database: %1").arg(error));
        return false;
    }
    logInfo(QStringLiteral("IP2Country: updated GeoLite2-Country from the bundle (built %1)")
                .arg(bundledBuilt.toString(Qt::ISODate)));
    emit databaseChanged();
    return true;
}

void GeoIpUpdater::startRequest(const QUrl& url)
{
    HttpFileDownload::Options opts;
    opts.timeoutMs = kTimeoutMs;
    opts.redactUrls = true;   // presigned storage URLs carry a signature
    opts.preferredNames = {QString::fromLatin1(
        m_activeSource == GeoIpSource::DbIp ? kDbIpDatabaseFilename : kGeoIpDatabaseFilename)};

    // Credentials stay with MaxMind: the file itself comes from a presigned storage
    // URL that refuses any Authorization header (HTTP 400), so it and the
    // conditional header stay on the first host. DB-IP keeps the condition on every hop.
    const bool maxMind = m_activeSource == GeoIpSource::MaxMind;
    if (maxMind) {
        const QString credentials = thePrefs.geoIpAccountId().trimmed() + u':'
                                    + thePrefs.geoIpLicenseKey().trimmed();
        opts.sameHostHeaders.append({"Authorization", "Basic " + credentials.toUtf8().toBase64()});
    }
    // Only skip the download while the file we would replace is valid on disk (it
    // may not be the loaded one: the other source's newer build wins).
    // DB-IP stamps Last-Modified hours after build_epoch, so the build date alone
    // never matched (weekly re-download): reuse the server's own validators.
    const QString target = databasePathFor(m_activeSource);
    if (const QDateTime built = IP2Country::buildDateOf(target); built.isValid()) {
        if (!maxMind)
            opts.validators = thePrefs.downloadValidators(QString::fromLatin1(kDbIpValidatorKey),
                                                          url.toString());
        if (opts.validators.isEmpty())
            (maxMind ? opts.sameHostHeaders : opts.headers)
                .append({"If-Modified-Since", httpDate(built)});
    }
    m_requestUrl = url;

    m_job = HttpFileDownload::fetch(this, url, opts,
        [this](const HttpFileDownload::Result& r) { onDownloaded(r); });
}

void GeoIpUpdater::onDownloaded(const HttpFileDownload::Result& r)
{
    if (r.notModified) {
        thePrefs.setGeoIpLastCheck(QDateTime::currentSecsSinceEpoch());
        finish(true, QStringLiteral("%1 is up to date").arg(sourceName(m_activeSource)), true);
        return;
    }
    // This month's DB-IP file appears a few days in; take last month's meanwhile
    if (r.httpStatus == 404 && m_activeSource == GeoIpSource::DbIp && m_dbIpMonthsBack == 0) {
        m_dbIpMonthsBack = 1;
        startRequest(dbIpUrl(1));
        return;
    }
    if (m_activeSource == GeoIpSource::MaxMind && (r.httpStatus == 401 || r.httpStatus == 403)) {
        finish(false, QStringLiteral("MaxMind rejected the account ID / license key (HTTP %1)")
                          .arg(r.httpStatus));
        return;
    }
    if (!r.ok) {
        finish(false, QStringLiteral("download failed: %1").arg(r.error));
        return;
    }

    // Several MB written and checked on a worker; m_staging keeps isRunning() true meanwhile
    const QString target = databasePathFor(m_activeSource);
    m_staging = true;
    QThreadPool::globalInstance()->start([self = QPointer<GeoIpUpdater>(this), r, target] {
        QString error;
        const bool staged = stageDatabase(target, r.data, error);
        QCoreApplication* const app = QCoreApplication::instance();
        if (!app)
            return;
        QMetaObject::invokeMethod(app, [self, r, target, staged, error] {
            if (self)
                self->onStaged(r, target, staged, error);
        }, Qt::QueuedConnection);
    });
}

void GeoIpUpdater::onStaged(const HttpFileDownload::Result& r, const QString& target, bool staged, QString error)
{
    m_staging = false;
    const QDateTime previousBuilt = IP2Country::buildDateOf(target);
    if (!staged || !swapIn(target, error)) {
        finish(false, error);
        return;
    }

    thePrefs.setGeoIpLastCheck(QDateTime::currentSecsSinceEpoch());
    if (m_activeSource == GeoIpSource::DbIp)
        thePrefs.setDownloadValidators(QString::fromLatin1(kDbIpValidatorKey),
                                       m_requestUrl.toString(), r.validators);
    const QDateTime built = IP2Country::buildDateOf(target);
    // An older download (or a source switched meanwhile) yields to the newer file
    openNewest();
    // Server ignored the condition: same build, nothing changed
    if (previousBuilt.isValid() && built == previousBuilt) {
        finish(true, QStringLiteral("%1 is up to date").arg(sourceName(m_activeSource)), true);
        return;
    }
    if (m_ip2Country->path() != target)
        logInfo(QStringLiteral("IP2Country: keeping %1, its build is newer than the download")
                    .arg(m_ip2Country->path()));
    emit databaseChanged();
    finish(true, QStringLiteral("%1 updated (built %2)")
                     .arg(sourceName(m_activeSource), built.toString(Qt::ISODate)));
}

bool GeoIpUpdater::installDatabase(const QByteArray& mmdb, QString& error)
{
    const QString target = databasePathFor(m_activeSource);
    return stageDatabase(target, mmdb, error) && swapIn(target, error);
}

bool GeoIpUpdater::stageDatabase(const QString& target, const QByteArray& mmdb, QString& error)
{
    const QString staging = target + QStringLiteral(".new");

    QFile out(staging);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)
        || out.write(mmdb) != mmdb.size() || !out.flush()) {
        error = QStringLiteral("cannot write %1: %2").arg(staging, out.errorString());
        out.close();
        QFile::remove(staging);
        return false;
    }
    out.close();

    if (!IP2Country::isValidDatabase(staging, &error)) {
        error = QStringLiteral("downloaded database is invalid: %1").arg(error);
        QFile::remove(staging);
        return false;
    }

    return true;
}

bool GeoIpUpdater::swapIn(const QString& target, QString& error)
{
    const QString staging = target + QStringLiteral(".new");
    // Windows can't replace a mapped file, so let go of it first
    const QString previous = m_ip2Country->path();
    m_ip2Country->close();
    std::error_code ec;
    std::filesystem::rename(staging.toStdU16String(), target.toStdU16String(), ec);
    if (ec) {
        error = QStringLiteral("cannot replace %1: %2")
                    .arg(target, QString::fromStdString(ec.message()));
        QFile::remove(staging);
        if (!previous.isEmpty())
            m_ip2Country->open(previous);
        return false;
    }
    return m_ip2Country->open(target, &error);
}

void GeoIpUpdater::finish(bool ok, const QString& message, bool routine)
{
    noteOutcome(ok);
    if (ok && routine)
        logDebug(QStringLiteral("IP2Country: %1").arg(message));
    else if (ok)
        logInfo(QStringLiteral("IP2Country: %1").arg(message));
    else
        logWarning(QStringLiteral("IP2Country: update failed: %1").arg(message));

    auto waiting = std::exchange(m_waiting, {});
    for (auto& cb : waiting)
        cb(ok, message);
    emit updateFinished(ok, message);
}

bool GeoIpUpdater::openDatabase(const QString& path)
{
    QString error;
    if (!m_ip2Country->open(path, &error)) {
        logWarning(QStringLiteral("IP2Country: cannot open %1: %2").arg(path, error));
        return false;
    }
    logInfo(QStringLiteral("IP2Country: loaded %1 (built %2)")
                .arg(path, m_ip2Country->buildDate().toString(Qt::ISODate)));
    return true;
}

void GeoIpUpdater::openNewest()
{
    // Newest build wins across both sources (#299); the selected one takes a tie
    const GeoIpSource selected = selectedSource();
    const GeoIpSource other = selected == GeoIpSource::DbIp ? GeoIpSource::MaxMind
                                                            : GeoIpSource::DbIp;
    QString best;
    QDateTime bestBuilt;
    for (const GeoIpSource source : {selected, other}) {
        const QString path = databasePathFor(source);
        const QDateTime built = m_ip2Country->path() == path ? m_ip2Country->buildDate()
                                                             : IP2Country::buildDateOf(path);
        if (built.isValid() && (!bestBuilt.isValid() || built > bestBuilt)) {
            best = path;
            bestBuilt = built;
        }
    }
    if (best.isEmpty() || (m_ip2Country->isLoaded() && m_ip2Country->path() == best))
        return;
    openDatabase(best);
}

QUrl GeoIpUpdater::dbIpUrl(int monthsBack) const
{
    const QDate month = QDateTime::currentDateTimeUtc().date().addMonths(-monthsBack);
    return QUrl(m_dbIpUrlTemplate.arg(month.toString(QStringLiteral("yyyy-MM"))));
}

} // namespace eMule
