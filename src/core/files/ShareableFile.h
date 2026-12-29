#pragma once

/// @file ShareableFile.h
/// @brief Shareable file base class — replaces MFC CShareableFile.
///
/// Extends AbstractFile with directory path, shared directory, and
/// verified file type information. Base class for KnownFile.

#include "files/AbstractFile.h"
#include "media/ContainerSniffer.h"
#include "utils/OtherFunctions.h"

#include <QByteArray>
#include <QString>

#include <memory>
#include <optional>

namespace eMule {

class ShareableFile : public AbstractFile {
public:
    ShareableFile();

    void updateFileRatingCommentAvail(bool forceUpdate = false) override;

    /// Drops the cached head check: it judged the bytes against the old name.
    void setFileName(const QString& name,
                     bool replaceInvalidChars = false,
                     bool autoSetFileType = true,
                     bool removeControlChars = false) override;

    /// Type for the lists: fileType(), except "Video" for an .ogg whose bytes hold video.
    /// Never published; peers still get the name-based type, as in MFC.
    [[nodiscard]] QString displayFileType() const;

    [[nodiscard]] FileType verifiedFileType() const { return m_verifiedFileType; }
    void setVerifiedFileType(FileType type) { m_verifiedFileType = type; }

    [[nodiscard]] const QString& path() const { return m_directory; }
    void setPath(const QString& path) { m_directory = path; }

    [[nodiscard]] const QString& sharedDirectory() const;
    void setSharedDirectory(const QString& dir)
    {
        m_sharedDirectory = dir.isEmpty() ? nullptr : std::make_unique<const QString>(dir);
    }
    [[nodiscard]] bool isShellLinked() const { return m_sharedDirectory != nullptr; }

    [[nodiscard]] const QString& filePath() const { return m_filePath; }
    void setFilePath(const QString& path) { m_filePath = path; }

    [[nodiscard]] virtual QString infoSummary(bool noFormatCommands = false) const;

    /// Whether the first bytes are the container the name claims. Computed once
    /// and kept -- the answer cannot change for bytes already on disk, and the
    /// download list asks for it on every poll.
    ///
    /// Not thread-safe by design: the IPC handler and the web routes both call
    /// this on the daemon's main thread, and nothing else needs it.
    [[nodiscard]] const ContainerCheck& containerCheck() const;

    /// The verdict if something already looked, without ever touching the disk.
    /// Unchecked until then.
    ///
    /// This is what the list payloads use. handleGetSharedFiles() walks the whole
    /// share on every poll, so it may not open files; SharedFileList's sweep
    /// (warmContainerChecks) does the reading, off the poll path.
    [[nodiscard]] const ContainerCheck& containerCheckIfResolved() const;

    /// Whether containerCheck() has settled on an answer. False both before the
    /// first look and while the bytes are still unreadable.
    [[nodiscard]] bool containerCheckResolved() const { return m_containerCheck != nullptr; }

    /// The split of containerCheck() for a read off the main thread (a NAS open
    /// stalled the core): settle by name, find the bytes, read anywhere, apply.
    struct ContainerHeadSource {
        QString path;
        qint64 bytes = 0;
    };
    /// Settles without a read when the name promises nothing. True once resolved.
    bool settleContainerCheckByName() const;
    /// Up to kContainerProbeBytes (at least kContainerHeadBytes) to judge the name against.
    /// nullopt when they are not available yet, which is not a verdict -- ask again later.
    /// No disk access.
    [[nodiscard]] virtual std::optional<ContainerHeadSource> containerHeadSource() const;
    /// Thread-safe. nullopt when the file does not open.
    [[nodiscard]] static std::optional<QByteArray> readContainerHead(const ContainerHeadSource& src);
    /// Memoises the verdict for bytes read elsewhere.
    void applyContainerHead(const QByteArray& head) const;

protected:

    QString m_directory;
    QString m_filePath;
    std::unique_ptr<const QString> m_sharedDirectory;   ///< null: not linked, as most files
    FileType m_verifiedFileType = FileType::Unknown;

    /// The one @p check of its kind, held for good: a share has a few dozen different ones.
    /// Thread-safe.
    [[nodiscard]] static const ContainerCheck* heldCheck(const ContainerCheck& check);

    // Unset until the bytes were readable; see containerCheck(). From heldCheck()
    mutable const ContainerCheck* m_containerCheck = nullptr;
};

} // namespace eMule
