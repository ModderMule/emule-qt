#pragma once

/// @file FfmpegLog.h
/// @brief Takes over the log of the FFmpeg that Qt Multimedia loads.
///
/// FFmpeg prints straight to stderr, past every Qt message handler (#292). Its errors
/// go to our Log instead, warnings and below are dropped. Repeats are counted: a
/// preview with holes in its file raises thousands of the same few lines.

#include <QString>

#include <vector>

namespace eMule {

/// Qt's dump of each opened media file, off.
inline constexpr char kQuietMediaLogRule[] = "qt.multimedia.ffmpeg.mediadataholder.info=false";

/// Call after a QMediaPlayer was made: Qt sets its own callback when it loads the plugin.
/// No-op once done, without FFmpeg, or with QT_FFMPEG_DEBUG set.
void captureFfmpegLog();

/// Log how often each error came again since its line, and start over.
void flushFfmpegLog();

/// Groups lines that differ only in numbers. Not thread safe. Public for tests.
class FfmpegLogCollapser {
public:
    static constexpr size_t kMaxKinds = 64;

    /// True: log it now. False: a repeat (or one kind too many), counted.
    bool add(const QString& line);
    /// "line (N more)" of every kind that repeated; forgets all.
    [[nodiscard]] std::vector<QString> takeRepeats();

private:
    struct Kind {
        QString key;
        QString first;
        quint64 repeats = 0;
    };
    std::vector<Kind> m_kinds;
    quint64 m_other = 0;   ///< beyond kMaxKinds
};

/// FFmpeg's line without object address and newline: "[h264] Invalid NAL unit size".
[[nodiscard]] QString cleanFfmpegLine(QString line);

} // namespace eMule
