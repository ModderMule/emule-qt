/// @file Ed3kOwnSets.cpp
/// @brief The user's own ed3k sets — implementation.

#include "Ed3kOwnSets.h"
#include "Ed3kSetManifest.h"

#include "Ed3kNames.h"
#include "Ed3kPlumbing.h"
#include "Ed3kSealedOpener.h"
#include "Ed3kSession.h"
#include "Ed3kSets.h"
#include "Ed3kStore.h"

#include "files/SharedDirWatcher.h"
#include "utils/FileTypeFilter.h"
#include "utils/Log.h"
#include "utils/ShutdownFlag.h"
#include "utils/ArgStr.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QThreadPool>
#include <QRandomGenerator>
#include <QRegularExpression>

#include <algorithm>
#include <set>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

namespace {

const QString kStateFile = QStringLiteral("own-sets.json");
const QString kOwnDir = QStringLiteral("own-sets");
/// FileSet.id: 16 random bytes (a joint head and a paid scope take at most 16, file-set.md §5.1)
constexpr int kIdBytes = 16;
/// a seller's change (new offer) coalesced before a version goes out
constexpr int kOfferDelayMs = 1500;

QString hex(std::span<const std::uint8_t> b)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(b.data()), qsizetype(b.size())).toHex());
}

template <std::size_t N>
std::optional<std::array<std::uint8_t, N>> fromHex(const QString& text)
{
    const QByteArray b = QByteArray::fromHex(text.toLatin1());
    if (b.size() != qsizetype(N))
        return std::nullopt;
    std::array<std::uint8_t, N> out{};
    std::memcpy(out.data(), b.constData(), N);
    return out;
}

ffi::Bytes bytesOf(const QByteArray& b)
{
    ffi::Bytes out(std::size_t(b.size()));
    std::memcpy(out.data(), b.constData(), out.size());
    return out;
}

QByteArray qbytes(std::span<const std::byte> b)
{
    return QByteArray(reinterpret_cast<const char*>(b.data()), qsizetype(b.size()));
}

std::string utf8(const QString& s)
{
    const QByteArray b = s.toUtf8();
    return std::string(b.constData(), std::size_t(b.size()));
}

template <std::size_t N>
std::array<std::uint8_t, N> randomBytes()
{
    std::array<std::uint8_t, N> out{};
    for (auto& b : out)
        b = std::uint8_t(QRandomGenerator::system()->bounded(256));
    return out;
}

/// the set key file of a set id (hex): a secret
QString keyName(const QString& idHex)
{
    return idHex + QStringLiteral(".key");
}

QString secretName(const QString& idHex)
{
    return idHex + QStringLiteral(".secret");
}

/// this node's keys of multi-author-set.md: secrets in own-sets/
const QString kCoOwnerKey = QStringLiteral("coowner.key");
const QString kIssuerKey = QStringLiteral("issuer.key");
/// the text forms handed between users (local, not links of the spec)
const QString kCertPrefix = QStringLiteral("ed3kcert:");
const QString kGrantPrefix = QStringLiteral("ed3kgrant:");
/// multi-author-set.md §1.1: keys of a grant at most
constexpr int kGrantKeysMax = 8;

ffi::Bytes rawBytes(std::span<const std::byte> b)
{
    return ffi::Bytes(b.begin(), b.end());
}

/// `<prefix><base32>` → bytes; nullopt: not that form
std::optional<QByteArray> fromText(const QString& text, const QString& prefix)
{
    const QString t = text.trimmed();
    if (!t.startsWith(prefix, Qt::CaseInsensitive))
        return std::nullopt;
    return fromBase32(t.mid(prefix.size()));
}

QString toText(const QByteArray& b, const QString& prefix)
{
    return prefix + base32(std::span(reinterpret_cast<const std::uint8_t*>(b.constData()), std::size_t(b.size())));
}

QString keyText(const ffi::Key32& k)
{
    return base32(k);
}

} // namespace

/// A version being made: its members, their hashes, the key that seals new ones.
struct Ed3kOwnSets::Build {
    quint64 gen = 0;
    bool restore = false;
    bool changed = false;     ///< a member added, dropped or not carried
    bool again = false;       ///< another version asked meanwhile
    bool scanning = false;    ///< its files walked on a worker, no members yet
    bool keepOnly = false;    ///< a fixed set published before: its manifest again, whatever the files are
    std::vector<Member> members;
    std::vector<bool> carried;
    std::vector<std::optional<FileHash>> hashes;
    std::size_t next = 0;
    std::optional<std::uint64_t> epoch;   ///< paid: the epoch new members are sealed in
    std::unique_ptr<Secret> kData;        ///< paid or hidden: seals new members
    QString sealing;                      ///< the .tmp being sealed
};

Ed3kOwnSets::Ed3kOwnSets(Ed3kSession& session, const QString& configDir, QObject* parent)
    : Ed3kJoinBase(session, configDir, QStringLiteral("ownsets"), parent)
    , m_sealer(std::make_unique<Ed3kSealedSealer>())
{
    m_offerTimer.setSingleShot(true);
    connect(&m_offerTimer, &QTimer::timeout, this, &Ed3kOwnSets::checkOffers);
    load();
    if (m_session.isRunning())
        start();
}

Ed3kOwnSets::~Ed3kOwnSets()
{
    // its worker thread first, before the sets go
    delete m_watcher;
    m_watcher = nullptr;
}

void Ed3kOwnSets::start()
{
    if (m_started)
        return;
    beginStart();
    // every published set again: the version kept when nothing changed (its head re-signed)
    for (auto& [id, s] : m_sets)
        if (s.published || (s.kind == Kind::Paid && !s.scope.isEmpty() && s.seq == 0))
            startBuild(s, true);
    updateWatch();
}

void Ed3kOwnSets::stop()
{
    if (!m_started)
        return;
    m_offerTimer.stop();
    m_scanOf.clear();   // folder scans on a worker: dropped
    m_builds.clear();
    // half-sealed members: their .part goes with the sealer (made again for the next start)
    m_sealer = std::make_unique<Ed3kSealedSealer>();
    closeAll();
    m_serve.clear();
    m_serveOf.clear();
    for (auto& [id, s] : m_sets)
        s.manifest.reset();
    updateWatch();
}

void Ed3kOwnSets::setWatchFolders(bool on)
{
    if (m_watch == on)
        return;
    m_watch = on;
    logEd3k(QStringLiteral("ed3k: own set folders %1").arg(on ? QStringLiteral("watched") : QStringLiteral("not watched")));
    updateWatch();
    // what changed while not watched
    if (on && m_started)
        onFolderChanged(QString());
}

void Ed3kOwnSets::setWatchTimings(int settleMs, int maxHoldMs)
{
    m_watchSettleMs = settleMs;
    m_watchMaxHoldMs = maxHoldMs;
    if (m_watcher)
        m_watcher->setTimings(settleMs, maxHoldMs, m_watcher->pollInterval());
}

QStringList Ed3kOwnSets::watchedDirs() const
{
    return m_watcher ? m_watcher->roots() : QStringList{};
}

void Ed3kOwnSets::setSeller(Ed3kPaidSeller* seller)
{
    if (m_seller)
        disconnect(m_seller, nullptr, this, nullptr);
    m_seller = seller;
    if (m_seller)
        connect(m_seller, &Ed3kPaidSeller::changed, this, &Ed3kOwnSets::onSellerChanged);
}

std::expected<QString, QString> Ed3kOwnSets::create(const QString& title, const QString& folder, const QStringList& files, Kind kind,
                                                    const QStringList& exts, bool fixed)
{
    if (!m_started || !m_session.isRunning())
        return std::unexpected(tr("ed3k is not running."));
    if (kind != Kind::Open && kind != Kind::Hidden && kind != Kind::Paid)
        return std::unexpected(tr("Unknown kind of set."));
    if (kind == Kind::Paid && !m_seller)
        return std::unexpected(tr("Selling is not available."));
    Set s;
    s.folder = folder.isEmpty() ? QString() : QDir(folder).absolutePath();
    for (const QString& f : files)
        s.files << QFileInfo(f).absoluteFilePath();
    if (!s.folder.isEmpty() && !QFileInfo(s.folder).isDir())
        return std::unexpected(tr("The folder is not there."));
    if (scan(s).empty())
        return std::unexpected(tr("There are no files to publish."));
    s.title = title.trimmed();
    if (s.title.isEmpty())
        s.title = s.folder.isEmpty() ? QFileInfo(s.files.value(0)).completeBaseName() : QFileInfo(s.folder).fileName();
    s.kind = kind;
    s.exts = normalizeFileTypes(exts);
    s.fixed = fixed && kind == Kind::Open;
    s.created = m_session.now().unixS;
    const auto id = randomBytes<kIdBytes>();
    s.id = QByteArray(reinterpret_cast<const char*>(id.data()), kIdBytes);
    const QString idHex = QString::fromLatin1(s.id.toHex());
    QDir().mkpath(ownDir());
    // the set key (and a hidden set's link secret): secrets, owner-only, never logged
    auto seed = loadOrCreateSecret(ownDir(), keyName(idHex), {});
    if (!seed)
        return std::unexpected(tr("The key of the set could not be made."));
    wipe(std::span<std::uint8_t>{*seed});
    if (kind == Kind::Hidden) {
        auto secret = loadOrCreateSecret(ownDir(), secretName(idHex), {});
        if (!secret) {
            QFile::remove(QDir(ownDir()).filePath(keyName(idHex)));
            return std::unexpected(tr("The key of the set could not be made."));
        }
        wipe(std::span<std::uint8_t>{*secret});
    }
    auto [it, inserted] = m_sets.emplace(s.id, std::move(s));
    logEd3k(QStringLiteral("ed3k: own set %1 created (%2)").arg(idHex, it->second.title));
    save();
    // a paid one goes out once sold (sell())
    if (kind != Kind::Paid)
        startBuild(it->second, false);
    markChanged();
    return idHex;
}

std::expected<void, QString> Ed3kOwnSets::publishNewVersion(const QString& id)
{
    Set* s = find(id);
    if (!s)
        return std::unexpected(tr("This set is not yours."));
    if (!m_started)
        return std::unexpected(tr("ed3k is not running."));
    if (s->kind == Kind::Paid && s->scope.isEmpty())
        return std::unexpected(tr("A paid set goes out once it is sold."));
    // a fixed one goes out again as it was (files put back are shared again)
    startBuild(*s, false);
    markChanged();
    return {};
}

std::expected<void, QString> Ed3kOwnSets::retitle(const QString& id, const QString& title)
{
    Set* s = find(id);
    if (!s)
        return std::unexpected(tr("This set is not yours."));
    if (const QString no = fixedRefusal(*s); !no.isEmpty())
        return std::unexpected(no);
    if (title.trimmed().isEmpty())
        return std::unexpected(tr("The set needs a title."));
    s->title = title.trimmed();
    save();
    if (s->published)
        return publishNewVersion(id);
    markChanged();
    return {};
}

std::expected<void, QString> Ed3kOwnSets::setExts(const QString& id, const QStringList& exts)
{
    Set* s = find(id);
    if (!s)
        return std::unexpected(tr("This set is not yours."));
    if (const QString no = fixedRefusal(*s); !no.isEmpty())
        return std::unexpected(no);
    const QStringList norm = normalizeFileTypes(exts);
    if (norm == s->exts)
        return {};
    s->exts = norm;
    save();
    // not running: the version made at the next start carries them (the kept one differs)
    if (s->published && m_started)
        return publishNewVersion(id);
    markChanged();
    return {};
}

