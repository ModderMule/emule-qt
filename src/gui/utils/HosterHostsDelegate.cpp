/// @file HosterHostsDelegate.cpp
/// @brief A Hoster column with favicons — implementation.

#include "pch.h"
#include "utils/HosterHostsDelegate.h"

#include "app/IpcClient.h"
#include "utils/HosterIcons.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QPainter>

#include <algorithm>

namespace eMule {

HosterHostsDelegate::HosterHostsDelegate(QAbstractItemView* view, IconOf iconOf, int hostsRole, int labelsRole,
                                         int minHosts)
    : FlagDecorationDelegate(view)
    , m_view(view)
    , m_iconOf(std::move(iconOf))
    , m_hostsRole(hostsRole)
    , m_labelsRole(labelsRole)
    , m_minHosts(std::max(1, minHosts))
{
    connect(CountryFlagsNotifier::instance(), &CountryFlagsNotifier::changed, this, &HosterHostsDelegate::repaint);
}

void HosterHostsDelegate::follow(IpcClient* ipc)
{
    HosterIcons* icons = HosterIcons::of(ipc);
    if (!icons || ipc == m_followed)
        return;
    if (m_followed) {
        disconnect(m_followed, nullptr, this, nullptr);
        disconnect(HosterIcons::of(m_followed), nullptr, this, nullptr);
    }
    m_followed = ipc;
    connect(icons, &HosterIcons::iconChanged, this, &HosterHostsDelegate::repaint);
    // after the cache's reset (connected first)
    connect(ipc, &IpcClient::connected, this, &HosterHostsDelegate::repaint);
}

void HosterHostsDelegate::paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    const QStringList hosts = index.data(m_hostsRole).toStringList();
    if (hosts.size() < m_minHosts) {
        FlagDecorationDelegate::paint(painter, option, index);
        return;
    }
    QStringList labels = m_labelsRole >= 0 ? index.data(m_labelsRole).toStringList() : QStringList();
    if (labels.size() != hosts.size())
        labels = hosts;
    QStyleOptionViewItem opt = option;
    initStyleOption(&opt, index);
    const int h = opt.decorationSize.height() > 0 ? opt.decorationSize.height() : 16;
    opt.text.clear();
    opt.icon = QIcon();
    opt.features &= ~QStyleOptionViewItem::HasDecoration;
    const QWidget* widget = opt.widget;
    QStyle* style = widget ? widget->style() : QApplication::style();
    style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, widget);   // background, selection

    painter->save();
    const QRect r = opt.rect.adjusted(3, 0, -3, 0);
    painter->setClipRect(r);
    painter->setFont(opt.font);
    const bool selected = opt.state & QStyle::State_Selected;
    const QPalette::ColorGroup cg = (opt.state & QStyle::State_Enabled) ? QPalette::Normal : QPalette::Disabled;
    // a greyed row (ForegroundRole) stays grey
    const QVariant fg = index.data(Qt::ForegroundRole);
    painter->setPen(selected || !fg.isValid() ? opt.palette.color(cg, selected ? QPalette::HighlightedText : QPalette::Text)
                                              : fg.value<QBrush>().color());
    const QFontMetrics fm(opt.font);
    int x = r.left();
    for (qsizetype i = 0; i < hosts.size() && x < r.right(); ++i) {
        const QIcon icon = iconOf(hosts.at(i));
        if (!icon.isNull()) {
            const QList<QSize> sizes = icon.availableSizes();
            const QSize s = sizes.isEmpty() ? QSize(h, h) : sizes.constFirst();
            const int w = s.height() > 0 ? h * s.width() / s.height() : h;
            icon.paint(painter, QRect(x, r.top() + (r.height() - h) / 2, w, h));
            x += w + 3;
        }
        const QString text = labels.at(i) + (i + 1 < hosts.size() ? QStringLiteral(",") : QString());
        const QString shown = fm.elidedText(text, Qt::ElideRight, std::max(0, r.right() - x));
        painter->drawText(QRect(x, r.top(), r.right() - x, r.height()), Qt::AlignVCenter | Qt::AlignLeft, shown);
        x += fm.horizontalAdvance(text) + 8;
    }
    painter->restore();
}

// ---- private ----

QIcon HosterHostsDelegate::iconOf(const QString& host) const
{
    auto it = m_icons.constFind(host);
    if (it == m_icons.constEnd())
        it = m_icons.insert(host, m_iconOf ? m_iconOf(host) : QIcon());
    return *it;
}

void HosterHostsDelegate::repaint()
{
    clearIcons();
    if (m_view)
        m_view->viewport()->update();
}

} // namespace eMule
