#include "pch.h"
/// @file ArchivePreviewPanel.cpp
/// @brief Archive content viewer panel implementation.

#include "dialogs/ArchivePreviewPanel.h"
#include "archive/ArchiveReader.h"
#include "controls/AbstractListView.h"
#include "utils/ListActivation.h"
#include "controls/SortableItems.h"
#include "utils/StringUtils.h"

#include <QFile>
#include <QHeaderView>
#include <QMessageBox>
#include <QLabel>
#include <QLocale>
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

namespace {

[[nodiscard]] ArchiveGaps gapsOf(const QList<qint64>& pairs)
{
    ArchiveGaps gaps;
    for (qsizetype i = 0; i + 1 < pairs.size(); i += 2)
        gaps.append({pairs.at(i), pairs.at(i + 1)});
    return gaps;
}

/// One file cut in pieces, read as a whole; what is not on disk reads as zeros.
class JoinedDevice : public QIODevice {
public:
    explicit JoinedDevice(const QList<ArchivePreviewPanel::Volume>& volumes)
        : m_volumes(volumes)
    {
        for (const auto& v : m_volumes) {
            m_starts.append(m_size);
            m_size += v.size;
        }
        open(QIODevice::ReadOnly | QIODevice::Unbuffered);
    }
    [[nodiscard]] qint64 size() const override { return m_size; }

protected:
    qint64 readData(char* data, qint64 maxSize) override
    {
        qint64 done = 0;
        while (done < maxSize && pos() + done < m_size) {
            const qint64 at = pos() + done;
            const qsizetype v = std::upper_bound(m_starts.cbegin(), m_starts.cend(), at) - m_starts.cbegin() - 1;
            const qint64 offset = at - m_starts.at(v);
            const qint64 want = std::min(maxSize - done, m_volumes.at(v).size - offset);
            if (want <= 0)
                break;
            if (v != m_current) {
                m_file.close();
                m_file.setFileName(m_volumes.at(v).path);
                m_current = v;
                if (!m_volumes.at(v).path.isEmpty())
                    (void)m_file.open(QIODevice::ReadOnly);
            }
            qint64 got = 0;
            if (m_file.isOpen() && m_file.seek(offset))
                got = std::max<qint64>(0, m_file.read(data + done, want));
            std::fill(data + done + got, data + done + want, '\0');
            done += want;
        }
        return done;
    }
    qint64 writeData(const char*, qint64) override { return -1; }

private:
    QList<ArchivePreviewPanel::Volume> m_volumes;
    QList<qint64> m_starts;
    qint64 m_size = 0;
    QFile m_file;
    qsizetype m_current = -1;
};

} // namespace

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
    auto* watcher = new QFutureWatcher<ScanOutput>(this);
    connect(watcher, &QFutureWatcher<ScanOutput>::finished, this, [this, watcher, path = m_filePath]() {
        watcher->deleteLater();
        if (path != m_filePath) {   // another file meanwhile: its own scan
            m_scanning = false;
            m_filePath.isEmpty() ? clear() : startScan();
            return;
        }
        applyScan(watcher->result());
    });
    watcher->setFuture(m_volumes.isEmpty()
                           ? QtConcurrent::run(&ArchivePreviewPanel::scanFile, m_filePath, m_gapPairs)
                           : QtConcurrent::run(&ArchivePreviewPanel::scanVolumes, m_volumes, m_joined, m_listed));
}

ArchivePreviewPanel::ScanOutput ArchivePreviewPanel::scanFile(const QString& filePath,
                                                              const QList<qint64>& gapPairs)
{
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        ScanOutput out;
        out.status = tr("Table of contents not found.");
        out.noContents = true;
        out.needsData = !gapPairs.isEmpty();
        return out;
    }
    return scanDevice(file, filePath, gapsOf(gapPairs));
}

