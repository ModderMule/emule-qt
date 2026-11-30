#pragma once

/// @file AvailabilityLookup.h
/// @brief Asks the connected server, Kad and ed3k, by hash, how many sources a shared file has.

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
    struct Ed3kCount {
        uint32 others = 0;    ///< publishers but us
    };
    using Ed3kDone = std::function<void(std::optional<Ed3kCount>)>;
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
        /// ed3k is not in core: setEd3k(), unset without it
        std::function<bool(const QByteArray& hash)> ed3kReady = {};
        Start<Ed3kDone> askEd3k = {};
    };

    explicit AvailabilityLookup(QObject* parent = nullptr);
    AvailabilityLookup(Backend backend, QObject* parent = nullptr);
    ~AvailabilityLookup() override;

    [[nodiscard]] bool serverReady() const { return m_backend.serverReady(); }
    [[nodiscard]] bool kadReady() const { return m_backend.kadReady(); }
    /// ed3k is connected and knows the root of @p hash.
    [[nodiscard]] bool ed3kReady(const QByteArray& hash) const { return m_backend.ed3kReady && m_backend.ed3kReady(hash); }
    void setEd3k(std::function<bool(const QByteArray& hash)> ready, Start<Ed3kDone> ask);
    [[nodiscard]] bool isBusy() const { return bool(m_cancelServer) || bool(m_cancelKad) || bool(m_cancelEd3k); }

    struct Asked {
        bool server = false;
        bool kad = false;
        bool ed3k = false;
        [[nodiscard]] bool any() const { return server || kad || ed3k; }
    };
    /// Ask about @p hash where wanted and connected; what was really asked comes back.
    /// Answers arrive from the event loop, before @p nowMs + kTimeoutMs.
    Asked start(const QByteArray& hash, uint64 size, Asked want, uint64 nowMs);
    /// Give up on a lookup that ran too long.
    void expire(uint64 nowMs);

    /// A server search may wait behind the user's own.
    static constexpr uint64 kTimeoutMs = 5 * 60 * 1000;

signals:
    /// unset: no usable answer (unknown, never zero)
    void serverAnswered(const QByteArray& hash, std::optional<eMule::AvailabilityLookup::ServerCount> count);
    void kadAnswered(const QByteArray& hash, std::optional<eMule::AvailabilityLookup::KadCount> count);
    void ed3kAnswered(const QByteArray& hash, std::optional<eMule::AvailabilityLookup::Ed3kCount> count);

private:
    static Backend realBackend();
    void cancelAll();

    Backend m_backend;
    std::function<void()> m_cancelServer;
    std::function<void()> m_cancelKad;
    std::function<void()> m_cancelEd3k;
    uint32 m_generation = 0;   // tells answers of a finished lookup apart
    uint64 m_deadline = 0;
};

} // namespace eMule
