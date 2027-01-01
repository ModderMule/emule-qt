#include "pch.h"
/// @file ShareScan.cpp

#include "files/ShareScan.h"

#include "prefs/Preferences.h"
#include "utils/FileTypeNames.h"
#include "utils/FolderList.h"
#include "utils/PathUtils.h"

#include <QElapsedTimer>

#include <algorithm>

namespace eMule {

bool isSensitiveName(const QString& fileName)
{
    static const QStringList endings{
        QStringLiteral(".pem"), QStringLiteral(".key"), QStringLiteral(".pfx"), QStringLiteral(".p12"),
        QStringLiteral(".jks"), QStringLiteral(".keystore"), QStringLiteral(".ovpn"), QStringLiteral(".kdb"),
        QStringLiteral(".wallet"), QStringLiteral("id_dsa"), QStringLiteral("id_ecdsa")};
    static const QStringList starts{
        QStringLiteral("password"), QStringLiteral("passwort"), QStringLiteral("passwd"),
        QStringLiteral("credentials"), QStringLiteral("bitlocker recovery key")};
    const QString name = fileName.toLower();
    if (name == QLatin1String("wallet.dat") || Preferences::hasSkippedExtension(name, Preferences::defaultSkippedSecrets())
        || std::ranges::any_of(endings, [&name](const QString& e) { return name.endsWith(e); }))
        return true;
    if (std::ranges::none_of(starts, [&name](const QString& s) { return name.startsWith(s); }))
        return false;
    // films and songs are called so too
    const ED2KFileType type = getED2KFileTypeID(fileName);
    return type != ED2KFileType::Video && type != ED2KFileType::Audio;
}

ShareScan scanShareFolders(const QStringList& dirs, const QStringList& skipped, const QString& configDir, int maxMs)
{
    ShareScan out;
    QElapsedTimer clock;
    clock.start();
    for (const QString& dir : dirs) {
        if (clock.elapsed() > maxMs) {
            out.cut = true;
            break;
        }
        // as SharedFileList::scanDirectory()
        if (Preferences::inSkippedFolder(dir, skipped) || holdsAppSecrets(configDir, dir))
            continue;
        for (const QString& name : visibleFiles(dir)) {
            if (Preferences::hasSkippedExtension(name, skipped) || name.endsWith(QLatin1String(".part"), Qt::CaseInsensitive)
                || name.endsWith(QLatin1String(".part.met"), Qt::CaseInsensitive)
                || name.compare(QLatin1String("thumbs.db"), Qt::CaseInsensitive) == 0)
                continue;
            ++out.files;
            if (!isSensitiveName(name))
                continue;
            ++out.sensitive;
            if (out.listed.size() < ShareScan::kMaxListed)
                out.listed << dir + (dir.endsWith(u'/') ? QString() : QStringLiteral("/")) + name;
        }
    }
    return out;
}

} // namespace eMule
