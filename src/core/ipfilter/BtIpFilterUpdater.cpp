#include "pch.h"
/// @file BtIpFilterUpdater.cpp
/// @brief The torrents-only IP list's preferences.

#include "ipfilter/BtIpFilterUpdater.h"
#include "prefs/Preferences.h"

namespace eMule {

QString BtIpFilterUpdater::listUrl() const { return thePrefs.btIpFilterUrl(); }
QString BtIpFilterUpdater::validatorKey() const { return QString::fromLatin1(kBtValidatorKey); }
QString BtIpFilterUpdater::label() const { return QStringLiteral("BitTorrent IP filter"); }
bool BtIpFilterUpdater::automatic() const
{
    return thePrefs.btEnabled() && thePrefs.btIpFilter() && (thePrefs.btIpFilterAutoUpdate() || !hasList());
}
qint64 BtIpFilterUpdater::intervalSecs() const { return qint64(thePrefs.btIpFilterUpdateDays()) * 24 * 3600; }
qint64 BtIpFilterUpdater::lastUpdate() const { return hasList() ? thePrefs.btIpFilterLastUpdate() : 0; }
void BtIpFilterUpdater::setLastUpdate(qint64 secs) { thePrefs.setBtIpFilterLastUpdate(secs); }

} // namespace eMule
