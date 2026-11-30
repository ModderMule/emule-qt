#pragma once

/// @file HosterProxyDialog.h
/// @brief Hoster › Proxy Details: the hoster proxies a file is downloaded through (proxy.md), what
/// each one delivered and got paid. Read again every 2 s while open.

#include "dialogs/RememberedSizeDialog.h"

#include <QCborMap>
#include <QTimer>

class QLabel;
class QTreeWidget;

namespace eMule {

class IpcClient;

class HosterProxyDialog : public RememberedSizeDialog {
    Q_OBJECT

public:
    HosterProxyDialog(IpcClient* ipc, qint64 item, const QString& name, QWidget* parent = nullptr);

    /// A GetHosterProxyBuy answer.
    void apply(const QCborMap& info);
    /// "1.250 credits" of @p micro µ credits.
    [[nodiscard]] static QString creditsText(qint64 micro);

private:
    void refresh();

    IpcClient* m_ipc = nullptr;
    qint64 m_item = 0;
    QLabel* m_summary = nullptr;
    QTreeWidget* m_tree = nullptr;
    QTimer m_timer;
};

} // namespace eMule
