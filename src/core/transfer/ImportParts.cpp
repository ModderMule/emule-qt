#include "pch.h"
/// @file ImportParts.cpp
/// @brief Import completed parts from a source file into a PartFile.
///
/// Iterates over each part, checks the gap list for incomplete regions,
/// reads data from the source file, verifies MD4 hash, and writes matching
/// parts to the PartFile.

#include "transfer/ImportParts.h"
#include "crypto/MD4Hash.h"
#include "files/PartFile.h"
#include "transfer/DownloadQueue.h"
#include "app/AppContext.h"
#include "utils/HashReads.h"
#include "utils/Log.h"
#include "utils/OtherFunctions.h"

#include <QFile>
#include <QCoreApplication>
#include <QFileInfo>
#include <QHash>
#include <QThreadPool>
#include <QTimer>

#include <array>
#include <cstring>
#include <optional>


namespace eMule {

namespace {

/// Background imports: download hash → source path and next part.
struct PartImport {
    QString path;
    uint32 nextPart = 0;
    int imported = 0;
    quint64 run = 0;   ///< tells a late worker answer from a newer import of the file
};

QHash<QString, PartImport>& partImports()
{
    static QHash<QString, PartImport> imports;
    return imports;
}

PartFile* partFileOf(const QString& hashHex)
{
    uint8 hash[16]{};
    if (!theApp.downloadQueue || decodeBase16(hashHex, hash, 16) != 16)
        return nullptr;
    PartFile* file = theApp.downloadQueue->fileByID(hash);
    return file && file->status() != PartFileStatus::Complete ? file : nullptr;
}

void stepPartImport(const QString& hashHex);

/// A part still missing and the MD4 its data must have.
struct PartWanted {
    std::array<uint8, 16> md4{};
    uint64 start = 0;
    uint64 length = 0;
};

std::optional<PartWanted> partWanted(const PartFile* partFile, uint32 part)
{
    // Any part not yet complete, a partly downloaded one too (MFC ImportParts.cpp:62):
    // a source part that passes MD4 is the right data, so overwriting what is there is safe
    if (!partFile || part >= partFile->partCount() || partFile->isComplete(part))
        return std::nullopt;

    // The expected hash; a single-part file is hashed as a whole
    const uint8* expectedHash = partFile->fileIdentifier().getMD4PartHash(part);
    if (!expectedHash && partFile->partCount() == 1)
        expectedHash = partFile->fileHash();
    if (!expectedHash)
        return std::nullopt;

    PartWanted wanted;
    std::memcpy(wanted.md4.data(), expectedHash, wanted.md4.size());
    wanted.start = static_cast<uint64>(part) * PARTSIZE;
    wanted.length = std::min<uint64>(wanted.start + PARTSIZE, partFile->fileSize()) - wanted.start;
    return wanted;
}

/// The part's bytes when they have the wanted MD4, else empty. Any thread.
QByteArray readPart(const QString& sourceFilePath, const PartWanted& wanted)
{
    QFile sourceFile(sourceFilePath);
    if (!sourceFile.open(QIODevice::ReadOnly) || !sourceFile.seek(static_cast<qint64>(wanted.start)))
        return {};
    QByteArray data = sourceFile.read(static_cast<qint64>(wanted.length));
    if (static_cast<uint64>(data.size()) != wanted.length)
        return {};

    MD4Hasher hasher;
    hasher.add(reinterpret_cast<const uint8*>(data.constData()), static_cast<size_t>(data.size()));
    hasher.finish();
    return md4equ(hasher.getHash(), wanted.md4.data()) ? data : QByteArray();
}

/// Through the write buffer, as MFC OnImportPart: flush, part verification and
/// file completion all run as for downloaded data.
bool takePart(PartFile* partFile, const PartWanted& wanted, const QByteArray& data)
{
    return !data.isEmpty()
        && partFile->writeToBuffer(wanted.length, reinterpret_cast<const uint8*>(data.constData()),
                                   wanted.start, wanted.start + wanted.length - 1, nullptr, Address{}) > 0;
}

} // namespace

bool canImportParts(const PartFile* partFile, const QString& sourceFilePath)
{
    if (!partFile || sourceFilePath.isEmpty() || partFile->partCount() == 0)
        return false;
    const QFileInfo fi(sourceFilePath);
    // Parts are matched by offset, so the source has to be the same size
    return fi.exists() && fi.isFile() && fi.size() > 0
        && static_cast<uint64>(fi.size()) == partFile->fileSize();
}

bool importPart(PartFile* partFile, const QString& sourceFilePath, uint32 part)
{
    const std::optional<PartWanted> wanted = partWanted(partFile, part);
    return wanted && takePart(partFile, *wanted, readPart(sourceFilePath, *wanted));
}

int importParts(PartFile* partFile, const QString& sourceFilePath,
                std::function<void(int percent)> progressCallback)
{
    if (!canImportParts(partFile, sourceFilePath))
        return 0;

    if (progressCallback)
        progressCallback(0);

    const uint16 totalParts = partFile->partCount();
    int importedCount = 0;
    for (uint32 part = 0; part < totalParts; ++part) {
        if (!importPart(partFile, sourceFilePath, part))
            continue;
        ++importedCount;
        if (progressCallback)
            progressCallback(static_cast<int>((static_cast<uint64>(part + 1) * 100) / totalParts));
    }

    // Update completed info after importing
    if (importedCount > 0)
        partFile->updateCompletedInfos();

    if (progressCallback)
        progressCallback(100);

    return importedCount;
}

bool startPartImport(PartFile* partFile, const QString& sourceFilePath)
{
    if (!partFile || !canImportParts(partFile, sourceFilePath))
        return false;
    const QString key = md4str(partFile->fileHash());
    if (partImports().contains(key))
        return false;
    static quint64 runs = 0;
    partFile->flushBufferAsync();
    partFile->setFileOp(PartFileOp::ImportParts);
    partImports().insert(key, PartImport{sourceFilePath, 0, 0, ++runs});
    QTimer::singleShot(0, qApp, [key] { stepPartImport(key); });
    return true;
}

bool stopPartImport(PartFile* partFile)
{
    if (!partFile || partImports().remove(md4str(partFile->fileHash())) == 0)
        return false;
    partFile->setFileOp(PartFileOp::None);
    partFile->updateCompletedInfos();
    partFile->savePartFile();
    return true;
}

bool partImportRunning(const PartFile* partFile)
{
    return partFile && partImports().contains(md4str(partFile->fileHash()));
}

namespace {

/// One part at a time: 9.28 MB to read, hash and write.
void stepPartImport(const QString& hashHex)
{
    auto it = partImports().find(hashHex);
    if (it == partImports().end())
        return;   // stopped

    PartFile* file = partFileOf(hashHex);
    if (!file || it->nextPart >= file->partCount()) {
        if (file) {
            file->setFileOp(PartFileOp::None);
            if (it->imported > 0) {
                file->flushBufferAsync();
                file->updateCompletedInfos();
                file->savePartFile();
            }
            logInfo(QStringLiteral("Imported %1 part(s) into %2").arg(it->imported).arg(file->fileName()));
        }
        partImports().erase(it);
        return;
    }

    const std::optional<PartWanted> wanted = partWanted(file, it->nextPart);
    ++it->nextPart;
    if (!wanted) {
        QTimer::singleShot(0, qApp, [hashHex] { stepPartImport(hashHex); });
        return;
    }
    // Read and hashed on a worker; taken in here
    HashReads::pool()->start([hashHex, run = it->run, path = it->path, wanted = *wanted] {
        const QByteArray data = readPart(path, wanted);
        QCoreApplication* const app = QCoreApplication::instance();
        if (!app)
            return;
        QMetaObject::invokeMethod(app, [hashHex, run, wanted, data] {
            const auto at = partImports().find(hashHex);
            PartFile* const target = partFileOf(hashHex);
            if (at == partImports().end() || at->run != run)
                return;   // stopped (and maybe started again) meanwhile
            if (target && takePart(target, wanted, data))
                ++at->imported;
            if (!target || data.isEmpty()) {
                QTimer::singleShot(0, qApp, [hashHex] { stepPartImport(hashHex); });
                return;
            }
            // the next once this one is on disk: a fast source must not fill the memory
            target->whenFlushed([hashHex, run] {
                if (const auto next = partImports().constFind(hashHex); next != partImports().cend() && next->run == run)
                    QTimer::singleShot(0, qApp, [hashHex] { stepPartImport(hashHex); });
            });
        }, Qt::QueuedConnection);
    });
}

} // namespace

} // namespace eMule
