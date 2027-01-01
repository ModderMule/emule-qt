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
    std::span<const char16_t* const> exts;   ///< the common ones
    std::span<const char16_t* const> more;   ///< rare ones, last in a search's list
};

bool hasAnyExt(const QString& fileName, std::span<const char16_t* const> exts)
{
    const auto dotPos = fileName.lastIndexOf(QChar(u'.'));
    if (dotPos < 0)
        return false;
    const QString ext = fileName.mid(dotPos).toLower();
    return std::ranges::any_of(exts, [&ext](const char16_t* e) { return ext == e; });
}

// the extensions of each type, with the dot
constexpr std::array audioExts = {
    u".mp3", u".mp2", u".mpc", u".wav", u".ogg", u".oga", u".flac",
    u".aac", u".m4a", u".wma", u".ape", u".opus", u".m4b", u".wv"
};
constexpr std::array videoExts = {
    u".avi", u".mpg", u".mpeg", u".mp4", u".mkv", u".ogm", u".ogv",
    u".wmv", u".mov", u".divx", u".vob", u".flv", u".webm", u".ts",
    u".m4v", u".rm", u".rmvb", u".3gp", u".asf", u".mts", u".f4v"
};
constexpr std::array imageExts = {
    u".jpg", u".jpeg", u".bmp", u".gif", u".png", u".tiff", u".tif",
    u".psd", u".ico", u".svg", u".webp", u".heic", u".avif", u".jxl"
};
constexpr std::array progExts = {
    u".exe", u".com", u".msi", u".app", u".deb", u".rpm",
    u".apk", u".bat", u".cmd", u".sh", u".jar", u".pkg", u".appimage", u".ipa"
};
constexpr std::array docExts = {
    u".doc", u".docx", u".txt", u".pdf", u".xls", u".xlsx", u".ppt",
    u".pptx", u".htm", u".html", u".rtf", u".odt", u".ods", u".odp",
    u".epub", u".djvu", u".chm", u".mobi", u".azw3", u".fb2", u".srt",
    u".csv", u".md"
};
constexpr std::array archiveExts = {
    u".zip", u".rar", u".7z", u".gz", u".bz2", u".xz", u".tar",
    u".ace", u".cab", u".lzh", u".arj", u".tgz", u".tbz", u".tbz2",
    u".txz", u".tzst", u".zst", u".zipx", u".lz4", u".lzma"
};
constexpr std::array cdExts = {
    u".iso", u".bin", u".cue", u".nrg", u".img", u".mdf", u".mds",
    u".dmg", u".vhd", u".vmdk", u".wim"
};
constexpr std::array emcExts = {u".emulecollection"};

// The rest of MFC g_aED2KFileTypes (srchybrid/OtherFunctions.cpp), then newer ones as
// enodemeta (filetype.go) types them. Not as MFC: .m4b is an audiobook
constexpr std::array audioMore = {
    u".ac3", u".aif", u".aifc", u".aiff", u".amr", u".au", u".aud",
    u".audio", u".cda", u".dmf", u".dsm", u".dts", u".far", u".it", u".m1a",
    u".m2a", u".mdl", u".med", u".mid", u".midi", u".mka", u".mod", u".mp1",
    u".mpa", u".mtm", u".psm", u".ptm", u".ra", u".rmi", u".s3m", u".snd",
    u".stm", u".umx", u".xm",
    u".aa", u".aax", u".alac", u".dff", u".dsf", u".eac3", u".m4r", u".shn",
    u".spx", u".tak", u".tta"
};
constexpr std::array videoMore = {
    u".3g2", u".3gp2", u".3gpp", u".amv", u".bik", u".dvr-ms", u".flc",
    u".fli", u".flic", u".hdmov", u".ifo", u".m1v", u".m2t", u".m2ts",
    u".m2v", u".movie", u".mp1v", u".mp2v", u".mpe", u".mpv",
    u".mpv1", u".mpv2", u".pva", u".qt", u".ram", u".ratdvd", u".rmm",
    u".rv", u".smil", u".smk", u".swf", u".tp", u".vid", u".video", u".vp6",
    u".wm", u".xvid",
    u".evo", u".mk3d", u".mxf", u".nsv"
};
constexpr std::array imageMore = {
    u".emf", u".jfif", u".jpe", u".pct", u".pcx", u".pic", u".pict",
    u".psp", u".tga", u".wmf", u".wmp", u".xif",
    u".arw", u".cdr", u".cr2", u".cr3", u".dds", u".dng", u".eps", u".heif",
    u".jp2", u".nef", u".orf", u".pef", u".raf", u".rw2", u".srw", u".xcf"
};
constexpr std::array progMore = {
    u".hta", u".js", u".jse", u".msc", u".vbe", u".vbs", u".wsf", u".wsh",
    u".dll", u".msix", u".ps1", u".scr", u".xapk"
};
constexpr std::array docMore = {
    u".css", u".diz", u".dot", u".hlp", u".nfo", u".pps", u".ps", u".text",
    u".wri", u".xml",
    u".ass", u".azw", u".djv", u".docm", u".idx", u".lit", u".lrc", u".mht",
    u".mhtml", u".ppsx", u".prc", u".ssa", u".sup", u".tex", u".vtt", u".xhtml",
    u".xlsm", u".xps"
};
constexpr std::array archiveMore = {
    u".alz", u".arc", u".cbr", u".cbz", u".hqx", u".lha", u".pak", u".par",
    u".par2", u".sit", u".sitx", u".xpi", u".z",
    u".cb7", u".lz"
};
constexpr std::array cdMore = {
    u".bwa", u".bwi", u".bws", u".bwt", u".ccd", u".sub", u".toast",
    u".cdi", u".chd", u".cso", u".vdi", u".vhdx"
};