ArchivePreviewPanel::ScanOutput ArchivePreviewPanel::scanVolumes(const QList<Volume>& volumes, bool joined,
                                                                 bool listed)
{
    if (volumes.isEmpty())
        return {};
    if (joined) {
        JoinedDevice device(volumes);
        ArchiveGaps gaps;
        qint64 start = 0;
        for (const Volume& v : volumes) {
            if (v.path.isEmpty()) {
                if (v.size > 0)
                    gaps.append({start, start + v.size - 1});
            } else {
                for (const auto& [from, to] : gapsOf(v.gapPairs))
                    gaps.append({start + from, start + to});
            }
            start += v.size;
        }
        // an end of unknown size is missing too
        if (volumes.last().size <= 0)
            gaps.append({start, start});
        return scanDevice(device, volumes.first().path, gaps);
    }

    // RAR volumes: each has its own headers; a file that goes on in the next one is one row
    ScanOutput out;
    QList<ArchiveScanEntry> entries;
    ArchiveScanResult marks;
    qsizetype open = -1;   // the entry that goes on in the next volume
    bool partial = false;
    bool anyRar = false;
    bool encrypted = false;
    for (const Volume& v : volumes) {
        QFile file(v.path);
        ArchiveScanResult scan;
        if (!v.path.isEmpty() && file.open(QIODevice::ReadOnly))
            scan = scanArchive(file, v.size > 0 ? v.size : file.size(), gapsOf(v.gapPairs));
        encrypted = encrypted || scan.status == ArchiveScanResult::Status::HeadersEncrypted;
        partial = partial || scan.status != ArchiveScanResult::Status::Ok;
        if (scan.type != ArchiveScanType::Rar) {
            if (open >= 0)
                entries[open].complete = false;
            continue;
        }
        anyRar = true;
        marks.passwordProtected = marks.passwordProtected || scan.passwordProtected;
        marks.solid = marks.solid || scan.solid;
        marks.locked = marks.locked || scan.locked;
        marks.recoveryRecord = marks.recoveryRecord || scan.recoveryRecord;
        marks.hasComment = marks.hasComment || scan.hasComment;
        if (open >= 0 && (scan.entries.isEmpty() || !scan.entries.first().fromPrevVolume))
            entries[open].complete = false;   // its rest is not here
        for (ArchiveScanEntry e : std::as_const(scan.entries)) {
            const bool toNext = e.toNextVolume;
            if (e.fromPrevVolume && open >= 0 && entries.at(open).name == e.name) {
                ArchiveScanEntry& first = entries[open];
                first.complete = first.complete && e.complete;
                if (!toNext) {   // the last part has the whole file's CRC
                    first.crc = e.crc;
                    first.hasCrc = e.hasCrc;
                }
            } else {
                if (e.fromPrevVolume)
                    e.complete = false;   // it started in a volume that is not here
                e.fromPrevVolume = e.toNextVolume = false;
                entries.append(e);
                open = entries.size() - 1;
            }
            if (!toNext)
                open = -1;
        }
    }
    if (open >= 0)
        entries[open].complete = false;

    marks.entries = entries;
    marks.type = ArchiveScanType::Rar;
    if (anyRar) {
        out.typeName = QStringLiteral("RAR");
        out.hasCrcAndComment = true;
        out.fileCount = marks.fileCount();
        out.info = marks.infoLine(tr("Password protection"), tr("Comment"));
        for (const ArchiveScanEntry& e : std::as_const(entries))
            out.rows.append(rowOf(e));
    }
    if (entries.isEmpty() && encrypted)
        out.status = tr("Headers encrypted - unable to read archive.");
    else if (entries.isEmpty() && !anyRar)
        out.status = tr("Insufficient data available.");
    else
        out.status = partial && !listed ? tr("File list may be incomplete.") : tr("Archive scanned.");
    out.needsData = entries.isEmpty() && !encrypted && partial;
    return out;
}

