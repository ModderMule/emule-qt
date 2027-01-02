#include "pch.h"
/// @file SafeFile.cpp
/// @brief Portable file I/O class implementations.

#include "SafeFile.h"
#include "StringUtils.h"

#include <QIODevice>
#include <QStringDecoder>

#include <filesystem>
#include <system_error>

#ifdef Q_OS_WIN
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif


namespace eMule {

// ---------------------------------------------------------------------------
// FileDataIO — typed readers
// ---------------------------------------------------------------------------

uint8 FileDataIO::readUInt8()
{
    uint8 val{};
    read(&val, sizeof val);
    return val;
}

uint16 FileDataIO::readUInt16()
{
    uint16 val{};
    read(&val, sizeof val);
    return val;
}

uint32 FileDataIO::readUInt32()
{
    uint32 val{};
    read(&val, sizeof val);
    return val;
}

uint64 FileDataIO::readUInt64()
{
    uint64 val{};
    read(&val, sizeof val);
    return val;
}

void FileDataIO::readHash16(uint8* hash)
{
    read(hash, 16);
}

QString FileDataIO::readString(bool optUTF8)
{
    const uint16 rawSize = readUInt16();
    return readString(optUTF8, rawSize);
}

QString FileDataIO::readString(bool optUTF8, uint32 rawSize)
{
    if (rawSize == 0)
        return {};

    const qint64 pos = position();
    const qint64 len = length();
    if (len < pos || static_cast<qint64>(rawSize) > len - pos)
        throw FileException("String length exceeds remaining data");

    QByteArray raw(static_cast<qsizetype>(rawSize), Qt::Uninitialized);
    read(raw.data(), rawSize);

    // Check for UTF-8 BOM (0xEF 0xBB 0xBF)
    if (rawSize >= 3
        && static_cast<uint8>(raw[0]) == 0xEF
        && static_cast<uint8>(raw[1]) == 0xBB
        && static_cast<uint8>(raw[2]) == 0xBF) {
        return QString::fromUtf8(raw.constData() + 3, static_cast<qsizetype>(rawSize) - 3);
    }

    if (optUTF8 || (m_guessUtf8 && looksLikeUtf8(raw))) {
        // Try UTF-8 decoding
        auto codec = QStringDecoder(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless);
        QString result = codec(raw);
        if (!codec.hasError())
            return result;
    }

    // MFC takes the local codepage; Windows-1252 is the one most names come in
    return decodeCp1252(raw);
}

// ---------------------------------------------------------------------------
// FileDataIO — typed writers
// ---------------------------------------------------------------------------

void FileDataIO::writeUInt8(uint8 val)
{
    write(&val, sizeof val);
}

void FileDataIO::writeUInt16(uint16 val)
{
    write(&val, sizeof val);
}

void FileDataIO::writeUInt32(uint32 val)
{
    write(&val, sizeof val);
}

void FileDataIO::writeUInt64(uint64 val)
{
    write(&val, sizeof val);
}

void FileDataIO::writeHash16(const uint8* hash)
{
    write(hash, 16);
}

void FileDataIO::writeString(const QString& str, UTF8Mode encode)
{
    QByteArray raw;
    switch (encode) {
    case UTF8Mode::Raw:
        raw = str.toUtf8();
        break;
    case UTF8Mode::OptBOM: {
        // Check if the string contains non-ASCII characters
        bool hasNonAscii = false;
        for (auto ch : str) {
            if (ch.unicode() > 0x7F) {
                hasNonAscii = true;
                break;
            }
        }
        if (hasNonAscii) {
            // Write BOM + UTF-8
            raw.reserve(3 + str.size() * 4);
            raw.append('\xEF');
            raw.append('\xBB');
            raw.append('\xBF');
            raw.append(str.toUtf8());
        } else {
            raw = str.toLatin1();
        }
        break;
    }
    case UTF8Mode::None:
    default:
        raw = encodeCp1252(str);
        break;
    }

    if (raw.size() > 0xFFFF)
        throw FileException("String too long for 16-bit length prefix");

    const auto len = static_cast<uint16>(raw.size());
    writeUInt16(len);
    if (len > 0)
        write(raw.constData(), len);
}

void FileDataIO::writeLongString(const QString& str, UTF8Mode encode)
{
    QByteArray raw;
    switch (encode) {
    case UTF8Mode::Raw:
        raw = str.toUtf8();
        break;
    case UTF8Mode::OptBOM: {
        bool hasNonAscii = false;
        for (auto ch : str) {
            if (ch.unicode() > 0x7F) {
                hasNonAscii = true;
                break;
            }
        }
        if (hasNonAscii) {
            raw.reserve(3 + str.size() * 4);
            raw.append('\xEF');
            raw.append('\xBB');
            raw.append('\xBF');
            raw.append(str.toUtf8());
        } else {
            raw = str.toLatin1();
        }
        break;
    }
    case UTF8Mode::None:
    default:
        raw = encodeCp1252(str);
        break;
    }

    const auto len = static_cast<uint32>(raw.size());
    writeUInt32(len);
    if (len > 0)
        write(raw.constData(), len);
}

// ---------------------------------------------------------------------------
// SafeFile
// ---------------------------------------------------------------------------

SafeFile::SafeFile(const QString& filePath, QIODevice::OpenMode mode)
{
    if (!open(filePath, mode))
        throw FileException("Failed to open file: " + filePath.toStdString());
}

SafeFile::~SafeFile()
{
    close();
}

bool SafeFile::open(const QString& filePath, QIODevice::OpenMode mode)
{
    m_file.setFileName(filePath);
    return m_file.open(mode);
}

void SafeFile::close()
{
    if (m_file.isOpen())
        m_file.close();
}

void SafeFile::commit(bool sync)
{
    if (!m_file.isOpen())
        return;

    const std::string name = m_file.fileName().toStdString();
    const bool ok = sync ? flushToDisk(m_file) : m_file.flush();
    m_file.close();
    if (!ok || m_file.error() != QFileDevice::NoError)
        throw FileException("Failed to commit file: " + name);
}

bool flushToDisk(QFile& file)
{
    if (!file.flush())
        return false;
    const int fd = file.handle();
#if defined(Q_OS_WIN)
    return fd >= 0 && ::_commit(fd) == 0;
#elif defined(Q_OS_MACOS)
    // fsync() alone leaves the data in the drive cache on macOS.
    return fd >= 0 && (::fcntl(fd, F_FULLFSYNC) == 0 || ::fsync(fd) == 0);
#else
    return fd >= 0 && ::fsync(fd) == 0;
#endif
}

void commitAndReplace(SafeFile& file, const QString& tmpPath, const QString& finalPath, bool sync)
{
    try {
        file.commit(sync);
    } catch (...) {
        file.close();
        QFile::remove(tmpPath);
        throw;
    }

    // Previous generation becomes the backup. If that fails the swap below still
    // replaces it in one step, so there is never a moment without a file.
    const QString bakPath = finalPath + QStringLiteral(".bak");
    QFile::remove(bakPath);
    const bool backedUp = QFile::exists(finalPath) && QFile::rename(finalPath, bakPath);

    std::error_code ec;
    std::filesystem::rename(std::filesystem::path(tmpPath.toStdU16String()),
                            std::filesystem::path(finalPath.toStdU16String()), ec);
    if (ec) {
        if (backedUp && !QFile::exists(finalPath))
            QFile::rename(bakPath, finalPath);
        QFile::remove(tmpPath);
        throw FileException("Failed to replace " + finalPath.toStdString() + ": " + ec.message());
    }
}

bool SafeFile::isOpen() const
{
    return m_file.isOpen();
}

QString SafeFile::filePath() const
{
    return m_file.fileName();
}

qint64 SafeFile::read(void* buf, qint64 count)
{
    const qint64 bytesRead = m_file.read(static_cast<char*>(buf), count);
    if (bytesRead < count)
        throw FileException("Failed to read requested bytes from file");
    return bytesRead;
}

void SafeFile::write(const void* buf, qint64 count)
{
    const qint64 bytesWritten = m_file.write(static_cast<const char*>(buf), count);
    if (bytesWritten < count)
        throw FileException("Failed to write requested bytes to file");
}

qint64 SafeFile::seek(qint64 offset, int from)
{
    qint64 newPos = 0;
    switch (from) {
    case 0: // SEEK_SET
        newPos = offset;
        break;
    case 1: // SEEK_CUR
        newPos = m_file.pos() + offset;
        break;
    case 2: // SEEK_END
        newPos = m_file.size() + offset;
        break;
    default:
        throw FileException("Invalid seek origin");
    }
    if (!m_file.seek(newPos))
        throw FileException("Seek failed");
    return m_file.pos();
}

qint64 SafeFile::position() const
{
    return m_file.pos();
}

qint64 SafeFile::length() const
{
    return m_file.size();
}

// ---------------------------------------------------------------------------
// SafeMemFile
// ---------------------------------------------------------------------------

SafeMemFile::SafeMemFile()
{
    m_buffer.setBuffer(&m_data);
    m_buffer.open(QIODevice::ReadWrite);
}

SafeMemFile::SafeMemFile(const QByteArray& data)
    : m_data(data)
{
    m_buffer.setBuffer(&m_data);
    m_buffer.open(QIODevice::ReadOnly);
}

SafeMemFile::SafeMemFile(const uint8* data, qint64 size)
    : m_data(reinterpret_cast<const char*>(data), size)
{
    m_buffer.setBuffer(&m_data);
    m_buffer.open(QIODevice::ReadOnly);
}

SafeMemFile::~SafeMemFile()
{
    m_buffer.close();
}

const QByteArray& SafeMemFile::buffer() const
{
    return m_data;
}

QByteArray SafeMemFile::takeBuffer()
{
    m_buffer.close();
    QByteArray result = std::move(m_data);
    m_data.clear();
    m_buffer.setBuffer(&m_data);
    m_buffer.open(QIODevice::ReadWrite);
    return result;
}

qint64 SafeMemFile::read(void* buf, qint64 count)
{
    const qint64 bytesRead = m_buffer.read(static_cast<char*>(buf), count);
    if (bytesRead < count)
        throw FileException("Attempt to read past end of memory file");
    return bytesRead;
}

void SafeMemFile::write(const void* buf, qint64 count)
{
    const qint64 bytesWritten = m_buffer.write(static_cast<const char*>(buf), count);
    if (bytesWritten < count)
        throw FileException("Failed to write to memory file");
}

qint64 SafeMemFile::seek(qint64 offset, int from)
{
    qint64 newPos = 0;
    switch (from) {
    case 0: // SEEK_SET
        newPos = offset;
        break;
    case 1: // SEEK_CUR
        newPos = m_buffer.pos() + offset;
        break;
    case 2: // SEEK_END
        newPos = m_buffer.size() + offset;
        break;
    default:
        throw FileException("Invalid seek origin");
    }
    if (!m_buffer.seek(newPos))
        throw FileException("Seek failed in memory file");
    return m_buffer.pos();
}

qint64 SafeMemFile::position() const
{
    return m_buffer.pos();
}

qint64 SafeMemFile::length() const
{
    return m_buffer.size();
}

} // namespace eMule
