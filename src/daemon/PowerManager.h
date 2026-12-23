#pragma once

/// @file PowerManager.h
/// @brief Prevent system idle sleep while the daemon has work — MFC PreventStandby.
///
/// MFC: CemuleApp::ResetStandByIdleTimer() (Emule.cpp), re-checked every 60 s from
/// the upload queue timer. The hold is taken only while thePrefs.preventStandby()
/// and the activity predicate (connected / transferring) are both true.
///
/// macOS:   IOPMAssertionCreateWithName(NoIdleSleep) / IOPMAssertionRelease.
/// Windows: SetThreadExecutionState(ES_SYSTEM_REQUIRED | ES_CONTINUOUS).
/// Linux:   logind Inhibit("idle:sleep", "block") on the system bus; the hold is the
///          returned fd. "idle" alone without a login session (polkit). Plus the desktop's
///          own inhibitor (GNOME session, org.freedesktop.PowerManagement): its idle suspend
///          passes a lock of the same user before systemd 257. Falls back to
///          org.freedesktop.ScreenSaver.Inhibit.
/// None of these need admin/root.

#include <QObject>
#include <QTimer>

#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

namespace eMule {

class PowerManager : public QObject {
    Q_OBJECT

public:
    /// @p isActive: true while sleep should be held off (connected or transferring).
    explicit PowerManager(std::function<bool()> isActive, QObject* parent = nullptr);
    ~PowerManager() override;

    PowerManager(const PowerManager&) = delete;
    PowerManager& operator=(const PowerManager&) = delete;

    /// Evaluate now, then every 60 s.
    void start();

    /// Re-check pref + activity and take or release the hold. Call on pref change.
    void evaluate();

    /// True while idle-sleep prevention is held.
    [[nodiscard]] bool isPreventingStandby() const { return m_active; }

    /// Idle checks (1 min each) in a row before standby is allowed again
    static constexpr int kReleaseAfterChecks = 5;

private:
    /// Platform hold/release. Idempotent.
    void hold(bool prevent);
#ifdef Q_OS_LINUX
    /// Any inhibitor taken: logind, desktop session, else screen saver.
    bool takeInhibitors();
    void releaseInhibitors();
#endif

    std::function<bool()> m_isActive;
    QTimer m_timer;
    bool m_active = false;
    bool m_failureLogged = false;
    int m_idleChecks = 0;
#ifdef Q_OS_MACOS
    uint32_t m_assertionId = 0;
#elif defined(Q_OS_LINUX)
    int m_inhibitFd = -1;          ///< logind inhibitor fd; closing it releases
    /// session bus inhibitors held: (index into kSessionInhibitors, cookie)
    std::vector<std::pair<std::size_t, uint32_t>> m_sessionCookies;
#endif
};

} // namespace eMule
