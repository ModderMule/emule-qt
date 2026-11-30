#pragma once

/// @file Ed3kBlobFiles.h
/// @brief Small ed3k files kept in memory: own ones shared and published under their
/// keywords, found ones fetched whole. Base of the live channel files (Ed3kLiveFiles) and the
/// room list files (Ed3kRoomFiles), which say what such a file is.
///
/// - Fetched files are kept by root (the newest kCacheMax).
/// - What is published is published again when ed3k starts again.
/// - Key (hops.md §1): an own file goes under the key given (recorded in Ed3kHide); one of
///   the anonymous key is shared only while hiding runs. Fetches follow the hiding switch
///   (anonCapable: Ed3kHide::keyFor), like the search that found them.

#include "Ed3kJoinBase.h"

#include <QByteArray>
#include <QByteArrayView>
#include <QString>

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

class QTimer;

namespace eMule::ed3k {

class Ed3kBlobFiles : public Ed3kJoinBase {
    Q_OBJECT

public:
    static constexpr std::size_t kCacheMax = 64;
    static constexpr int kFetchTimeoutMs = 60 * 1000;

    ~Ed3kBlobFiles() override;

    void start() override;
    void stop() override;

    /// Shares @p file under its root and publishes it with its keywords (name @p name). Its
    /// root; nullopt: not shared. @p key: the key it is shared under; Anon while not hiding:
    /// kept, shared once hiding runs.
    std::optional<::ed3k::Root> publish(const QByteArray& file, const QString& name,
                                        ::ed3k::KeyKind key = ::ed3k::KeyKind::Node);
    /// No longer shared nor published again.
    void withdraw(const ::ed3k::Root& root);
    [[nodiscard]] bool isPublished(const ::ed3k::Root& root) const { return m_published.contains(root); }

    using Fetched = std::function<void(std::optional<QByteArray> file)>;
    /// Fetches the file @p root (@p size) into memory; @p done on this thread with it, empty
    /// when it is no such file (magic), nullopt after @p timeoutMs or when it can't be
    /// fetched. At once when kept.
    void fetch(const ::ed3k::Root& root, std::uint64_t size, Fetched done, int timeoutMs = kFetchTimeoutMs);
    /// A file fetched before (or published here).
    [[nodiscard]] std::optional<QByteArray> cached(const ::ed3k::Root& root) const;

protected:
    /// @p tag names it in log lines; @p owner its fetches. The derived constructor calls
    /// start() when the node runs.
    Ed3kBlobFiles(Ed3kSession& session, const QString& configDir, const QString& tag, const QString& owner, QObject* parent);

    /// Starts with the magic of its kind.
    [[nodiscard]] virtual bool isKind(QByteArrayView file) const = 0;
    /// A file of this kind is at most this large.
    [[nodiscard]] virtual std::uint64_t sizeMax() const = 0;
    /// kbit/s to publish for @p file (Protocol.md §5.4), 0: none.
    [[nodiscard]] virtual std::uint32_t bitrateOf(const QByteArray& file) const;
    /// Each own file takes a short slot (name.md §6.4) when asked for.
    [[nodiscard]] virtual bool shortSlots() const { return false; }

    [[nodiscard]] std::vector<std::uint64_t> wantedBlocks(const Download& d) const override;
    void onFileBlock(const Download& d, const ::ed3k::event::Block& b) override;
    void onBlobFetched(const QString& owner, int member, const ::ed3k::Root& root, const QByteArray& data) override;
    [[nodiscard]] std::optional<FileRead> sharedRead(const Shared& s, std::uint64_t offset, std::uint32_t len) const override;
    [[nodiscard]] bool hasOwner(const QString& owner) const override;
    void saveOwner(const QString& owner) override;
    /// Fetches and own files follow the hiding switch (hops.md §1).
    [[nodiscard]] bool anonCapable() const override { return true; }
    /// Hiding started: the anonymous key's own files are shared again.
    void onHideChanged(bool hiding) override;

private:
    struct Pending {
        std::vector<Fetched> waiting;
        std::unique_ptr<QTimer> timeout;
    };
    struct Published {
        QByteArray file;
        QString name;
        ::ed3k::KeyKind key = ::ed3k::KeyKind::Node;
    };

    /// Gives @p file (nullopt: failed) to everyone waiting for @p root.
    void deliver(const ::ed3k::Root& root, std::optional<QByteArray> file);
    void keep(const ::ed3k::Root& root, const QByteArray& file);
    /// Shares and publishes one file on the engine.
    std::optional<::ed3k::Root> shareOne(const Published& p);

    QString m_owner;
    std::map<::ed3k::Root, Published> m_published;
    std::map<::ed3k::Root, Pending> m_pending;
    std::deque<std::pair<::ed3k::Root, QByteArray>> m_cache;
    int m_nextMember = 0;
};

} // namespace eMule::ed3k
