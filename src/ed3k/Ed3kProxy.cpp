#include "Ed3kProxy.h"

#include "Ed3kFfi.h"
#include "Ed3kHosterJoin.h"
#include "Ed3kSession.h"
#include "Ed3kStore.h"
#include "net/Address.h"
#include "net/HostResolver.h"
#include "utils/ArgStr.h"
#include "utils/DiskPool.h"
#include "utils/FileRelocate.h"
#include "utils/Log.h"
#include "utils/OwnerOnly.h"
#include "utils/PathUtils.h"
#include "utils/SafeRemove.h"

#include <QCoreApplication>
#include <QThreadPool>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStorageInfo>
#include <QUrl>

#include <algorithm>
#include <cstring>

// the proxy API of ed3k.hpp (libs/packmule/docs/proxy.md); without it the store and the GUI
// work, nothing is sold
#if defined(ED3K_EV_PROXY_ASK)
#define EMULE_PROXY_ENGINE 1
#endif

namespace eMule::ed3k {

namespace ffi = ::ed3k;

namespace {

constexpr std::uint64_t kPiece = Ed3kProxyStore::kPiece;
constexpr qint64 kCheckTimeoutMs = 60'000;         ///< §4: Check answered within 60 s
constexpr qint64 kFilterWaitMs = 5'000;            ///< §10.2: Kad is waited for this long after the Check
constexpr qint64 kAccountRereadMs = 10 * 60'000;   ///< §3: traffic re-read every 10 min while fetching
constexpr qint64 kIdleFetchMs = 120'000;           ///< a fetch nobody asks for: its connection ends (parked)
constexpr qint64 kParkedMs = 10 * 60'000;          ///< a parked work file goes
constexpr qint64 kWaitStreamMs = 5 * 60'000;       ///< a piece waits this long for a free hoster stream
constexpr int kTries = 3;                          ///< §5: a fetch is tried that often,
constexpr qint64 kTriesMs = 120'000;               ///< within that
constexpr int kRetryMs = 15'000;
constexpr std::uint64_t kFailedS = 600;            ///< §5: asked again after this without a better hint
constexpr qint64 kRereadMinMs = 60'000;            ///< account reads at most this often
constexpr std::uint64_t kLimitSlack = 768ULL << 10;   ///< JD's write buffer (500 KiB) must reach the disk
constexpr std::uint64_t kOvershoot = 64ULL << 20;  ///< a resolver without limits: stopped beyond
constexpr std::uint64_t kDiskFloor = Ed3kProxyStore::kDiskFloor;   ///< §10.1: free disk below → BUSY
constexpr std::uint64_t kTailMin = 128ULL << 10;   ///< less of a piece isn't kept
constexpr int kKeepWaitMs = 5'000;                 ///< a stop waits this long for tails being written
constexpr int kChargeReadMs = 90'000;              ///< a file's first start: the traffic read again after this,
constexpr int kChargeReadLateMs = 11 * 60'000;     ///< and this
constexpr int kTimerMs = 15'000;
constexpr int kReadTries = 5;                      ///< of a state file at the start
constexpr int kReadRetries = 20;                   ///< a piece that could not be copied: again that often,
constexpr int kReadRetryMs = 250;                  ///< this much later
constexpr int kStateSaveMs = 2'000;                ///< paid pieces saved together
constexpr qint64 kServedKeepMs = 60 * 60'000;      ///< a served row stays this long after its stream
constexpr std::size_t kServedMax = 500;
constexpr std::size_t kFetchErrorsMax = 1000;

// ProxyState.State / Reason (proxy.md §4)
constexpr std::uint32_t kPaused = 4;
constexpr std::uint32_t kRefused = 5;
constexpr std::uint32_t kChanged = 6;
constexpr std::uint32_t kNoAccount = 1;
constexpr std::uint32_t kNoResolver = 2;
constexpr std::uint32_t kGone = 3;
constexpr std::uint32_t kTooLarge = 4;
constexpr std::uint32_t kFiltered = 5;
constexpr std::uint32_t kNotResumable = 6;
constexpr std::uint32_t kBusy = 7;
constexpr std::uint32_t kFetchFailed = 9;

#ifdef EMULE_PROXY_ENGINE
Ed3kProxyStore::Key keyOf(const ffi::Key32& k)
{
    Ed3kProxyStore::Key out{};
    std::copy(k.begin(), k.end(), out.begin());
    return out;
}

ffi::Key32 ffiKey(const Ed3kProxyStore::Key& k)
{
    ffi::Key32 out{};
    std::copy(k.begin(), k.end(), out.begin());
    return out;
}

QByteArray bytesOf(std::span<const std::uint8_t> s)
{
    return QByteArray(reinterpret_cast<const char*>(s.data()), qsizetype(s.size()));
}
#endif

/// packmule's keystream (BLAKE3 XOF keyed by the blob key); none without the proxy API
Ed3kProxyStore::Cipher engineCipher()
{
#ifdef EMULE_PROXY_ENGINE
    return [](const Ed3kProxyStore::Key& key, std::uint64_t offset, std::span<std::byte> buf) {
        (void)ffi::proxyCipher(ffiKey(key), offset, buf);
    };
#else
    return {};
#endif
}

/// Ed3kProxy::fetchError() for what ended a fetch
QString fetchErrorOf(const ResolverEvent& ev)
{
    using K = ResolverEvent::Kind;
    switch (ev.kind) {
    case K::NeedsUser:
        return ev.text == u"login" ? QStringLiteral("login") : QStringLiteral("captcha");
    case K::Wait:
        return QStringLiteral("quota");
    case K::Gone:
        return QStringLiteral("gone");
    case K::Progress:   // muxed: not a file a proxy can pass on
    case K::Done:
        return QStringLiteral("plugin");
    default:
        if (ev.code == u"private")
            return QStringLiteral("private");
        if (ev.code == u"noPlugin" || ev.code == u"unavailable")
            return QStringLiteral("plugin");
        return QStringLiteral("hoster");
    }
}

} // namespace

// ---------------------------------------------------------------------------
// public
// ---------------------------------------------------------------------------

Ed3kProxy::Ed3kProxy(Ed3kSession& session, Ed3kHosterJoin& hoster, const QString& configDir, QObject* parent)
    : QObject(parent), m_session(session), m_hoster(&hoster), m_configDir(configDir)
{
    makeLinkFilter();
    connect(&m_session, &Ed3kSession::eventPolled, this, &Ed3kProxy::onEvent, Qt::DirectConnection);
    if (Ed3kResolver* r = hoster.resolver())
        connect(r, &Ed3kResolver::taskEvent, this, &Ed3kProxy::onResolverEvent);
    // the join never takes (or shows puzzles of) the proxy's tasks
    hoster.setForeignTasks([this](Ed3kResolver::TaskId t) { return m_asks.contains(t) || m_ending.contains(t) || fetchOf(t) != 0; });
    hoster.setForeignOpens([this](const QString& site) {
        return int(std::ranges::count_if(m_fetches, [&site](const auto& f) { return f.second.site == site && f.second.task != 0 && !f.second.done; }));
    });
    // a login checked: premium and traffic changed, the ads follow
    connect(&hoster, &Ed3kHosterJoin::accountChecked, this,
            [this](const QString& host, const QString&, const ResolverEvent& ev) { onAccount(host, ev); });
    m_stateTimer.setSingleShot(true);
    m_stateTimer.setInterval(kStateSaveMs);
    connect(&m_stateTimer, &QTimer::timeout, this, &Ed3kProxy::saveState);
    m_timer.setInterval(kTimerMs);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        sweepAsks();
        sweepServed();
        sweepStore();
        drainWaiting();
        loadState();
        publishAds();
        saveBudget();
        readDiskFree();
    });
}

Ed3kProxy::~Ed3kProxy()
{
    if (m_hoster) {
        m_hoster->setForeignTasks({});
        m_hoster->setForeignOpens({});
    }
    stop();
}

void Ed3kProxy::setConfig(const Ed3kHosterPrefs& prefs, bool on)
{
    const bool seedChanged = m_prefs.proxyCacheSeed != prefs.proxyCacheSeed;
    m_prefs = prefs;
    m_on = on;
    // ed3k or hosters off: nothing under config/ed3k is made
    if (!on && !m_store)
        return;
    const QString dir = prefs.proxyCacheDir.isEmpty() ? QDir(stateDir(m_configDir)).filePath(QStringLiteral("proxy"))
                                                      : QDir::cleanPath(prefs.proxyCacheDir);
    if (!m_store || dir != m_storeDir) {
        while (!m_fetches.empty())
            endFetch(m_fetches.begin()->first);
        settleKeeps(kKeepWaitMs);
        if (m_store)
            (void)m_store->save();   // names its folder: the blobs are taken over from there
        m_storeDir = dir;
        // work files of an earlier run; on another drive on a worker, what is newer stays
        if (const QString work = workDir({}); onSlowVolume(work))
            diskPool().start([work, before = QDateTime::currentDateTime()] {
                for (const QFileInfo& fi : QDir(work).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot))
                    if (fi.lastModified() < before)
                        (void)removeDirTree(fi.absoluteFilePath());
            });
        else
            removeDirTree(work);
        // nothing made until a blob or budget entry is written (config-folder rule)
        m_store = std::make_unique<Ed3kProxyStore>(dir, QDir(stateDir(m_configDir)).filePath(QStringLiteral("proxy.json")),
                                                   engineCipher());
        m_store->setOnDropped([this](const Key& linkId, std::uint64_t size) {
#ifdef EMULE_PROXY_ENGINE
            if (auto* e = engine())
                (void)e->proxyBlobDrop(m_session.now(), ffiKey(linkId), size);
#else
            (void)this;
            (void)linkId;
            (void)size;
#endif
        });
        connect(m_store.get(), &Ed3kProxyStore::changed, this, &Ed3kProxy::cacheChanged);
        connect(m_store.get(), &Ed3kProxyStore::loaded, this, [this] {
            if (m_started)
                announceBlobs();
        });
        connect(m_store.get(), &Ed3kProxyStore::moved, this, [this] {
            emit cacheChanged();
            for (const auto& id : [this] {
                     QList<FetchId> ids;
                     for (const auto& [i, f] : m_fetches)
                         ids.append(i);
                     return ids;
                 }())
                pump(id);
        });
        connect(m_store.get(), &Ed3kProxyStore::exported, this, [](const QString& name, const QString& path, bool ok) {
            if (ok)
                logHoster(QStringLiteral("proxy: a decrypted copy of %1 is at %2").arg(name, path));
            else
                logHosterWarning(QStringLiteral("proxy: the copy of %1 failed").arg(name));
        });
        m_store->load();
        loadBudget();
        if (m_started)
            announceBlobs();
        emit cacheChanged();
    }
    m_store->setCap(prefs.proxyCache);
    m_store->setPartialDays(prefs.proxyPartialDays);
    sweepStore();
    if (seedChanged && m_started)
        announceBlobs();
    if (m_started) {
#ifdef EMULE_PROXY_ENGINE
        if (auto* e = engine()) {
            ffi::ProxyConfigInfo c;
            c.on = m_on;
            c.nonresumableMax = prefs.proxyMaxSize;
            (void)e->proxyConfig(m_session.now(), c);
        }
#endif
        publishAds();
    }
}

void Ed3kProxy::setFilter(std::function<bool(const Key& root)> refuses, std::function<bool()> any)
{
    m_refuses = refuses;
    m_linkFilter->setFilter(std::move(refuses), std::move(any));
}

void Ed3kProxy::start()
{
    if (m_started || !m_session.isRunning())
        return;
    m_started = true;
#ifdef EMULE_PROXY_ENGINE
    if (auto* e = engine()) {
        ffi::ProxyConfigInfo c;   // keepDays 7, checks 10/h, Check 60 s: packmule's defaults
        c.on = m_on;
        c.nonresumableMax = m_prefs.proxyMaxSize;
        (void)e->proxyConfig(m_session.now(), c);
    }
#endif
    m_stateLoaded = false;
    loadState();
    announceBlobs();
    m_ads.clear();
    m_resumeAt.clear();
    publishAds();
    readDiskFree();
    m_timer.start();
}

