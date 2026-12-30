#include "pch.h"
/// @file ActionSidebar.cpp
/// @brief Vertical action bar of the download windows — see ActionSidebar.h.

#include "controls/ActionSidebar.h"

#include "app/SkinIcons.h"
#include "app/UiState.h"
#include "dialogs/FindInListDialog.h"
#include "prefs/Preferences.h"

#include <QAbstractItemView>
#include <QLatin1String>
#include <QMenu>

namespace eMule {

namespace {

QList<ActionSidebar*>& allSidebars()
{
    static QList<ActionSidebar*> bars;
    return bars;
}

} // namespace

ActionSidebar::ActionSidebar(const QString& window, QWidget* parent)
    : QToolBar(parent)
    , m_window(window)
{
    setOrientation(Qt::Vertical);
    setIconSize(QSize(16, 16));
    setToolButtonStyle(Qt::ToolButtonIconOnly);
    setMovable(false);
    setFixedWidth(24);
    // no frame: MFC's narrow strip
    setStyleSheet(QStringLiteral(
        "QToolBar { border: none; spacing: 1px; padding: 1px; }"
        "QToolButton { padding: 2px; }"));

    setContextMenuPolicy(Qt::CustomContextMenu);
    connect(this, &QWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        QMenu menu(this);
        menu.addAction(tr("Close Toolbar"), this, [this] { setClosed(true); });
        menu.exec(mapToGlobal(pos));
    });

    allSidebars().append(this);
    applyVisible();
}

ActionSidebar::~ActionSidebar()
{
    allSidebars().removeOne(this);
}

QIcon ActionSidebar::icon(const char* resource)
{
    return skinIcon(QStringLiteral(":/icons/") + QLatin1String(resource));
}

void ActionSidebar::addFind(QAbstractItemView* view)
{
    addSeparator();
    add("Search.ico", tr("Find"), view, [view] { showFindInListDialog(view->window(), view); });
}

QAction* ActionSidebar::addConnect(const QString& text)
{
    m_connectSeparator = addSeparator();
    m_connectAction = add("ConnectDo.ico", text);
    applyExtControls();
    return m_connectAction;
}

void ActionSidebar::setConnectState(ConnectState state, const QString& text)
{
    if (!m_connectAction)
        return;
    m_connectAction->setText(text);
    if (std::exchange(m_connectState, state) == state)
        return;
    m_connectAction->setIcon(icon(state == ConnectState::Disconnect ? "ConnectDrop.ico"
                                  : state == ConnectState::Cancel   ? "ConnectStop.ico"
                                                                    : "ConnectDo.ico"));
}

void ActionSidebar::applyExtControls()
{
    if (!m_connectAction)
        return;
    m_connectSeparator->setVisible(thePrefs.showExtControls());
    m_connectAction->setVisible(thePrefs.showExtControls());
}

void ActionSidebar::setListShown(bool shown)
{
    m_listShown = shown;
    applyVisible();
}

bool ActionSidebar::isClosed() const
{
    return theUiState.sidebarClosed(m_window);
}

void ActionSidebar::setClosed(bool closed)
{
    theUiState.setSidebarClosed(m_window, closed);
    for (ActionSidebar* bar : std::as_const(allSidebars()))
        if (bar->m_window == m_window)
            bar->applyVisible();
}

void ActionSidebar::addShowAction(QMenu* menu)
{
    if (!isClosed())
        return;
    menu->addSeparator();
    menu->addAction(showText(), this, [this] { setClosed(false); });
}

QString ActionSidebar::showText()
{
    return tr("Show Toolbar");
}

// -- private --------------------------------------------------------------

void ActionSidebar::followMenuIcons(QAction* action)
{
    // only the off case: true would override the platform's own default
    if (!thePrefs.useOriginalIcons())
        action->setIconVisibleInMenu(false);
}

void ActionSidebar::applyVisible()
{
    setVisible(m_listShown && !isClosed());
}

} // namespace eMule
