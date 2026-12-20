#include "pch.h"
#include "KnownClientRows.h"

#include "CborSerializers.h"
#include "Ed3kUploadsBridge.h"
#include "client/ClientCredits.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"

namespace eMule::KnownClientRows {

namespace {

const QString kRowId = QStringLiteral("rowId");

/// The ed3k nodes of the list with their rowId.
QCborArray nodeRows()
{
    QCborArray nodes;
    Ed3kUploadsBridge::appendKnown(nodes);
    QCborArray out;
    for (const auto& v : std::as_const(nodes)) {
        QCborMap m = v.toMap();
        // one row per key and node; a client's rowId is a counter and never negative
        const size_t id = qHashMulti(0, m.value(QStringLiteral("key")).toString(), m.value(QStringLiteral("userHash")).toString());
        m.insert(kRowId, -static_cast<qint64>(id >> 2) - 1);
        out.append(m);
    }
    return out;
}

/// What a node's row shows: without the values that only count time.
size_t nodeStamp(QCborMap row)
{
    row.remove(QStringLiteral("waitStartTime"));
    row.remove(QStringLiteral("uploadStartDelay"));
    return qHash(row);
}

} // namespace

QCborMap rowOf(const UpDownClient& c)
{
    QCborMap m = Ipc::toCbor(c);
    m.insert(kRowId, static_cast<qint64>(c.rowId()));
    // DL/UP Modifier and Client Analyzer columns; absent = not known
    if (c.credits())
        m.insert(QStringLiteral("scoreRatio"), static_cast<double>(c.credits()->scoreRatio(c.userAddress())));
    if (const auto score = c.analyzerRecordScore()) {
        m.insert(QStringLiteral("analyzerScore"), static_cast<double>(*score));
        m.insert(QStringLiteral("analyzerReasons"), c.analyzerReasons());
    }
    return m;
}

size_t stampOf(const UpDownClient& c)
{
    const auto* credits = c.credits();
    const Address& addr = c.connectAddress();
    const QByteArrayView hash(reinterpret_cast<const char*>(c.userHash()), 16);
    size_t h = qHashMulti(0, c.userName(), hash, c.dbgGetFullClientSoftVer(), int(c.clientSoft()), c.uploadStateToken(),
                          c.uploadWaitToken(), c.downloadStateDisplayString(), c.remoteQueueFull(), c.remoteQueueRank());
    h = qHashMulti(h, addr.toString(), c.userAddress().toString(), c.userPort(), c.kadPort(), int(c.kadVersion()), c.hasLowID(),
                   int(c.natRoute()), int(c.sourceFrom()), c.isUrlClient(), c.viewSharedFilesSupport());
    h = qHashMulti(h, c.isBanned(), c.friendPtr() != nullptr, c.socket() != nullptr, int(c.kadState()), c.isServedBuddy(),
                   c.transferredUp(), c.transferredDown(), c.clientFilename(), quintptr(c.reqFile()), quintptr(c.uploadFile()));
    if (credits)
        h = qHashMulti(h, credits->uploadedTotal(), credits->downloadedTotal(), credits->scoreRatio(c.userAddress()));
    if (const auto score = c.analyzerRecordScore())
        h = qHashMulti(h, *score, c.analyzerReasons());
    return h;
}

bool isBusy(const UpDownClient& c)
{
    return c.socket() != nullptr || c.isDownloadingFromPeer() || c.uploadState() == UploadState::Uploading
        || c.uploadState() == UploadState::Connecting;
}

QCborArray all(const ClientList* clients)
{
    QCborArray rows;
    if (clients)
        clients->forEachClient([&rows](UpDownClient* c) { rows.append(rowOf(*c)); });
    for (const auto& row : nodeRows())
        rows.append(row);
    return rows;
}

QCborMap changes(const ClientList* clients, RowDelta<qint64>& delta, uint64 since, qint64 nowMs)
{
    QCborArray rows;
    delta.begin(since, nowMs);
    if (clients)
        clients->forEachClient([&](UpDownClient* c) {
            if (delta.wants(static_cast<qint64>(c->rowId()), stampOf(*c), isBusy(*c)))
                rows.append(rowOf(*c));
        });
    for (const auto& row : nodeRows()) {
        const QCborMap m = row.toMap();
        if (delta.wants(m.value(kRowId).toInteger(), nodeStamp(m)))
            rows.append(m);
    }
    return delta.end(rows);
}

} // namespace eMule::KnownClientRows