void Ed3kProxy::stop()
{
    if (!m_started)
        return;
    m_stateDirty = true;   // a late receipt may be on its way
    saveState();   // needs the engine
    flushBlobWrites(statePath());
    m_started = false;
    m_timer.stop();
    m_stateTimer.stop();
    while (!m_fetches.empty())
        endFetch(m_fetches.begin()->first);
    settleKeeps(kKeepWaitMs);
    m_charges.clear();
    m_compareWhole.clear();
    if (Ed3kResolver* r = m_hoster ? m_hoster->resolver() : nullptr)
        for (const auto& [task, a] : m_asks) {
            r->cancel(task);
            m_ending[task] = a.probe ? workDir(QStringLiteral("probe-%1").arg(a.ask)) : QString();
        }
    m_asks.clear();
    // servedEnded may erase: the asks first
    std::vector<std::uint64_t> live;
    for (const auto& [id, r] : m_served)
        if (r.ask)
            live.push_back(*r.ask);
    for (const std::uint64_t ask : live)
        servedEnded(ask);
    m_linkFilter->clear();
    m_waiting.clear();
    if (m_dns)
        m_dns->cancelAll();
    m_lookups.clear();
    for (auto& [id, r] : m_reserves)
        r.asks.clear();
    while (!m_reserves.empty()) {
        const QString id = m_reserves.begin()->first;
        settleReserve(id);
        m_reserves.erase(id);
    }
    m_ads.clear();
    saveBudget();
    flushBlobWrites(budgetPath());
    if (m_store)
        (void)m_store->save();
}

QList<Ed3kProxy::ServedRow> Ed3kProxy::served() const
{
    QList<ServedRow> out;
    out.reserve(qsizetype(m_served.size()));
    for (const auto& [id, r] : m_served) {
        ServedRow row{id, r.node, r.link, r.host, r.name, r.size, 0, ServedState::Checking, {}};
        const auto* blob = m_store && r.size > 0 ? m_store->find(r.linkId, r.size) : nullptr;
        row.done = blob ? std::min(blob->held(), r.size) : 0;
        const bool fetching = std::ranges::any_of(m_fetches, [&r](const auto& f) {
            return f.second.linkId == r.linkId && f.second.size == r.size && f.second.task != 0 && !f.second.done;
        });
        if (!r.accepted)
            row.state = ServedState::Checking;
        else if (blob && blob->whole())
            row.state = ServedState::Complete;
        else if (fetching)
            row.state = ServedState::Fetching;
        else
            row.state = r.ask ? ServedState::Waiting : ServedState::Ended;
        if (row.state == ServedState::Waiting || row.state == ServedState::Ended)
            row.error = fetchError(r.linkId, r.size);
        out.append(row);
    }
    return out;
}

bool Ed3kProxy::isFetching(const Key& linkId, std::uint64_t size) const
{
    return std::ranges::any_of(m_fetches, [&](const auto& f) {
        return f.second.linkId == linkId && f.second.size == size && f.second.task != 0 && !f.second.done;
    });
}

QString Ed3kProxy::fetchError(const Key& linkId, std::uint64_t size) const
{
    const auto it = m_fetchErrors.find(Ed3kProxyStore::fileName(linkId, size));
    return it == m_fetchErrors.end() ? QString() : it->second;
}

bool Ed3kProxy::isServed(const Key& linkId, std::uint64_t size) const
{
    return std::ranges::any_of(m_served, [&](const auto& r) { return r.second.linkId == linkId && r.second.size == size; });
}

bool Ed3kProxy::removeBlob(const Key& linkId, std::uint64_t size)
{
    if (!m_store)
        return false;
    for (auto it = m_fetches.begin(); it != m_fetches.end();) {
        const auto cur = it++;
        if (cur->second.linkId == linkId && cur->second.size == size)
            endFetch(cur->first, false);
    }
    m_waiting.removeIf([&](const Waiting& w) { return w.linkId == linkId && w.size == size; });
    m_fetchErrors.erase(Ed3kProxyStore::fileName(linkId, size));
    m_compareWhole.erase(Ed3kProxyStore::fileName(linkId, size));
    return m_store->remove(linkId, size);
}

bool Ed3kProxy::setSeed(const Key& linkId, std::uint64_t size, bool on)
{
    if (!m_store || !m_store->setSeed(linkId, size, on))
        return false;
    if (m_started)
        if (const auto* b = m_store->find(linkId, size))
            announceBlob(*b);
    return true;
}

bool Ed3kProxy::exportCopy(const Key& linkId, std::uint64_t size, const QString& folder)
{
    if (!m_store || !m_store->exportCopy(linkId, size, folder))
        return false;
    logHoster(QStringLiteral("proxy: exporting a decrypted copy into %1").arg(folder));
    return true;
}

std::uint64_t Ed3kProxy::quotaOf(const QString& host) const
{
    if (!m_hoster)
        return 0;
    const QString site = m_hoster->hosterSite(host);
    Ed3kProxyBudget::Traffic t;
    const auto limits = limitsOf(site, &t);
    // the engine takes off what it promised itself (open dues, paid pieces); reserves are here
    return limits ? m_budget.quota(site, *limits, t, QDateTime::currentDateTime(), reservedAt(site)) : 0;
}

std::optional<std::pair<QString, std::uint64_t>> Ed3kProxy::uploadOf(const Key& root) const
{
    if (m_store)
        for (const auto* b : m_store->blobs())
            if (b->linkId == root || (b->root && *b->root == root))
                return std::pair{b->name, b->size};
    // still checking: no blob yet
    const auto asked = [&](const auto& m) {
        return std::ranges::any_of(m, [&](const auto& kv) { return kv.second.linkId == root; });
    };
    if (asked(m_asks) || asked(m_fetches))
        return std::pair{QString(), std::uint64_t(0)};
    return std::nullopt;
}

void Ed3kProxy::addUploaded(const Key& root, const QByteArray& node, std::uint64_t bytes)
{
    if (!m_store)
        return;
    // a link id may still have the blob of an older size: the one in use
    const Ed3kProxyStore::Blob* to = nullptr;
    for (const auto* b : m_store->blobs())
        if ((b->linkId == root || (b->root && *b->root == root)) && (!to || b->lastUse > to->lastUse))
            to = b;
    if (to)
        m_store->addUploaded(to->linkId, to->size, node, bytes);
}

bool Ed3kProxy::linkTargetAllowed(const QHostAddress& ip, bool namedNetwork)
{
    if (ip.isNull())
        return false;
    QHostAddress v4 = ip;
    if (ip.protocol() == QAbstractSocket::IPv6Protocol) {
        const Q_IPV6ADDR a = ip.toIPv6Address();
        const auto at = [&a](int i) { return quint32(a[i]); };
        bool mapped = false;
        bool zero4to12 = true;
        for (int i = 4; i < 12; ++i)
            zero4to12 = zero4to12 && a[i] == 0;
        if (const quint32 m = ip.toIPv4Address(&mapped); mapped)
            v4 = QHostAddress(m);   // ::ffff:0:0/96
        else if (at(0) == 0x00 && at(1) == 0x64 && at(2) == 0xff && at(3) == 0x9b && zero4to12)
            v4 = QHostAddress(at(12) << 24 | at(13) << 16 | at(14) << 8 | at(15));   // NAT64 64:ff9b::/96
        else if (at(0) == 0x20 && at(1) == 0x02)
            v4 = QHostAddress(at(2) << 24 | at(3) << 16 | at(4) << 8 | at(5));   // 6to4 2002::/16
    }
    const Address addr = Address::fromQHostAddress(v4);
    if (addr.isGlobalIP())
        return true;
    // http-source.md §5: a named network allows private ranges too, never the public one
    return namedNetwork && addr.isLan();
}

Ed3kProxy::Open Ed3kProxy::openFor(const Ed3kProxyStore::Blob& blob, std::uint32_t index, bool resumable, bool full)
{
    if (!resumable)
        return {};
    const std::uint64_t at = std::uint64_t(index) * kPiece;
    const bool before = index > 0 && blob.pieces.contains(index - 1);
    if (full)
        return before ? Open{at - kPiece, 0, index - 1} : Open{at, 0, std::nullopt};
    if (const auto tail = blob.tails.find(index); tail != blob.tails.end() && tail->second > kOverlap)
        return {at + tail->second - kOverlap, at + tail->second, std::nullopt};
    return before ? Open{at - kOverlap, at, std::nullopt} : Open{at, 0, std::nullopt};
}

bool Ed3kProxy::changedAtHoster(const Ed3kProxyStore::Blob& held, std::uint64_t size, const QString& checksum)
{
    if (held.size != size)
        return !held.pieces.empty();
    return !checksum.isEmpty() && !held.checksum.isEmpty() && checksum.compare(held.checksum, Qt::CaseInsensitive) != 0;
}

bool Ed3kProxy::resumableOf(std::optional<bool> told, std::optional<bool> seen)
{
    if (seen && !*seen)
        return false;
    return told ? *told : seen.value_or(false);
}

