/// @file Ed3kCredit.cpp
/// @brief ed3k credits in the daemon — implementation.

#include "Ed3kCredit.h"

#include "Ed3kKeyFile.h"
#include "Ed3kSession.h"
#include "Ed3kStore.h"
#include "utils/BackgroundFileWriter.h"

#include "utils/Log.h"
#include "utils/ArgStr.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QTimer>
#include <QtEndian>

#include <algorithm>
#include <tuple>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

namespace {

const QString kKeyFile = QStringLiteral("credit.key");
/// the claims of own burns (§6.7): ids, to, amounts; public on the chain, not a secret
const QString kClaimsFile = QStringLiteral("stake-claims.json");
/// highspeed downloads the user enabled per file
const QString kFilesFile = QStringLiteral("credit-files.json");
constexpr std::size_t kFilesMax = 5000;
/// receipts saved, pending credits read
constexpr int kTickMs = 15'000;
/// receipts and own counters on disk this long after one changed: a crash in between loses them,
/// and the pair's next receipts of the day (credit.md §4.2)
constexpr int kSaveSoonMs = 500;
/// the first credits are settled after 1 to 3 h
constexpr qint64 kSettleFirstMinS = 3600;
constexpr qint64 kSettleFirstMaxS = 3 * 3600;
/// below 1 credit nothing is minted that a relay or the gas grant takes (§4.3, §6.6)
constexpr std::uint64_t kSettleFirstMicro = 1'000'000;
/// settle to spend: 2 to 10 min after it is wanted, at most once per hour, receipts at least
/// 1 h old (§6.2 Minimum age)
constexpr int kSpendSettleMinMs = 2 * 60'000;
constexpr int kSpendSettleMaxMs = 10 * 60'000;
constexpr qint64 kSpendSettleGapS = 3600;
constexpr std::uint64_t kSpendMinAgeS = 3600;
/// a ledger that moved: the old one is settled for this long at most (a receipt has to be 30 min
/// old, §6.2), asked again every minute
constexpr qint64 kMoveSettleS = 3600;
constexpr qint64 kMoveAskS = 60;
/// the earning rate's window
constexpr std::int64_t kEarnWindowMs = 15 * 60'000;
/// §9.1: the anonymous credit key (a secret) and the anonymous node ID it belongs to (hex)
const QString kAnonKeyFile = QStringLiteral("credit-anon.key");
const QString kAnonNodeFile = QStringLiteral("credit-anon.node");

bool creditKeyOk(const Seed& s)
{
    return ::ed3k::creditAddress(s).has_value();
}

QString hexOf(std::span<const std::uint8_t> bytes)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(bytes.data()), qsizetype(bytes.size())).toHex());
}

} // namespace

