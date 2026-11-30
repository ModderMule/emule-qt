#pragma once

/// @file ArchivePreviewPage.h
/// @brief The Archive Preview tab of a torrent or a Usenet release: which archive, and what it
///        holds as far as it is here. The core fetches its table of contents first.

#include "IpcMessage.h"

#include <QCborMap>
#include <QList>
#include <QString>
#include <QWidget>

#include <utility>

class QComboBox;
class QTimer;

namespace eMule {

class ArchivePreviewPanel;
class IpcClient;

class ArchivePreviewPage : public QWidget {
    Q_OBJECT

public:
    /// @p preview: [id, fileIndex, fetch] -> [ok, map]; @p recover: [id, fileIndex] -> [ok, path].
    ArchivePreviewPage(IpcClient* ipc, Ipc::IpcMsgType preview, Ipc::IpcMsgType recover, QWidget* parent = nullptr);

    /// The torrent or release; another one than before: nothing left of that.
    void setSubject(const QString& id);
    /// The archives in it as {name, file index}; a choice made stays.
    void setFiles(const QList<std::pair<QString, int>>& files);
    [[nodiscard]] bool hasFiles() const;
    /// List file @p fileIndex, its table of contents fetched first.
    void showFile(int fileIndex);
    /// The tab was opened: lists the file picked unless done or the user starts scans by hand.
    void activate();
    /// Apply one reply of the preview request and list the file. Public for tests.
    void setPreview(const QCborMap& preview);

    [[nodiscard]] QComboBox* files() const { return m_files; }
    [[nodiscard]] ArchivePreviewPanel* panel() const { return m_panel; }

private:
    void update();
    void createPreviewFile();
    [[nodiscard]] int currentIndex() const;

    IpcClient* m_ipc = nullptr;
    Ipc::IpcMsgType m_previewType;
    Ipc::IpcMsgType m_recoverType;
    QString m_id;
    QComboBox* m_files = nullptr;
    ArchivePreviewPanel* m_panel = nullptr;
    QTimer* m_timer = nullptr;   ///< asks again while the table of contents is missing
    QString m_shown;             ///< path and index in the panel
    int m_wanted = -1;           ///< file index to pick once the files are known
    bool m_asked = false;        ///< the file picked has been listed or asked for
    bool m_waiting = false;      ///< the core is still fetching headers
};

} // namespace eMule
