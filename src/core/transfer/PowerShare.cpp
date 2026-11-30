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
#include <utility>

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
    connect(m_lookup.get(), &AvailabilityLookup::ed3kAnswered, this,
            [this](const QByteArray& hash, std::optional<AvailabilityLookup::Ed3kCount> n) {
        KnownFile* file = n ? fileFor(hash) : nullptr;
        if (!file)
            return;
        SourceAvailability a = file->sourceAvailability();
        a.ed3k.answeredAt = static_cast<uint32>(std::time(nullptr));
        a.ed3k.sources = n->others + 1;
        file->setSourceAvailability(a);
    });
}

PowerShare::~PowerShare() = default;

void PowerShare::setEd3k(PowerShareEd3k side)
{
    m_ed3k = std::move(side);
    m_lookup->setEd3k(m_ed3k.ready, m_ed3k.ask);
}

const KnownFile* PowerShare::ed3kFile(const QByteArray& root) const
{
    const QByteArray hash = m_ed3k.hashOfRoot ? m_ed3k.hashOfRoot(root) : QByteArray();
    return hash.size() == 16 ? fileFor(hash) : nullptr;
}

void PowerShare::process(uint64 nowMs, int64 nowUtc)
{
    if (nowMs < m_nextEvaluate)
        return;
    m_nextEvaluate = nowMs + kEvaluateMs;
    m_lookup->expire(nowMs);
    if (!m_queue)
        return;

    const PowerShareRule limits = rule();
    applyKeywords(limits);

    // Only files someone wants: without a requester there is nothing to rank
    const std::vector<Wanted> wanted = wantedFiles();
    for (const Wanted& w : wanted)
        evaluate(*w.file, limits, nowMs, nowUtc, lookupDue(*w.file, nowUtc)
                     || (m_lookup->isBusy() && m_lookupHash == hashOf(*w.file)));

    if (nowMs >= m_nextLookup && !m_lookup->isBusy())
        startLookup(wanted, limits, nowMs, nowUtc);
}

void PowerShare::evaluate(KnownFile& file, const PowerShareRule& rule, uint64 nowMs, int64 nowUtc,
                          bool countPending)
{
    const bool on = file.powerShareAutoOn();
    if (!rule.nameMatches(file.fileName())) {
        if (on)
            file.setPowerShareAutoOn(false, 0);
        return;
    }
    const double copies = file.uploadedCopies();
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
    return {thePrefs.powerShareOnSources(), thePrefs.powerShareOffSources(), thePrefs.powerShareStopCopies(),
            PowerShareRule::parseKeywords(thePrefs.powerShareKeywords())};
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

std::vector<PowerShare::Wanted> PowerShare::wantedFiles()
{
    std::unordered_map<KnownFile*, uint32> files;
    const auto add = [&files](KnownFile* f, bool waiting) {
        if (f && f->powerShareMode() == PowerShareMode::Auto && !f->isPartFile())
            files[f] += waiting ? 1 : 0;
    };
    m_queue->forEachWaiting([&add](UpDownClient* c) { add(c->uploadFile(), true); });
    m_queue->forEachUploading([&add](UpDownClient* c) { add(c->uploadFile(), false); });

    std::unordered_map<KnownFile*, uint32> partial;
    if (m_ed3k.requesters) {
        for (const PowerShareEd3k::Requester& r : m_ed3k.requesters()) {
            KnownFile* f = fileFor(r.hash);
            add(f, r.waiting);
            if (f && r.partial)
                ++partial[f];
        }
    }
    for (const QByteArray& hash : std::exchange(m_ed3kPartial, {})) {
        if (KnownFile* f = fileFor(hash))
            f->setEd3kPartialPeers(0);
    }
    for (const auto& [f, n] : partial) {
        f->setEd3kPartialPeers(n);
        m_ed3kPartial.push_back(hashOf(*f));
    }

    std::vector<Wanted> out;
    out.reserve(files.size());
    for (const auto& [f, waiting] : files)
        out.push_back({f, waiting});
    return out;
}

void PowerShare::applyKeywords(const PowerShareRule& rule)
{
    if (rule.keywords == m_keywords)
        return;
    m_keywords = rule.keywords;
    if (!m_shared)
        return;
    // Collected first: the list is locked in the walk and KnownFile's setters take that lock
    std::vector<KnownFile*> off;
    m_shared->forEachFile([&](KnownFile* f) {
        if (f && f->powerShareAutoOn() && !rule.nameMatches(f->fileName()))
            off.push_back(f);
    });
    for (KnownFile* f : off)
        f->setPowerShareAutoOn(false, 0);
}

void PowerShare::startLookup(const std::vector<Wanted>& wanted, const PowerShareRule& rule, uint64 nowMs, int64 nowUtc)
{
    // The file most are waiting for among those due
    KnownFile* best = nullptr;
    uint32 bestCount = 0;
    for (const auto& [f, waiting] : wanted) {
        if (waiting > bestCount && rule.nameMatches(f->fileName()) && !rule.stopped(f->uploadedCopies())
            && lookupDue(*f, nowUtc)) {
            best = f;
            bestCount = waiting;
        }
    }
    if (!best)
        return;

    m_nextLookup = nowMs + kLookupPaceMs;
    SourceAvailability a = best->sourceAvailability();
    m_lookupHash = hashOf(*best);
    const bool ed2k = !best->isEd3kOnly();
    const auto asked = m_lookup->start(
        m_lookupHash, static_cast<uint64>(best->fileSize()),
        {.server = ed2k && SourceAvailability::due(a.server, nowUtc),
         .kad = ed2k && SourceAvailability::due(a.kad, nowUtc),
         .ed3k = SourceAvailability::due(a.ed3k, nowUtc)}, nowMs);
    if (asked.server)
        a.server.askedAt = static_cast<uint32>(nowUtc);
    if (asked.kad)
        a.kad.askedAt = static_cast<uint32>(nowUtc);
    if (asked.ed3k)
        a.ed3k.askedAt = static_cast<uint32>(nowUtc);
    if (asked.any())
        best->setSourceAvailability(a);
}

bool PowerShare::lookupDue(const KnownFile& file, int64 nowUtc) const
{
    const SourceAvailability& a = file.sourceAvailability();
    if (SourceAvailability::due(a.ed3k, nowUtc) && m_lookup->ed3kReady(hashOf(file)))
        return true;
    if (file.isEd3kOnly())
        return false;
    return (SourceAvailability::due(a.server, nowUtc) && m_lookup->serverReady())
        || (SourceAvailability::due(a.kad, nowUtc) && m_lookup->kadReady());
}

KnownFile* PowerShare::fileFor(const QByteArray& hash) const
{
    // By hash: the file may be gone by the time an answer comes
    return m_shared ? m_shared->getFileByID(reinterpret_cast<const uint8*>(hash.constData())) : nullptr;
}

} // namespace eMule
