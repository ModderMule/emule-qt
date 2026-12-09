#pragma once

/// @file BindAddress.h
/// @brief The "bind address" preference applied to every socket the client opens.
///
/// The value selects a local interface: an IPv4/IPv6 literal, an interface name, or a
/// subnet ("10.64.0.0/10" = the interface holding an address in it). A literal binds that
/// address and runs that family only; a name or subnet binds the wildcard and relies on
/// the interface pin (InterfacePin.h), so both families work on that interface.
/// Listening sockets of a whole interface bind each of its addresses, not the wildcard
/// (#190): a wildcard holds the port on every interface (Linux counts wildcard vs a
/// specific address as a clash; Windows' pin does not confine incoming at all). The
/// sockets follow address changes (listenAddresses(), AddressWatch) without a reopen.
/// A selection that does not resolve fails closed — no socket is opened — because falling
/// back to "any" would defeat the point for someone pinning a VPN.
/// Resolved on a preference change and by refresh(); never per socket.

#include "net/Address.h"

#include <QHostAddress>
#include <QList>
#include <QString>

#include <functional>
#include <optional>

namespace eMule::BindAddress {

/// One local interface that is up, as the resolver sees it.
struct LocalInterface {
    QString name;                   ///< "en0" / "tun0" / Windows adapter id
    QString friendlyName;           ///< Windows "Ethernet 2"; elsewhere same as name
    int index = 0;                  ///< OS interface index
    QList<QHostAddress> addresses;  ///< no scope ids
    QList<QHostAddress> temporary{};  ///< RFC 4941 privacy ones among them
    QList<QHostAddress> deprecated{}; ///< preferred lifetime over

    friend bool operator==(const LocalInterface&, const LocalInterface&) = default;
};

/// Which families a socket can be pinned to on one interface, tried on throwaway sockets.
struct PinProbe {
    bool v4 = true;
    bool v6 = true;
    int v4Error = 0;                ///< OS error of the failed IPv4 pin, 0 = none
    int v6Error = 0;
    bool dual = true;               ///< IPv4 half of a dual-stack socket pinned too (Windows: own option)
    int dualError = 0;

    friend bool operator==(const PinProbe&, const PinProbe&) = default;
};

enum class State {
    Unrestricted,   ///< nothing selected, nothing pinned
    Bound,          ///< selection resolved to an interface
    Blocked         ///< selection does not resolve — no socket may be opened
};

struct Resolution {
    State state = State::Unrestricted;
    QString selector;               ///< trimmed preference text
    int index = 0;
    QString name;
    QString friendlyName;
    QHostAddress literal;           ///< set when the selector is an address
    QHostAddress v4;                ///< interface's first IPv4, may be null
    bool hasGlobalIPv6 = false;
    PinProbe pin;                   ///< a family that cannot be pinned is not used
    bool noInternetRoute = false;   ///< no default route on it (split-tunnel VPN): only its subnets reachable
    QString reason;                 ///< why Blocked

    [[nodiscard]] bool wholeInterface() const { return state == State::Bound && literal.isNull(); }
    friend bool operator==(const Resolution&, const Resolution&) = default;
};

/// Sockets opened under @p a are still right under @p b. Routes do not count: a VPN
/// adds its routes after the adapter is up, pinned sockets stay valid meanwhile.
/// Whole interface: its global IPv6 coming and going (privacy rotation, RA renumber)
/// does not count either — the device pin holds, the IPv6 scan follows the address (#117).
[[nodiscard]] inline bool sameBinding(Resolution a, Resolution b)
{
    a.noInternetRoute = b.noInternetRoute = false;
    if (a.wholeInterface() && b.wholeInterface())
        a.hasGlobalIPv6 = b.hasGlobalIPv6 = false;
    return a == b;
}

/// Pure: resolve @p selector against @p interfaces.
[[nodiscard]] Resolution resolve(const QString& selector, const QList<LocalInterface>& interfaces);

/// Interfaces that are up and running, from the OS (or the test source).
[[nodiscard]] QList<LocalInterface> localInterfaces();

/// Test seam: replace the OS enumeration; an empty function restores it.
void setInterfaceSource(std::function<QList<LocalInterface>()> source);

/// Test seam: replace the pin probe; an empty function restores it. Without a seam the
/// probe runs only on the OS enumeration (a test source's indexes are not real).
void setPinProbe(std::function<PinProbe(int index, const QString& name)> probe);

/// The cached resolution; re-resolved when the preference text changed.
[[nodiscard]] Resolution current();

/// Re-enumerate and re-resolve. True when the resolution changed.
bool refresh();

/// refresh() when a selection is set and the last look is older than @p ms.
void refreshIfOlder(int ms);

/// The GUI of a core on another machine or in a container: the preference names an interface
/// over there, so nothing is selected here.
void setForeign(bool foreign);

/// False while the selection does not resolve: nothing may be sent, pinned or not.
[[nodiscard]] bool outboundAllowed();

/// True when the preference holds anything at all, usable or not.
[[nodiscard]] bool isConfigured();

/// The bind mode: Any when nothing is configured or a whole interface is selected
/// (AnyIPv4/AnyIPv6 when the other family cannot be pinned), the address for a literal,
/// nullopt when blocked (do not open the socket). Listening sockets of a whole interface
/// bind listenAddresses() instead (UdpSocketSet, ListenSocket).
[[nodiscard]] std::optional<QHostAddress> listenAddress();

/// Pure: what the listening sockets bind under @p r. Unrestricted: Any; a literal: it;
/// a whole interface: each IPv4 and non-link-local IPv6 of it of a pinnable family, IPv4
/// first. RFC 4941 addresses only with @p usePrivacy or when nothing else is there (then
/// first), deprecated ones of them never. Blocked: empty.
[[nodiscard]] QList<QHostAddress> listenAddressesOf(const Resolution& r,
                                                    const QList<LocalInterface>& interfaces,
                                                    bool usePrivacy);

/// listenAddressesOf() for the current selection and interfaces.
[[nodiscard]] QList<QHostAddress> listenAddresses();

/// What an outgoing socket towards @p dest binds to before it is pinned; nullopt when
/// blocked or @p dest is of the family a literal excludes.
[[nodiscard]] std::optional<QHostAddress> sourceFor(const Address& dest);

/// False when @p dest is of the family a literal excludes, or the selection is blocked.
[[nodiscard]] bool canReach(const Address& dest);

/// The bound IPv4 address, else empty — for the IPv4-only consumers
/// (ED2K local IP, UPnP discovery).
[[nodiscard]] QString ipv4Literal();

/// One source address for a process that cannot pin its sockets (the hoster sidecar):
/// the literal, else the interface's IPv4 if pinnable, else its first non-link-local IPv6.
/// Empty when nothing is selected; 127.0.0.1 while blocked, so nothing gets out.
[[nodiscard]] QString sourceAddress();

/// True when the selection leaves no IPv6 to use. Only a side effect of the bind,
/// never its own pref: max reachability by many peers is the goal (#192).
[[nodiscard]] bool isIPv4Only();

/// True when @p interfaceName (name, friendly name or index) is the bound interface, or
/// nothing is selected.
[[nodiscard]] bool isBoundInterface(const QString& interfaceName);

} // namespace eMule::BindAddress
