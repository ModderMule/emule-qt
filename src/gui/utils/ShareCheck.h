#pragma once

/// @file ShareCheck.h
/// @brief Asks before folders are shared that hold files named like keys or passwords (#371).
/// Nothing suspicious: no question.

#include "utils/FolderLister.h"
#include "utils/Log.h"
#include "utils/ScrollMessageBox.h"

#include <QCoreApplication>
#include <QDir>
#include <QLocale>
#include <QPointer>

#include <algorithm>
#include <functional>

namespace eMule::ShareCheck {

[[nodiscard]] inline QString warningText(const ShareScan& scan)
{
    constexpr int kShown = 20;
    const QString files = QLocale().toString(scan.files);
    QStringList names;
    for (const QString& p : scan.listed.mid(0, kShown))
        names << QDir::toNativeSeparators(p);
    if (scan.sensitive > names.size())
        names << QCoreApplication::translate("ShareCheck", "... and %n more", nullptr,
                                             scan.sensitive - static_cast<int>(names.size()));
    return (scan.cut ? QCoreApplication::translate("ShareCheck", "More than %1 files would be shared.").arg(files)
                     : QCoreApplication::translate("ShareCheck", "Files to be shared: %1").arg(files))
        + QStringLiteral("\n\n")
        + QCoreApplication::translate("ShareCheck", "%n file(s) may hold keys or passwords, judged by name only:", nullptr,
                                      scan.sensitive)
        + u'\n' + names.join(u'\n') + QStringLiteral("\n\n")
        + QCoreApplication::translate("ShareCheck", "Share these folders anyway?");
}

/// Looks through @p dirs (new to the share list); @p done gets false when the user says no.
/// Later, on the GUI thread; dropped when @p parent is gone.
inline void confirm(IpcClient* ipc, QWidget* parent, const QStringList& dirs, std::function<void(bool go)> done)
{
    if (dirs.isEmpty()) {
        done(true);
        return;
    }
    FolderLister::shareScan(ipc, dirs, parent, [parent, done = std::move(done)](bool ok, const ShareScan& scan) {
        if (!ok)
            logWarning(QStringLiteral("Folders not checked for keys and passwords: no answer from the core"));
        else if (scan.cut && scan.sensitive == 0)
            logWarning(QStringLiteral("Folders only partly checked for keys and passwords: too slow"));
        if (scan.sensitive == 0) {
            done(true);
            return;
        }
        const QPointer<QWidget> guard(parent);
        const auto answer = ScrollMessageBox::warningPlain(
            parent, QCoreApplication::translate("ShareCheck", "Share Folders"), warningText(scan),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (guard)
            done(answer == QMessageBox::Yes);
    });
}

} // namespace eMule::ShareCheck
