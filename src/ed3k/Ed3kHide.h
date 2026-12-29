#pragma once

/// @file Ed3kHide.h
/// @brief Hiding (hops.md §1 "One machine, two nodes"): the anonymous node of the session,
/// started and stopped live from the prefs, and which key each file is held under.
///
/// - Global switch: while hiding, new ed3k searches, downloads and new shares go under the
///   anonymous key; files held before keep their key (keys.json, Config/ed3k). A file is
///   never under both keys (packmule refuses it) and moves only after the user was asked (§1).
/// - One hop count for every use (lookups, downloads, shares, publish, rooms, paid), 0 to 3;
///   gates at the core default; nodeKeyUses 0. 0 = deniable, not hidden (§2.6). packmule takes
///   per-use counts too (HideCfg), not offered here.
/// - Forwarding for others (§5) is always on while hiding: no switch here (packmule keeps one).
/// - Key per use (§1): keyForUse() = anonymous while hiding is wanted, else node key; a file keeps
///   keyFor(root). Hiding off: nothing under the anonymous key.
/// - Fallback: hiding off for fallbackDays + 0 to 7 random days (per file), a complete shared
///   file goes to the node key, so a switch turned off by accident ends no share for good.
///   Never: unfinished downloads, members of own sets, rooms, live. A moved file stays there.
/// - The seed is Config/ed3k/anon.key (owner-only, a secret, never logged).
/// - Files of the anonymous key are not served while hiding is off, until the fallback.
/// - HTTP, hoster, eD2K and LAN never go anonymous (ffi.md MUST): only the joins that say
///   so (Ed3kJoinBase::anonCapable) use the anonymous key. Joins of other networks do when
///   their Kad publishing switch is on (setAnonKey): their ed3k side only, the download on
///   that network stays direct.
/// - was: ToDo: topics (sets) and live under the anonymous key; rooms and paid not switched
///   (done, batch 16: live, channel search, followed and own sets, rooms, paid and the upload
///   queue take keyForUse() / the files' key and keyed events).
/// - was: ToDo: a paid channel watched anonymously is followed under the node key
///   (Ed3kPaid::followChannel has no key); members of a followed set download by the hiding
///   switch, not the set's key (Ed3kDownloadSpec has no key) (done: followChannel takes the
///   stream's key; Ed3kDownloadSpec::key = the set's, refused for the other/held key).

#include "Ed3kFfi.h"

#include <QNetworkProxy>
#include <QObject>
#include <QString>
#include <QTimer>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace eMule::ed3k {

class Ed3kSession;

/// Root -> key. One row per file ever held: 33 bytes each instead of an 80-byte map node.
class KeyedRoots {
public:
    [[nodiscard]] std::optional<::ed3k::KeyKind> find(const ::ed3k::Root& root) const;
    /// The key it had; nullopt: new
    std::optional<::ed3k::KeyKind> set(const ::ed3k::Root& root, ::ed3k::KeyKind key);
    [[nodiscard]] std::size_t count(::ed3k::KeyKind key) const;
    /// Sorted by root
    void forEach(const std::function<void(const ::ed3k::Root&, ::ed3k::KeyKind)>& fn) const;

private:
    struct Row {
        ::ed3k::Root root;
        ::ed3k::KeyKind key;
    };
    /// by the first byte, each sorted: a new root moves few others
    std::array<std::vector<Row>, 256> m_rows;
};

/// The prefs of hiding (ed3kHide, ed3kHops, ed3kHopShare, ed3kForward, ed3kReportProxy*).
struct Ed3kHideSettings {
    bool on = false;
    int hops = 1;             ///< 0 to 3, every use; 0 = deniable (§2.6)
    int sharePercent = 25;    ///< of the upload limit for others' paths (§5)
    /// share reports under the anonymous key (subscription.md §5.3) go through this proxy
    /// alone; nullopt: none are sent (anonReports off)
    std::optional<QNetworkProxy> reportProxy{};
    /// HTTP sources (ws=/wh=) of anonymous downloads through reportProxy alone (never direct);
    /// off or no proxy: they are not used (hops.md §1)
    bool anonHttp = false;
    /// forward for others' paths also while not hiding (§5; on = always)
    bool forward = false;
    /// hiding off this many days: shared files go to the node key; 0 = never
    int fallbackDays = 14;

    friend bool operator==(const Ed3kHideSettings&, const Ed3kHideSettings&) = default;
};

/// What GetEd3kStatus "hide" shows.
struct Ed3kHideStatus {
    bool on = false;            ///< the pref
    bool running = false;       ///< the anonymous node runs
    QString nodeId;             ///< the anonymous node ID, 8 hex (public)
    int hops = 0;
    int paths = 0;              ///< paths this machine owns
    int built = 0;              ///< of them built
    bool waitingForHops = false;   ///< hiding, no path built yet (20 hops needed first)
    int anonFiles = 0;          ///< files recorded under the anonymous key
    int fallbackDays = 0;       ///< Ed3kHideSettings::fallbackDays
    bool hop = false;           ///< the anonymous node sets HOP (anonState)
    bool router = false;        ///< it sets ROUTER
    /// running with a gate: its files can be found; false while running at 0 hops on a
    /// leaf: nothing under the anonymous key is found (§2.6 Inwards, the user is told)
    bool shares = false;
};

class Ed3kHide : public QObject {
    Q_OBJECT

public:
    static inline const QString kSeedFile = QStringLiteral("anon.key");
    static inline const QString kKeysFile = QStringLiteral("keys.json");

    explicit Ed3kHide(Ed3kSession& session, QObject* parent = nullptr);
    ~Ed3kHide() override;