bool Ed3kProxy::denied(const QString& patterns, const QString& text)
{
    if (text.isEmpty())
        return false;
    const auto list = patterns.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    return std::ranges::any_of(list, [&text](const QString& raw) {
        const QString p = raw.trimmed();
        if (p.isEmpty())
            return false;
        if (!p.contains(QLatin1Char('*')) && !p.contains(QLatin1Char('?')))
            return text.contains(p, Qt::CaseInsensitive);
        return QRegularExpression::fromWildcard(p, Qt::CaseInsensitive, QRegularExpression::NonPathWildcardConversion)
            .match(text)
            .hasMatch();
    });
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void Ed3kProxy::onEvent(const PolledEvent& event, bool* handled)
{
#ifdef EMULE_PROXY_ENGINE
    if (!m_started)
        return;
    namespace ev = ffi::event;
    const ffi::Event& e = event;
    const auto take = [handled] {
        if (handled)
            *handled = true;
    };
    if (const auto* a = std::get_if<ev::ProxyAsk>(&e)) {
        take();
        servedAsked(a->ask, QByteArray(reinterpret_cast<const char*>(a->node.bytes.data()), int(a->node.bytes.size())),
                    keyOf(a->linkId), QString::fromStdString(a->link), QString::fromStdString(a->host));
        onAsk(a->ask, keyOf(a->linkId), QString::fromStdString(a->link), QString::fromStdString(a->host), a->size);
    } else if (const auto* f = std::get_if<ev::ProxyFetch>(&e)) {
        take();
        onFetch(keyOf(f->linkId), f->size, f->index, QString::fromStdString(f->link));
    } else if (const auto* c = std::get_if<ev::ProxyCommitted>(&e)) {
        if (m_store) {
            Ed3kProxyStore::Piece p;
            p.index = c->index;
            p.day = c->day;
            p.cv = bytesOf(c->cv);
            for (const auto& blk : c->blocks)
                p.blocks.append(bytesOf(blk));
            (void)m_store->commit(keyOf(c->linkId), c->size, p);
            settleReserve(Ed3kProxyStore::fileName(keyOf(c->linkId), c->size));
        }
    } else if (const auto* p = std::get_if<ev::ProxyPaid>(&e)) {
        if (m_store)
            // proxy.md §8/§10.1: blobs are pinned only while actively served (inUse), not for
            // 7 days across idle turns; touch LRU so recently paid blobs stay warm.
            m_store->touch(keyOf(p->linkId), p->size, nowS());
        m_stateDirty = true;
        if (!m_stateTimer.isActive())
            m_stateTimer.start();
    } else if (std::holds_alternative<ev::ProxyLateReceipt>(e)) {
        // the buyer's: one without an answer goes again as it is, over a restart too (§4)
        m_stateDirty = true;
        if (!m_stateTimer.isActive())
            m_stateTimer.start();
    } else if (const auto* r = std::get_if<ev::ProxyRoot>(&e)) {
        if (m_store) {
            Key root{};
            std::copy(r->root.bytes.begin(), r->root.bytes.end(), root.begin());
            m_store->setRoot(keyOf(r->linkId), r->size, root);
            if (const auto* b = m_store->find(keyOf(r->linkId), r->size))
                announceBlob(*b);   // whole: seeded when on
        }
    } else if (const auto* x = std::get_if<ev::ProxyEnded>(&e)) {
        onEnded(x->ask);
    } else if (const auto* al = std::get_if<ev::AliasFound>(&e)) {
        if (m_linkFilter->found(al->search))
            take();
    } else if (const auto* w = std::get_if<ev::WantBlock>(&e)) {
        if (handled && *handled)
            return;
        if (answerBlock(w->id, w->root.bytes, w->offset, w->len))
            take();
    }
#else
    (void)event;
    (void)handled;
#endif
}

void Ed3kProxy::onResolverEvent(Ed3kResolver::TaskId task, const ResolverEvent& ev)
{
    using K = ResolverEvent::Kind;
    Ed3kResolver* r = m_hoster ? m_hoster->resolver() : nullptr;
    // never asks the user: puzzles skipped, codes cancelled
    const FetchId fetch = fetchOf(task);
    if ((m_asks.contains(task) || m_ending.contains(task) || fetch != 0) && r) {
        if (ev.kind == K::Puzzle) {
            r->answerPuzzle(ev.puzzle, {});
            return;
        }
        if (ev.kind == K::Code) {
            r->answerCode(task, {});
            return;
        }
    }
    // a cancelled open: its work file goes once it stopped writing
    if (const auto it = m_ending.find(task); it != m_ending.end()) {
        if (!ev.isFinal())
            return;
        const QString dir = it->second;
        m_ending.erase(it);
        if (!dir.isEmpty())
            dropWork(dir);
        drainWaiting();
        return;
    }
    if (const auto it = m_asks.find(task); it != m_asks.end()) {
        if (it->second.probe)
            return probed(task, ev);
        if (!ev.isFinal())
            return;
        Ask a = it->second;
        m_asks.erase(it);
        checked(std::move(a), ev);
        return;
    }
    if (fetch != 0)
        return onFetchEvent(fetch, ev);
    countUser(task, ev);
}

void Ed3kProxy::onAsk(std::uint64_t ask, const Key& linkId, const QString& link, const QString& host, std::optional<std::uint64_t> size)
{
    Ed3kResolver* r = m_hoster ? m_hoster->resolver() : nullptr;
    if (!m_on || !m_store || !r || !r->available() || host.isEmpty())
        return refuse(ask, kNoResolver);
    const QString site = m_hoster->hosterSite(host);
    Ed3kProxyBudget::Traffic traffic;
    const auto limits = limitsOf(site, &traffic);
    if (!limits)
        return refuse(ask, kNoAccount);
    // §10.2: the deny list on the link, filter lists on the file when its root is known here
    if (denied(m_prefs.proxyDeny, link)
        || std::ranges::any_of(m_store->otherSizes(linkId, 0), [this](const auto* b) { return judgedOut(b->root); })) {
        logHoster(QStringLiteral("proxy: a requested link %1 is filtered").arg(link));
        return refuse(ask, kFiltered);
    }
    // §10.1: free disk below the floor → new links BUSY (a link with a blob of any size isn't new)
    // was: QStorageInfo here (read by readDiskFree every 15 s)
    if (m_diskFree < kDiskFloor && m_store->otherSizes(linkId, 0).isEmpty())
        return refuse(ask, kBusy);
    const QDateTime now = QDateTime::currentDateTime();
    // a file charged whole today costs nothing more
    const bool paid = m_budget.wholeFile(site).value_or(false)
        && std::ranges::any_of(m_store->otherSizes(linkId, 0), [&](const auto* b) {
               return m_budget.charged(site, Ed3kProxyStore::fileName(linkId, b->size), now);
           });
    if (!paid && m_budget.quota(site, *limits, traffic, now, reservedAt(site)) == 0)
        return pause(ask, std::uint64_t(m_budget.nextDay(site, now)));
    // a claim: nothing is dropped for it before the Check told the size
    // was: makeRoom, so any claimed size emptied the cache
    // never fits the cache (§10.1): TOO_LARGE, not BUSY, so the buyer doesn't come back
    if (size && m_store->cap() > 0 && *size > m_store->cap())
        return refuse(ask, kTooLarge);
    if (size && !m_store->hasRoom(*size, nowS(), [this](const Ed3kProxyStore::Blob& b) { return inUse(b); }, true))
        return refuse(ask, kBusy);
    // §4, §10.3: link checks of http-source.md §5 before Check: http(s), host, no userinfo,
    // the scheme's default port only (many hosters still hand out http links)
    const QUrl url(link, QUrl::StrictMode);
    const QString scheme = url.scheme().toLower();
    const QString name = url.host(QUrl::EncodeUnicode);
    const bool https = scheme == QLatin1String("https");
    const int port = url.port();
    const bool badPort = port != -1 && port != (https ? 443 : 80);
    if (!url.isValid() || (!https && scheme != QLatin1String("http")) || name.isEmpty() || !url.userInfo().isEmpty()
        || badPort) {
        logHoster(QStringLiteral("proxy: a requested link %1 fails the link checks").arg(link));
        return refuse(ask, kFiltered);
    }
    Ask a;
    a.ask = ask;
    a.linkId = linkId;
    a.link = link;
    a.host = host;
    a.site = site;
    a.size = size;
    a.started = nowMs();
    // its address: global unicast (a named network: private too), else FILTERED
    // (the resolver checks every address it connects to again, redirects too: GuardedSockets)
    if (!m_dns)
        m_dns = std::make_unique<HostResolver>();
    const bool named = !m_session.settings().network.isEmpty();
    const int token = m_dns->resolve(name, HostResolver::Preference::Any, this, [this, a, named](const HostResolver::Result& res) mutable {
        m_lookups.erase(a.ask);
        if (!res.ok())
            return refuse(a.ask, kNoResolver);
        for (const Address& ip : res.addresses) {
            if (!linkTargetAllowed(ip.toQHostAddress(), named)) {
                logHoster(QStringLiteral("proxy: a requested link %1 leads to %2: refused").arg(a.link, ip.toString()));
                return refuse(a.ask, kFiltered);
            }
        }
        startCheck(std::move(a));
    });
    if (token != 0)
        m_lookups[ask] = token;
}

void Ed3kProxy::startCheck(Ask a)
{
    Ed3kResolver* r = m_hoster ? m_hoster->resolver() : nullptr;
    if (!m_on || !m_store || !r || !r->available())
        return refuse(a.ask, kNoResolver);
    a.started = nowMs();
    auto login = m_hoster->loginFor(a.host);
    if (login)
        login->premium = true;   // limitsOf: what the plugin resumes for premium
    a.task = r->check(a.link, login);
    // how the hoster charges shows from the traffic before a file's first start
    if (!m_budget.wholeFile(a.site))
        rereadAccount(a.site);
    // §10.2: what Kad says the link is, meanwhile; a root known here was judged already
    if (std::ranges::none_of(m_store->otherSizes(a.linkId, 0), [](const auto* b) { return b->root.has_value(); }))
        m_linkFilter->look(a.ask, a.linkId);
    logHoster(QStringLiteral("proxy: asked for %1 (%2): checking").arg(a.link, a.host));
    m_asks[a.task] = std::move(a);
}

void Ed3kProxy::checked(Ask a, const ResolverEvent& ev)
{
    using K = ResolverEvent::Kind;
    if (ev.kind == K::Gone)
        return refuse(a.ask, kGone);
    if (ev.kind == K::Failed) {
        if (ev.code == QLatin1String("noPlugin") || ev.code == QLatin1String("unavailable"))
            return refuse(a.ask, kNoResolver);
        if (ev.code == QLatin1String("private"))
            return refuse(a.ask, kFiltered);
        if (ev.code == QLatin1String("defect") || ev.code == QLatin1String("folder"))
            return refuse(a.ask, kGone);
        return refuse(a.ask, kBusy);
    }
    if (ev.kind != K::Found || !m_store)
        return refuse(a.ask, kBusy);
    if (denied(m_prefs.proxyDeny, ev.name)) {
        logHoster(QStringLiteral("proxy: a requested file '%1' is filtered").arg(ev.name));
        return refuse(a.ask, kFiltered);
    }
    // some hosters tell the size only with the transfer; proxy.md §4: size == 0 -> REFUSED{GONE}
    if (ev.size == 0)
        return a.probe ? refuse(a.ask, kGone) : startProbe(std::move(a), ev);
    if (!a.looked)
        return lookThenChecked(std::move(a), ev);
    const std::uint64_t size = ev.size;
    const QDateTime now = QDateTime::currentDateTime();
    bool resumable = resumableOf(ev.resumable, m_budget.resume(a.site, now));
    const QString checksum = checksumOf(ev);
    // §8: a re-Check telling another file (size or checksum): the hoster replaced it; CHANGED to
    // the link's buyers (this one too), the old blob goes
    std::vector<std::uint64_t> changed;
    std::vector<std::uint64_t> empty;
    for (const auto* old : m_store->otherSizes(a.linkId, 0)) {
        if (changedAtHoster(*old, size, checksum))
            changed.push_back(old->size);
        else if (old->size != size)
            empty.push_back(old->size);
    }
    for (const std::uint64_t oldSize : empty)
        (void)removeBlob(a.linkId, oldSize);
    if (!changed.empty()) {
        logHoster(QStringLiteral("proxy: %1 changed at the hoster, its old copy goes").arg(a.link));
        for (const std::uint64_t oldSize : changed)
            failPiece(a.linkId, oldSize, 0, kChanged, size);
        // §8: this buyer, holding nothing of the old file, goes on with the new one when it named no
        // other size (the engine ended it when it did: the answer is stale then)
    }
    const QString id = Ed3kProxyStore::fileName(a.linkId, size);
    const auto* blob = m_store->find(a.linkId, size);
    const bool whole = blob && blob->whole();
    // §2: a whole blob is an ordinary proxy turn
    if (whole)
        resumable = true;
    if (!resumable && m_prefs.proxyMaxSize > 0 && size > m_prefs.proxyMaxSize)
        return refuse(a.ask, kTooLarge);
    // whole blobs only in the cache: a file above the cap never fits (§10.1)
    if (!whole && m_store->cap() > 0 && size > m_store->cap())
        return refuse(a.ask, kTooLarge);
    // §2: one non-resumable link reserved at a time, queued ones count
    // a queued one can lose its place to a higher bid (§3): the engine ends it at proxyChecked
    const bool others = !resumable && std::ranges::any_of(m_reserves, [&id](const auto& r) { return r.first != id; });
    const auto freed = others ? displacedBy(a.ask, id) : std::optional<std::uint64_t>(0);
    if (!freed)
        return refuse(a.ask, kBusy, reserveEndsAt());
    // §8: a partial one can't be continued (a restart, a hoster that stopped resuming)
    // §4: it asked for another size: `SIZE` by the engine, before any reserve; nothing is dropped for it
    const bool other = a.size && *a.size != size;
    if (!other && !resumable && blob && !m_reserves.contains(id)) {
        (void)removeBlob(a.linkId, size);
        blob = nullptr;
    }
    const std::uint64_t need = size - (blob ? std::min(size, blob->onDisk()) : 0);
    const auto used = [this](const Ed3kProxyStore::Blob& b) { return inUse(b); };
    // hasRoom first: a file that doesn't fit evicts nothing
    // §10.1: pinned blobs may go early for it
    if (!m_store->hasRoom(need, nowS(), used, true) || (!other && !m_store->makeRoom(need, nowS(), used, true)))
        return refuse(a.ask, kBusy);
    Ed3kProxyBudget::Traffic traffic;
    const auto limits = limitsOf(a.site, &traffic);
    if (!limits)
        return refuse(a.ask, kNoAccount);
    const std::uint64_t reserved = reservedAt(a.site);
    std::uint64_t quota = m_budget.quota(a.site, *limits, traffic, now, reserved);
    // a whole blob is served without hoster traffic (§10.1), a reserved one within its reserve
    // so is a file its hoster charged whole today, or that is promised already
    const bool wholeCharge = resumable && !whole && m_budget.wholeFile(a.site).value_or(false);
    const bool covered = wholeCharge && (m_budget.charged(a.site, id, now) || m_charges.contains(id));
    if (quota == 0 && !whole && !m_reserves.contains(id) && *freed == 0 && !covered)
        return pause(a.ask, std::uint64_t(m_budget.nextDay(a.site, now)));
    // charged whole at its start: it has to fit whole
    if (wholeCharge && !covered) {
        if (size > Ed3kProxyBudget::sellMax(*limits, traffic))
            return refuse(a.ask, kTooLarge);
        const std::uint64_t today = m_budget.sellToday(a.site, *limits, traffic, now);
        const std::uint64_t promised = promisedAt(a.site) + reserved;
        if (today < promised || today - promised < size)
            return pause(a.ask, std::uint64_t(m_budget.nextDay(a.site, now)));
    }
    if (resumable && !whole && !other) {
        Charge& c = m_charges[id];
        c.linkId = a.linkId;
        c.size = size;
        c.site = a.site;
        c.asks.insert(a.ask);
    }
    // the engine's own check sees what is left of it
    if (wholeCharge) {
        quota = std::max(quota, size - (blob ? std::min(size, blob->held()) : 0));
        if (!other)
            tellQuota(a.site);
    }
    // §3, §8: a non-resumable link only when its remaining size fits sell_today; reserved at accept
    if (!resumable) {
        if (!m_reserves.contains(id)) {
            const std::uint64_t today = m_budget.sellToday(a.site, *limits, traffic, now) + *freed;
            // promised: pieces in an open due, or paid and not held, and the reserves (§3)
            const std::uint64_t promised = promisedAt(a.site) + reserved;
            if (today < promised || today - promised < need)
                return refuse(a.ask, kNotResumable);
            // was: counted in sold at once
            if (!other)
                m_reserves[id] = Reserve{a.linkId, size, a.site, need, {}};
        }
        if (!other)
            m_reserves[id].asks.insert(a.ask);
        // reserved: the engine's own check against the quota sees it whole
        quota = std::max(quota, size);
    }
    if (!other) {
        m_known[id] = Known{a.link, ev.name, a.host, a.site, checksum, resumable};
        servedChecked(a.ask, ev.name, size);
    }
    if (blob && !other) {
        m_store->touch(a.linkId, size, nowS());
        m_store->setChecksum(a.linkId, size, checksum);
    }
#ifdef EMULE_PROXY_ENGINE
    if (auto* e = engine()) {
        ffi::ProxyCheckInfo c;
        c.size = size;
        c.name = ev.name.toStdString();
        c.checksum = checksum.toStdString();
        c.resumable = resumable;
        c.quota = quota;
        const bool taken = bool(e->proxyChecked(m_session.now(), a.ask, c));
        m_session.pump();
        if (!taken)
            onEnded(a.ask);   // gone meanwhile: no reserve stays
    }
#else
    (void)checksum;
#endif
}

void Ed3kProxy::startProbe(Ask a, const ResolverEvent& found)
{
    Ed3kResolver* r = m_hoster ? m_hoster->resolver() : nullptr;
    Ed3kProxyBudget::Traffic traffic;
    const auto limits = limitsOf(a.site, &traffic);
    if (!r || !r->available() || !limits)
        return refuse(a.ask, kNoResolver);
    if (freeStreams(a.site) <= 0)
        return refuse(a.ask, kBusy);
    const QString dir = workDir(QStringLiteral("probe-%1").arg(a.ask));
    removeDirTree(dir);
    QDir().mkpath(dir);
    a.probe = true;
    a.found = found;
    a.task = r->open(a.link, m_hoster->loginFor(a.host), dir, 0);
    r->setLimit(a.task, 1);
    logHoster(QStringLiteral("proxy: the hoster tells no size for %1, asking with a download").arg(a.link));
    m_asks[a.task] = std::move(a);
}

void Ed3kProxy::probed(Ed3kResolver::TaskId task, const ResolverEvent& ev)
{
    using K = ResolverEvent::Kind;
    const auto it = m_asks.find(task);
    Ask& a = it->second;
    if ((ev.kind == K::Progress || ev.kind == K::Done) && !ev.muxed) {
        // §3: what it fetched counts
        if (const std::uint64_t n = ev.kind == K::Done ? ev.size : ev.bytes; n > a.probed) {
            m_budget.addSold(a.site, n - a.probed, QDateTime::currentDateTime());
            a.probed = n;
        }
    }
    const std::uint64_t size = ev.kind == K::Done ? ev.size : ev.kind == K::Progress ? ev.total : 0;
    // the transfer shows after its first bytes whether it resumes; not waited for
    const bool told = size > 0 && !ev.muxed;
    if (told)
        m_budget.charge(a.site, {Ed3kProxyStore::fileName(a.linkId, size), size}, QDateTime::currentDateTime());
    if (!told && !ev.isFinal() && !ev.muxed)
        return;
    Ask done = a;
    m_asks.erase(it);
    const QString dir = workDir(QStringLiteral("probe-%1").arg(done.ask));
    if (ev.isFinal()) {
        removeDirTreeWhenFree(dir);
    } else {
        m_ending[task] = dir;
        if (Ed3kResolver* r = m_hoster ? m_hoster->resolver() : nullptr)
            r->cancel(task);
    }
    ResolverEvent found = done.found;
    if (told) {
        found.size = size;
        if (ev.resumable)
            found.resumable = ev.resumable;
    } else if (ev.isFinal() && ev.kind != K::Done) {
        found = ev;
    }
    checked(std::move(done), found);
}

void Ed3kProxy::onFetch(const Key& linkId, std::uint64_t size, std::uint32_t index, const QString& link)
{
    if (!m_store || size == 0 || std::uint64_t(index) * kPiece >= size)
        return failPiece(linkId, size, index, kRefused, kGone);
    const QString id = Ed3kProxyStore::fileName(linkId, size);
    Known k = m_known.contains(id) ? m_known[id] : Known{};
    if (k.link.isEmpty())
        k.link = link;
    if (k.host.isEmpty())
        k.host = QUrl(link).host().toLower();
    if (k.site.isEmpty() && m_hoster)
        k.site = m_hoster->hosterSite(k.host);
    m_known[id] = k;
    const Ed3kProxyStore::Blob& blob = m_store->ensure(linkId, size, k.name, k.host, nowS(), k.link);
    m_store->setChecksum(linkId, size, k.checksum);
    const std::uint64_t pieceLen = blob.pieceLen(index);
    // cache hit: no hoster traffic, not in sold (§10.1)
    if (blob.pieces.contains(index)) {
        m_store->touch(linkId, size, nowS());
        QPointer<Ed3kProxy> self(this);
        m_session.readPool(m_store->pathOf(linkId, size)).start([self, path = m_store->pathOf(linkId, size), key = blob.key, linkId, size, index, pieceLen,
                                    cipher = m_store->cipher()] {
            auto plain = Ed3kProxyStore::readPlain(path, key, std::uint64_t(index) * kPiece, std::uint32_t(pieceLen), cipher);
            QMetaObject::invokeMethod(
                QCoreApplication::instance(),
                [self, linkId, size, index, plain = std::move(plain)] {
                    if (!self)
                        return;
                    if (plain)
                        self->givePiece(linkId, size, index, *plain);
                    else
                        self->failPiece(linkId, size, index, kRefused, kBusy);
                },
                Qt::QueuedConnection);
        });
        return;
    }
    if (!limitsOf(k.site, nullptr))
        return failPiece(linkId, size, index, kRefused, kNoAccount);
    // was: room made at accept only, links accepted together filled more than the cap
    if (!roomFor(blob, index, k.resumable)) {
        logHosterWarning(QStringLiteral("proxy: no room in the cache for piece %1 of %2").arg(argStr(index), argStr(k.link)));
        return failPiece(linkId, size, index, kRefused, kBusy);
    }
    // was: PAUSED when sell_today is short; the engine asks only for what is promised, which is
    // fetched also once sell_today ≤ 0, and one ahead within its budget (§3)
    const std::uint64_t at = std::uint64_t(index) * kPiece;
    QList<FetchId> idle;
    for (auto& [fid, f] : m_fetches) {
        if (f.linkId != linkId || f.size != size)
            continue;
        if (f.wanted.contains(index)) {
            f.lastAsk = nowMs();
            return;
        }
        // an open of the blob that gets there without unpaid pieces in between (§5)
        const std::uint64_t reach = std::max(f.onDisk, std::min(size, (std::uint64_t(f.high) + 1) * kPiece));
        const bool ahead = at >= f.base && !f.taken.contains(index) && (f.toEnd || at <= reach);
        const bool onDisk = at >= f.base && !f.taken.contains(index) && at + pieceLen <= f.onDisk;
        const bool runs = f.task != 0 && !f.done;
        if (onDisk || (ahead && (runs || (k.resumable && !f.done)))) {
            f.lastAsk = nowMs();
            f.wanted.insert(index);
            f.high = std::max(f.high, index);
            if (runs && !f.stopping)
                applyLimit(f);
            if (f.task == 0 && !f.done && !onDisk && !openFetch(fid)) {
                // no stream free: once one is
                f.wanted.erase(index);
                if (!std::ranges::any_of(m_waiting, [&](const Waiting& w) { return w.linkId == linkId && w.size == size && w.index == index; }))
                    m_waiting.append({linkId, size, index, link, nowMs()});
                return;
            }
            return pump(fid);
        }
        if (f.wanted.empty() && f.reading.empty())
            idle.append(fid);
    }
    // a seek: opens nobody waits for make room
    for (const FetchId fid : idle)
        endFetch(fid);
    Ed3kResolver* r = m_hoster ? m_hoster->resolver() : nullptr;
    if (!r || !r->available())
        return failPiece(linkId, size, index, kRefused, kNoResolver);
    if (freeStreams(k.site) <= 0) {
        if (!std::ranges::any_of(m_waiting, [&](const Waiting& w) { return w.linkId == linkId && w.size == size && w.index == index; }))
            m_waiting.append({linkId, size, index, link, nowMs()});
        return;
    }
    Fetch f;
    f.linkId = linkId;
    f.size = size;
    f.link = k.link;
    f.host = k.host;
    f.site = k.site;
    f.toEnd = !k.resumable;
    // §8 resume: a little of what is held before is re-fetched and compared (in sold), then on
    // was: the whole committed piece before, only with sell_today ≥ 2 pieces
    const Open open = openFor(blob, index, k.resumable, m_compareWhole.erase(id) > 0);
    f.from = open.from;
    f.base = open.from;
    if (open.known > 0) {
        f.head = Head{index, open.from, open.known};
        f.base = at;
    }
    f.wanted.insert(index);
    f.high = index;
    if (open.verify)
        f.wanted.insert(*open.verify);
    // §5: not resumable: on to the end at our own risk, the traffic is reserved
    if (f.toEnd)
        for (std::uint32_t i = 0; i < blob.pieceCount(); ++i)
            if (!blob.pieces.contains(i))
                f.wanted.insert(i);
    f.lastAsk = nowMs();
    const FetchId fid = m_nextFetch++;
    f.dir = workDir(QStringLiteral("%1.%2").arg(id).arg(fid));
    removeDirTree(f.dir);
    QDir().mkpath(f.dir);
    f.path = QDir(f.dir).filePath(QStringLiteral("data.part"));
    // the resolver resumes from where its part file ends: a sparse one that long (startTail)
    QFile part(f.path);
    if (!part.open(QIODevice::WriteOnly) || ((void)markFileSparse(part), !part.resize(qint64(f.from)))) {
        logHosterWarning(QStringLiteral("proxy: cannot prepare a fetch in %1: %2").arg(f.dir, part.errorString()));
        removeDirTree(f.dir);
        return failPiece(linkId, size, index, kRefused, kBusy);
    }
    part.close();
    f.onDisk = f.from;
    f.counted = f.from;
    // §10.3: the user can see every link fetched with the account
    logHoster(QStringLiteral("proxy: fetching %1 (%2) from piece %3 of %4")
                  .arg(argStr(k.link), argStr(k.site), argStr(f.base / kPiece), argStr((size + kPiece - 1) / kPiece)));
    m_fetches[fid] = std::move(f);
    if (!openFetch(fid)) {
        endFetch(fid);
        failPiece(linkId, size, index, kRefused, kNoResolver);
    }
}

bool Ed3kProxy::roomFor(const Ed3kProxyStore::Blob& blob, std::uint32_t index, bool resumable)
{
    const auto lacks = [](const Ed3kProxyStore::Blob& b, std::uint32_t i) {
        const auto tail = b.tails.find(i);
        return b.pieces.contains(i) ? 0 : b.pieceLen(i) - (tail == b.tails.end() ? 0 : tail->second);
    };
    // pieces on their way, this one once; not resumable: all of the file comes
    std::uint64_t incoming = resumable ? lacks(blob, index) : blob.size - std::min(blob.size, blob.onDisk());
    for (const auto& [id, f] : m_fetches) {
        const bool same = f.linkId == blob.linkId && f.size == blob.size;
        const auto* b = same ? &blob : m_store->find(f.linkId, f.size);
        if (!b || (same && !resumable))
            continue;
        for (const std::uint32_t i : f.wanted)
            if (!same || i != index)
                incoming += lacks(*b, i);
    }
    for (const auto& k : m_keeps)
        incoming += k->bytes;
    return m_store->makeRoom(incoming, nowS(), [&](const Ed3kProxyStore::Blob& b) {
        return (b.linkId == blob.linkId && b.size == blob.size) || inUse(b);
    }, true);
}

bool Ed3kProxy::openFetch(FetchId id)
{
    Fetch& f = m_fetches[id];
    Ed3kResolver* r = m_hoster ? m_hoster->resolver() : nullptr;
    if (!r || !r->available() || freeStreams(f.site) <= 0)
        return false;
    // a parked one goes on from what it has
    const std::uint64_t have = f.onDisk;
    f.from = std::min(f.from, have);
    f.counted = have;
    f.opened = false;
    f.charged = false;
    f.stopping = false;
    f.startedAt = nowMs();
    f.accountAt = nowMs();
    m_budget.startFile(f.site, {Ed3kProxyStore::fileName(f.linkId, f.size), f.size}, QDateTime::currentDateTime());
    rereadAccount(f.site);   // §3: traffic read at each fetch start
    // what the start cost shows in the reads after it
    if (m_budget.trying(f.site) && !m_budget.wholeFile(f.site))
        for (const int ms : {kChargeReadMs, kChargeReadLateMs})
            QTimer::singleShot(ms, this, [this, site = f.site] {
                if (m_started && m_budget.trying(site))
                    rereadAccount(site);
            });
    auto login = m_hoster->loginFor(f.host);
    f.task = r->open(f.link, login, f.dir, have);
    f.limit = 0;
    applyLimit(f);
    return true;
}

int Ed3kProxy::freeStreams(const QString& site) const
{
    if (!m_hoster)
        return 0;
    // hoster.md §3: the stream limit holds over all buyers and the user's own downloads
    int n = m_hoster->streamsAt(site) - m_hoster->runningOpens(site);
    for (const auto& [id, f] : m_fetches)
        if (f.site == site && f.task != 0 && !f.done)
            --n;
    return n;
}

void Ed3kProxy::drainWaiting()
{
    if (m_waiting.isEmpty())
        return;
    const qint64 now = nowMs();
    const QList<Waiting> all = std::exchange(m_waiting, {});
    for (const Waiting& w : all) {
        if (now - w.since >= kWaitStreamMs) {
            failPiece(w.linkId, w.size, w.index, kRefused, kFetchFailed, std::uint64_t(nowS()) + 900);
            continue;
        }
        onFetch(w.linkId, w.size, w.index, w.link);
        for (Waiting& again : m_waiting)
            if (again.linkId == w.linkId && again.size == w.size && again.index == w.index)
                again.since = w.since;
    }
}

void Ed3kProxy::onFetchEvent(FetchId id, const ResolverEvent& ev)
{
    using K = ResolverEvent::Kind;
    Fetch& f = m_fetches[id];
    const auto failAll = [&](std::uint32_t state, std::uint64_t value, std::uint64_t resumeAt = 0) {
        const Key linkId = f.linkId;
        const std::uint64_t size = f.size;
        const std::set<std::uint32_t> pieces = f.wanted;
        if (ev.isFinal())
            f.task = 0;
        endFetch(id);
        for (std::uint32_t i : pieces)
            failPiece(linkId, size, i, state, value, resumeAt);
        const QString blobId = Ed3kProxyStore::fileName(linkId, size);
        settleReserve(blobId);
        if (m_fetchErrors.size() >= kFetchErrorsMax)
            m_fetchErrors.clear();
        m_fetchErrors[blobId] = fetchErrorOf(ev);
        emit cacheChanged();
    };
    // stopped for nobody asking: parked, or on again when somebody asked meanwhile
    if (f.stopping && ev.isFinal() && ev.kind != K::Done && ev.kind != K::Gone) {
        f.task = 0;
        f.stopping = false;
        const bool needs = std::ranges::any_of(f.wanted, [&f](std::uint32_t i) {
            return !f.reading.contains(i) && std::min(f.size, (std::uint64_t(i) + 1) * kPiece) > f.onDisk;
        });
        if (!needs || openFetch(id)) {
            pump(id);
            drainWaiting();
            return;
        }
        for (const std::uint32_t i : f.wanted)
            m_waiting.append({f.linkId, f.size, i, f.link, nowMs()});
        f.wanted.clear();
        return;
    }
    switch (ev.kind) {
    case K::Status:
        return;
    case K::Progress:
    case K::Done: {
        if (ev.muxed)
            return failAll(kRefused, kNoResolver);
        if (!ev.path.isEmpty())
            f.path = ev.path;
        const std::uint64_t bytes = ev.kind == K::Done ? ev.size : ev.bytes;
        const bool wasAt = f.counted > 0;
        if (!f.opened) {
            // told only for an open that was to resume
            if (!ev.from && wasAt)
                return;
            const std::uint64_t from = ev.from.value_or(0);
            if (from < f.counted) {
                // the hoster starts over: from 0 on, and it counts as not resumable
                const QString known = Ed3kProxyStore::fileName(f.linkId, f.size);
                if (auto it = m_known.find(known); it != m_known.end())
                    it->second.resumable = false;
                m_budget.setResume(f.site, false, QDateTime::currentDateTime());
                logHoster(QStringLiteral("proxy: %1 can't resume at an offset").arg(f.site));
                f.from = from;
                f.base = from;
                f.head.reset();
                f.onDisk = from;
                f.counted = from;
                f.taken.clear();   // written again
                // resumable was told: every piece up to the asked ones is refetched, unpaid
            } else if (wasAt) {
                m_budget.setResume(f.site, true, QDateTime::currentDateTime());
            }
            f.opened = true;
        }
        if (ev.resumable && *ev.resumable)
            m_budget.setResume(f.site, true, QDateTime::currentDateTime());
        if (bytes > f.onDisk) {
            f.fails = 0;
            m_fetchErrors.erase(Ed3kProxyStore::fileName(f.linkId, f.size));
        }
        f.onDisk = std::max(f.onDisk, bytes);
        if (ev.kind == K::Done) {
            f.done = true;
            f.task = 0;
        }
        // §3: sold counts hoster bytes fetched
        if (f.onDisk > f.counted) {
            const std::uint64_t delta = f.onDisk - f.counted;
            f.counted = f.onDisk;
            countSold(f, delta);
        }
        // a resolver that knows no limits
        if (!f.done && !f.stopping && f.limit > 0 && f.onDisk > f.limit + kOvershoot)
            park(id);
        // §3: traffic re-read at least every 10 min while fetching
        if (nowMs() - f.accountAt >= kAccountRereadMs) {
            f.accountAt = nowMs();
            rereadAccount(f.site);
        }
        pump(id);
        if (ev.kind == K::Done)
            drainWaiting();
        return;
    }
    case K::Wait:
        if (ev.text == QLatin1StringView("timer"))
            return;
        // the hoster's limit: the traffic is used up, or it asks to wait (§5)
        {
            const std::uint64_t again = std::uint64_t(nowS()) + std::max<std::uint64_t>(ev.seconds, 60);
            const auto acc = m_hoster ? m_hoster->ownAccount(f.site) : std::nullopt;
            const bool out = acc && acc->known && !acc->unlimited && acc->trafficLeft >= 0 && std::uint64_t(acc->trafficLeft) < kPiece;
            return out ? failAll(kPaused, again) : failAll(kRefused, kFetchFailed, again);
        }
    case K::Gone:
        logHoster(QStringLiteral("proxy: %1 is gone at the hoster").arg(f.link));
        return failAll(kRefused, kGone);
    case K::Failed:
        // the sparse front or the holes of taken pieces fail a whole-file checksum: the bytes are
        // in (as the tail fetch)
        if (f.opened && ev.code == QLatin1StringView("hash")) {
            f.done = true;
            f.task = 0;
            const std::uint64_t all = std::uint64_t(std::max<qint64>(0, QFileInfo(f.path).size()));
            if (all > f.counted)
                countSold(f, all - f.counted);
            f.onDisk = std::max(f.onDisk, all);
            f.counted = f.onDisk;
            pump(id);
            drainWaiting();
            return;
        }
        logHosterWarning(QStringLiteral("proxy: fetching %1 failed: %2 %3").arg(f.link, ev.code, ev.text));
        if (ev.code == QLatin1String("noPlugin") || ev.code == QLatin1String("unavailable"))
            return failAll(kRefused, kNoResolver);
        if (ev.code == QLatin1String("private"))
            return failAll(kRefused, kFiltered);
        // was: PAUSED for 15 min, the budget's state
        return tryAgain(id) ? void() : failAll(kRefused, kFetchFailed, std::uint64_t(nowS()) + kFailedS);
    case K::Cancelled:
        return tryAgain(id) ? void() : failAll(kRefused, kFetchFailed, std::uint64_t(nowS()) + 60);
    case K::NeedsUser:
        // nobody is asked for a proxy fetch: only the captcha solvers could help
        logHosterWarning(QStringLiteral("proxy: fetching %1 failed: the hoster wants a %2")
                             .arg(argStr(f.link), argStr(fetchErrorOf(ev))));
        return failAll(kRefused, kFetchFailed, std::uint64_t(nowS()) + kFailedS);
    default:
        if (ev.isFinal())
            return failAll(kRefused, kFetchFailed, std::uint64_t(nowS()) + kFailedS);
        return;
    }
}

bool Ed3kProxy::tryAgain(FetchId id)
{
    Fetch& f = m_fetches[id];
    // §5: a non-resumable stream that broke isn't tried again
    if (f.toEnd && f.onDisk > f.from)
        return false;
    const qint64 now = nowMs();
    if (f.fails++ == 0)
        f.failedAt = now;
    if (f.fails >= kTries || now + kRetryMs - f.failedAt > kTriesMs)
        return false;
    f.task = 0;
    f.stopping = false;
    // nobody waits for it: parked
    if (f.wanted.empty())
        return true;
    QTimer::singleShot(kRetryMs, this, [this, id] {
        const auto it = m_fetches.find(id);
        if (it == m_fetches.end() || it->second.task != 0 || it->second.done || it->second.wanted.empty())
            return;
        if (openFetch(id))
            return;
        // no stream free: once one is
        Fetch& f = it->second;
        for (const std::uint32_t i : std::exchange(f.wanted, {}))
            m_waiting.append({f.linkId, f.size, i, f.link, nowMs()});
    });
    return true;
}

void Ed3kProxy::countUser(Ed3kResolver::TaskId task, const ResolverEvent& ev)
{
    using K = ResolverEvent::Kind;
    if (!m_on || !m_hoster)
        return;
    auto it = m_userOpens.find(task);
    if (ev.kind == K::Progress || ev.kind == K::Done) {
        if (it == m_userOpens.end()) {
            const QString site = m_hoster->siteOfOpen(task);
            if (site.isEmpty() || !limitsOf(site, nullptr))
                return;
            // resumed: not what it had; not told yet: from here
            it = m_userOpens.emplace(task, UserOpen{site, ev.from.value_or(ev.bytes)}).first;
        }
        UserOpen& u = it->second;
        const std::uint64_t bytes = ev.kind == K::Done ? ev.size : ev.bytes;
        if (bytes > u.bytes) {
            m_budget.addFetched(u.site, bytes - u.bytes);
            u.bytes = bytes;
            tellQuota(u.site);
        }
    }
    if (ev.isFinal() && it != m_userOpens.end())
        m_userOpens.erase(it);
}

void Ed3kProxy::park(FetchId id)
{
    Fetch& f = m_fetches[id];
    if (f.task == 0 || f.stopping)
        return;
    f.stopping = true;
    if (Ed3kResolver* r = m_hoster ? m_hoster->resolver() : nullptr)
        r->cancel(f.task);
}

void Ed3kProxy::applyLimit(Fetch& f)
{
    // §5: the pieces asked (the engine asks one ahead) and no more; a whole-file fetch has none
    const std::uint64_t end = (std::uint64_t(f.high) + 1) * kPiece + kLimitSlack;
    const std::uint64_t to = f.toEnd || end >= f.size ? 0 : end;
    if (to == f.limit || f.task == 0)
        return;
    f.limit = to;
    if (Ed3kResolver* r = m_hoster ? m_hoster->resolver() : nullptr)
        r->setLimit(f.task, to);
}

void Ed3kProxy::pump(FetchId id)
{
    const auto it = m_fetches.find(id);
    if (it == m_fetches.end() || !m_store)
        return;
    Fetch& f = it->second;
    const auto* blob = m_store->find(f.linkId, f.size);
    if (!blob)
        return endFetch(id);
    // its file is on the way to another folder: moved() comes back here
    if (m_store->moving(f.linkId, f.size))
        return;
    for (std::uint32_t i : std::set<std::uint32_t>(f.wanted)) {
        const std::uint64_t at = std::uint64_t(i) * kPiece;
        const std::uint64_t len = blob->pieceLen(i);
        if (f.toEnd && !f.reading.empty())
            break;   // handed in in order
        if (f.reading.contains(i) || at < f.base || f.path.isEmpty() || at + len > f.onDisk)
            continue;
        f.reading.insert(i);
        // read, encrypt into the blob, plain bytes back, its space in the work file freed: on a worker
        QPointer<Ed3kProxy> self(this);
        m_session.readPool(f.path).start([self, id, i, src = f.path, at, len, dst = m_store->pathOf(f.linkId, f.size), key = blob->key,
                                    cipher = m_store->cipher(), head = f.head && f.head->index == i ? f.head : std::nullopt] {
            std::optional<QByteArray> plain;
            bool differs = false;
            // the resolver drops ".part" when it is done, its event may still be on the way
            QStringList paths{src};
            if (src.endsWith(QLatin1StringView(".part")))
                paths << src.chopped(5);
            for (const QString& path : paths) {
                plain = readPiece(path, at, len, head, dst, key, cipher, &differs);
                if (!plain && !differs && !QFileInfo::exists(path))
                    continue;
                if (plain && !Ed3kProxyStore::writePiece(dst, key, at, *plain, cipher))
                    plain.reset();
                if (plain) {
                    QFile hole(path);
                    if (hole.open(QIODevice::ReadWrite | QIODevice::ExistingOnly))
                        (void)punchFileHole(hole, qint64(at), qint64(len));
                }
                break;
            }
            QMetaObject::invokeMethod(
                QCoreApplication::instance(),
                [self, id, i, differs, plain = std::move(plain)] {
                    if (self && differs)
                        self->headDiffers(id);
                    else if (self)
                        self->pieceCopied(id, i, plain);
                },
                Qt::QueuedConnection);
        });
    }
    // whole and handed in: the work file goes
    if (f.wanted.empty() && f.reading.empty() && f.done && f.onDisk >= f.size && f.taken.contains(blob->pieceCount() - 1)) {
        const QString blobId = Ed3kProxyStore::fileName(f.linkId, f.size);
        endFetch(id);
        // its last commitments may still be on the way
        QTimer::singleShot(kTimerMs, this, [this, blobId] { settleReserve(blobId); });
    }
}

void Ed3kProxy::pieceCopied(FetchId id, std::uint32_t index, std::optional<QByteArray> plain)
{
    const auto it = m_fetches.find(id);
    if (it == m_fetches.end())
        return;
    Fetch& f = it->second;
    f.reading.erase(index);
    if (!plain && ++f.readFails <= kReadRetries) {
        QTimer::singleShot(kReadRetryMs, this, [this, id] { pump(id); });
        return;
    }
    f.readFails = 0;
    f.wanted.erase(index);
    const Key linkId = f.linkId;
    const std::uint64_t size = f.size;
    if (!plain) {
        logHosterWarning(QStringLiteral("proxy: cannot store piece %1 of %2").arg(argStr(index), argStr(f.link)));
        failPiece(linkId, size, index, kRefused, kBusy);
    } else {
        f.taken.insert(index);
        givePiece(linkId, size, index, *plain);
    }
    pump(id);
}

void Ed3kProxy::givePiece(const Key& linkId, std::uint64_t size, std::uint32_t index, const QByteArray& plain)
{
    if (m_store)
        m_store->touch(linkId, size, nowS());
#ifdef EMULE_PROXY_ENGINE
    if (auto* e = engine()) {
        const auto day = std::uint32_t(nowS() / 86400);
        const auto ok = e->proxyPiece(m_session.now(), ffiKey(linkId), size, index, day,
                                      std::span<const std::byte>(reinterpret_cast<const std::byte*>(plain.constData()),
                                                                 std::size_t(plain.size())));
        m_session.pump();
        if (HosterCounters* c = ok && m_hoster ? m_hoster->counters() : nullptr) {
            c->proxySentBytes += std::uint64_t(plain.size());
            ++c->proxyPiecesSent;
        }
        // §8: the piece changed at the hoster (its buyers got CHANGED): the blob goes
        if (!ok && ok.error() == ffi::Error::Malformed) {
            logHoster(QStringLiteral("proxy: a piece changed at the hoster, its cached copy goes"));
            (void)removeBlob(linkId, size);
        }
    }
#else
    (void)linkId;
    (void)size;
    (void)index;
    (void)plain;
#endif
}

void Ed3kProxy::failPiece(const Key& linkId, std::uint64_t size, std::uint32_t index, std::uint32_t state, std::uint64_t value,
                          std::uint64_t resumeAt)
{
#ifdef EMULE_PROXY_ENGINE
    if (auto* e = engine()) {
        (void)e->proxyPieceFailed(m_session.now(), ffiKey(linkId), size, index, state, value, resumeAt);
        m_session.pump();
    }
#else
    (void)linkId;
    (void)size;
    (void)index;
    (void)state;
    (void)value;
    (void)resumeAt;
#endif
    // §8: CHANGED drops the blob
    if (state == kChanged)
        (void)removeBlob(linkId, size);
}

std::optional<QByteArray> Ed3kProxy::readPiece(const QString& src, std::uint64_t at, std::uint64_t len, const std::optional<Head>& head,
                                               const QString& dst, const Key& key, const Ed3kProxyStore::Cipher& cipher, bool* differs)
{
    const std::uint64_t from = head ? head->from : at;
    const std::uint64_t want = at + len - from;
    QByteArray got;
    {
        // shared: else Windows refuses the resolver's rename meanwhile
        QFile in(src);
        if (!openReadShared(in) || !in.seek(qint64(from)))
            return std::nullopt;
        got = in.read(qint64(want));
    }
    if (got.size() != qsizetype(want))
        return std::nullopt;
    if (!head)
        return got;
    const std::uint64_t first = std::min(at, from);
    const auto held = Ed3kProxyStore::readPlain(dst, key, first, std::uint32_t(head->known - first), cipher);
    const auto both = qsizetype(std::min(head->known, at + len) - from);
    if (!held || QByteArrayView(*held).sliced(qsizetype(from - first), both) != QByteArrayView(got).first(both)) {
        *differs = true;
        return std::nullopt;
    }
    return from > at ? held->first(qsizetype(from - at)) + got : got.sliced(qsizetype(at - from));
}

void Ed3kProxy::headDiffers(FetchId id)
{
    const auto it = m_fetches.find(id);
    if (it == m_fetches.end() || !it->second.head)
        return;
    const Fetch f = it->second;
    logHoster(QStringLiteral("proxy: what is held of %1 differs from the hoster's, a whole piece is compared").arg(f.link));
    if (const auto* b = m_store ? m_store->find(f.linkId, f.size) : nullptr)
        (void)m_store->setTail(f.linkId, f.size, b->key, f.head->index, 0);
    endFetch(id, false);
    m_compareWhole.insert(Ed3kProxyStore::fileName(f.linkId, f.size));
    for (const std::uint32_t i : f.wanted)
        onFetch(f.linkId, f.size, i, f.link);
}

void Ed3kProxy::keepTails(const Fetch& f)
{
    const auto* blob = m_store ? m_store->find(f.linkId, f.size) : nullptr;
    const auto known = m_known.find(Ed3kProxyStore::fileName(f.linkId, f.size));
    // no cache, a link that can't go on from them, its file under way to another folder
    if (!blob || f.toEnd || f.path.isEmpty() || f.onDisk <= f.from || m_store->cap() == 0 || m_store->moving(f.linkId, f.size)
        || known == m_known.end() || !known->second.resumable || m_diskFree < kDiskFloor)
        return;
    struct Part {
        std::uint32_t index;
        std::uint64_t at;
        std::uint64_t had;   ///< in the blob
        std::uint64_t end;
    };
    std::vector<Part> parts;
    // was: thrown away with the work file, fetched again at the next open
    std::uint64_t room = m_store->used();
    for (const auto& k : m_keeps)
        room += k->bytes;
    room = m_store->cap() > room ? m_store->cap() - room : 0;
    std::uint64_t bytes = 0;
    for (std::uint32_t i = std::uint32_t(f.base / kPiece); i < blob->pieceCount() && std::uint64_t(i) * kPiece < f.onDisk; ++i) {
        const std::uint64_t at = std::uint64_t(i) * kPiece;
        const std::uint64_t end = std::min(at + blob->pieceLen(i), f.onDisk);
        const auto tail = blob->tails.find(i);
        const std::uint64_t had = tail == blob->tails.end() ? 0 : tail->second;
        if (at < f.base || f.taken.contains(i) || f.reading.contains(i) || blob->pieces.contains(i) || end - at < kTailMin || end <= at + had)
            continue;
        // never over the cap, nothing is dropped for it
        if (const std::uint64_t more = end - at - had; bytes + more <= room) {
            bytes += more;
            parts.push_back({i, at, had, end});
        }
    }
    if (parts.empty())
        return;
    auto keep = std::make_shared<Keep>();
    keep->linkId = f.linkId;
    keep->size = f.size;
    keep->key = blob->key;
    keep->path = m_store->pathOf(f.linkId, f.size);
    keep->dir = f.dir;
    keep->bytes = bytes;
    m_keeps.push_back(keep);
    QPointer<Ed3kProxy> self(this);
    m_session.readPool(f.path).start([self, keep, parts, src = f.path, head = f.head, cipher = m_store->cipher()] {
        const QString path = !QFile::exists(src) && src.endsWith(QLatin1StringView(".part")) ? src.chopped(5) : src;
        for (const Part& p : parts) {
            const auto h = head && head->index == p.index ? head : std::nullopt;
            bool differs = false;
            auto plain = readPiece(path, p.at, p.end - p.at, h, keep->path, keep->key, cipher, &differs);
            if (differs)
                keep->kept.append({p.index, 0});
            if (plain && Ed3kProxyStore::writePiece(keep->path, keep->key, p.at, std::move(*plain), cipher))
                keep->kept.append({p.index, std::uint32_t(p.end - p.at)});
        }
        keep->done.release();
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, keep] {
                if (self)
                    self->keepDone(keep);
            },
            Qt::QueuedConnection);
    });
}

