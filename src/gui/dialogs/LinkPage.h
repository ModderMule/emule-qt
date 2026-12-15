#pragma once

/// @file LinkPage.h
/// @brief One link page for File Details (ED2K Link, ed3k Link tabs) and the ed3k Links window:
/// the links, a Link Options box ending in Web Link (https), and Copy to Clipboard.

#include <QList>
#include <QString>
#include <QStringList>
#include <QWidget>

#include <functional>

class QCheckBox;
class QGroupBox;
class QTextEdit;
class QVBoxLayout;

namespace eMule {

class IpcClient;

/// The shared page: subclasses and owners add their boxes with addOption()
class LinkPage : public QWidget {
    Q_OBJECT

public:
    explicit LinkPage(QWidget* parent = nullptr);

    /// The links as built, before the web wrap; shown at once
    void setLinkText(const QString& text);
    [[nodiscard]] const QString& linkText() const { return m_text; }
    [[nodiscard]] QTextEdit* edit() const { return m_edit; }

    /// A box in Link Options, above Web Link
    QCheckBox* addOption(const QString& text, const QString& tip = {});

private:
    void showLink();

    QTextEdit*   m_edit = nullptr;
    QGroupBox*   m_group = nullptr;
    QVBoxLayout* m_groupLayout = nullptr;
    QCheckBox*   m_webLink = nullptr;
    QString      m_text;
};

/// ed3k:file links, written by the core (GetEd3kFileLinks 1149): eD2K files by their root once
/// hashed, ed3k files by theirs
class Ed3kLinkPage : public LinkPage {
    Q_OBJECT

public:
    /// One file: MD4 (32 hex) or ed3k root (64 hex), with its name and size
    struct File {
        QString hash;
        QString name;
        qint64 size = 0;
    };

    explicit Ed3kLinkPage(QList<File> files, QWidget* parent = nullptr);

    /// Links built elsewhere (the details' ed3kLink): shown until the core answers
    void setFallback(const QString& text);
    /// The core that writes the links; asks at once
    void setIpc(IpcClient* ipc);

    /// Links of @p files in their order, "" for one without a root; @p apply on @p owner's thread
    static void request(IpcClient* ipc, QObject* owner, const QList<File>& files, bool ed2k,
                        std::function<void(const QStringList&)> apply);
    /// `<a href="link">name</a>` per link
    [[nodiscard]] static QString html(const QList<File>& files, const QStringList& links);

private:
    void refresh();

    QList<File> m_files;
    IpcClient*  m_ipc = nullptr;
    QCheckBox*  m_chkEd2k = nullptr;
    QCheckBox*  m_chkHtml = nullptr;
    int         m_generation = 0;   ///< drops replies a newer request overtook
};

} // namespace eMule
