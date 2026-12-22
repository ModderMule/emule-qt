/// @file UsenetUnpacker.cpp
/// @brief Volume-set detection, then libarchive.

#include "post/UsenetUnpacker.h"

#include "archive/ArchiveReader.h"
#include "archive/ExternalUnpacker.h"
#include "utils/Log.h"
#include "utils/ArgStr.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QRegularExpression>

#include <algorithm>

namespace eMule::usenet {

namespace {

/// `name.part07.rar` — the modern RAR scheme. The part number is 1-based, and
/// its width varies with the volume count (part01 / part001), so compare the
/// parsed number and never the string.
const QRegularExpression& rePartRar()
{
    static const QRegularExpression re(QStringLiteral(R"(^(.*)\.part(\d+)\.rar$)"),
                                       QRegularExpression::CaseInsensitiveOption);
    return re;
}

/// `name.r00`, `name.r01` — the old scheme, where the *first* volume is
/// `name.rar` and carries no number at all. That asymmetry is the trap: sorting
/// the set by name puts `name.r00` first and `name.rar` last.
const QRegularExpression& reOldRar()
{
    static const QRegularExpression re(QStringLiteral(R"(^(.*)\.r(\d{2,3})$)"),
                                       QRegularExpression::CaseInsensitiveOption);
    return re;
}

/// `name.7z.001`, `name.zip.001` — a container split by number.
const QRegularExpression& reNumbered()
{
    static const QRegularExpression re(
        QStringLiteral(R"(^(.*\.(?:7z|zip|rar|tar|tar\.gz|tar\.bz2|tar\.xz))\.(\d{3,})$)"),
        QRegularExpression::CaseInsensitiveOption);
    return re;
}

/// Single-file archives.
const QRegularExpression& reSingle()
{
    static const QRegularExpression re(
        QStringLiteral(R"(^(.*)\.(?:rar|zip|7z|tar|tgz|tar\.gz|tar\.bz2|tar\.xz)$)"),
        QRegularExpression::CaseInsensitiveOption);
    return re;
}

struct Volume {
    QString path;
    int index = 0;      ///< position within the set; lowest opens it
    int first = 0;      ///< index the scheme's opening volume carries
};

} // namespace

bool UsenetUnpacker::isArchiveVolume(const QString& fileName)
{
    return volumePositionOf(fileName).index >= 0;
}

UsenetUnpacker::VolumePosition UsenetUnpacker::volumePositionOf(const QString& fileName)
{
    if (auto m = rePartRar().match(fileName); m.hasMatch())
        return {m.captured(1).toLower(), m.captured(2).toInt(), 1};

    if (auto m = reOldRar().match(fileName); m.hasMatch()) {
        // Offset by one so this can never tie with the bare .rar below, which is
        // volume zero of the same set.
        return {m.captured(1).toLower(), m.captured(2).toInt() + 1};
    }

    if (auto m = reNumbered().match(fileName); m.hasMatch())
        return {m.captured(1).toLower(), m.captured(2).toInt(), 1};

    if (auto m = reSingle().match(fileName); m.hasMatch()) {
        // Volume zero: for the .r00 scheme this is the real first volume, and
        // for a lone .zip it is the only one.
        return {m.captured(1).toLower(), 0};
    }

    return {};
}

QList<ArchiveSet> UsenetUnpacker::findArchiveSets(const QString& dir)
{
    QHash<QString, QList<Volume>> sets;   // set key -> volumes

    const QFileInfoList entries = QDir(dir).entryInfoList(QDir::Files | QDir::NoDotAndDotDot,
                                                          QDir::Name);
    for (const QFileInfo& fi : entries) {
        const VolumePosition pos = volumePositionOf(fi.fileName());
        if (pos.index >= 0)
            sets[pos.baseName].append({fi.absoluteFilePath(), pos.index, pos.first});
    }

    QList<ArchiveSet> result;
    for (auto it = sets.constBegin(); it != sets.constEnd(); ++it) {
        QList<Volume> volumes = it.value();
        std::sort(volumes.begin(), volumes.end(),
                  [](const Volume& a, const Volume& b) { return a.index < b.index; });

        ArchiveSet set;
        set.baseName = it.key();
        set.firstVolume = volumes.first().path;
        // Above the opening index, never below: some posters count from .000.
        set.headless = volumes.first().index > volumes.first().first;
        for (const Volume& v : volumes)
            set.volumes.append(v.path);
        result.append(std::move(set));
    }

    // Stable order so a log or a test reads the same way twice.
    std::sort(result.begin(), result.end(),
              [](const ArchiveSet& a, const ArchiveSet& b) { return a.baseName < b.baseName; });
    return result;
}

UsenetUnpacker::Result UsenetUnpacker::unpack(const QString& sourceDir, const QString& destDir,
                                              const QString& password,
                                              const QSet<QString>& skipFirstVolumes,
                                              const QString& externalTool)
{
    Options options;
    if (!password.isEmpty())
        options.passwords.append(password);
    options.skipFirstVolumes = skipFirstVolumes;
    options.externalTool = externalTool;
    return unpackAll(sourceDir, destDir, options);
}

UsenetUnpacker::Result UsenetUnpacker::unpackAll(const QString& sourceDir, const QString& destDir,
                                                 const Options& options)
{
    Result result;

    QStringList passwords;
    for (const QString& pw : options.passwords) {
        if (!pw.isEmpty() && !passwords.contains(pw))
            passwords.append(pw);
    }

    QList<ArchiveSet> sets;
    for (const ArchiveSet& set : findArchiveSets(sourceDir)) {
        if (!set.headless) {
            sets.append(set);
            continue;
        }
        // Opening it mid-set only yields "file split across volumes", which
        // used to fail a release whose real payload sat right beside it.
        logUsenetWarning(QStringLiteral("Usenet: \"%1\" has no first volume; not unpacking "
                                        "its %2 volume(s)")
                             .arg(argStr(QFileInfo(set.firstVolume).fileName()),
                                  argStr(set.volumes.size())));
        result.headlessVolumes += set.volumes;
    }

    if (sets.isEmpty()) {
        result.ok = true;
        result.nothingToDo = true;
        // direct unpack may still have left archives inside its output
        if (options.nestedDepth > 0 && !options.nestedSeeds.isEmpty())
            unpackNested(options.nestedSeeds, options, result);
        if (cancelled()) {
            result.error = QObject::tr("Cancelled");
            result.ok = false;
        }
        return result;
    }

    QDir().mkpath(destDir);
    bool allOk = true;
    int setIndex = 0;
    m_onlyEntries = options.onlyEntries;

    for (const ArchiveSet& set : sets) {
        if (cancelled()) {
            result.error = QObject::tr("Cancelled");
            allOk = false;
            break;
        }
        if (options.skipFirstVolumes.contains(set.firstVolume)) {
            ++setIndex;
            continue;   // already extracted while the download ran
        }
        if (m_progress) {
            m_progress(sets.size() > 1 ? setIndex * 100 / sets.size() : 0,
                       QFileInfo(set.firstVolume).fileName());
        }
        ++setIndex;

        const SetOutcome outcome = extractSet(set, destDir, passwords, options.externalTool, result);
        if (outcome == SetOutcome::Vetoed) {
            allOk = false;
            break;   // nothing after a refused set is extracted either
        }
        if (outcome == SetOutcome::Failed)
            allOk = false;
    }

    // A set that was found and produced nothing is a failure, never a success.
    //
    // This is the second half of the header-encrypted data-loss fix. Before it,
    // an archive that listed no members extracted no files, reported ok, and
    // handed the caller a consumedArchives list holding every volume — which
    // UsenetQueue then deleted, leaving a "Complete" download with nothing in
    // it. Even with ArchiveReader fixed, nothing downstream should depend on
    // that fix to stay safe.
    if (allOk && result.extractedFiles.isEmpty() && !result.consumedArchives.isEmpty()) {
        logUsenetWarning(QStringLiteral("Usenet: archive sets in \"%1\" produced no files")
                       .arg(sourceDir));
        result.consumedArchives.clear();
        result.error = QObject::tr("The archives produced no files");
        allOk = false;
    }

    m_onlyEntries.clear();
    if (allOk && options.nestedDepth > 0)
        unpackNested(result.extractedFiles + options.nestedSeeds, options, result);
    if (!result.vetoed.isEmpty())
        allOk = false;
    // was: a cancel inside the nested pass counted as unpacked
    if (allOk && cancelled()) {
        result.error = QObject::tr("Cancelled");
        allOk = false;
    }

    if (m_progress)
        m_progress(100, QString());

    result.ok = allOk;
    return result;
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

UsenetUnpacker::SetOutcome UsenetUnpacker::extractSet(const ArchiveSet& set, const QString& destDir,
                                                      const QStringList& passwords,
                                                      const QString& externalTool, Result& result)
{
    ArchiveReader reader;
    // libarchive tries every candidate itself (ZIP is all it decrypts)
    reader.setPassphrases(passwords);
    // the user chose entries of this set (hoster.md §6.1)
    const auto only = m_onlyEntries.constFind(QFileInfo(set.firstVolume).fileName().toLower());
    const bool filtered = only != m_onlyEntries.constEnd() && !only->isEmpty();
    if (filtered)
        reader.setEntryFilter([wanted = *only](const QString& path) { return wanted.contains(path); });
    // was: in the filter; the contents tap then still read and hashed the whole archive
    reader.setCancelCheck(m_cancelled);

    // The whole list, not just volume one. libarchive reads a set as one
    // stream over the files the caller hands it and never opens a sibling
    // volume by name, so opening on volume one stops at its end.
    const bool opened = reader.open(set.volumes);
    // the contents record hashes what this extraction reads (hoster.md §6.1)
    const auto tap = archiveContentsTap();
    reader.setContentsTap(tap.get());

    // Encryption is not a corrupt archive, and it must not be reported as
    // one. libarchive decrypts ZIP and nothing else, so every other
    // encrypted format arrives here having failed for a reason the user can
    // actually do something about.
    //
    // A header-encrypted set fails at open() with no entries at all; a
    // data-encrypted one opens, lists, and fails at the first read. Both
    // land in encryptionBlocked(), which is why this is one branch and not
    // two.
    if (!opened && !reader.encryptionBlocked()) {
        result.error = QObject::tr("Cannot open %1").arg(QFileInfo(set.firstVolume).fileName());
        return SetOutcome::Failed;
    }

    if (opened && !reader.encryptionBlocked()) {
        QStringList memberNames;
        for (int i = 0; i < reader.entryCount(); ++i) {
            if (reader.entryIsDir(i))
                continue;
            if (filtered && !only->contains(ArchiveReader::normalizedEntryPath(reader.entryName(i))))
                continue;
            memberNames.append(reader.entryName(i));
        }

        // Before a byte is written: a set carrying what the caller refuses is
        // not extracted, and neither is anything after it.
        if (m_veto) {
            const QStringList refused = m_veto(memberNames);
            if (!refused.isEmpty()) {
                result.vetoed += refused;
                result.error = QObject::tr("%1 contains unwanted files")
                                   .arg(QFileInfo(set.firstVolume).fileName());
                return SetOutcome::Vetoed;
            }
        }

        const bool extracted = reader.extractAll(destDir);
        if (cancelled()) {
            for (const QString& path : reader.extractedFiles())
                QFile::remove(path);
            result.error = QObject::tr("Cancelled");
            return SetOutcome::Failed;
        }
        if (extracted) {
            // was: every listed entry; a symlink or a name listed twice then failed the
            // publish of the whole release
            QStringList produced = reader.extractedFiles();
            produced.removeDuplicates();
            for (const QString& rejected : reader.rejectedEntries()) {
                logUsenetWarning(
                    QStringLiteral("Usenet: skipped unsafe archive member \"%1\" in \"%2\"")
                        .arg(rejected, QFileInfo(set.firstVolume).fileName()));
            }

            result.extractedFiles += produced;
            result.consumedArchives += set.volumes;
            if (tap)
                result.contents.append({tap, QFileInfo(set.firstVolume).fileName(),
                                        reader.hasEncryptedEntries() ? ArchiveReader::openingPassphrase(set.volumes, passwords)
                                                                     : QString()});

            logUsenet(QStringLiteral("Usenet: unpacked \"%1\" (%2 file(s))")
                        .arg(argStr(QFileInfo(set.firstVolume).fileName()),
                             argStr(produced.size())));
            return SetOutcome::Ok;
        }

        if (!reader.encryptionBlocked()) {
            result.error = QObject::tr("Extraction of %1 failed")
                               .arg(QFileInfo(set.firstVolume).fileName());
            return SetOutcome::Failed;
        }
        // Fell through: the read got as far as encrypted data. Nothing
        // libarchive wrote is usable.
        for (const QString& path : reader.extractedFiles())
            QFile::remove(path);
    }

    reader.setContentsTap(nullptr);
    const qsizetype before = result.extractedFiles.size();
    if (unpackEncrypted(set, destDir, passwords, externalTool, reader, result, filtered ? &*only : nullptr)) {
        // the tool writes everything: what was not chosen goes again
        if (filtered) {
            const QDir dest(destDir);
            for (qsizetype i = result.extractedFiles.size() - 1; i >= before; --i) {
                const QString path = result.extractedFiles.at(i);
                if (!only->contains(ArchiveReader::normalizedEntryPath(dest.relativeFilePath(path)))) {
                    QFile::remove(path);
                    result.extractedFiles.removeAt(i);
                }
            }
        }
        return SetOutcome::Ok;
    }
    return result.vetoed.isEmpty() ? SetOutcome::Failed : SetOutcome::Vetoed;
}

void UsenetUnpacker::unpackNested(QStringList seeds, const Options& options, Result& result)
{
    QStringList passwords;
    for (const QString& pw : options.passwords) {
        if (!pw.isEmpty() && !passwords.contains(pw))
            passwords.append(pw);
    }

    QSet<QString> done;   // first volumes already tried: an archive holding itself stops here
    for (int depth = 0; depth < options.nestedDepth && !seeds.isEmpty(); ++depth) {
        // only sets made entirely of extracted files; never the release's own volumes
        const QSet<QString> seedSet(seeds.cbegin(), seeds.cend());
        QSet<QString> dirs;
        for (const QString& f : std::as_const(seeds)) {
            if (isArchiveVolume(QFileInfo(f).fileName()))
                dirs.insert(QFileInfo(f).absolutePath());
        }

        QStringList next;
        for (const QString& dir : std::as_const(dirs)) {
            for (const ArchiveSet& set : findArchiveSets(dir)) {
                if (cancelled())
                    return;
                if (set.headless || done.contains(set.firstVolume))
                    continue;
                if (!std::ranges::all_of(set.volumes,
                                         [&](const QString& v) { return seedSet.contains(v); }))
                    continue;
                done.insert(set.firstVolume);

                // in place: next to the archive, so subfolders keep their meaning
                Result inner;
                const SetOutcome outcome =
                    extractSet(set, dir, passwords, options.externalTool, inner);
                if (outcome == SetOutcome::Vetoed) {
                    result.vetoed += inner.vetoed;
                    result.error = inner.error;
                    return;
                }
                if (outcome == SetOutcome::Failed || inner.extractedFiles.isEmpty()) {
                    // stays a plain file of the payload
                    logUsenetWarning(QStringLiteral("Usenet: nested archive \"%1\" not unpacked: %2")
                                         .arg(QFileInfo(set.firstVolume).fileName(),
                                              inner.error.isEmpty()
                                                  ? QStringLiteral("no files") : inner.error));
                    continue;
                }

                result.contents += inner.contents;
                for (const QString& v : set.volumes)
                    result.extractedFiles.removeAll(v);
                for (const QString& f : std::as_const(inner.extractedFiles)) {
                    if (!result.extractedFiles.contains(f))
                        result.extractedFiles.append(f);
                }
                result.consumedArchives += set.volumes;
                if (result.usedPassword.isEmpty())
                    result.usedPassword = inner.usedPassword;
                ++result.nestedSets;
                next += inner.extractedFiles;
            }
        }
        seeds = next;
    }
}

bool UsenetUnpacker::unpackEncrypted(const ArchiveSet& set, const QString& destDir,
                                     const QStringList& passwords, const QString& externalTool,
                                     const ArchiveReader& reader, Result& result,
                                     const QSet<QString>* only)
{
    const QString name = QFileInfo(set.firstVolume).fileName();
    result.encryptedUnsupported = true;

    ExternalUnpacker external(externalTool);
    if (!external.available()) {
        result.passwordRequired = true;
        result.error = QObject::tr("%1 is password-protected. Install 7-Zip or unrar so "
                                   "eMule can unpack it.").arg(name);
        return false;
    }

    if (passwords.isEmpty()) {
        // Running the tool with no password would only make it ask, and a
        // daemon has nobody to ask. Say what is missing instead.
        result.passwordRequired = true;
        result.error = QObject::tr("%1 is password-protected — set a password for this "
                                   "download to unpack it.").arg(name);
        return false;
    }

    const QString format = reader.formatName().isEmpty() ? QStringLiteral("archive")
                                                         : reader.formatName();
    if (reader.wrongPassphrase()) {
        // ZIP is the one format libarchive *can* decrypt, so saying it cannot
        // would be wrong here — the passphrase was refused. Worth retrying
        // through the tool anyway: it reads variants libarchive does not, and
        // its answer is what separates "wrong password" from "broken archive".
        logUsenet(QStringLiteral("Usenet: the password for \"%1\" was refused; asking %2")
                    .arg(name, external.toolName()));
    } else {
        logUsenet(QStringLiteral("Usenet: \"%1\" is encrypted %2, which libarchive cannot "
                               "decrypt; using %3")
                    .arg(name, format, external.toolName()));
    }

    // Each candidate in turn; only a refused passphrase moves on to the next.
    // The tool extracts into staging and hands over only on success, so a
    // wrong try leaves nothing behind.
    // members the libarchive scan listed (data-encrypted sets): the tool streams them out and
    // the contents record hashes them on the way (hoster.md §6.1)
    QList<ExternalUnpacker::Member> scanned;
    for (int i = 0; i < reader.entryCount(); ++i)
        if (!reader.entryIsDir(i))
            scanned.append({reader.entryName(i), qint64(reader.entrySize(i))});
    const auto wanted = [only](const QString& path) { return !only || only->contains(path); };
    std::shared_ptr<ArchiveContentsTap> contentsTap;

    ExternalUnpacker::Result outcome;
    QString tried;
    for (const QString& pw : passwords) {
        tried = pw;
        if (auto tap = archiveContentsTap()) {
            // header-encrypted: only 7-Zip lists with sizes, and only with the password
            QString listError;
            const QList<ExternalUnpacker::Member> members =
                !scanned.isEmpty() ? scanned
                : external.toolKind() == ExternalUnpacker::Kind::SevenZip ? external.listMembers(set.volumes, pw, listError)
                                                                          : QList<ExternalUnpacker::Member>{};
            if (!members.isEmpty()) {
                outcome = external.extractStreamed(set.volumes, destDir, pw, members, wanted, tap.get());
                if (outcome.ok()) {
                    contentsTap = tap;
                    break;
                }
                if (outcome.outcome == ExternalUnpacker::Outcome::WrongPassword)
                    continue;
                // a listing that did not match the output: the plain way, no record
                logUsenet(QStringLiteral("Usenet: \"%1\" streamed out of order; extracting it plainly").arg(name));
            }
        }
        outcome = external.extract(set.volumes, destDir, pw);
        if (outcome.outcome != ExternalUnpacker::Outcome::WrongPassword)
            break;
        for (const QString& path : outcome.extractedFiles)
            QFile::remove(path);
    }
    if (passwords.size() > 1 && outcome.ok())
        logUsenet(QStringLiteral("Usenet: \"%1\" opened with password %2 of %3")
                      .arg(argStr(name), argStr(passwords.indexOf(tried) + 1), argStr(passwords.size())));

    for (const QString& rejected : outcome.rejectedEntries) {
        logUsenetWarning(QStringLiteral("Usenet: skipped unsafe archive member \"%1\" in \"%2\"")
                       .arg(rejected, name));
    }

    if (outcome.ok() && outcome.extractedFiles.isEmpty()) {
        // Exit 0 and nothing on disk. The unpack()-level guard would catch this
        // only when *every* set came up empty; per set, one empty set beside a
        // good one would still put its volumes on the delete list.
        result.error = QObject::tr("%1 produced no files").arg(name);
        return false;
    }

    if (outcome.ok() && m_veto) {
        // Asked afterwards: listing an encrypted set first would be a second
        // decrypting pass through the tool. What it wrote goes instead.
        QStringList names;
        for (const QString& path : outcome.extractedFiles)
            names.append(QFileInfo(path).fileName());
        const QStringList refused = m_veto(names);
        if (!refused.isEmpty()) {
            for (const QString& path : outcome.extractedFiles)
                QFile::remove(path);
            result.vetoed += refused;
            result.error = QObject::tr("%1 contains unwanted files").arg(name);
            return false;
        }
    }

    if (outcome.ok()) {
        result.extractedFiles += outcome.extractedFiles;
        result.consumedArchives += set.volumes;
        result.usedPassword = tried;
        if (contentsTap)
            result.contents.append({contentsTap, name, tried});
        logUsenet(QStringLiteral("Usenet: unpacked \"%1\" with %2 (%3 file(s))")
                    .arg(argStr(name), argStr(external.toolName()),
                         argStr(outcome.extractedFiles.size())));
        return true;
    }

    // Only a passphrase problem may ask the user for a password again. A tool
    // that crashed or ran out of disk is a different conversation, and offering
    // "Set Password…" for it sends the user chasing the wrong thing.
    if (outcome.outcome == ExternalUnpacker::Outcome::WrongPassword
        || reader.wrongPassphrase()) {
        result.passwordRequired = true;
        result.wrongPassword = true;
        result.error = passwords.size() > 1
                           ? QObject::tr("None of the %1 passwords opens %2.")
                                 .arg(passwords.size()).arg(name)
                           : QObject::tr("The password for %1 is wrong.").arg(name);
        return false;
    }

    result.error = outcome.error.isEmpty()
                       ? QObject::tr("Extraction of %1 failed").arg(name)
                       : outcome.error;
    return false;
}

} // namespace eMule::usenet