void Ed3kProxy::keepDone(const std::shared_ptr<Keep>& keep)
{
    if (std::erase(m_keeps, keep) == 0)
        return;   // settleKeeps() was first
    if (m_store && !m_store->find(keep->linkId, keep->size))
        m_store->removeStray(keep->path);
    else if (m_store)
        for (const Keep::Part& p : keep->kept)
            (void)m_store->setTail(keep->linkId, keep->size, keep->key, p.index, p.len);
    if (keep->removeDir)
        dropWork(keep->dir);
}

void Ed3kProxy::settleKeeps(int ms)
{
    const qint64 until = nowMs() + ms;
    for (const auto& keep : std::list(m_keeps))
        if (keep->done.tryAcquire(1, int(std::max<qint64>(0, until - nowMs()))))
            keepDone(keep);
}

void Ed3kProxy::dropWork(const QString& dir)
{
    for (const auto& keep : m_keeps)
        if (keep->dir == dir) {
            keep->removeDir = true;
            return;
        }
    removeDirTreeWhenFree(dir);
}

void Ed3kProxy::endFetch(FetchId id, bool keep)
{
    const auto it = m_fetches.find(id);
    if (it == m_fetches.end())
        return;
    const QString dir = it->second.dir;
    const Ed3kResolver::TaskId task = it->second.task;
    const bool stopping = it->second.stopping;
    if (keep)
        keepTails(it->second);
    m_fetches.erase(it);
    if (task == 0) {
        dropWork(dir);   // a piece may still be read
        return;
    }
    // its writer may still run: the work dir goes with the final event
    m_ending[task] = dir;
    if (Ed3kResolver* r = m_hoster ? m_hoster->resolver() : nullptr; r && !stopping)
        r->cancel(task);
}

