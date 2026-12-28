#pragma once

/// @file PreviewGapFiller.h
/// @brief Reads an unfinished media file with its holes made passable for a player.

#include <QByteArray>
#include <QFile>
#include <QList>
#include <QString>

#include <map>
#include <set>

namespace eMule {

/// Holes read as zeros. That is enough for formats a player reads by an index (MP4, AVI).
/// Matroska is read element by element: at each place a player may enter a hole (cue
/// points, seek head, the block cut off) stands an empty element that reaches to the next
/// cluster held, so a read or seek into a hole goes on after it.
/// The bytes at an offset depend on file and holes only, not on where a read began.
/// Blocking; one thread at a time.
class PreviewGapFiller {
public:
    /// @p gaps: first/last byte pairs, sorted
    PreviewGapFiller(QString path, qint64 size, QList<qint64> gaps);

    /// Shorter than @p want only at the end of the file or on a read error
    [[nodiscard]] QByteArray read(qint64 at, qint64 want);

    [[nodiscard]] const QString& path() const { return m_path; }
    [[nodiscard]] const QList<qint64>& gaps() const { return m_gaps; }

private:
    struct Element {
        quint32 id = 0;
        qint64 data = 0;     ///< first byte after the header
        qint64 end = -1;     ///< -1: unknown size
    };

    [[nodiscard]] QByteArray raw(qint64 at, qint64 want);
    [[nodiscard]] QByteArray cached(qint64 at, qint64 want);
    struct Cue {
        quint64 time = 0;
        quint8 track = 0;    ///< 0: unknown
    };

    [[nodiscard]] bool held(qint64 from, qint64 to) const;   ///< [from, to)
    [[nodiscard]] bool element(qint64 at, Element& out);
    [[nodiscard]] quint64 number(const Element& e);
    void mapMatroska();
    void readSeekHead(const Element& head);
    void readCues(const Element& cues);
    [[nodiscard]] qint64 findCluster(qint64 from, qint64 to);
    [[nodiscard]] qint64 nextHeld(qint64 after);
    void patchGap(qint64 from, qint64 to);
    void patchCutOff(qint64 from, qint64 to);
    void putCluster(qint64 at, Cue cue, qint64 gapEnd);
    void putVoid(qint64 at, qint64 end, qint64 gapEnd);

    QString m_path;
    qint64 m_size;
    QList<qint64> m_gaps;
    QFile m_file;
    QByteArray m_cache;
    qint64 m_cacheAt = -1;
    bool m_mapped = false;
    qint64 m_segment = -1;                 ///< first byte of the segment's content; -1: no Matroska
    std::map<qint64, Cue> m_clusters;      ///< by position, from the cues
    std::map<qint64, quint32> m_others;    ///< position -> id, from the seek head
    std::map<qint64, QByteArray> m_patches;
    std::set<qint64> m_patched;            ///< gaps done, by first byte
};

} // namespace eMule
