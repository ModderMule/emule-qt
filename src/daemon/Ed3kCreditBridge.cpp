/// @file Ed3kCreditBridge.cpp
/// @brief ed3k credits over IPC — implementation.

#include "Ed3kCreditBridge.h"
#include "Ed3kBridge.h"
#include "Ed3kOffGate.h"

#include <QCborArray>
#include <QCborMap>

#ifdef EMULE_HAVE_ED3K
#include "Ed3kChain.h"
#include "Ed3kCredit.h"
#include "Ed3kStore.h"

#include <QObject>
#endif

namespace eMule::Ed3kCreditBridge {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

ed3k::Ed3kCredit* s_credit = nullptr;
ed3k::Ed3kChain* s_chain = nullptr;

IpcMessage failure(int seqId, const QString& error)
{
    return IpcMessage::makeResult(seqId, false, QCborMap{{QStringLiteral("error"), error}});
}

#ifdef EMULE_HAVE_ED3K
QString hexOf(std::span<const std::uint8_t> bytes)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(bytes.data()), qsizetype(bytes.size())).toHex());
}

QCborArray claimsToCbor(const std::vector<ed3k::Ed3kCredit::StakeClaim>& claims)
{
    QCborArray out;
    for (const auto& cl : claims)
        out.append(QCborMap{{QStringLiteral("id"), qint64(cl.id)},
                            {QStringLiteral("to"), ed3k::Ed3kCredit::addressText(cl.to)},
                            {QStringLiteral("amount"), hexOf(cl.amount)},
                            {QStringLiteral("readyAt"), qint64(cl.readyAt)},
                            // one sent before a restart, sent again once read unpaid
                            {QStringLiteral("state"), int(cl.reclaim ? ed3k::Ed3kCredit::ClaimState::Claiming : cl.state)},
                            {QStringLiteral("burnTx"), cl.burnTx},
                            {QStringLiteral("claimTx"), cl.claimTx}});
    return out;
}

QCborMap lookupToCbor(quint64 id, bool found, bool failed, const QString& to, const QString& amount, quint64 readyAt, bool kept,
                      bool paid)
{
    const auto i64 = [](quint64 v) { return qint64(std::min<quint64>(v, INT64_MAX)); };
    return QCborMap{{QStringLiteral("id"), i64(id)},          {QStringLiteral("found"), found},
                    {QStringLiteral("failed"), failed},       {QStringLiteral("to"), to},
                    {QStringLiteral("amount"), amount},       {QStringLiteral("readyAt"), i64(readyAt)},
                    {QStringLiteral("kept"), kept},           {QStringLiteral("paid"), paid}};
}

/// error as an ed3k::Error code (0: no node or credits not in use)
IpcMessage stakeResult(int seq, const ::ed3k::Result<>& ok)
{
    return ok ? IpcMessage::makeResult(seq, true)
              : IpcMessage::makeResult(seq, false, QCborMap{{QStringLiteral("error"), int(ok.error())}});
}

/// @p fn(hash text, root) for every file of the request that has an ed3k root
void forEachRoot(const IpcMessage& msg, const std::function<void(const QString&, const ::ed3k::Root&)>& fn)
{
    for (const auto& v : msg.fieldArray(0)) {
        const QByteArray raw = Ed3kBridge::rootOfFile(QByteArray::fromHex(v.toString().toLatin1()));
        ::ed3k::Root root{};
        if (raw.size() != qsizetype(root.bytes.size()))
            continue;
        std::copy(raw.cbegin(), raw.cend(), reinterpret_cast<char*>(root.bytes.data()));
        fn(v.toString(), root);
    }
}

