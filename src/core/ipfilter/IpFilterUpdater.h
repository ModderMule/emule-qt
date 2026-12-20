#pragma once

/// @file IpFilterUpdater.h
/// @brief Downloads ipfilter.dat from the user's update URL, on demand and on a schedule.
///
/// The daemon owns the file, so the download runs here and not in the GUI: a GUI
/// attached to a remote core would otherwise write the list to its own disk.
///
/// Schedule: an hourly tick checks when automatic updates are on and the last
/// successful check is ipFilterUpdateDays old. A failure blocks retries for 6 h.
/// Scheduled checks are conditional: the ETag / Last-Modified of the last download
/// go back to the server, and an unchanged list (HTTP 304) is not downloaded again.
/// updateNow() always downloads in full: the user asked for it.
/// A list that states its version or build date in its header never replaces one
/// stating a newer one (stale mirror); a URL other than the configured one does.

#include "net/ScheduledUpdater.h"
#include "utils/Types.h"

#include <QString>

#include <functional>
#include <optional>
#include <vector>

namespace eMule {

class IPFilter;

class IpFilterUpdater : public ScheduledUpdater {
    Q_OBJECT

public:
    /// @p entries is the number of ranges loaded; 0 on failure.
    using Callback = std::function<void(bool ok, int entries, const QString& message)>;

    /// Key of the stored validators in Preferences::downloadValidators().
    static constexpr auto kValidatorKey = "ipfilter";

    IpFilterUpdater(IPFilter* filter, const QString& configDir, QObject* parent = nullptr);

    /// Download now, ignoring the schedule and the failure back-off. @p url empty =
    /// the configured update URL. @p done fires once with the outcome.
    void updateNow(const QString& url = {}, Callback done = {});

    /// Largest list accepted, download and unpacked, on a machine with @p totalRam bytes:
    /// 64 MB below 4 GB, else 512 MB. MFC has no limit; ours stops a decompression bomb.
    [[nodiscard]] static uint64 maxListBytes(std::optional<uint64> totalRam);

    /// Archive members to look for, timeout and size limits for this machine.
    [[nodiscard]] static HttpFileDownload::Options downloadOptions();

    /// Check when automatic updates are on, the last one is due and not backing off.
    void checkSchedule() override;

signals:
    void updateFinished(bool ok, int entries, const QString& message);

protected:
    // -- which list this is; here the eMule one ------------------------------
    [[nodiscard]] virtual QString listUrl() const;
    [[nodiscard]] virtual QString validatorKey() const;
    /// In the log and in messages.
    [[nodiscard]] virtual QString label() const;
    /// Scheduled checks are on.
    [[nodiscard]] virtual bool automatic() const;
    [[nodiscard]] virtual qint64 intervalSecs() const;
    [[nodiscard]] virtual qint64 lastUpdate() const;
    virtual void setLastUpdate(qint64 secs);
    /// The list is on disk, or queued for it.
    [[nodiscard]] bool hasList() const;

private:
    /// @p keepNewer: keep the list on disk when it states a newer version/date
    void run(const QString& url, bool conditional, bool keepNewer);
    void onDownloaded(const QString& source, bool keepNewer, const HttpFileDownload::Result& r);
    void finish(bool ok, int entries, const QString& message);
    [[nodiscard]] QString listPath() const;

    IPFilter* m_filter = nullptr;
    QString m_configDir;
    std::vector<Callback> m_waiting;
};

} // namespace eMule
