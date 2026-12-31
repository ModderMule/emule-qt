#pragma once
/// @file ServerCryptHelper.h
/// @brief Builds obfuscated server datagrams for tests.

#include "crypto/MD5Hash.h"
#include "utils/OtherFunctions.h"
#include "utils/Opcodes.h"

#include <QByteArray>

#include <cstring>

namespace eMule::testing {

/// Server->client obfuscated frame (magic 0xA5), as tst_EncryptedDatagram builds it.
inline QByteArray encryptForServer(const QByteArray& plain, uint32 baseKey)
{
    constexpr uint8  kMagicServerClient = 0xA5;
    constexpr uint32 kSyncServer        = 0x13EF24D5u;
    const uint16 randomKeyPart = getRandomUInt16();
    uint8 keyData[7];
    pokeUInt32(keyData, baseKey);
    keyData[4] = kMagicServerClient;
    pokeUInt16(&keyData[5], randomKeyPart);
    MD5Hasher md5(keyData, sizeof keyData);
    RC4Key key = rc4CreateKey({md5.getRawHash(), 16}, true);
    QByteArray frame(3 + 4 + 1 + plain.size(), '\0');
    auto* buf = reinterpret_cast<uint8*>(frame.data());
    buf[0] = 0x01;
    pokeUInt16(&buf[1], randomKeyPart);
    pokeUInt32(&buf[3], kSyncServer);
    buf[7] = 0;
    std::memcpy(&buf[8], plain.constData(), size_t(plain.size()));
    rc4Crypt(&buf[3], uint32(4 + 1 + plain.size()), key);
    return frame;
}

} // namespace eMule::testing
