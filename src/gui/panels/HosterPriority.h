#pragma once

/// @file HosterPriority.h
/// @brief JD's Priority (-3..3) in the Hoster and Link Grabber lists: words, icons, the
///        column cell and the context submenu; the submenu "Find links on ed3k" of both.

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

/// "Find links on ed3k" of the selection (1 on, -1 off, 0 follows): their own values, and what
/// those at 0 follow: the package's choice (@c packages) or the switch.
struct HosterFindNow {
    QSet<int> own;
    QSet<int> packages;   ///< packageFind of the selected links; packages themselves: 0
    void add(int find, int packageFind)
    {
        own << find;
        packages << packageFind;
    }
};

/// A "Find links on ed3k" submenu of @p menu: what 0 follows (Global, its package; Default when
/// those differ) / On / Off; @p globalOn: the switch. The actions carry the value as data; the group to tell them.
inline QActionGroup* addHosterFindMenu(QMenu& menu, const HosterFindNow& now, bool globalOn, bool enabled)
{
    const auto word = [](bool on) {
        return on ? QCoreApplication::translate("eMule::HosterPanel", "On") : QCoreApplication::translate("eMule::HosterPanel", "Off");
    };
    QMenu* sub = menu.addMenu(menuIcon("Ed3k.ico"), QCoreApplication::translate("eMule::HosterPanel", "Find links on ed3k"));
    sub->setObjectName(QStringLiteral("hosterFindMenu"));
    sub->setEnabled(enabled);
    auto* group = new QActionGroup(sub);
    const int pkg = now.packages.size() == 1 ? *now.packages.cbegin() : 0;
    // packages that differ: no one value to name
    const QString follows = now.packages.size() > 1 ? QCoreApplication::translate("eMule::HosterPanel", "Default")
                          : pkg != 0 ? QCoreApplication::translate("eMule::HosterPanel", "As its package (%1)").arg(word(pkg > 0))
                                     : QCoreApplication::translate("eMule::HosterPanel", "Global (%1)").arg(word(globalOn));
    for (const auto& [value, text] : {std::pair{0, follows}, std::pair{1, word(true)}, std::pair{-1, word(false)}}) {
        QAction* a = sub->addAction(text);
        a->setData(value);
        a->setCheckable(true);
        a->setChecked(now.own.size() == 1 && now.own.contains(value));
        group->addAction(a);
    }
    return group;
}

} // namespace eMule::gui
