#pragma once

/// @file CoreAttachment.h
/// @brief Which core this GUI talks to, and whether closing the GUI stops it.
///
/// A local core is attached by default: it stops when the GUI closes, also one
/// the GUI found running, e.g. started by the updater (#106, #120). The user can
/// detach it: the core then keeps running. A remote core never stops with the GUI.

#include <QIcon>
#include <QObject>
#include <QString>

#include <cstdint>

namespace eMule {

class CoreAttachment : public QObject {
    Q_OBJECT

public:
    static CoreAttachment& instance();

    /// The core address @p host is another machine: nothing to discover or launch here.
    /// Wildcards (0.0.0.0, ::, *), loopback and own addresses are local (#120). A
    /// hostname is local when it names this machine or every address it resolves to
    /// is ours; unresolvable is remote. Blocks up to OwnAddress::kLookupTimeoutMs.
    [[nodiscard]] static bool isRemoteAddress(const QString& host);
    /// Where to dial a core configured at @p host. Remote: as given (re-resolved per
    /// connect, TLS pin stays the name). Local: the address the core binds for that
    /// value, loopback for wildcards.
    [[nodiscard]] static QString dialHost(const QString& host);

    /// The user went back to a local core: a remote address still in the preferences file
    /// @p prefsPath would win at the next start (and the core could not listen on it).
    /// A local one there stays: it is the core's own.
    static void forgetRemoteInPrefs(const QString& prefsPath, const QString& host, uint16_t port);

    /// Store the settings of this machine (tray, start, icons, player, sounds) in the local
    /// preferences file when no core writes it: a remote or Docker core keeps its own file
    /// and GetPreferences does not return them.
    static void saveGuiOwnPrefs();

    /// Where the core is. @p remote = another machine.
    void setTarget(const QString& host, uint16_t port, bool remote);
    /// This GUI started the core (shown in the location text)
    void noteLaunched();

    [[nodiscard]] bool isRemote() const { return m_remote; }
    [[nodiscard]] bool launchedByGui() const { return m_launched; }
    [[nodiscard]] bool stopsOnExit() const { return !m_remote && !m_userDetached; }
    /// Only a local core can be attached; a remote one never stops with the GUI.
    [[nodiscard]] bool canToggle() const { return !m_remote; }
    /// Host as dialed, no brackets
    [[nodiscard]] QString host() const { return m_host; }
    [[nodiscard]] uint16_t port() const { return m_port; }
    /// "127.0.0.1:4712"; brackets around an IPv6 host
    [[nodiscard]] QString address() const;

    /// User choice: true = attach (stop core on exit), false = detach.
    void setStopsOnExit(bool stop);
    void toggle() { setStopsOnExit(!stopsOnExit()); }

    /// "Local core at …" / "Remote core at …"
    [[nodiscard]] QString locationText() const;
    /// What happens to the core when the GUI closes
    [[nodiscard]] QString exitText() const;
    /// Both lines, for a tooltip
    [[nodiscard]] QString toolTip() const;
    /// Chain link: closed = attached, broken = detached
    [[nodiscard]] QIcon icon(const QColor& color) const;

signals:
    void changed();

private:
    CoreAttachment() = default;

    QString m_host;
    uint16_t m_port = 0;
    bool m_remote = false;
    bool m_launched = false;
    bool m_userDetached = false;   ///< attached by default (#120); kept across relaunch/reconnect
};

} // namespace eMule
