#pragma once

/// @file GeoIpUpdater.h
/// @brief Downloads the country database from the selected GeoIpSource.
///
/// MFC/MorphXT fetched GeoIPCountryCSV.zip from a public URL; MaxMind retired that,
/// and GeoLite2 needs an account ID + license key sent as HTTP Basic auth. The
/// license key must never reach a log line, so nothing here prints the request.
///
/// DB-IP Country Lite (#100: MaxMind blocks CN) needs no account: a monthly
/// dbip-country-lite-YYYY-MM.mmdb.gz; the current month falls back to the previous
/// one while it isn't published yet. Each source has its own file; the one with
/// the newest build is loaded (the selected source wins a tie), so a stale file
/// of the selected source never hides a newer download or bundle of the other.
///
/// Releases also ship a copy in config/; start() adopts it when its build is newer
/// than the live one, so neither a release nor a download ever rolls the other back.
///
/// Schedule: an hourly tick checks when the database is missing or the last
/// successful check is a week old. The check is conditional (DB-IP: the server's
/// ETag/Last-Modified; GeoLite2: the build date), so an unchanged file isn't
/// fetched. A failure blocks automatic retries for 6 h — GeoLite2 caps downloads
/// per account per day.

#include <QString>
#include <QUrl>

#include "geo/IP2Country.h"
#include "net/ScheduledUpdater.h"

#include <functional>
#include <optional>
#include <vector>

namespace eMule {

class GeoIpUpdater : public ScheduledUpdater {
    Q_OBJECT

public:
    using Callback = std::function<void(bool ok, const QString& message)>;

    GeoIpUpdater(IP2Country* ip2Country, const QString& configDir, QObject* parent = nullptr);

    /// Adopt a newer bundled database, open the database and arm the schedule.
    void start() override;

    /// Force a download now, ignoring the schedule and the failure back-off.
    /// @p done fires once with the outcome (also when no credentials are set).
    void updateNow(Callback done = {});

    /// File of the selected source.
    [[nodiscard]] QString databasePath() const;
    [[nodiscard]] QString databasePathFor(GeoIpSource source) const;

    /// Open the newest build of both sources' files (selected one on a tie) and
    /// drop the failure back-off. Called after the source pref changed.
    void reloadForSource();

    /// Tests point this at a local server; defaults to the MaxMind permalink.
    void setDownloadUrl(const QUrl& url) { m_url = url; }

    /// DB-IP URL with %1 = "yyyy-MM"; tests point this at a local server.
    void setDbIpUrlTemplate(const QString& tmpl) { m_dbIpUrlTemplate = tmpl; }

    /// Where the release's config/ lives; empty disables adopting. Defaults to the
    /// first existing AppConfig::bundleCandidates() entry.
    void setBundleDir(const QString& dir) { m_bundleDir = dir; }

    /// Update if due (missing db / week-old check) and not backing off.
    void checkSchedule() override;

signals:
    /// A new database was installed and is now active.
    void databaseChanged();
    void updateFinished(bool ok, const QString& message);

private:
    bool adoptBundledDatabase();
    bool openDatabase(const QString& path);
    void openNewest();
    [[nodiscard]] QUrl dbIpUrl(int monthsBack) const;
    void startRequest(const QUrl& url);
    void onDownloaded(const HttpFileDownload::Result& r);
    /// Written and checked as <target>.new. Any thread.
    [[nodiscard]] static bool stageDatabase(const QString& target, const QByteArray& mmdb, QString& error);
    /// Swaps <target>.new in.
    [[nodiscard]] bool swapIn(const QString& target, QString& error);
    void onStaged(const HttpFileDownload::Result& r, const QString& target, bool staged, QString error);
    void finish(bool ok, const QString& message, bool routine = false);   ///< routine: debug log only
    [[nodiscard]] bool installDatabase(const QByteArray& mmdb, QString& error);

    IP2Country* m_ip2Country = nullptr;
    QString m_configDir;
    std::optional<QString> m_bundleDir;
    QUrl m_url;
    QString m_dbIpUrlTemplate;
    GeoIpSource m_activeSource = GeoIpSource::MaxMind;   ///< source of the running download
    int m_dbIpMonthsBack = 0;
    QUrl m_requestUrl;   ///< first-hop URL of the running download (validator key)
    std::vector<Callback> m_waiting;
};

} // namespace eMule
