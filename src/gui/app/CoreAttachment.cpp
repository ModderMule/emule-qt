#include "app/CoreAttachment.h"

#include "app/AppConfig.h"
#include "net/OwnAddress.h"
#include "prefs/Preferences.h"
#include "utils/Log.h"

#include <QFileInfo>
#include <QHash>
#include <QHostAddress>
#include <QPainter>
#include <QPixmap>

#include <algorithm>

namespace eMule {

namespace {
QHash<QString, bool> g_loggedVerdict;   ///< name -> remote, as last logged
} // namespace

CoreAttachment& CoreAttachment::instance()
{
    static CoreAttachment link;
    return link;
}

bool CoreAttachment::isRemoteAddress(const QString& host)
{
    const QString h = host.trimmed();
    if (h.isEmpty() || h == u'*')
        return false;
    if (const QHostAddress addr(h); !addr.isNull())
        return !OwnAddress::isOwn(addr);

    // This machine by name: no DNS round trip
    const QString name = OwnAddress::normalizedName(h);
    if (OwnAddress::isLocalhostName(name) || OwnAddress::isSelfName(name))
        return false;

    const auto addrs = OwnAddress::resolve(name);   // cached
    bool remote = true;
    if (!addrs)
        logWarning(QStringLiteral("Core host %1 did not resolve within %2 ms, taken as remote")
                       .arg(h).arg(OwnAddress::kLookupTimeoutMs));
    else if (!addrs->isEmpty())
        remote = !std::ranges::all_of(*addrs, &OwnAddress::isOwn);
    if (const auto it = g_loggedVerdict.constFind(name);
        addrs && (it == g_loggedVerdict.cend() || *it != remote)) {
        g_loggedVerdict.insert(name, remote);
        if (addrs->isEmpty())
            logWarning(QStringLiteral("Core host %1 does not resolve, taken as remote").arg(h));
        else
            logInfo(QStringLiteral("Core host %1 is %2").arg(h, remote ? u"remote" : u"local"));
    }
    return remote;
}

QString CoreAttachment::dialHost(const QString& host)
{
    if (isRemoteAddress(host))
        return host.trimmed();
    return Preferences::ipcDialHostOf(host);
}

void CoreAttachment::forgetRemoteInPrefs(const QString& prefsPath, const QString& host, uint16_t port)
{
    Preferences file;   // fresh: thePrefs may hold the remote core's settings
    if (prefsPath.isEmpty() || !file.load(prefsPath) || !isRemoteAddress(file.ipcListenAddress()))
        return;
    file.setIpcListenAddress(host.isEmpty() ? QStringLiteral("127.0.0.1") : host);
    file.setIpcPort(port);
    file.save();
}

void CoreAttachment::saveGuiOwnPrefs()
{
    const QString path = thePrefs.filePath();
    if (path.isEmpty() || AppConfig::coreRunningFor(QFileInfo(path).absolutePath()))
        return;
    Preferences file;   // fresh: thePrefs holds the remote core's settings
    if (!file.load(path))
        return;
    bool changed = false;
    const auto take = [&](auto get, auto set) {
        const auto value = (thePrefs.*get)();
        if ((file.*get)() == value)
            return;
        (file.*set)(value);
        changed = true;
    };
    take(&Preferences::promptOnExit, &Preferences::setPromptOnExit);
    take(&Preferences::startMinimized, &Preferences::setStartMinimized);
    take(&Preferences::showSplashScreen, &Preferences::setShowSplashScreen);
    take(&Preferences::bringToFrontOnLinkClick, &Preferences::setBringToFrontOnLinkClick);
    take(&Preferences::startWithOS, &Preferences::setStartWithOS);
    take(&Preferences::showTrayIcon, &Preferences::setShowTrayIcon);
    take(&Preferences::minimizeToTray, &Preferences::setMinimizeToTray);
    take(&Preferences::closeToTray, &Preferences::setCloseToTray);
    take(&Preferences::useOriginalIcons, &Preferences::setUseOriginalIcons);
    take(&Preferences::logFont, &Preferences::setLogFont);
    take(&Preferences::watchClipboard4ED2KLinks, &Preferences::setWatchClipboard4ED2KLinks);
    take(&Preferences::videoPlayerCommand, &Preferences::setVideoPlayerCommand);
    take(&Preferences::videoPlayerArgs, &Preferences::setVideoPlayerArgs);
    take(&Preferences::notifySoundType, &Preferences::setNotifySoundType);
    take(&Preferences::notifySoundFile, &Preferences::setNotifySoundFile);
    if (changed)
        file.save();
}

void CoreAttachment::setTarget(const QString& host, uint16_t port, bool remote)
{
    const QString h = host.isEmpty() ? QStringLiteral("127.0.0.1") : host;
    if (h == m_host && port == m_port && remote == m_remote)
        return;
    m_host = h;
    m_port = port;
    m_remote = remote;
    emit changed();
}

void CoreAttachment::noteLaunched()
{
    if (m_launched)
        return;
    m_launched = true;
    emit changed();
}

void CoreAttachment::setStopsOnExit(bool stop)
{
    if (!canToggle())
        return;
    if (stop == !m_userDetached)
        return;
    m_userDetached = !stop;
    emit changed();
}

QString CoreAttachment::address() const
{
    if (m_host.isEmpty())
        return {};
    const bool v6 = QHostAddress(m_host).protocol() == QAbstractSocket::IPv6Protocol;
    return (v6 ? u'[' + m_host + u']' : m_host) + u':' + QString::number(m_port);
}

QString CoreAttachment::locationText() const
{
    if (m_remote)
        return tr("Remote core at %1").arg(address());
    return m_launched ? tr("Local core at %1, started by this GUI").arg(address())
                      : tr("Local core at %1").arg(address());
}

QString CoreAttachment::exitText() const
{
    return stopsOnExit() ? tr("Attached: stops when the GUI closes")
                         : tr("Detached: keeps running when the GUI closes");
}

QString CoreAttachment::toolTip() const
{
    QString tip = locationText() + u'\n' + exitText();
    if (canToggle())
        tip += u'\n' + (stopsOnExit() ? tr("Double-click to detach") : tr("Double-click to attach"));
    return tip;
}

QIcon CoreAttachment::icon(const QColor& color) const
{
    QIcon result;
    for (const int size : {16, 32}) {
        QPixmap pm(size, size);
        pm.fill(Qt::transparent);
        QPainter p(&pm);
        p.setRenderHint(QPainter::Antialiasing);
        p.scale(size / 16.0, size / 16.0);
        p.translate(8, 8);
        p.rotate(-45);
        p.setPen(QPen(color, 1.6));
        p.setBrush(Qt::NoBrush);
        // Two chain links; apart with a gap when detached
        const qreal shift = stopsOnExit() ? 2.4 : 4.2;
        p.drawRoundedRect(QRectF(-shift - 3.5, -2.2, 7, 4.4), 2.2, 2.2);
        p.drawRoundedRect(QRectF(shift - 3.5, -2.2, 7, 4.4), 2.2, 2.2);
        if (!stopsOnExit()) {
            p.setPen(QPen(color, 1.0));
            p.drawLine(QPointF(-0.6, -5.0), QPointF(-0.6, -3.4));
            p.drawLine(QPointF(0.6, 3.4), QPointF(0.6, 5.0));
        }
        result.addPixmap(pm);
    }
    return result;
}

} // namespace eMule