Ed3kCredit::Ed3kCredit(Ed3kSession& session, const QString& configDir, QObject* parent)
    : QObject(parent)
    , m_session(session)
    , m_dir(stateDir(configDir))
{
    m_changed.setSingleShot(true);
    m_changed.setInterval(1000);
    // connect(&m_changed, &QTimer::timeout, this, &Ed3kCredit::statusChanged);
    // connect(&m_changed, &QTimer::timeout, this, [this] {
    //     (void)readPending();
    //     emit statusChanged();
    // });
    // counters only: the small push (PushEd3kCredits), not the whole status
    connect(&m_changed, &QTimer::timeout, this, [this] {
        (void)readPending();
        checkSpendSettle();
        emit countersChanged();
    });
    m_watchExpiry.setSingleShot(true);
    m_watchExpiry.setInterval(75'000);
    connect(&m_watchExpiry, &QTimer::timeout, this, [this] { setWatched(false); });
    m_spendSettle.setSingleShot(true);
    connect(&m_spendSettle, &QTimer::timeout, this, &Ed3kCredit::onSpendSettle);
    m_tick.setInterval(kTickMs);
    m_saveSoon.setSingleShot(true);
    m_saveSoon.setInterval(kSaveSoonMs);
    connect(&m_saveSoon, &QTimer::timeout, this, &Ed3kCredit::saveReceipts);
    connect(&m_tick, &QTimer::timeout, this, &Ed3kCredit::onTick);
    connect(&m_session, &Ed3kSession::aboutToStop, this, &Ed3kCredit::saveReceipts);
    connect(&m_session, &Ed3kSession::eventPolled, this, &Ed3kCredit::onEventPolled, Qt::DirectConnection);
    connect(&m_session, &Ed3kSession::statusChanged, this, &Ed3kCredit::onSessionStatus);
    // §9.1: after each anonStart (also under a new anonymous key)
    connect(&m_session.hide(), &Ed3kHide::started, this, [this] {
        if (m_configured)
            (void)applyAnonKey();
    });
    readAddress();
    readAnonAddress(false);
    loadClaims();
    loadFiles();
}

Ed3kCredit::~Ed3kCredit()
{
    saveReceipts();   // the session may outlive this
}

void Ed3kCredit::setConfig(const Ed3kCreditPrefs& prefs, int endpoints)
{
    const bool market = prefs.bidMaxPrice != m_prefs.bidMaxPrice || prefs.sellFloor != m_prefs.sellFloor || prefs.sellSlots != m_prefs.sellSlots
                        || (m_auto.active && prefs.autoFactor != m_prefs.autoFactor);
    m_prefs = prefs;
    m_endpoints = std::max(endpoints, 0);
    const bool was = m_configured;
    apply();
    // a new configuration applies the market in apply(); else only what moved
    if (m_configured && was && market)
        applyMarket();
    updateAuto();
    changed(true);
}

Ed3kCredit::Status Ed3kCredit::status() const
{
    Status st = m_status;
    st.configured = m_configured;
    st.endpoints = m_configured ? m_endpoints : 0;
    st.address = m_address;
    st.anonAddress = m_anonRaw ? addressText(*m_anonRaw) : QString();
    st.anonSet = m_anonSet;
    st.problem = m_problem;
    st.ledgerDown = m_configured && m_status.ledgerDown;
    st.autoActive = m_auto.active;
    const std::int64_t nowMs = QDateTime::currentMSecsSinceEpoch();
    std::uint64_t earned = 0;
    std::int64_t first = nowMs;
    for (const auto& [at, micro] : m_earned)
        if (at >= nowMs - kEarnWindowMs) {
            earned += micro;
            first = std::min(first, at);
        }
    // over the window, or since the first receipt in it when that is shorter (at least 1 min)
    const std::int64_t span = std::clamp<std::int64_t>(nowMs - first, 60'000, kEarnWindowMs);
    st.earnRate = earned * 3'600'000 / std::uint64_t(span);
    return st;
}

void Ed3kCredit::setOwnBid(const ffi::Root& root, bool on)
{
    if (on) {
        m_ownBids.insert(root);
        m_roots.erase(root);
    } else if (m_ownBids.erase(root) > 0 && m_configured) {
        if (auto* engine = m_session.engine())
            (void)engine->creditBid(m_session.now(), root, 0);
        if (m_files.contains(root))
            bid(root);
    }
}

Ed3kCredit::FileModeResult Ed3kCredit::setFileMode(const ffi::Root& root, FileMode mode, std::uint32_t factor)
{
    if (mode == FileMode::Off) {
        if (m_auto.active)
            return FileModeResult::AutoRunning;
        if (m_files.erase(root) == 0)
            return FileModeResult::Ok;
    } else {
        factor = mode == FileMode::Manual ? std::clamp(factor, Ed3kCreditPrefs::kAutoFactorMin, Ed3kCreditPrefs::kAutoFactorMax) : 0;
        if (const auto can = canEnableFile(mode, factor); can != FileModeResult::Ok)
            return can;
        if (!m_files.contains(root) && m_files.size() >= kFilesMax)
            m_files.erase(m_files.begin());
        FileBid& f = m_files[root];
        f = {mode, factor, f.paying};
    }
    logEd3k(QStringLiteral("ed3k: credits: highspeed download of %1 %2")
                .arg(hexOf(root.bytes).left(8), mode == FileMode::Off ? QStringLiteral("disabled")
                         : QStringLiteral("enabled, up to %1 credits/MiB").arg(double(filePrice(mode, factor)) / double(AutoBid::kMicro), 0, 'f', 1)));
    saveFiles();
    updateFiles();
    bid(root);
    m_session.pump();
    return FileModeResult::Ok;
}

Ed3kCredit::FileModeResult Ed3kCredit::canEnableFile(FileMode mode, std::uint32_t factor) const
{
    if (!m_configured)
        return FileModeResult::NotInUse;
    if (m_status.overdrawn)
        return FileModeResult::Overdrawn;
    // if (m_auto.estimated() < AutoBid::fileNeeds(filePrice(mode, factor)))
    // pending credits count: the file waits for them (settle to spend)
    if (m_auto.estimated() + m_status.pendingMicro < AutoBid::fileNeeds(filePrice(mode, factor)))
        return FileModeResult::NotEnough;
    return FileModeResult::Ok;
}

Ed3kCredit::FileBid Ed3kCredit::fileMode(const ffi::Root& root) const
{
    const auto it = m_files.find(root);
    return it == m_files.end() ? FileBid{} : it->second;
}

std::uint64_t Ed3kCredit::filePrice(FileMode mode, std::uint32_t factor) const
{
    switch (mode) {
    case FileMode::On:
        return m_prefs.autoPrice();
    case FileMode::Manual:
        return std::uint64_t(factor) * 100'000;
    case FileMode::Off:
        break;
    }
    return 0;
}

std::optional<QString> Ed3kCredit::newKey(QString* error)
{
    // a fresh key from the CSPRNG that is a key (§2), written over the old file
    // (moved to renewKey, shared with the anonymous key: tmp file, loadOrCreateSecret, replaceSecret)
    QString err;
    if (!renewKey(kKeyFile, &err)) {
        if (error)
            *error = err;
        return std::nullopt;
    }
    logEd3k(QStringLiteral("ed3k: a new credit key was made"));
    readAddress();
    // m_status = {};   // a new address: no balance, immature
    m_status = Status{.claims = std::move(m_status.claims)};   // claims stay: anyone may claim them (§6.7)
    apply();
    changed(true);
    return m_address;
}

std::optional<QString> Ed3kCredit::importKey(const QByteArray& key, QString* error)
{
    Seed seed{};
    if (key.size() != qsizetype(seed.size())) {
        if (error)
            *error = QStringLiteral("a credit key is 32 bytes");
        return std::nullopt;
    }
    std::copy(key.cbegin(), key.cend(), reinterpret_cast<char*>(seed.data()));
    const bool valid = ffi::creditAddress(seed).has_value();
    QString err;
    const bool ok = valid && replaceSecret(m_dir, kKeyFile, seed, &err);
    wipe(std::span<std::uint8_t>{seed});
    if (!ok) {
        if (error)
            *error = valid ? err : QStringLiteral("not a credit key");
        return std::nullopt;
    }
    logEd3k(QStringLiteral("ed3k: a credit key was imported"));
    readAddress();
    // m_status = {};
    m_status = Status{.claims = std::move(m_status.claims)};
    apply();
    changed(true);
    return m_address;
}

std::vector<ffi::Engine::CreditPeer> Ed3kCredit::peers() const
{
    auto* engine = m_session.engine();
    if (!m_configured || !engine)
        return {};
    return engine->creditPeers(m_session.now()).value_or(std::vector<ffi::Engine::CreditPeer>{});
}

QByteArray Ed3kCredit::exportKey() const
{
    auto key = loadSecret(m_dir, kKeyFile);
    if (!key)
        return {};
    QByteArray out(reinterpret_cast<const char*>(key->data()), qsizetype(key->size()));
    wipe(std::span<std::uint8_t>{*key});
    return out;
}

QString Ed3kCredit::addressText(const ffi::event::CreditAddress& addr)
{
    return QStringLiteral("0x") + hexOf(addr);
}

std::optional<ffi::event::CreditAddress> Ed3kCredit::parseAddress(const QString& text)
{
    const QString t = text.trimmed();
    if (t.size() != 42 || !t.startsWith(QLatin1StringView("0x"), Qt::CaseInsensitive))
        return std::nullopt;
    for (const QChar c : t.mid(2))
        if (!c.isDigit() && !(c.toLower() >= u'a' && c.toLower() <= u'f'))
            return std::nullopt;
    const QByteArray raw = QByteArray::fromHex(t.mid(2).toLatin1());
    ffi::event::CreditAddress out{};
    if (raw.size() != qsizetype(out.size()))
        return std::nullopt;
    std::copy(raw.cbegin(), raw.cend(), reinterpret_cast<char*>(out.data()));
    return out;
}

QString Ed3kCredit::keyFileName()
{
    return kKeyFile;
}

QString Ed3kCredit::filesFileName()
{
    return kFilesFile;
}

QString Ed3kCredit::claimsFileName()
{
    return kClaimsFile;
}

QString Ed3kCredit::receiptsFileName(const QString& address, std::uint64_t chainId, const QString& contract)
{
    return QStringLiteral("credit-receipts-%1-%2-%3.dat").arg(address.mid(2), argStr(chainId), contract.toLower().mid(2, 8));
}

QString Ed3kCredit::anonKeyFileName()
{
    return kAnonKeyFile;
}

ffi::Result<> Ed3kCredit::applyAnonKey()
{
    auto* engine = m_session.engine();
    if (!engine || !m_configured)
        return std::unexpected(ffi::Error::State);
    const auto anon = engine->anonId();
    if (!anon || !*anon)
        return std::unexpected(ffi::Error::State);   // not hiding
    const QByteArray node = QByteArray(reinterpret_cast<const char*>((*anon)->bytes.data()), qsizetype((*anon)->bytes.size())).toHex();
    const QString nodePath = QDir(m_dir).filePath(kAnonNodeFile);
    const QByteArray bound = readBlob(nodePath).trimmed();
    QString err;
    // §9.1: replaced when the anonymous key is, not more often
    if (!bound.isEmpty() && bound != node && QFile::exists(QDir(m_dir).filePath(kAnonKeyFile))) {
        if (!renewKey(kAnonKeyFile, &err)) {
            logEd3kWarning(QStringLiteral("ed3k: credits: no new anonymous credit key (%1)").arg(err));
            return std::unexpected(ffi::Error::Io);
        }
        logEd3k(QStringLiteral("ed3k: credits: a new anonymous key, a new anonymous credit key"));
    }
    auto key = loadOrCreateSecret(m_dir, kAnonKeyFile, creditKeyOk, &err);
    if (!key) {
        logEd3kWarning(QStringLiteral("ed3k: credits: no anonymous credit key (%1)").arg(err));
        return std::unexpected(ffi::Error::Io);
    }
    (void)ownerOnly(QDir(m_dir).filePath(kAnonKeyFile));
    if (bound != node && !writeBlob(nodePath, std::as_bytes(std::span{node.constData(), std::size_t(node.size())})))
        logEd3kWarning(QStringLiteral("ed3k: %1 not written").arg(kAnonNodeFile));
    auto ok = engine->creditAnonKey(m_session.now(), *key);
    wipe(std::span<std::uint8_t>{*key});
    m_anonSet = ok.has_value();
    if (!ok)
        logEd3kWarning(QStringLiteral("ed3k: credits: the anonymous credit key was not taken (error %1)").arg(int(ok.error())));
    readAnonAddress(false);
    m_session.pump();
    changed(true);
    return ok;
}

ffi::Result<> Ed3kCredit::burnForStake(std::uint64_t micro, const ffi::event::CreditAddress& to)
{
    auto* engine = m_session.engine();
    if (!engine || !m_configured)
        return std::unexpected(ffi::Error::State);
    // §9.1 "No burn": the main key only (anon false)
    // was: ToDo of the anonymous key: no anonymous credit address exists here, so no `to` can
    // name one (done: credit-anon.key; a `to` naming it is refused here, the core knows it
    // only while hiding)
    if (isAnon(to)) {
        logEd3kWarning(QStringLiteral("ed3k: stake: a burn to the anonymous credit address is refused (credit.md §9.1)"));
        return std::unexpected(ffi::Error::Config);
    }
    auto ok = engine->creditBurnForStake(m_session.now(), false, micro, to);
    if (ok)
        logEd3k(QStringLiteral("ed3k: stake: burning %1 µ for %2").arg(micro).arg(addressText(to)));
    else
        logEd3kWarning(QStringLiteral("ed3k: stake: burn refused (error %1)").arg(int(ok.error())));
    m_session.pump();
    return ok;
}

ffi::Result<> Ed3kCredit::claimStake(std::uint64_t id)
{
    auto* engine = m_session.engine();
    StakeClaim* c = claim(id);
    // was: ids not kept refused (NotFound)
    // if (!engine || !m_configured || !c)
    //     return std::unexpected(!c ? ffi::Error::NotFound : ffi::Error::State);
    // §9.1 (batch 12 #9): another id only after stakeClaims(id) read it unpaid (readClaim)
    const auto looked = m_looked.find(id);
    if (!c && looked == m_looked.end())
        return std::unexpected(ffi::Error::NotFound);
    if (!engine || !m_configured)
        return std::unexpected(ffi::Error::State);
    if (c && c->state == ClaimState::Paid)
        return std::unexpected(ffi::Error::State);
    // §9.1: no claimStake for the anonymous address
    if ((c && isAnon(c->to)) || (!c && isAnon(looked->second.to)))
        return std::unexpected(ffi::Error::Config);
    // the core refuses an anonymous `to` and an id neither own nor freshly read (State): a kept
    // one not read in this run (after a restart) is read first and claimed on the answer
    if (c && !m_fresh.contains(id)) {
        auto read = engine->creditStakeClaim(m_session.now(), id);
        if (read) {
            c->reclaim = true;
            saveClaims();
            emit stakeChanged();
        }
        m_session.pump();
        return read;
    }
    auto ok = engine->creditClaimStake(m_session.now(), false, id);
    if (ok) {
        if (!c) {
            m_status.claims.push_back(looked->second);
            c = &m_status.claims.back();
        }
        m_looked.erase(id);
        c->state = ClaimState::Claiming;
        c->reclaim = false;
        m_claimSent.push_back(id);
        saveClaims();
        emit stakeChanged();
        changed(true);
    } else {
        logEd3kWarning(QStringLiteral("ed3k: stake: claim %1 refused (error %2)").arg(argStr(id), argStr(int(ok.error()))));
    }
    m_session.pump();
    return ok;
}

ffi::Result<> Ed3kCredit::readClaim(std::uint64_t id)
{
    auto* engine = m_session.engine();
    if (id == 0)
        return std::unexpected(ffi::Error::NotFound);
    if (!engine || !m_configured || m_endpoints == 0)
        return std::unexpected(ffi::Error::State);
    auto ok = engine->creditStakeClaim(m_session.now(), id);
    if (ok)
        m_lookups.insert(id);
    m_session.pump();
    return ok;
}

void Ed3kCredit::refreshClaims()
{
    auto* engine = m_session.engine();
    if (!engine || !m_configured || m_endpoints == 0)
        return;
    for (const StakeClaim& c : m_status.claims)
        if (c.state != ClaimState::Paid)
            (void)engine->creditStakeClaim(m_session.now(), c.id);
    m_session.pump();
}

void Ed3kCredit::setWatched(bool on)
{
    if (on == m_watched)
        return;
    m_watched = on;
    applyWatch();
}

void Ed3kCredit::watchBeat()
{
    m_watchExpiry.start();
    setWatched(true);
}

std::uint64_t Ed3kCredit::spendWanted() const
{
    if (!m_configured || m_status.overdrawn)
        return 0;
    std::uint64_t need = 0;
    const auto want = [&need](std::uint64_t n) { need = need == 0 ? n : std::min(need, n); };
    for (const auto& [root, f] : m_files)
        if (f.mode != FileMode::Off && !f.paying)
            want(AutoBid::fileNeeds(filePrice(f.mode, f.factor)));
    if (m_prefs.autoBid && !m_auto.active)
        want(std::max(m_prefs.autoThreshold, Ed3kCreditPrefs::kAutoThresholdMin) * AutoBid::kMicro);
    return need;
}

void Ed3kCredit::onEventPolled(const ffi::Event& ev, bool* handled)
{
    namespace e = ffi::event;
    if (const auto* fs = std::get_if<e::FileStatus>(&ev)) {
        // not handled here: the joins answer it; only the root is noted for the bid
        if (m_configured && !m_ownBids.contains(fs->root) && m_roots.insert(fs->root).second)
            bid(fs->root);
        return;
    }
    if (const auto* s = std::get_if<e::CreditSigned>(&ev)) {
        ++m_status.receiptsSigned;
        m_saveSoon.start();
        // m_status.kibSigned += s->kib;   // of the whole day: summed up cumulative values
        auto& kib = m_kibSigned[{s->holder, s->day}];
        m_status.kibSigned += s->kib > kib ? s->kib - kib : 0;
        kib = std::max(kib, s->kib);
        std::erase_if(m_kibSigned, [day = s->day](const auto& e) { return e.first.second + 2 < day; });
        m_auto.signedReceipt(s->holder, s->day, s->spent, QDateTime::currentMSecsSinceEpoch());
        updateAuto();
        changed();   // the counter's pending spent
    } else if (const auto* r = std::get_if<e::CreditReceipt>(&ev)) {
        ++m_status.receiptsTaken;
        m_saveSoon.start();
        // m_status.kibTaken += r->kib;   // of the whole day: summed up cumulative values
        m_status.kibTaken += r->kibNew;
        noteEarned(r->issuer, r->day, r->kibMint, r->spent);   // was: kibNew, also above the weekly limit
        changed();   // the counter's pending earned, within 1 s
    } else if (const auto* h = std::get_if<e::CreditSlotHint>(&ev)) {
        // the queue policy granted it already (ffi.md: the engine acts on its own hint)
        ++m_status.slotHints;
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: credit: priority turn to %1 at %2 µ/MiB")
                         .arg(hexOf(h->node.bytes).left(8)).arg(h->price); });
    } else if (std::holds_alternative<e::CreditPaymentLate>(ev)) {
        ++m_status.lateBids;
    } else if (const auto* t = std::get_if<e::CreditTx>(&ev)) {
        m_status.lastTxWhat = t->what;
        m_status.lastTxState = t->state;
        m_status.lastTxRevert = t->revert;
        m_status.lastTx = t->tx ? hexOf(*t->tx) : QString();
        logEd3k(QStringLiteral("ed3k: credit transaction %1: state %2 (revert %3) %4")
                    .arg(argStr(t->what), argStr(t->state), argStr(t->revert), argStr(m_status.lastTx)));
        if (t->what == ED3K_CREDIT_TX_BURN_FOR_STAKE || t->what == ED3K_CREDIT_TX_CLAIM_STAKE) {
            // // a claim that did not go through can be sent again (the tx names no claim id)
            // if (CLAIM_STAKE && (REVERTED || FAILED)) { every Claiming → Waiting; save; stakeChanged }
            // moved to onClaimTx, which also keeps the tx hashes (batch 12 #10)
            onClaimTx(*t);
            emit stakeTx(int(t->what), int(t->state), int(t->revert), m_status.lastTx);
        }
        changed(true);
    } else if (const auto* b = std::get_if<e::CreditBalance>(&ev)) {
        m_status.balance = b->balance;
        m_auto.ledgerBalance(b->balance);
        updateAuto();
        changed(true);
    } else if (const auto* w = std::get_if<e::CreditWrongChain>(&ev)) {
        logEd3kWarning(QStringLiteral("ed3k: credit ledger endpoint %1 is on chain %2, not %3; not used again")
                           .arg(argStr(w->endpoint), argStr(w->chainId), argStr(m_prefs.chainId)));
        if (std::ranges::find(m_status.wrongChain, w->endpoint) == m_status.wrongChain.end())
            m_status.wrongChain.push_back(w->endpoint);
        changed(true);
    } else if (const auto* lr = std::get_if<e::CreditLedgerReach>(&ev)) {
        m_status.ledgerDown = !lr->up;
        if (lr->up)
            logEd3k(QStringLiteral("ed3k: the credit ledger answers again"));
        else
            logEd3kWarning(QStringLiteral("ed3k: no credit ledger node answers: uploads and downloads go on without "
                                          "priority, receipts are kept, proxy downloads are paused"));
        changed(true);
    } else if (std::holds_alternative<e::CreditOverdrawn>(ev)) {
        // §6.4: for good; a new credit address is the way on
        logEd3kWarning(QStringLiteral("ed3k: the credit account is overdrawn (credit.md §6.4)"));
        m_status.overdrawn = true;
        updateAuto();
        changed(true);
    } else if (std::holds_alternative<e::CreditMature>(ev)) {
        logEd3k(QStringLiteral("ed3k: the credit account is mature: signed receipts mint"));
        m_status.mature = true;
        changed(true);
    } else if (const auto* p = std::get_if<e::CreditStakeParams>(&ev)) {
        m_status.stakeRate = p->rate;
        m_status.stakeDelay = p->delay;
        changed(true);
    } else if (std::holds_alternative<e::CreditStakeBurned>(ev) || std::holds_alternative<e::CreditStakeClaimed>(ev)
               || std::holds_alternative<e::CreditStakeClaim>(ev)) {
        // was: ToDo: keep the claims across restarts (a file) once burns can be made from the GUI
        // (done: stake-claims.json, onStakeEvent)
        // m_status.claims.push_back(StakeClaim{sb->id, sb->to, sb->amount, sb->readyAt});
        // std::erase_if(m_status.claims, [id = sc->id](const StakeClaim& c) { return c.id == id; });
        onStakeEvent(ev);
        changed(true);
    } else if (const auto* a = std::get_if<e::CreditRelayAsked>(&ev)) {
        logEd3k(a->tx ? QStringLiteral("ed3k: credit: %1 settles for this node (%2)").arg(hexOf(a->node.bytes).left(8), hexOf(*a->tx))
                      : QStringLiteral("ed3k: credit: %1 did not settle for this node (error %2)").arg(hexOf(a->node.bytes).left(8), argStr(a->code)));
    } else if (std::holds_alternative<e::CreditOffer>(ev) || std::holds_alternative<e::CreditRelayed>(ev)) {
        // informational; nothing to answer
    } else {
        return;
    }
    *handled = true;
    changed();
}

