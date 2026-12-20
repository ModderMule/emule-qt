#pragma once

/// @file KnownClientRows.h
/// @brief GetKnownClients: the eD2K clients' rows, and what tells that one changed.

#include "RowDelta.h"

#include <QCborArray>
#include <QCborMap>

namespace eMule {

class ClientList;
class UpDownClient;

namespace KnownClientRows {

/// Row of @p c, `rowId` = its UpDownClient::rowId().
[[nodiscard]] QCborMap rowOf(const UpDownClient& c);

/// Hash of what the list shows and its menu needs; far cheaper than the row. A client has no
/// change counter: about a hundred places set what is shown here.
[[nodiscard]] size_t stampOf(const UpDownClient& c);

/// Connected or in a transfer: always sent.
[[nodiscard]] bool isBusy(const UpDownClient& c);

/// All rows; @p clients may be null. The ed3k nodes are appended.
[[nodiscard]] QCborArray all(const ClientList* clients);

/// GetKnownClients [since]: only the rows changed since (RowDelta::end). @p nowMs: monotonic.
[[nodiscard]] QCborMap changes(const ClientList* clients, RowDelta<qint64>& delta, uint64 since, qint64 nowMs);

} // namespace KnownClientRows
} // namespace eMule