ArchivePreviewPanel::ScanOutput ArchivePreviewPanel::scanDevice(QIODevice& device, const QString& name,
                                                                const ArchiveGaps& gaps)
{
    ScanOutput out;
    // ZIP, RAR, ACE and ISO from their own headers: that is where the CRC, the comments
    // and the position of each entry's data are — and it works on a file with holes.
    const ArchiveScanResult scan = scanArchive(device, device.size(), gaps);

    using Status = ArchiveScanResult::Status;
    if (scan.type != ArchiveScanType::Unknown) {
        const bool image = scan.type == ArchiveScanType::Iso;
        out.typeName = scan.type == ArchiveScanType::Zip ? QStringLiteral("ZIP")
                     : scan.type == ArchiveScanType::Ace ? QStringLiteral("ACE")
                     : image ? QStringLiteral("ISO") : QStringLiteral("RAR");
        out.hasCrcAndComment = !image;
        out.fileCount = scan.fileCount();
        out.info = image ? scan.imageInfoLine(tr("bootable"))
                         : scan.infoLine(tr("Password protection"), tr("Comment"));
        for (const ArchiveScanEntry& e : scan.entries)
            out.rows.append(rowOf(e));
        switch (scan.status) {
        case Status::Ok:                out.status = tr("Archive scanned."); break;
        case Status::ListIncomplete:    out.status = tr("File list may be incomplete."); break;
        case Status::HeadersEncrypted:  out.status = tr("Headers encrypted - unable to read archive."); break;
        case Status::InsufficientData:  out.status = tr("Insufficient data available."); out.needsData = true; break;
        case Status::NoTableOfContents: out.status = tr("Table of contents not found."); out.noContents = true; break;
        }
        out.needsData = !gaps.isEmpty() && (out.needsData || out.noContents
                                            || (out.rows.isEmpty() && scan.status == Status::ListIncomplete));
        return out;
    }
    if (scan.status == Status::InsufficientData) {
        out.status = tr("Insufficient data available.");
        out.needsData = !gaps.isEmpty();
        return out;
    }

    // Everything else (7z, tar, UDF, ...) through libarchive, which needs the whole
    // file and knows neither CRC nor comments.
    ArchiveReader reader;
    if (!reader.open(device, name)) {
        out.status = reader.encryptionBlocked() ? tr("Headers encrypted - unable to read archive.")
                                                : tr("Table of contents not found.");
        if (reader.encryptionBlocked())
            out.info = tr("Password protection");
        out.noContents = !reader.encryptionBlocked();
        out.needsData = out.noContents && !gaps.isEmpty();
        return out;
    }
    out.typeName = reader.formatName();
    for (int i = 0; i < reader.entryCount(); ++i) {
        if (reader.entryName(i) == QLatin1String("."))
            continue;   // an ISO's root directory lists itself
        Row row;
        row.name = reader.entryName(i);
        row.directory = reader.entryIsDir(i);
        row.size = reader.entrySize(i);
        row.attributes = row.directory ? QStringLiteral("D") : QString();
        row.modified = reader.entryMtime(i);
        out.rows.append(row);
        out.fileCount += !row.directory;
    }
    if (reader.hasEncryptedEntries())
        out.info = tr("Password protection");
    out.status = gaps.isEmpty() ? tr("Archive scanned.") : tr("File list may be incomplete.");
    return out;
}

ArchivePreviewPanel::Row ArchivePreviewPanel::rowOf(const ArchiveScanEntry& e)
{
    Row row;
    row.name = e.name;
    row.directory = e.directory;
    row.size = e.size;
    if (e.hasCrc && !e.directory)
        row.crc = QStringLiteral("%1").arg(e.crc, 8, 16, QLatin1Char('0')).toUpper();
    row.attributes = e.attributes();
    row.modified = e.modified;
    row.comment = e.comment;
    row.complete = e.complete;
    return row;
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
    m_updateBtn->setEnabled(m_update || !m_filePath.isEmpty());
}

void ArchivePreviewPanel::applyScan(const ScanOutput& output)
{
    m_scanning = false;
    m_progressBar->setVisible(false);
    m_updateBtn->setEnabled(true);

    m_model->removeRows(0, m_model->rowCount());
    // An entry whose packed data has not arrived yet is greyed (MFC lParam 1,
    // ArchivePreviewDlg.cpp:297-311).
    const QBrush missing = palette().brush(QPalette::Disabled, QPalette::Text);
    for (const Row& row : output.rows) {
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
    emit scanFinished(output.fileCount);
    if (output.noContents)
        emit contentsNotFound();
}

void ArchivePreviewPanel::setStatusText(const QString& text)
{
    m_statusLabel->setText(text);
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
    connect(explainBtn, &QPushButton::clicked, this, [this] {
        QMessageBox::information(this, tr("Archive Preview"),
            tr("File attributes can contain:\n\n"
               "P\tfile is password protected\n"
               "D\tis a directory\n"
               "C\tComment\n"
               "Lx\tCompression level x\n"
               "M\tcompressed data not completely downloaded yet\n"
               "<\tfile continued from previous volume\n"
               ">\tfile continues in next volume\n"));
    });
    bottomRow->addWidget(explainBtn);
    mainLayout->addLayout(bottomRow);
}

} // namespace eMule
