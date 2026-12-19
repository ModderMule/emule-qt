#pragma once

/// @file AddLinksDialog.h
/// @brief Add Links of the Hoster tab and the Link Grabber: links, package name, archive
/// passwords, download folder and "Add paused" (folder and paused remembered per dialog in UiState).

#include "dialogs/FitDialog.h"

#include <QStringList>

#include <functional>

class QCheckBox;
class QDialogButtonBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QVBoxLayout;

namespace eMule {

class IpcClient;
namespace Ipc {
class IpcMessage;
}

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

    /// The request OK sends; the dialog waits with greyed buttons and closes only when the core takes it.
    using Request = std::function<Ipc::IpcMessage()>;
    /// The refusal text of @p reply; empty: taken.
    using Refusal = std::function<QString(const Ipc::IpcMessage& reply)>;
    /// Without one OK closes at once. @p refusal: replyError() if not given.
    void setSubmit(Request request, Refusal refusal = {});
    /// The reply's {error} (a dropped link, too); the core's "no new links" as noNewLinks().
    [[nodiscard]] static QString replyError(const Ipc::IpcMessage& reply);
    [[nodiscard]] static QString noNewLinks();

    void done(int result) override;

protected:
    /// @p prefill one link per line; @p paused, @p dir: remembered "Add paused" and "Download to";
    /// @p ipc: browses the core's disk
    AddLinksDialog(const QString& title, const QString& linksLabel, const QString& packageTip,
                   const QStringList& prefill, bool paused, const QString& dir, IpcClient* ipc, QWidget* parent);

    /// Puts @p w above "Add paused" (a subclass' own options).
    void addOption(QWidget* w);
    /// Shows @p w in place of the links box (a subclass' own list).
    void replaceLinksBox(QWidget* w);
    void setPackageName(const QString& name);
    void setPasswords(const QStringList& passwords);
    /// Accepted: stores "Add paused" and "Download to" for next time.
    virtual void remember(bool paused, const QString& dir) = 0;

private:
    void browseDir();
    void submit();
    void setBusy(bool busy);
    [[nodiscard]] static QStringList nonEmptyLines(const QString& text);

    IpcClient* m_ipc = nullptr;
    QVBoxLayout* m_options = nullptr;
    QPlainTextEdit* m_links = nullptr;
    QLineEdit* m_package = nullptr;
    QPlainTextEdit* m_passwords = nullptr;
    QLineEdit* m_dir = nullptr;
    QCheckBox* m_paused = nullptr;
    QLabel* m_error = nullptr;
    QDialogButtonBox* m_buttons = nullptr;
    Request m_request;
    Refusal m_refusal;
    bool m_busy = false;
};

/// Hoster tab: the links become downloads at once.
class HosterAddLinksDialog : public AddLinksDialog {
    Q_OBJECT

public:
    HosterAddLinksDialog(const QStringList& prefill, IpcClient* ipc, QWidget* parent = nullptr);

protected:
    HosterAddLinksDialog(const QString& title, const QString& linksLabel, IpcClient* ipc, QWidget* parent);

    void remember(bool paused, const QString& dir) override;
};

/// Hoster tab, links of a container (DLC, Click'n'Load, copied links): a checkable list in place of
/// the links box, the rest as Add Links.
class HosterContainerLinksDialog : public HosterAddLinksDialog {
    Q_OBJECT

public:
    struct Link {
        QString url;
        QString name;
        QString package; ///< the container's package; empty: none
        qint64 size = 0;
    };

    /// @p package, @p passwords: prefilled; @p showPackages: rows say their container package
    HosterContainerLinksDialog(const QString& title, const QString& label, const QList<Link>& links,
                               const QString& package, const QStringList& passwords, bool showPackages,
                               IpcClient* ipc, QWidget* parent = nullptr);

    /// Indexes into the links handed in, the checked ones.
    [[nodiscard]] QList<int> checkedLinks() const;

    void done(int result) override;

private:
    QListWidget* m_list = nullptr;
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
