#include "pch.h"
#include "AICHHashSet.h"
#include "SHAHash.h"
#include "app/AppContext.h"
#include "client/UpDownClient.h"
#include "files/PartFile.h"
#include "transfer/DownloadQueue.h"
#include "utils/DebugUtils.h"
#include "utils/HashReads.h"
#include "utils/Log.h"
#include "utils/Opcodes.h"
#include "utils/SafeFile.h"

#include <QFile>
#include <QMutexLocker>
#include <QSaveFile>

#include <algorithm>


namespace eMule {

// Trust thresholds (from original eMule source)
inline constexpr int kMinUniqueIPsToTrust = 10;
inline constexpr int kMinPercentageToTrust = 92;

// Static member definitions
QMutex AICHRecoveryHashSet::s_mutKnown2File;
QMutex AICHRecoveryHashSet::s_mutIndex;
QString AICHRecoveryHashSet::s_known2MetPath;
std::unordered_map<AICHHash, uint64> AICHRecoveryHashSet::s_storedHashes;
std::unordered_set<AICHHash> AICHRecoveryHashSet::s_savedThisSession;
std::vector<AICHRecoveryHashSet::RequestedData> AICHRecoveryHashSet::s_requestedData;

// ---------------------------------------------------------------------------
// AICHUntrustedHash
// ---------------------------------------------------------------------------

bool AICHUntrustedHash::addSigningIP(uint64 voter, bool testOnly)
{
    for (auto it = m_signingIPs.rbegin(); it != m_signingIPs.rend(); ++it) {
        if (*it == voter)
            return false;
    }
    if (!testOnly)
        m_signingIPs.push_back(voter);
    return true;
}

uint64 AICHUntrustedHash::voterKey(const Address& from)
{
    if (from.isIPv6()) {
        // toNetworkUint32() is 0 for every IPv6 peer: they all voted as one.
        const auto& bytes = from.ipv6Bytes();
        uint64 prefix = 0;
        for (std::size_t i = 0; i < 6; ++i)
            prefix = (prefix << 8) | bytes[i];
        return prefix | (uint64{1} << 63);
    }
    return from.toNetworkUint32() & 0x00F0FFFFu;   // network order: the top 20 bits
}

// ---------------------------------------------------------------------------
// AICHRecoveryHashSet — construction & basic ops
// ---------------------------------------------------------------------------

AICHRecoveryHashSet::AICHRecoveryHashSet(EMFileSize fileSize)
    : m_hashTree(0, true, PARTSIZE)
{
    if (fileSize != 0)
        setFileSize(fileSize);
}

void AICHRecoveryHashSet::setFileSize(EMFileSize size)
{
    m_hashTree.m_dataSize = size;
    m_hashTree.setBaseSize((size <= PARTSIZE) ? EMBLOCKSIZE : PARTSIZE);
}

void AICHRecoveryHashSet::setMasterHash(const AICHHash& hash, EAICHStatus newStatus)
{
    m_hashTree.m_hash = hash;
    m_hashTree.m_hashValid = true;
    setStatus(newStatus);
}

void AICHRecoveryHashSet::freeHashSet()
{
    m_hashTree.m_left.reset();
    m_hashTree.m_right.reset();
}

AICHHashAlgo* AICHRecoveryHashSet::getNewHashAlgo()
{
    return new ShaHasher();
}

bool AICHRecoveryHashSet::reCalculateHash(bool dontReplace)
{
    std::unique_ptr<AICHHashAlgo> algo(getNewHashAlgo());
    return m_hashTree.reCalculateHash(algo.get(), dontReplace);
}

bool AICHRecoveryHashSet::verifyHashTree(bool deleteBadTrees)
{
    std::unique_ptr<AICHHashAlgo> algo(getNewHashAlgo());
    return m_hashTree.verifyHashTree(algo.get(), deleteBadTrees);
}

void AICHRecoveryHashSet::untrustedHashReceived(const AICHHash& hash, uint32 fromIP)
{
    untrustedHashReceived(hash, Address::fromNetworkOrder(fromIP));
}

void AICHRecoveryHashSet::untrustedHashReceived(const AICHHash& hash, const Address& from)
{
    const uint64 fromIP = AICHUntrustedHash::voterKey(from);

    switch (m_status) {
    case EAICHStatus::Empty:
    case EAICHStatus::Untrusted:
    case EAICHStatus::Trusted:
        break;
    default:
        return;
    }

    // One vote per signer, whichever root it went to first. MFC only refused a
    // second root nobody had named yet; one that was already listed took the
    // signer a second time (srchybrid/SHAHashSet.cpp:937-956).
    for (auto& uh : m_untrustedHashes) {
        if (uh.m_hash != hash && !uh.addSigningIP(fromIP, true))
            return;
    }

    bool found = false;
    for (auto& uh : m_untrustedHashes) {
        if (uh.m_hash == hash) {
            uh.addSigningIP(fromIP, false);
            found = true;
            break;
        }
    }

    // Trust once given stays: the vote is recorded, the root is not re-opened. A
    // handful of dissenters could otherwise switch recovery off at will.
    if (m_status == EAICHStatus::Trusted && hasValidMasterHash()) {
        if (!found) {
            AICHUntrustedHash newEntry;
            newEntry.m_hash = hash;
            newEntry.addSigningIP(fromIP, false);
            m_untrustedHashes.push_back(std::move(newEntry));
        }
        return;
    }

    if (!found) {
        AICHUntrustedHash newEntry;
        newEntry.m_hash = hash;
        newEntry.addSigningIP(fromIP, false);
        m_untrustedHashes.push_back(std::move(newEntry));
    }

    // Evaluate trust
    int64 totalSigningIPs = 0;
    std::size_t mostTrustedIdx = 0;
    int64 mostTrustedIPs = 0;
    bool anyFound = false;

    for (std::size_t i = 0; i < m_untrustedHashes.size(); ++i) {
        const auto signings = static_cast<int64>(m_untrustedHashes[i].m_signingIPs.size());
        totalSigningIPs += signings;
        if (signings > mostTrustedIPs) {
            mostTrustedIPs = signings;
            mostTrustedIdx = i;
            anyFound = true;
        }
    }

    if (!anyFound || totalSigningIPs == 0)
        return;

    if (mostTrustedIPs >= kMinUniqueIPsToTrust
        && (100 * mostTrustedIPs) / totalSigningIPs >= kMinPercentageToTrust)
    {
        setStatus(EAICHStatus::Trusted);
        if (!hasValidMasterHash()
            || getMasterHash() != m_untrustedHashes[mostTrustedIdx].m_hash)
        {
            setMasterHash(m_untrustedHashes[mostTrustedIdx].m_hash, EAICHStatus::Trusted);
            freeHashSet();
        }
    } else {
        setStatus(EAICHStatus::Untrusted);
        if (!hasValidMasterHash()
            || getMasterHash() != m_untrustedHashes[mostTrustedIdx].m_hash)
        {
            setMasterHash(m_untrustedHashes[mostTrustedIdx].m_hash, EAICHStatus::Untrusted);
            freeHashSet();
        }
    }
}

bool AICHRecoveryHashSet::isPartDataAvailable(uint64 partStartPos, EMFileSize fileSize)
{
    if (!(m_status == EAICHStatus::Verified
          || m_status == EAICHStatus::Trusted
          || m_status == EAICHStatus::HashSetComplete))
        return false;

    auto partSize = static_cast<uint32>(std::min<uint64>(PARTSIZE, fileSize - partStartPos));
    for (uint64 pos = 0; pos < partSize; pos += EMBLOCKSIZE) {
        const AICHHashTree* node = m_hashTree.findExistingHash(
            partStartPos + pos, std::min<uint64>(EMBLOCKSIZE, partSize - pos));
        if (!node || !node->m_hashValid)
            return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Static configuration
// ---------------------------------------------------------------------------

void AICHRecoveryHashSet::setKnown2MetPath(const QString& path)
{
    QMutexLocker lock(&s_mutKnown2File);
    QMutexLocker index(&s_mutIndex);
    if (path != s_known2MetPath) {
        s_storedHashes.clear();   // positions belong to the old file
        s_savedThisSession.clear();
    }
    s_known2MetPath = path;
}

bool AICHRecoveryHashSet::hasKnown2MetPath()
{
    QMutexLocker lock(&s_mutIndex);   // set under both
    return !s_known2MetPath.isEmpty();
}

bool AICHRecoveryHashSet::isStored(const AICHHash& hash)
{
    // was: s_mutKnown2File, held by the AICH thread for a whole compaction
    QMutexLocker lock(&s_mutIndex);
    return s_storedHashes.contains(hash);
}

uint64 AICHRecoveryHashSet::addStoredAICHHash(const AICHHash& hash, uint64 filePos)
{
    QMutexLocker lock(&s_mutIndex);   // the caller holds s_mutKnown2File
    auto it = s_storedHashes.find(hash);
    if (it != s_storedHashes.end()) {
        if (filePos <= it->second)
            return 0; // older hash; ignore
        uint64 oldPos = it->second;
        it->second = filePos;
        return oldPos; // non-zero if old hash existed
    }
    s_storedHashes[hash] = filePos;
    return 0;
}

std::vector<AICHHash> AICHRecoveryHashSet::storedHashes()
{
    QMutexLocker lock(&s_mutIndex);
    std::vector<AICHHash> hashes;
    hashes.reserve(s_storedHashes.size());
    for (const auto& [hash, pos] : s_storedHashes)
        hashes.push_back(hash);
    return hashes;
}

bool AICHRecoveryHashSet::compactKnown2(const std::function<bool(const AICHHash&)>& keep,
                                        uint32& droppedSets, uint64& droppedBytes)
{
    droppedSets = 0;
    droppedBytes = 0;

    QMutexLocker lock(&s_mutKnown2File);
    if (s_known2MetPath.isEmpty())
        return false;

    struct Record {
        AICHHash hash;
        qint64 pos = 0;
        qint64 length = 0;
        bool keep = false;
    };
    std::vector<Record> records;
    qint64 fileSize = 0;
    try {
        SafeFile file;
        if (!file.open(s_known2MetPath, QIODevice::ReadOnly))
            return false;
        fileSize = file.length();
        if (fileSize < 1 || file.readUInt8() != kKnown2MetVersion)
            return false;
        while (file.position() < fileSize) {
            Record rec;
            rec.pos = file.position();
            rec.hash = AICHHash(file);
            const qint64 payload = static_cast<qint64>(file.readUInt32()) * kAICHHashSize;
            if (file.position() + payload > fileSize)
                return false;   // a torn record: the sync cuts those off, not us
            file.seek(payload, 1);   // SEEK_CUR
            rec.length = file.position() - rec.pos;
            records.push_back(rec);
        }
    } catch (const std::exception&) {
        return false;
    }

    // The newest record of a hash is the one in use (addStoredAICHHash keeps the
    // highest position); MFC zeroes the master of the older one for the next purge.
    const AICHHash zero;
    std::unordered_map<AICHHash, qint64> newest;
    for (const Record& rec : records)
        newest[rec.hash] = rec.pos;
    for (Record& rec : records) {
        rec.keep = rec.hash != zero && newest[rec.hash] == rec.pos
                   && (s_savedThisSession.contains(rec.hash) || keep(rec.hash));
        if (!rec.keep) {
            ++droppedSets;
            droppedBytes += static_cast<uint64>(rec.length);
        }
    }
    if (droppedSets == 0)
        return true;

    // A new file, swapped in whole: a crash leaves the old one or the new one.
    std::unordered_map<AICHHash, uint64> index;
    {
        QFile in(s_known2MetPath);
        QSaveFile out(s_known2MetPath);
        if (!in.open(QIODevice::ReadOnly) || !out.open(QIODevice::WriteOnly))
            return false;
        const char version = static_cast<char>(kKnown2MetVersion);
        bool ok = out.write(&version, 1) == 1;
        for (const Record& rec : records) {
            if (!ok)
                break;
            if (!rec.keep)
                continue;
            index[rec.hash] = static_cast<uint64>(out.pos());
            const QByteArray bytes = in.seek(rec.pos) ? in.read(rec.length) : QByteArray();
            ok = bytes.size() == rec.length && out.write(bytes) == rec.length;
        }
        in.close();   // Windows cannot replace a file that is still open
        if (!ok || !out.commit()) {
            out.cancelWriting();
            droppedSets = 0;
            droppedBytes = 0;
            return false;
        }
    }
    QMutexLocker indexLock(&s_mutIndex);
    s_storedHashes = std::move(index);
    return true;
}

// ---------------------------------------------------------------------------
// Pending recovery requests — MFC SHAHashSet.cpp:1001-1050
// ---------------------------------------------------------------------------

void AICHRecoveryHashSet::addClientAICHRequest(const RequestedData& request)
{
    s_requestedData.push_back(request);
}

void AICHRecoveryHashSet::clientAICHRequestFailed(UpDownClient* client)
{
    if (!client)
        return;

    // MFC SetReqFileAICHHash(NULL). requestAICHRecovery() picks among the sources that
    // reported our master hash, so clearing it is what keeps the failed client out of
    // the next draw — without it we would ask the same peer again, for ever.
    client->clearReqFileAICHHash();

    const RequestedData data = aichReqDetails(client);
    removeClientAICHRequest(client);

    if (data.client != client || !data.file || !theApp.downloadQueue)
        return;

    const auto& files = theApp.downloadQueue->files();
    if (std::find(files.begin(), files.end(), data.file) == files.end())
        return; // the download went away while the request was out

    qCDebug(lcEmuleGeneral, "AICH request failed, asking another client (file %s, part %u)",
            qUtf8Printable(data.file->fileName()), data.part);
    data.file->requestAICHRecovery(data.part);
}

void AICHRecoveryHashSet::removeClientAICHRequest(const UpDownClient* client)
{
    const auto it = std::find_if(s_requestedData.begin(), s_requestedData.end(),
                                 [client](const RequestedData& rd) { return rd.client == client; });
    if (it != s_requestedData.end())
        s_requestedData.erase(it);
}

bool AICHRecoveryHashSet::isClientRequestPending(const PartFile* file, uint16 part)
{
    return std::any_of(s_requestedData.begin(), s_requestedData.end(),
                       [file, part](const RequestedData& rd) {
                           return rd.file == file && rd.part == part;
                       });
}

AICHRecoveryHashSet::RequestedData AICHRecoveryHashSet::aichReqDetails(const UpDownClient* client)
{
    const auto it = std::find_if(s_requestedData.begin(), s_requestedData.end(),
                                 [client](const RequestedData& rd) { return rd.client == client; });
    return it != s_requestedData.end() ? *it : RequestedData{};
}

bool AICHRecoveryHashSet::isLargeFile() const
{
    return m_hashTree.m_dataSize > OLD_MAX_EMULE_FILE_SIZE;
}

// ---------------------------------------------------------------------------
// getPartHashes — extract part-level hashes from tree
// ---------------------------------------------------------------------------

bool AICHRecoveryHashSet::getPartHashes(std::vector<AICHHash>& result) const
{
    result.clear();
    if (m_status != EAICHStatus::HashSetComplete) {
        EMULE_ASSERT(false);
        return false;
    }

    const uint64 fileSize = m_hashTree.m_dataSize;
    const auto partCount = static_cast<uint32>((fileSize + PARTSIZE - 1) / PARTSIZE);
    if (partCount <= 1)
        return true; // No AICH part hashes for single-part files

    for (uint32 part = 0; part < partCount; ++part) {
        const uint64 partStartPos = static_cast<uint64>(part) * PARTSIZE;
        const auto partSize = static_cast<uint32>(
            std::min<uint64>(PARTSIZE, fileSize - partStartPos));
        const AICHHashTree* partTree = m_hashTree.findExistingHash(partStartPos, partSize);
        if (!partTree || !partTree->m_hashValid) {
            result.clear();
            EMULE_ASSERT(false);
            return false;
        }
        result.push_back(partTree->m_hash);
    }
    return true;
}

// ---------------------------------------------------------------------------
// findPartHash — find hash tree node for a given part
// ---------------------------------------------------------------------------

const AICHHashTree* AICHRecoveryHashSet::findPartHash(uint16 part)
{
    const uint64 fileSize = m_hashTree.m_dataSize;
    if (fileSize <= PARTSIZE)
        return &m_hashTree;

    const uint64 partStartPos = static_cast<uint64>(part) * PARTSIZE;
    const auto partSize = static_cast<uint32>(
        std::min<uint64>(PARTSIZE, fileSize - partStartPos));
    return m_hashTree.findHash(partStartPos, partSize);
}

// ---------------------------------------------------------------------------
// saveHashSet — persist to known2_64.met
// ---------------------------------------------------------------------------

bool AICHRecoveryHashSet::saveHashSet()
{
    if (m_status != EAICHStatus::HashSetComplete
        || !m_hashTree.m_hashValid
        || m_hashTree.m_dataSize == 0)
    {
        EMULE_ASSERT(false);
        return false;
    }

    const HashReads::Saving saving;   // before the lock: a worker left behind halts here
    QMutexLocker lock(&s_mutKnown2File);

    qint64 rollbackPos = 0;
    SafeFile file;
    if (!file.open(s_known2MetPath,
                   QIODevice::ReadWrite | QIODevice::Append)) {
        // Try creating the file
        if (!file.open(s_known2MetPath,
                       QIODevice::ReadWrite | QIODevice::NewOnly)) {
            qCWarning(lcEmuleGeneral, "Failed to open %s for writing",
                       qUtf8Printable(s_known2MetPath));
            return false;
        }
    }

    try {
        if (file.length() <= 0) {
            file.seek(0, 0);
            file.writeUInt8(kKnown2MetVersion);
        } else {
            file.seek(0, 0);
            const uint8 header = file.readUInt8();
            if (header != kKnown2MetVersion) {
                qCWarning(lcEmuleGeneral, "known2_64.met has wrong version");
                return false;
            }
        }

        // Check if already stored
        if (s_storedHashes.contains(m_hashTree.m_hash)) {
            qCDebug(lcEmuleGeneral, "AICH hashset already present in known2.met - %s",
                     qUtf8Printable(m_hashTree.m_hash.getString()));
            s_savedThisSession.insert(m_hashTree.m_hash);
            return true;
        }

        // Write hashset at end of file
        file.seek(0, 2); // SEEK_END
        const qint64 hashSetWritePos = file.position();
        rollbackPos = hashSetWritePos;
        m_hashTree.m_hash.write(file);

        // Calculate expected hash count
        uint32 hashCount = static_cast<uint32>(
            (PARTSIZE / EMBLOCKSIZE + (PARTSIZE % EMBLOCKSIZE != 0 ? 1u : 0u))
            * (m_hashTree.m_dataSize / PARTSIZE));
        if (m_hashTree.m_dataSize % PARTSIZE != 0) {
            const uint64 lastPartSize = m_hashTree.m_dataSize % PARTSIZE;
            hashCount += static_cast<uint32>(
                lastPartSize / EMBLOCKSIZE + (lastPartSize % EMBLOCKSIZE != 0 ? 1u : 0u));
        }

        file.writeUInt32(hashCount);

        if (!m_hashTree.writeLowestLevelHashes(file, 0, true, true))
            throw FileException("WriteLowestLevelHashes() failed");

        // A buffered append only meets a full disk here.
        file.commit(false);
        addStoredAICHHash(m_hashTree.m_hash, static_cast<uint64>(hashSetWritePos));
        s_savedThisSession.insert(m_hashTree.m_hash);
        qCDebug(lcEmuleGeneral, "Saved AICH hashset: %u hashes + 1 master", hashCount);
    } catch (const std::exception& ex) {
        qCWarning(lcEmuleGeneral, "Failed to save AICH hashset: %s", ex.what());
        // A half-written record would poison every later read of the file
        // (MFC SaveHashSet, srchybrid/SHAHashSet.cpp:757-768).
        file.close();
        if (rollbackPos > 0)
            QFile::resize(s_known2MetPath, rollbackPos);
        freeHashSet();
        return false;
    }

    freeHashSet();
    return true;
}

// ---------------------------------------------------------------------------
// loadHashSet — load from known2_64.met
// ---------------------------------------------------------------------------

bool AICHRecoveryHashSet::loadHashSet()
{
    if (m_status != EAICHStatus::HashSetComplete) {
        EMULE_ASSERT(false);
        return false;
    }
    if (!m_hashTree.m_hashValid || m_hashTree.m_dataSize == 0) {
        EMULE_ASSERT(false);
        return false;
    }

    QMutexLocker lock(&s_mutKnown2File);

    SafeFile file;
    if (!file.open(s_known2MetPath, QIODevice::ReadOnly)) {
        qCWarning(lcEmuleGeneral, "Failed to open %s for reading",
                   qUtf8Printable(s_known2MetPath));
        return false;
    }

    try {
        const uint8 header = file.readUInt8();
        if (header != kKnown2MetVersion) {
            qCWarning(lcEmuleGeneral, "known2_64.met has wrong version");
            return false;
        }

        const qint64 fileLength = file.length();

        // Try indexed lookup first
        bool useExpectedPos = true;
        uint64 expectedPos = 0;
        auto it = s_storedHashes.find(m_hashTree.m_hash);
        if (it == s_storedHashes.end() || static_cast<qint64>(it->second) >= fileLength) {
            useExpectedPos = false;
        } else {
            expectedPos = it->second;
        }

        while (file.position() < fileLength) {
            AICHHash currentHash;

            if (useExpectedPos) {
                const qint64 fallbackPos = file.position();
                file.seek(static_cast<qint64>(expectedPos), 0);
                currentHash.read(file);
                if (m_hashTree.m_hash != currentHash) {
                    // Index was stale, fall back to sequential scan
                    file.seek(fallbackPos, 0);
                    currentHash.read(file);
                }
                useExpectedPos = false;
            } else {
                currentHash.read(file);
            }

            if (m_hashTree.m_hash == currentHash) {
                // Found matching hashset — calculate expected hash count
                uint32 expectedCount = static_cast<uint32>(
                    (PARTSIZE / EMBLOCKSIZE + (PARTSIZE % EMBLOCKSIZE != 0 ? 1u : 0u))
                    * (m_hashTree.m_dataSize / PARTSIZE));
                if (m_hashTree.m_dataSize % PARTSIZE != 0) {
                    const uint64 lastPart = m_hashTree.m_dataSize % PARTSIZE;
                    expectedCount += static_cast<uint32>(
                        lastPart / EMBLOCKSIZE + (lastPart % EMBLOCKSIZE != 0 ? 1u : 0u));
                }

                const uint32 hashCount = file.readUInt32();
                if (hashCount != expectedCount) {
                    qCWarning(lcEmuleGeneral, "HashSet count mismatch: %u vs expected %u",
                               hashCount, expectedCount);
                    return false;
                }

                if (!m_hashTree.loadLowestLevelHashes(file)) {
                    qCWarning(lcEmuleGeneral, "Failed to load lowest level hashes");
                    return false;
                }
                if (!reCalculateHash(false)) {
                    qCWarning(lcEmuleGeneral, "Failed to recalculate loaded hashes");
                    return false;
                }
                if (currentHash != m_hashTree.m_hash) {
                    qCWarning(lcEmuleGeneral, "Calculated master hash differs from stored - corrupt hashset");
                    return false;
                }
                return true;
            }

            // Skip this hashset
            const uint32 hashCount = file.readUInt32();
            if (file.position() + static_cast<qint64>(hashCount) * kAICHHashSize > fileLength) {
                qCWarning(lcEmuleGeneral, "known2_64.met truncated");
                return false;
            }
            file.seek(static_cast<qint64>(hashCount) * kAICHHashSize, 1); // SEEK_CUR
        }
        qCDebug(lcEmuleGeneral, "HashSet not found in known2_64.met");
    } catch (const std::exception& ex) {
        qCWarning(lcEmuleGeneral, "Exception loading AICH hashset: %s", ex.what());
    }
    return false;
}

// ---------------------------------------------------------------------------
// createPartRecoveryData — generate recovery data for a part
// ---------------------------------------------------------------------------

bool AICHRecoveryHashSet::createPartRecoveryData(uint64 partStartPos,
                                                  FileDataIO& out,
                                                  bool dbgDontLoad)
{
    if (m_status != EAICHStatus::HashSetComplete) {
        EMULE_ASSERT(false);
        return false;
    }
    if (m_hashTree.m_dataSize <= EMBLOCKSIZE) {
        EMULE_ASSERT(false);
        return false;
    }

    if (!dbgDontLoad && !loadHashSet()) {
        qCWarning(lcEmuleGeneral, "Create recovery data error: failed to load hashset");
        setStatus(EAICHStatus::Error);
        return false;
    }

    const uint64 fileSize = m_hashTree.m_dataSize;
    const auto partSize = static_cast<uint32>(
        std::min<uint64>(PARTSIZE, fileSize - partStartPos));

    // Determine nesting level
    uint8 level = 0;
    m_hashTree.findHash(partStartPos, partSize, &level);
    const auto hashesToWrite = static_cast<uint16>(
        (level - 1) + partSize / EMBLOCKSIZE + (partSize % EMBLOCKSIZE != 0 ? 1u : 0u));
    const bool use32Bit = isLargeFile();

    if (use32Bit)
        out.writeUInt16(0); // no 16-bit hashes
    out.writeUInt16(hashesToWrite);

    const qint64 checkPos = out.position();
    bool result = m_hashTree.createPartRecoveryData(
        partStartPos, partSize, out, 0, use32Bit);

    if (result) {
        const qint64 expectedBytes = hashesToWrite
            * static_cast<qint64>(kAICHHashSize + (use32Bit ? 4 : 2));
        result = (out.position() - checkPos == expectedBytes);
        if (!result) {
            EMULE_ASSERT(false);
            qCWarning(lcEmuleGeneral, "Recovery data has wrong length");
            setStatus(EAICHStatus::Error);
        }
    } else {
        qCWarning(lcEmuleGeneral, "Failed to create recovery data");
        setStatus(EAICHStatus::Error);
    }

    if (!use32Bit)
        out.writeUInt16(0); // no 32-bit hashes

    if (!dbgDontLoad)
        freeHashSet();

    return result;
}

// ---------------------------------------------------------------------------
// readRecoveryData — parse recovery data from another client
// ---------------------------------------------------------------------------

bool AICHRecoveryHashSet::readRecoveryData(uint64 partStartPos, SafeMemFile& in)
{
    if (!(m_status == EAICHStatus::Verified || m_status == EAICHStatus::Trusted)) {
        EMULE_ASSERT(false);
        return false;
    }

    /* V2 AICH Hash Packet:
        <count1 uint16>                             16bit-hashes-to-read
        (<identifier uint16><hash HASHSIZE>)[count1]
        <count2 uint16>                             32bit-hashes-to-read
        (<identifier uint32><hash HASHSIZE>)[count2]
    */

    const uint64 fileSize = m_hashTree.m_dataSize;
    const auto partSize = static_cast<uint32>(
        std::min<uint64>(PARTSIZE, fileSize - partStartPos));

    uint8 level = 0;
    m_hashTree.findHash(partStartPos, partSize, &level);
    const auto hashesToRead = static_cast<uint16>(
        (level - 1) + partSize / EMBLOCKSIZE + (partSize % EMBLOCKSIZE != 0 ? 1u : 0u));

    // Read 16-bit identifier hashes
    uint16 hashesAvailable = in.readUInt16();
    if (in.length() - in.position() < static_cast<qint64>(hashesToRead) * (kAICHHashSize + 2)
        || (hashesToRead != hashesAvailable && hashesAvailable != 0))
    {
        qCWarning(lcEmuleGeneral, "Recovery data: invalid size/count (16-bit)");
        return false;
    }

    for (uint32 i = 0; i < hashesAvailable; ++i) {
        const uint16 hashIdent = in.readUInt16();
        if (hashIdent == 1 /* never overwrite master hash */
            || !m_hashTree.setHash(in, hashIdent, -1, false))
        {
            qCWarning(lcEmuleGeneral, "Recovery data: error reading hash into tree (16-bit)");
            verifyHashTree(true);
            return false;
        }
    }

    // Read 32-bit identifier hashes
    if (hashesAvailable == 0 && in.length() - in.position() >= 2) {
        hashesAvailable = in.readUInt16();
        if (in.length() - in.position() < static_cast<qint64>(hashesToRead) * (kAICHHashSize + 4)
            || (hashesToRead != hashesAvailable && hashesAvailable != 0))
        {
            qCWarning(lcEmuleGeneral, "Recovery data: invalid size/count (32-bit)");
            return false;
        }

        for (uint32 i = 0; i < hashesAvailable; ++i) {
            const uint32 hashIdent = in.readUInt32();
            if (hashIdent == 1 || hashIdent > 0x400000
                || !m_hashTree.setHash(in, hashIdent, -1, false))
            {
                qCWarning(lcEmuleGeneral, "Recovery data: error reading hash into tree (32-bit)");
                verifyHashTree(true);
                return false;
            }
        }
    } else if (in.length() - in.position() >= 2) {
        in.readUInt16(); // skip unused count
    }

    if (hashesAvailable == 0) {
        qCWarning(lcEmuleGeneral, "Recovery data: packet contained no hashes");
        return false;
    }

    if (verifyHashTree(true)) {
        // Verify all lowest-level hashes are present
        for (uint32 partPos = 0; partPos < partSize; partPos += EMBLOCKSIZE) {
            const AICHHashTree* node = m_hashTree.findExistingHash(
                partStartPos + partPos,
                std::min<uint64>(EMBLOCKSIZE, partSize - partPos));
            if (!node || !node->m_hashValid) {
                qCWarning(lcEmuleGeneral, "Recovery data: missing lowest level hashes after verify");
                return false;
            }
        }
        return true;
    }

    qCWarning(lcEmuleGeneral, "Recovery data: hash tree verification failed");
    return false;
}

} // namespace eMule
