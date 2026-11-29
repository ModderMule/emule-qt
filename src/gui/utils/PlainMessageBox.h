#pragma once

/// @file PlainMessageBox.h
/// @brief QMessageBox statics for texts with remote parts (link names, set titles).
///
/// QMessageBox guesses the format: a name with tags would show as rich text, with
/// clickable links and loaded images. Always plain text here.

#include <QMessageBox>

namespace eMule::PlainMessageBox {

inline QMessageBox::StandardButton show(QMessageBox::Icon icon, QWidget* parent, const QString& title, const QString& text,
                                        QMessageBox::StandardButtons buttons, QMessageBox::StandardButton defaultButton)
{
    QMessageBox box(icon, title, text, buttons, parent);
    box.setTextFormat(Qt::PlainText);
    if (defaultButton != QMessageBox::NoButton)
        box.setDefaultButton(defaultButton);
    return static_cast<QMessageBox::StandardButton>(box.exec());
}

inline QMessageBox::StandardButton question(QWidget* parent, const QString& title, const QString& text,
                                            QMessageBox::StandardButtons buttons = QMessageBox::Yes | QMessageBox::No,
                                            QMessageBox::StandardButton defaultButton = QMessageBox::NoButton)
{
    return show(QMessageBox::Question, parent, title, text, buttons, defaultButton);
}

inline QMessageBox::StandardButton warning(QWidget* parent, const QString& title, const QString& text,
                                           QMessageBox::StandardButtons buttons = QMessageBox::Ok,
                                           QMessageBox::StandardButton defaultButton = QMessageBox::NoButton)
{
    return show(QMessageBox::Warning, parent, title, text, buttons, defaultButton);
}

inline QMessageBox::StandardButton information(QWidget* parent, const QString& title, const QString& text,
                                               QMessageBox::StandardButtons buttons = QMessageBox::Ok,
                                               QMessageBox::StandardButton defaultButton = QMessageBox::NoButton)
{
    return show(QMessageBox::Information, parent, title, text, buttons, defaultButton);
}

} // namespace eMule::PlainMessageBox
