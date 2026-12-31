#pragma once

/// @file MediaInfo.h
/// @brief Media metadata extraction — structs and free functions.
///
/// Ported from MFC MediaInfo.h/cpp.  Uses QFile for I/O, QMimeDatabase
/// for MIME detection, and QMediaFormat for format identification.
/// Windows-only code (COM/WM SDK) is dropped.

#include "utils/Types.h"

#include <QString>
#include <QStringList>

#include <vector>

class QCborMap;

namespace eMule {

// ---------------------------------------------------------------------------
// Sub-structs for video / audio stream metadata
// ---------------------------------------------------------------------------

struct VideoInfo {
    uint32 width = 0;
    uint32 height = 0;
    uint32 bitRate = 0;          // bits/sec
    uint32 codecTag = 0;         // FourCC or biCompression
    double lengthSec = 0.0;
    double frameRate = 0.0;
    double aspectRatio = 0.0;
    bool lengthEstimated = false;
    QString codecName;
};

struct AudioInfo {
    uint16 formatTag = 0;        // WAVE format tag
    uint16 channels = 0;
    uint32 sampleRate = 0;       // Hz
    uint32 avgBytesPerSec = 0;
    uint16 bitsPerSample = 0;
    double lengthSec = 0.0;
    bool lengthEstimated = false;
    QString codecName;
    QString language;
};

/// One video, audio or subtitle stream of a container; what is unknown stays 0 / empty.
struct MediaTrack {
    enum class Kind { Video, Audio, Subtitle };
    Kind kind = Kind::Audio;
    QString codec;
    QString language;            ///< as stored: ISO 639 ("spa") or BCP 47 ("es-419"); empty: not stated
    QString name;                ///< the track's title, e.g. "Castellano"
    bool isDefault = false;
    bool forced = false;
    bool hearingImpaired = false;
    bool commentary = false;
    uint32 bitRate = 0;          ///< bits/sec
    uint32 width = 0;
    uint32 height = 0;
    double frameRate = 0.0;
    double aspectRatio = 0.0;
    uint16 channels = 0;
    uint32 sampleRate = 0;       ///< Hz
    uint16 bitsPerSample = 0;

    /// type ("video" | "audio" | "subtitle") plus only what is known; languageName is derived.
    [[nodiscard]] QCborMap toCbor() const;
    [[nodiscard]] static MediaTrack fromCbor(const QCborMap& map);
};

/// Streams kept per file; the rest is only counted.
inline constexpr size_t kMaxMediaTracks = 128;

// ---------------------------------------------------------------------------
// MediaInfo — top-level container for extracted metadata
// ---------------------------------------------------------------------------

struct MediaInfo {
    QString fileName;
    QString fileFormat;          // "AVI", "WAV (RIFF)", "Real Media"
    QString mimeType;
    uint64 fileSize = 0;
    double lengthSec = 0.0;
    bool lengthEstimated = false;

    // Metadata
    QString title;
    QString author;
    QString album;

    // Streams
    int videoStreamCount = 0;
    int audioStreamCount = 0;
    VideoInfo video;             // primary video stream
    AudioInfo audio;             // primary audio stream
    std::vector<MediaTrack> tracks;   // every stream, subtitles too; in file order

    void addTrack(MediaTrack track);
    /// Once read: a reader that knows no tracks gets one per primary stream, and the
    /// primary streams learn what only their track says (language, rate, aspect).
    void completeTracks();