void Ed3kCredit::onSessionStatus()
{
    if (!m_session.isRunning()) {
        m_anonSet = false;   // set again after the next anonStart
        if (m_configured) {
            m_configured = false;
            m_configuredAs.clear();
            m_receiptsPath.clear();   // saved in aboutToStop
            m_tick.stop();
            m_roots.clear();
            m_fresh.clear();   // the core forgets what it read
            m_lookups.clear();
            m_looked.clear();
            m_auto.active = false;
            updateFiles();
            changed(true);
        }
        return;
    }
    if (!m_configured)
        apply();
}

void Ed3kCredit::apply()
{
    auto* engine = m_session.engine();
    if (!engine) {
        m_problem = QStringLiteral("the ed3k node is not running");
        return;
    }
    if (!m_prefs.useCredits) {
        unconfigure(QStringLiteral("turned off in the preferences (useCredits)"));
        return;
    }
    (void)followMove();
    // §7.1: both parameters from the network
    const auto contract = parseAddress(m_prefs.contract);
    if (m_prefs.chainId == 0 || !contract) {
        unconfigure(QStringLiteral("no chain ID or ledger contract set"));
        return;
    }
    QString err;
    auto key = loadKey(true, &err);
    if (!key) {
        unconfigure(QStringLiteral("no credit key: %1").arg(err));
        return;
    }
    readAddress();
    const auto endpoints = std::uint32_t(m_endpoints);
    // §7.3: quorum of different operators; never above what there is
    const std::uint32_t quorum = endpoints == 0 ? 0 : std::clamp<std::uint32_t>(m_prefs.quorum, 1, endpoints);
    const QString as = QStringLiteral("%1/%2/%3/%4/%5").arg(argStr(m_prefs.chainId), argStr(m_prefs.contract.toLower()),
                                argStr(endpoints), argStr(quorum), argStr(m_address));
    if (m_configured && as == m_configuredAs) {
        wipe(std::span<std::uint8_t>{*key});
        return;
    }
    saveReceipts();   // of the configuration before: dropped here
    emit aboutToConfigure();
    m_receiptsPath.clear();
    const auto ok = engine->creditConfigure(m_session.now(), *key, m_prefs.chainId, *contract, endpoints, quorum);
    wipe(std::span<std::uint8_t>{*key});
    if (!ok) {
        // Unsupported: the credit extension is off (ed3k.extOff)
        m_configured = false;
        m_configuredAs.clear();
        m_problem = ok.error() == ffi::Error::Unsupported ? QStringLiteral("the credit extension is turned off")
                                                          : QStringLiteral("not configured (error %1)").arg(int(ok.error()));
        logEd3kWarning(QStringLiteral("ed3k: credits: %1").arg(m_problem));
        return;
    }
    m_configured = true;
    m_configuredAs = as;
    m_problem = endpoints == 0 ? QStringLiteral("no ledger endpoints: receipts are kept, nothing is offered or settled")
                               : QString();
    m_receiptsPath = QDir(m_dir).filePath(receiptsFileName(m_address, m_prefs.chainId, m_prefs.contract));
    // was: one file per address, of whatever ledger was set: A, B, A lost those of A
    if (const QString old = QDir(m_dir).filePath(QStringLiteral("credit-receipts-%1.dat").arg(m_address.mid(2)));
        !QFileInfo::exists(m_receiptsPath) && QFileInfo::exists(old))
        (void)QFile::copy(old, m_receiptsPath);
    m_receiptsLoaded = false;
    m_receiptsSaved.clear();
    m_settleAt = 0;
    loadReceipts();
    emit configured();
    m_tick.start();
    m_status.wrongChain.clear();
    m_status.ledgerDown = false;   // the core looks anew and tells
    applyWatch();   // a new credit service in the core
    logEd3k(QStringLiteral("ed3k: credits on (chain %1, %2 ledger endpoint(s), quorum %3)")
                .arg(argStr(m_prefs.chainId), argStr(endpoints), argStr(quorum)));
    applyMarket();
    if (endpoints > 0)
        (void)engine->creditStakeParams(m_session.now());
    refreshClaims();
    // §9.1: the anonymous credit key exists from here on; the hiding node gets it
    readAnonAddress(true);
    m_anonSet = false;   // a new configuration: given again
    if (const auto anon = engine->anonId(); anon && *anon)
        (void)applyAnonKey();
    m_session.pump();
}

