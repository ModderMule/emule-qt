#pragma once

/// @file LandedFiles.h
/// @brief Files a download engine put into incoming, remembered across restarts (#177).
///
/// Hoster downloads (and what their archives held) land in incoming, which is always
/// shared. With ed3kHosterShareFiles off they stay out of the eD2K / ed3k share:
/// SharedFileList::setNeverShared asks blocks(). Recorded whether sharing is on or not,
/// so switching it off later covers earlier downloads too.

#include <QByteArray>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>

#include <array>
#include <cstddef>
#include <cstring>

namespace eMule {

class LandedFiles {
public:
    /// @p listPath: one path per line; written only once something landed (#105)
    explicit LandedFiles(QString listPath = {});

    void setListPath(const QString& listPath) { m_listPath = listPath; }
    /// Reads the list (replaces what is held).
    void load();
    /// Adds @p paths and saves the list.
    void add(const QStringList& paths);
    /// Takes @p paths off the list and saves it.
    void remove(const QStringList& paths);
    /// @p oldPath was renamed or moved; no-op when not listed.
    void rename(const QString& oldPath, const QString& newPath);
    [[nodiscard]] bool contains(const QString& filePath) const;
    [[nodiscard]] qsizetype size() const { return m_keys.size(); }
    /// Every landed path, oldest first. Made for the call: held as UTF-8.
    [[nodiscard]] QStringList paths() const;

    /// On: blocks() names the landed files. False when unchanged.
    bool setBlocking(bool on);
    [[nodiscard]] bool blocking() const { return m_blocking; }
    [[nodiscard]] bool blocks(const QString& filePath) const { return m_blocking && contains(filePath); }

    /// Oldest entries go beyond this many
    static constexpr qsizetype kMaxEntries = 200'000;

private:
    /// MD5 of SharedFileList::pathKey: 16 bytes instead of the folded path again
    struct Key {
        std::array<char, 16> bytes{};
        friend bool operator==(const Key&, const Key&) = default;
        friend std::size_t qHash(const Key& k, std::size_t seed = 0) noexcept
        {
            std::size_t h = 0;
            std::memcpy(&h, k.bytes.data(), sizeof h);
            return h ^ seed;
        }
    };
    [[nodiscard]] static Key keyOf(const QString& path);
    /// Takes the paths of @p keys out of m_paths; @p exact: the same as given, found faster.
    void dropPaths(const QSet<Key>& keys, const QSet<QByteArray>& exact);
    void save() const;

    QString m_listPath;
    QList<QByteArray> m_paths;   ///< as given, UTF-8, oldest first
    QSet<Key> m_keys;            ///< of each path
    bool m_blocking = false;
};

} // namespace eMule
