#pragma once

/// @file UsenetUnpacker.h
/// @brief Turning a downloaded volume set back into the file it encodes.
///
/// A Usenet release is almost never posted as the payload. It is posted as a
/// multi-volume archive plus PAR2 recovery volumes, so what phase 3 assembled is
/// forty `.partNN.rar` files, none of which is any use to anybody.
///
/// The whole job is picking the *first* volume and handing it to libarchive.
/// Both its RAR4 and RAR5 readers follow the remaining volumes themselves once
/// opened on volume 1 — but only on volume 1. Open `.part07.rar` and you get an
/// error about a file part split across volumes, which is why volume detection
/// is the bulk of this file rather than an afterthought.
///
/// Extraction itself is ArchiveReader's, including the member-name sanitising
/// that stops a hostile archive writing outside the destination. Nothing here
/// joins a path by hand.
///
/// Blocking and synchronous, like Par2Verifier and for the same reason:
/// UsenetPostProcessor owns the thread.

#include "archive/ArchiveContentsHook.h"
#include "archive/ArchiveReader.h"

#include <QString>
#include <QHash>
#include <QSet>
#include <QStringList>

#include <QList>

#include <memory>

#include <functional>

namespace eMule::usenet {

/// One archive and every volume belonging to it.
struct ArchiveSet {
    /// Absolute path of the volume to open. The only one libarchive may be given.
    QString firstVolume;

    /// Every member of the set, first volume included, in volume order. These
    /// are what cleanup deletes once the payload is safely extracted.
    QStringList volumes;

    /// Display name, without the volume suffix.
    QString baseName;

    /// The opening volume is not there: `.r10`…`.r38` with no `.rar`. Nothing
    /// can open such a set, so it is never extracted and never a failure of its
    /// own — the leftovers of a release posted unpacked look exactly like this.
    bool headless = false;
};

class UsenetUnpacker {
public:
    struct Result {
        bool ok = false;

        /// No archive in the directory at all. Not a failure: a release posted
        /// as bare files is normal, and the caller just publishes them as they
        /// are.
        bool nothingToDo = false;

        /// The set is encrypted and libarchive could not get past it —
        /// **every format but ZIP**, which is the only one libarchive decrypts.
        /// Set whether or not the external unpacker then rescued it, because it
        /// describes the archive rather than the outcome.
        bool encryptedUnsupported = false;

        /// The set is encrypted and no password we have opens it: none was
        /// given, the one given was refused, or there is no tool installed that
        /// can decrypt the format. This is the flag the GUI turns into
        /// "Set Password…", so it must never be set for an ordinary failure.
        bool passwordRequired = false;

        /// A password was supplied and the tool said it was wrong, as opposed to
        /// missing. Only ZIP and the external tools can tell the difference.
        bool wrongPassword = false;

        /// Absolute paths of what came out.
        QStringList extractedFiles;

        /// Volume files consumed, across every set. Cleanup deletes these.
        QStringList consumedArchives;

        /// Member names the veto refused. Extraction stopped at that set, and
        /// nothing it would have written was left behind.
        QStringList vetoed;

        /// Volumes of sets with no opening volume. Not extracted, not consumed:
        /// the caller decides whether what else is there makes a release.
        QStringList headlessVolumes;

        /// The candidate an external tool accepted. Empty for libarchive (ZIP
        /// tries every candidate itself and does not say which one worked).
        QString usedPassword;

        /// Archives found inside extracted output and unpacked in place. Their
        /// volumes are in consumedArchives, not in extractedFiles.
        int nestedSets = 0;

        QString error;

        /// What each extracted set fed its contents tap (hoster.md §6.1), hashed in the
        /// extraction's own read. Published by commitContents() once the unpack is good.
        struct Contents {
            std::shared_ptr<ArchiveContentsTap> tap;
            QString firstName;
            QString password;
        };
        QList<Contents> contents;
        void commitContents() const
        {
            for (const Contents& c : contents)
                c.tap->commit(c.firstName, c.password);
        }
    };

    /// Everything unpackAll() can be told. unpack() is the one-password form.
    struct Options {
        /// Tried in order on an encrypted set: the download's own password
        /// first, then the user's list. Empty entries are skipped.
        QStringList passwords;
        QSet<QString> skipFirstVolumes;
        QString externalTool;

        /// Levels of archives inside archives to unpack, in place. 0 = off.
        int nestedDepth = 0;

        /// Files already extracted elsewhere (direct unpack) that the nested
        /// pass should look into as well.
        QStringList nestedSeeds;

        /// Chosen entries per set (hoster.md §6.1): first volume's file name, lower
        /// case → entry paths ('/' between components). A set listed here writes
        /// only those; a set not listed writes everything.
        QHash<QString, QSet<QString>> onlyEntries;
    };

