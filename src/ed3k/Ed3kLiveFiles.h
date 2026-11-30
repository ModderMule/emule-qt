#pragma once

/// @file Ed3kLiveFiles.h
/// @brief Channel files of live streams (live.md §1.2) on the ed3k side: an own channel file
/// shared from memory and published under its keywords like any file (Ed3kLiveBroadcast),
/// and found ones fetched into memory (Ed3kSearch rows, Ed3kLive::watchFound).
///
/// - A channel file is at most 64 KiB, begins with the magic `ed3klive` 0x01; its name ends
///   in `.ed3klive`. parse() reads the description for rows and the codec check; the core
///   verifies the signature when it is watched (liveWatchFile).
/// - A watch after a search fetches nothing again (Ed3kBlobFiles keeps it).
/// - An own channel file goes under the key of its broadcast (hops.md §1).

#include "Ed3kBlobFiles.h"

namespace eMule::ed3k {

/// The description in a channel file (live.md §1.2 `Channel`), unverified.
struct Ed3kLiveChannelInfo {
    QByteArray key;           ///< 32 B channel key
    QByteArray id;            ///< 1 to 16 B
    QString title, comment, lang, media, codecs;
    std::uint32_t kbps = 0;
    std::uint32_t segmentMs = 0;
    std::uint64_t created = 0;
};

class Ed3kLiveFiles : public Ed3kBlobFiles {
    Q_OBJECT

public:
    /// §1.2: a channel file is at most this large
    static constexpr std::uint64_t kFileMax = 64 * 1024;
    /// the suggested name ends in this (§1.2)
    static inline const QString kSuffix = QStringLiteral(".ed3klive");

    /// @p tag names it in log lines ("live", "live files").
    Ed3kLiveFiles(Ed3kSession& session, const QString& configDir, const QString& tag, QObject* parent = nullptr);

    /// The magic `ed3klive` 0x01 (§1.2).
    [[nodiscard]] static bool hasMagic(QByteArrayView file);
    /// The description of a channel file; nullopt: no magic, too large or not framed.
    [[nodiscard]] static std::optional<Ed3kLiveChannelInfo> parse(QByteArrayView file);
    /// "<title>.ed3klive" without characters a file name can't hold.
    [[nodiscard]] static QString fileNameOf(const QString& title);

protected:
    [[nodiscard]] bool isKind(QByteArrayView file) const override { return hasMagic(file); }
    [[nodiscard]] std::uint64_t sizeMax() const override { return kFileMax; }
    /// kbps of the channel
    [[nodiscard]] std::uint32_t bitrateOf(const QByteArray& file) const override;
};

} // namespace eMule::ed3k
