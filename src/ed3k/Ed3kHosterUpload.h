#pragma once

/// @file Ed3kHosterUpload.h
/// @brief Uploads of shared files to file hosters (docs/hoster-upload.local.md §6).
///
/// A job per file: packed into volumes of one size (zip by libarchive, or an external tool),
/// hashed while written, uploaded by the lockerup worker (plain or sealed), then published:
/// vouched links (SOURCE + ALIAS url), the volumes manifest, the PACKED record (packer rule,
/// hoster.md §6) and the contents record (§6.1). Links are checked again and dead ones
/// uploaded again. Automatic jobs by the rules of Ed3kHosterUploadJobs.h. Network settings are
/// the daemon's (proxy, or the PinnedRelay of a bound interface).

#ifdef EMULE_HAVE_HOSTER_UPLOAD

#include "Ed3kHosterUploadJobs.h"
#include "Ed3kJoinBase.h"
#include "prefs/Preferences.h"
#include "utils/StorageWatch.h"

#include <LockerupWorker.h>

#include <QCborArray>
#include <QCborMap>
#include <QHash>
#include <QJsonObject>
#include <QPointer>
#include <QSet>
#include <QTimer>

#include <atomic>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace eMule::ed3k {

class Ed3kShared;
class Ed3kJdResolver;
class Ed3kArchiveContents;

class Ed3kHosterUpload : public Ed3kJoinBase {
    Q_OBJECT

public:
    /// A shared file as the daemon knows it (main thread).
    struct SourceFile {
        QString path;
        QString name;
        std::uint64_t size = 0;
        qint64 mtime = 0;   ///< s
    };
    using FileLookup = std::function<std::optional<SourceFile>(const QByteArray& md4)>;
    using CandidateList = std::function<std::vector<UploadCandidate>()>;

    Ed3kHosterUpload(Ed3kSession& session, Ed3kShared& shared, const QString& configDir, QObject* parent = nullptr);
    ~Ed3kHosterUpload() override;

    void start() override;
    void stop() override;

    /// Prefs, the accounts of Options › Hoster, where volumes may go (first temp folder).
    void setConfig(const Ed3kHosterUploadPrefs& prefs, const QList<Ed3kHosterAccount>& accounts, const QStringList& tempDirs,
                   int recheckHours);
    /// Proxy URL ("" none) and the bound source address ("" any); @p blocked: the bound interface is gone.
    void setNetwork(const QString& proxy, const QString& bind, bool blocked);
    /// Bytes/s for all uploads together; 0: unlimited.
    void setRate(std::uint64_t bytesPerSecond);
    void setResolver(Ed3kJdResolver* resolver);
    void setArchiveContents(Ed3kArchiveContents* contents) { m_contents = contents; }
    void setFileLookup(FileLookup f) { m_lookup = std::move(f); }
    void setCandidates(CandidateList f) { m_candidates = std::move(f); }
    /// lockerup binary (tests); empty: lockerup::Worker::defaultBinary().
    void setWorkerBinary(const QString& path);
    void setStorageCheckMsForTests(qint64 ms) { m_storage.setIntervalForTests(ms); }
    /// One tick now (tests).
    void tickForTests() { tick(); }

    /// Jobs for shared files @p md4s. @p hosts empty: the prefs' list; @p mode nullopt: the prefs'.
    /// The job ids, or why none started. Video-only hosts get the file itself, in a job of its own
    /// (kModeOriginal). @p why not empty: an automatic upload for that reason, only to hosts that take those.
    std::expected<QStringList, QString> startUploads(const QList<QByteArray>& md4s, const QStringList& hosts = {},
                                                     std::optional<int> mode = std::nullopt, const QString& why = {});
    /// pause, resume, retry, cancel (stop, keep links), remove (drop job, withdraw links),
    /// deleteRemote (remove at the hosters too). false: no such job or action.
    bool action(const QString& id, const QString& what);
    /// "Keep on hosters" marks.
    void setKeep(const QList<QByteArray>& md4s, bool keep);
    [[nodiscard]] bool keeps(const QByteArray& md4) const { return m_keep.contains(md4); }

