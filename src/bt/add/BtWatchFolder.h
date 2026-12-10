#pragma once

/// @file BtWatchFolder.h
/// @brief A folder dropped .torrent files are added from (Preferences::btWatchDir).
///
/// Added as from the Add button without its dialog: default save folder, the I2P and
/// stop-after-metadata defaults. Settle, rescan and filing: WatchFolder.

#include "files/WatchFolder.h"

namespace eMule::bt {

class BtSession;

/// no Q_OBJECT: no signals or slots of its own
class BtWatchFolder : public WatchFolder {
public:
    explicit BtWatchFolder(BtSession* session, QObject* parent = nullptr);

    /// The folder to watch, sanitised; empty = off. Then applyPreferences().
    void setDirectory(const QString& dir) { m_wanted = dir; }

    /// A .torrent bigger than this is not read (libtorrent's own default cap: 30 MiB)
    static constexpr qint64 kMaxTorrentBytes = 30LL * 1024 * 1024;

protected:
    [[nodiscard]] QString wantedDir() const override { return m_wanted; }
    [[nodiscard]] QString pattern() const override { return QStringLiteral("*.torrent"); }
    [[nodiscard]] bool ready() const override;
    Take take(const QString& path, QString& error) override;
    void log(const QString& line, bool warning) const override;

private:
    BtSession* m_session = nullptr;
    QString m_wanted;
};

} // namespace eMule::bt
