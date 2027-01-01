#include "pch.h"
/// @file SharedFileUpgrade.cpp
/// @brief Brings files shared by an older build up to date, once, in the background.

#include "files/SharedFileUpgrade.h"
#include "files/KnownFile.h"
#include "media/MediaInfo.h"
#include "prefs/Preferences.h"
#include "transfer/UploadDiskIOThread.h"
#include "utils/DiskLoadLimiter.h"
#include "utils/HashReads.h"
#include "utils/Log.h"
#include "utils/ShutdownFlag.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QPointer>
#include <QRandomGenerator>
#include <QThread>
#include <QThreadPool>

#include <algorithm>

namespace eMule {

namespace {

struct Step {
    uint32 version;
    uint32 work;
    bool (*concerns)(const KnownFile&);   ///< no disk; the others are only stamped
};

bool anyFile(const KnownFile&) { return true; }

bool mediaFile(const KnownFile& f)
{
    return isGatedMediaExtension(f.fileName()) || f.hasMetaDataTags();
}

// Never change or reuse a line: records with every older stamp are around.
// New work: a Work flag, its read in startBatch(), and KnownFile::applyMetaData stamps new files.
constexpr Step kSteps[] = {
    {1, SharedFileUpgrade::MediaInfo, anyFile},     // never read
    {2, SharedFileUpgrade::MediaInfo, anyFile},     // misnamed containers are read
    {3, SharedFileUpgrade::MediaInfo, anyFile},     // Ogg video
    {4, SharedFileUpgrade::MediaInfo, mediaFile},   // audio languages (#360)
    {5, SharedFileUpgrade::MediaInfo, mediaFile},   // subtitle languages (#360)
};
static_assert(std::ranges::is_sorted(kSteps, {}, &Step::version));
static_assert(std::ranges::rbegin(kSteps)->version == kSharedFileVersion);

/// Files per job: a job per file of a big share would only cost
constexpr std::size_t kBatch = 32;

} // namespace

SharedFileUpgrade::SharedFileUpgrade(std::function<KnownFile*(const MD4Key&)> find,
                                     std::function<void()> finished, QObject* parent)
    : QObject(parent)
    , m_find(std::move(find))
    , m_finished(std::move(finished))
{
    // random: machines started together (NAS, power cut) don't all read at once
    using std::chrono::milliseconds;
    const auto spread = static_cast<quint32>(milliseconds(kStartSpread).count());
    m_startAt.setRemainingTime(milliseconds(kStartDelay)
                               + milliseconds(QRandomGenerator::global()->bounded(spread)));
}

uint32 SharedFileUpgrade::workFor(const KnownFile& file)
{
    uint32 work = None;
    for (const Step& s : kSteps)
        if (s.version > file.upgradeVersion() && s.concerns(file))
            work |= s.work;
    return work;
}

int SharedFileUpgrade::diskLoad()
{
    return std::max(1, thePrefs.hashingDiskLoad() / 2);
}

void SharedFileUpgrade::add(KnownFile& file)
{
    if (!file.needsUpgrade())
        return;
    if (workFor(file) == None) {
        file.setUpgradeVersion(kSharedFileVersion);
        return;
    }
    if (!thePrefs.upgradeSharedFiles())
        return;
    const QString path = file.filePath();
    Drive& drive = m_drives[UploadDiskIOThread::driveOf(path)];
    drive.queue.push_back({path, MD4Key(file.fileHash())});
    drive.sorted = false;
}

void SharedFileUpgrade::step()
{
    if (m_drives.empty() || !m_startAt.hasExpired() || shuttingDown())
        return;
    if (!m_told) {
        m_told = true;
        logInfo(QStringLiteral("Reading the media info of %1 shared files again, once after an update "
                               "(version %2, at most %3 % disk load)")
                    .arg(left()).arg(kSharedFileVersion).arg(diskLoad()));
    }
    for (auto it = m_drives.begin(); it != m_drives.end();) {
        if (!it->second.busy)
            startBatch(it->first, it->second);
        it = it->second.busy ? std::next(it) : m_drives.erase(it);
    }
    if (!m_drives.empty())
        return;
    logInfo(QStringLiteral("Media info of %1 shared files read again").arg(m_done));
    m_done = 0;
    m_told = false;
    if (m_finished)
        m_finished();
}

int SharedFileUpgrade::left() const
{
    std::size_t n = 0;
    for (const auto& [name, drive] : m_drives)
        n += drive.queue.size();
    return static_cast<int>(n);
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void SharedFileUpgrade::startBatch(const QString& name, Drive& drive)
{
    if (!drive.sorted) {
        // files of one folder lie together on disk; taken from the back
        std::ranges::sort(drive.queue, std::ranges::greater{}, &Item::path);
        drive.sorted = true;
    }
    std::vector<Item> batch;
    while (!drive.queue.empty() && batch.size() < kBatch) {
        Item item = std::move(drive.queue.back());
        drive.queue.pop_back();
        // Looked up again: gone, moved or read meanwhile
        const KnownFile* file = m_find(item.key);
        if (file && file->needsUpgrade() && file->filePath() == item.path)
            batch.push_back(std::move(item));
    }
    if (batch.empty())
        return;
    drive.busy = true;
    HashReads::drivePool(batch.front().path, HashReads::Use::Upgrade)
        ->start([self = QPointer(this), name, batch = std::move(batch)] {
        DiskLoadLimiter::lowerThisThread();
        const HashReads::Scope reading;   // left behind when the core stops
        DiskLoadLimiter::Hooks hooks;
        hooks.percent = &SharedFileUpgrade::diskLoad;
        DiskLoadLimiter limiter(std::move(hooks));
        std::vector<KnownFile::MetaDataRead> reads;
        reads.reserve(batch.size());
        for (const Item& item : batch) {
            if (shuttingDown())
                return;   // read at the next start
            QElapsedTimer busy;
            qint64 busyNs = 0;
            {
                limiter.setFile(item.path);
                const DiskLoadLimiter::Read timed(limiter);
                busy.start();
                reads.push_back(KnownFile::readMetaData(item.path));
                busyNs = busy.nsecsElapsed();
            }
            waitOut(busyNs);
        }
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, name, batch, reads = std::move(reads)] {
            if (!self)
                return;
            for (std::size_t i = 0; i < batch.size(); ++i) {
                KnownFile* file = self->m_find(batch[i].key);
                if (!file || file->filePath() != batch[i].path)
                    continue;   // gone or moved: the read is of another file
                file->applyMetaData(reads[i]);
                ++self->m_done;
            }
            if (const auto it = self->m_drives.find(name); it != self->m_drives.end())
                it->second.busy = false;
            self->step();
        });
    });
}

void SharedFileUpgrade::waitOut(qint64 busyNs)
{
    const int percent = diskLoad();
    qint64 leftMs = (busyNs * (100 - percent) / percent - DiskLoadLimiter::kMaxPauseNs) / 1'000'000;
    for (; leftMs > 0 && !shuttingDown(); leftMs -= 100)
        QThread::msleep(static_cast<unsigned long>(std::min<qint64>(leftMs, 100)));
}

} // namespace eMule