QCborMap creditFiles(const IpcMessage& msg, const ed3k::Ed3kCredit& c)
{
    QCborArray files;
    forEachRoot(msg, [&](const QString& hash, const ::ed3k::Root& root) {
        const auto f = c.fileMode(root);
        files.append(QCborMap{{QStringLiteral("h"), hash}, {QStringLiteral("mode"), int(f.mode)}, {QStringLiteral("factor"), qint64(f.factor)}});
    });
    const auto st = c.status();
    using C = ed3k::Ed3kCredit;
    const auto needed = [&c](C::FileMode mode) {
        return qint64(C::AutoBid::fileNeeds(c.filePrice(mode, Ed3kCreditPrefs::kAutoFactorMin)));
    };
    return QCborMap{{QStringLiteral("configured"), st.configured},
                    {QStringLiteral("autoActive"), st.autoActive},
                    {QStringLiteral("onError"), int(c.canEnableFile(C::FileMode::On, 0))},
                    {QStringLiteral("onNeeded"), needed(C::FileMode::On)},
                    {QStringLiteral("manualError"), int(c.canEnableFile(C::FileMode::Manual, Ed3kCreditPrefs::kAutoFactorMin))},
                    {QStringLiteral("manualNeeded"), needed(C::FileMode::Manual)},
                    {QStringLiteral("factor"), qint64(c.config().autoFactor)},
                    {QStringLiteral("files"), files}};
}

IpcMessage setCreditFiles(const IpcMessage& msg, ed3k::Ed3kCredit& c)
{
    using C = ed3k::Ed3kCredit;
    const qint64 mode = msg.fieldInt(1);
    if (mode < 0 || mode > 2)
        return failure(msg.seqId(), QStringLiteral("no such mode"));
    const auto factor = std::uint32_t(std::clamp<qint64>(msg.fieldInt(2), 0, 1000));
    int set = 0;
    auto bad = C::FileModeResult::Ok;
    forEachRoot(msg, [&](const QString&, const ::ed3k::Root& root) {
        if (bad != C::FileModeResult::Ok)
            return;
        bad = c.setFileMode(root, C::FileMode(mode), factor);
        if (bad == C::FileModeResult::Ok)
            ++set;
    });
    if (bad != C::FileModeResult::Ok) {
        const std::uint64_t price = c.filePrice(C::FileMode(mode), std::clamp(factor, Ed3kCreditPrefs::kAutoFactorMin, Ed3kCreditPrefs::kAutoFactorMax));
        return IpcMessage::makeResult(msg.seqId(), false, QCborMap{{QStringLiteral("error"), int(bad)}, {QStringLiteral("needed"), qint64(C::AutoBid::fileNeeds(price))}});
    }
    return IpcMessage::makeResult(msg.seqId(), true, QCborMap{{QStringLiteral("set"), set}});
}

