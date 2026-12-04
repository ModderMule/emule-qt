#include "pch.h"
#include "dialogs/Ed3kJoinFilesDialog.h"

#include "app/IpcClient.h"
#include "app/SkinIcons.h"
#include "controls/FileCheckButtons.h"
#include "IpcMessage.h"
#include "utils/StringUtils.h"

#include <QCborArray>
#include <QCborMap>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace eMule {

namespace {

constexpr int kRootRole = Qt::UserRole;
constexpr int kSizeRole = Qt::UserRole + 1;
constexpr int kNameRole = Qt::UserRole + 2;

} // namespace

Ed3kJoinFilesDialog::Ed3kJoinFilesDialog(IpcClient* ipc, const Ipc::IpcMessage& msg, QWidget* parent)
    : RememberedSizeDialog(parent)
    , m_ipc(ipc)
{
    const QString own = msg.fieldString(0);
    const QString name = msg.fieldString(1);
    const QString title = msg.fieldString(3);
    QStringList networks;
    for (const auto& n : msg.fieldArray(4))
        networks << n.toString();
    setWindowTitle(tr("Other files of the set"));
    setWindowIcon(skinIcon(QStringLiteral(":/icons/Ed3k.ico")));
    setAttribute(Qt::WA_DeleteOnClose);

    auto* layout = new QVBoxLayout(this);
    // the names come from the set's author: plain text
    auto* text = new QLabel(tr("\"%1\" is also downloaded over %2. It is part of \"%3\", which has more files. "
                               "Check the ones to download too.")
                                .arg(name, networks.join(QStringLiteral(", ")), title),
                            this);
    text->setTextFormat(Qt::PlainText);
    text->setWordWrap(true);
    layout->addWidget(text);

    m_list = new QTreeWidget(this);
    m_list->setColumnCount(ColCount);
    m_list->setHeaderLabels({tr("File"), tr("Size")});
    m_list->setRootIsDecorated(false);
    m_list->header()->setStretchLastSection(false);
    m_list->header()->setSectionResizeMode(ColFile, QHeaderView::Stretch);
    m_list->header()->setSectionResizeMode(ColSize, QHeaderView::ResizeToContents);
    for (const auto& v : msg.fieldArray(5)) {
        const QCborMap f = v.toMap();
        const QString root = f.value(QStringLiteral("root")).toString();
        const QString path = f.value(QStringLiteral("path")).toString();
        const qint64 size = f.value(QStringLiteral("size")).toInteger();
        auto* item = new QTreeWidgetItem(m_list, {path, formatByteSize(size)});
        item->setTextAlignment(ColSize, Qt::AlignRight | Qt::AlignVCenter);
        item->setData(ColFile, kRootRole, root);
        item->setData(ColFile, kSizeRole, size);
        item->setData(ColFile, kNameRole, path.section(QLatin1Char('/'), -1));
        if (root == own) {
            // the download itself: there already
            item->setCheckState(ColFile, Qt::Checked);
            item->setFlags(item->flags() & ~(Qt::ItemIsUserCheckable | Qt::ItemIsEnabled));
        } else {
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
            item->setCheckState(ColFile, Qt::Unchecked);
        }
    }
    layout->addWidget(m_list, 1);
    layout->addWidget(FileCheckButtons::create(this, [this](FileCheckButtons::Bulk mode) {
        FileCheckButtons::applyToLeaves(m_list, ColFile, mode);
    }));

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, this);
    QPushButton* ok = buttons->addButton(tr("Download"), QDialogButtonBox::AcceptRole);
    ok->setDefault(true);
    connect(buttons, &QDialogButtonBox::accepted, this, [this] {
        download();
        accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
    resize(560, 360);
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void Ed3kJoinFilesDialog::download()
{
    if (!m_ipc)
        return;
    for (int i = 0; i < m_list->topLevelItemCount(); ++i) {
        const QTreeWidgetItem* item = m_list->topLevelItem(i);
        if (!(item->flags() & Qt::ItemIsEnabled) || item->checkState(ColFile) != Qt::Checked)
            continue;
        m_ipc->addEd3kDownload(item->data(ColFile, kRootRole).toString(), item->data(ColFile, kSizeRole).toLongLong(),
                               item->data(ColFile, kNameRole).toString(), 0, false);
    }
}

} // namespace eMule