    [[nodiscard]] const std::vector<UploadJob>& jobs() const { return m_jobs; }
    [[nodiscard]] const UploadJob* job(const QString& id) const;
    [[nodiscard]] QJsonObject jobsJson() const;
    /// Drivable hosts with whether an account is set; missing: no lockerup binary here.
    [[nodiscard]] QJsonObject hostsJson() const;
    [[nodiscard]] bool enabled() const { return m_prefs.enabled; }
    /// An upload runs (the bandwidth split's demand).
    [[nodiscard]] bool uploading() const { return !m_running.empty(); }
    /// Body bytes sent since the start, all uploads (cumulative, for the rate).
    [[nodiscard]] std::uint64_t sentBytes() const { return m_sentBytes; }

    /// Runs the automatic rules now (tests; the timer runs them every 10 min).
    void runAutoRules();

signals:
    void changed();

protected:
    [[nodiscard]] std::vector<std::uint64_t> wantedBlocks(const Download& d) const override;
    void onFileBlock(const Download& d, const ffi::event::Block& b) override;
    void onBlobFetched(const QString& owner, int member, const ffi::Root& root, const QByteArray& data) override;
    [[nodiscard]] std::optional<FileRead> sharedRead(const Shared& s, std::uint64_t offset, std::uint32_t len) const override;
    [[nodiscard]] bool hasOwner(const QString& owner) const override;
    void saveOwner(const QString& owner) override;
    [[nodiscard]] bool savesAllOwners() const override { return true; }

private:
    struct Running {
        QString job;
        int volume = -1;
        QString host;
        quint64 sessionAsk = 0;   ///< the sidecar's uploadSession request; 0: none
        bool sessionTried = false;
        quint64 sent = 0;         ///< body bytes of the last progress
    };
    struct Packing {
        QString job;
        std::shared_ptr<std::atomic<bool>> cancel;
    };

    UploadJob* findJob(const QString& id);
    void load();
    void save();
    void tick();
    /// What @p job needs on disk now (StorageWatch entries).
    [[nodiscard]] static QStringList storageOf(const UploadJob& job);
    /// Stats now: noted (UploadJob::missing), the job waits.
    bool noteIfStorageGone(UploadJob& job);
    /// Jobs go on or wait; links of files shared no more are withdrawn.
    void storageChecked(const StorageAnswer& answer);
    void startPack(UploadJob& job);
    /// original(): nothing to pack, the shared file is the one volume
    void startOriginal(UploadJob& job);
    /// @p renewed: an external tool packed different volumes than uploaded before (rar is not deterministic)
    void onPacked(const QString& id, const std::vector<UploadVolume>& volumes, const QString& error, bool renewed);
    bool startNextUpload();
    void startUpload(UploadJob& job, int volume, const QString& host, const std::optional<lockerup::Session>& session);
    void onUploaded(quint64 task, const lockerup::UploadResult& r);
    void onFailed(quint64 task, const QString& code, const QString& message);
    void onSession(quint64 ask, const QJsonObject& session);
    void onSessionFailed(quint64 ask, const QString& code, const QString& message);
    void finishIfDone(UploadJob& job);
    void publish(UploadJob& job);
    void withdraw(UploadJob& job);
    /// unpublishes the volumes' links (SOURCE links, ALIAS records); flags stay
    void unpublishLinks(const UploadJob& job);
    /// deletes the volumes' uploads at the hosters (best effort, logged)
    void deleteRemote(const UploadJob& job);
    void shareVolumes(UploadJob& job);
    void unshareVolumes(UploadJob& job);
    void recheckLinks();
    void onResolverEvent(quint64 task, bool online);
    void ensureWorker();
    /// The lockerup binary to run: the test's, else next to the core, else the build path.
    [[nodiscard]] QString workerBinary() const;
    [[nodiscard]] bool workerMissing() const;
    [[nodiscard]] std::optional<Ed3kHosterAccount> accountFor(const QString& domain) const;
    [[nodiscard]] std::optional<lockerup::Account> lockerupAccount(const QString& domain) const;
    [[nodiscard]] QString stagingRoot() const;
    [[nodiscard]] bool dayCapReached() const;
    /// Size limit of @p domain: the catalogue's or one a tooLarge answer taught; 0: not known.
    [[nodiscard]] std::uint64_t hostLimit(const QString& domain) const;
    /// Why @p file cannot start (staging space, every host too small); empty: it can.
    /// @p hosts loses the hosts whose limit is below the volume size, and those not for @p mode.
    [[nodiscard]] QString checkFits(const SourceFile& file, int mode, QStringList& hosts) const;
    /// @p domain refused a body of @p bytes as too large: every volume of that size or more
    /// is refused there too, in every job.
    void learnTooLarge(const QString& domain, std::uint64_t bytes);
    void countDay(std::uint64_t bytes);
    void sampleRequests(const std::vector<UploadCandidate>& candidates);
    void loadSamples();
    void saveSamples() const;
    [[nodiscard]] QString configPath(const QString& name) const;

