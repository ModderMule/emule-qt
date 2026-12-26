#pragma once

/// @file ArchiveReader.h
/// @brief Unified archive reader using libarchive — replaces ZIPFile, RARFile, GZipFile.
///
/// Supports ZIP, RAR (read), 7z, GZip, tar, ISO, CAB, and 30+ formats
/// via automatic format detection.
///
/// **Multi-volume sets need every volume, in order.** libarchive reads a set as
/// one continuous byte stream over the file list the *client* supplies; the RAR
/// readers never open a sibling volume by name. Handed volume 1 alone, a set
/// stops at the end of volume 1. So pass the whole list to open(QStringList).
///
/// **Member names are untrusted.** Since the Usenet module started feeding this
/// archives downloaded from strangers, every destination path goes through
/// safeEntryPath(), which refuses anything that would escape the destination
/// directory. Callers must never join a raw entryName() onto a path themselves.

#include "utils/Types.h"

#include <QDateTime>
#include <QString>
#include <QStringList>

#include <atomic>
#include <functional>
#include <memory>
#include <vector>

/// libarchive's opaque handle. Forward-declared at global scope on purpose: an
/// elaborated `struct archive*` inside namespace eMule would declare a *new*
/// eMule::archive and every libarchive call would stop matching.
struct archive;

class QIODevice;
namespace eMule { class ArchiveContentsTap; }

namespace eMule {

/// Supplies an archive's volumes to the reader, in order.
///
/// The only thing that differs between unpacking a finished download and
/// unpacking one still in flight is where the next volume comes from, so that
/// is the only thing abstracted.
class ArchiveVolumeSource {
public:
    virtual ~ArchiveVolumeSource() = default;

    /// Path of volume @p index, blocking until it exists. False ends the set —
    /// either genuinely, or because the caller cancelled.
    [[nodiscard]] virtual bool volumePath(int index, QString& out) = 0;

    /// True once the caller gave up. The stream is then cut mid-member, and
    /// whatever the format reader makes of that is not worth a warning.
    [[nodiscard]] virtual bool cancelled() const { return false; }
};

class ArchiveReader {
public:
    ArchiveReader();
    ~ArchiveReader();

    ArchiveReader(const ArchiveReader&) = delete;
    ArchiveReader& operator=(const ArchiveReader&) = delete;

    bool open(const QString& filePath);

    /// Open a multi-volume set. Volumes must be in volume order — the stream is
    /// their concatenation, so a wrong order is a corrupt archive.
    bool open(const QStringList& volumes);

    /// List @p device (random access, open); it must outlive this reader. @p name is for messages.
    /// @p limit: it ends there (-1: at its size). When this fails the entries read so far stay
    /// readable: a .tgz of which only the start is here.
    bool open(QIODevice& device, const QString& name, qint64 limit = -1);

    void close();

    [[nodiscard]] bool isOpen() const;
    [[nodiscard]] int entryCount() const;
    [[nodiscard]] QString entryName(int index) const;
    [[nodiscard]] uint64 entrySize(int index) const;
    [[nodiscard]] QDateTime entryMtime(int index) const;
    [[nodiscard]] bool entryIsDir(int index) const;
    /// Its data could be passed over: false for the one the archive was cut short in.
    [[nodiscard]] bool entryComplete(int index) const;
    [[nodiscard]] uint16 entryMode(int index) const;
    [[nodiscard]] QStringList entryNames() const;

    /// Passphrase for encrypted members, applied at open(). **libarchive
    /// decrypts ZIP only** — ZipCrypto and WinZip AES. For 7z it stops at
    /// "Crypto codec not supported yet", and for RAR at "RAR encryption support
    /// unavailable"; both are detection, never decryption. Anything else needs
    /// ExternalUnpacker — see encryptionBlocked().
    void setPassphrase(const QString& passphrase);

    /// Several candidates; libarchive tries each in turn (ZIP). Replaces
    /// setPassphrase(). Empty entries are skipped.
    void setPassphrases(const QStringList& passphrases);

