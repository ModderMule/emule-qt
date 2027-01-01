#pragma once

/// @file Ed3kSearch.h
/// @brief ed3k keyword search (Protocol.md §10.3) for the search queue: SearchType::Ed3k
/// reaches it through MetaSearchService (the runner of the Meta searches), it asks the
/// engine (Engine::search with the size, extension and source filters) and turns the
/// KadFound files into SearchFile rows (ed3k rows: root, size, name, sources).
///
/// - A KadFound of another lookup is left alone (the joins' source searches).
/// - One answer per lookup; a search without one ends after kTimeoutMs.
/// - The rows and the end go to sinks: the daemon's SearchList by default, tests set their own.
/// - searchNotes(): the NOTE records of one root (§10.7), the Comments of an ed3k row; found
///   notes go to SearchList::addNotes under root[0..16), as eD2K Kad notes do.
/// - SearchType::Ed3kLive (live.md §1.2): the same search, only channel files (name ends in
///   `.ed3klive`, ≤ 64 KiB); each is fetched (setLiveFetch) and kept only with the magic, its
///   title, kbps, media/codecs and lang in the row; one not fetched in kLiveFetchMs shows what
///   its name says.

#include "Ed3kFfi.h"
#include "Ed3kLiveFiles.h"

#include "search/MetaSearchRunner.h"

#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>

#include "search/SearchFile.h"

namespace eMule::ed3k {

class Ed3kSession;

class Ed3kSearch : public QObject, public MetaSearchRunner {
    Q_OBJECT

public:
    static constexpr int kTimeoutMs = 90 * 1000;
    /// a channel file of an Ed3kLive search fetched within this, else shown from its name
    static constexpr int kLiveFetchMs = 20 * 1000;

    using ResultSink = std::function<void(uint32 searchID, std::unique_ptr<SearchFile> file)>;
    using FinishSink = std::function<void(uint32 searchID, const QString& error)>;

    explicit Ed3kSearch(Ed3kSession& session, QObject* parent = nullptr);
    ~Ed3kSearch() override;

    /// Where rows and ends go; unset: theApp.searchList and its queue.
    void setSinks(ResultSink results, FinishSink finished);
    /// Ed3kLive rows: fetches a channel file (Ed3kLiveFiles::fetch: empty = not one, nullopt =
    /// not fetched). Unset: rows from the name alone.
    using LiveFetch = std::function<void(const ::ed3k::Root& root, std::uint64_t size, Ed3kLiveFiles::Fetched done)>;
    void setLiveFetch(LiveFetch fetch) { m_liveFetch = std::move(fetch); }

    /// Filter lists (filter-list.md §3, Ed3kFilters::judge): Mark shows the row as spam, Hide
    /// keeps it hidden (only when the user set the list to hide; the GUI shows it on request).
    /// Unset: every row as found. Rows of a declined root or MD4 are hidden either way.
    /// was: Hide dropped the row (batch 12); §3 wants what was hidden shown on request
    enum class Judged { None, Mark, Hide };
    /// What a row shows: the kind, and the verdict with who said it (SearchFile::Ed3kJudged).
    struct Verdict {
        Judged judged = Judged::None;
        SearchFile::Ed3kJudged shown;
    };
    using Judge = std::function<Verdict(const ::ed3k::FoundFile& found)>;
    void setJudge(Judge judge) { m_judge = std::move(judge); }
    /// A listed root or MD4 (Ed3kSession::declined) hides the row (by decline.txt), else m_judge.
    [[nodiscard]] Verdict judge(const ::ed3k::FoundFile& found) const;
    /// Judges every ed3k row of the search lists again (a verdict, a mode or a set author
    /// changed); changed rows are stamped for the GUI. The rows changed.
    int rejudge();
    /// The judgement of @p found put on @p file; true when it changed.
    static bool applyVerdict(SearchFile& file, const Verdict& v);
    /// A search still waits for its answer (tests).
    [[nodiscard]] bool isRunning(uint32 searchID) const;

