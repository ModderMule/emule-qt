/// @file IpcClientHandlerMeta.cpp
/// @brief IPC handlers for eNode meta search rows (750-754).
///
/// Torrent/Usenet/web/container rows arrive inside eD2K search answers; their metafile lives
/// behind the answering server's Meta API. MetaSearchService does the calls;
/// this file only maps IPC requests onto it.

#include "IpcClientHandler.h"

#include "ArchiveContentsBridge.h"
#include "BtBridge.h"
#include "IndexerGrab.h"
#include "MetaRowFiles.h"
#include "MetaSearchService.h"
#include "UsenetBridge.h"
#include "UsenetSession.h"
#include "nzb/NzbFile.h"
#include "queue/UsenetQueue.h"

#include "app/AppContext.h"
#include "enodemeta/LinkContainer.h"
#include "enodemeta/WebLinks.h"
#include "prefs/Preferences.h"
#include "search/SearchFile.h"
#include "search/SearchList.h"
#include "utils/OtherFunctions.h"

#include <QCborArray>
#include <QCborMap>
#include <QPointer>
#include <QSet>

#include <algorithm>
#include <optional>

namespace eMule {

using namespace Ipc;

namespace {

/// Largest metafile that fits one IPC frame, with room for the envelope.
constexpr quint32 kMaxIpcMetafile = MaxPayloadSize - 64 * 1024;

/// Failure reply: [false, error, meta].
IpcMessage metaFailure(int seqId, const QString& error, const QCborMap& meta)
{
    IpcMessage m = IpcMessage::makeResult(seqId, false, QCborValue(error));
    m.append(meta);
    return m;
}

/// A web row's links, parsed for the GUI's dialog.
QCborMap webLinksMap(const QByteArray& content)
{
    const auto set = enodemeta::parseWebLinks(content);
    if (!set)
        return {};
    QCborArray links;
    for (const enodemeta::WebLink& l : set->links) {
        links.append(QCborMap{
            {QStringLiteral("url"),    QString::fromUtf8(l.url)},
            {QStringLiteral("file"),   static_cast<qint64>(l.file)},
            {QStringLiteral("name"),   l.name},
            {QStringLiteral("size"),   static_cast<qint64>(l.size)},
            {QStringLiteral("hoster"), l.hoster},
        });
    }
    return {{QStringLiteral("title"), set->title},
            {QStringLiteral("protected"), set->isProtected},
            {QStringLiteral("links"), links}};
}

/// The row a request names: the live search's, else the one the GUI stored
/// (field @p rowField) — its search died with the last restart.
std::optional<MetaRow> findRow(const IpcMessage& msg, int rowField)
{
    uint8 hash[16]{};
    if (decodeBase16(msg.fieldString(1), hash, 16) != 16)
        return std::nullopt;

    MetaRow r;
    r.hash16 = QByteArray(reinterpret_cast<const char*>(hash), 16);
    auto& svc = MetaSearchService::instance();

    if (theApp.searchList) {
        const SearchFile* f = theApp.searchList->searchFileByHash(hash, static_cast<uint32>(msg.fieldInt(0)));
        if (f && f->isMetaResult())
            return metaRowOf(*f, r.hash16);
    }

    const QCborMap stored = msg.fieldMap(rowField);
    r.kind = static_cast<enodemeta::Kind>(stored.value(QStringLiteral("metaKind")).toInteger());
    if (r.kind == enodemeta::Kind::Unspecified)
        return std::nullopt;
    r.catalogId = stored.value(QStringLiteral("metaCatalogId")).toString();
    r.name = stored.value(QStringLiteral("name")).toString();
    std::list<SearchFile::SServer> servers;
    for (const QCborValue& v : stored.value(QStringLiteral("metaServers")).toArray()) {
        const QCborArray pair = v.toArray();
        servers.push_back({.ip = static_cast<uint32>(pair.at(0).toInteger()),
                           .port = static_cast<uint16>(pair.at(1).toInteger())});
    }
    r.indexerResult = stored.value(QStringLiteral("metaIndexerResult")).toString();
    if (r.indexerResult.isEmpty() || !servers.empty())
        r.target = svc.targetForServers(servers);
    r.fileIndex = hashFileIndex(r.hash16);
    return r;
}

} // namespace

void IpcClientHandler::handleFetchMetaFile(const IpcMessage& msg)
{
    const auto row = findRow(msg, 2);
    if (!row) {
        sendMessage(metaFailure(msg.seqId(), tr("The search result is gone."),
                                MetaSearchService::statusMap(MetaStatus::Error)));
        return;
    }
    if (!row->canFetch()) {
        sendMessage(metaFailure(msg.seqId(), tr("The server of this result offers no download service."),
                                MetaSearchService::statusMap(MetaStatus::NoMetaApi)));
        return;
    }

    QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    // field 3: also parse it, for the search row's Details
    const bool inspect = msg.fieldBool(3);
    // field 4: the other picked rows of the same torrent, for rowFiles
    std::vector<MetaRow> siblings;
    for (const QCborValue& v : msg.field(4).toArray())
        siblings.push_back(siblingRow(v.toString(), static_cast<uint32>(msg.fieldInt(0))));

    fetchMetaRow(*row, kMaxIpcMetafile, [self, seqId, inspect, r = *row, siblings](const MetaRowFile& got) {
        if (!self)
            return;
        if (got.status != MetaStatus::Ok) {
            self->sendMessage(metaFailure(seqId, got.error, got.meta));
            return;
        }
        const enodemeta::pb::MetaFile& file = got.file;
        // an indexer row whose link leads to a magnet: the GUI hands that on
        if (isMagnetPayload(file.content())) {
            if (inspect)
                self->sendMessage(metaFailure(seqId, tr("This result is a magnet link. Its file list is known once the torrent is added."),
                                              got.meta));
            else
                self->sendMessage(IpcMessage::makeResult(seqId, true, QCborMap{
                    {QStringLiteral("magnet"), QString::fromUtf8(file.content()).trimmed()},
                    {QStringLiteral("kind"),   static_cast<int>(r.kind)}}));
            return;
        }
        QCborMap reply{
            {QStringLiteral("content"),     file.content()},
            {QStringLiteral("fileName"),    suggestedFileName(r, file.contentType())},
            {QStringLiteral("kind"),        static_cast<int>(r.kind)},
            {QStringLiteral("contentType"), file.contentType()},
        };
        // verified already, so it parses; the GUI never reads a uri-list itself
        if (r.kind == enodemeta::Kind::Web)
            reply.insert(QStringLiteral("links"), webLinksMap(file.content()));
        const bool torrent = r.kind == enodemeta::Kind::BtV1 || r.kind == enodemeta::Kind::BtV2;
        QString torrentError;
        const QCborMap torrentInfo = torrent ? BtBridge::inspectTorrent(file.content(), torrentError) : QCborMap{};
        if (torrent && !torrentInfo.isEmpty()) {
            // with btMetaSelectedFileOnly a file row downloads its own file only; any
            // whole-torrent row = everything
            const QCborArray files = torrentInfo.value(QStringLiteral("files")).toArray();
            const auto own = resolveTorrentFile(files, r);
            reply.insert(QStringLiteral("rowFileIndex"), own.value_or(-1));
            QCborArray rowFiles;
            bool whole = !own;
            if (own)
                rowFiles.append(*own);
            for (const MetaRow& sib : siblings) {
                const auto f = resolveTorrentFile(files, sib);
                whole = whole || !f;
                if (f)
                    rowFiles.append(*f);
            }
            if (!whole && thePrefs.btMetaSelectedFileOnly())
                reply.insert(QStringLiteral("rowFiles"), rowFiles);
        }
        if (inspect) {
            QString inspectError = torrentError;
            QCborMap inspection = torrentInfo;   // a torrent is parsed above
            if (r.kind == enodemeta::Kind::Nzb)
                inspection = UsenetBridge::inspectNzb(file.content(), {}, inspectError);
            if (r.kind == enodemeta::Kind::Nzb) {
                // which file opened the Details window; -1 whole set or unknown
                usenet::NzbInfo nzb;
                QString parseError;
                const auto hit = usenet::NzbFile::parse(file.content(), nzb, parseError) ? resolveNzbFile(nzb, r)
                                                                                 : std::nullopt;
                reply.insert(QStringLiteral("rowFileIndex"), hit.value_or(-1));
            }
            if (!inspection.isEmpty())
                reply.insert(QStringLiteral("inspection"), inspection);
            else if (!inspectError.isEmpty())
                reply.insert(QStringLiteral("inspectError"), inspectError);
        }
        self->sendMessage(IpcMessage::makeResult(seqId, true, reply));
    });
}

void IpcClientHandler::handleDownloadMetaResult(const IpcMessage& msg)
{
    constexpr auto kFailed = static_cast<qint64>(usenet::UsenetAddOutcome::Failed);
    auto refuse = [this, &msg](const QString& error, const QCborMap& meta) {
        IpcMessage m = IpcMessage::makeResult(msg.seqId(), false, QCborValue(error));
        m.append(kFailed);
        m.append(meta);
        sendMessage(std::move(m));
    };

    if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
        refuse(tr("The Usenet engine is not running."), MetaSearchService::statusMap(MetaStatus::Error));
        return;
    }
    const auto row = findRow(msg, 6);
    if (!row || !row->isNzb()) {
        refuse(tr("The search result is gone."), MetaSearchService::statusMap(MetaStatus::Error));
        return;
    }

