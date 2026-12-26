/// @file MetaRowFiles.cpp
/// @brief A meta search row and which file of its metafile it stands for — implementation.

#include "MetaRowFiles.h"

#include "IndexerGrab.h"
#include "IndexerSearchList.h"
#include "nzb/NzbFile.h"

#include "app/AppContext.h"
#include "enodemeta/LinkContainer.h"
#include "search/SearchFile.h"
#include "search/SearchList.h"
#include "utils/OtherFunctions.h"

#include <QCborMap>
#include <QCoreApplication>

namespace eMule {

MetaRow metaRowOf(const SearchFile& f, const QByteArray& hash16)
{
    MetaRow r;
    r.hash16 = hash16;
    r.catalogId = f.meta().catalogId;
    r.name = f.fileName();
    r.kind = f.meta().kind;
    r.indexerResult = f.meta().indexerResult;
    r.searchID = f.searchID();
    // targetForResult guesses the connected server for a row that names none
    if (!f.isIndexerOnly())
        r.target = MetaSearchService::instance().targetForResult(f);
    r.fileIndex = f.meta().fileIndex;
    r.filePath = f.meta().filePath;
    r.magnet = f.meta().magnet;
    return r;
}

void fetchMetaRow(const MetaRow& row, quint32 maxBytes, std::function<void(const MetaRowFile&)> done)
{
    const auto fromIndexer = [row, maxBytes, done](const MetaRowFile& failed) {
        auto* list = indexer::theIndexerSearchList;
        if (row.indexerResult.isEmpty() || !list) {
            done(failed);
            return;
        }
        const quint32 id = MetaSearchService::instance().indexers().indexerSearchOf(row.searchID, row.indexerResult);
        const auto source = list->grabSource(id, row.indexerResult);
        list->grab(id, row.indexerResult, [row, maxBytes, done, source](bool ok, const QByteArray& payload, const QString&,
                                                                        const QString& password, const QString& error) {
            MetaRowFile out;
            if (!ok || payload.isEmpty()) {
                out.error = error.isEmpty() ? QCoreApplication::translate("eMule::IpcClientHandler", "The indexer returned no file.")
                                            : error;
            } else if (maxBytes > 0 && payload.size() > qsizetype(maxBytes)) {
                out.status = Ipc::MetaStatus::TooLarge;
                out.error = QCoreApplication::translate("eMule::MetaSearchService", "The file is too large.");
            } else {
                out.status = Ipc::MetaStatus::Ok;
                out.file.setContent(payload);
                out.password = password;
                if (source)
                    out.origin = indexerOrigin(*source);
            }
            out.meta = MetaSearchService::statusMap(out.status);
            done(out);
        });
    };
    if (!row.target) {
        fromIndexer({});
        return;
    }
    MetaSearchService::instance().fetch(*row.target, row.hash16, row.catalogId, maxBytes,
                                        [done, fromIndexer](Ipc::MetaStatus status, const QString& error, const QCborMap& meta,
                                                            const enodemeta::pb::MetaFile& file) {
        const MetaRowFile out{.status = status, .error = error, .meta = meta, .file = file};
        if (status == Ipc::MetaStatus::Ok)
            done(out);
        else
            fromIndexer(out);
    });
}

uint32 hashFileIndex(const QByteArray& hash16)
{
    const auto idx = static_cast<uint16>(uint8(hash16.at(4)) | (uint8(hash16.at(5)) << 8));
    return idx == enodemeta::kFileIndexWholeSet ? enodemeta::kFileIndexWholeSet32 : idx;
}

MetaRow siblingRow(const QString& hashHex, uint32 searchID)
{
    MetaRow r;
    uint8 hash[16]{};
    if (decodeBase16(hashHex, hash, 16) != 16)
        return r;   // whole set: keeps everything
    r.hash16 = QByteArray(reinterpret_cast<const char*>(hash), 16);
    r.fileIndex = hashFileIndex(r.hash16);
    if (theApp.searchList) {
        if (const SearchFile* f = theApp.searchList->searchFileByHash(hash, searchID); f && f->isMetaResult()) {
            r.fileIndex = f->meta().fileIndex;
            r.filePath = f->meta().filePath;
        }
    }
    return r;
}

std::optional<int> resolveNzbFile(const usenet::NzbInfo& nzb, const MetaRow& r)
{
    if (r.isWholeSet())
        return std::nullopt;
    std::optional<int> hit;
    if (!r.filePath.isEmpty()) {
        for (int f = 0; f < nzb.files.size() && !hit; ++f)
            if (nzb.files.at(f).subject == r.filePath)
                hit = f;
    }
    if (!hit && r.fileIndex < uint32(nzb.files.size()))
        hit = int(r.fileIndex);
    if (hit && nzb.files.at(*hit).isPar2())
        return std::nullopt;
    return hit;
}

std::optional<int> resolveTorrentFile(const QCborArray& files, const MetaRow& r)
{
    if (r.isWholeSet())
        return std::nullopt;
    const auto real = [](const QCborMap& f) { return !f.value(QStringLiteral("pad")).toBool(); };
    if (!r.filePath.isEmpty()) {
        const QString want = QString(r.filePath).replace(u'\\', u'/');
        for (const QCborValue& v : files) {
            const QCborMap f = v.toMap();
            const QString path = f.value(QStringLiteral("path")).toString();
            // with or without the torrent's own folder in front
            if (real(f) && (path == want || path.endsWith(u'/' + want) || want.endsWith(u'/' + path)))
                return int(f.value(QStringLiteral("index")).toInteger());
        }
    }
    for (const QCborValue& v : files) {
        const QCborMap f = v.toMap();
        if (f.value(QStringLiteral("index")).toInteger(-1) == qint64(r.fileIndex))
            return real(f) ? std::optional(int(r.fileIndex)) : std::nullopt;
    }
    return std::nullopt;
}

QString releaseName(const MetaRow& row, uint32 searchID)
{
    if (row.isWholeSet() || row.hash16.size() != 16 || !theApp.searchList)
        return row.name;
    QByteArray whole = row.hash16;
    whole[4] = '\xFF';
    whole[5] = '\xFF';
    const SearchFile* f = theApp.searchList->searchFileByHash(
        reinterpret_cast<const uint8*>(whole.constData()), searchID);
    return f && f->isMetaResult() && !f->fileName().isEmpty() ? f->fileName() : row.name;
}

QString suggestedFileName(const MetaRow& r, const QString& contentType)
{
    QString base = stripInvalidFilenameChars(r.name).trimmed();
    if (base.isEmpty())
        base = md4str(reinterpret_cast<const uint8*>(r.hash16.constData()));
    switch (r.kind) {
    case enodemeta::Kind::Nzb:
        return base + QStringLiteral(".nzb");
    case enodemeta::Kind::Web:
        return base + QStringLiteral(".txt");
    case enodemeta::Kind::Container: {
        QString format = enodemeta::containerFormatOf(contentType);
        const QString own = enodemeta::containerFormat(base);
        if (format.isEmpty())
            format = own.isEmpty() ? QStringLiteral("dlc") : own;
        if (!own.isEmpty())
            base.chop(own.size() + 1);
        return base + u'.' + format;
    }
    default:
        return base + QStringLiteral(".torrent");
    }
}

} // namespace eMule
