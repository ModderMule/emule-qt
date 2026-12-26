/// @file IndexerBlend.cpp
/// @brief The configured indexers' answers as rows of an "All Networks" search — implementation.

#include "IndexerBlend.h"

#include "IndexerGrab.h"
#include "IndexerSearch.h"
#include "IndexerSearchList.h"

#include "app/AppContext.h"
#include "enodemeta/MetaHash.h"
#include "search/MetaSearchRequest.h"
#include "search/SearchExprParser.h"
#include "search/SearchFile.h"
#include "search/SearchList.h"
#include "utils/ArgStr.h"
#include "utils/Log.h"
#include "utils/Opcodes.h"

#include <QCryptographicHash>
#include <QUrlQuery>

#include <algorithm>
#include <array>
#include <utility>

namespace eMule {

namespace pb = enodemeta::pb;
using pb::MetaKindGadget::MetaKind;

namespace {

/// Newznab categories of an eD2K file type; nullopt: indexers have none for it.
std::optional<QList<int>> categoriesFor(const QString& fileType)
{
    if (fileType == QLatin1StringView(ED2KFTSTR_VIDEO))
        return QList<int>{2000, 5000};
    if (fileType == QLatin1StringView(ED2KFTSTR_AUDIO))
        return QList<int>{3000};
    if (fileType == QLatin1StringView(ED2KFTSTR_PROGRAM) || fileType == QLatin1StringView(ED2KFTSTR_CDIMAGE))
        return QList<int>{1000, 4000};
    if (fileType == QLatin1StringView(ED2KFTSTR_DOCUMENT))
        return QList<int>{7000};
    if (fileType == QLatin1StringView(ED2KFTSTR_IMAGE) || fileType == QLatin1StringView(ED2KFTSTR_EMULECOLLECTION))
        return std::nullopt;
    return QList<int>{};   // any; an archive can be any release
}

QString fileTypeOf(const QList<int>& categories)
{
    for (const int id : categories) {
        switch (id / 1000) {
        case 2:
        case 5: return QStringLiteral(ED2KFTSTR_VIDEO);
        case 3: return QStringLiteral(ED2KFTSTR_AUDIO);
        case 4: return QStringLiteral(ED2KFTSTR_PROGRAM);
        case 7: return QStringLiteral(ED2KFTSTR_DOCUMENT);
        default: break;
        }
    }
    return {};
}

bool isMagnetUrl(const QUrl& url)
{
    return url.scheme().compare(QLatin1StringView("magnet"), Qt::CaseInsensitive) == 0;
}

/// 20-byte v1 info hash of the row, from its attribute or magnet; empty: not stated.
QByteArray infoHashOf(const indexer::IndexerResult& r)
{
    QString hex = r.infoHash.trimmed();
    if (hex.isEmpty() && isMagnetUrl(r.magnetUrl)) {
        const QStringList topics = QUrlQuery(r.magnetUrl).allQueryItemValues(QStringLiteral("xt"));
        for (const QString& xt : topics)
            if (xt.startsWith(QLatin1StringView("urn:btih:"), Qt::CaseInsensitive))
                hex = xt.mid(9);
    }
    const QByteArray raw = hex.size() == 40 ? QByteArray::fromHex(hex.toLatin1()) : QByteArray();
    return raw.size() == 20 ? raw : QByteArray();
}

} // namespace

std::optional<indexer::IndexerQuery> indexerQueryFor(const SearchParams& params, bool torrents, QStringList& exclude)
{
    const auto categories = categoriesFor(params.fileType);
    // ed2k::<hash>, related::<hash>: eD2K server terms
    if (!categories || params.expression.contains(QLatin1StringView("::")))
        return std::nullopt;
    const auto words = buildMetaSearchRequest(params, torrents ? SearchType::MetaTorrent : SearchType::MetaUsenet);
    if (!words)
        return std::nullopt;
    exclude = words->exclude();
    indexer::IndexerQuery query;
    query.text = words->query();
    query.categories = *categories;
    query.limit = 0;   // the account settings' page size
    query.minSize = static_cast<qint64>(params.minSize);
    query.maxSize = static_cast<qint64>(params.maxSize);
    return query;
}

std::unique_ptr<SearchFile> searchFileFromIndexerResult(const indexer::IndexerResult& r, bool torrents,
                                                        const SearchParams& params)
{
    if (r.isUsenet() == torrents || r.id.isEmpty())
        return nullptr;

    // the info hash makes it one row with a server's; without one, and for an NZB, the row's id
    QByteArray identity = torrents ? infoHashOf(r) : QByteArray();
    if (identity.isEmpty())
        identity = QCryptographicHash::hash(r.id.toUtf8(), torrents ? QCryptographicHash::Sha1
                                                                    : QCryptographicHash::Sha256);
    const auto hash = enodemeta::build(torrents ? enodemeta::Kind::BtV1 : enodemeta::Kind::Nzb, 0,
                                       enodemeta::kFileIndexWholeSet32, identity);
    if (!hash)
        return nullptr;

    pb::MetaEntry entry;
    entry.setKind(torrents ? MetaKind::META_KIND_BT_V1 : MetaKind::META_KIND_NZB);
    entry.setMetaHash(QByteArray(reinterpret_cast<const char*>(hash->data()), qsizetype(hash->size())));
    entry.setFileIndex(enodemeta::kFileIndexWholeSet32);
    entry.setName(r.title);
    entry.setSize(static_cast<quint64>(std::max<qint64>(r.size, 0)));
    entry.setTotalSize(entry.size());
    entry.setType(fileTypeOf(r.categoryIds));
    entry.setIndexer(r.indexerName);
    entry.setAgeDays(static_cast<quint32>(std::max(r.ageDays(), 0)));
    uint32 flags = r.passwordStated && r.password.isEmpty() ? META_FLAG_PASSWORD_PROTECTED : 0;
    if (torrents) {
        entry.setSeeders(static_cast<quint32>(std::max(r.seeders, 0)));
        entry.setPeers(static_cast<quint32>(std::max(r.peers, 0)));
        // never another URL: those carry the API key
        if (isMagnetUrl(r.magnetUrl))
            entry.setMagnet(r.magnetUrl.toString(QUrl::FullyEncoded));
        if (r.downloadUrl.isEmpty() || isMagnetUrl(r.downloadUrl))
            flags |= META_FLAG_MAGNET_ONLY;
    }
    entry.setFlags(flags);

    auto file = searchFileFromMetaEntry(entry, torrents ? SearchType::MetaTorrent : SearchType::MetaUsenet, params, 0, 0);
    if (file)
        file->setIndexerResult(r.id);
    return file;
}

IndexerBlend::IndexerBlend(QObject* parent)
    : QObject(parent)
{
}

bool IndexerBlend::available(const SearchParams& params)
{
    const auto* list = indexer::theIndexerSearchList;
    return list && !params.internal
        && (((params.blendMeta & kBlendMetaUsenet) && list->hasEnabledAccount(IndexerKind::Newznab))
            || ((params.blendMeta & kBlendMetaTorrent) && list->hasEnabledAccount(IndexerKind::Torznab)));
}

bool IndexerBlend::start(uint32 searchID, const SearchParams& params)
{
    if (!available(params))
        return false;
    auto* list = indexer::theIndexerSearchList;
    connect(list, &indexer::IndexerSearchList::resultsReady, this, &IndexerBlend::onResults, Qt::UniqueConnection);
    connect(list, &indexer::IndexerSearchList::searchFinished, this, &IndexerBlend::onFinished, Qt::UniqueConnection);
    prune();

    bool any = false;
    for (const auto& [bit, torrents] : std::array{std::pair{kBlendMetaUsenet, false}, std::pair{kBlendMetaTorrent, true}}) {
        const IndexerKind kind = torrents ? IndexerKind::Torznab : IndexerKind::Newznab;
        if (!(params.blendMeta & bit) || !list->hasEnabledAccount(kind))
            continue;
        Run run{.searchID = searchID, .torrents = torrents, .params = params};
        const auto query = indexerQueryFor(params, torrents, run.exclude);
        if (!query)
            continue;
        const IndexerStartResult started = startIndexerSearch(*query, torrents, {});
        if (started.id == 0) {
            logWarning(QStringLiteral("Search %1: indexers not asked: %2").arg(argStr(searchID), argStr(started.error)));
            continue;
        }
        m_runs.insert(started.id, std::move(run));
        any = true;
    }
    return any;
}

void IndexerBlend::stop(uint32 searchID)
{
    QList<quint32> ids;
    for (auto it = m_runs.cbegin(); it != m_runs.cend(); ++it)
        if (it->searchID == searchID && !it->done)
            ids.append(it.key());
    for (const quint32 id : ids) {
        m_runs[id].done = true;   // stopped: finished() is not for it
        if (indexer::theIndexerSearchList)
            indexer::theIndexerSearchList->stopSearch(id);
    }
}

quint32 IndexerBlend::indexerSearchOf(uint32 searchID, const QString& resultId) const
{
    for (auto it = m_runs.cbegin(); it != m_runs.cend(); ++it) {
        if (it->searchID != searchID || !indexer::theIndexerSearchList)
            continue;
        if (const auto* s = indexer::theIndexerSearchList->search(it.key()); s && s->find(resultId))
            return it.key();
    }
    return 0;
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void IndexerBlend::onResults(quint32 id, const QList<indexer::IndexerResult>& rows)
{
    const auto it = m_runs.constFind(id);
    if (it == m_runs.cend() || !theApp.searchList)
        return;
    const Run run = *it;
    int added = 0;
    for (const auto& r : rows) {
        if (std::ranges::any_of(run.exclude, [&r](const QString& w) { return r.title.contains(w, Qt::CaseInsensitive); }))
            continue;
        if (auto file = searchFileFromIndexerResult(r, run.torrents, run.params)) {
            theApp.searchList->addMetaSearchResult(run.searchID, file.release());
            ++added;
        }
    }
    if (added > 0)
        emit theApp.searchList->tabHeaderUpdated(run.searchID);
    logDebug([&]() -> QString { return QStringLiteral("Search %1: %2 indexer row(s), %3 kept")
                 .arg(argStr(run.searchID), argStr(rows.size()), argStr(added)); });
}

void IndexerBlend::onFinished(quint32 id, const QString& error)
{
    const auto it = m_runs.find(id);
    if (it == m_runs.end() || it->done)
        return;
    it->done = true;
    it->error = error;
    const uint32 searchID = it->searchID;
    QStringList errors;
    for (const Run& run : std::as_const(m_runs)) {
        if (run.searchID != searchID)
            continue;
        if (!run.done)
            return;   // the other network still answers
        if (!run.error.isEmpty())
            errors.append(run.error);
    }
    emit finished(searchID, errors.join(QStringLiteral("; ")));
}

void IndexerBlend::prune()
{
    m_runs.removeIf([](const auto& it) {
        if (theApp.searchList && theApp.searchList->hasSearch(it->searchID))
            return false;
        if (indexer::theIndexerSearchList)
            indexer::theIndexerSearchList->removeSearch(it.key());
        return true;
    });
}

} // namespace eMule