    /// True when the archive declared any member's data encrypted.
    ///
    /// Note this can be true for a set that still extracts perfectly: an
    /// encrypted ZIP opened with the right passphrase says yes here. Use
    /// encryptionBlocked() to ask the question a caller actually has.
    [[nodiscard]] bool hasEncryptedEntries() const;

    /// True when encryption is what stopped this reader — the case where the
    /// bytes are there, the password may even be right, and libarchive simply
    /// has no decryptor for the format. That is the signal to hand the set to
    /// ExternalUnpacker rather than report a corrupt archive.
    ///
    /// Header-encrypted sets are the reason this is not just
    /// hasEncryptedEntries(): a RAR4 MHD_PASSWORD or RAR5 HEAD_CRYPT archive
    /// fails on its *first* header, so no entry is ever seen and no entry flag
    /// is ever set. lastError() carries libarchive's own words.
    [[nodiscard]] bool encryptionBlocked() const;

    /// True when the passphrase was refused as wrong, as opposed to missing or
    /// unsupported. ZIP is the only format that can tell us this.
    [[nodiscard]] bool wrongPassphrase() const;

    /// libarchive's message from the last failure, empty after a clean run.
    /// Worth surfacing: "Unexpected end of archive" and "RAR encryption support
    /// unavailable" are the same return code and completely different problems.
    [[nodiscard]] QString lastError() const;

    /// libarchive's name for the detected format, e.g. "RAR5", "ZIP", "7-Zip".
    [[nodiscard]] QString formatName() const;

    /// Extract one member. Re-scans the archive to reach @p index, so extracting
    /// everything this way is quadratic — use extractAll() for that. Kept for
    /// random access, which is what the archive preview panel does.
    ///
    /// @p destPath is used as given; the caller owns its safety.
    bool extractEntry(int index, const QString& destPath);

    /// Free space at @p dir is below the minimum the user wants kept (checkDiskspace,
    /// minFreeDiskSpace). false: off, or not readable. Any thread.
    [[nodiscard]] static bool diskFloorReached(const QString& dir);

    /// Extract every member into @p destDir in a **single pass**.
    ///
    /// Both properties matter. The single pass is what makes a solid or
    /// multi-volume archive viable at all — the per-entry path re-reads every
    /// volume for every file. And each member is placed through safeEntryPath(),
    /// so a hostile name cannot write outside @p destDir; refusals are collected
    /// in rejectedEntries() rather than aborting the extraction.
    bool extractAll(const QString& destDir);

    /// Extract every member of a set whose volumes arrive over time, in one
    /// pass, blocking inside libarchive whenever @p source has no next volume
    /// yet. That is what unpacks a download while it is still running.
    ///
    /// There is deliberately no open()/entry-index form for a live set: a scan
    /// would consume the stream, and a volume can only be read once as it lands.
    /// Safety and refusals work exactly as in extractAll().
    bool extractAllFrom(ArchiveVolumeSource& source, const QString& destDir);

    /// Paths the last extractAll()/extractAllFrom() actually wrote. The only way
    /// to know what a live set produced, since it has no entry index.
    ///
    /// A member is listed once it is closed, and one that was cut short by a
    /// cancelled or failed run is listed too — a caller that must not keep a
    /// half-written member deletes what this returns.
    [[nodiscard]] QStringList extractedFiles() const;
    /// Of extractedFiles(): the members whose data failed to read (cut short, bad CRC).
    [[nodiscard]] QStringList failedFiles() const;

    /// Told about each member as it is written, for a caller that wants to read
    /// the output before the extraction ends. Optional; without one this class
    /// behaves exactly as before.
    ///
    /// @p entryIndex counts members in archive order, which is the only order a
    /// live set has. @p bytesWritten is what a *reader* can get back: the file is
    /// flushed before the call, so it never promises bytes still sitting in
    /// QFile's buffer. @p entrySize is what the archive declared, 0 when it
    /// declared nothing — a streamed zip with a data descriptor does not.
    /// @p finished marks the last call for that member, after its file is closed.
    ///
    /// Called on whichever thread drives the extraction, which for a live set is
    /// not the caller's.
    using ProgressSink = std::function<void(int entryIndex, const QString& entryName,
                                            const QString& destPath, qint64 bytesWritten,
                                            qint64 entrySize, bool finished)>;
    void setProgressSink(ProgressSink sink);

