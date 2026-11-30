#pragma once

/// @file ArchivePreviewPage.h
/// @brief The Archive Preview tab of a torrent or a Usenet release: which archive, and what it
///        holds as far as it is here. The core fetches its table of contents first.

#include <QCborMap>
#include <QList>
#include <QString>
#include <QWidget>

#include <utility>

class QComboBox;

namespace eMule {

class ArchivePreviewLoader;
class ArchivePreviewPanel;
class IpcClient;

class ArchivePreviewPage : public QWidget {
    Q_OBJECT

public:
    /// @p kind: "torrent" or "usenet" (GetArchiveListing)
    ArchivePreviewPage(IpcClient* ipc, const QString& kind, QWidget* parent = nullptr);

    /// The torrent or release; another one than before: nothing left of that.
    void setSubject(const QString& id);
    /// The archives in it as {name, file index}; a choice made stays.
    void setFiles(const QList<std::pair<QString, int>>& files);
    [[nodiscard]] bool hasFiles() const;
    /// List file @p fileIndex, its table of contents fetched first.
    void showFile(int fileIndex);
    /// The tab was opened: lists the file picked unless done or the user starts scans by hand.
    void activate();
    /// Apply one reply of GetArchiveListing and list the file. Public for tests.
    void setPreview(const QCborMap& preview);

    [[nodiscard]] QComboBox* files() const { return m_files; }
    [[nodiscard]] ArchivePreviewPanel* panel() const { return m_panel; }

private:
    /// The file picked is the loader's subject.
    void pick();
    [[nodiscard]] int currentIndex() const;

    QString m_kind;
    QString m_id;
    QComboBox* m_files = nullptr;
    ArchivePreviewPanel* m_panel = nullptr;
    ArchivePreviewLoader* m_loader = nullptr;
    int m_wanted = -1;           ///< file index to pick once the files are known
};

} // namespace eMule
