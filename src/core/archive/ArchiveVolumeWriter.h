#pragma once

/// @file ArchiveVolumeWriter.h
/// @brief Packs files into archive volumes of one size (hoster uploads, docs/hoster-upload.local.md §6.5).
///
/// Built-in: libarchive zip, stored, cut into raw parts `name.zip.001`, `.002`, … as 7-Zip,
/// WinRAR, Keka and The Unarchiver read them; one part only: `name.zip`. Same input gives the
/// same bytes (fixed mtime, no uid/gid/atime/ctime), so a volume packed again has its old root.
/// A password makes it AES-256 (libarchive's crypto backend), random salt: no longer repeatable.
/// External: a command template (WinRAR, 7-Zip) makes the volumes itself.
/// Blocking: run on a worker thread.

#include <QString>
#include <QStringList>

#include <atomic>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

namespace eMule {

class ArchiveVolumeWriter {
public:
    struct Options {
        QString dir;                         ///< output folder (exists)
        QString baseName;                    ///< volumes are `<baseName>.zip[.NNN]`
        std::uint64_t partBytes = 200ULL << 20;
        QString password;                    ///< empty: none
        std::int64_t mtime = 0;              ///< Unix time of the entries; 0: each input file's own
    };
    struct Volume {
        QString path;
        std::uint64_t size = 0;
    };
    struct Result {
        std::vector<Volume> volumes;
        QString error;                       ///< empty: done
        [[nodiscard]] bool ok() const { return error.isEmpty(); }
    };
    /// Bytes as they go into volume @p index (hash them while they pass).
    using Sink = std::function<void(int index, const char* data, std::int64_t len)>;
    /// An input file: its path and its name inside the archive ('/' between components).
    using Input = std::pair<QString, QString>;

    /// Zip of @p inputs cut into volumes. @p cancel: stops, removes what was written.
    [[nodiscard]] static Result writeZip(const std::vector<Input>& inputs, const Options& o, const Sink& sink = {},
                                         const std::atomic<bool>* cancel = nullptr);

    /// Runs @p commandTemplate for @p input; volumes = the files in o.dir it made whose name starts with
    /// o.baseName, in volume order. A token holding {password} is dropped without a password.
    [[nodiscard]] static Result runExternal(const QString& commandTemplate, const QString& input, const Options& o,
                                            const std::atomic<bool>* cancel = nullptr);

    /// Removes the files in o.dir whose name starts with o.baseName (left by a pack cut short).
    static void removeVolumes(const Options& o);

    /// The template split into program + arguments with the placeholders filled: {in} {out} {dir} {name}
    /// {part} (bytes) {partMB} {password}. {out} = dir/baseName.
    [[nodiscard]] static QStringList expandCommand(const QString& commandTemplate, const QString& input, const Options& o);

    /// Name of volume @p index (0-based) of @p count.
    [[nodiscard]] static QString volumeName(const QString& baseName, int index, int count);

    /// Whether libarchive here writes AES-encrypted zips.
    [[nodiscard]] static bool supportsPassword();
};

} // namespace eMule