void answer(const IpcMessage& msg, ed3k::Ed3kCredit& c, const std::function<void(const IpcMessage&)>& reply)
{
    const int seq = msg.seqId();
    QString err;
    switch (msg.type()) {
    case IpcMsgType::NewEd3kCreditKey:
        if (const auto addr = c.newKey(&err))
            reply(IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("address"), *addr}}));
        else
            reply(failure(seq, err));
        break;
    case IpcMsgType::ImportEd3kCreditKey: {
        QString text = msg.fieldString(0).trimmed();
        if (text.startsWith(QLatin1StringView("0x"), Qt::CaseInsensitive))
            text = text.mid(2);
        QByteArray hex = text.toLatin1();
        QByteArray key = text.size() == 64 ? QByteArray::fromHex(hex) : QByteArray();
        ed3k::wipe(hex);
        const auto addr = c.importKey(key, &err);
        ed3k::wipe(key);
        reply(addr ? IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("address"), *addr}}) : failure(seq, err));
        break;
    }
    case IpcMsgType::ExportEd3kCreditKey: {
        QByteArray key = c.exportKey();
        if (key.isEmpty()) {
            reply(failure(seq, QStringLiteral("no credit key yet")));
            break;
        }
        QByteArray hex = key.toHex();
        ed3k::wipe(key);
        reply(IpcMessage::makeResult(seq, true,
                                     QCborMap{{QStringLiteral("key"), QString::fromLatin1(hex)},
                                              {QStringLiteral("address"), c.status().address}}));
        ed3k::wipe(hex);
        break;
    }
    case IpcMsgType::BurnEd3kStake: {
        const qint64 micro = msg.fieldInt(0);
        const auto to = ed3k::Ed3kCredit::parseAddress(msg.fieldString(1));
        if (micro <= 0 || !to) {
            reply(failure(seq, QStringLiteral("an amount and an address (0x + 40 hex) are needed")));
            break;
        }
        reply(stakeResult(seq, c.burnForStake(std::uint64_t(micro), *to)));
        break;
    }
    case IpcMsgType::ClaimEd3kStake:
        reply(stakeResult(seq, c.claimStake(std::uint64_t(msg.fieldInt(0)))));
        break;
    case IpcMsgType::GetEd3kStakeClaims:
        reply(IpcMessage::makeResult(seq, true, stakeToCbor()));
        break;
    case IpcMsgType::RefreshEd3kStakeClaims:
        c.refreshClaims();
        reply(IpcMessage::makeResult(seq, true));
        break;
    case IpcMsgType::ReadEd3kStakeClaim: {
        const qint64 id = msg.fieldInt(0);
        reply(id > 0 ? stakeResult(seq, c.readClaim(std::uint64_t(id))) : failure(seq, QStringLiteral("a claim id is needed")));
        break;
    }
    case IpcMsgType::GetEd3kCreditFiles:
        reply(IpcMessage::makeResult(seq, true, creditFiles(msg, c)));
        break;
    case IpcMsgType::SetEd3kCreditFiles:
        reply(setCreditFiles(msg, c));
        break;
    case IpcMsgType::WatchEd3kCredits:
        c.watchBeat();
        reply(IpcMessage::makeResult(seq, true));
        break;
    default:
        reply(IpcMessage::makeError(seq, 400, QStringLiteral("Unknown ed3k request")));
        break;
    }
}
#endif

} // namespace

void setCredit(ed3k::Ed3kCredit* credit)
{
    s_credit = credit;
}

void setChain(ed3k::Ed3kChain* chain)
{
    s_chain = chain;
}

QCborMap chainStatusToCbor()
{
#ifdef EMULE_HAVE_ED3K
    if (!s_chain)
        return {};
    return QCborMap{{QStringLiteral("configured"), s_chain->isConfigured()},
                    {QStringLiteral("singleRemote"), s_chain->isSingleRemote()},
                    {QStringLiteral("refused"), s_chain->lastRefusal()},
                    {QStringLiteral("unknown"), s_chain->lastUnknown()}};
#else
    return {};
#endif
}

bool isCreditRequest(IpcMsgType type)
{
    const int t = static_cast<int>(type);
    return (t >= 1020 && t <= 1027) || type == IpcMsgType::GetEd3kCreditFiles || type == IpcMsgType::SetEd3kCreditFiles
           || type == IpcMsgType::WatchEd3kCredits;
}

bool carriesKey(IpcMsgType type)
{
    return type == IpcMsgType::ImportEd3kCreditKey || type == IpcMsgType::ExportEd3kCreditKey
           || type == IpcMsgType::NewEd3kCreditKey;
}

bool handleRequest(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    if (!isCreditRequest(msg.type()))
        return false;
    // ed3k off: nothing under config/ed3k is written
    if (Ed3kBridge::refuseWhileOff(msg, {IpcMsgType::ExportEd3kCreditKey, IpcMsgType::GetEd3kStakeClaims, IpcMsgType::ReadEd3kStakeClaim, IpcMsgType::GetEd3kCreditFiles,
                                         IpcMsgType::WatchEd3kCredits},
                                      reply))
        return true;
#ifdef EMULE_HAVE_ED3K
    if (s_credit) {
        answer(msg, *s_credit, reply);
        return true;
    }
#endif
    reply(failure(msg.seqId(), QStringLiteral("ed3k is not built in")));
    return true;
}