bool Ed3kCredit::followMove()
{
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    while (const Ed3kLedgerMove* move = m_prefs.dueMove(now)) {
        auto* engine = m_session.engine();
        // the old one's receipts are worth nothing at the new one: settled there while it counts
        if (engine && m_endpoints > 0 && now < move->settleUntil && (m_moveSince == 0 || now - m_moveSince < kMoveSettleS)) {
            const QString kept = QDir(m_dir).filePath(receiptsFileName(m_address, m_prefs.chainId, m_prefs.contract));
            if (!m_configured) {
                // a start: that ledger is configured when there may be something
                if (!m_address.isEmpty() && QFileInfo(kept).size() > 0)
                    return false;
            } else if (m_receiptsPath == kept && (m_status.pendingReceipts > 0 || !m_receiptsLoaded)) {
                if (m_moveSince == 0) {
                    // not every node in the same second; in time for settleUntil
                    m_moveSince = now;
                    const qint64 spread = std::min(qint64(m_moveSpreadS), (move->settleUntil - now) / 2);
                    m_moveAsk = now + QRandomGenerator::global()->bounded(spread + 1);
                    logEd3k(QStringLiteral("ed3k: credits: the ledger moved to %1; settling %2 receipt(s) at the old one first")
                                .arg(argStr(move->to), argStr(m_status.pendingReceipts)));
                }
                // again while something is left: a transaction carries only so many
                if (now >= m_moveAsk && !m_status.settling && !m_status.ledgerDown) {
                    m_moveAsk = now + kMoveAskS;
                    (void)engine->creditSettle(m_session.now());
                    m_session.pump();
                }
                return false;
            }
        }
        if (m_configured && m_status.pendingReceipts > 0)
            logEd3kWarning(QStringLiteral("ed3k: credits: %1 receipt(s) were not settled at the old ledger").arg(argStr(m_status.pendingReceipts)));
        saveReceipts();
        const QString to = move->to;
        logEd3k(QStringLiteral("ed3k: credits: ledger %1 instead of %2").arg(to, m_prefs.contract));
        m_prefs.contract = to;
        m_moveSince = 0;
        // read anew there
        m_status.balance.reset();
        m_status.mature = false;
        m_auto.balance.reset();
        m_fresh.clear();
        emit ledgerMoved(to);
    }
    return true;
}