std::expected<void, QString> Ed3kOwnSets::unpublish(const QString& id)
{
    Set* s = find(id);
    if (!s)
        return std::unexpected(tr("This set is not yours."));
    m_builds.erase(ownerOf(s->id));
    if (auto* e = m_session.engine(); e && s->manifest) {
        // file-set.md: no keywords, MEMBER records nor head stored again; what Kad holds runs out
        // was: if (auto r = e->setUnpublish(m_session.now(), *s->manifest); !r && r.error() != ffi::Error::NotFound)
        if (auto r = e->setUnpublish(m_session.now(), *s->manifest, s->key.value_or(ffi::KeyKind::Node));
            !r && r.error() != ffi::Error::NotFound && r.error() != ffi::Error::State)
            logWarning(QStringLiteral("set %1 not unpublished (error %2)").arg(id, errorName(r.error())));
    }
    unshareSet(*s);
    s->published = false;
    s->head.reset();
    logEd3k(QStringLiteral("ed3k: own set %1 unpublished").arg(id));
    updateWatch();
    save();
    pumpSession();
    markChanged();
    return {};
}

std::expected<QString, QString> Ed3kOwnSets::sell(const QString& id, const Ed3kPaidSeller::Terms& terms)
{
    Set* s = find(id);
    if (!s)
        return std::unexpected(tr("This set is not yours."));
    if (!m_seller)
        return std::unexpected(tr("Selling is not available."));
    if (s->kind == Kind::Hidden)
        // ToDo: a paid hidden set (subscription.md §8.3, kind 3) is not offered
        return std::unexpected(tr("A hidden set cannot be sold."));
    if (!s->scope.isEmpty() && m_seller->info(s->scope))
        return m_seller->setTerms(s->scope, terms);
    auto seed = keyOf(*s);
    if (!seed)
        return std::unexpected(tr("The key of the set is missing."));
    // the set key is the publisher (subscription.md §2: scope = kind 2, key, FileSet.id)
    auto scope = m_seller->sell(Ed3kPaidSeller::Kind::Set, *seed, s->id, s->title, terms);
    wipe(std::span<std::uint8_t>{*seed});
    if (!scope)
        return std::unexpected(scope.error());
    s->scope = *scope;
    s->kind = Kind::Paid;
    save();
    // §8.1: the next version seals every member with the epoch of now
    startBuild(*s, false);
    markChanged();
    return *scope;
}

std::expected<void, QString> Ed3kOwnSets::shareUnderKey(const QString& id, ffi::KeyKind key)
{
    Set* s = find(id);
    if (!s)
        return std::unexpected(tr("This set is not yours."));
    if (!m_started)
        return std::unexpected(tr("ed3k is not running."));
    if (key == ffi::KeyKind::Anon && !m_session.hide().hiding())
        return std::unexpected(tr("Hiding is off: nothing is shared under the anonymous key."));
    s->offerKey.reset();
    if (s->key == key) {
        startBuild(*s, false);
        markChanged();
        return {};
    }
    // §1: never under both keys: a file of the other key held elsewhere stays there
    const auto heldElsewhere = [&](const ffi::Root& root) {
        if (m_heldElsewhere && m_heldElsewhere(root))
            return true;
        return std::ranges::any_of(m_sets, [&](const auto& kv) {
            return kv.first != s->id && std::ranges::any_of(kv.second.members, [&](const Member& o) { return o.root == root; });
        });
    };
    for (const Member& m : s->members) {
        const auto held = m_session.hide().keyOf(m.root);
        if (held && *held != key && heldElsewhere(m.root)) {
            logEd3kWarning(QStringLiteral("ed3k: own set %1 not moved to the %2 key: a file is held elsewhere under the other key")
                               .arg(id, Ed3kHide::keyName(key)));
            return std::unexpected(tr("Some files of this set are shared under the node key, others under the anonymous key. A set lists "
                                      "files of one key only: move them to one key in Shared Files first."));
        }
    }
    m_builds.erase(ownerOf(s->id));
    // taken back under the old key: its head and records end there
    if (auto* e = m_session.engine(); e && s->manifest && s->key)
        (void)e->setUnpublish(m_session.now(), *s->manifest, *s->key);
    // its members' records too: published under the old key they stay held there (fileKey)
    for (const Member& m : s->members)
        unpublishShared(m.root, m.sealedPath.isEmpty() ? ffi::Publish::Both : ffi::Publish::Source);
    unshareSet(*s);
    s->head.reset();
    s->key = key;
    // its files move along (closed above under the old key; versionKey finds them under the new)
    for (const Member& m : s->members)
        m_session.hide().record(m.root, key);
    logEd3k(QStringLiteral("ed3k: own set %1 moves to the %2 key").arg(id, Ed3kHide::keyName(key)));
    save();
    startBuild(*s, false);
    markChanged();
    return {};
}

// -- several authors (multi-author-set.md) ------------------------------------

std::expected<QString, QString> Ed3kOwnSets::createPart(const QString& setLink, const QString& title, const QString& folder,
                                                        const QStringList& files, const QString& cert)
{
    if (!m_started || !m_session.isRunning())
        return std::unexpected(tr("ed3k is not running."));
    const auto of = Ed3kSets::openSetOf(setLink);
    if (!of)
        return std::unexpected(tr("This is no link of an open ed3k set."));
    Set s;
    s.kind = Kind::Part;
    s.partOwner = of->first;
    s.partSetId = of->second;
    s.folder = folder.isEmpty() ? QString() : QDir(folder).absolutePath();
    for (const QString& f : files)
        s.files << QFileInfo(f).absoluteFilePath();
    if (!s.folder.isEmpty() && !QFileInfo(s.folder).isDir())
        return std::unexpected(tr("The folder is not there."));
    if (scan(s).empty())
        return std::unexpected(tr("There are no files to publish."));
    s.title = title.trimmed();
    if (s.title.isEmpty())
        s.title = s.folder.isEmpty() ? QFileInfo(s.files.value(0)).completeBaseName() : QFileInfo(s.folder).fileName();
    s.created = m_session.now().unixS;
    const auto id = randomBytes<kIdBytes>();
    s.id = QByteArray(reinterpret_cast<const char*>(id.data()), kIdBytes);
    const QString idHex = QString::fromLatin1(s.id.toHex());
    QDir().mkpath(ownDir());
    // §3.3: a key made for this part (the node key would tie it to the node): a secret
    auto seed = loadOrCreateSecret(ownDir(), keyName(idHex), {});
    if (!seed)
        return std::unexpected(tr("The key of the set could not be made."));
    const auto author = ffi::keyPublic(*seed);
    wipe(std::span<std::uint8_t>{*seed});
    if (!cert.trimmed().isEmpty()) {
        const auto raw = fromText(cert, kCertPrefix);
        const auto read = raw && author ? ffi::setCertRead(spanOf(*raw), *author, m_session.now().unixS)
                                        : ffi::Result<ffi::SetCert>(std::unexpected(ffi::Error::Malformed));
        if (!read) {
            QFile::remove(QDir(ownDir()).filePath(keyName(idHex)));
            return std::unexpected(tr("The certificate is not valid for this part's key."));
        }
        s.cert = *raw;
    }
    auto [it, inserted] = m_sets.emplace(s.id, std::move(s));
    logEd3k(QStringLiteral("ed3k: own part %1 created (%2)").arg(idHex, it->second.title));
    save();
    startBuild(it->second, false);
    markChanged();
    return idHex;
}

std::expected<void, QString> Ed3kOwnSets::setPartCert(const QString& id, const QString& cert)
{
    Set* s = find(id);
    if (!s || s->kind != Kind::Part)
        return std::unexpected(tr("This is no part of yours."));
    QByteArray raw;
    if (!cert.trimmed().isEmpty()) {
        const auto parsed = fromText(cert, kCertPrefix);
        const auto author = publicKeyOf(*s);
        if (!parsed || !author || !ffi::setCertRead(spanOf(*parsed), *author, m_session.now().unixS))
            return std::unexpected(tr("The certificate is not valid for this part's key."));
        raw = *parsed;
    }
    if (raw == s->cert)
        return {};
    s->cert = raw;
    s->newVersionDue = true;
    save();
    if (s->published && m_started)
        return publishNewVersion(id);
    markChanged();
    return {};
}

std::expected<void, QString> Ed3kOwnSets::setOpen(const QString& id, const std::optional<OpenRules>& rules)
{
    Set* s = find(id);
    if (!s)
        return std::unexpected(tr("This set is not yours."));
    if (const QString no = fixedRefusal(*s); !no.isEmpty())
        return std::unexpected(no);
    // multi-author-set.md §7: parts of a hidden set are not defined; a part holds files only
    if (s->kind == Kind::Hidden || s->kind == Kind::Part)
        return std::unexpected(tr("Only an open or paid set takes parts of others."));
    if (rules && rules->dir.trimmed().isEmpty())
        return std::unexpected(tr("The folder of the parts needs a name."));
    s->open = rules;
    if (s->open)
        s->open->dir = s->open->dir.trimmed().replace(QLatin1Char('\\'), QLatin1Char('/')).remove(QRegularExpression(QStringLiteral("^/+|/+$")));
    s->newVersionDue = true;
    save();
    if (s->published && m_started)
        return publishNewVersion(id);
    markChanged();
    return {};
}

std::expected<void, QString> Ed3kOwnSets::addMount(const QString& id, const QString& path, const QString& setLink, std::uint64_t maxSize,
                                                   std::uint32_t maxFiles)
{
    Set* s = find(id);
    if (!s)
        return std::unexpected(tr("This set is not yours."));
    if (const QString no = fixedRefusal(*s); !no.isEmpty())
        return std::unexpected(no);
    if (s->kind == Kind::Hidden || s->kind == Kind::Part)
        return std::unexpected(tr("Only an open or paid set hands folders to others."));
    const auto of = Ed3kSets::openSetOf(setLink);
    if (!of)
        return std::unexpected(tr("This is no link of an open ed3k set."));
    // "music\live" typed on Windows: set paths use '/'
    const QString p = QString(path).trimmed().replace(QLatin1Char('\\'), QLatin1Char('/')).remove(QRegularExpression(QStringLiteral("^/+|/+$")));
    if (p.isEmpty())
        return std::unexpected(tr("The folder needs a name."));
    // §2: root MUST name a version: one of the sets followed here
    if (!m_heldVersion || !m_heldVersion(of->first, of->second))
        return std::unexpected(tr("Download that set first (Download ed3k Set): a folder is handed over with a version of it."));
    std::erase_if(s->mounts, [&](const MountRule& m) { return m.path == p; });
    s->mounts.push_back(MountRule{p, of->first, of->second, maxSize, maxFiles});
    s->newVersionDue = true;
    save();
    if (s->published && m_started)
        return publishNewVersion(id);
    markChanged();
    return {};
}

std::expected<void, QString> Ed3kOwnSets::removeMount(const QString& id, const QString& path)
{
    Set* s = find(id);
    if (!s)
        return std::unexpected(tr("This set is not yours."));
    if (std::erase_if(s->mounts, [&](const MountRule& m) { return m.path == path; }) == 0)
        return {};
    s->newVersionDue = true;
    save();
    if (s->published && m_started)
        return publishNewVersion(id);
    markChanged();
    return {};
}