QCborArray peersToCbor()
{
    QCborArray out;
#ifdef EMULE_HAVE_ED3K
    if (s_credit)
        for (const auto& p : s_credit->peers())
            out.append(QCborMap{{QStringLiteral("node"), hexOf(p.node.bytes)},
                                {QStringLiteral("address"), ed3k::Ed3kCredit::addressText(p.address)},
                                {QStringLiteral("queued"), p.queued},
                                {QStringLiteral("proved"), p.proved}});
#endif
    return out;
}

QCborMap countersToCbor()
{
#ifdef EMULE_HAVE_ED3K
    if (!s_credit)
        return {};
    const auto st = s_credit->status();
    const auto i64 = [](std::uint64_t v) { return qint64(std::min<std::uint64_t>(v, INT64_MAX)); };
    return QCborMap{
        {QStringLiteral("configured"), st.configured},
        {QStringLiteral("problem"), st.problem},
        {QStringLiteral("balance"), st.balance ? i64(*st.balance) : qint64(-1)},
        {QStringLiteral("pending"), i64(st.pendingMicro)},
        {QStringLiteral("spent"), i64(st.pendingSpent)},
        {QStringLiteral("pendingReceipts"), i64(st.pendingReceipts)},
        {QStringLiteral("coin"), st.coin ? (*st.coin ? 2 : 1) : 0},
        {QStringLiteral("nextSettle"), i64(st.nextSettle)},
        {QStringLiteral("settling"), st.settling},
        {QStringLiteral("viaRelay"), st.viaRelay},
        {QStringLiteral("earnRate"), i64(st.earnRate)},
        {QStringLiteral("cappedPeers"), qint64(st.cappedPeers)},
        {QStringLiteral("weekEnd"), i64(st.weekEnd)},
        {QStringLiteral("overdrawn"), st.overdrawn},
        {QStringLiteral("ledgerDown"), st.ledgerDown},
    };
#else
    return {};
#endif
}

QCborMap statusToCbor()
{
#ifdef EMULE_HAVE_ED3K
    if (!s_credit)
        return {};
    const auto st = s_credit->status();
    QCborArray wrong;
    for (const std::uint32_t e : st.wrongChain)
        wrong.append(qint64(e));
    // QCborArray claims;
    // for (const auto& cl : st.claims) claims.append(QCborMap{{id}, {to}, {amount}, {readyAt}});
    const QCborArray claims = claimsToCbor(st.claims);   // + state
    const auto i64 = [](std::uint64_t v) { return qint64(std::min<std::uint64_t>(v, INT64_MAX)); };
    return QCborMap{
        {QStringLiteral("configured"), st.configured},
        {QStringLiteral("endpoints"), st.endpoints},
        {QStringLiteral("address"), st.address},
        // batch 14, §9.1: the anonymous credit address (used only under the anonymous key)
        {QStringLiteral("anonAddress"), st.anonAddress},
        {QStringLiteral("anonSet"), st.anonSet},
        {QStringLiteral("problem"), st.problem},
        {QStringLiteral("balance"), st.balance ? i64(*st.balance) : qint64(-1)},
        {QStringLiteral("mature"), st.mature},
        {QStringLiteral("overdrawn"), st.overdrawn},
        {QStringLiteral("ledgerDown"), st.ledgerDown},
        {QStringLiteral("autoActive"), st.autoActive},
        {QStringLiteral("lastTxWhat"), qint64(st.lastTxWhat)},
        {QStringLiteral("lastTxState"), qint64(st.lastTxState)},
        {QStringLiteral("lastTxRevert"), qint64(st.lastTxRevert)},
        {QStringLiteral("lastTx"), st.lastTx},
        {QStringLiteral("receiptsSigned"), i64(st.receiptsSigned)},
        {QStringLiteral("kibSigned"), i64(st.kibSigned)},
        {QStringLiteral("receiptsTaken"), i64(st.receiptsTaken)},
        {QStringLiteral("kibTaken"), i64(st.kibTaken)},
        {QStringLiteral("pendingReceipts"), i64(st.pendingReceipts)},
        {QStringLiteral("pending"), i64(st.pendingMicro)},
        {QStringLiteral("coin"), st.coin ? (*st.coin ? 2 : 1) : 0},
        {QStringLiteral("spent"), i64(st.pendingSpent)},
        {QStringLiteral("nextSettle"), i64(st.nextSettle)},
        {QStringLiteral("settling"), st.settling},
        {QStringLiteral("viaRelay"), st.viaRelay},
        {QStringLiteral("earnRate"), i64(st.earnRate)},
        {QStringLiteral("cappedPeers"), qint64(st.cappedPeers)},
        {QStringLiteral("weekEnd"), i64(st.weekEnd)},
        {QStringLiteral("slotHints"), i64(st.slotHints)},
        {QStringLiteral("lateBids"), i64(st.lateBids)},
        {QStringLiteral("wrongChain"), wrong},
        {QStringLiteral("stakeRate"), st.stakeRate ? hexOf(*st.stakeRate) : QString()},
        {QStringLiteral("stakeDelay"), i64(st.stakeDelay)},
        {QStringLiteral("claims"), claims},
    };
#else
    return {};
#endif
}

