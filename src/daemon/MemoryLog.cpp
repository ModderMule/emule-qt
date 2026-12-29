/// @file MemoryLog.cpp
/// @brief What the core's RAM is used for, in the verbose log — implementation.

#include "MemoryLog.h"

#include "BtBridge.h"
#include "DaemonApp.h"
#include "Ed3kBridge.h"
#include "Ed3kHosterBridge.h"
#include "UsenetBridge.h"

#include "app/AppContext.h"
#include "files/SharedFileList.h"
#include "ipfilter/IPFilter.h"
#include "prefs/Preferences.h"
#include "queue/UsenetQueue.h"
#include "queue/UsenetQueueItem.h"
#include "search/SearchList.h"
#include "search/SeenFileIndex.h"
#include "stats/StatsSnapshot.h"
#include "utils/HeapEstimate.h"
#include "utils/Log.h"
#include "utils/StringUtils.h"
#include "utils/SystemMemory.h"

#include <QCborMap>
#include <QFuture>
#include <QPromise>
#include <QThreadPool>

#include <memory>

namespace eMule {

namespace {

/// "name 12.3 MB (456)" joined by commas
QString textOf(const HeapEstimate::Parts& parts)
{
    QStringList out;
    for (const HeapEstimate::Part& p : parts) {
        QString one = QLatin1StringView(p.name) + u' ' + formatByteSize(p.bytes);
        if (p.count > 0)
            one += QStringLiteral(" (%1)").arg(p.count);
        out.append(one);
    }
    return out.join(QStringLiteral(", "));
}

void add(QStringList& out, const char* what, const HeapEstimate::Parts& parts)
{
    if (!parts.empty())
        out.append(QStringLiteral("Memory, %1: %2").arg(QLatin1StringView(what), textOf(parts)));
}

std::size_t bytesOf(qint64 v)
{
    return v > 0 ? std::size_t(v) : 0;
}

} // namespace

MemoryLog::MemoryLog(QObject* parent)
    : QObject(parent)
{
    m_timer.setInterval(kEveryMs);
    connect(&m_timer, &QTimer::timeout, this, &MemoryLog::write);
}

void MemoryLog::applyPreferences()
{
    if (!thePrefs.wantsMemoryLog()) {
        m_timer.stop();
        return;
    }
    if (m_timer.isActive())
        return;
    m_timer.start();
    write();   // switched on: the first at once
}

QStringList MemoryLog::lines(const std::optional<HeapMemory>& heap)
{
    QStringList out;
    const StatsSnapshot s = collectStatsSnapshot();
    HeapEstimate::Parts core{{"now", 0, bytesOf(s.memProcess)}, {"peak", 0, bytesOf(s.memProcessPeak)}};
    if (heap) {
        core.push_back({"heap in use", 0, heap->inUse});
        core.push_back({"heap held", 0, heap->committed});
    }
    add(out, "core", core);
    add(out, "eD2K", {{"known files", 0, bytesOf(s.memKnownFiles)}, {"clients", 0, bytesOf(s.memClients)},
                      {"credits", 0, bytesOf(s.memCredits)}, {"Kad index", 0, bytesOf(s.memKadIndex)},
                      {"sockets", 0, bytesOf(s.memSockets)}, {"upload buffers", 0, bytesOf(s.memUploadBuffers)},
                      {"read-ahead", 0, bytesOf(s.memUploadReadAhead)},
                      {"download buffers", 0, bytesOf(s.memDownloadBuffers)}});
    if (theApp.sharedFileList) {
        HeapEstimate::Parts p = theApp.sharedFileList->memoryParts();
        if (const auto* da = DaemonApp::instance())
            p.push_back({"landed lists", 0, da->landedListBytes()});
        add(out, "share list", p);
    }

    HeapEstimate::Parts filters;
    if (theApp.ipFilter)
        filters.push_back({"ranges", std::size_t(theApp.ipFilter->entryCount()), theApp.ipFilter->memoryBytes()});
    if (theApp.btIpFilter)
        filters.push_back({"torrent upload list", std::size_t(theApp.btIpFilter->entryCount()), theApp.btIpFilter->memoryBytes()});
    filters.push_back({"BitTorrent copy", 0, BtBridge::ipFilterBytes()});
    add(out, "IP filter", filters);

    HeapEstimate::Parts search;
    if (theApp.searchList)
        search = theApp.searchList->memoryParts();
    if (theApp.seenFileIndex)
        search.push_back({"seen files waiting", std::size_t(theApp.seenFileIndex->pendingCount()), 0});
    add(out, "searches", search);

    add(out, "ed3k shares", Ed3kBridge::memoryParts());
    add(out, "ed3k engine", Ed3kBridge::engineMemoryParts());
    add(out, "hoster downloads", Ed3kHosterBridge::memoryParts());

    if (const auto* queue = UsenetBridge::queue()) {
        std::size_t segments = 0;
        const auto items = queue->items();
        for (const usenet::UsenetQueueItem* item : items)
            for (const auto& file : item->nzb.files)
                segments += std::size_t(file.segments.size());
        // a message id is ~40 bytes
        add(out, "Usenet", {{"releases", std::size_t(items.size()), 0},
                            {"articles", segments, segments * (sizeof(usenet::NzbSegment) + 40 + HeapEstimate::kHeapBlock)}});
    }
    if (const std::size_t torrents = BtBridge::torrentCount())
        add(out, "BitTorrent", {{"torrents", torrents, 0}});
    return out;
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void MemoryLog::write()
{
    if (m_writing)
        return;
    m_writing = true;
    auto promise = std::make_shared<QPromise<std::optional<HeapMemory>>>();
    promise->future().then(this, [this](const std::optional<HeapMemory>& heap) {
        m_writing = false;
        if (!thePrefs.wantsMemoryLog())
            return;
        for (const QString& line : lines(heap))
            logDebug(line);
    });
    QThreadPool::globalInstance()->start([promise] {
        promise->start();
        promise->addResult(heapMemory());
        promise->finish();
    });
}

} // namespace eMule