    const bool force = msg.fieldBool(2);
    const int category = int(msg.fieldInt(3));
    const int priority = int(msg.fieldInt(4));
    const bool paused = msg.fieldBool(5);
    if (category < 0 || category >= int(thePrefs.categoryCount())) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Unknown category")));
        return;
    }

    if (!row->canFetch()) {
        refuse(tr("The server of this result offers no download service."),
               MetaSearchService::statusMap(MetaStatus::NoMetaApi));
        return;
    }

    // field 8: files unchecked in the Details window, authoritative when present
    // (empty = all). Else, with usenetMetaSelectedFileOnly, the file rows picked
    // (this row plus field 7's siblings of the same NZB); a whole-set row = all.
    std::optional<QSet<int>> unchecked;
    if (msg.fieldCount() > 8 && msg.field(8).isArray()) {
        QSet<int> skip;
        for (const QCborValue& v : msg.field(8).toArray())
            skip.insert(int(v.toInteger(-1)));
        unchecked = skip;
    }
    // fields 9, 10: archive entries to extract and an archive password (hoster.md §6.1)
    const QHash<QString, QStringList> keptEntries = ArchiveContentsBridge::entriesFromCbor(msg.field(9).toMap());
    const QString entryPassword = msg.fieldString(10);
    std::vector<MetaRow> picked;
    if (!unchecked && thePrefs.usenetMetaSelectedFileOnly()) {
        picked.push_back(*row);
        const auto searchID = static_cast<uint32>(msg.fieldInt(0));
        for (const QCborValue& v : msg.field(7).toArray())
            picked.push_back(siblingRow(v.toString(), searchID));
        if (std::ranges::any_of(picked, &MetaRow::isWholeSet))
            picked.clear();
    }

    const QString name = releaseName(*row, static_cast<uint32>(msg.fieldInt(0)));
    QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();

    fetchMetaRow(*row, 0, [self, seqId, name, force, category, priority, paused, unchecked, picked, keptEntries, entryPassword]
                          (const MetaRowFile& got) {
        if (!self)
            return;
        const enodemeta::pb::MetaFile& file = got.file;
        if (got.status != MetaStatus::Ok) {
            IpcMessage m = IpcMessage::makeResult(seqId, false, QCborValue(got.error));
            m.append(kFailed);
            m.append(got.meta);
            self->sendMessage(std::move(m));
            return;
        }
        if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
            IpcMessage m = IpcMessage::makeResult(seqId, false, QCborValue(tr("The Usenet engine is not running.")));
            m.append(kFailed);
            m.append(MetaSearchService::statusMap(MetaStatus::Error));
            self->sendMessage(std::move(m));
            return;
        }

        // as kept files, not skipped ones: a release still arriving can take them in
        QList<int> kept;
        if ((unchecked && !unchecked->isEmpty()) || !picked.empty()) {
            usenet::NzbInfo nzb;
            QString parseError;
            if (usenet::NzbFile::parse(file.content(), nzb, parseError)) {
                if (unchecked) {
                    for (int f = 0; f < nzb.files.size(); ++f)
                        if (!nzb.files.at(f).isPar2() && !unchecked->contains(f))
                            kept.append(f);
                } else {
                    for (const MetaRow& r : picked)
                        if (const auto f = resolveNzbFile(nzb, r))
                            kept.append(*f);
                }
            }
        }

        QString addError;
        usenet::UsenetAddOutcome outcome = usenet::UsenetAddOutcome::Failed;
        const QString itemId = usenet::theUsenetSession->queue()->addNzb(
            file.content(), name, addError,
            {.force = force, .password = got.password.isEmpty() ? entryPassword : got.password, .category = category,
             .priority = priority, .paused = paused, .keptFiles = kept, .keptEntries = keptEntries, .origin = got.origin},
            &outcome);
        // a search-result grab, counted with the indexer grabs
        self->sendAddNzbResult(seqId, itemId, addError, outcome, usenet::UsenetAddOrigin::IndexerGrab);
    });
}