std::expected<void, QString> Ed3kOwnSets::setCoOwners(const QString& id, const QStringList& keys)
{
    Set* s = find(id);
    if (!s)
        return std::unexpected(tr("This set is not yours."));
    if (const QString no = fixedRefusal(*s); !no.isEmpty())
        return std::unexpected(no);
    if (s->kind != Kind::Open)
        return std::unexpected(tr("Only an open set has co-owners."));
    const auto own = publicKeyOf(*s);
    const auto owner = ownerKeyOf(*s);
    if (!own || !owner || *own != *owner)
        return std::unexpected(tr("Only the owner of the set chooses its co-owners."));
    // §1.1: this node's key first (it keeps publishing), no two equal, at most 8
    std::vector<ffi::Key32> list{*own};
    for (const QString& k : keys) {
        const auto key = Ed3kNames::keyFromText(k);
        if (!key)
            return std::unexpected(tr("\"%1\" is no key.").arg(k.trimmed()));
        if (std::ranges::find(list, *key) == list.end())
            list.push_back(*key);
    }
    if (list.size() > std::size_t(kGrantKeysMax))
        return std::unexpected(tr("A set has at most %1 co-owners.").arg(kGrantKeysMax - 1));
    // one author, never a grant: nothing to sign
    if (list.size() == 1 && s->grant.isEmpty())
        return {};
    std::uint64_t number = 1;
    if (!s->grant.isEmpty())
        if (const auto g = ffi::setGrantRead(spanOf(s->grant)))
            number = g->number + 1;
    auto seed = keyOf(*s);
    if (!seed)
        return std::unexpected(tr("The key of the set is missing."));
    const Secret key(*seed);
    wipe(std::span<std::uint8_t>{*seed});
    // required 1: every co-owner publishes alone (more: ToDo in the header)
    auto grant = ffi::setGrantSign(key.expose(), rawBytes(spanOf(s->id)), number, list, 1);
    if (!grant)
        return std::unexpected(tr("The grant could not be signed (error %1).").arg(errorName(grant.error())));
    s->grant = qbytes(grant->bytes());
    s->newVersionDue = true;
    logEd3k(QStringLiteral("ed3k: own set %1 has %2 co-owner(s), grant %3").arg(id).arg(list.size() - 1).arg(number));
    save();
    if (s->published && m_started)
        return publishNewVersion(id);
    markChanged();
    return {};
}

std::expected<QString, QString> Ed3kOwnSets::coOwnerInvite(const QString& id) const
{
    const Set* s = find(id);
    if (!s)
        return std::unexpected(tr("This set is not yours."));
    if (s->grant.isEmpty())
        return std::unexpected(tr("The set has no co-owners."));
    return toText(s->grant, kGrantPrefix);
}

std::expected<QString, QString> Ed3kOwnSets::joinCoOwner(const QString& invite, const QString& title, const QString& folder,
                                                         const QStringList& files)
{
    if (!m_started || !m_session.isRunning())
        return std::unexpected(tr("ed3k is not running."));
    const auto raw = fromText(invite, kGrantPrefix);
    const auto grant = raw ? ffi::setGrantRead(spanOf(*raw)) : ffi::Result<ffi::SetGrant>(std::unexpected(ffi::Error::Malformed));
    if (!grant)
        return std::unexpected(tr("This is no invitation to be a co-owner."));
    auto seed = nodeKey(kCoOwnerKey);
    if (!seed)
        return std::unexpected(tr("The co-owner key could not be made."));
    const auto mine = ffi::keyPublic(*seed);
    if (!mine || std::ranges::find(grant->keys, *mine) == grant->keys.end()) {
        wipe(std::span<std::uint8_t>{*seed});
        return std::unexpected(tr("The invitation does not name this node's co-owner key."));
    }
    Set s;
    s.id = QByteArray(reinterpret_cast<const char*>(grant->id.data()), qsizetype(grant->id.size()));
    if (s.id.size() != kIdBytes || m_sets.contains(s.id)) {
        wipe(std::span<std::uint8_t>{*seed});
        return std::unexpected(s.id.size() != kIdBytes ? tr("This set cannot be joined here (its id is not 16 bytes).")
                                                       : tr("This set is here already."));
    }
    s.kind = Kind::Open;
    s.grant = *raw;
    s.folder = folder.isEmpty() ? QString() : QDir(folder).absolutePath();
    for (const QString& f : files)
        s.files << QFileInfo(f).absoluteFilePath();
    if (!s.folder.isEmpty() && !QFileInfo(s.folder).isDir()) {
        wipe(std::span<std::uint8_t>{*seed});
        return std::unexpected(tr("The folder is not there."));
    }
    s.title = title.trimmed().isEmpty() ? (s.folder.isEmpty() ? QFileInfo(s.files.value(0)).completeBaseName() : QFileInfo(s.folder).fileName())
                                        : title.trimmed();
    s.created = m_session.now().unixS;
    const QString idHex = QString::fromLatin1(s.id.toHex());
    QDir().mkpath(ownDir());
    // the set's key file holds this node's co-owner key (a secret)
    const bool kept = replaceSecret(ownDir(), keyName(idHex), *seed);
    wipe(std::span<std::uint8_t>{*seed});
    if (!kept)
        return std::unexpected(tr("The key of the set could not be made."));
    auto [it, inserted] = m_sets.emplace(s.id, std::move(s));
    logEd3k(QStringLiteral("ed3k: joined set %1 as a co-owner (%2)").arg(idHex, it->second.title));
    save();
    startBuild(it->second, false);
    markChanged();
    return idHex;
}

QString Ed3kOwnSets::coOwnerKey()
{
    auto seed = nodeKey(kCoOwnerKey);
    if (!seed)
        return {};
    const auto key = ffi::keyPublic(*seed);
    wipe(std::span<std::uint8_t>{*seed});
    return key ? keyText(*key) : QString();
}

QString Ed3kOwnSets::issuerKey()
{
    auto seed = nodeKey(kIssuerKey);
    if (!seed)
        return {};
    const auto key = ffi::keyPublic(*seed);
    wipe(std::span<std::uint8_t>{*seed});
    return key ? keyText(*key) : QString();
}

std::expected<QString, QString> Ed3kOwnSets::issueCert(const QString& authorKey, const QString& name, int days)
{
    const auto author = Ed3kNames::keyFromText(authorKey);
    if (!author)
        return std::unexpected(tr("The author key is no key."));
    const QByteArray n = name.trimmed().toUtf8();
    if (n.isEmpty() || n.size() > 64)
        return std::unexpected(tr("The name needs 1 to 64 bytes."));
    auto seed = nodeKey(kIssuerKey);
    if (!seed)
        return std::unexpected(tr("The issuer key could not be made."));
    const Secret key(*seed);
    wipe(std::span<std::uint8_t>{*seed});
    const std::uint64_t expires = days > 0 ? m_session.now().unixS + std::uint64_t(days) * 86400 : 0;
    auto cert = ffi::setCertSign(key.expose(), *author, std::string_view(n.constData(), std::size_t(n.size())), expires);
    if (!cert)
        return std::unexpected(tr("The certificate could not be signed (error %1).").arg(errorName(cert.error())));
    logEd3k(QStringLiteral("ed3k: certificate issued for \"%1\"").arg(name.trimmed()));
    return toText(qbytes(cert->bytes()), kCertPrefix);
}

Ed3kOwnSets::PostAuthor Ed3kOwnSets::postAuthor(const ffi::Key32& owner, const QByteArray& setId) const
{
    PostAuthor a;
    if (!m_started || !m_session.isRunning()) {
        a.canPost = false;
        a.why = QStringLiteral("ed3k is not running");
        return a;
    }
    const auto it = std::ranges::find_if(m_sets, [&](const auto& kv) {
        return kv.second.kind == Kind::Part && kv.second.partOwner == owner && kv.second.partSetId == setId;
    });
    if (it == m_sets.end())
        return a;   // a new part, its key made at the first post (§6.6)
    const Set& s = it->second;
    a.partId = QString::fromLatin1(s.id.toHex());
    a.key = publicKeyOf(s);
    if (a.key)
        a.keyText = keyText(*a.key);
    a.nextSeq = s.seq + 1;
    for (const Member& m : s.members)
        a.files[m.path] = m.size;
    if (!s.cert.isEmpty() && a.key)
        if (const auto c = ffi::setCertRead(spanOf(s.cert), *a.key, m_session.now().unixS)) {
            a.issuer = c->issuer;
            a.certName = QString::fromStdString(c->name);
        }
    if (s.folder.isEmpty()) {
        a.canPost = false;
        a.why = QStringLiteral("the part here is a list of files, not a folder");
    }
    return a;
}

std::expected<QString, QString> Ed3kOwnSets::post(const ffi::Key32& owner, const QByteArray& setId, const QString& title,
                                                  const std::vector<std::pair<QString, QByteArray>>& files)
{
    const PostAuthor a = postAuthor(owner, setId);
    if (!a.canPost)
        return std::unexpected(tr("The post cannot be published: %1.").arg(a.why));
    if (files.empty())
        return std::unexpected(tr("There are no files to publish."));
    // the part's folder; a new part: one of its own below own-sets/posts
    QString folder;
    if (!a.partId.isEmpty()) {
        const Set* s = find(a.partId);
        folder = s ? s->folder : QString();
    } else {
        // a local name only: owner and id hashed
        const QByteArray h = QCryptographicHash::hash(QByteArray(Ed3kNames::toBytes(owner) + setId), QCryptographicHash::Sha256);
        folder = QDir(ownDir()).filePath(QStringLiteral("posts/") + QString::fromLatin1(h.toHex().left(32)));
    }
    if (folder.isEmpty())
        return std::unexpected(tr("The part has no folder."));
    const QDir dir(folder);
    if (!dir.mkpath(QStringLiteral(".")))
        return std::unexpected(tr("The folder %1 cannot be made.").arg(folder));
    const QString root = QDir::cleanPath(dir.absolutePath()) + QLatin1Char('/');
    for (const auto& [path, data] : files) {
        // checked by the core already (file-set.md §2.2); never outside the folder
        const QString target = QDir::cleanPath(dir.absoluteFilePath(path));
        if (!target.startsWith(root) || path.startsWith(QLatin1Char('.')) || path.contains(QLatin1String("/.")))
            return std::unexpected(tr("The path %1 is not allowed.").arg(path));
        QDir().mkpath(QFileInfo(target).absolutePath());
        QFile f(target);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) || f.write(data) != data.size())
            return std::unexpected(tr("%1 could not be written.").arg(target));
    }
    logEd3k(QStringLiteral("ed3k: a post of %1 file(s) for a website goes into %2").arg(files.size()).arg(folder));
    if (!a.partId.isEmpty()) {
        if (auto ok = publishNewVersion(a.partId); !ok)
            return std::unexpected(ok.error());
        return a.partId;
    }
    return createPart(Ed3kSets::setLink(owner, setId), title, folder, {});
}

bool Ed3kOwnSets::has(const QString& id) const
{
    return find(id) != nullptr;
}

std::vector<Ed3kOwnSets::Info> Ed3kOwnSets::list() const
{
    std::vector<Info> out;
    out.reserve(m_sets.size());
    for (const auto& [id, s] : m_sets)
        out.push_back(infoOf(s));
    return out;
}

std::optional<Ed3kOwnSets::Info> Ed3kOwnSets::info(const QString& id) const
{
    const Set* s = find(id);
    if (!s)
        return std::nullopt;
    return infoOf(*s);
}

QString Ed3kOwnSets::linkOf(const QString& id) const
{
    const Set* s = find(id);
    if (!s)
        return {};
    if (s->kind == Kind::Hidden)
        return hiddenLink(*s);
    // a part: the set it belongs to (it has no link of its own, multi-author-set.md §3.3)
    if (s->kind == Kind::Part)
        return s->partOwner ? Ed3kSets::setLink(*s->partOwner, s->partSetId) : QString();
    // was: auto seed = keyOf(*s); ... ffi::keyPublic(*seed)
    const auto key = ownerKeyOf(*s);
    if (!key)
        return {};
    // a fixed set: its one version pinned, so nothing until that is published
    if (s->fixed)
        return s->pin ? Ed3kSets::pinnedLink(*key, s->id, *s->pin, s->pinSize, s->title) : QString();
    return Ed3kSets::setLink(*key, s->id, s->title);
}

