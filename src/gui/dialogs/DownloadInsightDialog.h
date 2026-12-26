#pragma once

/// @file DownloadInsightDialog.h
/// @brief "Why Is This Slow?" of a download: the reasons, what each network gives, the lookup
/// on other networks. Follows the download while open.

#include "dialogs/RememberedSizeDialog.h"

#include <QCborMap>
#include <QPointer>

class QLabel;
class QTreeWidget;

namespace eMule {

class IpcClient;

class DownloadInsightDialog : public RememberedSizeDialog {
    Q_OBJECT

public:
    /// @p key: as GetDownloadSources.
    DownloadInsightDialog(IpcClient* ipc, const QString& key, const QString& name, QWidget* parent = nullptr);

    /// A GetDownloadInsight reply.
    void setInsight(const QCborMap& insight);

private:
    void refresh();

    QPointer<IpcClient> m_ipc;
    QString m_key;
    QLabel* m_reasons = nullptr;
    QTreeWidget* m_rows = nullptr;
};

} // namespace eMule
