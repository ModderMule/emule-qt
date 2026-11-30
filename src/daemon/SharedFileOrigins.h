#pragma once

/// @file SharedFileOrigins.h
/// @brief Which networks a shared file came from, remembered by its hash: survives renames and moves.
///
/// The torrents and landed lists know paths only. What they say of a shared file is
/// noted here under its MD4; a rename outside the app ends in the same hash.

#include <QByteArray>
#include <QFlags>
#include <QHash>
#include <QList>
#include <QString>

namespace eMule {

class SharedFileOrigins {
public:
    enum Origin : quint8 { None = 0, Torrent = 1, Usenet = 2, Hoster = 4 };
    Q_DECLARE_FLAGS(Origins, Origin)

    /// @p listPath: "<hash> <flags>" per line; written only once something is noted (#105)
    explicit SharedFileOrigins(QString listPath = {}) : m_listPath(std::move(listPath)) {}

    void setListPath(const QString& listPath) { m_listPath = listPath; }
    /// Reads the list (replaces what is held).
    void load();
    /// Adds @p origins to what @p hash has. True: new, save() is due.
    bool note(const QByteArray& hash, Origins origins);
    [[nodiscard]] Origins of(const QByteArray& hash) const { return m_origins.value(hash, None); }
    [[nodiscard]] qsizetype size() const { return m_origins.size(); }
    /// Off the main thread; nothing when unchanged.
    void save();

    /// Oldest entries go beyond this many
    static constexpr qsizetype kMaxEntries = 200'000;

private:
    bool add(const QByteArray& hash, Origins origins);

    QString m_listPath;
    QHash<QByteArray, Origins> m_origins;   ///< MD4, 16 bytes
    QList<QByteArray> m_order;              ///< oldest first
    bool m_dirty = false;
};

Q_DECLARE_OPERATORS_FOR_FLAGS(SharedFileOrigins::Origins)

} // namespace eMule