std::expected<std::pair<QString, QByteArray>, QString> Ed3kOwnSets::fileOf(const QString& id) const
{
    const Set* s = find(id);
    if (!s)
        return std::unexpected(tr("This set is not yours."));
    if (s->kind != Kind::Open)
        return std::unexpected(tr("Only an open folder can be saved as a file."));
    QByteArray file = s->seq > 0 ? readBlob(QDir(ownDir()).filePath(QString::fromLatin1(s->id.toHex()) + QStringLiteral(".manifest")))
                                 : QByteArray();
    if (file.isEmpty())
        return std::unexpected(tr("The folder is not published yet."));
    return std::pair{safeName(s->title, QStringLiteral("set")) + QStringLiteral(".ed3kset"), std::move(file)};
}

std::optional<ffi::Topic> Ed3kOwnSets::headOf(const QString& id) const
{
    const Set* s = find(id);
    return s ? s->head : std::nullopt;
}

std::optional<ffi::Root> Ed3kOwnSets::manifestOf(const QString& id) const
{
    const Set* s = find(id);
    return s ? s->manifest : std::nullopt;
}

QString Ed3kOwnSets::statePath() const
{
    return QDir(stateDir(m_configDir)).filePath(kStateFile);
}

QString Ed3kOwnSets::setDir(const QString& id) const
{
    return QDir(ownDir()).filePath(id);
}

// -- Ed3kJoinBase ------------------------------------------------------------

std::vector<std::uint64_t> Ed3kOwnSets::wantedBlocks(const Download& d) const
{
    Q_UNUSED(d)
    return {};   // nothing downloaded here
}

void Ed3kOwnSets::onFileBlock(const Download& d, const ffi::event::Block& b)
{
    Q_UNUSED(d) Q_UNUSED(b)
}

void Ed3kOwnSets::onBlobFetched(const QString& owner, int member, const ffi::Root& root, const QByteArray& data)
{
    Q_UNUSED(owner) Q_UNUSED(member) Q_UNUSED(root) Q_UNUSED(data)
}

std::optional<Ed3kJoinBase::FileRead> Ed3kOwnSets::sharedRead(const Shared& s, std::uint64_t offset, std::uint32_t len) const
{
    const auto it = m_serve.find(s.member);
    if (it == m_serve.end() || len == 0)
        return std::nullopt;
    return FileRead{it->second.first, offset, len, qint64(it->second.second), -1};
}

Ed3kJoinBase::GoneCheck Ed3kOwnSets::goneCheck(const Shared& s) const
{
    const auto it = m_serve.find(s.member);
    return it == m_serve.end() ? GoneCheck{true, {}} : GoneCheck{false, {it->second.first}};
}

bool Ed3kOwnSets::hasOwner(const QString& owner) const
{
    return std::ranges::any_of(m_sets, [&](const auto& kv) { return ownerOf(kv.first) == owner; });
}

void Ed3kOwnSets::saveOwner(const QString& owner)
{
    Q_UNUSED(owner)
    save();
}

bool Ed3kOwnSets::keepsKey(const ffi::Root& root) const
{
    return Ed3kJoinBase::keepsKey(root) || std::ranges::any_of(m_sets, [&](const auto& kv) {
        return kv.second.key == ffi::KeyKind::Anon
            && std::ranges::any_of(kv.second.members, [&](const Member& m) { return m.root == root; });
    });
}

void Ed3kOwnSets::onHideChanged(bool hiding)
{
    for (auto& [id, s] : m_sets) {
        if (s.key != ffi::KeyKind::Anon)
            continue;
        if (!hiding) {
            // the anonymous node ended with its shares and heads (the base forgot them)
            m_builds.erase(ownerOf(s.id));
            s.manifest.reset();
            s.head.reset();
        } else if (s.published && !m_builds.contains(ownerOf(s.id))) {
            // back under the anonymous key: the version kept, published again
            startBuild(s, true);
        }
    }
    markChanged();
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void Ed3kOwnSets::onSellerChanged()
{
    markChanged();   // sold, stopped
    m_offerTimer.start(kOfferDelayMs);
}

void Ed3kOwnSets::checkOffers()
{
    if (!m_started || !m_seller)
        return;
    // a newer offer (terms, a stop, a new season): FileSet.offer of a new version (§8.2)
    for (auto& [id, s] : m_sets) {
        if (s.kind != Kind::Paid || s.scope.isEmpty() || !s.published || m_builds.contains(ownerOf(s.id)))
            continue;
        const QByteArray offer = m_seller->offerOf(s.scope);
        if (!offer.isEmpty() && offer != s.offer)
            startBuild(s, false);
    }
}

void Ed3kOwnSets::startBuild(Set& s, bool restore)
{
    const QString owner = ownerOf(s.id);
    if (const auto it = m_builds.find(owner); it != m_builds.end()) {
        it->second->again = true;
        return;
    }
    if (!m_started)
        return;
    // folder walk + a stat per file on a worker (a NAS set stalled the core here); the
    // placeholder makes a second ask "again" and shows the set as building
    static quint64 gens = 0;
    auto b = std::make_unique<Build>();
    b->gen = ++gens;
    b->scanning = true;
    const quint64 gen = b->gen;
    m_builds[owner] = std::move(b);
    markChanged();
    QPointer<Ed3kOwnSets> self(this);
    QThreadPool::globalInstance()->start([self, owner, gen, restore, folder = s.folder, list = s.files] {
        auto files = statFiles(folder, list);
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, owner, gen, restore, files = std::move(files)]() mutable {
            // a stop, a delete or a hide change dropped it
            if (!self)
                return;
            const auto it = self->m_builds.find(owner);
            if (it == self->m_builds.end() || it->second->gen != gen || !it->second->scanning)
                return;
            Set* s = self->findOwner(owner);
            if (!s) {
                self->m_builds.erase(it);
                return;
            }
            self->buildFrom(*s, restore, std::move(files));
        }, Qt::QueuedConnection);
    });
}

void Ed3kOwnSets::buildFrom(Set& s, bool restore, std::vector<ScannedFile> files)
{
    const QString owner = ownerOf(s.id);
    const auto bit = m_builds.find(owner);
    if (bit == m_builds.end())
        return;
    // no version: the placeholder goes; an ask meanwhile tries once more
    const auto fail = [&](const QString& error) {
        const bool again = bit->second->again;
        m_builds.erase(bit);
        s.error = error;
        emit versionDone(QString::fromLatin1(s.id.toHex()), s.seq, false);
        markChanged();
        if (again)
            startBuild(s, false);
    };
    if (s.fixed && s.seq > 0) {
        // the version published stays, whatever the folder holds now
        Build* kept = bit->second.get();
        kept->scanning = false;
        kept->restore = true;
        kept->keepOnly = true;
        kept->members = s.members;
        kept->carried.assign(kept->members.size(), true);
        kept->hashes.resize(kept->members.size());
        s.error.clear();
        markChanged();
        buildStep(owner);
        return;
    }
    if (files.empty()) {
        fail(tr("There are no files to publish."));
        return;
    }
    Build* b = bit->second.get();
    b->scanning = false;
    // rules, mounts, co-owners or a certificate changed: not the version kept
    b->restore = restore && s.seq > 0 && !s.newVersionDue;
    if (s.kind == Kind::Paid) {
        auto key = (m_seller && !s.scope.isEmpty()) ? m_seller->sealKey(s.scope) : std::nullopt;
        if (!key) {
            fail(tr("The set is not sold here (no key for its members)."));
            return;
        }
        b->epoch = key->epoch;
        b->kData = std::make_unique<Secret>(key->kData);
        wipe(std::span<std::uint8_t>{key->kData});
    } else if (s.kind == Kind::Hidden) {
        const QString link = hiddenLink(s);
        auto keys = ffi::hiddenLinkParse(utf8(link));
        if (!keys) {
            fail(tr("The key of the set is missing."));
            return;
        }
        b->kData = std::make_unique<Secret>(keys->kData);
        wipe(std::span<std::uint8_t>{keys->kData});
    }
    std::set<QString> paths;
    for (ScannedFile& f : files) {
        Member m;
        m.path = std::move(f.path);
        m.file = std::move(f.file);
        m.fileSize = f.size;
        m.mtimeMs = f.mtimeMs;
        paths.insert(m.path);
        const auto old = std::ranges::find_if(s.members, [&](const Member& o) { return o.path == m.path && o.file == m.file; });
        const bool sameMode = old != s.members.end()
                              && (s.kind == Kind::Paid ? old->epoch.has_value() : s.kind == Kind::Hidden ? old->sealed : !old->epoch && !old->sealed);
        // §8.1: a member kept keeps epoch and root, not resealed
        if (sameMode && old->fileSize == m.fileSize && old->mtimeMs == m.mtimeMs
            && (old->sealedPath.isEmpty() || QFileInfo::exists(old->sealedPath))) {
            m.root = old->root;
            m.size = old->size;
            m.epoch = old->epoch;
            m.sealed = old->sealed;
            m.sealedPath = old->sealedPath;
            m.ed2k = old->ed2k;
            b->carried.push_back(true);
        } else {
            if (s.kind == Kind::Paid)
                m.epoch = b->epoch;
            m.sealed = s.kind == Kind::Hidden;
            b->carried.push_back(false);
            b->changed = true;
        }
        b->members.push_back(std::move(m));
    }
    if (std::ranges::any_of(s.members, [&](const Member& o) { return !paths.contains(o.path); }))
        b->changed = true;
    b->hashes.resize(b->members.size());
    s.error.clear();
    markChanged();
    buildStep(owner);
}

void Ed3kOwnSets::buildStep(const QString& owner)
{
    const auto it = m_builds.find(owner);
    if (it == m_builds.end())
        return;
    Build& b = *it->second;
    if (b.next >= b.members.size()) {
        finishBuild(owner);
        return;
    }
    const std::size_t i = b.next;
    Member& m = b.members[i];
    const quint64 gen = b.gen;
    const auto current = [this, owner, gen]() -> Build* {
        const auto f = m_builds.find(owner);
        return f != m_builds.end() && f->second->gen == gen ? f->second.get() : nullptr;
    };
    const bool seal = (m.epoch || m.sealed) && m.sealedPath.isEmpty();
    if (!seal) {
        const QString path = m.sealedPath.isEmpty() ? m.file : m.sealedPath;
        hashInBackground(path, [this, owner, i, current](std::optional<FileHash> h) {
            Build* b = current();
            if (!b)
                return;
            Member& m = b->members[i];
            if (b->keepOnly) {
                // changed or gone: not shared (no hashes), still listed in the manifest
                if (h && h->root == m.root)
                    b->hashes[i] = std::move(h);
                ++b->next;
                buildStep(owner);
                return;
            }
            if (!h) {
                buildFailed(owner, tr("\"%1\" could not be read.").arg(m.path));
                return;
            }
            if (b->carried[i] && h->root != m.root) {
                b->changed = true;
                b->carried[i] = false;
                if (!m.sealedPath.isEmpty()) {
                    // a sealed copy that changed: sealed again as a new member
                    m.sealedPath.clear();
                    buildStep(owner);
                    return;
                }
            }
            // asked for when not known yet, or its bytes are others now
            if (!h->ed2k.isEmpty() || h->root != m.root)
                m.ed2k = h->ed2k;
            m.root = h->root;
            m.size = h->size;
            b->hashes[i] = std::move(h);
            ++b->next;
            buildStep(owner);
        }, m.sealedPath.isEmpty() && m.ed2k.isEmpty() && !b.keepOnly);
        return;
    }
    // a new sealed member: nonce ‖ ChaCha20(k_data, nonce, plain) into .sealed/ (§8.1, §4.2)
    const QString dir = QDir(setDir(QString::fromLatin1(findOwner(owner)->id.toHex()))).filePath(QStringLiteral(".sealed"));
    QDir().mkpath(dir);
    const auto tag = randomBytes<6>();
    b.sealing = QDir(dir).filePath(QStringLiteral("%1-%2.tmp").arg(i).arg(hex(tag)));
    const auto nonce = randomBytes<12>();
    const QString tmp = b.sealing;
    auto conn = std::make_shared<QMetaObject::Connection>();
    *conn = connect(m_sealer.get(), &Ed3kSealedSealer::sealed, this, [this, owner, i, tmp, current, conn](const QString& path, bool ok) {
        if (path != tmp)
            return;
        disconnect(*conn);
        Build* b = current();
        if (!b) {
            QFile::remove(tmp);
            return;
        }
        if (!ok) {
            buildFailed(owner, tr("\"%1\" could not be sealed.").arg(b->members[i].path));
            return;
        }
        hashInBackground(tmp, [this, owner, i, tmp, current](std::optional<FileHash> h) {
            Build* b = current();
            if (!b || !h) {
                QFile::remove(tmp);
                if (b)
                    buildFailed(owner, tr("A sealed member could not be read."));
                return;
            }
            // hidden-set.md §4.3: the sealed file is named by its root on the wire
            const auto wire = ffi::sealedName(h->root);
            if (!wire) {
                QFile::remove(tmp);
                buildFailed(owner, tr("A sealed member could not be named."));
                return;
            }
            const QString final = QDir(QFileInfo(tmp).absolutePath()).filePath(QString::fromStdString(*wire));
            if (QFileInfo::exists(final))
                QFile::remove(final);
            if (!QFile::rename(tmp, final)) {
                QFile::remove(tmp);
                buildFailed(owner, tr("A sealed member could not be kept."));
                return;
            }
            Member& m = b->members[i];
            m.sealedPath = final;
            m.root = h->root;
            m.size = h->size;
            b->hashes[i] = std::move(h);
            b->sealing.clear();
            ++b->next;
            buildStep(owner);
        });
    });
    if (!m_sealer->seal(m.file, tmp, b.kData->expose(), nonce)) {
        disconnect(*conn);
        buildFailed(owner, tr("\"%1\" could not be sealed.").arg(m.path));
    }
}

