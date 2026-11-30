#pragma once

/// @file AvailabilityLookup.h
/// @brief Asks the connected server and Kad, by hash, how many sources a shared file has.

#include "files/SourceAvailability.h"
#include "utils/Types.h"

#include <QByteArray>
#include <QObject>

#include <functional>
#include <optional>

namespace eMule {

/// One file at a time; a network not connected is left out, never waited for. Who is asked
/// when is the caller's business (PowerShare).
class AvailabilityLookup : public QObject {
    Q_OBJECT

public:
    struct ServerCount {
        uint32 sources = 0;
        uint32 complete = 0;
    };
    struct KadCount {
        uint32 others = 0;    ///< publishers but us
        bool self = false;    ///< our own record came back: the lookup reached its storers
    };
    using ServerDone = std::function<void(std::optional<ServerCount>)>;
    using KadDone = std::function<void(std::optional<KadCount>)>;
    /// Starts a half; gives back a cancel, or nullptr when it could not start (the callback
    /// is not called then).
    template <typename Done>
    using Start = std::function<std::function<void()>(const QByteArray& hash, uint64 size, Done done)>;

    /// Everything outside this class; tests replace it.
    struct Backend {
        std::function<bool()> serverReady;
        std::function<bool()> kadReady;
        Start<ServerDone> askServer;
        Start<KadDone> askKad;
    };

    explicit AvailabilityLookup(QObject* parent = nullptr);
    AvailabilityLookup(Backend backend, QObject* parent = nullptr);
    ~AvailabilityLookup() override;

    [[nodiscard]] bool serverReady() const { return m_backend.serverReady(); }
    [[nodiscard]] bool kadReady() const { return m_backend.kadReady(); }
    [[nodiscard]] bool isBusy() const { return bool(m_cancelServer) || bool(m_cancelKad); }

    struct Asked {
        bool server = false;
        bool kad = false;
    };
    /// Ask about @p hash where wanted and connected; what was really asked comes back.
    /// Answers arrive from the event loop, before @p nowMs + kTimeoutMs.
    Asked start(const QByteArray& hash, uint64 size, bool wantServer, bool wantKad, uint64 nowMs);
    /// Give up on a lookup that ran too long.
    void expire(uint64 nowMs);

    /// A server search may wait behind the user's own.
    static constexpr uint64 kTimeoutMs = 5 * 60 * 1000;

signals:
    /// unset: no usable answer (unknown, never zero)
    void serverAnswered(const QByteArray& hash, std::optional<eMule::AvailabilityLookup::ServerCount> count);
    void kadAnswered(const QByteArray& hash, std::optional<eMule::AvailabilityLookup::KadCount> count);

private:
    static Backend realBackend();
    void cancelAll();

    Backend m_backend;
    std::function<void()> m_cancelServer;
    std::function<void()> m_cancelKad;
    uint32 m_generation = 0;   // tells answers of a finished lookup apart
    uint64 m_deadline = 0;
};

} // namespace eMule