void IpcClientHandler::handleGetMetaAuthStatus(const IpcMessage& msg)
{
    const QString serverAddr = msg.fieldString(0);
    auto& svc = MetaSearchService::instance();
    const auto target = svc.targetForServer(serverAddr);
    if (!target) {
        sendMessage(metaFailure(msg.seqId(), tr("This server offers no download service."),
                                MetaSearchService::statusMap(MetaStatus::NoMetaApi, serverAddr)));
        return;
    }
    QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    svc.authStatus(*target, [self, seqId](bool ok, const QString& error, const QCborMap& meta) {
        if (!self)
            return;
        self->sendMessage(ok ? IpcMessage::makeResult(seqId, true, meta) : metaFailure(seqId, error, meta));
    });
}

void IpcClientHandler::handleMetaLogin(const IpcMessage& msg)
{
    const QString serverAddr = msg.fieldString(0);
    const QString username = msg.fieldString(1);
    const QString password = msg.fieldString(2);
    auto& svc = MetaSearchService::instance();
    const auto target = svc.targetForServer(serverAddr);
    if (!target) {
        sendMessage(metaFailure(msg.seqId(), tr("This server offers no download service."),
                                MetaSearchService::statusMap(MetaStatus::NoMetaApi, serverAddr)));
        return;
    }
    if (username.isEmpty() || password.isEmpty()) {
        sendMessage(metaFailure(msg.seqId(), tr("Enter a user name and a password."),
                                MetaSearchService::statusMap(MetaStatus::AuthRequired, serverAddr)));
        return;
    }
    QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    svc.login(*target, username, password, [self, seqId](bool ok, const QString& error, const QCborMap& meta) {
        if (!self)
            return;
        IpcMessage m = IpcMessage::makeResult(seqId, ok, QCborValue(error));
        m.append(meta);
        self->sendMessage(std::move(m));
    });
}

void IpcClientHandler::handleMetaLogout(const IpcMessage& msg)
{
    auto& svc = MetaSearchService::instance();
    const auto target = svc.targetForServer(msg.fieldString(0));
    if (!target) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), false, QCborValue(tr("This server offers no download service."))));
        return;
    }
    QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    svc.logout(*target, [self, seqId](bool ok, const QString& error, const QCborMap&) {
        if (self)
            self->sendMessage(IpcMessage::makeResult(seqId, ok, QCborValue(error)));
    });
}

} // namespace eMule
