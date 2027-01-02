/// @file Ed3kHosterBridge.cpp
/// @brief Hoster links over IPC — implementation.

#include "Ed3kHosterBridge.h"

#include "ArchiveContentsBridge.h"

#include "Ed3kBridge.h"
#include "Ed3kOffGate.h"
#include "Ed3kUploadsBridge.h"
#include "PushCoalescer.h"
#include "app/AppContext.h"
#include "prefs/Preferences.h"
#include "stats/NetworkCounters.h"
#include "stats/Statistics.h"
#include "utils/LocalCaptchaOcr.h"
#include "utils/Log.h"
#include "utils/OtherFunctions.h"
#include "utils/PathUtils.h"
#include "webserver/WebServer.h"

#include <QCborArray>
#include <QCborMap>
#include <QCoreApplication>
#include <QDateTime>
#include <QJsonObject>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QElapsedTimer>
#include <QPointer>
#include <QSet>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>

#include <algorithm>
#include <limits>
#include <optional>

#ifdef EMULE_HAVE_ED3K
#include "Ed3kHosterCatalog.h"
#include "Ed3kHosterJoin.h"
#include "Ed3kLinkGrabber.h"
#include "Ed3kProxy.h"
#include "Ed3kResolver.h"
#ifdef EMULE_HAVE_HOSTER_JD
#include "Ed3kJavaRuntime.h"
#endif
#endif

