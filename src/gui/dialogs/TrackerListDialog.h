#pragma once

/// @file TrackerListDialog.h
/// @brief A URL list setting, one per line: the I2P trackers, the default trackers of
///        new torrents (#302) and the server.met URLs. Header only, no moc.

#include "dialogs/RememberedSizeDialog.h"
#include "prefs/Preferences.h"

#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QIcon>
#include <QLabel>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QVBoxLayout>

namespace eMule {

class TrackerListDialog final : public RememberedSizeDialog {
    Q_DECLARE_TR_FUNCTIONS(TrackerListDialog)

public:
    struct Texts {
        QString title;
        QString label;
        QString placeholder;
        QString sizeKey;        ///< uistate.yml key: each list keeps its own size
        QStringList defaults;   ///< shipped list for "Reset Defaults"; empty = no such button
        QString defaultsTip;
        bool webUrls = false;   ///< http/https only (server.met), else announce URLs
    };

    TrackerListDialog(const Texts& texts, const QIcon& icon, const QStringList& trackers, QWidget* parent)
        : RememberedSizeDialog(parent)
        , m_sizeKey(texts.sizeKey)
        , m_webUrls(texts.webUrls)
    {
        setWindowTitle(texts.title);
        setWindowIcon(icon);
        auto* layout = new QVBoxLayout(this);
        auto* label = new QLabel(texts.label, this);
        label->setWordWrap(true);
        layout->addWidget(label);
        m_edit = new QPlainTextEdit(this);
        m_edit->setLineWrapMode(QPlainTextEdit::NoWrap);
        m_edit->setPlaceholderText(texts.placeholder);
        m_edit->setPlainText(trackers.join(QLatin1Char('\n')));
        layout->addWidget(m_edit, 1);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
        if (!texts.defaults.isEmpty()) {
            auto* reset = buttons->addButton(tr("Reset Defaults"), QDialogButtonBox::ResetRole);
            reset->setToolTip(texts.defaultsTip);
            connect(reset, &QPushButton::clicked, this,
                    [this, list = texts.defaults] { m_edit->setPlainText(list.join(QLatin1Char('\n'))); });
        }
        connect(buttons, &QDialogButtonBox::accepted, this, &TrackerListDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        layout->addWidget(buttons);
        resize(560, 320);
    }

    /// The lines: trimmed, empty and duplicate ones dropped.
    [[nodiscard]] QStringList trackers() const
    {
        QStringList out;
        for (const QString& line : m_edit->toPlainText().split(QLatin1Char('\n')))
            if (const QString t = line.trimmed(); !t.isEmpty() && !out.contains(t))
                out << t;
        return out;
    }

    void accept() override
    {
        if (m_webUrls) {
            if (const QString bad = Preferences::badWebUrl(trackers()); !bad.isEmpty()) {
                QMessageBox::warning(this, windowTitle(), tr("Not an http or https URL:\n%1").arg(bad));
                return;
            }
        } else if (const QString bad = Preferences::badAnnounceUrl(trackers()); !bad.isEmpty()) {
            QMessageBox::warning(this, windowTitle(),
                                 tr("Not an announce URL (http, https or udp):\n%1").arg(bad));
            return;
        }
        RememberedSizeDialog::accept();
    }

protected:
    [[nodiscard]] QString sizeKey() const override { return m_sizeKey; }

private:
    QString m_sizeKey;
    bool m_webUrls = false;
    QPlainTextEdit* m_edit = nullptr;
};

} // namespace eMule
