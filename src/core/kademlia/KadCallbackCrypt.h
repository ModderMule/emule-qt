#pragma once
/// @file KadCallbackCrypt.h
/// @brief Requester's user hash + crypt options through a Kad buddy callback, so the
/// target can dial it obfuscated. Agreed with aMule (amule-org/amule#2922, #2952).
///
///   Requester -> Buddy  KADEMLIA_CALLBACK_REQ 0x52 (UDP):
///       <BuddyID 16><FileHash 16><TCPPort 2><zero 4><CryptOptions 1><UserHash 16><tail>
///   Buddy -> Target     OP_CALLBACK 0x99 (TCP):
///       <BuddyID 16><FileHash 16><RequesterIP 4><TCPPort 2><CryptOptions 1><UserHash 16><tail>
///   Requester -> Buddy  OP_REASKCALLBACKUDP 0x94 (UDP):
///       <BuddyID 16><zero 16><0xAD><UserHash 16><CryptOptions 1><FileHash 16><zero 4><TCPPort 2><tail>
///   Buddy -> Target     OP_REASKCALLBACKTCP 0x9A (TCP):
///       <RequesterIP 4><UDPPort 2><zero 16><0xAD>... as above
///
/// Hashes raw (not Kad word order) except BuddyID/FileHash in 0x52/0x99, which stay as stock.
/// The zero slot is eMuleAI's IP hint, skipped on read. Tail: <type 1><len 1><value> elements,
/// at most 256 bytes; none defined yet, so none sent, and never read in place of a fixed field.
/// A buddy that relays the fields sets MODMISC_KADCALLBACK_CRYPT; every buddy forwards the
/// 0xAD reask as read, which carries the fields past one that does not.

#include "utils/Opcodes.h"
#include "utils/Types.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <vector>

