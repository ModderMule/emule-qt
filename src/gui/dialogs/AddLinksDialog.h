#pragma once

/// @file AddLinksDialog.h
/// @brief Add Links of the Hoster tab and the Link Grabber: links, package name, archive
/// passwords, download folder and "Add paused" (folder and paused remembered per dialog in UiState).

#include "dialogs/FitDialog.h"

#include <QStringList>

class QCheckBox;
class QLineEdit;
class QPlainTextEdit;
class QVBoxLayout;

namespace eMule {

class IpcClient;

class AddLinksDialog : public FitDialog {
    Q_OBJECT

public:
    /// The non-empty lines of the links box, trimmed.
    [[nodiscard]] QStringList links() const;
    [[nodiscard]] QString linksText() const;
    [[nodiscard]] QString packageName() const;
    /// Archive passwords, one per line; empty lines dropped.
    [[nodiscard]] QStringList passwords() const;
    [[nodiscard]] bool addPaused() const;
    /// "Download to": the files land there and are shared from there; empty: incoming.
    [[nodiscard]] QString downloadDir() const;

    void done(int result) override;

protected:
    /// @p prefill one link per line; @p paused, @p dir: remembered "Add paused" and "Download to";
    /// @p ipc: browses the core's disk
    AddLinksDialog(const QString& title, const QString& linksLabel, const QString& packageTip,
                   const QStringList& prefill, bool paused, const QString& dir, IpcClient* ipc, QWidget* parent);

    /// Puts @p w above "Add paused" (a subclass' own options).
    void addOption(QWidget* w);
    /// Accepted: stores "Add paused" and "Download to" for next time.
    virtual void remember(bool paused, const QString& dir) = 0;

private:
    void browseDir();
    [[nodiscard]] static QStringList nonEmptyLines(const QString& text);

    IpcClient* m_ipc = nullptr;
    QVBoxLayout* m_options = nullptr;
    QPlainTextEdit* m_links = nullptr;
    QLineEdit* m_package = nullptr;
    QPlainTextEdit* m_passwords = nullptr;
    QLineEdit* m_dir = nullptr;
    QCheckBox* m_paused = nullptr;
};

/// Hoster tab: the links become downloads at once.
class HosterAddLinksDialog : public AddLinksDialog {
    Q_OBJECT

public:
    HosterAddLinksDialog(const QStringList& prefill, IpcClient* ipc, QWidget* parent = nullptr);

protected:
    void remember(bool paused, const QString& dir) override;
};

/// Link Grabber: the links are crawled into the list; "Add paused" applies on Start Downloads.
class GrabberAddLinksDialog : public AddLinksDialog {
    Q_OBJECT

public:
    /// @p canDeepCrawl: offers "Deep crawl"
    GrabberAddLinksDialog(const QStringList& prefill, bool canDeepCrawl, IpcClient* ipc, QWidget* parent = nullptr);

    [[nodiscard]] bool deepCrawl() const;

protected:
    void remember(bool paused, const QString& dir) override;

private:
    QCheckBox* m_deep = nullptr;
    bool m_canDeep = false;
};

} // namespace eMule
