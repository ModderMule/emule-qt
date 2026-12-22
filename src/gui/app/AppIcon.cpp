#include "AppIcon.h"

#include "app/SkinIcons.h"
#include "prefs/Preferences.h"

namespace eMule {

QIcon appIcon(bool lowId, bool xmas)
{
    // one file per size rather than Mule.ico: taskbar and Alt-Tab ask for 48 and up
    const QString pattern = QStringLiteral(":/icons/app/emuleqt")
        + (lowId ? QStringLiteral("-lowid") : QString())
        + (xmas ? QStringLiteral("-xmas") : QString())
        + QStringLiteral("-%1.png");
    QIcon icon;
    for (const int size : {16, 32, 48, 64, 128, 256})
        icon.addFile(pattern.arg(size), QSize(size, size));
    return icon;
}

QString trayIconPath(bool connected, bool lowId, bool xmas)
{
    const QString plain = !connected ? QStringLiteral(":/icons/TrayDisconnected.ico")
                          : lowId    ? QStringLiteral(":/icons/TrayLowID.ico")
                                     : QStringLiteral(":/icons/TrayConnected.ico");
    if (!xmas || !SkinIcons::instance().file(plain).isEmpty())
        return plain;
    return !connected ? QStringLiteral(":/icons/TrayDisconnectedXmas.ico")
           : lowId    ? QStringLiteral(":/icons/TrayLowIDXmas.ico")
                      : QStringLiteral(":/icons/TrayConnectedXmas.ico");
}

bool isXmasSeason(QDate date)
{
    return date.dayOfYear() >= 354;
}

bool xmasHatOn()
{
    return thePrefs.xmasIcons() && isXmasSeason(QDate::currentDate());
}

} // namespace eMule
