/// @file KadPublishStore.cpp
/// @brief Kad keyword publish times on disk — implementation.

#include "pch.h"

#include "files/KadPublishStore.h"

#include "utils/SafeFile.h"

namespace eMule {

void KadPublishStore::load(const QString& path)
{
    m_records.clear();
    m_sourceIPv4 = {};
    m_sourceIPv6 = {};
    m_sourcesChangedAt = 0;
    m_dirty = false;

    // Nothing half-read: a damaged file only costs one round of publishing.
    std::map<kad::UInt128, Record> records;
    const auto readRecords = [&records](SafeFile& file) {
        const uint32 count = file.readUInt32();
        if (count > kKadPublishMaxRecords)
            return;
        for (uint32 i = 0; i < count; ++i) {
            uint8 id[16];
            file.readHash16(id);
            Record rec;
            rec.due = static_cast<time_t>(file.readUInt64());
            file.readHash16(rec.files.data());
            records.emplace(kad::UInt128(id), rec);
        }
    };
    uint32 ipv4 = 0;
    std::array<uint8, 16> ipv6{};
    uint64 changedAt = 0;
    const bool ok = readVersioned(path, kKadPublishFileVersion, [&](SafeFile& file) {
        ipv4 = file.readUInt32();
        file.readHash16(ipv6.data());
        changedAt = file.readUInt64();
        readRecords(file);
    });
    if (!ok) {
        ipv4 = 0;
        ipv6 = {};
        changedAt = 0;
        records.clear();
        if (!readVersioned(path, 1, readRecords))
            return;
    }
    m_records = std::move(records);
    if (ipv4 != 0)
        m_sourceIPv4 = Address::fromHostOrder(ipv4);
    if (ipv6 != std::array<uint8, 16>{})
        m_sourceIPv6 = Address::fromIPv6Bytes(ipv6.data());
    m_sourcesChangedAt = static_cast<time_t>(changedAt);
}

bool KadPublishStore::save(const QString& path, time_t now)
{
    std::erase_if(m_records, [now](const auto& entry) { return entry.second.due <= now; });

    const bool ok = writeVersioned(path, kKadPublishFileVersion, [this](SafeFile& file) {
        file.writeUInt32(m_sourceIPv4.toUint32());
        const std::array<uint8, 16> ipv6 = m_sourceIPv6.isIPv6() ? m_sourceIPv6.ipv6Bytes() : std::array<uint8, 16>{};
        file.writeHash16(ipv6.data());
        file.writeUInt64(static_cast<uint64>(m_sourcesChangedAt));
        file.writeUInt32(static_cast<uint32>(m_records.size()));
        for (const auto& [id, rec] : m_records) {
            uint8 raw[16];
            id.toByteArray(raw);
            file.writeHash16(raw);
            file.writeUInt64(static_cast<uint64>(rec.due));
            file.writeHash16(rec.files.data());
        }
    });
    if (ok)
        m_dirty = false;
    return ok;
}

std::optional<time_t> KadPublishStore::dueTime(const kad::UInt128& keywordID,
                                               const Fingerprint& files) const
{
    const auto it = m_records.find(keywordID);
    if (it == m_records.end() || it->second.files != files)
        return std::nullopt;
    return it->second.due;
}

void KadPublishStore::note(const kad::UInt128& keywordID, time_t due, const Fingerprint& files)
{
    m_records[keywordID] = Record{due, files};
    m_dirty = true;
}

void KadPublishStore::setSourceIPv4(const Address& addr)
{
    m_dirty |= !(m_sourceIPv4 == addr);
    m_sourceIPv4 = addr;
}

void KadPublishStore::setSourceIPv6(const Address& addr)
{
    m_dirty |= !(m_sourceIPv6 == addr);
    m_sourceIPv6 = addr;
}

void KadPublishStore::setSourcesChangedAt(time_t at)
{
    m_dirty |= m_sourcesChangedAt != at;
    m_sourcesChangedAt = at;
}

void KadPublishStore::mix(Fingerprint& fingerprint, const uint8* fileHash)
{
    for (size_t i = 0; i < fingerprint.size(); ++i)
        fingerprint[i] ^= fileHash[i];
}

} // namespace eMule