    /// Searches the notes of @p root (32 B); the rows of that root show the lookup as
    /// running until the answer or kTimeoutMs. False: no node, or one runs for it already.
    bool searchNotes(const QByteArray& root);
    /// Where found notes go: (root, publisher node ID, rating 0..5, text, nick). Unset:
    /// theApp.searchList->addNotes, shown as noteAuthor().
    using NoteSink = std::function<void(const QByteArray& root, const QByteArray& publisher, std::uint32_t rating, const QString& text,
                                        const QString& nick)>;
    /// How a note's publisher is shown: its nick with the start of its node ID (a nick is a
    /// claim, §10.7); empty without a nick.
    [[nodiscard]] static QString noteAuthor(const QString& nick, const QByteArray& publisher);
    void setNoteSink(NoteSink sink) { m_notes = std::move(sink); }
    /// A note found by searchNotes, kept per root for the Details of a download.
    struct FoundNote {
        QByteArray publisher;
        std::uint32_t rating = 0;
        QString text;
        QString nick;
    };
    /// Notes found for @p root this run (the last kNotesKept roots), by publisher.
    [[nodiscard]] std::vector<FoundNote> notesOf(const QByteArray& root) const;
    /// A notes lookup of @p root runs.
    [[nodiscard]] bool notesRunning(const QByteArray& root) const { return m_noteTimeouts.contains(root); }
    static constexpr std::size_t kNotesKept = 256;

    /// The names and media tags others publish for @p root (32 B), for the File Names and
    /// Metadata tabs of a download: a SOURCE search of the root (each source's name,
    /// Protocol.md §10.3) and keyword searches for the longest words of @p name, @p size
    /// only, kept where the root matches (names with media tags). No media tags when all
    /// answered: words of the other names found are asked too, kNameRetryRound per round,
    /// kNameRetryWords in all. False: no node, nothing started, or one runs for it.
    bool searchNames(const QByteArray& root, const QString& name, std::uint64_t size);
    /// One name found by searchNames, with the media tags its records carried.
    struct FoundName {
        QString name;
        int publishers = 0;
        std::uint32_t duration = 0;
        std::uint32_t bitrate = 0;
        QString artist, album, title, codec;
        QString audioLangs;   ///< "fr, pt-BR", cleaned (normalizedLanguages)
        QString subLangs;     ///< of the subtitle tracks, likewise
    };
    /// Names found for @p root this run (the last kNotesKept roots), most publishers first.
    [[nodiscard]] std::vector<FoundName> namesOf(const QByteArray& root) const;
    /// A names lookup of @p root runs.
    [[nodiscard]] bool namesRunning(const QByteArray& root) const { return m_nameTimeouts.contains(root); }
    static constexpr int kNameRetryWords = 6;
    static constexpr int kNameRetryRound = 2;
    /// The words searchNames asks for: the @p count longest distinct ones of @p name (3+ chars).
    [[nodiscard]] static QStringList nameWords(const QString& name, int count = 2);

    /// Sources of one root over the records of an answer (one record per publisher).
    struct Availability {
        std::uint32_t complete = 0;
        std::uint32_t partial = 0;
    };
    /// Per root (32 bytes): complete = the most of publishers holding it complete, any
    /// record's own count and the sites an index node counted; a record with sources and
    /// partial both 0 (older publishers) counts its publisher as complete.
    [[nodiscard]] static std::map<QByteArray, Availability> availabilityOf(const std::vector<::ed3k::FoundFile>& files);
    /// One found file as a search row (nullptr: no name or size); ed3k root and MD4 kept.
    /// Sources: @p avail when given, else the record's own (sources complete + partial).
    [[nodiscard]] static std::unique_ptr<SearchFile> toSearchFile(const ::ed3k::FoundFile& found, const Availability* avail = nullptr);
    /// The search's filters as the engine takes them.
    [[nodiscard]] static ::ed3k::Filter filterOf(const SearchParams& params);
    /// A found file that may be a channel file (Ed3kLive): name and size (§1.2).
    [[nodiscard]] static bool isChannelFile(const ::ed3k::FoundFile& found);
    /// A channel row: title (from @p info or the name), kbps as bitrate, media and
    /// codecs as the codec, lang as the audio language.
    static void applyChannel(SearchFile& file, const Ed3kLiveChannelInfo* info);

    // -- MetaSearchRunner --

