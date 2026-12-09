#pragma once

/// @file PowerShareSources.h
/// @brief PowerShare's source counts of a file and their five list columns.

#include <QCborMap>
#include <QCoreApplication>
#include <QString>

#include <algorithm>

namespace eMule {

/// As the daemon's powerShareSourceCounts() sends them; -1 = unknown.
struct PowerShareSources {
    Q_DECLARE_TR_FUNCTIONS(eMule::PowerShareSources)

public:
    /// In column order, the same in every list.
    enum Column { Estimate = 0, Local, Server, Kad, Ed3k, ColumnCount };

    int completeEstimate = -1;
    int localComplete = -1;
    int serverSources = -1;
    int serverComplete = -1;
    int kadSources = -1;
    int ed3kSources = -1;
    int partialPeers = 0;        ///< requesters with only some parts
    int ed3kPartialPeers = 0;

    bool operator==(const PowerShareSources&) const = default;

    [[nodiscard]] static PowerShareSources fromCbor(const QCborMap& m)
    {
        const auto get = [&m](QLatin1StringView key) { return static_cast<int>(m.value(key).toInteger(-1)); };
        PowerShareSources s;
        s.completeEstimate = get(QLatin1StringView("completeEstimate"));
        s.localComplete    = get(QLatin1StringView("localComplete"));
        s.serverSources    = get(QLatin1StringView("serverSources"));
        s.serverComplete   = get(QLatin1StringView("serverComplete"));
        s.kadSources       = get(QLatin1StringView("kadSources"));
        s.ed3kSources      = get(QLatin1StringView("ed3kSources"));
        s.partialPeers     = std::max(0, get(QLatin1StringView("partialPeers")));
        s.ed3kPartialPeers = std::max(0, get(QLatin1StringView("ed3kPartialPeers")));
        return s;
    }

    /// The sort key, -1 = unknown.
    [[nodiscard]] int key(int column) const
    {
        switch (column) {
        case Estimate: return completeEstimate;
        case Local:    return localComplete;
        case Server:   return serverComplete;
        case Kad:      return kadSources;
        case Ed3k:     return ed3kSources;
        default:       return -1;
        }
    }

    /// The cell; unknown is blank.
    [[nodiscard]] QString text(int column) const
    {
        const int n = key(column);
        if (n < 0)
            return {};
        return column == Server ? tr("%1 of %2").arg(n).arg(serverSources) : QString::number(n);
    }

    /// The cell's tooltip: what is taken off Kad's and ed3k's count. Mostly empty.
    [[nodiscard]] QString tip(int column) const
    {
        const int partial = column == Kad ? partialPeers : column == Ed3k ? ed3kPartialPeers : 0;
        return partial > 0 && key(column) >= 0 ? tr("Requesters with only some parts: %1").arg(partial) : QString();
    }

    [[nodiscard]] static QString title(int column)
    {
        switch (column) {
        case Estimate: return tr("Complete Sources (PowerShare)");
        case Local:    return tr("Complete by requesters");
        case Server:   return tr("Complete on the server");
        case Kad:      return tr("Sources in Kad");
        case Ed3k:     return tr("Sources on ed3k");
        default:       return {};
        }
    }

    /// The header's tooltip.
    [[nodiscard]] static QString help(int column)
    {
        switch (column) {
        case Estimate:
            return tr("What PowerShare goes by: the highest of the four counts beside, us included. The counts of "
                      "Kad and ed3k are first reduced to the likely complete sources. Empty = unknown.");
        case Local:
            return tr("Complete sources of the requested file, as its requesters report them.");
        case Server:
            return tr("Complete sources of the requested file, of all its sources on the server. "
                      "Looked up for files with automatic PowerShare only.");
        case Kad:
            return tr("Sources of the requested file in Kad, partial ones included. "
                      "Looked up for files with automatic PowerShare only.");
        case Ed3k:
            return tr("Sources of the requested file on ed3k, partial ones included. "
                      "Looked up for files with automatic PowerShare only.");
        default:
            return {};
        }
    }
};

} // namespace eMule