void Ed3kProxy::settleReserve(const QString& blobId)
{
    const auto it = m_reserves.find(blobId);
    if (it == m_reserves.end() || !it->second.asks.empty())
        return;
    const Key linkId = it->second.linkId;
    const std::uint64_t size = it->second.size;
    const auto* b = m_store ? m_store->find(linkId, size) : nullptr;
    const bool whole = b && b->whole();
    // the buyer is gone, the fetch goes on to the end (§8)
    if (!whole
        && std::ranges::any_of(m_fetches, [&](const auto& f) { return f.second.linkId == linkId && f.second.size == size && f.second.toEnd; }))
        return;
    // §3: the unfetched rest is promised no more
    const QString site = it->second.site;
    m_reserves.erase(it);
    tellQuota(site);
    if (b && !whole) {
        logHoster(QStringLiteral("proxy: a non-resumable fetch of %1 ended early, its partial copy goes").arg(b->link));
        (void)removeBlob(linkId, size);
    }
}

std::uint64_t Ed3kProxy::reserveEndsAt() const
{
    for (const auto& [id, f] : m_fetches) {
        if (!f.toEnd || f.onDisk <= f.from || f.size <= f.onDisk)
            continue;
        const std::uint64_t ms = std::uint64_t(std::max<qint64>(1, nowMs() - f.startedAt));
        const double perS = double(f.onDisk - f.from) * 1000.0 / double(ms);
        if (perS >= 1.0)
            return std::uint64_t(nowS()) + std::uint64_t(double(f.size - f.onDisk) / perS) + 60;
    }
    return 0;
}

