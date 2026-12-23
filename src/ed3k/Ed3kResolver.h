#pragma once

/// @file Ed3kResolver.h
/// @brief What resolves links at file hosters (hoster.md §3): check, open, expand. One
/// interface, so that the way it is built can change (emuleqt-implementation §12.4); the
/// JDownloader sidecar (Ed3kJdResolver) is the one there is.
///
/// Every call returns a task id at once; what it found comes as taskEvent() with that id, last
/// a final one (isFinal()). Account data passed in never comes back out and is never logged.

#include <QByteArray>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <optional>

namespace eMule::ed3k {

/// A login for one hoster, or for a multi-hoster that downloads another hoster's links (via).
/// Printed as "[redacted]".
struct ResolverAccount {
    QString user;
    QString password;
    QString via{};     ///< open only: the multi-hoster's domain; its plugin downloads the link with this login
    QByteArray state{};  ///< the plugin's session (JSON object) an Account event gave; empty: none
    bool askLogin = false;  ///< accountCheck only: a browser login the plugin needs goes to the user (Login event)
    bool premium = false;   ///< check only: the last account check said premium (what the plugin then resumes)
};

/// One hoster a multi-hoster account downloads (accountCheck of a multi-hoster).
struct DebridHost {
    QString domain;             ///< the resolver's plugin host, e.g. "rapidgator.net"
    QStringList domains;        ///< all its domains, lower case
    QString status;             ///< "working", else why not (JD's MultihosterHostStatus, lower case)
    qint64 linksLeft = -1;      ///< links left today; -1 = unlimited / unknown
    qint64 linksMax = -1;
    qint64 trafficLeft = -1;    ///< bytes; -1 = unlimited / unknown
    qint64 trafficMax = -1;
    int factor = 100;           ///< traffic charged per byte, percent
    int maxDownloads = -1;      ///< downloads at once; -1 = unlimited
    qint64 unavailableS = 0;    ///< the multi-hoster blocked it for this long
    bool operator==(const DebridHost&) const = default;
};

/// A plugin that takes a premium account (accountHosts), as JD's Add account dialog lists it.
struct AccountHost {
    QString host;    ///< lower case domain
    QString name;    ///< the plugin's name when not its host
    bool multi = false;    ///< a multi-hoster (debrid service)
    bool solver = false;   ///< a captcha solver service
    QStringList subs{};    ///< other names of its sites (aliases, subdomains): a server country behind a CDN
    bool operator==(const AccountHost&) const = default;
};

/// A captcha solver service login (2captcha.com, anti-captcha.com, ...). Key-only services
/// take the key as password. Printed as "[redacted]".
struct SolverAccount {
    QString host;
    QString user;
    QString password;
    bool operator==(const SolverAccount&) const = default;
};

/// What setSolverAccounts() found for one account.
struct SolverAccountState {
    QString host;       ///< the solver's main domain; as given when no plugin took it
    bool valid = false;
    double balance = 0;
    QString currency;   ///< ISO 4217; empty: unknown
    QString code;       ///< not valid: "noPlugin", "login", "io", "failed"
    QString text;
    qint64 at = 0;      ///< unix seconds of the answer
};

/// One quality of a media link (JD variant: a YouTube video's 1080p MP4, its audio, ...).
struct ResolverVariant {
    QString url;    ///< http(s) link the resolver downloads as this variant
    QString name;   ///< JD's label ("1080p MP4 ...")
    QString file;   ///< file name of this variant; empty: unknown
    int height = 0; ///< video lines; 0: no video
};

/// The default quality: best video of HD height (at most 1080 lines), else the smallest above;
/// no video in the list: @p fallback (the resolver's pick).
[[nodiscard]] inline int hdVariant(const QList<ResolverVariant>& variants, int fallback)
{
    constexpr int kHd = 1080;
    int best = -1;
    int above = -1;
    for (int i = 0; i < variants.size(); ++i) {
        const int h = variants[i].height;
        if (h <= 0)
            continue;
        // first of a height wins: the resolver lists the better codec first
        if (h <= kHd && (best < 0 || h > variants[best].height))
            best = i;
        else if (h > kHd && (above < 0 || h < variants[above].height))
            above = i;
    }
    if (best >= 0)
        return best;
    if (above >= 0)
        return above;
    return fallback >= 0 && fallback < variants.size() ? fallback : (variants.isEmpty() ? -1 : 0);
}

/// One link an expand found.
struct ResolverLink {
    QString url;
    QString name;
    QString host;
    std::uint64_t size = 0;   ///< 0 = unknown
    QString package{};      ///< a container's package name; empty: none
    QStringList passwords{};  ///< a container's archive passwords
    /// media qualities (url is the one of variants[variant]); empty: none to choose
    QList<ResolverVariant> variants{};
    int variant = -1;
    /// expand: the subfolder of the folder link it is in, one entry per level, as the hoster names
    /// them; empty: in the folder itself, or not told. Not checked: never a path here
    QStringList dir{};
};

struct ResolverEvent {
    enum class Kind {
        Matched,      ///< match: host (empty: no plugin takes the link); a hoster's sites; generic
        Sites,        ///< sites: host (empty: no hoster plugin), sites
        Found,        ///< check: name, size, hash
        Folder,       ///< check: the link names count links; ask expand
        Links,        ///< expand, openContainer: links
        Progress,     ///< open: bytes on disk from the front of path; total if known
        Wait,         ///< a timer or a quota: seconds; open goes on by itself while reason is "timer"
        Puzzle,       ///< a puzzle: puzzle id, image (or page: a captcha page), host, explain, timeoutS
        PuzzleEnd,    ///< puzzle id needs no answer any more (answered, timed out, a solver was faster)
        Done,         ///< open: the whole file is at path (size, name, hash)
        Gone,         ///< the hoster says the file was removed
        NeedsUser,    ///< text: "puzzle" or "login"
        Failed,       ///< code: "io", "defect", "failed", "noPlugin", "folder", "unavailable", "ffmpeg"
                      ///< (HLS/DASH and no ffmpeg came, text: why), "private"
                      ///< (a request to a non-public address refused, text: the host); openContainer
                      ///< also "captcha" (accountCheck: the login's captcha stayed unsolved, text: "skipped",
                      ///< "wrong" or empty: no one could solve it), "limit" (the DLC service refuses for a while), "invalid", "password",
                      ///< "bad" (a resolver without containers); text
        Cancelled,
        Account,      ///< accountCheck: valid, premium, expires, trafficLeft, maxDownloads; multi, hosts, state
        Status,       ///< accountCheck: "puzzle" while the login's captcha is solved; open: what the plugin does, text: "link", "hoster", "hosterAccount", "puzzle", "ffmpeg"
                      ///< (waits for the daemon's ffmpeg), "connect", "transfer"
        Solvers,      ///< setSolverAccounts: solvers
        Solved,       ///< solveTest: text, host (the solver), name (the expected text, if known)
        AccountHosts, ///< accountHosts: accountHosts
        Icon,         ///< favicon: host, image (PNG); Failed "none" when the site has none
        Login,        ///< accountCheck: a browser login (OAuth device flow) waits; text: its URL, host, timeoutS
        Code,         ///< accountCheck, open: a login's confirmation code (2FA, mail) waits; host, user (the login),
                      ///< text: the site's words, name: title, timeoutS, count: the login's ask number
    };
    Kind kind = Kind::Failed;
    QString host;
    QString user;                 ///< code: the login's user
    QString name;
    QString path;
    QString code;
    QString text;
    QString hashType;    ///< "md5", "sha1", ... of hash: checked, not verified (alias.md §5 rule 5)
    QString hash;
    std::uint64_t size = 0;
    std::uint64_t bytes = 0;
    std::uint64_t total = 0;
    /// open with have > 0: where the new bytes start (have: resumed, 0: from the start);
    /// sent once, with a progress or the done
    std::optional<std::uint64_t> from;
    /// check, accountCheck: whether the hoster resumes at an offset with this login, as its plugin says;
    /// open's progress: as the transfer showed. nullopt: unknown
    std::optional<bool> resumable;
    /// open's progress: not written in file order (HLS/DASH muxed by ffmpeg), the bytes come with the done
    bool muxed = false;
    std::uint64_t seconds = 0;
    std::uint64_t puzzle = 0;
    QString page;                 ///< puzzle: no image; https page where a browser shows the response to paste
    int count = 0;
    int timeoutS = 0;
    QByteArray image;
    QList<ResolverLink> links;
    QStringList sites;            ///< a hoster's domains, lower case: its host, then its aliases
    /// match: only the generic http plugin takes the link (setGenericHttp): "file" (the path
    /// names a file), "any"; empty: a site plugin, or none
    QString generic;
    bool valid = false;
    bool premium = false;
    qint64 expires = 0;           ///< unix seconds; 0 = unknown
    qint64 trafficLeft = -1;      ///< bytes; -1 = unlimited or unknown
    qint64 trafficMax = -1;       ///< accountCheck: the account's traffic in all; -1 = unknown
    bool unlimited = false;       ///< accountCheck: JD says unlimited traffic
    bool noRefill = false;        ///< accountCheck: bought traffic, never refilled by itself
    /// accountCheck, login worked but not usable: "free" (the plugin can't use free logins), "expired";
    /// "login": no session, only a browser login the user starts (Check) helps
    QString unusable{};
    int maxDownloads = 0;         ///< accountCheck: JD's downloads at once; -1 = unlimited, 0 = unknown
    double balance = -1;          ///< accountCheck of a solver service: its credit; -1 = none given
    QString currency{};           ///< of balance, ISO 4217; empty: unknown
    QList<SolverAccountState> solvers{};
    bool multi = false;           ///< accountCheck: a multi-hoster account; hosts what it downloads
    QList<DebridHost> hosts{};
    QByteArray state{};           ///< accountCheck: the plugin's session (JSON object), for ResolverAccount::state
    QList<AccountHost> accountHosts{};

