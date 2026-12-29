#pragma once

/// @file ContainerSniffer.h
/// @brief Whether a media file's first bytes are the container its name claims.
///
/// An incoming folder off the ed2k network is full of files whose extension is a
/// lie. The cheap, provable part of that -- "a .wmv that does not start with the
/// ASF signature is not an ASF" -- is decided here, from twelve bytes, so both
/// front ends can say so where the file is listed rather than after a player has
/// already sat at 0:00.

#include <QByteArray>
#include <QString>

#include <compare>
#include <optional>

namespace eMule {

/// Enough for every signature below, incl. RIFF's form type at offset 8.
inline constexpr qint64 kContainerHeadBytes = 12;

/// What to read when the file has it: room for an Ogg file's first stream headers
/// (a Skeleton page, then the codec ones), which say whether it is audio or video.
inline constexpr qint64 kContainerProbeBytes = 512;

/// Bump when checkHead() would judge some head differently, or expectedContainer()
/// promises a new extension: verdicts kept in known.met by an older one are dropped.
inline constexpr quint8 kContainerCheckVersion = 1;

enum class ContainerVerdict : quint8 {
    Unchecked,          ///< extension we make no promise about, or bytes not readable yet
    Matches,            ///< the normal case: it is what it says it is
    WrongContainer,     ///< an MP4 named .avi -- we know what it really is
    NoKnownContainer,   ///< the promised signature is absent and nothing else matches
};

/// How bad a suspect name is, for the mark beside it.
enum class ContainerMark : quint8 {
    None,          ///< nothing to say
    Mislabelled,   ///< wrong container, same kind of media (MP4 named .avi): yellow
    Fake,          ///< no media at all, or another kind of media: red
};

/// What a head that is no media container turned out to be instead.
enum class ForeignHead : quint8 { None, Executable, Archive };

struct ContainerCheck {
    ContainerVerdict verdict = ContainerVerdict::Unchecked;
    ForeignHead foreign = ForeignHead::None;   ///< set with NoKnownContainer only
    QString expected;   ///< container the extension promises, e.g. "ASF"
    QString actual;     ///< container the bytes are; empty for NoKnownContainer
    QString mimeType;   ///< MIME for `actual`; empty when we cannot name it
    bool sameKind = false;   ///< WrongContainer only: `actual` holds what the name promises (video/audio)
    bool hasVideo = false;   ///< bytes show a video stream (Ogg only so far); an .ogg may be a film

    /// True when the name is provably wrong. Note that Unchecked is not suspect:
    /// not knowing is not the same as knowing something is off.
    friend auto operator<=>(const ContainerCheck&, const ContainerCheck&) = default;

    [[nodiscard]] bool isSuspect() const
    {
        return verdict == ContainerVerdict::WrongContainer
            || verdict == ContainerVerdict::NoKnownContainer;
    }

    /// Wrong name, but still the media it claims -- a player that sniffs opens it.
    [[nodiscard]] bool isMislabelled() const
    {
        return verdict == ContainerVerdict::WrongContainer && sameKind;
    }

    [[nodiscard]] ContainerMark mark() const
    {
        if (!isSuspect())
            return ContainerMark::None;
        return isMislabelled() ? ContainerMark::Mislabelled : ContainerMark::Fake;
    }
};

/// The container a file's first bytes actually are; empty when unrecognised.
[[nodiscard]] QString sniffContainer(const QByteArray& head);

/// Whether an Ogg file's first streams include video (Theora, OGM, VP8, Dirac, Daala).
/// Reads the BOS pages present in @p head; false when there are none.
[[nodiscard]] bool oggHasVideo(const QByteArray& head);

/// A program or an archive, by its mandatory signature (MZ, ELF, ZIP, RAR, 7z).
[[nodiscard]] ForeignHead sniffForeignHead(const QByteArray& head);

/// The container an extension promises; empty when we promise nothing for it.
[[nodiscard]] QString expectedContainer(const QString& ext);

/// What to send for a container we identified from its bytes.
[[nodiscard]] QString containerMimeType(const QString& container);

/// Judge an already-read head against a name.
///
/// A head shorter than kContainerHeadBytes is not a free pass: if the extension
/// promises a signature, a file too short to carry it does not have it. Only an
/// extension we make no promise about comes back Unchecked.
[[nodiscard]] ContainerCheck checkHead(const QByteArray& head, const QString& fileName);

/// Same, reading the head from disk. Unreadable is Unchecked, not suspect --
/// a locked or vanished file has told us nothing about its contents.
[[nodiscard]] ContainerCheck checkFile(const QString& absPath, const QString& fileName);

/// A verdict for known.met (FT_CONTAINERCHECK), so a big share is not re-opened at
/// every start. Only what the bytes said is kept; the rest comes from the name.
[[nodiscard]] QByteArray packContainerCheck(const ContainerCheck& check);

/// Back from known.met for @p fileName. Nullopt when written by another sniffer
/// version, malformed, or for an extension we no longer promise anything about.
[[nodiscard]] std::optional<ContainerCheck> unpackContainerCheck(const QByteArray& blob,
                                                                 const QString& fileName);

/// One sentence saying why the file is not what its name claims; empty when it is
/// not suspect. Lives here rather than in each front end because every list that
/// draws the mark has to explain it -- the GUI tooltips, the web listings and the
/// web UI titles -- and three separately written copies had already drifted apart.
[[nodiscard]] QString containerWarningText(const ContainerCheck& check, const QString& fileName);

} // namespace eMule