void Ed3kCredit::applyMarket()
{
    auto* engine = m_session.engine();
    if (!engine || !m_configured)
        return;
    // §5.1: the lowest bid taken; slot count 0 follows the queue policy's slots
    const bool sell = m_endpoints > 0;   // a floor needs ledger reads (§7.3)
    const std::optional<std::uint64_t> floor = sell ? std::optional(std::max(m_prefs.sellFloor, Ed3kCreditPrefs::kSellFloorMin)) : std::nullopt;
    if (auto ok = engine->creditSell(m_session.now(), floor, m_prefs.sellSlots); !ok && sell)
        logEd3kWarning(QStringLiteral("ed3k: credits: no priority offered (error %1)").arg(int(ok.error())));
    for (const auto& root : m_roots)
        bid(root);
    for (const auto& [root, f] : m_files)
        if (!m_roots.contains(root))
            bid(root);
    m_session.pump();
}

void Ed3kCredit::bid(const ffi::Root& root)
{
    auto* engine = m_session.engine();
    if (!engine)
        return;
    if (m_ownBids.contains(root))
        return;
    std::uint64_t price = m_auto.price(m_prefs);
    if (const FileBid f = fileMode(root); f.paying)
        price = std::max(price, filePrice(f.mode, f.factor));
    // 0 takes a bid away (receipts only, §5.4)
    // if (auto ok = engine->creditBid(m_session.now(), root, m_prefs.bidMaxPrice); !ok)
    if (auto ok = engine->creditBid(m_session.now(), root, price); !ok)
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: credits: no bid for %1 (error %2)").arg(hexOf(root.bytes).left(8)).arg(int(ok.error())); });
}

void Ed3kCredit::unconfigure(const QString& why)
{
    m_problem = why;
    if (!m_configured)
        return;
    saveReceipts();
    emit aboutToConfigure();
    m_receiptsPath.clear();
    m_tick.stop();
    if (auto* engine = m_session.engine())
        (void)engine->creditOff(m_session.now());
    m_configured = false;
    m_configuredAs.clear();
    m_auto.active = false;
    updateFiles();
    m_anonSet = false;   // credits off takes it away in the core
    logEd3k(why.isEmpty() ? QStringLiteral("ed3k: credits off") : QStringLiteral("ed3k: credits off: %1").arg(why));
    m_session.pump();
}

std::optional<ffi::Key32> Ed3kCredit::loadKey(bool create, QString* error) const
{
    std::optional<Seed> key = create ? loadOrCreateSecret(m_dir, kKeyFile, [](const Seed& s) { return ffi::creditAddress(s).has_value(); }, error)
                                     : loadSecret(m_dir, kKeyFile);
    if (!key)
        return std::nullopt;
    // #ifdef Q_OS_UNIX
    // QFile f(QDir(m_dir).filePath(kKeyFile));
    // if (f.permissions() & (QFileDevice::ReadGroup | ...)) f.setPermissions(ReadOwner | WriteOwner);
    // #endif
    // as private as the node key (§2): owner-only even when it came from elsewhere (0600, or
    // the owner-only DACL on Windows)
    (void)ownerOnly(QDir(m_dir).filePath(kKeyFile));
    if (!ffi::creditAddress(*key)) {
        wipe(std::span<std::uint8_t>{*key});
        if (error)
            *error = QStringLiteral("%1 is not a credit key").arg(kKeyFile);
        return std::nullopt;
    }
    return key;
}

void Ed3kCredit::readAddress()
{
    m_address.clear();
    auto key = loadKey(false, nullptr);
    if (!key)
        return;
    if (const auto addr = ffi::creditAddress(*key))
        m_address = addressText(*addr);
    wipe(std::span<std::uint8_t>{*key});
}

void Ed3kCredit::readAnonAddress(bool create)
{
    m_anonRaw.reset();
    QString err;
    auto key = create ? loadOrCreateSecret(m_dir, kAnonKeyFile, creditKeyOk, &err) : loadSecret(m_dir, kAnonKeyFile);
    if (!key) {
        if (create)
            logEd3kWarning(QStringLiteral("ed3k: credits: no anonymous credit key (%1)").arg(err));
        return;
    }
    (void)ownerOnly(QDir(m_dir).filePath(kAnonKeyFile));
    if (const auto addr = ffi::creditAddress(*key))
        m_anonRaw = *addr;
    wipe(std::span<std::uint8_t>{*key});
}

bool Ed3kCredit::isAnon(const ffi::event::CreditAddress& to) const
{
    return m_anonRaw && *m_anonRaw == to;
}

bool Ed3kCredit::renewKey(const QString& name, QString* error)
{
    // a fresh key from the CSPRNG that is a key (§2), written over the old file
    const QString tmpName = name + QStringLiteral(".new");
    QFile::remove(QDir(m_dir).filePath(tmpName));
    auto key = loadOrCreateSecret(m_dir, tmpName, creditKeyOk, error);
    QFile::remove(QDir(m_dir).filePath(tmpName));
    if (!key)
        return false;
    const bool ok = replaceSecret(m_dir, name, *key, error);
    wipe(std::span<std::uint8_t>{*key});
    return ok;
}

void Ed3kCredit::changed(bool now)
{
    if (now) {
        m_changed.stop();
        (void)readPending();   // the status carries the counters of this state
        emit statusChanged();
    } else if (!m_changed.isActive()) {
        m_changed.start();
    }
}

