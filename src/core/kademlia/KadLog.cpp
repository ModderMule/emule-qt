#include "pch.h"
/// @file KadLog.cpp
/// @brief Kad-specific logging implementation.

#include "kademlia/KadLog.h"
#include "utils/TimeUtils.h"

#include <QMutex>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace eMule::kad {

void logKadLine(const QString& msg)
{
    qCDebug(lcEmuleKad).noquote() << msg;
}

namespace {

constexpr std::uint64_t kTallyWindowMs = 60'000;

struct Tally {
    QMutex lock;
    std::vector<std::pair<std::string, std::uint32_t>> counts;  // first-seen order
    std::uint64_t since = 0;
};

Tally& tally()
{
    static Tally t;
    return t;
}

} // namespace

void tallyKad(std::string_view key)
{
    if (!detail::g_kadLoggingEnabled)
        return;
    {
        Tally& t = tally();
        QMutexLocker locker(&t.lock);
        if (t.since == 0)
            t.since = getTickCount();
        auto it = std::ranges::find_if(t.counts, [key](const auto& c) { return c.first == key; });
        if (it == t.counts.end())
            t.counts.emplace_back(key, 1);
        else
            ++it->second;
    }
    flushKadTally();
}

void flushKadTally(bool force)
{
    QString line;
    {
        Tally& t = tally();
        QMutexLocker locker(&t.lock);
        if (t.counts.empty())
            return;
        const std::uint64_t now = getTickCount();
        if (!force && now - t.since < kTallyWindowMs)
            return;
        line = QStringLiteral("Kad traffic, last %1 s:").arg((now - t.since + 500) / 1000);
        for (const auto& [key, n] : t.counts)
            line += QStringLiteral(" %1 ×%2,").arg(QString::fromUtf8(key.data(), qsizetype(key.size()))).arg(n);
        line.chop(1);
        t.counts.clear();
        t.since = 0;
    }
    logKadLine(line);
}

void setKadLogging(bool enabled)
{
    detail::g_kadLoggingEnabled = enabled;
}

} // namespace eMule::kad
