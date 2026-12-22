#pragma once

/// @file LateRemovals.h
/// @brief Files a writer thread could not delete yet, tried again until they are free.
///
/// Windows refuses to delete a file another handle has open without shared delete (an upload
/// read, a hash, a preview). The writers keep such a path here and try again; a write to the
/// path meanwhile makes it a new file, the writer forgets it then. No lock of its own.

#include "utils/FileRelocate.h"
#include "utils/Log.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QString>
#include <QStringList>

#include <chrono>
#include <map>
#include <optional>
#include <utility>

namespace eMule {

class LateRemovals {
public:
    using Clock = std::chrono::steady_clock;

    struct Item {
        QString path;
        QDateTime born;        ///< tells it from a new file under the same name
        QStringList rmdirs;    ///< folders removed after it when empty
        int left = kRemoveRetries;
        QDateTime modified;    ///< with size: a new one may have the old birth time, or none
        qint64 size = 0;
    };

    /// Deletes @p path now; else what to add(): it is still held. Blocking, no lock held.
    [[nodiscard]] static std::optional<Item> remove(const QString& path, QStringList rmdirs = {})
    {
        if (!QFile::remove(path) && QFile::exists(path)) {
            logDebug([&]() -> QString { return QStringLiteral("%1 is still in use, removing it later").arg(path); });
            const QFileInfo fi(path);
            return Item{.path = path, .born = fi.birthTime(), .rmdirs = std::move(rmdirs),
                        .modified = fi.lastModified(), .size = fi.size()};
        }
        for (const QString& dir : std::as_const(rmdirs))
            QDir().rmdir(dir);   // only an empty one
        return std::nullopt;
    }

    /// One more try; what to add() again, else done with. Blocking, no lock held.
    [[nodiscard]] static std::optional<Item> retry(Item item)
    {
        const QFileInfo fi(item.path);
        // the birth time alone does not tell: NTFS gives a file made anew within 15 s the old one's
        const bool same = (!item.born.isValid() || fi.birthTime() == item.born)
                          && fi.lastModified() == item.modified && fi.size() == item.size;
        if (fi.exists() && !same)
            return std::nullopt;   // a new file took the name
        if (!QFile::remove(item.path) && QFile::exists(item.path)) {
            if (--item.left > 0)
                return item;
            logWarning(QStringLiteral("Could not remove %1: still in use").arg(item.path));
            return std::nullopt;
        }
        for (const QString& dir : std::as_const(item.rmdirs))
            QDir().rmdir(dir);
        logDebug([&]() -> QString { return QStringLiteral("Removed the leftover %1").arg(item.path); });
        return std::nullopt;
    }

    void add(Item item)
    {
        // the first again soon: most readers are done in no time
        const auto wait = std::chrono::milliseconds(item.left == kRemoveRetries ? kFirstRetryMs : kRemoveRetryMs);
        const QString path = item.path;
        m_items.insert_or_assign(path, Entry{std::move(item), Clock::now() + wait});
    }
    /// The path is written anew or someone else's now.
    void forget(const QString& path) { m_items.erase(path); }
    template <typename Match>
    void forgetIf(Match&& match)
    {
        std::erase_if(m_items, [&match](const auto& kv) { return match(kv.first); });
    }
    [[nodiscard]] bool contains(const QString& path) const { return m_items.contains(path); }
    [[nodiscard]] QStringList paths() const
    {
        QStringList out;
        for (const auto& [path, e] : m_items)
            out << path;
        return out;
    }

    [[nodiscard]] std::optional<Clock::time_point> nextDue() const
    {
        std::optional<Clock::time_point> due;
        for (const auto& [path, e] : m_items)
            if (!due || e.due < *due)
                due = e.due;
        return due;
    }
    [[nodiscard]] bool anyDue() const
    {
        const auto due = nextDue();
        return due && *due <= Clock::now();
    }
    /// One that is due, taken out.
    [[nodiscard]] std::optional<Item> takeDue()
    {
        const auto now = Clock::now();
        for (auto it = m_items.begin(); it != m_items.end(); ++it) {
            if (it->second.due > now)
                continue;
            Item item = std::move(it->second.item);
            m_items.erase(it);
            return item;
        }
        return std::nullopt;
    }
    /// All are due now: a last try before the end.
    void hurry()
    {
        for (auto& [path, e] : m_items)
            e.due = {};
    }

private:
    static constexpr int kFirstRetryMs = 500;

    struct Entry {
        Item item;
        Clock::time_point due;
    };
    std::map<QString, Entry> m_items;
};

} // namespace eMule
