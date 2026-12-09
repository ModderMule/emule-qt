#pragma once

/// @file DaemonIndexerWebBackend.h
/// @brief The REST API's view of the indexer searches, as the daemon provides it.
///
/// Searches go to theIndexerSearchList, the one the IPC uses; grabs go through
/// grabIndexerResult(), the IPC grab's own code; accounts through saveIndexerConfigs()
/// and testIndexerAccount(), what SetIndexers/TestIndexer run.

#include "webserver/IndexerWebBackend.h"

#include <functional>

namespace eMule {

class DaemonIndexerWebBackend final : public IndexerWebBackend {
public:
    /// @p onAccountsChanged re-applies the indexer prefs (DaemonApp::applyIndexerConfig)
    explicit DaemonIndexerWebBackend(std::function<void()> onAccountsChanged = {})
        : m_onAccountsChanged(std::move(onAccountsChanged)) {}

    [[nodiscard]] bool available() const override;
    StartResult start(const Query& query) override;
    [[nodiscard]] QCborArray searches() const override;
    [[nodiscard]] std::optional<QCborMap> search(quint32 id) const override;
    [[nodiscard]] std::optional<QCborArray> results(quint32 id) const override;
    bool stop(quint32 id) override;
    bool remove(quint32 id) override;
    void grab(quint32 searchId, const QString& resultId, const GrabOptions& options,
              std::function<void(const GrabResult&)> done) override;
    [[nodiscard]] QString saveAccounts(const QList<IndexerConfig>& configs) override;
    [[nodiscard]] QString testAccount(const IndexerConfig& config,
                                      std::function<void(const TestResult&)> done) override;

private:
    std::function<void()> m_onAccountsChanged;
};

} // namespace eMule
