#pragma once

/// @file Ed3kFolderLinks.h
/// @brief The SET records of folder links (hoster.md §4, §4.2): a folder or list link the Link
/// Grabber expanded leads to the manifest of its files, so whoever has the link finds them all.
///
/// noteExpanded() keeps what a folder link stands for. Once every link of it is gone or was
/// confirmed for its whole file (as for its SAME record) and those files are held, the canonical
/// folder manifest is shared and the record published. Links held back (publishLinks off):
/// nothing. The folder is expanded again every 7 days: other links than before end the record.
/// Kept in Config/ed3k/hoster/folders.json. Daemon thread only.

#include "Ed3kHosterJoin.h"
#include "Ed3kJoinBase.h"
#include "Ed3kResolver.h"

#include <QHash>
#include <QList>
#include <QPointer>
#include <QByteArray>
#include <QSet>
#include <QString>
#include <QTimer>

#include <functional>
#include <optional>
#include <vector>

namespace eMule::ed3k {

class Ed3kFolderLinks : public Ed3kJoinBase {
    Q_OBJECT

public:
    /// What the hoster downloads know of their links (Ed3kHosterJoin::linkFiles).
    using Files = std::function<QHash<QString, Ed3kHosterJoin::LinkFile>()>;

    static constexpr int kMaxFolders = 256;   ///< packmule keeps as many expansions

    Ed3kFolderLinks(Ed3kSession& session, const QString& configDir, QObject* parent = nullptr);
    ~Ed3kFolderLinks() override;

    void start() override;
    void stop() override;

    void setFiles(Files files) { m_files = std::move(files); }
    void setResolver(Ed3kResolver* resolver);
    /// @p publish: links are not held back (§4.1), off ends every record; @p ask: hoster
    /// downloads are on, the resolver may be asked (§3).
    void setConfig(bool publish, bool ask);
    /// Reads the saved folders on a worker; those noted meanwhile win.
    void loadAsync();
    /// Writes them now (shutdown).
    void save();

    /// The resolver expanded @p url to @p links. Ignored: a link that stands for itself, media
    /// with qualities to choose, or a link that may carry a login.
    void noteExpanded(const QString& url, const QList<ResolverLink>& links);
    /// A link check's result: gone links do not count for their folder.
    void onLinkChecked(const QString& url, Ed3kHosterJoin::LinkStatus status);
    /// Something a folder may wait for changed (a download completed): looked at soon.
    void touch();

    /// Whether @p task is a repeated expansion of this class: the user is never asked for it.
    [[nodiscard]] bool ownsTask(Ed3kResolver::TaskId task) const { return m_task && *m_task == task; }

    /// The manifest root published for @p url now; none: no record out.
    [[nodiscard]] std::optional<ffi::Root> published(const QString& url) const;
    [[nodiscard]] int folders() const { return int(m_folders.size()); }
    void setTimesForTests(qint64 expandEveryMs, qint64 retryMs);

protected:
    [[nodiscard]] std::vector<std::uint64_t> wantedBlocks(const Download&) const override { return {}; }
    void onFileBlock(const Download&, const ffi::event::Block&) override {}
    void onBlobFetched(const QString&, int, const ffi::Root&, const QByteArray&) override {}
    [[nodiscard]] std::optional<FileRead> sharedRead(const Shared&, std::uint64_t, std::uint32_t) const override
    {
        return std::nullopt;   // manifests only, served from memory
    }
    void onOtherEvent(const ffi::Event&) override {}
    [[nodiscard]] bool hasOwner(const QString&) const override { return false; }
    void saveOwner(const QString&) override {}
    [[nodiscard]] LogCategory logCategory() const override;

private:
    struct FolderLink {
        QString url;
        QString name;        ///< as the hoster names the file; empty: not told
        QString dir;         ///< its subfolder, '/' between levels; empty: none or not told
        bool dead = false;   ///< the hoster said it is gone
    };
    struct Folder {
        QString url;
        QString name;
        std::vector<FolderLink> links;
        qint64 expandedAt = 0;   ///< ms since the epoch
        bool wasOut = false;     ///< its record was published for these links
        qint64 retryAt = 0;      ///< no expansion before (not saved)
        bool ready = false;      ///< every file held at the last look (not saved)
        std::optional<ffi::Root> out;   ///< the manifest published now (not saved)
        QByteArray outOf;        ///< what was published then (not saved)
        qint64 outAt = 0;        ///< told to the node (not saved)
        QString failed;          ///< the last error logged (not saved)
    };

    [[nodiscard]] Folder* find(const QString& url);
    void update();
    void update(Folder& f, const QHash<QString, Ed3kHosterJoin::LinkFile>& files);
    void publish(Folder& f, const std::vector<ffi::FolderMember>& members, const std::vector<std::string>& urls);
    void withdraw(Folder& f);
    /// Its record ends and the folder is forgotten.
    void drop(QString url);
    void withdrawAll();
    /// Expands the next folder that is due again; one at a time.
    void expandDue();
    void onTaskEvent(Ed3kResolver::TaskId task, const ResolverEvent& ev);
    void fail(Folder& f, const QString& why);
    [[nodiscard]] bool isDue(const Folder& f, qint64 now) const { return now - f.expandedAt >= m_expandEveryMs; }
    void changed();
    void adopt(std::vector<Folder> saved);
    [[nodiscard]] static std::vector<Folder> readSaved(const QString& path);
    [[nodiscard]] QString file() const;

    QString m_configDir;
    QPointer<Ed3kResolver> m_resolver;
    Files m_files;
    bool m_publish = false;
    bool m_ask = false;
    bool m_loaded = false;    ///< the saved ones are in: nothing is written before
    bool m_loading = false;
    bool m_dirty = false;
    std::vector<Folder> m_folders;
    std::optional<Ed3kResolver::TaskId> m_task;   ///< the expansion that runs
    QString m_taskUrl;
    qint64 m_expandEveryMs;
    qint64 m_retryMs;
    QTimer m_tick;
    QTimer m_soon;
    QTimer m_save;
};

} // namespace eMule::ed3k
