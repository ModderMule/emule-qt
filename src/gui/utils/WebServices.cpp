#include "pch.h"
/// @file WebServices.cpp
/// @brief Web services menu integration — port of MFC CWebServices.

#include "utils/WebServices.h"

#include "app/AppConfig.h"

#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMenu>
#include <QTextStream>
#include <QUrl>

namespace eMule {

// ---------------------------------------------------------------------------
// Singleton
// ---------------------------------------------------------------------------

WebServices& WebServices::instance()
{
    static WebServices s;
    return s;
}

// ---------------------------------------------------------------------------
// Config file path
// ---------------------------------------------------------------------------

QString WebServices::userFilePath()
{
    // AppConfig, not QStandardPaths: it is the only resolver that honours --config
    // and it knows the macOS layout (~/eMuleQt/Config, not ~/Library/Preferences).
    // Seeded here on first run -- webservices.dat is in AppConfig's kSeedOnce list.
    return AppConfig::configDir() + QStringLiteral("/webservices.dat");
}

QString WebServices::servicesFilePath() const
{
    const QString userPath = userFilePath();
    if (QFile::exists(userPath))
        return userPath;

    // Not seeded yet. Same candidate list the seeder walks, so a .app bundle and a
    // source-tree build both resolve.
    const QStringList bundleDirs =
        AppConfig::bundleCandidates(QCoreApplication::applicationDirPath());
    for (const QString& dir : bundleDirs) {
        const QString shipped = dir + QStringLiteral("/webservices.dat");
        if (QFile::exists(shipped))
            return shipped;
    }

    // Name the user's copy even when absent, so callers can create it.
    return userPath;
}

// ---------------------------------------------------------------------------
// reload — parse webservices.dat
// ---------------------------------------------------------------------------

void WebServices::reload()
{
    if (m_fromCore)
        return;   // the core's copy stands in for the file
    const QString path = servicesFilePath();
    const QFileInfo fi(path);
    if (!fi.exists())
        return;

    // Only re-read if the file has been modified
    if (fi.lastModified() == m_lastModified && !m_services.empty())
        return;

    if (loadFromFile(path))
        m_lastModified = fi.lastModified();
}

// ---------------------------------------------------------------------------
// loadFromFile — parse a webservices.dat at an arbitrary path
// ---------------------------------------------------------------------------

bool WebServices::loadFromFile(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return false;
    QTextStream in(&file);
    parse(in);
    return true;
}

void WebServices::setCoreText(const QString& text)
{
    QString copy = text;
    QTextStream in(&copy, QIODevice::ReadOnly);
    parse(in);
    m_fromCore = true;
}

// ---------------------------------------------------------------------------
// populateFileMenu
// ---------------------------------------------------------------------------

void WebServices::populateFileMenu(QMenu* menu, const QString& hash,
                                    const QString& fileName, uint64_t fileSize, const QString& ed3kRoot)
{
    reload();

    for (const auto& svc : m_services) {
        if (!svc.hasFileMacros)
            continue;
        // e.g. an ed3k-only file has no eD2K hash, an eD2K row no root
        if ((hash.isEmpty() && svc.urlTemplate.contains(u"#hashid"))
            || (ed3kRoot.isEmpty() && svc.urlTemplate.contains(u"#ed3kroot")))
            continue;

        const QString url = expandMacros(svc.urlTemplate, hash, fileName, fileSize, ed3kRoot);
        menu->addAction(svc.label, menu, [url] { QDesktopServices::openUrl(QUrl(url)); })->setData(url);
    }
}

std::vector<WebServiceEntry> WebServices::generalServices() const
{
    std::vector<WebServiceEntry> out;
    for (const auto& svc : m_services)
        if (!svc.hasFileMacros)
            out.push_back(svc);
    return out;
}

int WebServices::populateGeneralMenu(QMenu* menu)
{
    reload();

    const auto general = generalServices();
    for (const auto& svc : general) {
        menu->addAction(svc.label, menu, [url = svc.urlTemplate] {
            QDesktopServices::openUrl(QUrl(url));
        });
    }
    return static_cast<int>(general.size());
}

QString WebServices::editablePath()
{
    // webservices.dat, not eMule.tmpl -- that one is the web *server* template.
    // MFC opens <configdir>webservices.dat (srchybrid/OtherFunctions.cpp:1071).
    const QString path = userFilePath();
    if (!QFile::exists(path)) {
        // Seeding should have placed it; recover from the shipped copy. Never
        // open the shipped one directly -- edits there are lost on the next sync.
        const QString shipped = instance().servicesFilePath();
        if (shipped == path || !QFile::copy(shipped, path))
            return {};
    }
    return path;
}

// ---------------------------------------------------------------------------
// expandMacros
// ---------------------------------------------------------------------------

QString WebServices::expandMacros(const QString& urlTemplate, const QString& hash,
                                   const QString& fileName, uint64_t fileSize, const QString& ed3kRoot)
{
    QString url = urlTemplate;

    url.replace(QStringLiteral("#hashid"), hash);
    url.replace(QStringLiteral("#ed3kroot"), ed3kRoot);
    url.replace(QStringLiteral("#filesize"), QString::number(fileSize));

    const QString encodedName = QString::fromUtf8(QUrl::toPercentEncoding(fileName));
    url.replace(QStringLiteral("#filename"), encodedName);

    // Basename without extension
    const QString baseName = QFileInfo(fileName).completeBaseName();
    url.replace(QStringLiteral("#name"), QString::fromUtf8(QUrl::toPercentEncoding(baseName)));

    // Cleaned variants
    url.replace(QStringLiteral("#cleanfilename"),
                QString::fromUtf8(QUrl::toPercentEncoding(cleanupFilename(fileName, true))));
    url.replace(QStringLiteral("#cleanname"),
                QString::fromUtf8(QUrl::toPercentEncoding(cleanupFilename(baseName, false))));

    return url;
}

// ---------------------------------------------------------------------------
// cleanupFilename — strip common bracket content and junk chars
// ---------------------------------------------------------------------------

QString WebServices::cleanupFilename(const QString& name, bool keepExtension)
{
    QString result = name;

    // Strip [xxx], (xxx), {xxx}
    static const QRegularExpression brackets(QStringLiteral(R"(\[[^\]]*\]|\([^\)]*\)|\{[^\}]*\})"));
    result.replace(brackets, QString());

    // Replace underscores, dots (except last if keepExtension), dashes with spaces
    if (!keepExtension) {
        result.replace(QLatin1Char('.'), QLatin1Char(' '));
    } else {
        // Preserve the file extension
        const auto lastDot = result.lastIndexOf(QLatin1Char('.'));
        if (lastDot > 0) {
            QString base = result.left(lastDot);
            base.replace(QLatin1Char('.'), QLatin1Char(' '));
            result = base + result.mid(lastDot);
        }
    }
    result.replace(QLatin1Char('_'), QLatin1Char(' '));

    // Collapse multiple spaces
    static const QRegularExpression multiSpace(QStringLiteral(R"(\s{2,})"));
    result.replace(multiSpace, QStringLiteral(" "));

    return result.trimmed();
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void WebServices::parse(QTextStream& in)
{
    m_services.clear();

    static constexpr std::array kFileMacros = {
        QStringView(u"#hashid"),
        QStringView(u"#ed3kroot"),
        QStringView(u"#filesize"),
        QStringView(u"#filename"),
        QStringView(u"#name"),
        QStringView(u"#cleanfilename"),
        QStringView(u"#cleanname"),
    };

    while (!in.atEnd()) {
        QString line = in.readLine().trimmed();

        // Skip comments and short lines
        if (line.isEmpty() || line.startsWith(QLatin1Char('#'))
            || line.startsWith(QLatin1Char('/')) || line.size() < 5)
            continue;

        const auto comma = line.indexOf(QLatin1Char(','));
        if (comma <= 0)
            continue;

        const QString label = line.left(comma).trimmed();
        const QString urlTemplate = line.mid(comma + 1).trimmed();
        if (urlTemplate.isEmpty())
            continue;

        bool hasFileMacros = false;
        for (const auto& macro : kFileMacros) {
            if (urlTemplate.contains(macro)) {
                hasFileMacros = true;
                break;
            }
        }

        m_services.push_back({label, urlTemplate, hasFileMacros});
    }
}

} // namespace eMule
