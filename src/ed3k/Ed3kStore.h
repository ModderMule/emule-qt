#pragma once

/// @file Ed3kStore.h
/// @brief Files of the ed3k node under Config/ed3k/: the key file and the state blobs.
///
/// The key file (node.key) is 32 random bytes, created once with owner-only
/// permissions and never overwritten. State blobs are written atomically. Owner-only is
/// 0600, or on Windows a protected DACL for the current user (Ed3kKeyFile ownerOnly).

#include <QByteArray>
#include <QString>

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>

namespace eMule::ed3k {

using Seed = std::array<std::uint8_t, 32>;

/// Config/ed3k inside @p configDir.
[[nodiscard]] QString stateDir(const QString& configDir);

/// Reads node.key in @p dir, or creates it (32 bytes from the CSPRNG, 0600).
/// nullopt: unreadable, wrong size or not creatable; an existing file is never
/// replaced. Never logs the seed. The caller wipes the result (wipe()).
[[nodiscard]] std::optional<Seed> loadOrCreateKey(const QString& dir, QString* error = nullptr);

/// The eD2K user hash derived from the node ID of node.key under <@p configDir>/ed3k
/// (Protocol.md §14.2); creates the key file when missing. nullopt: no key.
[[nodiscard]] std::optional<std::array<std::uint8_t, 16>> derivedUserHash(const QString& configDir,
                                                                         QString* error = nullptr);

/// A derived-looking @p current hash that no longer names node.key (key lost or replaced
/// later): the hash to use instead. nullopt: random hash, already right, or no key.
[[nodiscard]] std::optional<std::array<std::uint8_t, 16>> staleDerivedUserHash(
    const QString& configDir, const std::array<std::uint8_t, 16>& current);

/// The same for any 32-byte secret file @p name in @p dir (credit.key ...): created from
/// the CSPRNG until @p accept takes the bytes (null: any), 0600, never replaced here.
[[nodiscard]] std::optional<Seed> loadOrCreateSecret(const QString& dir, const QString& name,
                                                     const std::function<bool(const Seed&)>& accept,
                                                     QString* error = nullptr);
/// Reads the 32-byte secret file @p name in @p dir; nullopt when missing or not 32 bytes.
[[nodiscard]] std::optional<Seed> loadSecret(const QString& dir, const QString& name);
/// Replaces the secret file @p name in @p dir with @p secret atomically, owner-only (import,
/// a new key). Never logs it.
bool replaceSecret(const QString& dir, const QString& name, const Seed& secret, QString* error = nullptr);

/// The bytes of @p path; empty when missing or unreadable. A writeBlobLater still on its
/// way is read back.
[[nodiscard]] QByteArray readBlob(const QString& path);

/// Writes @p data to @p path atomically (QSaveFile), owner-only permissions.
bool writeBlob(const QString& path, std::span<const std::byte> data);
/// writeBlob on the background writer (report 23: the sync stalled the core); newest data
/// per path wins. Before removing such a file: forgetBlobWrites.
void writeBlobLater(const QString& path, std::span<const std::byte> data);
/// Drops writeBlobLater data still queued for @p path (or every path under it, a folder).
void forgetBlobWrites(const QString& path);
/// Removes @p path on the background writer, in order with writeBlobLater: a later write
/// wins, readBlob reads it empty meanwhile. No unlink on the main thread (a stalled disk).
void removeBlobLater(const QString& path);
/// Waits until every writeBlobLater is on disk (a stop).
void flushBlobWrites();
/// The same for @p path alone.
void flushBlobWrites(const QString& path);
/// A stop's flush (shutdown, or a node restart after a settings save): only the writes under
/// @p stateDir; the others land on their own, the app flushes all before exit. Was
/// flushBlobWrites(): waited for .part.met saves on a slow or dead temp mount (rclone).
void flushBlobWritesOnStop(const QString& stateDir);
/// The last writeBlobLater of @p path failed (after the writer's retries): write it again.
[[nodiscard]] bool blobWriteFailed(const QString& path);

/// Overwrites @p buf with zeros in a way the compiler keeps.
void wipe(std::span<std::uint8_t> buf);
void wipe(QByteArray& buf);

/// A 32-byte secret (room key, member key ...) wiped when it goes; never logged.
class Secret {
public:
    explicit Secret(const Seed& seed) : m_seed(seed) {}
    ~Secret() { wipe(std::span<std::uint8_t>{m_seed}); }
    Secret(const Secret&) = delete;
    Secret& operator=(const Secret&) = delete;
    [[nodiscard]] const Seed& expose() const { return m_seed; }

private:
    Seed m_seed;
};

} // namespace eMule::ed3k
