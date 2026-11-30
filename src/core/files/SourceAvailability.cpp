#include "pch.h"
/// @file SourceAvailability.cpp
/// @brief Complete-source estimate — implementation.

#include "files/SourceAvailability.h"

#include <QDataStream>
#include <QIODevice>

#include <algorithm>

namespace eMule {

namespace {

bool fresh(const SourceAvailability::Answer& a, int64 now)
{
    return a.answeredAt != 0 && now - int64(a.answeredAt) < SourceAvailability::kAnswerValidS;
}

} // namespace

bool SourceAvailability::due(const Answer& a, int64 now)
{
    // askedAt in the future: the clock was set back
    return a.askedAt == 0 || int64(a.askedAt) > now || now - int64(a.askedAt) >= kAskIntervalS;
}

std::optional<uint32> SourceAvailability::estimate(const LocalView& local, int64 now) const
{
    std::optional<uint32> best = local.complete;
    const auto consider = [&best](uint32 n) { best = std::max(best.value_or(0), std::max<uint32>(n, 1)); };

    const bool serverFresh = fresh(server, now);
    if (serverFresh)
        consider(server.complete);

    const auto considerHolders = [&](const Answer& a, uint32 partialPeers) {
        if (!fresh(a, now))
            return;
        // Requesters with parts publish them as sources: not complete
        uint32 likely = a.sources > partialPeers ? a.sources - partialPeers : 1;
        // and at most the share the server sees complete
        if (serverFresh && server.sources >= kMinRatioSources && server.complete <= server.sources) {
            const uint64 scaled = (uint64{a.sources} * server.complete + server.sources / 2) / server.sources;
            likely = std::min(likely, static_cast<uint32>(scaled));
        }
        consider(likely);
    };
    considerHolders(kad, local.partialPeers);
    considerHolders(ed3k, local.ed3kPartialPeers);
    return best;
}

void SourceAvailability::serialize(QByteArray& out) const
{
    QDataStream s(&out, QIODevice::WriteOnly);
    s.setVersion(QDataStream::Qt_6_0);
    s << quint8(2);   // 1: without ed3k
    for (const Answer* a : {&server, &kad, &ed3k})
        s << a->askedAt << a->answeredAt << a->sources << a->complete;
}

bool SourceAvailability::deserialize(const QByteArray& data)
{
    *this = {};
    QDataStream s(data);
    s.setVersion(QDataStream::Qt_6_0);
    quint8 version = 0;
    s >> version;
    if (version != 1 && version != 2)
        return false;
    SourceAvailability read;
    for (Answer* a : {&read.server, &read.kad, &read.ed3k}) {
        if (a == &read.ed3k && version == 1)
            break;
        s >> a->askedAt >> a->answeredAt >> a->sources >> a->complete;
    }
    if (s.status() != QDataStream::Ok)
        return false;
    *this = read;
    return true;
}

} // namespace eMule
