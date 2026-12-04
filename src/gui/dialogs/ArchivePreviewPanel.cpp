#include "pch.h"
/// @file ArchivePreviewPanel.cpp
/// @brief Archive content viewer panel implementation.

#include "dialogs/ArchivePreviewPanel.h"
#include "controls/AbstractListView.h"
#include "utils/ListActivation.h"
#include "controls/SortableItems.h"
#include "utils/StringUtils.h"

#include <QFile>
#include <QHeaderView>
#include <QMessageBox>
#include <QLabel>
#include <QLocale>
#include <QMenu>
#include <QProgressBar>
#include <QPushButton>
#include <QStandardItemModel>
#include <QTreeView>
#include <QVBoxLayout>
#include "utils/DateTimeFormat.h"

#include <QtConcurrent/QtConcurrent>

#include <algorithm>

namespace eMule {

// Column indices
enum Column {
    ColName,
    ColSize,
    ColCRC,
    ColAttributes,
    ColModified,
    ColComment,
    ColCount
};

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

ArchivePreviewPanel::ArchivePreviewPanel(QWidget* parent)
    : QWidget(parent)
{
    buildUi();
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void ArchivePreviewPanel::setFile(const QString& filePath, uint64_t fileSize)
{
    m_filePath = filePath;
    m_fileSize = fileSize;
    m_gapPairs.clear();
    m_volumes.clear();
    m_previewCopyBtn->setVisible(false);
    clear();
}

void ArchivePreviewPanel::setPartFile(const QList<qint64>& gapPairs, bool canCreatePreviewFile)
{
    m_gapPairs = gapPairs;
    m_previewCopyBtn->setVisible(canCreatePreviewFile);
}

void ArchivePreviewPanel::setVolumes(const QList<Volume>& volumes, bool joined, bool listed)
{
    m_volumes = volumes;
    m_joined = joined;
    m_listed = listed;
}

void ArchivePreviewPanel::setUpdateHandler(std::function<void()> update)
{
    m_update = std::move(update);
    m_updateBtn->setEnabled(!m_scanning);
}

void ArchivePreviewPanel::setAutoScan(bool autoScan)
{
    if (autoScan && !m_filePath.isEmpty() && !m_scanning)
        startScan();
}

void ArchivePreviewPanel::startScan()
{
    if (m_filePath.isEmpty() || m_scanning)
        return;

    m_scanning = true;
    m_statusLabel->setText(tr("Scanning archive..."));
    m_progressBar->setVisible(true);
    m_progressBar->setRange(0, 0); // indeterminate
    m_updateBtn->setEnabled(false);

    // Run archive reading on a background thread
    auto* watcher = new QFutureWatcher<ArchiveListing>(this);
    connect(watcher, &QFutureWatcher<ArchiveListing>::finished, this, [this, watcher, path = m_filePath]() {
        watcher->deleteLater();
        if (path != m_filePath) {   // another file meanwhile: its own scan
            m_scanning = false;
            m_filePath.isEmpty() ? clear() : startScan();
            return;
        }
        applyScan(watcher->result());
    });
    ArchiveSource source;
    source.single = m_volumes.isEmpty();
    source.joined = m_joined;
    source.listed = m_listed;
    source.volumes = source.single
        ? QList<ArchiveVolume>{ArchiveVolume{m_filePath, static_cast<qint64>(m_fileSize), m_gapPairs}} : m_volumes;
    watcher->setFuture(QtConcurrent::run([source] { return listArchive(source); }));
}

ArchivePreviewPanel::ScanOutput ArchivePreviewPanel::inWords(const ArchiveListing& listing)
{
    using Status = ArchiveListing::Status;
    ScanOutput out{listing, {}, {}};
    switch (listing.status) {
    case Status::Unknown:          break;
    case Status::Scanned:          out.status = tr("Archive scanned."); break;
    case Status::Incomplete:       out.status = tr("File list may be incomplete."); break;
    case Status::HeadersEncrypted: out.status = tr("Headers encrypted - unable to read archive."); break;
    case Status::InsufficientData: out.status = tr("Insufficient data available."); break;
    case Status::NoContents:       out.status = tr("Table of contents not found."); break;
    }
    QStringList marks;
    for (const QString& mark : listing.marks)
        marks << (mark == ArchiveListing::kPassword ? tr("Password protection")
                  : mark == ArchiveListing::kComment ? tr("Comment")
                  : mark == ArchiveListing::kBootable ? tr("bootable") : mark);
    out.info = marks.join(u',');
    return out;
}

ArchivePreviewPanel::ScanOutput ArchivePreviewPanel::scanFile(const QString& filePath,
                                                              const QList<qint64>& gapPairs)
{
    return inWords(listArchiveFile(ArchiveVolume{filePath, 0, gapPairs}));
}

ArchivePreviewPanel::ScanOutput ArchivePreviewPanel::scanVolumes(const QList<Volume>& volumes, bool joined,
                                                                 bool listed)
{
    return inWords(listArchiveVolumes(volumes, joined, listed));
}

void ArchivePreviewPanel::setListing(const ArchiveListing& listing)
{
    applyScan(listing);
}

void ArchivePreviewPanel::clear()
{
    m_model->removeRows(0, m_model->rowCount());
    m_archiveTypeLabel->setText(tr("Archive type: --"));
    m_statusLabel->setText(tr("Ready"));
    m_progressBar->setVisible(false);
    m_fileCountLabel->setText({});
    m_infoLabel->setText({});
    m_needsData = false;
    m_listing = {};
    m_shown = false;
    m_updateBtn->setEnabled(m_update || !m_filePath.isEmpty());
    updateExtractButton();
}

void ArchivePreviewPanel::applyScan(const ArchiveListing& listing)
{
    m_scanning = false;
    m_progressBar->setVisible(false);
    m_updateBtn->setEnabled(true);

    const ScanOutput output = inWords(listing);
    // asked again while the file arrives: the same list keeps its selection and place
    const bool same = m_shown && m_listing.rows == listing.rows;
    m_listing = listing;
    m_shown = true;
    if (!same)
        fillList(output);

    // MFC hides CRC and Comment where the format has none (ISO, ArchivePreviewDlg.cpp:1138-1153)
    m_treeView->setColumnHidden(ColCRC, !output.hasCrcAndComment && !output.rows.isEmpty());
    m_treeView->setColumnHidden(ColComment, !output.hasCrcAndComment && !output.rows.isEmpty());

    m_statusLabel->setText(output.status);
    m_archiveTypeLabel->setText(tr("Archive type: %1").arg(
        output.typeName.isEmpty() ? tr("(unknown/unsupported)") : output.typeName));
    m_infoLabel->setText(output.info);
    // Files only: a folder is not a file (MFC uArchiveFileEntries)
    m_fileCountLabel->setText(tr("Files: %1").arg(output.fileCount));
    m_needsData = output.needsData;
    updateExtractButton();
    emit scanFinished(output.fileCount);
    if (listing.status == ArchiveListing::Status::NoContents)
        emit contentsNotFound();
}

void ArchivePreviewPanel::setStatusText(const QString& text)
{
    m_statusLabel->setText(text);
}

void ArchivePreviewPanel::setExtractable(bool extractable)
{
    m_extractBtn->setVisible(extractable);
}

void ArchivePreviewPanel::fillList(const ArchiveListing& output)
{
    m_model->removeRows(0, m_model->rowCount());
    // An entry whose packed data has not arrived yet is greyed (MFC lParam 1,
    // ArchivePreviewDlg.cpp:297-311).
    const QBrush missing = palette().brush(QPalette::Disabled, QPalette::Text);
    for (const ArchiveListing::Row& row : output.rows) {
        // SortableStandardItem throughout: the model is bound straight to the view,
        // so its sortRole -- Qt::DisplayRole -- would otherwise order "9.90 MB" above
        // "10.00 GB" and a date by its leading digit.
        auto* nameItem = new SortableStandardItem(row.name);
        auto* sizeItem = new SortableStandardItem;
        if (row.directory) {
            // -1 rather than no key at all: folders gather at one end instead of
            // scattering through the list as text
            sizeItem->setData(qint64{-1}, SortRole);
        } else {
            sizeItem->setText(formatByteSize(row.size));
            sizeItem->setData(static_cast<qint64>(row.size), SortRole);
        }
        sizeItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        auto* crcItem = new SortableStandardItem(row.crc);
        auto* attrItem = new SortableStandardItem(row.attributes);
        auto* mtimeItem = new SortableStandardItem;
        if (row.modified.isValid()) {
            mtimeItem->setText(toDisplayString(row.modified));
            mtimeItem->setData(row.modified, SortRole);
        }
        auto* commentItem = new SortableStandardItem(row.comment);

        const QList<QStandardItem*> items{nameItem, sizeItem, crcItem, attrItem, mtimeItem, commentItem};
        for (QStandardItem* item : items) {
            item->setEditable(false);
            if (!row.complete)
                item->setForeground(missing);
        }
        m_model->appendRow(items);
    }
}

// ---------------------------------------------------------------------------
// UI construction (private)
// ---------------------------------------------------------------------------

void ArchivePreviewPanel::buildUi()
{
    auto* mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);

    // Top row: archive type + buttons
    auto* topRow = new QHBoxLayout;
    m_archiveTypeLabel = new QLabel(tr("Archive type: --"), this);
    topRow->addWidget(m_archiveTypeLabel);
    topRow->addStretch();

    m_statusLabel = new QLabel(tr("Ready"), this);
    topRow->addWidget(m_statusLabel);
    topRow->addStretch();

    m_previewCopyBtn = new QPushButton(tr("Create preview file"), this);
    m_previewCopyBtn->setObjectName(QStringLiteral("createPreviewFile"));
    m_previewCopyBtn->setVisible(false); // shown only for partial files
    connect(m_previewCopyBtn, &QPushButton::clicked, this, &ArchivePreviewPanel::previewFileRequested);
    topRow->addWidget(m_previewCopyBtn);

    // not in MFC: the files that arrived whole, unpacked by us, no archive program needed
    m_extractBtn = new QPushButton(tr("Extract..."), this);
    m_extractBtn->setObjectName(QStringLiteral("extractArchive"));
    m_extractBtn->setToolTip(tr("Extract the selected files, or all of them, that have arrived whole"));
    m_extractBtn->setVisible(false);
    m_extractBtn->setEnabled(false);
    connect(m_extractBtn, &QPushButton::clicked, this, &ArchivePreviewPanel::requestExtract);
    topRow->addWidget(m_extractBtn);

    m_updateBtn = new QPushButton(tr("Update"), this);
    m_updateBtn->setEnabled(false);
    connect(m_updateBtn, &QPushButton::clicked, this, [this] { m_update ? m_update() : startScan(); });
    topRow->addWidget(m_updateBtn);

    mainLayout->addLayout(topRow);

    // Tree view
    m_model = new QStandardItemModel(0, ColCount, this);
    m_model->setHorizontalHeaderLabels({
        tr("Name"), tr("Size"), tr("CRC"),
        tr("Attributes"), tr("Last Modified"), tr("Comment")
    });

    auto* treeView = new ListTreeView(this);
    m_treeView = treeView;
    m_treeView->setModel(m_model);
    m_treeView->setRootIsDecorated(false);
    m_treeView->setAlternatingRowColors(true);
    m_treeView->setSortingEnabled(true);
    m_treeView->setSelectionMode(QAbstractItemView::ExtendedSelection);
    // CListCtrlX always has Ctrl+F / F3 find (ListCtrlX.cpp:460)
    bindListKeys(m_treeView, {.find = true});
    // Name is Interactive, not Stretch: a Qt-owned width can't be resized by the
    // user, so there would be nothing to remember.
    m_treeView->header()->setStretchLastSection(true);
    // Name, Size, CRC, Attributes, Last Modified, Comment.
    treeView->bindColumns(QStringLiteral("archivePreview"),
        {280, 90, 90, 90, 130, 160});
    // Update and Help on the list (MFC OnContextMenu, ArchivePreviewDlg.cpp:1175-1184), with the
    // preview file beside them while that button shows
    m_treeView->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_treeView, &QWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        QMenu menu(this);
        QAction* update = menu.addAction(m_updateBtn->text(), m_updateBtn, &QPushButton::click);
        update->setEnabled(m_updateBtn->isEnabled());
        if (m_previewCopyBtn->isVisible()) {
            QAction* copy = menu.addAction(m_previewCopyBtn->text(), m_previewCopyBtn, &QPushButton::click);
            copy->setEnabled(m_previewCopyBtn->isEnabled());
        }
        if (m_extractBtn->isVisible()) {
            QAction* extract = menu.addAction(m_extractBtn->text(), m_extractBtn, &QPushButton::click);
            extract->setEnabled(m_extractBtn->isEnabled());
        }
        menu.addSeparator();
        menu.addAction(tr("Help"), this, &ArchivePreviewPanel::explain);
        menu.exec(m_treeView->viewport()->mapToGlobal(pos));
    });
    mainLayout->addWidget(m_treeView, 1);

    // Progress bar (hidden by default)
    m_progressBar = new QProgressBar(this);
    m_progressBar->setVisible(false);
    m_progressBar->setTextVisible(false);
    m_progressBar->setMaximumHeight(16);
    mainLayout->addWidget(m_progressBar);

    // Bottom row: file count, the archive's own marks, and what the letters mean
    // (MFC IDC_INFO_FILECOUNT, IDC_INFO_ATTR, IDC_AP_EXPLAIN)
    auto* bottomRow = new QHBoxLayout;
    m_fileCountLabel = new QLabel(this);
    bottomRow->addWidget(m_fileCountLabel);
    bottomRow->addSpacing(16);
    bottomRow->addWidget(new QLabel(tr("Info:"), this));
    m_infoLabel = new QLabel(this);
    m_infoLabel->setObjectName(QStringLiteral("archiveInfo"));
    bottomRow->addWidget(m_infoLabel, 1);
    auto* explainBtn = new QPushButton(QStringLiteral("?"), this);
    explainBtn->setFixedWidth(28);
    connect(explainBtn, &QPushButton::clicked, this, &ArchivePreviewPanel::explain);
    bottomRow->addWidget(explainBtn);
    mainLayout->addLayout(bottomRow);
}