namespace eMule::kad::callbackcrypt {

using Hash = std::array<uint8, 16>;

struct Fields {
    uint8 cryptOptions = 0;   ///< connect-option crypt bits, as OP_CALLBACKREQUESTED
    Hash userHash{};          ///< raw MD4
};

inline constexpr uint32 kLegacyRequestSize    = 16 + 16 + 2;                    // 34
inline constexpr uint32 kHintSlotSize         = 4;
inline constexpr uint32 kFieldsSize           = 1 + 16;
inline constexpr uint32 kExtendedRequestSize  = kLegacyRequestSize + kHintSlotSize + kFieldsSize; // 55
inline constexpr uint32 kLegacyCallbackSize   = 16 + 16 + 4 + 2;                // 38
inline constexpr uint32 kExtendedCallbackSize = kLegacyCallbackSize + kFieldsSize;              // 55
inline constexpr uint32 kMaxTailSize          = 256;
/// <zero 16><0xAD><UserHash 16><CryptOptions 1><FileHash 16><zero 4><TCPPort 2>
inline constexpr uint32 kZeroHashSize         = 16;
inline constexpr uint32 kReaskMessageSize     = 1 + 16 + 1 + 16 + 4 + 2;        // 40 after the zero hash

inline constexpr uint64 kFieldsTtlMs = 10'000;  ///< target keeps a reask's fields
inline constexpr uint64 kWaitMs      = 3'000;   ///< requiring target waits for the reask
inline constexpr uint64 kNotFoundWindowMs = 30'000; ///< requester: OP_FILENOTFOUND answers our 0xAD
inline constexpr std::size_t kMaxEntries = 64;

/// OP_CALLBACK size a buddy relays for a KADEMLIA_CALLBACK_REQ of @p requestSize: legacy
/// below 55 (partial extension too), else with the fields, plus a tail up to the cap.
[[nodiscard]] constexpr uint32 relayedCallbackSize(uint32 requestSize)
{
    if (requestSize < kExtendedRequestSize)
        return kLegacyCallbackSize;
    const uint32 tail = requestSize - kExtendedRequestSize;
    return kExtendedCallbackSize + (tail <= kMaxTailSize ? tail : 0);
}

/// Fields of an OP_CALLBACK body; none for a legacy one or a zero hash.
[[nodiscard]] inline std::optional<Fields> parseCallback(const uint8* body, uint32 size)
{
    if (!body || size < kExtendedCallbackSize)
        return std::nullopt;
    Fields f;
    f.cryptOptions = body[kLegacyCallbackSize];
    std::copy_n(body + kLegacyCallbackSize + 1, f.userHash.size(), f.userHash.begin());
    if (f.userHash == Hash{})
        return std::nullopt;
    return f;
}

/// OP_REASKCALLBACKUDP body. @p buddyID as a plain reask through the buddy writes it.
[[nodiscard]] inline std::vector<uint8> buildReask(const uint8* buddyID, const Fields& f,
                                                    const uint8* fileHash, uint16 tcpPort)
{
    std::vector<uint8> body;
    body.reserve(16 + kZeroHashSize + kReaskMessageSize);
    body.insert(body.end(), buddyID, buddyID + 16);
    body.insert(body.end(), kZeroHashSize, 0);
    body.push_back(OP_KADCALLBACK_CRYPT);
    body.insert(body.end(), f.userHash.begin(), f.userHash.end());
    body.push_back(f.cryptOptions);
    body.insert(body.end(), fileHash, fileHash + 16);
    body.insert(body.end(), kHintSlotSize, 0);
    body.push_back(static_cast<uint8>(tcpPort & 0xFF));
    body.push_back(static_cast<uint8>(tcpPort >> 8));
    return body;
}

struct Reask {
    Fields fields;
    Hash fileHash{};
    uint16 tcpPort = 0;
};

/// A forwarded 0xAD, from its zero file hash on. Tail ignored (v1 defines none).
[[nodiscard]] inline std::optional<Reask> parseReask(const uint8* control, uint32 size)
{
    if (!control || size < kZeroHashSize + kReaskMessageSize || control[kZeroHashSize] != OP_KADCALLBACK_CRYPT
        || !std::all_of(control, control + kZeroHashSize, [](uint8 b) { return b == 0; }))
        return std::nullopt;
    const uint8* p = control + kZeroHashSize + 1;
    Reask r;
    std::copy_n(p, 16, r.fields.userHash.begin());
    p += 16;
    r.fields.cryptOptions = *p++;
    std::copy_n(p, 16, r.fileHash.begin());
    p += 16 + kHintSlotSize;
    r.tcpPort = static_cast<uint16>(p[0] | (p[1] << 8));
    if (r.fields.userHash == Hash{} || r.tcpPort == 0)
        return std::nullopt;
    return r;
}

enum class Dial : uint8 {
    WithHash,   ///< fields came: dial with hash + options
    Plain,      ///< as before: a known client's hash, else none
    Wait,       ///< hold for the 0xAD
    None        ///< we require obfuscation, nothing names the requester
};

struct DialFacts {
    bool haveFields = false;
    bool weRequire = false;
    bool buddyRelays = false;       ///< our buddy set bit 12: no fields = requester sent none
    bool knownClientDials = false;  ///< known at that endpoint with a valid hash, crypt allows
};

[[nodiscard]] constexpr Dial decide(const DialFacts& f)
{
    if (f.haveFields)
        return Dial::WithHash;
    if (!f.weRequire || f.knownClientDials)
        return Dial::Plain;
    return f.buddyRelays ? Dial::None : Dial::Wait;
}

enum class ReaskAction : uint8 {
    Keep,         ///< kept for the OP_CALLBACK to come
    DialWaiting,  ///< a callback waited for it: dial now
    DialAgain     ///< a callback was dialled plain moments ago: again with the hash
};

/// Target: per requester, keyed by its IPv4 (host order) and TCP port as the buddy relayed them.
class Pending {
public:
    ReaskAction noteReask(uint32 ip, uint16 port, const Fields& f, uint64 now)
    {
        evict(now);
        Entry& e = upsert(ip, port);
        e.fields = f;
        e.fieldsAt = now;
        if (e.waitingSince) {
            e.waitingSince.reset();
            return ReaskAction::DialWaiting;
        }
        if (e.plainAt) {
            e.plainAt.reset();
            return ReaskAction::DialAgain;
        }
        return ReaskAction::Keep;
    }
    /// Fields a reask brought for this requester, taken once.
    std::optional<Fields> takeFields(uint32 ip, uint16 port, uint64 now)
    {
        evict(now);
        const auto it = find(ip, port);
        if (it == m_entries.end() || !it->fields)
            return std::nullopt;
        auto f = it->fields;
        it->fields.reset();
        return f;
    }
    void wait(uint32 ip, uint16 port, uint64 now)
    {
        evict(now);
        upsert(ip, port).waitingSince = now;
    }
    void notePlain(uint32 ip, uint16 port, uint64 now)
    {
        evict(now);
        upsert(ip, port).plainAt = now;
    }
    [[nodiscard]] std::size_t size() const { return m_entries.size(); }

private:
    struct Entry {
        uint32 ip = 0;
        uint16 port = 0;
        std::optional<Fields> fields;
        uint64 fieldsAt = 0;
        std::optional<uint64> waitingSince;
        std::optional<uint64> plainAt;
    };
    std::vector<Entry>::iterator find(uint32 ip, uint16 port)
    {
        return std::ranges::find_if(m_entries, [&](const Entry& e) { return e.ip == ip && e.port == port; });
    }
    Entry& upsert(uint32 ip, uint16 port)
    {
        auto it = find(ip, port);
        if (it != m_entries.end())
            return *it;
        if (m_entries.size() >= kMaxEntries)
            m_entries.erase(m_entries.begin());
        return m_entries.emplace_back(Entry{ip, port});
    }
    // a clock that went back expires nothing
    static bool expired(uint64 since, uint64 ttl, uint64 now) { return now >= since && now - since >= ttl; }
    void evict(uint64 now)
    {
        for (Entry& e : m_entries) {
            if (e.fields && expired(e.fieldsAt, kFieldsTtlMs, now))
                e.fields.reset();
            if (e.waitingSince && expired(*e.waitingSince, kWaitMs, now))
                e.waitingSince.reset();
            if (e.plainAt && expired(*e.plainAt, kFieldsTtlMs, now))
                e.plainAt.reset();
        }
        std::erase_if(m_entries, [](const Entry& e) { return !e.fields && !e.waitingSince && !e.plainAt; });
    }
    std::vector<Entry> m_entries;
};

/// Requester: targets we sent a 0xAD, so the OP_FILENOTFOUND a target without the
/// extension answers it with keeps the source. By IPv4 (host order), any port: NAT may
/// have moved the target's UDP port.
class SentReasks {
public:
    void note(uint32 ip, uint64 now)
    {
        if (ip == 0)
            return;
        evict(now);
        if (auto it = std::ranges::find(m_sent, ip, &Sent::ip); it != m_sent.end()) {
            it->at = now;
            return;
        }
        if (m_sent.size() >= kMaxEntries)
            m_sent.erase(m_sent.begin());
        m_sent.push_back({ip, now});
    }
    /// An OP_FILENOTFOUND from @p ip answers our 0xAD. Taken once.
    bool takeNotFound(uint32 ip, uint64 now)
    {
        evict(now);
        const auto it = std::ranges::find(m_sent, ip, &Sent::ip);
        if (ip == 0 || it == m_sent.end())
            return false;
        m_sent.erase(it);
        return true;
    }

private:
    struct Sent {
        uint32 ip = 0;
        uint64 at = 0;
    };
    void evict(uint64 now)
    {
        std::erase_if(m_sent, [now](const Sent& s) { return now >= s.at && now - s.at >= kNotFoundWindowMs; });
    }
    std::vector<Sent> m_sent;
};

} // namespace eMule::kad::callbackcrypt