void Ed3kCredit::onStakeEvent(const ffi::Event& ev)
{
    namespace e = ffi::event;
    if (const auto* sb = std::get_if<e::CreditStakeBurned>(&ev)) {
        logEd3k(QStringLiteral("ed3k: stake: burn mined, claim %1 for %2 ready at %3")
                    .arg(argStr(sb->id), argStr(addressText(sb->to)), argStr(sb->readyAt)));
        // the burn's hash (batch 12 #10): in the event, else the one its CreditTx named before
        m_fresh.insert(sb->id);   // an own burn of this run: claimable at once
        const QString burnTx = std::ranges::any_of(sb->tx, [](std::uint8_t b) { return b != 0; }) ? hexOf(sb->tx) : m_burnTx;
        if (StakeClaim* c = claim(sb->id))
            *c = StakeClaim{sb->id, sb->to, sb->amount, sb->readyAt, ClaimState::Waiting, burnTx, {}, false};
        else
            m_status.claims.push_back(StakeClaim{sb->id, sb->to, sb->amount, sb->readyAt, ClaimState::Waiting, burnTx, {}, false});
        m_burnTx.clear();
    } else if (const auto* sc = std::get_if<e::CreditStakeClaimed>(&ev)) {
        logEd3k(QStringLiteral("ed3k: stake: claim %1 paid to %2").arg(argStr(sc->id), argStr(addressText(sc->to))));
        if (StakeClaim* c = claim(sc->id)) {
            c->state = ClaimState::Paid;
            c->amount = sc->amount;
            c->reclaim = false;
            if (std::ranges::any_of(sc->tx, [](std::uint8_t b) { return b != 0; }))
                c->claimTx = hexOf(sc->tx);
        }
    } else if (const auto* r = std::get_if<e::CreditStakeClaim>(&ev)) {
        StakeClaim* c = claim(r->id);
        // a typed id (readClaim): the fresh view claimStake needs, and the answer for the user
        if (m_lookups.erase(r->id) > 0) {
            if (!r->failed)
                m_fresh.insert(r->id);
            if (!r->failed && r->to && !c)
                m_looked[r->id] = StakeClaim{r->id, *r->to, r->amount, r->readyAt, ClaimState::Waiting, {}, {}, false};
            else
                m_looked.erase(r->id);
            emit stakeLookup(r->id, r->to.has_value(), r->failed, r->to ? addressText(*r->to) : QString(), hexOf(r->amount),
                             r->readyAt, c != nullptr, r->claimed);
        }
        if (!c || r->failed)
            return;   // not ours, or the read failed: as it was
        m_fresh.insert(r->id);
        if (!r->to) {
            // §6.7: a paid claim reads `to` = 0 (never made does not happen for a kept one)
            c->state = ClaimState::Paid;
            c->reclaim = false;
        } else {
            c->to = *r->to;
            c->readyAt = r->readyAt;
            c->amount = r->amount;
            // batch 12 #10: sent before a restart and still unpaid: claimed again once ready
            // (later: not from inside the engine's poll)
            if (c->reclaim && c->state != ClaimState::Paid && r->readyAt <= std::uint64_t(QDateTime::currentSecsSinceEpoch())) {
                c->reclaim = false;
                QTimer::singleShot(0, this, [this, id = r->id] {
                    if (auto ok = claimStake(id); !ok)
                        logEd3kWarning(QStringLiteral("ed3k: stake: claim %1 not sent again (error %2)").arg(argStr(id), argStr(int(ok.error()))));
                    else
                        logEd3k(QStringLiteral("ed3k: stake: claim %1 sent again (unpaid after a restart)").arg(id));
                });
            }
        }
    } else {
        return;
    }
    saveClaims();
    emit stakeChanged();
}

void Ed3kCredit::loadClaims()
{
    m_status.claims.clear();
    // a saveClaims still queued is read back
    const auto raw = BackgroundFileWriter::readFile(QDir(m_dir).filePath(kClaimsFile));
    if (!raw)
        return;
    const QJsonDocument doc = QJsonDocument::fromJson(raw->left(4 * 1024 * 1024));
    if (!doc.isArray()) {
        logEd3kWarning(QStringLiteral("ed3k: %1 does not parse, ignored").arg(kClaimsFile));
        return;
    }
    for (const QJsonValue& v : doc.array()) {
        const QJsonObject o = v.toObject();
        bool okId = false;
        bool okAt = false;
        StakeClaim c;
        c.id = o.value(QStringLiteral("id")).toString().toULongLong(&okId);
        c.readyAt = o.value(QStringLiteral("readyAt")).toString().toULongLong(&okAt);
        const auto to = parseAddress(o.value(QStringLiteral("to")).toString());
        const QByteArray amount = QByteArray::fromHex(o.value(QStringLiteral("amount")).toString().toLatin1());
        const int state = o.value(QStringLiteral("state")).toInt(0);
        c.burnTx = o.value(QStringLiteral("burnTx")).toString();
        c.claimTx = o.value(QStringLiteral("claimTx")).toString();
        if (!okId || c.id == 0 || !okAt || !to || amount.size() != qsizetype(c.amount.size()) || state < 0 || state > 2) {
            logEd3kWarning(QStringLiteral("ed3k: a claim of %1 does not parse, dropped").arg(kClaimsFile));
            continue;
        }
        c.to = *to;
        std::copy(amount.cbegin(), amount.cend(), reinterpret_cast<char*>(c.amount.data()));
        // a claim sent before a restart: its outcome is read again (refreshClaims), and it is
        // claimed again while unpaid (batch 12 #10)
        c.state = state == int(ClaimState::Paid) ? ClaimState::Paid : ClaimState::Waiting;
        c.reclaim = state == int(ClaimState::Claiming);
        if (!claim(c.id))
            m_status.claims.push_back(c);
    }
}

void Ed3kCredit::saveClaims() const
{
    QJsonArray out;
    for (const StakeClaim& c : m_status.claims)
        // u64 as text: a JSON number is a double
        out.append(QJsonObject{{QStringLiteral("id"), QString::number(c.id)},
                               {QStringLiteral("to"), addressText(c.to)},
                               {QStringLiteral("amount"), hexOf(c.amount)},
                               {QStringLiteral("readyAt"), QString::number(c.readyAt)},
                               // one to claim again is still the one sent
                               {QStringLiteral("state"), int(c.reclaim ? ClaimState::Claiming : c.state)},
                               {QStringLiteral("burnTx"), c.burnTx},
                               {QStringLiteral("claimTx"), c.claimTx}});
    const QByteArray data = QJsonDocument(out).toJson(QJsonDocument::Indented);
    QDir().mkpath(m_dir);
    writeBlobLater(QDir(m_dir).filePath(kClaimsFile), std::as_bytes(std::span{data.constData(), std::size_t(data.size())}));
}

Ed3kCredit::StakeClaim* Ed3kCredit::claim(std::uint64_t id)
{
    const auto it = std::ranges::find(m_status.claims, id, &StakeClaim::id);
    return it == m_status.claims.end() ? nullptr : &*it;
}

void Ed3kCredit::onClaimTx(const ffi::event::CreditTx& t)
{
    const QString hash = t.tx ? hexOf(*t.tx) : QString();
    if (t.what == ED3K_CREDIT_TX_BURN_FOR_STAKE) {
        // kept with the claim its StakeBurned names next
        if (!hash.isEmpty())
            m_burnTx = hash;
        return;
    }
    // the tx names no claim id: the claims sent are answered in order
    if (!hash.isEmpty() && !m_claimSent.empty() && t.state == ED3K_CREDIT_STATE_SENT) {
        if (StakeClaim* c = claim(m_claimSent.front()))
            c->claimTx = hash;
        m_claimSent.pop_front();
        saveClaims();
        emit stakeChanged();
        return;
    }
    // a claim that did not go through can be sent again
    if (t.state == ED3K_CREDIT_STATE_REVERTED || t.state == ED3K_CREDIT_STATE_FAILED) {
        for (StakeClaim& c : m_status.claims)
            if (c.state == ClaimState::Claiming)
                c.state = ClaimState::Waiting;
        m_claimSent.clear();
        saveClaims();
        emit stakeChanged();
    }
}

// ---------------------------------------------------------------------------
// Autostart highspeed download
// ---------------------------------------------------------------------------