    /// The last event of a task.
    [[nodiscard]] bool isFinal() const
    {
        return kind != Kind::Progress && kind != Kind::Wait && kind != Kind::Puzzle && kind != Kind::PuzzleEnd && kind != Kind::Status
               && kind != Kind::Login && kind != Kind::Code;
    }
};

class Ed3kResolver : public QObject {
    Q_OBJECT

public:
    using TaskId = std::uint64_t;
    using QObject::QObject;
    ~Ed3kResolver() override = default;

    /// Whether tasks can run now (a runtime and the plugins are there).
    [[nodiscard]] virtual bool available() const = 0;
    /// Why not, for the GUI; empty when available.
    [[nodiscard]] virtual QString unavailableReason() const = 0;
    /// The plugin set, e.g. "JDownloader r53779, 3528 hosters"; empty before the first start.
    [[nodiscard]] virtual QString description() const = 0;
    /// The plugin engine's version, e.g. "r53779", known without a start; empty: none installed
    [[nodiscard]] virtual QString engineVersion() const { return {}; }
    /// A newer engine version fetched and waiting to be swapped in; empty: none
    [[nodiscard]] virtual QString pendingVersion() const { return {}; }
    /// A link waits for plugins that are not there: fetch them (none shipped). Default: nothing
    virtual void wantPlugins() {}
    /// What the last solverAccounts found per account; empty: none sent yet.
    [[nodiscard]] virtual QList<SolverAccountState> solverStates() const { return {}; }