    /// Derive file-level length from video/audio if unset.
    void initFileLength();
};

// ---------------------------------------------------------------------------
// Codec lookup
// ---------------------------------------------------------------------------

/// Return human-readable name for a WAVE format tag, e.g. "MP3 (MPEG-1, Layer 3)".
[[nodiscard]] QString audioFormatName(uint16 formatTag);

/// Return the short codec identifier for a WAVE format tag, e.g. "MP3".
[[nodiscard]] QString audioFormatCodecId(uint16 formatTag);

/// Return human-readable name for a video FourCC / biCompression value.
[[nodiscard]] QString videoFormatName(uint32 biCompression);

/// Return a display name for a codec identifier string (audio or video).
[[nodiscard]] QString codecDisplayName(const QString& codecId);

/// Return a well-known aspect ratio string like "4/3" or "16/9".
[[nodiscard]] QString knownAspectRatioString(double aspectRatio);

/// "" for "und" and anything that is no language tag; else trimmed.
[[nodiscard]] QString cleanLanguageTag(const QString& tag);

/// English name of a language tag: "spa" -> "Spanish", "es-419" -> "Spanish (Latin America)".
/// An unknown tag comes back as it is.
[[nodiscard]] QString mediaLanguageName(const QString& tag);

/// Languages as short tags ("fr", "pt-BR"), each once, in order. @p stated: tags of any
/// kind ("fre", "fr-CA") or English names, one entry may list several ("English, French").
/// A plain language goes when a regional one of it is there too; what is no language is left out.
[[nodiscard]] QStringList normalizedLanguages(const QStringList& stated);

/// One of @p stated is one of @p wanted or a regional form of it ("pt" finds "pt-BR", not the
/// other way). Nothing wanted: true; nothing stated: false (Protocol.md §10.3).
[[nodiscard]] bool languagesMatch(const QStringList& stated, const QStringList& wanted);

/// Case-insensitive FourCC comparison (byte-by-byte tolower).
[[nodiscard]] bool isEqualFourCC(uint32 a, uint32 b);

// ---------------------------------------------------------------------------
// Container parsing
// ---------------------------------------------------------------------------

/// Parse RIFF (AVI / WAV) headers from a file.
[[nodiscard]] bool readRIFFHeaders(const QString& filePath, MediaInfo& info);

/// Parse RealMedia (.rm / .rmvb) headers from a file.
[[nodiscard]] bool readRMHeaders(const QString& filePath, MediaInfo& info);

/// MPEG audio: ID3v1/v2 texts, first frame, Xing/VBRI. A file without an ID3v2 tag
/// must carry an MPEG audio extension.
[[nodiscard]] bool readMP3Headers(const QString& filePath, MediaInfo& info);

/// MP4 / M4A / MOV: movie header, first sample entries, iTunes texts.
[[nodiscard]] bool readMP4Headers(const QString& filePath, MediaInfo& info);

/// FLAC: STREAMINFO and Vorbis comments.
[[nodiscard]] bool readFLACHeaders(const QString& filePath, MediaInfo& info);

/// Ogg Vorbis / Opus: id header, comments, last granule.
[[nodiscard]] bool readOggHeaders(const QString& filePath, MediaInfo& info);

/// Matroska / WebM: segment info and track entries.
[[nodiscard]] bool readMatroskaHeaders(const QString& filePath, MediaInfo& info);

/// ASF (WMA / WMV): length, bitrate, codec ids, title / author / album from the
/// header object.
[[nodiscard]] bool readASFHeaders(const QString& filePath, MediaInfo& info);

/// Raw AAC (ADTS): rate and channels from the frame headers, length from the
/// average frame; ID3 texts.
[[nodiscard]] bool readAACHeaders(const QString& filePath, MediaInfo& info);

/// Monkey's Audio: header, APEv2 texts.
[[nodiscard]] bool readAPEHeaders(const QString& filePath, MediaInfo& info);

/// WavPack: first block header, APEv2 texts.
[[nodiscard]] bool readWavPackHeaders(const QString& filePath, MediaInfo& info);

// ---------------------------------------------------------------------------
// High-level API
// ---------------------------------------------------------------------------

/// Extract media metadata from any supported file. Tries every reader and falls
/// back to a MIME label: for one file the user is looking at.
[[nodiscard]] bool extractMediaInfo(const QString& filePath, MediaInfo& info);

/// One line for a link list, e.g. "1920×1080 H.264 · 1:32:10 · AAC 2ch · 4.1 Mbit/s".
/// Empty when nothing useful is known.
[[nodiscard]] QString mediaInfoSummary(const MediaInfo& info);

/// The container a media file's first bytes belong to.
enum class MediaKind {
    None, Riff, RealMedia, Mp4, Matroska, Asf, Flac, Ogg, Mp3, Aac, Ape, WavPack
};

/// What the gate reads before it decides: this much of a file with a media
/// extension, kMediaSniffBytes of any other.
inline constexpr qint64 kMediaGateBytes = 4096;
inline constexpr qint64 kMediaSniffBytes = 12;
/// All a shared file may cost the extractor, whatever it claims to contain.
inline constexpr qint64 kMediaReadBudget = 2 * 1024 * 1024;
// The extractor learned something shared files should have: add a step in SharedFileUpgrade.cpp

/// True for an extension the gate holds to a container signature.
[[nodiscard]] bool isGatedMediaExtension(const QString& fileName);

/// Which reader, if any, is worth running: the container a signature in the first
/// kMediaSniffBytes names, whatever the extension says; without one, only what a
/// media extension promises and its weak marks (ID3, frame sync) back up.
[[nodiscard]] MediaKind mediaGate(QByteArrayView head, const QString& fileName);

/// Metadata for a file in the share: gate first, then exactly one reader, all
/// within kMediaReadBudget. A whole library goes through here, so a file that is
/// not what its name says costs one small read and nothing more.
/// @param bytesRead  If set, how many bytes were read from the file.
[[nodiscard]] bool extractSharedMediaInfo(const QString& filePath, MediaInfo& info,
                                          qint64* bytesRead = nullptr);

/// The File Details "Media Info" fields (mediaTitle, mediaCodec, mediaWidth, ...) into
/// @p map. Only what @p info knows: empty fields leave the map's (eD2K tag) values.
void insertMediaInfoFields(QCborMap& map, const MediaInfo& info);

/// Detect MIME type using QMimeDatabase.
[[nodiscard]] QString detectMimeType(const QString& filePath);

} // namespace eMule