QCborMap stakeToCbor()
{
#ifdef EMULE_HAVE_ED3K
    if (!s_credit)
        return {};
    const auto st = s_credit->status();
    return QCborMap{{QStringLiteral("claims"), claimsToCbor(st.claims)},
                    {QStringLiteral("rate"), st.stakeRate ? hexOf(*st.stakeRate) : QString()},
                    {QStringLiteral("delay"), qint64(std::min<std::uint64_t>(st.stakeDelay, INT64_MAX))},
                    {QStringLiteral("address"), st.address},
                    {QStringLiteral("anonAddress"), st.anonAddress},   // never a burn's `to` (§9.1)
                    {QStringLiteral("configured"), st.configured}};
#else
    return {};
#endif
}

void connectPushes(ed3k::Ed3kCredit& credit, std::function<void(const IpcMessage&)> broadcast)
{
#ifdef EMULE_HAVE_ED3K
    using C = ed3k::Ed3kCredit;
    // the counters alone (at most 1/s): the HighSpeed Credits counter
    QObject::connect(&credit, &C::countersChanged, &credit, [broadcast] {
        IpcMessage m(IpcMsgType::PushEd3kCredits, 0);
        m.append(countersToCbor());
        broadcast(m);
    });
    QObject::connect(&credit, &C::stakeChanged, &credit, [broadcast] {
        IpcMessage m(IpcMsgType::PushEd3kStakeClaims, 0);
        m.append(stakeToCbor());
        broadcast(m);
    });
    QObject::connect(&credit, &C::stakeTx, &credit, [broadcast](int what, int state, int revert, const QString& tx) {
        IpcMessage m(IpcMsgType::PushEd3kStakeTx, 0);
        m.append(QCborMap{{QStringLiteral("what"), what},
                          {QStringLiteral("state"), state},
                          {QStringLiteral("revert"), revert},
                          {QStringLiteral("tx"), tx}});
        broadcast(m);
    });
    QObject::connect(&credit, &C::stakeLookup, &credit,
                     [broadcast](quint64 id, bool found, bool failed, const QString& to, const QString& amount, quint64 readyAt, bool kept,
                                 bool paid) {
                         IpcMessage m(IpcMsgType::PushEd3kStakeLookup, 0);
                         m.append(lookupToCbor(id, found, failed, to, amount, readyAt, kept, paid));
                         broadcast(m);
                     });
#else
    (void)credit;
    (void)broadcast;
#endif
}

} // namespace eMule::Ed3kCreditBridge
