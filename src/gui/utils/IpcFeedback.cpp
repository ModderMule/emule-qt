#include "pch.h"
/// @file IpcFeedback.cpp
/// @brief Reports rejected daemon replies to the user — see IpcFeedback.h.

#include "utils/IpcFeedback.h"

#include "utils/AsyncMessageBox.h"

#include "app/IpcClient.h"
#include "utils/StatusBarNotifier.h"

#include <QCborMap>
#include <QCoreApplication>

namespace eMule::IpcFeedback {

bool checkOrWarn(const Ipc::IpcMessage& resp, QWidget* parent,
                 const QString& title, const QString& fallback)
{
    if (resp.fieldBool(0))
        return true;
    if (!resp.isValid())
        return false;

    QString text = resp.fieldString(1);
    if (text.isEmpty())
        text = fallback;
    if (text.isEmpty())
        text = QCoreApplication::translate("IpcFeedback", "The request was rejected by eMule.");

    // Not the blocking kind: callers are IPC reply callbacks, and a nested event
    // loop there stops every other reply until the box is closed
    AsyncMessageBox::warning(parent, title, text);
    return false;
}

bool checkIpFilterReload(const Ipc::IpcMessage& resp, QWidget* parent, const QString& title)
{
    if (resp.type() != Ipc::IpcMsgType::Error || resp.fieldInt(0) != 413)
        return checkOrWarn(resp, parent, title);

    const QCborMap info = resp.field(2).toMap();
    const QString text = info.value(QStringLiteral("entries")).toInteger() > 0
        ? QCoreApplication::translate("IpcFeedback", "The IP filter file is too large (%1 MB, the limit is %2 MB) and "
                                                     "was not loaded. The ranges loaded before stay in use.")
        : QCoreApplication::translate("IpcFeedback", "The IP filter file is too large (%1 MB, the limit is %2 MB) and "
                                                     "was not loaded. No IP ranges are blocked now.");
    AsyncMessageBox::warning(parent, title,
                             text.arg(info.value(QStringLiteral("sizeMB")).toInteger())
                                 .arg(info.value(QStringLiteral("limitMB")).toInteger()));
    return false;
}

bool requireConnection(const IpcClient* ipc, const QString& what)
{
    if (ipc && ipc->isConnected())
        return true;
    StatusBarNotifier::post(
        QCoreApplication::translate("IpcFeedback", "Not connected to daemon — %1").arg(what), 4000);
    return false;
}

} // namespace eMule::IpcFeedback
