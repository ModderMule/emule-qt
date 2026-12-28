#include "pch.h"
/// @file DownloadInfoRows.cpp
/// @brief The child rows of a download that are no source — implementation.

#include "controls/DownloadInfoRows.h"

#include "utils/ArgStr.h"
#include "utils/ClientIcons.h"
#include "utils/DateTimeFormat.h"
#include "utils/StringUtils.h"

#include <QCoreApplication>
#include <QDateTime>

namespace eMule {

namespace {

struct InfoRows {
    Q_DECLARE_TR_FUNCTIONS(eMule::DownloadInfoRows)
};

/// DownloadInsight::networkRows()' `net`
std::optional<TransferNet> netOf(const QString& net, bool proven)
{
    if (net == QLatin1String("ed2k"))
        return TransferNet::Ed2k;
    if (net == QLatin1String("ed3k"))
        return TransferNet::Ed3k;
    if (net == QLatin1String("web"))
        return TransferNet::Web;
    if (net.startsWith(QLatin1String("cand:"))) {
        const auto cand = candidateNetOf(net.mid(5));
        return cand ? std::optional(transferNetOf(*cand, proven)) : std::nullopt;
    }
    return transferNetOf(ed3kJoinOf(net));
}

/// CandidateDrop
QString dropText(qint64 why)
{
    switch (why) {
    case 0:  return InfoRows::tr("a part failed its eD2K hash");
    case 1:  return InfoRows::tr("a block failed the ed3k hash");
    case 2:  return InfoRows::tr("the whole file has another ed3k hash");
    default: return InfoRows::tr("a piece failed the torrent's hash");
    }
}

SourceRow networkRow(const QCborMap& m, TransferNet net)
{
    SourceRow row;
    row.info = SourceInfo::Network;
    row.infoNet = net;
    row.userName = transferNetsText({net});
    row.datarate = m.value(QStringLiteral("datarate")).toInteger();
    row.fileDown = m.value(QStringLiteral("fileDown")).toInteger();
    const qint64 sources = m.value(QStringLiteral("sources")).toInteger();
    const qint64 sending = m.value(QStringLiteral("transferring")).toInteger();
    row.software = sending > 0 ? QStringLiteral("%1 (%2)").arg(sources).arg(sending) : QString::number(sources);
    row.infoStatus = sending > 0 ? InfoRows::tr("%1 of %2 sending").arg(sending).arg(sources) : InfoRows::tr("Waiting");
    row.infoTip = InfoRows::tr("All sources on this network together: %1\nSending: %2\nSpeed: %3\nReceived from the sources listed: %4")
                      .arg(argStr(sources), argStr(sending), argStr(formatByteRate(row.datarate)), argStr(formatByteSize(row.fileDown)));
    return row;
}

SourceRow lookupRow(const QCborMap& m)
{
    SourceRow row;
    row.info = SourceInfo::Lookup;
    row.userName = InfoRows::tr("Looking on other networks");
    const int found = int(m.value(QStringLiteral("found")).toInteger(-1));
    const qint64 lookups = m.value(QStringLiteral("lookups")).toInteger();
    const qint64 searchedAt = m.value(QStringLiteral("searchedAt")).toInteger();
    const qint64 next = m.value(QStringLiteral("nextSecs")).toInteger();
    const QString last = found < 0  ? QString()
                       : found == 0 ? InfoRows::tr("Last: nothing found")
                                    : InfoRows::tr("Last: %n file(s) to try", nullptr, found);
    QString now;
    if (m.value(QStringLiteral("searching")).toBool())
        now = InfoRows::tr("Searching now");
    else if (m.value(QStringLiteral("enough")).toBool())
        now = InfoRows::tr("Not needed: enough sources");
    else
        now = next > 0 ? InfoRows::tr("Next in %1").arg(formatSecondsHM(next)) : InfoRows::tr("Next: soon");
    row.infoStatus = last.isEmpty() ? now : QString(now + QStringLiteral(". ") + last);
    row.infoTip = InfoRows::tr("A download short of sources is looked for on the other networks: same size, like name. "
                               "What is found is only used after it passed this download's own hash.");
    if (lookups > 0 && searchedAt > 0)
        row.infoTip += u'\n' + InfoRows::tr("Lookups: %1, the last one %2")
                                   .arg(argStr(lookups), argStr(toDisplayString(QDateTime::fromSecsSinceEpoch(searchedAt))));
    return row;
}

SourceRow droppedRow(const QCborMap& m, CandidateNet net)
{
    SourceRow row;
    row.info = SourceInfo::Dropped;
    row.candidate = net;
    row.infoNet = transferNetOf(net, false);
    row.userName = m.value(QStringLiteral("userName")).toString();
    const QString why = dropText(m.value(QStringLiteral("why")).toInteger());
    row.infoStatus = InfoRows::tr("Another file: %1").arg(why);
    row.infoTip = InfoRows::tr("%1\nIt looked like the same file (%2), but %3. Its data was discarded and it is not tried again.")
                      .arg(argStr(row.userName), argStr(transferNetsText({row.infoNet})), argStr(why));
    if (const qint64 at = m.value(QStringLiteral("at")).toInteger(); at > 0)
        row.infoTip += u'\n' + toDisplayString(QDateTime::fromSecsSinceEpoch(at));
    return row;
}

} // namespace

std::optional<SourceRow> downloadInfoRow(const QCborMap& m)
{
    const QString kind = m.value(QStringLiteral("info")).toString();
    std::optional<SourceRow> row;
    if (kind == QLatin1String("network")) {
        if (const auto net = netOf(m.value(QStringLiteral("net")).toString(), m.value(QStringLiteral("candProven")).toBool()))
            row = networkRow(m, *net);
    } else if (kind == QLatin1String("lookup")) {
        row = lookupRow(m);
    } else if (kind == QLatin1String("dropped")) {
        if (const auto net = candidateNetOf(m.value(QStringLiteral("candNet")).toString()))
            row = droppedRow(m, *net);
    }
    if (row)
        row->userHash = m.value(QStringLiteral("userHash")).toString();
    return row;
}

} // namespace eMule
