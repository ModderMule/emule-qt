#include "pch.h"
/// @file IpFilterUpdater.cpp
/// @brief Scheduled, conditional ipfilter.dat download.

#include "ipfilter/IpFilterUpdater.h"
#include "ipfilter/IPFilter.h"
#include "prefs/Preferences.h"
#include "utils/Log.h"
#include "utils/BackgroundFileWriter.h"

#include <QDir>
#include <QFileInfo>
#include <QUrl>

#include <utility>

namespace eMule {

namespace {

constexpr qint64 kDaySecs = 24 * 60 * 60;
constexpr int kTimeoutMs = 120000;

[[nodiscard]] QString stampText(const IPFilterListStamp& stamp)
{
    return stamp.built.isValid() ? stamp.built.toString(Qt::ISODate)
                                 : QStringLiteral("v%1").arg(stamp.version);
}

} // namespace

IpFilterUpdater::IpFilterUpdater(IPFilter* filter, const QString& configDir, QObject* parent)
    : ScheduledUpdater(parent)
    , m_filter(filter)
    , m_configDir(configDir)
{
}

void IpFilterUpdater::checkSchedule()
{
    if (isRunning() || !thePrefs.ipFilterAutoUpdate() || backingOff())
        return;

    const qint64 last = thePrefs.ipFilterLastUpdate();
    const qint64 every = static_cast<qint64>(std::max(1, thePrefs.ipFilterUpdateDays())) * kDaySecs;
    if (last > 0 && QDateTime::currentSecsSinceEpoch() - last < every)
        return;

    run(thePrefs.ipFilterUpdateUrl(), true, true);
}

void IpFilterUpdater::updateNow(const QString& url, Callback done)
{
    if (done)
        m_waiting.push_back(std::move(done));
    if (isRunning())
        return;   // joins the running download
    // A list from another URL is the user's pick, even when it states an older date
    const QString configured = thePrefs.ipFilterUpdateUrl();
    const QString source = url.trimmed().isEmpty() ? configured : url.trimmed();
    run(source, false, source == configured);
}

void IpFilterUpdater::run(const QString& source, bool conditional, bool keepNewer)
{
    const QUrl qurl(source);
    if (!qurl.isValid() || qurl.scheme().isEmpty()) {
        finish(false, 0, QStringLiteral("invalid IP filter URL: %1").arg(source));
        return;
    }

    // Most public lists ship compressed; the names are the ones MFC looks for inside
    // an archive (srchybrid/PPgSecurity.cpp:246-250)
    HttpFileDownload::Options opts;
    opts.preferredNames = {QStringLiteral("ipfilter.dat"),
                           QStringLiteral("guarding.p2p"),
                           QStringLiteral("guardian.p2p")};
    opts.timeoutMs = kTimeoutMs;
    // Only skip the download while the list it would replace is on disk (or queued)
    const QString listPath = QDir(m_configDir).filePath(QStringLiteral("ipfilter.dat"));
    if (conditional
        && (QFileInfo::exists(listPath) || BackgroundFileWriter::instance().pending(listPath)))
        opts.validators = thePrefs.downloadValidators(QString::fromLatin1(kValidatorKey), source);

    logInfo(opts.validators.isEmpty()
                ? QStringLiteral("IP filter: downloading %1").arg(source)
                : QStringLiteral("IP filter: checking %1 for changes").arg(source));
    m_job = HttpFileDownload::fetch(this, qurl, opts,
        [this, source, keepNewer](const HttpFileDownload::Result& r) {
            onDownloaded(source, keepNewer, r);
        });
}

void IpFilterUpdater::onDownloaded(const QString& source, bool keepNewer,
                                   const HttpFileDownload::Result& r)
{
    if (!r.ok) {
        finish(false, 0, QStringLiteral("download failed: %1").arg(r.error));
        return;
    }
    if (r.notModified) {
        thePrefs.setIpFilterLastUpdate(QDateTime::currentSecsSinceEpoch());
        // No range count: at startup the list on disk may still be loading
        finish(true, m_filter ? m_filter->entryCount() : 0,
               QStringLiteral("IP filter is up to date"));
        return;
    }
    if (r.data.isEmpty()) {
        finish(false, 0, QStringLiteral("the downloaded list is empty"));
        return;
    }

    // Newest stated version wins: a stale mirror must not roll the list back
    const QString listPath = QDir(m_configDir).filePath(QStringLiteral("ipfilter.dat"));
    if (keepNewer) {
        const IPFilterListStamp have = IPFilter::listStampOf(listPath);
        const IPFilterListStamp got = IPFilter::listStamp(r.data);
        if (IPFilter::compareListStamps(got, have) < 0) {
            thePrefs.setIpFilterLastUpdate(QDateTime::currentSecsSinceEpoch());
            thePrefs.setDownloadValidators(QString::fromLatin1(kValidatorKey), source,
                                           r.validators);
            finish(true, m_filter ? m_filter->entryCount() : 0,
                   QStringLiteral("IP filter is up to date (the download is older: %1 < %2)")
                       .arg(stampText(got), stampText(have)));
            return;
        }
    }

    // Atomic write off the main thread (#169); the load below reads the queued bytes
    BackgroundFileWriter::instance().write(listPath, r.data, {});

    const auto loaded = [self = QPointer<IpFilterUpdater>(this), source, validators = r.validators,
                         entryName = r.entryName](int entries) {
        if (!self)
            return;
        thePrefs.setIpFilterLastUpdate(QDateTime::currentSecsSinceEpoch());
        thePrefs.setDownloadValidators(QString::fromLatin1(kValidatorKey), source, validators);
        self->finish(true, entries,
                     entryName.isEmpty()
                         ? QStringLiteral("IP filter updated: %1 ranges").arg(entries)
                         : QStringLiteral("IP filter updated: %1 ranges (unpacked \"%2\")")
                               .arg(entries).arg(entryName));
    };
    if (m_filter)
        m_filter->loadFromDefaultFileAsync(m_configDir, loaded);   // parsed on a worker
    else
        loaded(0);
}

void IpFilterUpdater::finish(bool ok, int entries, const QString& message)
{
    noteOutcome(ok);
    if (ok)
        logInfo(message);
    else
        logWarning(QStringLiteral("IP filter: %1").arg(message));
    auto waiting = std::exchange(m_waiting, {});
    for (const auto& cb : waiting)
        cb(ok, entries, message);
    emit updateFinished(ok, entries, message);
}

} // namespace eMule
