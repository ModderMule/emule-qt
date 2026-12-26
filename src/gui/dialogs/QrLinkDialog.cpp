#include "pch.h"
/// @file QrLinkDialog.cpp
/// @brief A link as QR code — implementation.

#include "dialogs/QrLinkDialog.h"

#include "utils/DialogSizing.h"
#include "utils/qrcodegen/qrcodegen.hpp"

#include <QApplication>
#include <QClipboard>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QPushButton>
#include <QVBoxLayout>

namespace eMule {

namespace {

/// Black-on-white QR of @p text, 4-module quiet zone; @p side: about its width in px
QImage qrImage(const QString& text, int side)
{
    using qrcodegen::QrCode;
    // a long link: fewer, larger modules matter more to a camera than error correction
    const QrCode qr = QrCode::encodeText(text.toUtf8().constData(), text.size() > 700 ? QrCode::Ecc::LOW : QrCode::Ecc::MEDIUM);
    constexpr int border = 4;
    const int n = qr.getSize() + 2 * border;
    QImage img(n, n, QImage::Format_Mono);
    img.fill(1);
    for (int y = 0; y < qr.getSize(); ++y)
        for (int x = 0; x < qr.getSize(); ++x)
            if (qr.getModule(x, y))
                img.setPixel(x + border, y + border, 0);
    const int scale = std::clamp(side / n, 4, 6);
    return img.scaled(n * scale, n * scale, Qt::IgnoreAspectRatio, Qt::FastTransformation);
}

} // namespace

QrLinkDialog::QrLinkDialog(const QString& title, const QString& intro, const QString& note, QWidget* parent)
    : RememberedSizeDialog(parent)
{
    setWindowTitle(title);
    m_layout = new QVBoxLayout(this);
    m_layout->addWidget(addText(intro, false));

    m_code = new QLabel(this);
    m_code->setAlignment(Qt::AlignCenter);
    m_code->setWordWrap(true);
    m_layout->addWidget(m_code, 1);

    auto* linkRow = new QHBoxLayout;
    m_edit = new QLineEdit(this);
    m_edit->setReadOnly(true);
    auto* copyBtn = new QPushButton(tr("Copy Link"), this);
    linkRow->addWidget(m_edit, 1);
    linkRow->addWidget(copyBtn);
    m_layout->addLayout(linkRow);

    m_extras = new QVBoxLayout;
    m_layout->addLayout(m_extras);
    m_notes = new QVBoxLayout;
    m_layout->addLayout(m_notes);
    addNote(note);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    m_layout->addWidget(buttons);
    connect(copyBtn, &QPushButton::clicked, this, [this] { QApplication::clipboard()->setText(m_link); });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
}

void QrLinkDialog::setLink(const QString& link)
{
    m_link = link;
    m_edit->setText(link);
    m_edit->setCursorPosition(0);
    if (link.size() > kMaxLink)
        m_code->setText(tr("Too long for a QR code: copy the link."));
    else
        m_code->setPixmap(QPixmap::fromImage(qrImage(link, 420)));
}

void QrLinkDialog::addNote(const QString& text)
{
    if (!text.isEmpty())
        m_notes->addWidget(addText(text, true));
}

void QrLinkDialog::addExtra(QWidget* widget)
{
    m_extras->addWidget(widget);
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

QLabel* QrLinkDialog::addText(const QString& text, bool note)
{
    auto* label = new QLabel(text, this);
    label->setWordWrap(true);
    if (note)
        label->setStyleSheet(QStringLiteral("color: gray; font-style: italic;"));
    DialogSizing::enableHeightForWidth(label);
    return label;
}

} // namespace eMule
