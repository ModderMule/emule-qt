#include "pch.h"
/// @file Ed3kFolderFile.cpp
/// @brief What names an ed3k folder — implementation.

#include "utils/Ed3kFolderFile.h"
#include "protocol/ED2KLink.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QMimeData>
#include <QUrl>
#include <QUrlQuery>

namespace eMule::gui {

bool isEd3kFolderPath(const QString& path)
{
    return path.endsWith(QStringLiteral(".ed3kset"), Qt::CaseInsensitive);
}

QStringList ed3kFolderDropFiles(const QMimeData* mime)
{
    QStringList out;
    if (mime == nullptr || !mime->hasUrls())
        return out;
    for (const QUrl& url : mime->urls()) {
        const QString path = url.isLocalFile() ? url.toLocalFile() : QString();
        if (isEd3kFolderPath(path) && QFileInfo(path).isFile())
            out << path;
    }
    return out;
}

QString ed3kFolderFileFilter()
{
    return QCoreApplication::translate("Ed3kFolderFile", "ed3k folders (*.ed3kset)");
}

bool isEd3kFolderLink(const QString& link)
{
    if (link.startsWith(QStringLiteral("ed3k:set?"), Qt::CaseInsensitive))
        return true;
    if (!link.startsWith(QStringLiteral("ed3k:file?"), Qt::CaseInsensitive))
        return false;
    const QUrlQuery query = ed3kLinkQuery(link);
    return isEd3kFolderPath(query.queryItemValue(QStringLiteral("dn"), QUrl::FullyDecoded));
}

} // namespace eMule::gui
