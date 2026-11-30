#pragma once

/// @file Ed3kProxyLinkFilter.h
/// @brief Filter lists on a link the proxy never fetched (proxy.md §10.2): which files Kad says it is.
///
/// - lists name roots, not links: ALIAS records of the link id (`url`) and of the hoster's checksum
///   (`md5`, `sha1`, `sha256`) name roots, those are judged
/// - one record naming a judged file refuses the link. Anyone can publish a false one; lists are
///   opt-in and only mark until the user sets them to hide or refuse, so this is the user's choice
/// - a record of another size than the hoster tells isn't about this file
/// - no answer in time: not refused (the root is judged again once fetched)
///
/// Daemon thread, one look per ask.

#include <QObject>
#include <QString>

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <vector>

namespace eMule::ed3k {

class Ed3kProxyLinkFilter : public QObject {
public:
    using Key = std::array<std::uint8_t, 32>;
    struct Candidate {
        Key root{};
        std::uint64_t size = 0;   ///< 0: not told
    };
    /// The engine's ALIAS search (a seam for tests).
    struct Engine {
        std::function<std::optional<std::uint32_t>(std::string_view scheme, std::span<const std::uint8_t> id)> start;
        std::function<std::vector<Candidate>(std::uint32_t search)> take;   ///< ends the search too
        std::function<void(std::uint32_t search)> end;
    };

    explicit Ed3kProxyLinkFilter(Engine engine, QObject* parent = nullptr);
    ~Ed3kProxyLinkFilter() override;

    /// @p refuses: a list refuses the file of a root. @p any: some list hides or refuses at all.
    void setFilter(std::function<bool(const Key&)> refuses, std::function<bool()> any);
    /// Whether looking is worth it.
    [[nodiscard]] bool active() const { return m_refuses && m_any && m_any(); }

    /// The link's own records, beside the resolver's Check.
    void look(std::uint64_t ask, const Key& linkId);
    /// The Check told @p size and @p checksum ("md5:…", empty: none): its records too, then
    /// @p done(refused) once, at most @p waitMs later (at once when known).
    void finish(std::uint64_t ask, std::uint64_t size, const QString& checksum, int waitMs, std::function<void(bool)> done);
    /// The ask is gone: done() never runs.
    void cancel(std::uint64_t ask);
    void clear();
    /// An AliasFound; true: one of ours.
    bool found(std::uint32_t search);

    /// "md5:hex" → scheme and bytes; nullopt: not one ALIAS records know.
    [[nodiscard]] static std::optional<std::pair<std::string_view, std::vector<std::uint8_t>>> checksumId(const QString& checksum);

private:
    struct Look {
        std::set<std::uint32_t> searches;
        std::vector<std::uint64_t> judged;   ///< sizes of the judged files named (0: not told)
        std::uint64_t size = 0;
        std::uint64_t serial = 0;
        std::function<void(bool)> done;
    };
    void search(std::uint64_t ask, std::string_view scheme, std::span<const std::uint8_t> id);
    [[nodiscard]] static bool refused(const Look& l);
    /// Tells done() when it is decided (@p last: no more waiting).
    void settle(std::uint64_t ask, bool last);

    Engine m_engine;
    std::function<bool(const Key&)> m_refuses;
    std::function<bool()> m_any;
    std::map<std::uint64_t, Look> m_looks;   ///< by ask
    std::uint64_t m_serial = 0;
};

} // namespace eMule::ed3k
