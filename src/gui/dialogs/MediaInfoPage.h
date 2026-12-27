#pragma once

/// @file MediaInfoPage.h
/// @brief The Media Info tab of a torrent, a Usenet release or a hoster link: which file, and
///        what the core reads from its start, as soon as that is here.

#include <QCborMap>
#include <QList>
#include <QString>
#include <QWidget>

#include <utility>

class QComboBox;
class QTimer;

namespace eMule {

class IpcClient;
class MediaInfoPanel;

class MediaInfoPage : public QWidget {
    Q_OBJECT

public:
    /// @p kind: "torrent", "usenet" or "hoster" (GetMediaInfo)
    MediaInfoPage(IpcClient* ipc, const QString& kind, QWidget* parent = nullptr);

    /// The download; another one than before: nothing left of that.
    void setSubject(const QString& id);
    /// Its video and audio files as {name, file index}; @p preferred shows until the user
    /// picks another. An index of -1: the core picks the largest.
    void setFiles(const QList<std::pair<QString, int>>& files, int preferred);
    [[nodiscard]] bool hasFiles() const;
    /// Apply one reply of GetMediaInfo. Public for tests.
    void apply(const QCborMap& reply);

    [[nodiscard]] QComboBox* files() const { return m_files; }
    [[nodiscard]] MediaInfoPanel* panel() const { return m_panel; }

protected:
    void showEvent(QShowEvent* event) override;

private:
    /// Another file is shown: asks for it, at once or when the tab opens.
    void restart();
    void load();

    IpcClient* m_ipc = nullptr;
    QString m_kind;
    QString m_id;
    QComboBox* m_files = nullptr;   ///< hidden with a single file
    MediaInfoPanel* m_panel = nullptr;
    QTimer* m_retry = nullptr;
    bool m_picked = false;    ///< by the user: kept over setFiles()
    bool m_done = false;      ///< the answer is final, nothing to ask again
    int m_request = 0;        ///< replies to an older one are dropped
};

} // namespace eMule