    /// Default nesting depth when the archiveRecursiveExtract pref is on.
    static constexpr int kNestedDepth = 3;

    using ProgressFn = std::function<void(int percent, const QString& fileName)>;

    /// Given a set's member names, the ones it must not contain. Non-empty stops
    /// the unpack before that set writes anything.
    using VetoFn = std::function<QStringList(const QStringList& memberNames)>;

    UsenetUnpacker() = default;

    void setProgressCallback(ProgressFn fn) { m_progress = std::move(fn); }

    /// Asked of every set before it is extracted — after, for an encrypted set,
    /// whose members only an external tool can list.
    void setVeto(VetoFn fn) { m_veto = std::move(fn); }

    /// Asked before each set, archive member and block read: true ends the unpack, not ok. An
    /// external tool already running is not cut short.
    void setCancelCheck(std::function<bool()> fn) { m_cancelled = std::move(fn); }

    /// Extract every archive set in @p sourceDir into @p destDir.
    ///
    /// @p password comes from NzbInfo::password — the `<meta type="password">`
    /// tag, the release name, a feed attribute, or the user. Empty is the
    /// normal case. libarchive applies it to ZIP; for anything else an
    /// encrypted set goes to ExternalUnpacker, which is the only way a RAR
    /// password does anything at all.
    /// @p externalTool is the usenetExternalUnpacker preference, passed in
    /// rather than read here so this class stays free of Preferences and a test
    /// can point it at a stub.
    /// @p skipFirstVolumes names sets already extracted elsewhere, by the path
    /// of their first volume. A skipped set is still *found* — it just is not
    /// unpacked again — so nothingToDo keeps meaning "no archives here at all".
    /// A headless set is the exception: it cannot be opened, so a directory
    /// holding nothing else reports nothingToDo with headlessVolumes filled.
    Result unpack(const QString& sourceDir, const QString& destDir,
                  const QString& password = {},
                  const QSet<QString>& skipFirstVolumes = {},
                  const QString& externalTool = {});

    /// unpack() with a password list and the nested pass.
    ///
    /// An encrypted set tries each password in turn and is reported
    /// passwordRequired/wrongPassword only once all have failed. With
    /// nestedDepth > 0, archive sets among the extracted files are unpacked
    /// next to themselves, up to that many levels. A nested set that fails is
    /// logged and left as a file; it never fails the job, a veto does.
    Result unpackAll(const QString& sourceDir, const QString& destDir, const Options& options);

    /// Group the archive files in @p dir into sets, one entry per set, each
    /// naming the volume that must be opened.
    [[nodiscard]] static QList<ArchiveSet> findArchiveSets(const QString& dir);

    /// Whether @p fileName looks like any volume of any supported archive.
    /// Used by cleanup as much as by detection.
    [[nodiscard]] static bool isArchiveVolume(const QString& fileName);

    /// Where @p fileName sits in its archive set. `index` is -1 when the name is
    /// not an archive volume at all; otherwise the lowest index opens the set.
    ///
    /// Exposed because the streaming index has to order the volumes of a set
    /// from *NZB filenames*, before anything is on disk, and re-deriving these
    /// four naming schemes somewhere else is how the two drift apart.
    struct VolumePosition {
        QString baseName;   ///< lowercased, the key that groups a set
        int index = -1;
        int first = 0;      ///< index the scheme's opening volume carries
    };
    [[nodiscard]] static VolumePosition volumePositionOf(const QString& fileName);

private:
    enum class SetOutcome { Ok, Failed, Vetoed };

    /// Extract one set into @p destDir, appending to @p result.
    SetOutcome extractSet(const ArchiveSet& set, const QString& destDir,
                          const QStringList& passwords, const QString& externalTool,
                          Result& result);

    /// The nested pass over @p seeds (and what comes out of them).
    void unpackNested(QStringList seeds, const Options& options, Result& result);

    /// Unpack one set libarchive refused on encryption, using an external
    /// 7-Zip or unrar. Returns false when the set could not be extracted, with
    /// @p result carrying the reason and the flags that let the GUI offer a
    /// password.
    ///
    /// @p reader is the one that already failed — its formatName() and
    /// wrongPassphrase() are what distinguish "no password" from "wrong one",
    /// and re-opening the set to ask again would cost another full scan.
    bool unpackEncrypted(const ArchiveSet& set, const QString& destDir,
                         const QStringList& passwords, const QString& externalTool,
                         const ArchiveReader& reader, Result& result,
                         const QSet<QString>* only = nullptr);

    [[nodiscard]] bool cancelled() const { return m_cancelled && m_cancelled(); }

    ProgressFn m_progress;
    VetoFn m_veto;
    std::function<bool()> m_cancelled;
    /// Options::onlyEntries of the running unpackAll(); nested sets take everything
    QHash<QString, QSet<QString>> m_onlyEntries;
};

} // namespace eMule::usenet