    void startMetaSearch(uint32 searchID, SearchType type, const SearchParams& params,
                         const enodemeta::pb::SearchRequest& request,
                         std::vector<MetaSearchCandidate> candidates) override;
    /// No pages: ends at once.
    void continueMetaSearch(uint32 searchID) override;
    void cancelMetaSearch(uint32 searchID) override;
    /// Beside an eD2K / Kad search (SearchType::AllNetworks): ends unreported. None while hiding.
    void startBlendedSearch(uint32 searchID, SearchType type, const SearchParams& params,
                            const enodemeta::pb::SearchRequest& request,
                            std::vector<MetaSearchCandidate> candidates) override;
    void cancelBlendedSearches(uint32 searchID) override;

private:
    struct Run {
        std::uint64_t lookup = 0;
        std::unique_ptr<QTimer> timeout;
        bool live = false;       ///< Ed3kLive: channel files only
        int fetching = 0;        ///< channel files still fetched
        bool answered = false;   ///< the lookup's KadFound came
    };

    // was: void onEventPolled(const ::ed3k::Event& event, bool* handled);
    void onEventPolled(const ::ed3k::Event& event, ::ed3k::KeyKind key, bool* handled);
    /// m_lookups key: the anonymous node's lookup ids get bit 63 (both nodes count from 1).
    [[nodiscard]] static std::uint64_t lookupKey(std::uint64_t lookup, ::ed3k::KeyKind key);
    void finish(uint32 searchID, const QString& error);
    /// To the sink or the queue; a blended search's end to nobody.
    void report(uint32 searchID, const QString& error);
    /// Reported after the call returns (the queue is still sending the search).
    void finishLater(uint32 searchID, const QString& error);
    void addResult(uint32 searchID, std::unique_ptr<SearchFile> file);
    /// The KadFound of an Ed3kLive search: channel files fetched, rows when they are there.
    void onLiveFound(uint32 searchID, Run& run, const ::ed3k::event::KadFound& found);
    /// An Ed3kLive row's channel file arrived (or not).
    void onChannelFile(uint32 searchID, std::unique_ptr<SearchFile> row, const std::optional<QByteArray>& file);
    /// The notes lookup of @p root ended (answer or timeout): rows no longer show it running.
    void endNotes(const QByteArray& root);
    /// A KadFound of a names lookup: records of @p root kept per name.
    void onNamesFound(const QByteArray& root, const ::ed3k::event::KadFound& found);
    void endNames(const QByteArray& root);
    /// Keyword lookups of @p words for the names run of @p root; how many started.
    int startNameWords(const QByteArray& root, const QStringList& words);
    /// No media tags found for @p root yet: asks words of the names found. False: none left.
    bool retryNames(const QByteArray& root);

    Ed3kSession& m_session;
    std::map<uint32, Run> m_runs;
    std::set<uint32> m_blended;   ///< searches whose end is not reported (startBlendedSearch)
    std::map<std::uint64_t, uint32> m_lookups;   ///< by lookupKey()
    std::map<std::uint64_t, QByteArray> m_noteLookups;   ///< notes lookups by lookupKey(): the root
    std::map<QByteArray, std::unique_ptr<QTimer>> m_noteTimeouts;   ///< by root
    NoteSink m_notes;
    /// notesOf: root → publisher → note; m_notesOrder: roots, oldest first
    std::map<QByteArray, std::map<QByteArray, FoundNote>> m_found;
    std::deque<QByteArray> m_notesOrder;
    struct NameRecords {
        FoundName shown;
        std::set<QByteArray> publishers;
    };
    /// The kept records of @p name for @p root, made (and the oldest root dropped) if new.
    NameRecords& nameRecords(const QByteArray& root, const QString& name);
    std::map<std::uint64_t, QByteArray> m_nameLookups;   ///< names lookups by lookupKey(): the root
    std::map<QByteArray, std::unique_ptr<QTimer>> m_nameTimeouts;   ///< by root
    struct NameRun {
        std::uint64_t size = 0;
        QSet<QString> asked;   ///< keywords asked so far
        int retried = 0;       ///< of them from other names
    };
    std::map<QByteArray, NameRun> m_nameRuns;   ///< by root, while a names lookup runs
    /// namesOf: root → name → records; m_namesOrder: roots, oldest first
    std::map<QByteArray, std::map<QString, NameRecords>> m_names;
    std::deque<QByteArray> m_namesOrder;
    ResultSink m_results;
    FinishSink m_finished;
    Judge m_judge;
    LiveFetch m_liveFetch;
};

} // namespace eMule::ed3k
