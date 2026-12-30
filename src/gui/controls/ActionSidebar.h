#pragma once

/// @file ActionSidebar.h
/// @brief Narrow vertical icon bar left of a download list (MFC CToolbarWnd), shared by the
/// Transfers, Torrents, Usenet and Hoster windows.
///
/// Right-click › Close Toolbar hides it, the list's context menu brings it back
/// (addShowAction). Kept per window (UiState); bars of one window follow each other.

#include <QAction>
#include <QIcon>
#include <QString>
#include <QToolBar>

#include <utility>

class QAbstractItemView;
class QMenu;

namespace eMule {

class ActionSidebar : public QToolBar {
    Q_OBJECT

public:
    /// @p window: the UiState key ("transfers", "torrents", "usenet", "hoster").
    explicit ActionSidebar(const QString& window, QWidget* parent);
    ~ActionSidebar() override;

    /// The icon is there with the menu icons turned off too: a button has nothing else to show.
    [[nodiscard]] static QIcon icon(const char* resource);

    /// addAction() with @p iconResource ("Pause.ico"); in menus the icon follows menuIcon().
    template <typename... Args>
    QAction* add(const char* iconResource, const QString& text, Args&&... args)
    {
        QAction* action = addAction(icon(iconResource), text, std::forward<Args>(args)...);
        followMenuIcons(action);
        return action;
    }

    /// The last entry of each bar, but for addConnect().
    void addFind(QAbstractItemView* view);

    /// The toolbar's Connect button for this window's networks, below Find. "Show more
    /// controls" only: applyExtControls().
    enum class ConnectState { Connect, Cancel, Disconnect };
    QAction* addConnect(const QString& text);
    void setConnectState(ConnectState state, const QString& text);
    void applyExtControls();

    /// The list it acts on is on screen: false hides it whatever the user chose.
    void setListShown(bool shown);

    [[nodiscard]] bool isClosed() const;
    /// Closes or shows every bar of this window.
    void setClosed(bool closed);
    /// "Show Toolbar", only while closed.
    void addShowAction(QMenu* menu);
    [[nodiscard]] static QString showText();

private:
    static void followMenuIcons(QAction* action);
    void applyVisible();

    QString m_window;
    QAction* m_connectSeparator = nullptr;
    QAction* m_connectAction = nullptr;
    ConnectState m_connectState = ConnectState::Connect;
    bool m_listShown = true;
};

} // namespace eMule
