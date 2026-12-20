#pragma once

/// @file StorageWatch.h
/// @brief Are the folders of a download list there (external disk unplugged, share offline)?
///
/// Entries: a folder that must exist, or "v:<folder>" when only its volume has to be there
/// (a folder made on use, or one the user may move away). One stat per entry, not per file.

#include <QObject>
#include <QElapsedTimer>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

namespace eMule {

/// The entry that asks for the volume of @p dir only.
[[nodiscard]] QString storageVolume(const QString& dir);
/// The folder an entry names.
[[nodiscard]] QString storageFolder(const QString& entry);
/// Stats: @p entry is not there. Any thread.
[[nodiscard]] bool storageEntryGone(const QString& entry);
/// The entry of a finished file: the one of @p baseDirs it is below, else its volume. A
/// folder of its own may go with the file, moved away by the user.
[[nodiscard]] QString storageOfFile(const QString& path, const QStringList& baseDirs);

/// What a look found.
struct StorageAnswer {
    QSet<QString> asked;
    QSet<QString> gone;

    /// The first folder of @p needs not there; empty: all there; nullopt: not all asked
    /// for (changed meanwhile), at the next look.
    [[nodiscard]] std::optional<QString> missingOf(const QStringList& needs) const;
};

/// Looks entries up on a worker, one look at a time. Member of @p owner (main thread).
class StorageWatch {
public:
    StorageWatch(QObject* owner, std::function<void(const StorageAnswer&)> done);

    /// Time for the next look (30 s after the last).
    [[nodiscard]] bool due() const;
    [[nodiscard]] bool isLooking() const { return m_looking; }
    void look(const QSet<QString>& entries);
    void setIntervalForTests(qint64 ms) { m_intervalMs = ms; }

private:
    QPointer<QObject> m_owner;
    std::function<void(const StorageAnswer&)> m_done;
    QElapsedTimer m_last;
    qint64 m_intervalMs = 30 * 1000;
    bool m_looking = false;
};

} // namespace eMule
