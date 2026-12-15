#pragma once

/// @file WebShareLink.h
/// @brief "Web Link" option of the ED2K / ed3k Link tabs: wraps a link as
///        https://emule-qt.org/open/#<link>, which chat apps and browsers open.
///        A DLC container rides as /open/#dlc:<base64>; the page posts it to Click'n'Load.
///
/// The link sits in the URL fragment only, so it never reaches the web server. It is
/// percent-encoded as a whole (also '|' and '%'), and the page's JS decodes it once:
/// the copied link is byte for byte the original. unwrap() reverses it for pasted text.
/// Header-only so the tests that compile single dialog sources need no extra .cpp.

#include "app/AppConfig.h"

#include <QByteArray>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QUrl>

namespace eMule::WebShareLink {

/// Path of the link opener page; the link follows the '#'.
inline constexpr QLatin1StringView kOpenPath{"/open/#"};

/// Fragment prefix of a DLC container (not a link: unwrap() leaves it, dlcOf() reads it).
inline constexpr QLatin1StringView kDlcPrefix{"dlc:"};

/// An emule-qt.org/open/#… URL; group 1 is the fragment.
[[nodiscard]] inline const QRegularExpression& openUrlPattern()
{
    static const QRegularExpression url(QStringLiteral("https?://(?:www\\.)?emule-qt\\.org/open/#(\\S+)"),
                                        QRegularExpression::CaseInsensitiveOption);
    return url;
}

/// A whole DLC: base64 only ('=' mid-string too: data and key), longer than its 88-char key.
[[nodiscard]] inline bool isDlcBase64(QStringView b64)
{
    static const QRegularExpression valid(QStringLiteral("^[A-Za-z0-9+/=]{89,}$"));
    return valid.matchView(b64).hasMatch();
}

/// True for link text the opener takes: eD2K, ed3k and magnet links.
[[nodiscard]] inline bool isShareable(QStringView link)
{
    return link.startsWith(u"ed2k://", Qt::CaseInsensitive) || link.startsWith(u"ed3k:", Qt::CaseInsensitive)
        || link.startsWith(u"magnet:?", Qt::CaseInsensitive);
}

/// One link as its web URL. Only ':' and '/' stay as they are (readable scheme).
[[nodiscard]] inline QString wrap(const QString& link)
{
    return QString(kWebsiteUrl) + kOpenPath
         + QString::fromLatin1(QUrl::toPercentEncoding(link, QByteArrayLiteral(":/")));
}

/// Link tab text with every link wrapped: a plain link line whole, an HTML anchor's href.
/// Other lines (the media info line under an HTML link) stay as they are.
[[nodiscard]] inline QString wrapText(const QString& text)
{
    static const QRegularExpression href(QStringLiteral("href=\"((?:ed2k|ed3k|magnet):[^\"]*)\""),
                                         QRegularExpression::CaseInsensitiveOption);
    QStringList lines = text.split(QLatin1Char('\n'));
    for (QString& line : lines) {
        const QString trimmed = line.trimmed();
        if (isShareable(trimmed)) {
            line = wrap(trimmed);
            continue;
        }
        QString out;
        qsizetype last = 0;
        for (auto it = href.globalMatch(line); it.hasNext();) {
            const auto m = it.next();
            out += QStringView(line).mid(last, m.capturedStart(1) - last);
            // the core percent-encodes names, so an href holds no '&' or '"' to unescape
            out += wrap(m.captured(1)).toHtmlEscaped();
            last = m.capturedEnd(1);
        }
        if (last > 0)
            line = out + QStringView(line).mid(last);
    }
    return lines.join(QLatin1Char('\n'));
}

/// @p text with each emule-qt.org/open/#… URL replaced by the link it carries, so a
/// pasted web link imports like the link itself. Other text comes back unchanged.
[[nodiscard]] inline QString unwrap(const QString& text)
{
    if (!text.contains(QStringLiteral("/open/#"), Qt::CaseInsensitive))
        return text;
    QString out;
    qsizetype last = 0;
    for (auto it = openUrlPattern().globalMatch(text); it.hasNext();) {
        const auto m = it.next();
        const QString link = QUrl::fromPercentEncoding(m.captured(1).toUtf8());
        if (!isShareable(link))
            continue;
        out += QStringView(text).mid(last, m.capturedStart(0) - last);
        out += link;
        last = m.capturedEnd(0);
    }
    return last > 0 ? out + QStringView(text).mid(last) : text;
}

/// A .dlc file's text (base64 data + base64 key) as its web URL; empty when it is none.
[[nodiscard]] inline QString wrapDlc(const QByteArray& container)
{
    QString b64 = QString::fromLatin1(container);
    b64.remove(QRegularExpression(QStringLiteral("\\s+")));
    return isDlcBase64(b64) ? QString(kWebsiteUrl) + kOpenPath + kDlcPrefix + b64 : QString();
}

/// The container of an emule-qt.org/open/#dlc:… URL in @p text (first one), as the page reads
/// it: decoded once, whitespace dropped, url-safe base64 too. Empty: none.
[[nodiscard]] inline QByteArray dlcOf(const QString& text)
{
    if (!text.contains(QStringLiteral("/open/#"), Qt::CaseInsensitive))
        return {};
    for (auto it = openUrlPattern().globalMatch(text); it.hasNext();) {
        const QString frag = QUrl::fromPercentEncoding(it.next().captured(1).toUtf8()).trimmed();
        if (!frag.startsWith(kDlcPrefix, Qt::CaseInsensitive))
            continue;
        QString b64 = frag.mid(kDlcPrefix.size());
        b64.remove(QRegularExpression(QStringLiteral("\\s+"))).replace(u'-', u'+').replace(u'_', u'/');
        if (isDlcBase64(b64))
            return b64.toLatin1();
    }
    return {};
}

} // namespace eMule::WebShareLink
