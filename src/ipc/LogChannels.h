#pragma once

/// @file LogChannels.h
/// @brief Which log tab a line belongs to: the unit the core buffers and a GUI subscribes to.

#include <QLatin1StringView>
#include <QString>
#include <QtLogging>

namespace eMule::Ipc {

/// One per log tab of the GUI. Values are mask bits on the wire (SyncLogs).
enum class LogChannel : int {
    Log, Verbose, Leecher, Kad, Usenet, Torrent, TorrentVerbose, Hoster, HosterVerbose,
    HosterUpload, Ed3k, Ed3kVerbose, Ed3kKad, Server,
    Count
};

inline constexpr int kLogChannelCount = static_cast<int>(LogChannel::Count);
inline constexpr int kAllLogChannels = (1 << kLogChannelCount) - 1;

[[nodiscard]] constexpr int logChannelBit(LogChannel c) { return 1 << static_cast<int>(c); }

/// The tab a line of @p category / @p severity goes to while every tab is shown.
[[nodiscard]] inline LogChannel logChannelOf(const QString& category, QtMsgType severity)
{
    const bool debug = severity == QtDebugMsg;
    if (category == QLatin1StringView("emule.kad"))
        return LogChannel::Kad;
    if (category == QLatin1StringView("emule.leecher"))
        return LogChannel::Leecher;
    if (category == QLatin1StringView("emule.usenet"))
        return LogChannel::Usenet;
    if (category == QLatin1StringView("emule.torrent"))
        return debug ? LogChannel::TorrentVerbose : LogChannel::Torrent;
    if (category == QLatin1StringView("emule.hoster.upload"))
        return LogChannel::HosterUpload;
    if (category == QLatin1StringView("emule.hoster"))
        return debug ? LogChannel::HosterVerbose : LogChannel::Hoster;
    if (category == QLatin1StringView("emule.ed3k.kad"))
        return LogChannel::Ed3kKad;
    if (category == QLatin1StringView("emule.ed3k"))
        return debug ? LogChannel::Ed3kVerbose : LogChannel::Ed3k;
    if (category == QLatin1StringView("emule.server"))
        return LogChannel::Server;
    // Status bar lines: always the main log, warnings included
    if (category == QLatin1StringView("emule.status"))
        return LogChannel::Log;
    if (category == QLatin1StringView("emule.net"))
        return LogChannel::Verbose;
    return debug || severity == QtWarningMsg ? LogChannel::Verbose : LogChannel::Log;
}

} // namespace eMule::Ipc
