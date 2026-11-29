/// @file HosterPuzzleDialog.cpp
/// @brief A hoster's puzzle — implementation.

#include "pch.h"
#include "dialogs/HosterPuzzleDialog.h"

#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QPushButton>
#include <QVBoxLayout>

namespace eMule {

HosterPuzzleDialog::HosterPuzzleDialog(const QByteArray& image, const QString& host, const QString& fileName,
                                       const QString& explain, int timeoutS, QWidget* parent,
                                       const QUrl& page, const QString& login)
    : FitDialog(parent)
    , m_host(host)
    , m_left(timeoutS > 0 ? timeoutS : 300)
{
    setWindowTitle(tr("Puzzle from %1").arg(host));
    auto* layout = new QVBoxLayout(this);
    if (!fileName.isEmpty()) {
        auto* file = new QLabel(tr("For %1").arg(fileName), this);
        file->setTextFormat(Qt::PlainText);
        layout->addWidget(file);
    } else if (!login.isEmpty()) {
        auto* account = new QLabel(tr("To log in as %1").arg(login), this);
        account->setTextFormat(Qt::PlainText);
        layout->addWidget(account);
    }
    const bool browser = page.scheme() == QLatin1StringView("https");
    if (browser) {
        auto* how = new QLabel(tr("%1 asks for a captcha that only a browser can show. Open the page, solve the captcha "
                                  "there, then copy the whole text of its Response box and paste it here within two "
                                  "minutes.\n\nThe window closes by itself when a captcha solver service is faster.")
                                   .arg(host),
                               this);
        how->setWordWrap(true);
        how->setTextFormat(Qt::PlainText);
        layout->addWidget(how);
        auto* open = new QPushButton(tr("Open Browser"), this);
        open->setAutoDefault(false);
        open->setToolTip(page.toString());
        connect(open, &QPushButton::clicked, this, [page] { QDesktopServices::openUrl(page); });
        layout->addWidget(open);
    } else {
        auto* picture = new QLabel(this);
        picture->setAlignment(Qt::AlignCenter);
        // the bytes come from a hoster's page: only decoded as an image, never shown as text
        QImage img = QImage::fromData(image);
        if (img.isNull()) {
            picture->setText(tr("The puzzle image could not be shown."));
        } else {
            if (img.width() < 200)
                img = img.scaledToWidth(img.width() * 2, Qt::SmoothTransformation);
            picture->setPixmap(QPixmap::fromImage(img));
        }
        layout->addWidget(picture);
    }
    if (!explain.isEmpty()) {
        auto* hint = new QLabel(explain, this);
        hint->setWordWrap(true);
        hint->setTextFormat(Qt::PlainText);
        layout->addWidget(hint);
    }
    m_edit = new QLineEdit(this);
    m_edit->setPlaceholderText(browser ? tr("Paste the response") : tr("Type what the image shows"));
    layout->addWidget(m_edit);
    m_countdown = new QLabel(this);
    layout->addWidget(m_countdown);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok, this);
    auto* skip = buttons->addButton(tr("Skip"), QDialogButtonBox::RejectRole);
    skip->setToolTip(login.isEmpty() ? tr("Skip this puzzle; another link of the file is tried. Retry asks again.")
                                     : tr("Skip this puzzle; the login is not checked. Check asks again."));
    // ActionRole: a RejectRole button's box handler runs before ours and rejects with the flag unset
    auto* skipHoster = buttons->addButton(tr("Skip hoster"), QDialogButtonBox::ActionRole);
    skipHoster->setVisible(login.isEmpty());
    skipHoster->setToolTip(tr("Skip every puzzle of %1 until you retry a download there").arg(host));
    connect(skipHoster, &QPushButton::clicked, this, [this] {
        m_skipHoster = true;
        reject();
    });
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
    m_timer.setInterval(1000);
    connect(&m_timer, &QTimer::timeout, this, &HosterPuzzleDialog::tick);
    m_timer.start();
    tick();
    m_edit->setFocus();
}

void HosterPuzzleDialog::closeSilently()
{
    m_sent = true;
    m_timer.stop();
    reject();
}

void HosterPuzzleDialog::done(int result)
{
    if (!m_sent) {
        m_sent = true;
        m_timer.stop();
        const bool accepted = result == QDialog::Accepted;
        emit answered(accepted ? m_edit->text().trimmed() : QString(), !accepted && m_skipHoster);
    }
    QDialog::done(result);
}

void HosterPuzzleDialog::tick()
{
    m_countdown->setText(tr("%n second(s) left", nullptr, m_left));
    if (--m_left < 0)
        reject();
}

} // namespace eMule
