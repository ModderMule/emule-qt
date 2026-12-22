#include "stats/RouteCensus.h"

#include <QtEndian>

namespace eMule {

namespace {

constexpr quint32 kMagic = 0x52544331;  // "RTC1"

} // namespace

RouteCensus::RouteCensus(const QString& dir)
    : CountryCensus(dir, QStringLiteral("routecensus"), kMagic)
{
}

void RouteCensus::note(Route route, const uint8* id)
{
    if (!id)
        return;
    const uint64 lo = qFromLittleEndian<quint64>(id);
    const uint64 hi = qFromLittleEndian<quint64>(id + 8);
    if (lo != 0 || hi != 0)
        addByKey(lo, hi, static_cast<uint16>(route));
}

uint64 RouteCensus::count(Route route, Scope scope) const
{
    return countOfKey(static_cast<uint16>(route), scope);
}

QCborMap RouteCensus::ed2kToCbor(Scope scope) const
{
    return {{QStringLiteral("clientsIPv4"), qint64(count(Route::Ed2kIPv4, scope))},
            {QStringLiteral("clientsIPv6"), qint64(count(Route::Ed2kIPv6, scope))},
            {QStringLiteral("clientsTcp"), qint64(count(Route::Ed2kTcp, scope))},
            {QStringLiteral("clientsQuic"), qint64(count(Route::Ed2kQuic, scope))}};
}

QCborMap RouteCensus::ed3kToCbor(Scope scope) const
{
    return {{QStringLiteral("clientsIPv4"), qint64(count(Route::Ed3kIPv4, scope))},
            {QStringLiteral("clientsIPv6"), qint64(count(Route::Ed3kIPv6, scope))}};
}

} // namespace eMule