void Ed3kOwnSets::buildFailed(const QString& owner, const QString& error)
{
    Set* s = findOwner(owner);
    m_builds.erase(owner);
    if (!s)
        return;
    s->error = error;
    logWarning(QStringLiteral("set %1: no new version: %2").arg(QString::fromLatin1(s->id.toHex()), error));
    emit versionDone(QString::fromLatin1(s->id.toHex()), s->seq, false);
    markChanged();
}

void Ed3kOwnSets::finishBuild(const QString& owner)
{
    Set* s = findOwner(owner);
    const auto it = m_builds.find(owner);
    if (!s || it == m_builds.end())
        return;
    Build& b = *it->second;
    const std::vector<Member> old = s->members;
    const std::optional<ffi::Root> oldManifest = s->manifest;
    // hops.md §1: the set goes under its files' key; one of the other key is refused
    QString keyError;
    const auto key = versionKey(*s, b, &keyError);
    if (!key) {
        buildFailed(owner, keyError);
        return;
    }
    s->key = *key;
    s->offerKey.reset();
    // new member files (not held yet) go under the set's key
    for (const Member& m : b.members)
        if (!m_session.hide().keyOf(m.root))
            m_session.hide().record(m.root, *key);
    shareMembers(*s, b);
    QString error;
    if (!publishVersion(*s, b, &error)) {
        buildFailed(owner, error);
        return;
    }
    // what the version before had and this one has not: no longer shared, sealed copies gone
    std::set<ffi::Root> now;
    int lost = 0;
    for (std::size_t i = 0; i < b.members.size(); ++i) {
        // of a fixed set: a file that changed or is gone is shared no longer
        if (b.keepOnly && !b.hashes[i])
            ++lost;
        else
            now.insert(b.members[i].root);
    }
    for (const Member& m : old) {
        if (now.contains(m.root))
            continue;
        const bool elsewhere = std::ranges::any_of(m_sets, [&](const auto& kv) {
            return kv.first != s->id && std::ranges::any_of(kv.second.members, [&](const Member& o) { return o.root == m.root; });
        });
        if (!elsewhere) {
            unshare(m.root);
            if (const auto sv = m_serveOf.find(m.root); sv != m_serveOf.end()) {
                m_serve.erase(sv->second);
                m_serveOf.erase(sv);
            }
        }
        if (!m.sealedPath.isEmpty())
            QFile::remove(m.sealedPath);
    }
    if (oldManifest && s->manifest != oldManifest)
        unshare(*oldManifest);
    s->members = std::move(b.members);
    s->published = true;
    s->error = lost > 0 ? tr("%n file(s) of this folder changed or are gone and are no longer shared.", nullptr, lost) : QString();
    const bool again = b.again;
    m_builds.erase(it);
    updateWatch();   // a new set, new subfolders
    save();
    pumpSession();
    const QString idHex = QString::fromLatin1(s->id.toHex());
    logEd3k(QStringLiteral("ed3k: own set %1 version %2 published (%3 file(s))").arg(idHex).arg(s->seq).arg(s->members.size()));
    emit versionDone(idHex, s->seq, true);
    markChanged();
    if (again)
        startBuild(*s, false);
}

bool Ed3kOwnSets::publishVersion(Set& s, Build& b, QString* error)
{
    auto* e = m_session.engine();
    if (!e) {
        *error = tr("ed3k is not running.");
        return false;
    }
    auto seed = keyOf(s);
    if (!seed) {
        *error = tr("The key of the set is missing.");
        return false;
    }
    const Secret key(*seed);
    wipe(std::span<std::uint8_t>{*seed});
    const QString idHex = QString::fromLatin1(s.id.toHex());
    const QString manifestPath = QDir(ownDir()).filePath(idHex + QStringLiteral(".manifest"));
    const QByteArray offer = (s.kind == Kind::Paid && m_seller) ? m_seller->offerOf(s.scope) : QByteArray();
    if (s.kind == Kind::Paid && offer.isEmpty()) {
        *error = tr("The set is not sold here (no offer).");
        return false;
    }
    const auto t = m_session.now();
    const QString link = s.kind == Kind::Hidden ? hiddenLink(s) : QString();
    const ffi::KeyKind setKey = s.key.value_or(ffi::KeyKind::Node);
    // State of a set call: a member held under the other key (hops.md §1)
    bool keyState = false;

    // the version kept: shared and published again as it was (the core signs its head again)
    const auto publish = [&](const QByteArray& file) -> bool {
        if (s.kind == Kind::Hidden) {
            const auto hashed = [&]() -> std::optional<ffi::Root> {
                ffi::Hasher h;
                if (!h.update(spanOf(file)))
                    return std::nullopt;
                auto done = h.finish();
                return done ? std::optional(done->root) : std::nullopt;
            }();
            const auto wire = hashed ? ffi::sealedName(*hashed) : ffi::Result<std::string>(std::unexpected(ffi::Error::State));
            if (!wire)
                return false;
            // was: const auto root = shareBlob(file, QString::fromStdString(*wire), hashed);
            const auto root = shareBlob(file, QString::fromStdString(*wire), hashed, setKey);
            if (!root)
                return false;
            // was: auto head = e->setPublishHidden(t, utf8(link), key.expose(), spanOf(file), *root);
            auto head = e->setPublishHidden(t, utf8(link), key.expose(), spanOf(file), *root, setKey);
            if (!head) {
                keyState = keyState || head.error() == ffi::Error::State;
                logDebug([&]() -> QString { return QStringLiteral("hidden set %1 not published (error %2)").arg(idHex, errorName(head.error())); });
                if (root != s.manifest)
                    unshare(*root);
                return false;
            }
            s.manifest = root;
            s.head = *head;
            return true;
        }
        const QString name = safeName(s.title, QStringLiteral("set")) + QStringLiteral(".ed3kset");
        // was: a part or a joint head under the node key only (no anonymous twins yet); now both
        // keys (ed3k_set_anon_part_publish, ed3k_set_anon_publish_joint)
        // if ((s.kind == Kind::Part || !s.grant.isEmpty()) && setKey == ffi::KeyKind::Anon) {
        //     logDebug(... "set %1: a part or co-owned set goes under the node key only" ...);
        //     return false;
        // }
        // was: const auto root = shareBlob(file, name, std::nullopt);
        const auto root = shareBlob(file, name, std::nullopt, setKey);
        if (!root)
            return false;
        if (s.kind == Kind::Part) {
            // multi-author-set.md §3.4: its PART record, stored at once and every 24 h
            auto part = s.partOwner ? e->setPartPublish(t, spanOf(file), *root, utf8(name), key.expose(), *s.partOwner, spanOf(s.partSetId),
                                                        spanOf(s.cert), setKey)
                                    : ffi::Result<ffi::Target>(std::unexpected(ffi::Error::State));
            if (!part) {
                keyState = keyState || part.error() == ffi::Error::State;
                logDebug([&]() -> QString { return QStringLiteral("part %1 not published (error %2)").arg(idHex, errorName(part.error())); });
                if (root != s.manifest)
                    unshare(*root);
                return false;
            }
            s.manifest = root;
            s.head.reset();
            return true;
        }
        // was: auto head = e->setPublish(t, spanOf(file), *root, utf8(name), ffi::SetSigner::Seed, &key.expose());
        auto head = [&]() -> ffi::Result<std::optional<ffi::Topic>> {
            if (s.grant.isEmpty())
                return e->setPublish(t, spanOf(file), *root, utf8(name), ffi::SetSigner::Seed, &key.expose(), setKey);
            // §1.3: a joint head cosigned by this node's key alone (required 1)
            const auto index = signerIndex(s);
            if (!index)
                return std::unexpected(ffi::Error::Denied);
            auto cosig = ffi::setCosignHead(spanOf(file), *root, utf8(name), key.expose(), *index);
            if (!cosig)
                return std::unexpected(cosig.error());
            auto joint = e->setPublishJoint(t, spanOf(file), *root, utf8(name), key.expose(), cosig->bytes(), {}, setKey);
            if (!joint)
                return std::unexpected(joint.error());
            return std::optional<ffi::Topic>(*joint);
        }();
        if (!head) {
            keyState = keyState || head.error() == ffi::Error::State;
            logDebug([&]() -> QString { return QStringLiteral("set %1 not published (error %2)").arg(idHex, errorName(head.error())); });
            if (root != s.manifest)
                unshare(*root);
            return false;
        }
        s.manifest = root;
        s.head = *head;
        return true;
    };
    const auto refused = [&] {
        // was: *error = tr("The set could not be published.");
        if (keyState) {
            const ffi::KeyKind other = setKey == ffi::KeyKind::Anon ? ffi::KeyKind::Node : ffi::KeyKind::Anon;
            s.offerKey = other;
            *error = keyRefusal(other, setKey);
        } else {
            *error = tr("The set could not be published.");
        }
        return false;
    };
    if (b.keepOnly) {
        // a fixed set has this one version, never another
        const QByteArray kept = readBlob(manifestPath);
        if (kept.isEmpty()) {
            *error = tr("The file list of this fixed folder is gone. Share the folder again.");
            return false;
        }
        return publish(kept) || refused();
    }
    // the kept version again only with the file types now set (§5.3)
    const auto keptExts = [&] {
        const auto m = Ed3kSetManifest::parse(readBlob(manifestPath));
        return !m || m->exts == s.exts;
    };
    if (b.restore && !b.changed && offer == s.offer && keptExts()) {
        const QByteArray kept = readBlob(manifestPath);
        if (!kept.isEmpty() && publish(kept))
            return true;
    }

    // a new version: seq + 1 (file-set.md §5.1); co-owners: at least the time, so that one who
    // published last does not leave another behind (local)
    // hops.md §1 Clock: a part, hidden, co-owned or anonymous set's key is kept apart from the
    // node key, so its times are its reading (rounded, shifted), never the exact clock
    const bool hidesClock = s.kind == Kind::Part || s.kind == Kind::Hidden || !s.grant.isEmpty() || setKey == ffi::KeyKind::Anon;
    const auto shown = [&](std::uint64_t unix) { return hidesClock ? ffi::seedClockReading(key.expose(), unix) : unix; };
    ffi::SetFields f;
    f.title = utf8(s.title);
    // was: f.created = s.created;
    f.created = shown(s.created);
    f.id = s.kind == Kind::Part ? ffi::Bytes{} : bytesOf(s.id);
    // was: f.seq = s.grant.isEmpty() ? s.seq + 1 : std::max<std::uint64_t>(s.seq + 1, t.unixS);
    f.seq = s.grant.isEmpty() ? s.seq + 1 : std::max<std::uint64_t>(s.seq + 1, shown(t.unixS));
    f.offer = bytesOf(offer);
    for (const QString& ext : s.exts)
        f.exts.push_back(ext.toStdString());
    std::vector<ffi::SetMemberIn> in;
    in.reserve(b.members.size());
    for (const Member& m : b.members) {
        ffi::SetMemberIn x;
        x.root = m.root;
        x.size = m.size;
        x.path = utf8(m.path);
        x.epoch = m.epoch;
        x.sealed = m.sealed;
        // hops.md §1: an eD2K hash would tie the anonymous key to the eD2K share list
        if (setKey == ffi::KeyKind::Node && !m.epoch && !m.sealed && m.ed2k.size() == qsizetype(sizeof(ffi::Ed2kHash))) {
            ffi::Ed2kHash h{};
            std::memcpy(h.data(), m.ed2k.constData(), h.size());
            x.ed2k = h;
        }
        in.push_back(std::move(x));
    }
    if (auto added = addRules(s, f, in); !added) {
        *error = added.error();
        return false;
    }
    // was: auto manifest = ffi::setManifestWrite(t.unixS, key.expose(), f, in);
    auto manifest = writeManifest(s, key, f, in);
    if (!manifest) {
        *error = manifest.error();
        return false;
    }
    QByteArray file = *manifest;
    if (s.kind == Kind::Hidden) {
        // hidden-set.md §4.1: the manifest sealed with the link's k_data, a fresh nonce
        auto sealed = ffi::hiddenSealManifest(utf8(link), randomBytes<12>(), spanOf(*manifest));
        if (!sealed) {
            *error = tr("The set could not be sealed (error %1).").arg(errorName(sealed.error()));
            return false;
        }
        file = qbytes(sealed->bytes());
    }
    if (!publish(file))
        return refused();
    s.seq = f.seq;
    s.offer = offer;
    s.newVersionDue = false;
    if (s.fixed) {
        s.pin = s.manifest;
        s.pinSize = std::uint64_t(file.size());
    }
    QDir().mkpath(ownDir());
    if (!writeBlob(manifestPath, spanOf(file)))
        logWarning(QStringLiteral("set %1: the manifest was not kept").arg(idHex));
    return true;
}

