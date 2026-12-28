#pragma once

/// @file AddressLogLimiter.h
/// @brief One log line per peer address and window, so a hammering peer can't flood a log.

#include "net/Address.h"

#include <QDateTime>
#include <QHash>
#include <QMutex>
#include <QString>

namespace eMule {

/// Thread-safe. Keep one per kind of message.
class AddressLogLimiter {
public:
    static constexpr qint64 kWindowMs = 15 * 60 * 1000;

    /// True once per @p addr per kWindowMs.
    [[nodiscard]] bool shouldLog(const Address& addr)
    {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        QMutexLocker locker(&m_lock);
        if (m_logged.size() > 4096)
            m_logged.removeIf([now](const auto& it) { return now - it.value() >= kWindowMs; });
        qint64& at = m_logged[addr.toString()];
        if (at != 0 && now - at < kWindowMs)
            return false;
        at = now;
        return true;
    }

private:
    QMutex m_lock;
    QHash<QString, qint64> m_logged;   ///< address → last logged (ms)
};

} // namespace eMule
