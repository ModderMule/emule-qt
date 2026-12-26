#pragma once

/// @file ArrWanted.h
/// @brief Polls the Wanted > Missing list of each configured Sonarr/Radarr
///        (Preferences::arrInstances) and hands the titles to ArrSearchBridge.

#include "net/GuardedNetworkAccessManager.h"
#include "prefs/ArrInstance.h"
#include "webserver/ArrCompat.h"

#include <QDateTime>
#include <QHash>
#include <QList>
#include <QObject>
#include <QTimer>

namespace eMule {

class ArrSearchBridge;

class ArrWanted : public QObject {
    Q_OBJECT

public:
    ArrWanted(ArrSearchBridge* bridge, QObject* parent = nullptr);
    ~ArrWanted() override;

    /// Reads arrApiEnabled, arrInstances and arrWantedPollMinutes; polls at once
    /// when that turned the feed on.
    void applyPreferences();

    /// Reads the Wanted lists now. False while the feed is off.
    bool pollNow();

    /// One instance's last poll, for the status list.
    struct Source {
        QString name;
        bool radarr = false;
        QDateTime lastPolled;
        QString error;     ///< empty: read
        int wanted = 0;    ///< missing episodes or movies
    };
    [[nodiscard]] QList<Source> sources() const;
    [[nodiscard]] bool isOn() const { return m_on; }
    [[nodiscard]] bool isPolling() const { return m_pending > 0; }
    [[nodiscard]] const ArrSearchBridge* bridge() const { return m_bridge; }

    /// Episodes / movies read per instance and poll.
    static constexpr int kItemsPerInstance = 1000;
    /// Episodes per request: each record carries its whole series.
    static constexpr int kPageSize = 200;

private:
    void poll();
    void ask(const ArrInstance& inst, int page);
    void finishRound();

    ArrSearchBridge* m_bridge;
    GuardedNetworkAccessManager m_nam;
    QTimer m_timer;
    QList<arr::WantedTerm> m_round;   ///< answers of the poll in progress
    QList<arr::WantedTerm> m_last;    ///< the poll before: stands in for an instance that failed
    QHash<QString, Source> m_sources; ///< by instance name
    QList<ArrInstance> m_instances;   ///< as last applied: a change polls soon
    int m_pending = 0;
    bool m_on = false;
};

/// The daemon's poller, for the IPC handlers. Null until DaemonApp made it.
extern ArrWanted* theArrWanted;

} // namespace eMule