namespace eMule::Ed3kHosterBridge {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

#ifdef EMULE_HAVE_ED3K
ed3k::Ed3kHosterJoin* s_join = nullptr;
ed3k::Ed3kResolver* s_resolver = nullptr;
ed3k::Ed3kJavaRuntime* s_java = nullptr;
ed3k::Ed3kLinkGrabber* s_grabber = nullptr;
ed3k::Ed3kHosterCatalog* s_catalog = nullptr;
/// favicons asked for at once (GetHosterFavicons)
constexpr qsizetype kMaxIconAsk = 256;
/// openContainerAndAdd() tokens: their results stay in the daemon, no GUI asks
QHash<quint64, std::function<void(int, const QString&)>> s_quietContainers;
/// OpenHosterContainer tokens with grab set (dropped onto the Link Grabber): links go there
QSet<quint64> s_grabContainers;
/// item pushes come per block: one per item and window
constexpr int kItemWindowMs = 500;

QCborMap itemToCbor(const ed3k::Ed3kHosterJoin::Item& it)
{
    // as Ed3kHosterJoin::extract() groups them
    const QString file = it.state == ed3k::Ed3kHosterJoin::State::Complete ? QFileInfo(it.file).fileName() : it.name;
    return QCborMap{{QStringLiteral("id"), qint64(it.id)},
                    {QStringLiteral("archiveSet"), ed3k::Ed3kHosterUnpack::setKey(file)},
                    {QStringLiteral("archivePart"), ed3k::Ed3kHosterUnpack::isSplitVolume(file)},
                    {QStringLiteral("url"), it.url},
                    {QStringLiteral("host"), it.host},
                    {QStringLiteral("name"), it.name},
                    {QStringLiteral("size"), qint64(it.size)},
                    {QStringLiteral("done"), qint64(it.done)},
                    {QStringLiteral("speed"), qint64(it.speed)},
                    {QStringLiteral("state"), int(it.state)},
                    {QStringLiteral("reason"), int(it.reason)},
                    {QStringLiteral("reasonArg"), it.reasonArg},
                    {QStringLiteral("waitUntil"), it.waitUntil},
                    {QStringLiteral("verified"), it.verified},
                    {QStringLiteral("muxed"), it.muxed},
                    {QStringLiteral("viaProxy"), it.viaProxy},
                    {QStringLiteral("unverified"), it.unverified},
                    {QStringLiteral("hadProxy"), it.viaProxy || it.unverified},
                    {QStringLiteral("file"), it.file},
                    {QStringLiteral("root"), it.rootHex},
                    {QStringLiteral("added"), it.added},
                    {QStringLiteral("mirrorNo"), it.mirrorNo},
                    {QStringLiteral("mirrors"), qint64(it.mirrors.size())},
                    {QStringLiteral("packageId"), qint64(it.packageId)},
                    {QStringLiteral("package"), it.package},
                    {QStringLiteral("priority"), it.priority},
                    {QStringLiteral("category"), it.category},
                    {QStringLiteral("packagePriority"), it.packagePriority},
                    {QStringLiteral("find"), it.find},
                    {QStringLiteral("packageFind"), it.packageFind},
                    {QStringLiteral("movePermille"), it.movePermille},
                    {QStringLiteral("missing"), it.missing}};
}

/// A link's media qualities: [{name, height}] (the urls stay in the core)
QCborArray variantsToCbor(const QList<ed3k::ResolverVariant>& variants)
{
    QCborArray out;
    for (const auto& v : variants)
        out.append(QCborMap{{QStringLiteral("name"), v.name}, {QStringLiteral("height"), v.height}});
    return out;
}

QCborArray linksToCbor(const QList<ed3k::ResolverLink>& links)
{
    QCborArray list;
    for (const auto& l : links) {
        QCborMap m{{QStringLiteral("url"), l.url},
                   {QStringLiteral("name"), l.name},
                   {QStringLiteral("host"), l.host},
                   {QStringLiteral("size"), qint64(l.size)}};
        if (!l.package.isEmpty())
            m.insert(QStringLiteral("package"), l.package);
        if (!l.passwords.isEmpty())
            m.insert(QStringLiteral("passwords"), QCborArray::fromStringList(l.passwords));
        if (!l.variants.isEmpty()) {
            m.insert(QStringLiteral("variants"), variantsToCbor(l.variants));
            m.insert(QStringLiteral("variant"), l.variant);
        }
        list.append(m);
    }
    return list;
}

QCborMap grabberPackageToCbor(const ed3k::Ed3kLinkGrabber::Package& p)
{
    return QCborMap{{QStringLiteral("id"), qint64(p.id)},
                    {QStringLiteral("name"), p.name},
                    {QStringLiteral("passwords"), QCborArray::fromStringList(p.passwords)},
                    {QStringLiteral("source"), p.source},
                    {QStringLiteral("destDir"), p.destDir},
                    {QStringLiteral("added"), p.added},
                    {QStringLiteral("priority"), p.priority},
                    {QStringLiteral("find"), p.find}};
}

QCborMap grabberLinkToCbor(const ed3k::Ed3kLinkGrabber::Link& k)
{
    QCborMap m{{QStringLiteral("id"), qint64(k.id)},
                    {QStringLiteral("packageId"), qint64(k.packageId)},
                    {QStringLiteral("url"), k.url},
                    {QStringLiteral("name"), k.name},
                    {QStringLiteral("host"), k.host},
                    {QStringLiteral("size"), qint64(k.size)},
                    {QStringLiteral("status"), int(k.status)},
                    {QStringLiteral("enabled"), k.enabled},
                    {QStringLiteral("dupe"), k.dupe},
                    {QStringLiteral("priority"), k.priority},
                    {QStringLiteral("find"), k.find}};
    if (!k.variants.isEmpty()) {
        m.insert(QStringLiteral("variants"), variantsToCbor(k.variants));
        m.insert(QStringLiteral("variant"), k.variant);
    }
    return m;
}

QCborArray accountHostsToCbor(const QList<ed3k::AccountHost>& hosts)
{
    QCborArray out;
    for (const ed3k::AccountHost& h : hosts) {
        QCborMap m{{QStringLiteral("host"), h.host}};
        if (!h.name.isEmpty())
            m.insert(QStringLiteral("name"), h.name);
        if (h.multi)
            m.insert(QStringLiteral("multi"), true);
        if (h.solver)
            m.insert(QStringLiteral("solver"), true);
        out.append(m);
    }
    return out;
}

QList<quint32> idsOf(const QCborValue& v)
{
    QList<quint32> out;
    for (const QCborValue& x : v.toArray())
        if (const qint64 id = x.toInteger(); id > 0)
            out << quint32(id);
    return out;
}

/// Whole list (GetLinkGrabber, a push with all).
QCborMap grabberToCbor(const ed3k::Ed3kLinkGrabber& g)
{
    QCborArray pkgs;
    for (const auto& p : g.packages())
        pkgs.append(grabberPackageToCbor(p));
    QCborArray links;
    for (const auto& k : g.links())
        links.append(grabberLinkToCbor(k));
    return QCborMap{{QStringLiteral("packages"), pkgs},
                    {QStringLiteral("links"), links},
                    {QStringLiteral("crawling"), g.crawling()},
                    {QStringLiteral("deep"), g.canDeepCrawl()}};
}

/// Add Links "Download to" (@p grabber: the Link Grabber's): @p remember: the dialog's @p dir,
/// kept for adds without one; else @p dir, empty: the kept one
QString addDir(const QString& dir, bool remember, bool grabber)
{
    const QString d = dir.trimmed();
    Ed3kHosterPrefs h = thePrefs.ed3kHoster();
    QString& kept = grabber ? h.grabberAddDir : h.addDir;
    if (!remember)
        return d.isEmpty() ? kept : d;
    if (kept != d) {
        kept = d;
        thePrefs.setEd3kHoster(h);
        thePrefs.saveInBackground();
    }
    return d;
}

QCborValue grabberRequest(const IpcMessage& msg, QString* error)
{
    auto& g = *s_grabber;
    switch (msg.type()) {
    case IpcMsgType::GetLinkGrabber:
        return grabberToCbor(g);
    case IpcMsgType::GrabLinks: {
        if (!thePrefs.hosterDownloadsOn() || !s_resolver) {
            *error = QStringLiteral("hoster downloads are off");
            return {};
        }
        const bool ask = msg.field(5).toBool();
        if (!ask && !g.isEnabled()) {
            *error = QStringLiteral("the Link Grabber is off");
            return {};
        }
        QStringList pw;
        for (const QCborValue& v : msg.field(4).toArray())
            pw << v.toString();
        const quint64 token = g.grab(msg.fieldString(0), msg.fieldString(1), msg.field(2).toBool(), msg.fieldString(3),
                                     pw, ask ? ed3k::Ed3kLinkGrabber::Mode::Ask : ed3k::Ed3kLinkGrabber::Mode::List,
                                     msg.field(6).toBool(), msg.field(7).toBool(),
                                     addDir(msg.fieldString(8), msg.field(9).toBool(), true), error);
        if (token == 0) {
            if (error->isEmpty())
                *error = QStringLiteral("no new links");
            return {};
        }
        return QCborMap{{QStringLiteral("token"), qint64(token)}};
    }
    case IpcMsgType::EditGrabberPackages: {
        if (const QString dir = msg.fieldString(3); !dir.isEmpty()) {
            if (!QDir::isAbsolutePath(dir.trimmed()))
                *error = QStringLiteral("the download folder needs its full path");
            else if (!g.setDestDir(idsOf(msg.field(0)), idsOf(msg.field(4)), dir))
                *error = QStringLiteral("no such package");
            return QCborValue{};
        }
        std::optional<QStringList> pw;
        if (msg.field(2).isArray()) {
            pw = QStringList{};
            for (const QCborValue& v : msg.field(2).toArray())
                *pw << v.toString();
        }
        if (!g.editPackages(idsOf(msg.field(0)), msg.fieldString(1), pw)) {
            *error = QStringLiteral("no such package");
            return {};
        }
        return QCborValue{};
    }
    case IpcMsgType::SetGrabberLinksEnabled:
        g.setLinksEnabled(idsOf(msg.field(0)), msg.field(1).toBool());
        return QCborValue{};
    case IpcMsgType::SetGrabberPriority:
        g.setPriority(idsOf(msg.field(0)), idsOf(msg.field(1)), int(std::clamp<qint64>(msg.field(2).toInteger(), -3, 3)));
        return QCborValue{};
    case IpcMsgType::SetGrabberFind:
        g.setFind(idsOf(msg.field(0)), idsOf(msg.field(1)), int(std::clamp<qint64>(msg.field(2).toInteger(), -1, 1)));
        return QCborValue{};
    case IpcMsgType::SetGrabberLinkVariant:
        return QCborMap{{QStringLiteral("changed"), g.setVariant(idsOf(msg.field(0)), msg.fieldString(1))}};
    case IpcMsgType::MoveGrabberLinks: {
        if (const QList<quint32> split = idsOf(msg.field(3)); !split.isEmpty()) {
            g.splitByHost(split);
            return QCborValue{};
        }
        const quint32 id = g.moveLinks(idsOf(msg.field(0)), quint32(msg.field(1).toInteger()), msg.fieldString(2));
        if (id == 0) {
            *error = QStringLiteral("no package");
            return {};
        }
        return QCborMap{{QStringLiteral("packageId"), qint64(id)}};
    }
    case IpcMsgType::RemoveGrabberLinks:
        if (const QString mode = msg.fieldString(2); !mode.isEmpty()) {
            if (!g.cleanup(mode)) {
                *error = QStringLiteral("unknown cleanup");
                return {};
            }
        } else {
            g.remove(idsOf(msg.field(0)), idsOf(msg.field(1)));
        }
        return QCborValue{};
    case IpcMsgType::RecheckGrabberLinks:
        g.recheck(idsOf(msg.field(0)), idsOf(msg.field(1)));
        return QCborValue{};
    case IpcMsgType::ConfirmGrabberLinks: {
        QCborArray ids;
        int kept = 0;
        for (const quint32 id : g.confirm(idsOf(msg.field(0)), idsOf(msg.field(1)), msg.field(2).toBool(), &kept))
            ids.append(qint64(id));
        return QCborMap{{QStringLiteral("ids"), ids}, {QStringLiteral("kept"), kept}};
    }
    case IpcMsgType::AbortGrabberCrawls:
        g.abortCrawls();
        return QCborValue{};
    default:
        *error = QStringLiteral("unknown request");
        return {};
    }
}

/// GetHosterStats: the counters from Statistics, the live part from the items.
QCborMap hosterStatsToCbor(const ed3k::Ed3kHosterJoin& join)
{
    using S = ed3k::Ed3kHosterJoin::State;
    const Statistics* stats = theApp.statistics;
    QCborMap out;
    out.insert(QStringLiteral("session"), countersToCbor(stats ? stats->hosterSession() : HosterCounters{}));
    out.insert(QStringLiteral("cumulative"), countersToCbor(stats ? stats->cumulativeHoster() : thePrefs.cumHoster()));

    qint64 rate = 0, downloading = 0, queued = 0, waiting = 0, puzzle = 0, paused = 0, needsUser = 0,
           complete = 0, failed = 0, total = 0, done = 0;
    const QList<ed3k::Ed3kHosterJoin::Item> items = join.items();
    for (const auto& it : items) {
        switch (it.state) {
        case S::Downloading: ++downloading; break;
        case S::Matching:
        case S::Looking:
        case S::Checking:
        case S::Queued: ++queued; break;
        case S::Waiting: ++waiting; break;
        case S::Puzzle: ++puzzle; break;
        case S::Paused: ++paused; break;
        case S::NeedsUser:
        case S::NoResolver: ++needsUser; break;
        case S::Complete: ++complete; break;
        case S::Gone:
        case S::Failed: ++failed; break;
        }
        rate += qint64(it.speed);
        // what is still to come: a complete item is done, a failed one won't be
        if (it.state != S::Complete && it.state != S::Gone && it.state != S::Failed) {
            total += qint64(it.size);
            done += qint64(std::min(it.done, it.size));
        }
    }
    const QCborMap counts{{QStringLiteral("count"), qint64(items.size())},
                          {QStringLiteral("downloading"), downloading},
                          {QStringLiteral("queued"), queued},
                          {QStringLiteral("waiting"), waiting},
                          {QStringLiteral("puzzle"), puzzle},
                          {QStringLiteral("paused"), paused},
                          {QStringLiteral("needsUser"), needsUser},
                          {QStringLiteral("complete"), complete},
                          {QStringLiteral("failed"), failed},
                          {QStringLiteral("totalBytes"), total},
                          {QStringLiteral("doneBytes"), done},
                          {QStringLiteral("leftBytes"), std::max<qint64>(0, total - done)}};
    out.insert(QStringLiteral("current"), QCborMap{{QStringLiteral("downRate"), rate}, {QStringLiteral("items"), counts}});
    return out;
}

/// What sites.json keeps of a login's check (no session, no hoster list): only what is known
QJsonObject storedCheck(bool valid, bool premium, qint64 expires, qint64 trafficLeft, qint64 trafficMax, double balance,
                        const QString& currency, int hosts, bool unlimited = false, const QString& unusable = {})
{
    QJsonObject o{{QStringLiteral("valid"), valid}};
    if (unlimited)
        o.insert(QStringLiteral("unlimited"), true);
    if (!unusable.isEmpty())
        o.insert(QStringLiteral("unusable"), unusable);
    if (premium)
        o.insert(QStringLiteral("premium"), true);
    if (expires > 0)
        o.insert(QStringLiteral("expires"), double(expires));
    if (trafficLeft >= 0)
        o.insert(QStringLiteral("trafficLeft"), double(trafficLeft));
    if (trafficMax > 0)
        o.insert(QStringLiteral("trafficMax"), double(trafficMax));
    if (balance >= 0)
        o.insert(QStringLiteral("balance"), balance);
    if (!currency.isEmpty())
        o.insert(QStringLiteral("currency"), currency);
    if (hosts >= 0)
        o.insert(QStringLiteral("hosts"), hosts);
    return o;
}

#ifdef EMULE_HAVE_ED3K
/// {account: 0 none / 1 login / 2 premium, via: multi-hoster domain, proxy: ed3k proxies found} of @p url
QCborMap accountCbor(const ed3k::Ed3kHosterJoin& join, const QString& url)
{
    const auto u = join.accountUse(url);
    QCborMap m{{QStringLiteral("account"), u.tier}};
    if (!u.via.isEmpty())
        m.insert(QStringLiteral("via"), u.via);
    if (u.proxy)
        m.insert(QStringLiteral("proxy"), true);
    return m;
}
#endif

QCborMap resultToCbor(const ed3k::ResolverEvent& r)
{
    const bool ok = r.kind == ed3k::ResolverEvent::Kind::Account;
    QCborMap out{{QStringLiteral("valid"), ok && r.valid},
                 {QStringLiteral("premium"), r.premium},
                 {QStringLiteral("expires"), r.expires},
                 {QStringLiteral("trafficLeft"), r.trafficLeft},
                 {QStringLiteral("trafficMax"), r.trafficMax},
                 {QStringLiteral("unlimited"), r.unlimited},
                 {QStringLiteral("unusable"), r.unusable},
                 {QStringLiteral("balance"), r.balance},   // a solver service: its credit; -1 none
                 {QStringLiteral("currency"), r.currency},
                 {QStringLiteral("error"), ok ? QString() : (r.code.isEmpty() ? QStringLiteral("failed") : r.code)}};
    // a multi-hoster: the hosters it downloads with their quotas (never its session state)
    if (ok && r.multi) {
        QCborArray hosts;
        for (const ed3k::DebridHost& h : r.hosts)
            hosts.append(QCborMap{{QStringLiteral("domain"), h.domain},
                                  {QStringLiteral("status"), h.status},
                                  {QStringLiteral("linksLeft"), h.linksLeft},
                                  {QStringLiteral("linksMax"), h.linksMax},
                                  {QStringLiteral("trafficLeft"), h.trafficLeft},
                                  {QStringLiteral("trafficMax"), h.trafficMax},
                                  {QStringLiteral("factor"), h.factor},
                                  {QStringLiteral("unavailableS"), h.unavailableS}});
        out.insert(QStringLiteral("multi"), true);
        out.insert(QStringLiteral("hosts"), hosts);
    }
    // a browser login waits: the user opens this URL; the result follows
    if (r.kind == ed3k::ResolverEvent::Kind::Login) {
        out.insert(QStringLiteral("error"), QStringLiteral("login"));
        out.insert(QStringLiteral("login"), r.text);
        out.insert(QStringLiteral("timeout"), r.timeoutS);
    }
    // the login's captcha is being solved: the result follows
    if (r.kind == ed3k::ResolverEvent::Kind::Status)
        out.insert(QStringLiteral("error"), r.text);
    // a confirmation code waits (2FA, a "new sign in" mail): AnswerHosterAccountCode
    if (r.kind == ed3k::ResolverEvent::Kind::Code) {
        out.insert(QStringLiteral("error"), QStringLiteral("code"));
        out.insert(QStringLiteral("codeText"), r.text);
        out.insert(QStringLiteral("codeTitle"), r.name);
        out.insert(QStringLiteral("timeout"), r.timeoutS);
        // the same login asks again: the last code was not taken (expired, an older mail's)
        if (r.count > 1)
            out.insert(QStringLiteral("codeAgain"), true);
    }
    return out;
}
#endif

IpcMessage failure(int seqId, const QString& error)
{
    return IpcMessage::makeResult(seqId, false, QCborMap{{QStringLiteral("error"), error}});
}

#ifdef EMULE_HAVE_ED3K
/// SolveCaptcha (1271): resolver task -> its asker, answered on the task's last event
struct CaptchaAsk {
    int seq = 0;
    std::function<void(const IpcMessage&)> reply;
};
QHash<ed3k::Ed3kResolver::TaskId, CaptchaAsk> s_captchaAsks;
QMetaObject::Connection s_captchaConn;
/// solver jobs at once; each costs money
constexpr qsizetype kMaxCaptchaAsks = 8;
constexpr qsizetype kMaxCaptchaBytes = 1024 * 1024;

void onCaptchaEvent(ed3k::Ed3kResolver::TaskId task, const ed3k::ResolverEvent& ev)
{
    if (!ev.isFinal())
        return;
    const auto it = s_captchaAsks.constFind(task);
    if (it == s_captchaAsks.cend())
        return;
    const CaptchaAsk ask = *it;
    s_captchaAsks.erase(it);
    if (ev.kind == ed3k::ResolverEvent::Kind::Solved)
        ask.reply(IpcMessage::makeResult(ask.seq, true,
                                         QCborMap{{QStringLiteral("text"), ev.text}, {QStringLiteral("solver"), ev.host}}));
    else
        ask.reply(failure(ask.seq, ev.code.isEmpty() ? QStringLiteral("failed") : ev.code));
}

/// Tracks the resolver's events for SolveCaptcha; pending asks of an old one fail.
void watchCaptchaResolver(ed3k::Ed3kResolver* resolver)
{
    QObject::disconnect(s_captchaConn);
    for (const CaptchaAsk& ask : std::as_const(s_captchaAsks))
        ask.reply(failure(ask.seq, QStringLiteral("unavailable")));
    s_captchaAsks.clear();
    if (resolver)
        s_captchaConn = QObject::connect(resolver, &ed3k::Ed3kResolver::taskEvent, resolver, &onCaptchaEvent);
}

/// One image to the solver accounts; the answer comes later through @p reply.
void solveCaptchaPaid(int seq, const QByteArray& image, const QString& type, const QString& solver,
                      const std::function<void(const IpcMessage&)>& reply)
{
    if (!thePrefs.hosterDownloadsOn() || !thePrefs.ed3kHoster().solversEnabled) {
        reply(failure(seq, QStringLiteral("off")));
        return;
    }
    if (!s_resolver || !s_resolver->available()) {
        reply(failure(seq, QStringLiteral("unavailable")));
        return;
    }
    if (s_captchaAsks.size() >= kMaxCaptchaAsks) {
        reply(failure(seq, QStringLiteral("busy")));
        return;
    }
    const ed3k::Ed3kResolver::TaskId task = s_resolver->solveTest(solver, type, image);
    if (!task) {
        reply(failure(seq, QStringLiteral("unavailable")));
        return;
    }
    // events are queued: none came before this
    s_captchaAsks.insert(task, CaptchaAsk{seq, reply});
}

/// local OCR jobs at once (a worker thread each)
qsizetype s_localCaptchaAsks = 0;

/// SolveCaptcha: local OCR first when built in and switched on (free), then the solver
/// accounts; solver "local" asks the local OCR only (switch or not).
void solveCaptcha(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    const int seq = msg.seqId();
    const QByteArray image = msg.field(0).toByteArray();
    QString type = msg.fieldString(1).trimmed().toUpper();
    if (type.isEmpty())
        type = QStringLiteral("IMAGE");
    const QString solver = msg.fieldString(2).trimmed().toLower();
    const qint64 length = msg.field(3).toInteger(0);   // letters wanted (local OCR), 0 = any
    const bool typeOk = std::ranges::all_of(type, [](QChar c) { return (c >= u'A' && c <= u'Z') || (c >= u'0' && c <= u'9') || c == u'_'; });
    // IMAGE without bytes would solve JD's own test picture: no use here
    if ((type == u"IMAGE" && image.isEmpty()) || image.size() > kMaxCaptchaBytes || !typeOk || type.size() > 32
        || (solver == u"local" && type != u"IMAGE") || length < 0 || length > 16) {
        reply(failure(seq, QStringLiteral("bad")));
        return;
    }
#ifdef EMULE_HAVE_LOCAL_OCR
    if (solver == u"local" || (solver.isEmpty() && type == u"IMAGE" && thePrefs.ed3kHoster().localOcr)) {
        if (s_localCaptchaAsks >= kMaxCaptchaAsks) {
            reply(failure(seq, QStringLiteral("busy")));
            return;
        }
        ++s_localCaptchaAsks;
        // the model loads on the first solve: off the main thread
        QThreadPool::globalInstance()->start([seq, image, type, solver, length, reply] {
            QString error;
            const QString text = LocalCaptchaOcr::solve(image, &error, int(length));
            QMetaObject::invokeMethod(QCoreApplication::instance(), [seq, image, type, solver, reply, text, error] {
                --s_localCaptchaAsks;
                if (!text.isEmpty())
                    reply(IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("text"), text},
                                                                     {QStringLiteral("solver"), QStringLiteral("local")}}));
                else if (solver == u"local")
                    reply(failure(seq, error == u"no model" || error == u"model" ? QStringLiteral("unavailable") : error));
                else
                    solveCaptchaPaid(seq, image, type, solver, reply);
            });
        });
        return;
    }
