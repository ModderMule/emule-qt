/// @file PanelPoller.cpp
/// @brief Visibility-gated panel refresh driver — implementation.

#include "PanelPoller.h"

#include <QEvent>
#include <QTimer>
#include <QWidget>

#include <algorithm>

namespace eMule {

namespace {

/// Matches IpcClient::LocalPollingMs. Panels override it from
/// IpcClient::pollingInterval() once they have a connection, which is slower for a
/// remote daemon.
constexpr int kDefaultIntervalMs = 500;

/// Longest a nudge waits behind another one.
constexpr int kMaxNudgeGapMs = 1000;

} // namespace

PanelPoller::PanelPoller(QWidget* panel, std::function<void()> refresh)
    : QObject(panel)
    , m_panel(panel)
    , m_refresh(std::move(refresh))
    , m_timer(new QTimer(this))
    , m_nudgeTimer(new QTimer(this))
{
    m_nudgeTimer->setSingleShot(true);
    connect(m_nudgeTimer, &QTimer::timeout, this, [this] {
        m_lastNudged.start();
        refreshNow();
    });
    m_timer->setInterval(kDefaultIntervalMs);
    connect(m_timer, &QTimer::timeout, this, [this] {
        if (m_refresh)
            m_refresh();
    });

    if (m_panel) {
        m_panel->installEventFilter(this);
        watchWindow();
    }
}

PanelPoller::~PanelPoller()
{
    if (m_onScreen && m_onScreenHook)
        m_onScreenHook(false);
}

void PanelPoller::setInterval(int ms)
{
    if (ms <= 0 || ms == m_timer->interval())
        return;

    m_timer->setInterval(ms);
    // QTimer::setInterval on a running timer restarts it, which is what we want:
    // a panel changing its period should not first serve out the old one.
}

int PanelPoller::interval() const
{
    return m_timer->interval();
}

void PanelPoller::setEnabled(bool on)
{
    if (m_enabled == on)
        return;

    m_enabled = on;
    applyState();

    // Coming online should show data now, not one period from now.
    if (m_enabled)
        refreshNow();
}

bool PanelPoller::isPolling() const
{
    return m_timer->isActive();
}

void PanelPoller::nudge()
{
    // Hidden panels ignore pushes outright: nothing is on screen to update, and the
    // refresh on show fetches the current state anyway.
    if (!isPolling() || m_nudgeTimer->isActive())
        return;

    // was: a refetch per push, beside the poll: a busy core pushed faster than the period
    int wait = 0;
    if (m_lastNudged.isValid()) {
        const int gap = std::min(2 * m_timer->interval(), kMaxNudgeGapMs);
        wait = static_cast<int>(std::max<qint64>(0, gap - m_lastNudged.elapsed()));
        if (wait > 0 && m_timer->remainingTime() <= wait)
            return;   // the poll is there first
    }
    m_nudgeTimer->start(wait);
}

void PanelPoller::refreshNow()
{
    if (!m_enabled || !panelShown() || !m_refresh)
        return;

    // Restart the period from here so this refresh replaces the next scheduled one
    // rather than adding to it.
    m_timer->start();
    m_refresh();
}

void PanelPoller::setOnScreenHook(std::function<void(bool)> hook)
{
    if (m_onScreen && m_onScreenHook)
        m_onScreenHook(false);
    m_onScreen = false;
    m_onScreenHook = std::move(hook);
    applyOnScreen();
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

bool PanelPoller::eventFilter(QObject* watched, QEvent* event)
{
    // Only the panel's own visibility matters. Qt delivers Show/Hide to a
    // QStackedWidget page as the current index changes, and propagates them down
    // when the main window is hidden to the tray, so this covers both.
    if (watched == m_panel) {
        if (event->type() == QEvent::Show) {
            watchWindow();
            applyState();
            // Arriving at a tab must show current data, not whatever was on screen
            // when it was last hidden.
            refreshNow();
        } else if (event->type() == QEvent::Hide) {
            applyState();
        }
    }
    // a minimized window's pages stay "visible"
    if (watched == m_window && event->type() == QEvent::WindowStateChange) {
        const bool was = m_shown;
        applyState();
        if (m_shown && !was)
            refreshNow();
    }
    return QObject::eventFilter(watched, event);
}

bool PanelPoller::panelShown() const
{
    return m_panel && m_panel->isVisible() && !m_panel->window()->isMinimized();
}

void PanelPoller::watchWindow()
{
    QWidget* window = m_panel->window();
    if (window == m_window)
        return;
    if (m_window && m_window != m_panel)
        m_window->removeEventFilter(this);
    m_window = window;
    if (m_window != m_panel)
        m_window->installEventFilter(this);
}

void PanelPoller::applyState()
{
    m_shown = panelShown();
    // First, so on show the core sends the rows again before the refetch goes out
    applyOnScreen();

    const bool shouldPoll = m_enabled && m_shown;
    if (shouldPoll) {
        if (!m_timer->isActive())
            m_timer->start();
    } else {
        m_timer->stop();
        m_nudgeTimer->stop();
    }
}

void PanelPoller::applyOnScreen()
{
    // Visibility only, not m_enabled: a dropped link keeps the hold, and the
    // handshake resends it
    const bool onScreen = m_onScreenHook && panelShown();
    if (onScreen == m_onScreen)
        return;
    m_onScreen = onScreen;
    m_onScreenHook(onScreen);
}

} // namespace eMule
