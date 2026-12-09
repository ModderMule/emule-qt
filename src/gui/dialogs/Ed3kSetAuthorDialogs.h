#pragma once

/// @file Ed3kSetAuthorDialogs.h
/// @brief Sets with several authors (multi-author-set.md, My ed3k Sets): the rules of open parts
/// (§3.1: folder, limits, issuers, changes per author), a folder handed to another author's set
/// (§2 mount), a certificate for an author (§3.2), joining a set as a co-owner (§1). Each asks
/// and gives the IPC map of Ed3kOwnSetControl / IssueEd3kCert / JoinEd3kCoOwner; nullopt: cancelled.

#include "dialogs/RememberedSizeDialog.h"

#include <QCborMap>

#include <optional>

class QCheckBox;
class QLineEdit;
class QSpinBox;
class QTableWidget;

namespace eMule {

/// The rules of open parts of a set (Ed3kOwnSetControl 6).
class Ed3kSetRulesDialog : public RememberedSizeDialog {
    Q_OBJECT

public:
    /// @p open: the rules now (GetEd3kOwnSets "open"; empty: none).
    Ed3kSetRulesDialog(const QCborMap& open, const QString& title, QWidget* parent = nullptr);

    /// {dir, maxSize, maxFiles, issuers, changes}; no dir: no open parts.
    [[nodiscard]] QCborMap rules() const;

    [[nodiscard]] static std::optional<QCborMap> ask(QWidget* parent, const QCborMap& open, const QString& title);

private:
    void accept() override;
    void onEnabled();

    QCheckBox* m_enabled = nullptr;
    QLineEdit* m_dir = nullptr;
    QSpinBox* m_maxSize = nullptr;    ///< MiB, 0: the caps alone
    QSpinBox* m_maxFiles = nullptr;
    QTableWidget* m_issuers = nullptr;
    QTableWidget* m_changes = nullptr;
    QWidget* m_body = nullptr;
};

/// A folder handed to another author's set (Ed3kOwnSetControl 8): {path, link, maxSize, maxFiles}.
class Ed3kSetMountDialog : public FitDialog {
    Q_OBJECT

public:
    explicit Ed3kSetMountDialog(QWidget* parent = nullptr);
    [[nodiscard]] static std::optional<QCborMap> ask(QWidget* parent);

private:
    QLineEdit* m_path = nullptr;
    QLineEdit* m_link = nullptr;
    QSpinBox* m_maxSize = nullptr;
    QSpinBox* m_maxFiles = nullptr;
};

/// A certificate of this node's issuer key (IssueEd3kCert): {authorKey, name, days}.
class Ed3kIssueCertDialog : public FitDialog {
    Q_OBJECT

public:
    explicit Ed3kIssueCertDialog(QWidget* parent = nullptr);
    [[nodiscard]] static std::optional<QCborMap> ask(QWidget* parent);

private:
    QLineEdit* m_author = nullptr;
    QLineEdit* m_name = nullptr;
    QSpinBox* m_days = nullptr;
};

/// Joining another's set as a co-owner (JoinEd3kCoOwner): {invite, title, folder}.
class Ed3kJoinCoOwnerDialog : public FitDialog {
    Q_OBJECT

public:
    /// @p coOwnerKey: this node's co-owner key, shown to hand to the owner first.
    Ed3kJoinCoOwnerDialog(const QString& coOwnerKey, QWidget* parent = nullptr);
    [[nodiscard]] static std::optional<QCborMap> ask(QWidget* parent, const QString& coOwnerKey);

private:
    void accept() override;

    QLineEdit* m_invite = nullptr;
    QLineEdit* m_title = nullptr;
    QLineEdit* m_folder = nullptr;
};

} // namespace eMule