#endif
    if (solver == u"local") {
        reply(failure(seq, QStringLiteral("unavailable")));
        return;
    }
    solveCaptchaPaid(seq, image, type, solver, reply);
}
#endif

#ifdef EMULE_HAVE_ED3K
/// A container's links, one package per name with its passwords; with the Link Grabber
/// taking all, into it instead. How many links went in.
int addContainerLinks(const QList<ed3k::ResolverLink>& links, const QString& fileName)
{
    const QString fallback = QFileInfo(fileName).completeBaseName();
    if (s_grabber && s_grabber->takesAll())
        return s_grabber->add(links, fileName, fallback);
    QStringList packages;
    for (const auto& l : links)
        if (!packages.contains(l.package))
            packages << l.package;
    int added = 0;
    for (const QString& pkg : std::as_const(packages)) {
        QList<QStringList> files;
        QStringList passwords;
        for (const auto& l : links) {
            if (l.package != pkg)
                continue;
            files.append(QStringList{l.url});
            for (const QString& pw : l.passwords)
                if (!pw.isEmpty() && !passwords.contains(pw))
                    passwords << pw;
        }
        added += int(s_join->addMirrored(files, pkg.isEmpty() ? fallback : pkg, 0, passwords, {}, false,
                                         thePrefs.ed3kHoster().addDir).size());
    }
    return added;
}
#endif

#ifdef EMULE_HAVE_ED3K
/// Links fetched for ed3k nodes (Ed3kProxy::served): read-only items, ids from kServedBase
/// on (join ids and package ids are 32 bit)
constexpr qint64 kServedBase = qint64(1) << 40;
constexpr int kServedPollMs = 1000;
QPointer<ed3k::Ed3kProxy> s_proxy;
QPointer<QTimer> s_servedTimer;
QHash<qint64, QCborMap> s_served;                 ///< last pushed, by item id
QHash<qint64, std::pair<qint64, qint64>> s_servedAt;   ///< item id → (done, ms) for its speed
QHash<QByteArray, qint64> s_nodePackages;         ///< node → package id, stable
QHash<QByteArray, QString> s_nodeNames;           ///< node → last nick seen
qint64 s_nextNodePackage = kServedBase;
QElapsedTimer s_servedClock;

int servedJoinState(ed3k::Ed3kProxy::ServedState st)
{
    using S = ed3k::Ed3kProxy::ServedState;
    using J = ed3k::Ed3kHosterJoin::State;
    switch (st) {
    case S::Checking: return int(J::Checking);
    case S::Fetching: return int(J::Downloading);
    case S::Waiting: return int(J::Queued);
    case S::Complete: return int(J::Complete);
    case S::Ended: return int(J::Paused);
    }
    return int(J::Queued);
}

/// The served rows as hoster items; a node with more than one link: one package
QHash<qint64, QCborMap> servedItems()
{
    QHash<qint64, QCborMap> out;
    if (!s_proxy)
        return out;
    if (!s_servedClock.isValid())
        s_servedClock.start();
    const qint64 now = s_servedClock.elapsed();
    const QList<ed3k::Ed3kProxy::ServedRow> rows = s_proxy->served();
    QHash<QByteArray, int> perNode;
    for (const auto& r : rows)
        ++perNode[r.node];
    QHash<qint64, std::pair<qint64, qint64>> at;
    for (const auto& r : rows) {
        const qint64 id = kServedBase + qint64(r.id);
        if (const QString nick = Ed3kUploadsBridge::nickOf(r.node); !nick.isEmpty())
            s_nodeNames.insert(r.node, nick);
        qint64 package = 0;
        if (perNode.value(r.node) > 1) {
            if (!s_nodePackages.contains(r.node))
                s_nodePackages.insert(r.node, ++s_nextNodePackage);
            package = s_nodePackages.value(r.node);
        }
        // speed over the last poll
        const qint64 done = qint64(r.done);
        qint64 speed = 0;
        if (const auto prev = s_servedAt.find(id); prev != s_servedAt.end() && now > prev->second && done >= prev->first)
            speed = (done - prev->first) * 1000 / (now - prev->second);
        at.insert(id, {done, now});
        if (r.state != ed3k::Ed3kProxy::ServedState::Fetching)
            speed = 0;
        out.insert(id, QCborMap{{QStringLiteral("id"), id},
                                {QStringLiteral("url"), r.link},
                                {QStringLiteral("host"), r.host},
                                {QStringLiteral("name"), r.name},
                                {QStringLiteral("size"), qint64(r.size)},
                                {QStringLiteral("done"), done},
                                {QStringLiteral("speed"), speed},
                                {QStringLiteral("state"), r.error.isEmpty() ? servedJoinState(r.state)
                                                                            : int(ed3k::Ed3kHosterJoin::State::Failed)},
                                {QStringLiteral("reason"), 0},
                                {QStringLiteral("served"), true},
                                {QStringLiteral("servedState"), int(r.state)},
                                {QStringLiteral("servedError"), r.error},
                                {QStringLiteral("node"), QString::fromLatin1(r.node.toHex())},
                                {QStringLiteral("nodeName"), s_nodeNames.value(r.node)},
                                {QStringLiteral("packageId"), package}});
    }
    s_servedAt = std::move(at);
    // nodes gone from the list: their package ids too
    for (auto it = s_nodePackages.begin(); it != s_nodePackages.end();)
        it = perNode.contains(it.key()) ? std::next(it) : s_nodePackages.erase(it);
    for (auto it = s_nodeNames.begin(); it != s_nodeNames.end();)
        it = perNode.contains(it.key()) ? std::next(it) : s_nodeNames.erase(it);
    return out;
}