// lookup order of getED2KFileTypeID
constexpr std::array<TypeExts, 8> kTypeExts{{
    {ED2KFileType::Audio, audioExts, audioMore},
    {ED2KFileType::Video, videoExts, videoMore},
    {ED2KFileType::Image, imageExts, imageMore},
    {ED2KFileType::Program, progExts, progMore},
    {ED2KFileType::Document, docExts, docMore},
    {ED2KFileType::Archive, archiveExts, archiveMore},
    {ED2KFileType::CDImage, cdExts, cdMore},
    {ED2KFileType::EmuleCollection, emcExts, {}},
}};

} // namespace

ED2KFileType getED2KFileTypeID(const QString& fileName)
{
    const auto dotPos = fileName.lastIndexOf(QChar(u'.'));
    if (dotPos < 0)
        return ED2KFileType::Any;

    const QString ext = fileName.mid(dotPos).toLower();
    for (const auto& t : kTypeExts)
        for (const auto& list : {t.exts, t.more})
            for (auto e : list)
                if (ext == e) return t.type;
    return ED2KFileType::Any;
}

bool isListableArchive(const QString& fileName)
{
    const ED2KFileType type = getED2KFileTypeID(fileName);
    if (type != ED2KFileType::Archive && type != ED2KFileType::CDImage)
        return false;
    // recovery data, subtitles, image sidecars, game data, formats we have no reader for
    static constexpr std::array noList = {
        u".par", u".par2", u".sub", u".pak", u".ccd", u".bwa", u".bwi", u".bws", u".bwt",
        u".alz", u".arc", u".hqx", u".sit", u".sitx", u".z",
        u".dmg", u".vhd", u".vhdx", u".vmdk", u".vdi", u".wim", u".cdi", u".chd", u".cso"
    };
    return !hasAnyExt(fileName, noList);
}

bool hasWordExtension(const QString& fileName)
{
    static constexpr std::array words = {
        u".it", u".far", u".med", u".mod", u".mid", u".au", u".ram", u".audio", u".video",
        u".vid", u".movie", u".text", u".pic", u".arc", u".sub", u".toast", u".sit",
        u".ass", u".jar", u".md", u".lit"
    };
    return hasAnyExt(fileName, words);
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
    // common ones of every type first: an ed3k query keeps 64 terms, words included, and cuts the tail
    for (const auto list : {&TypeExts::exts, &TypeExts::more})
        for (const auto& t : kTypeExts)
            // find, not ranges::contains: GCC 12 (Ubuntu 22.04 build) lacks it
            if (std::ranges::find(types, t.type) != types.end())
                for (auto e : t.*list)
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

QString webFileTypeToken(const QString& fileName)
{
    switch (getED2KFileTypeID(fileName)) {
    case ED2KFileType::Audio:           return QStringLiteral("audio");
    case ED2KFileType::Video:           return QStringLiteral("video");
    case ED2KFileType::Image:           return QStringLiteral("picture");
    case ED2KFileType::Program:         return QStringLiteral("program");
    case ED2KFileType::Document:        return QStringLiteral("document");
    case ED2KFileType::Archive:         return QStringLiteral("archive");
    case ED2KFileType::CDImage:         return QStringLiteral("cdimage");
    case ED2KFileType::EmuleCollection: return QStringLiteral("emulecollection");
    default:                            return QStringLiteral("other");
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
