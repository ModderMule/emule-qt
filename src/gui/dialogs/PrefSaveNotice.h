#pragma once

/// @file PrefSaveNotice.h
/// @brief Tells the user when the core could not store changed settings.
///
/// Reads the SetPreferences / ReloadPreferences reply, next to PortChangeNotice.h.

#include "IpcMessage.h"
#include "utils/AsyncMessageBox.h"

#include <QCborMap>
#include <QCoreApplication>
#include <QString>

namespace eMule {

/// What went wrong, empty when the core stored the settings.
/// @param reply {saved, preferencesFile, ...}; an invalid one = the connection dropped
[[nodiscard]] inline QString prefSaveProblem(const Ipc::IpcMessage& reply)
{
    using App = QCoreApplication;
    if (!reply.isValid())
        return App::translate("PrefSave",
            "The connection to the core was lost before it confirmed the changes. They may not "
            "have been saved: please check them once the core is connected again.");
    if (!reply.fieldBool(0))
        return App::translate("PrefSave", "The core did not accept the changes.");
    const QCborMap result = reply.fieldMap(1);
    if (result.value(QLatin1StringView("saved")).toBool(true))
        return {};
    return App::translate("PrefSave",
        "The core could not write its settings file:\n%1\n\n"
        "The changes work for now, but are lost when the core stops. Check the free disk space "
        "and the write permission for this folder, then apply the changes again.")
        .arg(result.value(QLatin1StringView("preferencesFile")).toString());
}

/// Safe from an IPC callback: the box does not block. False when there was a problem.
inline bool showPrefSaveResult(QWidget* parent, const Ipc::IpcMessage& reply)
{
    const QString problem = prefSaveProblem(reply);
    if (problem.isEmpty())
        return true;
    AsyncMessageBox::warning(parent, QCoreApplication::translate("PrefSave", "Settings not saved"),
                             problem);
    return false;
}

} // namespace eMule