/// An item id of a served row: read-only, no action takes it
bool isServedId(qint64 id)
{
    return id >= kServedBase;
}
#endif

} // namespace

void setCatalog(ed3k::Ed3kHosterCatalog* catalog, const std::function<void(const IpcMessage&)>& broadcast)
{
#ifdef EMULE_HAVE_ED3K
    s_catalog = catalog;
    if (!catalog)
        return;
    QObject::connect(catalog, &ed3k::Ed3kHosterCatalog::accountHostsChanged, catalog,
                     [broadcast](const QList<ed3k::AccountHost>& hosts) {
                         IpcMessage msg(IpcMsgType::PushHosterCatalog, 0);
                         msg.append(QCborMap{{QStringLiteral("hosts"), accountHostsToCbor(hosts)}});
                         broadcast(msg);
                     });
    // always told; the GUI's renewal question has its own switch
    QObject::connect(catalog, &ed3k::Ed3kHosterCatalog::premiumExpired, catalog, [](const QString& host, const QString&) {
        logStatusWarning(QStringLiteral("The premium account at %1 has expired").arg(host));
    });
    QObject::connect(catalog, &ed3k::Ed3kHosterCatalog::iconReady, catalog,
                     [broadcast](const QString& host, const QByteArray& png) {
                         IpcMessage msg(IpcMsgType::PushHosterCatalog, 0);
                         msg.append(QCborMap{{QStringLiteral("icons"), QCborMap{{host, QCborValue(png)}}}});
                         broadcast(msg);
                     });
    QObject::connect(catalog, &ed3k::Ed3kHosterCatalog::countryReady, catalog,
                     [broadcast](const QString& host, const QString& cc) {
                         IpcMessage msg(IpcMsgType::PushHosterCatalog, 0);
                         msg.append(QCborMap{{QStringLiteral("countries"), QCborMap{{host, cc}}}});
                         broadcast(msg);
                     });
#else
    Q_UNUSED(catalog) Q_UNUSED(broadcast)
#endif
}

HeapEstimate::Parts memoryParts()
{
#ifdef EMULE_HAVE_ED3K
    if (s_join)
        return s_join->memoryParts();
#endif
    return {};
}

void insertMemory([[maybe_unused]] QCborMap& stats)
{
#ifdef EMULE_HAVE_ED3K
    if (s_join)
        stats.insert(QStringLiteral("memHosterRows"), qint64(s_join->memoryBytes()));
#endif
}

void setHoster(ed3k::Ed3kHosterJoin* join, ed3k::Ed3kResolver* resolver, ed3k::Ed3kJavaRuntime* java)
{
#ifdef EMULE_HAVE_ED3K
    s_join = join;
    if (resolver != s_resolver)
        watchCaptchaResolver(resolver);
    s_resolver = resolver;
    s_java = java;
    // a login's 24 h peak of traffic left, kept in sites.json: the total when JD tells none
    if (join)
        join->setTrafficPeak([](const QString& host, const QString& user, qint64 left) {
            return s_catalog ? s_catalog->trafficPeak(host, user, left) : left;
        });
#else
    Q_UNUSED(join) Q_UNUSED(resolver) Q_UNUSED(java)
#endif
}

#ifdef EMULE_HAVE_ED3K
namespace {

/// The item of join owner "h<id>"
std::optional<ed3k::Ed3kHosterJoin::Item> itemOfOwner(const QString& owner)
{
    if (!s_join || !owner.startsWith(u'h'))
        return std::nullopt;
    bool ok = false;
    const quint32 id = owner.mid(1).toUInt(&ok);
    return ok ? s_join->item(id) : std::nullopt;
}

SingleTransfer::Job jobOf(const ed3k::Ed3kHosterJoin::Item& item)
{
    using S = SingleTransfer::RowState;
    using H = ed3k::Ed3kHosterJoin::State;
    SingleTransfer::Job j;
    j.name = item.name;
    j.size = qint64(item.size);
    j.done = qint64(item.done);
    j.rate = item.state == H::Downloading ? qint64(item.speed) : 0;
    // the hoster while it sends, and the ed3k streams of its root
    j.sources = item.peerSources + (item.state == H::Downloading ? 1 : 0);
    j.transferring = j.rate > 0 ? j.sources : 0;
    j.path = item.file;
    j.addedOn = item.added / 1000;   // ms → s, as the ed3k rows
    j.error = item.reasonArg;
    j.link = item.url;
    j.category = item.category;
    switch (item.state) {
    case H::Paused: j.state = S::Paused; break;
    case H::Complete: j.state = S::Complete; break;
    case H::Gone:
    case H::NeedsUser:
    case H::NoResolver:
    case H::Failed: j.state = S::Error; break;
    default: break;
    }
    if (!item.missing.isEmpty()) {
        j.state = S::Error;
        j.error = QStringLiteral("folder not available: %1").arg(item.missing);
    }
    return j;
}

} // namespace
#endif

QCborMap aliasOf([[maybe_unused]] const QString& owner)
{
#ifdef EMULE_HAVE_ED3K
    const auto item = itemOfOwner(owner);
    if (!item)
        return {};
    return QCborMap{{QStringLiteral("network"), QStringLiteral("hoster")},
                    {QStringLiteral("name"), item->name},
                    {QStringLiteral("id"), item->url},
                    {QStringLiteral("host"), item->host}};
#else
    return {};
#endif
}

void appendDownloading([[maybe_unused]] QCborArray& out, [[maybe_unused]] const QString& owner)
{
#ifdef EMULE_HAVE_ED3K
    const auto item = itemOfOwner(owner);
    if (!item || item->state != ed3k::Ed3kHosterJoin::State::Downloading || item->speed == 0)
        return;
    const QUrl url(item->url);
    out.append(QCborMap{
        {QStringLiteral("network"), QStringLiteral("hoster")},
        {QStringLiteral("isUrl"), true},
        {QStringLiteral("userName"), item->host.isEmpty() ? url.host() : item->host},
        // the details key of the row: one per item
        {QStringLiteral("userHash"), QString(QStringLiteral("hoster:") + owner)},
        {QStringLiteral("software"), QStringLiteral("HTTP")},
        {QStringLiteral("softwareId"), -1},
        {QStringLiteral("reqFileName"), item->name},
        {QStringLiteral("downloadState"), QStringLiteral("Downloading")},
        {QStringLiteral("datarate"), qint64(item->speed)},
        {QStringLiteral("addr"), url.host()},
        {QStringLiteral("port"), url.port(url.scheme() == QLatin1String("http") ? 80 : 443)},
        {QStringLiteral("isConnected"), true},
        {QStringLiteral("noViewSharedFiles"), true},
        {QStringLiteral("sourceFrom"), -1},
    });
#endif
}

std::optional<SingleTransfer::Job> transferJob([[maybe_unused]] const QString& owner)
{
#ifdef EMULE_HAVE_ED3K
    const auto item = itemOfOwner(owner);
    return item ? std::optional(jobOf(*item)) : std::nullopt;
#else
    return std::nullopt;
#endif
}

bool transferControl([[maybe_unused]] const QString& owner, [[maybe_unused]] int action, [[maybe_unused]] qint64 value)
{
#ifdef EMULE_HAVE_ED3K
    const auto item = itemOfOwner(owner);
    if (!item)
        return false;
    switch (action) {
    case 0: s_join->pause(item->id); return true;
    case 1: s_join->resume(item->id); return true;
    // the unfinished file always goes; a complete one only with 7 (Cancel/Delete)
    case 2: s_join->remove(item->id, false); return true;
    case 7: s_join->remove(item->id, true); return true;
    case 4: return value >= 0 && value < thePrefs.categoryCount() && s_join->setCategory(item->id, int(value));
    default: return false;
    }
#else
    return false;
#endif
}

void remapCategories([[maybe_unused]] const QHash<uint32, uint32>& oldToNew)
{
#ifdef EMULE_HAVE_ED3K
    if (s_join)
        s_join->remapCategories(oldToNew);
#endif
}

QStringList owners()
{
    QStringList out;
#ifdef EMULE_HAVE_ED3K
    if (s_join)
        for (const auto& item : s_join->items())
            out << QStringLiteral("h%1").arg(item.id);
#endif
    return out;
}

QList<SingleTransfer::Job> progressJobs()
{
    QList<SingleTransfer::Job> out;
#ifdef EMULE_HAVE_ED3K
    if (!s_join)
        return out;
    for (const auto& item : s_join->items()) {
        // Was: Gone counted as Error like Failed (bar red while dead links stay listed).
        // Revert: drop this check.
        if (item.state == ed3k::Ed3kHosterJoin::State::Gone)
            continue;
        out << jobOf(item);
    }
#endif
    return out;
}

