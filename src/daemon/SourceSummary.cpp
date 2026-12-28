/// @file SourceSummary.cpp
/// @brief The source rows of a download, summed — implementation.

#include "SourceSummary.h"

#include <QCborMap>
#include <QString>

#include <algorithm>
#include <vector>

namespace eMule::DownloadInsight {

namespace {

/// The network a source row belongs to, as networkRows() names it.
QString netOf(const QCborMap& row)
{
    const QString net = row.value(QStringLiteral("network")).toString();
    if (net == QLatin1String("candidate"))
        return QStringLiteral("cand:") + row.value(QStringLiteral("candNet")).toString();
    if (net == QLatin1String("torrent") || net == QLatin1String("usenet") || net == QLatin1String("hoster"))
        return net;
    // a ws=/s= web source
    if (row.value(QStringLiteral("isUrl")).toBool())
        return QStringLiteral("web");
    return net.isEmpty() ? QStringLiteral("ed2k") : net;
}

} // namespace

QCborArray networkRows(const QCborArray& rows)
{
    struct Sum {
        QString net;
        int sources = 0;
        int transferring = 0;
        qint64 rate = 0;
        qint64 bytes = 0;
        bool proven = false;   // a candidate's
    };
    std::vector<Sum> sums;
    for (const auto& v : rows) {
        const QCborMap m = v.toMap();
        // busy with another file: no source of this one now
        if (m.value(QStringLiteral("a4af")).toBool() || m.contains(QStringLiteral("info")))
            continue;
        const QString net = netOf(m);
        auto it = std::ranges::find(sums, net, &Sum::net);
        if (it == sums.end())
            it = sums.insert(sums.end(), Sum{.net = net});
        // a candidate is one row, with the sources of its own network
        it->sources += int(std::max<qint64>(1, m.value(QStringLiteral("candSources")).toInteger(1)));
        it->proven |= m.value(QStringLiteral("candProven")).toBool();
        const qint64 rate = m.value(QStringLiteral("datarate")).toInteger();
        it->transferring += rate > 0 || m.value(QStringLiteral("downloadState")).toString() == QLatin1String("Downloading");
        it->rate += rate;
        const QCborValue file = m.value(QStringLiteral("fileDown"));
        it->bytes += file.isInteger() ? file.toInteger() : m.value(QStringLiteral("transferredDown")).toInteger();
    }
    QCborArray out;
    for (const Sum& s : sums)
        out.append(QCborMap{
            {QStringLiteral("info"), QStringLiteral("network")},
            {QStringLiteral("userHash"), QString(QStringLiteral("info:net:") + s.net)},
            {QStringLiteral("net"), s.net},
            {QStringLiteral("sources"), s.sources},
            {QStringLiteral("transferring"), s.transferring},
            {QStringLiteral("datarate"), s.rate},
            {QStringLiteral("fileDown"), s.bytes},
            {QStringLiteral("candProven"), s.proven},
        });
    return out;
}

void addSourceFacts(DownloadFacts& f, const QCborArray& rows)
{
    for (const auto& v : rows) {
        const QCborMap m = v.toMap();
        if (m.contains(QStringLiteral("info")))
            continue;
        if (m.value(QStringLiteral("a4af")).toBool()) {
            ++f.otherFile;
            continue;
        }
        ++f.sources;
        const qint64 rate = m.value(QStringLiteral("datarate")).toInteger();
        const QString state = m.value(QStringLiteral("downloadState")).toString();
        f.rate += rate;
        if (state == QLatin1String("Downloading") || rate > 0)
            ++f.sending;
        else if (m.value(QStringLiteral("remoteQueueFull")).toBool() || state == QLatin1String("RemoteQueueFull"))
            ++f.queueFull;
        else if (state == QLatin1String("OnQueue"))
            ++f.queued;
        else if (state == QLatin1String("NoNeededParts"))
            ++f.noParts;
        else if (state == QLatin1String("LowToLowIp"))
            ++f.lowToLow;
        else if (state.startsWith(QLatin1String("Connect")) || state.startsWith(QLatin1String("WaitCallback"))
                 || state == QLatin1String("ReqHashSet") || state.startsWith(QLatin1String("TooManyConns")))
            ++f.connecting;
    }
}

} // namespace eMule::DownloadInsight