Ed3kProxy::FetchId Ed3kProxy::fetchOf(Ed3kResolver::TaskId task) const
{
    const auto it = std::ranges::find_if(m_fetches, [task](const auto& f) { return task != 0 && f.second.task == task; });
    return it == m_fetches.end() ? 0 : it->first;
}

void Ed3kProxy::onAccount(const QString& host, const ResolverEvent& ev)
{
    if (ev.kind == ResolverEvent::Kind::Account && ev.valid && m_hoster) {
        const QString site = m_hoster->hosterSite(host);
        const QDateTime now = QDateTime::currentDateTime();
        m_budget.trafficRead(site, now);
        if (ev.resumable)
            m_toldResume[site] = *ev.resumable;
        // §3: a refill seen starts a budget day
        if (const auto acc = m_hoster->ownAccount(site); acc && acc->login.proxy && acc->premium && m_on) {
            const Ed3kProxyBudget::Traffic t{ev.trafficLeft, ev.trafficMax, ev.unlimited, ev.noRefill};
            const auto before = m_budget.wholeFile(site);
            if (m_budget.observe(site, t, now, m_hoster->runningOpens(site) > 0))
                logHoster(QStringLiteral("proxy: %1 refilled its traffic, a new budget day starts").arg(site));
            if (const auto whole = m_budget.wholeFile(site); whole && whole != before)
                logHoster(*whole ? QStringLiteral("proxy: %1 charges a file whole at its start, so it counts whole in the proxy's daily limit").arg(site)
                                 : QStringLiteral("proxy: %1 charges the bytes fetched").arg(site));
        }
    }
    publishAds();
}

