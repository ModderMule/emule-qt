#pragma once

/// @file NotifierText.h
/// @brief Wording of the pop-ups the daemon asks for (PushNotifierEvent).
///
/// MFC builds these where the event happens and hands the finished string to
/// ShowNotifier; here the daemon sends the event and its one variable part, so the
/// text is in the GUI's language.

#include "IpcProtocol.h"

#include <QCoreApplication>
#include <QString>

#include <algorithm>

namespace eMule {

struct NotifierText {
    /// Which Notifications option the pop-up belongs to: "Urgent" when true,
    /// "Download finished" or "Download added" (by kind) otherwise.
    bool urgent = true;
    QString title;
    QString text;
};

/// @p total: DownloadAdded: how many were added (arg lists the first few);
///           Ed3kAnonExposed: how many files besides arg
/// @p arg2: Ed3kAnonExposed: the other networks (empty: eD2K/Kad); DriveLost: our folders
///          there, '\n' separated (@p total of them, arg2 may list the first few)
[[nodiscard]] inline NotifierText notifierEventText(Ipc::NotifierEvent kind, const QString& arg,
                                                   qint64 total = 0, const QString& arg2 = {})
{
    // translate() spelled out each time: lupdate reads the context from the call.
    switch (kind) {
    case Ipc::NotifierEvent::DownloadFinished:    // IDS_TBN_DOWNLOADDONE
        return {false, QCoreApplication::translate("Notifier", "Downloaded:"), arg};
    case Ipc::NotifierEvent::ConnectionLost:      // IDS_CONNECTIONLOST
        return {true, QCoreApplication::translate("Notifier", "Connection lost"), arg};
    case Ipc::NotifierEvent::OutOfDiskSpace:      // IDS_ERR_OUTOFSPACE
        return {true, QCoreApplication::translate("Notifier", "Out of disk space"),
                QCoreApplication::translate("Notifier", "You have insufficient disk space to download \"%1\"!").arg(arg)};
    case Ipc::NotifierEvent::DownloadAdded: {     // IDS_NEWDOWNLOAD, one name per line
        const qsizetype listed = arg.count(u'\n') + 1;
        const qint64 count = std::max<qint64>(total, listed);
        QString text = arg;
        if (count > listed)
            text += u'\n' + QCoreApplication::translate("Notifier", "... and %n more", nullptr,
                                                        static_cast<int>(count - listed));
        return {false, count > 1 ? QCoreApplication::translate("Notifier", "Downloads Added")
                                 : QCoreApplication::translate("Notifier", "Download Added"),
                text};
    }
    case Ipc::NotifierEvent::PortBindFailed:      // IDS_MAIN_SOCKETERROR
        return {true, QCoreApplication::translate("Notifier", "Port not available"),
                QCoreApplication::translate("Notifier", "Fatal Error: Unable to create socket on port %1").arg(arg)};
    case Ipc::NotifierEvent::Ed3kAnonExposed:     // ed3k hops.md §1: no MFC counterpart
    {
        QString text = QCoreApplication::translate("Notifier", "\"%1\" is shared on ed3k under the anonymous key but also "
                                                               "on %2, where peers see your address next to it. Stop it "
                                                               "there, or move it to the node key in Shared Files.")
                           .arg(arg, arg2.isEmpty() ? QStringLiteral("eD2K/Kad") : arg2);
        if (total > 0)
            text += u'\n' + QCoreApplication::translate("Notifier", "... and %n more", nullptr, static_cast<int>(total));
        return {true, QCoreApplication::translate("Notifier", "Hidden file not hidden"), text};
    }
    case Ipc::NotifierEvent::Ed3kDeclinedAdded:   // ed3k declined-records.md §2: no MFC counterpart
        return {true, QCoreApplication::translate("Notifier", "Declined file added paused"),
                QCoreApplication::translate("Notifier", "\"%1\" is in your declined records list. It was added "
                                                        "paused: resume it to download anyway.")
                    .arg(arg)};
    case Ipc::NotifierEvent::DriveLost: {         // #371: no MFC counterpart
        QString text = QCoreApplication::translate("Notifier", "%1 is not available. Folders in use there:").arg(arg)
            + u'\n' + arg2;
        if (const qint64 listed = arg2.count(u'\n') + 1; total > listed)
            text += u'\n' + QCoreApplication::translate("Notifier", "... and %n more", nullptr,
                                                        static_cast<int>(total - listed));
        return {true, QCoreApplication::translate("Notifier", "Drive not available"), text};
    }
    }
    return {};
}

} // namespace eMule
