#pragma once

/// @file Ed3kNat.h
/// @brief The ed3k node's firewall verdict from its NAT state; the daemon and the GUI ask it.

#include <QtGlobal>

namespace eMule {

/// Behind NAT in every family known, no router duty and no reach test still running.
/// Classes: 0 unknown, 1 open, 2 cone, 3 symmetric.
[[nodiscard]] constexpr bool ed3kNatFirewalled(bool router, qint64 checking, qint64 class4, qint64 class6)
{
    // not while a reach test runs: a cone class shows before the test can prove the port open
    return !router && checking == 0 && class4 != 1 && class6 != 1 && (class4 > 1 || class6 > 1);
}

} // namespace eMule