    /// Only members @p wanted says yes to are written by extractAll()/extractAllFrom()
    /// (path as normalizedEntryPath() gives it); the rest are skipped. Empty: all.
    using EntryFilter = std::function<bool(const QString& path)>;
    void setEntryFilter(EntryFilter wanted);
    /// Asked before each member and each block read: true ends extractAll*() at once, false returned.
    void setCancelCheck(std::function<bool()> check);
    /// One pass over every regular-file member, its data in chunks: @p sink gets each
    /// chunk, then one call with @p end true (empty chunk). @p sink false stops the walk.
    /// False: the archive failed (lastError()) or the sink stopped it.
    using DataSink = std::function<bool(int entryIndex, const QString& path, const char* data, qint64 len, bool end)>;
    bool readEntries(const DataSink& sink);
    /// Fed while extractAll*() / readEntries() read: volume bytes and every regular entry,
    /// filtered ones too (archive/ArchiveContentsHook.h). Not owned; null: none.
    void setContentsTap(ArchiveContentsTap* tap);
    /// The set to read without a scan (readEntries() only).
    void setVolumes(const QStringList& volumes);
    /// Unpacks the first @p limit bytes of @p in, a gzip, xz, ... stream, to @p out (a file in @p dir).
    /// How much came out before the data ended or failed; -1: could not be written.
    [[nodiscard]] static qint64 decompressStart(QIODevice& in, qint64 limit, QIODevice& out, const QString& dir);
    /// Feeds @p tap the volumes it wants straight from disk, each from its start.
    static bool tapVolumes(const QStringList& volumes, ArchiveContentsTap& tap, const std::atomic<bool>* cancel = nullptr);
    /// Which of @p candidates opens the set's first encrypted entry; empty: none or none needed.
    [[nodiscard]] static QString openingPassphrase(const QStringList& volumes, const QStringList& candidates);
    /// A member name with `/` between components and no leading "./" (hoster.md §6).
    [[nodiscard]] static QString normalizedEntryPath(const QString& entryName);
    /// Members the last extractAll() refused as unsafe. Empty on a clean archive.
    [[nodiscard]] QStringList rejectedEntries() const;

    /// Resolve an archive member name against a destination directory.
    ///
    /// Returns an empty string for a name that must not be extracted at all:
    /// absolute paths, drive letters, UNC roots and any `..` component. Names
    /// that are merely awkward are rewritten rather than refused — a Windows
    /// reserved device name (`aux.c`, `con`) gains an underscore, and trailing
    /// dots and spaces are trimmed, because Windows strips those itself and that
    /// is its own way out of a directory.
    [[nodiscard]] static QString safeEntryPath(const QString& destDir, const QString& entryName);

private:
    /// Create, configure and open a libarchive handle over the volumes recorded
    /// by the last open(). Every read path needs one and they differ in nothing
    /// but what they do with it. Returns nullptr on failure, already logged.
    [[nodiscard]] ::archive* openArchive(const char* what) const;

    /// Walk the archive once, recording entry metadata. The open() forms only.
    [[nodiscard]] bool scanEntries();

    /// Record why a header loop stopped early. @p status is the non-ARCHIVE_OK
    /// code archive_read_next_header() returned; ARCHIVE_EOF is the clean end
    /// and records nothing. Everything else is a failure, and the only place
    /// encryption of a *header*-encrypted set can be noticed at all.
    /// @p formatChosen false after a failed open: libarchive leaves its format
    /// pointer past the end of its table then, and must not be asked about it.
    void noteReadFailure(::archive* ar, int status, bool formatChosen = true) const;

    /// The extraction loop itself, over an already-opened handle. Shared by the
    /// on-disk and the live path, which differ only in how @p ar was opened.
    [[nodiscard]] bool extractAllInto(::archive* ar, const QString& destDir);
    /// Tap after a read: spoiled on @p ok false, the volumes drained complete.
    void finishTap(bool ok);

    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace eMule