void Ed3kProxy::rereadAccount(const QString& site)
{
    const qint64 now = nowMs();
    if (!m_hoster || now - m_accountReadAt.value(site, 0) < kRereadMinMs)
        return;
    m_accountReadAt[site] = now;
    if (const auto acc = m_hoster->ownAccount(site))
        m_hoster->checkAccount(acc->login.host, acc->login.user, {});
}

void Ed3kProxy::sweepStore()
{
    if (!m_store)
        return;
    const auto used = [this](const Ed3kProxyStore::Blob& b) { return inUse(b); };
    m_store->sweep(nowS(), used);
    m_store->moveBlobs(used);
}

bool Ed3kProxy::answerBlock(std::uint64_t id, const Key& root, std::uint64_t offset, std::uint32_t len)
{
    if (!m_store)
        return false;
    // root = a link id (proxy buyers), or the computed root of a seeded whole blob
    const Ed3kProxyStore::Blob* b = m_store->findHolding(root, offset, len);
    if (!b) {
        b = m_store->findByRoot(root);
        if (!b || !b->whole() || !b->seed || !m_prefs.proxyCacheSeed || !b->holds(offset, len))
            b = nullptr;
    }
    if (!b)
        return false;
    m_store->touch(b->linkId, b->size, nowS());
    QPointer<Ed3kProxy> self(this);
    const QString path = m_store->pathOf(b->linkId, b->size);
    m_session.reads().startUpload(path, [self, id, path, key = b->key, offset, len,
                                cipher = m_store->cipher()] {
        auto plain = Ed3kProxyStore::readPlain(path, key, offset, len, cipher);
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, id, plain = std::move(plain)] {
                if (!self)
                    return;
                auto* e = self->engine();
                if (!e)
                    return;
                const auto now = self->m_session.now();
                if (!plain) {
                    (void)e->blockFail(now, id);
                } else if (auto buf = ffi::Buffer::alloc(std::size_t(plain->size())); buf) {
                    if (!plain->isEmpty())
                        std::memcpy(buf->bytes().data(), plain->constData(), std::size_t(plain->size()));
                    (void)e->blockProvide(now, id, std::move(*buf));
                } else {
                    (void)e->blockFail(now, id);
                }
                self->m_session.pump();
            },
            Qt::QueuedConnection);
    }, [self, id] {
        auto* e = self ? self->engine() : nullptr;
        return e && e->blockWanted(id);
    });
    return true;
}

void Ed3kProxy::publishAds()
{
    if (!m_started || !m_hoster)
        return;
    const QDateTime now = QDateTime::currentDateTime();
    std::map<QString, Ad> ads;
    QSet<QString> sites;
    if (m_on && (!m_canSell || m_canSell())) {
        for (const Ed3kHosterAccount& a : m_prefs.accounts) {
            if (!a.proxy || a.host.isEmpty())
                continue;
            const QString site = m_hoster->hosterSite(a.host);
            if (sites.contains(site))
                continue;
            Ed3kProxyBudget::Traffic t;
            const auto limits = limitsOf(site, &t);
            if (!limits)
                continue;
            sites.insert(site);
            Ad ad;
            ad.floor = m_prefs.proxyFloor;
            // what is promised is sold (§3); whole pieces
            const std::uint64_t promised = promisedAt(site);
            const std::uint64_t quota = quotaOf(site);
            ad.quota = quota > promised ? (quota - promised) / kPiece * kPiece : 0;
            const auto told = m_toldResume.constFind(site);
            ad.resumable = resumableOf(told == m_toldResume.cend() ? std::nullopt : std::optional<bool>(*told),
                                       m_budget.resume(site, now));
            // the size cap is for what can't resume (§2); the cache cap for all (§10.1)
            ad.maxSize = ad.resumable ? 0 : m_prefs.proxyMaxSize;
            if (const std::uint64_t cap = m_store ? m_store->cap() : 0; cap > 0 && (ad.maxSize == 0 || cap < ad.maxSize))
                ad.maxSize = cap;
            // charged whole: a larger one never fits a day
            if (const std::uint64_t most = Ed3kProxyBudget::sellMax(*limits, t);
                m_budget.wholeFile(site).value_or(false) && most > 0 && (ad.maxSize == 0 || most < ad.maxSize))
                ad.maxSize = most;
            // §9: one per host name of the hoster
            for (const QString& host : m_hoster->hostsOf(site))
                ads[host] = ad;
        }
    }
#ifdef EMULE_PROXY_ENGINE
    auto* e = engine();
    if (!e)
        return;
    const auto at = m_session.now();
    // off: hosters no longer premium or switched off
    for (const auto& [host, ad] : m_ads)
        if (!ads.contains(host))
            (void)e->proxyHoster(at, host.toStdString(), std::nullopt);
    for (const auto& [host, ad] : ads) {
        if (const auto it = m_ads.find(host); it != m_ads.end() && it->second == ad)
            continue;
        ffi::ProxyAdInfo info;
        info.floor = ad.floor;
        info.maxSize = ad.maxSize;
        info.quota = ad.quota;
        info.resumable = ad.resumable;
        (void)e->proxyHoster(at, host.toStdString(), info);
    }
    // §8: what PAUSED by the engine itself tells: the hoster's next budget day
    for (auto it = m_resumeAt.begin(); it != m_resumeAt.end();)
        it = ads.contains(it->first) ? std::next(it) : m_resumeAt.erase(it);
    for (const auto& [host, ad] : ads) {
        const auto next = std::uint64_t(std::max<qint64>(0, m_budget.nextDay(m_hoster->hosterSite(host), now)));
        if (const auto it = m_resumeAt.find(host); it != m_resumeAt.end() && it->second == next)
            continue;
        (void)e->proxyHosterResume(at, host.toStdString(), next);
        m_resumeAt[host] = next;
    }
    // §3: the exact budget of each hoster, shared by its host names
    for (const auto& [host, ad] : ads) {
        const QString site = m_hoster->hosterSite(host);
        (void)e->proxyQuota(at, host.toStdString(), site.toStdString(), engineQuota(site));
    }
    m_session.pump();
#endif
    m_ads = std::move(ads);
}

void Ed3kProxy::announceBlobs()
{
    if (!m_store)
        return;
    for (const auto* b : m_store->blobs())
        announceBlob(*b);
}

void Ed3kProxy::announceBlob(const Ed3kProxyStore::Blob& b)
{
#ifdef EMULE_PROXY_ENGINE
    auto* e = engine();
    if (!e || !m_started)
        return;
    ffi::ProxyBlobInfo info;
    std::copy(b.linkId.begin(), b.linkId.end(), info.linkId.begin());
    info.size = b.size;
    info.name = b.name.toStdString();
    info.host = b.host.toStdString();
    info.link = b.link.toStdString();
    info.seed = b.seed && m_prefs.proxyCacheSeed && !judgedOut(b.root);
    for (const auto& [i, p] : b.pieces) {
        ffi::ProxyPieceInfo pi;
        pi.index = p.index;
        pi.day = p.day;
        std::copy_n(reinterpret_cast<const std::uint8_t*>(p.cv.constData()), std::min<qsizetype>(32, p.cv.size()), pi.cv.begin());
        for (qsizetype at = 0; at + 32 <= p.blocks.size(); at += 32) {
            ffi::Key32 v{};
            std::copy_n(reinterpret_cast<const std::uint8_t*>(p.blocks.constData() + at), 32, v.begin());
            pi.blocks.push_back(v);
        }
        info.pieces.push_back(std::move(pi));
    }
    (void)e->proxyBlob(m_session.now(), info);
    m_session.pump();
#else
    (void)b;
#endif
}

std::optional<Ed3kProxyBudget::Limits> Ed3kProxy::limitsOf(const QString& site, Ed3kProxyBudget::Traffic* traffic) const
{
    if (!m_hoster || !m_on)
        return std::nullopt;
    const auto acc = m_hoster->ownAccount(site);
    // §2: only a premium login the user switched on for proxying
    if (!acc || !acc->login.proxy || !acc->premium)
        return std::nullopt;
    if (traffic)
        *traffic = Ed3kProxyBudget::Traffic{acc->trafficLeft, acc->trafficMax, acc->unlimited, acc->noRefill};
    return Ed3kProxyBudget::Limits{acc->login.proxyShare, acc->login.proxyReserve, acc->login.proxyFallbackCap};
}

bool Ed3kProxy::inUse(const Ed3kProxyStore::Blob& b) const
{
    const auto its = [&b](const auto& x) { return x.linkId == b.linkId && x.size == b.size; };
    return std::ranges::any_of(m_fetches, [&its](const auto& f) { return its(f.second); })
        || std::ranges::any_of(m_keeps, [&its](const auto& k) { return its(*k); });
}

void Ed3kProxy::refuse(std::uint64_t ask, std::uint32_t reason, std::uint64_t resumeAt)
{
    servedEnded(ask);
    m_linkFilter->cancel(ask);
#ifdef EMULE_PROXY_ENGINE
    if (auto* e = engine()) {
        (void)e->proxyRefuse(m_session.now(), ask, reason, resumeAt);
        m_session.pump();
    }
#else
    (void)ask;
    (void)reason;
    (void)resumeAt;
#endif
}

void Ed3kProxy::pause(std::uint64_t ask, std::uint64_t resumeAt)
{
    servedEnded(ask);
#ifdef EMULE_PROXY_ENGINE
    if (auto* e = engine()) {
        (void)e->proxyPause(m_session.now(), ask, resumeAt);
        m_session.pump();
    }
#else
    (void)ask;
    (void)resumeAt;
#endif
}

void Ed3kProxy::saveBudget()
{
    if (!m_store)
        return;
    const QString path = budgetPath();
    // nothing sold yet: no file
    if (m_budget.isEmpty() && m_budgetSaved.isEmpty() && !QFile::exists(path))
        return;
    // locked when read: what it says is sold today must not be lost
    if (m_budgetLocked) {
        QByteArray data;
        if (readStateFile(path, data) == StateFile::Locked)
            return;
        m_budget.mergeJson(QJsonDocument::fromJson(data).object());
        m_budgetLocked = false;
    }
    // was: written every 15 s (an fsync on the main thread), changed or not
    QByteArray json = QJsonDocument(m_budget.toJson()).toJson(QJsonDocument::Compact);
    if (json == m_budgetSaved && !blobWriteFailed(path))
        return;
    writeBlobLater(path, std::as_bytes(std::span{json.constData(), std::size_t(json.size())}));
    m_budgetSaved = std::move(json);
}

void Ed3kProxy::loadBudget()
{
    QByteArray data;
    flushBlobWrites(budgetPath());
    const auto found = readStateFile(budgetPath(), data, kReadTries);
    m_budgetLocked = found == StateFile::Locked;
    if (found == StateFile::Read)
        m_budget.fromJson(QJsonDocument::fromJson(data).object());
}

void Ed3kProxy::saveState()
{
#ifdef EMULE_PROXY_ENGINE
    auto* e = engine();
    if (blobWriteFailed(statePath()))
        m_stateDirty = true;
    if (!m_stateDirty || !m_started || !e)
        return;
    loadState();   // never over what was saved before
    if (!m_stateLoaded)
        return;
    const auto state = e->proxyStateExport();
    if (!state)
        return;
    m_stateDirty = false;
    writeBlobLater(statePath(), std::as_bytes(std::span{state->bytes()}));   // the writer logs a failed write
#endif
}

void Ed3kProxy::reloadState()
{
    if (!m_started)
        return;
    m_stateLoaded = false;
    loadState();
}

