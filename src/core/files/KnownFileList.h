#pragma once

/// @file KnownFileList.h
/// @brief Known file database — port of MFC CKnownFileList.
///
/// Manages known.met and cancelled.met persistence, hash-based lookup
/// of completed files. Thread-safe for read operations.

#include "files/DownloadHistory.h"
#include "prefs/DownloadCategory.h"
#include "utils/Types.h"

#include <QObject>
#include <QString>

#include <array>
#include <ctime>
#include <functional>
#include <memory>
#include <vector>
#include <unordered_map>
#include <unordered_set>

namespace eMule {

class KnownFile;
class FileDataIO;

// ---------------------------------------------------------------------------
// MD4Key — lightweight 16-byte hash wrapper for use as unordered_map key
// ---------------------------------------------------------------------------

struct MD4Key {
    std::array<uint8, 16> data{};

    MD4Key() = default;

    explicit MD4Key(const uint8* hash)
    {
        std::memcpy(data.data(), hash, 16);
    }

    friend bool operator==(const MD4Key& a, const MD4Key& b)
    {
        return a.data == b.data;
    }
};

} // namespace eMule

template <>
struct std::hash<eMule::MD4Key> {
    std::size_t operator()(const eMule::MD4Key& key) const noexcept
    {
        // MD4 hashes are already well-distributed; use first 8 bytes
        uint64_t val = 0;
        std::memcpy(&val, key.data.data(), sizeof(val));
        return static_cast<std::size_t>(val);
    }
};

namespace eMule {

// ---------------------------------------------------------------------------
// KnownFileList
// ---------------------------------------------------------------------------

class KnownFileList {
public:
    KnownFileList();
    ~KnownFileList();

    bool init(const QString& configDir);
    /// init() with known.met + cancelled.met read and parsed on a worker; the records go in on
    /// @p context's thread, then @p done(ok). save() does nothing until then.
    void initAsync(const QString& configDir, QObject* context, std::function<void(bool ok)> done);
    void save();
    void clear();
    void process();

    bool safeAddKFile(KnownFile* file);
    /// @p fresh was just rehashed because its record was one part hash short (a file
    /// of whole parts hashed before the boundary fix). Folds that record's statistics
    /// into @p fresh and deletes it; call before safeAddKFile(fresh).
    bool dropSupersededRecord(KnownFile* fresh);
    /// @p fresh is a new hash of the file behind @p old: it takes over the record,
    /// statistics included, and @p old is deleted. Unshare @p old first.
    bool replaceRecord(KnownFile* old, KnownFile* fresh);
    /// Forget @p old and delete it. Unshare it first. All-time totals keep its share.
    bool dropRecord(KnownFile* old);
    /// Drops records last seen before @p cutoff that are neither shared nor downloading.
    /// A record without a last-seen date (old MFC known.met) is stamped now instead.
    /// Returns how many went.
    int purgeUnseen(time_t cutoff);
    /// A date one DST hour off matches too; on FAT/exFAT (@p localTimeVolume) also a
    /// rounding step (sameFileDate()). An exact match still wins.
    KnownFile* findKnownFile(const QString& filename, time_t date, uint64 size,
                             bool localTimeVolume = false) const;
    KnownFile* findKnownFileByID(const uint8* hash) const;
    KnownFile* findKnownFileByPath(const QString& path) const;
    bool isKnownFile(const KnownFile* file) const;
    bool isFilePtrInList(const KnownFile* file) const;
    void remove(const KnownFile* file);

    /// The category list changed: every record to its new index (remapCategoryIndex()).
    /// @p skip: records renumbered elsewhere (the download queue still lists them).
    void remapCategories(const QHash<uint32, uint32>& oldToNew,
                         const std::function<bool(const KnownFile*)>& skip);

    void addCancelledFileID(const uint8* hash);
    bool isCancelledFileByID(const uint8* hash) const;

    [[nodiscard]] size_t count() const { return m_filesMap.size(); }
    /// RAM of the known files and the list's maps (estimate).
    [[nodiscard]] std::size_t memoryBytes() const;
    /// Every record. Main thread, as everything else here.
    void forEachFile(const std::function<void(const KnownFile*)>& callback) const
    {
        for (const auto& [key, file] : m_filesMap)
            callback(file);
    }

    uint64 totalTransferred = 0;
    uint32 totalRequested = 0;
    uint32 totalAccepted = 0;

    /// A record changed outside safeAddKFile(): save soon, not at the next interval.
    void markDirty();
    [[nodiscard]] bool isDirty() const { return m_dirtySince != 0; }

private:
    using Records = std::vector<std::unique_ptr<KnownFile>>;
    /// known_ed3k.met + known.met (or .bak) into @p out; any thread. False: damaged, no backup.
    static bool readKnownFiles(const QString& configDir, Records& out);
    /// What reading one .met file came to. Entries read before damage stay in @p out.
    enum class MetRead { Ok, Missing, Damaged };
    /// @p ed3kOnly: known_ed3k.met (root ahead of each record)
    static MetRead readKnownMet(const QString& filePath, bool ed3kOnly, Records& out);
    /// Lists @p records; a hash already listed keeps its first record.
    void takeRecords(Records records);

    std::unordered_map<MD4Key, KnownFile*> m_filesMap;
    /// Same records by file size, for findKnownFile(): a scan asks once per file on
    /// disk. Size never changes for a record, name and date may.
    std::unordered_multimap<uint64, KnownFile*> m_bySize;
    void indexBySize(KnownFile* file);
    void unindexBySize(const KnownFile* file);
    Ed2kCancelledFiles m_cancelled;   ///< cancelled.met
    uint32 m_lastSaveTime = 0;
    qint64 m_lastSavedBytes = 0;   ///< known.met as last encoded, reserved for the next
    uint32 m_dirtySince = 0;   ///< first unsaved record's time, 0 = clean
    QString m_configDir;
    bool m_loading = false;   ///< initAsync() read not back: no save
    PendingCategoryRemaps m_categoryRemaps;   ///< for the records not read yet
    /// memoryBytes(): the records as last walked, scaled to the count meanwhile
    mutable std::size_t m_walkedBytes = 0;
    mutable std::size_t m_walkedCount = 0;
    mutable uint64 m_walkedTick = 0;
    static constexpr uint64 kMemoryWalkMs = 60 * 1000;
    std::vector<std::array<uint8, 16>> m_cancelledWhileLoading;   ///< added before cancelled.met was back
    std::shared_ptr<int> m_life = std::make_shared<int>(0);   ///< a worker's post-back checks it
};

} // namespace eMule
