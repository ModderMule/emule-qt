#pragma once

/// @file Ed3kHosterUploadJobs.h
/// @brief Upload jobs to file hosters: what is kept, and the pure rules (docs/hoster-upload.local.md §6.5, §6.7).
///
/// No engine, no I/O beyond JSON: the rules here are tested alone (tst_HosterUpload). The job
/// manager is Ed3kHosterUpload.

#ifdef EMULE_HAVE_HOSTER_UPLOAD

#include "prefs/Preferences.h"

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <map>
#include <optional>
#include <vector>

namespace eMule::ed3k {

/// One copy of a volume at a hoster.
struct UploadLink {
    QString host;          ///< the account domain it went to
    QString url;
    QString deleteUrl{};   ///< never published
    QString fileId{};
    qint64 at = 0;         ///< ms since the epoch
    qint64 checkedAt = 0;  ///< ms: last link check; 0: never
    bool offline = false;
};

/// One volume of a job's archive.
struct UploadVolume {
    QString name;               ///< as uploaded in plain mode, as listed in the manifest
    QString path;               ///< on disk while kept
    std::uint64_t size = 0;
    QByteArray root{};          ///< 32 B ed3k root; empty: not hashed yet
    QByteArray key{}, iv{};     ///< sealed: 32 B, 16 B
    QByteArray digest{};        ///< sealed: SHA-256 of the ciphertext (the first copy's)
    std::vector<UploadLink> links{};
    /// hosts that refused it for good (tooLarge, login), with the code
    std::map<QString, QString> refused{};
    [[nodiscard]] int liveLinks() const;
    [[nodiscard]] bool hasHost(const QString& host) const;
};

enum class UploadState { Queued, Packing, Uploading, Done, Paused, Failed };

/// UploadJob::mode. Original: the shared file itself, unpacked, to video-only hosts. They re-encode, so
/// its links are never published, checked against a hash or uploaded again by themselves.
inline constexpr int kModePlain = 0;
inline constexpr int kModeSealed = 1;
inline constexpr int kModeOriginal = 2;

struct UploadJob {
    QString id;                  ///< 16 hex
    QByteArray md4;              ///< the shared file's eD2K hash
    QByteArray fileRoot;         ///< its ed3k root (32 B)
    QString path;                ///< the shared file
    QString name;
    std::uint64_t size = 0;
    qint64 mtime = 0;            ///< s, the zip entries' time
    int mode = 0;                ///< kModePlain, kModeSealed, kModeOriginal
    int archiver = 0;            ///< 0 built-in zip, 1 external
    std::uint64_t partBytes = 200ULL << 20;
    QString password;
    QStringList hosts;           ///< in order of preference
    int copies = 2;
    bool autoJob = false;
    QString why;                 ///< auto: "chosen", "popular", "category"
    UploadState state = UploadState::Queued;
    QString error;
    qint64 created = 0;          ///< ms
    qint64 doneAt = 0;           ///< ms
    QString dir;                 ///< where the volumes are
    std::vector<UploadVolume> volumes;
    QByteArray seed;             ///< 32 B: signs the volumes manifest (a secret)
    QByteArray manifestRoot;     ///< of the manifest published last
    bool published = false;
    bool withdrawn = false;
    std::uint64_t sentNow = 0;   ///< bytes of the running uploads (not kept)
    QString missing;             ///< folder not available (disk unplugged): the job waits (not kept)
    int goneLooks = 0;           ///< looks in a row: not shared, its disk there (not kept)

    [[nodiscard]] std::uint64_t uploadedBytes() const;
    /// sends the shared file itself: volumes[0].path is the user's file, never to be deleted
    [[nodiscard]] bool original() const { return mode == kModeOriginal; }
    /// every volume has a live link
    [[nodiscard]] bool complete() const;
};

[[nodiscard]] QString uploadStateName(UploadState s);
[[nodiscard]] std::optional<UploadState> uploadStateFrom(const QString& name);

[[nodiscard]] QJsonObject jobToJson(const UploadJob& job, bool withSecrets);
[[nodiscard]] std::optional<UploadJob> jobFromJson(const QJsonObject& o);

/// The host an account domain stands for in lockerup's catalogue: @p domain itself or a host
/// whose domains list it; empty: none drivable.
struct UploadHostInfo {
    QString host;
    QStringList domains;
    QString login;               ///< api, web, none
    std::uint64_t maxSize = 0;   ///< 0: not known
    bool apiKey = false;         ///< takes an upload key (the account's uploadKey, else its password)
    bool chunked = false;        ///< can upload in chunks (the account's chunkedUpload)
    bool videoOnly = false;      ///< takes video files only: never a packed volume
    bool manualOnly = false;     ///< not for automatic uploads, all else as usual (lockerup's flag, apart from videoOnly)
    /// Automatic uploads may go there: no video host (re-encoded copies), not manualOnly.
    [[nodiscard]] bool takesAuto() const { return !videoOnly && !manualOnly; }
};
[[nodiscard]] const UploadHostInfo* hostFor(const std::vector<UploadHostInfo>& hosts, const QString& domain);

/// The next host for @p v among @p job's hosts: not used for it, not refused, not @p busy,
/// takes the size; video-only hosts for original() jobs and no others; an automatic job's
/// takesAuto(). Empty: none (enough copies or no host left).
[[nodiscard]] QString nextHostFor(const UploadJob& job, const UploadVolume& v, const std::vector<UploadHostInfo>& hosts,
                                  const QStringList& busy);

/// A dead link of @p job goes up again, to the same host (@p reupload: the pref). Any host but a video one:
/// manualOnly keeps out automatic jobs only.
[[nodiscard]] bool deadLinkGoesUpAgain(const UploadJob& job, bool reupload);

/// What the automatic rules look at of a shared file.
struct UploadCandidate {
    QByteArray md4;
    QString name;
    std::uint64_t size = 0;
    std::uint32_t requests = 0;        ///< all time
    int completeSources = 0;
    qint64 sharedSecs = 0;             ///< shared this long
    QString category;                  ///< title of the category whose incoming folder holds it
    bool partFile = false;
    bool anon = false;                 ///< under the anonymous key
    bool keep = false;                 ///< marked "Keep on hosters"
};

/// Requests of a file sampled once a day: day number → all-time requests.
using RequestSamples = std::map<qint64, std::uint32_t>;

/// Why @p c goes up by @p p ("chosen", "category", "popular"); empty: not now. @p samples:
/// the file's request samples, @p today the day number.
[[nodiscard]] QString autoReason(const UploadCandidate& c, const Ed3kHosterUploadPrefs& p, const RequestSamples& samples, qint64 today);
/// The name matches a wildcard of @p patterns (';' between; '*' and '?').
[[nodiscard]] bool excludedName(const QString& name, const QString& patterns);

} // namespace eMule::ed3k

#endif // EMULE_HAVE_HOSTER_UPLOAD
