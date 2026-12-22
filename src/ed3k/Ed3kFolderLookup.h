#pragma once

/// @file Ed3kFolderLookup.h
/// @brief The SET records others published of a folder link (hoster.md §4 "Searcher, SET"): the
/// files behind a folder or list link, with their roots.
///
/// While the Link Grabber expands a link, its record is searched and the folder manifest it names
/// is fetched. The hoster's own list wins: only its links get the roots found (knownFile(), asked
/// by Ed3kHosterJoin when no SAME record is found). When the hoster cannot give a list (folder
/// gone, no plugin, a puzzle or login not passed), listFor() hands out the manifest's files.
/// Each root stays a claim until a block from the link passes under it. A false one, or a manifest
/// not in canonical form: the record's publishers are ignored (aliasBan), nothing of it is used.
/// A manifest that only differs from the own list blames nobody.
/// What was found is kept 30 days in Config/ed3k/hoster/folders_found.json. Daemon thread only.
///
/// Publishing is Ed3kFolderLinks.

#include "Ed3kHosterJoin.h"
#include "Ed3kJoinBase.h"
#include "Ed3kResolver.h"

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <functional>
#include <map>
#include <optional>
#include <vector>

namespace eMule::ed3k {

class Ed3kFolderLookup : public Ed3kJoinBase {
    Q_OBJECT

public:
    using Done = std::function<void(const QList<ResolverLink>& links)>;

    static constexpr int kMaxJobs = 64;       ///< folder links looked up or waiting for it
    static constexpr int kMaxRunning = 4;     ///< searches at once
    static constexpr int kMaxKnown = 20000;   ///< links kept with their roots

    Ed3kFolderLookup(Ed3kSession& session, const QString& configDir, QObject* parent = nullptr);
    ~Ed3kFolderLookup() override;

    void start() override;
    void stop() override;

    /// Hoster downloads are on: links are looked up.
    void setEnabled(bool on) { m_enabled = on; }
    /// Reads what was found before on a worker; found meanwhile wins.
    void loadAsync();
    /// Writes it now (shutdown).
    void save();

    /// The resolver expands @p url now: looked up too, unless it turns out to be a file soon.
    void crawling(const QString& url);
    /// It stands for @p links: they get the roots found. A link that stands for itself: dropped.
    void expanded(const QString& url, const QList<ResolverLink>& links);
    /// The resolver cannot tell: @p done once with the files published for @p url (none: empty).
    /// false: not looked up (off, no contacts, too many), @p done is not called.
    bool listFor(const QString& url, Done done);

    /// The file a record names for the link @p url.
    [[nodiscard]] std::optional<Ed3kHosterJoin::KnownFile> knownFile(const QString& url) const;
    /// The other links of its file, for one known from listFor() alone.
    [[nodiscard]] QStringList otherLinks(const QString& url) const;
    /// Bytes from @p url failed under its root: the claim is false.
    void claimFalse(const QString& url);

    [[nodiscard]] int jobs() const { return int(m_jobs.size()); }
    [[nodiscard]] int known() const { return int(m_known.size()); }
    void setTimesForTests(int delayMs, int searchMs, int fetchMs);
    /// A manifest found otherwise (tests), as if a record of @p publishers had named it for @p url.
    void manifestForTests(const QString& url, const QByteArray& file, const std::vector<ffi::Key32>& publishers);

signals:
    /// A file is known now for each of @p urls.
    void filesKnown(const QStringList& urls);

protected:
    [[nodiscard]] std::vector<std::uint64_t> wantedBlocks(const Download&) const override { return {}; }
    void onFileBlock(const Download&, const ffi::event::Block&) override {}
    void onBlobFetched(const QString& owner, int member, const ffi::Root& root, const QByteArray& data) override;
    [[nodiscard]] std::optional<FileRead> sharedRead(const Shared&, std::uint64_t, std::uint32_t) const override
    {
        return std::nullopt;   // nothing shared
    }
    void onOtherEvent(const ffi::Event& event) override;
    [[nodiscard]] bool hasOwner(const QString&) const override { return false; }
    void saveOwner(const QString&) override {}
    [[nodiscard]] LogCategory logCategory() const override;

private:
    /// A record found and, once fetched, its manifest's files.
    struct Candidate {
        ffi::Root manifest;
        std::uint64_t size = 0;
        QString name;
        std::vector<ffi::Key32> publishers;
        struct File {
            QString name;
            std::uint64_t size = 0;
            ffi::Root root;
            QStringList links;
        };
        std::vector<File> files;
        bool pending = false;   ///< being fetched
    };
    struct Job {
        QString url;
        qint64 startAt = 0;                    ///< searched then
        qint64 endAt = 0;                      ///< started: given up then
        bool started = false;
        bool finished = false;
        std::optional<std::uint32_t> search;
        std::vector<Candidate> candidates;     ///< most publisher sites first
        std::optional<QStringList> own;        ///< the resolver's list
        std::vector<Done> waiting;             ///< listFor()
    };
    /// A link's file, by the link's id.
    struct Known {
        ffi::Root manifest;
        Ed3kHosterJoin::KnownFile file;
        QStringList others;
        qint64 at = 0;                         ///< ms since the epoch
    };

    [[nodiscard]] bool wanted(const QString& url) const;
    /// The job of @p url, made if there is room; 0: none.
    quint32 jobFor(const QString& url);
    [[nodiscard]] quint32 jobOf(const QString& url) const;
    void startNow(quint32 id);
    void onTick();
    void onAliasFound(const ffi::event::AliasFound& found);
    void takeManifest(Candidate& c, const QByteArray& data);
    void finish(quint32 id);
    /// Hands a finished job's files on once somebody asked; the job ends.
    void resolve(quint32 id);
    void drop(quint32 id);
    void remember(const Candidate& c, const Candidate::File& f, const QString& url, bool ownLink);
    void blame(const std::vector<ffi::Key32>& publishers);
    void changed();
    void adopt(QHash<QByteArray, Known> saved);
    /// Forgets what publishers banned before (an earlier run, before the read came back) alone named.
    void dropBanned();
    [[nodiscard]] static QByteArray idOf(const QString& url);
    [[nodiscard]] static QHash<QByteArray, Known> readSaved(const QString& path);
    [[nodiscard]] QString file() const;

    QString m_configDir;
    bool m_enabled = false;
    bool m_loaded = false;
    bool m_loading = false;
    bool m_dirty = false;
    quint32 m_nextJob = 1;
    std::map<quint32, Job> m_jobs;
    std::map<std::uint32_t, quint32> m_searches;   ///< alias search -> job
    QHash<QByteArray, Known> m_known;
    int m_delayMs;
    int m_searchMs;
    int m_fetchMs;
    QTimer m_tick;
    QTimer m_save;
};

} // namespace eMule::ed3k