void Ed3kOwnSets::shareMembers(Set& s, Build& b)
{
    auto* e = m_session.engine();
    if (!e)
        return;
    const QString owner = ownerOf(s.id);
    const auto t = m_session.now();
    for (std::size_t i = 0; i < b.members.size(); ++i) {
        const Member& m = b.members[i];
        const bool sealed = !m.sealedPath.isEmpty();
        QString name = QFileInfo(m.file).fileName();
        if (sealed) {
            // hidden-set.md §4.3: named by its root, no keywords
            const auto wire = ffi::sealedName(m.root);
            if (!wire)
                continue;
            name = QString::fromStdString(*wire);
        }
        const auto& h = b.hashes[i];
        if (!h || !serveFile(owner, m.root, m.size, name, sealed ? m.sealedPath : m.file, h->hashes))
            continue;
        // sources 1: this node, the file held complete (Protocol.md §10.7)
        const ffi::FileInfo info{m.root, m.size, utf8(name), std::nullopt, 1, 0, 0, 0, 0, 0};
        if (sealed) {
            // §8.1, §4.3: a SOURCE record, no KEYWORD or MEMBER record
            // was: if (auto ok = e->publish(t, info, ffi::Publish::Source); !ok)
            const bool anon = s.key == ffi::KeyKind::Anon;
            if (auto ok = anon ? e->anonPublish(t, info, ffi::Publish::Source) : e->publish(t, info, ffi::Publish::Source); !ok)
                logDebug([&]() -> QString { return QStringLiteral("a sealed member's source not published (error %1)").arg(errorName(ok.error())); });
        } else if (auto ok = publishShared(info); !ok) {
            logDebug([&]() -> QString { return QStringLiteral("member %1 not published (error %2)").arg(m.path, errorName(ok.error())); });
        }
    }
}

QString Ed3kOwnSets::fixedRefusal(const Set& s)
{
    return s.fixed && s.seq > 0 ? tr("A fixed folder does not change. Share it again as a new one.") : QString();
}

void Ed3kOwnSets::unshareSet(Set& s)
{
    unshareOwner(ownerOf(s.id));
    for (const Member& m : s.members)
        if (const auto sv = m_serveOf.find(m.root); sv != m_serveOf.end()) {
            m_serve.erase(sv->second);
            m_serveOf.erase(sv);
        }
    if (s.manifest)
        unshare(*s.manifest);
    s.manifest.reset();
}

std::vector<std::pair<QString, QString>> Ed3kOwnSets::scan(const Set& s) const
{
    return scanFiles(s.folder, s.files);
}

std::vector<std::pair<QString, QString>> Ed3kOwnSets::scanFiles(const QString& folder, const QStringList& files)
{
    std::vector<std::pair<QString, QString>> out;
    if (!folder.isEmpty()) {
        const QDir root(folder);
        // hidden files and folders are left out (no QDir::Hidden; dot names explicitly)
        QDirIterator it(folder, QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString file = it.next();
            const QString rel = root.relativeFilePath(file);
            if (std::ranges::any_of(rel.split(QLatin1Char('/')), [](const QString& c) { return c.startsWith(QLatin1Char('.')); }))
                continue;
            out.emplace_back(rel, file);
        }
        std::ranges::sort(out);
        return out;
    }
    std::set<QString> names;
    for (const QString& file : files) {
        const QFileInfo fi(file);
        if (!fi.isFile())
            continue;
        // one directory: a name twice gets a number (file-set.md §2.2)
        QString name = fi.fileName();
        for (int n = 2; names.contains(name); ++n)
            name = fi.suffix().isEmpty() ? QStringLiteral("%1 (%2)").arg(argStr(fi.completeBaseName()), argStr(n))
                                         : QStringLiteral("%1 (%2).%3").arg(argStr(fi.completeBaseName()), argStr(n), argStr(fi.suffix()));
        names.insert(name);
        out.emplace_back(name, fi.absoluteFilePath());
    }
    return out;
}

std::vector<Ed3kOwnSets::ScannedFile> Ed3kOwnSets::statFiles(const QString& folder, const QStringList& files)
{
    std::vector<ScannedFile> out;
    for (auto& [path, file] : scanFiles(folder, files)) {
        const QFileInfo fi(file);
        out.push_back({std::move(path), std::move(file), fi.size(), fi.lastModified().toMSecsSinceEpoch()});
    }
    return out;
}

std::optional<Seed> Ed3kOwnSets::keyOf(const Set& s) const
{
    return loadSecret(ownDir(), keyName(QString::fromLatin1(s.id.toHex())));
}

QString Ed3kOwnSets::hiddenLink(const Set& s) const
{
    auto seed = keyOf(s);
    auto secret = loadSecret(ownDir(), secretName(QString::fromLatin1(s.id.toHex())));
    QString out;
    if (seed && secret)
        if (const auto key = ffi::keyPublic(*seed))
            if (auto link = ffi::hiddenLinkWrite(*key, *secret, utf8(s.title)))
                out = QString::fromStdString(*link);
    if (seed)
        wipe(std::span<std::uint8_t>{*seed});
    if (secret)
        wipe(std::span<std::uint8_t>{*secret});
    return out;
}

Ed3kOwnSets::Info Ed3kOwnSets::infoOf(const Set& s) const
{
    Info i;
    i.id = QString::fromLatin1(s.id.toHex());
    i.title = s.title;
    i.exts = s.exts;
    i.folder = s.folder;
    if (s.members.empty()) {
        for (const auto& [path, file] : scan(s)) {
            ++i.files;
            i.size += std::uint64_t(std::max<qint64>(QFileInfo(file).size(), 0));
        }
    } else {
        i.files = int(s.members.size());
        for (const Member& m : s.members)
            i.size += std::uint64_t(std::max<qint64>(m.fileSize, 0));
    }
    i.seq = s.seq;
    i.kind = s.kind;
    i.published = s.published;
    i.building = m_builds.contains(ownerOf(s.id));
    i.fixed = s.fixed;
    i.scope = s.scope;
    if (m_seller && !s.scope.isEmpty())
        if (const auto sale = m_seller->info(s.scope)) {
            i.sold = !sale->stopped;
            i.stopped = sale->stopped;
        }
    // a hidden set's link is a credential: linkOf() only; a part has none of its own
    if (s.kind != Kind::Hidden && s.kind != Kind::Part)
        i.link = linkOf(i.id);
    i.error = s.error;
    if (s.key)
        i.key = Ed3kHide::keyName(*s.key);
    if (s.offerKey)
        i.offerKey = Ed3kHide::keyName(*s.offerKey);
    i.open = s.open;
    i.mounts = s.mounts;
    if (!s.grant.isEmpty())
        if (const auto g = ffi::setGrantRead(spanOf(s.grant))) {
            for (const auto& k : g->keys)
                i.coOwners << keyText(k);
            const auto own = publicKeyOf(s);
            i.coOwned = own && *own != g->owner;
        }
    if (s.kind == Kind::Part) {
        i.partOf = linkOf(i.id);
        if (const auto k = publicKeyOf(s))
            i.authorKey = keyText(*k);
        if (!s.cert.isEmpty())
            if (const auto k = publicKeyOf(s))
                if (const auto c = ffi::setCertRead(spanOf(s.cert), *k, m_session.now().unixS))
                    i.certName = QString::fromStdString(c->name);
    }
    return i;
}

QString Ed3kOwnSets::ownerOf(const QByteArray& id)
{
    return QStringLiteral("set:") + QString::fromLatin1(id.toHex());
}

Ed3kOwnSets::Set* Ed3kOwnSets::find(const QString& id)
{
    const auto it = m_sets.find(QByteArray::fromHex(id.toLatin1()));
    return it == m_sets.end() ? nullptr : &it->second;
}

const Ed3kOwnSets::Set* Ed3kOwnSets::find(const QString& id) const
{
    const auto it = m_sets.find(QByteArray::fromHex(id.toLatin1()));
    return it == m_sets.end() ? nullptr : &it->second;
}

Ed3kOwnSets::Set* Ed3kOwnSets::findOwner(const QString& owner)
{
    if (!owner.startsWith(QStringLiteral("set:")))
        return nullptr;
    return find(owner.mid(4));
}

