#pragma once

/// @file ShutdownFlag.h
/// @brief Set once the core stops: read-only scans on workers end early.
///
/// The exit waits for the global pool; a scan of 1000s of .met files on a slow mount
/// (rclone, NAS) held it 90 s. A scan checks this between files and, once set, posts
/// nothing: a partial result taken for a whole one would drop rows a later save writes.
/// Writes never check it, nor reads a shutdown save depends on.

#include <atomic>

namespace eMule {

namespace detail {
inline std::atomic<bool> g_shuttingDown{false};
}

[[nodiscard]] inline bool shuttingDown()
{
    return detail::g_shuttingDown.load(std::memory_order_relaxed);
}

/// DaemonApp::stop() sets it, start() clears it (tests start a core again)
inline void setShuttingDown(bool on)
{
    detail::g_shuttingDown.store(on, std::memory_order_relaxed);
}

} // namespace eMule
