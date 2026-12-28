#pragma once

/// @file WinDirWatcher.h
/// @brief Windows directory watches that leave the watched folders renamable.
///
/// Windows refuses to rename or move a folder while a handle is open on one below it, and
/// QFileSystemWatcher holds one per directory: a shared "Album" with a shared "Album/CD1"
/// was locked. Here directories below a watched one share its handle, which watches the
/// whole tree (ReadDirectoryChangesW). What stays locked is the way down to a topmost one.
///
/// A tree watch does not look through links: a directory behind one has a handle of its own.

#include <QtGlobal>

#ifdef Q_OS_WIN

#include "utils/SharedDirState.h"

#include <QHash>
#include <QSet>
#include <QString>

#include <functional>
#include <memory>

namespace eMule {

/// Lives on one thread, which needs an event loop. Reports files and folders that come, go
/// or are renamed right in a watched directory, not writes, like QFileSystemWatcher.
class WinDirWatcher {
public:
    /// @p changed gets the directory as it was added
    explicit WinDirWatcher(std::function<void(const QString&)> changed);
    ~WinDirWatcher();
    WinDirWatcher(const WinDirWatcher&) = delete;
    WinDirWatcher& operator=(const WinDirWatcher&) = delete;

    /// False for a removable drive: open handles would keep it from being ejected, and
    /// QFileSystemWatcher lets go of them in time
    [[nodiscard]] static bool takes(const QString& dir);

    /// False when it is not there or can't be watched
    [[nodiscard]] bool add(const QString& dir);
    void remove(const QString& dir);
    /// Also false once the directory was moved away or deleted
    [[nodiscard]] bool contains(const QString& dir);
    /// Open handles
    [[nodiscard]] qsizetype watchCount() const { return m_watches.size(); }

private:
    struct Watch;

    /// The watch that sees changes in @p dir already, or null
    [[nodiscard]] Watch* covering(const QString& dir) const;
    [[nodiscard]] Watch* open(const QString& top, bool tree);
    /// Watches below @p to end, their directories go to it
    void takeOverBelow(Watch* to);
    /// Hands over what @p from has seen, then moves its directories to @p to and closes it
    void moveInto(Watch* from, Watch* to);
    void onReady(Watch* watch);
    void process(Watch* watch, quint32 bytes);
    /// Closes it and reports its directories: they are no longer watched
    void lose(Watch* watch);
    void close(Watch* watch);

    std::function<void(const QString&)> m_changed;
    QHash<QString, std::shared_ptr<Watch>> m_watches;   // dirKey of the top
    SharedDirState::DirIndex m_tops;
    QHash<QString, Watch*> m_dirs;                      // dirKey of each directory added
};

} // namespace eMule

#endif // Q_OS_WIN