QString moveTo([[maybe_unused]] const QString& id, [[maybe_unused]] const QString& dir,
               [[maybe_unused]] const QString& dest, [[maybe_unused]] QString* folder)
{
#ifdef EMULE_HAVE_ED3K
    bool ok = false;
    const quint32 n = id.toUInt(&ok);
    if (!s_join || !ok)
        return QStringLiteral("no such item");
    return s_join->moveTo(n, dir, folder, dest);
#else
    return QStringLiteral("no hoster downloads");
#endif
}

UsenetStreamSource streamFrom([[maybe_unused]] const QString& id, [[maybe_unused]] qint64 offset,
                              [[maybe_unused]] bool fetch)
{
    UsenetStreamSource src;
#ifdef EMULE_HAVE_ED3K
    using State = ed3k::Ed3kHosterJoin::State;
    bool ok = false;
    const quint32 n = id.toUInt(&ok);
    if (!s_join || !ok || offset < 0)
        return src;
    const auto item = s_join->item(n);
    // bytes that are not coming: Failed, Gone
    if (!item || item->file.isEmpty() || item->state == State::Failed || item->state == State::Gone)
        return src;
    // had bytes, file moved or deleted: 404, the GUI tells it
    if (item->done > 0 && !cachedFileExists(item->file))
        return src;
    src.found = true;
    src.fileName = item->name;
    // only a player's file streams; an archive's content is there after the extraction
    if (ed3k::Ed3kHosterUnpack::isArchive(item->name)) {
        src.notSeekableReason = QStringLiteral("Packed in an archive: no preview before the extraction");
        return src;
    }
    if (!isPlayableMedia(item->name)) {
        src.notSeekableReason = QStringLiteral("Not a video or audio file");
        return src;
    }
    src.complete = item->state == State::Complete;
    // HLS/DASH muxed at the end, no peers' blocks: nothing to play before it is done
    if (item->muxed && !item->verified && !src.complete) {
        src.notSeekableReason = QStringLiteral("Stream download (HLS/DASH): playable once complete");
        return src;
    }
    src.totalSize = qint64(item->size);
    if (!fetch || offset == kStreamSizeProbe) {
        src.pieces = {{item->file, 0, 0, 0}};   // a lookup: whatever is on disk
        return src;
    }
    const auto held = s_join->playFrom(n, std::uint64_t(offset));
    if (!held)
        return UsenetStreamSource{};
    src.availableEnd = qint64(*held);
    src.pieces = {{item->file, 0, 0, qint64(item->size)}};
#endif
    return src;
}

void setGrabber(ed3k::Ed3kLinkGrabber* grabber)
{
#ifdef EMULE_HAVE_ED3K
    s_grabber = grabber;
#else
    Q_UNUSED(grabber)
#endif
}

void openContainerAndAdd(const QByteArray& data, const QString& fileName,
                         std::function<void(int added, const QString& error)> done)
{
#ifdef EMULE_HAVE_ED3K
    if (!thePrefs.hosterDownloadsOn() || !s_resolver || !s_join) {
        done(0, QStringLiteral("hoster downloads are off"));
        return;
    }
    const quint64 token = s_join->openContainer(data, fileName);
    if (token == 0) {
        done(0, data.isEmpty() ? QStringLiteral("empty file") : QStringLiteral("cannot open the container"));
        return;
    }
    s_quietContainers.insert(token, std::move(done));
#else
    Q_UNUSED(data) Q_UNUSED(fileName)
    done(0, QStringLiteral("hoster downloads are off"));
#endif
}

void noteMetaRelease(const QStringList& urls, const QString& release)
{
#ifdef EMULE_HAVE_ED3K
    if (s_join)
        s_join->noteMetaRelease(urls, release);
#else
    Q_UNUSED(urls) Q_UNUSED(release)
#endif
}

QHash<QString, int> metaReleaseKnownTypes()
{
#ifdef EMULE_HAVE_ED3K
    if (s_join)
        return s_join->metaReleaseKnownTypes();
#endif
    return {};
}

int removedMetaReleaseKnownType([[maybe_unused]] const QString& release)
{
#ifdef EMULE_HAVE_ED3K
    if (s_join)
        return s_join->removedMetaReleaseKnownType(release);
#endif
    return 0;
}

bool isHosterRequest(IpcMsgType type)
{
    const int t = static_cast<int>(type);
    // 1139: AddClickNLoad, after the block was full; 1210-1218: the Link Grabber; 1219-1221:
    // account dialogs
    return (t >= 1100 && t <= 1109) || type == IpcMsgType::AddClickNLoad || type == IpcMsgType::GetHosterProxyBuy || (t >= 1210 && t <= 1221)
        || type == IpcMsgType::CheckHosterAccounts || type == IpcMsgType::SetGrabberLinkVariant
        || type == IpcMsgType::SetGrabberPriority || type == IpcMsgType::SetGrabberFind || type == IpcMsgType::SolveCaptcha;
}

bool carriesSecret(IpcMsgType type)
{
    return type == IpcMsgType::CheckHosterAccount || type == IpcMsgType::AnswerHosterAccountCode;
}

