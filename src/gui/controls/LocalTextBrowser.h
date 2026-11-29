#pragma once

/// @file LocalTextBrowser.h
/// @brief QTextBrowser that loads nothing but built-in (qrc) resources.
///
/// QTextBrowser loads images by itself: file://host/share in a remote text would
/// make Windows log in there. Texts are escaped anyway, this is the second line.

#include <QTextBrowser>
#include <QUrl>

namespace eMule {

class LocalTextBrowser : public QTextBrowser {
public:
    using QTextBrowser::QTextBrowser;

protected:
    QVariant loadResource(int type, const QUrl& name) override
    {
        const bool builtIn = name.scheme() == QLatin1StringView("qrc")
                             || (name.scheme().isEmpty() && name.path().startsWith(QLatin1StringView(":/")));
        return builtIn ? QTextBrowser::loadResource(type, name) : QVariant();
    }
};

} // namespace eMule
