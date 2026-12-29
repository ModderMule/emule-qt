/// @file Ed3kStore.cpp
/// @brief Key file and state blobs of the ed3k node — implementation.

#include "Ed3kStore.h"
#include "Ed3kFfi.h"
#include "Ed3kKeyFile.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/Log.h"
#include "utils/OwnerOnly.h"
#include "utils/ShutdownFlag.h"
#include "utils/ArgStr.h"

#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>

#include <openssl/crypto.h>
#include <openssl/rand.h>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace eMule::ed3k {

namespace {

/// Creates @p path exclusively with owner-only permissions and writes @p seed.
bool createKeyFile(const QString& path, const Seed& seed, QString* error)
{
#ifdef Q_OS_UNIX
    // O_EXCL: never replaces a file; 0600 from the first byte on
    const QByteArray native = QFile::encodeName(path);
    const int fd = ::open(native.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (fd < 0) {
        if (error)
            *error = QStringLiteral("create %1: errno %2").arg(argStr(path), argStr(errno));
        return false;
    }
    std::size_t done = 0;
    while (done < seed.size()) {
        const ssize_t n = ::write(fd, seed.data() + done, seed.size() - done);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            break;
        }
        done += static_cast<std::size_t>(n);
    }
    const bool synced = ::fsync(fd) == 0;
    ::close(fd);
    if (done != seed.size() || !synced) {
        ::unlink(native.constData());
        if (error)
            *error = QStringLiteral("write %1 failed").arg(path);
        return false;
    }
    return true;
#else
    // was: ToDo: owner-only DACL on Windows (SetNamedSecurityInfoW, as packmule-node disk.rs)
    // (done: ownerOnly, set on the empty file before the seed is written)
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        if (error)
            *error = QStringLiteral("create %1: %2").arg(path, f.errorString());
        return false;
    }
    f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    if (!ownerOnly(path, error)) {
        f.close();
        f.remove();
        return false;
    }
    const qint64 n = f.write(reinterpret_cast<const char*>(seed.data()), qint64(seed.size()));
    const bool ok = n == qint64(seed.size()) && f.flush();
    f.close();
    if (!ok) {
        f.remove();
        if (error)
            *error = QStringLiteral("write %1 failed").arg(path);
    }
    return ok;
#endif
}

} // namespace

QString stateDir(const QString& configDir)
{
    return QDir(configDir).filePath(QStringLiteral("ed3k"));
}

std::optional<Seed> loadOrCreateKey(const QString& dir, QString* error)
{
    return loadOrCreateSecret(dir, QStringLiteral("node.key"), {}, error);
}

std::optional<std::array<std::uint8_t, 16>> derivedUserHash(const QString& configDir, QString* error)
{
    std::optional<Seed> seed = loadOrCreateKey(stateDir(configDir), error);
    if (!seed)
        return std::nullopt;
    const ::ed3k::NodeId id = ::ed3k::seedNodeId(*seed);
    wipe(*seed);
    return ::ed3k::userHash(id);
}

std::optional<std::array<std::uint8_t, 16>> staleDerivedUserHash(const QString& configDir,
                                                                   const std::array<std::uint8_t, 16>& current)
{
    // a random (legacy / imported) hash stays: only §14.2 hashes must match the node
    if (!::ed3k::userHashHint(current))
        return std::nullopt;
    auto derived = derivedUserHash(configDir);
    if (!derived || *derived == current)
        return std::nullopt;
    return derived;
}

std::optional<Seed> loadOrCreateSecret(const QString& dir, const QString& name,
                                       const std::function<bool(const Seed&)>& accept, QString* error)
{
    if (!QDir().mkpath(dir)) {
        if (error)
            *error = QStringLiteral("cannot create %1").arg(dir);
        return std::nullopt;
    }
    const QString path = QDir(dir).filePath(name);
    Seed seed{};
    if (QFile::exists(path)) {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) {
            if (error)
                *error = QStringLiteral("read %1: %2").arg(path, f.errorString());
            return std::nullopt;
        }
        QByteArray raw = f.read(qint64(seed.size()) + 1);
        const bool sized = raw.size() == qsizetype(seed.size());
        if (sized)
            std::copy(raw.cbegin(), raw.cend(), reinterpret_cast<char*>(seed.data()));
        wipe(raw);
        if (!sized) {
            // never replaced: the node ID of the user is in it
            if (error)
                *error = QStringLiteral("%1 is not 32 bytes; not replaced").arg(path);
            return std::nullopt;
        }
#ifdef Q_OS_WIN
        // one made before the DACL was set (or copied in): owner-only from now on
        f.close();
        (void)ownerOnly(path);
#endif
        return seed;
    }
    // a few tries: a credit key must be below the order of the curve (all but ~2^-128)
    for (int tries = 0;; ++tries) {
        if (RAND_bytes(seed.data(), int(seed.size())) != 1) {
            wipe(seed);
            if (error)
                *error = QStringLiteral("no random bytes for the key");
            return std::nullopt;
        }
        if (!accept || accept(seed))
            break;
        if (tries >= 8) {
            wipe(seed);
            if (error)
                *error = QStringLiteral("no usable key from the random bytes");
            return std::nullopt;
        }
    }
    if (!createKeyFile(path, seed, error)) {
        wipe(seed);
        return std::nullopt;
    }
    return seed;
}

