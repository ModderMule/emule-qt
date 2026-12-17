#pragma once

/// @file ClientStateText.h
/// @brief Download-state labels for client rows, as MFC shows them.

#include <QCoreApplication>
#include <QString>

namespace eMule {

/// MFC CUpDownClient::GetDownloadStateDisplayString (srchybrid/BaseClient.cpp:2434-2478).
/// The daemon sends the state token (UpDownClient::dbgGetDownloadState); this is the
/// text for it. Idle, banned and unknown states read empty.
[[nodiscard]] inline QString downloadStateText(const QString& token, bool remoteQueueFull)
{
    // literals marked QT_TRANSLATE_NOOP: lupdate does not look inside this lambda
    const auto text = [](const char* s) {
        return QCoreApplication::translate("eMule::ClientState", s);
    };
    if (token == QLatin1String("Connecting"))      return text(QT_TRANSLATE_NOOP("eMule::ClientState", "Connecting"));
    if (token == QLatin1String("Connected"))       return text(QT_TRANSLATE_NOOP("eMule::ClientState", "Asking"));
    if (token == QLatin1String("WaitCallback"))    return text(QT_TRANSLATE_NOOP("eMule::ClientState", "Connecting via server"));
    if (token == QLatin1String("OnQueue"))
        return remoteQueueFull ? text(QT_TRANSLATE_NOOP("eMule::ClientState", "Queue Full"))
                               : text(QT_TRANSLATE_NOOP("eMule::ClientState", "On Queue"));
    if (token == QLatin1String("Downloading"))     return text(QT_TRANSLATE_NOOP("eMule::ClientState", "Transferring"));
    if (token == QLatin1String("ReqHashSet"))      return text(QT_TRANSLATE_NOOP("eMule::ClientState", "Receiving hashset"));
    if (token == QLatin1String("NoNeededParts"))   return text(QT_TRANSLATE_NOOP("eMule::ClientState", "No needed parts"));
    if (token == QLatin1String("LowToLowIp"))      return text(QT_TRANSLATE_NOOP("eMule::ClientState", "Cannot connect LowID to LowID"));
    if (token == QLatin1String("TooManyConns"))    return text(QT_TRANSLATE_NOOP("eMule::ClientState", "Too many connections"));
    if (token == QLatin1String("Error"))           return text(QT_TRANSLATE_NOOP("eMule::ClientState", "Error"));
    if (token == QLatin1String("WaitCallbackKad")) return text(QT_TRANSLATE_NOOP("eMule::ClientState", "Wait Callback Kad"));
    if (token == QLatin1String("TooManyConnsKad")) return text(QT_TRANSLATE_NOOP("eMule::ClientState", "Too Many Kad Lookups"));
    if (token == QLatin1String("ViaEd3k"))
        return QCoreApplication::translate("eMule::ClientState", "Via ed3k");
    return {};
}

/// Upload side: the token of UpDownClient::uploadStateToken(). @p wait is
/// UpDownClient::uploadWaitToken(), passed in advanced mode only (MFC BaseClient.cpp:2480-2510).
[[nodiscard]] inline QString uploadStateText(const QString& token, const QString& wait)
{
    // literals marked QT_TRANSLATE_NOOP: lupdate does not look inside this lambda
    const auto text = [](const char* s) {
        return QCoreApplication::translate("eMule::ClientState", s);
    };
    if (token == QLatin1String("OnQueue"))    return text(QT_TRANSLATE_NOOP("eMule::ClientState", "On Queue"));
    if (token == QLatin1String("Banned"))     return text(QT_TRANSLATE_NOOP("eMule::ClientState", "Banned"));
    if (token == QLatin1String("Connecting")) return text(QT_TRANSLATE_NOOP("eMule::ClientState", "Connecting"));
    if (token == QLatin1String("Transferring") || token == QLatin1String("Standby")) {
        if (wait == QLatin1String("Request"))
            return text(QT_TRANSLATE_NOOP("eMule::ClientState", "Stalled! Waiting for block request."));
        if (wait == QLatin1String("Ack"))
            return text(QT_TRANSLATE_NOOP("eMule::ClientState", "Stalled! Waiting for acknowledgement."));
        return token == QLatin1String("Standby")
            ? text(QT_TRANSLATE_NOOP("eMule::ClientState", "Standby"))
            : text(QT_TRANSLATE_NOOP("eMule::ClientState", "Transferring"));
    }
    return {};
}

/// Tooltip of uploadStateText(): what a stalled slot waits for. Empty for the other states.
[[nodiscard]] inline QString uploadStateTip(const QString& token, const QString& wait)
{
    if (wait != QLatin1String("Request")
        || (token != QLatin1String("Transferring") && token != QLatin1String("Standby")))
        return {};
    return QCoreApplication::translate("eMule::ClientState",
        "We have sent everything this client asked for and wait for its next request.\n"
        "The pause is on its side, for example its own speed limit or no needed parts. "
        "It is not an error.");
}

/// Sort key of that column: MFC sorts by the state, not by its text.
[[nodiscard]] inline int uploadStateRank(const QString& token)
{
    if (token == QLatin1String("Transferring") || token == QLatin1String("Standby")) return 0;
    if (token == QLatin1String("OnQueue"))    return 1;
    if (token == QLatin1String("Connecting")) return 2;
    if (token == QLatin1String("Banned"))     return 3;
    return 4;
}

/// MFC shows "(Unknown)" for a peer that has not sent a name yet.
[[nodiscard]] inline QString clientNameText(const QString& userName)
{
    if (!userName.isEmpty())
        return userName;
    return QStringLiteral("(%1)").arg(QCoreApplication::translate("eMule::ClientState", "Unknown"));
}

} // namespace eMule
