#pragma once

/// @file CompletionCommand.h
/// @brief "Run a program when a download completes" (Options > Advanced > Automation).
///
/// One command for all networks: %P names the network, completionCommandNetworks says which
/// ones run it. Placeholders as qBittorrent's (Application::runExternalProgram), so its
/// scripts work unchanged. Never through a shell: the command line is split first, the
/// placeholders are filled in afterwards, a file name cannot add arguments.

#include "utils/Types.h"

#include <QString>
#include <QStringList>

namespace eMule {

/// A finished download as the command sees it.
struct CompletedDownload {
    /// Bits of Preferences::completionCommandNetworks: append only.
    enum Network : uint32 { Ed2k = 1, Ed3k = 2, Torrent = 4, Usenet = 8, Hoster = 16, AllNetworks = 31 };

    Network network = Ed2k;
    QString id;            ///< %K: MD4, ed3k root, torrent ID, queue ID
    QString name;          ///< %N
    QString category;      ///< %L: title, empty = none
    QString contentPath;   ///< %F: the file, or the folder of several
    QString rootPath;      ///< %R: the folder of several files, empty for one file
    QString savePath;      ///< %D: the folder it was saved to
    int files = 1;         ///< %C
    qint64 size = 0;       ///< %Z, bytes
    QString origin;        ///< %T: torrent: current tracker; hoster: host
    QString hashV1;        ///< %I, "-" without
    QString hashV2;        ///< %J, "-" without
    QString comment;       ///< %M

    /// contentPath, rootPath, savePath and files of the files @p paths.
    void setPaths(const QStringList& paths);
};

namespace CompletionCommand {

/// How the program reads its arguments.
enum class Target {
    Plain,
    CmdExe,   ///< Windows batch file or cmd.exe: values lose what cmd.exe would act on
};

/// "ed2k", "ed3k", "bittorrent", "usenet", "hoster" (%P): not localized, scripts compare it.
[[nodiscard]] QString networkTag(CompletedDownload::Network network);

/// @p text with its placeholders filled in, once: a value holding "%N" stays as it is.
/// "%%" is a percent sign, an unknown placeholder stays.
[[nodiscard]] QString expand(const QString& text, const CompletedDownload& d, Target target = Target::Plain);

/// @p command split at spaces outside double quotes; "" is an empty argument.
[[nodiscard]] QStringList split(const QString& command);

/// Target of the program (first argument) @p program.
[[nodiscard]] Target targetOf(const QString& program);

/// Arguments as one Windows command line, also safe for cmd.exe (QProcess leaves "a&b" bare).
[[nodiscard]] QString nativeArguments(const QStringList& arguments);

/// Starts @p command for @p d, detached. False: empty, or it did not start (logged).
bool start(const QString& command, const CompletedDownload& d);

} // namespace CompletionCommand
} // namespace eMule