std::optional<Seed> loadSecret(const QString& dir, const QString& name)
{
    QFile f(QDir(dir).filePath(name));
    if (!f.open(QIODevice::ReadOnly))
        return std::nullopt;
    Seed seed{};
    QByteArray raw = f.read(qint64(seed.size()) + 1);
    const bool sized = raw.size() == qsizetype(seed.size());
    if (sized)
        std::copy(raw.cbegin(), raw.cend(), reinterpret_cast<char*>(seed.data()));
    wipe(raw);
    if (!sized)
        return std::nullopt;
    return seed;
}

bool replaceSecret(const QString& dir, const QString& name, const Seed& secret, QString* error)
{
    if (!QDir().mkpath(dir)) {
        if (error)
            *error = QStringLiteral("cannot create %1").arg(dir);
        return false;
    }
    // writeBlob: a temporary file owner-only before the first byte, then renamed
    // was: ToDo: owner-only DACL on Windows (as createKeyFile) (done: writeBlob → ownerOnly)
    const QString path = QDir(dir).filePath(name);
    if (!writeBlob(path, std::as_bytes(std::span{secret}))) {
        if (error)
            *error = QStringLiteral("write %1 failed").arg(path);
        return false;
    }
    return true;
}

QByteArray readBlob(const QString& path)
{
    if (auto queued = BackgroundFileWriter::instance().pending(path))
        return *std::move(queued);
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    // readAll leaves 8 KB behind the few hundred bytes of a record, and hundreds are kept
    QByteArray data = f.readAll();
    data.squeeze();
    return data;
}

bool writeBlob(const QString& path, std::span<const std::byte> data)
{
    // was: QSaveFile, then ownerOnly after the rename; the new file had its folder's ACL meanwhile
    QString error;
    if (writeOwnerOnly(path, QByteArrayView(reinterpret_cast<const char*>(data.data()), qsizetype(data.size())), &error))
        return true;
    logWarning(QStringLiteral("writeBlob: %1").arg(error));
    return false;
}

void writeBlobLater(const QString& path, std::span<const std::byte> data)
{
    BackgroundFileWriter::instance().write(
        path, QByteArray(reinterpret_cast<const char*>(data.data()), qsizetype(data.size())),
        [](const QString& p, const QByteArray& bytes) {
            QDir().mkpath(QFileInfo(p).absolutePath());
            return writeBlob(p, std::as_bytes(std::span{bytes.constData(), std::size_t(bytes.size())}));
        });
}

void removeBlobLater(const QString& path)
{
    // after the writes queued before it: a move writes the new file first
    BackgroundFileWriter::instance().writeAfterOthers(path, {}, [](const QString& p, const QByteArray&) {
        return !QFile::exists(p) || QFile::remove(p);
    });
}

void forgetBlobWrites(const QString& path)
{
    auto& writer = BackgroundFileWriter::instance();
    writer.discard(path);
    writer.discardUnder(path);
}

void flushBlobWrites(const QString& path)
{
    BackgroundFileWriter::instance().flush(path);
}

void flushBlobWrites()
{
    BackgroundFileWriter::instance().flush();
}

void flushBlobWritesOnStop(const QString& stateDir)
{
    // was: every write unless the app shuts down; a settings save stops the node too and hung
    // for good behind one .part.met on a dead cloud mount
    BackgroundFileWriter::instance().flushUnder(stateDir);
}

bool blobWriteFailed(const QString& path)
{
    return BackgroundFileWriter::instance().failed(path);
}

void wipe(std::span<std::uint8_t> buf)
{
    if (!buf.empty())
        OPENSSL_cleanse(buf.data(), buf.size());
}

void wipe(QByteArray& buf)
{
    if (!buf.isEmpty())
        OPENSSL_cleanse(buf.data(), std::size_t(buf.size()));
    buf.clear();
}

} // namespace eMule::ed3k
