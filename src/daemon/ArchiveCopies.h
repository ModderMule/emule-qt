#pragma once

/// @file ArchiveCopies.h
/// @brief Preview copies on their way to a GUI on another computer: each in a folder of its
///        own in the temp folder, named by a random id that ReadStream takes, deleted once
///        dropped, when its client goes, or after kIdleMs without a read. Main thread.

#include <QString>

#include <optional>

class QObject;

namespace eMule::ArchiveCopies {

/// A copy nobody read for so long goes
inline constexpr int kIdleMs = 10 * 60 * 1000;

/// A new folder to build one in, empty if it cannot be made; leftovers of earlier runs go.
/// Any thread, best a worker: the temp folder may be on a slow drive.
[[nodiscard]] QString makeFolder();
/// Nothing was built in @p folder.
void discard(const QString& folder);
/// The copy @p path in makeFolder() folder @p folder (empty: the file's own), for @p owner
/// alone. Its id. The folder goes with the last copy in it.
[[nodiscard]] QString add(const QString& path, QObject* owner, const QString& folder = {});
/// Where copy @p id of @p owner is; counts as a read.
[[nodiscard]] std::optional<QString> find(const QString& id, const QObject* owner);
/// Delete it. False: none of @p owner's.
bool drop(const QString& id, const QObject* owner);
/// What an id starts with (no file hash does)
[[nodiscard]] bool isId(const QString& id);

} // namespace eMule::ArchiveCopies