bool Ed3kOwnSets::serveFile(const QString& owner, const ffi::Root& root, std::uint64_t size, const QString& name, const QString& path,
                            std::span<const std::byte> hashes)
{
    // eMule's share list serves it over ed3k already
    if (sharedElsewhere(root))
        return true;
    int id = 0;
    if (const auto it = m_serveOf.find(root); it != m_serveOf.end()) {
        id = it->second;
        m_serve[id] = {path, size};
    } else {
        id = m_nextServe++;
        m_serve[id] = {path, size};
        m_serveOf[root] = id;
    }
    const ffi::SharedFile f{root, size, utf8(name), std::nullopt, std::nullopt, ffi::Have::complete(), hashes};
    if (shareMember(f, owner, id))
        return true;
    m_serve.erase(id);
    m_serveOf.erase(root);
    return false;
}

void Ed3kOwnSets::markChanged()
{
    if (m_changePending)
        return;
    m_changePending = true;
    QMetaObject::invokeMethod(this, [this] {
        m_changePending = false;
        emit changed();
    }, Qt::QueuedConnection);
}

void Ed3kOwnSets::load()
{
    const QJsonObject root = QJsonDocument::fromJson(readBlob(statePath())).object();
    for (const auto& v : root.value(QStringLiteral("sets")).toArray()) {
        const QJsonObject o = v.toObject();
        Set s;
        s.id = QByteArray::fromHex(o.value(QStringLiteral("id")).toString().toLatin1());
        if (s.id.size() != kIdBytes)
            continue;
        s.title = o.value(QStringLiteral("title")).toString();
        for (const auto& e : o.value(QStringLiteral("exts")).toArray())
            s.exts << e.toString();
        s.exts = normalizeFileTypes(s.exts);
        s.folder = o.value(QStringLiteral("folder")).toString();
        for (const auto& f : o.value(QStringLiteral("files")).toArray())
            s.files << f.toString();
        const int kind = o.value(QStringLiteral("kind")).toInt(1);
        s.kind = kind == 2 ? Kind::Hidden : kind == 3 ? Kind::Paid : kind == 4 ? Kind::Part : Kind::Open;
        loadAuthors(s, o);
        s.seq = std::uint64_t(o.value(QStringLiteral("seq")).toInteger());
        s.created = std::uint64_t(o.value(QStringLiteral("created")).toInteger());
        s.scope = o.value(QStringLiteral("scope")).toString();
        s.offer = QByteArray::fromBase64(o.value(QStringLiteral("offer")).toString().toLatin1());
        s.published = o.value(QStringLiteral("published")).toBool();
        s.fixed = o.value(QStringLiteral("fixed")).toBool();
        if (const auto pin = fromHex<32>(o.value(QStringLiteral("pin")).toString())) {
            s.pin.emplace().bytes = *pin;
            s.pinSize = std::uint64_t(o.value(QStringLiteral("pinSize")).toInteger());
        }
        if (const QString k = o.value(QStringLiteral("key")).toString(); !k.isEmpty())
            s.key = k == QLatin1String("anon") ? ffi::KeyKind::Anon : ffi::KeyKind::Node;
        for (const auto& mv : o.value(QStringLiteral("members")).toArray()) {
            const QJsonObject mo = mv.toObject();
            const auto r = fromHex<32>(mo.value(QStringLiteral("root")).toString());
            if (!r)
                continue;
            Member m;
            m.path = mo.value(QStringLiteral("path")).toString();
            m.file = mo.value(QStringLiteral("file")).toString();
            m.fileSize = mo.value(QStringLiteral("fileSize")).toInteger(-1);
            m.mtimeMs = mo.value(QStringLiteral("mtime")).toInteger(-1);
            m.root.bytes = *r;
            m.size = std::uint64_t(mo.value(QStringLiteral("size")).toInteger());
            if (mo.contains(QStringLiteral("epoch")))
                m.epoch = std::uint64_t(mo.value(QStringLiteral("epoch")).toInteger());
            m.sealed = mo.value(QStringLiteral("sealed")).toBool();
            m.sealedPath = mo.value(QStringLiteral("sealedPath")).toString();
            m.ed2k = QByteArray::fromHex(mo.value(QStringLiteral("ed2k")).toString().toLatin1());
            s.members.push_back(std::move(m));
        }
        m_sets.emplace(s.id, std::move(s));
    }
}

void Ed3kOwnSets::save() const
{
    QJsonArray sets;
    for (const auto& [id, s] : m_sets) {
        QJsonArray members;
        for (const Member& m : s.members) {
            QJsonObject mo{
                {QStringLiteral("path"), m.path},
                {QStringLiteral("file"), m.file},
                {QStringLiteral("fileSize"), m.fileSize},
                {QStringLiteral("mtime"), m.mtimeMs},
                {QStringLiteral("root"), hex(m.root.bytes)},
                {QStringLiteral("size"), qint64(m.size)},
                {QStringLiteral("sealed"), m.sealed},
                {QStringLiteral("sealedPath"), m.sealedPath},
            };
            if (m.epoch)
                mo.insert(QStringLiteral("epoch"), qint64(*m.epoch));
            if (!m.ed2k.isEmpty())
                mo.insert(QStringLiteral("ed2k"), QString::fromLatin1(m.ed2k.toHex()));
            members.append(mo);
        }
        sets.append(QJsonObject{
            {QStringLiteral("id"), QString::fromLatin1(s.id.toHex())},
            {QStringLiteral("title"), s.title},
            {QStringLiteral("exts"), QJsonArray::fromStringList(s.exts)},
            {QStringLiteral("folder"), s.folder},
            {QStringLiteral("files"), QJsonArray::fromStringList(s.files)},
            {QStringLiteral("kind"), int(s.kind)},
            {QStringLiteral("seq"), qint64(s.seq)},
            {QStringLiteral("created"), qint64(s.created)},
            {QStringLiteral("scope"), s.scope},
            {QStringLiteral("offer"), QString::fromLatin1(s.offer.toBase64())},
            {QStringLiteral("published"), s.published},
            {QStringLiteral("fixed"), s.fixed},
            {QStringLiteral("pin"), s.pin ? hex(s.pin->bytes) : QString()},
            {QStringLiteral("pinSize"), qint64(s.pinSize)},
            {QStringLiteral("members"), members},
            {QStringLiteral("key"), !s.key ? QString() : *s.key == ffi::KeyKind::Anon ? QStringLiteral("anon") : QStringLiteral("node")},
        });
        saveAuthors(s, *(sets.end() - 1));
    }
    const QByteArray out = QJsonDocument(QJsonObject{{QStringLiteral("sets"), sets}}).toJson(QJsonDocument::Compact);
    QDir().mkpath(stateDir(m_configDir));
    writeBlobLater(statePath(), spanOf(out));
}

QString Ed3kOwnSets::ownDir() const
{
    return QDir(stateDir(m_configDir)).filePath(kOwnDir);
}

std::optional<ffi::KeyKind> Ed3kOwnSets::versionKey(Set& s, const Build& b, QString* error)
{
    // the keys its files are held under now (ed3k_file_key, else keys.json)
    std::set<ffi::KeyKind> held;
    for (const Member& m : b.members)
        if (const auto k = m_session.hide().keyOf(m.root))
            held.insert(*k);
    if (held.size() > 1 && s.key) {
        // §1: a file of the other key in a published set: refused, the set offered under that
        // key (shareUnderKey moves its files of the set's key along)
        const ffi::KeyKind other = *s.key == ffi::KeyKind::Anon ? ffi::KeyKind::Node : ffi::KeyKind::Anon;
        s.offerKey = other;
        *error = keyRefusal(other, *s.key);
        return std::nullopt;
    }
    if (held.size() > 1) {
        s.offerKey.reset();
        *error = tr("Some files of this set are shared under the node key, others under the anonymous key. A set lists "
                    "files of one key only: move them to one key in Shared Files first.");
        return std::nullopt;
    }
    ffi::KeyKind key = s.key.value_or(m_session.hide().keyForUse());
    if (held.size() == 1) {
        const ffi::KeyKind files = *held.begin();
        // a set never published takes its files' key; a published one is not moved unasked (§1)
        if (s.key && *s.key != files) {
            s.offerKey = files;
            *error = keyRefusal(files, *s.key);
            return std::nullopt;
        }
        key = files;
    }
    // hops.md §1: hiding off, nothing under the anonymous key
    if (key == ffi::KeyKind::Anon && !m_session.hide().hiding()) {
        s.offerKey.reset();
        *error = tr("This set is under the anonymous key: it is published only while hiding is on.");
        return std::nullopt;
    }
    return key;
}

QString Ed3kOwnSets::keyRefusal(ffi::KeyKind files, ffi::KeyKind set)
{
    const auto name = [](ffi::KeyKind k) { return k == ffi::KeyKind::Anon ? tr("anonymous") : tr("node"); };
    return tr("Files of this set are shared under the %1 key, the set under the %2 key: a set lists only files of its "
              "own key. Share the set under the %1 key instead?")
        .arg(name(files), name(set));
}

void Ed3kOwnSets::updateWatch()
{
    const quint64 gen = ++m_watchGen;
    if (!m_watch || !m_started) {
        delete m_watcher;
        m_watcher = nullptr;
        return;
    }
    QStringList folders;
    for (const auto& [id, s] : m_sets)
        if (s.published && !s.fixed && !s.folder.isEmpty())
            folders << s.folder;
    // SharedDirWatcher is not recursive: the subfolders walked on a worker (a NAS folder
    // stalled the core here on each folder event)
    QPointer<Ed3kOwnSets> self(this);
    QThreadPool::globalInstance()->start([self, gen, folders] {
        QStringList dirs = watchDirsOf(folders);
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, gen, dirs = std::move(dirs)] {
            if (!self || gen != self->m_watchGen || !self->m_watch || !self->m_started)
                return;
            if (!self->m_watcher) {
                self->m_watcher = new SharedDirWatcher(self);
                self->m_watcher->setTimings(self->m_watchSettleMs, self->m_watchMaxHoldMs, SharedDirWatcher::kDefaultPollMs);
                connect(self->m_watcher, &SharedDirWatcher::directoryChanged, self, &Ed3kOwnSets::onFolderChanged);
                connect(self->m_watcher, &SharedDirWatcher::overflow, self, [s = self.data()] { s->onFolderChanged(QString()); });
            }
            self->m_watcher->setRoots(dirs);
        }, Qt::QueuedConnection);
    });
}

void Ed3kOwnSets::onFolderChanged(const QString& dir)
{
    if (!m_started)
        return;
    const QString changed = QDir::cleanPath(dir);
    std::vector<ScanJob> jobs;
    for (const auto& [id, s] : m_sets) {
        if (!s.published || s.fixed || s.folder.isEmpty())
            continue;
        const QString folder = QDir::cleanPath(s.folder);
        if (!dir.isEmpty() && changed != folder && !changed.startsWith(folder + QLatin1Char('/')))
            continue;
        const auto b = m_builds.find(ownerOf(s.id));
        jobs.push_back({QString::fromLatin1(s.id.toHex()), s.folder, s.files,
                        b != m_builds.end() && !b->second->scanning ? b->second->members : s.members});
    }
    if (jobs.empty())
        return;
    // scanned on a worker (was: here, a folder walk and a stat per file each event)
    const quint64 gen = ++m_scanGen;
    QStringList ids;
    for (const ScanJob& job : jobs) {
        ids << job.idHex;
        m_scanOf[job.idHex] = gen;
    }
    QPointer<Ed3kOwnSets> self(this);
    QThreadPool::globalInstance()->start([self, gen, ids, jobs = std::move(jobs)] {
        QStringList due;
        for (const ScanJob& job : jobs) {
            if (shuttingDown())
                return;   // the next start scans again
            if (filesChanged(job))
                due << job.idHex;
        }
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, gen, ids, due = std::move(due)] {
            if (!self || !self->m_started)
                return;
            bool current = false;
            for (const QString& idHex : ids) {
                // a newer event of this set scans it again (was: of any set, its change was lost); a stop drops it
                if (self->m_scanOf.value(idHex) != gen)
                    continue;
                self->m_scanOf.remove(idHex);
                current = true;
                if (!due.contains(idHex))
                    continue;
                const Set* s = self->find(idHex);
                if (!s || !s->published)
                    continue;
                logEd3k(QStringLiteral("ed3k: own set %1: its folder changed, a new version").arg(idHex));
                // the GUI's "Publish New Version"
                if (auto ok = self->publishNewVersion(idHex); !ok)
                    logEd3kWarning(QStringLiteral("ed3k: own set %1: no new version (%2)").arg(idHex, ok.error()));
            }
            // subfolders made or gone
            if (current)
                self->updateWatch();
        }, Qt::QueuedConnection);
    });
}

