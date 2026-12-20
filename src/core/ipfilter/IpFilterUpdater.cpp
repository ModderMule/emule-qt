#include "pch.h"
/// @file IpFilterUpdater.cpp
/// @brief Scheduled, conditional ipfilter.dat download.

#include "ipfilter/IpFilterUpdater.h"
#include "ipfilter/IPFilter.h"
#include "prefs/Preferences.h"
#include "utils/Log.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/SystemMemory.h"

#include <QDir>
#include <QFileInfo>
#include <QUrl>

#include <utility>

namespace eMule {

namespace {

constexpr qint64 kDaySecs = 24 * 60 * 60;
constexpr int kTimeoutMs = 120000;

constexpr uint64 kMiB = 1024 * 1024;
constexpr uint64 kMaxListBytes = 512 * kMiB;
constexpr uint64 kMaxListBytesLowRam = 64 * kMiB;
/// A "4 GB" machine reports less: firmware and graphics keep some
constexpr uint64 kLowRamBytes = 3584 * kMiB;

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

uint64 IpFilterUpdater::maxListBytes(std::optional<uint64> totalRam)
{
    // unknown RAM: as before the check
    return totalRam.value_or(0) < kLowRamBytes ? kMaxListBytesLowRam : kMaxListBytes;
}

HttpFileDownload::Options IpFilterUpdater::downloadOptions()
{
    // Most public lists ship compressed; the names are the ones MFC looks for inside
    // an archive (srchybrid/PPgSecurity.cpp:246-250)
    HttpFileDownload::Options opts;
    opts.preferredNames = {QStringLiteral("ipfilter.dat"),
                           QStringLiteral("guarding.p2p"),
                           QStringLiteral("guardian.p2p")};
    opts.timeoutMs = kTimeoutMs;
    const auto ram = systemMemory();
    opts.maxBytes = maxListBytes(ram ? std::optional<uint64>(ram->total) : std::nullopt);
    opts.maxUnpackedBytes = opts.maxBytes;
    return opts;
}

void IpFilterUpdater::checkSchedule()
{
    if (isRunning() || !automatic() || backingOff())
        return;

    const qint64 last = lastUpdate();
    if (last > 0 && QDateTime::currentSecsSinceEpoch() - last < intervalSecs())
        return;

    run(listUrl(), true, true);
}

void IpFilterUpdater::updateNow(const QString& url, Callback done)
{
    if (done)
        m_waiting.push_back(std::move(done));
    if (isRunning())
        return;   // joins the running download
    // A list from another URL is the user's pick, even when it states an older date
    const QString configured = listUrl();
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

    HttpFileDownload::Options opts = downloadOptions();
    // Only skip the download while the list it would replace is on disk (or queued)
    if (conditional && hasList())
        opts.validators = thePrefs.downloadValidators(validatorKey(), source);

    logInfo(opts.validators.isEmpty()
                ? QStringLiteral("%1: downloading %2").arg(label(), source)
                : QStringLiteral("%1: checking %2 for changes").arg(label(), source));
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
        setLastUpdate(QDateTime::currentSecsSinceEpoch());
        // No range count: at startup the list on disk may still be loading
        finish(true, m_filter ? m_filter->entryCount() : 0,
               QStringLiteral("%1 is up to date").arg(label()));
        return;
    }
    if (r.data.isEmpty()) {
        finish(false, 0, QStringLiteral("the downloaded list is empty"));
        return;
    }

    // Newest stated version wins: a stale mirror must not roll the list back
    const QString path = listPath();
    if (keepNewer) {
        const IPFilterListStamp have = IPFilter::listStampOf(path);
        const IPFilterListStamp got = IPFilter::listStamp(r.data);
        if (IPFilter::compareListStamps(got, have) < 0) {
            setLastUpdate(QDateTime::currentSecsSinceEpoch());
            thePrefs.setDownloadValidators(validatorKey(), source,
                                           r.validators);
            finish(true, m_filter ? m_filter->entryCount() : 0,
                   QStringLiteral("%1 is up to date (the download is older: %2 < %3)")
                       .arg(label(), stampText(got), stampText(have)));
            return;
        }
    }

    // Atomic write off the main thread (#169); the load below reads the queued bytes
    BackgroundFileWriter::instance().write(path, r.data, {});

    const auto loaded = [self = QPointer<IpFilterUpdater>(this), source, validators = r.validators,
                         entryName = r.entryName](int entries) {
        if (!self)
            return;
        self->setLastUpdate(QDateTime::currentSecsSinceEpoch());
        thePrefs.setDownloadValidators(self->validatorKey(), source, validators);
        self->finish(true, entries,
                     entryName.isEmpty()
                         ? QStringLiteral("%1 updated: %2 ranges").arg(self->label()).arg(entries)
                         : QStringLiteral("%1 updated: %2 ranges (unpacked \"%3\")")
                               .arg(self->label()).arg(entries).arg(entryName));
    };
    m_staging = true;   // still running until finish()
    if (m_filter)
        m_filter->loadFromDefaultFileAsync(m_configDir, loaded);   // parsed on a worker
    else
        loaded(0);
}

void IpFilterUpdater::finish(bool ok, int entries, const QString& message)
{
    m_staging = false;
    noteOutcome(ok);
    if (ok)
        logInfo(message);
    else
        logWarning(QStringLiteral("%1: %2").arg(label(), message));
    auto waiting = std::exchange(m_waiting, {});
    for (const auto& cb : waiting)
        cb(ok, entries, message);
    emit updateFinished(ok, entries, message);
}

QString IpFilterUpdater::listPath() const
{
    return QDir(m_configDir).filePath(QString::fromLatin1(kDefaultIPFilterFilename));
}

// ---------------------------------------------------------------------------
// Protected: the eMule list
// ---------------------------------------------------------------------------

QString IpFilterUpdater::listUrl() const { return thePrefs.ipFilterUpdateUrl(); }
QString IpFilterUpdater::validatorKey() const { return QString::fromLatin1(kValidatorKey); }
QString IpFilterUpdater::label() const { return QStringLiteral("IP filter"); }
bool IpFilterUpdater::automatic() const { return thePrefs.ipFilterEnabled() && thePrefs.ipFilterAutoUpdate(); }
qint64 IpFilterUpdater::intervalSecs() const { return qint64(std::max(1, thePrefs.ipFilterUpdateDays())) * kDaySecs; }
qint64 IpFilterUpdater::lastUpdate() const { return thePrefs.ipFilterLastUpdate(); }
void IpFilterUpdater::setLastUpdate(qint64 secs) { thePrefs.setIpFilterLastUpdate(secs); }

bool IpFilterUpdater::hasList() const
{
    const QString path = listPath();
    return QFileInfo::exists(path) || BackgroundFileWriter::instance().pending(path).has_value();
}

} // namespace eMule
