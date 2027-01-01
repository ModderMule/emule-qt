#include "pch.h"

/// @file FileTypeIcons.cpp
/// @brief The file-type icon every list column 0 draws beside a name.

#include "utils/FileTypeIcons.h"

#include "app/SkinIcons.h"
#include "utils/OtherFunctions.h"
#include "utils/SystemFileIcon.h"

#include <QHash>

#include <algorithm>

namespace eMule {

namespace {

bool s_systemIcons = false;

/// Our icon file for a type string
QString typeIconPath(const QString& type)
{
    if (type == u"Audio")
        return QStringLiteral(":/icons/FileTypeAudio.ico");
    if (type == u"Video")
        return QStringLiteral(":/icons/FileTypeVideo.ico");
    if (type == u"Image")
        return QStringLiteral(":/icons/FileTypePicture.ico");
    if (type == u"Doc")
        return QStringLiteral(":/icons/FileTypeDocument.ico");
    if (type == u"Pro")
        return QStringLiteral(":/icons/FileTypeProgram.ico");
    if (type == u"Arc")
        return QStringLiteral(":/icons/FileTypeArchive.ico");
    if (type == u"Iso")
        return QStringLiteral(":/icons/FileTypeCDImage.ico");
    if (type == u"EmuleCollection")
        return QStringLiteral(":/icons/emuleCollectionFileType.ico");
    return QStringLiteral(":/icons/FileTypeAny.ico");
}

/// Extension in lower case, empty if it cannot be one (release names: "x264-GRP", "0 final cut")
QString plainExtension(const QString& fileName)
{
    const qsizetype dot = fileName.lastIndexOf(u'.');
    const qsizetype len = fileName.size() - dot - 1;
    if (dot < 0 || len < 1 || len > 15)
        return {};
    const QString ext = fileName.mid(dot + 1).toLower();
    const bool plain = ext == u"dvr-ms" || std::ranges::all_of(ext, [](QChar c) {
        return (c >= u'a' && c <= u'z') || (c >= u'0' && c <= u'9');
    });
    return plain ? ext : QString();
}

} // namespace

QIcon fileTypeIcon(const QString& type)
{
    static QHash<QString, QIcon> cache;
    auto it = cache.find(type);
    if (it == cache.end())
        it = cache.insert(type, skinIcon(typeIconPath(type)));
    return *it;
}

void setSystemFileIcons(bool on)
{
    s_systemIcons = on;
}

FileIcon fileIcon(const QString& type, const QString& fileName)
{
    // our own files keep our icon, and a skin's icons win over the desktop's
    if (s_systemIcons && type != u"EmuleCollection"
        && SkinIcons::instance().file(typeIconPath(type)).isEmpty()) {
        if (const QString ext = plainExtension(fileName); !ext.isEmpty()) {
            // per extension, as MFC m_aExtToSysImgIdx; null: not registered
            static QHash<QString, QIcon> cache;
            auto it = cache.find(ext);
            if (it == cache.end())
                it = cache.insert(ext, systemIconForExtension(ext));
            if (!it->isNull())
                return {*it, u'.' + ext};
        }
    }
    return {fileTypeIcon(type), type};
}

QIcon fileTypeIconForName(const QString& fileName)
{
    return fileIcon(getFileTypeByName(fileName), fileName).icon;
}

} // namespace eMule