    /// The prefs; applied at once while the node runs (no restart).
    void setSettings(const Ed3kHideSettings& settings);
    [[nodiscard]] const Ed3kHideSettings& settings() const { return m_settings; }

    /// Starts or stops the anonymous node as the settings say; hopping and share. After the
    /// session's start (hops.dat imported) and on a change.
    void apply();
    /// What may be forwarded for others now, as @p num / @p den of the node's upload limit
    /// (BandwidthCoordinator, every tick); den 0: the pref's share of it.
    void setForwardShare(std::uint32_t num, std::uint32_t den);
    /// The node started: keys.json of its state dir is read.
    void attach();
    /// The node stopped (or died): saved, nothing runs.
    void detach();

    /// The anonymous node runs.
    [[nodiscard]] bool hiding() const;
    /// The node forwards for others' paths (§5): while hiding, or the forward pref.
    [[nodiscard]] bool forwarding() const;
    /// Hiding is wanted (the pref) or runs: what is new goes under the anonymous key, also
    /// before its node started (no auto-connect, a link at start-up).
    [[nodiscard]] bool hidingWanted() const;
    [[nodiscard]] std::optional<::ed3k::NodeId> anonId() const;

    // -- which key a file is under -------------------------------------------

    /// The key a new use goes under (search, live, followed set, room, paid, §1): the
    /// anonymous key while hiding is wanted (hidingWanted), else the node key.
    [[nodiscard]] ::ed3k::KeyKind keyForUse() const;
    /// The key a file of an anon-capable join goes under: its recorded one; a new one under
    /// the anonymous key while hiding is wanted (hidingWanted), else the node key.
    [[nodiscard]] ::ed3k::KeyKind keyFor(const ::ed3k::Root& root) const;
    /// The key recorded for @p root; nullopt: never held.
    [[nodiscard]] std::optional<::ed3k::KeyKind> recorded(const ::ed3k::Root& root) const;
    /// Records @p root under @p key (saved, debounced).
    void record(const ::ed3k::Root& root, ::ed3k::KeyKind key);
    /// Hiding is off for long enough that a file of the anonymous key may go to the node key:
    /// fallbackDays + this root's random part. Joins ask Ed3kJoinBase::keyFallsBack.
    [[nodiscard]] bool fallbackDue(const ::ed3k::Root& root) const;
    /// The first files may be due (cheap: asked before walking a share).
    [[nodiscard]] bool fallbackBegun() const;
    /// Tests: the fallback's clock runs @p secs ahead.
    void setFallbackClockAhead(qint64 secs) { m_clockAhead = secs; }
    /// The key a file is held under now (ed3k_file_key), else the recorded one.
    [[nodiscard]] std::optional<::ed3k::KeyKind> keyOf(const ::ed3k::Root& root) const;

    /// A new anonymous key (hops.md §1: queue places and what uploaders remember are lost;
    /// the GUI asked). The anonymous node restarts under it while hiding. false: not written.
    bool newAnonKey(QString* error = nullptr);

    [[nodiscard]] Ed3kHideStatus status() const;

    /// Path events (HopsPath*): the status moved.
    void onEvent(const ::ed3k::Event& ev);

    /// "Node" / "Anonymous" for the GUI (not localized: an IPC value).
    [[nodiscard]] static QString keyName(::ed3k::KeyKind key);
    /// @p s as applied: hops 0 to 3, share 1 to 100.
    [[nodiscard]] static Ed3kHideSettings normalized(Ed3kHideSettings s);
    /// The HideCfg of @p hops: every use at that count, nothing under the node key.
    [[nodiscard]] static ::ed3k::HideCfg hideCfg(int hops);

signals:
    /// The anonymous node started (also again under a new key): Ed3kCredit::applyAnonKey.
    void started();
    /// The anonymous node stopped: its downloads and shares are gone.
    void stopped();
    /// Running, paths or the key of a file changed (PushEd3kHideChanged).
    void changed();
    /// A recorded file moved to @p key (the user was asked, §1): joins that left it out
    /// for the anonymous key take it again (Ed3kJoinBase::rejoinSkipped).
    void keyMoved(const ::ed3k::Root& root, ::ed3k::KeyKind key);

private:
    /// The anonymous node started or stopped as the settings say.
    void applyNode();
    void applyShare();
    /// anonReports on only while a report proxy is set and hiding runs.
    void applyReports();
    /// http-source.md §3.2: the engine's switch for anonymous downloads' HTTP sources.
    void applyHttp();
    /// Notes when hiding went off (kept in keys.json); forgotten while it is on.
    void stampOff();
    void clearOff();
    [[nodiscard]] qint64 fallbackNow() const;
    void load();
    void save();
    void scheduleSave();

    Ed3kSession& m_session;
    Ed3kHideSettings m_settings;
    /// what the engine was given: running with these hops; nullopt: not hiding
    std::optional<int> m_appliedHops;
    std::optional<bool> m_appliedHopping;
    /// The share of the upload limit for others' paths (§5) in force.
    using Share = std::pair<std::uint32_t, std::uint32_t>;
    std::optional<Share> m_forwardShare;   ///< setForwardShare(); none: the pref
    std::optional<Share> m_appliedShare;
    std::optional<bool> m_appliedReports;
    std::optional<bool> m_appliedHttp;
    KeyedRoots m_keys;
    qint64 m_offSince = 0;      ///< Unix s hiding went off; 0: on, or nothing to move
    QByteArray m_offSalt;       ///< random per switch-off: spreads the files over a week
    bool m_wasOn = false;       ///< on since keys.json was due: its offSince is void
    qint64 m_clockAhead = 0;
    QString m_dir;
    bool m_loaded = false;
    QTimer m_saveTimer;
};

} // namespace eMule::ed3k
