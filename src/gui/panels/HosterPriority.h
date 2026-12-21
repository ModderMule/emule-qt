#pragma once

/// @file HosterPriority.h
/// @brief JD's Priority (-3..3) in the Hoster and Link Grabber lists: words, icons, the
///        column cell and the context submenu.

#include "utils/MenuUtils.h"

#include <QAction>
#include <QActionGroup>
#include <QCoreApplication>
#include <QMenu>
#include <QSet>
#include <QTreeWidgetItem>

namespace eMule::gui {

/// Ed3kHosterJoin::kMinPriority..kMaxPriority
inline constexpr int kMinHosterPriority = -3;
inline constexpr int kMaxHosterPriority = 3;

[[nodiscard]] inline QString hosterPriorityText(int prio)
{
    // the Hoster tab's words, one translation for both lists
    switch (prio) {
    case 3: return QCoreApplication::translate("eMule::HosterPanel", "Highest");
    case 2: return QCoreApplication::translate("eMule::HosterPanel", "Higher");
    case 1: return QCoreApplication::translate("eMule::HosterPanel", "High");
    case -1: return QCoreApplication::translate("eMule::HosterPanel", "Low");
    case -2: return QCoreApplication::translate("eMule::HosterPanel", "Lower");
    case -3: return QCoreApplication::translate("eMule::HosterPanel", "Lowest");
    default: return QCoreApplication::translate("eMule::HosterPanel", "Default");
    }
}

[[nodiscard]] inline QIcon hosterPriorityIcon(int prio)
{
    return menuIcon(prio > 0 ? "PriorityHigh.ico" : prio < 0 ? "PriorityLow.ico" : "PriorityNormal.ico");
}

[[nodiscard]] inline QString hosterPriorityFollowsTip(int packagePriority)
{
    return QCoreApplication::translate("eMule::HosterPanel", "Follows its package: %1")
        .arg(hosterPriorityText(packagePriority));
}

/// The Priority cell in @p column: text and icon of @p own, nothing at Default; sorted by @p effective.
inline void setHosterPriorityCell(QTreeWidgetItem* row, int column, int own, int effective, const QString& tip = {})
{
    row->setText(column, own != 0 ? hosterPriorityText(own) : QString());
    row->setIcon(column, own != 0 ? hosterPriorityIcon(own) : QIcon());
    row->setData(column, Qt::UserRole, effective);
    row->setToolTip(column, tip);
}

/// A "Priority" submenu of @p menu, Highest first; the entry of @p now is checked when the
/// selection has that one value. The actions carry their priority as data; the group to tell them.
inline QActionGroup* addHosterPriorityMenu(QMenu& menu, const QSet<int>& now, bool enabled)
{
    QMenu* sub = menu.addMenu(menuIcon("FilePriority.ico"), QCoreApplication::translate("eMule::HosterPanel", "Priority"));
    sub->setEnabled(enabled);
    auto* group = new QActionGroup(sub);
    for (int p = kMaxHosterPriority; p >= kMinHosterPriority; --p) {
        QAction* a = sub->addAction(hosterPriorityIcon(p), hosterPriorityText(p));
        a->setData(p);
        a->setCheckable(true);
        a->setChecked(now.size() == 1 && now.contains(p));
        group->addAction(a);
    }
    return group;
}

} // namespace eMule::gui
