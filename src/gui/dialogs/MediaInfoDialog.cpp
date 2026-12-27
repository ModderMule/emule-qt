#include "pch.h"

/// @file MediaInfoDialog.cpp
/// @brief Media Info of a hoster link.

#include "dialogs/MediaInfoDialog.h"

#include "dialogs/MediaInfoPage.h"
#include "utils/DialogSizing.h"

#include <QDialogButtonBox>
#include <QVBoxLayout>

namespace eMule {

MediaInfoDialog::MediaInfoDialog(IpcClient* ipc, const QString& kind, const QString& id, const QString& name,
                                 QWidget* parent)
    : RememberedSizeDialog(parent)
{
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowTitle(tr("Media Info: %1").arg(name));
    auto* layout = new QVBoxLayout(this);
    m_page = new MediaInfoPage(ipc, kind, this);
    m_page->setSubject(id);
    m_page->setFiles({{name, -1}}, -1);
    layout->addWidget(m_page, 1);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
    DialogSizing::applySize(this, {}, QSize(640, 440), DialogSizing::Fit::Layout);
}

} // namespace eMule