void Ed3kProxy::loadState()
{
#ifdef EMULE_PROXY_ENGINE
    auto* e = engine();
    if (m_stateLoaded || !e)
        return;
    QByteArray data;
    flushBlobWrites(statePath());
    const auto found = readStateFile(statePath(), data);
    if (found == StateFile::Locked)
        return;   // tried again, not saved over till then
    m_stateLoaded = true;
    if (found == StateFile::Missing)
        return;
    const auto ok = e->proxyStateImport(
        m_session.now(), std::span<const std::byte>(reinterpret_cast<const std::byte*>(data.constData()), std::size_t(data.size())));
    if (!ok && ok.error() == ffi::Error::State)
        m_stateLoaded = false;   // credits off: once they are on
    else if (!ok) {
        const QString bad = statePath() + QStringLiteral(".bad");
        QFile::remove(bad);
        (void)QFile::copy(statePath(), bad);
        logHosterWarning(QStringLiteral("proxy: %1 is unreadable (kept as .bad), late receipts for earlier sales are lost").arg(statePath()));
    }
#endif
}

void Ed3kProxy::readDiskFree()
{
    if (m_diskFreeReading == m_storeDir)
        return;
    m_diskFreeReading = m_storeDir;
    diskPool().start([self = QPointer<Ed3kProxy>(this), dir = m_storeDir, state = stateDir(m_configDir)] {
        const QStorageInfo disk(QFileInfo::exists(dir) ? dir : state);
        const std::uint64_t free = disk.isValid() ? std::uint64_t(disk.bytesAvailable()) : std::numeric_limits<std::uint64_t>::max();
        postToMainThread([self, dir, free] {
            if (!self || self->m_diskFreeReading != dir)
                return;   // another folder meanwhile
            self->m_diskFreeReading.reset();
            self->m_diskFree = free;
        });
    });
}

QString Ed3kProxy::budgetPath() const
{
    return QDir(stateDir(m_configDir)).filePath(QStringLiteral("proxy-budget.json"));
}

QString Ed3kProxy::statePath() const
{
    return QDir(stateDir(m_configDir)).filePath(QStringLiteral("proxy-state.dat"));
}

void Ed3kProxy::sweepAsks()
{
    const qint64 now = nowMs();
    Ed3kResolver* r = m_hoster ? m_hoster->resolver() : nullptr;
    for (auto it = m_asks.begin(); it != m_asks.end();) {
        if (now - it->second.started < kCheckTimeoutMs) {
            ++it;
            continue;
        }
        // §4: no answer within 60 s → NO_RESOLVER
        const std::uint64_t ask = it->second.ask;
        if (it->second.probe)
            m_ending[it->first] = workDir(QStringLiteral("probe-%1").arg(ask));
        if (r)
            r->cancel(it->first);
        it = m_asks.erase(it);
        m_linkFilter->cancel(ask);
        refuse(ask, kNoResolver);
    }
    // fetches nobody asks for any more: parked, later gone
    for (auto it = m_fetches.begin(); it != m_fetches.end();) {
        const auto cur = it++;
        const Fetch& f = cur->second;
        if (!f.wanted.empty() || !f.reading.empty() || f.stopping)
            continue;
        const qint64 idle = now - f.lastAsk;
        if (f.task == 0 ? idle >= kParkedMs : idle >= kIdleFetchMs) {
            if (f.task == 0)
                endFetch(cur->first);
            else
                park(cur->first);
        }
    }
}

void Ed3kProxy::lookThenChecked(Ask a, const ResolverEvent& ev)
{
    a.looked = true;
    if (std::ranges::any_of(m_store->otherSizes(a.linkId, 0), [](const auto* b) { return b->root.has_value(); }))
        return checked(std::move(a), ev);
    const int wait = int(std::clamp<qint64>(kCheckTimeoutMs - 2000 - (nowMs() - a.started), 0, kFilterWaitMs));
    const std::uint64_t ask = a.ask;
    m_linkFilter->finish(ask, ev.size, checksumOf(ev), wait, [this, a = std::move(a), ev](bool refused) {
        if (!m_on || !m_store)
            return refuse(a.ask, kNoResolver);
        if (refused) {
            logHoster(QStringLiteral("proxy: a filter list refuses the file of a requested link %1").arg(a.link));
            return refuse(a.ask, kFiltered);
        }
        checked(a, ev);
    });
}

QString Ed3kProxy::checksumOf(const ResolverEvent& ev)
{
    const QString t = ev.hashType.toLower();
    const bool known = t == QLatin1String("md5") || t == QLatin1String("sha1") || t == QLatin1String("sha256");
    return known && !ev.hash.isEmpty() ? t + QLatin1Char(':') + ev.hash.toLower() : QString();
}

void Ed3kProxy::makeLinkFilter()
{
    Ed3kProxyLinkFilter::Engine e;
    e.start = [this](std::string_view scheme, std::span<const std::uint8_t> id) -> std::optional<std::uint32_t> {
        auto* eng = engine();
        if (!eng || m_session.contactCount() == 0)
            return std::nullopt;
        const auto r = eng->aliasSearchStart(m_session.now(), scheme, id, ED3K_REL_SAME);
        return r ? std::optional(*r) : std::nullopt;
    };
    e.take = [this](std::uint32_t search) {
        std::vector<Ed3kProxyLinkFilter::Candidate> out;
        auto* eng = engine();
        if (!eng)
            return out;
        while (out.size() < 16) {   // the core gives at most 3
            const auto next = eng->aliasSearchNext(search);
            if (!next || !*next)
                break;
            out.push_back({(*next)->root.bytes, (*next)->size});
        }
        (void)eng->aliasSearchEnd(search);
        return out;
    };
    e.end = [this](std::uint32_t search) {
        if (auto* eng = engine())
            (void)eng->aliasSearchEnd(search);
    };
    m_linkFilter = std::make_unique<Ed3kProxyLinkFilter>(std::move(e));
}

std::optional<std::uint64_t> Ed3kProxy::reservesFreed(const QString& id) const
{
    std::uint64_t freed = 0;
    for (const auto& [other, r] : m_reserves) {
        if (other == id)
            continue;
        // nobody queued for it (its fetch goes on), or being fetched: its turn began
        if (r.asks.empty() || std::ranges::any_of(m_fetches, [&r](const auto& f) { return f.second.linkId == r.linkId && f.second.size == r.size; }))
            return std::nullopt;
        freed += r.left;
    }
    return freed;
}

std::optional<std::uint64_t> Ed3kProxy::displacedBy(std::uint64_t ask, const QString& id) const
{
#ifdef EMULE_PROXY_ENGINE
    if (auto* e = engine()) {
        if (const auto d = e->proxyDisplaces(m_session.now(), ask); d && *d)
            return reservesFreed(id);
    }
#else
    (void)ask;
    (void)id;
#endif
    return std::nullopt;
}

std::uint64_t Ed3kProxy::promisedAt(const QString& site) const
{
#ifdef EMULE_PROXY_ENGINE
    if (auto* e = engine())
        return e->proxyPromised(site.toStdString()).value_or(0);
#else
    (void)site;
#endif
    return 0;
}

std::uint64_t Ed3kProxy::reservedAt(const QString& site) const
{
    std::uint64_t n = 0;
    for (const auto& [id, r] : m_reserves)
        if (r.site == site)
            n += r.left;
    if (m_budget.wholeFile(site).value_or(false)) {
        const QDateTime now = QDateTime::currentDateTime();
        for (const auto& [id, c] : m_charges)
            if (c.site == site && !m_budget.charged(site, id, now))
                n += c.size;
    }
    return n;
}

std::uint64_t Ed3kProxy::engineQuota(const QString& site) const
{
    std::uint64_t n = quotaOf(site);
    if (!m_budget.wholeFile(site).value_or(false) || !limitsOf(site, nullptr))
        return n;
    for (const auto& [id, c] : m_charges) {
        if (c.site != site)
            continue;
        const auto* b = m_store ? m_store->find(c.linkId, c.size) : nullptr;
        const std::uint64_t left = c.size - (b ? std::min(c.size, b->held()) : 0);
        n += (left + kPiece - 1) / kPiece * kPiece;
    }
    return n;
}

void Ed3kProxy::tellQuota(const QString& site)
{
#ifdef EMULE_PROXY_ENGINE
    if (auto* e = engine())
        (void)e->proxyQuota(m_session.now(), site.toStdString(), site.toStdString(), engineQuota(site));
#else
    (void)site;
#endif
}

void Ed3kProxy::onEnded(std::uint64_t ask)
{
    servedEnded(ask);
    m_linkFilter->cancel(ask);
    for (auto it = m_asks.begin(); it != m_asks.end(); ++it) {
        if (it->second.ask != ask)
            continue;
        if (it->second.probe)
            m_ending[it->first] = workDir(QStringLiteral("probe-%1").arg(ask));
        if (Ed3kResolver* res = m_hoster ? m_hoster->resolver() : nullptr)
            res->cancel(it->first);
        m_asks.erase(it);
        break;
    }
    if (const auto l = m_lookups.find(ask); l != m_lookups.end()) {
        if (m_dns)
            m_dns->cancel(l->second);
        m_lookups.erase(l);
    }
    // never fetched from: promised no more
    for (auto it = m_charges.begin(); it != m_charges.end();) {
        const auto cur = it++;
        if (cur->second.asks.erase(ask) == 0 || !cur->second.asks.empty())
            continue;
        const QString site = cur->second.site;
        m_charges.erase(cur);
        tellQuota(site);
    }
    QStringList left;
    for (auto& [id, r] : m_reserves)
        if (r.asks.erase(ask) > 0)
            left.append(id);
    for (const QString& id : left)
        settleReserve(id);
}

void Ed3kProxy::countSold(Fetch& f, std::uint64_t delta)
{
    const QDateTime now = QDateTime::currentDateTime();
    const Ed3kProxyBudget::File file{Ed3kProxyStore::fileName(f.linkId, f.size), f.size};
    if (!std::exchange(f.charged, true))
        m_budget.charge(f.site, file, now);
    // charged whole: all of a reserve is spent
    std::uint64_t left = m_budget.wholeFile(f.site).value_or(false) ? std::max(delta, f.size) : delta;
    for (auto& [id, r] : m_reserves) {
        if (r.linkId != f.linkId || r.size != f.size)
            continue;
        const std::uint64_t take = std::min(left, r.left);
        r.left -= take;
        left -= take;
    }
    // was: what a reserve covered was in sold already
    m_budget.addSold(f.site, delta, now, file);
    if (HosterCounters* c = m_hoster ? m_hoster->counters() : nullptr)
        c->proxyFetchedBytes += delta;
    tellQuota(f.site);
    if (m_store)
        m_store->addSold(f.linkId, f.size, delta);
}

QString Ed3kProxy::workDir(const QString& name) const
{
    return QDir(m_storeDir).filePath(QStringLiteral("work/") + name);
}

qint64 Ed3kProxy::nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

qint64 Ed3kProxy::nowS()
{
    return QDateTime::currentSecsSinceEpoch();
}

::ed3k::Engine* Ed3kProxy::engine() const
{
    return m_session.engine();
}

void Ed3kProxy::servedAsked(std::uint64_t ask, const QByteArray& node, const Key& linkId, const QString& link,
                            const QString& host)
{
    auto it = std::ranges::find_if(m_served, [&](const auto& r) { return r.second.node == node && r.second.linkId == linkId; });
    if (it == m_served.end())
        it = m_served.emplace(m_nextServed++, Served{node, linkId, link, host, {}, 0, false, {}, 0}).first;
    it->second.ask = ask;
    it->second.endedAt = 0;
}

void Ed3kProxy::servedChecked(std::uint64_t ask, const QString& name, std::uint64_t size)
{
    for (auto& [id, r] : m_served) {
        if (r.ask != ask)
            continue;
        r.name = name;
        r.size = size;
        r.accepted = true;
        return;
    }
}

void Ed3kProxy::servedEnded(std::uint64_t ask)
{
    for (auto it = m_served.begin(); it != m_served.end(); ++it) {
        if (it->second.ask != ask)
            continue;
        // refused before its Check passed: no row
        if (!it->second.accepted) {
            m_served.erase(it);
            return;
        }
        it->second.ask.reset();
        it->second.endedAt = nowMs();
        return;
    }
}

void Ed3kProxy::sweepServed()
{
    const qint64 now = nowMs();
    std::erase_if(m_served, [&](const auto& r) {
        const Served& s = r.second;
        // a fetch going on to the end keeps it (§8)
        const bool fetching = std::ranges::any_of(m_fetches, [&s](const auto& f) {
            return f.second.linkId == s.linkId && f.second.size == s.size && !f.second.done;
        });
        return !s.ask && !fetching && now - s.endedAt > kServedKeepMs;
    });
    // oldest ended first
    while (m_served.size() > kServedMax) {
        auto it = std::ranges::find_if(m_served, [](const auto& r) { return !r.second.ask; });
        if (it == m_served.end())
            break;
        m_served.erase(it);
    }
}

} // namespace eMule::ed3k
