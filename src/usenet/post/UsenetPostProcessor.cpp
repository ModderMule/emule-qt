/// @file UsenetPostProcessor.cpp
/// @brief verify → repair → rename → unpack → stage, in that order and on one thread.

#include "post/UsenetPostProcessor.h"

#include "post/Par2NameIndex.h"
#include "post/UsenetDeobfuscate.h"
#include "post/UsenetReleaseChecks.h"
#include "post/UsenetUnpacker.h"
#include "archive/ArchiveContentsHook.h"
#include "prefs/Preferences.h"
#include "queue/UsenetQueueItem.h"
#include "utils/Log.h"
#include "utils/PathUtils.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>

namespace eMule::usenet {

namespace {

/// Where the unpacker writes, inside the item's own scratch folder. Underscored
/// so it cannot collide with a release that happens to contain a directory of
/// its own, and inside workDir so a failed job leaves nothing behind after the
/// queue removes the item directory.

/// Every PAR2 packet begins with this (par2fileformat.cpp:25), so a file that
/// starts with it is a par2 file whatever it is called.
constexpr char kPar2Magic[] = "PAR2\0PKT";
constexpr int kPar2MagicLen = 8;

[[nodiscard]] bool looksLikePar2(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    return f.read(kPar2MagicLen) == QByteArray(kPar2Magic, kPar2MagicLen);
}

/// The recovery set a par2 file belongs to, from its first readable packet: magic, length,
/// MD5, set id. Empty when none is found.
[[nodiscard]] QByteArray par2SetId(const QString& path)
{
    constexpr qsizetype kIdAt = 32;
    constexpr qsizetype kIdLen = 16;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    // damaged at its start: a later packet names it as well
    const QByteArray head = f.read(256 * 1024);
    const qsizetype at = head.indexOf(QByteArray(kPar2Magic, kPar2MagicLen));
    return at < 0 || at + kIdAt + kIdLen > head.size() ? QByteArray() : head.mid(at + kIdAt, kIdLen);
}

/// One recovery set of the release.
struct Par2Set {
    QByteArray id;
    QStringList files;
    QString index;             ///< the file handed to par2
    QSet<QString> covered;     ///< bare names of its recoverable files
    qint64 bytes = 0;          ///< what they add up to
};

/// @p par2Files by set, the one that covers most first: it decides about the release.
[[nodiscard]] QList<Par2Set> par2SetsOf(const QStringList& par2Files, const QString& dir)
{
    QList<Par2Set> sets;
    QStringList unread;
    for (const QString& path : par2Files) {
        const QByteArray id = par2SetId(path);
        if (id.isEmpty()) {
            unread.append(path);
            continue;
        }
        const auto it = std::ranges::find(sets, id, &Par2Set::id);
        if (it != sets.end())
            it->files.append(path);
        else
            sets.append({id, {path}, {}, {}, 0});
    }
    if (sets.isEmpty() && !unread.isEmpty())
        sets.append({{}, unread, {}, {}, 0});   // par2 says what is wrong with it
    for (Par2Set& set : sets) {
        set.index = Par2Verifier::chooseIndexFile(set.files);
        if (sets.size() == 1)
            break;
        for (const Par2SetFile& f : Par2Verifier().listFiles(set.index, dir).files) {
            if (!f.recoverable)
                continue;
            set.covered.insert(QFileInfo(f.fileName).fileName());
            set.bytes += f.size;
        }
    }
    std::ranges::stable_sort(sets, std::ranges::greater{}, &Par2Set::bytes);
    return sets;
}

/// The par2 files of a release, by extension and then by content.
///
/// The content check is not redundant. A post that obfuscates the .par2
/// *subjects* as well leaves nothing with the extension: NzbFileInfo::isPar2()
/// is a substring test over the filename or the subject, so the queue never
/// recognises those files either, and such a release is today never verified,
/// never repaired and never unpacked — in silence. Nothing can fix that before
/// the bytes land, because you cannot fetch first a file you cannot identify;
/// once they have, the file says what it is.
[[nodiscard]] QStringList par2FilesIn(const QString& dir)
{
    QStringList result;
    QStringList hidden;
    const QFileInfoList entries = QDir(dir).entryInfoList(QDir::Files | QDir::NoDotAndDotDot,
                                                          QDir::Name);
    for (const QFileInfo& fi : entries) {
        if (fi.suffix().compare(QLatin1String("par2"), Qt::CaseInsensitive) == 0) {
            result.append(fi.absoluteFilePath());
            continue;
        }
        if (fi.size() >= kPar2MagicLen && looksLikePar2(fi.absoluteFilePath())) {
            logUsenet(QStringLiteral("Usenet: \"%1\" is a PAR2 file under another name")
                        .arg(fi.fileName()));
            hidden.append(fi.absoluteFilePath());
        }
    }
    if (hidden.isEmpty())
        return result;

    // libpar2 rejects an index not named *.par2 ("PAR2 error") and finds the
    // volumes by "<base>.*.par2", so give the hidden ones names of that shape, each
    // set its own. ".volN+0" keeps chooseIndexFile() on the index.
    QDir d(dir);
    QHash<QByteArray, QStringList> named;
    for (const QString& path : std::as_const(result))
        named[par2SetId(path)].append(path);
    QHash<QByteArray, QString> bases;
    const auto baseOf = [&](const QString& path) {
        const QByteArray id = par2SetId(path);
        if (const auto known = bases.constFind(id); known != bases.cend())
            return *known;
        static const QRegularExpression volTail(QStringLiteral("\\.vol\\d*[+-]\\d+$"),
                                                QRegularExpression::CaseInsensitiveOption);
        QString base;
        if (const QStringList siblings = named.value(id); !siblings.isEmpty()) {
            base = QFileInfo(Par2Verifier::chooseIndexFile(siblings)).completeBaseName();
            base.remove(volTail);
        } else {
            base = QFileInfo(path).fileName();
        }
        bases.insert(id, base);
        return base;
    };

    int vol = 0;
    for (const QString& path : std::as_const(hidden)) {
        const QString base = baseOf(path);
        QString target = d.filePath(base + QLatin1String(".par2"));
        while (QFile::exists(target))
            target = d.filePath(QStringLiteral("%1.vol%2+0.par2").arg(base).arg(vol++));

        if (QFile::rename(path, target)) {
            logUsenet(QStringLiteral("Usenet: named PAR2 file \"%1\" as \"%2\"")
                        .arg(QFileInfo(path).fileName(), QFileInfo(target).fileName()));
            result.append(target);
        } else {
            logUsenetWarning(QStringLiteral("Usenet: cannot rename PAR2 file \"%1\"; "
                                            "PAR2 will not read it").arg(path));
            result.append(path);
        }
    }
    return result;
}

/// Whether what a direct unpack produced is still on disk and the right size.
/// Cheap insurance: a half-deleted or truncated result must fall back to a real
/// unpack rather than be published as a finished release.
[[nodiscard]] bool directUnpackStillValid(const UsenetDirectUnpackResult& done)
{
    if (!done.ok || done.extracted.isEmpty())
        return false;
    for (const QString& path : done.extracted) {
        if (!QFileInfo::exists(path))
            return false;
    }
    return true;
}

/// Delete what par2 moved aside rather than deleted.
///
/// RenameTargetFiles() renames a damaged target to "<name>.1" and keeps it,
/// because we pass purgefiles=false -- and we pass false on purpose, since
/// par2's purge deletes RemoveParFiles() too and the queue's on-demand recovery
/// round would then reload a set that is gone. So the backups are ours to clear,
/// and they have to go before anything walks this folder: they are a
/// known-damaged copy of a payload file, and publishing one offers it to ED2K
/// peers as if it were the release.
///
/// Not routed through `consumed`: that list is "the originals", which the
/// cleanup preference is allowed to keep. These are par2's scratch, and
/// VerifyTargetFiles() has already proved the repaired file correct.
void removePar2Backups(const QStringList& backups)
{
    for (const QString& path : backups) {
        if (!QFile::exists(path))
            continue;
        if (QFile::remove(path))
            logUsenet(QStringLiteral("Usenet: removed PAR2 backup \"%1\"")
                        .arg(QFileInfo(path).fileName()));
        else
            logUsenetWarning(QStringLiteral("Usenet: cannot remove PAR2 backup \"%1\"").arg(path));
    }
}

/// Whether @p path is @p good with damage: of blocks spread over both, both @p size long,
/// most are the same. Blocks of one repeated byte (padding, a missing article) say nothing.
[[nodiscard]] bool isDamagedCopy(const QString& path, const QString& good, qint64 size)
{
    constexpr qint64 kBlock = 4096;
    constexpr qint64 kMaxBlocks = 64;
    QFile a(path);
    QFile b(good);
    if (size <= 0 || !a.open(QIODevice::ReadOnly) || !b.open(QIODevice::ReadOnly))
        return false;

    const auto uniform = [](const QByteArray& d) { return d.isEmpty() || d.count(d.front()) == d.size(); };
    const qint64 blocks = (size + kBlock - 1) / kBlock;
    const qint64 samples = std::min(blocks, kMaxBlocks);
    qint64 same = 0;
    qint64 different = 0;
    for (qint64 i = 0; i < samples; ++i) {
        const qint64 at = i * blocks / samples * kBlock;
        if (!a.seek(at) || !b.seek(at))
            return false;
        const QByteArray left = a.read(kBlock);
        const QByteArray right = b.read(kBlock);
        if (uniform(left) || uniform(right))
            continue;
        ++(left == right ? same : different);
    }
    // was: one equal block (a header) was enough, two mostly empty files counted as copies
    return same > different && same >= std::min<qint64>(4, (samples + 1) / 2);
}

/// Delete copies of a covered file that are sitting under some other name.
///
/// A repair does not overwrite what it repaired. When the damaged file carried
/// the *right* name par2 moves it aside as "<name>.1" and reports it, which
/// removePar2Backups() clears. When it carried an obfuscated one, par2 never
/// matched a target to it at all: it built the correct file from the blocks it
/// could read and left the original exactly where it was, unreported. The work
/// folder then holds the release twice, once good and once damaged, and
/// payloadFilesIn() would offer both to ED2K peers.
///
/// The rule is that a covered file is published under its covered name and
/// nowhere else. hash16k identifies an undamaged copy exactly; a damaged one
/// cannot be hashed into place — the damage may be *inside* the identity window,
/// which is the very reason it was never named — so a file of exactly a covered
/// file's length that holds mostly the same bytes counts too. The length alone
/// says nothing: the volumes of a second archive in the release have it as well.
/// @p keep: names other sets cover, the same bytes or not.
void removeStaleCopiesOfCoveredFiles(const QString& par2Path, const QString& dir, const QSet<QString>& keep)
{
    Par2Verifier verifier;
    const Par2FileList list = verifier.listFiles(par2Path, dir);
    if (!list.ok())
        return;

    QSet<QString> coveredNames;
    QMultiHash<qint64, QString> coveredBySize;
    Par2NameIndex names;
    names.setFiles(list.files);

    for (const Par2SetFile& f : list.files) {
        if (!f.recoverable)
            continue;
        const QString bare = QFileInfo(f.fileName).fileName();
        coveredNames.insert(bare);
        if (QFileInfo::exists(QDir(dir).filePath(bare)))
            coveredBySize.insert(f.size, bare);
    }
    if (coveredNames.isEmpty())
        return;

    // by identity, asked before a delete only: on macOS and Windows "Movie.rar" is the covered
    // "movie.rar", and a name may come in another Unicode form.
    // was: compared by name alone, the one good copy was deleted
    const auto isNamedFile = [&dir](const QSet<QString>& wanted, const QFileInfo& fi) {
        return std::ranges::any_of(wanted, [&](const QString& name) {
            return sameOnDisk(fi.absoluteFilePath(), QDir(dir).filePath(name));
        });
    };

    for (const QFileInfo& fi : QDir(dir).entryInfoList(QDir::Files | QDir::NoDotAndDotDot)) {
        if (coveredNames.contains(fi.fileName()) || keep.contains(fi.fileName()))
            continue;
        if (fi.suffix().compare(QLatin1String("par2"), Qt::CaseInsensitive) == 0)
            continue;
        if (fi.size() >= kPar2MagicLen && looksLikePar2(fi.absoluteFilePath()))
            continue;

        QString of = names.matchFile(fi.absoluteFilePath(), fi.size());
        if (of.isEmpty()) {
            for (const QString& bare : coveredBySize.values(fi.size())) {
                if (isDamagedCopy(fi.absoluteFilePath(), QDir(dir).filePath(bare), fi.size())) {
                    of = bare;
                    break;
                }
            }
        }
        if (of.isEmpty())
            continue;

        // Only when the good one is actually there. Otherwise this *is* the
        // file, merely misnamed, and deleting it would destroy the release.
        const QString good = QFileInfo(of).fileName();
        if (!QFileInfo::exists(QDir(dir).filePath(good)))
            continue;
        if (isNamedFile(coveredNames, fi) || isNamedFile(keep, fi))
            continue;

        if (QFile::remove(fi.absoluteFilePath())) {
            logUsenet(QStringLiteral("Usenet: removed \"%1\", a stale copy of \"%2\"")
                        .arg(fi.fileName(), good));
        }
    }
}

/// What is left in the work folder that could be the release itself.
///
/// The two exclusions are the same ones par2FilesIn() includes, and they have to
/// stay in step: recovery data is of no use to an ED2K peer, and a par2 file
/// posted under a name that hides it would otherwise be published as if it were
/// the movie.
///
/// A `.usenetpart` not in @p expectedNames is a leftover of the download (an empty
/// one beside its sealed file, say). One that is in there could not be renamed
/// when it was sealed: the release's own data, so it stays.
[[nodiscard]] QStringList payloadFilesIn(const QString& dir, const QStringList& expectedNames)
{
    QStringList result;
    const QFileInfoList entries = QDir(dir).entryInfoList(QDir::Files | QDir::NoDotAndDotDot,
                                                          QDir::Name);
    for (const QFileInfo& fi : entries) {
        if (fi.suffix().compare(QLatin1String("par2"), Qt::CaseInsensitive) == 0)
            continue;
        if (fi.size() >= kPar2MagicLen && looksLikePar2(fi.absoluteFilePath()))
            continue;
        if (fi.fileName().endsWith(Preferences::kUsenetPartSuffix, Qt::CaseInsensitive)
            && !expectedNames.contains(fi.fileName())) {
            logUsenet(QStringLiteral("Usenet: \"%1\" is a leftover of the download; not publishing it")
                        .arg(fi.fileName()));
            continue;
        }
        result.append(fi.absoluteFilePath());
    }
    return result;
}

/// What a verify says about the files the user skipped.
///
/// Judged on whole files, never on per-file block counts: par2 credits a block
/// to wherever its content turns up, so a damaged file whose lost block exists
/// elsewhere could read as short of nothing and be published unrepaired.
struct SkippedJudgement {
    bool onlySkipped = false;   ///< every incomplete file is a skipped one
    QList<int> needed;          ///< skipped files a repair of the rest needs
};

[[nodiscard]] SkippedJudgement judgeSkippedFiles(const Par2Result& check,
                                                 const UsenetPostJob& job)
{
    SkippedJudgement out;
    if (check.files.isEmpty())
        return out;   // no per-file detail, no opinion

    const auto key = [](const QString& name) {
        return sanitizeName(QFileInfo(name).fileName()).toCaseFolded();
    };
    QHash<QString, int> owner;
    for (const UsenetPostJob::SkippedFile& s : job.skippedFiles) {
        for (const QString& n : s.names)
            owner.insert(key(n), s.fileIndex);
    }

    QSet<int> matched;
    bool unexplained = false;
    bool absentUnexplained = false;
    for (const Par2FileStatus& f : check.files) {
        if (f.complete)
            continue;
        if (const auto it = owner.constFind(key(f.fileName)); it != owner.cend()) {
            matched.insert(*it);
            continue;
        }
        unexplained = true;
        if (!f.targetExists)
            absentUnexplained = true;
    }

    if (!unexplained) {
        out.onlySkipped = !matched.isEmpty();
        return out;
    }

    // Real damage. A skipped file posted under a name the set does not use
    // cannot be told from a lost one, so an absent file nothing names brings
    // every skipped file back: bytes are cheaper than a wrong verdict.
    for (const UsenetPostJob::SkippedFile& s : job.skippedFiles) {
        if (absentUnexplained || matched.contains(s.fileIndex))
            out.needed.append(s.fileIndex);
    }
    return out;
}

/// The .sfv files in @p payload that list none of the files published beside
/// them: the checksums of rar volumes nobody posted, say. Empty when dropping
/// them would leave nothing to publish.
QStringList orphanedSfvFiles(const QStringList& payload)
{
    constexpr qint64 kMaxSfvBytes = 1 << 20;

    QSet<QString> published;
    QStringList sfvFiles;
    for (const QString& path : payload) {
        const QFileInfo fi(path);
        if (fi.suffix().compare(QLatin1String("sfv"), Qt::CaseInsensitive) == 0)
            sfvFiles.append(path);
        else
            published.insert(fi.fileName().toLower());
    }
    if (published.isEmpty())
        return {};

    QStringList orphaned;
    for (const QString& path : std::as_const(sfvFiles)) {
        QFile f(path);
        if (f.size() > kMaxSfvBytes || !f.open(QIODevice::ReadOnly))
            continue;
        const QList<SfvEntry> entries = parseSfv(f.readAll());
        // Nothing parsed: not an sfv we understand, so not ours to judge.
        if (entries.isEmpty())
            continue;
        const bool listsPublished = std::ranges::any_of(entries, [&](const SfvEntry& e) {
            return published.contains(e.fileName.toLower());
        });
        if (!listsPublished)
            orphaned.append(path);
    }
    return orphaned;
}

} // namespace

void settlePar2Backups(const Par2Result& run, const QString& dir)
{
    if (run.ok()) {
        removePar2Backups(run.backupFiles);
        return;
    }
    // was: deleted after a failed rename pass, which repairs as well
    static const QRegularExpression tail(QStringLiteral("\\.\\d+$"));
    for (const QString& backup : run.backupFiles) {
        QString name = backup;
        name.remove(tail);
        if (name == backup || !QFile::exists(backup))
            continue;
        const bool good = std::ranges::any_of(run.files, [&](const Par2FileStatus& f) {
            return f.complete && sameOnDisk(name, QDir(dir).filePath(f.fileName));
        });
        if (good) {
            QFile::remove(backup);
            continue;
        }
        // what stands there is par2's unfinished target
        if ((QFile::exists(name) && !QFile::remove(name)) || !QFile::rename(backup, name))
            logUsenetWarning(QStringLiteral("Usenet: cannot restore \"%1\"").arg(name));
    }
}

QString par2SetName(const QString& par2Name)
{
    static const QRegularExpression tail(QStringLiteral("(\\.vol\\d*[+-]\\d+)?\\.par2$"),
                                         QRegularExpression::CaseInsensitiveOption);
    QString name = sanitizeName(QFileInfo(par2Name).fileName());
    name.remove(tail);
    return name.toCaseFolded();
}

QString describePostStage(PostStage stage)
{
    switch (stage) {
    case PostStage::Idle:      return QObject::tr("Idle");
    case PostStage::Verifying: return QObject::tr("Verifying");
    case PostStage::Repairing: return QObject::tr("Repairing");
    case PostStage::Unpacking: return QObject::tr("Unpacking");
    case PostStage::Staging:   return QObject::tr("Finishing");
    }
    return QObject::tr("Unknown");
}

QString uniqueDestination(const QString& dir, const QString& name)
{
    QDir d(dir);
    QString candidate = d.filePath(name);
    if (!QFile::exists(candidate))
        return candidate;

    const QFileInfo fi(name);
    const QString base = fi.completeBaseName();
    const QString suffix = fi.suffix().isEmpty() ? QString()
                                                 : QLatin1Char('.') + fi.suffix();
    for (int n = 1; n < 10000; ++n) {
        candidate = d.filePath(QStringLiteral("%1 (%2)%3").arg(base).arg(n).arg(suffix));
        if (!QFile::exists(candidate))
            return candidate;
    }
    return d.filePath(name + QStringLiteral(".dup"));
}

// ---------------------------------------------------------------------------

UsenetPostProcessor::UsenetPostProcessor(QObject* parent)
    : QObject(parent)
{
}

UsenetPostProcessor::~UsenetPostProcessor() = default;

void UsenetPostProcessor::requestStop()
{
    m_stopRequested = true;
}

void UsenetPostProcessor::process(const UsenetPostJob& job)
{
    // was: m_stopRequested reset here; a stop asked while this call was queued was lost
    const std::function<bool()> stopped = [this, &job] {
        return m_stopRequested.load() || (job.ticket && job.ticket->cancel.load());
    };

    UsenetPostResult result;
    result.itemId = job.itemId;
    if (stopped()) {
        result.message = QObject::tr("Cancelled");
        emit finished(result);
        return;
    }

    // Whether PAR2 rewrote any of the volumes, at any stage. Anything unpacked
    // from them while they were downloading came from bytes that no longer
    // exist, so it cannot be trusted.
    bool par2Repaired = false;

    const QStringList par2Files = par2FilesIn(job.workDir);
    const bool canVerify = job.par2Enabled && Par2Verifier::available() && !par2Files.isEmpty();

    // .sfv files a clean check has read; cleanup treats them like the par2 set.
    QStringList verifiedSfvFiles;

    // -- verify, and repair if we can -------------------------------------
    // The set that covers most decides. Another one that cannot be repaired is a warning
    // (user, 2026-12-22): the release is published all the same.
    const QList<Par2Set> sets = canVerify ? par2SetsOf(par2Files, job.workDir) : QList<Par2Set>();
    QSet<QString> coveredByAny;
    for (const Par2Set& set : sets)
        coveredByAny += set.covered;
    QList<UsenetPostJob::SetBlocks> shortExtras;
    QStringList goodIndexes;
    for (qsizetype n = 0; n < sets.size(); ++n) {
        const bool main = n == 0;
        const QString& index = sets.at(n).index;
        const QString setName = par2SetName(QFileInfo(index).fileName());
        const auto warn = [&](Par2Outcome outcome) {
            logUsenetWarning(QStringLiteral("Usenet: \"%1\": files of the PAR2 set \"%2\" are damaged and "
                                            "cannot be repaired (%3); they stay as they are")
                                 .arg(argStr(job.jobName), argStr(setName), argStr(describePar2Outcome(outcome))));
        };

        Par2Verifier verifier;
        verifier.setCancelCheck(stopped);

        if (job.renameEnabled) {
            // Before verify, not after. An obfuscated release verifies as
            // entirely missing until its real names are back, and the unpacker
            // cannot pick a first volume out of hex strings either.
            emitStage(job.itemId, PostStage::Verifying, 0, QObject::tr("Checking names"));
            verifier.setProgressCallback([&](int percent, const QString& file) {
                emitStage(job.itemId, PostStage::Verifying, percent, file);
            });
            const Par2Result renamed = verifier.rename(index, job.workDir);
            settlePar2Backups(renamed, job.workDir);
            // par2's rename pass repairs as a side effect: RenameTargetFiles()
            // lives inside `if (dorepair)`, so a renameonly run still rewrites
            // damaged data. The verify that follows then reports Clean, which
            // makes the *later* outcome useless as a "were the volumes touched"
            // signal — so record it here.
            par2Repaired = par2Repaired || renamed.outcome == Par2Outcome::Repaired;
            result.repaired = par2Repaired;
            result.blocksRepaired += renamed.repairedBlocks;
            if (renamed.renamedFiles > 0) {
                logUsenet(QStringLiteral("Usenet: recovered %1 filename(s) from PAR2")
                            .arg(renamed.renamedFiles));
            }
        }

        emitStage(job.itemId, PostStage::Verifying, 0, QString());
        verifier.setProgressCallback([&](int percent, const QString& file) {
            emitStage(job.itemId, PostStage::Verifying, percent, file);
        });

        Par2Result check = verifier.verify(index, job.workDir);
        if (main)
            result.par2Outcome = check.outcome;

        if (check.outcome == Par2Outcome::Cancelled) {
            result.message = QObject::tr("Cancelled");
            emit finished(result);
            return;
        }

        // A skipped file reads as missing. That alone is no damage; beside real
        // damage the repair needs it, and fetching it beats buying its blocks.
        bool onlySkippedMissing = false;
        if (!job.skippedFiles.isEmpty()
            && (check.outcome == Par2Outcome::NeedMoreBlocks
                || check.outcome == Par2Outcome::RepairPossible)) {
            const SkippedJudgement judged = judgeSkippedFiles(check, job);
            if (judged.onlySkipped) {
                onlySkippedMissing = true;
                if (main)
                    result.par2Outcome = Par2Outcome::Clean;
                logUsenet(QStringLiteral("Usenet: \"%1\" verified; only skipped files are absent")
                            .arg(job.itemId));
            } else if (check.outcome == Par2Outcome::NeedMoreBlocks && !judged.needed.isEmpty()
                       && (main || job.mayFetchMore)) {
                result.par2Outcome = Par2Outcome::NeedMoreBlocks;   // no verdict yet
                result.needsSkippedFiles = judged.needed;
                result.message = QObject::tr("The repair needs %n skipped file(s)", nullptr,
                                             int(judged.needed.size()));
                emit finished(result);
                return;
            }
        }

        if (!main && !onlySkippedMissing && check.outcome == Par2Outcome::NeedMoreBlocks) {
            int left = 0;
            for (const UsenetPostJob::SetBlocks& v : job.recoveryLeft)
                left += v.setName == setName ? v.blocks : 0;
            if (job.mayFetchMore && left >= check.blocksStillNeeded())
            {
                // two sets may share a name: one request, the larger; a later round asks again
                const auto same = std::ranges::find(shortExtras, setName, &UsenetPostJob::SetBlocks::setName);
                if (same == shortExtras.end())
                    shortExtras.append({setName, check.blocksStillNeeded()});
                else
                    same->blocks = std::max(same->blocks, check.blocksStillNeeded());
            }
            else
                warn(check.outcome);
            continue;
        }

        if (!onlySkippedMissing && check.outcome == Par2Outcome::NeedMoreBlocks) {
            // Not a failure. The queue skipped the recovery volumes on purpose;
            // this is the moment it finds out how many of them it actually needs.
            result.needsMoreBlocks = true;
            result.blocksNeeded = check.blocksStillNeeded();
            result.shortSets.append({setName, result.blocksNeeded});
            result.message = QObject::tr("Needs %n more recovery block(s)",
                                         nullptr, result.blocksNeeded);
            emit finished(result);
            return;
        }

        if (!onlySkippedMissing && check.outcome == Par2Outcome::RepairPossible) {
            emitStage(job.itemId, PostStage::Repairing, 0, QString());
            verifier.setProgressCallback([&](int percent, const QString& file) {
                emitStage(job.itemId, PostStage::Repairing, percent, file);
            });

            const Par2Result repaired = verifier.repair(index, job.workDir);
            settlePar2Backups(repaired, job.workDir);
            if (main)
                result.par2Outcome = repaired.outcome;
            par2Repaired = par2Repaired || repaired.outcome == Par2Outcome::Repaired;
            result.repaired = par2Repaired;
            result.blocksRepaired += repaired.repairedBlocks;

            if (!main && !repaired.ok() && repaired.outcome != Par2Outcome::Cancelled) {
                // it may have written some of them
                par2Repaired = true;
                result.repaired = true;
                warn(repaired.outcome);
                continue;
            }
            if (!repaired.ok()) {
                result.message = repaired.outcome == Par2Outcome::Cancelled
                    ? QObject::tr("Cancelled")
                    : QObject::tr("Repair failed: %1").arg(describePar2Outcome(repaired.outcome));
                emit finished(result);
                return;
            }
            logUsenet(QStringLiteral("Usenet: repaired \"%1\"").arg(job.itemId));
        } else if (!main && !onlySkippedMissing && !check.ok()) {
            warn(check.outcome);
            continue;
        } else if (!onlySkippedMissing && !check.ok()) {
            result.message = QObject::tr("Verification failed: %1")
                                 .arg(describePar2Outcome(check.outcome));
            emit finished(result);
            return;
        }

        goodIndexes.append(index);
    }
    // These sets are good now, so every file they cover is on disk under its own
    // name — and anything else that is a copy of one is a leftover of the
    // repair, not part of the release. After all sets: a later one names its files first.
    for (const QString& index : std::as_const(goodIndexes))
        removeStaleCopiesOfCoveredFiles(index, job.workDir, coveredByAny);
    if (!shortExtras.isEmpty()) {
        result.needsMoreBlocks = true;
        result.par2Outcome = Par2Outcome::NeedMoreBlocks;   // no verdict yet
        for (const UsenetPostJob::SetBlocks& set : std::as_const(shortExtras))
            result.blocksNeeded += set.blocks;
        result.shortSets = shortExtras;
        result.message = QObject::tr("Needs %n more recovery block(s)", nullptr, result.blocksNeeded);
        emit finished(result);
        return;
    }

    if (canVerify) {
        // checked above
    } else if (job.hasMissingSegments) {
        // The one case phase 3 got wrong: a short file used to be published and
        // offered to peers regardless. Without a usable recovery set there is
        // nothing to repair it with, so it is a failure and it is not shared.
        result.message = Par2Verifier::available()
            ? QObject::tr("Articles are missing and the release has no PAR2 files")
            : QObject::tr("Articles are missing and this build has no PAR2 support");
        emit finished(result);
        return;
    } else if (job.sfvEnabled) {
        // No PAR2 ran: none shipped, it is off, or this build has none. An .sfv
        // cannot repair anything, but it can refuse what arrived damaged.
        emitStage(job.itemId, PostStage::Verifying, 0, QObject::tr("Checking SFV"));
        const SfvCheck sfv = verifySfv(
            job.workDir, job.expectedNames,
            [&](int percent, const QString& file) {
                emitStage(job.itemId, PostStage::Verifying, percent, file);
            },
            stopped);

        if (sfv.outcome == SfvCheck::Outcome::Cancelled) {
            result.message = QObject::tr("Cancelled");
            emit finished(result);
            return;
        }
        if (!sfv.unposted.isEmpty()) {
            logUsenet(QStringLiteral("Usenet: the SFV lists file(s) this release never posted: %1")
                        .arg(describeFileList(sfv.unposted)));
        }
        if (sfv.outcome == SfvCheck::Outcome::NothingToCheck) {
            logUsenet(QStringLiteral("Usenet: the SFV of \"%1\" lists none of its files; not checked")
                        .arg(job.itemId));
        }
        if (sfv.outcome == SfvCheck::Outcome::Damaged) {
            // Extracted while downloading, from volumes now known to be bad.
            for (const UsenetDirectUnpackResult& done : job.directUnpacked) {
                for (const QString& path : done.extracted)
                    QFile::remove(path);
            }
            result.message = QObject::tr("SFV check failed: %n file(s) damaged (%1)", nullptr,
                                         int(sfv.damaged.size()))
                                 .arg(describeFileList(sfv.damaged));
            emit finished(result);
            return;
        }
        if (sfv.outcome == SfvCheck::Outcome::Clean) {
            logUsenet(QStringLiteral("Usenet: %1 file(s) passed the SFV check").arg(sfv.checked));
            verifiedSfvFiles = sfv.sfvFiles;
        }
    }

    // Skipped files a repair fetched back or rebuilt: checked, never published.
    for (const QString& name : job.discardAfterVerify) {
        const QString path = QDir(job.workDir).filePath(name);
        if (QFileInfo(path).isFile() && QFile::remove(path))
            logUsenet(QStringLiteral("Usenet: dropped skipped file \"%1\"").arg(name));
    }

    if (stopped()) {
        result.message = QObject::tr("Cancelled");
        emit finished(result);
        return;
    }

    // -- unpack -------------------------------------------------------------
    QStringList payload;
    QStringList consumed;

    if (job.unpackEnabled) {
        emitStage(job.itemId, PostStage::Unpacking, 0, QString());

        const QString unpackDir = QDir(job.workDir).filePath(QString(kUnpackDirName));

        // A repair rewrote the volumes, so anything extracted from them while
        // they were downloading came from bytes that no longer exist. Throw it
        // away and unpack the repaired set instead. A clean verify means the
        // volumes were right all along, and so is what came out of them.
        const bool volumesRewritten = par2Repaired || job.volumesRewritten;

        QSet<QString> skip;
        QStringList directPayload;
        QStringList directConsumed;
        for (const UsenetDirectUnpackResult& done : job.directUnpacked) {
            if (volumesRewritten || !directUnpackStillValid(done)) {
                for (const QString& path : done.extracted)
                    QFile::remove(path);
                continue;
            }
            skip.insert(done.firstVolume);
            // extracted while downloading: what the user did not choose goes now (hoster.md §6.1)
            const auto only = job.onlyEntries.constFind(QFileInfo(done.firstVolume).fileName().toLower());
            if (only != job.onlyEntries.constEnd() && !only->isEmpty()) {
                const QDir base(unpackDir);
                QStringList kept;
                for (const QString& path : done.extracted) {
                    if (only->contains(ArchiveReader::normalizedEntryPath(base.relativeFilePath(path))))
                        kept << path;
                    else
                        QFile::remove(path);
                }
                directPayload += kept;
                directConsumed += done.consumed;
                continue;
            }
            directPayload += done.extracted;
            directConsumed += done.consumed;
        }
        if (volumesRewritten && !job.directUnpacked.isEmpty()) {
            logUsenet(QStringLiteral("Usenet: discarding what was unpacked during the "
                                   "download; the release needed a repair"));
        }

        UsenetUnpacker unpacker;
        unpacker.setProgressCallback([&](int percent, const QString& file) {
            emitStage(job.itemId, PostStage::Unpacking, percent, file);
        });

        if (!job.unwantedExtensions.isEmpty()) {
            unpacker.setVeto([&job](const QStringList& names) {
                return unwantedFileNames(names, job.unwantedExtensions, job.mediaRelease);
            });
        }

        unpacker.setCancelCheck(stopped);

        UsenetUnpacker::Options unpackOptions;
        unpackOptions.passwords = QStringList{job.password} + job.extraPasswords;
        unpackOptions.skipFirstVolumes = skip;
        unpackOptions.externalTool = job.externalUnpacker;
        unpackOptions.nestedDepth = job.nestedDepth;
        unpackOptions.nestedSeeds = directPayload;
        unpackOptions.onlyEntries = job.onlyEntries;
        const auto unpacked = unpacker.unpackAll(job.workDir, unpackDir, unpackOptions);

        if (!unpacked.vetoed.isEmpty()) {
            // Nothing extracted from this release stays. The volumes do, so a
            // Resume that overrules the check unpacks it again from them.
            for (const QString& path : unpacked.extractedFiles)
                QFile::remove(path);
            for (const QString& path : std::as_const(directPayload))
                QFile::remove(path);
            result.unwantedFiles = unpacked.vetoed;
            result.message = QObject::tr("Contains unwanted files: %1")
                                 .arg(describeFileList(unpacked.vetoed));
            emit finished(result);
            return;
        }

        if (!unpacked.ok) {
            // Carried before the early return, or the GUI cannot tell a release
            // that needs a password from one that is simply broken.
            result.passwordRequired = unpacked.passwordRequired;
            result.wrongPassword = unpacked.wrongPassword;
            result.unpackOutcome = unpacked.passwordRequired ? UsenetUnpackOutcome::PasswordRequired
                                                             : UsenetUnpackOutcome::Failed;
            result.message = unpacked.error;
            emit finished(result);
            return;
        }

        // the contents records (hoster.md §6.1), hashed in the unpack's own read: now good
        unpacked.commitContents();
        for (const UsenetDirectUnpackResult& done : job.directUnpacked)
            if (done.contents && skip.contains(done.firstVolume))
                done.contents->commit(QFileInfo(done.firstVolume).fileName(), done.contentsPassword);

        if (unpacked.nothingToDo && directPayload.isEmpty()) {
            result.unpackOutcome = UsenetUnpackOutcome::NothingToUnpack;
            payload = payloadFilesIn(job.workDir, job.expectedNames);
        } else {
            result.unpackOutcome = UsenetUnpackOutcome::Unpacked;
            // A par2 rename between the download and here would stale the skip
            // key, so a set can be extracted twice over the same output. Both
            // lists then name it; de-duplicate rather than publish it twice.
            payload = directPayload;
            for (const QString& path : unpacked.extractedFiles) {
                if (!payload.contains(path))
                    payload.append(path);
            }
            consumed = directConsumed;
            for (const QString& path : unpacked.consumedArchives) {
                if (!consumed.contains(path))
                    consumed.append(path);
                payload.removeAll(path);   // a nested archive that was opened
            }
        }

        // A set with no first volume: dead weight beside a release posted
        // unpacked, the whole failure when it is all there is.
        if (!unpacked.headlessVolumes.isEmpty()) {
            for (const QString& path : unpacked.headlessVolumes)
                payload.removeAll(path);

            const bool hasPayload = std::ranges::any_of(payload, [](const QString& path) {
                const QString suffix = QFileInfo(path).suffix().toLower();
                return suffix != QLatin1String("sfv") && suffix != QLatin1String("nfo");
            });
            if (!hasPayload) {
                result.unpackOutcome = UsenetUnpackOutcome::Failed;
                result.message =
                    QObject::tr("The first volume of %1 is missing")
                        .arg(QFileInfo(unpacked.headlessVolumes.first()).completeBaseName());
                emit finished(result);
                return;
            }
            consumed += unpacked.headlessVolumes;
        }
    } else {
        payload = payloadFilesIn(job.workDir, job.expectedNames);
    }

    // Publishing nothing is never a success, and `consumed` is a delete list.
    //
    // Belt and braces over the same guard in UsenetUnpacker: the two failures
    // this catches — an archive that lists no members, and a payload that got
    // filtered away — reach here by different routes, and the consequence is the
    // same either way. A release that unpacked to nothing used to be marked
    // Complete with every volume deleted after it.
    if (payload.isEmpty() && !consumed.isEmpty()) {
        result.message = QObject::tr("Nothing could be published from this release");
        emit finished(result);
        return;
    }

    // The last look before publishing, over everything together: a set judged
    // alone may not have known the release was a movie, and a release with no
    // archives had no member list for anyone to judge.
    if (!job.unwantedExtensions.isEmpty()) {
        QStringList names;
        for (const QString& path : std::as_const(payload))
            names.append(QFileInfo(path).fileName());
        QStringList unwanted = unwantedFileNames(names, job.unwantedExtensions, job.mediaRelease);
        for (const QString& path : std::as_const(payload)) {
            if (isFakeMediaFile(path))
                unwanted.append(QFileInfo(path).fileName());
        }
        unwanted.removeDuplicates();

        if (!unwanted.isEmpty()) {
            // Extracted files go; downloaded ones are the release itself and stay.
            if (result.unpackOutcome == UsenetUnpackOutcome::Unpacked) {
                for (const QString& path : std::as_const(payload))
                    QFile::remove(path);
            }
            result.unwantedFiles = unwanted;
            result.message =
                QObject::tr("Contains unwanted files: %1").arg(describeFileList(unwanted));
            emit finished(result);
            return;
        }
    }

    // Recovery volumes are never payload. They exist to repair the release, and
    // that job is finished by the time we get here.
    consumed += par2Files;

    // A checked .sfv has done its job too: published, it offers ED2K peers a
    // checksum list for files they will mostly never see.
    for (const QString& sfv : std::as_const(verifiedSfvFiles)) {
        payload.removeAll(sfv);
        if (!consumed.contains(sfv))
            consumed.append(sfv);
    }

    // So has one that describes none of what is published: par2 did the
    // checking, or the files it lists were never posted.
    for (const QString& sfv : job.cleanupEnabled ? orphanedSfvFiles(payload) : QStringList{}) {
        logUsenet(QStringLiteral("Usenet: \"%1\" lists none of the published files; not publishing it")
                    .arg(QFileInfo(sfv).fileName()));
        payload.removeAll(sfv);
        if (!consumed.contains(sfv))
            consumed.append(sfv);
    }

    if (!job.cleanupEnabled) {
        // Publish everything instead of only what came out of the archives.
        for (const QString& path : consumed) {
            if (!payload.contains(path))
                payload.append(path);
        }
        consumed.clear();
    }

    if (stopped()) {
        result.message = QObject::tr("Cancelled");
        emit finished(result);
        return;
    }

    // -- deobfuscate ----------------------------------------------------------
    // After PAR2 and unpack, which give real names when they have them; this
    // only fires on a payload still named like noise.
    QHash<QString, QString> renames;
    if (job.deobfuscateEnabled) {
        renames = deobfuscatedNames(payload, job.jobName);
        for (auto it = renames.cbegin(); it != renames.cend(); ++it) {
            logUsenet(QStringLiteral("Usenet: obfuscated \"%1\" published as \"%2\"")
                          .arg(QFileInfo(it.key()).fileName(), it.value()));
        }
    }

    // -- stage --------------------------------------------------------------
    emitStage(job.itemId, PostStage::Staging, 0, QString());

    if (!stageForPublish(payload, job.destDir, result, renames, stopped)) {
        result.message = stopped() ? QObject::tr("Cancelled")
                                   : QObject::tr("Could not move the finished files into %1")
                                         .arg(job.destDir);
        emit finished(result);
        return;
    }

    result.consumed = consumed;
    result.success = true;
    if (job.ticket) {
        job.ticket->files = result.staged;
        job.ticket->consumed = consumed;
        job.ticket->staged = true;
    }
    emit finished(result);
}

void UsenetPostProcessor::unstage(const QList<UsenetStagedFile>& staged)
{
    for (const auto& [source, stagedPath, finalPath] : staged) {
        if (!QFile::exists(stagedPath))
            continue;
        // the copy ran, removing the source did not
        if (QFile::exists(source)) {
            QFile::remove(stagedPath);
            continue;
        }
        if (!QFile::rename(stagedPath, source))   // copies across volumes itself
            logUsenetWarning(QStringLiteral("Usenet: could not move \"%1\" back to %2").arg(stagedPath, source));
    }
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void UsenetPostProcessor::emitStage(const QString& itemId, PostStage stage, int percent,
                                    const QString& detail)
{
    emit stageChanged(itemId, int(stage), percent, detail);
}

bool UsenetPostProcessor::stageForPublish(const QStringList& files, const QString& destDir,
                                          UsenetPostResult& result,
                                          const QHash<QString, QString>& renames,
                                          const std::function<bool()>& stopped)
{
    if (destDir.isEmpty()) {
        logUsenetError(QStringLiteral("Usenet: no incoming directory configured"));
        return false;
    }
    QDir().mkpath(destDir);

    // was: left where they were, and lost: a retry looks in the work folder, the next
    // start's sweep deletes staged files nobody names
    const auto giveUp = [&result] {
        unstage(result.staged);
        result.staged.clear();
        return false;
    };

    int index = 0;
    for (const QString& source : files) {
        if (stopped())
            return giveUp();
        const QString name = renames.value(source, QFileInfo(source).fileName());
        const QString finalPath = uniqueDestination(destDir, name);
        const QString stagedPath = finalPath + QString(Preferences::kUsenetPartSuffix);

        QFile::remove(stagedPath);

        // rename first: within one filesystem this is instant and atomic. Across
        // volumes it fails, and the copy that follows is the reason this runs on
        // the post-processing thread rather than the daemon's.
        if (!QFile::rename(source, stagedPath)) {
            if (!QFile::copy(source, stagedPath)) {
                logUsenetError(QStringLiteral("Usenet: cannot place \"%1\" in %2").arg(name, destDir));
                return giveUp();
            }
            QFile::remove(source);
        }

        result.staged.append({source, stagedPath, finalPath});

        if (!files.isEmpty()) {
            emitStage(result.itemId, PostStage::Staging,
                      ++index * 100 / files.size(), name);
        }
    }
    return stopped() ? giveUp() : true;
}

} // namespace eMule::usenet
