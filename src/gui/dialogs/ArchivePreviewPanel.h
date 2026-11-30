#pragma once

/// @file ArchivePreviewPanel.h
/// @brief Archive content viewer panel — shows entries of ZIP/RAR/7z/ISO archives.
///
/// Embeddable QWidget for displaying archive contents in a tree view with
/// Name, Size, CRC, Attributes, Last Modified, Comment columns.
/// Supports automatic or manual scanning, and preview copy creation for
/// partial downloads (PartFiles).

#include "archive/ArchiveScan.h"

#include <QDateTime>
#include <QList>
#include <QWidget>

#include <functional>

class QLabel;
class QProgressBar;
class QPushButton;
class QStandardItemModel;
class QTreeView;

namespace eMule {

class ArchivePreviewPanel : public QWidget {
    Q_OBJECT
public:
    explicit ArchivePreviewPanel(QWidget* parent = nullptr);

    /// Set the file to display. Call before startScan() or setAutoScan().
    void setFile(const QString& filePath, uint64_t fileSize);

    /// For a download in progress: the byte ranges still missing (flat
    /// [start, end, ...] pairs, inclusive), and whether "Create preview file" is
    /// offered. Call after setFile(), which resets both.
    void setPartFile(const QList<qint64>& gapPairs, bool canCreatePreviewFile);

    /// One volume of a set, with what is missing of it as setPartFile(); no path: nothing here.
    struct Volume {
        QString path;
        qint64 size = 0;
        QList<qint64> gapPairs;
        bool operator==(const Volume&) const = default;
    };
    /// A set in place of setFile()/setPartFile(). @p joined: one file cut in pieces (.7z.001),
    /// else RAR volumes. @p listed: every header of the set is here.
    void setVolumes(const QList<Volume>& volumes, bool joined, bool listed);

    /// If autoScan is true, calls startScan() automatically.
    void setAutoScan(bool autoScan);

    /// "Update" calls @p update instead of scanning: the owner fetches the file's state
    /// anew, then setPartFile() and startScan() (a torrent's file).
    void setUpdateHandler(std::function<void()> update);

    /// The last scan found nothing for want of data: more of the file may tell.
    [[nodiscard]] bool needsData() const { return m_needsData; }

    /// Manually trigger a (re-)scan of the archive contents.
    void startScan();

    /// Clear all entries and reset the panel.
    void clear();

    /// Replaces the status line (an ed3k download's Kad answer after contentsNotFound()).
    void setStatusText(const QString& text);

signals:
    void scanFinished(int entryCount);
    /// The scan found no list of contents in the data here (no table of contents).
    void contentsNotFound();
    /// "Create preview file": rebuild a readable archive from what has arrived
    /// (MFC CArchiveRecovery::recover, ArchivePreviewDlg.cpp:323-332).
    void previewFileRequested();

public:
    /// What a scan found, ready for the list. Public for the tests.
    struct Row {
        QString name;
        bool directory = false;
        quint64 size = 0;
        QString crc;
        QString attributes;
        QDateTime modified;
        QString comment;
        bool complete = true;
    };
    struct ScanOutput {
        QList<Row> rows;
        QString typeName;     ///< "ZIP", "RAR", libarchive's name; empty when unknown
        QString status;
        QString info;         ///< "Password protection,Solid,..."
        int fileCount = 0;    ///< without directories
        bool hasCrcAndComment = false;   ///< ZIP / RAR; other formats hide the two columns
        bool needsData = false;          ///< nothing listed, more of the file may tell
        bool noContents = false;         ///< no table of contents in the data (contentsNotFound)
    };
    /// Read @p filePath. Runs off the GUI thread.
    [[nodiscard]] static ScanOutput scanFile(const QString& filePath, const QList<qint64>& gapPairs);
    /// As scanFile() for setVolumes().
    [[nodiscard]] static ScanOutput scanVolumes(const QList<Volume>& volumes, bool joined, bool listed);

private:
    [[nodiscard]] static ScanOutput scanDevice(QIODevice& device, const QString& name, const ArchiveGaps& gaps);
    [[nodiscard]] static Row rowOf(const ArchiveScanEntry& entry);
    void applyScan(const ScanOutput& output);
    void buildUi();

    QLabel*             m_archiveTypeLabel = nullptr;
    QLabel*             m_statusLabel      = nullptr;
    QPushButton*        m_updateBtn        = nullptr;
    QPushButton*        m_previewCopyBtn   = nullptr;
    QTreeView*          m_treeView         = nullptr;
    QStandardItemModel* m_model            = nullptr;
    QProgressBar*       m_progressBar      = nullptr;
    QLabel*             m_fileCountLabel   = nullptr;
    QLabel*             m_infoLabel        = nullptr;

    QList<qint64> m_gapPairs;
    QList<Volume> m_volumes;
    bool m_joined = false;
    bool m_listed = false;

    QString  m_filePath;
    uint64_t m_fileSize = 0;
    bool     m_scanning = false;
    bool     m_needsData = false;
    std::function<void()> m_update;
};

} // namespace eMule
