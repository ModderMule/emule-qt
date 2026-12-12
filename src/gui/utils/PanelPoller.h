#pragma once

/// @file PanelPoller.h
/// @brief Periodic refetch driver for a panel, gated on whether the panel is visible.
///
/// Every list panel in this GUI refreshes by refetching its whole list over IPC on a
/// timer. Two things were wrong with doing that by hand in each panel:
///
///   - MainWindow keeps the panels in a QStackedWidget, so a panel on an inactive tab
///     is genuinely hidden — but nothing checked, so all of them kept polling. Sitting
///     on the Search tab still shipped the download, upload, client, shared-file and
///     Kad lists twice a second, forever.
///   - Panels that also refetched on a push event opened a second, unbounded refresh
///     path for data the poll was going to fetch anyway.
///
/// This class is the one place both are handled. KadPanel already did the equivalent
/// for its lookup history ("only fetch when the Search Details tab is visible"); this
/// applies the same idea to the panels themselves.

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>

#include <functional>

class QTimer;
class QWidget;

namespace eMule {

/// Drives a panel's periodic refetch. Polls only while the panel is on screen, and
/// lets a push event pull the next poll forward instead of opening a second path.
class PanelPoller : public QObject {
    Q_OBJECT

public:
    /// @param panel    the widget whose visibility gates the polling. Also the parent.
    /// @param refresh  the panel's existing refresh routine.
    PanelPoller(QWidget* panel, std::function<void()> refresh);
    ~PanelPoller() override;

    /// Polling period in milliseconds. Takes effect on the next tick.
    void setInterval(int ms);
    [[nodiscard]] int interval() const;

    /// Enable or disable polling entirely — panels call this as the IPC connection
    /// comes and goes. Enabling refreshes immediately if the panel is visible.
    void setEnabled(bool on);
    [[nodiscard]] bool isEnabled() const { return m_enabled; }

    /// True when the timer is actually running, i.e. enabled *and* visible.
    [[nodiscard]] bool isPolling() const;

    /// A push event arrived: bring the next refresh forward to now, and restart the
    /// period from here so the push and the poll never both fire for one change.
    /// Collapses to a single refresh per event-loop iteration, and is a no-op while
    /// hidden — the refresh on show covers whatever was missed. One event shows at once;
    /// under a stream of them the extra refreshes get rarer (1 s, 2 s, 4 s, ...) until the
    /// poll carries all of it (a slower poll than 10 s: one each 10 s).
    void nudge();

    /// Refresh now (if visible and enabled) and restart the period.
    void refreshNow();

    /// Called with true when the panel comes on screen, false when it leaves (or the
    /// poller goes). Panels pass IpcClient::pushGroupHold() so the core skips their
    /// row-update pushes while they are hidden.
    void setOnScreenHook(std::function<void(bool)> hook);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    /// Panel visible in a window that is not minimized.
    [[nodiscard]] bool panelShown() const;
    /// Follows the panel's window, which may change (a detached pane).
    void watchWindow();
    void applyState();
    void applyOnScreen();

    QWidget* m_panel = nullptr;
    std::function<void()> m_refresh;
    QTimer* m_timer = nullptr;
    QTimer* m_nudgeTimer = nullptr;
    QElapsedTimer m_lastNudged;   ///< last refresh a nudge made, or a poll that took its place
    QElapsedTimer m_lastAsked;    ///< last nudge() that counted
    int m_nudgeGap = 0;           ///< ms from m_lastNudged to the next one, 0: at once
    bool m_pollServesNudge = false;   ///< a push waits for the next poll
    QPointer<QWidget> m_window;
    bool m_enabled = false;
    std::function<void(bool)> m_onScreenHook;
    bool m_onScreen = false;   ///< last state told to the hook
    bool m_shown = false;      ///< panelShown() at the last applyState()
};

} // namespace eMule
