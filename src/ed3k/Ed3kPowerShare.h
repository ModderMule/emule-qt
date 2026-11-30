#pragma once

/// @file Ed3kPowerShare.h
/// @brief PowerShare's ed3k side (core transfer/PowerShare.h): who asks for shared files on
/// ed3k, how many sources a root has (a source search by root, once per 12 h there), and the
/// bytes uploaded. The lane is packmule's (Engine::powerShare, set by Ed3kShared).

#include "Ed3kFfi.h"

#include "transfer/PowerShare.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QObject>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace eMule::ed3k {

class Ed3kSession;
class Ed3kShared;
class Ed3kUploads;

class Ed3kPowerShare : public QObject {
    Q_OBJECT

public:
    /// All three must outlive it.
    Ed3kPowerShare(Ed3kSession& session, const Ed3kShared& shared, const Ed3kUploads& uploads, QObject* parent = nullptr);

    /// For PowerShare::setEd3k; its calls do nothing once this is gone.
    [[nodiscard]] PowerShareEd3k side();

    [[nodiscard]] std::vector<PowerShareEd3k::Requester> requesters();
    /// Connected, and @p hash is shared under a known root.
    [[nodiscard]] bool ready(const QByteArray& hash) const;
    /// fileHash() of the shared file @p root (32 B), as requesters() last found it; else empty.
    [[nodiscard]] QByteArray hashOfRoot(const QByteArray& root) const;

signals:
    /// @p bytes of the shared file @p hash went out in a turn.
    void uploaded(const QByteArray& hash, std::uint64_t bytes);

private:
    using Done = AvailabilityLookup::Ed3kDone;
    /// (key, lookup) of a source search
    using Lookup = std::pair<::ed3k::KeyKind, std::uint64_t>;

    [[nodiscard]] std::function<void()> ask(const QByteArray& hash, Done done);
    void onEventPolled(const ::ed3k::Event& event, ::ed3k::KeyKind key);
    /// Shared files of @p roots into m_hashes; those unknown are looked for at most once a minute.
    void resolve(const std::set<::ed3k::Root>& roots);
    /// nullptr: no shared file.
    [[nodiscard]] const QByteArray* hashOf(const ::ed3k::Root& root) const;

    Ed3kSession& m_session;
    const Ed3kShared& m_shared;
    const Ed3kUploads& m_uploads;
    std::map<Lookup, Done> m_lookups;
    std::map<::ed3k::Root, QByteArray> m_hashes;   ///< empty: no shared file
    QElapsedTimer m_scanned;
};

} // namespace eMule::ed3k
