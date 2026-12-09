#include "pch.h"
/// @file RepeatChunkGuard.cpp
/// @brief Counts how often each part went out to a peer in full.

#include "client/RepeatChunkGuard.h"

#include "utils/Opcodes.h"

#include <algorithm>
#include <cstring>

namespace eMule {

void RepeatChunkGuard::noteSent(const uint8* userHash, const uint8* fileHash, uint64 fileSize,
                                uint64 start, uint64 end, uint64 now)
{
    if (!userHash || !fileHash || start >= end || end > fileSize)
        return;

    Entry& e = touch(makeKey(userHash, fileHash));
    // A block may cross a part boundary; each side counts towards its own part.
    while (start < end) {
        const uint64 part = start / PARTSIZE;
        const uint64 partStart = part * PARTSIZE;
        const uint64 partEnd = std::min(partStart + PARTSIZE, fileSize);
        const uint64 pieceEnd = std::min(end, partEnd);
        addPiece(e, static_cast<uint32>(part), static_cast<uint32>(partEnd - partStart),
                 static_cast<uint32>(start - partStart), static_cast<uint32>(pieceEnd - partStart), now);
        start = pieceEnd;
    }
}

uint32 RepeatChunkGuard::deliveries(const uint8* userHash, const uint8* fileHash,
                                    uint64 offset, uint64 now) const
{
    const Stamps* s = stamps(userHash, fileHash, offset);
    if (!s)
        return 0;
    return static_cast<uint32>(std::ranges::count_if(*s, [now](uint64 t) { return recent(t, now); }));
}

uint64 RepeatChunkGuard::lastDelivery(const uint8* userHash, const uint8* fileHash,
                                      uint64 offset, uint64 now) const
{
    const Stamps* s = stamps(userHash, fileHash, offset);
    if (!s)
        return 0;
    const uint64 last = std::ranges::max(*s);
    return recent(last, now) ? last : 0;
}

void RepeatChunkGuard::prune(uint64 now)
{
    if (m_lastPrune && now - m_lastPrune < kPruneMs)
        return;
    m_lastPrune = now;

    for (auto it = m_lru.begin(); it != m_lru.end();) {
        std::erase_if(it->partial, [now](const Partial& p) { return !recent(p.firstTick, now); });
        const bool anyDelivery = std::ranges::any_of(it->delivered, [now](const Stamps& s) {
            return std::ranges::any_of(s, [now](uint64 t) { return recent(t, now); });
        });
        if (!anyDelivery && it->partial.empty()) {
            m_index.erase(it->key);
            it = m_lru.erase(it);
            continue;
        }
        ++it;
    }
}

void RepeatChunkGuard::clear()
{
    m_index.clear();
    m_lru.clear();
}

std::size_t RepeatChunkGuard::KeyHash::operator()(const Key& k) const noexcept
{
    // Both halves are MD4 digests, already uniform.
    uint64 a = 0;
    uint64 b = 0;
    std::memcpy(&a, k.data(), sizeof a);
    std::memcpy(&b, k.data() + 16, sizeof b);
    return static_cast<std::size_t>(a ^ (b * 0x9E3779B97F4A7C15ull));
}

RepeatChunkGuard::Key RepeatChunkGuard::makeKey(const uint8* userHash, const uint8* fileHash)
{
    Key key;
    std::memcpy(key.data(), userHash, 16);
    std::memcpy(key.data() + 16, fileHash, 16);
    return key;
}

RepeatChunkGuard::Entry& RepeatChunkGuard::touch(const Key& key)
{
    if (const auto it = m_index.find(key); it != m_index.end()) {
        m_lru.splice(m_lru.begin(), m_lru, it->second);
        return m_lru.front();
    }
    if (m_index.size() >= kMaxEntries) {
        m_index.erase(m_lru.back().key);
        m_lru.pop_back();
    }
    m_lru.emplace_front();
    m_lru.front().key = key;
    m_index.emplace(key, m_lru.begin());
    return m_lru.front();
}

const RepeatChunkGuard::Stamps* RepeatChunkGuard::stamps(const uint8* userHash,
                                                         const uint8* fileHash,
                                                         uint64 offset) const
{
    if (!userHash || !fileHash)
        return nullptr;
    const auto it = m_index.find(makeKey(userHash, fileHash));
    if (it == m_index.end())
        return nullptr;
    const auto& delivered = it->second->delivered;
    const uint64 part = offset / PARTSIZE;
    return part < delivered.size() ? &delivered[part] : nullptr;
}

void RepeatChunkGuard::addPiece(Entry& e, uint32 part, uint32 partLen, uint32 start, uint32 end,
                                uint64 now)
{
    auto pit = std::ranges::find(e.partial, part, &Partial::part);
    // Bytes from outside the window must not complete a delivery now
    if (pit != e.partial.end() && !recent(pit->firstTick, now)) {
        e.partial.erase(pit);
        pit = e.partial.end();
    }
    if (pit == e.partial.end()) {
        if (e.partial.size() >= kMaxPartialParts)
            e.partial.erase(e.partial.begin());
        e.partial.push_back({part, now, {}});
        pit = std::prev(e.partial.end());
    }

    // Insert and merge overlapping or touching ranges.
    auto& covered = pit->covered;
    Range merged{start, end};
    std::erase_if(covered, [&merged](const Range& r) {
        if (r.end < merged.start || r.start > merged.end)
            return false;
        merged.start = std::min(merged.start, r.start);
        merged.end = std::max(merged.end, r.end);
        return true;
    });
    covered.insert(std::ranges::upper_bound(covered, merged.start, {}, &Range::start), merged);

    if (covered.size() == 1 && covered.front().start == 0 && covered.front().end >= partLen) {
        if (e.delivered.size() <= part)
            e.delivered.resize(part + 1, Stamps{});
        // Replace the oldest stamp
        auto& s = e.delivered[part];
        *std::ranges::min_element(s) = now;
        e.partial.erase(pit);
    }
}

} // namespace eMule