    /// Which plugin takes @p url, without network access.
    virtual TaskId match(const QString& url) = 0;
    virtual TaskId check(const QString& url, const std::optional<ResolverAccount>& account) = 0;
    /// check, ahead of the plain ones that wait (the user added or retried the link).
    virtual TaskId checkFirst(const QString& url, const std::optional<ResolverAccount>& account) { return check(url, account); }
    virtual TaskId expand(const QString& url) = 0;
    /// expand, and every hoster link on the page @p url names (JD's deep crawl).
    virtual TaskId expandDeep(const QString& url) { return expand(url); }
    /// Whether expandDeep() crawls pages (a resolver that knows it).
    [[nodiscard]] virtual bool canDeepCrawl() const { return false; }
    /// Whether open() takes a multi-hoster login (ResolverAccount::via).
    [[nodiscard]] virtual bool canDebrid() const { return false; }
    /// The links of a container file (DLC, RSDF, CCF) at @p path, as written; DLC asks JD's
    /// key service (network). Links or Failed follows.
    virtual TaskId openContainer(const QString& path) = 0;
    /// The file into @p dir (empty, one per task). @p have: bytes already at the front of its
    /// part file, written by the caller; 0 = from the start.
    virtual TaskId open(const QString& url, const std::optional<ResolverAccount>& account, const QString& dir,
                        std::uint64_t have) = 0;
    virtual TaskId accountCheck(const QString& host, const ResolverAccount& account) = 0;
    /// The hoster plugin for a domain or one of its aliases, and all its domains. No network.
    virtual TaskId sites(const QString& host) = 0;
    /// Replaces the captcha solver accounts; each is checked, valid ones solve puzzles before
    /// the user is asked. Solvers follows. Empty: none.
    virtual TaskId setSolverAccounts(const QList<SolverAccount>& accounts) = 0;
    /// One test puzzle of @p type ("IMAGE", "RECAPTCHA_V2", ...; JD's CAPTCHA_TYPE) through the
    /// solver of domain @p solver (empty: any). IMAGE uses a built-in image unless @p image.
    /// Solved or Failed ("noSolver", "unsolved") follows. Costs the solver's price.
    virtual TaskId solveTest(const QString& solver, const QString& type, const QByteArray& image = {}) = 0;
    /// Every plugin that takes a premium account. AccountHosts follows. Default: none (0)
    virtual TaskId accountHosts() { return 0; }
    /// The favicon of @p host (network). Icon or Failed follows. Default: none (0)
    virtual TaskId favicon(const QString& host)
    {
        (void)host;
        return 0;
    }
    /// The user's text for a puzzle; empty = skip it.
    virtual void answerPuzzle(std::uint64_t puzzle, const QString& text) = 0;
    /// The user's confirmation code for an accountCheck's Code event; empty = cancel. Default: nothing
    virtual void answerCode(TaskId task, const QString& code)
    {
        (void)task;
        (void)code;
    }
    virtual void cancel(TaskId task) = 0;
    /// A running open waits (connection kept) once the first @p to bytes of the file are in; 0: no
    /// limit. A byte or so over is normal. Default: nothing
    virtual void setLimit(TaskId task, std::uint64_t to)
    {
        (void)task;
        (void)to;
    }
    /// Download speed of all opens together, bytes/s; 0: no limit. Default: nothing
    virtual void setDownloadRate(std::uint64_t bytesPerSec) { (void)bytesPerSec; }
    /// Image puzzles are asked (true) or skipped.
    virtual void setAskPuzzles(bool on) = 0;
    /// Proxy for every request ("http://h:p", "socks5://user:pass@h:p"); empty = direct.
    virtual void setProxy(const QString& url) = 0;
    /// A public http(s) link no site plugin takes is downloaded as a plain file (#202). Default: nothing
    virtual void setGenericHttp(bool on) { (void)on; }

signals:
    void taskEvent(eMule::ed3k::Ed3kResolver::TaskId task, const eMule::ed3k::ResolverEvent& ev);
    /// available() or description() changed.
    void stateChanged();
};

} // namespace eMule::ed3k
