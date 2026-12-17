#pragma once

/// @file ClientCredits.h
/// @brief Credit system + clients.met persistence — replaces MFC CClientCredits + CClientCreditsList.

#include "client/ClientStateDefs.h"
#include "net/Address.h"
#include "utils/Types.h"
#include "utils/MapKey.h"

#include <QObject>

#include <array>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
#include <unordered_map>

class QString;
struct evp_pkey_st;  // OpenSSL EVP_PKEY forward declaration

namespace eMule {

inline constexpr int kMaxPubKeySize = 80;

// Signature IP-kind constants (matching original eMule)
inline constexpr uint8 kCryptCipRemoteClient = 10;
inline constexpr uint8 kCryptCipLocalClient  = 20;
inline constexpr uint8 kCryptCipNoneClient   = 30;

// ---------------------------------------------------------------------------
// CreditStruct — packed binary layout matching clients.met on disk
// ---------------------------------------------------------------------------

#pragma pack(push, 1)

struct CreditStruct_29a {
    std::array<uint8, 16> key{};     // MD4 user hash
    uint32 uploadedLo   = 0;         // uploaded TO this client (low 32)
    uint32 downloadedLo = 0;         // downloaded FROM this client (low 32)
    uint32 lastSeen     = 0;         // unix timestamp
    uint32 uploadedHi   = 0;         // upload high 32
    uint32 downloadedHi = 0;         // download high 32
    uint16 reserved     = 0;
};

struct CreditStruct {
    std::array<uint8, 16> key{};     // MD4 user hash
    uint32 uploadedLo   = 0;         // uploaded TO this client (low 32)
    uint32 downloadedLo = 0;         // downloaded FROM this client (low 32)
    uint32 lastSeen     = 0;         // unix timestamp
    uint32 uploadedHi   = 0;         // upload high 32
    uint32 downloadedHi = 0;         // download high 32
    uint16 reserved     = 0;
    uint8  keySize      = 0;         // public key length (0 = none)
    std::array<uint8, kMaxPubKeySize> secureIdent{};  // public key
};

#pragma pack(pop)

// ---------------------------------------------------------------------------
// ClientCredits — per-client credit tracking
// ---------------------------------------------------------------------------

class ClientCreditsList; // forward declaration for back-pointer

class ClientCredits {
    friend class ClientCreditsList;
public:
    ClientCredits(const CreditStruct& credits, const ClientCreditsList* owner = nullptr);
    ClientCredits(const uint8* userHash, const ClientCreditsList* owner = nullptr);
    ~ClientCredits() = default;

    ClientCredits(const ClientCredits&) = delete;
    ClientCredits& operator=(const ClientCredits&) = delete;

    [[nodiscard]] const uint8* key() const { return m_credits.key.data(); }
    [[nodiscard]] uint8* secureIdent() { return m_publicKey.data(); }
    [[nodiscard]] uint8 secIDKeyLen() const { return m_publicKeyLen; }
    [[nodiscard]] const CreditStruct& dataStruct() const { return m_credits; }

    void addDownloaded(uint32 bytes, const Address& forIP);
    void addUploaded(uint32 bytes, const Address& forIP);
    [[nodiscard]] uint64 uploadedTotal() const;
    [[nodiscard]] uint64 downloadedTotal() const;
    [[nodiscard]] float scoreRatio(const Address& forIP) const;

    /// The ratio this peer most likely grants *us*: the same formula with our upload and
    /// download totals swapped (MorphXT GetMyScoreRatio). @p newFormula: the peer is
    /// eMule 0.48 or later, which caps the first chunk linearly; older peers do not.
    [[nodiscard]] float myScoreRatio(const Address& forIP, bool newFormula) const;

    void setLastSeen() { m_credits.lastSeen = static_cast<uint32>(std::time(nullptr)); }
    bool setSecureIdent(const uint8* ident, uint8 identLen);

    [[nodiscard]] IdentState currentIdentState(const Address& forIP) const;

    uint64 secureWaitStartTime(const Address& forIP);
    void setSecWaitStartTime(const Address& forIP);
    /// Restore a wait that began @p elapsedMs ago, for the upload queue store's load path.
    /// Everything else must use setSecWaitStartTime(), which always starts the clock now —
    /// this one exists because the wait clock is a process-relative tick that means nothing
    /// after a restart, so a persisted queue position has to be rebased onto the live clock.
    void restoreWaitStartTime(const Address& forIP, uint32 elapsedMs);
    void clearWaitStartTime();
    /// The peer asked for an upload or ended a slot at @p tick. Kept here because the client
    /// object may be gone by the time the peer returns.
    void setLastUpActivity(uint64 tick) { m_lastUpActivity = tick; }
    /// A new upload request: the wait starts over when the peer was silent for
    /// MAX_PURGEQUEUETIME, as the queue purge does for peers still waiting. Not MFC, which
    /// counts any absence outside the queue as waiting. True: it was restarted.
    bool restartStaleWait(const Address& forIP);

