#pragma once

/// @file SimilarFilesPanel.h
/// @brief "Similar Files" detail tab: our own files (downloads, shared, known.met)
///        whose names look like this one. Not a network search.
///
/// Costs nothing until the tab is first shown: no child widgets, no request. Then the
/// core scans the names it holds once (FindSimilarFiles) and forgets them; no index.

#include <QPointer>
#include <QString>
#include <QWidget>

class QCborArray;
class QLabel;
class QTabWidget;

namespace eMule {

class IpcClient;

class SimilarFilesPanel : public QWidget {
    Q_OBJECT

public:
    /// @p excludeSame: @p hash is one of ours (a download): leave it out. Otherwise a
    /// file with that hash is listed at 100 %.
    SimilarFilesPanel(IpcClient* ipc, const QString& fileName, const QString& hash,
                      bool excludeSame, QWidget* parent = nullptr);

    /// Adds the tab under "Show more controls" and with a core; otherwise nothing.
    static void addTo(QTabWidget* tabs, IpcClient* ipc, const QString& fileName,
                      const QString& hash, bool excludeSame);

protected:
    void showEvent(QShowEvent* event) override;

private:
    void request();
    void showRows(const QCborArray& rows);
    void showMessage(const QString& text);

    QPointer<IpcClient> m_ipc;
    QString m_fileName;
    QString m_hash;
    bool m_excludeSame = false;
    bool m_started = false;
    QLabel* m_status = nullptr;
};

} // namespace eMule
