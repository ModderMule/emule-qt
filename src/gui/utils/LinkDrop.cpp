#include "pch.h"
/// @file LinkDrop.cpp
/// @brief Links and collections in a drop — implementation.

#include "utils/LinkDrop.h"
#include "files/Collection.h"
#include "protocol/ED2KLink.h"
#include "utils/Clipboard.h"
#include "utils/WebShareLink.h"

#include <QFile>
#include <QFileInfo>
#include <QMimeData>
#include <QRegularExpression>
#include <QUrl>

namespace eMule::gui {

namespace {

/// Bigger is no link list (runs on every drag move)
constexpr qsizetype kMaxDropText = 1024 * 1024;
/// A .url file is a few lines
constexpr qint64 kMaxUrlFile = 64 * 1024;

QStringList linksInText(const QString& rawText)
{
    if (rawText.isEmpty() || rawText.size() > kMaxDropText)
        return {};
    const QString text = normalizeEd2kLink(WebShareLink::unwrap(rawText));
    QStringList out;
    for (const QString& line : text.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
        // an eD2K name may hold spaces: the rest of the line belongs to the link
        const qsizetype ed2k = line.indexOf(QStringLiteral("ed2k://|"), 0, Qt::CaseInsensitive);
        out << Clipboard::linksIn(ed2k < 0 ? line : line.left(ed2k),
                                  {QLatin1StringView("ed3k:"), QLatin1StringView("magnet:?")});
        if (ed2k >= 0)
            out << line.mid(ed2k).trimmed();
    }
    out.removeDuplicates();
    return out;
}

/// The anchors of an HTML drag: the visible text is often the file name only
QStringList linksInHtml(const QString& html)
{
    if (html.size() > kMaxDropText)
        return {};
    static const QRegularExpression href(QStringLiteral(R"re(\bhref\s*=\s*(?:"([^"]*)"|'([^']*)'))re"),
                                         QRegularExpression::CaseInsensitiveOption);
    QStringList targets;
    for (auto it = href.globalMatch(html); it.hasNext();) {
        const auto m = it.next();
        QString target = m.captured(1) + m.captured(2);
        target.replace(QStringLiteral("&quot;"), QStringLiteral("\""))
            .replace(QStringLiteral("&#39;"), QStringLiteral("'"))
            .replace(QStringLiteral("&amp;"), QStringLiteral("&"));   // last: no double unescape
        targets << target;
    }
    return linksInText(targets.join(QLatin1Char('\n')));
}

/// A Windows Internet shortcut: its "URL=" line
QStringList linksInUrlFile(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    static const QRegularExpression url(QStringLiteral("^\\s*URL\\s*=(.*)$"),
                                        QRegularExpression::CaseInsensitiveOption | QRegularExpression::MultilineOption);
    const auto m = url.match(QString::fromUtf8(file.read(kMaxUrlFile)));
    return m.hasMatch() ? linksInText(m.captured(1).trimmed()) : QStringList();
}

} // namespace

QStringList collectionDropFiles(const QMimeData* mime)
{
    QStringList out;
    if (mime == nullptr || !mime->hasUrls())
        return out;
    for (const QUrl& url : mime->urls()) {
        const QString path = url.isLocalFile() ? url.toLocalFile() : QString();
        if (Collection::hasCollectionExtension(path) && QFileInfo(path).isFile())
            out << path;
    }
    return out;
}

QStringList linkDropLinks(const QMimeData* mime)
{
    if (mime == nullptr)
        return {};
    if (mime->hasHtml()) {
        if (const QStringList links = linksInHtml(mime->html()); !links.isEmpty())
            return links;
    }
    // raw bytes: QUrl refuses "ed2k://|file|…" ('|' is no host character)
    if (const QStringList links = linksInText(QString::fromUtf8(mime->data(QStringLiteral("text/uri-list")))); !links.isEmpty())
        return links;
    if (const QStringList links = linksInText(mime->text()); !links.isEmpty())
        return links;

    QStringList out;
    for (const QUrl& url : mime->urls()) {
        const QString path = url.isLocalFile() ? url.toLocalFile() : QString();
        if (path.endsWith(QStringLiteral(".url"), Qt::CaseInsensitive))
            out << linksInUrlFile(path);
    }
    out.removeDuplicates();
    return out;
}

} // namespace eMule::gui
