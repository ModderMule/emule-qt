#include "pch.h"
/// @file CollectionCreateDialog.cpp
/// @brief Dialog for creating and modifying .emulecollection files.

#include "dialogs/CollectionCreateDialog.h"
#include "app/IpcClient.h"
#include "utils/SortHold.h"
#include "utils/SharedFilesFetch.h"
#include "controls/AbstractListView.h"
#include "controls/SortableItems.h"
#include "utils/StringUtils.h"

#include "IpcMessage.h"
#include "IpcProtocol.h"
#include "utils/DialogSizing.h"

#include <QApplication>
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <memory>
#include <vector>

namespace eMule {

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

CollectionCreateDialog::CollectionCreateDialog(IpcClient* ipc,
                                               const QStringList& selectedHashes,
                                               QWidget* parent)
    : RememberedSizeDialog(parent)
    , m_ipc(ipc)
    , m_preselectedHashes(selectedHashes)
{
    setupUi();
    populateSharedFiles();
}

// ---------------------------------------------------------------------------
// loadExistingCollection — modify mode
// ---------------------------------------------------------------------------

void CollectionCreateDialog::loadExistingCollection(const QString& name,
                                                     const QList<QVariantMap>& files,
                                                     bool textFormat)
{
    // MFC CollectionCreateDialog.cpp:120
    setWindowTitle(tr("Modify Collection...") + QStringLiteral(": ") + name);
    m_nameEdit->setText(name);
    m_textFormatCheck->setChecked(textFormat);
    onFormatChanged();

    // Populate right pane with existing collection files
    SortHold hold(m_collectionTree);
    hold.hold();
    for (const auto& f : files) {
        m_collectionTree->addTopLevelItem(makeRow(f.value(QStringLiteral("fileName")).toString(),
                                                  f.value(QStringLiteral("fileSize")).toLongLong(),
                                                  f.value(QStringLiteral("hash")).toString()));
    }
    updateLabels();
}

// ---------------------------------------------------------------------------
// setupUi
// ---------------------------------------------------------------------------

void CollectionCreateDialog::setupUi()
{
    setWindowTitle(tr("Create Collection..."));

    auto* mainLayout = new QVBoxLayout(this);

    // Top: dual pane with arrows in between
    auto* paneLayout = new QHBoxLayout;

    // Left pane: shared files
    auto* leftLayout = new QVBoxLayout;
    m_sharedButton = new QPushButton(tr("Shared (%1)").arg(0));
    m_sharedButton->setObjectName(QStringLiteral("collectionSourceToggle"));
    m_sharedButton->setToolTip(tr("Switch between the shared files and every file known"));
    connect(m_sharedButton, &QPushButton::clicked, this, [this] {
        m_showKnown = !m_showKnown;
        populateSharedFiles();
    });
    leftLayout->addWidget(m_sharedButton, 0, Qt::AlignLeft);

    auto* sharedTree = new ListTreeWidget;
    m_sharedTree = sharedTree;
    m_sharedTree->setHeaderLabels({tr("File Name"), tr("Size"), tr("Hash")});
    m_sharedTree->setRootIsDecorated(false);
    m_sharedTree->setAlternatingRowColors(true);
    m_sharedTree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_sharedTree->setSortingEnabled(true);
    m_sharedTree->header()->setStretchLastSection(true);
    sharedTree->bindColumns(QStringLiteral("collectionCreateShared"), {200, 70, 220});
    leftLayout->addWidget(m_sharedTree, 1);
    paneLayout->addLayout(leftLayout, 1);

    // Center arrows
    auto* arrowLayout = new QVBoxLayout;
    arrowLayout->addStretch();

    auto* addBtn = new QPushButton(QStringLiteral("\u25B6")); // ▶
    addBtn->setFixedSize(32, 32);
    addBtn->setToolTip(tr("Add to collection"));
    connect(addBtn, &QPushButton::clicked, this, &CollectionCreateDialog::addToCollection);
    arrowLayout->addWidget(addBtn);

    auto* removeBtn = new QPushButton(QStringLiteral("\u25C0")); // ◀
    removeBtn->setFixedSize(32, 32);
    removeBtn->setToolTip(tr("Remove from collection"));
    connect(removeBtn, &QPushButton::clicked, this, &CollectionCreateDialog::removeFromCollection);
    arrowLayout->addWidget(removeBtn);

    arrowLayout->addStretch();
    paneLayout->addLayout(arrowLayout);

    // Right pane: collection files
    auto* rightLayout = new QVBoxLayout;
    m_collectionLabel = new QLabel(tr("Collection List (0)"));
    rightLayout->addWidget(m_collectionLabel);

    auto* collectionTree = new ListTreeWidget;
    m_collectionTree = collectionTree;
    m_collectionTree->setHeaderLabels({tr("File Name"), tr("Size"), tr("Hash")});
    m_collectionTree->setRootIsDecorated(false);
    m_collectionTree->setAlternatingRowColors(true);
    m_collectionTree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_collectionTree->setSortingEnabled(true);
    m_collectionTree->header()->setStretchLastSection(true);
    collectionTree->bindColumns(QStringLiteral("collectionCreateFiles"), {200, 70, 220});
    rightLayout->addWidget(m_collectionTree, 1);
    paneLayout->addLayout(rightLayout, 1);

    mainLayout->addLayout(paneLayout, 1);

    // Double-click to add/remove
    connect(m_sharedTree, &QTreeWidget::itemDoubleClicked,
            this, &CollectionCreateDialog::addToCollection);
    connect(m_collectionTree, &QTreeWidget::itemDoubleClicked,
            this, &CollectionCreateDialog::removeFromCollection);

    // Basic Options
    auto* basicGroup = new QGroupBox(tr("Basic Options"));
    auto* basicLayout = new QHBoxLayout(basicGroup);
    basicLayout->addWidget(new QLabel(tr("Name:")));
    m_nameEdit = new QLineEdit;
    m_nameEdit->setText(QStringLiteral("New Collection-%1")
                            .arg(QDateTime::currentSecsSinceEpoch()));
    basicLayout->addWidget(m_nameEdit, 1);
    mainLayout->addWidget(basicGroup);

    // Advanced Options
    auto* advGroup = new QGroupBox(tr("Advanced Options"));
    auto* advLayout = new QVBoxLayout(advGroup);
    m_textFormatCheck = new QCheckBox(tr("Save collection in plain text format"));
    connect(m_textFormatCheck, &QCheckBox::toggled,
            this, &CollectionCreateDialog::onFormatChanged);
    advLayout->addWidget(m_textFormatCheck);
    m_signCheck = new QCheckBox(tr("Sign collection with name and key"));
    advLayout->addWidget(m_signCheck);
    mainLayout->addWidget(advGroup);

    // Buttons
    auto* btnLayout = new QHBoxLayout;
    btnLayout->addStretch();

    auto* saveBtn = new QPushButton(tr("Save"));
    saveBtn->setDefault(true);
    connect(saveBtn, &QPushButton::clicked, this, &CollectionCreateDialog::onSave);

    auto* cancelBtn = new QPushButton(tr("Cancel"));
    connect(cancelBtn, &QPushButton::clicked, this, &QDialog::reject);
    // Save/Cancel in the platform's order
    auto* saveCancel = new QDialogButtonBox(this);
    saveCancel->addButton(saveBtn, QDialogButtonBox::AcceptRole);
    saveCancel->addButton(cancelBtn, QDialogButtonBox::RejectRole);
    btnLayout->addWidget(saveCancel);

    mainLayout->addLayout(btnLayout);

    DialogSizing::applySize(this, {}, QSize(760, 440), DialogSizing::Fit::Layout);
}

// ---------------------------------------------------------------------------
// populateSharedFiles
// ---------------------------------------------------------------------------

QTreeWidgetItem* CollectionCreateDialog::makeRow(const QString& name, qint64 size, const QString& hash)
{
    auto* item = new SortableTreeItem;
    item->setText(0, name);
    item->setText(1, formatByteSize(size));
    item->setData(1, SortRole, size);
    item->setTextAlignment(1, Qt::AlignRight | Qt::AlignVCenter);
    item->setText(2, hash);
    // The payload the save reads back; kept apart from the texts on purpose.
    item->setData(0, Qt::UserRole, hash);
    item->setData(0, Qt::UserRole + 1, size);
    return item;
}

void CollectionCreateDialog::populateSharedFiles()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    // MFC CCollectionCreateDialog::UpdateAvailFiles (CollectionCreateDialog.cpp:312-323)
    m_sharedTree->clear();
    updateLabels();
    const quint32 serial = ++m_fillSerial;
    struct Row {
        QString name;
        qint64 size = 0;
        QString hash;
    };
    const auto rows = std::make_shared<std::vector<Row>>();
    const auto take = [rows](const QCborArray& page) {
        for (const auto& val : page) {
            const QCborMap m = val.toMap();
            rows->push_back({m.value(QStringLiteral("fileName")).toString(), m.value(QStringLiteral("fileSize")).toInteger(),
                             m.value(QStringLiteral("hash")).toString()});
        }
    };
    const auto fill = [this, serial, rows](bool ok) {
        if (!ok || serial != m_fillSerial)
            return;

        QSet<QString> rightHashes;
        for (int i = 0; i < m_collectionTree->topLevelItemCount(); ++i)
            rightHashes.insert(m_collectionTree->topLevelItem(i)->data(0, Qt::UserRole).toString());

        // one sort each, not one per file
        SortHold sharedHold(m_sharedTree);
        SortHold collectionHold(m_collectionTree);
        sharedHold.hold();
        collectionHold.hold();
        for (const auto& [name, size, hash] : *rows) {
            // Skip files already in collection
            if (rightHashes.contains(hash))
                continue;

            QTreeWidgetItem* item = makeRow(name, size, hash);
            // If this was pre-selected, it starts in the collection
            if (m_preselectedHashes.contains(hash)) {
                m_collectionTree->addTopLevelItem(item);
                rightHashes.insert(hash);
            } else {
                m_sharedTree->addTopLevelItem(item);
            }
        }
        sharedHold.release();
        collectionHold.release();
        m_preselectedHashes.clear();   // once: a later refill must not move them again

        updateLabels();
    };
    if (m_showKnown)
        fetchKnownFileRows(m_ipc, this, take, fill);
    else
        fetchSharedFileRows(m_ipc, this, take, fill);
}