bool Ed3kOwnSets::filesChanged(const ScanJob& job)
{
    const auto files = scanFiles(job.folder, job.files);
    if (files.size() != job.members.size())
        return true;
    return std::ranges::any_of(files, [&](const auto& pf) {
        const auto m = std::ranges::find_if(job.members, [&](const Member& o) { return o.path == pf.first && o.file == pf.second; });
        if (m == job.members.end())
            return true;
        const QFileInfo fi(pf.second);
        return m->fileSize != fi.size() || m->mtimeMs != fi.lastModified().toMSecsSinceEpoch();
    });
}

QStringList Ed3kOwnSets::watchDirsOf(const QStringList& folders)
{
    QStringList dirs;
    for (const QString& folder : folders) {
        if (!QFileInfo(folder).isDir())
            continue;
        dirs << folder;
        const QDir root(folder);
        QDirIterator it(folder, QDir::Dirs | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString d = it.next();
            const QStringList parts = root.relativeFilePath(d).split(QLatin1Char('/'));
            if (std::ranges::none_of(parts, [](const QString& c) { return c.startsWith(QLatin1Char('.')); }))
                dirs << d;
        }
    }
    dirs.removeDuplicates();
    return dirs;
}

std::optional<ffi::Key32> Ed3kOwnSets::publicKeyOf(const Set& s) const
{
    auto seed = keyOf(s);
    if (!seed)
        return std::nullopt;
    const auto key = ffi::keyPublic(*seed);
    wipe(std::span<std::uint8_t>{*seed});
    return key ? std::optional(*key) : std::nullopt;
}

std::optional<ffi::Key32> Ed3kOwnSets::ownerKeyOf(const Set& s) const
{
    if (!s.grant.isEmpty())
        if (const auto g = ffi::setGrantRead(spanOf(s.grant)))
            return g->owner;
    return publicKeyOf(s);
}

std::optional<std::uint32_t> Ed3kOwnSets::signerIndex(const Set& s) const
{
    const auto g = ffi::setGrantRead(spanOf(s.grant));
    const auto own = publicKeyOf(s);
    if (!g || !own)
        return std::nullopt;
    const auto it = std::ranges::find(g->keys, *own);
    return it == g->keys.end() ? std::nullopt : std::optional(std::uint32_t(it - g->keys.begin()));
}

std::expected<QByteArray, QString> Ed3kOwnSets::writeManifest(const Set& s, const Secret& key, const ffi::SetFields& f,
                                                              const std::vector<ffi::SetMemberIn>& in) const
{
    const auto t = m_session.now();
    ffi::Result<ffi::Buffer> manifest = std::unexpected(ffi::Error::State);
    if (s.kind == Kind::Part) {
        // multi-author-set.md §3.3: files only, under the part id of the set
        if (!s.partOwner)
            return std::unexpected(tr("The set of this part is missing."));
        manifest = ffi::setPartWrite(key.expose(), *s.partOwner, spanOf(s.partSetId), f, in, spanOf(s.cert));
    } else if (!s.grant.isEmpty()) {
        // §1.2: cosigned by this node's key in the grant
        const auto index = signerIndex(s);
        if (!index)
            return std::unexpected(tr("This node's key is not in the set's grant any more."));
        manifest = ffi::setManifestWriteJoint(key.expose(), *index, spanOf(s.grant), f, in);
    } else {
        manifest = ffi::setManifestWrite(t.unixS, key.expose(), f, in);
    }
    if (!manifest)
        return std::unexpected(manifest.error() == ffi::Error::TooLarge ? tr("The set is too large (file-set limits).")
                                                                        : tr("The set could not be written (error %1).").arg(errorName(manifest.error())));
    return qbytes(manifest->bytes());
}

std::expected<void, QString> Ed3kOwnSets::addRules(const Set& s, ffi::SetFields& f, std::vector<ffi::SetMemberIn>& in) const
{
    if (s.open) {
        ffi::SetOpen o;
        o.dir = utf8(s.open->dir);
        o.maxSize = s.open->maxSize;
        o.maxFiles = s.open->maxFiles;
        for (const IssuerRule& i : s.open->issuers)
            o.issuers.push_back(ffi::SetIssuer{i.key, utf8(i.name), i.maxSize, i.maxFiles});
        for (const AuthorRule& c : s.open->changes) {
            ffi::SetChange ch;
            if (c.author.size() != qsizetype(ch.author.bytes.size()))
                continue;
            std::memcpy(ch.author.bytes.data(), c.author.constData(), ch.author.bytes.size());
            (ch.banned = c.banned, ch.below = c.below, ch.maxSize = c.maxSize, ch.maxFiles = c.maxFiles);
            o.changes.push_back(ch);
        }
        f.open = std::move(o);
    }
    for (const MountRule& m : s.mounts) {
        // §2: the version followed here now
        const auto held = m_heldVersion ? m_heldVersion(m.key, m.id) : std::nullopt;
        if (!held)
            return std::unexpected(tr("The set handed the folder \"%1\" is not downloaded here any more.").arg(m.path));
        ffi::SetMemberIn x;
        x.root = held->root;
        x.size = held->size;
        x.path = utf8(m.path);
        x.inner = std::pair{held->files, held->total};
        x.mount = ffi::SetMountIn{m.key, bytesOf(m.id), m.maxSize, m.maxFiles};
        in.push_back(std::move(x));
    }
    return {};
}

std::optional<Seed> Ed3kOwnSets::nodeKey(const QString& file) const
{
    QDir().mkpath(ownDir());
    return loadOrCreateSecret(ownDir(), file, {});
}

void Ed3kOwnSets::loadAuthors(Set& s, const QJsonObject& o)
{
    if (const QJsonObject r = o.value(QStringLiteral("open")).toObject(); !r.isEmpty()) {
        OpenRules rules;
        rules.dir = r.value(QStringLiteral("dir")).toString();
        rules.maxSize = std::uint64_t(r.value(QStringLiteral("maxSize")).toInteger());
        rules.maxFiles = std::uint32_t(r.value(QStringLiteral("maxFiles")).toInteger());
        for (const auto& v : r.value(QStringLiteral("issuers")).toArray()) {
            const QJsonObject io = v.toObject();
            const auto key = fromHex<32>(io.value(QStringLiteral("key")).toString());
            if (!key)
                continue;
            rules.issuers.push_back(IssuerRule{*key, io.value(QStringLiteral("name")).toString(),
                                               std::uint64_t(io.value(QStringLiteral("maxSize")).toInteger()),
                                               std::uint32_t(io.value(QStringLiteral("maxFiles")).toInteger())});
        }
        for (const auto& v : r.value(QStringLiteral("changes")).toArray()) {
            const QJsonObject co = v.toObject();
            AuthorRule c;
            c.author = QByteArray::fromHex(co.value(QStringLiteral("author")).toString().toLatin1());
            c.banned = co.value(QStringLiteral("banned")).toBool();
            c.below = std::uint64_t(co.value(QStringLiteral("below")).toInteger());
            c.maxSize = std::uint64_t(co.value(QStringLiteral("maxSize")).toInteger());
            c.maxFiles = std::uint32_t(co.value(QStringLiteral("maxFiles")).toInteger());
            if (c.author.size() == 16)
                rules.changes.push_back(c);
        }
        s.open = rules;
    }
    for (const auto& v : o.value(QStringLiteral("mounts")).toArray()) {
        const QJsonObject mo = v.toObject();
        const auto key = fromHex<32>(mo.value(QStringLiteral("key")).toString());
        if (!key)
            continue;
        s.mounts.push_back(MountRule{mo.value(QStringLiteral("path")).toString(), *key,
                                     QByteArray::fromHex(mo.value(QStringLiteral("id")).toString().toLatin1()),
                                     std::uint64_t(mo.value(QStringLiteral("maxSize")).toInteger()),
                                     std::uint32_t(mo.value(QStringLiteral("maxFiles")).toInteger())});
    }
    s.grant = QByteArray::fromBase64(o.value(QStringLiteral("grant")).toString().toLatin1());
    if (const auto owner = fromHex<32>(o.value(QStringLiteral("partOwner")).toString()))
        s.partOwner = ffi::Key32(*owner);
    s.partSetId = QByteArray::fromHex(o.value(QStringLiteral("partSetId")).toString().toLatin1());
    s.cert = QByteArray::fromBase64(o.value(QStringLiteral("cert")).toString().toLatin1());
    s.newVersionDue = o.value(QStringLiteral("newVersionDue")).toBool();
}

void Ed3kOwnSets::saveAuthors(const Set& s, QJsonValueRef out)
{
    QJsonObject o = out.toObject();
    if (s.open) {
        QJsonArray issuers;
        for (const IssuerRule& i : s.open->issuers)
            issuers.append(QJsonObject{{QStringLiteral("key"), hex(i.key)},
                                       {QStringLiteral("name"), i.name},
                                       {QStringLiteral("maxSize"), qint64(i.maxSize)},
                                       {QStringLiteral("maxFiles"), qint64(i.maxFiles)}});
        QJsonArray changes;
        for (const AuthorRule& c : s.open->changes)
            changes.append(QJsonObject{{QStringLiteral("author"), QString::fromLatin1(c.author.toHex())},
                                       {QStringLiteral("banned"), c.banned},
                                       {QStringLiteral("below"), qint64(c.below)},
                                       {QStringLiteral("maxSize"), qint64(c.maxSize)},
                                       {QStringLiteral("maxFiles"), qint64(c.maxFiles)}});
        o.insert(QStringLiteral("open"), QJsonObject{{QStringLiteral("dir"), s.open->dir},
                                                     {QStringLiteral("maxSize"), qint64(s.open->maxSize)},
                                                     {QStringLiteral("maxFiles"), qint64(s.open->maxFiles)},
                                                     {QStringLiteral("issuers"), issuers},
                                                     {QStringLiteral("changes"), changes}});
    }
    if (!s.mounts.empty()) {
        QJsonArray mounts;
        for (const MountRule& m : s.mounts)
            mounts.append(QJsonObject{{QStringLiteral("path"), m.path},
                                      {QStringLiteral("key"), hex(m.key)},
                                      {QStringLiteral("id"), QString::fromLatin1(m.id.toHex())},
                                      {QStringLiteral("maxSize"), qint64(m.maxSize)},
                                      {QStringLiteral("maxFiles"), qint64(m.maxFiles)}});
        o.insert(QStringLiteral("mounts"), mounts);
    }
    if (!s.grant.isEmpty())
        o.insert(QStringLiteral("grant"), QString::fromLatin1(s.grant.toBase64()));
    if (s.partOwner) {
        o.insert(QStringLiteral("partOwner"), hex(*s.partOwner));
        o.insert(QStringLiteral("partSetId"), QString::fromLatin1(s.partSetId.toHex()));
    }
    if (!s.cert.isEmpty())
        o.insert(QStringLiteral("cert"), QString::fromLatin1(s.cert.toBase64()));
    if (s.newVersionDue)
        o.insert(QStringLiteral("newVersionDue"), true);
    out = o;
}

} // namespace eMule::ed3k
