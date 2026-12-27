#pragma once

/// @file LandedCategories.h
/// @brief The category of files that Usenet, hoster and ed3k downloads put into the share.
///
/// An eD2K download is its own shared file and keeps its category. The others land as a path
/// that is hashed later: the category waits here until the shared file takes it
/// (KnownFile::adoptCategory), over a restart too. Torrents are asked live
/// (BtSession::category). Main thread only.

#include "utils/Types.h"

#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>

namespace eMule {

class LandedCategories {
public:
    /// @p listPath: "<category> <path key>" per line. Replaces what is held.
    void load(const QString& listPath);
    /// Off the main thread; nothing when unchanged.
    void save();
    [[nodiscard]] bool isDirty() const { return m_dirty; }

    /// @p category 0 is not kept.
    void note(const QStringList& paths, int category);
    /// The category for the shared file at @p path, dropped from the list. 0: none waits
    int take(const QString& path);
    /// The category list changed (remapCategoryIndex()); saved at once.
    void remap(const QHash<uint32, uint32>& oldToNew);
    [[nodiscard]] qsizetype size() const { return m_byKey.size(); }

    /// The daemon's one list.
    static LandedCategories& instance();

    /// Files that never get shared stay: oldest go beyond this many
    static constexpr qsizetype kMaxEntries = 20'000;

private:
    void add(const QString& key, int category);

    QString m_listPath;
    QList<QString> m_order;        ///< oldest first
    bool m_dirty = false;
    QHash<QString, int> m_byKey;   ///< SharedFileList::pathKey -> category
};

} // namespace eMule
