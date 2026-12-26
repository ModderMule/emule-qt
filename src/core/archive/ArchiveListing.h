#pragma once

/// @file ArchiveListing.h
/// @brief What an archive on disk holds, as the Archive Preview shows it: a file with holes, one
///        file cut in pieces, or a set of RAR volumes. Read by the GUI itself beside a local core,
///        by the core for a remote one (GetArchiveListing). No words to translate in here.

#include "archive/ArchiveScan.h"

#include <QCborMap>
#include <QDateTime>
#include <QList>
#include <QString>
#include <QStringList>

namespace eMule {

/// One file of an archive; no path: nothing of it here.
struct ArchiveVolume {
    QString path;
    qint64 size = 0;
    QList<qint64> gapPairs;   ///< missing, flat [start, end, ...], inclusive ends
    bool operator==(const ArchiveVolume&) const = default;
};

/// An archive of a download or a shared file, where it is on the core's disk.
struct ArchiveSource {
    int index = 0;        ///< in the torrent or the release
    QString name;
    qint64 size = 0;
    QList<ArchiveVolume> volumes;
    bool single = true;   ///< one plain file (volumes.first()), else a release's volumes
    bool joined = false;  ///< volumes: one file cut in pieces (.7z.001), else RAR volumes
    bool complete = false;
    bool listed = false;  ///< every header of the set is here
    bool waiting = false; ///< the core is fetching its table of contents
    bool skipped = false; ///< not selected for download
    bool canRecover = false;

    /// {index, name, size, path and gaps (single) or volumes: [{path, size, gaps}], joined,
    /// complete, listed, waiting, skipped, canRecover}
    [[nodiscard]] QCborMap toCbor() const;
    [[nodiscard]] static ArchiveSource fromCbor(const QCborMap& map);
};

struct ArchiveListing {
    enum class Status {
        Unknown,
        Scanned,
        Incomplete,         ///< the list may be incomplete
        HeadersEncrypted,
        InsufficientData,
        NoContents          ///< no table of contents in the data
    };
    struct Row {
        QString name;
        bool directory = false;
        quint64 size = 0;
        QString crc;
        QString attributes;
        QDateTime modified;
        QString comment;
        bool complete = true;
        bool operator==(const Row&) const = default;
    };

    QList<Row> rows;
    QString typeName;     ///< "ZIP", "RAR", libarchive's name; empty when unknown
    Status status = Status::Unknown;
    QStringList marks;    ///< "Solid", ...; kPassword, kComment, kBootable are to be translated
    int fileCount = 0;    ///< without directories
    bool hasCrcAndComment = false;   ///< ZIP / RAR / ACE / 7z (no comments)
    bool needsData = false;          ///< nothing listed, more of the file may tell
    bool gone = false;               ///< had bytes, file moved or deleted: nothing read
    /// What to fetch to list more: inclusive ranges of the file, the first one first. A lone
    /// file's only.
    ArchiveGaps wanted;

    static constexpr QLatin1StringView kPassword{"password"};
    static constexpr QLatin1StringView kComment{"comment"};
    static constexpr QLatin1StringView kBootable{"bootable"};
    /// Rows one reply carries; IPC payloads end at 16 MiB
    static constexpr qsizetype kMaxRows = 20'000;
    static constexpr qsizetype kMaxChars = 2 * 1024 * 1024;

    [[nodiscard]] QCborMap toCbor() const;
    [[nodiscard]] static ArchiveListing fromCbor(const QCborMap& map);
    bool operator==(const ArchiveListing&) const = default;
};

/// Read @p source. Any thread; @p maxMs: give up reading after that long (0: never; a
/// compressed tar is read to its end).
[[nodiscard]] ArchiveListing listArchive(const ArchiveSource& source, int maxMs = 0);
/// A plain file. @p volume.size: the whole file's, a .part may be shorter (0: as on disk).
[[nodiscard]] ArchiveListing listArchiveFile(const ArchiveVolume& volume, int maxMs = 0);
/// A release's volumes.
[[nodiscard]] ArchiveListing listArchiveVolumes(const QList<ArchiveVolume>& volumes, bool joined, bool listed,
                                                int maxMs = 0);

} // namespace eMule
