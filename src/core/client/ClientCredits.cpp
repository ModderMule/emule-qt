#include "pch.h"
/// @file ClientCredits.cpp
/// @brief Credit system + clients.met persistence — replaces MFC CClientCredits + CClientCreditsList.

#include "client/ClientCredits.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/Opcodes.h"
#include "utils/TimeUtils.h"
#include "prefs/Preferences.h"
#include "server/ServerConnect.h"
#include "app/AppContext.h"
#include "utils/SafeFile.h"
#include "utils/Log.h"
#include "utils/ArgStr.h"

// Legacy RSA_* on purpose: OpenSSL 3's EVP layer rejects 384-bit keys
#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <openssl/x509.h>
#include <openssl/err.h>

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QMetaObject>
#include <QThreadPool>
#include <QPointer>
#include <QFile>
#include <QString>

#include <algorithm>

namespace eMule {

// ---------------------------------------------------------------------------
// ClientCredits — construction
// ---------------------------------------------------------------------------

ClientCredits::ClientCredits(const CreditStruct& credits, const ClientCreditsList* owner)
    : m_credits(credits)
    , m_creditsList(owner)
{
    initializeIdent();
    clearWaitStartTime();
    m_waitTimeIP = {};
}

ClientCredits::ClientCredits(const uint8* userHash, const ClientCreditsList* owner)
    : m_creditsList(owner)
{
    md4cpy(m_credits.key.data(), userHash);
    initializeIdent();
    // Same clock as the upload path's stamps, which these are compared with.
    const uint64 now = getTickCount();
    m_secureWaitTime = now;
    m_unsecureWaitTime = now;
    m_waitTimeIP = {};
}

// ---------------------------------------------------------------------------
// Credit accumulation
// ---------------------------------------------------------------------------

void ClientCredits::addDownloaded(uint32 bytes, const Address& forIP)
{
    // When crypto is available and identity is bad, refuse credits
    switch (currentIdentState(forIP)) {
    case IdentState::IdFailed:
    case IdentState::IdBadGuy:
    case IdentState::IdNeeded:
        if (m_creditsList && m_creditsList->cryptoAvailable())
            return;
        break;
    default:
        break;
    }

    uint64 current = downloadedTotal() + bytes;
    m_credits.downloadedLo = static_cast<uint32>(current & 0xFFFFFFFF);
    m_credits.downloadedHi = static_cast<uint32>(current >> 32);
}

void ClientCredits::addUploaded(uint32 bytes, const Address& forIP)
{
    switch (currentIdentState(forIP)) {
    case IdentState::IdFailed:
    case IdentState::IdBadGuy:
    case IdentState::IdNeeded:
        if (m_creditsList && m_creditsList->cryptoAvailable())
            return;
        break;
    default:
        break;
    }

    uint64 current = uploadedTotal() + bytes;
    m_credits.uploadedLo = static_cast<uint32>(current & 0xFFFFFFFF);
    m_credits.uploadedHi = static_cast<uint32>(current >> 32);
}

uint64 ClientCredits::uploadedTotal() const
{
    return (static_cast<uint64>(m_credits.uploadedHi) << 32) | m_credits.uploadedLo;
}

uint64 ClientCredits::downloadedTotal() const
{
    return (static_cast<uint64>(m_credits.downloadedHi) << 32) | m_credits.downloadedLo;
}

// ---------------------------------------------------------------------------
// Score ratio — the credit formula
// ---------------------------------------------------------------------------

float ClientCredits::scoreRatio(const Address& forIP) const
{
    // Identity check (when crypto is available, bad-ident clients get no credits)
    switch (currentIdentState(forIP)) {
    case IdentState::IdFailed:
    case IdentState::IdBadGuy:
    case IdentState::IdNeeded:
        if (m_creditsList && m_creditsList->cryptoAvailable())
            return 1.0f;
        break;
    default:
        break;
    }

    return creditRatio(downloadedTotal(), uploadedTotal(), true);
}

float ClientCredits::myScoreRatio(const Address& forIP, bool newFormula) const
{
    // An unverified peer keeps no credits for us either; a bad guy still might
    switch (currentIdentState(forIP)) {
    case IdentState::IdFailed:
    case IdentState::IdNeeded:
        if (m_creditsList && m_creditsList->cryptoAvailable())
            return 1.0f;
        break;
    default:
        break;
    }

    return creditRatio(uploadedTotal(), downloadedTotal(), newFormula);
}

// ---------------------------------------------------------------------------
// Identity state machine
// ---------------------------------------------------------------------------

void ClientCredits::initializeIdent()
{
    if (m_credits.keySize > kMaxPubKeySize) {   // damaged clients.met: no key, the peer sends it again
        m_credits.keySize = 0;
        m_credits.secureIdent.fill(0);
    }
    if (m_credits.keySize == 0) {
        m_publicKey.fill(0);
        m_publicKeyLen = 0;
        m_identState = IdentState::NotAvailable;
    } else {
        m_publicKeyLen = m_credits.keySize;
        std::memcpy(m_publicKey.data(), m_credits.secureIdent.data(), m_publicKeyLen);
        m_identState = IdentState::IdNeeded;
    }
    cryptRndChallengeFor = 0;
    cryptRndChallengeFrom = 0;
    m_identIP = {};
}

void ClientCredits::verified(const Address& forIP)
{
    m_identIP = forIP;
    // Copy key to persistent struct if not already done
    if (m_credits.keySize == 0) {
        m_credits.keySize = m_publicKeyLen;
        std::memcpy(m_credits.secureIdent.data(), m_publicKey.data(), m_publicKeyLen);
        if (downloadedTotal() > 0) {
            // For security: delete all prior credits
            m_credits.downloadedHi = 0;
            m_credits.downloadedLo = 1;
            m_credits.uploadedHi = 0;
            m_credits.uploadedLo = 1;
        }
    }
    m_identState = IdentState::Identified;
}

bool ClientCredits::setSecureIdent(const uint8* ident, uint8 identLen)
{
    if (identLen > kMaxPubKeySize || m_credits.keySize != 0)
        return false;
    std::memcpy(m_publicKey.data(), ident, identLen);
    m_publicKeyLen = identLen;
    m_identState = IdentState::IdNeeded;
    return true;
}

IdentState ClientCredits::currentIdentState(const Address& forIP) const
{
    if (m_identState != IdentState::Identified)
        return m_identState;
    if (forIP == m_identIP)
        return IdentState::Identified;
    return IdentState::IdBadGuy;
}

// ---------------------------------------------------------------------------
// Wait time management
// ---------------------------------------------------------------------------

uint64 ClientCredits::secureWaitStartTime(const Address& forIP)
{
    if (m_unsecureWaitTime == 0 || m_secureWaitTime == 0)
        setSecWaitStartTime(forIP);

    if (m_credits.keySize != 0) {
        if (currentIdentState(forIP) == IdentState::Identified)
            return m_secureWaitTime;

        if (forIP == m_waitTimeIP)
            return m_unsecureWaitTime;

        // IP changed — reset wait time
        const uint64 now = getTickCount();
        m_unsecureWaitTime = now;
        m_waitTimeIP = forIP;
    }
    return m_unsecureWaitTime;
}

void ClientCredits::setSecWaitStartTime(const Address& forIP)
{
    const uint64 now = getTickCount();
    m_unsecureWaitTime = now - 1;
    m_secureWaitTime = m_unsecureWaitTime;
    m_waitTimeIP = forIP;
}

void ClientCredits::restoreWaitStartTime(const Address& forIP, uint32 elapsedMs)
{
    const uint64 now = getTickCount();

    // Never 0 (the "never started" sentinel): the tick epoch is biased far above any
    // elapsed time.
    const uint64 started = now - elapsedMs;

    m_unsecureWaitTime = started;
    m_secureWaitTime   = started;
    m_waitTimeIP       = forIP;
}

void ClientCredits::clearWaitStartTime()
{
    m_unsecureWaitTime = 0;
    m_secureWaitTime = 0;
}

bool ClientCredits::restartStaleWait(const Address& forIP)
{
    if (m_secureWaitTime == 0 || m_unsecureWaitTime == 0)
        return false;   // not running: starts with the next read
    // Never asked yet: silent since the clock started
    const uint64 last = std::max(m_lastUpActivity, m_secureWaitTime);
    if (getTickCount() < last + MAX_PURGEQUEUETIME)
        return false;
    setSecWaitStartTime(forIP);
    return true;
}

// ---------------------------------------------------------------------------
// ClientCreditsList — persistence
// ---------------------------------------------------------------------------

bool ClientCreditsList::loadList(const QString& filePath)
{
    const auto records = readRecords(filePath);
    if (!records)
        return false;
    takeRecords(*records);
    return true;
}

void ClientCreditsList::loadListAsync(const QString& filePath, QObject* context, std::function<void(bool)> done)
{
    QPointer<QObject> alive(context);
    QThreadPool::globalInstance()->start([this, life = std::weak_ptr<int>(m_life), alive, filePath, done = std::move(done)]() mutable {
        auto records = std::make_shared<std::optional<std::vector<CreditStruct>>>(readRecords(filePath));
        QMetaObject::invokeMethod(qApp, [this, life, alive, records, done = std::move(done)] {
            if (!alive || life.expired())   // the list can go before the context
                return;
            if (*records)
                takeRecords(**records);
            if (done)
                done(records->has_value());
        }, Qt::QueuedConnection);
    });
}

bool ClientCreditsList::saveList(const QString& filePath) const
{
    if (thePrefs.wantsFileSavingLog())
        logDebug([&]() -> QString { return QStringLiteral("Saving clients credit list file \"%1\"").arg(filePath); });

    // encoded here, written by the background writer (MBs, fsync: stalled the core thread
    // on a slow disk); the file before stays as .bak for loadList
    SafeMemFile file;
    file.writeUInt8(CREDITFILE_VERSION);
    // Count entries with actual transfer data
    uint32 count = 0;
    for (auto& [key, credit] : m_clients) {
        if (credit->uploadedTotal() || credit->downloadedTotal())
            ++count;
    }
    file.writeUInt32(count);
    file.reserve(qint64(count) * qint64(sizeof(CreditStruct)) + 8);
    for (auto& [key, credit] : m_clients) {
        if (credit->uploadedTotal() || credit->downloadedTotal())
            file.write(&credit->m_credits, sizeof(CreditStruct));
    }
    BackgroundFileWriter::instance().write(filePath, file.takeBuffer(), BackgroundFileWriter::rotatingSave(theApp.commitFilesNow()));
    return true;
}

ClientCredits* ClientCreditsList::getCredit(const uint8* userHash)
{
    HashKeyOwn hk(userHash);
    auto it = m_clients.find(hk);
    if (it == m_clients.end()) {
        auto credits = std::make_unique<ClientCredits>(userHash, this);
        auto* ptr = credits.get();
        m_clients[HashKeyOwn(ptr->key())] = std::move(credits);
        ptr->setLastSeen();
        return ptr;
    }
    it->second->setLastSeen();
    return it->second.get();
}

void ClientCreditsList::process(const QString& filePath)
{
    auto now = std::chrono::steady_clock::now();
    if (now >= m_lastSaved + std::chrono::minutes(13)) {
        saveList(filePath);
        m_lastSaved = now;
    }
}

// ---------------------------------------------------------------------------
// ClientCreditsList — RSA secure identity
// ---------------------------------------------------------------------------

void ClientCreditsList::EvpKeyDeleter::operator()(EVP_PKEY* p) const
{
    EVP_PKEY_free(p);
}

ClientCreditsList::ClientCreditsList()
{
    initializeCrypting();
}

ClientCreditsList::~ClientCreditsList() = default;

bool ClientCreditsList::createKeyPair(const QString& keyPath)
{
    // Generate 384-bit RSA key (RSAKEYSIZE) matching original eMule / CryptoPP.
    // OpenSSL 3.x rejects keys < 512 bits via all standard generation APIs
    // (EVP_PKEY_keygen and RSA_generate_key_ex both fail).  We bypass this by
    // generating primes directly with the BIGNUM API and assembling the RSA
    // key manually.
    constexpr int kHalfBits = RSAKEYSIZE / 2; // 192

    BIGNUM* p    = BN_new();
    BIGNUM* q    = BN_new();
    BIGNUM* n    = BN_new();
    BIGNUM* d    = BN_new();
    BIGNUM* e    = BN_new();
    BIGNUM* p1   = BN_new();
    BIGNUM* q1   = BN_new();
    BIGNUM* phi  = BN_new();
    BIGNUM* dp   = BN_new();
    BIGNUM* dq   = BN_new();
    BIGNUM* qinv = BN_new();
    BN_CTX* ctx  = BN_CTX_new();
    BN_set_word(e, RSA_F4); // 65537

    auto cleanup = [&] {
        BN_free(p);  BN_free(q);  BN_free(n);  BN_free(d);  BN_free(e);
        BN_free(p1); BN_free(q1); BN_free(phi);
        BN_free(dp); BN_free(dq); BN_free(qinv);
        BN_CTX_free(ctx);
    };

    bool ok = false;
    for (int attempt = 0; attempt < 100 && !ok; ++attempt) {
        if (!BN_generate_prime_ex(p, kHalfBits, 0, nullptr, nullptr, nullptr))
            continue;
        if (!BN_generate_prime_ex(q, kHalfBits, 0, nullptr, nullptr, nullptr))
            continue;
        if (BN_cmp(p, q) == 0)
            continue;
        BN_mul(n, p, q, ctx);
        if (BN_num_bits(n) < RSAKEYSIZE)
            continue;
        // phi = (p-1)(q-1)
        BN_copy(p1, p); BN_sub_word(p1, 1);
        BN_copy(q1, q); BN_sub_word(q1, 1);
        BN_mul(phi, p1, q1, ctx);
        // d = e^(-1) mod phi
        if (BN_mod_inverse(d, e, phi, ctx))
            ok = true;
    }

    if (!ok) {
        logError(QStringLiteral("Failed to generate %1-bit RSA key pair").arg(RSAKEYSIZE));
        cleanup();
        return false;
    }

    // CRT parameters for efficient private-key operations
    BN_mod(dp, d, p1, ctx);
    BN_mod(dq, d, q1, ctx);
    BN_mod_inverse(qinv, q, p, ctx);

    // Assemble into legacy RSA struct (takes ownership of BN_dup'd values)
    RSA* rsa = RSA_new();
    RSA_set0_key(rsa, BN_dup(n), BN_dup(e), BN_dup(d));
    RSA_set0_factors(rsa, BN_dup(p), BN_dup(q));
    RSA_set0_crt_params(rsa, BN_dup(dp), BN_dup(dq), BN_dup(qinv));
    cleanup();

    EVP_PKEY* pkey = EVP_PKEY_new();
    if (!pkey || EVP_PKEY_assign_RSA(pkey, rsa) <= 0) {
        logError(QStringLiteral("EVP_PKEY_assign_RSA failed"));
        EVP_PKEY_free(pkey);
        RSA_free(rsa);
        return false;
    }
    // rsa now owned by pkey

    // DER-encode the private key
    int derLen = i2d_PrivateKey(pkey, nullptr);
    if (derLen <= 0) {
        EVP_PKEY_free(pkey);
        return false;
    }

    std::vector<uint8> derBuf(static_cast<std::size_t>(derLen));
    uint8* derPtr = derBuf.data();
    i2d_PrivateKey(pkey, &derPtr);
    EVP_PKEY_free(pkey);

    // Base64-encode and write to file (matching Crypto++ format)
    QByteArray derData(reinterpret_cast<const char*>(derBuf.data()), derLen);
    QByteArray base64 = derData.toBase64();

    QFile file(keyPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        logError(QStringLiteral("Failed to create key file: %1").arg(keyPath));
        return false;
    }
    file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    file.write(base64);
    file.close();

    logDebug([&]() -> QString { return QStringLiteral("RSA %1-bit key pair generated and saved to %2")
                .arg(RSAKEYSIZE).arg(keyPath); });
    return true;
}

void ClientCreditsList::initializeCrypting()
{
    if (!thePrefs.useSecureIdent()) {
        logInfo(QStringLiteral("Secure identification disabled in preferences"));
        return;
    }

    const QString configDir = thePrefs.configDir();
    if (configDir.isEmpty())
        return;
    const QString keyPath = QDir(configDir).filePath(QStringLiteral("cryptkey.dat"));

    // Generate key pair if file doesn't exist or is empty
    QFileInfo fi(keyPath);
    if (!fi.exists() || fi.size() == 0) {
        logDebug(QStringLiteral("No RSA key found, generating new key pair..."));
        if (!createKeyPair(keyPath)) {
            logError(QStringLiteral("RSA key pair generation failed — secure ident disabled"));
            return;
        }
    }

    QString error;
    m_signKey = loadKeyFile(keyPath, nullptr, &error);
    if (!m_signKey) {
        logError(error);
        return;
    }

    // Extract the public key in X.509 SubjectPublicKeyInfo format, matching
    // CryptoPP's X509PublicKey::Save() used by MFC eMule.  For 384-bit RSA
    // this is ~78 bytes, well within kMaxPubKeySize (80).
    int pubLen = i2d_PUBKEY(m_signKey.get(), nullptr);
    if (pubLen <= 0 || pubLen > kMaxPubKeySize) {
        logError(QStringLiteral("RSA public key size %1 exceeds maximum %2")
                     .arg(pubLen).arg(kMaxPubKeySize));
        m_signKey.reset();
        return;
    }

    uint8* pubPtr = m_myPublicKey.data();
    i2d_PUBKEY(m_signKey.get(), &pubPtr);
    m_myPublicKeyLen = static_cast<uint8>(pubLen);

    logDebug([&]() -> QString { return QStringLiteral("RSA secure identification initialized (public key: %1 bytes)")
                .arg(m_myPublicKeyLen); });
}

ClientCreditsList::KeyFileInfo ClientCreditsList::inspectKeyFile(const QString& keyPath)
{
    KeyFileInfo info;
    const EvpKeyPtr key = loadKeyFile(keyPath, &info.pkcs8, &info.error);
    if (!key)
        return info;

    const RSA* rsa = EVP_PKEY_get0_RSA(key.get());
    info.bits = rsa ? RSA_bits(rsa) : 0;
    if (info.bits != RSAKEYSIZE) {
        info.error = QStringLiteral("Key in %1 has %2 bits, expected %3")
                         .arg(argStr(keyPath), argStr(info.bits), argStr(RSAKEYSIZE));
        return info;
    }

    // Self-test with the calls createSignature() / verifyIdent() use
    static constexpr char kProbe[] = "eMule secure ident self-test";
    uint8 hash[SHA_DIGEST_LENGTH];
    SHA1(reinterpret_cast<const uint8*>(kProbe), sizeof(kProbe), hash);
    std::vector<uint8> sig(static_cast<std::size_t>(RSA_size(rsa)));
    unsigned int sigLen = 0;
    if (RSA_sign(NID_sha1, hash, SHA_DIGEST_LENGTH, sig.data(), &sigLen, const_cast<RSA*>(rsa)) != 1
        || RSA_verify(NID_sha1, hash, SHA_DIGEST_LENGTH, sig.data(), sigLen, const_cast<RSA*>(rsa)) != 1) {
        ERR_clear_error();
        info.error = QStringLiteral("Key in %1 fails the sign/verify self-test").arg(keyPath);
        return info;
    }

    info.ok = true;
    return info;
}

uint8 ClientCreditsList::createSignature(ClientCredits* target, uint8* output, uint8 maxSize,
                                         uint32 challengeIP, uint8 chaIPKind) const
{
    if (!m_signKey || !target)
        return 0;

    // Build message buffer: [target_pubkey][4-byte challenge_from][optional 5-byte IP+kind]
    // Maximum: kMaxPubKeySize + 4 + 4 + 1 = 89 bytes
    std::array<uint8, kMaxPubKeySize + 4 + 4 + 1> msgBuf{};
    uint32 msgLen = 0;

    // Append target's public key
    std::memcpy(msgBuf.data(), target->secureIdent(), target->secIDKeyLen());
    msgLen += target->secIDKeyLen();

    // Append challenge_from (the challenge the target gave us)
    pokeUInt32(msgBuf.data() + msgLen, target->cryptRndChallengeFrom);
    msgLen += 4;

    // Append IP + kind for v2 signatures
    // MFC checks byChaIPKind == 0 (literal) for v1; kCryptCipNoneClient (30) is
    // NOT the v1 sentinel — ProcessSignaturePacket sets chaIPKind=0 for v1.
    if (chaIPKind != 0) {
        pokeUInt32(msgBuf.data() + msgLen, challengeIP);
        msgLen += 4;
        msgBuf[msgLen] = chaIPKind;
        msgLen += 1;
    }

    // Sign with SHA-1 + RSA PKCS1 v1.5 (matching original RSASSA_PKCS1v15_SHA).
    // Use legacy RSA_sign API directly — OpenSSL 3.x provider layer rejects
    // EVP_DigestSign operations on RSA keys < 512 bits, but RSA_sign has no
    // such restriction.
    uint8 hash[SHA_DIGEST_LENGTH];
    SHA1(msgBuf.data(), msgLen, hash);

    const RSA* rsa = EVP_PKEY_get0_RSA(m_signKey.get());
    if (!rsa)
        return 0;

    const int keyBytes = RSA_size(rsa);
    if (keyBytes <= 0 || static_cast<uint32>(keyBytes) > maxSize)
        return 0;

    unsigned int rsaSigLen = 0;
    if (RSA_sign(NID_sha1, hash, SHA_DIGEST_LENGTH,
                 output, &rsaSigLen, const_cast<RSA*>(rsa)) != 1) {
        logDebug([&]() -> QString { return QStringLiteral("createSignature: RSA_sign failed — %1")
                       .arg(QLatin1StringView(ERR_reason_error_string(ERR_peek_last_error()))); });
        return 0;
    }

    if (rsaSigLen > maxSize)
        return 0;

    return static_cast<uint8>(rsaSigLen);
}

bool ClientCreditsList::verifyIdent(ClientCredits* target, const uint8* signature, uint8 sigSize,
                                    const Address& forIP, uint8 chaIPKind, const Address& seenAs)
{
    if (!target || target->secIDKeyLen() == 0)
        return false;

    // Load target's public key from their stored identity.
    // Both MFC/CryptoPP (X509PublicKey::Save) and our OpenSSL (i2d_PUBKEY) export
    // keys in X.509 SubjectPublicKeyInfo format — d2i_PUBKEY handles both.
    // On OpenSSL 3.x the result may be provider-backed; we extract raw BIGNUMs
    // to guarantee a legacy RSA struct that RSA_verify can use for sub-512-bit keys.
    const uint8* pubPtr = target->secureIdent();
    EVP_PKEY* tmpKey = d2i_PUBKEY(nullptr, &pubPtr, target->secIDKeyLen());

    // Extract raw RSA components (n, e) and rebuild as a guaranteed-legacy key.
    EVP_PKEY* peerKey = nullptr;
    if (tmpKey) {
        BIGNUM* n = nullptr;
        BIGNUM* e = nullptr;
        if (EVP_PKEY_get_bn_param(tmpKey, "n", &n) > 0 &&
            EVP_PKEY_get_bn_param(tmpKey, "e", &e) > 0) {
            RSA* legacyRsa = RSA_new();
            if (legacyRsa && RSA_set0_key(legacyRsa, n, e, nullptr) > 0) {
                // n, e ownership transferred to legacyRsa
                peerKey = EVP_PKEY_new();
                if (!peerKey || EVP_PKEY_assign_RSA(peerKey, legacyRsa) <= 0) {
                    EVP_PKEY_free(peerKey);
                    RSA_free(legacyRsa);
                    peerKey = nullptr;
                }
            } else {
                BN_free(n);
                BN_free(e);
                RSA_free(legacyRsa);
            }
        } else {
            BN_free(n);
            BN_free(e);
        }
        EVP_PKEY_free(tmpKey);
    }

    if (!peerKey) {
        ERR_clear_error();
        logDebug([&]() -> QString { return QStringLiteral("verifyIdent: d2i_PUBKEY failed for %1-byte key")
                       .arg(target->secIDKeyLen()); });
        if (target->m_identState == IdentState::IdNeeded)
            target->m_identState = IdentState::IdFailed;
        return false;
    }

    // Build message buffer: [our_pubkey][4-byte challenge_for][optional 5-byte IP+kind]
    std::array<uint8, kMaxPubKeySize + 4 + 4 + 1> msgBuf{};
    uint32 msgLen = 0;

    // Our public key
    std::memcpy(msgBuf.data(), m_myPublicKey.data(), m_myPublicKeyLen);
    msgLen += m_myPublicKeyLen;

    // challenge_for (the challenge we gave them)
    pokeUInt32(msgBuf.data() + msgLen, target->cryptRndChallengeFor);
    msgLen += 4;

    // IP + kind for v2 signatures
    // MFC checks byChaIPKind == 0 (literal) for v1; must match createSignature.
    if (chaIPKind != 0) {
        uint32 ip = 0;
        if (chaIPKind == kCryptCipLocalClient) {
            ip = forIP.toNetworkUint32();   // the wire form: 0 for an IPv6 peer, as before
        } else if (chaIPKind == kCryptCipRemoteClient) {
            if (seenAs.isIPv4()) {
                ip = seenAs.toNetworkUint32();
            } else if (theApp.serverConnect) {
                ip = theApp.serverConnect->isLowID()
                         ? theApp.serverConnect->localIP()
                         : theApp.serverConnect->clientID();
            }
        }
        pokeUInt32(msgBuf.data() + msgLen, ip);
        msgLen += 4;
        msgBuf[msgLen] = chaIPKind;
        msgLen += 1;
    }

    // Verify with SHA-1 + RSA PKCS1 v1.5.
    // Use legacy RSA_verify API directly — OpenSSL 3.x provider layer rejects
    // EVP_DigestVerify operations on RSA keys < 512 bits.
    uint8 hash[SHA_DIGEST_LENGTH];
    SHA1(msgBuf.data(), msgLen, hash);

    // Hex dump for debugging
    {
        QString hashHex;
        for (int i = 0; i < SHA_DIGEST_LENGTH; ++i)
            hashHex += QStringLiteral("%1").arg(hash[i], 2, 16, QLatin1Char('0'));
        QString sigHex;
        for (uint8 i = 0; i < std::min<uint8>(sigSize, 8); ++i)
            sigHex += QStringLiteral("%1").arg(signature[i], 2, 16, QLatin1Char('0'));
        logDebug([&]() -> QString { return QStringLiteral("verifyIdent: msgLen=%1 challenge=%2 sha1=%3 sig8=%4")
                     .arg(msgLen).arg(target->cryptRndChallengeFor).arg(hashHex).arg(sigHex); });
    }

    const RSA* rsa = EVP_PKEY_get0_RSA(peerKey);
    bool ok = rsa && RSA_verify(NID_sha1, hash, SHA_DIGEST_LENGTH,
                                signature, sigSize, const_cast<RSA*>(rsa)) == 1;

    if (!ok) {
        // Peer likely has a stale copy of our public key in their clients.met
        // (from a previous session with a different cryptkey.dat).  MFC eMule's
        // SetSecureIdent rejects key updates once nKeySize > 0, so peers that
        // previously verified us with an old key can never update it.
        // This is self-correcting as stale credit entries expire (~5 months).
        ERR_clear_error();
        if (thePrefs.logSecureIdent())
            logDebug(QStringLiteral("verifyIdent: RSA_verify failed — peer may have stale public key"));
    }

    EVP_PKEY_free(peerKey);

    if (ok) {
        target->verified(forIP);
    } else if (target->m_identState == IdentState::IdNeeded) {
        // Only an open check can fail. A record already identified for another IP stays
        // so, or anyone could void it with a junk signature (MFC ClientCredits.cpp:508).
        target->m_identState = IdentState::IdFailed;
    }

    return ok;
}

ClientCreditsList::EvpKeyPtr ClientCreditsList::loadKeyFile(const QString& keyPath, bool* pkcs8,
                                                            QString* error)
{
    if (pkcs8)
        *pkcs8 = false;
    const auto fail = [error](const QString& why) {
        ERR_clear_error();
        if (error)
            *error = why;
        return EvpKeyPtr{};
    };

    QFile file(keyPath);
    if (!file.open(QIODevice::ReadOnly))
        return fail(QStringLiteral("Cannot open key file: %1").arg(keyPath));

    // Base64 DER; MFC's encoder wraps lines, the decoder skips the breaks
    const QByteArray derData = QByteArray::fromBase64(file.readAll());
    file.close();
    if (derData.isEmpty())
        return fail(QStringLiteral("Key file %1 is empty or invalid base64").arg(keyPath));

    // Always a legacy RSA struct: OpenSSL 3.x providers reject RSA keys < 512 bits.
    // MFC (CryptoPP DEREncode) writes PKCS#8 PrivateKeyInfo, createKeyPair() PKCS#1.
    const auto* der = reinterpret_cast<const uint8*>(derData.constData());
    const auto derLen = static_cast<long>(derData.size());
    RSA* rsa = nullptr;

    const uint8* ptr = der;
    if (PKCS8_PRIV_KEY_INFO* p8 = d2i_PKCS8_PRIV_KEY_INFO(nullptr, &ptr, derLen)) {
        const unsigned char* inner = nullptr;
        int innerLen = 0;
        const X509_ALGOR* alg = nullptr;
        if (PKCS8_pkey_get0(nullptr, &inner, &innerLen, &alg, p8) == 1) {
            const ASN1_OBJECT* oid = nullptr;
            X509_ALGOR_get0(&oid, nullptr, nullptr, alg);
            if (OBJ_obj2nid(oid) == NID_rsaEncryption)
                rsa = d2i_RSAPrivateKey(nullptr, &inner, innerLen);
        }
        PKCS8_PRIV_KEY_INFO_free(p8);
        if (rsa && pkcs8)
            *pkcs8 = true;
    }
    if (!rsa) {
        ERR_clear_error();
        ptr = der;
        rsa = d2i_RSAPrivateKey(nullptr, &ptr, derLen);
    }
    if (!rsa)
        return fail(QStringLiteral("Failed to load RSA private key from %1").arg(keyPath));

    EvpKeyPtr key(EVP_PKEY_new());
    if (!key || EVP_PKEY_assign_RSA(key.get(), rsa) <= 0) {
        RSA_free(rsa);
        return fail(QStringLiteral("Failed to load RSA private key from %1").arg(keyPath));
    }
    return key; // rsa now owned by key
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

float ClientCredits::creditRatio(uint64 received, uint64 sent, bool newFormula)
{
    // eMule 0.48+ starts at 1 MiB, older clients at 1,000,000 bytes
    if (received < (newFormula ? 1048576u : 1000000u))
        return 1.0f;

    float result = sent != 0
        ? static_cast<float>(static_cast<double>(received) * 2.0 / static_cast<double>(sent))
        : 10.0f;

    // Exponential max based on received data (9.2MB → 3.34, 100MB → 10.0)
    const float result2 = std::sqrt(static_cast<float>(static_cast<double>(received) / 1048576.0) + 2.0f);

    if (newFormula) {
        // Linear ramp for the first chunk (1MB → 1.01, 9.2MB → 3.34)
        const float result3 = received < 9646899
            ? static_cast<float>(received - 1048576) / 8598323.0f * 2.34f + 1.0f
            : 10.0f;
        result = std::min(result, std::min(result2, result3));
    } else {
        result = std::min(result, result2);
    }

    return std::clamp(result, 1.0f, 10.0f);
}

std::optional<std::vector<CreditStruct>> ClientCreditsList::readRecords(const QString& filePath)
{
    BackgroundFileWriter::instance().flush(filePath);   // a save of this run still queued
    if (auto records = readFile(filePath))
        return records;
    // saveList keeps the previous file as .bak: a damaged one must not cost all credits
    const QString bak = filePath + QStringLiteral(".bak");
    if (!QFileInfo::exists(filePath) || !QFileInfo::exists(bak))
        return std::nullopt;
    logWarning(QStringLiteral("Credit file damaged, reading %1").arg(QFileInfo(bak).fileName()));
    return readFile(bak);
}

std::optional<std::vector<CreditStruct>> ClientCreditsList::readFile(const QString& filePath)
{
    SafeFile file;
    if (!file.open(filePath, QIODevice::ReadOnly)) {
        logWarning(QStringLiteral("Failed to load credit file \"%1\", 0 clients are known").arg(filePath));
        return std::nullopt;
    }

    try {
        uint8 version = file.readUInt8();
        if (version != CREDITFILE_VERSION && version != CREDITFILE_VERSION_29) {
            logWarning(QStringLiteral("Credit file has unsupported version: %1").arg(version));
            return std::nullopt;
        }

        uint32 count = file.readUInt32();
        const auto expired = static_cast<uint32>(std::time(nullptr) - DAY2S(150));
        uint32 deleted = 0;
        std::vector<CreditStruct> records;
        records.reserve(std::min<uint32>(count, 1u << 20));

        for (uint32 i = 0; i < count; ++i) {
            CreditStruct cs{};
            std::size_t readSize = (version == CREDITFILE_VERSION_29)
                ? sizeof(CreditStruct_29a)
                : sizeof(CreditStruct);
            file.read(&cs, static_cast<qint64>(readSize));

            if (cs.lastSeen < expired)
                ++deleted;
            else
                records.push_back(cs);
        }

        // MFC wording: "Creditfile loaded, %u clients are known"
        if (deleted > 0)
            logInfo(QStringLiteral("Credit file loaded, %1 clients are known (%2 expired entries skipped)")
                        .arg(count - deleted).arg(deleted));
        else
            logInfo(QStringLiteral("Credit file loaded, %1 clients are known").arg(count));

        return records;
    } catch (const FileException& e) {
        logError(QStringLiteral("Error reading credit file: %1").arg(QLatin1StringView(e.what())));
        return std::nullopt;
    }
}

void ClientCreditsList::takeRecords(const std::vector<CreditStruct>& records)
{
    m_clients.clear();
    for (const CreditStruct& cs : records) {
        auto credits = std::make_unique<ClientCredits>(cs, this);
        HashKeyOwn hk(credits->key());
        m_clients[hk] = std::move(credits);
    }
}

} // namespace eMule