// ---------------------------------------------------------------------------
// addToCollection / removeFromCollection
// ---------------------------------------------------------------------------

void CollectionCreateDialog::addToCollection()
{
    moveSelectedRows(m_sharedTree, m_collectionTree);
    updateLabels();
}

void CollectionCreateDialog::removeFromCollection()
{
    moveSelectedRows(m_collectionTree, m_sharedTree);
    updateLabels();
}

// ---------------------------------------------------------------------------
// updateLabels
// ---------------------------------------------------------------------------

void CollectionCreateDialog::updateLabels()
{
    m_sharedButton->setText((m_showKnown ? tr("Known (%1)") : tr("Shared (%1)"))
                                .arg(m_sharedTree->topLevelItemCount()));
    m_collectionLabel->setText(tr("Collection List (%1)").arg(m_collectionTree->topLevelItemCount()));
}

// ---------------------------------------------------------------------------
// onFormatChanged
// ---------------------------------------------------------------------------

void CollectionCreateDialog::onFormatChanged()
{
    // Signing not supported for text format
    if (m_textFormatCheck->isChecked()) {
        m_signCheck->setChecked(false);
        m_signCheck->setEnabled(false);
    } else {
        m_signCheck->setEnabled(true);
    }
}

// ---------------------------------------------------------------------------
// onSave
// ---------------------------------------------------------------------------

