#pragma once

/// @file WebServices.h
/// @brief Web services menu integration — parses webservices.dat config file.
///
/// Populates context menus with external web lookup links for files,
/// replacing macros (#hashid, #filesize, etc.) with file metadata.
/// Port of MFC CWebServices (srchybrid/WebServices.h).

#include <QString>
#include <QDateTime>

#include <vector>

class QMenu;
class QTextStream;

namespace eMule {

struct WebServiceEntry {
    QString label;
    QString urlTemplate;
    bool    hasFileMacros = false;
};

class WebServices {
public:
    static WebServices& instance();

    /// Re-read webservices.dat if the file has been modified since last load.
    void reload();

    /// Load and parse a webservices.dat file at the given path.
    /// Returns true if the file was opened and parsed successfully.
    bool loadFromFile(const QString& path);

    /// The core's webservices.dat (IPC ReadConfigFile): used instead of the local file from now on
    void setCoreText(const QString& text);

    /// Populate a QMenu with web service entries that use file macros.
    /// Each action opens the URL in the default browser after macro expansion.
    /// @param menu     Target menu to add actions to.
    /// @param hash     File hash as hex string (for #hashid).
    /// @param fileName File name (for #filename, #name, #cleanfilename, #cleanname).
    /// @param fileSize File size in bytes (for #filesize).
    /// @param ed3kRoot ed3k root as 64 hex (for #ed3kroot).
    /// An entry naming a hash not given (empty) is left out.
    void populateFileMenu(QMenu* menu, const QString& hash,
                          const QString& fileName, uint64_t fileSize, const QString& ed3kRoot = {});

    /// The entries without file macros — MFC's WEBSVC_GEN_URLS, the ones the
    /// Tools → Links menu lists (srchybrid/OtherFunctions.cpp:1013-1030).
    [[nodiscard]] std::vector<WebServiceEntry> generalServices() const;

    /// Add the general entries to @p menu; each opens its URL as it is.
    /// @return how many were added.
    int populateGeneralMenu(QMenu* menu);

    /// The user's webservices.dat to edit, restored from the shipped copy when it is
    /// missing (MFC CWebServices::Edit). Empty if there is no file to edit.
    [[nodiscard]] static QString editablePath();

    [[nodiscard]] const std::vector<WebServiceEntry>& services() const { return m_services; }

    /// The file the user owns and edits: <configdir>/webservices.dat.
    /// Named even when absent, so a caller can create it.
    /// MFC: CWebServices::GetDefaultServicesFile (srchybrid/OtherFunctions.cpp:946).
    [[nodiscard]] static QString userFilePath();

    /// The file actually read: the user's copy when present, else the shipped one.
    [[nodiscard]] QString servicesFilePath() const;

    WebServices() = default;

private:
    void parse(QTextStream& in);

    static QString expandMacros(const QString& urlTemplate, const QString& hash,
                                const QString& fileName, uint64_t fileSize, const QString& ed3kRoot);
    static QString cleanupFilename(const QString& name, bool keepExtension = true);

    std::vector<WebServiceEntry> m_services;
    QDateTime m_lastModified;
    bool m_fromCore = false;
};

} // namespace eMule
