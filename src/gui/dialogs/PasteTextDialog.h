#pragma once

/// @file PasteTextDialog.h
/// @brief The shape both paste dialogs share: a box, one entry per line, Download.
///
/// PasteLinksDialog and AddNzbUrlDialog differ only in what a line *means* and
/// where it is sent. Everything else — the label, the multi-line box, the
/// Download/Cancel row, enabling Download only when there is something to send,
/// the remembered size — was identical, so it lives here once.
///
/// The chrome arrives through the constructor rather than through virtual
/// getters on purpose: the base builds its UI in its own constructor, and a
/// virtual call from there still dispatches to the base.

#include "dialogs/RememberedSizeDialog.h"
#include <QSize>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

class QCheckBox;
class QComboBox;
class QHBoxLayout;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;

namespace eMule {

class PasteTextDialog : public RememberedSizeDialog {
    Q_OBJECT

public:
    /// Asks the user for a new category; calls back with its index and the
    /// updated name list once the core has it (never when cancelled).
    using NewCategoryFn =
        std::function<void(std::function<void(int index, const QStringList& names)>)>;

    /// Everything the subclasses differ in visually.
    struct Chrome {
        QString title;
        QString iconPath;
        QString label;
        QString placeholder;
        QString acceptText;
        QSize   defaultSize{450, 250};

        /// Label for an optional password row under the box, empty for none.
        /// Only the NZB dialogs want it — a paste of ED2K links has nothing to
        /// decrypt — so it is a field rather than a second base class.
        QString passwordLabel{};

        /// Show the box read-only, for a dialog that lists what the user already
        /// picked rather than asking them to type it. The accept button then
        /// stays enabled, since there is nothing for them to type into.
        bool readOnlyText = false;

        /// Offer a category / priority / start-paused row, and what to put in
        /// the category box: one entry per category in the user's own order,
        /// index 0 first. Empty for no row, which is every dialog but the two
        /// NZB ones — the same call Chrome::passwordLabel makes.
        QStringList queueCategories{};

        /// With queueCategories: only the category box, without priority and
        /// "Start paused" — an eD2K paste has a category and nothing else to choose.
        bool categoryOnly = false;

        /// With queueCategories: a "New..." entry last in the category box (report #93).
        NewCategoryFn newCategory{};

        /// Label for an optional "save to" folder row, empty for none. The
        /// torrent dialogs want it; empty text there means the daemon's default.
        QString savePathLabel{};

        /// A lone "Start paused" box, for a dialog without the queue row.
        bool pausedOption = false;

        /// More check boxes under it, top to bottom (the torrent dialogs' "stop after
        /// metadata" and "I2P only"); empty for none.
        QStringList optionLabels{};
    };

protected:
    explicit PasteTextDialog(const Chrome& chrome, QWidget* parent = nullptr);

    /// Everything in the box, trimmed.
    [[nodiscard]] QString text() const;

    /// What was typed in the password row, or an empty string when the chrome
    /// asked for no row. Not trimmed: an archive passphrase is opaque bytes and
    /// a leading space is legal in one.
    [[nodiscard]] QString password() const;

    /// The category index picked, or 0 for "no category" — which is also what
    /// the daemon reads as "nobody chose", so auto-categorisation still runs.
    [[nodiscard]] int queueCategory() const;

    /// -2..+2, 0 when the chrome asked for no row.
    [[nodiscard]] int queuePriority() const;

    /// Whether to queue the release without starting it.
    [[nodiscard]] bool queuePaused() const;

    /// What both start with.
    void setQueueCategory(int category);
    void setQueuePaused(bool paused);

    /// Box @p index of Chrome::optionLabels; nullopt when there is none or it is disabled.
    [[nodiscard]] std::optional<bool> option(int index) const;
    /// Its state, whether it can be changed, and its tooltip.
    void setOption(int index, bool checked, bool enabled, const QString& toolTip = {});

    /// The save-to row, trimmed; empty when there is no row or nothing typed.
    [[nodiscard]] QString savePath() const;

    /// Show the save-to row's Browse… button. Only for a local core: a remote
    /// core's folders are not this machine's.
    void setSavePathBrowsable(bool browsable);

    /// One entry per line, trimmed, blanks dropped.
    [[nodiscard]] QStringList lines() const;

    /// Replace the box's contents — used to leave only the entries that failed,
    /// so a retry does not re-send the ones that worked.
    void setLines(const QStringList& lines);

    /// Fill the empty box with @p links, the clipboard's links for this dialog;
    /// an empty list (nothing this dialog takes) leaves the box empty.
    void prefill(const QStringList& links);

    /// Hold the accept button while requests are out. Both subclasses send over
    /// IPC and wait, and without this a second click queues everything twice.
    void setBusy(bool busy);

    /// A button left of Accept/Cancel, for an action that is not an answer — the
    /// place QDialogButtonBox gives an ActionRole button.
    QPushButton* addActionButton(const QString& text);

    /// Show @p widget where the box was (the box stays, hidden: lines() and
    /// setLines() still work). For a read-only list better shown another way.
    void replaceTextBox(QWidget* widget);

    /// Replace the label above the box.
    void setBoxLabel(const QString& text);

    /// Called when the accept button is pressed. The subclass decides whether
    /// and when to accept() — neither of these dialogs can close synchronously,
    /// because both are waiting on the daemon.
    virtual void onAccepted() = 0;

private:
    /// Fill the category box with @p names (index = item data), "New..." last when offered.
    void fillCategories(const QStringList& names, bool offerNew);

    QLabel* m_label = nullptr;
    QPlainTextEdit* m_edit = nullptr;
    QLineEdit* m_password = nullptr;   ///< null unless Chrome::passwordLabel was set

    /// All null unless Chrome::queueCategories was non-empty.
    QComboBox* m_category = nullptr;
    QComboBox* m_priority = nullptr;
    QCheckBox* m_paused = nullptr;
    int m_categoryPicked = 0;            ///< box row before "New..." was picked
    QList<QCheckBox*> m_options;         ///< one per Chrome::optionLabels
    QLineEdit* m_savePath = nullptr;     ///< null unless Chrome::savePathLabel was set
    QPushButton* m_savePathBrowse = nullptr;
    QPushButton* m_acceptBtn = nullptr;
    QHBoxLayout* m_buttonRow = nullptr;
    QString m_acceptText;
    bool m_readOnlyText = false;
};

} // namespace eMule