void Ed3kCredit::AutoBid::signedReceipt(const ffi::event::CreditAddress& holder, std::uint32_t day, std::uint64_t spentMicro,
                                        std::int64_t nowMs)
{
    std::uint64_t& had = spent[{holder, day}];
    const std::uint64_t grew = spentMicro > had ? spentMicro - had : 0;
    had = std::max(had, spentMicro);
    // older than yesterday: no longer open (§5.4)
    today = std::max(today, day);
    std::erase_if(spent, [this](const auto& kv) { return kv.first.second + 1 < today; });
    if (grew == 0)
        return;
    samples.emplace_back(nowMs, grew);
    while (!samples.empty() && samples.front().first < nowMs - kRateWindowMs)
        samples.pop_front();
}

void Ed3kCredit::AutoBid::ledgerBalance(std::uint64_t micro)
{
    balance = micro;
}

std::uint64_t Ed3kCredit::AutoBid::open() const
{
    std::uint64_t sum = 0;
    for (const auto& [key, micro] : spent)
        if (key.second + 1 >= today)
            sum += micro;
    return sum;
}

std::uint64_t Ed3kCredit::AutoBid::estimated() const
{
    const std::uint64_t b = balance.value_or(0);
    const std::uint64_t o = open();
    return b > o ? b - o : 0;
}

std::uint64_t Ed3kCredit::AutoBid::rate(std::int64_t nowMs) const
{
    std::uint64_t sum = 0;
    for (const auto& [at, micro] : samples)
        if (at >= nowMs - kRateWindowMs)
            sum += micro;
    return sum / std::uint64_t(kRateWindowMs / 1000);
}

bool Ed3kCredit::AutoBid::canPay(std::uint64_t price, std::int64_t nowMs) const
{
    if (!balance)
        return false;
    // what is still coming: the recent rate for a while, and one tranche paid ahead
    const std::uint64_t coming = rate(nowMs) * kLookaheadS + price * kTrancheMib;
    // packmule pays no more than 80 % of the read balance open (§5.4): a bid it can't pay
    // would be void (§5.2), so stop before that too
    const std::uint64_t openMax = *balance / 100 * kOpenPct;
    return estimated() > kStopAt + coming && open() + coming < openMax;
}

std::uint64_t Ed3kCredit::AutoBid::fileNeeds(std::uint64_t price)
{
    // 10 credits above where it stops, so it does not flap
    return std::max(kFileMin, kStopAt + price * kTrancheMib + 10 * kMicro);
}

bool Ed3kCredit::AutoBid::filePays(std::uint64_t price, bool was, bool running, bool overdrawn, std::int64_t nowMs) const
{
    if (price == 0 || !running || overdrawn)
        return false;
    return canPay(price, nowMs) && (was || estimated() >= fileNeeds(price));
}

bool Ed3kCredit::AutoBid::update(const Ed3kCreditPrefs& prefs, bool running, bool overdrawn, std::int64_t nowMs)
{
    const bool was = active;
    // §6.4: overdrawn is for good, so never risk it: no read, no auto bid
    if (!prefs.autoBid || !running || overdrawn || !balance) {
        active = false;
    } else if (!active) {
        const std::uint64_t threshold = std::max(prefs.autoThreshold, Ed3kCreditPrefs::kAutoThresholdMin);
        active = estimated() >= threshold * kMicro;
    } else {
        active = canPay(prefs.autoPrice(), nowMs);
    }
    return active != was;
}

std::uint64_t Ed3kCredit::AutoBid::price(const Ed3kCreditPrefs& prefs) const
{
    return active ? std::max(prefs.bidMaxPrice, prefs.autoPrice()) : prefs.bidMaxPrice;
}

void Ed3kCredit::updateAuto()
{
    const bool running = m_session.engine() != nullptr && m_configured;
    updateFiles();
    if (!m_auto.update(m_prefs, running, m_status.overdrawn, QDateTime::currentMSecsSinceEpoch()))
        return;
    logEd3k(QStringLiteral("ed3k: credits: highspeed download %1, about %2 credits left")
                .arg(argStr(m_auto.active ? QStringLiteral("started") : QStringLiteral("stopped")),
                     QString::number(double(m_auto.estimated()) / double(AutoBid::kMicro), 'f', 1)));
    // a lower bid goes at once (§4.1); a raise at most once per 10 min per uploader
    applyMarket();
    changed(true);
}

void Ed3kCredit::updateFiles()
{
    const bool running = m_session.engine() != nullptr && m_configured;
    const std::int64_t now = QDateTime::currentMSecsSinceEpoch();
    for (auto& [root, f] : m_files) {
        const bool pays = m_auto.filePays(filePrice(f.mode, f.factor), f.paying, running, m_status.overdrawn, now);
        if (pays == f.paying)
            continue;
        f.paying = pays;
        if (!running)
            continue;
        logEd3k(QStringLiteral("ed3k: credits: highspeed download of %1 %2")
                    .arg(hexOf(root.bytes).left(8), pays ? QStringLiteral("started") : QStringLiteral("paused: not enough credits")));
        bid(root);
    }
}

void Ed3kCredit::loadFiles()
{
    m_files.clear();
    const auto raw = BackgroundFileWriter::readFile(QDir(m_dir).filePath(kFilesFile));
    if (!raw)
        return;
    const QJsonDocument doc = QJsonDocument::fromJson(raw->left(4 * 1024 * 1024));
    if (!doc.isArray()) {
        logEd3kWarning(QStringLiteral("ed3k: %1 does not parse, ignored").arg(kFilesFile));
        return;
    }
    for (const QJsonValue& v : doc.array()) {
        const QJsonObject o = v.toObject();
        const QByteArray hex = QByteArray::fromHex(o.value(QStringLiteral("root")).toString().toLatin1());
        const int mode = o.value(QStringLiteral("mode")).toInt(0);
        ffi::Root root{};
        if (hex.size() != qsizetype(root.bytes.size()) || mode < int(FileMode::On) || mode > int(FileMode::Manual) || m_files.size() >= kFilesMax)
            continue;
        std::copy(hex.cbegin(), hex.cend(), reinterpret_cast<char*>(root.bytes.data()));
        const std::uint32_t factor = mode == int(FileMode::Manual)
            ? std::uint32_t(std::clamp(o.value(QStringLiteral("factor")).toInt(0), int(Ed3kCreditPrefs::kAutoFactorMin), int(Ed3kCreditPrefs::kAutoFactorMax)))
            : 0;
        m_files[root] = FileBid{FileMode(mode), factor, false};
    }
}

void Ed3kCredit::saveFiles() const
{
    QJsonArray out;
    for (const auto& [root, f] : m_files)
        out.append(QJsonObject{{QStringLiteral("root"), hexOf(root.bytes)}, {QStringLiteral("mode"), int(f.mode)}, {QStringLiteral("factor"), int(f.factor)}});
    const QByteArray data = QJsonDocument(out).toJson(QJsonDocument::Indented);
    QDir().mkpath(m_dir);
    writeBlobLater(QDir(m_dir).filePath(kFilesFile), std::as_bytes(std::span{data.constData(), std::size_t(data.size())}));
}

void Ed3kCredit::onTick()
{
    if (!m_configured)
        return;
    loadReceipts();
    if (readPending())
        changed();
    if (m_prefs.dueMove(QDateTime::currentSecsSinceEpoch()) && followMove()) {
        apply();
        changed(true);
        return;
    }
    settleFirst();
    checkSpendSettle();
    saveReceipts();
}

void Ed3kCredit::saveReceipts()
{
    auto* engine = m_session.engine();
    if (!m_configured || !engine || m_receiptsPath.isEmpty())
        return;
    loadReceipts();   // never over what was kept before
    if (!m_receiptsLoaded)
        return;
    const auto state = engine->creditStateExport();
    if (!state) {
        logEd3kWarning(QStringLiteral("ed3k: credits: receipts not saved (error %1)").arg(int(state.error())));
        return;
    }
    const auto b = state->bytes();
    QByteArray data(qsizetype(sizeof(quint64)), Qt::Uninitialized);
    qToBigEndian(quint64(m_settleAt), data.data());
    data.append(reinterpret_cast<const char*>(b.data()), qsizetype(b.size()));
    if (data == m_receiptsSaved && !blobWriteFailed(m_receiptsPath))
        return;
    m_receiptsSaved = data;
    writeBlobLater(m_receiptsPath, std::as_bytes(std::span(data.constData(), std::size_t(data.size()))));
}

