#include "pch.h"
/// @file PowerShare.cpp
/// @brief PowerShare's automatic mode — implementation.

#include "transfer/PowerShare.h"

#include "client/UpDownClient.h"
#include "files/KnownFile.h"
#include "files/SharedFileList.h"
#include "prefs/Preferences.h"
#include "transfer/UploadQueue.h"
#include "utils/ArgStr.h"
#include "utils/Log.h"

#include <ctime>
#include <unordered_map>
#include <unordered_set>

namespace eMule {

namespace {

QByteArray hashOf(const KnownFile& file)
{
    return {reinterpret_cast<const char*>(file.fileHash()), 16};
}

} // namespace

PowerShare::PowerShare(UploadQueue* queue, SharedFileList* shared, QObject* parent)
    : PowerShare(queue, shared, std::make_unique<AvailabilityLookup>(), parent)
{
}

PowerShare::PowerShare(UploadQueue* queue, SharedFileList* shared,
                       std::unique_ptr<AvailabilityLookup> lookup, QObject* parent)
    : QObject(parent), m_queue(queue), m_shared(shared), m_lookup(std::move(lookup))
{
    connect(m_lookup.get(), &AvailabilityLookup::serverAnswered, this,
            [this](const QByteArray& hash, std::optional<AvailabilityLookup::ServerCount> n) {
        KnownFile* file = n ? fileFor(hash) : nullptr;
        if (!file)
            return;
        // We offered it there complete: a server that counts none does not count complete sources
        if (n->complete == 0 && file->publishedED2K())
            return;
        SourceAvailability a = file->sourceAvailability();
        // Our own offer is in the server's count once it was published there
        const uint32 us = file->publishedED2K() ? 0 : 1;
        a.server.answeredAt = static_cast<uint32>(std::time(nullptr));
        a.server.sources = n->sources + us;
        a.server.complete = n->complete + us;
        file->setSourceAvailability(a);
    });
    connect(m_lookup.get(), &AvailabilityLookup::kadAnswered, this,
            [this](const QByteArray& hash, std::optional<AvailabilityLookup::KadCount> n) {
        KnownFile* file = n ? fileFor(hash) : nullptr;
        if (!file)
            return;
        SourceAvailability a = file->sourceAvailability();
        a.kad.answeredAt = static_cast<uint32>(std::time(nullptr));
        a.kad.sources = n->others + 1;
        file->setSourceAvailability(a);
    });
}

PowerShare::~PowerShare() = default;

void PowerShare::process(uint64 nowMs, int64 nowUtc)
{
    if (nowMs < m_nextEvaluate)
        return;
    m_nextEvaluate = nowMs + kEvaluateMs;
    m_lookup->expire(nowMs);
    if (!m_queue)
        return;

    // Only files someone wants: without a requester there is nothing to rank
    std::unordered_set<KnownFile*> files;
    const auto collect = [&files](UpDownClient* c) {
        KnownFile* f = c->uploadFile();
        if (f && f->powerShareMode() == PowerShareMode::Auto && !f->isPartFile())
            files.insert(f);
    };
    m_queue->forEachWaiting(collect);
    m_queue->forEachUploading(collect);
    if (files.empty())
        return;
    const PowerShareRule limits = rule();
    for (KnownFile* f : files)
        evaluate(*f, limits, nowMs, nowUtc, lookupDue(*f, nowUtc)
                     || (m_lookup->isBusy() && m_lookupHash == hashOf(*f)));

    if (nowMs >= m_nextLookup && !m_lookup->isBusy())
        startLookup(nowMs, nowUtc);
}

void PowerShare::evaluate(KnownFile& file, const PowerShareRule& rule, uint64 nowMs, int64 nowUtc,
                          bool countPending)
{
    const bool on = file.powerShareAutoOn();
    const double copies = file.allTimeUploadRatio();
    const auto complete = file.sourceAvailability().estimate(file.localSourceView(), nowUtc);
    // A guess has no say in the first real count: judged as a file that is off
    const bool firstCount = file.powerShareGuessed() && complete;
    const bool wanted = rule.wanted(on && !firstCount, complete, copies);
    if (wanted == on) {
        if (firstCount)
            file.setPowerShareAutoOn(on, file.powerShareAutoSince(), false);   // confirmed
        return;
    }
    if (wanted && countPending)
        return;
    const uint64 since = file.powerShareAutoSince();
    if (since != 0 && nowMs < since + kHoldMs && !firstCount && !(on && rule.stopped(copies)))
        return;
    file.setPowerShareAutoOn(!on, nowMs, !complete);
    logDebug([&]() -> QString {
        return QStringLiteral("PowerShare %1 for %2: %3 complete sources, %4 copies uploaded")
            .arg(on ? QStringLiteral("off") : QStringLiteral("on"), argStr(file.fileName()),
                 complete ? QString::number(*complete) : QStringLiteral("unknown"),
                 QString::number(copies, 'f', 2)); });
}

PowerShareRule PowerShare::rule()
{
    return {thePrefs.powerShareOnSources(), thePrefs.powerShareOffSources(), thePrefs.powerShareStopCopies()};
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void PowerShare::startLookup(uint64 nowMs, int64 nowUtc)
{
    // The file most are waiting for among those due
    const PowerShareRule limits = rule();
    std::unordered_map<KnownFile*, uint32> waiting;
    m_queue->forEachWaiting([&](UpDownClient* c) {
        KnownFile* f = c->uploadFile();
        if (f && f->powerShareMode() == PowerShareMode::Auto && !f->isPartFile()
            && !limits.stopped(f->allTimeUploadRatio()) && lookupDue(*f, nowUtc))
            ++waiting[f];
    });
    KnownFile* best = nullptr;
    uint32 bestCount = 0;
    for (const auto& [f, n] : waiting) {
        if (n > bestCount) {
            best = f;
            bestCount = n;
        }
    }
    if (!best)
        return;

    m_nextLookup = nowMs + kLookupPaceMs;
    SourceAvailability a = best->sourceAvailability();
    m_lookupHash = hashOf(*best);
    const auto asked = m_lookup->start(
        m_lookupHash, static_cast<uint64>(best->fileSize()),
        SourceAvailability::due(a.server, nowUtc), SourceAvailability::due(a.kad, nowUtc), nowMs);
    if (asked.server)
        a.server.askedAt = static_cast<uint32>(nowUtc);
    if (asked.kad)
        a.kad.askedAt = static_cast<uint32>(nowUtc);
    if (asked.server || asked.kad)
        best->setSourceAvailability(a);
}

bool PowerShare::lookupDue(const KnownFile& file, int64 nowUtc) const
{
    if (file.isEd3kOnly())
        return false;
    const SourceAvailability& a = file.sourceAvailability();
    return (SourceAvailability::due(a.server, nowUtc) && m_lookup->serverReady())
        || (SourceAvailability::due(a.kad, nowUtc) && m_lookup->kadReady());
}

KnownFile* PowerShare::fileFor(const QByteArray& hash) const
{
    // By hash: the file may be gone by the time an answer comes
    return m_shared ? m_shared->getFileByID(reinterpret_cast<const uint8*>(hash.constData())) : nullptr;
}

} // namespace eMule