    uint32 cryptRndChallengeFor  = 0;
    uint32 cryptRndChallengeFrom = 0;

    void verified(const Address& forIP);

private:
    void initializeIdent();

    /// The credit formula: what a peer that @p received from us and @p sent to us grants.
    [[nodiscard]] static float creditRatio(uint64 received, uint64 sent, bool newFormula);

    CreditStruct m_credits{};
    IdentState m_identState = IdentState::NotAvailable;
    // The peer address the identity was proven at / the wait began at. Session only.
    // An Address, not its IPv4 form: that is 0 for every IPv6 peer.
    Address m_identIP;
    uint64 m_secureWaitTime   = 0;
    uint64 m_unsecureWaitTime = 0;
    Address m_waitTimeIP;
    uint64 m_lastUpActivity = 0;   // tick, 0 = none; session only like the wait
    std::array<uint8, kMaxPubKeySize> m_publicKey{};
    uint8 m_publicKeyLen = 0;
    const ClientCreditsList* m_creditsList = nullptr;
};

// ---------------------------------------------------------------------------
// ClientCreditsList — credit store + clients.met persistence + RSA crypto
// ---------------------------------------------------------------------------

class ClientCreditsList {
public:
    ClientCreditsList();
    ~ClientCreditsList();

    ClientCreditsList(const ClientCreditsList&) = delete;
    ClientCreditsList& operator=(const ClientCreditsList&) = delete;

    bool loadList(const QString& filePath);
    /// loadList() with the read on a worker (was: the core thread, MBs); the entries go in on
    /// @p context's thread, then @p done (true: read). Not at all once @p context is gone.
    void loadListAsync(const QString& filePath, QObject* context, std::function<void(bool)> done);
    bool saveList(const QString& filePath) const;

    ClientCredits* getCredit(const uint8* userHash);
    [[nodiscard]] std::size_t creditCount() const { return m_clients.size(); }
    /// RAM of the credit records (estimate).
    [[nodiscard]] std::size_t memoryBytes() const
    {
        return m_clients.size() * (sizeof(ClientCredits) + sizeof(HashKeyOwn) + 4 * sizeof(void*) + 32)
             + m_clients.bucket_count() * sizeof(void*);
    }

    [[nodiscard]] bool cryptoAvailable() const { return m_myPublicKeyLen > 0 && m_signKey != nullptr; }

    void process(const QString& filePath);

    // RSA signature / verification
    uint8 createSignature(ClientCredits* target, uint8* output, uint8 maxSize,
                          uint32 challengeIP, uint8 chaIPKind) const;
    /// @p seenAs: the IPv4 the peer sees us at, for a REMOTECLIENT signature. Null = the
    /// server-derived one; a NAT-T UDP stream passes our UDP key IP (ed2k-server#40).
    bool verifyIdent(ClientCredits* target, const uint8* signature, uint8 sigSize,
                     const Address& forIP, uint8 chaIPKind, const Address& seenAs = {});

    [[nodiscard]] uint8 pubKeyLen() const { return m_myPublicKeyLen; }
    [[nodiscard]] const uint8* publicKey() const { return m_myPublicKey.data(); }

    /// What a cryptkey.dat holds, without adopting it.
    struct KeyFileInfo {
        bool ok = false;     ///< loads, RSAKEYSIZE bits, signs and verifies
        bool pkcs8 = false;  ///< PKCS#8 = written by MFC eMule; PKCS#1 = generated here
        int bits = 0;
        QString error;       ///< set when !ok
    };
    [[nodiscard]] static KeyFileInfo inspectKeyFile(const QString& keyPath);

private:
    /// The records of @p filePath, its .bak when damaged; any thread. nullopt: none read.
    [[nodiscard]] static std::optional<std::vector<CreditStruct>> readRecords(const QString& filePath);
    /// One file, no fallback: readRecords tries the .bak with it.
    [[nodiscard]] static std::optional<std::vector<CreditStruct>> readFile(const QString& filePath);
    /// @p records become the list's entries.
    void takeRecords(const std::vector<CreditStruct>& records);

    struct EvpKeyDeleter { void operator()(evp_pkey_st* p) const; };
    using EvpKeyPtr = std::unique_ptr<evp_pkey_st, EvpKeyDeleter>;

    void initializeCrypting();
    static bool createKeyPair(const QString& keyPath);
    static EvpKeyPtr loadKeyFile(const QString& keyPath, bool* pkcs8, QString* error);

    std::unordered_map<HashKeyOwn, std::unique_ptr<ClientCredits>> m_clients;
    std::chrono::steady_clock::time_point m_lastSaved{};

    EvpKeyPtr m_signKey;
    std::array<uint8, kMaxPubKeySize> m_myPublicKey{};
    uint8 m_myPublicKeyLen = 0;
    std::shared_ptr<int> m_life = std::make_shared<int>(0);   ///< for loadListAsync
};

} // namespace eMule