bool handleRequest(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    if (!isHosterRequest(msg.type()))
        return false;
    // ed3k off: nothing under config/ed3k is written
    if (Ed3kBridge::refuseWhileOff(msg, {IpcMsgType::GetHosterItems, IpcMsgType::GetHosterStats, IpcMsgType::GetLinkGrabber, IpcMsgType::GetHosterProxyBuy},
                                   reply))
        return true;
    const int seq = msg.seqId();
#ifdef EMULE_HAVE_ED3K
    if (msg.type() == IpcMsgType::GetHosterAccountHosts || msg.type() == IpcMsgType::GetHosterFavicons) {
        if (!s_catalog || !thePrefs.hosterDownloadsOn()) {
            reply(failure(seq, QStringLiteral("hoster downloads are off")));
            return true;
        }
        if (msg.type() == IpcMsgType::GetHosterAccountHosts) {
            bool asking = false;
            const auto hosts = s_catalog->accountHosts(&asking);
            reply(IpcMessage::makeResult(seq, true,
                                         QCborMap{{QStringLiteral("hosts"), accountHostsToCbor(hosts)},
                                                  {QStringLiteral("asking"), asking}}));
            return true;
        }
        QStringList hosts;
        for (const QCborValue& v : msg.field(0).toArray())
            if (hosts.size() < kMaxIconAsk)
                hosts << v.toString();
        QCborMap icons;
        for (const auto& [host, png] : s_catalog->icons(hosts).asKeyValueRange())
            icons.insert(host, QCborValue(png));
        QCborMap countries;
        for (const auto& [host, cc] : s_catalog->countries(hosts).asKeyValueRange())
            countries.insert(host, cc);
        reply(IpcMessage::makeResult(seq, true,
                                     QCborMap{{QStringLiteral("icons"), icons}, {QStringLiteral("countries"), countries}}));
        return true;
    }
    if (const int t = static_cast<int>(msg.type()); (t >= 1210 && t <= 1218) || msg.type() == IpcMsgType::SetGrabberLinkVariant
                                                     || msg.type() == IpcMsgType::SetGrabberPriority
                                                     || msg.type() == IpcMsgType::SetGrabberFind) {
        if (!s_grabber) {
            reply(failure(seq, QStringLiteral("no link grabber")));
            return true;
        }
        QString error;
        const QCborValue v = grabberRequest(msg, &error);
        reply(error.isEmpty() ? IpcMessage::makeResult(seq, true, v) : failure(seq, error));
        return true;
    }
    if (msg.type() == IpcMsgType::SolveCaptcha) {
        solveCaptcha(msg, reply);
        return true;
    }
    if (!s_join) {
        reply(failure(seq, QStringLiteral("no hoster join")));
        return true;
    }
    switch (msg.type()) {
    case IpcMsgType::GetHosterItems: {
        // field 0 true: only the ed3k sources of the items joined with ed3k (a poll)
        if (msg.fieldBool(0)) {
            QCborMap sources;
            for (const auto& it : s_join->items())
                if (QCborArray rows = Ed3kUploadsBridge::jobSources(QStringLiteral("hoster"), QStringLiteral("h%1").arg(it.id));
                    !rows.isEmpty())
                    sources.insert(qint64(it.id), rows);
            reply(IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("sources"), sources}}));
            break;
        }
        QCborArray items;
        for (const auto& it : s_join->items())
            items.append(itemToCbor(it));
        for (const QCborMap& m : std::as_const(s_served))
            items.append(m);
        reply(IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("items"), items}, {QStringLiteral("status"), statusToCbor()}}));
        break;
    }
    case IpcMsgType::GetHosterStats:
        reply(IpcMessage::makeResult(seq, true, hosterStatsToCbor(*s_join)));
        break;
    case IpcMsgType::AddHosterLinks: {
        QCborArray ids;
        // field 1: one list of mirrors per file (web search rows); else the pasted text
        QList<QStringList> files;
        for (const QCborValue& f : msg.field(1).toArray()) {
            QStringList urls;
            for (const QCborValue& u : f.toArray())
                urls << u.toString();
            files.append(urls);
        }
        // field 2: a new package of that name; field 3: an existing package to join
        const QString package = msg.fieldString(2);
        const auto packageId = quint32(msg.field(3).toInteger());
        // field 4: archive passwords (a container's)
        QStringList passwords;
        for (const QCborValue& pw : msg.field(4).toArray())
            if (const QString t = pw.toString(); !t.isEmpty())
                passwords << t;
        // field 5: archive entries to extract (hoster.md §6.1): {first volume name: [path]}
        const QHash<QString, QStringList> kept = ArchiveContentsBridge::entriesFromCbor(msg.field(5).toMap());
        if (files.isEmpty() && (!passwords.isEmpty() || !kept.isEmpty()))
            for (const QString& url : ed3k::Ed3kHosterJoin::linksIn(msg.fieldString(0)))
                files.append(QStringList{url});
        // field 6: added paused; field 7: download folder (empty: the remembered one); field 8: the
        // Add Links dialog's folder, remembered
        const bool paused = msg.field(6).toBool();
        const QString destDir = addDir(msg.fieldString(7), msg.field(8).toBool(), false);
        const auto added = files.isEmpty()
                               ? s_join->addLinks(msg.fieldString(0), package, packageId, paused, destDir)
                               : s_join->addMirrored(files, package, packageId, passwords, kept, paused, destDir);
        for (const quint32 id : added)
            ids.append(qint64(id));
        reply(IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("ids"), ids}}));
        break;
    }
    case IpcMsgType::HosterAction: {
        // field 0 an array: many items (a package) at once, one save and pump
        if (msg.field(0).isArray()) {
            const QString op = msg.fieldString(1);
            if (op == QLatin1StringView("extract")) {
                QList<quint32> ids;
                for (const QCborValue& v : msg.field(0).toArray())
                    if (const qint64 raw = v.toInteger(); raw > 0 && !isServedId(raw))
                        ids << quint32(raw);
                QString why;
                const int sets = s_join->extract(ids, msg.field(2).toBool(), &why);
                reply(IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("done"), sets}, {QStringLiteral("error"), why}}));
                break;
            }
            static const QStringList batchOps{QStringLiteral("pause"), QStringLiteral("resume"), QStringLiteral("retry"),
                                              QStringLiteral("remove"), QStringLiteral("delete"), QStringLiteral("priority"),
                                              QStringLiteral("packagePriority"), QStringLiteral("find"),
                                              QStringLiteral("packageFind"), QStringLiteral("category")};
            if (!batchOps.contains(op)) {
                reply(failure(seq, QStringLiteral("unknown op")));
                break;
            }
            const QCborArray idList = msg.field(0).toArray();
            if (op == QLatin1StringView("category")
                && (msg.fieldInt(2) < 0 || msg.fieldInt(2) >= thePrefs.categoryCount())) {
                reply(failure(seq, QStringLiteral("unknown category")));
                break;
            }
            qint64 done = 0;
            // field 0 holds package ids here
            if (op == QLatin1StringView("packagePriority") || op == QLatin1StringView("packageFind")) {
                const int value = int(std::clamp<qint64>(msg.field(2).toInteger(), -3, 3));
                s_join->batch([&] {
                    for (const QCborValue& v : idList)
                        if (const qint64 pkg = v.toInteger(); pkg > 0 && pkg <= std::numeric_limits<quint32>::max()) {
                            if (op == QLatin1StringView("packageFind"))
                                s_join->setPackageFind(quint32(pkg), value);
                            else
                                s_join->setPackagePriority(quint32(pkg), value);
                            ++done;
                        }
                });
                reply(IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("done"), done}}));
                break;
            }
            s_join->batch([&] {
                for (const QCborValue& v : idList) {
                    const qint64 raw = v.toInteger();
                    if (isServedId(raw) || !s_join->item(quint32(raw)))
                        continue;   // read-only, or gone meanwhile
                    const auto id = quint32(raw);
                    if (op == QLatin1StringView("pause"))
                        s_join->pause(id);
                    else if (op == QLatin1StringView("resume"))
                        s_join->resume(id);
                    else if (op == QLatin1StringView("retry"))
                        s_join->retry(id);
                    else if (op == QLatin1StringView("priority"))
                        s_join->setPriority(id, int(msg.field(2).toInteger()));
                    else if (op == QLatin1StringView("category"))
                        (void)s_join->setCategory(id, int(msg.fieldInt(2)));
                    else if (op == QLatin1StringView("find"))
                        s_join->setFind(id, int(std::clamp<qint64>(msg.field(2).toInteger(), -1, 1)));
                    else
                        s_join->remove(id, op == QLatin1StringView("delete"));
                    ++done;
                }
            });
            reply(IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("done"), done}}));
            break;
        }
        // fetched for an ed3k node: nothing to change
        if (isServedId(msg.field(0).toInteger())) {
            reply(failure(seq, QStringLiteral("read-only")));
            break;
        }
        const auto id = quint32(msg.field(0).toInteger());
        const QString op = msg.fieldString(1);
        if (!s_join->item(id)) {
            reply(failure(seq, QStringLiteral("no such item")));
            break;
        }
        if (op == QLatin1StringView("proxy") || op == QLatin1StringView("proxyStop")) {
            if (const QString why = s_join->setViaProxy(id, op == QLatin1StringView("proxy")); !why.isEmpty()) {
                logHosterWarning(QStringLiteral("hoster: proxy download of %1 not changed: %2").arg(s_join->item(id)->name, why));
                reply(failure(seq, why));
                break;
            }
        } else if (op == QLatin1StringView("pause"))
            s_join->pause(id);
        else if (op == QLatin1StringView("resume"))
            s_join->resume(id);
        else if (op == QLatin1StringView("retry"))
            s_join->retry(id);
        else if (op == QLatin1StringView("remove") || op == QLatin1StringView("delete"))
            s_join->remove(id, op == QLatin1StringView("delete"));
        else if (op == QLatin1StringView("password")) {
            if (!s_join->setArchivePassword(id, msg.fieldString(2))) {
                reply(failure(seq, QStringLiteral("no password wanted")));
                break;
            }
        } else {
            reply(failure(seq, QStringLiteral("unknown op")));
            break;
        }
        reply(IpcMessage::makeResult(seq, true, QCborValue{}));
        break;
    }
    case IpcMsgType::GetHosterProxyBuy: {
        if (isServedId(msg.field(0).toInteger())) {
            reply(failure(seq, QStringLiteral("not downloaded through proxies")));
            break;
        }
        const auto info = s_join->proxyInfo(quint32(msg.field(0).toInteger()));
        if (!info) {
            reply(failure(seq, QStringLiteral("not downloaded through proxies")));
            break;
        }
        QCborArray proxies;
        for (const auto& p : info->proxies)
            proxies.append(QCborMap{{QStringLiteral("node"), p.node},
                                    {QStringLiteral("site"), p.site},
                                    {QStringLiteral("floor"), qint64(p.floor)},
                                    {QStringLiteral("price"), qint64(p.price)},
                                    {QStringLiteral("paid"), qint64(p.paid)},
                                    {QStringLiteral("pieces"), p.pieces},
                                    {QStringLiteral("state"), p.state},
                                    {QStringLiteral("note"), p.note},
                                    {QStringLiteral("resumeAt"), qint64(p.resumeAt)},
                                    {QStringLiteral("sampled"), p.sampled},
                                    {QStringLiteral("ownSampled"), p.ownSampled},
                                    {QStringLiteral("host"), p.host}});
        QCborArray mirrors;
        for (const auto& m : info->mirrors)
            mirrors.append(QCborMap{{QStringLiteral("host"), m.host},
                                    {QStringLiteral("state"), m.state},
                                    {QStringLiteral("by"), m.by},
                                    {QStringLiteral("note"), m.note},
                                    {QStringLiteral("pieces"), m.pieces}});
        reply(IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("phase"), int(info->phase)},
                                                         {QStringLiteral("spent"), qint64(info->spent)},
                                                         {QStringLiteral("spentToday"), qint64(info->spentToday)},
                                                         {QStringLiteral("samples"), info->samplesOpen},
                                                         {QStringLiteral("disputes"), info->disputes},
                                                         {QStringLiteral("ownChecked"), info->ownChecked},
                                                         {QStringLiteral("ownInconclusive"), info->ownInconclusive},
                                                         {QStringLiteral("checksum"), info->agreedChecksum},
                                                         {QStringLiteral("kadOnly"), info->kadOnly},
                                                         {QStringLiteral("mirrors"), mirrors},
                                                         {QStringLiteral("proxies"), proxies}}));
        break;
    }
    case IpcMsgType::AnswerHosterPuzzle:
        s_join->answerPuzzle(quint64(msg.field(0).toInteger()), msg.fieldString(1), msg.field(2).toBool());
        reply(IpcMessage::makeResult(seq, true, QCborValue{}));
        break;
    case IpcMsgType::CheckHosterLinks: {
        if (!thePrefs.ed3kHoster().checkSearchLinks) {
            reply(failure(seq, QStringLiteral("link checks are off")));
            break;
        }
        QStringList urls;
        for (const QCborValue& u : msg.field(0).toArray())
            urls << u.toString();
        if (!s_join->checkLinks(urls)) {
            reply(failure(seq, QStringLiteral("hoster downloads are off")));
            break;
        }
        // the login each would use, known before the checks end
        QCborMap accounts;
        for (const QString& u : urls)
            accounts.insert(u, accountCbor(*s_join, u));
        reply(IpcMessage::makeResult(seq, true, accounts));
        break;
    }
    case IpcMsgType::OpenHosterContainer: {
        if (!thePrefs.hosterDownloadsOn() || !s_resolver) {
            reply(failure(seq, QStringLiteral("hoster downloads are off")));
            break;
        }
        const QByteArray data = msg.field(1).toByteArray();
        if (msg.field(3).toBool()) {
            openContainerAndAdd(data, msg.fieldString(0), [seq, reply](int added, const QString& error) {
                if (!error.isEmpty())
                    reply(failure(seq, error));
                else
                    reply(IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("added"), added}}));
            });
            break;
        }
        const quint64 token = s_join->openContainer(data, msg.fieldString(0));
        if (token == 0) {
            reply(failure(seq, data.isEmpty() ? QStringLiteral("empty file") : QStringLiteral("cannot open the container")));
            break;
        }
        if (msg.field(2).toBool())
            s_grabContainers.insert(token);
        reply(IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("token"), qint64(token)}}));
        break;
    }
    case IpcMsgType::AddClickNLoad: {
        if (!thePrefs.hosterDownloadsOn() || !s_resolver) {
            reply(failure(seq, QStringLiteral("hoster downloads are off")));
            break;
        }
        ed3k::Ed3kHosterJoin::ClickNLoad post;
        post.urls = msg.fieldString(0);
        post.crypted = msg.fieldString(1);
        post.jk = msg.fieldString(2);
        post.k = msg.fieldString(3);
        post.package = msg.fieldString(4);
        for (const QCborValue& pw : msg.field(5).toArray())
            post.passwords << pw.toString();
        post.source = msg.fieldString(6);
        const quint64 token = s_join->openClickNLoad(post);
        if (token == 0) {
            reply(failure(seq, QStringLiteral("no links, or too many Click'n'Load posts at once")));
            break;
        }
        reply(IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("token"), qint64(token)}}));
        break;
    }
    case IpcMsgType::CheckHosterAccount:
        s_join->checkAccount(msg.fieldString(0).trimmed().toLower(), msg.fieldString(1), msg.fieldString(2));
        reply(IpcMessage::makeResult(seq, true, QCborValue{}));
        break;
    case IpcMsgType::CheckHosterAccounts:
        s_join->checkStaleAccounts();
        reply(IpcMessage::makeResult(seq, true, QCborValue{}));
        break;
    case IpcMsgType::AnswerHosterAccountCode:
        if (!s_join->answerAccountCode(msg.fieldString(0).trimmed().toLower(), msg.fieldString(1), msg.fieldString(2))) {
            reply(failure(seq, QStringLiteral("no check of this login waits for a code")));
            break;
        }
        reply(IpcMessage::makeResult(seq, true, QCborValue{}));
        break;
    case IpcMsgType::DownloadJavaRuntime:
    case IpcMsgType::LocateJavaRuntime:
