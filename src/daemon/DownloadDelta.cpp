#include "pch.h"
#include "DownloadDelta.h"

#include "files/PartFile.h"
#include "transfer/DownloadQueue.h"
#include "utils/OtherFunctions.h"
#include "utils/RowSerial.h"

#include <QCborArray>

namespace eMule {

QCborMap DownloadDelta::reply(const DownloadQueue& queue, uint64 since, qint64 nowMs,
                              const RowOf& rowOf, const BusyElsewhere& busyElsewhere)
{
    // Taken first: what changes while the rows are built goes out again next time
    const uint64 serial = RowSerial::current();
    const auto removed = queue.removedSince(since);
    const bool inTurn = m_turn.advance(nowMs);
    const bool full = since == 0 || since > serial || !removed || !inTurn;

    // By hash, as the list is sorted anew between two replies
    const auto isDue = [this](const PartFile& f) {
        return m_turn.isDue((qint64(f.fileHash()[0]) << 8) | f.fileHash()[1]);
    };

    QCborArray rows;
    for (const PartFile* f : queue.files()) {
        const bool busy = f->isRowBusy() || (busyElsewhere && busyElsewhere(*f));
        if (!full && !busy && f->rowSerial() <= since && !isDue(*f))
            continue;
        rows.append(rowOf(*f));
        if (busy)
            f->noteRowChanged();   // once more when it is idle again
    }

    QCborArray gone;
    if (!full)
        for (const auto& hash : *removed)
            gone.append(md4str(hash.data()));

    return QCborMap{{QStringLiteral("serial"), static_cast<qint64>(serial)},
                    {QStringLiteral("full"), full},
                    {QStringLiteral("count"), static_cast<qint64>(queue.files().size())},
                    {QStringLiteral("rows"), rows},
                    {QStringLiteral("removed"), gone}};
}

} // namespace eMule
