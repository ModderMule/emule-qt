/// @file FileTypeNames.cpp
/// @brief ED2K file types by extension — implementation.

#include "FileTypeNames.h"

#include "Opcodes.h"

#include <algorithm>
#include <array>
#include <span>
#include <vector>

namespace eMule {

bool isPlayableMedia(const QString& fileName)
{
    const ED2KFileType type = getED2KFileTypeID(fileName);
    return type == ED2KFileType::Video || type == ED2KFileType::Audio;
}

bool isPreviewableName(const QString& fileName)
{
    const ED2KFileType type = getED2KFileTypeID(fileName);
    return type == ED2KFileType::Video || type == ED2KFileType::Archive
        || fileName.endsWith(QStringLiteral(".iso"), Qt::CaseInsensitive);
}

namespace {

struct TypeExts {
    ED2KFileType type;
    std::span<const char16_t* const> exts;
};

// the extensions of each type, with the dot
constexpr std::array audioExts = {
    u".mp3", u".mp2", u".mpc", u".wav", u".ogg", u".oga", u".flac",
    u".aac", u".m4a", u".wma", u".ape", u".opus"
};
constexpr std::array videoExts = {
    u".avi", u".mpg", u".mpeg", u".mp4", u".mkv", u".ogm", u".ogv",
    u".wmv", u".mov", u".divx", u".vob", u".flv", u".webm", u".ts",
    u".m4v", u".rm", u".rmvb", u".3gp", u".asf"
};
constexpr std::array imageExts = {
    u".jpg", u".jpeg", u".bmp", u".gif", u".png", u".tiff", u".tif",
    u".psd", u".ico", u".svg", u".webp"
};
constexpr std::array progExts = {
    u".exe", u".com", u".msi", u".dmg", u".app", u".deb", u".rpm",
    u".apk", u".bat", u".cmd", u".sh"
};
constexpr std::array docExts = {
    u".doc", u".docx", u".txt", u".pdf", u".xls", u".xlsx", u".ppt",
    u".pptx", u".htm", u".html", u".rtf", u".odt", u".ods", u".odp",
    u".epub", u".djvu", u".chm"
};
constexpr std::array archiveExts = {
    u".zip", u".rar", u".7z", u".gz", u".bz2", u".xz", u".tar",
    u".ace", u".cab", u".lzh", u".arj", u".tgz", u".tbz", u".tbz2",
    u".txz", u".tzst", u".zst"
};
constexpr std::array cdExts = {
    u".iso", u".bin", u".cue", u".nrg", u".img", u".mdf", u".mds"
};
constexpr std::array emcExts = {u".emulecollection"};

// lookup order of getED2KFileTypeID
constexpr std::array<TypeExts, 8> kTypeExts{{
    {ED2KFileType::Audio, audioExts},
    {ED2KFileType::Video, videoExts},
    {ED2KFileType::Image, imageExts},
    {ED2KFileType::Program, progExts},
    {ED2KFileType::Document, docExts},
    {ED2KFileType::Archive, archiveExts},
    {ED2KFileType::CDImage, cdExts},
    {ED2KFileType::EmuleCollection, emcExts},
}};

} // namespace

ED2KFileType getED2KFileTypeID(const QString& fileName)
{
    const auto dotPos = fileName.lastIndexOf(QChar(u'.'));
    if (dotPos < 0)
        return ED2KFileType::Any;

    const QString ext = fileName.mid(dotPos).toLower();
    for (const auto& t : kTypeExts)
        for (auto e : t.exts)
            if (ext == e) return t.type;
    return ED2KFileType::Any;
}

QStringList ed2kFileTypeExtensions(const QString& typeName)
{
    std::vector<ED2KFileType> types;
    if (typeName == QLatin1StringView(ED2KFTSTR_AUDIO))
        types = {ED2KFileType::Audio};
    else if (typeName == QLatin1StringView(ED2KFTSTR_VIDEO))
        types = {ED2KFileType::Video};
    else if (typeName == QLatin1StringView(ED2KFTSTR_IMAGE))
        types = {ED2KFileType::Image};
    else if (typeName == QLatin1StringView(ED2KFTSTR_DOCUMENT))
        types = {ED2KFileType::Document};
    else if (typeName == QLatin1StringView(ED2KFTSTR_PROGRAM))   // archives and CD images search as "Pro"
        types = {ED2KFileType::Program, ED2KFileType::Archive, ED2KFileType::CDImage};
    else if (typeName == QLatin1StringView(ED2KFTSTR_ARCHIVE))
        types = {ED2KFileType::Archive};
    else if (typeName == QLatin1StringView(ED2KFTSTR_CDIMAGE))
        types = {ED2KFileType::CDImage};
    else if (typeName == QLatin1StringView(ED2KFTSTR_EMULECOLLECTION))
        types = {ED2KFileType::EmuleCollection};
    QStringList out;
    for (const auto& t : kTypeExts)
        // find, not ranges::contains: GCC 12 (Ubuntu 22.04 build) lacks it
        if (std::ranges::find(types, t.type) != types.end())
            for (auto e : t.exts)
                out.append(QString::fromUtf16(e + 1));
    return out;
}

QString ed2kFileTypeSearchTerm(ED2KFileType type)
{
    switch (type) {
    case ED2KFileType::Audio:           return QStringLiteral(ED2KFTSTR_AUDIO);
    case ED2KFileType::Video:           return QStringLiteral(ED2KFTSTR_VIDEO);
    case ED2KFileType::Image:           return QStringLiteral(ED2KFTSTR_IMAGE);
    case ED2KFileType::Document:        return QStringLiteral(ED2KFTSTR_DOCUMENT);
    case ED2KFileType::Program:
    case ED2KFileType::Archive:
    case ED2KFileType::CDImage:         return QStringLiteral(ED2KFTSTR_PROGRAM);
    case ED2KFileType::EmuleCollection: return QStringLiteral(ED2KFTSTR_EMULECOLLECTION);
    default:                            return {};
    }
}

QString ed2kFileTypeSearchTerm(const QString& typeName)
{
    if (typeName == QLatin1StringView(ED2KFTSTR_ARCHIVE) || typeName == QLatin1StringView(ED2KFTSTR_CDIMAGE))
        return QStringLiteral(ED2KFTSTR_PROGRAM);
    return typeName;
}

ED2KFileType ed2kFileTypeSearchID(ED2KFileType type)
{
    switch (type) {
    case ED2KFileType::Audio:
    case ED2KFileType::Video:
    case ED2KFileType::Image:
    case ED2KFileType::Program:
    case ED2KFileType::Document:        return type;
    case ED2KFileType::Archive:
    case ED2KFileType::CDImage:         return ED2KFileType::Program;
    default:                            return ED2KFileType::Any;
    }
}

QString getFileTypeByName(const QString& fileName)
{
    switch (getED2KFileTypeID(fileName)) {
    case ED2KFileType::Audio:           return QStringLiteral(ED2KFTSTR_AUDIO);
    case ED2KFileType::Video:           return QStringLiteral(ED2KFTSTR_VIDEO);
    case ED2KFileType::Image:           return QStringLiteral(ED2KFTSTR_IMAGE);
    case ED2KFileType::Document:        return QStringLiteral(ED2KFTSTR_DOCUMENT);
    case ED2KFileType::Program:         return QStringLiteral(ED2KFTSTR_PROGRAM);
    case ED2KFileType::Archive:         return QStringLiteral(ED2KFTSTR_ARCHIVE);
    case ED2KFileType::CDImage:         return QStringLiteral(ED2KFTSTR_CDIMAGE);
    case ED2KFileType::EmuleCollection: return QStringLiteral(ED2KFTSTR_EMULECOLLECTION);
    default:                            return {};
    }
}

bool fileTypeMatches(const QString& filter, const QString& fileName, const QString& type)
{
    if (filter.isEmpty())
        return true;
    if (!type.isEmpty() && type != QLatin1StringView(ED2KFTSTR_PROGRAM))
        return type == filter;
    const QString byName = getFileTypeByName(fileName);
    return byName.isEmpty() ? type == filter : byName == filter;
}

} // namespace eMule
