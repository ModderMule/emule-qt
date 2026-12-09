#pragma once

/// @file ArchivePreviewLoader.h
/// @brief Fills an ArchivePreviewPanel from a download or shared file of any network. Beside a
///        local core the panel reads the file itself; a remote core scans and sends the list.
///        Asks again while the core still fetches the table of contents and the panel shows.

#include "app/IpcClient.h"

#include <QCborMap>
#include <QObject>
#include <QPointer>
#include <QString>

class QTimer;

namespace eMule {

class ArchivePreviewPanel;

class ArchivePreviewLoader : public QObject {
    Q_OBJECT

public:
    /// A child of @p panel; takes over its Update and Create preview file.
    explicit ArchivePreviewLoader(ArchivePreviewPanel* panel, IpcClient* ipc = nullptr);

    void setIpc(IpcClient* ipc) { m_ipc = ipc; }
    /// @p kind "ed2k", "ed3k", "torrent" or "usenet" (GetArchiveListing); nothing asked yet.
    void setSubject(const QString& kind, const QString& id, int index = 0);
    /// Ask the core and list it; without a connection: the panel's own scan.
    void load();
    /// The panel was opened: load() unless done or the user starts scans by hand.
    void activate();
    /// activate() whenever the panel gets shown.
    void setActivateOnShow();
    /// Listing only (a selected row): nothing fetched first, no "Create preview file".
    void setPassive() { m_passive = true; }
    /// The panel was given a file to read by itself: nothing to load on activate().
    void noteScanned() { m_asked = true; }
    /// One reply of GetArchiveListing. Public for tests.
    void apply(const QCborMap& reply);

    /// The core's files are not on this computer.
    [[nodiscard]] bool remoteDisk() const;

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void scanned();
    void request(bool scan);

    ArchivePreviewPanel* m_panel = nullptr;
    QPointer<IpcClient> m_ipc;
    QTimer* m_timer = nullptr;
    QString m_kind;
    QString m_id;
    int m_index = 0;
    QString m_name;                 ///< the archive's, as the core tells
    QString m_shown;                ///< path and index in the panel
    bool m_passive = false;
    bool m_asked = false;           ///< listed or asked for
    bool m_waiting = false;         ///< the core is still fetching headers
    bool m_notHere = false;         ///< a loopback core whose files are not on this disk (container)
};

} // namespace eMule
