#include "Ed3kHosterJoin.h"
#include "Ed3kCold.h"
#include "Ed3kProxyLinkFilter.h"
#include "Ed3kShared.h"

#include "Ed3kHide.h"
#include "Ed3kSession.h"
#include "Ed3kStore.h"
#include "decode/YencDecoder.h"
#include "enodemeta/MetaHash.h"
#include "files/PartFile.h"
#include "post/UsenetUnpacker.h"
#include "prefs/Preferences.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/Log.h"
#include "utils/DiskPool.h"
#include "utils/PathUtils.h"
#include "utils/FileRelocate.h"
#include "utils/HashReads.h"
#include "utils/SafeRemove.h"
#include "utils/ArgStr.h"
#include "utils/CounterRate.h"
#include "utils/HosterLinkPrivacy.h"
#include "utils/OtherFunctions.h"
#include "utils/ShutdownFlag.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDataStream>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QPointer>
#include <QRandomGenerator>
#include <QThreadPool>
#include <QUrl>

#include <algorithm>
#include <array>
#include <tuple>
#include <cstring>
#include <utility>

namespace eMule::ed3k {

namespace ev = ffi::event;

namespace {

/// the login worked: valid, or a free/expired account (its session is worth keeping)
bool loggedIn(bool valid, const QString& unusable)
{
    return valid || unusable == QLatin1StringView("free") || unusable == QLatin1StringView("expired");
}

/// bytes per linkData call; the core holds at most a sealed chunk per stream
constexpr std::uint32_t kFeedChunk = 1024 * 1024;
/// an item's writes queued past this: its feeds wait (the disk is behind)
constexpr std::uint64_t kWriteBacklog = 32 * 1024 * 1024;
constexpr int kBacklogWaitMs = 100;

QByteArray bytesOf(std::span<const std::byte> data)
{
    return QByteArray(reinterpret_cast<const char*>(data.data()), qsizetype(data.size()));
}
/// an ask that failed for a reason of the moment is tried again this often at most
constexpr int kMaxTries = 5;
constexpr int kTickMs = 1000;
/// speed window: JD flushes 80 % of its 500 KiB buffer at once, so 1 s deltas read 0/400/800 KiB/s
constexpr std::int64_t kSpeedWindowMs = 10 * 1000;
/// how often a retired item's file is looked for
constexpr qint64 kRetiredCheckMs = 60 * 1000;
/// a container file sent over IPC; DLCs are a few KiB
constexpr qsizetype kMaxContainerBytes = 4 * 1024 * 1024;
/// Click'n'Load posts read at once; any web page can post, so a few only
constexpr std::size_t kMaxCnlAsks = 4;
constexpr qsizetype kMaxCnlBytes = 1024 * 1024;
/// a read of the resolver's file that failed is tried again after this, at most this often
constexpr int kReadRetryMs = 200;
constexpr int kMaxReadFailures = 50;
/// a §4 lookup that has not ended by then: the link is used without a root
// was: constexpr qint64 kLookupMs = 45 * 1000; (Ed3kHosterJoin::kLookupMs)
/// unfinished downloads without a root are looked up again (m_relookMs), one start per step
constexpr qint64 kRelookStepMs = 15 * 1000;
constexpr std::size_t kMaxRelooks = 4;
/// a hoster wait longer than this lets a peer's link stand in
constexpr qint64 kLongWaitMs = 5 * 60 * 1000;
/// the core's link table full: tried again after this, the items spread over kLinkRoomSpreadS more
constexpr qint64 kLinkRoomMs = 60 * 1000;
constexpr quint32 kLinkRoomSpreadS = 180;
constexpr int kOwnTimeoutMs = 10 * 60 * 1000;            ///< a piece fetched with the own account
constexpr int kClaimCheckMs = 2 * 60 * 1000;             ///< a claimed file waits that long for one block of its link
constexpr std::uint64_t kOwnSlack = 768ULL << 10;        ///< JD's write buffer must reach the disk
/// resume only past this many bytes; below it, starting over costs less than the copy
constexpr std::uint64_t kMinResume = 1024 * 1024;
constexpr quint32 kHashFileMagic = 0x45514853;   // "EQHS": <part>.hash, a saved rootless hash state
constexpr qint64 kHashSampleMs = 5000;            // a hash state ahead of the bytes written: asked again then
/// rootless: how far the bytes on disk go is saved in steps of this (less is lost on a restart)
constexpr std::uint64_t kWholeKeepStep = 20ULL * 1024 * 1024;
/// tail fetch: only a read this near the end (an MP4's index); the in-order stream fetches
/// those bytes again (it alone is hashed), so the cost stays a few MiB of premium traffic
constexpr std::uint64_t kTailSpan = 64ULL * 1024 * 1024;
/// no tail fetch when the stream gets there in this many seconds at its speed
constexpr std::uint64_t kTailCatchUpS = 20;
/// checkLinks(): checks at once, how long a result and its core link stay, how long a
/// check or a wait for a slot may take, how many results are kept
constexpr qint64 kCheckTtlMs = 30 * 60 * 1000;
constexpr qint64 kProbeTimeoutMs = 60 * 1000;
constexpr qint64 kProbeQueueMs = 2 * 60 * 1000;
constexpr std::size_t kMaxChecks = 4096;
/// the same while the user looks at the accounts (checkStaleAccounts)
constexpr qint64 kShownAccountTtlMs = 3600 * 1000;
/// A start waiting for the traffic left (awaitTraffic) looks again after this
constexpr qint64 kTrafficRecheckMs = 1000;
/// a link the core took to open counts as a stream this long until it asks the resolver
constexpr qint64 kOpeningMs = 5000;
/// after a check that got no answer
constexpr qint64 kFailedAccountTtlMs = 30 * 60 * 1000;
/// what the last answer said counts this long while later checks fail
constexpr qint64 kKeepAccountMs = 24 * 3600 * 1000;
/// a multi-hoster that failed for a hoster is skipped for it this long (JD's MultiHosterManagement
/// default); one that does not take the hoster, or a login refused, longer
constexpr qint64 kDebridBlockMs = 10 * 60 * 1000;
constexpr qint64 kDebridLongBlockMs = 60 * 60 * 1000;
/// after a multi-hoster failed, the link is asked again this soon (another one, or the hoster)
constexpr int kDebridRetryS = 3;
/// a shared link's recheck that could not tell is tried again after this (or recheckHours)
constexpr qint64 kRecheckRetryMs = 6 * 3600 * 1000;
/// hoster.md §2: dead-link reports from downloaders in this many sites check a shared link at once
constexpr std::size_t kReportsUntilCheck = 3;
/// an ALIAS waiting for its root to be shared (hashing after completion or a start): tried
/// each tick for this long
constexpr qint64 kAliasWaitMs = 2 * 3600 * 1000;
/// ALIAS records of a root per scheme the core keeps (alias.md §3); links linkShare takes
constexpr int kMaxAliasLinks = 4;
/// a bought file not proven: an ALIAS record is looked for this often, this long (proxy.md §8 keep)
constexpr qint64 kProofEveryMs = 6 * 3600 * 1000;
constexpr qint64 kProofKeepMs = 7LL * 24 * 3600 * 1000;
constexpr int kMaxShareLinks = 8;
/// other links of a file proxies may fetch too (proxy.md §7.1)
constexpr int kMaxProxyMirrors = 4;
/// an unfinished item in Temp: <key>.hoster.part and its state <key>.hoster.part.met (JSON)
const QString kPartSuffix = QStringLiteral(".hoster.part");
const QString kMetSuffix = QStringLiteral(".hoster.part.met");
const QString kMetFormat = QStringLiteral("ed3k-hoster-met");
constexpr int kMetVersion = 1;
/// a link's file with no usable name
const QString kNoName = QStringLiteral("download");

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

/// a new item's file name; its part file and .met in Temp
QString newKey()
{
    return QStringLiteral("%1").arg(QRandomGenerator::system()->generate64(), 16, 16, QLatin1Char('0'));
}

/// The first @p len bytes of @p from into @p to (a new file); for the background.
bool copyPrefix(const QString& from, const QString& to, std::uint64_t len)
{
    QFile::remove(to);
    // the whole file: a clone where the file system has them (APFS, btrfs)
    if (QFileInfo(from).size() == qint64(len))
        return QFile::copy(from, to);
    QFile in(from);
    QFile out(to);
    if (!in.open(QIODevice::ReadOnly) || !out.open(QIODevice::WriteOnly))
        return false;
    std::uint64_t left = len;
    while (left > 0) {
        const QByteArray b = in.read(qint64(std::min<std::uint64_t>(left, 4 * 1024 * 1024)));
        if (b.isEmpty() || out.write(b) != b.size())
            return false;
        left -= std::uint64_t(b.size());
    }
    return true;
}

// was: rootFromHex here; now Ed3kJoinBase::rootFromHex

/// A package's folder: its name without a file extension (a package named after its first
/// file); release names with dots ("Movie.2024", "x264") stay whole.
QString packageFolder(const QString& package)
{
    const QFileInfo fi(package);
    if (fi.suffix().isEmpty() || getED2KFileTypeID(package) == ED2KFileType::Any
        || hasWordExtension(package))
        return package;
    const QString base = fi.completeBaseName().trimmed();
    return base.isEmpty() ? package : base;
}

} // namespace

struct Ed3kHosterJoin::Entry {
    Item item;
    std::optional<ffi::Root> root;
    std::uint64_t link = 0;              ///< the core's link; 0 = none yet
    std::set<std::uint64_t> have;        ///< verified block offsets (rooted), written
    std::set<std::uint64_t> writing;     ///< verified block offsets queued to write (rooted)
    std::uint64_t writeGen = 0;          ///< dropWrites() count: writes of an earlier one are void
    Ed3kResolver::TaskId task = 0;       ///< the resolver task of this item's link
    qint64 nextAskAt = 0;                ///< Queued/Waiting: ask again then
    std::uint64_t peerLink = 0;          ///< a peer's link asked or open for this item
    QList<SharedLink> shared;            ///< §4.1: links the node vouches for, own first
    QStringList sharedOut;               ///< what linkShare was given last
    QString key;                         ///< unfinished: <key>.hoster.part(.met) in Temp
    QString hashType;                    ///< the hoster's checksum of the link (check or open), if any
    QString hash;
    /// rootless: bytes [0, wholeAt) on disk, root not known yet (kept in the .met, a restart
    /// hashes them again and goes on there)
    std::uint64_t wholeAt = 0;
    /// what was bought through proxies (Ed3kProxyPlan), while the buyer does not run it
    QJsonObject proxy;
    qint64 proofUntil = 0;               ///< unverified: proof looked for until then (ms)
    qint64 proofAt = 0;                  ///< next try (not saved)
    QStringList heldFiles;               ///< unverified: what its archive held, kept out of sharing
    // the told checksum as a name of the file (hoster.md §4.1)
    QString hashName;                    ///< "md5:…" the complete file matched
    /// what a record says its link delivers: SAME of the link or its checksum, or a folder
    /// link's published list (setKnownFiles). Not saved
    Cold<KnownFile> claim;
    qint64 claimCheckUntil = 0;          ///< whole: one block of the link is fetched to compare, until then
    qint64 linkAloneUntil = 0;           ///< nobody had the block values: no claimed root until then
    qint64 relookAt = 0;                 ///< its record is looked for again then (relook)
    QString unpackedTo;                  ///< extract() of a done one: where it was extracted to

    struct OwnMirror {
        QString url;
        QString name;
        std::uint64_t size = 0;
        QString hashType;
        QString hash;
    };
    /// LinkVouched while hashing: applied once the checksum matched
    struct HeldVouch {
        std::uint64_t link = 0;
        ffi::Root root;
        bool aliasConfirmed = false;
    };
    /// What only a row still loading or moving needs (nothing of it is saved by itself).
    struct Transfer {
        std::set<std::uint64_t> peerTried;   ///< peers' links that failed for it
        CounterRate rate{kSpeedWindowMs};    ///< done over the window: JD writes 400 KiB lumps
        QByteArray metSum;                   ///< metSumOf() of the .met on disk or queued; empty: none known
        qint64 busyAt = 0;                   ///< the core said Busy then: no stream for it a while
        std::optional<HeldVouch> heldVouch;
        std::shared_ptr<std::atomic<int>> moveProgress;   ///< written by the copy thread
        QString landed;                      ///< readMet(): moved there already, only this .met was left
        std::shared_ptr<std::atomic<int>> resumeProgress;   ///< resuming: permille hashed, by the hash thread
        /// rootless: the core's hash over [0, keptAt) of keptUrl, taken at release (a move, a
        /// pause): the next run goes on from it without reading the file again
        QByteArray keptHash;
        std::uint64_t keptAt = 0;
        QString keptUrl;
        /// rootless: a hash state taken while downloading, saved (<part>.hash) once its bytes are
        /// hashSaveDelay old: a power loss may drop bytes written just now
        QByteArray candHash;
        std::uint64_t candAt = 0;
        /// block values of the whole file (LinkRootless, a download's Hashes): shareDone()
        ffi::Bytes blocks;
        qint64 candTakenMs = 0;
        qint64 nextSampleMs = 0;
        std::uint64_t savedAt = 0;           ///< offset of the state in <part>.hash, 0: none
        std::optional<std::uint64_t> focus;  ///< playFrom(): peers' blocks from here first
        QDeadlineTimer focusUntil;           ///< focus ends
        /// rootless: bytes [tailFrom, tailAt) a tail fetch wrote ahead of done (not saved)
        std::uint64_t tailFrom = 0;
        std::uint64_t tailAt = 0;
        Ed3kResolver::TaskId tailTask = 0;   ///< the tail fetch running
        bool tailFailed = false;             ///< the hoster cannot do one: not tried again this run
        /// own samples (not saved): does the own account resume the link; mirrors the own Check found
        std::optional<bool> ownResumable;
        QList<OwnMirror> ownMirrors;
        /// the own Checks of its links (proxy.md §7.1; not saved)
        QList<OwnMirror> linkChecks;
        std::vector<ffi::Key32> hashPublishers;
    };
    /// Missing for a finished row (onTick drops it): keep no reference into it over a return to
    /// the event loop
    Cold<Transfer> run;

    // small ones together: apart they cost their padding in thousands of rows
    quint32 proxyLosses = 0;   ///< proxy pieces thrown away: a write begun before does not count
    std::optional<std::uint32_t> search; ///< §4 lookup running
    int tries = 0;
    int folderDepth = 0;                 ///< folder links it came out of (replaceFolder), not saved
    quint32 partAsk = 0;                 ///< withPart(): an answer of an earlier one is void
    int proxyLogged = -1;   ///< the proxy phase logged last
    int extractNow = 0;                  ///< extract(): 1 asked by the user, 2 overwriting (saved)
    std::optional<ffi::Error> shareErr;  ///< linkShare's last refusal, logged once
    std::optional<bool> removeAfterMove; ///< remove() while moving: deleteFile, done once moved
    bool streamWait = false;             ///< Queued for a free stream (askOpen, queueBusy)
    bool checkFirst = false;             ///< added or retried by the user: its next check goes ahead (not saved)
    bool metDirty = false;               ///< the .met (finished: its row in items.json) is to be written
    bool inRows = false;                 ///< items.json has a row of it
    bool hashing = false;                ///< checkHash() runs
    bool settling = false;               ///< finish() waits for its queued writes
    bool moving = false;                 ///< moveTo() runs
    bool resumeAfterMove = false;
    bool partAsking = false;             ///< withPart() waits: no .met written, the writer would make a gone folder anew
    bool resuming = false;               ///< those bytes are hashed again, no open yet
    bool sizing = false;                 ///< startRootless asked its file's size, no open yet
    bool openAfterResume = false;        ///< askOpen came while resuming or sizing
    bool proxyAuto = false;              ///< the switch chose the proxies, not the user
    bool proxyAutoTried = false;         ///< none of use: the link itself (this run)
    bool hashOut = false;                ///< the core keeps its ALIAS record (not saved)
    bool hashTried = false;              ///< its record was looked for (this run)
    bool hashLookup = false;             ///< `search` is that one
    bool hashClaim = false;              ///< the root came from it: the whole file's hash judges it
    /// the root is only a record's word: ed3k delivered blocks, the link none so far (saved)
    bool claimed = false;
    bool claimIdle = false;             ///< its link ended without one block value known: next try without the root
    bool scanHold = false;               ///< its set looked incomplete while scanUnsure(): waits for the scan
};

namespace {
/// Rootless, read whole and not finished (its checksum checked, its last writes landing, moved).
bool wholeUnfinished(bool busy, bool rooted, const Ed3kHosterJoin::Item& it, bool anyBlocks)
{
    return busy && rooted && !anyBlocks && it.size > 0 && it.done == it.size && !it.viaProxy
           && it.state != Ed3kHosterJoin::State::Complete;
}

/// Where a whole rootless file of @p size goes on after a stop: short of its end, a link asked
/// for nothing more answers with an error. 0: from the start.
std::uint64_t wholeKept(std::uint64_t size)
{
    const std::uint64_t kept = size == 0 ? 0 : (size - 1) / Ed3kProxyPlan::kBlock * Ed3kProxyPlan::kBlock;
    return kept < kMinResume ? 0 : kept;
}
} // namespace

/// Ed3kProxyOwn of the join.
class Ed3kHosterJoin::OwnFetcher final : public Ed3kProxyOwn {
public:
    explicit OwnFetcher(Ed3kHosterJoin& join) : m_join(join) {}
    [[nodiscard]] bool can(quint32 id) const override { return m_join.ownCan(id); }
    bool fetch(quint32 id, std::uint32_t piece, std::uint64_t size) override { return m_join.ownFetch(id, piece, size); }
    void cancel(quint32 id) override { m_join.ownCancel(id); }

private:
    Ed3kHosterJoin& m_join;
};

Ed3kHosterJoin::Ed3kHosterJoin(Ed3kSession& session, const QString& configDir, QObject* parent)
    : Ed3kJoinBase(session, configDir, QStringLiteral("hoster"), parent)
{
    m_tick.setInterval(kTickMs);
    connect(&m_tick, &QTimer::timeout, this, &Ed3kHosterJoin::onTick);
    connect(&m_unpack, &Ed3kHosterUnpack::finished, this, &Ed3kHosterJoin::onUnpacked);
    connect(&m_unpack, &Ed3kHosterUnpack::progress, this, [this](const QString& first, int percent) {
        const QString arg = QString::number(percent);
        for (auto& [id, e] : m_items)
            if (e->item.reason == Reason::Unpacking && e->item.reasonArg != arg
                && Ed3kHosterUnpack::setKey(e->item.name) == Ed3kHosterUnpack::setKey(QFileInfo(first).fileName())
                && QFileInfo(e->item.file).absolutePath() == QFileInfo(first).absolutePath()) {
                e->item.reasonArg = arg;
                changed(*e);
            }
    });
    // the base's onOtherEvent cannot mark an event answered: a LinkResolve is taken here
    connect(&session, &Ed3kSession::eventPolled, this, [this](const ffi::Event& event, bool* handled) {
        if (const auto* r = std::get_if<ev::LinkResolve>(&event); r && m_started) {
            onResolve(*r);
            if (handled)
                *handled = true;
        }
    }, Qt::DirectConnection);
    load();
}

Ed3kHosterJoin::~Ed3kHosterJoin()
{
    if (m_started)
        stop();
    if (m_buyer)
        m_buyer->setOwn(nullptr);
    BlockFileWriter::retire(std::move(m_writer));   // a shutdown does not wait here for a slow disk
}

void Ed3kHosterJoin::setResolver(Ed3kResolver* resolver)
{
    while (!m_ownSamples.empty())
        endOwn(m_ownSamples.begin()->first, true, QStringLiteral("no resolver"));
    if (m_resolver)
        m_resolver->disconnect(this);
    m_resolver = resolver;
    m_resolverReady = m_resolver && m_resolver->available();
    if (m_resolver) {
        connect(m_resolver, &Ed3kResolver::taskEvent, this, &Ed3kHosterJoin::onResolverEvent);
        // items that came before the resolver (Java probe, plugin unpack) go on once it is ready
        connect(m_resolver, &Ed3kResolver::stateChanged, this, &Ed3kHosterJoin::retryNotReady);
    }
}

void Ed3kHosterJoin::setProxyBuyer(Ed3kProxyBuyer* buyer)
{
    if (m_buyer) {
        disconnect(m_buyer, nullptr, this, nullptr);
        m_buyer->setOwn(nullptr);
    }
    while (!m_ownSamples.empty())
        endOwn(m_ownSamples.begin()->first, false);
    m_buyer = buyer;
    if (!buyer)
        return;
    using B = Ed3kProxyBuyer;
    if (!m_ownFetcher)
        m_ownFetcher = std::make_unique<OwnFetcher>(*this);
    buyer->setOwn(m_ownFetcher.get());
    buyer->setLinkLookups([this](quint32 id) {
        const Entry* e = find(id);
        return e ? finds(*e) : m_prefs.findOnEd3k;
    });
    buyer->setElsewhere([this](quint32 id, std::uint32_t piece) {
        const Entry* e = find(id);
        if (!e || !e->root)
            return false;
        const std::uint64_t from = std::uint64_t(piece) * Ed3kProxyPlan::kPiece;
        const std::uint64_t to = std::min(from + Ed3kProxyPlan::kPiece, e->item.size);
        for (std::uint64_t off = from; off < to; off += kBlock)
            if (!e->have.contains(off))
                return false;
        return from < to;
    });
    buyer->setRecheck([this](quint32 id) {
        if (Entry* e = find(id); e && e->item.viaProxy)
            checkProxyLinks(*e);
    });
    // proxies found: checked links of that hoster go out again, now with "via ed3k proxy"
    connect(buyer, &B::hostProxiesFound, this, [this](const QString& host, int count) {
        if (count <= 0)
            return;
        const QString site = siteOf(host);
        for (const auto& [url, c] : m_checks)
            if (siteOf(QUrl(url).host().toLower()) == site)
                emit linkChecked(url, c);
    });
    connect(buyer, &B::phaseChanged, this, &Ed3kHosterJoin::onProxyPhase);
    connect(buyer, &B::blockReady, this, &Ed3kHosterJoin::onProxyBlock);
    connect(buyer, &B::piecesLost, this, &Ed3kHosterJoin::onProxyLost);
    // these end in finish(), which stops the buy: never inside the buyer's own call
    connect(buyer, &B::whole, this, &Ed3kHosterJoin::onProxyWhole, Qt::QueuedConnection);
    connect(buyer, &B::verified, this, &Ed3kHosterJoin::onProxyVerified, Qt::QueuedConnection);
    connect(buyer, &B::unverified, this, &Ed3kHosterJoin::onProxyUnverified, Qt::QueuedConnection);
    connect(buyer, &B::sized, this, [this](quint32 id, quint64 size, const QString& name) {
        if (Entry* e = find(id); e && e->item.state != State::Complete) {
            e->item.size = size;
            if (!name.isEmpty() && (e->item.name == kNoName || e->item.name == QUrl(e->item.url).fileName()))
                e->item.name = safeName(name, kNoName);
            touch(*e);
            changed(*e);
        }
    });
    connect(buyer, &B::progressed, this, [this](quint32 id) {
        if (Entry* e = find(id); e && e->item.state != State::Complete) {
            touch(*e);
            changed(*e);
        }
    });
}

QString Ed3kHosterJoin::setViaProxy(quint32 id, bool on)
{
    Entry* e = find(id);
    if (!e || e->item.retired)
        return QStringLiteral("no such item");
    if (e->item.state == State::Complete)
        return QStringLiteral("already complete");
    if (e->moving)
        return QStringLiteral("being moved");
    if (e->settling)   // whole, its last writes land
        return QStringLiteral("already complete");
    if (on && (!m_buyer || m_prefs.proxyBuy == 0))
        return QStringLiteral("downloading through proxies is off");
    if (on && Ed3kProxyBuyer::publicLink(e->item.url).isEmpty())
        return QStringLiteral("not a web link");
    if (on == e->item.viaProxy)
        return {};
    const bool paused = e->item.state == State::Paused;
    release(*e, true);
    // verified blocks of a known root stay; other bytes are the link's or the proxies' alone
    if (!e->root) {
        removeFile(*e);
        resetWhole(*e);
        e->item.done = 0;
        e->proxy = Ed3kProxyBuyer::withoutPieces(e->proxy);
    }
    e->item.viaProxy = on;
    e->proxyAuto = false;
    e->proxyAutoTried = !on;   // the user said no
    e->tries = 0;
    e->proxyLogged = -1;
    logInfo(on ? QStringLiteral("%1 is downloaded through hoster proxies%2")
                     .arg(e->item.name, paused ? QStringLiteral(" (paused: starts on Resume)") : QString())
               : QStringLiteral("%1 is no longer downloaded through hoster proxies").arg(e->item.name));
    touch(*e);
    if (m_started && !paused)
        begin(*e);
    changed(*e);
    save();
    pumpSession();
    return {};
}

std::optional<Ed3kProxyBuyer::Info> Ed3kHosterJoin::proxyInfo(quint32 id) const
{
    const Entry* e = find(id);
    if (!e)
        return std::nullopt;
    if (m_buyer && m_buyer->active(id))
        return m_buyer->info(id);
    if (e->proxy.isEmpty())
        return std::nullopt;
    auto info = Ed3kProxyBuyer::infoOf(e->proxy);
    if (m_buyer)
        info.spentToday = m_buyer->spentToday();
    return info;
}

void Ed3kHosterJoin::setConfig(const Ed3kHosterPrefs& prefs, const QStringList& tempDirs, const QString& incomingDir)
{
    const bool buyChanged = prefs.proxyBuy != m_prefs.proxyBuy;
    if (m_buyer) {
        Ed3kProxyBuyer::Config c;
        c.maxPrice = prefs.proxyBuyMaxPrice;
        c.rootlessCap = prefs.proxyBuyRootlessCap;
        c.dayCap = prefs.proxyBuyDayCap;
        c.samples = prefs.proxyBuySamples;
        c.linkLookups = prefs.findOnEd3k;
        m_buyer->setConfig(c);
    }
    const bool allowed = prefs.enabled != m_prefs.enabled;
    const bool publishChanged = prefs.publishLinks != m_prefs.publishLinks || prefs.recheckHours != m_prefs.recheckHours
                             || prefs.reportRecheckHours != m_prefs.reportRecheckHours;
    // a saved session alone is no new login
    const auto sameLogins = [](const QList<Ed3kHosterAccount>& a, const QList<Ed3kHosterAccount>& b) {
        return std::ranges::equal(a, b, [](const Ed3kHosterAccount& x, const Ed3kHosterAccount& y) { return x.sameLogin(y); });
    };
    const bool accountsChanged = !sameLogins(prefs.accounts, m_prefs.accounts) || !sameLogins(prefs.debrid, m_prefs.debrid)
                                 || prefs.debridEnabled != m_prefs.debridEnabled;
    const bool extractOff = m_prefs.extract && !prefs.extract;
    const bool shareOff = m_prefs.shareFiles && !prefs.shareFiles;
    m_prefs = prefs;
    if (shareOff)
        for (const auto& [id, e] : m_items)
            unshareDone(*e);
    m_tempDirs.clear();
    for (const QString& d : tempDirs)
        if (!d.isEmpty() && !m_tempDirs.contains(d))
            m_tempDirs << d;
    m_incomingDir = incomingDir;
    saveSessions();   // logins checked before they were stored
    scanTempDirs();   // .met files copied in meanwhile
    if (m_resolver)
        m_resolver->setAskPuzzles(prefs.askPuzzles);
    if (allowed && m_started) {
        if (auto* e = m_session.engine())
            (void)e->linkAllow(m_prefs.enabled);
        // switched on: what waited for it goes on
        if (m_prefs.enabled)
            for (auto& [id, e] : m_items)
                if (e->item.state == State::NeedsUser)
                    begin(*e);
    }
    // §4.1: publishing hands out the vouched links; switching it off withdraws them
    if (publishChanged && m_started) {
        for (auto& [id, e] : m_items)
            publishShared(*e);
        queueRechecks(nowMs());
    }
    if ((accountsChanged || allowed) && m_started)
        refreshAccounts();
    if (extractOff)
        releaseArchives();
    // the switch off stops every buy; on again: they go on
    if (buyChanged && m_started)
        for (auto& [id, e] : m_items)
            if (e->item.viaProxy && e->item.state != State::Complete && e->item.state != State::Paused)
                begin(*e);
}

void Ed3kHosterJoin::start()
{
    if (m_started || m_startState != StartState::None)
        return;
    if (m_bgScans) {
        // the temp dirs may be on a disk that sleeps: finishStart() with the scan's next batch.
        // setConfig()'s scan still running is this one (was: waited for its end, an hour on a
        // cloud mount, then scanned again)
        m_startState = StartState::Scanning;
        if (!m_scanRunning)
            launchScan();
        return;
    }
    beginStart();
    // the resolver's scratch of the last run; nothing of it is used again
    removeOldScratch(scratchDir());
    scanTempDirs();
    finishStart();
}

void Ed3kHosterJoin::stop()
{
    // a scan in flight is dropped; start() scans again
    dropMetScan();
    m_scanKnown.reset();
    m_scanRunning = false;
    m_scanAgain = false;
    m_scanStart.clear();
    m_startState = StartState::None;
    if (!m_started)
        return;
    m_tick.stop();
    m_stopping = true;   // the last block landing now starts no hash, move or unpack
    if (m_prefs.keepWritesAtStop && shuttingDown())
        landWritesAtStop();
    else if (shuttingDown())
        // what release() drops anyway goes first: settleWrites() waits behind it otherwise
        for (auto& [id, e] : m_items)
            if (!e->settling && !e->item.file.isEmpty()
                && !wholeUnfinished(e->hashing, e->root.has_value(), e->item, !e->have.empty()))
                m_writer->dropQueued(e->item.file);
    for (auto& [id, e] : m_items) {
        // whole, its last writes land: they count, release() would drop them
        const bool whole = wholeUnfinished(e->hashing || e->settling, e->root.has_value(), e->item, !e->have.empty());
        // a settings save restarts the node: not waited for on another drive than the config's
        const bool settle = (e->settling || whole) && stopWaitsFor(e->item.file);
        if (settle)
            settleWrites(*e);
        release(*e, true);
        saveKeptHash(*e);
        if (whole) {
            // rootless again: start() hashes what is kept and reads the rest
            // not settled: only what is known to have landed counts
            e->wholeAt = settle ? wholeKept(e->item.size) : std::min(e->wholeAt, wholeKept(e->item.size));
            e->item.done = e->wholeAt;
            e->item.rootHex.clear();
            e->root.reset();
            if (auto* r = e->run.get())
                r->blocks = {};
            touch(*e);
        }
        // the core forgets what it keeps refreshing with the node; start() publishes again
        for (SharedLink& l : e->shared) {
            l.aliasOut = false;
            l.checking = false;
        }
        e->sharedOut.clear();
        e->hashOut = false;
    }
    m_aliasPending.clear();
    m_sharePending.clear();
    m_sharesFullUntil = 0;
    m_rootlessDone.clear();
    m_asks.clear();
    for (const auto& [link, a] : m_preparing)
        dropAskDirAtStop(a.dir);
    m_preparing.clear();
    m_opening.clear();
    m_fullSites.clear();
    m_matches.clear();
    m_searches.clear();
    m_relooks.clear();
    m_peerLinks.clear();
    if (auto* eng = m_session.engine())
        for (const auto& [link, p] : m_probes)
            if (!p.adopted)
                (void)eng->linkRemove(link);
    m_probes.clear();
    m_probeQueue.clear();
    m_probeMatches.clear();
    m_accountChecks.clear();
    m_codeAsks.clear();
    m_siteQueries.clear();
    std::erase_if(m_checks, [](const auto& c) { return c.second.status == LinkStatus::Checking; });
    save();
    closeAll();
    m_stopping = false;
}

QStringList Ed3kHosterJoin::linksIn(const QString& text)
{
    static const QRegularExpression re(QStringLiteral(R"((https?://[^\s<>"']+))"), QRegularExpression::CaseInsensitiveOption);
    QStringList out;
    for (auto it = re.globalMatch(text); it.hasNext();) {
        const QString url = it.next().captured(1);
        if (url.size() <= 1024 && !out.contains(url))
            out << url;
    }
    return out;
}

bool Ed3kHosterJoin::digestKnown(const QString& type)
{
    static const QStringList known{QStringLiteral("md5"),    QStringLiteral("sha1"),   QStringLiteral("sha224"),
                                   QStringLiteral("sha256"), QStringLiteral("sha384"), QStringLiteral("sha512"),
                                   QStringLiteral("crc32"),  QStringLiteral("crc32c")};
    return known.contains(type);
}

QString Ed3kHosterJoin::fileDigest(const QString& path, const QString& type)
{
    if (!digestKnown(type))
        return {};
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    constexpr qint64 kChunk = 1024 * 1024;
    const auto crcHex = [](quint32 v) { return QStringLiteral("%1").arg(v, 8, 16, QLatin1Char('0')); };
    if (type == u"crc32") {
        quint32 crc = 0;
        while (!f.atEnd() && !shuttingDown())
            crc = usenet::yencCrc32(crc, f.read(kChunk));
        return f.error() == QFile::NoError ? crcHex(crc) : QString();
    }
    if (type == u"crc32c") {
        // Castagnoli, reflected poly 0x82F63B78
        static const auto table = [] {
            std::array<quint32, 256> t{};
            for (quint32 i = 0; i < 256; ++i) {
                quint32 c = i;
                for (int k = 0; k < 8; ++k)
                    c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : c >> 1;
                t[i] = c;
            }
            return t;
        }();
        quint32 crc = 0xFFFFFFFFu;
        while (!f.atEnd() && !shuttingDown())
            for (const char ch : f.read(kChunk))
                crc = table[(crc ^ quint8(ch)) & 0xFF] ^ (crc >> 8);
        return f.error() == QFile::NoError ? crcHex(crc ^ 0xFFFFFFFFu) : QString();
    }
    using A = QCryptographicHash::Algorithm;
    const A algo = type == u"md5"      ? A::Md5
                   : type == u"sha1"   ? A::Sha1
                   : type == u"sha224" ? A::Sha224
                   : type == u"sha256" ? A::Sha256
                   : type == u"sha384" ? A::Sha384
                                       : A::Sha512;
    QCryptographicHash h(algo);
    while (!f.atEnd() && !shuttingDown())
        h.addData(f.read(kChunk));
    if (f.error() != QFile::NoError)
        return {};
    return QString::fromLatin1(h.result().toHex());
}

QList<quint32> Ed3kHosterJoin::addLinks(const QString& text, const QString& package, quint32 packageId, bool paused,
                                        const QString& destDir)
{
    QList<QStringList> files;
    for (const QString& url : linksIn(text))
        files.append(QStringList{url});
    return addMirrored(files, package, packageId, {}, {}, paused, destDir);
}

QList<quint32> Ed3kHosterJoin::addMirrored(const QList<QStringList>& files, const QString& package,
                                           quint32 packageId, const QStringList& passwords,
                                           const QHash<QString, QStringList>& keptEntries, bool paused,
                                           const QString& destDir,
                                           const FindChoice& choice)
{
    // "Download to": absolute only; incoming itself stays empty (follows a later change)
    QString dest = destDir.trimmed();
    if (!dest.isEmpty()) {
        dest = QDir::cleanPath(dest);
        // by name: QDir == canonicalizes, a stat each on a maybe busy disk
        if (!QDir::isAbsolutePath(dest) || samePath(dest, m_incomingDir))
            dest.clear();
    }
    // the package: an existing one by id, else a new one by name; one level only
    QString packageName;
    int packagePriority = 0;
    int packageFind = 0;
    if (packageId != 0) {
        const auto it = std::ranges::find_if(m_items, [packageId](const auto& p) {
            return p.second->item.packageId == packageId;
        });
        if (it != m_items.end()) {
            packageName = it->second->item.package;
            dest = it->second->item.destDir;   // one package, one folder
            packagePriority = it->second->item.packagePriority;
            packageFind = it->second->item.packageFind;
        } else
            packageId = 0;   // gone meanwhile: a new one of that name, if any
    }
    if (packageId == 0 && !package.trimmed().isEmpty()) {
        // a folder name: "AC/DC" stays one name, not "DC"
        packageName = safeName(QString(package.trimmed()).replace(QLatin1Char('/'), QLatin1Char('_'))
                                                         .replace(QLatin1Char('\\'), QLatin1Char('_')), kNoName);
        packageId = m_nextPackageId++;
    }
    if (packageId != 0 && choice.package != 0) {
        packageFind = std::clamp(choice.package, -1, 1);
        setPackageFind(packageId, packageFind);
    }

    // url/mirror -> lowest id of a live item, once per call: a scan per link was files × items
    QHash<QString, quint32> byUrl;
    const auto index = [&byUrl](const Item& it) {
        if (!byUrl.contains(it.url))
            byUrl.insert(it.url, it.id);
        for (const QString& m : it.mirrors)
            if (!byUrl.contains(m))
                byUrl.insert(m, it.id);
    };
    if (!files.isEmpty()) {
        byUrl.reserve(qsizetype(m_items.size()) * 2);
        for (const auto& [id, e] : m_items)
            if (e->item.state != State::Failed)
                index(e->item);
    }
    const auto knownEntry = [this, &byUrl](const QStringList& urls) -> Entry* {
        for (const QString& u : urls)
            if (const auto h = byUrl.constFind(u); h != byUrl.cend())
                if (Entry* e = find(*h); e && e->item.state != State::Failed)
                    return e;
        // an indexed one failed or went meanwhile: the plain scan
        for (const QString& u : urls)
            if (byUrl.contains(u)) {
                const auto at = std::ranges::find_if(m_items, [&urls](const auto& p) {
                    const Item& it = p.second->item;
                    return it.state != State::Failed && (urls.contains(it.url) || std::ranges::any_of(it.mirrors, [&urls](const QString& m) {
                        return urls.contains(m);
                    }));
                });
                return at != m_items.end() ? at->second.get() : nullptr;
            }
        return nullptr;
    };

    QList<quint32> ids;
    int refused = 0;
    bool removedForgotten = false;
    for (const QStringList& file : files) {
        QStringList urls;
        for (const QString& u : file)
            if (const QStringList l = linksIn(u); l.size() == 1 && !urls.contains(l.first()))
                urls << l.first();
        if (urls.isEmpty())
            continue;
        removedForgotten = m_removed.remove(urls) || removedForgotten;   // asked for again; saved once below
        QString release;   // noteMetaRelease(): a search row's web set or container
        for (const QString& u : std::as_const(urls))
            if (const auto r = m_releaseOfUrl.constFind(u); r != m_releaseOfUrl.cend()) {
                release = *r;
                break;
            }
        if (Entry* knownAt = knownEntry(urls)) {
            if (!release.isEmpty() && knownAt->item.metaRelease.isEmpty())
                knownAt->item.metaRelease = release;
            // added again after its removal: back in the list, complete
            if (knownAt->item.retired) {
                knownAt->item.retired = false;
                ids << knownAt->item.id;
                changed(*knownAt);
            }
            continue;
        }
        if (m_items.size() >= std::size_t(m_prefs.maxItems)) {
            ++refused;
            continue;
        }
        urls = rankMirrors(urls);
        const QString url = urls.takeFirst();
        auto e = std::make_unique<Entry>();
        e->item.id = m_nextId++;
        e->item.url = url;
        e->item.mirrors = urls;
        e->item.host = QUrl(url).host();
        e->item.name = safeName(QUrl(url).fileName(), kNoName);
        e->item.added = nowMs();
        e->item.packageId = packageId;
        e->item.package = packageName;
        e->item.packagePriority = packagePriority;
        e->item.packageFind = packageFind;
        // any of the file's links may be the one the choice was made for
        e->item.find = std::clamp(choice.links.value(url), -1, 1);
        for (qsizetype i = 0; e->item.find == 0 && i < urls.size(); ++i)
            e->item.find = std::clamp(choice.links.value(urls[i]), -1, 1);
        e->item.destDir = dest;
        e->item.passwords = passwords;
        e->item.keptEntries = keptEntries;
        e->item.metaRelease = release;
        e->key = newKey();
        e->item.file = partPathFor(*e);
        e->metDirty = true;
        e->checkFirst = true;
        Entry& ref = *e;
        m_items.emplace(ref.item.id, std::move(e));
        index(ref.item);   // a later file of this call with the same link finds it
        ids << ref.item.id;
        count(&HosterCounters::linksAdded);
        logInfo(QStringLiteral("link added for %1").arg(ref.item.host));
        changed(ref);
        if (paused)
            setState(ref, State::Paused);   // waits for Resume
        else if (m_started)
            begin(ref);
        else
            setState(ref, State::Queued, Reason::WaitingForNode);
    }
    if (removedForgotten)
        m_removed.save();
    if (refused > 0)
        logError(QStringLiteral("%1 link(s) refused: the hoster list is full (%2 items, YAML ed3k: hoster: maxItems); "
                                "remove finished items")
                     .arg(refused).arg(m_prefs.maxItems));
    save();
    pumpSession();
    return ids;
}

void Ed3kHosterJoin::pause(quint32 id)
{
    Entry* e = find(id);
    if (!e || e->item.state == State::Complete)
        return;
    if (e->moving) {   // stays paused once moved; into incoming it completes
        e->resumeAfterMove = false;
        return;
    }
    if (e->settling)
        return;   // whole: completes once its last writes landed, dropping them would lose those
    release(*e, true);
    setState(*e, State::Paused);
    save();
    pumpAfterAction();
}

void Ed3kHosterJoin::batch(const std::function<void()>& fn)
{
    ++m_batch;
    fn();
    if (--m_batch > 0)
        return;
    if (std::exchange(m_batchSave, false))
        save();
    if (std::exchange(m_batchPump, false))
        pumpSession();
}

void Ed3kHosterJoin::resume(quint32 id)
{
    Entry* e = find(id);
    if (e && e->item.state == State::Complete && !e->item.missing.isEmpty())
        checkStorage();   // is the disk back?
    if (!e || e->item.state == State::Complete)
        return;
    if (e->moving) {   // on again once moved
        e->resumeAfterMove = true;
        return;
    }
    if (e->settling)
        return;   // whole: completes once its last writes landed
    e->tries = 0;
    if (m_started)
        begin(*e);
    save();
    pumpAfterAction();
}

QString Ed3kHosterJoin::moveTo(quint32 id, const QString& dir, QString* folder, const QString& dest)
{
    Entry* e = find(id);
    if (!e || e->item.retired)
        return QStringLiteral("unknown item");
    if (e->moving || e->hashing || e->settling)
        return QStringLiteral("busy");
    if (e->item.state == State::Complete) {
        if (folder)
            folder->clear();   // no temp dir: nothing unfinished goes there
        if (e->item.reason == Reason::UnpackWaiting)
            return moveWaitingArchive(*e, dir, dest.isEmpty() ? dir : dest, folder);
        return moveComplete(*e, dest.isEmpty() ? dir : dest);
    }
    const QString base = QDir::cleanPath(QDir::fromNativeSeparators(dir));
    if (base.isEmpty() || QDir::isRelativePath(base))
        return QStringLiteral("cannot use %1").arg(dir);
    // the rest of it (its package's done files go along) completes there too
    if (const QString d = QDir::cleanPath(QDir::fromNativeSeparators(dest.isEmpty() ? dir : dest));
        !QDir::isRelativePath(d) && d != e->item.destDir) {
        setDestDir(*e, d);
        save();
    }
    // a package gets its own subfolder, like a multi-file torrent
    QString target = base;
    if (!e->item.package.isEmpty())
        target = QDir(base).filePath(packageFolder(e->item.package));
    const QString from = e->item.file.isEmpty() ? partPathFor(*e) : e->item.file;
    // a slow volume at either end: looked at on a worker, what is wrong there is logged
    const bool slow = slowDisk(from) || slowDisk(target);
    if (!slow && !QDir().mkpath(target))
        return QStringLiteral("cannot use %1").arg(target);
    // the chosen folder is the temp dir; a package subfolder is scanned one level down
    if (folder)
        *folder = base;
    const QString to = QDir(target).filePath(QFileInfo(from).fileName());
    if (QDir::cleanPath(QFileInfo(from).absolutePath()) == target)
        return {};
    if (!slow && QFile::exists(to))
        return QStringLiteral("%1 already exists").arg(to);

    // running, or failed writing (a full disk): on again there; a pause stays
    const State st = e->item.state;
    e->resumeAfterMove = st != State::Paused && (st != State::Failed || e->item.reason == Reason::WriteFailed);
    if (st != State::Paused && st != State::Failed)
        pause(id);
    if (!m_tempDirs.contains(base))
        m_tempDirs.append(base);   // found there on the next start (the daemon keeps it in the prefs)
    const QString oldMet = from + QStringLiteral(".met");
    const QString oldHash = hashPathOf(from);
    const auto ended = [this, id] {
        Entry* e = find(id);
        if (!e)
            return;
        endMove(*e);
        changed(*e);
        save();
        if (const auto del = std::exchange(e->removeAfterMove, std::nullopt)) {
            remove(id, *del);
            return;
        }
        // stopped meanwhile: finishStart() resumes it
        if (m_started && std::exchange(e->resumeAfterMove, false))
            resume(id);
    };
    const auto done = [this, id, oldMet, oldHash, to, target, slow, ended](const QString& error) {
        Entry* e = find(id);
        if (!e)
            return;
        if (!error.isEmpty()) {
            logWarning(QStringLiteral("cannot move \"%1\": %2").arg(e->item.name, error));
            ended();
            return;
        }
        e->item.file = to;
        writeMet(*e);   // beside the new place, before the old one goes
        removeBeside(oldMet);
        logInfo(QStringLiteral("moved \"%1\" to %2").arg(e->item.name, target));
        // the saved hash state goes along (small: 32 bytes a 256 KiB block)
        const auto carried = [this, id, ended](bool kept) {
            if (Entry* e = find(id); e && !kept)
                if (auto* r = e->run.get())
                    r->savedAt = 0;   // taken again
            ended();
        };
        const QString newHash = hashPathOf(to);
        if (slow) {
            askDisk([oldHash, newHash] {
                BackgroundFileWriter::instance().flush(oldHash);   // one still queued goes along
                return carryFile(oldHash, newHash);
            }, carried);
            return;
        }
        forgetBlobWrites(oldHash);   // would land at the old place after the rename
        carried(carryFile(oldHash, newHash));
    };
    const auto go = [this, id, from, to, target, done](bool there) {
        Entry* e = find(id);
        if (!e)
            return;
        if (!there) {   // nothing written yet
            done({});
            return;
        }
        logInfo(QStringLiteral("moving \"%1\" to %2").arg(e->item.name, target));
        beginMove(*e);
        relocateInBackground(from, to, e->item.done, done, e->run->moveProgress);
    };
    e->moving = true;
    changed(*e);
    if (!slow) {
        go(QFile::exists(from));
        return {};
    }
    askDisk(
        [from, to, target] {
            QString error;
            if (!QDir().mkpath(target))
                error = QStringLiteral("cannot use %1").arg(target);
            else if (QFile::exists(to))
                error = QStringLiteral("%1 already exists").arg(to);
            return std::pair{error, QFile::exists(from)};
        },
        [done, go](const std::pair<QString, bool>& found) {
            if (found.first.isEmpty())
                go(found.second);
            else
                done(found.first);
        });
    return {};
}

QString Ed3kHosterJoin::moveComplete(Entry& e, const QString& dir)
{
    // being extracted: the job has its folder already (a waiting one goes via moveWaitingArchive)
    if (e.item.reason == Reason::UnpackWaiting || e.item.reason == Reason::Unpacking)
        return QStringLiteral("being unpacked");
    const QString base = QDir::cleanPath(QDir::fromNativeSeparators(dir));
    if (base.isEmpty() || QDir::isRelativePath(base))
        return QStringLiteral("cannot use %1").arg(dir);
    const QString from = e.item.file;
    if (!slowDisk(from) && !QFileInfo(from).isFile())
        return QStringLiteral("%1 is gone").arg(from);
    setDestDir(e, base);
    save();
    const QString target = destDirOf(e.item);
    if (QDir::cleanPath(QFileInfo(from).absolutePath()) == QDir::cleanPath(target))
        return {};
    return moveDone(e, target, false, [this, from](Entry*, const QString& to) {
        if (m_relocated)
            m_relocated(from, to);
    });
}

bool Ed3kHosterJoin::setArchivePassword(quint32 id, const QString& password)
{
    Entry* e = find(id);
    if (!e || password.isEmpty() || e->moving || e->item.state != State::Complete
        || (e->item.reason != Reason::UnpackPassword && e->item.reason != Reason::UnpackFailed))
        return false;
    const quint32 pkg = e->item.packageId;
    const QString dir = QFileInfo(e->item.file).absolutePath();
    bool any = false;
    for (auto& [oid, op] : m_items) {
        Item& it = op->item;
        const bool group = pkg != 0 ? it.packageId == pkg
                                    : it.packageId == 0 && it.state == State::Complete
                                          && QFileInfo(it.file).absolutePath() == dir;
        if (!group)
            continue;
        // first: the one the user knows; the container's after it
        it.passwords.removeAll(password);
        it.passwords.prepend(password);
        if (it.state == State::Complete && (it.reason == Reason::UnpackPassword || op.get() == e)) {
            it.reason = Reason::UnpackWaiting;
            it.reasonArg.clear();
        }
        changed(*op);
        any = true;
    }
    save();
    queueUnpacks();
    return any;
}

int Ed3kHosterJoin::extract(const QList<quint32>& ids, bool overwrite, QString* why)
{
    const auto refuse = [why](const QString& text) {
        if (why && why->isEmpty())
            *why = text;
    };
    if (!m_started) {
        refuse(QStringLiteral("hoster downloads are not running"));
        return 0;
    }
    struct Set {
        std::vector<Entry*> volumes;
        QString name;
        bool chosen = false;
        bool ready = true;
        bool busy = false;
    };
    const QSet<quint32> wanted(ids.cbegin(), ids.cend());
    std::map<std::pair<quint32, QString>, Set> sets;   // one pass: a package may hold thousands
    for (auto& [id, ep] : m_items) {
        const Item& it = ep->item;
        const bool done = it.state == State::Complete;
        const QString file = done ? QFileInfo(it.file).fileName() : it.name;
        const QString key = it.retired ? QString() : Ed3kHosterUnpack::setKey(file);
        if (key.isEmpty())
            continue;
        Set& s = sets[{it.packageId, key}];
        if (wanted.contains(id)) {
            s.chosen = true;
            s.name = file;
        }
        s.ready = s.ready && done && !ep->moving && it.missing.isEmpty();
        s.busy = s.busy || (done && it.reason == Reason::Unpacking);
        s.volumes.push_back(ep.get());
    }
    int queued = 0;
    for (auto& [key, s] : sets) {
        if (!s.chosen)
            continue;
        if (s.busy) {
            refuse(QStringLiteral("%1 is being extracted").arg(s.name));
            continue;
        }
        if (!s.ready) {
            refuse(QStringLiteral("not all parts of %1 are there").arg(s.name));
            continue;
        }
        // a slow volume is asked when its turn comes (queueUnpacks)
        if (std::ranges::any_of(s.volumes, [this](const Entry* e) {
                return volumeDeleted(*e) || (!slowDisk(e->item.file) && !QFileInfo::exists(e->item.file));
            })) {
            refuse(QStringLiteral("the archive %1 is gone").arg(s.name));
            continue;
        }
        for (Entry* e : s.volumes) {
            e->unpackedTo = e->item.reason == Reason::Unpacked ? e->item.reasonArg : QString();
            e->item.reason = Reason::UnpackWaiting;   // not setState: Complete counted once
            e->item.reasonArg.clear();
            e->extractNow = overwrite ? 2 : 1;
            e->scanHold = false;
            changed(*e);
        }
        ++queued;
    }
    if (queued == 0) {
        refuse(QStringLiteral("no archive"));
        return 0;
    }
    save();
    queueUnpacks();
    return queued;
}

void Ed3kHosterJoin::setPriority(quint32 id, int priority)
{
    Entry* e = find(id);
    priority = std::clamp(priority, kMinPriority, kMaxPriority);
    if (!e || e->item.retired || e->item.priority == priority)
        return;
    e->item.priority = priority;
    e->metDirty = true;
    changed(*e);
    save();
}

void Ed3kHosterJoin::setPackagePriority(quint32 packageId, int priority)
{
    priority = std::clamp(priority, kMinPriority, kMaxPriority);
    if (packageId == 0)
        return;
    bool any = false;
    for (auto& [id, e] : m_items) {
        if (e->item.packageId != packageId || e->item.packagePriority == priority)
            continue;
        e->item.packagePriority = priority;
        e->metDirty = true;
        changed(*e);
        any = true;
    }
    if (any)
        save();
}

bool Ed3kHosterJoin::setCategory(quint32 id, int category)
{
    Entry* e = find(id);
    if (!e || e->item.retired)
        return false;
    category = std::max(0, category);
    if (e->item.category == category)
        return true;
    e->item.category = category;
    e->metDirty = true;
    changed(*e);
    save();
    return true;
}

void Ed3kHosterJoin::remapCategories(const QHash<uint32, uint32>& oldToNew)
{
    if (m_scanRunning || !m_scannedOnce)
        m_categoryRemaps.steps << oldToNew;
    bool any = false;
    for (auto& [id, e] : m_items) {
        const int to = remapCategoryIndex(e->item.category, oldToNew);
        if (to == e->item.category)
            continue;
        e->item.category = to;
        e->metDirty = true;
        changed(*e);
        any = true;
    }
    if (any)
        save();
}

void Ed3kHosterJoin::setFind(quint32 id, int find)
{
    Entry* e = this->find(id);
    find = std::clamp(find, -1, 1);
    if (!e || e->item.retired || e->item.find == find)
        return;
    const bool before = finds(*e);
    e->item.find = find;
    if (!before && finds(*e))
        e->relookAt = 0;   // on now: asked soon
    e->metDirty = true;
    changed(*e);
    save();
}

void Ed3kHosterJoin::setPackageFind(quint32 packageId, int find)
{
    find = std::clamp(find, -1, 1);
    if (packageId == 0)
        return;
    bool any = false;
    for (auto& [id, e] : m_items) {
        if (e->item.packageId != packageId || e->item.packageFind == find)
            continue;
        const bool before = finds(*e);
        e->item.packageFind = find;
        if (!before && finds(*e))
            e->relookAt = 0;
        e->metDirty = true;
        changed(*e);
        any = true;
    }
    if (any)
        save();
}

void Ed3kHosterJoin::retry(quint32 id)
{
    Entry* e = find(id);
    if (e && e->item.state == State::Complete && !e->item.missing.isEmpty()) {
        checkStorage();   // is the disk back?
        return;
    }
    if (e && e->item.state == State::Complete
        && (e->item.reason == Reason::UnpackFailed || e->item.reason == Reason::UnpackPassword)) {
        // the archive's unpack again (a volume put in by hand, an unpacker installed)
        e->scanHold = false;
        e->item.reason = Reason::UnpackWaiting;
        e->item.reasonArg.clear();
        changed(*e);
        save();
        queueUnpacks();
        return;
    }
    if (e && e->item.state == State::Complete && e->item.reason == Reason::Folder && !e->item.retired) {
        // a folder still in the list: its links take its place now
        if (!m_started)
            return;
        if (e->key.isEmpty()) {   // read from items.json
            e->key = newKey();
            e->item.file = partPathFor(*e);
        }
        e->tries = 0;
        e->folderDepth = 0;
        e->checkFirst = true;
        begin(*e);
        save();
        pumpAfterAction();
        return;
    }
    if (!e || e->item.state == State::Complete || e->moving)
        return;
    QStringList all = e->item.tried;
    all << e->item.url << e->item.mirrors;
    // puzzles of its hosters are asked again
    QSet<QString> sites{siteOf(e->item.host)};
    for (const QString& u : std::as_const(all))
        sites.insert(siteOf(QUrl(u).host()));
    m_skipSites.removeIf([&sites, this](const QString& s) { return sites.contains(siteOf(s)); });
    if (!e->item.tried.isEmpty()) {
        // back to the first link; verified blocks stay (begin())
        release(*e, true);
        e->item.url = all.takeFirst();
        e->item.mirrors = all;
        e->item.tried.clear();
        e->item.host = QUrl(e->item.url).host();
        e->item.mirrorNo = 0;
        touch(*e);
    }
    e->tries = 0;
    e->nextAskAt = 0;
    e->checkFirst = true;
    logInfo(QStringLiteral("retry of %1 from %2").arg(e->item.name, e->item.host));
    if (m_started)
        begin(*e);
    save();
    pumpAfterAction();
}

void Ed3kHosterJoin::remove(quint32 id, bool deleteFile)
{
    Entry* e = find(id);
    if (!e)
        return;
    const bool complete = e->item.state == State::Complete;
    if (e->item.retired)
        return;
    if (e->moving) {   // the copy still reads or writes its file
        e->removeAfterMove = deleteFile;
        return;
    }
    rememberRemoved(e->item, complete);   // a copied link of it is not offered again (#307)
    // the file stays in incoming, or is a volume deleted after unpacking (alias.md §3): its
    // links stay published (and rechecked) while it does, or until the deleted one ends
    // a slow volume: taken as there, dropGoneRetired() looks on a worker
    const bool slow = !e->item.file.isEmpty() && slowDisk(e->item.file);
    const bool deleted = volumeDeleted(*e);
    if (complete && !deleteFile && (slow || QFileInfo::exists(e->item.file) || deleted || !e->item.missing.isEmpty())) {
        e->item.retired = true;
        m_aliasPending.erase(id);
        logInfo(deleted ? QStringLiteral("%1: removed from the list, the links of its deleted volume stay published").arg(e->item.host)
                        : QStringLiteral("%1: removed from the list, its links stay published while the file is in incoming").arg(e->item.host));
        emit itemRemoved(id);
        save();
        if (slow)
            dropGoneRetired();
        return;
    }
    dropEntry(*e, deleteFile);
    save();
    pumpAfterAction();
}

bool Ed3kHosterJoin::wasRemoved(const QString& url) const
{
    return m_removed.contains(url);   // prefs gated there
}

void Ed3kHosterJoin::noteMetaRelease(const QStringList& urls, const QString& release)
{
    constexpr qsizetype kMaxReleaseUrls = 20000;
    if (release.isEmpty())
        return;
    if (m_releaseOfUrl.size() + urls.size() > kMaxReleaseUrls)
        m_releaseOfUrl.clear();   // links added by now carry theirs
    for (const QString& u : urls)
        if (const QStringList l = linksIn(u); l.size() == 1)
            m_releaseOfUrl.insert(l.first(), release);
}

QHash<QString, int> Ed3kHosterJoin::metaReleaseKnownTypes() const
{
    QHash<QString, int> types;
    for (const auto& [id, e] : m_items) {
        const Item& it = e->item;
        if (it.metaRelease.isEmpty())
            continue;
        const int t = it.state == State::Complete ? 3 : 2;   // Downloaded : Downloading
        int& cur = types[it.metaRelease];
        cur = cur == 0 ? t : std::min(cur, t);   // one unfinished: still downloading
    }
    return types;
}

int Ed3kHosterJoin::removedMetaReleaseKnownType(const QString& release) const
{
    const auto state = m_removed.of(QStringLiteral("enodemeta:") + release);   // prefs gated there
    return !state ? 0 : *state == DownloadHistory::State::Downloaded ? 3 : 4;
}

void Ed3kHosterJoin::answerPuzzle(quint64 puzzle, const QString& text, bool skipHoster)
{
    if (m_resolver)
        m_resolver->answerPuzzle(puzzle, text);
    if (!text.isEmpty())
        count(&HosterCounters::puzzlesAnswered);
    const auto it = m_puzzles.find(puzzle);
    if (it == m_puzzles.end())
        return;
    const AskedPuzzle asked = it->second;
    m_puzzles.erase(it);
    if (Entry* e = find(asked.item); e && e->item.state == State::Puzzle)
        setState(*e, State::Downloading);
    if (!skipHoster || !text.isEmpty() || asked.site.isEmpty())
        return;
    m_skipSites.insert(asked.site);
    logInfo(QStringLiteral("puzzles of %1 are skipped until a retry").arg(asked.site));
    // the hoster's other puzzles open now go too
    QList<quint64> others;
    for (const auto& [p, a] : m_puzzles)
        if (a.site == asked.site)
            others << p;
    for (const quint64 p : std::as_const(others))
        answerPuzzle(p, {});
}

void Ed3kHosterJoin::checkAccount(const QString& host, const QString& user, const QString& password)
{
    if (!m_resolver) {
        ResolverEvent r;
        r.kind = ResolverEvent::Kind::Failed;
        r.code = QStringLiteral("unavailable");
        emit accountChecked(host, user, r);
        return;
    }
    // no password typed: the stored one (the GUI never has it)
    const Ed3kHosterAccount* stored = storedLogin(host, user);
    const QString pass = password.isEmpty() && stored ? stored->password : password;
    if (pass.isEmpty()) {
        ResolverEvent r;
        r.kind = ResolverEvent::Kind::Failed;
        r.code = QStringLiteral("noLogin");
        emit accountChecked(host, user, r);
        return;
    }
    // a check of this login waits for its code already: asked again, a second login would park
    // on JD's account lock (and mail another code)
    for (const auto& [task, ask] : m_codeAsks)
        if (ask.host == host && ask.user == user) {
            emit accountChecked(host, user, ask.ev);
            return;
        }
    // the user wants this login: its puzzles show again
    m_skipSites.remove(siteOf(host));
    // one check per login: a second one parks on JD's account lock, and asks for a captcha again
    for (auto it = m_accountChecks.begin(); it != m_accountChecks.end();) {
        AccountCheck& c = it->second;
        if (c.host != host || c.user != user) {
            ++it;
            continue;
        }
        if (c.password == pass && (c.asked || c.captcha)) {
            if (c.captcha) {
                ResolverEvent r;
                r.kind = ResolverEvent::Kind::Status;
                r.text = QStringLiteral("puzzle");
                emit accountChecked(host, user, r);
            }
            return;
        }
        // another password, or a background check that can't ask for a browser login
        const Ed3kResolver::TaskId task = it->first;
        it = m_accountChecks.erase(it);
        m_resolver->cancel(task);
    }
    // key-only solver services: the user is free text, the key goes as password
    ResolverAccount login{user.isEmpty() ? QStringLiteral("apikey") : user, pass};
    // the user asked: a browser login (OAuth) is shown to them
    login.askLogin = true;
    if (stored && stored->password == pass)
        login.state = sessionOf(*stored);
    else if (const auto it = m_accountStatus.find(host + QLatin1Char('|') + user); it != m_accountStatus.end())
        login.state = it->second.state;   // a login typed again before it was stored
    m_accountChecks[m_resolver->accountCheck(host, login)] = {host, user, pass, true};
}

void Ed3kHosterJoin::checkStaleAccounts()
{
    if (!m_prefs.enabled || !m_resolver || !m_resolver->available())
        return;
    for (const Ed3kHosterAccount& a : m_prefs.accounts)
        checkInBackground(a, kShownAccountTtlMs);
    if (m_prefs.debridEnabled)
        for (const Ed3kHosterAccount& a : m_prefs.debrid)
            checkInBackground(a, kShownAccountTtlMs);
    if (!m_prefs.solversEnabled)
        return;
    // the resolver checks the solvers itself when it gets them
    const QList<SolverAccountState> states = m_resolver->solverStates();
    const qint64 fresh = (nowMs() - kShownAccountTtlMs) / 1000;
    for (const Ed3kHosterAccount& a : m_prefs.solvers)
        if (std::ranges::none_of(states, [&](const SolverAccountState& st) { return st.host == a.host && st.at > fresh; }))
            checkInBackground(a, kShownAccountTtlMs);
}

Ed3kHosterJoin::LoginCheck Ed3kHosterJoin::loginCheck(const QString& host, const QString& user) const
{
    LoginCheck out;
    out.checking = std::ranges::any_of(m_accountChecks, [&](const auto& c) { return c.second.host == host && c.second.user == user; });
    if (const auto it = m_accountStatus.find(host + QLatin1Char('|') + user); it != m_accountStatus.end()) {
        out.at = std::max(it->second.at, it->second.failedAt) / 1000;
        out.error = it->second.error;
    }
    return out;
}

bool Ed3kHosterJoin::answerAccountCode(const QString& host, const QString& user, const QString& code)
{
    if (!m_resolver)
        return false;
    // the first task that asked; another one of the same login is shown again
    const auto it = std::ranges::find_if(m_codeAsks, [&](const auto& a) { return a.second.host == host && a.second.user == user; });
    if (it == m_codeAsks.end())
        return false;
    m_resolver->answerCode(it->first, code.trimmed());
    m_codeAsks.erase(it);
    if (const auto next = std::ranges::find_if(m_codeAsks, [&](const auto& a) { return a.second.host == host && a.second.user == user; });
        next != m_codeAsks.end())
        emit accountChecked(host, user, next->second.ev);
    return true;
}

const Ed3kHosterAccount* Ed3kHosterJoin::storedLogin(const QString& host, const QString& user) const
{
    for (const QList<Ed3kHosterAccount>* list : {&m_prefs.accounts, &m_prefs.debrid, &m_prefs.solvers})
        for (const Ed3kHosterAccount& a : *list)
            if (a.host == host && a.user == user)
                return &a;
    return nullptr;
}

QByteArray Ed3kHosterJoin::sessionOf(const Ed3kHosterAccount& a) const
{
    if (const auto it = m_accountStatus.find(keyOf(a)); it != m_accountStatus.end() && !it->second.state.isEmpty())
        return it->second.state;
    return a.session;
}

void Ed3kHosterJoin::saveSessions()
{
    for (const QList<Ed3kHosterAccount>* list : {&m_prefs.accounts, &m_prefs.debrid})
        for (const Ed3kHosterAccount& a : *list) {
            const auto it = m_accountStatus.find(keyOf(a));
            if (it == m_accountStatus.end() || !loggedIn(it->second.valid, it->second.unusable) || it->second.state.isEmpty() || it->second.state == a.session
                || it->second.password != a.password)
                continue;
            emit sessionSaved(a.host, a.user, it->second.state);
        }
}

quint64 Ed3kHosterJoin::openContainer(const QByteArray& data, const QString& fileName)
{
    if (!m_resolver || !m_prefs.enabled || data.isEmpty() || data.size() > kMaxContainerBytes)
        return 0;
    // the plugin goes by the extension; JD reads a file
    const QString name = safeName(QFileInfo(fileName).fileName(), QStringLiteral("links.dlc"));
    const quint64 token = m_nextContainer++;
    const QString dir = QDir(scratchDir()).filePath(scratchRun() + QStringLiteral("/containers"));
    QDir().mkpath(dir);
    const QString path = QDir(dir).filePath(QStringLiteral("%1-%2").arg(token).arg(name));
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) || f.write(data) != data.size()) {
        logWarning(QStringLiteral("cannot write container %1").arg(path));
        f.remove();
        return 0;
    }
    f.close();
    // its links are this release, should a search row have offered it (#308)
    const QString release = enodemeta::digestHex(
        enodemeta::fold10(QCryptographicHash::hash(data, QCryptographicHash::Sha256)));
    m_containerAsks[m_resolver->openContainer(path)] = {token, path, name, release};
    logInfo(QStringLiteral("opening container %1").arg(name));
    return token;
}

quint64 Ed3kHosterJoin::openClickNLoad(const ClickNLoad& post)
{
    if (!m_resolver || !m_prefs.enabled || m_cnlAsks.size() >= kMaxCnlAsks)
        return 0;
    if (post.urls.size() + post.crypted.size() + post.jk.size() > kMaxCnlBytes)
        return 0;
    CnlAsk ask;
    ask.source = post.source.left(1024);
    ask.package = post.package.trimmed().left(255);
    for (const QString& pw : post.passwords)
        if (const QString t = pw.trimmed(); !t.isEmpty() && !ask.passwords.contains(t))
            ask.passwords << t;
    for (const QString& url : linksIn(post.urls)) {
        ResolverLink l{url, {}, {}, 0};
        l.package = ask.package;
        l.passwords = ask.passwords;
        ask.plain.append(l);
    }
    const QString dummy = dummyCnlUrl(post);
    if (dummy.isEmpty() && ask.plain.isEmpty())
        return 0;
    ask.token = m_nextContainer++;
    logInfo(QStringLiteral("Click'n'Load from %1: %2 link(s)%3")
                .arg(argStr(ask.source.isEmpty() ? QStringLiteral("?") : ask.source),
                     argStr(ask.plain.size()),
                     argStr(dummy.isEmpty() ? QString() : QStringLiteral(" and an encrypted list"))));
    const quint64 token = ask.token;
    if (dummy.isEmpty()) {
        // nothing to decrypt: the answer still comes after the caller has the token
        QMetaObject::invokeMethod(this, [this, ask] {
            emit clickNLoadOpened(ask.token, ask.source, ask.plain, {}, {});
        }, Qt::QueuedConnection);
        return token;
    }
    m_cnlAsks[m_resolver->expand(dummy)] = std::move(ask);
    return token;
}

QString Ed3kHosterJoin::dummyCnlUrl(const ClickNLoad& post)
{
    if (post.crypted.trimmed().isEmpty() || (post.jk.trimmed().isEmpty() && post.k.trimmed().isEmpty()))
        return {};
    // what JD's ExternInterfaceImpl.createDummyCNL builds; DummyCNL runs jk in Rhino
    QJsonObject o{{QStringLiteral("crypted"), post.crypted.trimmed()}};
    if (!post.jk.trimmed().isEmpty())
        o.insert(QStringLiteral("jk"), post.jk);
    if (!post.k.trimmed().isEmpty())
        o.insert(QStringLiteral("k"), post.k.trimmed());
    if (!post.source.isEmpty())
        o.insert(QStringLiteral("source"), post.source);
    return QStringLiteral("https://dummycnl.jdownloader.org/#")
           + QString::fromLatin1(QJsonDocument(o).toJson(QJsonDocument::Compact).toHex());
}

bool Ed3kHosterJoin::checkLinks(const QStringList& urls)
{
    // §3: no hoster is asked anything without the user's switch; the ed3k node may be off
    // (not connected): the resolver then checks on its own (pumpDirectChecks)
    if (!m_prefs.enabled || !m_resolver || !m_resolver->available())
        return false;
    refreshAccounts();
    const qint64 now = nowMs();
    for (const QString& u : urls) {
        const QStringList l = linksIn(u);
        if (l.size() != 1)
            continue;
        const QString& url = l.first();
        // no premium login of the user's takes it: are there proxies (Account column)?
        if (m_buyer && m_prefs.proxyBuy != 0 && accountUse(url).tier < 2)
            m_buyer->lookHost(url);
        // an item's link is the item's: its state says what there is to say
        if (const auto c = itemCheck(url)) {
            setCheck(url, *c);
            continue;
        }
        if (const auto it = m_checks.find(url); it != m_checks.end()) {
            const LinkCheck& c = it->second;
            if (c.status == LinkStatus::Checking && now - c.at < kProbeQueueMs + kProbeTimeoutMs)
                continue;   // running; its result follows
            // an unknown one is asked again: a wait, a busy resolver or a timeout passes
            if (c.status != LinkStatus::Checking && c.status != LinkStatus::Unknown && now - c.at < kCheckTtlMs) {
                emit linkChecked(url, c);
                continue;
            }
        }
        dropProbe(url);
        LinkCheck c;
        c.status = LinkStatus::Checking;
        c.at = now;
        m_checks[url] = c;
        m_probeMatches[m_resolver->match(url)] = url;
    }
    return true;
}

int Ed3kHosterJoin::accountTier(const QString& host) const
{
    const int own = ownTier(host);
    if (own >= 2)
        return own;
    return debridFor(host, 0).first ? 2 : own;
}

Ed3kHosterJoin::AccountUse Ed3kHosterJoin::accountUse(const QString& url) const
{
    const QString host = QUrl(url).host().toLower();
    AccountUse u;
    u.tier = ownTier(host);
    if (u.tier >= 2)
        return u;
    if (const auto [a, h] = debridFor(host, 0); a) {
        u.tier = 2;
        u.via = a->host;
        return u;
    }
    // proxy.md: others' premium logins, fetched for credits
    u.proxy = m_buyer && m_prefs.proxyBuy != 0 && m_buyer->hostProxies(url).value_or(0) > 0;
    return u;
}

std::optional<Ed3kHosterJoin::OwnAccount> Ed3kHosterJoin::ownAccount(const QString& host) const
{
    const Ed3kHosterAccount* a = accountEntry(host);
    if (!a)
        return std::nullopt;
    OwnAccount out;
    out.login = *a;
    if (const auto it = m_accountStatus.find(keyOf(*a)); it != m_accountStatus.end() && it->second.known) {
        const AccountStatus& st = it->second;
        out.known = true;
        out.valid = st.valid;
        out.premium = st.valid && st.premium && !(st.expires > 0 && st.expires * 1000 < nowMs());
        out.unlimited = st.unlimited;
        out.trafficLeft = st.trafficLeft;
        out.trafficMax = st.trafficMax;
        out.noRefill = st.noRefill;
        out.at = st.at;
    }
    return out;
}

int Ed3kHosterJoin::ownTier(const QString& host) const
{
    const Ed3kHosterAccount* a = accountEntry(host);
    if (!a)
        return 0;
    const auto it = m_accountStatus.find(a->host + QLatin1Char('|') + a->user);
    if (it == m_accountStatus.end() || !it->second.known)
        return 1;
    const AccountStatus& st = it->second;
    if (!st.valid)
        return 0;
    const bool expired = st.expires > 0 && st.expires * 1000 < nowMs();
    return st.premium && !expired && st.trafficLeft != 0 ? 2 : 1;
}

QStringList Ed3kHosterJoin::hostsOf(const QString& site) const
{
    QStringList out{site};
    for (auto it = m_siteOf.cbegin(); it != m_siteOf.cend(); ++it)
        if (it.value() == site && !out.contains(it.key()))
            out.append(it.key());
    return out;
}

int Ed3kHosterJoin::runningOpens(const QString& site) const
{
    return int(std::ranges::count_if(m_asks, [&](const auto& a) {
        return a.second.kind == ED3K_LINK_OPEN && !a.second.ended && siteOf(QUrl(a.second.url).host().toLower()) == site;
    }) + std::ranges::count_if(m_ownSamples, [&](const auto& s) {
        return siteOf(QUrl(s.second.url).host().toLower()) == site;
    }));
}

bool Ed3kHosterJoin::anyOpenRunning() const
{
    return !m_ownSamples.empty()
        || std::ranges::any_of(m_asks, [](const auto& a) { return a.second.kind == ED3K_LINK_OPEN && !a.second.ended; });
}

QString Ed3kHosterJoin::siteOfOpen(Ed3kResolver::TaskId task) const
{
    const auto site = [this](const QString& url) { return siteOf(QUrl(url).host().toLower()); };
    if (const auto it = m_ownSamples.find(task); it != m_ownSamples.end())
        return site(it->second.url);
    for (const auto* list : {&m_asks, &m_tails})
        if (const auto it = list->find(task); it != list->end())
            return it->second.via.isEmpty() && it->second.kind == ED3K_LINK_OPEN ? site(it->second.url) : QString();
    return {};
}

int Ed3kHosterJoin::streamsAt(const QString& host) const
{
    // the per-hoster cap (off: the global one), like JD's "max downloads per host"
    const int max = m_prefs.maxPerHoster > 0 ? std::clamp(int(m_prefs.maxPerHoster), 1, std::max(1, int(m_prefs.maxStreams)))
                                             : std::max(1, int(m_prefs.maxStreams));
    if (ownTier(host) < 2) {
        // a multi-hoster downloads it: its limit for the hoster, else as premium
        const auto [acc, h] = debridFor(host, 0);
        if (!acc)
            return 1;
        return h->maxDownloads > 0 ? std::min(h->maxDownloads, max) : max;
    }
    const Ed3kHosterAccount* a = accountEntry(host);
    const auto it = m_accountStatus.find(a->host + QLatin1Char('|') + a->user);
    const int jd = it->second.maxDownloads;
    return jd > 0 ? std::min(jd, max) : max;
}

QStringList Ed3kHosterJoin::rankMirrors(const QStringList& urls) const
{
    struct Ranked {
        int offline;
        int tier;
        int unchecked;
        qsizetype index;
    };
    QList<std::pair<Ranked, QString>> ranked;
    for (qsizetype i = 0; i < urls.size(); ++i) {
        const QString& url = urls[i];
        const auto it = m_checks.find(url);
        const LinkCheck* c = it == m_checks.end() ? nullptr : &it->second;
        // the plugin's host once checked: an account is filed under it, not under the URL's
        const QString host = c && !c->host.isEmpty() ? c->host : QUrl(url).host();
        ranked.append({Ranked{c && c->status == LinkStatus::Offline ? 1 : 0, accountTier(host),
                              c && c->status == LinkStatus::Online ? 0 : 1, i},
                       url});
    }
    std::ranges::sort(ranked, [](const auto& a, const auto& b) {
        return std::tuple(a.first.offline, -a.first.tier, a.first.unchecked, a.first.index)
             < std::tuple(b.first.offline, -b.first.tier, b.first.unchecked, b.first.index);
    });
    QStringList out;
    for (const auto& [r, url] : ranked)
        out << url;
    return out;
}

QList<Ed3kHosterJoin::Item> Ed3kHosterJoin::items() const
{
    QList<Item> out;
    for (const auto& [id, e] : m_items)
        if (!e->item.retired)
            out << e->item;
    return out;
}

std::optional<Ed3kHosterJoin::Item> Ed3kHosterJoin::item(quint32 id) const
{
    if (const Entry* e = find(id); e && !e->item.retired)
        return e->item;
    return std::nullopt;
}

QSet<quint32> Ed3kHosterJoin::packagesLoading(bool* all) const
{
    QSet<quint32> ids;
    // was: every package till all folders were listed; a scan again marked finished ones for hours
    *all = metsLoading() && !m_hadIndex && (!m_scanListed || !m_scanUnknown.isEmpty());
    if (!metsLoading() || *all || m_pendingIndex.isEmpty())
        return ids;
    QSet<PackageRef> waiting;
    for (auto it = m_pendingIndex.cbegin(); it != m_pendingIndex.cend(); ++it)
        if (!m_unlisted.contains(it.key()))   // not in this scan: nothing to wait for
            waiting.insert(it.value());
    for (const auto& [id, e] : m_items) {
        const Item& it = e->item;
        if (it.packageId != 0 && !ids.contains(it.packageId) && waiting.contains({it.package, it.destDir}))
            ids.insert(it.packageId);
    }
    return ids;
}

std::optional<std::uint64_t> Ed3kHosterJoin::playFrom(quint32 id, std::uint64_t offset)
{
    Entry* e = find(id);
    if (!e || e->item.retired)
        return std::nullopt;
    const std::uint64_t size = e->item.size;
    if (e->item.state == State::Complete)
        return std::max(offset, size);
    if (size > 0 && offset >= size)
        return offset;
    // rootless: written in file order, hashed as it comes; a tail fetch may hold bytes near
    // the end ahead of it
    if (!e->root && e->item.viaProxy) {
        if (!m_buyer)
            return offset;
        m_buyer->focus(id, offset);
        return m_buyer->heldFrom(id, offset);
    }
    if (!e->root)
        return tailHeld(*e, offset).value_or(std::max(offset, e->item.done));
    std::uint64_t held = offset;
    for (auto b = offset / kBlock * kBlock; b < size && e->have.contains(b); b += kBlock)
        held = std::min(size, b + kBlock);
    if (held >= size || held - offset >= PartFile::kStreamLead)
        return held;
    const std::uint64_t at = held / kBlock * kBlock;
    const bool moved = e->run->focus != at || e->run->focusUntil.hasExpired();
    e->run.edit().focus = at;
    e->run.edit().focusUntil.setRemainingTime(PartFile::kStreamFocusMs);
    if (moved && downloading(*e->root)) {
        if (auto* engine = m_session.engine())
            (void)engine->downloadFocus(m_session.now(), *e->root, at);
        requestBlocks(*e->root);
    }
    return held;
}

QList<Ed3kHosterJoin::SharedLink> Ed3kHosterJoin::sharedLinks(quint32 id) const
{
    if (const Entry* e = find(id))
        return e->shared;
    return {};
}

std::size_t Ed3kHosterJoin::memoryBytes() const
{
    return m_memory.get([this] { return HeapEstimate::total(memoryParts()); });
}

HeapEstimate::Parts Ed3kHosterJoin::memoryParts() const
{
    using namespace HeapEstimate;
    std::size_t rows = 0;
    std::size_t texts = 0;
    std::size_t links = 0;
    std::size_t linkBytes = 0;
    std::size_t running = 0;
    std::size_t runBytes = 0;
    for (const auto& [id, row] : m_items) {
        const Entry& e = *row;
        const Item& i = e.item;
        rows += kHeapNode + sizeof(id) + sizeof(row) + sizeof(e);
        for (const QString* v : {&i.url, &i.host, &i.name, &i.reasonArg, &i.file, &i.rootHex, &i.package,
                                 &i.destDir, &i.metaRelease, &e.key, &e.hash, &e.hashName, &e.unpackedTo})
            texts += of(*v);
        for (const QStringList* v : {&i.mirrors, &i.tried, &i.passwords, &e.sharedOut, &e.heldFiles})
            texts += of(*v);
        links += std::size_t(e.shared.size());
        for (const SharedLink& l : e.shared)
            linkBytes += sizeof(l) + of(l.url);
        runBytes += (e.have.size() + e.writing.size()) * (kHeapNode + sizeof(std::uint64_t));
        if (e.run) {
            ++running;
            runBytes += sizeof(Entry::Transfer) + e.run->blocks.capacity();
        }
    }
    return {{"rows", m_items.size(), rows}, {"their texts", m_items.size(), texts}, {"links", links, linkBytes},
            {"running", running, runBytes}};
}

QHash<QString, Ed3kHosterJoin::LinkFile> Ed3kHosterJoin::linkFiles() const
{
    QHash<QString, LinkFile> out;
    const qint64 now = nowMs();
    const auto dead = [&out](const QString& url) {
        if (LinkFile& f = out[url]; !f.root)
            f.dead = true;
    };
    for (const auto& [id, e] : m_items) {
        const Item& it = e->item;
        if (it.state == State::Gone || (it.state == State::Downloading && it.reason == Reason::Ed3kOnly))
            dead(it.url);
        if (it.state != State::Complete || !e->root || it.unverified)
            continue;
        if (const auto key = m_session.hide().keyOf(*e->root); key && *key == ffi::KeyKind::Anon)
            continue;
        for (const SharedLink& l : e->shared) {
            if (l.offline)
                dead(l.url);
            else if (l.aliasConfirmed && linkLive(l, now))
                out[l.url] = {*e->root, it.size, it.name, isDeleted(*e->root), false};
        }
    }
    return out;
}

// -- Ed3kJoinBase -------------------------------------------------------------

QString Ed3kHosterJoin::downloadName(const ffi::Root& root, const Download& d) const
{
    Q_UNUSED(root)
    const Entry* e = find(idOf(d.owner));
    return e ? e->item.name : QString();
}

std::vector<std::uint64_t> Ed3kHosterJoin::wantedBlocks(const Download& d) const
{
    std::vector<std::uint64_t> out;
    const Entry* e = find(idOf(d.owner));
    if (!e)
        return out;
    for (std::uint64_t off = 0; off < d.size; off += kBlock)
        // paid for at a proxy right now: not asked of peers too
        if (!e->have.contains(off) && !e->writing.contains(off) && !d.outstanding.contains(off)
            && !(e->item.viaProxy && m_buyer && m_buyer->fetching(e->item.id, std::uint32_t(off / Ed3kProxyPlan::kPiece))))
            out.push_back(off);
    // a player streams: the blocks from its first missing one before all else (playFrom)
    if (e->run->focus && !e->run->focusUntil.hasExpired()) {
        const std::uint64_t from = *e->run->focus;
        std::ranges::stable_partition(out, [&](std::uint64_t off) {
            return off >= from && off < from + PartFile::kStreamLead;
        });
    }
    return out;
}

void Ed3kHosterJoin::onFileBlock(const Download& d, const ev::Block& b)
{
    Entry* e = find(idOf(d.owner));
    if (!e || !e->root || e->have.contains(b.offset) || e->writing.contains(b.offset))
        return;
    e->writing.insert(b.offset);
    writeAt(*e, b.offset, bytesOf(std::span{b.data}), [this, off = b.offset, n = b.data.size()](Entry& e) {
        e.writing.erase(off);
        if (!e.have.insert(off).second)
            return;
        e.item.done += n;
        touch(e);
        count(&HosterCounters::peerBytes, n);
        checkComplete(e);
    });
}

bool Ed3kHosterJoin::takeLocalBlock(const Download& d, std::uint64_t offset, std::span<const std::byte> data)
{
    Entry* e = find(idOf(d.owner));
    if (!e || !e->root || e->have.contains(offset) || e->writing.contains(offset))
        return false;
    e->writing.insert(offset);
    writeAt(*e, offset, bytesOf(data), [this, offset, n = data.size()](Entry& e) {
        e.writing.erase(offset);
        if (!e.have.insert(offset).second)
            return;
        e.item.done += n;
        touch(e);   // not counted: neither hoster nor peer bytes
        checkComplete(e);
    });
    return true;
}

void Ed3kHosterJoin::onLocalCopyDone(const Download& d, int blocks)
{
    Entry* e = find(idOf(d.owner));
    if (!e || e->item.retired || e->item.state == State::Complete || !e->root)
        return;
    openAfterCopy(e->item.id, blocks);
}

void Ed3kHosterJoin::openAfterCopy(quint32 id, int blocks)
{
    Entry* e = find(id);
    if (!e || e->item.retired || e->item.state == State::Complete || !e->root)
        return;
    // the copied blocks are still being written: maybe whole once they are
    if (!e->writing.empty()) {
        QTimer::singleShot(kBacklogWaitMs, this, [this, id, blocks] { openAfterCopy(id, blocks); });
        return;
    }
    logInfo(QStringLiteral("%1: %2 block(s) from a local copy, the rest from peers and the link").arg(argStr(e->item.host), argStr(blocks)));
    if (e->item.viaProxy)
        return;
    askOpen(*e);
}

void Ed3kHosterJoin::onBlobFetched(const QString&, int, const ffi::Root&, const QByteArray&)
{
    // no blobs: hoster items are files
}

std::optional<Ed3kJoinBase::FileRead> Ed3kHosterJoin::sharedRead(const Shared& s, std::uint64_t offset, std::uint32_t len) const
{
    // shareDone(): the done file until eMule's shared files take it (releaseShare)
    const Entry* e = find(idOf(s.owner));
    if (!e || e->item.state != State::Complete || e->moving || e->item.file.isEmpty() || !e->item.missing.isEmpty())
        return std::nullopt;
    // the size it was shared with: an edited file is not served as the old blocks (no mtime:
    // a move to incoming across disks need not keep it)
    return FileRead{e->item.file, offset, len, qint64(s.size)};
}

void Ed3kHosterJoin::onDownloadHashes(const Download& d, const ffi::Bytes& blob)
{
    // a link under a known root: the values its blocks were checked against
    if (Entry* e = find(idOf(d.owner)); e && e->item.state != State::Complete)
        e->run.edit().blocks = blob;
}

void Ed3kHosterJoin::onOtherEvent(const ffi::Event& event)
{
    if (const auto* ck = std::get_if<ev::LinkChecked>(&event)) {
        if (const auto p = m_probes.find(ck->link); p != m_probes.end() && p->second.pending)
            probeDone(ck->link, LinkStatus::Online, QString::fromStdString(ck->name), ck->size.value_or(0));
        // §4.1: name and size known, the rootless link is opened
        if (Entry* e = byLink(ck->link); e && !e->root && e->item.state == State::Checking) {
            if (!ck->name.empty())
                e->item.name = safeName(QString::fromStdString(ck->name), kNoName);
            if (ck->size)
                e->item.size = *ck->size;
            // hoster.md §4.1: no record of the link: one of the checksum told
            if (!lookUpHash(*e))
                askOpen(*e);
        }
    } else if (const auto* b = std::get_if<ev::LinkBlock>(&event))
        onLinkBlock(b->link, b->root, b->offset, b->data);
    else if (const auto* u = std::get_if<ev::LinkUnverified>(&event))
        onLinkUnverified(u->link, u->offset, u->data);
    else if (const auto* rl = std::get_if<ev::LinkRootless>(&event))
        onLinkRootless(rl->link, rl->root, rl->size, rl->hashes);
    else if (const auto* en = std::get_if<ev::LinkEnded>(&event)) {
        if (const auto p = m_probes.find(en->link); p != m_probes.end() && p->second.pending) {
            const bool dead = en->code == ED3K_HTTP_GONE || en->code == ED3K_HTTP_SIZE_MISMATCH
                           || en->code == ED3K_HTTP_CORRUPT || en->code == ED3K_HTTP_BAD_SOURCE;
            probeDone(en->link, dead ? LinkStatus::Offline : LinkStatus::Unknown);
        }
        onLinkEnded(en->link, en->code, en->bytes);
    }
    else if (const auto* c = std::get_if<ev::LinkClaim>(&event))
        onLinkClaim(c->link, c->root, c->holds);
    else if (const auto* v = std::get_if<ev::LinkVouched>(&event))
        onLinkVouched(v->link, v->root);
    else if (const auto* l = std::get_if<ev::Links>(&event))
        onPeerLinks(*l);
    else if (const auto* hr = std::get_if<ev::HttpResults>(&event))
        onHttpResults(*hr);
    else if (const auto* af = std::get_if<ev::AliasFound>(&event); af && m_searches.contains(af->search))
        onAliasFound(*af);
    else if (const auto* rf = std::get_if<ev::AliasFound>(&event); rf && m_relooks.contains(rf->search))
        onRelookFound(*rf);
    else if (const auto* d = std::get_if<ev::SetLinksDead>(&event))
        logInfo(QStringLiteral("links of a set member died: %1").arg(QString::fromStdString(d->links)));
}

bool Ed3kHosterJoin::hasOwner(const QString& owner) const
{
    return find(idOf(owner)) != nullptr;
}

void Ed3kHosterJoin::saveOwner(const QString&)
{
    // was: save(): each block of a download rewrote all finished rows (7.5 MB every 5 s)
    if (rowsDue()) {
        save();
        return;
    }
    saveUnfinished();
    if (m_checksSaveAt != 0 && !m_items.empty())
        scheduleSave(ownerOf(m_items.begin()->first), int(std::clamp<qint64>(m_checksSaveAt - nowMs(), 0, m_checksSaveMs)));
}

Ed3kJoinBase::LogCategory Ed3kHosterJoin::logCategory() const
{
    return &lcEmuleHoster;
}

// -- private ------------------------------------------------------------------

Ed3kHosterJoin::Entry* Ed3kHosterJoin::find(quint32 id) const
{
    const auto it = m_items.find(id);
    return it == m_items.end() ? nullptr : it->second.get();
}

Ed3kHosterJoin::Entry* Ed3kHosterJoin::byLink(std::uint64_t link) const
{
    if (link == 0)
        return nullptr;
    for (const auto& [id, e] : m_items)
        if (e->link == link)
            return e.get();
    if (const auto it = m_peerLinks.find(link); it != m_peerLinks.end())
        return find(it->second.item);
    return nullptr;
}

Ed3kHosterJoin::Entry* Ed3kHosterJoin::byRoot(const ffi::Root& root) const
{
    for (const auto& [id, e] : m_items)
        if (e->root && *e->root == root)
            return e.get();
    return nullptr;
}

QString Ed3kHosterJoin::ownerOf(quint32 id)
{
    return QStringLiteral("h%1").arg(id);
}

quint32 Ed3kHosterJoin::idOf(const QString& owner)
{
    return owner.startsWith(QLatin1Char('h')) ? owner.mid(1).toUInt() : 0;
}

void Ed3kHosterJoin::setState(Entry& e, State s, Reason why, const QString& arg)
{
    if (e.item.state == s && e.item.reason == why && e.item.reasonArg == arg)
        return;
    if (e.item.state != s || e.item.reason != why) {
        switch (s) {
        case State::Complete:
            if (why != Reason::Folder) {   // a folder's links are items of their own
                count(&HosterCounters::completed);
                count(&HosterCounters::completedBytes, e.item.size);
                if (e.item.verified)
                    count(&HosterCounters::completedVerified);
            }
            break;
        case State::Failed: count(&HosterCounters::failed); break;
        case State::Gone: count(&HosterCounters::gone); break;
        case State::Waiting:
            if (why == Reason::HosterTimer || why == Reason::HosterQuota || why == Reason::HosterBusy)
                count(&HosterCounters::hosterWaits);
            else if (why == Reason::EndedEarly)
                count(&HosterCounters::retries);
            break;
        default: break;
        }
    }
    e.item.state = s;
    e.item.reason = why;
    e.item.reasonArg = arg;
    e.item.missing.clear();   // noted again by who finds it gone
    if (s != State::Waiting)
        e.item.waitUntil = 0;
    if (s != State::Downloading)
        e.item.speed = 0;
    // a links dialog waits on this item's check
    if (const auto c = m_checks.find(e.item.url); c != m_checks.end() && c->second.status == LinkStatus::Checking)
        if (const auto ic = itemCheck(e.item.url); ic && ic->status != LinkStatus::Checking)
            setCheck(e.item.url, *ic);
    changed(e);
    touch(e);
}

void Ed3kHosterJoin::expandFolder(Entry& e)
{
    // the core's link and every ask of it end: nothing retries the folder as a file meanwhile
    release(e, true);
    e.nextAskAt = 0;
    setState(e, State::Checking);
    Ask x;
    x.item = e.item.id;
    x.url = e.item.url;
    x.kind = ED3K_LINK_EXPAND;
    e.task = m_resolver->expand(e.item.url);
    m_asks[e.task] = x;
}

void Ed3kHosterJoin::expandFailed(Entry& e, const ResolverEvent& ev)
{
    using K = ResolverEvent::Kind;
    e.task = 0;
    if (ev.kind == K::Gone)
        setState(e, State::Gone, Reason::Removed);
    else if (ev.kind == K::Wait)
        retryLater(e, int(std::min<std::uint64_t>(ev.seconds, 24 * 3600)),
                   ev.text == QLatin1StringView("quota") ? Reason::HosterQuota : Reason::HosterBusy);
    else if (ev.code == QLatin1StringView("noPlugin"))
        setState(e, State::NoResolver, Reason::NoPlugin, e.item.host);
    else if (ev.code == QLatin1StringView("private"))
        setState(e, State::Failed, Reason::PrivateAddress, ev.text);
    else
        retryLater(e, 60, Reason::ResolverError, ev.text.isEmpty() ? ev.code : ev.text);
}

void Ed3kHosterJoin::replaceFolder(quint32 id, const QList<ResolverLink>& links)
{
    constexpr int kMaxFolderDepth = 5;   // folders naming each other end there
    Entry* e = find(id);
    // removed, moved or started over meanwhile (that run expands it again)
    if (!e || e->moving || (e->item.state != State::Checking && e->item.state != State::Paused))
        return;
    const Item folder = e->item;
    const int depth = e->folderDepth + 1;
    // inside a package its links stay there; else the packages the plugin names, else the folder's name
    QStringList packages;
    QHash<QString, QList<QStringList>> files;
    QHash<QString, QStringList> passwords;
    QStringList urls;
    HosterFindChoice choice;
    for (const ResolverLink& l : links) {
        const QStringList u = linksIn(l.url);
        if (u.size() != 1 || u.first() == folder.url)
            continue;
        const QString pkg = folder.packageId != 0 || l.package.trimmed().isEmpty() ? QString() : l.package;
        if (!files.contains(pkg)) {
            packages << pkg;
            passwords[pkg] = folder.passwords;
        }
        files[pkg].append(u);
        for (const QString& pw : l.passwords)
            if (!pw.isEmpty() && !passwords[pkg].contains(pw))
                passwords[pkg] << pw;
        urls << u.first();
        if (folder.find != 0)
            choice.links.insert(u.first(), folder.find);
    }
    const auto keep = [&](Entry& kept) {
        setState(kept, State::Complete, Reason::Folder, QString::number(links.size()));
        save();
    };
    if (urls.isEmpty() || depth > kMaxFolderDepth) {
        keep(*e);
        return;
    }
    noteMetaRelease(urls, folder.metaRelease);
    batch([&] {
        QList<quint32> added;
        // before the folder goes: its package may hold nothing else
        for (const QString& pkg : std::as_const(packages))
            added << addMirrored(files[pkg], pkg.isEmpty() ? folder.name : pkg, folder.packageId, passwords[pkg],
                                 folder.keptEntries, folder.state == State::Paused, folder.destDir, choice);
        for (const quint32 a : std::as_const(added)) {
            if (Entry* n = find(a))
                n->folderDepth = depth;
            if (folder.priority != 0)
                setPriority(a, folder.priority);
        }
        logInfo(QStringLiteral("folder %1: %2 link(s), %3 added").arg(argStr(folder.name), argStr(urls.size()), argStr(added.size())));
        e = find(id);
        if (!e)
            return;
        // the list is full: the folder stays, Retry adds the rest
        if (m_items.size() >= std::size_t(m_prefs.maxItems)) {
            QSet<QString> held;
            for (const auto& [i, it] : m_items) {
                held.insert(it->item.url);
                for (const QString& m : it->item.mirrors)
                    held.insert(m);
            }
            if (std::ranges::any_of(urls, [&held](const QString& u) { return !held.contains(u); })) {
                keep(*e);
                return;
            }
        }
        dropEntry(*e, false);
        // a links dialog or the Link Grabber that waits for the folder's check
        if (m_checks.contains(folder.url))
            setCheck(folder.url, LinkCheck{LinkStatus::Online, folder.host, {}, 0, nowMs(), true});
        save();
    });
}

void Ed3kHosterJoin::dropEntry(Entry& e, bool deleteFile)
{
    const quint32 id = e.item.id;
    const bool complete = e.item.state == State::Complete;
    unshareDone(e);   // before its file goes
    // its links are not this node's to vouch for any more
    for (SharedLink& l : e.shared)
        l.offline = true;
    publishShared(e);
    if (e.root)
        endDeleted(*e.root, QStringLiteral("removed by the user"));
    m_aliasPending.erase(id);
    release(e, false);
    if (!complete) {
        removeBlobLater(metPathOf(e));   // in order with a queued save
        if (auto* r = e.run.get())
            r->metSum.clear();
        resetWhole(e);   // its .hash
    }
    if (!complete || deleteFile) {
        // a package folder goes with its last file (rmdir only takes an empty one)
        QStringList rmdirs;
        if (complete && !e.item.package.isEmpty())
            rmdirs << destDirOf(e.item);
        if (complete)
            rmdirs << archiveDirOf(e.item);
        removeFile(e, std::move(rmdirs));
    }
    if (const QString work = workDir(id); slowDisk(work))
        askDisk([work] { return removeDirTree(work); }, [](bool) {});
    else
        removeDirTree(work);
    m_items.erase(id);
    emit itemRemoved(id);
}

void Ed3kHosterJoin::changed(const Entry& e)
{
    if (!e.item.retired)
        emit itemChanged(e.item.id);
}

std::optional<ResolverAccount> Ed3kHosterJoin::accountFor(const QString& host) const
{
    if (const Ed3kHosterAccount* a = accountEntry(host)) {
        ResolverAccount r{a->user, a->password};
        r.state = sessionOf(*a);
        return r;
    }
    return std::nullopt;
}

std::optional<ResolverAccount> Ed3kHosterJoin::openAccount(const Entry& e, const QString& url, Ask& a) const
{
    const bool peer = a.link != e.link;
    const QString host = peer ? QUrl(url).host() : e.item.host;
    a.via.clear();
    a.viaSite.clear();
    // a peer's link goes to its hoster as it is; the item's own may go through a multi-hoster
    if (!peer) {
        const std::uint64_t need = e.item.size > e.item.done ? e.item.size - e.item.done : 0;
        if (const auto [acc, h] = debridFor(host, need); acc) {
            a.via = keyOf(*acc);
            a.viaSite = siteOf(h->domain);
            ResolverAccount r{acc->user.isEmpty() ? QStringLiteral("apikey") : acc->user, acc->password, acc->host};
            r.state = sessionOf(*acc);
            return r;
        }
    }
    return accountFor(host);
}

const DebridHost* Ed3kHosterJoin::debridHostOf(const AccountStatus& st, const QString& host) const
{
    if (host.isEmpty())
        return nullptr;
    const QString h = host.toLower();
    const QString site = siteOf(h);
    for (const DebridHost& d : st.hosts)
        for (const QString& dom : d.domains)
            if (h == dom || h.endsWith(QLatin1Char('.') + dom) || siteOf(dom) == site)
                return &d;
    return nullptr;
}

bool Ed3kHosterJoin::debridUsable(const DebridHost& h, std::uint64_t need)
{
    if (h.status != QLatin1StringView("working") || h.unavailableS > 0 || h.linksLeft == 0 || h.trafficLeft == 0)
        return false;
    // the traffic it charges for the bytes still to come
    return h.trafficLeft < 0 || need == 0 || std::uint64_t(h.trafficLeft) >= need / 100 * std::uint64_t(h.factor);
}

std::pair<const Ed3kHosterAccount*, const DebridHost*> Ed3kHosterJoin::debridFor(const QString& host, std::uint64_t need) const
{
    if (!m_prefs.enabled || !m_prefs.debridEnabled || !m_resolver || !m_resolver->canDebrid() || host.isEmpty())
        return {};
    if (ownTier(host) >= 2)
        return {};   // the hoster's own premium login first, as JD
    const qint64 now = nowMs();
    const auto blocked = [&](const QString& k) {
        const auto it = m_debridBlocks.find(k);
        return it != m_debridBlocks.end() && it->second > now;
    };
    for (const Ed3kHosterAccount& a : m_prefs.debrid) {
        if (a.host.isEmpty() || a.password.isEmpty())
            continue;
        const QString key = keyOf(a);
        const auto it = m_accountStatus.find(key);
        if (it == m_accountStatus.end())
            continue;
        const AccountStatus& st = it->second;
        if (!st.known || !st.valid || !st.multi || st.trafficLeft == 0 || (st.expires > 0 && st.expires * 1000 < now)
            || blocked(key + QStringLiteral("|*")))
            continue;
        const DebridHost* h = debridHostOf(st, host);
        if (!h || blocked(key + QLatin1Char('|') + siteOf(h->domain)) || !debridUsable(*h, need))
            continue;
        return {&a, h};
    }
    return {};
}

bool Ed3kHosterJoin::debridFailed(const Ask& a, const ResolverEvent& ev)
{
    using K = ResolverEvent::Kind;
    if (a.via.isEmpty())
        return false;
    qint64 blockMs = kDebridBlockMs;
    bool whole = false;
    switch (ev.kind) {
    case K::Wait:
        if (ev.text == QLatin1StringView("timer"))
            return false;   // the plugin waits it out itself
        blockMs = std::clamp<qint64>(qint64(ev.seconds) * 1000, 60 * 1000, 24 * 3600 * 1000);
        break;
    case K::Gone:
        break;   // the hoster says so too, or not: asked directly next
    case K::NeedsUser:
        whole = ev.text == QLatin1StringView("login");
        blockMs = whole ? kDebridLongBlockMs : kDebridBlockMs;
        break;
    case K::Failed:
        // bad bytes and private addresses are the file's matter, not the multi-hoster's
        if (ev.code == QLatin1StringView("hash") || ev.code == QLatin1StringView("private"))
            return false;
        whole = ev.code == QLatin1StringView("noPlugin");
        if (whole || ev.code == QLatin1StringView("unsupported"))
            blockMs = kDebridLongBlockMs;
        break;
    default:
        return false;
    }
    const QString key = a.via + QLatin1Char('|') + (whole ? QStringLiteral("*") : a.viaSite);
    m_debridBlocks[key] = nowMs() + blockMs;
    if (whole)
        if (const auto it = m_accountStatus.find(a.via); it != m_accountStatus.end())
            it->second.at = 0;   // asked again on the next refresh
    const QString via = a.via.section(QLatin1Char('|'), 0, 0);
    logWarning(QStringLiteral("hoster: %1 could not download from %2 (%3), skipped %4 for %5 min")
                   .arg(argStr(via), argStr(a.viaSite), argStr(ev.code.isEmpty() ? ev.text : ev.code),
                        argStr(whole ? QStringLiteral("for all hosters") : QStringLiteral("for it")),
                        argStr(blockMs / 60000)));
    return true;
}

void Ed3kHosterJoin::chargeDebrid(const Ask& a, std::uint64_t bytes)
{
    const auto it = m_accountStatus.find(a.via);
    if (it == m_accountStatus.end())
        return;
    for (DebridHost& h : it->second.hosts) {
        if (siteOf(h.domain) != a.viaSite)
            continue;
        if (h.linksLeft > 0)
            --h.linksLeft;
        if (h.trafficLeft > 0)
            h.trafficLeft = std::max<qint64>(0, h.trafficLeft - qint64(bytes / 100 * std::uint64_t(h.factor)));
        return;
    }
}

QList<Ed3kHosterJoin::DebridSummary> Ed3kHosterJoin::debridSummaries() const
{
    QList<DebridSummary> out;
    const qint64 now = nowMs();
    for (const Ed3kHosterAccount& a : m_prefs.debrid) {
        DebridSummary s{a.host, a.user};
        const QString key = keyOf(a);
        if (const auto it = m_accountStatus.find(key); it != m_accountStatus.end() && it->second.known) {
            const AccountStatus& st = it->second;
            s.known = true;
            s.valid = st.valid;
            s.premium = st.premium;
            s.expires = st.expires;
            s.trafficLeft = st.trafficLeft;
            s.trafficMax = st.trafficMax;
            s.unlimited = st.unlimited;
            s.unusable = st.unusable;
            s.checked = st.at / 1000;
            s.hosts = int(st.hosts.size());
            const auto blockedAll = m_debridBlocks.find(key + QStringLiteral("|*"));
            if (blockedAll == m_debridBlocks.end() || blockedAll->second <= now)
                for (const DebridHost& h : st.hosts) {
                    const auto b = m_debridBlocks.find(key + QLatin1Char('|') + siteOf(h.domain));
                    if (debridUsable(h, 0) && (b == m_debridBlocks.end() || b->second <= now))
                        ++s.working;
                }
        }
        out << s;
    }
    return out;
}

const Ed3kHosterAccount* Ed3kHosterJoin::accountEntry(const QString& host) const
{
    if (host.isEmpty())
        return nullptr;
    // same domain, a subdomain, or another domain of the same hoster (its plugin's aliases)
    const QString site = siteOf(host);
    for (const Ed3kHosterAccount& a : m_prefs.accounts)
        if (host == a.host || host.endsWith(QLatin1Char('.') + a.host) || (!a.host.isEmpty() && siteOf(a.host) == site))
            return &a;
    return nullptr;
}

void Ed3kHosterJoin::begin(Entry& e)
{
    if (e.moving)
        return;   // on again once moved (resumeAfterMove)
    // disk unplugged: what is kept stays, Resume once it is back
    // was: only with bytes kept; an unplugged volume fails every write, so no hoster is asked
    if (!e.item.file.isEmpty() && volumeMissing(e.item.file) && failIfTempGone(e))
        return;
    if (e.have.empty() && e.wholeAt == 0) {
        beginWith(e, -1);
        return;
    }
    if (slowDisk(e.item.file)) {
        // nothing runs on while the disk is asked; the tick leaves a Matching one alone
        release(e, true);
        setState(e, State::Matching);
    }
    withPart(e, [this](Entry& e, qint64 size) { beginWith(e, size); });
}

void Ed3kHosterJoin::beginWith(Entry& e, qint64 onDisk)
{
    // verified blocks stay: the item goes on under its root from where it stood
    const bool keep = e.root && !e.have.empty() && onDisk >= 0;
    // rootless: the bytes kept stay too (startRootless hashes them again)
    const bool keepWhole = !e.root && e.wholeAt > 0 && onDisk >= qint64(e.wholeAt);
    release(e, true);
    if (auto* r = e.run.get())
        r->peerTried.clear();
    e.hashType.clear();
    e.hash.clear();
    e.hashLookup = false;
    if (!keep) {
        e.claim.reset();
        e.claimed = false;
        e.claimIdle = false;
        e.hashClaim = false;
        e.have.clear();
        if (!keepWhole)
            resetWhole(e);
        e.item.done = e.wholeAt;
        e.item.verified = false;
        e.item.rootHex.clear();
        e.root.reset();
    }
    // every block held (stopped as the last one landed): done, nothing to ask the hoster for
    if (keep && !e.item.viaProxy && e.item.size > 0 && e.have.size() >= (e.item.size + kBlock - 1) / kBlock) {
        checkComplete(e);
        return;
    }
    if (e.item.viaProxy) {
        beginProxy(e);
        return;
    }
    if (!m_resolver) {
        setState(e, State::NoResolver, Reason::NoResolverBuilt);
        return;
    }
    if (!m_resolver->available()) {
        m_resolver->wantPlugins();   // none shipped: fetched on the first link
        setState(e, State::NoResolver, Reason::ResolverNotReady, m_resolver->unavailableReason());
        return;
    }
    if (!m_session.engine()) {
        setState(e, State::Queued, Reason::WaitingForNode);
        return;
    }
    setState(e, State::Matching);
    m_matches[m_resolver->match(e.item.url)] = e.item.id;
}

void Ed3kHosterJoin::onCodeAsked(Ed3kResolver::TaskId task, const ResolverEvent& ev)
{
    QString host;
    QString user;
    if (const auto it = m_accountChecks.find(task); it != m_accountChecks.end()) {
        host = it->second.host;
        user = it->second.user;
    } else {
        // a download's login: the stored account of that site (key-only logins go as "apikey")
        const QString site = siteOf(ev.host);
        for (const QList<Ed3kHosterAccount>* list : {&m_prefs.accounts, &m_prefs.debrid})
            for (const Ed3kHosterAccount& a : *list)
                if (host.isEmpty() && siteOf(a.host) == site
                    && (a.user == ev.user || (a.user.isEmpty() && ev.user == QLatin1String("apikey")))) {
                    host = a.host;
                    user = a.user;
                }
    }
    if (host.isEmpty()) {
        if (m_resolver)
            m_resolver->answerCode(task, {});
        return;
    }
    const bool shown = std::ranges::any_of(m_codeAsks, [&](const auto& a) { return a.second.host == host && a.second.user == user; });
    m_codeAsks[task] = {host, user, ev};
    logInfo(QStringLiteral("%1 waits for a confirmation code").arg(host));
    // one window per login: the next ask shows when the first is answered
    if (!shown)
        emit accountChecked(host, user, ev);
}

void Ed3kHosterJoin::onMatched(Entry& e, const ResolverEvent& ev)
{
    if (ev.host.isEmpty()) {
        if (m_prefs.enabled && goEd3kOnly(e))
            return;
        setState(e, State::NoResolver, Reason::NoPlugin, e.item.host);
        return;
    }
    // a generic link keeps its site as host: per-site streams, accounts, the GUI's column
    e.item.generic = !ev.generic.isEmpty();
    if (!e.item.generic)
        e.item.host = ev.host;
    else if (e.item.host.isEmpty())
        e.item.host = QUrl(e.item.url).host();
    if (!m_prefs.enabled) {
        // §3: no puzzle, timer or account without the user's switch
        setState(e, State::NeedsUser, Reason::HostersOff);
        return;
    }
    if (autoProxy(e)) {
        e.item.viaProxy = true;
        e.proxyAuto = true;
        beginProxy(e);
        return;
    }
    // blocks held under a root: no lookup, the item goes on under it
    if (e.root && !e.have.empty()) {
        // a claim ed3k users delivered blocks of meanwhile (onRelookFound): still the publisher's word
        // was: no publisher; a false claim failed the user's link for good
        const bool claimed = e.claim && e.claim->root == *e.root && !e.claim->publishers.empty();
        startRooted(e, *e.root, e.item.size, {}, claimed ? std::optional(e.claim->publishers.front()) : std::nullopt);
        return;
    }
    lookUp(e);
}

void Ed3kHosterJoin::lookUp(Entry& e)
{
    // the user's switch or choice: no lookup leaves this node, what was found before is not used either
    if (!finds(e)) {
        startRootless(e);
        return;
    }
    // never published by anyone (vouch): nothing to find, and the ask would name the URL
    if (e.item.generic) {
        startRootless(e);
        return;
    }
    auto* eng = m_session.engine();
    const auto id = ffi::linkId(e.item.url.toStdString());
    // no contacts: nobody to ask, the lookup would only time out
    if (!eng || !id || m_session.contactCount() == 0) {
        if (!startFromFolder(e))
            startRootless(e);
        return;
    }
    const auto search = eng->aliasSearchStart(m_session.now(), "url", std::span<const std::uint8_t>{id->data(), id->size()},
                                              ED3K_REL_SAME);
    if (!search) {
        if (!startFromFolder(e))
            startRootless(e);
        return;
    }
    e.search = *search;
    e.relookAt = nowMs() + m_relookMs;
    m_searches[*search] = e.item.id;
    e.nextAskAt = nowMs() + m_lookupMs;
    setState(e, State::Looking);
}

bool Ed3kHosterJoin::lookUpHash(Entry& e)
{
    // bytes held already go on with the link
    if (!finds(e) || e.hashTried || e.item.generic || e.item.viaProxy || e.wholeAt > 0 || e.hash.isEmpty() || m_session.contactCount() == 0)
        return false;
    auto* eng = m_session.engine();
    const auto id = Ed3kProxyLinkFilter::checksumId(e.hashType + QLatin1Char(':') + e.hash.trimmed().toLower());
    if (!eng || !id)
        return false;
    e.hashTried = true;
    const auto search = eng->aliasSearchStart(m_session.now(), id->first, std::span<const std::uint8_t>{id->second}, ED3K_REL_SAME);
    if (!search)
        return false;
    e.search = *search;
    e.hashLookup = true;
    m_searches[*search] = e.item.id;
    e.nextAskAt = nowMs() + m_lookupMs;
    setState(e, State::Looking);
    return true;
}

void Ed3kHosterJoin::onAliasFound(const ev::AliasFound& found)
{
    const quint32 id = m_searches[found.search];
    m_searches.erase(found.search);
    auto* eng = m_session.engine();
    Entry* e = find(id);
    if (!e || !eng) {
        if (eng)
            (void)eng->aliasSearchEnd(found.search);
        return;
    }
    e->search.reset();
    std::optional<::ed3k::Engine::AliasCandidate> cand;
    if (found.roots > 0)
        if (auto next = eng->aliasSearchNext(found.search); next && *next)
            cand = **next;
    (void)eng->aliasSearchEnd(found.search);
    if (std::exchange(e->hashLookup, false)) {
        e->nextAskAt = 0;
        // the size is known: another one is another file
        if (!cand || (e->item.size > 0 && cand->size != e->item.size)) {
            askOpen(*e);
            return;
        }
        if (e->link)
            (void)eng->linkRemove(e->link);
        e->link = 0;
        e->hashClaim = true;
        e->run.edit().hashPublishers = cand->publishers;
        e->claim = KnownFile{cand->root, cand->size, {}, cand->publishers, true, KnownFile::By::Checksum};
        logInfo(QStringLiteral("%1: the hoster's checksum names a file known in ed3k").arg(e->item.host));
        startRooted(*e, cand->root, cand->size, {}, cand->publishers.empty() ? std::nullopt : std::optional(cand->publishers.front()));
        return;
    }
    if (!cand) {
        if (!startFromFolder(*e))
            startRootless(*e);
        return;
    }
    if (e->item.viaProxy) {
        startProxy(*e, cand->root, cand->size, cand->publishers, cand->sites);
        return;
    }
    // was: startRooted() at once, also over the bytes kept from the link
    startClaimed(*e, KnownFile{cand->root, cand->size, QString::fromStdString(cand->name), cand->publishers, true, KnownFile::By::Same});
}

void Ed3kHosterJoin::startClaimed(Entry& e, KnownFile known)
{
    e.claim = std::move(known);
    // the bytes kept from the link stay, and nobody had the block values a while ago: from the
    // link alone, compared once whole (onLinkRootless)
    if (e.wholeAt > 0 || nowMs() < e.linkAloneUntil) {
        startRootless(e);
        return;
    }
    const KnownFile k = *e.claim;
    startRooted(e, k.root, k.size, k.name, k.publishers.empty() ? std::nullopt : std::optional(k.publishers.front()));
}

void Ed3kHosterJoin::startRooted(Entry& e, const ffi::Root& root, std::uint64_t size, const QString& name,
                                 const std::optional<ffi::Key32>& publisher)
{
    auto* eng = m_session.engine();
    if (!eng)
        return;
    ffi::HttpSource src;
    src.url = e.item.url.toStdString();
    const auto link = eng->linkAddUser(m_session.now(), root, size, src);
    if (!link) {
        logDebug([&]() -> QString { return QStringLiteral("link not added under its root (error %1)").arg(errorName(link.error())); });
        startRootless(e);
        return;
    }
    e.link = *link;
    // a link only the folder's list named: a false claim ends the item, it is not the user's
    // was: result ignored; a banned publisher's root was used, with nobody to blame for it
    if (publisher)
        if (const auto ok = eng->linkClaim(e.link, *publisher, !e.claim || e.claim->ownLink); !ok && ok.error() == ffi::Error::Denied) {
            claimRefused(e);
            return;
        }
    logInfo(QStringLiteral("%1 is known in ed3k, downloading from peers and the link").arg(e.item.host));
    takeRoot(e, root, size, name);
    // #224: the same root on disk here: its blocks first, no hoster wait, captcha or quota;
    // the link only for what it lacks (onLocalCopyDone)
    if (e.have.size() < (size + kBlock - 1) / kBlock && hasLocalCopy(root, ownerOf(e.item.id))) {
        setState(e, State::Downloading);
        if (copyLocal(root))
            return;
    }
    askOpen(e);
}

void Ed3kHosterJoin::takeRoot(Entry& e, const ffi::Root& root, std::uint64_t size, const QString& name)
{
    e.root = root;
    e.claimed = e.claim && e.claim->root == root && !e.item.viaProxy;
    e.item.size = size;
    e.item.verified = true;
    e.item.rootHex = hexOf(root.bytes);
    if (!name.isEmpty())
        e.item.name = safeName(name, kNoName);
    if (e.item.file.isEmpty())
        e.item.file = partPathFor(e);   // its folder made by the writer
    if (e.have.empty()) {
        e.item.done = 0;
        resetWhole(e);   // a root now: blocks are verified one by one
        removeFile(e);
    }
    touch(e);
    openDownload(root, size, ownerOf(e.item.id), 0);
}

bool Ed3kHosterJoin::startFromFolder(Entry& e)
{
    if (!m_knownFile || e.item.viaProxy || e.item.generic)
        return false;
    const auto known = m_knownFile(e.item.url);
    // no publisher to blame: the core would drop the user's link for a false root
    if (!known || known->size == 0 || known->publishers.empty())
        return false;
    logInfo(QStringLiteral("%1: its folder's published list names the file").arg(e.item.host));
    startClaimed(e, *known);
    return true;
}

bool Ed3kHosterJoin::goEd3kOnly(Entry& e, bool linkGone)
{
    auto* eng = m_session.engine();
    // another link first (mirrorDue)
    if (!eng || e.item.viaProxy || !e.item.mirrors.isEmpty())
        return false;
    // was: takeRoot() deleted what a failed link left, a resume would have gone on there
    if (!e.root && !linkGone && e.item.state != State::Gone && (e.wholeAt > 0 || e.item.done > 0))
        return false;
    std::optional<KnownFile> known = e.claim;
    // blocks verified under its root, the claim not saved over a restart
    if (!known && e.root && !e.have.empty())
        known = KnownFile{*e.root, e.item.size, {}, {}, true, KnownFile::By::Same};
    if (!known && m_knownFile && finds(e))
        known = m_knownFile(e.item.url);
    if (!known || known->size == 0 || (e.root && *e.root != known->root))
        return false;
    // nothing of it verified, and its publishers told false things meanwhile
    if (e.have.empty() && !known->publishers.empty()) {
        const auto banned = m_session.bannedPublishers();
        if (std::ranges::all_of(known->publishers, [&banned](const ffi::Key32& k) { return banned.contains(k); }))
            return false;
    }
    if (e.link)
        (void)eng->linkRemove(e.link);
    e.link = 0;
    e.nextAskAt = 0;
    e.streamWait = false;
    e.claim = *known;
    logInfo(QStringLiteral("%1: the link is of no use, but its file is known in ed3k: from ed3k users alone").arg(e.item.host));
    if (!e.root)
        takeRoot(e, known->root, known->size, known->name);
    setState(e, State::Downloading, Reason::Ed3kOnly);
    if (e.have.size() < (e.item.size + kBlock - 1) / kBlock && hasLocalCopy(*e.root, ownerOf(e.item.id)))
        (void)copyLocal(*e.root);
    return true;
}

void Ed3kHosterJoin::claimRefused(Entry& e)
{
    logInfo(QStringLiteral("%1: the root's publisher made a false claim before, not used").arg(e.item.host));
    if (auto* eng = m_session.engine(); eng && e.link)
        (void)eng->linkRemove(e.link);
    e.link = 0;
    e.hashClaim = false;
    if (auto* r = e.run.get())
        r->hashPublishers.clear();
    const auto known = std::exchange(e.claim, std::nullopt);
    if (!known || known->ownLink) {
        startRootless(e);
        return;
    }
    // only that publisher's list named the link
    e.item.mirrors.clear();
    release(e, false);
    setState(e, State::Failed, Reason::NotTheFile);
}

void Ed3kHosterJoin::leaveClaimedRoot(Entry& e)
{
    logInfo(QStringLiteral("%1: nobody in ed3k has the block hashes, downloading from the link alone").arg(e.item.host));
    if (auto* eng = m_session.engine(); eng && e.link)
        (void)eng->linkRemove(e.link);
    e.link = 0;
    forgetRoot(e);
    e.linkAloneUntil = nowMs() + m_relookMs;
    e.hashClaim = false;   // the file is the link's now, its checksum judges the hoster
    startRootless(e);
}

void Ed3kHosterJoin::claimWrong(const QString& url, const KnownFile& known)
{
    if (known.by == KnownFile::By::List) {
        if (m_knownFileWrong)
            m_knownFileWrong(url);
        return;
    }
    logWarning(QStringLiteral("%1: the ALIAS record's root %2 is false, its publisher(s) are ignored")
                   .arg(QUrl(url).host(), hexOf(known.root.bytes).left(16)));
    if (auto* eng = m_session.engine(); eng && !known.publishers.empty())
        (void)eng->aliasBan(m_session.now(), known.publishers);
}

void Ed3kHosterJoin::relook(qint64 now)
{
    auto* eng = m_session.engine();
    if (!eng)
        return;
    // a search the core never ended
    std::erase_if(m_relooks, [&](const auto& r) {
        if (r.second.endAt > now)
            return false;
        (void)eng->aliasSearchEnd(r.first);
        return true;
    });
    if (now < m_nextRelook || !m_prefs.enabled || m_relooks.size() >= kMaxRelooks || m_session.contactCount() == 0)
        return;
    m_nextRelook = now + std::min(kRelookStepMs, m_relookMs);
    Entry* next = nullptr;   // the one waiting longest
    for (auto& [id, ep] : m_items)
        if (Entry& e = *ep; e.relookAt <= now && (!next || e.relookAt < next->relookAt) && finds(e) && relookable(e))
            next = &e;
    if (!next)
        return;
    next->relookAt = now + m_relookMs;
    const auto id = ffi::linkId(next->item.url.toStdString());
    if (!id)
        return;
    if (const auto search = eng->aliasSearchStart(m_session.now(), "url", std::span<const std::uint8_t>{id->data(), id->size()}, ED3K_REL_SAME))
        m_relooks[*search] = Relook{next->item.id, next->item.url, now + m_lookupMs};
}

bool Ed3kHosterJoin::finds(const Entry& e) const
{
    const int own = e.item.find != 0 ? e.item.find : e.item.packageFind;
    return own != 0 ? own > 0 : m_prefs.findOnEd3k;
}

bool Ed3kHosterJoin::relookable(const Entry& e) const
{
    const Item& it = e.item;
    if (it.viaProxy || it.generic || e.root || e.claim || e.search || e.moving || e.settling || e.hashing)
        return false;
    const bool keepsBytes = e.wholeAt > 0 || it.done > 0;   // goEd3kOnly() refuses those: nothing to gain
    switch (it.state) {
    case State::Queued:
        return it.reason != Reason::WaitingForNode && !linkLooksPrivate(it.url);
    case State::Waiting:
    case State::Downloading:
    case State::Gone:
        return !linkLooksPrivate(it.url);
    case State::NoResolver:
        return !keepsBytes && !linkLooksPrivate(it.url);
    case State::NeedsUser:
        return it.reason != Reason::HostersOff && !linkLooksPrivate(it.url);
    case State::Failed:
        // the disk's fault, or the link's file is known to be another one
        return !keepsBytes
               && (it.reason == Reason::EndedEarly || it.reason == Reason::TransferFailed || it.reason == Reason::ResolverError
               || it.reason == Reason::HosterBusy || it.reason == Reason::Busy || it.reason == Reason::HosterSkipped)
               && !linkLooksPrivate(it.url);
    default:
        return false;
    }
}

void Ed3kHosterJoin::onRelookFound(const ev::AliasFound& found)
{
    const Relook r = m_relooks[found.search];
    m_relooks.erase(found.search);
    auto* eng = m_session.engine();
    if (!eng)
        return;
    std::optional<::ed3k::Engine::AliasCandidate> cand;
    if (found.roots > 0)
        if (auto next = eng->aliasSearchNext(found.search); next && *next)
            cand = **next;
    (void)eng->aliasSearchEnd(found.search);
    Entry* e = find(r.item);
    // changed meanwhile: another link, begun anew, whole, or the user's switch
    if (!cand || cand->size == 0 || !e || e->item.url != r.url || !m_prefs.enabled || !finds(*e) || !relookable(*e))
        return;
    logInfo(QStringLiteral("%1: its file is known in ed3k now").arg(e->item.host));
    e->claim = KnownFile{cand->root, cand->size, QString::fromStdString(cand->name), cand->publishers, true, KnownFile::By::Same};
    const Item& it = e->item;
    // the link is of no use: from ed3k users alone
    if (it.state == State::Gone || it.state == State::Failed || (it.state == State::NoResolver && it.reason == Reason::NoPlugin)) {
        if (goEd3kOnly(*e))
            pumpSession();
        else
            e->claim.reset();   // a mirror goes first
        return;
    }
    // it waits with nothing here: ed3k users deliver meanwhile, its turn at the hoster stays.
    // Else the claim is kept for a link that dies, and to compare the whole file with
    const bool asked = std::ranges::any_of(m_asks, [&](const auto& a) { return a.second.item == it.id; });
    if (it.state == State::Downloading || asked || e->sizing || e->resuming || e->wholeAt > 0 || it.done > 0 || nowMs() < e->linkAloneUntil)
        return;
    if (e->link)
        (void)eng->linkRemove(e->link);
    e->link = 0;   // begin() opens it again under the root when it is due
    const KnownFile k = *e->claim;
    takeRoot(*e, k.root, k.size, k.name);
    changed(*e);
    if (hasLocalCopy(k.root, ownerOf(it.id)))
        (void)copyLocal(k.root);
    pumpSession();
}

void Ed3kHosterJoin::forgetRoot(Entry& e)
{
    if (e.root)
        stopDownload(*e.root);
    e.root.reset();
    e.claimed = false;
    e.have.clear();
    resetWhole(e);
    e.item.done = 0;
    e.item.verified = false;
    e.item.rootHex.clear();
    removeFile(e);
}

void Ed3kHosterJoin::startRootless(Entry& e)
{
    if (e.item.viaProxy) {
        startProxy(e, std::nullopt, 0, {});
        return;
    }
    auto* eng = m_session.engine();
    if (!eng)
        return;
    auto link = eng->linkAddRootless(e.item.url.toStdString());
    if (!link && link.error() == ffi::Error::Busy) {
        // was: Failed for good; thousands of queued items fill the core's table (4096 links)
        if (nowMs() >= m_linksFullUntil && freeQuotaLink(e))
            link = eng->linkAddRootless(e.item.url.toStdString());
        if (!link && link.error() == ffi::Error::Busy) {
            waitForLinkRoom(e);
            return;
        }
    }
    if (!link) {
        setState(e, State::Failed, Reason::LinkRefused, errorName(link.error()));
        return;
    }
    e.link = *link;
    if (e.item.file.isEmpty())
        e.item.file = partPathFor(e);
    // slow volume: looked at when the size falls short (below)
    if (e.wholeAt > 0 && !slowDisk(e.item.file) && failIfTempGone(e))
        return;
    // the bytes of an earlier run are hashed again and the link goes on there; else from 0.
    // Its size asked on the writer thread (a stat on a busy disk stalled the core): the
    // open waits meanwhile, as for the rehash
    if (e.wholeAt >= kMinResume) {
        e.sizing = true;
        const quint32 id = e.item.id;
        const std::uint64_t linkId = e.link;
        const QString file = e.item.file;
        m_writer->sizeOf(file, [this, id, linkId, file](qint64 size) {
            Entry* e = find(id);
            if (!e || m_stopping || e->link != linkId || !e->sizing || e->item.file != file)
                return;   // the item let go of the link meanwhile
            if (size < qint64(e->wholeAt) && slowDisk(file))
                withPart(*e, [this](Entry& e, qint64 size) { sized(e, size); });   // the folder may be gone
            else
                sized(*e, size);
        });
    } else {
        startOver(e);
    }
    touch(e);
    // the core gave back a link a links dialog checks: the item goes on from it
    if (const auto p = m_probes.find(*link); p != m_probes.end()) {
        if (p->second.pending) {
            // its check runs: the answer is the item's now
            p->second.adopted = true;
            e.checkFirst = false;
            for (auto& [task, a] : m_asks)
                if (a.link == *link) {
                    a.item = e.item.id;
                    e.task = task;
                }
            setChecking(e);
            return;
        }
        m_probes.erase(p);
    }
    // name and size first; open follows LinkChecked
    if (auto ok = eng->linkAsk(m_session.now(), e.link, ED3K_LINK_CHECK); !ok) {
        // dead in the core since a links dialog's check, which told it once: no second check
        if (const auto c = m_checks.find(e.item.url);
            ok.error() == ffi::Error::Denied && c != m_checks.end() && c->second.status == LinkStatus::Offline) {
            release(e, false);
            setState(e, State::Gone, Reason::Removed);
            return;
        }
        retryLater(e, 15, Reason::Busy);
        return;
    }
    setChecking(e);
}

void Ed3kHosterJoin::sized(Entry& e, qint64 size)
{
    e.sizing = false;
    const bool open = std::exchange(e.openAfterResume, false);
    if (size >= qint64(e.wholeAt))
        resumeRootless(e, size);
    else
        startOver(e);
    if (e.resuming && e.item.state == State::Checking)
        setChecking(e);   // the rehash's percent; the link's check may still run
    touch(e);
    changed(e);
    if (open) {
        if (e.resuming)
            e.openAfterResume = true;   // after the rehash
        else
            askOpen(e);
    }
}

void Ed3kHosterJoin::askOpen(Entry& e)
{
    auto* eng = m_session.engine();
    if (!eng || !e.link)
        return;
    e.streamWait = false;
    if (e.resuming || e.sizing) {
        e.openAfterResume = true;   // the kept bytes are hashed first
        return;
    }
    if (activeStreams() >= int(m_prefs.maxStreams)) {
        if (e.item.state != State::Queued)   // asked again every 5 s: log the first only
            logDebug([&]() -> QString { return QStringLiteral("%1: queued, %2 stream(s) open").arg(argStr(e.item.name), argStr(activeStreams())); });
        e.nextAskAt = nowMs() + 5000;
        e.streamWait = true;
        setState(e, State::Queued);
        return;
    }
    // every stream of its hoster in use: the core is not asked, the tick wakes the queue
    // once one is free (a thousand queued links asked it every 15 s)
    if (const QString site = siteOf(e.item.host); m_fullSites.contains(site) || siteFull(site, e.item.host)) {
        m_fullSites.insert(site, e.item.host);
        queueBusy(e);
        return;
    }
    // JD's priority: a queued item ranked higher takes the free stream, this one next tick
    if (Entry* first = streamTakenBy(e)) {
        first->nextAskAt = nowMs();
        e.nextAskAt = nowMs();   // due next tick
        e.streamWait = true;
        setState(e, State::Queued);
        return;
    }
    // the traffic left, as the hoster counts it: asked before a start, once for many
    if (awaitTraffic(e.item.host)) {
        e.nextAskAt = nowMs() + kTrafficRecheckMs;
        setState(e, State::Queued);
        return;
    }
    // the account's streams at its hoster (1 without a premium one)
    (void)eng->linkStreams(e.link, std::uint32_t(streamsAt(e.item.host)));
    // a rootless link resumes where its hash stands (the core picks the offset); a rooted
    // one after the blocks held from 0
    if (auto ok = eng->linkAsk(m_session.now(), e.link, ED3K_LINK_OPEN, resumeOffset(e)); !ok) {
        if (ok.error() == ffi::Error::Busy) {
            e.run.edit().busyAt = nowMs();   // no higher-ranked waiter it holds back meanwhile
            queueBusy(e);
        } else if (ok.error() == ffi::Error::Denied && m_prefs.enabled && goEd3kOnly(e)) {
            // dead in the core already
        } else if (ok.error() == ffi::Error::Denied) {
            setState(e, State::NeedsUser, Reason::HostersOff);
        } else {
            retryLater(e, 60, Reason::LinkRefused, errorName(ok.error()));
        }
        return;
    }
    m_opening[e.link] = {siteOf(e.item.host), nowMs()};
    setState(e, State::Downloading);
}

void Ed3kHosterJoin::queueBusy(Entry& e)
{
    if (e.item.state != State::Queued)   // asked again until a stream is free: log the first only
        logDebug([&]() -> QString { return QStringLiteral("%1: queued, %2 has no free stream").arg(argStr(e.item.name), argStr(e.item.host)); });
    // the hoster's streams in use: a peer's link elsewhere may go now
    if (tryPeerLink(e))
        return;
    e.nextAskAt = nowMs() + qint64(cappedWait(15)) * 1000;
    e.streamWait = true;
    setState(e, State::Queued);
}

bool Ed3kHosterJoin::siteFull(const QString& site, const QString& host) const
{
    const qint64 now = nowMs();
    const auto siteOfAsk = [this](const Ask& a) {
        const Entry* e = find(a.item);
        return siteOf(e && e->link == a.link ? e->item.host : QUrl(a.url).host());
    };
    int open = 0;
    for (const auto& [task, a] : m_asks)
        open += a.kind == ED3K_LINK_OPEN && !a.ended && siteOfAsk(a) == site;
    for (const auto& [link, a] : m_preparing)
        open += siteOfAsk(a) == site;
    for (const auto& [link, o] : m_opening)
        open += o.site == site && now - o.at < kOpeningMs;
    return open >= streamsAt(host);
}

void Ed3kHosterJoin::wakeFreeSites(qint64 now)
{
    std::erase_if(m_opening, [now](const auto& o) { return now - o.second.at >= kOpeningMs; });
    QSet<QString> freed;
    m_fullSites.removeIf([&](QHash<QString, QString>::iterator it) {
        if (siteFull(it.key(), it.value()))
            return false;
        freed.insert(it.key());
        return true;
    });
    if (freed.isEmpty())
        return;
    for (auto& [id, e] : m_items)   // in list order: the first takes it, the rest see it full again
        if (e->item.state == State::Queued && e->nextAskAt > now && freed.contains(siteOf(e->item.host)))
            e->nextAskAt = now;
}

int Ed3kHosterJoin::activeStreams() const
{
    // m_preparing: opens whose resume bytes are copied first. Was: not counted, resumed items
    // went over the limit while a slow disk copied
    return int(std::ranges::count_if(m_asks, [](const auto& a) { return a.second.kind == ED3K_LINK_OPEN && !a.second.ended; })
               + std::ssize(m_preparing));
}

bool Ed3kHosterJoin::freeQuotaLink(const Entry& e)
{
    auto* eng = m_session.engine();
    if (!eng)
        return false;
    const qint64 now = nowMs();
    const QString site = siteOf(e.item.host);
    Entry* last = nullptr;
    for (const auto& [id, w] : m_items)
        if (w->link && w->item.state == State::Waiting && w->item.reason == Reason::HosterQuota
            && w->nextAskAt > (last ? last->nextAskAt : now + kLongWaitMs)
            && !w->root && w->have.empty() && w->wholeAt == 0 && !m_probes.contains(w->link) && siteOf(w->item.host) != site)
            last = w.get();
    if (!last)
        return false;
    (void)eng->linkRemove(last->link);
    last->link = 0;
    return true;
}

void Ed3kHosterJoin::waitForLinkRoom(Entry& e)
{
    const qint64 now = nowMs();
    if (now >= m_linksFullUntil) {
        m_linksFullUntil = now + kLinkRoomMs;
        logDebug([&]() -> QString { return QStringLiteral("%1: the core's link table is full, waits for room").arg(e.item.host); });
    }
    e.nextAskAt = now + kLinkRoomMs + qint64(e.item.id % kLinkRoomSpreadS) * 1000;
    setState(e, State::Waiting, Reason::Busy);
    e.item.waitUntil = e.nextAskAt;
}

void Ed3kHosterJoin::listStreamWaiters()
{
    m_streamWaiters.clear();
    for (const auto& [id, e] : m_items)
        if (e->streamWait && e->item.state == State::Queued)
            m_streamWaiters.push_back(id);
    // stable: list order within a priority, as JD's sortActivationRequests
    std::ranges::stable_sort(m_streamWaiters, std::greater{}, [this](quint32 id) {
        const Entry* e = find(id);
        return e ? e->item.effectivePriority() : kMinPriority - 1;
    });
}

Ed3kHosterJoin::Entry* Ed3kHosterJoin::streamTakenBy(const Entry& e)
{
    const int prio = e.item.effectivePriority();
    const QString site = siteOf(e.item.host);
    const int free = int(m_prefs.maxStreams) - activeStreams();
    const qint64 now = nowMs();
    int ahead = 0;
    for (const quint32 id : m_streamWaiters) {
        Entry* w = find(id);
        if (!w || w == &e || !w->streamWait || w->item.state != State::Queued || !w->link)
            continue;   // started, paused or gone since the tick listed it
        if (w->item.effectivePriority() <= prio)
            break;   // highest first: none after it ranks above @p e
        if (w->resuming || w->sizing || now - w->run->busyAt < qint64(cappedWait(15)) * 1000)
            continue;   // could not take it now
        const QString wSite = siteOf(w->item.host);
        if (m_fullSites.contains(wSite) || siteFull(wSite, w->item.host))
            continue;
        // the same hoster's stream, or every free one is wanted by higher ones
        if (wSite == site || ++ahead >= free)
            return w;
    }
    return nullptr;
}

void Ed3kHosterJoin::onResolve(const ev::LinkResolve& r)
{
    Entry* e = byLink(r.link);
    m_opening.erase(r.link);   // counted as an ask from here
    const QString url = QString::fromStdString(r.url);
    if (!m_resolver || !m_resolver->available()) {
        answer(r.link, ED3K_RESOLVER_NO_RESOLVER);
        return;
    }
    // a link a links dialog checks: the check only, with the account of its hoster
    if (const auto p = m_probes.find(r.link); !e && p != m_probes.end()) {
        if (r.ask != ED3K_LINK_CHECK) {
            answer(r.link, ED3K_RESOLVER_FAILED);
            return;
        }
        Ask a;
        a.link = r.link;
        a.kind = r.ask;
        a.url = url;
        const auto account = accountFor(p->second.host);
        // a recheck of a shared link waits behind what the user asked for
        m_asks[p->second.item ? m_resolver->check(url, account) : m_resolver->checkFirst(url, account)] = a;
        return;
    }
    // a link of a peer for a root that is not ours: nobody here writes its bytes
    if (!e) {
        answer(r.link, ED3K_RESOLVER_NO_RESOLVER);
        return;
    }
    // a peer's link: its own host, for the account
    const bool peer = r.link != e->link;
    const std::optional<ResolverAccount> account = accountFor(peer ? QUrl(url).host() : e->item.host);
    Ask a;
    a.link = r.link;
    a.item = e->item.id;
    a.kind = r.ask;
    a.url = url;
    Ed3kResolver::TaskId task = 0;
    switch (r.ask) {
    case ED3K_LINK_CHECK:
        task = !peer && std::exchange(e->checkFirst, false) ? m_resolver->checkFirst(url, account) : m_resolver->check(url, account);
        break;
    case ED3K_LINK_EXPAND:
        task = m_resolver->expand(url);
        break;
    case ED3K_LINK_OPEN: {
        a.dir = QDir(workDir(e->item.id)).filePath(QStringLiteral("jd-%1").arg(r.link));
        const bool slowDir = slowDisk(a.dir);   // made by prefill() then
        if (!slowDir) {
            removeDirTree(a.dir);
            QDir().mkpath(a.dir);
        }
        // resume: r.offset bytes are here already (rootless: what the core hashed; rooted: the
        // blocks held from 0); JD goes on from its part file when the hoster lets it
        const auto pl = m_peerLinks.find(r.link);
        const bool fromStart = pl == m_peerLinks.end() || pl->second.offset == 0;
        // slow volume: a file too short fails in prefill(), the link starts over the same way
        const bool resumes = r.offset >= kMinResume && fromStart
                             && (slowDisk(e->item.file) || QFileInfo(e->item.file).size() >= qint64(r.offset));
        if (resumes || slowDir) {
            prefill(a, e->item.file, resumes ? r.offset : 0);
            return;
        }
        task = m_resolver->open(url, openAccount(*e, url, a), a.dir, 0);
        break;
    }
    default:
        answer(r.link, ED3K_RESOLVER_FAILED);
        return;
    }
    e->task = task;
    m_asks[task] = a;
}

void Ed3kHosterJoin::onResolverEvent(Ed3kResolver::TaskId task, const ResolverEvent& ev)
{
    using K = ResolverEvent::Kind;
    // the hoster proxy's tasks (and the ed3k helpers'): their own handlers answer them
    if (std::ranges::any_of(m_foreignTasks, [task](const auto& f) { return f.second(task); }))
        return;
    if (ev.kind == K::PuzzleEnd) {
        if (const auto it = m_puzzles.find(ev.puzzle); it != m_puzzles.end()) {
            if (Entry* e = find(it->second.item); e && e->item.state == State::Puzzle)
                setState(*e, State::Downloading);
            m_puzzles.erase(it);
        }
        emit puzzleEnded(ev.puzzle);
        return;
    }
    // first: a tail fetch never asks the user (a code, a puzzle)
    if (m_tails.contains(task)) {
        onTailEvent(task, ev);
        return;
    }
    if (m_ownSamples.contains(task)) {
        onOwnEvent(task, ev);
        return;
    }
    if (ev.isFinal())
        m_codeAsks.erase(task);
    if (ev.kind == K::Code && m_proxyChecks.contains(task)) {
        m_resolver->answerCode(task, {});
        return;
    }
    if (ev.kind == K::Code) {
        onCodeAsked(task, ev);
        return;
    }
    if (ev.kind == K::Puzzle && (m_directChecks.contains(task) || m_proxyChecks.contains(task))) {
        // a links dialog's check never asks the user: skipped, it ends as unknown
        m_resolver->answerPuzzle(ev.puzzle, {});
        return;
    }
    if (ev.kind == K::Puzzle) {
        quint32 id = 0;
        if (const auto it = m_asks.find(task); it != m_asks.end()) {
            id = it->second.item;
            // a links dialog's check never asks the user: skipped, it ends as unknown
            if (id == 0 && m_probes.contains(it->second.link)) {
                if (m_resolver)
                    m_resolver->answerPuzzle(ev.puzzle, {});
                return;
            }
        }
        Entry* e = find(id);
        const QString site = siteOf(!ev.host.isEmpty() ? ev.host : e ? e->item.host : QString());
        // the user skips this hoster's puzzles: not shown, ends as HosterSkipped
        if (isSkippedSite(site)) {
            if (m_resolver)
                m_resolver->answerPuzzle(ev.puzzle, {});
            return;
        }
        if (e)
            setState(*e, State::Puzzle);
        m_puzzles[ev.puzzle] = {id, site};
        count(&HosterCounters::puzzlesAsked);
        QString user;
        if (const auto c = m_accountChecks.find(task); c != m_accountChecks.end())
            user = c->second.user;
        emit puzzleAsked(id, ev.puzzle, ev.image, ev.host, ev.text, ev.timeoutS, ev.page, user);
        return;
    }
    if (ev.kind == K::Matched)
        learnSites(ev.sites);
    if (const auto it = m_siteQueries.find(task); it != m_siteQueries.end()) {
        const QString host = siteOf(it->second);
        m_siteQueries.erase(it);
        if (ev.kind == K::Sites && !ev.sites.isEmpty())
            learnSites(ev.sites);
        else if (ev.kind == K::Sites || ev.code != QLatin1String("unavailable"))
            m_siteOf.insert(host, host);   // no hoster plugin (or an old resolver): not asked again
        return;
    }
    if (const auto it = m_proxyChecks.find(task); it != m_proxyChecks.end()) {
        const ProxyCheck c = it->second;
        if (ev.isFinal())
            m_proxyChecks.erase(it);
        if (ev.kind == K::Found)
            onProxyCheck(c.id, c.url, ev);
        return;
    }
    if (m_directChecks.contains(task)) {
        if (ev.isFinal())
            directCheckDone(task, &ev);
        return;
    }
    if (const auto it = m_probeMatches.find(task); it != m_probeMatches.end()) {
        const QString url = it->second;
        m_probeMatches.erase(it);
        if (ev.kind == K::Matched && !ev.host.isEmpty()) {
            // before the rechecks (item set): those may be hundreds
            const auto at = std::ranges::find_if(m_probeQueue, [](const QueuedProbe& q) { return q.item != 0; });
            m_probeQueue.insert(at, QueuedProbe{url, ev.host, nowMs()});
            pumpProbes();
        } else {
            setCheck(url, LinkCheck{LinkStatus::Unknown, {}, {}, 0, nowMs()});
        }
        return;
    }
    if (const auto it = m_matches.find(task); it != m_matches.end()) {
        const quint32 id = it->second;
        m_matches.erase(it);
        Entry* e = find(id);
        if (!e)
            return;
        if (ev.kind == K::Matched)
            onMatched(*e, ev);
        else
            setState(*e, State::NoResolver, Reason::ResolverNotReady, m_resolver ? m_resolver->unavailableReason() : QString());
        pumpSession();
        return;
    }
    if (const auto it = m_containerAsks.find(task); it != m_containerAsks.end()) {
        if (!ev.isFinal())
            return;
        const ContainerAsk c = it->second;
        m_containerAsks.erase(it);
        QFile::remove(c.path);
        QDir().rmdir(QFileInfo(c.path).path());   // containers/, once the last one is read
        if (ev.kind == K::Links && !ev.links.isEmpty()) {
            logInfo(QStringLiteral("container %1: %2 link(s)").arg(argStr(c.fileName), argStr(ev.links.size())));
            QStringList urls;
            for (const ResolverLink& l : ev.links)
                urls << l.url;
            noteMetaRelease(urls, c.release);
            emit containerOpened(c.token, c.fileName, ev.links, {}, {});
        } else {
            const QString code = ev.kind == K::Links ? QStringLiteral("invalid")
                                 : ev.code.isEmpty()  ? QStringLiteral("failed")
                                                      : ev.code;
            logWarning(QStringLiteral("container %1: %2 %3").arg(c.fileName, code, ev.text));
            emit containerOpened(c.token, c.fileName, {}, code, ev.text);
        }
        return;
    }
    if (const auto it = m_cnlAsks.find(task); it != m_cnlAsks.end()) {
        if (!ev.isFinal())
            return;
        const CnlAsk a = std::move(it->second);
        m_cnlAsks.erase(it);
        QList<ResolverLink> links = a.plain;
        if (ev.kind == K::Links) {
            for (ResolverLink l : ev.links) {
                if (l.package.isEmpty())
                    l.package = a.package;
                if (l.passwords.isEmpty())
                    l.passwords = a.passwords;
                links.append(l);
            }
        }
        if (ev.kind == K::Links && !ev.links.isEmpty()) {
            logInfo(QStringLiteral("Click'n'Load: %1 link(s) decrypted").arg(ev.links.size()));
            emit clickNLoadOpened(a.token, a.source, links, {}, {});
            return;
        }
        // nothing decrypted: a wrong key, or links no plugin takes
        const QString code = ev.kind == K::Links || ev.kind == K::Gone ? QStringLiteral("invalid")
                             : ev.code.isEmpty()                         ? QStringLiteral("failed")
                                                                         : ev.code;
        logWarning(QStringLiteral("Click'n'Load: %1 %2").arg(code, ev.text));
        emit clickNLoadOpened(a.token, a.source, links, links.isEmpty() ? code : QString(), ev.text);
        return;
    }
    if (const auto it = m_accountChecks.find(task); it != m_accountChecks.end()) {
        // JD tells no total (max = left, e.g. an older plugin): the login's 24 h peak stands in;
        // the answer passes here once more, then with max > left
        if (ev.kind == K::Account && ev.valid && !ev.unlimited && ev.trafficLeft >= 0 && m_trafficPeak) {
            const qint64 peak = m_trafficPeak(it->second.host, it->second.user, ev.trafficLeft);
            if (ev.trafficMax <= ev.trafficLeft && peak > ev.trafficLeft) {
                ResolverEvent peaked = ev;
                peaked.trafficMax = peak;
                onResolverEvent(task, peaked);
                return;
            }
        }
        const QString host = it->second.host;
        const QString user = it->second.user;
        const QString password = it->second.password;
        // a browser login waits for the user: the check goes on
        if (ev.kind == K::Login) {
            logInfo(QStringLiteral("%1 waits for a browser login").arg(host));
            emit accountChecked(host, user, ev);
            return;
        }
        // its captcha is being solved, may take minutes
        if (!ev.isFinal()) {
            if (ev.kind == K::Status && ev.text == QLatin1StringView("puzzle")) {
                it->second.captcha = true;
                emit accountChecked(host, user, ev);
            }
            return;
        }
        m_accountChecks.erase(it);
        AccountStatus& st = m_accountStatus[host + QLatin1Char('|') + user];
        // a check that got no answer (hoster down, timeout) says nothing of the login
        // was: any failed one cleared it, with its premium, until the next check
        const QString failure = ev.kind == K::Account ? QString() : ev.code.isEmpty() ? QStringLiteral("failed") : ev.code;
        if (!failure.isEmpty() && failure != QLatin1StringView("login") && st.known && st.checkedPassword == password
            && nowMs() - st.at < kKeepAccountMs) {
            st.error = failure;
            st.failedAt = nowMs();
            emit accountChecked(host, user, ev);
            return;
        }
        const QByteArray state = st.state;   // a failed check keeps the session it had
        const QString statePassword = st.password;
        st = AccountStatus{};
        st.at = nowMs();
        st.state = state;
        st.password = statePassword;
        if (ev.kind != K::Account) {
            st.error = failure;
            st.failedAt = st.at;
        }
        if (ev.kind == K::Account) {
            st.known = true;
            st.checkedPassword = password;
            st.valid = ev.valid;
            st.premium = ev.premium;
            st.expires = ev.expires;
            st.trafficLeft = ev.trafficLeft;
            st.trafficMax = ev.trafficMax;
            st.noRefill = ev.noRefill;
            st.unlimited = ev.unlimited;
            st.unusable = ev.unusable;
            st.maxDownloads = ev.maxDownloads;
            st.multi = ev.multi;
            st.hosts = ev.hosts;
            if (!ev.state.isEmpty()) {
                st.state = ev.state;
                st.password = password;
            }
            if (st.multi)
                logInfo(QStringLiteral("%1 downloads %2 hosters").arg(argStr(host), argStr(st.hosts.size())));
        }
        emit accountChecked(host, user, ev);
        // a stored login's new session survives a restart (no browser login again);
        // a free/expired account logged in too (RD: else captcha + mail code each start)
        if (const Ed3kHosterAccount* a = storedLogin(host, user);
            a && loggedIn(st.valid, st.unusable) && !st.state.isEmpty() && a->password == password && a->session != st.state)
            emit sessionSaved(host, user, st.state);
        return;
    }
    const auto it = m_asks.find(task);
    if (it == m_asks.end())
        return;
    Ask& a = it->second;
    Entry* e = find(a.item);
    const auto final = [this, task] { m_asks.erase(task); };
    // what the core is told when no stream is open
    const auto fail = [&](std::uint32_t kind, std::optional<std::uint64_t> value = std::nullopt) {
        if (a.opened)
            endStream(task, true);
        else
            answer(a.link, kind, {}, value);
    };
    const QString viaHost = a.via.section(QLatin1Char('|'), 0, 0);
    // a multi-hoster failed: soon again, through another one or the hoster itself; no try counted
    if (ev.isFinal() && debridFailed(a, ev)) {
        fail(ED3K_RESOLVER_WAIT, kDebridRetryS);
        if (e && a.link == e->link) {
            e->nextAskAt = nowMs() + kDebridRetryS * 1000;
            setState(*e, State::Waiting, Reason::DebridFailed, viaHost);
            e->item.waitUntil = e->nextAskAt;
        }
        final();
        pumpSession();
        return;
    }

    // expandFolder(): the core holds no link that would end
    if (e && !a.link && a.kind == ED3K_LINK_EXPAND && ev.kind != K::Links && ev.kind != K::NeedsUser
        && (ev.isFinal() || ev.kind == K::Wait)) {
        if (!ev.isFinal() && m_resolver)
            m_resolver->cancel(task);
        final();
        expandFailed(*e, ev);
        pumpSession();
        return;
    }

    switch (ev.kind) {
    case K::Found:
        if (e) {
            if (!ev.name.isEmpty() && !e->item.verified)
                e->item.name = safeName(ev.name, kNoName);
            if (ev.size && !e->item.verified)
                e->item.size = ev.size;
            if (!ev.hash.isEmpty() && a.link == e->link) {
                e->hashType = ev.hashType;
                e->hash = ev.hash;
            }
            changed(*e);
        }
        answer(a.link, ED3K_RESOLVER_CHECKED, ev.name, ev.size ? std::optional<std::uint64_t>(ev.size) : std::nullopt);
        final();
        break;
    case K::Folder:
        // a folder link: its links take its place (replaceFolder), as in JD
        // no failure: the core counts those, two an hour per link, and would refuse the next ask
        if (!e && m_probes.contains(a.link)) {
            probeDone(a.link, LinkStatus::Online, {}, 0, true);
            answer(a.link, ED3K_RESOLVER_CHECKED);
        } else if (e && m_resolver && a.link == e->link && e->have.empty()) {
            expandFolder(*e);   // ends this ask and the core's link, a is gone
            break;
        } else {
            answer(a.link, ED3K_RESOLVER_FAILED);   // a peer's link, or one blocks came from: those named a file
        }
        final();
        break;
    case K::Links: {
        QStringList urls;
        for (const ResolverLink& l : ev.links)
            urls << l.url;
        if (a.link)
            answer(a.link, ED3K_RESOLVER_EXPANDED, urls.join(QLatin1Char('\n')));
        if (e) {
            count(&HosterCounters::foldersExpanded);
            // out of the resolver's event: the new items ask it at once
            QMetaObject::invokeMethod(
                this, [this, id = e->item.id, links = ev.links] { replaceFolder(id, links); }, Qt::QueuedConnection);
        }
        final();
        break;
    }
    case K::Status:
        // the host the bytes come from: its country is the site's flag
        if (!ev.host.isEmpty() && !a.url.isEmpty())
            emit downloadServer(viaHost.isEmpty() ? QUrl(a.url).host() : viaHost, ev.host);
        // the step before bytes flow, for the status column; a peer's link keeps its own reason
        if (e && e->task == task && e->item.reason != Reason::PeerLink
            && (e->item.state == State::Downloading
                || (e->item.state == State::Waiting && e->item.reason == Reason::HosterTimer)
                || (e->item.state == State::Puzzle && ev.text != QLatin1StringView("puzzle")))) {
            if (ev.text == QLatin1StringView("transfer"))
                viaHost.isEmpty() ? setState(*e, State::Downloading) : setState(*e, State::Downloading, Reason::ViaDebrid, viaHost);
            else
                setState(*e, State::Downloading, Reason::HosterStep, ev.text);
        }
        break;
    case K::Progress:
        a.onDisk = std::max(a.onDisk, ev.bytes);
        if (!ev.path.isEmpty())
            a.path = ev.path;
        if (e) {
            if (ev.total && !e->item.verified && !e->item.size)
                e->item.size = ev.total;
            e->item.muxed = ev.muxed;
            if (e->item.state != State::Downloading && e->item.state != State::Puzzle)
                viaHost.isEmpty() ? setState(*e, State::Downloading) : setState(*e, State::Downloading, Reason::ViaDebrid, viaHost);
        }
        if (!opened(a, ev))
            break;
        feed(task);
        break;
    case K::Wait:
        if (ev.text == QLatin1StringView("timer")) {
            // JD waits out the hoster's timer itself
            if (e) {
                e->item.waitUntil = nowMs() + qint64(ev.seconds) * 1000;
                setState(*e, State::Waiting, Reason::HosterTimer);
                changed(*e);
            }
            break;
        }
        fail(ED3K_RESOLVER_WAIT, ev.seconds);
        // the core holds the link until then and tells nothing more
        if (!e && m_probes.contains(a.link))
            probeDone(a.link, LinkStatus::Unknown);
        if (e && a.link == e->peerLink) {
            e->peerLink = 0;
            e->run.edit().peerTried.insert(a.link);
            if (!tryPeerLink(*e) && e->link)
                retryLater(*e, 30, Reason::EndedEarly);
        } else if (e) {
            retryLater(*e, int(std::min<std::uint64_t>(ev.seconds, 24 * 3600)),
                       ev.text == QLatin1StringView("quota") ? Reason::HosterQuota : Reason::HosterBusy);
            if (ownLinkStuck(*e))
                tryPeerLink(*e);
        }
        final();
        break;
    case K::Done:
        a.done = true;
        a.onDisk = ev.size;
        if (!a.via.isEmpty())
            chargeDebrid(a, ev.size);
        // the plugin may learn the checksum only while downloading
        if (e && !ev.hash.isEmpty() && a.link == e->link) {
            e->hashType = ev.hashType;
            e->hash = ev.hash;
        }
        if (!ev.path.isEmpty())
            a.path = ev.path;
        if (!opened(a, ev)) {
            // an old resolver that tells no start: the bytes are the whole file
            ResolverEvent whole = ev;
            whole.from = 0;
            (void)opened(a, whole);
        }
        feed(task);
        break;
    case K::Gone:
        fail(ED3K_RESOLVER_GONE);
        final();
        break;
    case K::NeedsUser:
        fail(ED3K_RESOLVER_NEEDS_USER);
        if (e) {
            Reason why = Reason::NeedsBrowserPuzzle;
            QString arg;
            if (ev.text == QLatin1StringView("login")) {
                why = Reason::NeedsLogin;
            } else if (ev.text == QLatin1StringView("skipped")) {
                arg = siteOf(e->item.host);
                why = isSkippedSite(arg) ? Reason::HosterSkipped : Reason::PuzzleSkipped;
                if (why == Reason::PuzzleSkipped)
                    arg.clear();
            } else if (ev.text == QLatin1StringView("wrong")) {
                why = Reason::PuzzleWrong;
            } else if (!m_prefs.askPuzzles) {
                why = Reason::PuzzlesOff;   // no solver asked: not a browser puzzle for sure
            }
            setState(*e, State::NeedsUser, why, arg);
        }
        final();
        break;
    case K::Failed:
        fail(ev.code == QLatin1StringView("noPlugin") ? ED3K_RESOLVER_NO_RESOLVER : ED3K_RESOLVER_FAILED);
        // the resolver's own checksum check failed: a rootless file's bytes are bad (a rooted
        // one's blocks were verified under the root, only the stream is retried)
        if (e && ev.code == QLatin1StringView("hash") && !e->root)
            dropBadFile(*e, ev.text);
        else if (e && ev.code == QLatin1StringView("private")) {
            // no retry: it stays private; released, so the core's link end finds no item
            release(*e, false);
            setState(*e, State::Failed, Reason::PrivateAddress, ev.text);
        }
        else if (e && ev.code == QLatin1StringView("ffmpeg"))   // HLS/DASH and no ffmpeg came: not in a minute
            retryLater(*e, 30 * 60, Reason::ResolverError, QStringLiteral("ffmpeg: %1").arg(ev.text));
        else if (e && ev.code != QLatin1StringView("noPlugin"))
            retryLater(*e, 60, Reason::ResolverError, ev.text.isEmpty() ? ev.code : ev.text);
        final();
        break;
    case K::Cancelled:
        fail(ED3K_RESOLVER_FAILED);
        final();
        break;
    default:
        break;
    }
    pumpSession();
}

void Ed3kHosterJoin::answer(std::uint64_t link, std::uint32_t kind, const QString& text, std::optional<std::uint64_t> value)
{
    auto* eng = m_session.engine();
    if (!eng || !link)
        return;
    if (auto ok = eng->linkAnswer(m_session.now(), link, kind, text.toStdString(), value); !ok)
        logDebug([&]() -> QString { return QStringLiteral("link answer %1 not taken (error %2)").arg(kind).arg(errorName(ok.error())); });
}

void Ed3kHosterJoin::prefill(Ask a, const QString& from, std::uint64_t offset)
{
    const std::uint64_t link = a.link;
    const QString to = QDir(a.dir).filePath(QStringLiteral("data.part"));
    a.have = offset;
    const QString dir = slowDisk(a.dir) ? a.dir : QString();
    m_preparing[link] = std::move(a);
    QPointer<Ed3kHosterJoin> self(this);
    QThreadPool::globalInstance()->start([self, link, from, to, offset, dir] {
        if (!dir.isEmpty()) {
            removeDirTree(dir);
            QDir().mkpath(dir);
        }
        const bool ok = offset == 0 || copyPrefix(from, to, offset);
        if (!ok)
            QFile::remove(to);
        QMetaObject::invokeMethod(
            QCoreApplication::instance(), [self, link, ok] {
                if (self)
                    self->prefilled(link, ok);
            },
            Qt::QueuedConnection);
    });
}

void Ed3kHosterJoin::prefilled(std::uint64_t link, bool ok)
{
    auto node = m_preparing.extract(link);
    if (node.empty())
        return;   // the item let go of it meanwhile
    Ask a = std::move(node.mapped());
    if (!ok) {
        logDebug([&]() -> QString { return QStringLiteral("cannot copy %1 bytes to resume, the link starts over").arg(a.have); });
        a.have = 0;
    }
    openTask(std::move(a));
}

void Ed3kHosterJoin::openTask(Ask a)
{
    Entry* e = find(a.item);
    if (!e || !m_resolver || !m_resolver->available()) {
        dropAskDir(a.dir);
        answer(a.link, ED3K_RESOLVER_NO_RESOLVER);
        return;
    }
    const auto account = openAccount(*e, a.url, a);
    const auto task = m_resolver->open(a.url, account, a.dir, a.have);
    e->task = task;
    m_asks[task] = std::move(a);
}

bool Ed3kHosterJoin::opened(Ask& a, const ResolverEvent& ev)
{
    if (a.opened)
        return true;
    if (a.have > 0) {
        // the resolver tells once whether the hoster resumed
        if (!ev.from)
            return false;
        const std::uint64_t from = *ev.from >= a.have ? a.have : 0;
        if (from == 0)
            if (Entry* e = find(a.item); e && !e->root) {
                e->item.done = 0;   // rootless: hashed again from 0
                resetWhole(*e);
                touch(*e);
            }
        a.fed = from;
    } else if (a.onDisk == 0 && ev.kind != ResolverEvent::Kind::Done) {
        return false;
    }
    a.opened = true;
    answer(a.link, ED3K_RESOLVER_OPENED, {}, a.fed);
    return true;
}

void Ed3kHosterJoin::startOver(Entry& e)
{
    e.resuming = false;   // a rehash of an earlier link let go of is void
    e.sizing = false;
    e.openAfterResume = false;
    if (auto* r = e.run.get())
        r->resumeProgress.reset();
    removeFile(e);
    resetWhole(e);
    e.item.done = 0;
    dropKeptHash(e);
}

void Ed3kHosterJoin::resumeRootless(Entry& e, qint64 size)
{
    e.resuming = false;
    e.openAfterResume = false;
    if (auto* r = e.run.get())
        r->resumeProgress.reset();
    auto* eng = m_session.engine();
    // the core's own hash state of these bytes, kept when the link was let go: no read
    Entry::Transfer& run = e.run.edit();
    const QByteArray kept = std::exchange(run.keptHash, {});
    const std::uint64_t keptAt = std::exchange(run.keptAt, 0);
    const QString keptUrl = std::exchange(run.keptUrl, {});
    if (eng && !kept.isEmpty() && keptUrl == e.item.url && keptAt <= e.wholeAt && size >= qint64(keptAt)) {
        if (auto at = eng->linkResume(e.link, std::as_bytes(std::span{kept.constData(), std::size_t(kept.size())}))) {
            logInfo(QStringLiteral("%1: goes on at %2 of the bytes kept, hash state kept").arg(argStr(e.item.host), argStr(*at)));
            e.wholeAt = *at;
            e.item.done = *at;
            return;
        }
    }
    e.resuming = true;
    e.run.edit().resumeProgress = std::make_shared<std::atomic<int>>(0);
    const quint32 id = e.item.id;
    const std::uint64_t link = e.link;
    checkpointInBackground(e.item.file, e.wholeAt, [this, id, link](std::optional<HashCheckpoint> cp) {
        Entry* e = find(id);
        if (!e || e->link != link || !e->resuming)
            return;   // the item let go of the link meanwhile
        e->resuming = false;
        if (auto* r = e->run.get())
            r->resumeProgress.reset();
        auto* eng = m_session.engine();
        std::optional<std::uint64_t> at;
        if (cp && eng)
            if (auto r = eng->linkResume(link, std::as_bytes(std::span{cp->blob.constData(), std::size_t(cp->blob.size())})))
                at = *r;
        if (at) {
            logInfo(QStringLiteral("%1: goes on at %2 of the bytes kept").arg(argStr(e->item.host), argStr(*at)));
            e->wholeAt = *at;
            e->item.done = *at;
        }
        const auto goOn = [this](Entry& e) {
            if (e.item.state == State::Checking && e.item.reason == Reason::HashingKept)
                setState(e, State::Checking);   // the link's check may still run
            touch(e);
            changed(e);
            if (std::exchange(e.openAfterResume, false))
                askOpen(e);
        };
        if (at) {
            goOn(*e);
            return;
        }
        // unplugged meanwhile: the bytes stay
        e->sizing = true;   // no open yet
        withPart(*e, [this, goOn](Entry& e, qint64) {
            e.sizing = false;
            logWarning(QStringLiteral("%1: the bytes kept cannot be taken up, the link starts over").arg(e.item.host));
            removeFile(e);
            resetWhole(e);
            e.item.done = 0;
            goOn(e);
        });
    }, e.run->resumeProgress);
}

void Ed3kHosterJoin::setChecking(Entry& e)
{
    if (e.resuming)
        setState(e, State::Checking, Reason::HashingKept, QString::number(resumePercent(e)));
    else
        setState(e, State::Checking);
}

int Ed3kHosterJoin::resumePercent(const Entry& e)
{
    return e.run->resumeProgress ? e.run->resumeProgress->load(std::memory_order_relaxed) / 10 : 0;
}

void Ed3kHosterJoin::keepHash(Entry& e, bool keepFile)
{
    auto* eng = m_session.engine();
    if (!keepFile || e.root || e.item.state == State::Complete) {
        dropKeptHash(e);
        return;
    }
    if (!e.link || !eng)
        return;   // no link (begin() releases first): what was kept stays
    dropKeptHash(e);
    // was: none at all once the core had hashed past what was written (writes still queued,
    // events not handled yet), up to kWholeKeepStep read again
    auto cp = eng->linkCheckpoint(e.link, e.item.done);
    if (!cp || cp->offset < kMinResume)
        return;
    const auto b = cp->blob.bytes();
    e.run.edit().keptHash = QByteArray(reinterpret_cast<const char*>(b.data()), qsizetype(b.size()));
    e.run.edit().keptAt = cp->offset;
    e.run.edit().keptUrl = e.item.url;
    if (e.run->keptAt > e.wholeAt) {
        e.wholeAt = e.run->keptAt;   // begin() resumes from at least there
        touch(e);
    }
}

void Ed3kHosterJoin::dropKeptHash(Entry& e)
{
    if (auto* r = e.run.get()) {
        r->keptHash.clear();
        r->keptAt = 0;
        r->keptUrl.clear();
    }
}

void Ed3kHosterJoin::resetWhole(Entry& e)
{
    e.wholeAt = 0;
    dropKeptHash(e);
    auto* r = e.run.get();
    if (!r)
        return;
    r->candHash.clear();
    r->candAt = 0;
    if (std::exchange(r->savedAt, 0) > 0 && !e.item.file.isEmpty()) {
        removeBlobLater(hashPathOf(e.item.file));   // in order with its saves, off the main thread
    }
}

void Ed3kHosterJoin::saveHashState(Entry& e, qint64 now)
{
    const qint64 delayMs = qint64(m_prefs.hashSaveDelay) * 1000;
    if (e.root || e.item.viaProxy || delayMs <= 0 || e.item.file.isEmpty() || e.item.state == State::Complete) {
        if (auto* r = e.run.get())
            r->candHash.clear();
        return;
    }
    if (e.moving)
        return;   // its .hash goes along when done
    // old enough: its bytes reached the disk by now (JD instead fsyncs the part, then writes
    // its .jdresume: BytesMappedFile::flushed() force(true))
    if (!e.run->candHash.isEmpty() && now - e.run->candTakenMs >= delayMs) {
        writeHashState(e, e.item.url, e.run->candAt, e.run->candHash);
        e.run.edit().candHash.clear();
        e.run.edit().candAt = 0;
    }
    auto* eng = m_session.engine();
    if (!e.run->candHash.isEmpty() || e.item.state != State::Downloading || !e.link || e.resuming || e.sizing || !eng || now < e.run->nextSampleMs)
        return;
    e.run.edit().nextSampleMs = now + kHashSampleMs;
    // only what was written: the core may be ahead (writes queued, events not handled yet)
    auto cp = eng->linkCheckpoint(e.link, e.item.done);
    if (!cp || cp->offset < kMinResume || cp->offset <= e.run->savedAt)
        return;
    const auto b = cp->blob.bytes();
    e.run.edit().candHash = QByteArray(reinterpret_cast<const char*>(b.data()), qsizetype(b.size()));
    e.run.edit().candAt = cp->offset;
    e.run.edit().candTakenMs = now;
}

void Ed3kHosterJoin::saveKeptHash(Entry& e)
{
    // unplugged: the writer would make the folder anew
    if (e.root || e.item.viaProxy || m_prefs.hashSaveDelay <= 0 || e.moving || !e.item.missing.isEmpty()
        || e.item.file.isEmpty() || e.item.state == State::Complete || e.run->keptHash.isEmpty() || e.run->keptAt <= e.run->savedAt)
        return;
    writeHashState(e, e.run->keptUrl, e.run->keptAt, e.run->keptHash);
    e.run.edit().candHash.clear();
    e.run.edit().candAt = 0;
}

void Ed3kHosterJoin::writeHashState(Entry& e, const QString& url, std::uint64_t at, const QByteArray& blob)
{
    QByteArray out;
    QDataStream ds(&out, QIODevice::WriteOnly);
    ds.setVersion(QDataStream::Qt_6_0);
    ds << kHashFileMagic << url << quint64(at) << blob;
    // only once the part holds those bytes; that stat on the writer thread (a busy disk
    // stalled the core). Skipped: the state saved before stays, loadHashState checks it
    const QString part = e.item.file;
    const qint64 need = qint64(at);
    // before the .met files queued: lost, the whole part is read again
    BackgroundFileWriter::instance().writeFirst(hashPathOf(part), out, [part, need](const QString& p, const QByteArray& bytes) {
        if (QFileInfo(part).size() < need)
            return true;
        QDir().mkpath(QFileInfo(p).absolutePath());
        return writeBlob(p, std::as_bytes(std::span{bytes.constData(), std::size_t(bytes.size())}));
    });
    e.run.edit().savedAt = at;
}

void Ed3kHosterJoin::loadHashState(Entry& e)
{
    const QString path = hashPathOf(e.item.file);
    const QByteArray raw = readBlob(path);
    if (raw.isEmpty())
        return;
    QDataStream ds(raw);
    ds.setVersion(QDataStream::Qt_6_0);
    quint32 magic = 0;
    QString url;
    quint64 at = 0;
    QByteArray blob;
    ds >> magic >> url >> at >> blob;
    if (ds.status() != QDataStream::Ok || magic != kHashFileMagic || url != e.item.url || blob.isEmpty()
        || at < kMinResume || QFileInfo(e.item.file).size() < qint64(at)) {
        logHosterWarning(QStringLiteral("hoster: %1: the saved hash state does not fit, the bytes kept are hashed again").arg(path));
        QFile::remove(path);
        return;
    }
    e.run.edit().keptHash = blob;
    e.run.edit().keptAt = at;
    e.run.edit().keptUrl = url;
    e.run.edit().savedAt = at;
    e.wholeAt = std::max(e.wholeAt, std::uint64_t(at));
}

std::uint64_t Ed3kHosterJoin::resumeOffset(const Entry& e) const
{
    if (!e.root || e.item.size == 0)
        return 0;   // rootless: the core picks where its hash stands
    std::uint64_t off = 0;
    while (off < e.item.size && e.have.contains(off))
        off += kBlock;
    return off >= e.item.size || off < kMinResume ? 0 : off;
}

void Ed3kHosterJoin::feed(Ed3kResolver::TaskId task)
{
    const auto it = m_asks.find(task);
    if (it == m_asks.end())
        return;
    Ask& a = it->second;
    if (a.reading || a.ended || !a.opened || a.backlogged)
        return;
    if (a.fed >= a.onDisk) {
        if (a.done)
            endStream(task, false);
        return;
    }
    // the disk is behind with the item's writes: the core gets more once it caught up
    if (const Entry* e = find(a.item); e && writesBehind(*e)) {
        a.backlogged = true;
        QTimer::singleShot(kBacklogWaitMs, this, [this, task] {
            if (const auto at = m_asks.find(task); at != m_asks.end()) {
                at->second.backlogged = false;
                feed(task);
            }
        });
        return;
    }
    a.reading = true;
    const auto len = std::uint32_t(std::min<std::uint64_t>(kFeedChunk, a.onDisk - a.fed));
    readInBackground(ownerOf(a.item) + QStringLiteral("-feed"), {FileRead{a.path, a.fed, len}},
                     [this, task](ReadResults r) { fed(task, r.empty() ? std::nullopt : std::move(r.front())); });
}

void Ed3kHosterJoin::fed(Ed3kResolver::TaskId task, std::optional<QByteArray> data)
{
    const auto it = m_asks.find(task);
    if (it == m_asks.end())
        return;
    Ask& a = it->second;
    a.reading = false;
    if (a.ended)
        return;
    if (!data) {
        if (!rereadLater(a)) {
            logWarning(QStringLiteral("cannot read the resolver's file %1").arg(a.path));
            endStream(task, true);
            return;
        }
        QTimer::singleShot(kReadRetryMs, this, [this, task] { feed(task); });
        return;
    }
    a.readFailures = 0;
    auto* eng = m_session.engine();
    if (!eng) {
        endStream(task, true);
        return;
    }
    if (auto ok = eng->linkData(m_session.now(), a.link, spanOf(*data)); !ok) {
        logDebug([&]() -> QString { return QStringLiteral("link data not taken (error %1)").arg(errorName(ok.error())); });
        a.ended = true;
        if (m_resolver)
            m_resolver->cancel(task);
        pumpSession();
        return;
    }
    a.fed += std::uint64_t(data->size());
    pumpSession();
    feed(task);
}

void Ed3kHosterJoin::endStream(Ed3kResolver::TaskId task, bool broken)
{
    const auto it = m_asks.find(task);
    if (it == m_asks.end())
        return;
    Ask& a = it->second;
    if (a.ended)
        return;
    a.ended = true;
    if (auto* eng = m_session.engine(); eng && a.opened)
        (void)eng->linkEnd(m_session.now(), a.link, broken);
    if (broken && m_resolver)
        m_resolver->cancel(task);
    dropAskDir(a.dir);
    m_asks.erase(it);
    pumpSession();
}

void Ed3kHosterJoin::onLinkBlock(std::uint64_t link, const ffi::Root& root, std::uint64_t offset, const ffi::Bytes& data)
{
    Entry* e = byLink(link);
    if (!e)
        e = byRoot(root);
    if (!e || !e->root || *e->root != root || e->have.contains(offset) || e->writing.contains(offset))
        return;
    if (link == e->link)
        e->claimed = false;   // the core checked it: the link holds this file
    e->writing.insert(offset);
    writeAt(*e, offset, bytesOf(std::span{data}), [this, offset, n = data.size()](Entry& e) {
        e.writing.erase(offset);
        if (!e.have.insert(offset).second)
            return;
        e.item.done += n;
        touch(e);
        count(&HosterCounters::hosterBytes, n);
        checkComplete(e);
    });
}

void Ed3kHosterJoin::onLinkUnverified(std::uint64_t link, std::uint64_t offset, const ffi::Bytes& data)
{
    Entry* e = byLink(link);
    if (!e || e->root)
        return;
    writeAt(*e, offset, bytesOf(std::span{data}), [this, end = offset + data.size()](Entry& e) {
        if (e.root)
            return;   // whole meanwhile (onLinkRootless): done is the size
        if (end > e.item.done) {
            count(&HosterCounters::hosterBytes, end - e.item.done);
            e.item.done = end;
        }
        // written (with the OS): a restart goes on from here, in steps
        if (const std::uint64_t kept = e.item.done / kWholeKeepStep * kWholeKeepStep; kept > e.wholeAt) {
            e.wholeAt = kept;
            touch(e);
        }
    });
}

void Ed3kHosterJoin::onLinkRootless(std::uint64_t link, const ffi::Root& root, std::uint64_t size, ffi::Bytes blocks)
{
    Entry* e = byLink(link);
    if (!e)
        return;
    // the list was not proven by a block on the way (nobody had the values): now the whole file does
    if (const auto known = std::exchange(e->claim, std::nullopt); known && known->root != root) {
        // told a checksum: nobody is blamed before the file has it (hashChecked), the hoster may
        // have delivered a broken one
        if (known->ownLink && !e->hash.isEmpty() && digestKnown(e->hashType))
            e->claim = known;
        else
            claimWrong(e->item.url, *known);
        if (!known->ownLink) {
            // only that list named the link: what it delivers is nothing the user asked for
            release(*e, false);
            setState(*e, State::Failed, Reason::NotTheFile);
            pumpSession();
            return;
        }
    }
    e->root = root;
    e->claimed = false;
    e->run.edit().blocks = std::move(blocks);
    e->item.rootHex = hexOf(root.bytes);
    e->item.size = size;
    e->item.done = size;
    logInfo(QStringLiteral("%1: downloaded whole, root %2").arg(e->item.host, e->item.rootHex.left(16)));
    // its Vouched follows once finish() let go of the link
    m_rootlessDone[link] = e->item.id;
    if (!checkHash(*e))
        finish(*e);
}

void Ed3kHosterJoin::onLinkEnded(std::uint64_t link, std::uint32_t code, std::uint64_t bytes)
{
    Entry* e = byLink(link);
    if (const auto it = m_peerLinks.find(link); it != m_peerLinks.end()) {
        // a peer's link (the core tells the peer how it went): the next one, else the own
        if (!e || e->item.state == State::Complete || e->settling || e->claimCheckUntil != 0)
            return;
        if (e->peerLink == link)
            e->peerLink = 0;
        if (code != ED3K_HTTP_OK)
            e->run.edit().peerTried.insert(link);
        logDebug([&]() -> QString { return QStringLiteral("%1: a peer's link ended, code %2, %3 bytes").arg(argStr(e->item.host), argStr(code), argStr(bytes)); });
        if (tryPeerLink(*e))
            return;
        if (e->link)
            retryLater(*e, 30, Reason::EndedEarly);
        else if (e->item.state == State::Downloading && !goEd3kOnly(*e))
            setState(*e, State::Gone, Reason::Removed);
        pumpSession();
        return;
    }
    // complete, or whole: its checksum checked (checkHash), its last writes landing (finish)
    if (!e || e->item.state == State::Complete || e->hashing || e->settling || e->claimCheckUntil != 0)
        return;
    logDebug([&]() -> QString { return QStringLiteral("%1: link ended, code %2, %3 bytes").arg(argStr(e->item.host), argStr(code), argStr(bytes)); });
    switch (code) {
    case ED3K_HTTP_OK:
        // the stream ended before the file was complete: open it again
        if (e->item.state != State::Complete) {
            // a listed root, but no block could be checked: ed3k gets until the retry
            e->claimIdle = e->claim && e->root && e->have.empty() && e->writing.empty();
            retryLater(*e, 30, Reason::EndedEarly);
        }
        break;
    case ED3K_HTTP_GONE:
        // under a root a peer's link can stand in for the own one, which is dropped
        if (e->root && tryPeerLink(*e)) {
            if (auto* eng = m_session.engine())
                (void)eng->linkRemove(e->link);
            e->link = 0;
            break;
        }
        if (goEd3kOnly(*e, /*linkGone=*/true))
            break;
        release(*e, false);
        setState(*e, State::Gone, Reason::Removed);
        break;
    case ED3K_HTTP_NO_RESOLVER:
        if (tryPeerLink(*e) || goEd3kOnly(*e))
            break;
        setState(*e, State::NoResolver, Reason::NoPlugin, e->item.host);
        break;
    case ED3K_HTTP_NEEDS_USER:
        if (tryPeerLink(*e))
            break;
        if (e->item.state != State::NeedsUser)
            setState(*e, State::NeedsUser,
                     m_prefs.enabled ? Reason::Blocked : Reason::HostersOff);
        break;
    case ED3K_HTTP_CORRUPT:
    case ED3K_HTTP_SIZE_MISMATCH:
        // a size proves nothing yet: the link alone, compared once whole
        if (code == ED3K_HTTP_SIZE_MISMATCH && e->claim && e->claim->ownLink && e->root) {
            leaveClaimedRoot(*e);
            break;
        }
        release(*e, false);
        setState(*e, State::Failed,
                 code == ED3K_HTTP_CORRUPT ? Reason::NotTheFile : Reason::OtherSize);
        break;
    default:
        // a wait the resolver told (quota, busy) is the better time
        if (e->item.state != State::Waiting)
            retryLater(*e, 60, Reason::TransferFailed);
    }
    pumpSession();
}

void Ed3kHosterJoin::onLinkClaim(std::uint64_t link, const ffi::Root& root, bool holds)
{
    Entry* e = byLink(link);
    if (!e)
        return;
    if (holds) {
        e->claimed = false;
        logInfo(QStringLiteral("%1: the first block from the link holds under the root").arg(e->item.host));
        return;
    }
    // §4: a false claim; the core goes on with the link as one without a root
    // (one only the folder's list named: it drops the link, LinkEnded says CORRUPT)
    // was: its warning here; now claimWrong()
    forgetRoot(*e);
    e->hashClaim = false;
    if (auto* r = e->run.get())
        r->hashPublishers.clear();
    const auto known = std::exchange(e->claim, std::nullopt);
    if (!known)
        logWarning(QStringLiteral("%1: the ALIAS record's root %2 is false").arg(e->item.host, hexOf(root.bytes).left(16)));
    if (known) {
        claimWrong(e->item.url, *known);
        if (!known->ownLink)
            e->item.mirrors.clear();   // named by the same list
    }
    if (!known || known->ownLink) {
        // was: nothing opened the link again, the item stood in Downloading. Over from the start
        // without that root: its publisher is ignored now, name and size come from the hoster
        release(*e, false);
        e->nextAskAt = nowMs();
        setState(*e, State::Queued);
    }
    touch(*e);
    changed(*e);
}

void Ed3kHosterJoin::onLinkVouched(std::uint64_t link, const ffi::Root& root)
{
    Entry* e = byLink(link);
    // a rootless link vouches once the file is whole, after the item let go of the link
    bool fromRootless = false;
    if (const auto d = m_rootlessDone.find(link); !e && d != m_rootlessDone.end()) {
        e = find(d->second);
        fromRootless = true;
    }
    m_rootlessDone.erase(link);
    if (!e)
        e = byRoot(root);
    if (!e)
        return;
    // hoster.md §4.1: ALIAS SAME requires whole-file confirmation (rootless whole fetch,
    // all blocks verified from whole-file plain link, or >=128-bit hoster checksum match)
    auto* eng = m_session.engine();
    const bool engineConfirmed = eng && eng->linkCanPublishSame(link).value_or(false);
    const bool confirmed = fromRootless || engineConfirmed || !e->hashName.isEmpty();
    // nothing vouched before the hoster's checksum matched
    if (e->hashing) {
        e->run.edit().heldVouch = Entry::HeldVouch{link, root, confirmed};
        return;
    }
    vouch(*e, link, root, confirmed);
}

void Ed3kHosterJoin::vouch(Entry& ent, std::uint64_t link, const ffi::Root& root, bool aliasConfirmed)
{
    Entry* e = &ent;
    // §4.1: the own link, or a peer's blocks from it verified under the root (§4 publisher)
    const auto peer = m_peerLinks.find(link);
    const QString url = peer != m_peerLinks.end() ? peer->second.url : e->item.url;
    // the own generic link is not vouched for: it may carry a private token; the root stays
    if (peer == m_peerLinks.end() && e->item.generic) {
        if (!e->root) {
            e->root = root;
            touch(*e);
        }
        return;
    }
    if (url.isEmpty())
        return;
    if (auto it = std::ranges::find_if(e->shared, [&url](const SharedLink& l) { return l.url == url; });
        it != e->shared.end()) {
        if (aliasConfirmed && !it->aliasConfirmed) {
            it->aliasConfirmed = true;
            touch(*e);
            if (e->item.state == State::Complete)
                publishShared(*e);
        }
        return;
    }
    SharedLink l;
    l.url = url;
    l.checkedAt = nowMs();   // the vouch is the freshest check there is
    l.aliasConfirmed = aliasConfirmed;
    // own link first
    if (peer == m_peerLinks.end())
        e->shared.prepend(l);
    else
        e->shared.append(l);
    if (!e->root)
        e->root = root;
    touch(*e);
    publishShared(*e);
}

void Ed3kHosterJoin::onPeerLinks(const ev::Links& links)
{
    Entry* e = byRoot(links.root);
    if (!e || !m_prefs.fromPeers || e->item.state == State::Complete)
        return;
    for (const auto& [id, src] : links.links)
        m_peerLinks[id] = PeerLink{e->item.id, src.offset, QString::fromStdString(src.url)};
    logDebug([&]() -> QString { return QStringLiteral("%1 hoster link(s) from peers for %2").arg(argStr(links.links.size()), argStr(e->item.name)); });
    if (ownLinkStuck(*e))
        tryPeerLink(*e);
}

bool Ed3kHosterJoin::ownLinkStuck(const Entry& e)
{
    switch (e.item.state) {
    case State::NeedsUser:
    case State::NoResolver:
        return e.item.reason != Reason::HostersOff;
    case State::Downloading:
        return e.item.reason == Reason::Ed3kOnly;
    case State::Queued:
        return e.item.reason == Reason::None;   // one stream per hoster
    case State::Waiting:
        return e.item.waitUntil - nowMs() > kLongWaitMs;
    default:
        return false;
    }
}

bool Ed3kHosterJoin::mirrorDue(const Item& it)
{
    if (it.viaProxy)
        return false;   // its own retries; see proxyMirrorDue()
    switch (it.state) {
    case State::Gone:
        return true;
    case State::NoResolver:
        return it.reason == Reason::NoPlugin;
    case State::Failed:
        // the local disk: another hoster does not help
        return it.reason != Reason::WriteFailed && it.reason != Reason::MoveFailed;
    case State::NeedsUser:
        return it.reason == Reason::NeedsLogin || it.reason == Reason::NeedsBrowserPuzzle
            || it.reason == Reason::Blocked || it.reason == Reason::PuzzleSkipped || it.reason == Reason::PuzzleWrong
            || it.reason == Reason::HosterSkipped || it.reason == Reason::PuzzlesOff;
    case State::Waiting:
        return it.waitUntil - nowMs() > kLongWaitMs;
    default:
        return false;
    }
}

void Ed3kHosterJoin::nextMirror(Entry& e)
{
    release(e, true);
    e.item.tried << e.item.url;
    e.item.url = e.item.mirrors.takeFirst();
    e.item.host = QUrl(e.item.url).host();
    ++e.item.mirrorNo;
    e.tries = 0;
    e.nextAskAt = 0;
    resetWhole(e);   // another link: its bytes are not hashed on top of these
    if (e.item.viaProxy)
        e.proxy = {};   // nothing was bought for the last link (proxyMirrorDue)
    logInfo(QStringLiteral("trying mirror %1 at %2").arg(e.item.mirrorNo + 1).arg(e.item.host));
    begin(e);
    touch(e);
}

bool Ed3kHosterJoin::tryPeerLink(Entry& e)
{
    auto* eng = m_session.engine();
    // §3: only with the user's switch; verified under the root, so only for a rooted item
    if (!eng || !m_prefs.enabled || !m_prefs.fromPeers || !e.root || e.peerLink || !m_resolver || !m_resolver->available())
        return false;
    if (activeStreams() >= int(m_prefs.maxStreams))
        return false;
    for (const auto& [link, p] : m_peerLinks) {
        if (p.item != e.item.id || e.run->peerTried.contains(link))
            continue;
        const std::uint64_t offset = p.offset == 0 ? resumeOffset(e) : 0;
        (void)eng->linkStreams(link, std::uint32_t(streamsAt(QUrl(p.url).host())));
        if (auto ok = eng->linkAsk(m_session.now(), link, ED3K_LINK_OPEN, offset); !ok) {
            if (ok.error() != ffi::Error::Busy)
                e.run.edit().peerTried.insert(link);
            continue;
        }
        e.peerLink = link;
        e.nextAskAt = 0;
        count(&HosterCounters::peerLinksUsed);
        logInfo(QStringLiteral("%1: trying a link a peer named (%2)").arg(e.item.host, QUrl(p.url).host()));
        setState(e, State::Downloading, Reason::PeerLink, QUrl(p.url).host());
        return true;
    }
    return false;
}

void Ed3kHosterJoin::writeAt(Entry& e, std::uint64_t offset, QByteArray data, std::function<void(Entry&)> then)
{
    const quint32 id = e.item.id;
    const std::uint64_t gen = e.writeGen;
    const QString path = e.item.file;
    m_writer->write(path, offset, std::move(data), [this, id, gen, path, then = std::move(then)](const QString& error) {
        Entry* e = find(id);
        // let go of meanwhile (a pause, a restart, a move): that run's writes are void
        if (!e || e->writeGen != gen || e->item.file != path)
            return;
        if (!error.isEmpty()) {
            logWarning(QStringLiteral("cannot write %1: %2").arg(path, error));
            if (m_stopping)
                return;   // not counted: fetched again
            release(*e, true);
            setState(*e, State::Failed, Reason::WriteFailed, error);
            noteStorageLater(*e);   // unplugged: on again once it is back
            return;
        }
        if (then)
            then(*e);
    });
}

void Ed3kHosterJoin::dropWrites(Entry& e, bool wait)
{
    if (wait && !e.item.file.isEmpty()) {
        // the core stops: nobody moves or reads the file next. Was: 10-40 s here for one
        // write or close on a cloud mount, with every other save behind it
        // (nor at a node restart after a settings save, on another drive than the config's)
        if (m_stopping && (shuttingDown() || !stopWaitsFor(e.item.file)))
            m_writer->dropQueued(e.item.file);
        else
            m_writer->discard(e.item.file);
    }
    ++e.writeGen;
    e.writing.clear();
    e.settling = false;
    // a tail fetch writes into the file too
    std::vector<Ed3kResolver::TaskId> tails;
    for (const auto& [task, a] : m_tails)
        if (a.item == e.item.id)
            tails.push_back(task);
    for (const auto task : tails)
        endTail(task, true);
}

void Ed3kHosterJoin::settleWrites(Entry& e)
{
    if (!e.item.file.isEmpty())
        m_writer->flush(e.item.file);
}

void Ed3kHosterJoin::landWritesAtStop()
{
    const std::uint64_t bytes = m_writer->queuedBytes();
    if (bytes == 0)
        return;
    QElapsedTimer took;
    took.start();
    for (auto& [id, e] : m_items)
        if (!e->item.file.isEmpty() && m_writer->queuedBytes(e->item.file) > 0)
            m_writer->flush(e->item.file);
    // their done() calls wait in this object's event queue: run now, release() voids them
    QCoreApplication::sendPostedEvents(this, QEvent::MetaCall);
    logInfo(QStringLiteral("%1 KiB of queued block writes kept at shutdown (%2 ms)")
                .arg(argStr((bytes + 1023) / 1024), argStr(took.elapsed())));
}

bool Ed3kHosterJoin::afterWrites(Entry& e, std::function<void(Entry&)> next)
{
    if (e.item.file.isEmpty())
        return false;
    const quint32 id = e.item.id;
    const std::uint64_t gen = e.writeGen;
    // dropWrites() meanwhile (pause, remove, a restart): void
    return m_writer->whenWritten(e.item.file, [this, id, gen, next = std::move(next)](const QString&) {
        // stopping: stop() lets go of it as it stands, the next start goes on
        if (Entry* e = find(id); e && e->writeGen == gen && !m_stopping)
            next(*e);
    });
}

void Ed3kHosterJoin::removeFile(Entry& e, QStringList rmdirs)
{
    // unlinked on the writer thread after a write under way, no wait (stalled the core)
    if (!e.item.file.isEmpty())
        m_writer->remove(e.item.file, std::move(rmdirs));
    dropWrites(e, false);
}

bool Ed3kHosterJoin::writesBehind(const Entry& e) const
{
    if (e.item.file.isEmpty())
        return false;
    if (m_writer->queuedBytes(e.item.file) > kWriteBacklog)
        return true;
    // was: per file only, a dozen downloads to one slow drive held 32 MiB each
    const std::uint64_t max = std::uint64_t(std::max(0, m_prefs.writeBacklogMB)) << 20;
    return max > 0 && m_writer->queuedBytes() > max && m_writer->queuedBytesOnDrive(e.item.file) > max;
}

bool Ed3kHosterJoin::writesBehind(const Download& d) const
{
    const Entry* e = find(idOf(d.owner));
    return e && writesBehind(*e);
}

void Ed3kHosterJoin::checkComplete(Entry& e)
{
    if (!e.root || e.item.size == 0 || e.moving || m_stopping)
        return;   // stopping: begin() finishes it at the next start
    const std::uint64_t blocks = (e.item.size + kBlock - 1) / kBlock;
    // alias.md §4.1: a root a checksum named is judged by it
    if (e.have.size() >= blocks && e.hashClaim && !e.hashing && checkHash(e))
        return;
    if (e.have.size() >= blocks && e.claimCheckUntil != 0)
        return;
    if (e.have.size() >= blocks && !e.hashing && e.claimed && checkClaim(e))
        return;
    if (e.have.size() >= blocks && !e.hashing)
        finish(e);
    else
        changed(e);
}

struct Ed3kHosterJoin::Landing {
    QString from;
    QString to;
    QString dir;
    bool archive = false;
    bool vouched = false;   ///< proxy.md §6.3
    bool slow = false;      ///< a slow volume at either end
    QStringList mirrors;
    std::function<void(Entry&)> then;
};

void Ed3kHosterJoin::finish(Entry& e, std::function<void(Entry&)> then)
{
    if (e.item.state == State::Complete || e.moving || e.settling || m_stopping)
        return;   // stopping: the next start goes on
    // renamed next: once its queued writes landed, never waited for here (8 s on a busy disk)
    if (afterWrites(e, [this, then](Entry& e) mutable {
            e.settling = false;
            finish(e, std::move(then));
        })) {
        e.settling = true;
        return;
    }
    auto l = std::make_shared<Landing>();
    l->from = e.item.file;
    // proxy.md §6.3: an own fetch from the link agreed with the root
    l->vouched = e.item.viaProxy && m_buyer && m_buyer->ownVouched(e.item.id);
    l->mirrors = e.item.viaProxy && m_buyer ? m_buyer->ownVouchedMirrors(e.item.id) : QStringList();
    l->then = std::move(then);
    confirmLinks(e);
    release(e, true);
    // the incoming folder (a package's own folder in it), with a name that is free; an
    // archive to be unpacked waits in Temp instead: only what it holds goes to incoming
    l->archive = m_prefs.extract && Ed3kHosterUnpack::isArchive(e.item.name);
    l->dir = l->archive ? archiveDirOf(e.item) : destDirOf(e.item);
    l->slow = slowDisk(l->from) || slowDisk(l->dir);
    if (l->slow) {
        // was: folder, name and rename here; each may take minutes on a mount
        e.moving = true;
        changed(e);
        pickPlace(e.item.id, std::move(l));
        return;
    }
    QDir().mkpath(l->dir);
    l->to = freePath(l->dir, e.item.name, landingPaths());
    land(e, l);
}

void Ed3kHosterJoin::pickPlace(quint32 id, std::shared_ptr<Landing> l)
{
    const Entry* e = find(id);
    if (!e)
        return;
    askDisk(
        [dir = l->dir, name = e->item.name, taken = landingPaths()] {
            QDir().mkpath(dir);
            return freePath(dir, name, taken);
        },
        [this, id, l](const QString& to) {
            Entry* e = find(id);
            if (!e)
                return;
            if (landingPaths().contains(to)) {   // another one took the name meanwhile
                pickPlace(id, l);
                return;
            }
            l->to = to;
            land(*e, l);
        });
}

void Ed3kHosterJoin::land(Entry& e, const std::shared_ptr<Landing>& l)
{
    // proxy.md §6.3: not proven, so never shared; told before a folder scan can see it
    if (e.item.unverified && m_hold)
        m_hold({l->to}, true);
    if (!l->slow && renameOnVolume(l->from, l->to)) {
        finishMoved(e, l->to, l->archive, l->vouched, l->mirrors);
        if (l->then && e.item.state == State::Complete)
            l->then(e);
        return;
    }
    // another or a slow volume: never on the main thread (it stalled ed3k for seconds)
    const quint32 id = e.item.id;
    const auto done = [this, id, l](const QString& error) {
        Entry* e = find(id);
        if (!e)
            return;
        m_landing.remove(e->key);
        e->moving = false;
        if (auto* r = e->run.get())
            r->moveProgress.reset();
        e->item.movePermille = -1;
        e->resumeAfterMove = false;
        if (!error.isEmpty()) {
            logWarning(QStringLiteral("cannot move \"%1\" to incoming: %2").arg(e->item.name, error));
            // a copy that was made stays held (slow volume: not looked, so held)
            if (e->item.unverified && m_hold && !l->slow && !QFileInfo::exists(l->to))
                m_hold({l->to}, false);
            setState(*e, State::Failed, Reason::MoveFailed, l->dir);
            if (l->slow)
                checkStorage();
            else
                (void)noteIfStorageGone(*e);
        } else {
            finishMoved(*e, l->to, l->archive, l->vouched, l->mirrors);
            if (l->then && e->item.state == State::Complete)
                l->then(*e);
        }
        if (const auto del = std::exchange(e->removeAfterMove, std::nullopt))
            remove(id, *del);
    };
    // a quit before done(): the next start finds the file there (readMet)
    m_landing.insert(e.key, l->to);
    savePendingIndex();
    e.moving = true;
    e.run.edit().moveProgress = std::make_shared<std::atomic<int>>(0);
    e.item.movePermille = 0;
    changed(e);
    relocateInBackground(l->from, l->to, e.item.size, done, e.run->moveProgress);
}

QSet<QString> Ed3kHosterJoin::landingPaths() const
{
    return QSet<QString>(m_landing.cbegin(), m_landing.cend()).unite(m_moveTargets);
}

void Ed3kHosterJoin::removeBeside(const QString& path)
{
    if (slowDisk(path)) {
        // was: a wait for a write of it in progress, then the unlink, here
        BackgroundFileWriter::instance().removeLater(path);
        return;
    }
    forgetBlobWrites(path);   // a queued save lands after the remove otherwise
    QFile::remove(path);
}

void Ed3kHosterJoin::finishMoved(Entry& e, const QString& to, bool archive, bool vouched, const QStringList& mirrors)
{
    if (const QString work = workDir(e.item.id); slowDisk(work))
        askDisk([work] { return removeDirTree(work); }, [](bool) {});
    else
        removeDirTree(work);
    removeBeside(metPathOf(e));
    removeBeside(hashPathOf(e.item.file));
    if (auto* r = e.run.get()) {
        r->savedAt = 0;
        r->candHash.clear();
    }
    e.item.file = to;
    e.item.done = e.item.size;
    logInfo(QStringLiteral("completed %1 from %2").arg(QFileInfo(to).fileName(), e.item.host));
    setState(e, State::Complete, archive ? Reason::UnpackWaiting : Reason::None);
    if (vouched)
        shareOwnLink(e, !e.hashName.isEmpty());
    for (const QString& url : mirrors)
        shareLink(e, url, false);
    save();
    if (archive) {
        if (auto* r = e.run.get())
            r->blocks.clear();   // only what it holds is shared
        if (!e.shared.isEmpty())
            publishShared(e);
        queueUnpacks();
    } else if (!e.item.unverified) {
        shareDone(e);
        if (!e.shared.isEmpty())
            publishShared(e);
        published({to});
    }
    if (!archive)
        emit downloadFinished(e.item.id, {to});   // last: a listener may change the list
}

bool Ed3kHosterJoin::checkHash(Entry& e)
{
    if (e.hash.isEmpty() || !digestKnown(e.hashType))
        return false;
    e.hashing = true;
    setState(e, State::Downloading, Reason::HashChecking, e.hashType);
    // read once its queued writes landed, never waited for here (8 s on a busy disk)
    const auto read = [this](Entry& e) {
        QPointer<Ed3kHosterJoin> self(this);
        HashReads::drivePool(e.item.file, HashReads::Use::Check)->start([self, id = e.item.id, link = e.link, path = e.item.file, type = e.hashType] {
            const QString digest = fileDigest(path, type);
            if (shuttingDown())
                return;   // cut short: checked at the next start
            QMetaObject::invokeMethod(
                QCoreApplication::instance(), [self, id, link, digest] {
                    if (self)
                        self->hashChecked(id, link, digest);
                },
                Qt::QueuedConnection);
        });
    };
    if (!afterWrites(e, read))
        read(e);
    return true;
}

void Ed3kHosterJoin::hashChecked(quint32 id, std::uint64_t link, const QString& digest)
{
    Entry* e = find(id);
    // paused, removed or restarted meanwhile: that run's check is void
    if (!e || !e->hashing || e->link != link)
        return;
    e->hashing = false;
    const auto held = e->run->heldVouch;
    if (auto* r = e->run.get())
        r->heldVouch.reset();
    // CRCs are told with or without leading zeros
    const auto norm = [e](QString h) {
        h = h.trimmed().toLower();
        if (e->hashType.startsWith(u"crc"))
            h = h.rightJustified(8, QLatin1Char('0'));
        return h;
    };
    if (digest.isEmpty()) {
        // unreadable here: the move to incoming tells why
        logWarning(QStringLiteral("%1: cannot read %2 to check its %3").arg(e->item.host, e->item.name, e->hashType));
    } else if (norm(digest) != norm(e->hash)) {
        dropBadFile(*e, e->hashType);
        return;
    } else {
        logInfo(QStringLiteral("%1: %2 matches the hoster's %3").arg(e->item.host, e->item.name, e->hashType));
        e->hashClaim = false;
        // the hoster's file as it should be, but not the root a record named
        if (const auto known = std::exchange(e->claim, std::nullopt); known && e->root && known->root != *e->root)
            claimWrong(e->item.url, *known);
        // hoster.md §4.1: a told checksum is a name too
        const QString name = e->hashType + QLatin1Char(':') + e->hash.trimmed().toLower();
        if (Ed3kProxyLinkFilter::checksumId(name))
            e->hashName = name;
    }
    if (e->item.viaProxy) {
        // proxy.md §6.3: garbage can be made to fit a CRC, it proves nothing
        if (digest.isEmpty() || Ed3kProxyPlan::strongHash(e->hashType, e->hash))
            finishProxy(*e, !digest.isEmpty());
        else if (m_buyer)
            m_buyer->verify(id);
        return;
    }
    // finish() may go on later (writes still queued): the held Vouched with it
    finish(*e, [this, held](Entry& e) {
        if (!e.hashName.isEmpty())
            if (auto it = std::ranges::find_if(e.shared, [&e](const SharedLink& l) { return l.url == e.item.url; });
                it != e.shared.end())
                it->aliasConfirmed = true;
        if (!e.shared.isEmpty())
            publishShared(e);
        if (held)
            vouch(e, held->link, held->root, held->aliasConfirmed || !e.hashName.isEmpty());
    });
}

void Ed3kHosterJoin::dropBadFile(Entry& e, const QString& type)
{
    // proxy.md §7.1: the links were not one file, it goes on with one of them
    if (e.item.viaProxy && m_buyer && m_buyer->mismatch(e.item.id)) {
        logWarning(QStringLiteral("%1: %2 does not match the hoster's %3, its mirrors differ").arg(e.item.host, e.item.name, type));
        touch(e);
        changed(e);
        return;
    }
    logWarning(QStringLiteral("%1: %2 does not match the hoster's %3, dropped").arg(e.item.host, e.item.name, type));
    // alias.md §4.1: another file was found under the checksum: its publisher is ignored, the link goes on
    if (e.hashClaim) {
        if (auto* eng = m_session.engine(); eng && !e.run->hashPublishers.empty())
            (void)eng->aliasBan(m_session.now(), e.run->hashPublishers);
        if (auto* r = e.run.get())
            r->hashPublishers.clear();
        e.hashClaim = false;
        e.claim.reset();
        if (e.root)
            stopDownload(*e.root);
        release(e, false);
        removeFile(e);
        e.root.reset();
        e.have.clear();
        resetWhole(e);
        e.item.done = 0;
        begin(e);
        touch(e);
        return;
    }
    std::erase_if(m_rootlessDone, [&e](const auto& d) { return d.second == e.item.id; });
    release(e, false);
    e.root.reset();
    e.have.clear();
    e.item.rootHex.clear();
    e.item.verified = false;
    e.item.done = 0;
    resetWhole(e);
    // a mirror follows (mirrorDue); Retry starts the link over
    setState(e, State::Failed, Reason::HashMismatch, type);
    touch(e);
}

void Ed3kHosterJoin::release(Entry& e, bool keepFile)
{
    auto* eng = m_session.engine();
    const bool removes = !keepFile && e.item.state != State::Complete;
    ++e.partAsk;   // withPart() under way: void
    e.partAsking = false;
    // ends its tail fetches too; a file that goes is unlinked in order by the writer, no wait
    dropWrites(e, !removes);
    if (m_buyer && m_buyer->active(e.item.id)) {
        e.proxy = m_buyer->json(e.item.id);
        m_buyer->stop(e.item.id);
    }
    if (!keepFile && e.item.state != State::Complete)
        e.proxy = Ed3kProxyBuyer::withoutPieces(e.proxy);
    std::erase_if(m_proxyChecks, [this, &e](const auto& c) {
        if (c.second.id != e.item.id)
            return false;
        if (m_resolver)
            m_resolver->cancel(c.first);
        return true;
    });
    ownCancel(e.item.id);
    e.claimCheckUntil = 0;
    m_opening.erase(e.link);
    if (e.search) {
        if (eng)
            (void)eng->aliasSearchEnd(*e.search);
        m_searches.erase(*e.search);
        e.search.reset();
    }
    for (auto it = m_asks.begin(); it != m_asks.end();) {
        if (it->second.item != e.item.id) {
            ++it;
            continue;
        }
        if (it->second.opened && !it->second.ended && eng)
            (void)eng->linkEnd(m_session.now(), it->second.link, true);
        if (m_resolver)
            m_resolver->cancel(it->first);
        m_stopping ? dropAskDirAtStop(it->second.dir) : dropAskDir(it->second.dir);
        it = m_asks.erase(it);
    }
    for (auto it = m_preparing.begin(); it != m_preparing.end();) {
        if (it->second.item == e.item.id) {
            m_stopping ? dropAskDirAtStop(it->second.dir) : dropAskDir(it->second.dir);
            it = m_preparing.erase(it);
        } else {
            ++it;
        }
    }
    // the file may move or go (moveTo, a restart): its tail bytes are forgotten (dropWrites
    // ended its tail fetches)
    if (auto* r = e.run.get()) {
        r->tailFrom = 0;
        r->tailAt = 0;
    }
    std::erase_if(m_matches, [&e](const auto& m) { return m.second == e.item.id; });
    std::erase_if(m_peerLinks, [&e](const auto& m) { return m.second.item == e.item.id; });
    e.peerLink = 0;
    e.hashing = false;
    if (auto* r = e.run.get())
        r->heldVouch.reset();
    if (e.root)
        stopDownload(*e.root);
    if (const auto p = m_probes.find(e.link); e.link && p != m_probes.end()) {
        if (p->second.pending)
            setCheck(p->second.url, LinkCheck{LinkStatus::Unknown, p->second.host, {}, 0, nowMs()});
        m_probes.erase(p);
    }
    keepHash(e, keepFile);
    if (e.link && eng)
        (void)eng->linkRemove(e.link);
    e.link = 0;
    e.sizing = false;   // its size check is void
    e.task = 0;
    if (removes && !e.item.file.isEmpty())
        m_writer->remove(e.item.file);   // was: QFile::remove
}

void Ed3kHosterJoin::retryLater(Entry& e, int seconds, Reason why, const QString& arg)
{
    // a quota names its own end: wait it out, never a try
    if (why != Reason::HosterQuota && ++e.tries > kMaxTries) {
        release(e, true);
        setState(e, State::Failed, why, arg);
        return;
    }
    if (why == Reason::Busy || why == Reason::EndedEarly)
        seconds = cappedWait(seconds);
    e.nextAskAt = nowMs() + qint64(std::max(1, seconds)) * 1000;
    setState(e, State::Waiting, why, arg);
    e.item.waitUntil = e.nextAskAt;
}

void Ed3kHosterJoin::onTick()
{
    const qint64 now = nowMs();
    // logins of hosters with active downloads past accountCheckHours
    if (now - m_accountsRefreshedAt >= 60 * 1000) {
        m_accountsRefreshedAt = now;
        refreshAccounts();
    }
    wakeFreeSites(now);
    relook(now);
    listStreamWaiters();
    std::uint64_t totalSpeed = 0;
    std::vector<quint32> due;   // Queued/Waiting to ask again: below, highest priority first
    for (auto& [id, ep] : m_items) {
        Entry& e = *ep;
        if (e.run->moveProgress) {
            if (const int moved = e.run->moveProgress->load(std::memory_order_relaxed); moved != e.item.movePermille) {
                e.item.movePermille = moved;
                changed(e);
            }
        }
        if (e.moving)
            continue;   // released, its file is being copied
        if (e.settling)
            continue;   // whole, its last writes land: no retry, no mirror
        if (e.claimCheckUntil != 0) {
            pumpClaimCheck(e, now);   // whole too
            continue;
        }
        // finished: nothing of a transfer is asked for again (an unverified one's own samples are)
        if (e.run && e.item.state == State::Complete && !e.item.unverified && !e.hashing)
            e.run.reset();
        saveHashState(e, now);
        // the rehash's percent: shown only, not saved
        if (e.resuming && e.item.state == State::Checking && e.item.reason == Reason::HashingKept)
            if (QString pct = QString::number(resumePercent(e)); pct != e.item.reasonArg) {
                e.item.reasonArg = std::move(pct);
                changed(e);
            }
        if (e.item.state == State::Downloading) {
            CounterRate& rate = e.run.edit().rate;
            rate.add(now, std::int64_t(e.item.done));
            const std::uint64_t speed = std::uint64_t(std::max<std::int64_t>(0, rate.rate().value_or(0)));
            totalSpeed += speed;
            if (speed != e.item.speed) {
                e.item.speed = speed;
                changed(e);
            }
        } else if (auto* r = e.run.get()) {
            r->rate = CounterRate{kSpeedWindowMs};   // a new transfer starts its own window
        }
        // one place for every way a link fails or sticks, restarts included
        if (!e.item.mirrors.isEmpty() && (mirrorDue(e.item) || proxyMirrorDue(e))) {
            nextMirror(e);
            continue;
        }
        if (e.item.state == State::Looking && e.search && e.nextAskAt && e.nextAskAt <= now) {
            logDebug([&]() -> QString { return QStringLiteral("%1: lookup timed out, using the link without a root").arg(e.item.host); });
            if (auto* eng = m_session.engine())
                (void)eng->aliasSearchEnd(*e.search);
            m_searches.erase(*e.search);
            e.search.reset();
            e.nextAskAt = 0;
            if (std::exchange(e.hashLookup, false))
                askOpen(e);
            else if (!startFromFolder(e))
                startRootless(e);
            continue;
        }
        if ((e.item.state == State::Queued || e.item.state == State::Waiting) && e.nextAskAt && e.nextAskAt <= now)
            due.push_back(id);
    }
    // JD's priority: a free stream goes to the highest first, list order within one
    std::ranges::stable_sort(due, std::greater{}, [this](quint32 id) {
        const Entry* e = find(id);
        return e ? e->item.effectivePriority() : kMinPriority - 1;
    });
    for (const quint32 id : due) {
        Entry* e = find(id);
        if (!e || !(e->item.state == State::Queued || e->item.state == State::Waiting) || !e->nextAskAt || e->nextAskAt > now)
            continue;   // changed by one asked before it
        e->nextAskAt = 0;
        // nothing open for the item: a link without one starts over
        if (!e->link && e->item.reason == Reason::Busy && now < m_linksFullUntil)
            waitForLinkRoom(*e);   // still full: the resolver is not asked for nothing
        else if (!e->link)
            begin(*e);
        else if (std::exchange(e->claimIdle, false) && e->claim && e->root && e->have.empty() && e->writing.empty())
            leaveClaimedRoot(*e);
        else if (e->root || e->item.size)
            askOpen(*e);
        else
            begin(*e);
    }
    if (m_counters && totalSpeed > 0) {
        m_counters->downloadTimeMs += kTickMs;
        raiseCounter(m_counters->maxDownRate, totalSpeed);
    }
    expireProbes(now);
    // §6.2/§6.3: proof of a bought file may come within the proxies' keep
    if (m_buyer && m_session.engine())
        for (auto& [id, ep] : m_items)
            if (ep->item.unverified && ep->item.state == State::Complete && !ep->item.retired && ep->proofUntil > now
                && ep->proofAt <= now && !m_buyer->active(id)) {
                ep->proofAt = now + kProofEveryMs;
                (void)m_buyer->start(id, ep->item.url, ep->item.size, ep->proxy, {}, {}, true);
            }
    if (now - m_retiredCheckedAt >= kRetiredCheckMs) {
        m_retiredCheckedAt = now;
        dropGoneRetired();
    }
    if (m_storage.due())
        checkStorage();
    queueUnpacks();
    // ALIAS records whose root was not shared yet
    for (auto it = m_aliasPending.begin(); it != m_aliasPending.end();) {
        Entry* e = find(it->first);
        if (!e || now - it->second > kAliasWaitMs) {
            if (e)
                logDebug([&]() -> QString { return QStringLiteral("%1: link not published, the file was never shared").arg(e->item.host); });
            it = m_aliasPending.erase(it);
            continue;
        }
        const quint32 id = it->first;
        publishShared(*e);   // erases it once every ALIAS is out
        it = m_aliasPending.upper_bound(id);
    }
    // links the core had no room for: until it is full again
    while (!m_sharePending.empty() && now >= m_sharesFullUntil) {
        const quint32 id = *m_sharePending.begin();
        m_sharePending.erase(m_sharePending.begin());
        if (Entry* e = find(id))
            publishShared(*e);
    }
    queueRechecks(now);
    pumpProbes();
    pumpSession();
}

void Ed3kHosterJoin::pumpProbes()
{
    auto* eng = m_session.engine();
    if (m_probeQueue.isEmpty())
        return;
    if (!eng) {
        pumpDirectChecks();
        return;
    }
    const int maxAll = std::max(1, m_prefs.checkMaxParallel);
    const int maxHost = std::max(1, m_prefs.checkMaxPerHost);
    int running = 0;
    QHash<QString, int> perHost;
    for (const auto& [link, p] : m_probes)
        if (p.pending && !p.adopted) {
            ++running;
            ++perHost[siteOf(p.host)];
        }
    for (const auto& [task, d] : m_directChecks) {
        ++running;
        ++perHost[siteOf(d.host)];
    }
    for (auto it = m_probeQueue.begin(); it != m_probeQueue.end() && running < maxAll;) {
        const QueuedProbe q = *it;
        const QString site = siteOf(q.host);
        if (perHost.value(site) >= maxHost) {
            ++it;
            continue;
        }
        const LinkCheck unknown{LinkStatus::Unknown, q.host, {}, 0, nowMs()};
        // an item took the link meanwhile: it says (a recheck asks the hoster all the same)
        if (const auto c = q.item ? std::nullopt : itemCheck(q.url)) {
            setCheck(q.url, *c);
            it = m_probeQueue.erase(it);
            continue;
        }
        const auto link = eng->linkAddRootless(q.url.toStdString());
        if (!link) {
            if (link.error() == ffi::Error::Busy) {
                ++it;
                continue;
            }
            setCheck(q.url, unknown);
            if (q.item)
                onRechecked(q.item, q.url, LinkStatus::Unknown);
            it = m_probeQueue.erase(it);
            continue;
        }
        if (auto ok = eng->linkAsk(m_session.now(), *link, ED3K_LINK_CHECK); !ok && ok.error() != ffi::Error::Denied) {
            if (ok.error() == ffi::Error::Busy) {
                // a hoster wait or too many failures there: the core says when
                ++it;
                continue;
            }
            setCheck(q.url, unknown);
            if (q.item)
                onRechecked(q.item, q.url, LinkStatus::Unknown);
            it = m_probeQueue.erase(it);
            continue;
        }
        // Denied: dead or not allowed; LinkEnded tells which
        m_probes[*link] = Probe{q.url, q.host, nowMs(), true, false, q.item};
        ++running;
        ++perHost[site];
        it = m_probeQueue.erase(it);
    }
    pumpSession();
}

void Ed3kHosterJoin::probeDone(std::uint64_t link, LinkStatus status, const QString& name, std::uint64_t size, bool folder)
{
    const auto p = m_probes.find(link);
    if (p == m_probes.end() || !p->second.pending)
        return;
    p->second.pending = false;
    p->second.at = nowMs();
    setCheck(p->second.url, LinkCheck{status, p->second.host, name, size, p->second.at, folder});
    if (p->second.item)
        onRechecked(p->second.item, p->second.url, status);
    // an item took it while it ran: the link is the item's from now on
    if (p->second.adopted)
        m_probes.erase(p);
}

void Ed3kHosterJoin::pumpDirectChecks()
{
    if (!m_resolver || !m_resolver->available())
        return;
    const int maxAll = std::max(1, m_prefs.checkMaxParallel);
    const int maxHost = std::max(1, m_prefs.checkMaxPerHost);
    int running = int(m_directChecks.size());
    QHash<QString, int> perHost;
    for (const auto& [task, d] : m_directChecks)
        ++perHost[siteOf(d.host)];
    for (auto it = m_probeQueue.begin(); it != m_probeQueue.end() && running < maxAll;) {
        const QueuedProbe q = *it;
        const QString site = siteOf(q.host);
        if (perHost.value(site) >= maxHost) {
            ++it;
            continue;
        }
        it = m_probeQueue.erase(it);
        // an item took the link meanwhile: it says (a recheck asks the hoster all the same)
        if (const auto c = q.item ? std::nullopt : itemCheck(q.url)) {
            setCheck(q.url, *c);
            continue;
        }
        const auto account = accountFor(q.host);
        const Ed3kResolver::TaskId task = q.item ? m_resolver->check(q.url, account) : m_resolver->checkFirst(q.url, account);
        m_directChecks[task] = DirectCheck{q.url, q.host};
        ++running;
        ++perHost[site];
        // no tick runs without the node: each check times out on its own
        QTimer::singleShot(kProbeTimeoutMs, this, [this, task] {
            if (m_directChecks.contains(task))
                directCheckDone(task, nullptr);
        });
    }
}

void Ed3kHosterJoin::directCheckDone(Ed3kResolver::TaskId task, const ResolverEvent* ev)
{
    const auto it = m_directChecks.find(task);
    if (it == m_directChecks.end())
        return;
    const DirectCheck d = it->second;
    m_directChecks.erase(it);
    using K = ResolverEvent::Kind;
    LinkCheck c{LinkStatus::Unknown, d.host, {}, 0, nowMs()};
    if (!ev) {
        if (m_resolver)
            m_resolver->cancel(task);
    } else if (ev->kind == K::Found || ev->kind == K::Folder) {
        c.status = LinkStatus::Online;
        c.name = ev->name;
        c.size = ev->size;
        c.folder = ev->kind == K::Folder;
    } else if (ev->kind == K::Gone) {
        c.status = LinkStatus::Offline;
    }
    setCheck(d.url, c);
    pumpProbes();
}

void Ed3kHosterJoin::setCheck(const QString& url, const LinkCheck& c)
{
    if (m_checks.size() >= kMaxChecks && !m_checks.contains(url)) {
        const qint64 now = nowMs();
        std::erase_if(m_checks, [now](const auto& x) {
            return x.second.status != LinkStatus::Checking && now - x.second.at >= kCheckTtlMs;
        });
        if (m_checks.size() >= kMaxChecks)
            m_checks.erase(std::ranges::min_element(m_checks, {}, [](const auto& x) { return x.second.at; }));
    }
    m_checks[url] = c;
    if (c.status != LinkStatus::Checking)
        emit linkChecked(url, c);
}

std::optional<Ed3kHosterJoin::LinkCheck> Ed3kHosterJoin::itemCheck(const QString& url) const
{
    for (const auto& [id, e] : m_items) {
        const Item& it = e->item;
        if (it.url != url || it.state == State::Failed)
            continue;
        LinkCheck c;
        c.host = it.host;
        c.name = it.name;
        c.size = it.size;
        c.at = nowMs();
        switch (it.state) {
        case State::Complete:
            c.status = it.reason == Reason::LinkOffline ? LinkStatus::Offline : LinkStatus::Online;
            break;
        case State::Downloading:
            c.status = it.reason == Reason::Ed3kOnly ? LinkStatus::Offline : LinkStatus::Online;
            break;
        case State::Gone:
            c.status = LinkStatus::Offline;
            break;
        case State::Matching:
        case State::Looking:
        case State::Checking:
            c.status = LinkStatus::Checking;   // setState() hands on the item's answer
            break;
        case State::NoResolver:
            c.status = LinkStatus::Unknown;
            break;
        default:
            // the hoster gave a size once: checked online
            if (it.size > 0)
                c.status = LinkStatus::Online;
            else if (!e->link)
                return std::nullopt;   // no core link held: a check of its own is free to run
            else
                c.status = LinkStatus::Unknown;
        }
        return c;
    }
    return std::nullopt;
}

void Ed3kHosterJoin::expireProbes(qint64 now)
{
    auto* eng = m_session.engine();
    for (auto it = m_probes.begin(); it != m_probes.end();) {
        Probe& p = it->second;
        const std::uint64_t link = it->first;
        if (p.pending && now - p.at > kProbeTimeoutMs) {
            setCheck(p.url, LinkCheck{LinkStatus::Unknown, p.host, {}, 0, now});
            p.pending = false;
            if (p.item)
                onRechecked(p.item, p.url, LinkStatus::Unknown);
            if (!p.adopted) {
                // the core still waits for the answer: the link goes, a later one starts clean
                for (auto a = m_asks.begin(); a != m_asks.end();) {
                    if (a->second.link == link && a->second.item == 0) {
                        if (m_resolver)
                            m_resolver->cancel(a->first);
                        a = m_asks.erase(a);
                    } else {
                        ++a;
                    }
                }
                if (eng)
                    (void)eng->linkRemove(link);
                it = m_probes.erase(it);
                continue;
            }
        }
        // the item's now, or kept long enough for a download to start from it
        if (!p.pending && (p.adopted || byLink(link))) {
            it = m_probes.erase(it);
            continue;
        }
        if (!p.pending && now - p.at > kCheckTtlMs) {
            if (eng)
                (void)eng->linkRemove(link);
            it = m_probes.erase(it);
            continue;
        }
        ++it;
    }
    for (auto it = m_probeQueue.begin(); it != m_probeQueue.end();) {
        if (now - it->since > kProbeQueueMs) {
            setCheck(it->url, LinkCheck{LinkStatus::Unknown, it->host, {}, 0, now});
            const quint32 item = it->item;
            const QString url = it->url;
            it = m_probeQueue.erase(it);
            if (item)
                onRechecked(item, url, LinkStatus::Unknown);
        } else {
            ++it;
        }
    }
}

void Ed3kHosterJoin::refreshAccounts()
{
    if (!m_prefs.enabled || !m_resolver || !m_resolver->available())
        return;
    const qint64 now = nowMs();
    // periodic checks (traffic left) only for hosters with active downloads; never checked: once
    const qint64 ttl = qint64(m_prefs.accountCheckHours) * 3600 * 1000;
    QStringList active;
    if (ttl > 0)
        for (const auto& [id, e] : m_items)
            if (isActive(e->item.state) && !e->item.host.isEmpty())
                active << e->item.host;
    active.removeDuplicates();   // hundreds of queued items, a few hosters
    const auto due = [&](const Ed3kHosterAccount& a, auto&& uses) {
        if (!m_accountStatus.contains(keyOf(a)))
            return true;
        // its premium ran out since the last check: told also with nothing active there
        if (const AccountStatus& st = m_accountStatus.at(keyOf(a)); ttl > 0 && st.premium && st.expires > 0
            && st.expires * 1000 < now && st.at < st.expires * 1000)
            return true;
        // checked lately: skip the scan, it ran every tick for each host x domain
        return !accountFresh(a, ttl) && std::ranges::any_of(active, uses);
    };
    for (const Ed3kHosterAccount& a : m_prefs.accounts) {
        if (a.host.isEmpty())
            continue;
        // the hoster's other domains, so a link on any of them finds the login
        if (const QString host = siteOf(a.host); !m_siteOf.contains(host)
            && !std::ranges::any_of(m_siteQueries, [&host, this](const auto& q) { return siteOf(q.second) == host; }))
            m_siteQueries[m_resolver->sites(a.host)] = a.host;
        const QString site = siteOf(a.host);
        if (due(a, [&](const QString& h) { return siteOf(h) == site; }))
            checkInBackground(a, ttl);
    }
    if (!m_prefs.debridEnabled)
        return;
    std::erase_if(m_debridBlocks, [now](const auto& b) { return b.second <= now; });
    // multi-hosters: those taking an active download's hoster
    for (const Ed3kHosterAccount& a : m_prefs.debrid) {
        const auto it = m_accountStatus.find(keyOf(a));
        if (due(a, [&](const QString& h) { return it != m_accountStatus.end() && debridHostOf(it->second, h); }))
            checkInBackground(a, ttl);
    }
}

bool Ed3kHosterJoin::isActive(State s)
{
    return s != State::Paused && s != State::Complete && s != State::Gone && s != State::Failed;
}

void Ed3kHosterJoin::checkInBackground(const Ed3kHosterAccount& a, qint64 ttlMs)
{
    if (a.host.isEmpty() || a.password.isEmpty() || accountFresh(a, ttlMs))
        return;
    const AccountCheck key{a.host, a.user, a.password};
    if (std::ranges::any_of(m_accountChecks, [&key](const auto& c) { return c.second == key; }))
        return;
    // a key-only login's user is free text
    ResolverAccount login{a.user.isEmpty() ? QStringLiteral("apikey") : a.user, a.password};
    login.state = sessionOf(a);
    m_accountChecks[m_resolver->accountCheck(a.host, login)] = key;
}

QString Ed3kHosterJoin::siteOf(const QString& host) const
{
    QString h = host.trimmed().toLower();
    if (h.startsWith(QLatin1String("www.")))
        h.remove(0, 4);
    // a subdomain belongs to its parent's hoster
    for (QStringView d = h; d.contains(QLatin1Char('.')); d = d.sliced(d.indexOf(QLatin1Char('.')) + 1))
        if (const auto it = m_siteOf.constFind(d.toString()); it != m_siteOf.cend())
            return *it;
    return h;
}

bool Ed3kHosterJoin::isSkippedSite(const QString& site) const
{
    // a skip stored before the hoster's other domains were known still matches (JD: by plugin host)
    return !site.isEmpty()
        && (m_skipSites.contains(site)
            || std::ranges::any_of(m_skipSites, [&site, this](const QString& s) { return siteOf(s) == site; }));
}

void Ed3kHosterJoin::learnSites(const QStringList& sites)
{
    if (sites.isEmpty())
        return;
    const QString main = sites.first().toLower();
    for (const QString& d : sites)
        m_siteOf.insert(d.toLower(), main);
}

void Ed3kHosterJoin::publishShared(Entry& e)
{
    auto* eng = m_session.engine();
    // stopped: start() publishes
    if (!m_started || !eng || !e.root)
        return;
    const qint64 now = nowMs();
    const auto t = m_session.now();
    QStringList urls;
    bool waiting = false;
    int aliases = 0;
    // alias.md §3 "Deleted file": the ALIAS records only, no SOURCE
    const bool deleted = volumeDeleted(e);
    // ffi.md MUST "nothing direct under the anonymous key": a file of it hands out no hoster
    // link, nor an ALIAS url record (the anonymous node drops them from results anyway)
    const auto key = m_session.hide().keyOf(*e.root);
    const bool anonFile = key && *key == ffi::KeyKind::Anon;
    for (SharedLink& l : e.shared) {
        // §4.1: nothing while links are held back
        // was: const bool live = m_prefs.publishLinks && linkLive(l, now);
        const bool live = m_prefs.publishLinks && !anonFile && linkLive(l, now);
        if (live && urls.size() < kMaxShareLinks && !deleted)
            urls << l.url;
        // hoster.md §4.1: ALIAS SAME only after whole-file confirmation (not 1 verified block)
        const bool wantAlias = live && l.aliasConfirmed && aliases < kMaxAliasLinks;
        if (wantAlias)
            ++aliases;
        if (wantAlias == l.aliasOut)
            continue;
        const auto alias = ffi::linkAliasSame(l.url.toStdString(), *e.root, e.item.size, e.item.name.toStdString());
        if (!alias) {
            logDebug([&]() -> QString { return QStringLiteral("%1: no ALIAS record of the link (error %2)").arg(e.item.host, errorName(alias.error())); });
            continue;
        }
        const std::vector<ffi::Bytes> list{*alias};
        const QString host = QUrl(l.url).host();
        if (wantAlias) {
            if (auto ok = eng->publishAlias(t, list); ok) {
                l.aliasOut = true;
                logInfo(QStringLiteral("%1: link published (ALIAS url)").arg(host));
            } else if (ok.error() == ffi::Error::State) {
                waiting = true;   // the file is not shared yet: the tick tries again
            } else {
                logDebug([&]() -> QString { return QStringLiteral("%1: link not published (error %2)").arg(host, errorName(ok.error())); });
            }
        } else {
            (void)eng->unpublishAlias(t, list);
            l.aliasOut = false;
            // Kad has no delete: the copies stored run out within 24 h
            logInfo(QStringLiteral("%1: link withdrawn (ALIAS url)").arg(host));
        }
    }
    // hoster.md §4.1: the told checksum too, unless every link is held back
    const bool wantHash = m_prefs.publishLinks && !anonFile && !deleted && !e.hashName.isEmpty() && aliases > 0;
    if (wantHash != e.hashOut)
        if (const auto id = Ed3kProxyLinkFilter::checksumId(e.hashName)) {
            const std::vector<ffi::Bytes> list{Ed3kShared::sameAlias(id->first, id->second, e.item.size, *e.root, e.item.name)};
            if (!wantHash) {
                (void)eng->unpublishAlias(t, list);
                e.hashOut = false;
            } else if (auto ok = eng->publishAlias(t, list); ok) {
                e.hashOut = true;
                logInfo(QStringLiteral("%1: checksum published (ALIAS %2)").arg(e.item.host, QLatin1StringView(id->first.data(), qsizetype(id->first.size()))));
            } else if (ok.error() == ffi::Error::State) {
                waiting = true;
            } else {
                logDebug([&]() -> QString { return QStringLiteral("%1: checksum not published (error %2)").arg(e.item.host, errorName(ok.error())); });
            }
        }
    if (waiting)
        m_aliasPending.try_emplace(e.item.id, now);
    else
        m_aliasPending.erase(e.item.id);
    if (urls == e.sharedOut) {
        m_sharePending.erase(e.item.id);
        return;
    }
    const bool added = e.sharedOut.isEmpty();   // takes a place in the core's table
    if (added && now < m_sharesFullUntil) {
        m_sharePending.insert(e.item.id);
        return;
    }
    std::vector<std::string> list;
    for (const QString& u : std::as_const(urls))
        list.push_back(u.toStdString());
    if (auto ok = eng->linkShare(*e.root, list); !ok) {
        if (ok.error() == ffi::Error::Busy) {
            // was: asked and logged per item and tick
            if (m_sharesFullUntil == 0)
                logDebug(QStringLiteral("The core's table of files with links is full: further links are handed out once there is room"));
            m_sharesFullUntil = now + m_shareRoomMs;
            m_sharePending.insert(e.item.id);
        } else if (std::exchange(e.shareErr, ok.error()) != ok.error()) {
            logDebug([&]() -> QString { return QStringLiteral("%1: links not shared (error %2)").arg(e.item.host, errorName(ok.error())); });
        }
        return;
    }
    if (added)
        m_sharesFullUntil = 0;
    m_sharePending.erase(e.item.id);
    e.shareErr.reset();
    e.sharedOut = urls;
    if (!urls.isEmpty())
        logInfo(QStringLiteral("%1: %2 link(s) handed out with the file (SOURCE record, downloaders)").arg(argStr(e.item.host), argStr(urls.size())));
    else
        logInfo(QStringLiteral("%1: links no longer handed out with the file").arg(e.item.host));
}

bool Ed3kHosterJoin::linkLive(const SharedLink& l, qint64 now) const
{
    if (l.offline)
        return false;
    const qint64 every = recheckMs();
    return every == 0 || l.unknown || now - l.checkedAt < every;
}

qint64 Ed3kHosterJoin::recheckMs() const
{
    return qint64(std::max(0, m_prefs.recheckHours)) * 3600 * 1000;
}

void Ed3kHosterJoin::queueRechecks(qint64 now)
{
    const qint64 every = recheckMs();
    if (!m_started)
        return;
    // §3: no hoster is asked anything without the user's switch; a link not checked stays as it is
    const bool canCheck = m_prefs.enabled && m_resolver && m_resolver->available() && m_session.engine();
    bool queued = false;
    for (auto& [id, ep] : m_items) {
        Entry& e = *ep;
        if (e.item.state != State::Complete || !e.root)
            continue;
        for (SharedLink& l : e.shared) {
            if (l.checking)
                continue;
            const bool reported = reportDue(l, now);
            if (!reported && (every == 0 || now - l.checkedAt < every || now < l.retryAt))
                continue;
            if (reported) {
                // checked now whether or not anyone can: the reports wait for the next turn
                l.reporters.clear();
                l.reportCheckAt = now;
                touch(e);
            }
            if (!canCheck) {
                // stale and nobody to ask: kept as unknown, asked again later
                if (!l.unknown) {
                    l.unknown = true;
                    publishShared(e);
                }
                l.retryAt = now + (every == 0 ? kRecheckRetryMs : std::min(kRecheckRetryMs, every));
                continue;
            }
            l.checking = true;
            l.reportCheck = reported;
            const QString host = l.url == e.item.url ? e.item.host : QUrl(l.url).host();
            if (reported)
                logInfo(QStringLiteral("%1: downloaders in %2 sites reported a published link dead, checking it").arg(argStr(host), argStr(kReportsUntilCheck)));
            else
                logDebug([&]() -> QString { return QStringLiteral("%1: rechecking a published link").arg(host); });
            m_probeQueue.append({l.url, host, now, e.item.id});
            queued = true;
        }
    }
    if (queued)
        pumpProbes();
}

void Ed3kHosterJoin::onRechecked(quint32 item, const QString& url, LinkStatus status)
{
    Entry* e = find(item);
    if (!e)
        return;
    const auto l = std::ranges::find(e->shared, url, &SharedLink::url);
    if (l == e->shared.end())
        return;
    const qint64 now = nowMs();
    l->checking = false;
    const bool byReports = std::exchange(l->reportCheck, false);
    const bool wasOffline = l->offline;
    const Reason wasReason = e->item.reason;
    const QString host = QUrl(url).host();
    switch (status) {
    case LinkStatus::Online:
        if (l->offline)
            logInfo(QStringLiteral("%1: link online again, published").arg(host));
        else if (byReports)
            logInfo(QStringLiteral("%1: reported link is online, kept").arg(host));
        // the core stopped handing it out after the reports: its count starts over
        if (byReports && !e->sharedOut.isEmpty() && e->root && m_session.engine()) {
            (void)m_session.engine()->linkShare(*e->root, {});
            e->sharedOut.clear();
        }
        l->checkedAt = now;
        l->offline = false;
        l->unknown = false;
        break;
    case LinkStatus::Offline:
        if (!l->offline)
            logInfo(QStringLiteral("%1: link offline, withdrawn").arg(host));
        l->checkedAt = now;
        l->offline = true;
        l->unknown = false;
        break;
    default:
        // not proven dead: kept, asked again later
        l->unknown = true;
        l->retryAt = now + (recheckMs() == 0 ? kRecheckRetryMs : std::min(kRecheckRetryMs, recheckMs()));
        logDebug([&]() -> QString { return QStringLiteral("%1: recheck of a published link could not tell").arg(host); });
        break;
    }
    // reports count from the last answer on
    if (status == LinkStatus::Online || status == LinkStatus::Offline)
        l->reporters.clear();
    // the item's own link says what the list shows
    if (url == e->item.url && e->item.state == State::Complete) {
        const Reason r = l->offline ? Reason::LinkOffline : Reason::None;
        if (e->item.reason != r && (e->item.reason == Reason::None || e->item.reason == Reason::LinkOffline)) {
            e->item.reason = r;   // not setState: Complete counted once
            changed(*e);
        }
    }
    if (e->item.state != State::Complete || l->offline != wasOffline || e->item.reason != wasReason) {
        touch(*e);
    } else if (m_checksSaveAt == 0) {
        // only the time of the check: many in one write. A crash before it costs a check again
        m_checksSaveAt = nowMs() + m_checksSaveMs;
        scheduleSave(ownerOf(item), m_checksSaveMs);
    }
    publishShared(*e);
    // alias.md §3 "Deleted file": the link checked is its name
    if (volumeDeleted(*e)) {
        if (std::ranges::all_of(e->shared, [](const SharedLink& x) { return x.offline; }))
            endDeleted(*e->root, QStringLiteral("its links are offline"));
        else if (status == LinkStatus::Online)
            deletedChecked(*e->root, now);
    }
}

void Ed3kHosterJoin::onHttpResults(const ev::HttpResults& r)
{
    // no site (a virtual connection): the core does not count it either
    if (!m_started || m_prefs.reportRecheckHours <= 0 || std::ranges::all_of(r.site, [](std::uint8_t b) { return b == 0; }))
        return;
    // records of 20 bytes: url_id 8, code u32 LE, bytes u64 LE
    constexpr std::size_t kRecord = 20;
    std::vector<std::array<std::uint8_t, 8>> dead;
    for (std::size_t at = 0; at + kRecord <= r.results.size(); at += kRecord) {
        std::uint32_t code = 0;
        for (int i = 3; i >= 0; --i)
            code = (code << 8) | std::to_integer<std::uint8_t>(r.results[at + 8 + std::size_t(i)]);
        // hoster.md §2: gone or wrong counts; a failed fetch says nothing about the link
        if (code != ED3K_HTTP_GONE && code != ED3K_HTTP_SIZE_MISMATCH && code != ED3K_HTTP_CORRUPT)
            continue;
        std::array<std::uint8_t, 8> id{};
        for (std::size_t i = 0; i < id.size(); ++i)
            id[i] = std::to_integer<std::uint8_t>(r.results[at + i]);
        dead.push_back(id);
    }
    if (dead.empty())
        return;
    const qint64 now = nowMs();
    bool due = false;
    for (auto& [id, ep] : m_items) {
        Entry& e = *ep;
        if (e.item.state != State::Complete || !e.root || *e.root != r.root)
            continue;
        for (SharedLink& l : e.shared) {
            // only links handed out count: a withdrawn one is not this node's to answer for
            if (l.offline || !e.sharedOut.contains(l.url))
                continue;
            if (std::ranges::find(dead, ffi::linkUrlId(l.url.toStdString())) == dead.end())
                continue;
            if (std::ranges::find(l.reporters, r.site) == l.reporters.end() && l.reporters.size() < 16)
                l.reporters.push_back(r.site);
            logDebug([&]() -> QString { return QStringLiteral("%1: a downloader reported a published link dead (%2)")
                         .arg(argStr(QUrl(l.url).host()), argStr(l.reporters.size())); });
            due = due || reportDue(l, now);
        }
    }
    if (due)
        queueRechecks(now);
}

bool Ed3kHosterJoin::reportDue(const SharedLink& l, qint64 now) const
{
    const qint64 floor = qint64(std::max(0, m_prefs.reportRecheckHours)) * 3600 * 1000;
    if (floor == 0 || l.offline || l.reporters.size() < kReportsUntilCheck)
        return false;
    // at most once a floor, counted from any check of the link
    return now - std::max(l.checkedAt, l.reportCheckAt) >= floor;
}

void Ed3kHosterJoin::load()
{
    // complete items; an unfinished one is in its .met in Temp (scanTempDirs)
    m_pendingIndex.clear();
    m_landing.clear();
    m_unlisted.clear();
    if (const auto pending = BackgroundFileWriter::readFile(pendingIndexFile())) {
        const QJsonObject index = QJsonDocument::fromJson(*pending).object();
        m_hadIndex = index.contains(QStringLiteral("keys"));
        const QJsonObject landing = index.value(QStringLiteral("landing")).toObject();
        for (auto it = landing.begin(); it != landing.end(); ++it)
            m_landing.insert(it.key(), it.value().toString());
        const QJsonObject unlisted = index.value(QStringLiteral("unlisted")).toObject();
        for (auto it = unlisted.begin(); it != unlisted.end(); ++it)
            m_unlisted.insert(it.key(), it.value().toInteger());
        const QJsonObject keys = index.value(QStringLiteral("keys")).toObject();
        m_pendingIndex.reserve(keys.size());
        for (auto it = keys.begin(); it != keys.end(); ++it) {
            const QJsonArray a = it.value().toArray();
            m_pendingIndex.insert(it.key(), {a.at(0).toString(), a.at(1).toString()});
        }
    }
    const auto raw = BackgroundFileWriter::readFile(itemsFile());   // a queued save is newer
    m_removed.load(QDir(joinDir(QStringLiteral("hoster"))).filePath(QStringLiteral("removed.met")));
    if (!raw)
        return;
    const QJsonArray list = QJsonDocument::fromJson(*raw).array();
    for (const QJsonValue& v : list) {
        const QJsonObject o = v.toObject();
        auto e = std::make_unique<Entry>();
        fromJson(o, *e);
        Item& it = e->item;
        it.id = quint32(o.value(QStringLiteral("id")).toInteger());
        if (it.id == 0 || it.url.isEmpty() || it.state != State::Complete || m_items.contains(it.id))
            continue;
        it.file = o.value(QStringLiteral("file")).toString();
        it.packageId = it.package.isEmpty() ? 0 : quint32(o.value(QStringLiteral("pkg")).toInteger());
        if (it.packageId == 0)
            it.package.clear();
        m_nextPackageId = std::max(m_nextPackageId, it.packageId + 1);
        // before the links list: the item's own link, vouched for now
        if (e->shared.isEmpty() && o.value(QStringLiteral("vouched")).toBool()) {
            SharedLink sl;
            sl.url = it.url;
            sl.checkedAt = nowMs();
            sl.aliasConfirmed = true;
            e->shared << sl;
        }
        if (it.reason == Reason::Unpacking) {   // cut short by a quit: again
            it.reason = Reason::UnpackWaiting;
            it.reasonArg.clear();
        }
        e->have.clear();
        it.done = it.size;
        e->root = rootFromHex(it.rootHex);
        it.verified = e->root.has_value();
        m_nextId = std::max(m_nextId, it.id + 1);
        e->inRows = true;
        ++m_rowsSaved;
        m_items.emplace(it.id, std::move(e));
    }
}

void Ed3kHosterJoin::save()
{
    if (m_batch > 0) {
        m_batchSave = true;
        return;
    }
    QJsonArray list;
    for (const auto& [id, e] : m_items) {
        const Item& it = e->item;
        const bool row = it.state == State::Complete;
        if (std::exchange(e->inRows, row) && !row)
            e->metDirty = true;   // unfinished again: its .met has it from now on
        if (!row)
            continue;
        e->metDirty = false;
        QJsonObject o = toJson(*e);
        o.insert(QStringLiteral("id"), qint64(it.id));
        o.insert(QStringLiteral("file"), it.file);
        if (it.packageId != 0)
            o.insert(QStringLiteral("pkg"), qint64(it.packageId));
        list.append(o);
    }
    m_rowsSaved = std::size_t(list.size());
    m_checksSaveAt = 0;
    // none kept and no file yet: create nothing under config/ed3k (#105)
    auto& writer = BackgroundFileWriter::instance();
    if (!list.isEmpty() || QFileInfo::exists(itemsFile()) || writer.pending(itemsFile()))
        // serialized on the writer too: hundreds of items took the main thread long (report 43)
        writer.writeProduced(itemsFile(), [list = std::move(list)] { return QJsonDocument(list).toJson(QJsonDocument::Indented); }, {});
    saveUnfinished();
}

bool Ed3kHosterJoin::rowsDue() const
{
    if ((m_checksSaveAt != 0 && nowMs() >= m_checksSaveAt) || BackgroundFileWriter::instance().failed(itemsFile()))
        return true;
    std::size_t rows = 0;
    for (const auto& [id, e] : m_items) {
        const bool row = e->item.state == State::Complete;
        if (row != e->inRows || (row && e->metDirty))
            return true;
        rows += row;
    }
    return rows != m_rowsSaved;   // one went
}

void Ed3kHosterJoin::saveUnfinished()
{
    savePendingIndex();
    for (auto& [id, e] : m_items)
        if ((e->metDirty || blobWriteFailed(metPathOf(*e))) && e->item.state != State::Complete)
            writeMet(*e);   // a failed background write: again
}

void Ed3kHosterJoin::pumpAfterAction()
{
    if (m_batch > 0)
        m_batchPump = true;
    else
        pumpSession();
}

QString Ed3kHosterJoin::itemsFile() const
{
    return QDir(joinDir(QStringLiteral("hoster"))).filePath(QStringLiteral("items.json"));
}

void Ed3kHosterJoin::rememberRemoved(const Item& it, bool complete)
{
    QStringList urls{it.url};
    urls << it.mirrors << it.tried;
    urls.removeAll(QString());
    if (!it.metaRelease.isEmpty())
        urls << QStringLiteral("enodemeta:") + it.metaRelease;   // its search rows (#308)
    m_removed.add(urls, complete);   // prefs gated there
    m_removed.save();
}

void Ed3kHosterJoin::forgetRemoved(const QStringList& urls)
{
    if (m_removed.remove(urls))
        m_removed.save();
}

QString Ed3kHosterJoin::scratchDir() const
{
    return QDir(m_tempDirs.isEmpty() ? joinDir(QStringLiteral("hoster")) : m_tempDirs.first())
        .filePath(QStringLiteral("ed3k-hoster"));
}

const QString& Ed3kHosterJoin::scratchRun()
{
    static const QString run = QStringLiteral("run-%1-%2").arg(QCoreApplication::applicationPid()).arg(QDateTime::currentMSecsSinceEpoch());
    return run;
}

void Ed3kHosterJoin::removeOldScratch(const QString& dir)
{
    // this run's may be in use already: a container opened, a start right after a stop
    const QDir d(dir);
    for (const QString& name : d.entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot))
        if (name != scratchRun())
            removeDirTree(d.filePath(name));
}

QString Ed3kHosterJoin::workDir(quint32 id) const
{
    return QDir(scratchDir()).filePath(QStringLiteral("%1/%2").arg(scratchRun()).arg(id));
}

void Ed3kHosterJoin::dropAskDir(const QString& dir, bool whenFree)
{
    if (dir.isEmpty())   // set once opened: QDir("") is the cwd
        return;
    // the item's dir stays otherwise till it completes or goes (jobs ended by a move, a pause)
    if (whenFree ? removeDirTreeWhenFree(dir) : removeDirTree(dir))
        QDir().rmdir(QFileInfo(dir).path());   // only when empty: another ask may use it
}

void Ed3kHosterJoin::dropAskDirAtStop(const QString& dir)
{
    if (dir.isEmpty() || !slowDisk(dir)) {
        dropAskDir(dir);
        return;
    }
    // a settings save restarts the node: it must not hang on that drive. One written to since
    // is a new ask's of the same name; what stays goes with the next start's sweep
    diskPool().start([dir, before = QDateTime::currentDateTime()] {
        if (QFileInfo(dir).lastModified() < before)
            dropAskDir(dir);
    });
}

void Ed3kHosterJoin::count(uint64 HosterCounters::* field, uint64 n)
{
    if (m_counters)
        m_counters->*field += n;
}

void Ed3kHosterJoin::dropProbe(const QString& url)
{
    // an ended check's core link, so the next one starts clean (an item's link stays)
    auto* eng = m_session.engine();
    for (auto it = m_probes.begin(); it != m_probes.end();) {
        if (it->second.url == url && !it->second.pending && !it->second.adopted && !byLink(it->first)) {
            if (eng)
                (void)eng->linkRemove(it->first);
            it = m_probes.erase(it);
        } else {
            ++it;
        }
    }
}

void Ed3kHosterJoin::touch(Entry& e)
{
    e.metDirty = true;
    scheduleSave(ownerOf(e.item.id));
}

void Ed3kHosterJoin::scanTempDirs()
{
    if (m_bgScans) {
        if (m_scanRunning)
            m_scanAgain = true;
        else
            launchScan();
        return;
    }
    flushBlobWrites();   // a .met still queued is listed too
    TakenUp known = takenUp();
    for (const QString& metPath : metFilesIn(m_tempDirs, kMetSuffix, /*subfolders*/ true)) {
        const QString key = QFileInfo(metPath).fileName().chopped(kMetSuffix.size());
        if (known.keys.contains(key))
            continue;
        if (!takeUp(metPath, readMet(metPath, m_landing.value(key)), known))
            break;
    }
    m_hadIndex = true;
    m_scannedOnce = true;
    m_categoryRemaps.steps.clear();
}

void Ed3kHosterJoin::launchScan()
{
    m_scanRunning = true;
    m_scanFull = false;
    m_scanKnown.reset();
    m_scanSeen.clear();
    m_scanUnknown.clear();
    m_scanUnknownLocal.clear();
    m_scanListed = false;
    m_scanLocalDirs.clear();
    for (const QString& d : std::as_const(m_tempDirs))
        if (!onNetworkVolume(d))
            m_scanLocalDirs.insert(d);
    dropScanHolds();
    // the resolver's scratch of the last run; nothing of it is used again (no ask before finishStart).
    // Not started yet: start() may join this scan
    const QString scratch = m_started ? QString() : scratchDir();
    scanMets(
        m_tempDirs, kMetSuffix, /*subfolders*/ true,
        [scratch] {
            if (!scratch.isEmpty())
                removeOldScratch(scratch);
            // was: flushBlobWrites(); running downloads kept the queue filled, a scan again
            // never got past it
        },
        [this, keys = itemKeys(), landing = m_landing](const QString& metPath) -> std::function<void()> {
            const QString key = QFileInfo(metPath).fileName().chopped(kMetSuffix.size());
            if (keys.contains(key))
                return {};
            auto e = std::make_shared<std::unique_ptr<Entry>>(readMet(metPath, landing.value(key)));
            return [this, metPath, e] { takeScanned(metPath, std::move(*e)); };
        },
        [this](bool last) { scanBatchDone(last); },
        [this](const QString& dir, const QStringList& paths, bool last) { scanListed(dir, paths, last); });
}

void Ed3kHosterJoin::takeScanned(const QString& metPath, std::unique_ptr<Entry> e)
{
    scanRead(QFileInfo(metPath).fileName().chopped(kMetSuffix.size()));
    if (m_scanFull)
        return;
    if (!m_scanKnown)
        m_scanKnown = takenUp();   // items added meanwhile
    if (m_scanKnown->keys.contains(QFileInfo(metPath).fileName().chopped(kMetSuffix.size())))
        return;
    if (!takeUp(metPath, std::move(e), *m_scanKnown))
        m_scanFull = true;
}

void Ed3kHosterJoin::scanBatchDone(bool last)
{
    m_scanKnown.reset();   // the list may change till the next batch
    // a batch is in: the list goes on, later batches start as taken up (takeUp)
    if (m_startState == StartState::Scanning) {
        m_startState = StartState::None;
        finishStart();
    }
    startScanned();
    if (!last)
        return;
    m_scanSeen.clear();
    m_scanUnknown.clear();
    m_scanUnknownLocal.clear();
    m_scanLocalDirs.clear();
    dropScanHolds();
    m_hadIndex = true;
    savePendingIndex();   // all taken up now: the next start knows whose each .met is
    m_scanRunning = false;
    m_scannedOnce = true;
    m_categoryRemaps.steps.clear();   // a scan again skips what this one read
    if (std::exchange(m_scanAgain, false))
        launchScan();
}

void Ed3kHosterJoin::scanListed(const QString& dir, const QStringList& paths, bool last)
{
    const bool local = !onNetworkVolume(dir);
    const QSet<QString> items = itemKeys();   // skipped by the scan (a scan again)
    for (const QString& path : paths) {
        const QString key = QFileInfo(path).fileName().chopped(kMetSuffix.size());
        m_scanSeen.insert(key);
        m_unlisted.remove(key);
        if (items.contains(key))
            m_pendingIndex.remove(key);
        else if (!m_pendingIndex.contains(key)) {
            m_scanUnknown.insert(key);   // older core, a copied-in .met: any package may get it
            if (local)
                m_scanUnknownLocal.insert(key);
        }
    }
    m_scanLocalDirs.remove(dir);
    if (!last)
        return;
    m_scanListed = true;
    // not there any more; an unplugged disk keeps its own, read once it is back
    if (std::ranges::none_of(m_tempDirs, [](const QString& d) { return volumeMissing(d); })) {
        // was: dropped at once; a cloud mount lists 48 of 490 at times, the next start then did
        // not know whose the others are
        const qint64 now = nowMs();
        const auto keep = [&](const QString& key) {
            if (m_scanSeen.contains(key))
                return true;
            auto since = m_unlisted.find(key);
            if (since == m_unlisted.end())
                since = m_unlisted.insert(key, now);
            return now - *since < kUnlistedKeepMs;
        };
        m_pendingIndex.removeIf([&](const auto& it) { return !keep(it.key()); });
        // of a move under way: its item is in the list
        m_landing.removeIf([&](const auto& it) { return !items.contains(it.key()) && !keep(it.key()); });
        m_unlisted.removeIf([this](const auto& it) { return !m_pendingIndex.contains(it.key()) && !m_landing.contains(it.key()); });
        if (!m_unlisted.isEmpty())
            logInfo(QStringLiteral("%1 unfinished download(s) known from the last run are not in the temp folders now, remembered for %2 days")
                        .arg(argStr(m_unlisted.size()), argStr(kUnlistedKeepMs / (24LL * 3600 * 1000))));
    }
}

void Ed3kHosterJoin::scanRead(const QString& key)
{
    m_pendingIndex.remove(key);
    m_scanUnknown.remove(key);
    m_scanUnknownLocal.remove(key);
}

QString Ed3kHosterJoin::pendingIndexFile() const
{
    return QDir(joinDir(QStringLiteral("hoster"))).filePath(QStringLiteral("pending.json"));
}

void Ed3kHosterJoin::savePendingIndex() const
{
    // no index and not all read: one of what is in would pass for the whole at the next start
    if (metsLoading() && !m_hadIndex && m_landing.isEmpty())
        return;
    QJsonObject keys;
    const auto add = [&keys](const QString& key, const PackageRef& pkg) {
        if (!key.isEmpty())
            keys.insert(key, QJsonArray{pkg.first, pkg.second});
    };
    // not read yet (a scan still running, listed or not): they stay in it
    for (auto it = m_pendingIndex.cbegin(); it != m_pendingIndex.cend(); ++it)
        add(it.key(), it.value());
    for (const auto& [id, e] : m_items)
        if (e->item.state != State::Complete)
            add(e->key, {e->item.package, e->item.destDir});
    QJsonObject o{{QStringLiteral("v"), 1}, {QStringLiteral("keys"), keys}};
    if (!m_landing.isEmpty()) {
        QJsonObject landing;
        for (auto it = m_landing.cbegin(); it != m_landing.cend(); ++it)
            landing.insert(it.key(), it.value());
        o.insert(QStringLiteral("landing"), landing);
    }
    if (!m_unlisted.isEmpty()) {
        QJsonObject unlisted;
        for (auto it = m_unlisted.cbegin(); it != m_unlisted.cend(); ++it)
            unlisted.insert(it.key(), it.value());
        o.insert(QStringLiteral("unlisted"), unlisted);
    }
    auto& writer = BackgroundFileWriter::instance();
    if (!keys.isEmpty() || QFileInfo::exists(pendingIndexFile()) || writer.pending(pendingIndexFile()))
        writer.writeProduced(pendingIndexFile(), [o = std::move(o)] { return QJsonDocument(o).toJson(QJsonDocument::Compact); }, {});
}

bool Ed3kHosterJoin::takeUp(const QString& metPath, std::unique_ptr<Entry> e, TakenUp& known)
{
    if (!e) {
        logWarning(QStringLiteral("%1 does not parse: left alone").arg(metPath));
        return true;
    }
    e->key = QFileInfo(metPath).fileName().chopped(kMetSuffix.size());
    Item& it = e->item;
    // was: a walk over all items per .met, for the link and for the package
    if (const Entry* same = find(known.urls.value(it.url)); same && same->item.state != State::Failed) {
        logWarning(QStringLiteral("%1: the link is an item already (%2)").arg(metPath, same->item.file));
        return true;
    }
    if (m_items.size() >= std::size_t(m_prefs.maxItems)) {
        logError(QStringLiteral("%1 not loaded, nor any .met after it: the hoster list is full (%2 items, YAML ed3k: hoster: maxItems)")
                     .arg(metPath).arg(m_prefs.maxItems));
        return false;
    }
    known.keys.insert(e->key);
    it.id = m_nextId++;
    if (const int to = m_categoryRemaps.apply(it.category); to != it.category) {
        it.category = to;
        e->metDirty = true;
    }
    if (it.state != State::Failed)
        known.urls.insert(it.url, it.id);
    // a package by its name: the one of that name here, else a new one
    if (!it.package.isEmpty()) {
        const auto pkg = known.packages.constFind({it.package, it.destDir});
        it.packageId = pkg != known.packages.constEnd() ? *pkg : m_nextPackageId++;
        known.packages.insert({it.package, it.destDir}, it.packageId);
    }
    Entry& ref = *e;
    m_items.emplace(it.id, std::move(e));
    logInfo(QStringLiteral("%1 taken up from %2 (%3 of %4 B)")
                .arg(argStr(ref.item.name), argStr(metPath), argStr(ref.item.done), argStr(ref.item.size)));
    changed(ref);
    if (const QString to = ref.run->landed; !to.isEmpty()) {
        ref.run.edit().landed.clear();
        // moved to incoming as the core went: only this .met was left
        m_landing.remove(ref.key);
        finishMoved(ref, to, m_prefs.extract && Ed3kHosterUnpack::isArchive(ref.item.name), false, {});
        return true;
    }
    switch (ref.item.state) {
    case State::Paused:
    case State::Gone:
    case State::Failed:
    case State::NoResolver:
        break;
    default:
        setState(ref, State::Queued, Reason::WaitingForNode);
    }
    if (m_started) {
        // was: a start's items only after its whole scan (an hour on a cloud mount, nothing went on)
        // was: each at once, in folder order; a batch's go on by priority (scanBatchDone)
        if (m_scanRunning) {
            m_scanStart.push_back(ref.item.id);
        } else {
            startLoaded(ref);
            pumpSession();
        }
    }
    return true;
}

void Ed3kHosterJoin::startScanned()
{
    if (m_scanStart.empty())
        return;
    std::vector<Entry*> loaded;
    loaded.reserve(m_scanStart.size());
    for (const quint32 id : std::exchange(m_scanStart, {}))
        if (Entry* e = find(id))
            loaded.push_back(e);
    startByPriority(std::move(loaded));
    pumpSession();
}

void Ed3kHosterJoin::startByPriority(std::vector<Entry*> loaded)
{
    // highest priority first: those take the streams free at start
    std::ranges::stable_sort(loaded, std::greater{}, [](const Entry* e) { return e->item.effectivePriority(); });
    for (Entry* e : loaded)
        startLoaded(*e);
}

void Ed3kHosterJoin::finishStart()
{
    if (!m_started)
        beginStart();
    if (auto* e = m_session.engine())
        (void)e->linkAllow(m_prefs.enabled);
    m_tick.start();
    // volumes deleted after unpacking: their links go out below with the rest
    loadDeleted();
    std::vector<Entry*> loaded;
    loaded.reserve(m_items.size());
    for (auto& [id, e] : m_items)
        loaded.push_back(e.get());
    startByPriority(std::move(loaded));
    queueRechecks(nowMs());
    refreshAccounts();
    checkStorage();   // done files on an unplugged disk
    confirmFailed();
    pumpSession();
}

void Ed3kHosterJoin::startLoaded(Entry& e)
{
    // its move ended while stopped
    const bool moved = !e.moving && std::exchange(e.resumeAfterMove, false);
    switch (e.item.state) {
    case State::Paused:
        if (moved) {
            e.tries = 0;
            begin(e);
        }
        break;
    case State::Failed:
        // failed on a quota (older builds capped its waits) or a full link table: asks again
        if (moved || e.item.reason == Reason::HosterQuota
            || (e.item.reason == Reason::LinkRefused && e.item.reasonArg == errorName(ffi::Error::Busy))) {
            e.tries = 0;
            begin(e);
        }
        break;
    case State::Complete:
    case State::Gone:
        break;
    case State::NoResolver:
        // not ready last run (e.g. Java not found yet): try again
        if (e.item.reason == Reason::ResolverNotReady)
            begin(e);
        break;
    default:
        begin(e);
    }
    // stale links wait for their recheck (queueRechecks), the rest go out now
    publishShared(e);
}

Ed3kHosterJoin::TakenUp Ed3kHosterJoin::takenUp() const
{
    TakenUp out;
    out.keys = itemKeys();
    for (const auto& [id, e] : m_items) {
        const Item& it = e->item;
        if (it.state != State::Failed && !out.urls.contains(it.url))
            out.urls.insert(it.url, id);
        if (it.packageId != 0 && !it.package.isEmpty() && !out.packages.contains({it.package, it.destDir}))
            out.packages.insert({it.package, it.destDir}, it.packageId);
    }
    return out;
}

QSet<QString> Ed3kHosterJoin::itemKeys() const
{
    QSet<QString> keys;
    keys.reserve(qsizetype(m_items.size()));
    for (const auto& [id, e] : m_items)
        keys.insert(e->key);
    return keys;
}

QJsonObject Ed3kHosterJoin::toJson(const Entry& e) const
{
    const Item& it = e.item;
    QJsonArray have;
    for (auto b = e.have.begin(); b != e.have.end();) {
        const std::uint64_t first = *b;
        std::uint64_t count = 0;
        while (b != e.have.end() && *b == first + count * kBlock) {
            ++count;
            ++b;
        }
        have.append(QJsonArray{qint64(first), qint64(count)});
    }
    // a quit before it landed: the next start only places it (was: read again from the hoster)
    if (wholeUnfinished(e.moving, e.root.has_value(), it, !e.have.empty()))
        have.append(QJsonArray{0, qint64((it.size + kBlock - 1) / kBlock)});
    QJsonArray links;
    for (const SharedLink& l : e.shared)
        links.append(QJsonObject{{QStringLiteral("url"), l.url},
                                 {QStringLiteral("checkedAt"), l.checkedAt},
                                 {QStringLiteral("offline"), l.offline},
                                 {QStringLiteral("aliasConfirmed"), l.aliasConfirmed},
                                 {QStringLiteral("reportCheckAt"), l.reportCheckAt}});
    QJsonObject o{{QStringLiteral("links"), links},
                  {QStringLiteral("have"), have},
                  {QStringLiteral("url"), it.url},
                  {QStringLiteral("host"), it.host},
                  {QStringLiteral("name"), it.name},
                  {QStringLiteral("size"), qint64(it.size)},
                  {QStringLiteral("added"), it.added},
                  {QStringLiteral("root"), it.rootHex},
                  {QStringLiteral("state"), int(it.state)},
                  {QStringLiteral("reason"), int(it.reason)},
                  {QStringLiteral("reasonArg"), it.reasonArg},
                  {QStringLiteral("mirrors"), QJsonArray::fromStringList(it.mirrors)},
                  {QStringLiteral("mirrorNo"), it.mirrorNo},
                  {QStringLiteral("tried"), QJsonArray::fromStringList(it.tried)}};
    if (it.viaProxy)
        o.insert(QStringLiteral("viaProxy"), e.proxyAuto ? 2 : 1);
    if (it.unverified) {
        o.insert(QStringLiteral("unverified"), true);
        o.insert(QStringLiteral("proofUntil"), e.proofUntil);
        if (!e.heldFiles.isEmpty())
            o.insert(QStringLiteral("heldFiles"), QJsonArray::fromStringList(e.heldFiles));
    }
    if (const QJsonObject bought = m_buyer && m_buyer->active(it.id) ? m_buyer->json(it.id) : e.proxy; !bought.isEmpty())
        o.insert(QStringLiteral("proxy"), bought);
    if (!e.hashName.isEmpty())
        o.insert(QStringLiteral("hashName"), e.hashName);
    if (e.claimed)
        o.insert(QStringLiteral("claimed"), true);
    if (e.extractNow != 0)
        o.insert(QStringLiteral("extract"), e.extractNow);
    if (it.generic)
        o.insert(QStringLiteral("generic"), true);
    if (it.retired)
        o.insert(QStringLiteral("retired"), true);
    if (wholeUnfinished(e.hashing || e.settling, e.root.has_value(), it, !e.have.empty())) {
        // a stop now: rootless again, what is on disk is hashed and the rest read
        o.insert(QStringLiteral("root"), QString());
        if (const std::uint64_t kept = wholeKept(it.size); kept > 0 && e.wholeAt > 0)
            o.insert(QStringLiteral("wholeAt"), qint64(std::min(e.wholeAt, kept)));
    } else if (e.wholeAt > 0 && !e.root) {
        o.insert(QStringLiteral("wholeAt"), qint64(e.wholeAt));
    }
    if (it.packageId != 0)
        o.insert(QStringLiteral("pkgName"), it.package);
    if (it.priority != 0)
        o.insert(QStringLiteral("prio"), it.priority);
    if (it.packageId != 0 && it.packagePriority != 0)
        o.insert(QStringLiteral("pkgPrio"), it.packagePriority);
    if (it.find != 0)
        o.insert(QStringLiteral("find"), it.find);
    if (it.packageId != 0 && it.packageFind != 0)
        o.insert(QStringLiteral("pkgFind"), it.packageFind);
    if (it.category != 0)
        o.insert(QStringLiteral("category"), it.category);
    if (!it.destDir.isEmpty())
        o.insert(QStringLiteral("destDir"), it.destDir);
    if (!it.passwords.isEmpty())
        o.insert(QStringLiteral("passwords"), QJsonArray::fromStringList(it.passwords));
    if (!it.metaRelease.isEmpty())
        o.insert(QStringLiteral("metaRelease"), it.metaRelease);
    if (!it.keptEntries.isEmpty()) {
        QJsonObject kept;
        for (auto k = it.keptEntries.cbegin(); k != it.keptEntries.cend(); ++k)
            kept.insert(k.key(), QJsonArray::fromStringList(k.value()));
        o.insert(QStringLiteral("entries"), kept);
    }
    return o;
}

void Ed3kHosterJoin::fromJson(const QJsonObject& o, Entry& e)
{
    Item& it = e.item;
    it.url = o.value(QStringLiteral("url")).toString();
    it.host = o.value(QStringLiteral("host")).toString();
    it.name = safeName(o.value(QStringLiteral("name")).toString(), kNoName);
    it.size = std::uint64_t(o.value(QStringLiteral("size")).toInteger());
    it.added = o.value(QStringLiteral("added")).toInteger();
    it.rootHex = o.value(QStringLiteral("root")).toString();
    it.state = State(std::clamp<qint64>(o.value(QStringLiteral("state")).toInteger(), 0, int(State::Failed)));
    it.reason = Reason(std::clamp<qint64>(o.value(QStringLiteral("reason")).toInteger(), 0, int(Reason::ProxyUnreachable)));
    it.reasonArg = o.value(QStringLiteral("reasonArg")).toString();
    for (const QJsonValue& m : o.value(QStringLiteral("mirrors")).toArray())
        if (const QString url = m.toString(); !url.isEmpty())
            it.mirrors << url;
    it.mirrorNo = int(o.value(QStringLiteral("mirrorNo")).toInteger());
    it.generic = o.value(QStringLiteral("generic")).toBool();
    e.claimed = o.value(QStringLiteral("claimed")).toBool();
    e.extractNow = std::clamp(o.value(QStringLiteral("extract")).toInt(), 0, 2);
    it.viaProxy = o.value(QStringLiteral("viaProxy")).toInt() > 0;
    e.proxyAuto = o.value(QStringLiteral("viaProxy")).toInt() == 2;
    it.unverified = o.value(QStringLiteral("unverified")).toBool();
    e.proofUntil = o.value(QStringLiteral("proofUntil")).toInteger();
    e.hashName = o.value(QStringLiteral("hashName")).toString();
    e.proxy = o.value(QStringLiteral("proxy")).toObject();
    for (const QJsonValue& f : o.value(QStringLiteral("heldFiles")).toArray())
        e.heldFiles << f.toString();
    it.retired = o.value(QStringLiteral("retired")).toBool();
    e.wholeAt = std::uint64_t(std::max<qint64>(0, o.value(QStringLiteral("wholeAt")).toInteger()));
    for (const QJsonValue& m : o.value(QStringLiteral("tried")).toArray())
        if (const QString url = m.toString(); !url.isEmpty())
            it.tried << url;
    if (const QString pkg = o.value(QStringLiteral("pkgName")).toString(); !pkg.isEmpty())
        it.package = safeName(pkg, kNoName);
    it.priority = std::clamp(o.value(QStringLiteral("prio")).toInt(), kMinPriority, kMaxPriority);
    it.packagePriority = std::clamp(o.value(QStringLiteral("pkgPrio")).toInt(), kMinPriority, kMaxPriority);
    it.find = std::clamp(o.value(QStringLiteral("find")).toInt(), -1, 1);
    it.packageFind = std::clamp(o.value(QStringLiteral("pkgFind")).toInt(), -1, 1);
    it.category = std::max(0, o.value(QStringLiteral("category")).toInt());
    it.destDir = o.value(QStringLiteral("destDir")).toString();
    it.metaRelease = o.value(QStringLiteral("metaRelease")).toString();
    for (const QJsonValue& pw : o.value(QStringLiteral("passwords")).toArray())
        if (const QString t = pw.toString(); !t.isEmpty())
            it.passwords << t;
    const QJsonObject kept = o.value(QStringLiteral("entries")).toObject();
    for (auto k = kept.begin(); k != kept.end(); ++k) {
        QStringList paths;
        for (const QJsonValue& p : k.value().toArray())
            if (const QString t = p.toString(); !t.isEmpty())
                paths << t;
        if (!paths.isEmpty())
            it.keptEntries.insert(k.key().toLower(), paths);
    }
    for (const QJsonValue& lv : o.value(QStringLiteral("links")).toArray()) {
        const QJsonObject lo = lv.toObject();
        SharedLink l;
        l.url = lo.value(QStringLiteral("url")).toString();
        l.checkedAt = lo.value(QStringLiteral("checkedAt")).toInteger();
        l.offline = lo.value(QStringLiteral("offline")).toBool();
        l.aliasConfirmed = lo.value(QStringLiteral("aliasConfirmed")).toBool(true);
        l.reportCheckAt = lo.value(QStringLiteral("reportCheckAt")).toInteger();
        if (l.url == it.url)
            l.url = it.url;   // mostly its own link: one string for both
        if (!l.url.isEmpty())
            e.shared << l;
    }
    // verified blocks: [first offset, count] runs
    for (const QJsonValue& run : o.value(QStringLiteral("have")).toArray()) {
        const QJsonArray r = run.toArray();
        const auto first = std::uint64_t(r.at(0).toInteger());
        const auto count = std::uint64_t(r.at(1).toInteger());
        for (std::uint64_t i = 0; i < count && first % kBlock == 0 && first + i * kBlock < it.size; ++i)
            e.have.insert(first + i * kBlock);
    }
}

std::unique_ptr<Ed3kHosterJoin::Entry> Ed3kHosterJoin::readMet(const QString& metPath, const QString& landed)
{
    const QByteArray raw = readBlob(metPath);
    const QJsonObject o = QJsonDocument::fromJson(raw).object();
    if (o.value(QStringLiteral("format")).toString() != kMetFormat || o.value(QStringLiteral("v")).toInt() != kMetVersion)
        return nullptr;
    auto e = std::make_unique<Entry>();
    fromJson(o, *e);
    e->run.edit().metSum = metSumOf(metPath, o);   // as on disk: what changes below is written
    Item& it = e->item;
    if (it.url.isEmpty() || it.state == State::Complete)
        return nullptr;
    it.file = metPath.chopped(4);   // the part file is the one beside it
    if (!landed.isEmpty() && it.size > 0 && !QFileInfo::exists(it.file) && QFileInfo(landed).size() == qint64(it.size)) {
        e->run.edit().landed = landed;
        e->root = rootFromHex(it.rootHex);
        it.verified = e->root.has_value();
        e->have.clear();
        e->wholeAt = 0;
        return e;
    }
    // a rooted item goes on from its verified blocks; else it starts over
    if (const auto root = rootFromHex(it.rootHex); root && it.size > 0 && QFileInfo(it.file).isFile()) {
        e->root = root;
        it.verified = true;
        for (const std::uint64_t off : e->have)
            it.done += std::min<std::uint64_t>(kBlock, it.size - off);
    } else {
        if (!e->have.empty())
            logHosterWarning(QStringLiteral("hoster: %1: no part file beside it, the download starts over").arg(metPath));
        e->have.clear();
        // rootless: the bytes kept go on after the restart (startRootless)
        if (e->wholeAt > 0 && QFileInfo(it.file).size() < qint64(e->wholeAt))
            e->wholeAt = 0;
        if (!it.viaProxy)
            loadHashState(*e);   // a restart goes on from it, no rehash
        it.done = e->wholeAt;
        if (it.viaProxy) {
            if (QFileInfo(it.file).isFile())
                it.done = Ed3kProxyPlan::fromJson(e->proxy).bytesHere();
            else
                e->proxy = Ed3kProxyBuyer::withoutPieces(e->proxy);
        }
    }
    return e;
}

void Ed3kHosterJoin::writeMet(Entry& e)
{
    if (e.item.file.isEmpty() || e.partAsking)
        return;
    // unplugged: the writer would make the folder anew; written once it is back (metDirty)
    if (!e.item.missing.isEmpty() && e.item.missing == QFileInfo(e.item.file).absolutePath())
        return;
    QJsonObject o = toJson(e);
    o.insert(QStringLiteral("format"), kMetFormat);
    o.insert(QStringLiteral("v"), kMetVersion);
    const QString path = metPathOf(e);
    // was: written at each state change: hundreds queued at a start and a stop, a slow mount
    // never got through them (shutdown hung, hash states behind them lost)
    QByteArray sum = metSumOf(path, o);
    if (sum == e.run->metSum && !blobWriteFailed(path)) {
        e.metDirty = false;
        return;
    }
    e.run.edit().metSum = std::move(sum);
    // its folder made by the writer: mkpath here stalled the core on a busy disk
    writeBlobLater(path, spanOf(QJsonDocument(o).toJson(QJsonDocument::Indented)));   // the writer logs a failure
    e.metDirty = false;
}

QByteArray Ed3kHosterJoin::metSumOf(const QString& path, QJsonObject o)
{
    // takeUp() makes all others Queued
    switch (State(o.value(QStringLiteral("state")).toInt())) {
    case State::Paused:
    case State::Gone:
    case State::Failed:
    case State::NoResolver:
    case State::Complete:
        break;
    default:
        o.remove(QStringLiteral("state"));
        o.remove(QStringLiteral("reason"));
        o.remove(QStringLiteral("reasonArg"));
    }
    QCryptographicHash h(QCryptographicHash::Md5);
    h.addData(path.toUtf8());
    h.addData(QJsonDocument(o).toJson(QJsonDocument::Compact));
    return h.result();
}

QString Ed3kHosterJoin::partPathFor(const Entry& e) const
{
    const QString dir = m_tempDirs.isEmpty() ? joinDir(QStringLiteral("hoster")) : tempDirForDest(m_tempDirs, destDirOf(e.item));
    return QDir(dir).filePath(e.key + kPartSuffix);
}

QString Ed3kHosterJoin::metPathOf(const Entry& e)
{
    return e.item.file + QStringLiteral(".met");
}

QString Ed3kHosterJoin::hashPathOf(const QString& partFile)
{
    return partFile + QStringLiteral(".hash");
}

void Ed3kHosterJoin::retryNotReady()
{
    // only on the flip to ready: a sidecar that dies also signals, and must not respawn in a loop
    const bool ready = m_resolver && m_resolver->available();
    const bool flipped = ready && !m_resolverReady;
    m_resolverReady = ready;
    if (m_started && !ready && m_resolver)   // e.g. "Downloading resolver plugins" -> failed
        for (auto& [id, e] : m_items)
            if (e->item.state == State::NoResolver && e->item.reason == Reason::ResolverNotReady)
                setState(*e, State::NoResolver, Reason::ResolverNotReady, m_resolver->unavailableReason());
    if (!m_started || !flipped)
        return;
    bool any = false;
    for (auto& [id, e] : m_items)
        if (e->item.state == State::NoResolver && e->item.reason == Reason::ResolverNotReady) {
            begin(*e);
            any = true;
        }
    if (any)
        pumpSession();
}


QString Ed3kHosterJoin::freePath(const QString& dir, const QString& name, const QSet<QString>& taken)
{
    const QFileInfo base(name);
    QString to = QDir(dir).filePath(name);
    for (int n = 1; (taken.contains(to) || QFileInfo::exists(to)) && n < 1000; ++n)
        to = QDir(dir).filePath(base.completeSuffix().isEmpty()
                                    ? QStringLiteral("%1 (%2)").arg(argStr(base.baseName()), argStr(n))
                                    : QStringLiteral("%1 (%2).%3").arg(argStr(base.baseName()), argStr(n), argStr(base.completeSuffix())));
    return to;
}

QString Ed3kHosterJoin::destDirOf(const Item& it) const
{
    const QString base = it.destDir.isEmpty() ? m_incomingDir : it.destDir;
    return it.package.isEmpty() ? base : QDir(base).filePath(packageFolder(it.package));
}

QString Ed3kHosterJoin::archiveDirOf(const Item& it) const
{
    // on the disk of the folder it unpacks into, like the part file it came from
    const QString base = m_tempDirs.isEmpty() ? joinDir(QStringLiteral("hoster")) : tempDirForDest(m_tempDirs, destDirOf(it));
    return QDir(base).filePath(QStringLiteral("hoster-archives/%1")
                                   .arg(it.package.isEmpty() ? QStringLiteral("_") : it.package));
}

namespace {

/// Unpacking, unpacked, or failed to: the choice is spent.
bool unpackStarted(const Ed3kHosterJoin::Item& it)
{
    using R = Ed3kHosterJoin::Reason;
    return it.state == Ed3kHosterJoin::State::Complete && it.reason != R::UnpackWaiting && it.reason != R::None;
}

} // namespace

QHash<QString, QStringList> Ed3kHosterJoin::keptEntries(quint32 packageId, quint32 itemId, bool* editable) const
{
    QHash<QString, QStringList> out;
    bool open = false;
    for (const auto& [id, ep] : m_items) {
        const Item& it = ep->item;
        if (!(packageId != 0 ? it.packageId == packageId : it.id == itemId))
            continue;
        open = open || !unpackStarted(it);
        for (auto k = it.keptEntries.cbegin(); k != it.keptEntries.cend(); ++k)
            out.insert(k.key(), k.value());
    }
    if (editable)
        *editable = open;
    return out;
}

bool Ed3kHosterJoin::setKeptEntries(quint32 packageId, quint32 itemId, const QHash<QString, QStringList>& entries)
{
    bool any = false;
    for (auto& [id, ep] : m_items) {
        Item& it = ep->item;
        if (!(packageId != 0 ? it.packageId == packageId : it.id == itemId) || unpackStarted(it))
            continue;
        any = true;
        if (it.keptEntries != entries) {
            it.keptEntries = entries;
            ep->metDirty = true;   // an unfinished item keeps it in its .met
            changed(*ep);
        }
    }
    if (any)
        save();
    return any;
}

void Ed3kHosterJoin::dropGoneRetired()
{
    struct Look {
        quint32 id = 0;
        QString file;
        QStringList needs;
    };
    QList<quint32> gone;
    std::vector<Look> looks;   // on a slow volume
    for (const auto& [id, e] : m_items) {
        if (!e->item.retired || e->moving || (e->root && isDeleted(*e->root)))
            continue;
        if (slowDisk(e->item.file))
            looks.push_back({id, e->item.file, storageOf(*e)});
        else if (!QFileInfo::exists(e->item.file) && !noteIfStorageGone(*e))   // unplugged: the file is still there
            gone << id;
    }
    dropRetired(gone);
    // one look at a time: a mount that hangs would take every ask thread
    if (looks.empty() || m_retiredLooking)
        return;
    m_retiredLooking = true;
    askDisk(
        [looks = std::move(looks)] {
            QHash<quint32, QString> gone;
            for (const Look& l : looks)
                if (!QFileInfo::exists(l.file) && std::ranges::none_of(l.needs, storageEntryGone))
                    gone.insert(l.id, l.file);
            return gone;
        },
        [this](const QHash<quint32, QString>& gone) {
            m_retiredLooking = false;
            if (!m_started)
                return;
            QList<quint32> ids;
            for (auto it = gone.cbegin(); it != gone.cend(); ++it)   // unless taken up again meanwhile
                if (const Entry* e = find(it.key()); e && e->item.retired && !e->moving && e->item.file == it.value()
                    && !(e->root && isDeleted(*e->root)))
                    ids << it.key();
            dropRetired(ids);
        });
}

void Ed3kHosterJoin::dropRetired(const QList<quint32>& gone)
{
    for (const quint32 id : gone) {
        Entry* e = find(id);
        logInfo(QStringLiteral("%1: the file of a removed item left incoming, its links are withdrawn").arg(e->item.host));
        for (SharedLink& l : e->shared)
            l.offline = true;
        publishShared(*e);
        m_aliasPending.erase(id);
        release(*e, false);
        m_items.erase(id);
    }
    if (!gone.isEmpty())
        save();
}

void Ed3kHosterJoin::queueUnpacks(const ListedSets* listed)
{
    // a running scan may bring more volumes of a set (a disk back): its package waits.
    // was: all of them, for the whole read of a slow mount
    if (m_unpack.busy())
        return;
    const bool unsure = scanUnsure();
    // was: any unknown .met held every package; ones on a cloud mount take hours to read. A set
    // elsewhere that looks whole goes on, a failure then counts only once the scan is through
    const bool localUnsure = m_scanRunning && (!m_scanLocalDirs.isEmpty() || !m_scanUnknownLocal.isEmpty());
    bool all = false;
    const QSet<quint32> unread = packagesLoading(&all);
    QSet<QString> looseUnread;   // folders of the ones without a package
    if (m_scanRunning)
        for (auto it = m_pendingIndex.cbegin(); it != m_pendingIndex.cend(); ++it)
            if (it->first.isEmpty() && !m_unlisted.contains(it.key()))
                looseUnread.insert(it->second);
    for (auto& [id, ep] : m_items) {
        Entry& e = *ep;
        if (e.item.state != State::Complete || e.item.reason != Reason::UnpackWaiting || e.item.retired || e.moving
            || !e.item.missing.isEmpty())
            continue;
        const bool asked = e.extractNow != 0;   // by the user: now, with what is there
        if (!asked && (!m_prefs.extract || e.scanHold || localUnsure || (unsure && onNetworkVolume(e.item.file))
                       || (m_scanRunning && (e.item.packageId == 0 ? looseUnread.contains(e.item.destDir)
                                                                   : unread.contains(e.item.packageId)))))
            continue;
        const QString dir = QFileInfo(e.item.file).absolutePath();
        if (m_droppingDirs.contains(dir))
            continue;   // an unpacked set of it is being deleted: a listing now shows half of it
        const QString key = Ed3kHosterUnpack::setKey(QFileInfo(e.item.file).fileName());
        // a volume of the set still on its way (same package): wait for it
        const bool pending = std::ranges::any_of(m_items, [&e, &key](const auto& p) {
            const Item& o = p.second->item;
            return o.packageId == e.item.packageId
                && (p.second->moving || (o.state != State::Complete && !o.missing.isEmpty())
                    || (o.state != State::Complete && o.state != State::Failed && o.state != State::Gone)) && Ed3kHosterUnpack::setKey(o.name) == key;
        });
        if (pending)
            continue;
        const bool slow = slowDisk(e.item.file);
        // the disk of the archives, or of the folder they go to, is unplugged: they wait for it
        if (!slow && noteIfStorageGone(e))
            continue;
        std::vector<Entry*> members;
        for (auto& [oid, op] : m_items)
            if (op->item.state == State::Complete && op->item.reason == Reason::UnpackWaiting
                && QFileInfo(op->item.file).absolutePath() == dir
                && Ed3kHosterUnpack::setKey(QFileInfo(op->item.file).fileName()) == key)
                members.push_back(op.get());
        const QString file = QFileInfo(e.item.file).absoluteFilePath();
        // was: always listed here; a slow volume took seconds to minutes, with the core standing
        if (slow) {
            QList<quint32> ids;
            for (const Entry* m : members)
                ids << m->item.id;
            if (!listed || listed->ids != ids || listed->dir != dir) {   // or another volume came meanwhile
                listSets(dir, ids, storageOf(e));
                continue;
            }
            if (!listed->gone.isEmpty()) {
                noteMissing(e, listed->gone);
                continue;
            }
        }
        const auto sets = slow ? listed->sets : Ed3kHosterUnpack::setsIn(dir);
        const auto set = std::ranges::find_if(sets, [&file](const Ed3kHosterUnpack::Set& s) {
            return std::ranges::any_of(s.volumes, [&file](const QString& v) { return QFileInfo(v).absoluteFilePath() == file; });
        });
        if (unsure && !asked && (set == sets.end() || !Ed3kHosterUnpack::gapless(*set))) {
            for (Entry* m : members)
                m->scanHold = true;
            continue;
        }
        if (set == sets.end() || set->headless) {
            for (Entry* m : members) {
                m->extractNow = 0;
                if (const QString to = std::exchange(m->unpackedTo, {}); !to.isEmpty()) {
                    // extracted before, only its archive went since
                    logWarning(QStringLiteral("cannot extract %1 again: the archive is gone").arg(m->item.name));
                    m->item.reason = Reason::Unpacked;
                    m->item.reasonArg = to;
                    changed(*m);
                    continue;
                }
                m->item.reason = Reason::UnpackFailed;   // not setState: Complete counted once
                m->item.reasonArg = set == sets.end() ? QStringLiteral("the archive is gone")
                                                      : QStringLiteral("the first volume is missing");
                changed(*m);
            }
            save();
            continue;
        }
        HosterUnpackJob job;
        job.firstVolume = set->firstVolume;
        job.archiveDir = dir;
        for (const Ed3kHosterUnpack::Set& s : sets)
            if (s.firstVolume != set->firstVolume)
                job.skip.insert(s.firstVolume);
        job.destDir = destDirOf(e.item);
        // an archive in incoming (extraction off): scratch stays in Temp, out of sharing
        job.scratchDir = QDir(dir.contains(QLatin1StringView("/hoster-archives/")) ? dir : archiveDirOf(e.item))
                             .filePath(QStringLiteral(".unpack"));
        job.overwrite = std::ranges::any_of(members, [](const Entry* m) { return m->extractNow == 2; });
        job.externalTool = thePrefs.usenetExternalUnpacker();
        // the package's passwords (typed ones first, then a container's), of every member
        for (const Entry* m : members)
            for (const QString& pw : m->item.passwords)
                if (!job.passwords.contains(pw))
                    job.passwords << pw;
        // then the user's list from Options > Files (all networks)
        for (const QString& pw : thePrefs.archivePasswords())
            if (!job.passwords.contains(pw))
                job.passwords << pw;
        job.nestedDepth = thePrefs.archiveRecursiveExtract() ? usenet::UsenetUnpacker::kNestedDepth : 0;
        job.deleteNestedArchives = m_prefs.deleteArchives;
        // entries the user chose of this package's archives (hoster.md §6.1)
        for (const Entry* m : members)
            for (auto k = m->item.keptEntries.cbegin(); k != m->item.keptEntries.cend(); ++k)
                for (const QString& p : k.value())
                    job.onlyEntries[k.key()].insert(p);
        if (!m_unpack.start(job))
            return;
        m_unpackUnsure = unsure && !asked;
        for (Entry* m : members) {
            m->item.reason = Reason::Unpacking;
            m->item.reasonArg = QStringLiteral("0");
            changed(*m);
        }
        logInfo(QStringLiteral("unpacking %1 into %2").arg(QFileInfo(set->firstVolume).fileName(), job.destDir));
        save();
        return;
    }
}

void Ed3kHosterJoin::dropScanHolds()
{
    for (auto& [id, e] : m_items)
        e->scanHold = false;
}

bool Ed3kHosterJoin::aliasDisagrees(const Entry& e, const QString& key)
{
    return e.claim && !e.claim->name.isEmpty() && Ed3kHosterUnpack::setKey(e.claim->name) != key;
}

void Ed3kHosterJoin::confirmFailed()
{
    struct Look {
        QList<quint32> ids;   ///< the failed ones
        QStringList files;    ///< they and the extracted ones
        QString dir;
        QString destDir;
        QSet<QString> only;
    };
    std::map<std::tuple<quint32, QString, QString>, Look> looks;
    for (const auto& [id, ep] : m_items) {
        const Item& it = ep->item;
        if (it.state != State::Complete || it.reason != Reason::UnpackFailed || it.retired || ep->moving)
            continue;
        const QString dir = QFileInfo(it.file).absolutePath();
        const QString key = Ed3kHosterUnpack::setKey(QFileInfo(it.file).fileName());
        if (key.isEmpty() || aliasDisagrees(*ep, key))
            continue;
        Look& l = looks[{it.packageId, dir, key}];
        l.ids << id;
        l.files << it.file;
        if (!l.dir.isEmpty())
            continue;   // its siblings are in
        l.dir = dir;
        for (const auto& [oid, op] : m_items) {
            const Item& o = op->item;
            if (o.packageId != it.packageId || o.state != State::Complete || o.reason != Reason::Unpacked
                || QFileInfo(o.file).absolutePath() != dir || Ed3kHosterUnpack::setKey(QFileInfo(o.file).fileName()) != key)
                continue;
            l.files << o.file;
            l.destDir = o.reasonArg;
            for (const QStringList& paths : o.keptEntries)
                l.only.unite(QSet<QString>(paths.cbegin(), paths.cend()));
        }
    }
    std::erase_if(looks, [](const auto& l) { return l.second.destDir.isEmpty(); });   // nothing of the set was extracted
    if (looks.empty())
        return;
    askDisk(
        [looks = std::move(looks)] {
            QHash<quint32, QString> proven;
            for (const auto& [key, l] : looks)
                if (!shuttingDown() && Ed3kHosterUnpack::extractedTo(l.dir, l.files, l.destDir, l.only))
                    for (const quint32 id : l.ids)
                        proven.insert(id, l.destDir);
            return proven;
        },
        [this](const QHash<quint32, QString>& proven) {
            bool any = false;
            for (auto it = proven.cbegin(); it != proven.cend(); ++it) {
                Entry* e = find(it.key());
                if (!e || e->item.state != State::Complete || e->item.reason != Reason::UnpackFailed)
                    continue;
                logInfo(QStringLiteral("%1 belongs to a set extracted to %2 already: not failed").arg(e->item.name, it.value()));
                e->item.reason = Reason::Unpacked;
                e->item.reasonArg = it.value();
                changed(*e);
                any = true;
            }
            if (any)
                save();
        });
}

void Ed3kHosterJoin::listSets(const QString& dir, const QList<quint32>& ids, const QStringList& needs)
{
    if (m_listingSets)
        return;   // one at a time; the tick asks again
    m_listingSets = true;
    askDisk(
        [dir, ids, needs] {
            ListedSets l{dir, ids, {}, {}};
            if (const auto at = std::ranges::find_if(needs, storageEntryGone); at != needs.end())
                l.gone = *at;
            else
                l.sets = Ed3kHosterUnpack::setsIn(dir);
            return l;
        },
        [this](const ListedSets& l) {
            m_listingSets = false;
            if (m_started && !m_stopping)
                queueUnpacks(&l);
        });
}

void Ed3kHosterJoin::onUnpacked(const HosterUnpackResult& r)
{
    if (r.ok) {
        unpackEnded(r, {});
        return;
    }
    // failed: was a disk unplugged?
    const QString dir = QFileInfo(r.firstVolume).absolutePath();
    const auto at = std::ranges::find_if(m_items, [&dir](const auto& p) {
        const Item& it = p.second->item;
        return it.state == State::Complete && it.reason == Reason::Unpacking && QFileInfo(it.file).absolutePath() == dir;
    });
    const auto look = [needs = at != m_items.end() ? storageOf(*at->second) : QStringList()] {
        const auto gone = std::ranges::find_if(needs, storageEntryGone);
        return gone != needs.end() ? *gone : QString();
    };
    if (slowDisk(r.firstVolume))
        askDisk(look, [this, r](const QString& gone) { unpackEnded(r, gone); });
    else
        unpackEnded(r, look());
}

void Ed3kHosterJoin::unpackEnded(const HosterUnpackResult& r, const QString& gone)
{
    const QString dir = QFileInfo(r.firstVolume).absolutePath();
    const QString key = Ed3kHosterUnpack::setKey(QFileInfo(r.firstVolume).fileName());
    const bool drop = r.ok && m_prefs.extract && m_prefs.deleteArchives;
    // a volume may still be in an unread .met: not failed yet
    const bool later = !r.ok && !r.passwordRequired && std::exchange(m_unpackUnsure, false);
    bool held = false;   // a volume bought through proxies and not proven (proxy.md §6.3)
    QSet<quint32> packages;
    quint32 first = 0;   // the set's first item
    for (auto& [id, ep] : m_items) {
        Entry& e = *ep;
        if (e.item.state != State::Complete || e.item.reason != Reason::Unpacking
            || QFileInfo(e.item.file).absolutePath() != dir
            || Ed3kHosterUnpack::setKey(QFileInfo(e.item.file).fileName()) != key)
            continue;
        packages.insert(e.item.packageId);
        if (first == 0)
            first = id;
        if (gone.isEmpty()) {
            e.extractNow = 0;
            e.unpackedTo.clear();
        }
        if (r.ok) {
            e.item.reason = Reason::Unpacked;
            e.item.reasonArg = destDirOf(e.item);
        } else if (!gone.isEmpty()) {   // unplugged meanwhile: again once it is back
            noteMissing(e, gone);
            e.item.reason = Reason::UnpackWaiting;
            e.item.reasonArg.clear();
        } else if (later) {
            e.item.reason = Reason::UnpackWaiting;
            e.item.reasonArg.clear();
            e.scanHold = scanUnsure();
        } else {
            e.item.reason = r.passwordRequired ? Reason::UnpackPassword : Reason::UnpackFailed;
            e.item.reasonArg = r.error;
        }
        if (e.item.unverified) {
            held = true;
            e.heldFiles = r.files;
        }
        changed(e);
    }
    // volumes given up earlier: this unpack read them (same name, package and folder)
    if (r.ok)
        for (auto& [id, ep] : m_items) {
            Entry& e = *ep;
            if (e.item.state != State::Complete || (e.item.reason != Reason::UnpackFailed && e.item.reason != Reason::UnpackPassword)
                || !packages.contains(e.item.packageId) || !r.volumes.contains(QFileInfo(e.item.file).absoluteFilePath())
                || Ed3kHosterUnpack::setKey(QFileInfo(e.item.file).fileName()) != key || aliasDisagrees(e, key))
                continue;
            e.item.reason = Reason::Unpacked;
            e.item.reasonArg = destDirOf(e.item);
            changed(e);
        }
    if (held && m_hold)
        m_hold(r.files, true);
    if (r.ok) {
        logInfo(QStringLiteral("unpacked %1: %2 file(s)").arg(argStr(QFileInfo(r.firstVolume).fileName()), argStr(r.files.size())));
        if (drop)
            dropVolumes(dir, r.volumes);
    } else {
        logWarning(QStringLiteral("cannot unpack %1: %2").arg(QFileInfo(r.firstVolume).fileName(), r.error));
    }
    save();
    if (!held)
        published(r.files);
    queueUnpacks();
    if (r.ok && first != 0)
        emit downloadFinished(first, r.files);
}

void Ed3kHosterJoin::dropVolumes(const QString& dir, const QStringList& volumes)
{
    const auto drop = [dir, volumes] {
        QStringList left;
        for (const QString& v : volumes)
            if (!QFile::remove(v) && QFileInfo::exists(v))
                left << v;
        QDir().rmdir(dir);
        return left;
    };
    if (!slowDisk(dir)) {
        (void)drop();
        keepDeletedVolumes(volumes);
        return;
    }
    // was: unlinked here, one by one. Their links are kept first: a quit meanwhile loses none
    keepDeletedVolumes(volumes);
    m_droppingDirs.insert(dir);
    askDisk(drop, [this, dir](const QStringList& left) {
        m_droppingDirs.remove(dir);
        for (const QString& v : left)
            logWarning(QStringLiteral("cannot delete the unpacked %1").arg(v));
        if (m_started && !m_stopping)
            queueUnpacks();
    });
}

void Ed3kHosterJoin::keepDeletedVolumes(const QStringList& volumes)
{
    const qint64 now = nowMs();
    for (auto& [id, ep] : m_items) {
        Entry& e = *ep;
        // a slow volume: they are being deleted
        if (!e.root || e.item.state != State::Complete || (!slowDisk(e.item.file) && QFileInfo::exists(e.item.file))
            || !std::ranges::any_of(volumes, [&e](const QString& v) { return QFileInfo(v).absoluteFilePath() == QFileInfo(e.item.file).absoluteFilePath(); }))
            continue;
        QStringList links;
        for (const SharedLink& l : e.shared)
            links << l.url;
        if (keepDeleted({*e.root, QString::number(id), -1, e.item.size, e.item.name, now, 0, links}))
            logInfo(QStringLiteral("%1: volume deleted after unpacking, its links stay published (%2 day(s) at most, rechecked)")
                        .arg(argStr(e.item.host), argStr(deletedDays())));
    }
}

void Ed3kHosterJoin::checkDeleted(qint64 now)
{
    // §3: no hoster is asked anything without the user's switch; asked at the next hourly turn
    if (!m_started || !m_prefs.enabled || !m_resolver || !m_resolver->available() || !m_session.engine())
        return;
    bool queued = false;
    for (const DeletedFile& f : deletedFiles()) {
        bool ok = false;
        const quint32 id = f.owner.toUInt(&ok);
        Entry* e = ok ? find(id) : nullptr;
        if (!e || !e->root || *e->root != f.root)
            continue;
        for (SharedLink& l : e->shared) {
            // queueRechecks asks a shorter recheckHours by itself
            if (l.checking || l.offline || now - l.checkedAt < kDeletedCheckMs || now < l.retryAt)
                continue;
            l.checking = true;
            const QString host = l.url == e->item.url ? e->item.host : QUrl(l.url).host();
            logDebug([&]() -> QString { return QStringLiteral("%1: rechecking the link of a deleted volume").arg(host); });
            m_probeQueue.append({l.url, host, now, e->item.id});
            queued = true;
        }
    }
    if (queued)
        pumpProbes();
}

void Ed3kHosterJoin::onDeletedEnded(const DeletedFile& f)
{
    bool ok = false;
    const quint32 id = f.owner.toUInt(&ok);
    Entry* e = ok ? find(id) : nullptr;
    if (!e)
        return;
    // the engine dropped its records (aliasEndDeleted): out of date here
    for (SharedLink& l : e->shared)
        l.aliasOut = false;
    e->hashOut = false;
    m_aliasPending.erase(id);
    if (e->item.retired) {
        release(*e, true);
        m_items.erase(id);
        save();
    }
}

void Ed3kHosterJoin::releaseArchives()
{
    QList<quint32> ids;
    for (const auto& [id, ep] : m_items) {
        const Entry& e = *ep;
        if (e.item.state == State::Complete && !e.item.retired && !e.moving && e.item.missing.isEmpty() && e.extractNow == 0
            && (e.item.reason == Reason::UnpackWaiting || e.item.reason == Reason::UnpackFailed
                || e.item.reason == Reason::UnpackPassword))
            ids << id;
    }
    batch([&] {   // saved once
        for (const quint32 id : std::as_const(ids)) {
            Entry* e = find(id);
            if (!e)
                continue;
            const QString error = moveDone(*e, destDirOf(e->item), true, [this](Entry* e, const QString& to) {
                if (!e)
                    return;
                e->item.reason = Reason::None;
                e->item.reasonArg.clear();
                if (!e->item.unverified)
                    published({to});
            });
            if (!error.isEmpty())
                logWarning(QStringLiteral("cannot move \"%1\" to incoming: %2").arg(e->item.name, error));
        }
        save();
    });
}

void Ed3kHosterJoin::published(const QStringList& files)
{
    if (m_published && !files.isEmpty())
        m_published(files);
}

void Ed3kHosterJoin::shareDone(Entry& e)
{
    // the values are needed once only: the engine keeps its own copy
    const ffi::Bytes blocks = e.run ? std::exchange(e.run.edit().blocks, {}) : ffi::Bytes{};
    // was: gone with the engine's copy at a stop, the file was read again after a restart
    if (m_hashed && m_prefs.shareFiles && !e.item.unverified && e.root && e.item.size > 0 && !blocks.empty())
        m_hashed(e.item.file, FileHash{*e.root, e.item.size, blocks});
    // stopped (a move ended after it): the share list has the file
    if (!m_started || !m_prefs.shareFiles || e.item.unverified || !e.root || e.item.size == 0 || sharedElsewhere(*e.root))
        return;
    // more than one block: no values, no serving (§7.2); eD2K's hash brings them
    if (blocks.empty() && e.item.size > kBlock)
        return;
    const QByteArray n = QFileInfo(e.item.file).fileName().toUtf8();
    const std::string name(n.constData(), std::size_t(n.size()));
    if (!shareMember(ffi::SharedFile{*e.root, e.item.size, name, std::nullopt, std::nullopt, ffi::Have::complete(), std::span{blocks}},
                     ownerOf(e.item.id), 0))
        return;
    // sources 1: this node, the file held complete (Protocol.md §10.7)
    const ffi::FileInfo info{*e.root, e.item.size, name, std::nullopt, 1, 0, 0, 0, 0, 0};
    if (auto ok = Ed3kJoinBase::publishShared(info); !ok)
        logDebug([&]() -> QString { return QStringLiteral("publish of \"%1\" failed (error %2)").arg(e.item.name, errorName(ok.error())); });
    logInfo(QStringLiteral("%1 shared on ed3k").arg(QFileInfo(e.item.file).fileName()));
}

void Ed3kHosterJoin::unshareDone(const Entry& e)
{
    if (!e.root)
        return;
    if (const Shared* s = sharedOf(*e.root); s && s->owner == ownerOf(e.item.id))
        unshare(*e.root);
}

void Ed3kHosterJoin::releaseShare(const ffi::Root& root)
{
    if (const Shared* s = sharedOf(root); !s || idOf(s->owner) == 0)
        return;
    forgetShare(root);
    logDebug([&]() -> QString { return QStringLiteral("%1 is served by the share list now").arg(hexOf(root.bytes).left(16)); });
}

bool Ed3kHosterJoin::rereadLater(Ask& a)
{
    const QString done = a.path.endsWith(QLatin1StringView(".part")) ? a.path.chopped(5) : QString();
    if (!done.isEmpty() && QFileInfo(done).isFile())
        a.path = done;
    return ++a.readFailures <= kMaxReadFailures;
}

bool Ed3kHosterJoin::tailAllowed(const Entry& e) const
{
    // Only where a second open costs nothing but its bytes: a direct web file, or a premium
    // login (own or multi-hoster) with a connection to spare. A free hoster would ask another
    // puzzle or a wait of minutes (the player gives up after 60 s) and may count it as a
    // second download against its limit; a premium one with one connection may break the first.
    if (activeStreams() + int(m_tails.size()) >= int(m_prefs.maxStreams))
        return false;
    return e.item.generic || (accountTier(e.item.host) >= 2 && streamsAt(e.item.host) >= 2);
}

void Ed3kHosterJoin::startTail(Entry& e, std::uint64_t offset)
{
    // why: the hoster's stream comes in file order, and an MP4 with its index (moov) at the end
    // plays only once that index is read, i.e. after the whole download. The rest of a seek
    // waits for the stream: fetching the middle twice would cost a lot of traffic.
    if (e.root || e.item.muxed || e.run->tailFailed || e.item.state != State::Downloading || !e.link
        || e.item.size == 0 || offset <= e.item.done || offset >= e.item.size || offset + kTailSpan < e.item.size
        || !m_resolver || !m_resolver->available())
        return;
    if (offset - e.item.done <= e.item.speed * kTailCatchUpS)
        return;   // the stream gets there while the player waits
    if (e.run->tailTask) {
        if (offset >= e.run->tailFrom)
            return;   // the running one gets there, it goes to the end
        endTail(e.run->tailTask, true);
    }
    if (!tailAllowed(e))
        return;
    Ask a;
    a.link = e.link;   // the item's own link for openAccount (a multi-hoster may take it)
    a.item = e.item.id;
    a.kind = ED3K_LINK_OPEN;
    a.url = e.item.url;
    a.have = offset;
    a.dir = QDir(workDir(e.item.id)).filePath(QStringLiteral("tail-%1").arg(++m_sideDirs));
    removeDirTree(a.dir);
    QDir().mkpath(a.dir);
    // JD resumes from where its part file ends: a sparse one that long, nothing copied
    QFile part(QDir(a.dir).filePath(QStringLiteral("data.part")));
    if (!part.open(QIODevice::WriteOnly) || ((void)markFileSparse(part), !part.resize(qint64(offset)))) {
        logWarning(QStringLiteral("cannot prepare a tail fetch in %1: %2").arg(a.dir, part.errorString()));
        dropAskDir(a.dir);
        e.run.edit().tailFailed = true;
        return;
    }
    part.close();
    const auto account = openAccount(e, a.url, a);
    const auto task = m_resolver->open(a.url, account, a.dir, offset);
    logInfo(QStringLiteral("%1: a player reads %2 at %3 of %4, its end is fetched ahead of the stream")
                .arg(argStr(e.item.host), argStr(e.item.name), argStr(offset), argStr(e.item.size)));
    e.run.edit().tailTask = task;
    e.run.edit().tailFrom = offset;
    e.run.edit().tailAt = offset;
    m_tails[task] = std::move(a);
}

std::optional<std::uint64_t> Ed3kHosterJoin::tailHeld(Entry& e, std::uint64_t offset)
{
    if (e.root)
        return std::nullopt;
    if (offset >= e.run->tailFrom && offset < e.run->tailAt)
        return std::max(e.run->tailAt, e.item.done);
    if (offset < e.item.done)
        return std::nullopt;
    startTail(e, offset);
    if (e.run->tailTask && offset >= e.run->tailFrom)
        return offset;   // the tail fetch gets there
    return std::nullopt;
}

void Ed3kHosterJoin::onTailEvent(Ed3kResolver::TaskId task, const ResolverEvent& ev)
{
    using K = ResolverEvent::Kind;
    Ask& a = m_tails.at(task);
    Entry* e = find(a.item);
    if (!e || e->run->tailTask != task) {
        endTail(task, !ev.isFinal());
        return;
    }
    const auto fail = [&](const QString& why) {
        logInfo(QStringLiteral("%1: no tail fetch: %2").arg(e->item.host, why));
        e->run.edit().tailFailed = true;
        endTail(task, !ev.isFinal());
    };
    switch (ev.kind) {
    case K::Status:
        return;
    case K::Progress:
    case K::Done:
        if (ev.muxed)
            return fail(QStringLiteral("muxed"));
        if (!ev.path.isEmpty())
            a.path = ev.path;
        if (ev.kind == K::Done) {
            a.done = true;
            a.onDisk = ev.size;
        } else {
            a.onDisk = std::max(a.onDisk, ev.bytes);
        }
        if (!a.opened) {
            // told once: did the hoster start at the offset
            if (!ev.from) {
                if (ev.kind == K::Done)
                    fail(QStringLiteral("the resolver tells no start"));
                return;
            }
            if (*ev.from < a.have)
                return fail(QStringLiteral("the hoster cannot resume"));
            a.opened = true;
            a.fed = a.have;
        }
        copyTail(task);
        return;
    case K::Puzzle:
        if (m_resolver)
            m_resolver->answerPuzzle(ev.puzzle, {});
        return fail(QStringLiteral("puzzle"));
    case K::Failed:
        // the sparse front fails any whole-file checksum JD checks at the end: the bytes are in
        if (a.opened && ev.code == QLatin1StringView("hash")) {
            a.done = true;
            a.onDisk = std::max(a.onDisk, std::uint64_t(std::max<qint64>(0, QFileInfo(a.path).size())));
            copyTail(task);
            return;
        }
        return fail(ev.code);
    default:
        // a wait, a login code, a failure: the player gives up long before
        return fail(ev.code.isEmpty() ? ev.text : ev.code);
    }
}

void Ed3kHosterJoin::copyTail(Ed3kResolver::TaskId task)
{
    const auto it = m_tails.find(task);
    if (it == m_tails.end())
        return;
    Ask& a = it->second;
    if (a.reading || !a.opened)
        return;
    if (a.fed >= a.onDisk) {
        if (a.done)
            endTail(task, false);
        return;
    }
    a.reading = true;
    const auto len = std::uint32_t(std::min<std::uint64_t>(kFeedChunk, a.onDisk - a.fed));
    readInBackground(ownerOf(a.item) + QStringLiteral("-tail"), {FileRead{a.path, a.fed, len}},
                     [this, task](ReadResults r) { tailCopied(task, r.empty() ? std::nullopt : std::move(r.front())); });
}

void Ed3kHosterJoin::tailCopied(Ed3kResolver::TaskId task, std::optional<QByteArray> data)
{
    const auto it = m_tails.find(task);
    if (it == m_tails.end())
        return;
    Ask& a = it->second;
    a.reading = false;
    Entry* e = find(a.item);
    // never into a file the item let go of (finish() moved it)
    if (!e || e->run->tailTask != task || e->item.state == State::Complete) {
        endTail(task, true);
        return;
    }
    if (!data) {
        if (!rereadLater(a)) {
            logWarning(QStringLiteral("cannot read the tail fetch's file %1").arg(a.path));
            e->run.edit().tailFailed = true;
            endTail(task, true);
            return;
        }
        QTimer::singleShot(kReadRetryMs, this, [this, task] { copyTail(task); });
        return;
    }
    a.readFailures = 0;
    // the stream writes the same bytes again when it gets there; only its bytes are hashed.
    // The next read once written (a failed write releases the item, this tail too)
    a.reading = true;
    const auto n = std::uint64_t(data->size());
    writeAt(*e, a.fed, std::move(*data), [this, task, n](Entry& e) {
        const auto at = m_tails.find(task);
        if (at == m_tails.end())
            return;
        at->second.reading = false;
        at->second.fed += n;
        count(&HosterCounters::hosterBytes, n);
        e.run.edit().tailAt = std::max(e.run->tailAt, at->second.fed);
        if (!m_stopping)
            copyTail(task);
    });
}

void Ed3kHosterJoin::endTail(Ed3kResolver::TaskId task, bool cancel)
{
    auto node = m_tails.extract(task);
    if (node.empty())
        return;
    const Ask& a = node.mapped();
    if (cancel && m_resolver)
        m_resolver->cancel(task);
    if (!a.via.isEmpty() && a.fed > a.have)
        chargeDebrid(a, a.fed - a.have);
    dropAskDir(a.dir, true);   // JD may still write
    if (Entry* e = find(a.item); e && e->run->tailTask == task)
        e->run.edit().tailTask = 0;
}

bool Ed3kHosterJoin::autoProxy(const Entry& e) const
{
    // the user's switch, a hoster without a premium login, nothing had from the link yet; a link
    // that may carry the user's login or session only goes out when the user says so (§12)
    return m_buyer && m_prefs.proxyBuy == 2 && !e.proxyAutoTried && !e.item.generic && !e.item.viaProxy
        && e.wholeAt == 0 && e.have.empty() && accountTier(e.item.host) < 2 && !linkLooksPrivate(e.item.url);
}

void Ed3kHosterJoin::beginProxy(Entry& e)
{
    e.nextAskAt = 0;
    if (!m_buyer || m_prefs.proxyBuy == 0) {
        setState(e, State::NeedsUser, Reason::ProxyOff);
        return;
    }
    if (!m_session.engine()) {
        setState(e, State::Queued, Reason::WaitingForNode);
        return;
    }
    // the hoster's checksum by our own Check: what proves the file at the end (§6.3)
    if (auto* r = e.run.get()) {
        r->ownResumable.reset();
        r->ownMirrors.clear();
        r->linkChecks.clear();
    }
    checkProxyLinks(e);
    if (e.root && !e.have.empty())
        startProxy(e, e.root, e.item.size, {});
    else
        lookUp(e);
}

QStringList Ed3kHosterJoin::proxyMirrors(const Entry& e) const
{
    // a link that may carry the user's login or session is never sent unasked (§12)
    QStringList out;
    for (const QString& url : e.item.mirrors + e.item.tried)
        if (out.size() < kMaxProxyMirrors && url != e.item.url && !out.contains(url) && !linkLooksPrivate(url)
            && !Ed3kProxyBuyer::publicLink(url).isEmpty())
            out << url;
    return out;
}

void Ed3kHosterJoin::checkProxyLinks(Entry& e)
{
    if (!m_resolver || !m_resolver->available())
        return;
    const auto check = [this, &e](const QString& url) {
        const QString host = QUrl(url).host().toLower();
        auto account = accountFor(host);
        if (account)
            account->premium = ownTraffic(host);   // what its plugin then resumes
        m_proxyChecks[m_resolver->check(url, account)] = {e.item.id, url};
    };
    check(e.item.url);
    // §7.1: their checksums show whether they are the same file
    // was: only mirrors at a hoster with an own account, for samples
    for (const QString& url : proxyMirrors(e))
        check(url);
}

void Ed3kHosterJoin::startProxy(Entry& e, const std::optional<ffi::Root>& root, std::uint64_t size,
                                const std::vector<ffi::Key32>& publishers, std::uint32_t sites)
{
    e.nextAskAt = 0;
    if (e.item.file.isEmpty())
        e.item.file = partPathFor(e);
    std::vector<ffi::NodeId> nodes;
    for (const ffi::Key32& k : publishers)
        nodes.push_back(ffi::nodeIdOfKey(k));
    const auto look = [file = e.item.file] {
        QDir().mkpath(QFileInfo(file).path());
        return QFileInfo(file).isFile();
    };
    if (!slowDisk(e.item.file)) {
        startBuy(e, look(), root, size, nodes, sites);
        return;
    }
    setState(e, State::Queued, Reason::ProxySearching);
    askDisk(look, [this, id = e.item.id, ask = ++e.partAsk, root, size, nodes, sites](bool there) {
        // not one let go of meanwhile (a pause, a stop, begun anew)
        if (Entry* e = find(id); e && e->partAsk == ask && !e->moving && m_started && m_buyer)
            startBuy(*e, there, root, size, nodes, sites);
    });
}

void Ed3kHosterJoin::startBuy(Entry& e, bool partThere, const std::optional<ffi::Root>& root, std::uint64_t size,
                              const std::vector<ffi::NodeId>& nodes, std::uint32_t sites)
{
    if (!partThere)
        e.proxy = Ed3kProxyBuyer::withoutPieces(e.proxy);
    if (!e.root)
        e.item.done = Ed3kProxyPlan::fromJson(e.proxy).bytesHere();
    setState(e, State::Queued, Reason::ProxySearching);
    const quint32 id = e.item.id;
    (void)m_buyer->start(id, e.item.url, root ? size : 0, e.proxy, root, nodes, false, sites);
    if (m_buyer->active(id)) {
        m_buyer->setMirrors(id, proxyMirrors(e));
        const auto checks = e.run->linkChecks;
        for (const auto& c : checks)
            m_buyer->ownCheck(id, c.url, c.size, c.hashType, c.hash);
    }
    touch(e);
}

void Ed3kHosterJoin::onProxyPhase(quint32 id, int phase, const QString& arg, qint64 until)
{
    using P = Ed3kProxyBuyer::Phase;
    Entry* e = find(id);
    if (!e || !e->item.viaProxy || e->item.state == State::Complete || e->item.state == State::Paused || e->hashing)
        return;
    const auto p = P(phase);
    // chosen by the switch, of no use here: the link itself instead
    if (e->proxyAuto && m_buyer && m_buyer->bytesHere(id) == 0
        && (p == P::NoProxies || p == P::OverPrice || p == P::NoCredits || p == P::Hiding || p == P::BadLink
            || p == P::TooLarge || p == P::Gone)) {
        QMetaObject::invokeMethod(this, [this, id] {
            Entry* x = find(id);
            if (m_stopping || !x || !x->item.viaProxy || !x->proxyAuto)
                return;
            logInfo(QStringLiteral("%1: no hoster proxy of use, downloading from the link").arg(x->item.host));
            release(*x, true);
            x->item.viaProxy = false;
            x->proxyAuto = false;
            x->proxyAutoTried = true;
            begin(*x);
            save();
            pumpSession();
        }, Qt::QueuedConnection);
        return;
    }
    const auto wait = [this, e, until](Reason r, const QString& a = {}) {
        setState(*e, State::Waiting, r, a);
        e->item.waitUntil = until * 1000;
        changed(*e);
    };
    logProxyPhase(*e, phase, arg, until);
    switch (p) {
    case P::Idle: break;
    case P::Searching: setState(*e, State::Queued, Reason::ProxySearching); break;
    case P::NoProxies: wait(Reason::ProxyNone); break;
    case P::OverPrice: wait(Reason::ProxyOverPrice, arg); break;
    case P::NoCredits: wait(Reason::ProxyNoCredits, arg); break;
    case P::LedgerDown: wait(Reason::ProxyLedgerDown); break;
    case P::Unreachable: wait(Reason::ProxyUnreachable); break;
    case P::Hiding: setState(*e, State::NeedsUser, Reason::ProxyHiding); break;
    case P::Checking: setState(*e, State::Checking, Reason::ProxyChecking); break;
    case P::Queued: setState(*e, State::Queued, Reason::ProxyQueued, arg); break;
    case P::Downloading: setState(*e, State::Downloading, Reason::ViaProxy, arg); break;
    case P::Paused: wait(Reason::ProxyPaused); break;
    case P::SpendCap: wait(Reason::ProxySpendCap); break;
    case P::TooLarge: setState(*e, State::Failed, Reason::ProxyTooLarge, arg); break;
    case P::Disputed: wait(Reason::ProxyDisputed); break;
    case P::Verifying: setState(*e, State::Downloading, Reason::ProxyVerifying); break;
    case P::Changed: setState(*e, State::Failed, Reason::ProxyChanged); break;
    case P::Gone: setState(*e, State::Gone, Reason::Removed); break;
    case P::BadLink: setState(*e, State::Failed, Reason::LinkRefused, QStringLiteral("invalid")); break;
    }
}

void Ed3kHosterJoin::logProxyPhase(Entry& e, int phase, const QString& arg, qint64 until)
{
    using P = Ed3kProxyBuyer::Phase;
    // a retry's search is no news; what comes of it is, when it changed
    if (P(phase) == P::Searching && e.proxyLogged >= 0)
        return;
    if (std::exchange(e.proxyLogged, phase) == phase)
        return;
    const auto credits = [](const QString& micro) { return QString::number(micro.toDouble() / 1e6); };
    QString text;
    switch (P(phase)) {
    case P::Searching: text = QStringLiteral("looking for premium uploaders of %1").arg(e.item.host); break;
    case P::NoProxies: text = QStringLiteral("no premium uploader found for %1").arg(e.item.host); break;
    case P::OverPrice: text = QStringLiteral("premium uploaders ask more than your limit (from %1 credits per MiB)").arg(credits(arg)); break;
    case P::NoCredits:
        text = arg == u"balance" ? QStringLiteral("not enough credits")
             : arg == u"unread"  ? QStringLiteral("waiting for the credit balance")
                                 : QStringLiteral("credits are off");
        break;
    case P::Hiding: text = QStringLiteral("not through proxies while hiding"); break;
    case P::Checking: text = QStringLiteral("proxies check the link"); break;
    case P::Queued: text = QStringLiteral("queued at a proxy, position %1").arg(arg); break;
    case P::Downloading: text = QStringLiteral("downloading through %1 proxy(s)").arg(arg); break;
    case P::Paused: text = QStringLiteral("the proxies are busy or their budget is used up"); break;
    case P::SpendCap: text = QStringLiteral("your daily limit for proxies is reached"); break;
    case P::TooLarge: text = QStringLiteral("only one proxy and nothing to compare it with, the file is too large for that"); break;
    case P::Disputed: text = QStringLiteral("two proxies sent different bytes, waiting for a third"); break;
    case P::Verifying: text = QStringLiteral("whole, looking for proof of the file"); break;
    case P::Changed: text = QStringLiteral("the hoster replaced the file"); break;
    case P::Gone: text = QStringLiteral("the hoster says the file was removed"); break;
    case P::BadLink: text = QStringLiteral("the link was refused"); break;
    case P::LedgerDown: text = QStringLiteral("paused, the credit ledger cannot be reached"); break;
    case P::Unreachable: text = QStringLiteral("the proxies can't be reached"); break;
    case P::Idle: return;
    }
    if (until > 0)
        text += QStringLiteral(", next try at %1").arg(QDateTime::fromSecsSinceEpoch(until).toString(QStringLiteral("HH:mm")));
    logInfo(QStringLiteral("proxy download of %1: %2").arg(e.item.name, text));
}

void Ed3kHosterJoin::onProxyBlock(quint32 id, quint64 offset, const QByteArray& data, bool rooted)
{
    Entry* e = find(id);
    if (!e || e->item.state == State::Complete || (rooted && (e->have.contains(offset) || e->writing.contains(offset))))
        return;
    if (rooted)
        e->writing.insert(offset);
    writeAt(*e, offset, data, [this, offset, rooted, losses = e->proxyLosses, n = std::uint64_t(data.size())](Entry& e) {
        if (rooted)
            e.writing.erase(offset);
        // rooted meanwhile (onProxyVerified): done is counted from have now
        if (e.item.state == State::Complete || (rooted ? e.have.contains(offset) : bool(e.root)))
            return;
        if (!rooted && losses != e.proxyLosses && m_buyer)
            e.item.done = m_buyer->bytesHere(e.item.id);   // maybe of a piece thrown away meanwhile
        else
            e.item.done += n;
        // was: peerBytes; proxy pieces apart (Statistics › Hoster)
        count(&HosterCounters::proxyBytes, n);
        touch(e);
        if (rooted && e.root) {
            e.have.insert(offset);
            checkComplete(e);
        }
    });
}

void Ed3kHosterJoin::onProxyLost(quint32 id, const QList<quint32>& pieces)
{
    Entry* e = find(id);
    if (!e || e->item.state == State::Complete)
        return;
    ++e->proxyLosses;
    for (const quint32 i : pieces)
        for (std::uint64_t k = 0; k < Ed3kProxyPlan::kPiece / kBlock; ++k)
            e->have.erase(std::uint64_t(i) * Ed3kProxyPlan::kPiece + k * kBlock);
    if (e->root) {
        e->item.done = 0;
        for (const std::uint64_t off : e->have)
            e->item.done += std::min<std::uint64_t>(kBlock, e->item.size - off);
    } else if (m_buyer) {
        e->item.done = m_buyer->bytesHere(id);
    }
    logWarning(QStringLiteral("%1: %2 piece(s) from a proxy thrown away").arg(argStr(e->item.name), argStr(pieces.size())));
    touch(*e);
    changed(*e);
}

void Ed3kHosterJoin::onProxyWhole(quint32 id)
{
    Entry* e = find(id);
    if (!e || !m_buyer || !m_buyer->active(id) || m_stopping)
        return;
    if (e->item.state == State::Complete) {   // a later look for proof
        m_buyer->verify(id);
        return;
    }
    if (e->root) {
        checkComplete(*e);
        return;
    }
    // §6.3: any link's own checksum, a CRC only without a better one
    if (!Ed3kProxyPlan::strongHash(e->hashType, e->hash) || !digestKnown(e->hashType))
        for (const auto& [type, value] : m_buyer->checksums(id))
            if (digestKnown(type)) {
                e->hashType = type;
                e->hash = value;
                break;
            }
    if (m_buyer->info(id).kadOnly)
        logWarning(QStringLiteral("%1: only Kad records say that its links are one file").arg(e->item.name));
    // a hash of the own Check is the stronger proof; without one an ALIAS record may
    if (!checkHash(*e))
        m_buyer->verify(id);
}

void Ed3kHosterJoin::onProxyVerified(quint32 id, const QByteArray& root)
{
    Entry* e = find(id);
    if (!e || !m_buyer || root.size() != 32 || m_stopping)
        return;
    ffi::Root r;
    std::copy_n(reinterpret_cast<const std::uint8_t*>(root.constData()), 32, r.bytes.begin());
    if (e->item.state == State::Complete) {
        if (!e->item.unverified)
            return;
        const bool vouched = m_buyer->ownVouched(id);
        const QStringList mirrors = m_buyer->ownVouchedMirrors(id);
        e->proxy = m_buyer->json(id);
        m_buyer->stop(id);
        e->item.unverified = false;
        e->root = r;
        e->item.rootHex = hexOf(r.bytes);
        e->item.verified = true;
        logInfo(QStringLiteral("%1 is proven now (ed3k root), shared from here on").arg(e->item.name));
        QStringList files = std::exchange(e->heldFiles, {});
        // its archives of one set are proven one by one: shared once the last is
        const bool others = std::ranges::any_of(m_items, [&](const auto& p) {
            return p.first != id && p.second->item.unverified && p.second->heldFiles == files && !files.isEmpty();
        });
        if (e->item.reason == Reason::None)
            files << e->item.file;
        if (!others && !files.isEmpty()) {
            if (m_hold)
                m_hold(files, false);
            published(files);
        }
        if (vouched)
            shareOwnLink(*e, !e->hashName.isEmpty());
        for (const QString& url : mirrors)
            shareLink(*e, url, false);
        changed(*e);
        save();
        return;
    }
    if (!m_buyer->active(id) || e->hashing)
        return;
    const bool whole = m_buyer->info(id).phase == Ed3kProxyBuyer::Phase::Verifying;
    settleWrites(*e);   // its pieces are served to peers next
    e->root = r;
    e->item.rootHex = hexOf(r.bytes);
    e->item.verified = true;
    for (const std::uint32_t i : m_buyer->piecesHere(id)) {
        const std::uint64_t from = std::uint64_t(i) * Ed3kProxyPlan::kPiece;
        for (std::uint64_t off = from; off < std::min(from + Ed3kProxyPlan::kPiece, e->item.size); off += kBlock)
            e->have.insert(off);
    }
    e->item.done = 0;
    for (const std::uint64_t off : e->have)
        e->item.done += std::min<std::uint64_t>(kBlock, e->item.size - off);
    touch(*e);
    if (!whole) {
        openDownload(r, e->item.size, ownerOf(id), 0);   // peers help, for nothing
        pumpSession();
    }
    checkComplete(*e);
}

void Ed3kHosterJoin::onProxyUnverified(quint32 id)
{
    Entry* e = find(id);
    if (!e || !m_buyer || !m_buyer->active(id) || m_stopping)
        return;
    if (e->item.state == State::Complete) {
        e->proxy = m_buyer->json(id);
        m_buyer->stop(id);
        return;
    }
    if (!e->root && !e->hashing && m_buyer->info(id).phase == Ed3kProxyBuyer::Phase::Verifying)
        finishProxy(*e, false);
}

void Ed3kHosterJoin::finishProxy(Entry& e, bool proven)
{
    const auto root = m_buyer ? m_buyer->computedRoot(e.item.id) : std::nullopt;
    if (proven && root) {
        e.root = root;
        e.item.rootHex = hexOf(root->bytes);
        e.item.verified = true;
        m_buyer->independent(e.item.id);
        // §6.3: the own Check's checksum of the whole file: the link may be published
        finish(e, [this](Entry& e) {
            if (!e.hashName.isEmpty())
                shareOwnLink(e, true);
            // each link whose own Check told that checksum
            for (const auto& c : e.run->linkChecks)
                if (c.hashType == e.hashType && c.hash.compare(e.hash, Qt::CaseInsensitive) == 0)
                    shareLink(e, c.url, true);
            save();
        });
        return;
    }
    e.item.unverified = true;
    e.proofUntil = nowMs() + kProofKeepMs;
    e.proofAt = nowMs() + kProofEveryMs;
    logWarning(QStringLiteral("%1: downloaded through proxies, nothing proves it is the hoster's file; not shared").arg(e.item.name));
    finish(e);
}

void Ed3kHosterJoin::shareOwnLink(Entry& e, bool aliasConfirmed)
{
    shareLink(e, e.item.url, aliasConfirmed);
}

void Ed3kHosterJoin::shareLink(Entry& e, const QString& url, bool aliasConfirmed)
{
    if (linkLooksPrivate(url))
        return;
    if (auto it = std::ranges::find_if(e.shared, [&url](const SharedLink& l) { return l.url == url; });
        it != e.shared.end()) {
        if (aliasConfirmed && !it->aliasConfirmed) {
            it->aliasConfirmed = true;
            publishShared(e);
        }
        return;
    }
    SharedLink l;
    l.url = url;
    l.checkedAt = nowMs();
    l.aliasConfirmed = aliasConfirmed;
    if (url == e.item.url)
        e.shared.prepend(l);
    else
        e.shared.append(l);
    publishShared(e);
}

bool Ed3kHosterJoin::proxyMirrorDue(const Entry& e) const
{
    // another link is another purchase, so only while nothing was bought for this one
    if (!e.item.viaProxy || e.proxyAuto || !m_buyer || e.root || m_buyer->bytesHere(e.item.id) > 0
        || Ed3kProxyPlan::fromJson(e.proxy).bytesHere() > 0)
        return false;
    const QString& next = e.item.mirrors.first();
    if (linkLooksPrivate(next) || Ed3kProxyBuyer::publicLink(next).isEmpty())
        return false;   // never sent to a proxy unasked (§12)
    return e.item.state == State::Gone
        || (e.item.state == State::Waiting && (e.item.reason == Reason::ProxyNone || e.item.reason == Reason::ProxyOverPrice));
}

bool Ed3kHosterJoin::ownTraffic(const QString& host) const
{
    const auto a = ownAccount(host);
    if (!a || !a->known || !a->premium)
        return false;
    return a->unlimited || a->trafficLeft < 0 || a->trafficLeft >= qint64(a->login.proxyReserve + Ed3kProxyPlan::kPiece);
}

std::optional<Ed3kHosterJoin::OwnLink> Ed3kHosterJoin::ownLink(const Entry& e) const
{
    // unknown resume support: tried, the transfer shows it at its first byte
    if (!e.item.generic && e.run->ownResumable.value_or(true) && ownTraffic(e.item.host))
        return OwnLink{e.item.url, true, true};
    for (const auto& m : e.run->ownMirrors) {
        if (m.size == 0 || m.size != e.item.size || !ownTraffic(QUrl(m.url).host().toLower()))
            continue;
        // a CRC shows nothing (§6.3), only that a file is another one
        const bool both = !m.hash.isEmpty() && m.hashType == e.hashType && !e.hash.isEmpty();
        const bool same = both && Ed3kProxyPlan::strongHash(m.hashType, m.hash) && m.hash.compare(e.hash, Qt::CaseInsensitive) == 0;
        // a checksum shows the same file; the name alone only makes a match worth something
        if (same || (!both && m.name.compare(e.item.name, Qt::CaseInsensitive) == 0))
            return OwnLink{m.url, same, false};
    }
    return std::nullopt;
}

bool Ed3kHosterJoin::ownCan(quint32 id) const
{
    const Entry* e = find(id);
    if (!e || !m_prefs.enabled || !m_resolver || !m_resolver->available()
        || std::ranges::any_of(m_ownSamples, [id](const auto& s) { return s.second.id == id; }))
        return false;
    const auto l = ownLink(*e);
    if (!l)
        return false;
    // hoster.md §3: the user's own downloads and the proxy's buyers come first
    const QString host = QUrl(l->url).host().toLower();
    const QString site = siteOf(host);
    int foreign = 0;
    for (const auto& [owner, opens] : m_foreignOpens)
        foreign += opens(site);
    return runningOpens(site) + foreign < streamsAt(host)
        && activeStreams() + int(m_ownSamples.size()) < int(m_prefs.maxStreams);
}

bool Ed3kHosterJoin::ownFetch(quint32 id, std::uint32_t piece, std::uint64_t size)
{
    Entry* e = find(id);
    const auto l = e && ownCan(id) ? ownLink(*e) : std::nullopt;
    OwnSample s;
    s.from = std::uint64_t(piece) * Ed3kProxyPlan::kPiece;
    if (!l || s.from >= size)
        return false;
    s.id = id;
    s.piece = piece;
    s.size = size;
    s.to = std::min(size, s.from + Ed3kProxyPlan::kPiece);
    s.url = l->url;
    s.proves = l->proves;
    s.link = l->link;
    s.day = std::uint32_t(nowMs() / 86'400'000);
    logInfo(QStringLiteral("%1: a piece of %2 is fetched with the own account to check the proxies")
                .arg(QUrl(s.url).host(), e->item.name));
    return openSample(std::move(s), kOwnTimeoutMs);
}

bool Ed3kHosterJoin::openSample(OwnSample s, int timeoutMs)
{
    s.dir = QDir(workDir(s.id)).filePath(QStringLiteral("sample-%1").arg(++m_sideDirs));
    removeDirTree(s.dir);
    QDir().mkpath(s.dir);
    // JD resumes from where its part file ends: a sparse one that long
    QFile part(QDir(s.dir).filePath(QStringLiteral("data.part")));
    if (!part.open(QIODevice::WriteOnly) || ((void)markFileSparse(part), !part.resize(qint64(s.from)))) {
        logWarning(QStringLiteral("cannot prepare a sample fetch in %1: %2").arg(s.dir, part.errorString()));
        dropAskDir(s.dir);
        return false;
    }
    part.close();
    const auto task = m_resolver->open(s.url, accountFor(QUrl(s.url).host().toLower()), s.dir, s.from);
    m_resolver->setLimit(task, s.to + kOwnSlack);
    m_ownSamples[task] = std::move(s);
    QTimer::singleShot(timeoutMs, this, [this, task] { endOwn(task, true, QStringLiteral("timed out")); });
    return true;
}

void Ed3kHosterJoin::ownCancel(quint32 id)
{
    std::vector<Ed3kResolver::TaskId> mine;
    for (const auto& [task, s] : m_ownSamples)
        if (s.id == id)
            mine.push_back(task);
    for (const auto task : mine)
        endOwn(task, false);
}

void Ed3kHosterJoin::onOwnEvent(Ed3kResolver::TaskId task, const ResolverEvent& ev)
{
    using K = ResolverEvent::Kind;
    OwnSample& s = m_ownSamples.at(task);
    switch (ev.kind) {
    case K::Status:
        return;
    case K::Progress:
    case K::Done: {
        if (ev.muxed)
            return endOwn(task, true, QStringLiteral("muxed"));
        if (!ev.path.isEmpty())
            s.path = ev.path;
        s.onDisk = std::max(s.onDisk, ev.kind == K::Done ? ev.size : ev.bytes);
        if (!s.opened) {
            // told once: did the hoster start at the offset
            if (s.from > 0 && !ev.from) {
                if (ev.kind == K::Done)
                    endOwn(task, true, QStringLiteral("the resolver tells no start"));
                return;
            }
            if (s.from > 0 && *ev.from < s.from && s.claim) {
                // no resume there: the first whole block it does send
                s.from = (*ev.from + kBlock - 1) / kBlock * kBlock;
                s.to = std::min(s.size, s.from + kBlock);
                // was: kept at the old start, the sparse front compared before the bytes came
                s.onDisk = ev.kind == K::Done ? ev.size : ev.bytes;
            } else if (s.from > 0 && *ev.from < s.from) {
                if (Entry* e = find(s.id); e && s.link)
                    e->run.edit().ownResumable = false;
                return endOwn(task, true, QStringLiteral("the hoster cannot resume"));
            }
            // another size is another file: nothing to compare (the hoster's, not the proxies' doing)
            if ((ev.kind == K::Done && ev.size != s.size) || (ev.total > 0 && ev.total != s.size)) {
                if (s.claim) {
                    // was: completed unchecked, a false claim only needed another size
                    const quint32 id = s.id;
                    endOwn(task, false);
                    return claimChecked(id, false);
                }
                return endOwn(task, true, QStringLiteral("another size at the hoster"));
            }
            s.opened = true;
        }
        readOwn(task);
        return;
    }
    case K::Wait:
        // JD waits a hoster's timer out itself: fine within the check's time
        if (const Entry* e = find(s.id); e && s.claim && ev.text == QLatin1StringView("timer")
            && nowMs() + qint64(std::min<std::uint64_t>(ev.seconds, 24 * 3600)) * 1000 < e->claimCheckUntil)
            return;
        return endOwn(task, true, ev.code.isEmpty() ? ev.text : ev.code);
    case K::Puzzle:
        if (m_resolver)
            m_resolver->answerPuzzle(ev.puzzle, {});
        return endOwn(task, true, QStringLiteral("puzzle"));
    case K::Code:
        if (m_resolver)
            m_resolver->answerCode(task, {});
        return endOwn(task, true, QStringLiteral("login code"));
    case K::Failed:
        // the sparse front fails a whole-file checksum JD checks at the end: the bytes are in
        if (s.opened && ev.code == QLatin1StringView("hash")) {
            s.onDisk = s.size;
            readOwn(task);
            return;
        }
        return endOwn(task, true, ev.code);
    default:
        return endOwn(task, true, ev.code.isEmpty() ? ev.text : ev.code);
    }
}

void Ed3kHosterJoin::readOwn(Ed3kResolver::TaskId task)
{
    const auto it = m_ownSamples.find(task);
    if (it == m_ownSamples.end() || it->second.reading || !it->second.opened || it->second.onDisk < it->second.to)
        return;
    OwnSample& s = it->second;
    s.reading = true;
    std::vector<FileRead> reads{FileRead{s.path, s.from, std::uint32_t(s.to - s.from)}};
    // a claimed file: the same block of what ed3k delivered, to compare
    if (const Entry* e = find(s.id); e && s.claim)
        reads.push_back(FileRead{e->item.file, s.from, std::uint32_t(s.to - s.from)});
    readInBackground(ownerOf(s.id) + QStringLiteral("-sample"), std::move(reads),
                     [this, task](ReadResults r) {
        const auto at = m_ownSamples.find(task);
        if (at == m_ownSamples.end())
            return;
        OwnSample& o = at->second;
        o.reading = false;
        if (r.empty() || !r.front()) {
            // JD may have renamed data.part to data, or its write buffer is not out yet
            const QString done = o.path.endsWith(QLatin1StringView(".part")) ? o.path.chopped(5) : QString();
            if (!done.isEmpty() && QFileInfo(done).isFile())
                o.path = done;
            if (++o.readFailures > kMaxReadFailures)
                return endOwn(task, true, QStringLiteral("cannot read its file"));
            QTimer::singleShot(kReadRetryMs, this, [this, task] { readOwn(task); });
            return;
        }
        const QByteArray data = std::move(*r.front());
        const OwnSample got = o;
        count(&HosterCounters::hosterBytes, std::uint64_t(data.size()));
        // until the next account check
        if (const Ed3kHosterAccount* a = accountEntry(QUrl(got.url).host().toLower()))
            if (const auto st = m_accountStatus.find(keyOf(*a)); st != m_accountStatus.end() && st->second.trafficLeft > 0)
                st->second.trafficLeft = std::max<qint64>(0, st->second.trafficLeft - data.size());
        if (got.claim) {
            const bool both = r.size() > 1 && r[1] && r[1]->size() == data.size() && !data.isEmpty();
            endOwn(task, false);
            claimChecked(got.id, both ? std::optional(*r[1] == data) : std::nullopt);
            return;
        }
        const auto cv = ffi::proxyPieceCv(got.size, got.piece, std::as_bytes(std::span{data.constData(), std::size_t(data.size())}));
        endOwn(task, !cv, QStringLiteral("not a whole piece"));
        if (cv && m_buyer)
            m_buyer->ownFetched(got.id, got.piece, *cv, got.day, got.proves, got.link, got.link ? QString() : got.url);
    });
}

void Ed3kHosterJoin::endOwn(Ed3kResolver::TaskId task, bool failed, const QString& why)
{
    auto node = m_ownSamples.extract(task);
    if (node.empty())
        return;
    const OwnSample& s = node.mapped();
    if (m_resolver)
        m_resolver->cancel(task);
    dropAskDir(s.dir, true);   // JD still writes till it took the cancel
    if (!failed)
        return;
    if (s.claim) {
        logInfo(QStringLiteral("%1: no block of the link to compare: %2").arg(QUrl(s.url).host(), why));
        claimChecked(s.id, std::nullopt);
        return;
    }
    logInfo(QStringLiteral("%1: no own piece to compare: %2").arg(QUrl(s.url).host(), why));
    if (m_buyer)
        m_buyer->ownFailed(s.id);
}

void Ed3kHosterJoin::confirmLinks(Entry& e)
{
    // hoster.md §4.1: upgrade links whose whole-file correspondence completed before releasing them
    if (auto* eng = m_session.engine()) {
        const auto confirmUrl = [&e](const QString& url) {
            if (auto it = std::ranges::find_if(e.shared, [&url](const SharedLink& l) { return l.url == url; });
                it != e.shared.end())
                it->aliasConfirmed = true;
        };
        if ((e.link != 0 && eng->linkCanPublishSame(e.link).value_or(false)) || !e.hashName.isEmpty())
            confirmUrl(e.item.url);
        if (e.peerLink != 0 && eng->linkCanPublishSame(e.peerLink).value_or(false)) {
            if (const auto it = m_peerLinks.find(e.peerLink); it != m_peerLinks.end())
                confirmUrl(it->second.url);
        }
    }
}

bool Ed3kHosterJoin::checkClaim(Entry& e)
{
    const Item& it = e.item;
    // the link is of no use, or its hoster lets nobody in before the limit
    const bool dead = it.state == State::Gone || it.state == State::NoResolver || it.reason == Reason::Ed3kOnly;
    const bool waits = it.state == State::Waiting && it.waitUntil > nowMs() + kClaimCheckMs;
    if (dead || waits || it.viaProxy || it.generic || !m_prefs.enabled || !m_resolver || !m_resolver->available()) {
        logInfo(QStringLiteral("%1: %2 came from ed3k alone, its link could not be asked").arg(it.host, it.name));
        e.claimed = false;
        return false;
    }
    confirmLinks(e);
    release(e, true);   // its open delivered nothing so far: the sample takes the stream
    e.claimCheckUntil = nowMs() + kClaimCheckMs;
    setState(e, State::Downloading, Reason::HashChecking, QStringLiteral("link"));
    pumpClaimCheck(e, nowMs());
    return true;
}

void Ed3kHosterJoin::pumpClaimCheck(Entry& e, qint64 now)
{
    const quint32 id = e.item.id;
    if (now >= e.claimCheckUntil) {
        ownCancel(id);
        logInfo(QStringLiteral("%1: no block of the link to compare: no answer in time").arg(e.item.host));
        claimChecked(id, std::nullopt);
        return;
    }
    if (std::ranges::any_of(m_ownSamples, [id](const auto& s) { return s.second.id == id; }) || !m_resolver || !m_resolver->available())
        return;
    // hoster.md §3: the user's downloads there come first, a stream may get free meanwhile
    const QString host = QUrl(e.item.url).host().toLower();
    if (runningOpens(siteOf(host)) >= streamsAt(host) || activeStreams() + int(m_ownSamples.size()) >= int(m_prefs.maxStreams))
        return;
    OwnSample s;
    s.id = id;
    s.claim = true;
    s.size = e.item.size;
    s.from = QRandomGenerator::system()->bounded(quint64((s.size + kBlock - 1) / kBlock)) * kBlock;
    s.to = std::min(s.size, s.from + kBlock);
    s.url = e.item.url;
    logInfo(QStringLiteral("%1: %2 came from ed3k alone, one block of the link is fetched to compare").arg(e.item.host, e.item.name));
    if (!openSample(std::move(s), kClaimCheckMs))
        claimChecked(id, std::nullopt);
}

void Ed3kHosterJoin::claimChecked(quint32 id, std::optional<bool> same)
{
    Entry* e = find(id);
    if (!e || e->claimCheckUntil == 0)
        return;
    e->claimCheckUntil = 0;
    if (same.value_or(true)) {
        if (same)
            logInfo(QStringLiteral("%1: the link holds the file ed3k delivered").arg(e->item.host));
        e->claimed = false;
        finish(*e);
        return;
    }
    logWarning(QStringLiteral("%1: the link holds another file than %2 from ed3k, dropped").arg(e->item.host, e->item.name));
    const auto known = std::exchange(e->claim, std::nullopt);
    release(*e, false);
    forgetRoot(*e);
    e->hashClaim = false;
    if (auto* r = e->run.get())
        r->hashPublishers.clear();
    if (known)
        claimWrong(e->item.url, *known);
    if (known && !known->ownLink) {
        // only that list named the link: nothing the user asked for
        e->item.mirrors.clear();
        setState(*e, State::Failed, Reason::NotTheFile);
    } else {
        // the link alone now; after a restart nobody is known to blame, the record is still there
        e->linkAloneUntil = nowMs() + 24 * 3600 * 1000LL;
        e->nextAskAt = nowMs();
        setState(*e, State::Queued);
    }
    touch(*e);
    changed(*e);
    pumpSession();
}

void Ed3kHosterJoin::onProxyCheck(quint32 id, const QString& url, const ResolverEvent& ev)
{
    Entry* e = find(id);
    if (!e || !e->item.viaProxy || e->item.state == State::Complete)
        return;
    Entry::Transfer& run = e->run.edit();
    const auto old = std::ranges::find(run.linkChecks, url, &Entry::OwnMirror::url);
    if (old != run.linkChecks.end())
        run.linkChecks.erase(old);
    run.linkChecks.append({url, ev.name, ev.size, ev.hashType, ev.hash});
    const auto tell = [this, id, &url, &ev] {
        if (m_buyer && m_buyer->active(id))
            m_buyer->ownCheck(id, url, ev.size, ev.hashType, ev.hash);
    };
    if (url != e->item.url) {
        // not resumable: no use as a sample source
        run.ownMirrors.removeIf([&url](const auto& m) { return m.url == url; });
        if (ev.resumable.value_or(true) && ownTraffic(QUrl(url).host().toLower()))
            run.ownMirrors.append({url, ev.name, ev.size, ev.hashType, ev.hash});
        tell();
        return;
    }
    // §6.3: the checksum of the buyer's own Check proves the file at the end
    e->hashType = ev.hashType;
    e->hash = ev.hash;
    run.ownResumable = ev.resumable;
    if (!ev.name.isEmpty())
        e->item.name = safeName(ev.name, kNoName);
    changed(*e);
    tell();
}

void Ed3kHosterJoin::setDestDir(Entry& e, const QString& dir)
{
    e.item.destDir = dir;
    e.metDirty = true;   // its .met keeps it: without, a restart split the package off into incoming
    // one package per name and folder, as a restart takes them up (scanTempDirs)
    if (e.item.packageId == 0)
        return;
    if (const auto same = std::ranges::find_if(m_items, [&e, &dir](const auto& p) {
            const Item& o = p.second->item;
            return o.packageId != 0 && o.packageId != e.item.packageId && o.package == e.item.package && o.destDir == dir;
        }); same != m_items.end()) {
        e.item.packageId = same->second->item.packageId;
        e.item.packagePriority = same->second->item.packagePriority;
        e.item.packageFind = same->second->item.packageFind;
        changed(e);
    }
}

bool Ed3kHosterJoin::failIfTempGone(Entry& e)
{
    const QString dir = QFileInfo(e.item.file.isEmpty() ? partPathFor(e) : e.item.file).absolutePath();
    if (QFileInfo(dir).isDir())
        return false;
    failTempGone(e, dir);
    return true;
}

void Ed3kHosterJoin::failTempGone(Entry& e, const QString& dir)
{
    release(e, true);
    setState(e, State::Failed, Reason::WriteFailed, QStringLiteral("temp folder not available: %1").arg(dir));
    if (e.item.missing != dir) {
        e.item.missing = dir;
        changed(e);
    }
}

void Ed3kHosterJoin::withPart(Entry& e, std::function<void(Entry&, qint64 size)> next)
{
    const QString file = e.item.file.isEmpty() ? partPathFor(e) : e.item.file;
    const auto sizeOf = [](const QString& path) {
        const QFileInfo fi(path);
        return fi.isFile() ? fi.size() : qint64(-1);
    };
    if (!slowDisk(file)) {
        if (!failIfTempGone(e))
            next(e, sizeOf(file));
        return;
    }
    const quint32 id = e.item.id;
    const quint32 ask = ++e.partAsk;
    e.partAsking = true;
    askDisk(
        [file, sizeOf] {
            const qint64 size = sizeOf(file);
            return std::pair{size, size >= 0 || QFileInfo(QFileInfo(file).absolutePath()).isDir()};
        },
        [this, id, ask, file, next = std::move(next)](const std::pair<qint64, bool>& found) {
            Entry* e = find(id);
            if (!e || e->partAsk != ask || e->moving || !m_started)
                return;   // let go of meanwhile (a pause, a stop, begun anew)
            e->partAsking = false;
            if (found.second)
                next(*e, found.first);
            else
                failTempGone(*e, QFileInfo(file).absolutePath());
            if (Entry* e = find(id); e && e->metDirty)
                touch(*e);   // held back meanwhile
        });
}

bool Ed3kHosterJoin::slowDisk(const QString& path)
{
    return s_slowDiskForTests || onSlowVolume(path);
}

void Ed3kHosterJoin::checkStorage()
{
    if (!m_started || m_storage.isLooking())
        return;
    QSet<QString> entries;
    for (const auto& [id, e] : m_items)
        if (!e->moving)
            for (const QString& s : storageOf(*e))
                entries.insert(s);
    m_storage.look(entries);
}

void Ed3kHosterJoin::storageChecked(const StorageAnswer& answer)
{
    if (!m_started)
        return;
    QStringList lost;   // folders, for the log
    QStringList back;
    QList<quint32> goOn;
    for (auto& [id, e] : m_items) {
        const QStringList needs = storageOf(*e);
        if (e->moving || needs.isEmpty())
            continue;
        const auto found = answer.missingOf(needs);
        if (!found)
            continue;
        const QString missing = *found;
        if (missing == e->item.missing)
            continue;
        if (missing.isEmpty()) {
            if (!back.contains(e->item.missing))
                back << e->item.missing;
            if (e->item.state != State::Complete)
                goOn << id;
        } else if (!lost.contains(missing)) {
            lost << missing;
        }
        e->item.missing = missing;
        changed(*e);
    }
    for (const QString& d : std::as_const(lost))
        logWarning(QStringLiteral("files missing, folder not available: %1").arg(d));
    if (back.isEmpty())
        return;
    logInfo(QStringLiteral("folder available again: %1").arg(back.join(QStringLiteral(", "))));
    // the unfinished ones on that disk first: they may be volumes of a set waiting to be unpacked
    scanTempDirs();
    for (const quint32 id : std::as_const(goOn))
        if (Entry* e = find(id)) {
            e->tries = 0;
            begin(*e);
        }
    if (!m_prefs.extract)
        releaseArchives();   // switched off meanwhile
    save();
    pumpSession();
}

QStringList Ed3kHosterJoin::storageOf(const Entry& e) const
{
    const Item& it = e.item;
    // a package's folder may go with its files (moved away by the user): the one above it counts
    const auto baseOf = [&it](const QString& dir) { return it.package.isEmpty() ? dir : QFileInfo(dir).absolutePath(); };
    if (it.state != State::Complete) {
        if (it.state == State::Failed && it.reason == Reason::MoveFailed)
            return {storageVolume(it.reasonArg)};
        if (it.missing.isEmpty())
            return {};   // writes and begin() tell
        return {QFileInfo(it.file.isEmpty() ? partPathFor(e) : it.file).absolutePath()};
    }
    if (it.reason == Reason::Unpacked && !it.reasonArg.isEmpty())
        return {baseOf(it.reasonArg)};
    if (it.file.isEmpty())
        return {};
    const QString dir = QFileInfo(it.file).absolutePath();
    switch (it.reason) {
    case Reason::UnpackWaiting:
    case Reason::Unpacking:
        // <temp>/hoster-archives/<package>; the folder it goes to is made by the unpack
        return {QDir::cleanPath(dir + QStringLiteral("/../..")), storageVolume(destDirOf(it))};
    case Reason::UnpackFailed:
    case Reason::UnpackPassword:
        return {storageVolume(dir)};
    default:
        return {baseOf(dir)};
    }
}

QStringList Ed3kHosterJoin::storageNeeds(const Entry& e) const
{
    QStringList needs = storageOf(e);
    if (needs.isEmpty() && e.item.state != State::Complete)
        needs << QFileInfo(e.item.file.isEmpty() ? partPathFor(e) : e.item.file).absolutePath();
    return needs;
}

bool Ed3kHosterJoin::noteIfStorageGone(Entry& e)
{
    const QStringList needs = storageNeeds(e);
    const auto at = std::ranges::find_if(needs, storageEntryGone);
    if (at == needs.end())
        return false;
    noteMissing(e, *at);
    return true;
}

void Ed3kHosterJoin::noteStorageLater(Entry& e)
{
    const QString file = e.item.file.isEmpty() ? partPathFor(e) : e.item.file;
    if (!slowDisk(file)) {
        (void)noteIfStorageGone(e);
        return;
    }
    askDisk(
        [needs = storageNeeds(e)] {
            const auto at = std::ranges::find_if(needs, storageEntryGone);
            return at != needs.end() ? *at : QString();
        },
        [this, id = e.item.id](const QString& gone) {
            if (Entry* e = find(id); e && !gone.isEmpty() && !e->moving && e->item.state == State::Failed)
                noteMissing(*e, gone);
        });
}

void Ed3kHosterJoin::noteMissing(Entry& e, const QString& entry)
{
    const QString missing = storageFolder(entry);
    if (e.item.missing == missing)
        return;
    e.item.missing = missing;
    logWarning(QStringLiteral("\"%1\": files missing, folder not available: %2").arg(e.item.name, missing));
    changed(e);
}

bool Ed3kHosterJoin::awaitTraffic(const QString& host)
{
    const Ed3kHosterAccount* a = accountEntry(host);
    if (!a || a->password.isEmpty() || m_prefs.accountCheckHours <= 0)
        return false;
    const auto it = m_accountStatus.find(keyOf(*a));
    if (it == m_accountStatus.end() || !it->second.known || !it->second.valid || !it->second.premium
        || it->second.unlimited || it->second.trafficLeft < 0)
        return false;   // nothing to run out of
    checkInBackground(*a, m_trafficTtlMs);   // no-op while fresh or already asked
    // a check waiting for a captcha may take minutes: not waited for
    return std::ranges::any_of(m_accountChecks, [a](const auto& c) {
        return c.second.host == a->host && c.second.user == a->user && !c.second.captcha;
    });
}

bool Ed3kHosterJoin::accountFresh(const Ed3kHosterAccount& a, qint64 ttlMs) const
{
    const auto it = m_accountStatus.find(keyOf(a));
    if (it == m_accountStatus.end())
        return false;
    const AccountStatus& st = it->second;
    // failed: again sooner
    const bool failed = !st.error.isEmpty();
    return nowMs() - (failed ? st.failedAt : st.at) < (failed ? std::min(ttlMs, kFailedAccountTtlMs) : ttlMs);
}

QString Ed3kHosterJoin::moveWaitingArchive(Entry& e, const QString& tempDir, const QString& dest, QString* folder)
{
    const QString d = QDir::cleanPath(QDir::fromNativeSeparators(dest));
    if (d.isEmpty() || QDir::isRelativePath(d))
        return QStringLiteral("cannot use %1").arg(dest);
    // the job reads destDirOf() when it starts: unpacks there
    if (d != e.item.destDir)
        setDestDir(e, d);
    // another disk without a temp dir: the chosen one becomes it, like for an unfinished file
    const QString base = QDir::cleanPath(QDir::fromNativeSeparators(tempDir));
    if (!base.isEmpty() && !QDir::isRelativePath(base) && !m_tempDirs.contains(base)
        && tempDirOnVolumeOf(m_tempDirs, destDirOf(e.item)).isEmpty()) {
        m_tempDirs.append(base);
        if (folder)
            *folder = base;
    }
    const QString from = e.item.file;
    const QString target = archiveDirOf(e.item);
    changed(e);
    save();
    if (QDir::cleanPath(QFileInfo(from).absolutePath()) == target || (!slowDisk(from) && !QFileInfo(from).isFile()))
        return {};   // same disk: only the folder it unpacks into changed
    return moveDone(e, target, true, {});   // queueUnpacks waits for it
}

void Ed3kHosterJoin::beginMove(Entry& e)
{
    e.moving = true;
    e.run.edit().moveProgress = std::make_shared<std::atomic<int>>(0);
    e.item.movePermille = 0;
    changed(e);
}

void Ed3kHosterJoin::endMove(Entry& e)
{
    e.moving = false;
    if (auto* r = e.run.get())
        r->moveProgress.reset();
    e.item.movePermille = -1;
}

bool Ed3kHosterJoin::carryFile(const QString& from, const QString& to)
{
    if (QFile::exists(from) && (QFile::rename(from, to) || (QFile::copy(from, to) && QFile::remove(from))))
        return true;
    QFile::remove(from);
    return false;
}

QString Ed3kHosterJoin::moveDone(Entry& e, const QString& dir, bool renames, MoveEnded ended)
{
    const quint32 id = e.item.id;
    const QString from = e.item.file;
    // proxy.md §6.3: not proven, never shared at the new place either
    const bool held = e.item.unverified && m_hold;
    const auto go = [this, id, from, held, ended](const Place& p) {
        Entry* e = find(id);
        if (!e || !p.error.isEmpty()) {
            moveDoneEnded(id, from, p, held, p.error, ended);
            return;
        }
        if (held)
            m_hold({p.to}, true);
        logInfo(QStringLiteral("moving \"%1\" to %2").arg(QFileInfo(from).fileName(), QFileInfo(p.to).absolutePath()));
        relocateInBackground(from, p.to, e->item.size, [this, id, from, p, held, ended](const QString& error) {
            moveDoneEnded(id, from, p, held, error, ended);
        }, e->run->moveProgress);
    };
    if (slowDisk(from) || slowDisk(dir)) {
        beginMove(e);
        findPlace(from, dir, go);
        return {};
    }
    if (!QDir().mkpath(dir))
        return QStringLiteral("cannot use %1").arg(dir);
    Place p{freePath(dir, QFileInfo(from).fileName(), landingPaths()), QFileInfo(from).lastModified(), {}};
    m_moveTargets.insert(p.to);
    if (renames) {
        if (held)
            m_hold({p.to}, true);
        if (renameOnVolume(from, p.to)) {
            p.date = {};   // kept by a rename
            moveDoneEnded(id, from, p, held, {}, ended);
            return {};
        }
    }
    beginMove(e);
    go(p);
    return {};
}

void Ed3kHosterJoin::findPlace(const QString& from, const QString& dir, std::function<void(const Place&)> next)
{
    askDisk(
        [from, dir, taken = landingPaths()] {
            const QFileInfo fi(from);
            Place p;
            if (!fi.isFile())
                p.error = QStringLiteral("%1 is gone").arg(from);
            else if (!QDir().mkpath(dir))
                p.error = QStringLiteral("cannot use %1").arg(dir);
            else
                p = {freePath(dir, fi.fileName(), taken), fi.lastModified(), {}};
            return p;
        },
        [this, from, dir, next = std::move(next)](const Place& p) {
            if (p.error.isEmpty()) {
                if (landingPaths().contains(p.to)) {   // another one took the name meanwhile
                    findPlace(from, dir, next);
                    return;
                }
                m_moveTargets.insert(p.to);
            }
            next(p);
        });
}

void Ed3kHosterJoin::moveDoneEnded(quint32 id, const QString& from, const Place& p, bool held, const QString& error,
                                   const MoveEnded& ended)
{
    const bool ok = error.isEmpty();
    // is there a file at the new place?
    const auto settle = [from, p, ok] {
        if (!ok)
            return !p.to.isEmpty() && QFileInfo::exists(p.to);
        // a copy gets a new date: the old one lets the share find it without hashing it again
        if (p.date.isValid())
            if (QFile f(p.to); f.open(QIODevice::ReadWrite))
                f.setFileTime(p.date, QFileDevice::FileModificationTime);
        QDir().rmdir(QFileInfo(from).absolutePath());   // a package folder it leaves empty
        return true;
    };
    const auto next = [this, id, from, to = p.to, held, error, ended](bool there) {
        m_moveTargets.remove(to);
        Entry* e = find(id);
        if (e)
            endMove(*e);
        if (!error.isEmpty()) {
            if (held && !there && !to.isEmpty())
                m_hold({to}, false);
            logWarning(QStringLiteral("cannot move \"%1\": %2").arg(QFileInfo(from).fileName(), error));
        } else {
            if (held)
                m_hold({from}, false);
            if (e)
                e->item.file = to;
            logInfo(QStringLiteral("moved \"%1\" to %2").arg(QFileInfo(to).fileName(), QFileInfo(to).absolutePath()));
            if (ended)
                ended(e, to);
        }
        if (!e)
            return;
        changed(*e);
        save();
        if (const auto del = std::exchange(e->removeAfterMove, std::nullopt))
            remove(id, *del);
        if (m_started)
            queueUnpacks();   // an archive's set may be whole there now
    };
    if (slowDisk(from) || slowDisk(p.to))
        askDisk(settle, next);
    else
        next(settle());
}

bool Ed3kHosterJoin::volumeDeleted(const Entry& e) const
{
    if (!e.root || !isDeleted(*e.root))
        return false;
    // a slow volume: the record tells, no stat (the same file fetched again is not Unpacked)
    return slowDisk(e.item.file) ? e.item.reason == Reason::Unpacked : !QFileInfo::exists(e.item.file);
}

} // namespace eMule::ed3k