void ArchivePreviewPanel::explain()
{
    // MFC IDS_ARCHPREV_ATTRIBINFO
    QMessageBox::information(this, tr("Archive Preview"),
        tr("File attributes can contain:\n\n"
           "P\tfile is password protected\n"
           "D\tis a directory\n"
           "C\tComment\n"
           "Lx\tCompression level x\n"
           "M\tcompressed data not completely downloaded yet\n"
           "<\tfile continued from previous volume\n"
           ">\tfile continues in next volume\n"));
}

void ArchivePreviewPanel::requestExtract()
{
    QStringList chosen;   // none: all
    for (const QModelIndex& index : m_treeView->selectionModel()->selectedRows(ColName)) {
        QString name = m_model->itemFromIndex(index)->text().replace(u'\\', u'/');
        while (name.endsWith(u'/'))
            name.chop(1);
        chosen << name;
    }
    const auto isChosen = [&chosen](QString name) {
        name.replace(u'\\', u'/');
        // a chosen folder takes what is in it
        return chosen.isEmpty() || std::ranges::any_of(chosen, [&name](const QString& c) {
            return name == c || (name.startsWith(c) && name.size() > c.size() && name.at(c.size()) == u'/');
        });
    };
    QStringList entries;
    int leftOut = 0;
    for (const ArchiveListing::Row& row : std::as_const(m_listing.rows)) {
        if (row.directory || !isChosen(row.name))
            continue;
        if (row.complete)
            entries << row.name;
        else
            ++leftOut;
    }
    if (entries.isEmpty()) {
        QMessageBox::information(this, tr("Archive Preview"), tr("None of these files has arrived whole yet."));
        return;
    }
    emit extractRequested(entries, leftOut);
}

void ArchivePreviewPanel::updateExtractButton()
{
    m_extractBtn->setEnabled(std::ranges::any_of(m_listing.rows, [](const ArchiveListing::Row& row) {
        return !row.directory && row.complete;
    }));
}

} // namespace eMule