#ifdef EMULE_HAVE_HOSTER_JD
        if (!s_java) {
            reply(failure(seq, QStringLiteral("no Java runtime lookup")));
            break;
        }
        if (msg.type() == IpcMsgType::DownloadJavaRuntime) {
            // only for a user who switched hoster downloads on
            if (!thePrefs.ed3kHoster().enabled || !s_java->download()) {
                reply(failure(seq, QStringLiteral("hoster downloads are off")));
                break;
            }
        } else if (!s_java->locate(thePrefs.ed3kHoster().java)) {
            reply(failure(seq, QStringLiteral("Java is being looked for or downloaded already")));
            break;
        }
        reply(IpcMessage::makeResult(seq, true, QCborValue{}));
#else
        reply(failure(seq, QStringLiteral("built without the hoster resolver")));
#endif
        break;
    default:
        reply(IpcMessage::makeError(seq, 400, QStringLiteral("Unknown hoster request")));
        break;
    }
#else
    reply(failure(seq, QStringLiteral("built without ed3k")));
#endif
    return true;
}

#ifdef EMULE_HAVE_ED3K
namespace {
/// Local OCR answers per item: {count, first ms}; a wrong answer brings the same item
/// back, so after kLocalPuzzleTries in kLocalPuzzleWindowMs the user gets it.
QHash<quint32, std::pair<int, qint64>> s_localPuzzles;
constexpr int kLocalPuzzleTries = 2;
constexpr qint64 kLocalPuzzleWindowMs = 10 * 60 * 1000;

/// Image puzzle to the local OCR (ed3kHosterLocalOcr); false: not taken, show it now.
/// Taken: answered, or @p show later when the OCR reads nothing.
bool tryLocalPuzzle(const QPointer<ed3k::Ed3kHosterJoin>& join, quint32 id, quint64 puzzle, const QByteArray& image,
                    const QString& host, const QString& page, const std::function<void()>& show)
{
#ifdef EMULE_HAVE_LOCAL_OCR
    if (!thePrefs.ed3kHoster().localOcr || image.isEmpty() || !page.isEmpty() || image.size() > kMaxCaptchaBytes)
        return false;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    auto& [tries, since] = s_localPuzzles[id];
    if (now - since > kLocalPuzzleWindowMs)
        tries = 0, since = now;
    if (tries >= kLocalPuzzleTries)
        return false;
    ++tries;
    QThreadPool::globalInstance()->start([join, puzzle, image, host, show] {
        QString error;
        const QString text = LocalCaptchaOcr::solve(image, &error);
        QMetaObject::invokeMethod(QCoreApplication::instance(), [join, puzzle, host, show, text, error] {
            if (!join)
                return;
            if (text.isEmpty()) {
                logHosterDebug(QStringLiteral("hoster: local OCR read nothing on %1's puzzle (%2)").arg(host, error));
                show();
                return;
            }
            logHoster(QStringLiteral("hoster: local OCR answered %1's puzzle").arg(host));
            join->answerPuzzle(puzzle, text);
        });
    });
    return true;
#else
    Q_UNUSED(join) Q_UNUSED(id) Q_UNUSED(puzzle) Q_UNUSED(image) Q_UNUSED(host) Q_UNUSED(page) Q_UNUSED(show)
    return false;
#endif
}
} // namespace
#endif

void connectPushes(ed3k::Ed3kHosterJoin& join, const std::function<void(const IpcMessage&)>& broadcast)
{
#ifdef EMULE_HAVE_ED3K
    auto* coalescer = new Ipc::PushCoalescer(&join);
    QObject::connect(coalescer, &Ipc::PushCoalescer::ready, &join, [broadcast](const IpcMessage& msg) { broadcast(msg); });
    QObject::connect(&join, &ed3k::Ed3kHosterJoin::itemChanged, coalescer, [coalescer, j = &join](quint32 id) {
        coalescer->post(IpcMsgType::PushHosterItem, [j, id] {
            IpcMessage msg(IpcMsgType::PushHosterItem, 0);
            if (const auto it = j->item(id))
                msg.append(itemToCbor(*it));
            return msg;
        }, kItemWindowMs, id);
    });
    QObject::connect(&join, &ed3k::Ed3kHosterJoin::itemRemoved, &join, [broadcast](quint32 id) {
        s_localPuzzles.remove(id);
        IpcMessage msg(IpcMsgType::PushHosterItemRemoved, 0);
        msg.append(qint64(id));
        broadcast(msg);
    });
    QObject::connect(&join, &ed3k::Ed3kHosterJoin::puzzleAsked, &join,
                     [broadcast, j = QPointer(&join)](quint32 id, quint64 puzzle, const QByteArray& image, const QString& host,
                                 const QString& explain, int timeoutS, const QString& page, const QString& user) {
                         const auto show = [=] {
                         IpcMessage msg(IpcMsgType::PushHosterPuzzle, 0);
                         msg.append(qint64(id));
                         msg.append(qint64(puzzle));
                         msg.append(QCborValue(image));
                         msg.append(host);
                         msg.append(explain);
                         msg.append(qint64(timeoutS));
                         msg.append(page);
                         msg.append(user);
                         broadcast(msg);
                         };
                         if (!tryLocalPuzzle(j, id, puzzle, image, host, page, show))
                             show();
                     });
    QObject::connect(&join, &ed3k::Ed3kHosterJoin::puzzleEnded, &join, [broadcast](quint64 puzzle) {
        IpcMessage msg(IpcMsgType::PushHosterPuzzle, 0);
        msg.append(qint64(0));
        msg.append(qint64(puzzle));
        msg.append(QCborValue(QByteArray()));
        msg.append(QString());
        msg.append(QString());
        msg.append(qint64(0));
        broadcast(msg);
    });
    QObject::connect(&join, &ed3k::Ed3kHosterJoin::containerOpened, &join,
                     [broadcast](quint64 token, const QString& fileName, const QList<ed3k::ResolverLink>& links,
                                 const QString& code, const QString& text) {
                         if (const auto quiet = s_quietContainers.take(token)) {
                             if (links.isEmpty())
                                 quiet(0, text.isEmpty() ? code : code + QStringLiteral(": ") + text);
                             else
                                 quiet(addContainerLinks(links, fileName), QString());
                             return;
                         }
                         IpcMessage msg(IpcMsgType::PushHosterLinks, 0);
                         QCborMap c{{QStringLiteral("token"), qint64(token)},
                                    {QStringLiteral("fileName"), fileName},
                                    {QStringLiteral("code"), code},
                                    {QStringLiteral("text"), text}};
                         // "open all links in the Link Grabber" or dropped there: the GUI only switches to it
                         const bool toGrabber = s_grabContainers.remove(token);
                         const bool grab = s_grabber && !links.isEmpty()
                                           && (s_grabber->takesAll() || (toGrabber && s_grabber->isEnabled()));
                         if (grab) {
                             c.insert(QStringLiteral("grabbed"), true);
                             c.insert(QStringLiteral("count"),
                                      s_grabber->add(links, fileName, QFileInfo(fileName).completeBaseName()));
                         }
                         msg.append(qint64(0));
                         msg.append(grab ? QCborArray{} : linksToCbor(links));
                         msg.append(c);
                         broadcast(msg);
                     });
    QObject::connect(&join, &ed3k::Ed3kHosterJoin::clickNLoadOpened, &join,
                     [broadcast](quint64 token, const QString& source, const QList<ed3k::ResolverLink>& links,
                                 const QString& code, const QString& text) {
                         IpcMessage msg(IpcMsgType::PushHosterLinks, 0);
                         QCborMap c{{QStringLiteral("token"), qint64(token)},
                                    {QStringLiteral("cnl"), true},
                                    {QStringLiteral("source"), source},
                                    {QStringLiteral("code"), code},
                                    {QStringLiteral("text"), text}};
                         const bool grab = s_grabber && s_grabber->takesAll() && !links.isEmpty();
                         if (grab) {
                             const QString host = QUrl(source).host();
                             c.insert(QStringLiteral("grabbed"), true);
                             c.insert(QStringLiteral("count"), s_grabber->add(links, source, host.isEmpty() ? source.left(80) : host));
                         }
                         msg.append(qint64(0));
                         msg.append(grab ? QCborArray{} : linksToCbor(links));
                         msg.append(c);
                         broadcast(msg);
                     });
    QObject::connect(&join, &ed3k::Ed3kHosterJoin::accountChecked, &join,
                     [broadcast](const QString& host, const QString& user, const ed3k::ResolverEvent& r) {
                         // an answer (not a network failure, a login still waiting): kept for the next run
                         if (s_catalog && r.kind == ed3k::ResolverEvent::Kind::Account)
                             s_catalog->noteAccount(host, user,
                                                    storedCheck(r.valid, r.premium, r.expires, r.trafficLeft, r.trafficMax,
                                                                r.balance, r.currency, r.multi ? int(r.hosts.size()) : -1,
                                                                r.unlimited, r.unusable));
                         IpcMessage msg(IpcMsgType::PushHosterAccount, 0);
                         msg.append(host);
                         msg.append(user);
                         QCborMap result = resultToCbor(r);
                         if (s_catalog && r.kind == ed3k::ResolverEvent::Kind::Account)
                             if (const qint64 at = s_catalog->account(host, user).value(QStringLiteral("expiredAt")).toInteger(); at > 0)
                                 result.insert(QStringLiteral("expiredAt"), at);
                         msg.append(result);
                         broadcast(msg);
                     });
    QObject::connect(&join, &ed3k::Ed3kHosterJoin::linkChecked, &join,
                     [broadcast, &join](const QString& url, const ed3k::Ed3kHosterJoin::LinkCheck& c) {
                         IpcMessage msg(IpcMsgType::PushHosterLinkCheck, 0);
                         msg.append(url);
                         QCborMap m = accountCbor(join, url);
                         m.insert(QStringLiteral("status"), int(c.status));
                         m.insert(QStringLiteral("host"), c.host);
                         m.insert(QStringLiteral("name"), c.name);
                         m.insert(QStringLiteral("size"), qint64(c.size));
                         msg.append(m);
                         broadcast(msg);
                     });
#else
    Q_UNUSED(join) Q_UNUSED(broadcast)
#endif
}

