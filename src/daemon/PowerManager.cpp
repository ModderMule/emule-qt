/// @file PowerManager.cpp
/// @brief Prevent system idle sleep while the daemon has work — implementation.

#include "PowerManager.h"

#include "prefs/Preferences.h"
#include "utils/Log.h"

#ifdef Q_OS_MACOS
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#elif defined(Q_OS_WIN)
#include <windows.h>
#elif defined(Q_OS_LINUX)
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusReply>
#include <QDBusUnixFileDescriptor>
#include <fcntl.h>
#include <unistd.h>

#include <array>
#endif

#include <chrono>

namespace eMule {

using namespace std::chrono_literals;

#ifdef Q_OS_LINUX
namespace {

/// on the main thread: a hung service must not hold it for D-Bus' 25 s
constexpr int kDBusTimeoutMs = 3000;

struct SessionInhibitor {
    const char* service;
    const char* path;
    const char* interface;
    const char* release;
    bool gnome;      ///< Inhibit(app, xid, reason, flags), else Inhibit(app, reason)
    bool fallback;   ///< only when nothing else holds: keeps the screen on too
};

constexpr std::array kSessionInhibitors{
    // GNOME, Cinnamon, MATE
    SessionInhibitor{"org.gnome.SessionManager", "/org/gnome/SessionManager",
                     "org.gnome.SessionManager", "Uninhibit", true, false},
    // KDE, Xfce
    SessionInhibitor{"org.freedesktop.PowerManagement", "/org/freedesktop/PowerManagement/Inhibit",
                     "org.freedesktop.PowerManagement.Inhibit", "UnInhibit", false, false},
    SessionInhibitor{"org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
                     "org.freedesktop.ScreenSaver", "UnInhibit", false, true},
};

/// GSM_INHIBITOR_FLAG_SUSPEND
constexpr uint32_t kGnomeInhibitSuspend = 4;

QDBusMessage sessionCall(const SessionInhibitor& i, const char* method)
{
    return QDBusMessage::createMethodCall(QLatin1StringView(i.service), QLatin1StringView(i.path),
                                          QLatin1StringView(i.interface), QLatin1StringView(method));
}

} // namespace
#endif

PowerManager::PowerManager(std::function<bool()> isActive, QObject* parent)
    : QObject(parent)
    , m_isActive(std::move(isActive))
{
    // MFC: every 60 s from CUploadQueue::UploadTimer
    m_timer.setInterval(60s);
    connect(&m_timer, &QTimer::timeout, this, &PowerManager::evaluate);
}

PowerManager::~PowerManager()
{
    hold(false);
}

void PowerManager::start()
{
    evaluate();
    m_timer.start();
}

void PowerManager::evaluate()
{
    if (!thePrefs.preventStandby()) {
        m_idleChecks = 0;
        hold(false);
        return;
    }
    // Not MFC: released only after kReleaseAfterChecks idle checks in a row, else a
    // download pausing between two sources flips it every few minutes (report 74)
    if (m_isActive && m_isActive()) {
        m_idleChecks = 0;
        hold(true);
    } else if (++m_idleChecks >= kReleaseAfterChecks) {
        hold(false);
    }
}

void PowerManager::hold(bool prevent)
{
    if (prevent == m_active)
        return;

    bool ok = true;
#ifdef Q_OS_MACOS
    if (prevent) {
        IOPMAssertionID id = 0;
        ok = IOPMAssertionCreateWithName(kIOPMAssertionTypeNoIdleSleep,
                                         kIOPMAssertionLevelOn,
                                         CFSTR("eMule Qt: connected or transferring"),
                                         &id) == kIOReturnSuccess;
        if (ok)
            m_assertionId = id;
    } else {
        IOPMAssertionRelease(m_assertionId);
        m_assertionId = 0;
    }
#elif defined(Q_OS_WIN)
    // per-thread state; always called from the main thread
    if (prevent)
        ok = SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED) != 0;
    else
        SetThreadExecutionState(ES_CONTINUOUS);
#elif defined(Q_OS_LINUX)
    if (prevent)
        ok = takeInhibitors();
    else
        releaseInhibitors();
#endif

    if (!ok) {
        if (!m_failureLogged) {
            logWarning(QStringLiteral("Could not prevent standby mode on this system"));
            m_failureLogged = true;
        }
        return;
    }
    m_active = prevent;
    if (prevent)
        logInfo(QStringLiteral("Standby prevented: connected or transferring"));
    else if (m_idleChecks >= kReleaseAfterChecks)
        logInfo(QStringLiteral("Standby allowed again: idle for %1 min").arg(kReleaseAfterChecks));
    else
        logInfo(QStringLiteral("Standby allowed again"));
}

#ifdef Q_OS_LINUX
bool PowerManager::takeInhibitors()
{
    const QString app = QStringLiteral("eMule Qt");
    const QString reason = QStringLiteral("Connected or transferring");

    // a service or ssh daemon has no login session: polkit refuses "sleep", "idle" is free
    for (const auto& what : {QStringLiteral("idle:sleep"), QStringLiteral("idle")}) {
        QDBusMessage call = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
            QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("Inhibit"));
        call << what << app << reason << QStringLiteral("block");
        const QDBusReply<QDBusUnixFileDescriptor> reply =
            QDBusConnection::systemBus().call(call, QDBus::Block, kDBusTimeoutMs);
        if (reply.isValid() && reply.value().isValid()) {
            // reply's copy closes with it; a child process must not inherit the hold
            m_inhibitFd = ::fcntl(reply.value().fileDescriptor(), F_DUPFD_CLOEXEC, 0);
            break;
        }
        if (reply.error().type() != QDBusError::AccessDenied
            && reply.error().name() != QStringLiteral("org.freedesktop.DBus.Error.InteractiveAuthorizationRequired"))
            break;
    }

    QDBusConnection session = QDBusConnection::sessionBus();
    if (session.isConnected()) {
        for (std::size_t n = 0; n < kSessionInhibitors.size(); ++n) {
            const SessionInhibitor& i = kSessionInhibitors[n];
            if (i.fallback && (m_inhibitFd >= 0 || !m_sessionCookies.empty()))
                continue;
            if (!session.interface()->isServiceRegistered(QLatin1StringView(i.service)).value())
                continue;
            QDBusMessage call = sessionCall(i, "Inhibit");
            if (i.gnome)
                call << app << uint32_t(0) << reason << kGnomeInhibitSuspend;
            else
                call << app << reason;
            const QDBusReply<uint32_t> cookie = session.call(call, QDBus::Block, kDBusTimeoutMs);
            if (cookie.isValid())
                m_sessionCookies.emplace_back(n, cookie.value());
        }
    }
    return m_inhibitFd >= 0 || !m_sessionCookies.empty();
}

void PowerManager::releaseInhibitors()
{
    if (m_inhibitFd >= 0) {
        ::close(m_inhibitFd);
        m_inhibitFd = -1;
    }
    for (const auto& [n, cookie] : m_sessionCookies) {
        const SessionInhibitor& i = kSessionInhibitors[n];
        QDBusMessage call = sessionCall(i, i.release);
        call << cookie;
        QDBusConnection::sessionBus().call(call, QDBus::Block, kDBusTimeoutMs);
    }
    m_sessionCookies.clear();
}
#endif

} // namespace eMule