    Ed3kShared& m_shared;
    QString m_configDir;
    Ed3kHosterUploadPrefs m_prefs;
    QList<Ed3kHosterAccount> m_accounts;
    QStringList m_tempDirs;
    int m_recheckHours = 72;
    QString m_proxy;
    QString m_bind;
    bool m_blocked = false;
    std::uint64_t m_rate = 0;
    QPointer<Ed3kJdResolver> m_resolver;
    Ed3kArchiveContents* m_contents = nullptr;   ///< DaemonApp's, outlives this
    FileLookup m_lookup;
    CandidateList m_candidates;
    QString m_binary;
    std::unique_ptr<lockerup::Worker> m_worker;
    std::vector<UploadHostInfo> m_hosts;
    bool m_hostsAsked = false;
    bool m_missingLogged = false;   ///< "not found" was said, once until it is there
    qint64 m_nextWorkerTry = 0;     ///< ms; a start that failed is not tried again before
    std::vector<UploadJob> m_jobs;
    StorageWatch m_storage{this, [this](const StorageAnswer& a) { storageChecked(a); }};
    QSet<QByteArray> m_keep;
    std::map<quint64, Running> m_running;           ///< by lockerup task
    std::map<quint64, Running> m_waitingSession;    ///< by sidecar request
    std::map<QString, lockerup::Session> m_sessions;   ///< by domain, this run
    std::map<QString, QString> m_tokens;            ///< by domain: login tokens lockerup handed back
    std::map<QString, qint64> m_hostPausedUntil;    ///< quota: ms
    std::map<quint64, QString> m_deletes;           ///< by lockerup request: "volume at host", for the result log
    std::map<QString, std::uint64_t> m_hostLimits;  ///< by catalogue host: largest body a tooLarge allows (this run, these accounts)
    std::uint64_t m_sentBytes = 0;
    std::map<std::pair<QString, QString>, std::pair<int, qint64>> m_retries;   ///< (job/vol, host) → tries, next ms
    std::optional<Packing> m_packing;
    std::map<quint64, std::pair<QString, int>> m_checks;   ///< resolver check task → job, volume/link
    std::map<QByteArray, RequestSamples> m_samples;
    qint64 m_day = 0;
    std::uint64_t m_dayBytes = 0;
    int m_dayAutoJobs = 0;
    QTimer m_tick;
    QTimer m_autoTimer;
    QTimer m_recheckTimer;
    bool m_dirty = false;
};

} // namespace eMule::ed3k

#endif // EMULE_HAVE_HOSTER_UPLOAD