void CollectionCreateDialog::onSave()
{
    const QString name = m_nameEdit->text().trimmed();
    if (name.isEmpty()) {
        QMessageBox::warning(this, tr("Collection"), tr("Please enter a collection name."));
        return;
    }

    const int fileCount = m_collectionTree->topLevelItemCount();
    if (fileCount == 0) {
        QMessageBox::warning(this, tr("Collection"), tr("Collection is empty. Add files first."));
        return;
    }

    sendSave(false);
}

void CollectionCreateDialog::sendSave(bool overwrite)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    // Collect hashes from right pane (stored in UserRole)
    QCborArray hashes;
    for (int i = 0; i < m_collectionTree->topLevelItemCount(); ++i)
        hashes.append(m_collectionTree->topLevelItem(i)->data(0, Qt::UserRole).toString());

    Ipc::IpcMessage msg(Ipc::IpcMsgType::SaveCollection);
    msg.append(m_nameEdit->text().trimmed());
    msg.append(QCborValue(hashes));
    msg.append(m_textFormatCheck->isChecked());
    msg.append(m_signCheck->isChecked());
    msg.append(overwrite);

    QPointer<CollectionCreateDialog> self(this);
    m_ipc->sendRequest(std::move(msg), [self](const Ipc::IpcMessage& resp) {
        if (!self)
            return;
        if (resp.type() == Ipc::IpcMsgType::Result && resp.fieldBool(0)) {
            self->accept();
            return;
        }
        if (!resp.isValid())
            return;   // connection dropped: nothing saved, nothing refused
        // One event-loop turn before any modal: a nested loop inside the socket read
        // is what crashes on quit (see Ed2kLinkImporter).
        const QString err = resp.fieldString(1);
        QTimer::singleShot(0, qApp, [self, err] {
            if (!self)
                return;
            if (err == QLatin1String("exists")) {
                // MFC IDS_COLL_REPLACEEXISTING, No by default
                if (QMessageBox::warning(self, tr("Collection"),
                                         tr("Do you want to replace existing file?"),
                                         QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
                        == QMessageBox::Yes
                    && self)
                {
                    self->sendSave(true);
                }
                return;
            }
            QMessageBox::warning(self, tr("Collection"),
                                 tr("Failed to save collection: %1").arg(err));
        });
    });
}

} // namespace eMule