void setProxy(ed3k::Ed3kProxy* proxy, const std::function<void(const IpcMessage&)>& broadcast)
{
#ifdef EMULE_HAVE_ED3K
    delete s_servedTimer.data();
    s_proxy = proxy;
    s_nodePackages.clear();
    s_nodeNames.clear();
    s_servedAt.clear();
    // rows of the one before go
    for (auto it = s_served.cbegin(); broadcast && it != s_served.cend(); ++it) {
        IpcMessage msg(IpcMsgType::PushHosterItemRemoved, 0);
        msg.append(it.key());
        broadcast(msg);
    }
    s_served.clear();
    if (!proxy)
        return;
    auto* timer = new QTimer(proxy);
    s_servedTimer = timer;
    timer->setInterval(kServedPollMs);
    QObject::connect(timer, &QTimer::timeout, proxy, [broadcast] {
        QHash<qint64, QCborMap> now = servedItems();
        for (auto it = s_served.cbegin(); it != s_served.cend(); ++it) {
            if (now.contains(it.key()))
                continue;
            IpcMessage msg(IpcMsgType::PushHosterItemRemoved, 0);
            msg.append(it.key());
            broadcast(msg);
        }
        for (auto it = now.cbegin(); it != now.cend(); ++it) {
            if (s_served.value(it.key()) == it.value())
                continue;
            IpcMessage msg(IpcMsgType::PushHosterItem, 0);
            msg.append(it.value());
            broadcast(msg);
        }
        s_served = std::move(now);
    });
    timer->start();
#else
    Q_UNUSED(proxy) Q_UNUSED(broadcast)
#endif
}

void connectGrabberPushes(ed3k::Ed3kLinkGrabber& grabber, const std::function<void(const IpcMessage&)>& broadcast)
{
#ifdef EMULE_HAVE_ED3K
    QObject::connect(&grabber, &ed3k::Ed3kLinkGrabber::changed, &grabber,
                     [broadcast, g = &grabber](const ed3k::Ed3kLinkGrabber::Delta& d) {
                         QCborMap m;
                         if (d.all) {
                             m = grabberToCbor(*g);
                             m.insert(QStringLiteral("all"), true);
                         } else {
                             QCborArray pkgs;
                             for (const quint32 id : d.packages)
                                 if (const auto* p = g->package(id))
                                     pkgs.append(grabberPackageToCbor(*p));
                             QCborArray links;
                             for (const quint32 id : d.links)
                                 if (const auto* k = g->link(id))
                                     links.append(grabberLinkToCbor(*k));
                             QCborArray rp;
                             for (const quint32 id : d.removedPackages)
                                 rp.append(qint64(id));
                             QCborArray rl;
                             for (const quint32 id : d.removedLinks)
                                 rl.append(qint64(id));
                             m = QCborMap{{QStringLiteral("packages"), pkgs},
                                          {QStringLiteral("links"), links},
                                          {QStringLiteral("removedPackages"), rp},
                                          {QStringLiteral("removedLinks"), rl},
                                          {QStringLiteral("crawling"), g->crawling()}};
                         }
                         IpcMessage msg(IpcMsgType::PushLinkGrabber, 0);
                         msg.append(m);
                         broadcast(msg);
                     });
    // a GrabLinks ask: the GUI that sent it asks which to add, as for a container
    QObject::connect(&grabber, &ed3k::Ed3kLinkGrabber::grabbed, &grabber,
                     [broadcast](quint64 token, const QString& source, const QList<ed3k::ResolverLink>& links,
                                 const QString& code) {
                         IpcMessage msg(IpcMsgType::PushHosterLinks, 0);
                         msg.append(qint64(0));
                         msg.append(linksToCbor(links));
                         msg.append(QCborMap{{QStringLiteral("token"), qint64(token)},
                                             {QStringLiteral("grab"), true},
                                             {QStringLiteral("source"), source},
                                             {QStringLiteral("code"), code}});
                         broadcast(msg);
                     });
#else
    Q_UNUSED(grabber) Q_UNUSED(broadcast)
#endif
}

QCborMap statusToCbor()
{
    QCborMap out;
#ifdef EMULE_HAVE_ED3K
    if (!s_join)
        return out;
#ifdef EMULE_HAVE_HOSTER_JD
    out.insert(QStringLiteral("compiled"), true);
#else
    out.insert(QStringLiteral("compiled"), false);
#endif
#ifdef EMULE_HAVE_LOCAL_OCR
    out.insert(QStringLiteral("localOcr"), true);   // Options shows its check box
#endif
    out.insert(QStringLiteral("enabled"), thePrefs.hosterDownloadsOn());
    // unfinished items still read from the temp dirs: {listed (-1: listing), read}
    if (s_join->metsLoading()) {
        QCborMap loading{{QStringLiteral("listed"), qint64(s_join->metsListed())},
                         {QStringLiteral("read"), qint64(s_join->metsRead())}};
        // the packages that may still get items; all of them when not known
        bool all = false;
        const QSet<quint32> ids = s_join->packagesLoading(&all);
        loading.insert(QStringLiteral("all"), all);
        QCborArray pkgs;
        for (const quint32 id : ids)
            pkgs.append(qint64(id));
        loading.insert(QStringLiteral("packages"), pkgs);
        out.insert(QStringLiteral("loading"), loading);
    }
    const Ed3kHosterPrefs h = thePrefs.ed3kHoster();
    out.insert(QStringLiteral("clipboard"), h.clipboard);
    out.insert(QStringLiteral("proxyBuy"), h.proxyBuy);
    out.insert(QStringLiteral("linkGrabber"), h.linkGrabber);
    out.insert(QStringLiteral("findOnEd3k"), h.findOnEd3k);
    out.insert(QStringLiteral("grabAll"), h.linkGrabber && h.grabAll);
    out.insert(QStringLiteral("deepCrawl"), s_grabber && s_grabber->canDeepCrawl());
    if (s_resolver)
        out.insert(QStringLiteral("resolver"), QCborMap{{QStringLiteral("available"), s_resolver->available()},
                                                        {QStringLiteral("reason"), s_resolver->unavailableReason()},
                                                        {QStringLiteral("description"), s_resolver->description()},
                                                        {QStringLiteral("version"), s_resolver->engineVersion()},
                                                        {QStringLiteral("pending"), s_resolver->pendingVersion()}});
    // every login's last check, also from an earlier run (no passwords)
    if (s_catalog) {
        QList<std::pair<QString, QString>> logins;
        for (const QList<Ed3kHosterAccount>* list : {&h.accounts, &h.debrid, &h.solvers})
            for (const Ed3kHosterAccount& a : *list)
                logins.append({a.host, a.user});
        s_catalog->keepAccounts(logins);
        // the solvers the resolver checked at its start
        const QList<ed3k::SolverAccountState> solvers = s_resolver ? s_resolver->solverStates()
                                                                   : QList<ed3k::SolverAccountState>{};
        for (const ed3k::SolverAccountState& st : solvers)
            if (st.valid || st.code == QLatin1StringView("login"))
                for (const Ed3kHosterAccount& a : std::as_const(h.solvers))
                    if (a.host == st.host)
                        s_catalog->noteAccount(a.host, a.user, storedCheck(st.valid, false, 0, -1, -1, st.balance,
                                                                           st.currency, -1), st.at);
        const auto debrid = s_join->debridSummaries();
        QCborArray accounts;
        for (const QList<Ed3kHosterAccount>* list : {&h.accounts, &h.debrid, &h.solvers})
            for (const Ed3kHosterAccount& a : *list) {
                QCborMap m = QCborMap::fromJsonObject(s_catalog->account(a.host, a.user));
                m.insert(QStringLiteral("host"), a.host);
                m.insert(QStringLiteral("user"), a.user);
                const auto check = s_join->loginCheck(a.host, a.user);
                if (check.checking)
                    m.insert(QStringLiteral("checking"), true);
                // a later one that got no answer: kept for this run only
                const auto failed = [&m](qint64 at, const QString& error) {
                    if (at < m.value(QStringLiteral("checked")).toInteger())
                        return;
                    m.insert(QStringLiteral("checked"), at);
                    m.insert(QStringLiteral("error"), error);
                };
                if (!check.error.isEmpty())
                    failed(check.at, check.error);
                if (list == &h.solvers)
                    for (const ed3k::SolverAccountState& st : solvers)
                        if (st.host == a.host && !st.valid && st.code != QLatin1StringView("login"))
                            failed(st.at, st.code);
                if (list == &h.debrid)
                    for (const auto& d : debrid)
                        if (d.known && d.host == a.host && d.user == a.user)
                            m.insert(QStringLiteral("working"), d.working);
                accounts.append(m);
            }
        out.insert(QStringLiteral("accounts"), accounts);
    }
#ifdef EMULE_HAVE_HOSTER_JD
    if (s_java) {
        QCborMap j{{QStringLiteral("state"), int(s_java->state())},
                   {QStringLiteral("error"), s_java->error()},
                   {QStringLiteral("progress"), s_java->progress()}};
        if (const auto rt = s_java->runtime()) {
            j.insert(QStringLiteral("path"), rt->java);
            j.insert(QStringLiteral("version"), rt->feature);
            j.insert(QStringLiteral("vendor"), rt->vendor);
        }
        out.insert(QStringLiteral("java"), j);
    }
#endif
#endif
    return out;
}

} // namespace eMule::Ed3kHosterBridge
