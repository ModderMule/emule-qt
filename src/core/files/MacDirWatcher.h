#pragma once

/// @file MacDirWatcher.h
/// @brief macOS directory watches that keep no list of the files in them.
///
/// QFileSystemWatcher keeps name and date of every file of every watched folder (19 MB at 44k
/// files) and reads them all again on each event. FSEvents can name the changed folder itself.
///
/// Like QFileSystemWatcher it reports files written in place too, and what changes below a
/// watched folder only when that folder is watched itself.

#include <QtGlobal>

#ifdef Q_OS_MACOS

#include <QDeadlineTimer>
#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <functional>
#include <memory>

namespace eMule {

/// Lives on one thread, which needs an event loop.
class MacDirWatcher {
public:
    /// @p changed gets the directory as it was added
    explicit MacDirWatcher(std::function<void(const QString&)> changed);
    ~MacDirWatcher();
    MacDirWatcher(const MacDirWatcher&) = delete;
    MacDirWatcher& operator=(const MacDirWatcher&) = delete;

    /// Returns those not there or not watchable. The stream restarts once per call; what
    /// happens in the others meanwhile is not lost.
    [[nodiscard]] QStringList add(const QStringList& dirs);
    void remove(const QString& dir);
    /// Also false once the directory was moved away or deleted
    [[nodiscard]] bool contains(const QString& dir) const { return m_keys.contains(dir); }

private:
    struct Stream;
    struct Watched {
        QString path;       ///< without links, as FSEvents names it
        QStringList dirs;   ///< as added: more than one through links
        /// Of a folder changed just before it was added: events of that still come, those are
        /// told by it. 0: none
        std::uint64_t before = 0;
        QDeadlineTimer beforeUntil{};
    };

    /// Watches what m_watched holds; false: the OS refused
    bool restart();
    void onEvent(const QString& path, std::uint32_t flags);
    void report(const QString& key);
    /// The event is of something from before it was added
    [[nodiscard]] static bool isOld(Watched& w);
    /// Reports it; forgotten when it is not there
    void rootMoved(const QString& key);

    std::function<void(const QString&)> m_changed;
    QHash<QString, Watched> m_watched;   ///< by folded path
    QHash<QString, QString> m_keys;      ///< directory as added -> key in m_watched
    QObject m_context;                   ///< events of the stream's queue come over it
    std::unique_ptr<Stream> m_stream;
};

} // namespace eMule

#endif // Q_OS_MACOS
