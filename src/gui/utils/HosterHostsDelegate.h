#pragma once

/// @file HosterHostsDelegate.h
/// @brief A Hoster column: each host's favicon, server flag and name (Downloads, Link Grabber, Uploads).

#include "utils/CountryFlags.h"

#include <QHash>
#include <QIcon>
#include <QPointer>
#include <QString>

#include <functional>

class QAbstractItemView;

namespace eMule {

class IpcClient;

class HosterHostsDelegate : public FlagDecorationDelegate {
public:
    using IconOf = std::function<QIcon(const QString&)>;

    /// @p hostsRole: QStringList of hosts drawn when it holds @p minHosts or more (fewer: plain item).
    /// @p labelsRole: optional QStringList shown per host instead of its name (-1: the host).
    HosterHostsDelegate(QAbstractItemView* view, IconOf iconOf, int hostsRole, int labelsRole = -1, int minHosts = 2);

    /// Icons are composed again (one arrived, flags toggled).
    void clearIcons() { m_icons.clear(); }
    /// Repaints when @p ipc's HosterIcons gets a favicon; composed again on a new connection
    /// (the cache's reset: the new core is asked). Flag setting changes repaint always.
    void follow(IpcClient* ipc);

    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override;

private:
    [[nodiscard]] QIcon iconOf(const QString& host) const;
    void repaint();

    QPointer<QAbstractItemView> m_view;
    IconOf m_iconOf;
    int m_hostsRole;
    int m_labelsRole;
    int m_minHosts;
    QPointer<IpcClient> m_followed;
    mutable QHash<QString, QIcon> m_icons;
};

} // namespace eMule