void Ed3kCredit::loadReceipts()
{
    auto* engine = m_session.engine();
    if (m_receiptsLoaded || !engine || m_receiptsPath.isEmpty())
        return;
    const QByteArray data = readBlob(m_receiptsPath);
    if (data.isEmpty() && QFileInfo(m_receiptsPath).size() > 0)
        return;   // held by something: tried again, not saved over till then
    m_receiptsLoaded = true;
    if (data.isEmpty())
        return;
    constexpr qsizetype head = sizeof(quint64);
    const auto body = data.size() < head ? QByteArrayView() : QByteArrayView(data).sliced(head);
    const auto ok = engine->creditStateImport(m_session.now(), std::as_bytes(std::span(body.data(), std::size_t(body.size()))));
    if (!ok) {
        // Config: another chain or contract, the receipts are worth nothing there
        const QString old = m_receiptsPath + QStringLiteral(".old");
        QFile::remove(old);
        (void)QFile::copy(m_receiptsPath, old);
        logEd3kWarning(QStringLiteral("ed3k: credits: %1 not taken (error %2), kept as .old").arg(m_receiptsPath, argStr(int(ok.error()))));
        return;
    }
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    m_settleAt = std::min(qint64(qFromBigEndian<quint64>(data.constData())), now + kSettleFirstMaxS);
    m_receiptsSaved = data;
    (void)readPending();
    if (m_status.pendingReceipts > 0)
        logEd3k(QStringLiteral("ed3k: credits: %1 receipt(s) of an earlier run wait to be settled").arg(m_status.pendingReceipts));
}

bool Ed3kCredit::readPending()
{
    auto* engine = m_session.engine();
    // was: creditPending (receipts, µ, coin); the summary has the balance of the same state too
    ffi::Engine::CreditSummary sum;
    if (m_configured && engine)
        if (auto p = engine->creditSummary(m_session.now()))
            sum = *p;
    Status& st = m_status;
    const auto before = std::tuple(st.pendingReceipts, st.pendingMicro, st.pendingSpent, st.coin, st.nextSettle, st.settling, st.viaRelay,
                                   st.balance, st.cappedPeers, st.weekEnd);
    st.pendingReceipts = sum.receipts;
    st.pendingMicro = sum.earned;
    st.pendingSpent = sum.spent;
    st.coin = sum.coin;
    st.nextSettle = sum.nextSettle;
    st.settling = sum.settling;
    st.viaRelay = sum.viaRelay;
    st.cappedPeers = sum.capped;
    st.weekEnd = sum.weekEnd;
    m_sharePct = sum.sharePct;
    // the balance with what is pending, from one state: they move together
    if (sum.balance && sum.balance != st.balance) {
        st.balance = sum.balance;
        m_auto.ledgerBalance(*sum.balance);
    }
    return before != std::tuple(st.pendingReceipts, st.pendingMicro, st.pendingSpent, st.coin, st.nextSettle, st.settling, st.viaRelay,
                                st.balance, st.cappedPeers, st.weekEnd);
}

void Ed3kCredit::settleFirst()
{
    auto* engine = m_session.engine();
    // an account the ledger knows waits as any (credit.md §6.2)
    // was: balance == 0, also that of one that spent it all
    const std::optional<bool> known = engine ? engine->creditRegistered() : std::nullopt;
    const bool first = engine && m_endpoints > 0 && !m_status.ledgerDown && m_status.coin && known == false
                       && m_status.pendingMicro >= kSettleFirstMicro;
    if (!first) {
        // not while the ledger is only not read yet (a start): the time kept stays
        if (known == true)
            m_settleAt = 0;
        return;
    }
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    if (m_settleAt == 0)
        m_settleAt = now + QRandomGenerator::global()->bounded(kSettleFirstMinS, kSettleFirstMaxS);
    if (now < m_settleAt)
        return;
    m_settleAt = 0;   // again after another wait, while nothing came of it
    const auto ok = engine->creditSettleAged(m_session.now(), kSpendMinAgeS);   // §6.2 Minimum age
    logEd3k(QStringLiteral("ed3k: credits: settling %1 receipt(s)%2%3")
                .arg(argStr(m_status.pendingReceipts), *m_status.coin ? QString() : QStringLiteral(" through a peer: no gas"),
                     ok ? QString() : QStringLiteral(" failed (error %1)").arg(int(ok.error()))));
    m_session.pump();
}

void Ed3kCredit::checkSpendSettle()
{
    auto* engine = m_session.engine();
    const std::uint64_t need = spendWanted();
    // the balance can start it (a file waits for its bid), or pending can't: nothing to settle for
    const bool waits = need > 0 && m_auto.estimated() < need && m_auto.estimated() + m_status.pendingMicro >= need;
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    if (!engine || !m_configured || m_endpoints == 0 || m_status.ledgerDown || !waits || m_status.settling) {
        m_spendSettle.stop();
        return;
    }
    if (m_spendSettle.isActive() || now < m_spendSettledAt + kSpendSettleGapS)
        return;
    const int ms = QRandomGenerator::global()->bounded(kSpendSettleMinMs, kSpendSettleMaxMs);
    m_spendSettle.start(ms);
    logEd3k(QStringLiteral("ed3k: credits: a highspeed download waits for %1 pending credits: settling in %2 min")
                .arg(QString::number(double(m_status.pendingMicro) / double(AutoBid::kMicro), 'f', 1), argStr(ms / 60'000)));
}

void Ed3kCredit::onSpendSettle()
{
    auto* engine = m_session.engine();
    const std::uint64_t need = spendWanted();
    if (!engine || !m_configured || need == 0 || m_auto.estimated() >= need)
        return;
    m_spendSettledAt = QDateTime::currentSecsSinceEpoch();
    const auto ok = engine->creditSettleAged(m_session.now(), kSpendMinAgeS);
    logEd3k(QStringLiteral("ed3k: credits: settling to spend%1").arg(ok ? QString() : QStringLiteral(" failed (error %1)").arg(int(ok.error()))));
    m_session.pump();
    changed();
}

void Ed3kCredit::applyWatch()
{
    auto* engine = m_session.engine();
    if (!engine || !m_configured || m_endpoints == 0)
        return;
    const std::uint32_t s = m_watched ? std::clamp(m_prefs.visibleReadS, Ed3kCreditPrefs::kVisibleReadMin, Ed3kCreditPrefs::kVisibleReadMax) : 0;
    if (auto ok = engine->creditWatch(m_session.now(), s); !ok)
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: credits: watch not set (error %1)").arg(int(ok.error())); });
    m_session.pump();
}

void Ed3kCredit::noteEarned(const ffi::event::CreditAddress& issuer, std::uint32_t day, std::uint64_t kibMint, std::uint64_t spent)
{
    // what it mints (1 credit per MiB, credit.md §6.2) and the uploader's share of what it pays
    std::uint64_t& had = m_spentTaken[{issuer, day}];
    const std::uint64_t paid = spent > had ? spent - had : 0;
    had = std::max(had, spent);
    std::erase_if(m_spentTaken, [day](const auto& e) { return e.first.second + 1 < day; });
    const std::uint64_t micro = kibMint * 15'625 / 16 + paid * m_sharePct / 100;
    const std::int64_t now = QDateTime::currentMSecsSinceEpoch();
    if (micro > 0)
        m_earned.emplace_back(now, micro);
    while (!m_earned.empty() && m_earned.front().first < now - kEarnWindowMs)
        m_earned.pop_front();
}

} // namespace eMule::ed3k
