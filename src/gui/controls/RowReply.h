#pragma once

/// @file RowReply.h
/// @brief A list reply with only the changed rows, put straight into the model.

#include <QCborArray>
#include <QCborMap>
#include <QList>
#include <QString>
#include <QStringList>

#include <type_traits>

namespace eMule {

/// For models that also take row pushes: a second copy (RowStore) would put older rows over
/// pushed ones. @p decode: QCborMap → row. Returns the serial for the next request; 0 = ask
/// for all, the model holds another number of rows than the core (a change was missed).
template<class Model, class Decode>
[[nodiscard]] qint64 applyRowReply(Model& model, const QCborMap& reply, Decode&& decode)
{
    QList<std::invoke_result_t<Decode, const QCborMap&>> rows;
    for (const auto& v : reply.value(QStringLiteral("rows")).toArray())
        if (v.isMap())
            rows.append(decode(v.toMap()));
    QStringList removed;
    for (const auto& id : reply.value(QStringLiteral("removed")).toArray())
        removed << id.toString();
    const bool full = reply.value(QStringLiteral("full")).toBool();
    model.applyRows(rows, removed, full);
    // a full list is all there is: never ask in a loop
    return full || model.rowCount() == reply.value(QStringLiteral("count")).toInteger()
               ? reply.value(QStringLiteral("serial")).toInteger() : 0;
}

/// Nothing in @p reply to apply.
[[nodiscard]] inline bool isQuietReply(const QCborMap& reply)
{
    return !reply.value(QStringLiteral("full")).toBool() && reply.value(QStringLiteral("rows")).toArray().isEmpty()
        && reply.value(QStringLiteral("removed")).toArray().isEmpty();
}

} // namespace eMule
