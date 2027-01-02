/// @file Ed3kOptionsPages.cpp
/// @brief The ed3k group of the Options dialog — implementation.

#include "pch.h"
#include "dialogs/Ed3kOptionsPages.h"
#include "dialogs/FitDialog.h"
#include "utils/AsyncMessageBox.h"
#include "utils/CreditsText.h"
#include "utils/Clipboard.h"
#include "controls/AbstractListView.h"

#include "app/Ed3kNameOpener.h"
#include "app/Ed3kLinkActions.h"
#include "dialogs/Ed3kDeclineDialog.h"
#include "app/IpcClient.h"
#include "dialogs/Ed3kFilterPage.h"
#include "dialogs/Ed3kHidingGroup.h"
#include "dialogs/Ed3kSellPage.h"
#include "dialogs/Ed3kStakeGroup.h"
#include "dialogs/PortChangeNotice.h"
#include "dialogs/PortTest.h"
#include "dialogs/RouterPage.h"
#include "dialogs/VpnPromo.h"
#include "controls/ContentScrollArea.h"
#include "controls/HosterCombo.h"
#include "controls/OptionsTree.h"
#include "app/SkinIcons.h"
#include "utils/Appearance.h"
#include "utils/DialogSizing.h"
#include "utils/CountryFlags.h"
#include "utils/FileDialogs.h"
#include "utils/HosterIcons.h"
#include "prefs/Preferences.h"
#include "utils/StringUtils.h"
#include "IpcMessage.h"
#include "utils/ArgStr.h"

#include <QCborArray>
#include <QCheckBox>
#include <QDesktopServices>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFile>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHostAddress>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QSet>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabWidget>
#include <QTimer>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <limits>
#include "utils/DateTimeFormat.h"

namespace eMule {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

constexpr double kMicro = 1'000'000.0;   // µ per credit

/// Bytes in a spin box of GiB, rounded up (0 means "no limit" or "none").
int gibShown(quint64 bytes)
{
    constexpr quint64 gib = 1ULL << 30;
    return int(std::min<quint64>(bytes / gib + (bytes % gib ? 1 : 0), quint64(std::numeric_limits<int>::max())));
}

void setGib(QSpinBox* spin, quint64 bytes)
{
    spin->setProperty("bytes", bytes);
    spin->setValue(gibShown(bytes));
}

/// The bytes set, exact while the value was not changed (500 MiB stay 500 MiB).
quint64 gibOf(const QSpinBox* spin)
{
    const quint64 bytes = spin->property("bytes").toULongLong();
    const bool same = spin->value() == std::clamp(gibShown(bytes), spin->minimum(), spin->maximum());
    return same ? bytes : quint64(spin->value()) << 30;
}

/// One entry per non-empty line.
QStringList linesOf(const QPlainTextEdit* edit)
{
    QStringList out;
    for (const QString& line : edit->toPlainText().split(QLatin1Char('\n'))) {
        if (const QString t = line.trimmed(); !t.isEmpty())
            out << t;
    }
    return out;
}

/// Exactly one http(s) endpoint and it is no node on this computer (Ed3kChain::singleRemote's
/// reading for what is typed: §4.3 wants two independent providers to agree).
bool singleRemoteEndpoint(const QStringList& urls)
{
    const auto local = [](const QUrl& url) {
        const QHostAddress ip(url.host());
        return url.host().compare(QLatin1String("localhost"), Qt::CaseInsensitive) == 0 || (!ip.isNull() && ip.isLoopback());
    };
    // usable: https, or plain http to this computer (as the daemon takes them)
    int usable = 0;
    int remote = 0;
    for (const QString& u : urls) {
        const QUrl url(u, QUrl::StrictMode);
        const QString scheme = url.scheme().toLower();
        if (!url.isValid() || url.host().isEmpty())
            continue;
        if (scheme == QLatin1String("https") || (scheme == QLatin1String("http") && local(url))) {
            ++usable;
            remote += local(url) ? 0 : 1;
        }
    }
    return usable == 1 && remote == 1;
}

/// "a b c" (IPC form) → one per line.
QString linesText(const QCborValue& v)
{
    return Preferences::rpcUrlList(v).join(QLatin1Char('\n'));
}

qint64 microOf(const QDoubleSpinBox* spin)
{
    return qint64(std::llround(spin->value() * kMicro));
}

/// A word-wrapped note in the page's text colour.
QLabel* noteLabel(const QString& text, QWidget* parent)
{
    auto* l = new QLabel(text, parent);
    l->setWordWrap(true);
    l->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return l;
}

QTreeWidget* makeTree(const QStringList& headers, const QString& stateKey, QWidget* parent)
{
    auto* t = makeFlatList(headers, stateKey, parent);
    // a few rows each: the three lists fit the page together
    t->setFixedHeight(t->fontMetrics().lineSpacing() * 7);
    return t;
}

/// Overwrites a buffer that held key bytes.
void scrub(QByteArray& b)
{
    b.fill('\0');
    b.clear();
}

/// uint256 big-endian hex → an approximate double.
double uint256Value(const QString& hex)
{
    double v = 0;
    for (const QChar c : hex)
        v = v * 16 + QString(c).toInt(nullptr, 16);
    return v;
}

/// What a captcha solver service asks for besides the password / key.
enum class SolverUser { None, Optional, Required };

/// JDownloader's solver plugins (jd/plugins/hoster/PluginForCaptchaSolver*).
struct SolverService {
    const char* host;
    const char* name;
    SolverUser user;
};

constexpr SolverService kSolverServices[] = {
    {"2captcha.com", "2Captcha", SolverUser::None},
    {"anti-captcha.com", "Anti-Captcha", SolverUser::None},
    {"capmonster.cloud", "CapMonster Cloud", SolverUser::None},
    {"azcaptcha.com", "AZcaptcha", SolverUser::None},
    {"captchas.io", "Captchas.io", SolverUser::None},
    {"9kw.eu", "9kw", SolverUser::None},
    {"deathbycaptcha.com", "DeathByCaptcha", SolverUser::Optional},   // user + password, or an API token
    {"imagetyperz.com", "ImageTyperz", SolverUser::Optional},
    {"endcaptcha.com", "EndCaptcha", SolverUser::Required},
    {"cheapcaptcha.com", "CheapCaptcha", SolverUser::Required},
};

/// JDownloader's multi-hoster plugins with a login that works without a browser (a PIN login
/// such as Debrid-Link's needs one; such a service can still be typed in).
constexpr SolverService kDebridServices[] = {
    {"real-debrid.com", "Real-Debrid", SolverUser::Required},
    {"alldebrid.com", "AllDebrid", SolverUser::None},      // API key
    {"torbox.app", "TorBox", SolverUser::None},            // API key
    {"premiumize.me", "Premiumize", SolverUser::Optional}, // customer id + API key, or the key only
    {"linksnappy.com", "LinkSnappy", SolverUser::Required},
    {"deepbrid.com", "Deepbrid", SolverUser::Required},
    {"mega-debrid.eu", "Mega-Debrid", SolverUser::Required},
    {"high-way.me", "High-Way", SolverUser::Required},
    {"premium.to", "Premium.to", SolverUser::Optional},
    {"offcloud.com", "Offcloud", SolverUser::None},        // API key
};

/// A known solver or multi-hoster service (their domains do not overlap).
const SolverService* solverService(const QString& host)
{
    for (const SolverService& sv : kSolverServices)
        if (host == QLatin1StringView(sv.host))
            return &sv;
    for (const SolverService& sv : kDebridServices)
        if (host == QLatin1StringView(sv.host))
            return &sv;
    return nullptr;
}

SolverUser solverUser(const QString& host)
{
    const SolverService* sv = solverService(host);
    return sv ? sv->user : SolverUser::Optional;
}

QString solverName(const QString& host)
{
    const SolverService* sv = solverService(host);
    return sv ? QString::fromLatin1(sv->name) : host;
}

#ifdef EMULE_HAVE_HOSTER_UPLOAD
/// Where a hoster's upload key is found; @p keyHosts: hosts and domains lockerup marks apiKey.
QString uploadKeyHint(const QString& host, const QSet<QString>& keyHosts)
{
    const auto is = [&host](const char* d) {
        return host == QLatin1StringView(d) || host.endsWith(QLatin1Char('.') + QLatin1StringView(d));
    };
    if (is("nitroflare.com"))
        return Ed3kOptionsPages::tr("Nitroflare: the user hash from the account's settings page. The password stays the "
                                    "premium key for downloads.");
    if (is("krakenfiles.com"))
        return Ed3kOptionsPages::tr("Krakenfiles: the API token from the account's API page.");
    if (is("vikingfile.com"))
        return Ed3kOptionsPages::tr("Vikingfile: the user hash from the account page. Without one uploads are anonymous.");
    if (is("buzzheavier.com"))
        return Ed3kOptionsPages::tr("Buzzheavier: the account id. Without one uploads are anonymous.");
    if (is("pixeldrain.com"))
        return Ed3kOptionsPages::tr("Pixeldrain: an API key from the account's API keys page.");
    if (is("1fichier.com"))
        return Ed3kOptionsPages::tr("1fichier: the API key from the account's parameters page.");
    if (is("gofile.io"))
        return Ed3kOptionsPages::tr("Gofile: the account token from the profile page. Without one uploads go to a guest "
                                    "account.");
    if (is("uploadcafe.com"))
        return Ed3kOptionsPages::tr("Uploadcafe: the cookies of your browser after logging in there, as one line "
                                    "(XSRF-TOKEN=...; uploadcafe-session=...). Copy them again when uploads report a "
                                    "login error.");
    if (is("streamtape.com"))
        return Ed3kOptionsPages::tr("Streamtape: API login and API key from the account settings, as <login>:<key>.");
    if (is("mixdrop.ag"))
        return Ed3kOptionsPages::tr("MixDrop: the API key from the account's API page, with the API e-mail as the user. "
                                    "Or both here as <e-mail>:<key>.");
    if (is("dropbox.com"))
        return Ed3kOptionsPages::tr("Dropbox: <app key>:<app secret>:<refresh token> of an app of your own (Dropbox App "
                                    "Console; permissions files.content.write and sharing.write).");
    if (is("drive.google.com"))
        return Ed3kOptionsPages::tr("Google Drive: <client id>:<client secret>:<refresh token> of an OAuth client of "
                                    "your own (Google Cloud Console; Drive API, scope drive.file).");
    if (is("box.com"))
        return Ed3kOptionsPages::tr("Box: <client id>:<client secret>:<user id> of an app of your own (Box Developer "
                                    "Console; client credentials grant, write access).");
    if (is("download.ru"))
        return Ed3kOptionsPages::tr("Download.ru: <app id>:<secret> of an app of your own (download.ru/api), next to the "
                                    "user and password above.");
    if (is("transfernow.net"))
        return Ed3kOptionsPages::tr("TransferNow: the API key from developers.transfernow.net. TransferNow bills API "
                                    "transfers after its trial.");
    if (is("hidrive.com"))
        return Ed3kOptionsPages::tr("HiDrive: <client id>:<client secret>:<refresh token> of an app of your own "
                                    "(developer.hidrive.com; scope user,rw). The refresh token ends after 3 months.");
    if (is("sugarsync.com"))
        return Ed3kOptionsPages::tr("SugarSync: <app id>:<access key id>:<private access key> of an app of your own "
                                    "(SugarSync Developer Console), next to the user and password above.");
    if (is("mirrorace.org") || is("mirrorace.com"))
        return Ed3kOptionsPages::tr("MirrorAce: <API key>:<API token> from the account's API page.");
    if (keyHosts.contains(host))
        return Ed3kOptionsPages::tr("This hoster uploads with an API key from its account page (on most of these "
                                    "sites: My Account › API key).");
    if (keyHosts.isEmpty())
        return {};
    return Ed3kOptionsPages::tr("Not needed for this hoster: uploads use the login above.");
}
#endif

} // namespace

QString Ed3kOptionsPages::serviceName(const QString& host)
{
    const SolverService* sv = solverService(host);
    return sv ? QString::fromLatin1(sv->name) : host;
}

Ed3kOptionsPages::Ed3kOptionsPages(IpcClient* ipc, QWidget* parent)
    : QObject(parent)
    , m_ipc(ipc)
    , m_parent(parent)
{
    m_general = buildGeneral(parent);
    m_connection = buildConnection(parent);
    m_credits = buildCredits(parent);
    m_autoCredits = buildAutoCredits(parent);
    m_names = buildNames(parent);
    m_filters = new Ed3kFilterPage(ipc, parent);   // acts at once over IPC (filter-list.md)
    m_selling = new Ed3kSellPage(ipc, parent);     // acts at once over IPC (subscription.md, batch 14)
    m_hoster = buildHoster(parent);
    m_hoster->installEventFilter(this);
    m_extended = buildExtended(parent);
    if (HosterIcons* icons = HosterIcons::of(m_ipc)) {
        // a favicon came: the account rows of that site
        connect(icons, &HosterIcons::iconChanged, this, [this, icons](const QString& host) {
            for (AccountList* list : {&m_hosterAccounts, &m_solverAccounts, &m_debridAccounts})
                for (int i = 0; list->tree && i < list->rows.size() && i < list->tree->topLevelItemCount(); ++i)
                    if (list->rows.at(i).host == host)
                        list->tree->topLevelItem(i)->setIcon(0, icons->iconWithFlag(host));
        });
    }
    if (m_ipc) {
        connect(m_ipc, &IpcClient::hosterAccountChecked, this, [this](const IpcMessage& msg) {
            applyAccountCheck(msg.fieldString(0), msg.fieldString(1), msg.fieldMap(2));
        });
        connect(m_ipc, &IpcClient::ed3kStatusChanged, this,
                [this](const IpcMessage& msg) { applyStatus(msg.fieldMap(0)); });
        connect(m_ipc, &IpcClient::ed3kNamesChanged, this, [this](const IpcMessage&) { refreshNames(); });
    }
    requestStatus();
    refreshNames();
}

Ed3kOptionsPages::~Ed3kOptionsPages() = default;

bool Ed3kOptionsPages::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_hoster && event->type() == QEvent::Show && !event->spontaneous())
        checkStaleAccounts();
    return QObject::eventFilter(watched, event);
}

void Ed3kOptionsPages::load(const QCborMap& p)
{
    m_loading = true;
    m_enabledCheck->setChecked(p.value(QStringLiteral("ed3kEnabled")).toBool(true));
    m_jointDownloadsCheck->setChecked(p.value(QStringLiteral("ed3kJointDownloads")).toBool(true));
    m_candidatesCheck->setChecked(p.value(QStringLiteral("ed3kCandidates")).toBool(true));
    m_shareUsenetCheck->setChecked(p.value(QStringLiteral("ed3kShareUsenetPosts")).toBool(true));
    m_archiveContentsCheck->setChecked(p.value(QStringLiteral("ed3kArchiveContents")).toBool(true));
    m_ownSetsWatchCheck->setChecked(p.value(QStringLiteral("ed3kOwnSetsWatch")).toBool(true));
    m_extTree->setValue(m_hashRamItem, int(p.value(QStringLiteral("ed3kHashRamMiB")).toInteger(0)));
    m_extTree->setValue(m_lowRamItem, int(p.value(QStringLiteral("ed3kHashCacheLowRamPercent")).toInteger(20)));
    const QStringList off = Preferences::rpcUrlList(p.value(QStringLiteral("ed3kExtOff")));
    for (QCheckBox* box : m_extChecks)
        box->setChecked(!off.contains(box->text()));

    m_udpPortSpin->setValue(int(p.value(QStringLiteral("ed3kUdpPort")).toInteger(0)));
    // eD2K TCP, eD2K UDP and ed3k on one number: one port, set on the Connection page
    {
        const qint64 tcp = p.value(QStringLiteral("port")).toInteger(0);
        m_joinedPort = int(tcp);
        m_portJoined = tcp != 0 && p.value(QStringLiteral("udpPort")).toInteger(0) == tcp
                       && p.value(QStringLiteral("ed3kUdpPort")).toInteger(0) == tcp;
        showPortJoined();
        requestCompatPlan();
    }
    m_extTree->setChecked(m_lanItem, p.value(QStringLiteral("ed3kLan")).toBool(false));
    m_extTree->setChecked(m_autoIndexItem, p.value(QStringLiteral("ed3kAutoIndexNode")).toBool(false));
    m_extTree->setChecked(m_forceOpenItem, p.value(QStringLiteral("ed3kForceOpen")).toBool(false));
    m_extTree->setChecked(m_kadProofItem, p.value(QStringLiteral("ed3kKadOpenProof")).toBool(true));
    m_extTree->setChecked(m_lanUnlimitedItem, p.value(QStringLiteral("ed3kLanUnlimited")).toBool(true));
    m_extTree->setChecked(m_roomStoreItem, p.value(QStringLiteral("ed3kRoomHistoryStore")).toBool(true));
    m_extTree->setValue(m_roomMaxItem, int(p.value(QStringLiteral("ed3kRoomHistoryMax")).toInteger(5000)));
    m_extTree->setChecked(m_roomGatewayItem, p.value(QStringLiteral("ed3kRoomGateway")).toBool(false));
    m_extTree->setValue(m_gatewayPuzzleItem, int(p.value(QStringLiteral("ed3kRoomGatewayPuzzleBits"))
                                                     .toInteger(Preferences::kDefaultEd3kGatewayPuzzleBits)));
    m_extTree->setChecked(m_anonEd2kItem, p.value(QStringLiteral("ed3kAnonEd2k")).toBool(false));
    m_extTree->setChecked(m_anonTorrentItem, p.value(QStringLiteral("ed3kAnonTorrent")).toBool(false));
    m_extTree->setChecked(m_anonUsenetItem, p.value(QStringLiteral("ed3kAnonUsenet")).toBool(true));
    m_extTree->setChecked(m_anonHosterItem, p.value(QStringLiteral("ed3kAnonHoster")).toBool(true));
    m_extTree->setChecked(m_joinAskFilesItem, p.value(QStringLiteral("ed3kJoinAskFiles")).toBool(false));
    m_extTree->setChecked(m_joinPremiumItem, p.value(QStringLiteral("ed3kJoinPremiumHostersOnly")).toBool(true));
    m_hiding->load(p);
    m_sitePortSpin->setValue(int(p.value(QStringLiteral("ed3kSitePort")).toInteger(0)));
    m_maxConnectionsSpin->setValue(int(p.value(QStringLiteral("ed3kMaxConnections")).toInteger(1000)));
    m_maxSourcesSpin->setValue(int(p.value(QStringLiteral("ed3kMaxSourcesPerFile")).toInteger(800)));
    m_nodeListsEdit->setPlainText(linesText(p.value(QStringLiteral("ed3kNodeLists"))));
    m_nodeListAutoCheck->setChecked(p.value(QStringLiteral("ed3kNodeListAuto")).toBool(true));
    m_nodeListAgeSpin->setValue(int(p.value(QStringLiteral("ed3kNodeListMaxAgeDays")).toInteger(30)));
    m_seedEd2kCheck->setChecked(p.value(QStringLiteral("ed3kSeedFromEd2k")).toBool(true));
    m_chaintubeRpcEdit->setPlainText(linesText(p.value(QStringLiteral("ed3kChaintubeRpc"))));
    updateChainNote();
    {
        const Ed3kMediaPrefs dm;
        const auto text = [&p](const char* key, const QStringList& def) {
            const QCborValue v = p.value(QLatin1StringView(key));
            return v.isUndefined() ? def.join(QLatin1Char(' ')) : v.toString();
        };
        m_mediaEnabledCheck->setChecked(p.value(QStringLiteral("ed3kMediaEnabled")).toBool(dm.enabled));
        m_mediaPortSpin->setValue(int(p.value(QStringLiteral("ed3kMediaPort")).toInteger(0)));
        m_mediaBindEdit->setText(text("ed3kMediaBind", dm.bind));
        m_mediaOriginsEdit->setPlainText(text("ed3kMediaOrigins", dm.origins).split(QLatin1Char(' '), Qt::SkipEmptyParts).join(QLatin1Char('\n')));
        m_mediaHostNamesEdit->setText(text("ed3kMediaHostNames", dm.hostNames));
        m_mediaFetchCombo->setCurrentIndex(int(std::clamp<qint64>(p.value(QStringLiteral("ed3kMediaFetch")).toInteger(dm.fetch), 0, 2)));
        m_mediaCacheSpin->setValue(int(std::max<qint64>(1, p.value(QStringLiteral("ed3kMediaCacheMB")).toInteger(dm.cacheMB) / 1024)));
        m_mediaTokenEdit->setText(p.value(QStringLiteral("ed3kMediaToken")).toString());
        updateMediaEnabled();
    }
    // ToDo: decide whether the user may edit the chaintube chain in the UI (see buildConnection)
    // {
    //     Ed3kChainPrefs ch;
    //     for (auto it = p.cbegin(); it != p.cend(); ++it)
    //         Preferences::applyEd3kChainKey(ch, it.key().toString(), it.value());
    //     m_ctChainIdEdit->setText(ch.chainId == 0 ? QString() : QString::number(ch.chainId));
    //     m_ctContentEdit->setText(ch.content);
    //     m_ctCommentEdit->setText(ch.comment);
    //     m_ctVoteEdit->setText(ch.vote);
    //     m_ctForwarderEdit->setText(ch.forwarder);
    // }

    Ed3kCreditPrefs c;
    for (auto it = p.cbegin(); it != p.cend(); ++it)
        Preferences::applyEd3kCreditKey(c, it.key().toString(), it.value());
    m_chainIdEdit->setText(c.chainId == 0 ? QString() : QString::number(c.chainId));
    m_contractEdit->setText(c.contract);
    m_creditRpcEdit->setPlainText(linesText(p.value(QStringLiteral("ed3kCreditRpc"))));
    m_quorumSpin->setValue(int(c.quorum));
    m_bidSpin->setValue(double(c.bidMaxPrice) / kMicro);
    m_sellFloorSpin->setValue(double(c.sellFloor) / kMicro);
    m_sellSlotsSpin->setValue(int(c.sellSlots));
    m_autoBidCheck->setChecked(c.autoBid);
    m_autoFactorSpin->setValue(c.autoFactor / 10.0);
    m_autoThresholdSpin->setValue(int(std::min<uint64>(c.autoThreshold, uint64(m_autoThresholdSpin->maximum()))));
    updateAutoCredits();

    Ed3kHosterPrefs h;
    for (auto it = p.cbegin(); it != p.cend(); ++it)
        Preferences::applyEd3kHosterKey(h, it.key().toString(), it.value());
    m_hosterEnabledCheck->setChecked(h.enabled);
    m_hosterSingleCheck->setChecked(h.singleTransfer);
    updateJavaButtons();
    updateHosterNodeHint();
    m_hosterStreamsSpin->setValue(int(h.maxStreams));
    m_hosterPerHosterSpin->setValue(int(h.maxPerHoster));
    m_hosterDownShareSpin->setValue(h.downRateShare);
    m_hosterDownMaxSpin->setValue(h.downMaxRate);
    m_hosterPuzzlesCheck->setChecked(h.askPuzzles);
    m_hosterGenericCheck->setChecked(h.genericHttp);
    m_hosterDirectCheck->setChecked(h.direct);
    m_hosterPeersCheck->setChecked(h.fromPeers);
    m_hosterCheckLinksCheck->setChecked(h.checkSearchLinks);
    m_hosterExtractCheck->setChecked(h.extract);
    m_hosterDeleteArchivesCheck->setChecked(h.deleteArchives);
    m_extTree->setChecked(m_hosterKeepWritesItem, h.keepWritesAtStop);
    m_hosterShareCheck->setChecked(h.shareFiles);
    m_hosterDeleteArchivesCheck->setEnabled(h.extract);
    m_hosterClipboardCheck->setChecked(h.clipboard);
    m_linkGrabberCheck->setChecked(h.linkGrabber);
    m_grabAllCheck->setChecked(h.grabAll);
    m_grabAllCheck->setEnabled(h.linkGrabber);
    m_publishLinksCheck->setChecked(h.publishLinks);
    m_javaEdit->setText(h.java);
    m_autoJavaCheck->setChecked(h.autoJava);
    m_resolverAutoUpdateCheck->setChecked(h.autoUpdate);
    m_hosterAccounts.rows.clear();
    for (const Ed3kHosterAccount& a : h.accounts) {
        HosterAccountRow r{a.host, a.user};
        r.hasUploadKey = a.hasUploadKey || !a.uploadKey.isEmpty();
        r.chunkedUpload = a.chunkedUpload;
        r.proxy = a.proxy;
        r.proxyShare = a.proxyShare;
        r.proxyReserve = qint64(a.proxyReserve);
        r.proxyFallbackCap = qint64(a.proxyFallbackCap);
        m_hosterAccounts.rows.append(r);
    }
    fillAccounts(m_hosterAccounts);
    m_proxyBuyCombo->setCurrentIndex(std::clamp(h.proxyBuy, 0, 2));
    m_proxyBuyPriceSpin->setValue(double(h.proxyBuyMaxPrice) / 1e6);
    setGib(m_proxyBuyRootlessSpin, h.proxyBuyRootlessCap);
    m_proxyBuySamplesCheck->setChecked(h.proxyBuySamples);
    setGib(m_proxyCacheSpin, h.proxyCache);
    m_proxySeedCheck->setChecked(h.proxyCacheSeed);
    m_proxyFloorSpin->setValue(double(h.proxyFloor) / 1e6);
    setGib(m_proxyMaxSizeSpin, h.proxyMaxSize);
    m_proxyDirEdit->setText(h.proxyCacheDir);
    m_proxyDenyEdit->setText(h.proxyDeny);
    m_solversCheck->setChecked(h.solversEnabled);
    m_localOcrCheck->setChecked(h.localOcr);
    m_solverAccounts.rows.clear();
    for (const Ed3kHosterAccount& a : h.solvers)
        m_solverAccounts.rows.append({a.host, a.user});
    fillAccounts(m_solverAccounts);
    m_debridCheck->setChecked(h.debridEnabled);
    m_debridGroup->setEnabled(h.debridEnabled);
    m_debridAccounts.rows.clear();
    for (const Ed3kHosterAccount& a : h.debrid)
        m_debridAccounts.rows.append({a.host, a.user});
    fillAccounts(m_debridAccounts);
    fillDebridHosts();
    m_loading = false;
    requestStatus();   // the rows are new: their checks
}

void Ed3kOptionsPages::appendTo(IpcMessage& req) const
{
    const auto put = [&req](const char* key, const QCborValue& v) {
        req.append(QString::fromLatin1(key));
        req.append(v);
    };
    put("ed3kEnabled", m_enabledCheck->isChecked());
    put("ed3kJointDownloads", m_jointDownloadsCheck->isChecked());
    put("ed3kCandidates", m_candidatesCheck->isChecked());
    put("ed3kShareUsenetPosts", m_shareUsenetCheck->isChecked());
    put("ed3kArchiveContents", m_archiveContentsCheck->isChecked());
    put("ed3kOwnSetsWatch", m_ownSetsWatchCheck->isChecked());
    put("ed3kHashRamMiB", qint64(m_extTree->value(m_hashRamItem)));
    put("ed3kHashCacheLowRamPercent", qint64(m_extTree->value(m_lowRamItem)));
    put("ed3kExtOff", extOff().join(QLatin1Char(' ')));
    if (!m_portJoined)   // joined: the Connection page sends it
        put("ed3kUdpPort", qint64(m_udpPortSpin->value()));
    put("ed3kLan", m_extTree->isChecked(m_lanItem));
    put("ed3kAutoIndexNode", m_extTree->isChecked(m_autoIndexItem));
    put("ed3kForceOpen", m_extTree->isChecked(m_forceOpenItem));
    put("ed3kKadOpenProof", m_extTree->isChecked(m_kadProofItem));
    put("ed3kLanUnlimited", m_extTree->isChecked(m_lanUnlimitedItem));
    put("ed3kRoomHistoryStore", m_extTree->isChecked(m_roomStoreItem));
    put("ed3kRoomHistoryMax", qint64(m_extTree->value(m_roomMaxItem)));
    put("ed3kRoomGateway", m_extTree->isChecked(m_roomGatewayItem));
    put("ed3kRoomGatewayPuzzleBits", qint64(m_extTree->value(m_gatewayPuzzleItem)));
    put("ed3kAnonEd2k", m_extTree->isChecked(m_anonEd2kItem));
    put("ed3kAnonTorrent", m_extTree->isChecked(m_anonTorrentItem));
    put("ed3kAnonUsenet", m_extTree->isChecked(m_anonUsenetItem));
    put("ed3kAnonHoster", m_extTree->isChecked(m_anonHosterItem));
    put("ed3kJoinAskFiles", m_extTree->isChecked(m_joinAskFilesItem));
    put("ed3kJoinPremiumHostersOnly", m_extTree->isChecked(m_joinPremiumItem));
    m_hiding->appendTo(req);
    put("ed3kSitePort", qint64(m_sitePortSpin->value()));
    put("ed3kMaxConnections", qint64(m_maxConnectionsSpin->value()));
    put("ed3kMaxSourcesPerFile", qint64(m_maxSourcesSpin->value()));
    put("ed3kNodeLists", linesOf(m_nodeListsEdit).join(QLatin1Char(' ')));
    put("ed3kNodeListAuto", m_nodeListAutoCheck->isChecked());
    put("ed3kNodeListMaxAgeDays", qint64(m_nodeListAgeSpin->value()));
    put("ed3kSeedFromEd2k", m_seedEd2kCheck->isChecked());
    put("ed3kChaintubeRpc", linesOf(m_chaintubeRpcEdit).join(QLatin1Char(' ')));
    {
        const Ed3kMediaPrefs m = mediaPrefs();
        put("ed3kMediaEnabled", m.enabled);
        put("ed3kMediaPort", qint64(m.port));
        put("ed3kMediaBind", m.bind.join(QLatin1Char(' ')));
        put("ed3kMediaOrigins", m.origins.join(QLatin1Char(' ')));
        put("ed3kMediaHostNames", m.hostNames.join(QLatin1Char(' ')));
        put("ed3kMediaFetch", qint64(m.fetch));
        put("ed3kMediaCacheMB", qint64(m.cacheMB));
        put("ed3kMediaToken", m.token);
    }
    // ToDo: chaintube chain not in the UI for now: the daemon keeps what it has
    // {
    //     const Ed3kChainPrefs ch = chainPrefs();
    //     put("ed3kChainId", QString::number(ch.chainId));   // a u64: as text
    //     put("ed3kChainContent", ch.content);
    //     put("ed3kChainComment", ch.comment);
    //     put("ed3kChainVote", ch.vote);
    //     put("ed3kChainForwarder", ch.forwarder);
    // }
    put("ed3kCreditRpc", linesOf(m_creditRpcEdit).join(QLatin1Char(' ')));
    const Ed3kCreditPrefs c = creditPrefs();
    put("ed3kCreditChainId", QString::number(c.chainId));   // a u64: as text
    put("ed3kCreditContract", c.contract);
    put("ed3kCreditQuorum", qint64(c.quorum));
    put("ed3kCreditBidMaxPrice", qint64(c.bidMaxPrice));
    put("ed3kCreditSellFloor", qint64(c.sellFloor));
    put("ed3kCreditSellSlots", qint64(c.sellSlots));
    put("ed3kCreditAutoBid", c.autoBid);
    put("ed3kCreditAutoFactor", c.autoFactor / 10.0);
    put("ed3kCreditAutoThreshold", qint64(c.autoThreshold));
    const Ed3kHosterPrefs h = hosterPrefs();
    put("ed3kHosterEnabled", h.enabled);
    put("ed3kHosterSingleTransfer", h.singleTransfer);
    put("ed3kHosterJava", h.java);
    put("ed3kHosterAutoJava", h.autoJava);
    put("ed3kHosterMaxStreams", qint64(h.maxStreams));
    put("ed3kHosterMaxPerHoster", qint64(h.maxPerHoster));
    put("ed3kHosterDownloadRateShare", qint64(h.downRateShare));
    put("ed3kHosterDownloadMaxRate", qint64(h.downMaxRate));
    put("ed3kHosterPuzzles", h.askPuzzles);
    put("ed3kHosterGenericHttp", h.genericHttp);
    put("ed3kHosterDirect", h.direct);
    put("ed3kHosterPublishLinks", h.publishLinks);
    put("ed3kHosterFromPeers", h.fromPeers);
    put("ed3kHosterCheckSearchLinks", h.checkSearchLinks);
    put("ed3kHosterExtract", h.extract);
    put("ed3kHosterShareFiles", h.shareFiles);
    put("ed3kHosterDeleteArchives", h.deleteArchives);
    put("ed3kHosterKeepWritesAtStop", h.keepWritesAtStop);
    put("ed3kHosterClipboard", h.clipboard);
    put("ed3kHosterLinkGrabber", h.linkGrabber);
    put("ed3kHosterGrabAll", h.grabAll);
    put("ed3kHosterAutoUpdate", h.autoUpdate);
    put("ed3kHosterAccounts", accountRows(m_hosterAccounts));
    put("ed3kHosterSolversEnabled", h.solversEnabled);
    put("ed3kHosterLocalOcr", h.localOcr);
    put("ed3kHosterSolvers", accountRows(m_solverAccounts));
    put("ed3kHosterDebridEnabled", h.debridEnabled);
    put("ed3kHosterDebrid", accountRows(m_debridAccounts));
    put("ed3kHosterProxyBuy", h.proxyBuy);
    put("ed3kHosterProxyBuyMaxPrice", qint64(h.proxyBuyMaxPrice));
    put("ed3kHosterProxyBuyRootlessCap", qint64(h.proxyBuyRootlessCap));
    put("ed3kHosterProxyBuySamples", h.proxyBuySamples);
    put("ed3kHosterProxyCache", qint64(h.proxyCache));
    put("ed3kHosterProxyCacheSeed", h.proxyCacheSeed);
    put("ed3kHosterProxyFloor", qint64(h.proxyFloor));
    put("ed3kHosterProxyMaxSize", qint64(h.proxyMaxSize));
    put("ed3kHosterProxyCacheDir", h.proxyCacheDir);
    put("ed3kHosterProxyDeny", h.proxyDeny);
}

void Ed3kOptionsPages::saveLocal() const
{
    thePrefs.setEd3kEnabled(m_enabledCheck->isChecked());
    thePrefs.setEd3kJointDownloads(m_jointDownloadsCheck->isChecked());
    thePrefs.setEd3kCandidates(m_candidatesCheck->isChecked());
    thePrefs.setEd3kShareUsenetPosts(m_shareUsenetCheck->isChecked());
    thePrefs.setEd3kArchiveContents(m_archiveContentsCheck->isChecked());
    thePrefs.setEd3kOwnSetsWatch(m_ownSetsWatchCheck->isChecked());
    thePrefs.setEd3kHashRamMiB(m_extTree->value(m_hashRamItem));
    thePrefs.setEd3kHashCacheLowRamPercent(m_extTree->value(m_lowRamItem));
    thePrefs.setEd3kExtOff(extOff());
    if (!m_portJoined && m_udpPortSpin->value() > 0)
        thePrefs.setEd3kUdpPort(uint16(m_udpPortSpin->value()));
    thePrefs.setEd3kLan(m_extTree->isChecked(m_lanItem));
    thePrefs.setEd3kAutoIndexNode(m_extTree->isChecked(m_autoIndexItem));
    thePrefs.setEd3kForceOpen(m_extTree->isChecked(m_forceOpenItem));
    thePrefs.setEd3kKadOpenProof(m_extTree->isChecked(m_kadProofItem));
    thePrefs.setEd3kLanUnlimited(m_extTree->isChecked(m_lanUnlimitedItem));
    thePrefs.setEd3kRoomHistoryStore(m_extTree->isChecked(m_roomStoreItem));
    thePrefs.setEd3kRoomHistoryMax(m_extTree->value(m_roomMaxItem));
    thePrefs.setEd3kRoomGateway(m_extTree->isChecked(m_roomGatewayItem));
    thePrefs.setEd3kRoomGatewayPuzzleBits(m_extTree->value(m_gatewayPuzzleItem));
    thePrefs.setEd3kAnonEd2k(m_extTree->isChecked(m_anonEd2kItem));
    thePrefs.setEd3kAnonTorrent(m_extTree->isChecked(m_anonTorrentItem));
    thePrefs.setEd3kAnonUsenet(m_extTree->isChecked(m_anonUsenetItem));
    thePrefs.setEd3kAnonHoster(m_extTree->isChecked(m_anonHosterItem));
    thePrefs.setEd3kJoinAskFiles(m_extTree->isChecked(m_joinAskFilesItem));
    thePrefs.setEd3kJoinPremiumHostersOnly(m_extTree->isChecked(m_joinPremiumItem));
    m_hiding->saveLocal();
    if (m_sitePortSpin->value() > 0)
        thePrefs.setEd3kSitePort(uint16(m_sitePortSpin->value()));
    thePrefs.setEd3kMaxConnections(m_maxConnectionsSpin->value());
    thePrefs.setEd3kMaxSourcesPerFile(m_maxSourcesSpin->value());
    thePrefs.setEd3kNodeLists(linesOf(m_nodeListsEdit));
    thePrefs.setEd3kChaintubeRpc(linesOf(m_chaintubeRpcEdit));
    {
        Ed3kMediaPrefs m = mediaPrefs();
        m.followsPerMinute = thePrefs.ed3kMedia().followsPerMinute;   // YAML only
        m.fetchMaxMB = thePrefs.ed3kMedia().fetchMaxMB;               // YAML only
        if (m.port == 0)
            m.port = thePrefs.ed3kMedia().port;   // Random: the one picked stays
        thePrefs.setEd3kMedia(m);
    }
    // thePrefs.setEd3kChain(chainPrefs());   // ToDo: chaintube chain not in the UI for now
    thePrefs.setEd3kCreditRpc(linesOf(m_creditRpcEdit));
    Ed3kCreditPrefs credit = creditPrefs();
    credit.useCredits = thePrefs.ed3kCredit().useCredits;   // YAML only
    credit.visibleReadS = thePrefs.ed3kCredit().visibleReadS;   // YAML only
    thePrefs.setEd3kCredit(credit);
    Ed3kHosterPrefs h = hosterPrefs();
    // without a daemon the stored passwords are here: keep those not typed again, and the
    // session of an unchanged login
    const Ed3kHosterPrefs old = thePrefs.ed3kHoster();
    const auto keep = [](QList<Ed3kHosterAccount>& list, const QList<Ed3kHosterAccount>& before) {
        for (Ed3kHosterAccount& a : list)
            for (const Ed3kHosterAccount& o : before) {
                if (o.host != a.host || o.user != a.user)
                    continue;
                if (a.password.isEmpty())
                    a.password = o.password;
                if (a.password == o.password)
                    a.session = o.session;
                // not typed, not cleared: the stored upload key stays
                if (a.uploadKey.isEmpty() && a.hasUploadKey)
                    a.uploadKey = o.uploadKey;
            }
    };
    keep(h.accounts, old.accounts);
    keep(h.solvers, old.solvers);
    keep(h.debrid, old.debrid);
    thePrefs.setEd3kHoster(h);
}

bool Ed3kOptionsPages::validate()
{
    const QString contract = m_contractEdit->text().trimmed();
    static const QRegularExpression kAddress(QStringLiteral("^0[xX][0-9a-fA-F]{40}$"));
    if (!contract.isEmpty() && !kAddress.match(contract).hasMatch()) {
        emit showPage(m_credits);
        m_contractEdit->setFocus();
        QMessageBox::warning(m_parent, tr("ed3k credits"),
                             tr("The ledger contract is an address: 0x and 40 hexadecimal digits."));
        return false;
    }
    bool ok = true;
    const QString chain = m_chainIdEdit->text().trimmed();
    if (!chain.isEmpty())
        chain.toULongLong(&ok);
    if (!ok) {
        emit showPage(m_credits);
        m_chainIdEdit->setFocus();
        QMessageBox::warning(m_parent, tr("ed3k credits"), tr("The chain ID is a whole number."));
        return false;
    }
    // chaintube (chaintube.md §4.2): each contract empty or an address
    // ToDo: back when the chain is editable in the UI again (see buildConnection)
    // for (QLineEdit* e : {m_ctContentEdit, m_ctCommentEdit, m_ctVoteEdit, m_ctForwarderEdit}) {
    //     if (const QString t = e->text().trimmed(); !t.isEmpty() && !kAddress.match(t).hasMatch()) {
    //         emit showPage(m_connection);
    //         e->setFocus();
    //         QMessageBox::warning(m_parent, tr("Chaintube"), tr("A contract is an address: 0x and 40 hexadecimal digits."));
    //         return false;
    //     }
    // }
    restoreChainUrls();
    return true;
}

QWidget* Ed3kOptionsPages::filtersPage() const
{
    return m_filters;
}

QWidget* Ed3kOptionsPages::sellingPage() const
{
    return m_selling;
}

QWidget* Ed3kOptionsPages::buildGeneral(QWidget* parent)
{
    auto* page = new QWidget(parent);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(4, 4, 4, 4);

    m_enabledCheck = new QCheckBox(tr("Enable the ed3k node"), page);
    m_enabledCheck->setToolTip(tr("Runs the ed3k node (packmule) in the core, on the eD2K UDP port or one of its own. "
                                  "It finds other nodes over Kad and serves the shared files."));
    layout->addWidget(m_enabledCheck);
    m_runningLabel = noteLabel(QString(), page);
    layout->addWidget(m_runningLabel);

    auto* shareGroup = new QGroupBox(tr("Sharing"), page);
    auto* shareLayout = new QVBoxLayout(shareGroup);
    // was: "Share the shared files over ed3k too": YAML only now (ed3k.shareFiles, default on)
    m_shareUsenetCheck = new QCheckBox(tr("Share Usenet posts over ed3k too"), shareGroup);
    m_shareUsenetCheck->setToolTip(tr("Off: the files of Usenet downloads are still shared, but not their article "
                                      "lists, post sets or nzb records."));
    shareLayout->addWidget(m_shareUsenetCheck);
    m_archiveContentsCheck = new QCheckBox(tr("Publish what unpacked archives hold"), shareGroup);
    m_archiveContentsCheck->setToolTip(tr("Lists the files of each archive unpacked here (hoster, Usenet, torrent) in ed3k, "
                                          "so others can see and pick them before downloading. No links or "
                                          "message IDs are published."));
    shareLayout->addWidget(m_archiveContentsCheck);
    m_ownSetsWatchCheck = new QCheckBox(tr("Publish a new version of my updatable ed3k folders when they change"), shareGroup);
    m_ownSetsWatchCheck->setToolTip(tr("Watches the folders of My ed3k Folders: files added, changed or removed there "
                                       "publish a new version of the ed3k folder."));
    shareLayout->addWidget(m_ownSetsWatchCheck);
    // §10.3 Declining (declined-records.md): decline.txt of the core, saved at once
    auto* declineRow = new QHBoxLayout;
    declineRow->addWidget(noteLabel(tr("Records not held for others, not published and asked about before downloading."),
                                    shareGroup), 1);
    auto* declineBtn = new QPushButton(tr("Declined records..."), shareGroup);
    connect(declineBtn, &QPushButton::clicked, this, [this] {
        Ed3kDeclineDialog dlg(m_ipc, m_parent);
        dlg.exec();
    });
    declineRow->addWidget(declineBtn, 0, Qt::AlignTop);
    shareLayout->addLayout(declineRow);
    layout->addWidget(shareGroup);

    // batch 15, hops.md §1: the global switch, one hop count for every use
    m_hiding = new Ed3kHidingGroup(m_ipc, page);
    connect(m_hiding, &Ed3kHidingGroup::changed, this, [this] {
        if (!m_loading)
            emit changed();
    });
    connect(m_hiding, &Ed3kHidingGroup::keyChanged, this, &Ed3kOptionsPages::requestStatus);
    layout->addWidget(m_hiding);

    // eD2K compat (Protocol.md §14): derived user hash, one port for eD2K and ed3k
    auto* compatGroup = new QGroupBox(tr("eD2K compatibility"), page);
    auto* compatOuter = new QVBoxLayout(compatGroup);
    auto* compatLayout = new QHBoxLayout;
    compatOuter->addLayout(compatLayout);
    m_compatLabel = noteLabel(tr("One port for eD2K and ed3k, and a user hash that tells eD2K peers this client "
                                 "also speaks ed3k."), compatGroup);
    compatLayout->addWidget(m_compatLabel, 1);
    m_compatBtn = new QPushButton(tr("Migrate..."), compatGroup);
    m_compatBtn->setToolTip(tr("Shows the changes for this configuration and asks before making them."));
    connect(m_compatBtn, &QPushButton::clicked, this, &Ed3kOptionsPages::migrateEd2kCompat);
    compatLayout->addWidget(m_compatBtn, 0, Qt::AlignTop);
    // §14.4: one download from both networks
    m_jointDownloadsCheck = new QCheckBox(tr("Download eD2K files from ed3k peers too"), compatGroup);
    m_jointDownloadsCheck->setToolTip(tr("Finds the ed3k copy of each eD2K download by its eD2K hash and fetches the "
                                         "missing parts there too. A source that also speaks ed3k is used over ed3k."));
    compatOuter->addWidget(m_jointDownloadsCheck);
    m_candidatesCheck = new QCheckBox(tr("Enable candidate files download"), compatGroup);
    m_candidatesCheck->setToolTip(
        tr("<p>eD2K, ed3k and torrent downloads short of sources also try files of other networks (ed3k, eD2K, torrents) that "
           "have exactly the same size and a like name. Search results found on eD2K and as a torrent are shown as one row.</p>"
           "<p>This is weaker than an ALIAS record. An ALIAS is signed by somebody who had the complete file, or checked its data, "
           "under both hashes. It is found by the exact hash, also when the file was renamed. A candidate is only a guess: nobody "
           "says that it is the same file, a renamed copy is not found, and the search shows the file name to the networks asked. "
           "So ALIAS records are tried first.</p>"
           "<p>The hash you added always wins: a candidate may only fetch two parts (or pieces) until its data passes that hash. If it turns out to "
           "be another file, it is discarded and the download goes on without it. It needs the space of a second copy meanwhile. "
           "Not used while hiding. eD2K downloads need the option above too.</p>"));
    compatOuter->addWidget(m_candidatesCheck);
    layout->addWidget(compatGroup);

    // ToDo: decide which extensions the user can switch. Until then none are shown:
    // m_extChecks stays empty, so extOff() is empty and every extension is on
    // auto* extGroup = new QGroupBox(tr("Extensions"), page);
    // auto* extLayout = new QVBoxLayout(extGroup);
    // extLayout->addWidget(noteLabel(tr("Optional parts of the ed3k protocol. A change restarts the node."), extGroup));
    // // one box per extension, three columns (no list: fits the page without scrolling)
    // auto* grid = new QGridLayout;
    // const QStringList names = Preferences::ed3kExtensionNames();
    // const int rows = int((names.size() + 2) / 3);
    // for (int n = 0; n < names.size(); ++n) {
    //     auto* box = new QCheckBox(names.at(n), extGroup);
    //     m_extChecks.append(box);
    //     grid->addWidget(box, n % rows, n / rows);
    // }
    // extLayout->addLayout(grid);
    // layout->addWidget(extGroup);
    layout->addStretch();

    for (QCheckBox* box : {m_enabledCheck, m_shareUsenetCheck, m_archiveContentsCheck, m_ownSetsWatchCheck,
                           m_jointDownloadsCheck, m_candidatesCheck})
        connect(box, &QCheckBox::toggled, this, [this] {
            if (!m_loading)
                emit changed();
        });
    for (QCheckBox* box : m_extChecks)
        connect(box, &QCheckBox::toggled, this, [this] {
            if (!m_loading)
                emit changed();
        });
    return page;
}

QWidget* Ed3kOptionsPages::buildConnection(QWidget* parent)
{
    auto* page = new QWidget(parent);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(4, 4, 4, 4);

    auto* portGroup = new QGroupBox(tr("Ports"), page);
    auto* portForm = new QFormLayout(portGroup);
    m_udpPortSpin = new QSpinBox(portGroup);
    m_udpPortSpin->setRange(0, 65535);
    m_udpPortSpin->setSpecialValueText(tr("Random"));
    m_udpPortSpin->setToolTip(tr("UDP port of the ed3k node. On the eD2K UDP port it shares that socket. A change restarts the node."));
    auto* udpRow = new QHBoxLayout;
    udpRow->addWidget(m_udpPortSpin);
    m_udpPortJoinedLabel = new QLabel(portGroup);
    m_udpPortJoinedLabel->setToolTip(tr("ed3k shares the eD2K TCP/UDP port; change it on the Connection page."));
    m_udpPortJoinedLabel->setVisible(false);
    udpRow->addWidget(m_udpPortJoinedLabel);
    udpRow->addStretch();
    // a row of their own: beside the port the page is too wide once it scrolls
    auto* testRow = new QHBoxLayout;
    auto* testBtn = new QPushButton(tr("Test Ports"), portGroup);
    testBtn->setToolTip(tr("Asks emule-qt.org whether the UDP port the node uses now is reachable. ed3k needs only "
                           "UDP. Apply a changed port first.")
                        + QLatin1Char('\n') + PortTest::NetworkTest::othersText());
    connect(testBtn, &QPushButton::clicked, this, [this, testBtn] {
        PortTest::NetworkTest::run(m_ipc, m_parent, testBtn, PortTest::Network::Ed3k, /*others*/ true);
    });
    testRow->addWidget(testBtn);
    auto* routerBtn = new QPushButton(tr("Open Router"), portGroup);
    routerBtn->setToolTip(tr("Opens the web page of this computer's router, where ports are forwarded"));
    connect(routerBtn, &QPushButton::clicked, this, [this] { RouterPage::open(m_parent); });
    testRow->addWidget(routerBtn);
    testRow->addStretch();
    portForm->addRow(tr("UDP port:"), udpRow);
    portForm->addRow(QString(), testRow);
    m_sitePortSpin = new QSpinBox(portGroup);
    m_sitePortSpin->setRange(0, 65535);
    m_sitePortSpin->setSpecialValueText(tr("Random"));
    m_sitePortSpin->setToolTip(tr("TCP port of the local website server (this computer only). It is part of every "
                                  "site's address: a change loses what sites stored in the browser."));
    portForm->addRow(tr("Website server port:"), m_sitePortSpin);
    if (auto* vpn = VpnPromo::label(VpnPromo::Pitch::HighId, portGroup))
        portForm->addRow(vpn);
    layout->addWidget(portGroup);

    // apart from eD2K's Connection page limits: ed3k connections and sources are counted on their own
    auto* limitGroup = new QGroupBox(tr("Limits"), page);
    // both boxes are small: one row
    auto* limitRow = new QHBoxLayout(limitGroup);
    m_maxConnectionsSpin = new QSpinBox(limitGroup);
    m_maxConnectionsSpin->setRange(0, 65535);
    m_maxConnectionsSpin->setSpecialValueText(tr("no limit"));
    m_maxConnectionsSpin->setToolTip(
        tr("Open ed3k connections at most. When full, a new one closes the connection idle the longest; "
           "transfers are never closed for it. 0 = no limit."));
    limitRow->addWidget(new QLabel(tr("Max. connections:"), limitGroup));
    limitRow->addWidget(m_maxConnectionsSpin);
    limitRow->addSpacing(16);
    m_maxSourcesSpin = new QSpinBox(limitGroup);
    m_maxSourcesSpin->setRange(0, 65535);
    m_maxSourcesSpin->setSpecialValueText(tr("no limit"));
    m_maxSourcesSpin->setToolTip(
        tr("ed3k sources per download at most, counting queued sources and those waiting while another of "
           "your downloads uses them. Over it, waiting ones are dropped first; a queued one goes to another of "
           "your downloads waiting for that source, if any. Downloading sources stay. A limit set on a file "
           "replaces it. 0 = no limit."));
    limitRow->addWidget(new QLabel(tr("Max. sources per file:"), limitGroup));
    limitRow->addWidget(m_maxSourcesSpin);
    limitRow->addStretch();
    layout->addWidget(limitGroup);

    auto* findGroup = new QGroupBox(tr("Finding nodes"), page);
    auto* findLayout = new QVBoxLayout(findGroup);
    findLayout->addWidget(noteLabel(tr("Node lists for the first contact, one ed3k:nodes link per line:"), findGroup));
    m_nodeListsEdit = new QPlainTextEdit(findGroup);
    m_nodeListsEdit->setPlaceholderText(QStringLiteral("ed3k:nodes?url=…&key=…"));
    m_nodeListsEdit->setFixedHeight(m_nodeListsEdit->fontMetrics().lineSpacing() * 2 + 12);
    findLayout->addWidget(m_nodeListsEdit);
    // bootstrap.md §1, §2: the automatic fetch, the age a list may have, eD2K peers as seeds.
    // Hidden, YAML only (defaults on, 30 days); still loaded and saved so the values round-trip.
    m_nodeListAutoCheck = new QCheckBox(tr("Fetch node lists automatically when few nodes answer"), findGroup);
    m_nodeListAutoCheck->hide();
    findLayout->addWidget(m_nodeListAutoCheck);
    m_nodeListAgeSpin = new QSpinBox(findGroup);
    m_nodeListAgeSpin->setRange(0, 3650);
    m_nodeListAgeSpin->setSuffix(tr(" days"));
    m_nodeListAgeSpin->setSpecialValueText(tr("no limit"));
    m_nodeListAgeSpin->setToolTip(tr("Fetched or opened node lists older than this are refused. "
                                     "The node list that comes with eMule Qt has no limit."));
    auto* ageWidget = new QWidget(findGroup);
    auto* ageRow = new QHBoxLayout(ageWidget);
    ageRow->setContentsMargins(0, 0, 0, 0);
    ageRow->addWidget(new QLabel(tr("Refuse node lists older than:"), ageWidget));
    m_nodeListAgeSpin->setParent(ageWidget);
    ageRow->addWidget(m_nodeListAgeSpin);
    ageRow->addStretch();
    ageWidget->hide();
    findLayout->addWidget(ageWidget);
    m_seedEd2kCheck = new QCheckBox(tr("Seed ed3k Kad from eD2K peers that speak ed3k"), findGroup);
    m_seedEd2kCheck->setToolTip(tr("While ed3k Kad has fewer than 10 contacts, eD2K peers whose user hash shows "
                                   "they also run ed3k are asked for ed3k nodes."));
    m_seedEd2kCheck->hide();
    findLayout->addWidget(m_seedEd2kCheck);
    // bootstrap.md §3 "By hand": a node list file a user handed on (batch 15)
    auto* openListBtn = new QPushButton(tr("Open Node List File..."), findGroup);
    openListBtn->setObjectName(QStringLiteral("ed3kOpenNodeList"));
    openListBtn->setToolTip(tr("Uses the nodes of an ed3k node list file (.ed3knod) someone gave you to find ed3k nodes. "
                               "Open only a file of someone you trust."));
    connect(openListBtn, &QPushButton::clicked, this, [this] {
        const QString path = FileDialogs::openFile(
            m_parent, QStringLiteral("ed3kNodeListOpen"), tr("Open ed3k Node List"),
            tr("ed3k node lists (*.ed3knod);;All files (*)"));
        if (!path.isEmpty())
            Ed3kLinkActions::sendNodeListFile(m_parent, m_ipc, path);
    });
    auto* openListRow = new QHBoxLayout;
    openListRow->addWidget(openListBtn);
    openListRow->addStretch();
    findLayout->addLayout(openListRow);
    layout->addWidget(findGroup);

    // apart from chaintube's: another chain, and a chain node serves only the chains it follows
    auto* creditGroup = new QGroupBox(tr("Credits ledger"), page);
    auto* creditLayout = new QVBoxLayout(creditGroup);
    creditLayout->addWidget(noteLabel(tr("JSON-RPC endpoints of the credits ledger, one URL per line (https, or http "
                                         "to a node on this computer)."),
                                      creditGroup));
    m_creditRpcEdit = new QPlainTextEdit(creditGroup);
    m_creditRpcEdit->setObjectName(QStringLiteral("ed3kCreditRpc"));
    m_creditRpcEdit->setPlaceholderText(QStringLiteral("https://<host>/ext/bc/<blockchain ID>/rpc"));
    m_creditRpcEdit->setToolTip(tr("JSON-RPC endpoints of the ledger, one URL per line, best of different operators. "
                                   "They go through the proxy you configured. Without one, receipts are signed and kept, "
                                   "nothing is offered or settled."));
    m_creditRpcEdit->setFixedHeight(m_creditRpcEdit->fontMetrics().lineSpacing() * 3 + 12);
    creditLayout->addWidget(m_creditRpcEdit);
    layout->addWidget(creditGroup);

    auto* chainGroup = new QGroupBox(tr("Chaintube"), page);
    auto* chainLayout = new QVBoxLayout(chainGroup);
    chainLayout->addWidget(noteLabel(tr("JSON-RPC endpoints of the chaintube chain, one URL per line (https, or http "
                                        "to a node on this computer)."),
                                     chainGroup));
    m_chaintubeRpcEdit = new QPlainTextEdit(chainGroup);
    m_chaintubeRpcEdit->setPlaceholderText(QStringLiteral("https://…"));
    m_chaintubeRpcEdit->setFixedHeight(m_chaintubeRpcEdit->fontMetrics().lineSpacing() * 2 + 12);
    chainLayout->addWidget(m_chaintubeRpcEdit);
    m_chainSingleNote = noteLabel(tr("Only one remote endpoint: nothing checks its answers. Two endpoints of independent "
                                     "providers are recommended, or a chain node on this computer."),
                                  chainGroup);
    m_chainSingleNote->setVisible(false);
    chainLayout->addWidget(m_chainSingleNote);
    m_chainRefusedLabel = noteLabel({}, chainGroup);
    m_chainRefusedLabel->setTextFormat(Qt::PlainText);
    m_chainRefusedLabel->setVisible(false);
    chainLayout->addWidget(m_chainRefusedLabel);
    connect(m_chaintubeRpcEdit, &QPlainTextEdit::textChanged, this, &Ed3kOptionsPages::updateChainNote);
    // ToDo: decide whether the user may edit the chaintube chain in the UI; only the JSON-RPC
    // endpoints for now, the daemon keeps the rest (load/appendTo/saveLocal/validate likewise)
    // // the network's parameters (§4.2): no defaults; a test deployment is named in the spec
    // auto* chainForm = new QFormLayout;
    // chainForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    // m_ctChainIdEdit = new QLineEdit(chainGroup);
    // m_ctChainIdEdit->setValidator(new QRegularExpressionValidator(QRegularExpression(QStringLiteral("[0-9]{0,20}")), m_ctChainIdEdit));
    // m_ctChainIdEdit->setPlaceholderText(tr("assigned at deployment"));
    // chainForm->addRow(tr("Chain ID:"), m_ctChainIdEdit);
    // const auto addressEdit = [chainGroup](const QString& tip) {
    //     auto* e = new QLineEdit(chainGroup);
    //     e->setValidator(new QRegularExpressionValidator(QRegularExpression(QStringLiteral("(0[xX][0-9a-fA-F]{0,40})?")), e));
    //     e->setPlaceholderText(QStringLiteral("0x…"));
    //     e->setToolTip(tip);
    //     return e;
    // };
    // m_ctContentEdit = addressEdit(tr("The content contract of the network. No default."));
    // m_ctCommentEdit = addressEdit(tr("The comment contract of the network. No default."));
    // m_ctVoteEdit = addressEdit(tr("The vote contract of the network. No default."));
    // m_ctForwarderEdit = addressEdit(tr("The forwarder of requests a site sends; empty: none."));
    // chainForm->addRow(tr("Content contract:"), m_ctContentEdit);
    // chainForm->addRow(tr("Comment contract:"), m_ctCommentEdit);
    // chainForm->addRow(tr("Vote contract:"), m_ctVoteEdit);
    // chainForm->addRow(tr("Forwarder:"), m_ctForwarderEdit);
    // chainLayout->addLayout(chainForm);
    // for (QLineEdit* e : {m_ctChainIdEdit, m_ctContentEdit, m_ctCommentEdit, m_ctVoteEdit, m_ctForwarderEdit})
    //     connect(e, &QLineEdit::textEdited, this, [this] { emit changed(); });
    layout->addWidget(chainGroup);

    // chaintube.md §5.6: opt-in, off by default; the operator names the sites served
    auto* mediaGroup = new QGroupBox(tr("Media server (chaintube host)"), page);
    auto* mediaLayout = new QVBoxLayout(mediaGroup);
    m_mediaEnabledCheck = new QCheckBox(tr("Serve videos and files of ed3k sets to the web players of these sites"), mediaGroup);
    m_mediaEnabledCheck->setToolTip(tr("Pages of the sites below may play ed3k links through this node over HTTP. "
                                       "Off by default."));
    mediaLayout->addWidget(m_mediaEnabledCheck);
    auto* mediaForm = new QFormLayout;
    m_mediaOriginsEdit = new QPlainTextEdit(mediaGroup);
    m_mediaOriginsEdit->setPlaceholderText(QStringLiteral("https://site.example\n*.site.example"));
    m_mediaOriginsEdit->setToolTip(tr("One site per line: https://site.example (that address), site.example (http and "
                                      "https) or *.site.example (its subdomains). Pages of other sites get nothing."));
    m_mediaOriginsEdit->setFixedHeight(m_mediaOriginsEdit->fontMetrics().lineSpacing() * 3 + 12);
    mediaForm->addRow(tr("Sites served:"), m_mediaOriginsEdit);
    m_mediaPortSpin = new QSpinBox(mediaGroup);
    m_mediaPortSpin->setRange(0, 65535);
    m_mediaPortSpin->setSpecialValueText(tr("Random"));
    m_mediaPortSpin->setToolTip(tr("TCP port of the media server. A web player's setting names it."));
    mediaForm->addRow(tr("Port:"), m_mediaPortSpin);
    m_mediaBindEdit = new QLineEdit(mediaGroup);
    m_mediaBindEdit->setPlaceholderText(QStringLiteral("127.0.0.1 ::1"));
    m_mediaBindEdit->setToolTip(tr("Addresses listened on, separated by spaces. 127.0.0.1 ::1 serves this computer only; "
                                   "other addresses (* for all) make this node a public host."));
    mediaForm->addRow(tr("Listen on:"), m_mediaBindEdit);
    m_mediaHostNamesEdit = new QLineEdit(mediaGroup);
    m_mediaHostNamesEdit->setPlaceholderText(QStringLiteral("media.site.example"));
    m_mediaHostNamesEdit->setToolTip(tr("Names this server answers to besides its addresses and localhost, separated by "
                                        "spaces: a public host reached by name. Other names are refused."));
    mediaForm->addRow(tr("Host names:"), m_mediaHostNamesEdit);
    m_mediaFetchCombo = new QComboBox(mediaGroup);
    m_mediaFetchCombo->addItem(tr("Nobody: only what is held here"));
    m_mediaFetchCombo->addItem(tr("The sites above and players on this computer"));
    m_mediaFetchCombo->addItem(tr("Anyone"));
    m_mediaFetchCombo->setToolTip(tr("Who may make this node download a set or file it does not hold yet."));
    mediaForm->addRow(tr("Fetch for:"), m_mediaFetchCombo);
    m_mediaCacheSpin = new QSpinBox(mediaGroup);
    m_mediaCacheSpin->setRange(1, 16384);
    m_mediaCacheSpin->setSuffix(tr(" GiB"));
    m_mediaCacheSpin->setToolTip(tr("Disk space for sets fetched for players; the ones played longest ago go first. "
                                    "They are shared while kept."));
    mediaForm->addRow(tr("Cache:"), m_mediaCacheSpin);
    m_mediaTokenEdit = new QLineEdit(mediaGroup);
    m_mediaTokenEdit->setEchoMode(QLineEdit::PasswordEchoOnEdit);
    m_mediaTokenEdit->setToolTip(tr("Asked of clients that are not on this computer (?token= or Authorization: Bearer). "
                                    "Empty: none, any client may read."));
    mediaForm->addRow(tr("Token:"), m_mediaTokenEdit);
    mediaLayout->addLayout(mediaForm);
    connect(m_mediaEnabledCheck, &QCheckBox::toggled, this, [this] {
        updateMediaEnabled();
        if (!m_loading)
            emit changed();
    });
    for (QLineEdit* e : {m_mediaBindEdit, m_mediaHostNamesEdit, m_mediaTokenEdit})
        connect(e, &QLineEdit::textEdited, this, [this] { emit changed(); });
    connect(m_mediaOriginsEdit, &QPlainTextEdit::textChanged, this, [this] {
        if (!m_loading)
            emit changed();
    });
    for (QSpinBox* sb : {m_mediaPortSpin, m_mediaCacheSpin})
        connect(sb, &QSpinBox::valueChanged, this, [this] {
            if (!m_loading)
                emit changed();
        });
    connect(m_mediaFetchCombo, &QComboBox::currentIndexChanged, this, [this] {
        if (!m_loading)
            emit changed();
    });
    layout->addWidget(mediaGroup);
    layout->addStretch();

    for (QSpinBox* s : {m_udpPortSpin, m_sitePortSpin, m_maxConnectionsSpin, m_maxSourcesSpin})
        connect(s, &QSpinBox::valueChanged, this, [this] {
            if (!m_loading)
                emit changed();
        });
    for (QPlainTextEdit* e : {m_nodeListsEdit, m_creditRpcEdit, m_chaintubeRpcEdit})
        connect(e, &QPlainTextEdit::textChanged, this, [this] {
            if (!m_loading)
                emit changed();
        });
    return page;
}

QWidget* Ed3kOptionsPages::buildCredits(QWidget* parent)
{
    auto* page = new QWidget(parent);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(4, 4, 4, 4);

    m_ledgerGroup = new QGroupBox(tr("Ledger of the network"), page);
    auto* ledgerForm = new QFormLayout(m_ledgerGroup);
    // macOS keeps fields at their hint: the contract (42 characters) wants the room
    ledgerForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    m_chainIdEdit = new QLineEdit(m_ledgerGroup);
    m_chainIdEdit->setValidator(new QRegularExpressionValidator(QRegularExpression(QStringLiteral("[0-9]{0,20}")), m_chainIdEdit));
    m_chainIdEdit->setPlaceholderText(tr("assigned at deployment"));
    ledgerForm->addRow(tr("Chain ID:"), m_chainIdEdit);
    m_contractEdit = new QLineEdit(m_ledgerGroup);
    m_contractEdit->setValidator(
        new QRegularExpressionValidator(QRegularExpression(QStringLiteral("(0[xX][0-9a-fA-F]{0,40})?")), m_contractEdit));
    m_contractEdit->setPlaceholderText(QStringLiteral("0x…"));
    ledgerForm->addRow(tr("Ledger contract:"), m_contractEdit);
    // was: RPC endpoints (m_creditRpcEdit); on the Connection page now
    m_quorumSpin = new QSpinBox(m_ledgerGroup);
    m_quorumSpin->setRange(1, 16);
    m_quorumSpin->setToolTip(tr("How many endpoints must agree on a read the node acts on (credit.md §7.3: two)."));
    ledgerForm->addRow(tr("Endpoints that must agree:"), m_quorumSpin);

    m_bidSpin = new QDoubleSpinBox(m_ledgerGroup);
    m_bidSpin->setDecimals(1);
    m_bidSpin->setRange(0, 1'000'000);
    m_bidSpin->setSuffix(tr(" credits/MiB"));
    m_bidSpin->setSpecialValueText(tr("Never pay (receipts only)"));
    m_bidSpin->setToolTip(tr("The most paid for a priority slot per MiB, for every ed3k download."));
    ledgerForm->addRow(tr("Bid at most:"), m_bidSpin);
    m_sellFloorSpin = new QDoubleSpinBox(m_ledgerGroup);
    m_sellFloorSpin->setDecimals(1);
    m_sellFloorSpin->setRange(double(Ed3kCreditPrefs::kSellFloorMin) / 1e6, 1'000'000);
    m_sellFloorSpin->setSuffix(tr(" credits/MiB"));
    ledgerForm->addRow(tr("Lowest bid taken:"), m_sellFloorSpin);
    m_sellSlotsSpin = new QSpinBox(m_ledgerGroup);
    m_sellSlotsSpin->setRange(0, 1000);
    m_sellSlotsSpin->setSpecialValueText(tr("Those of the upload queue"));
    m_sellSlotsSpin->setToolTip(tr("Upload slots the priority lane counts; at most two thirds go to bidders."));
    ledgerForm->addRow(tr("Upload slots:"), m_sellSlotsSpin);
    layout->addWidget(m_ledgerGroup);

    auto* keyGroup = new QGroupBox(tr("Credit key"), page);
    auto* keyLayout = new QVBoxLayout(keyGroup);
    m_addressLabel = noteLabel(QString(), keyGroup);
    keyLayout->addWidget(m_addressLabel);
    auto* keyButtons = new QHBoxLayout;
    m_newKeyBtn = new QPushButton(tr("New key…"), keyGroup);
    m_importKeyBtn = new QPushButton(tr("Import…"), keyGroup);
    m_exportKeyBtn = new QPushButton(tr("Export…"), keyGroup);
    keyButtons->addWidget(m_newKeyBtn);
    keyButtons->addWidget(m_importKeyBtn);
    keyButtons->addWidget(m_exportKeyBtn);
    keyButtons->addStretch();
    keyLayout->addLayout(keyButtons);
    if (!keyActionsAllowed()) {
        for (QPushButton* b : {m_newKeyBtn, m_importKeyBtn, m_exportKeyBtn}) {
            b->setEnabled(false);
            b->setToolTip(tr("Only from a GUI on the computer of the core: the key is a secret."));
        }
    }
    layout->addWidget(keyGroup);

    auto* accountGroup = new QGroupBox(tr("Account"), page);
    auto* accountLayout = new QVBoxLayout(accountGroup);
    m_accountLabel = noteLabel(tr("Not known while credits are off."), accountGroup);
    accountLayout->addWidget(m_accountLabel);
    layout->addWidget(accountGroup);

    // stake tokens (credit.md §6.7): burns and claims, at once over IPC
    layout->addWidget(new Ed3kStakeGroup(m_ipc, page));

    layout->addStretch();

    for (QLineEdit* e : {m_chainIdEdit, m_contractEdit})
        connect(e, &QLineEdit::textEdited, this, [this] { emit changed(); });
    for (QSpinBox* s : {m_quorumSpin, m_sellSlotsSpin})
        connect(s, &QSpinBox::valueChanged, this, [this] {
            if (!m_loading)
                emit changed();
        });
    for (QDoubleSpinBox* s : {m_bidSpin, m_sellFloorSpin})
        connect(s, &QDoubleSpinBox::valueChanged, this, [this] {
            if (!m_loading)
                emit changed();
        });
    connect(m_newKeyBtn, &QPushButton::clicked, this, &Ed3kOptionsPages::newKey);
    connect(m_importKeyBtn, &QPushButton::clicked, this, &Ed3kOptionsPages::importKey);
    connect(m_exportKeyBtn, &QPushButton::clicked, this, &Ed3kOptionsPages::exportKey);
    return page;
}

QWidget* Ed3kOptionsPages::buildNames(QWidget* parent)
{
    auto* page = new QWidget(parent);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(4, 4, 4, 4);
    m_namesNote = noteLabel(tr("Changes on this page take effect at once."), page);
    layout->addWidget(m_namesNote);

    const auto buttonRow = [](QGroupBox* g, std::initializer_list<QPushButton*> buttons) {
        auto* row = new QHBoxLayout;
        for (QPushButton* b : buttons)
            row->addWidget(b);
        row->addStretch();
        static_cast<QVBoxLayout*>(g->layout())->addLayout(row);
    };
    const auto selected = [](QTreeWidget* t) -> QTreeWidgetItem* {
        const auto items = t->selectedItems();
        return items.isEmpty() ? nullptr : items.first();
    };

    // -- Pins (name.md §4.4): only the user changes them
    auto* pinGroup = new QGroupBox(tr("Pinned names"), page);
    new QVBoxLayout(pinGroup);
    m_pinsTree = makeTree({tr("Name"), tr("Key"), tr("How"), tr("Vouched")}, QStringLiteral("ed3kPins"), pinGroup);
    pinGroup->layout()->addWidget(m_pinsTree);
    auto* unpin = new QPushButton(tr("Unpin"), pinGroup);
    auto* vouch = new QPushButton(tr("Vouch / Withdraw"), pinGroup);
    vouch->setToolTip(tr("Vouching publishes a claim for the name and answers friends with it."));
    buttonRow(pinGroup, {unpin, vouch});
    layout->addWidget(pinGroup);
    connect(unpin, &QPushButton::clicked, this, [this, selected] {
        if (auto* it = selected(m_pinsTree); it && m_ipc)
            m_ipc->unpinEd3kName(it->text(0), [self = QPointer<Ed3kOptionsPages>(this)](const IpcMessage& r) { if (self) self->failed(r, tr("Unpin")); });
    });
    connect(vouch, &QPushButton::clicked, this, [this, selected] {
        if (auto* it = selected(m_pinsTree); it && m_ipc)
            m_ipc->vouchEd3kName(it->text(0), !it->data(3, Qt::UserRole).toBool(),
                                 [self = QPointer<Ed3kOptionsPages>(this)](const IpcMessage& r) { if (self) self->failed(r, tr("Vouch")); });
    });

    // -- Petnames
    auto* petGroup = new QGroupBox(tr("Petnames"), page);
    new QVBoxLayout(petGroup);
    m_petnamesTree = makeTree({tr("Petname"), tr("Key"), tr("Shared with friends")}, QStringLiteral("ed3kPetnames"), petGroup);
    petGroup->layout()->addWidget(m_petnamesTree);
    auto* addPet = new QPushButton(tr("Add…"), petGroup);
    auto* removePet = new QPushButton(tr("Remove"), petGroup);
    buttonRow(petGroup, {addPet, removePet});
    layout->addWidget(petGroup);
    connect(addPet, &QPushButton::clicked, this, &Ed3kOptionsPages::addPetname);
    connect(removePet, &QPushButton::clicked, this, [this, selected] {
        if (auto* it = selected(m_petnamesTree); it && m_ipc)
            m_ipc->removeEd3kPetname(it->text(0), [self = QPointer<Ed3kOptionsPages>(this)](const IpcMessage& r) { if (self) self->failed(r, tr("Remove")); });
    });

    // -- Followed name lists, in order: the first wins
    auto* listGroup = new QGroupBox(tr("Followed name lists (the first one wins)"), page);
    new QVBoxLayout(listGroup);
    m_listsTree = makeTree({tr("Label"), tr("Entries"), tr("Refused"), tr("Link")}, QStringLiteral("ed3kOptLists"), listGroup);
    listGroup->layout()->addWidget(m_listsTree);
    auto* follow = new QPushButton(tr("Follow…"), listGroup);
    auto* unfollow = new QPushButton(tr("Unfollow"), listGroup);
    auto* up = new QPushButton(tr("Move up"), listGroup);
    auto* down = new QPushButton(tr("Move down"), listGroup);
    buttonRow(listGroup, {follow, unfollow, up, down});
    layout->addWidget(listGroup);
    layout->addStretch();
    connect(follow, &QPushButton::clicked, this, &Ed3kOptionsPages::followList);
    connect(unfollow, &QPushButton::clicked, this, [this, selected] {
        if (auto* it = selected(m_listsTree); it && m_ipc)
            m_ipc->unfollowEd3kNameList(it->data(0, Qt::UserRole).toLongLong(),
                                        [self = QPointer<Ed3kOptionsPages>(this)](const IpcMessage& r) { if (self) self->failed(r, tr("Unfollow")); });
    });
    connect(up, &QPushButton::clicked, this, [this] { moveList(-1); });
    connect(down, &QPushButton::clicked, this, [this] { moveList(1); });
    return page;
}

void Ed3kOptionsPages::applyStatus(const QCborMap& st)
{
    const bool available = st.value(QStringLiteral("available")).toBool(false);
    const bool running = st.value(QStringLiteral("running")).toBool(false);
    if (!available)
        m_runningLabel->setText(tr("This core was built without ed3k: the settings are kept, but have no effect."));
    else if (running)
        m_runningLabel->setText(tr("The node is running on UDP port %1.").arg(st.value(QStringLiteral("udpPort")).toInteger()));
    else
        m_runningLabel->setText(tr("The node is not running."));

    applyHosterStatus(st.value(QStringLiteral("hoster")).toMap());
    m_hiding->applyStatus(running ? st.value(QStringLiteral("hide")).toMap() : QCborMap{});
    // batch 13: the last chain read/write the node refused (its text is plain text of a stranger)
    const QCborMap chain = st.value(QStringLiteral("chain")).toMap();
    // batch 16: and the last write of unknown outcome (may still land, not failed)
    QStringList chainNotes;
    for (const auto* key : {"refused", "unknown"})
        if (const QString t = chain.value(QLatin1String(key)).toString(); !t.isEmpty())
            chainNotes << t;
    m_chainRefusedLabel->setText(chainNotes.join(QLatin1Char('\n')));
    m_chainRefusedLabel->setVisible(!chainNotes.isEmpty());

    const QCborMap c = st.value(QStringLiteral("credit")).toMap();
    m_creditStatus = c;
    updateAutoCredits();
    const QString address = c.value(QStringLiteral("address")).toString();
    // m_addressLabel->setText(address.isEmpty() ? tr("No credit key yet: ...") : tr("Credit address: %1").arg(address));
    QString addressText = address.isEmpty() ? tr("No credit key yet: one is made once the ledger is known.")
                                            : tr("Credit address: %1").arg(address);
    // batch 14, credit.md §9.1: the address used only under the anonymous key
    if (const QString anon = c.value(QStringLiteral("anonAddress")).toString(); !anon.isEmpty())
        addressText += QLatin1Char('\n') + tr("Anonymous credit address (only while hiding): %1").arg(anon);
    m_addressLabel->setText(addressText);
    m_exportKeyBtn->setEnabled(keyActionsAllowed() && !address.isEmpty());

    if (c.isEmpty()) {
        m_accountLabel->setText(tr("Not known while credits are off."));
        return;
    }
    QStringList lines;
    if (!c.value(QStringLiteral("configured")).toBool()) {
        lines << tr("Not in use: %1").arg(c.value(QStringLiteral("problem")).toString());
    } else {
        if (const QString problem = c.value(QStringLiteral("problem")).toString(); !problem.isEmpty())
            lines << problem;
        const qint64 balance = c.value(QStringLiteral("balance")).toInteger(-1);
        lines << tr("Balance: %1").arg(balance < 0 ? tr("not read yet") : creditsText(balance));
        if (c.value(QStringLiteral("ledgerDown")).toBool())
            lines << tr("The credit ledger cannot be reached: transfers go on without high speed, proxy downloads are paused.");
        if (c.value(QStringLiteral("overdrawn")).toBool())
            lines << tr("The account is overdrawn: a new credit key is the way on.");
        else
            lines << (c.value(QStringLiteral("mature")).toBool() ? tr("Mature: the receipts you sign mint credits.")
                                                                 : tr("Not mature yet: the receipts you sign mint nothing."));
        lines << tr("Receipts signed: %1, received: %2")
                     .arg(argStr(c.value(QStringLiteral("receiptsSigned")).toInteger()),
                          argStr(c.value(QStringLiteral("receiptsTaken")).toInteger()));
        const QString rate = c.value(QStringLiteral("stakeRate")).toString();
        if (!rate.isEmpty()) {
            const double perCredit = uint256Value(rate) / 1e18;
            lines << (perCredit > 0 ? tr("Stake: a credit buys %1 ED3K").arg(QLocale().toString(perCredit, 'g', 6))
                                    : tr("Stake: burning is off"));
        }
        const qint64 claims = qint64(c.value(QStringLiteral("claims")).toArray().size());
        if (claims > 0)
            lines << tr("Stake claims waiting: %1").arg(claims);
        if (!c.value(QStringLiteral("wrongChain")).toArray().isEmpty())
            lines << tr("Some endpoints are on another chain and are not used.");
    }
    m_accountLabel->setText(lines.join(QLatin1Char('\n')));
}

void Ed3kOptionsPages::requestStatus()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        applyStatus({});
        return;
    }
    m_ipc->sendRequest(IpcMessage(IpcMsgType::GetEd3kStatus), [self = QPointer<Ed3kOptionsPages>(this)](const IpcMessage& r) {
        if (self && r.type() == IpcMsgType::Result && r.fieldBool(0))
            self->applyStatus(r.fieldMap(1));
    });
}

void Ed3kOptionsPages::newKey()
{
    if (!m_ipc)
        return;
    if (QMessageBox::question(m_parent, tr("ed3k credits"),
                              tr("A new credit key gives a new credit address: no balance, and not mature for 30 days. "
                                 "The old address keeps its credits; they move only by a transfer, which is public and "
                                 "costs a part of them. Export the old key first if you may need it.\n\nMake a new key?"),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    m_ipc->sendRequest(IpcMessage(IpcMsgType::NewEd3kCreditKey), [self = QPointer<Ed3kOptionsPages>(this)](const IpcMessage& r) {
        if (self && !self->failed(r, tr("New key")))
            self->requestStatus();
    });
}

void Ed3kOptionsPages::importKey()
{
    if (!m_ipc)
        return;
    const QString path = FileDialogs::openFile(
        m_parent, QStringLiteral("creditKeyImport"), tr("Import credit key"),
        tr("Credit keys (*.key *.txt);;All files (*)"));
    if (path.isEmpty())
        return;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        QMessageBox::warning(m_parent, tr("ed3k credits"), tr("Could not read %1.").arg(path));
        return;
    }
    QByteArray raw = f.read(4096);
    f.close();
    // 32 bytes as they are, or 64 hex digits (0x optional), as wallets write them
    QByteArray hex;
    if (raw.size() == 32) {
        hex = raw.toHex();
    } else {
        QByteArray t = raw.trimmed();
        if (t.startsWith("0x") || t.startsWith("0X"))
            t = t.mid(2);
        if (t.size() == 64)
            hex = t;
        scrub(t);
    }
    scrub(raw);
    if (hex.isEmpty()) {
        QMessageBox::warning(m_parent, tr("ed3k credits"), tr("This is not a credit key: 32 bytes or 64 hexadecimal digits."));
        return;
    }
    if (QMessageBox::question(m_parent, tr("ed3k credits"),
                              tr("The imported key replaces the current credit key. Export the current one first if "
                                 "you may need it.\n\nImport?"),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes) {
        scrub(hex);
        return;
    }
    IpcMessage req(IpcMsgType::ImportEd3kCreditKey);
    req.append(QString::fromLatin1(hex));
    scrub(hex);
    m_ipc->sendRequest(std::move(req), [self = QPointer<Ed3kOptionsPages>(this)](const IpcMessage& r) {
        if (self && !self->failed(r, tr("Import")))
            self->requestStatus();
    });
}

void Ed3kOptionsPages::exportKey()
{
    if (!m_ipc)
        return;
    if (QMessageBox::warning(m_parent, tr("ed3k credits"),
                             tr("The file will hold the secret credit key: whoever has it can spend your credits and "
                                "sign as you. Keep it as private as a password.\n\nExport?"),
                             QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    const QString path = FileDialogs::saveFile(
        m_parent, QStringLiteral("creditKeyExport"), tr("Export credit key"), QStringLiteral("credit.key"),
        tr("Credit keys (*.key *.txt);;All files (*)"));
    if (path.isEmpty())
        return;
    m_ipc->sendRequest(IpcMessage(IpcMsgType::ExportEd3kCreditKey), [self = QPointer<Ed3kOptionsPages>(this), path](const IpcMessage& r) {
        if (!self || self->failed(r, tr("Export")))
            return;
        QByteArray text = "0x" + r.fieldMap(1).value(QStringLiteral("key")).toString().toLatin1() + "\n";
        QFile f(path);
        // owner-only before the first byte
        bool ok = f.open(QIODevice::WriteOnly | QIODevice::Truncate);
        if (ok) {
            f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            ok = f.write(text) == text.size();
            f.close();
        }
        scrub(text);
        if (!ok)
            AsyncMessageBox::warning(self->m_parent, tr("ed3k credits"), tr("Could not write %1.").arg(path));
    });
}

void Ed3kOptionsPages::refreshNames()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    m_ipc->requestEd3kNames([self = QPointer<Ed3kOptionsPages>(this)](const IpcMessage& r) {
        if (self && r.type() == IpcMsgType::Result && r.fieldBool(0))
            self->fillNames(r.fieldMap(1));
    });
}

void Ed3kOptionsPages::fillNames(const QCborMap& names)
{
    const bool running = names.value(QStringLiteral("running")).toBool();
    m_namesNote->setText(running ? tr("Changes on this page take effect at once.")
                                 : tr("The ed3k node is not running: names can be changed while it runs."));
    m_pinsTree->clear();
    for (const QCborValue& v : names.value(QStringLiteral("pins")).toArray()) {
        const QCborMap p = v.toMap();
        auto* it = new QTreeWidgetItem(m_pinsTree);
        it->setText(0, p.value(QStringLiteral("name")).toString());
        it->setText(1, Ed3kNameOpener::zoneText(p.value(QStringLiteral("zone")).toString()));
        it->setText(2, Ed3kNameOpener::howText(p));
        const bool vouched = p.value(QStringLiteral("vouched")).toBool();
        it->setText(3, vouched ? tr("Yes") : tr("No"));
        it->setData(3, Qt::UserRole, vouched);
        it->setToolTip(0, p.value(QStringLiteral("link")).toString());
    }
    m_petnamesTree->clear();
    for (const QCborValue& v : names.value(QStringLiteral("petnames")).toArray()) {
        const QCborMap p = v.toMap();
        auto* it = new QTreeWidgetItem(m_petnamesTree);
        it->setText(0, p.value(QStringLiteral("text")).toString());
        it->setText(1, Ed3kNameOpener::zoneText(p.value(QStringLiteral("zone")).toString()));
        it->setText(2, p.value(QStringLiteral("shareable")).toBool() ? tr("Yes") : tr("No"));
    }
    m_listsTree->clear();
    for (const QCborValue& v : names.value(QStringLiteral("lists")).toArray()) {
        const QCborMap l = v.toMap();
        auto* it = new QTreeWidgetItem(m_listsTree);
        it->setText(0, l.value(QStringLiteral("label")).toString());
        it->setText(1, QString::number(l.value(QStringLiteral("entries")).toInteger()));
        it->setText(2, QString::number(l.value(QStringLiteral("refused")).toInteger()));
        it->setText(3, l.value(QStringLiteral("link")).toString());
        it->setData(0, Qt::UserRole, l.value(QStringLiteral("id")).toInteger());
    }
}

void Ed3kOptionsPages::addPetname()
{
    if (!m_ipc)
        return;
    bool ok = false;
    const QString text = QInputDialog::getText(m_parent, tr("Add petname"), tr("Petname:"), QLineEdit::Normal, QString(), &ok).trimmed();
    if (!ok || text.isEmpty())
        return;
    const QString zone = QInputDialog::getText(m_parent, tr("Add petname"), tr("Key of the zone (hex or base32):"),
                                               QLineEdit::Normal, QString(), &ok).trimmed();
    if (!ok || zone.isEmpty())
        return;
    const bool share = QMessageBox::question(m_parent, tr("Add petname"), tr("Share this petname with your ed3k friends?"),
                                             QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
                       == QMessageBox::Yes;
    m_ipc->setEd3kPetname(text, zone, share, [this](const IpcMessage& r) { failed(r, tr("Add petname")); });
}

void Ed3kOptionsPages::followList()
{
    if (!m_ipc)
        return;
    bool ok = false;
    const QString link = QInputDialog::getText(m_parent, tr("Follow name list"), tr("Link of the name list (ed3k:set?…):"),
                                               QLineEdit::Normal, Clipboard::firstLink(QLatin1StringView("ed3k:set?")), &ok).trimmed();
    if (!ok || link.isEmpty())
        return;
    const QString label = QInputDialog::getText(m_parent, tr("Follow name list"), tr("Label:"), QLineEdit::Normal, QString(), &ok).trimmed();
    if (!ok)
        return;
    m_ipc->followEd3kNameList(link, label, [this](const IpcMessage& r) { failed(r, tr("Follow name list")); });
}

void Ed3kOptionsPages::moveList(int step)
{
    const auto items = m_listsTree->selectedItems();
    if (items.isEmpty() || !m_ipc)
        return;
    const int row = m_listsTree->indexOfTopLevelItem(items.first());
    const int place = row + step;
    if (place < 0 || place >= m_listsTree->topLevelItemCount())
        return;
    m_ipc->moveEd3kNameList(items.first()->data(0, Qt::UserRole).toLongLong(), place,
                            [this](const IpcMessage& r) { failed(r, tr("Move")); });
}

void Ed3kOptionsPages::setJoinedPort(int port)
{
    m_joinedPort = port;
    showPortJoined();
}

void Ed3kOptionsPages::showPortJoined()
{
    m_udpPortSpin->setVisible(!m_portJoined);
    m_udpPortJoinedLabel->setVisible(m_portJoined);
    m_udpPortJoinedLabel->setText(tr("%1 (the eD2K TCP/UDP port)").arg(m_joinedPort));
}

void Ed3kOptionsPages::requestCompatPlan()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    IpcMessage req(IpcMsgType::MigrateEd2kCompat);
    req.append(false);
    m_ipc->sendRequest(std::move(req), [self = QPointer<Ed3kOptionsPages>(this)](const IpcMessage& reply) {
        if (self && reply.type() == IpcMsgType::Result && reply.fieldBool(0))
            self->applyCompatPlan(reply.fieldMap(1));
    });
}

void Ed3kOptionsPages::applyCompatPlan(const QCborMap& plan)
{
    const int port = int(plan.value(QStringLiteral("port")).toInteger());
    const bool done = !plan.value(QStringLiteral("hashChange")).toBool()
                      && plan.value(QStringLiteral("udpFrom")).toInteger() == port
                      && plan.value(QStringLiteral("ed3kFrom")).toInteger() == port;
    m_compatBtn->setEnabled(!done);
    if (done)
        m_compatLabel->setText(tr("In use: eD2K and ed3k share port %1, and the user hash is the one derived "
                                  "from the ed3k node.").arg(port));
}

void Ed3kOptionsPages::migrateEd2kCompat()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(m_parent, tr("eD2K compatibility"), tr("No connection to the core."));
        return;
    }
    IpcMessage req(IpcMsgType::MigrateEd2kCompat);
    req.append(false);
    m_ipc->sendRequest(std::move(req), [self = QPointer<Ed3kOptionsPages>(this)](const IpcMessage& reply) {
        if (!self || self->failed(reply, tr("eD2K compatibility")))
            return;
        const QCborMap plan = reply.fieldMap(1);
        self->applyCompatPlan(plan);
        const int port = int(plan.value(QStringLiteral("port")).toInteger());
        const int udpFrom = int(plan.value(QStringLiteral("udpFrom")).toInteger());
        const int ed3kFrom = int(plan.value(QStringLiteral("ed3kFrom")).toInteger());
        const bool hashChange = plan.value(QStringLiteral("hashChange")).toBool();
        if (plan.value(QStringLiteral("busy")).toBool()) {
            AsyncMessageBox::warning(self->m_parent, tr("eD2K compatibility"),
                                     tr("UDP port %1 is used by another program or by BitTorrent. Change the TCP "
                                    "port first.").arg(port));
            return;
        }
        QStringList changes;
        if (hashChange)
            changes << tr("New user hash: credits earned at other eD2K clients are lost once. The core restarts.");
        if (udpFrom != port || ed3kFrom != port)
            changes << tr("eD2K UDP and ed3k move to port %1 (was UDP %2, ed3k %3).").arg(port).arg(udpFrom).arg(ed3kFrom);
        if (udpFrom != port)
            changes << tr("Open UDP port %1 in your router.").arg(port);
        if (changes.isEmpty()) {
            AsyncMessageBox::information(self->m_parent, tr("eD2K compatibility"), tr("Nothing to change."));
            return;
        }
        const QString text = tr("Switch to eD2K compatibility?") + QStringLiteral("\n\n• ")
                             + changes.join(QStringLiteral("\n• "));
        // not inside the reply: the question runs its own event loop
        QTimer::singleShot(0, self, [self, text] {
            if (QMessageBox::question(self->m_parent, tr("eD2K compatibility"), text, QMessageBox::Yes | QMessageBox::No,
                                      QMessageBox::No)
                    != QMessageBox::Yes
                || !self || !self->m_ipc)
                return;
            IpcMessage apply(IpcMsgType::MigrateEd2kCompat);
            apply.append(true);
            self->m_ipc->sendRequest(std::move(apply), [self](const IpcMessage& done) {
                if (!self || self->failed(done, tr("eD2K compatibility")))
                    return;
                const QCborMap result = done.fieldMap(1);
                if (result.value(QStringLiteral("busy")).toBool())
                    return;   // taken meanwhile: nothing applied
                const int joined = int(result.value(QStringLiteral("port")).toInteger());
                self->m_loading = true;
                self->m_udpPortSpin->setValue(joined);
                self->m_loading = false;
                self->m_portJoined = true;
                self->setJoinedPort(joined);
                self->m_compatBtn->setEnabled(false);
                emit self->portsJoined(joined);
                // core connected: eD2K UDP and ed3k move on a restart; same notice as the Options OK
                if (!result.value(QStringLiteral("restart")).toBool())
                    showPortChangeResult(self->m_parent, done, [ipc = QPointer<IpcClient>(self->m_ipc)] {
                        if (ipc)
                            ipc->sendRestart();
                    });
            });
        });
    });
}

bool Ed3kOptionsPages::failed(const IpcMessage& reply, const QString& what)
{
    if (reply.type() == IpcMsgType::Result && reply.fieldBool(0))
        return false;
    QString why;
    if (reply.type() == IpcMsgType::Result) {
        const QCborValue err = reply.fieldMap(1).value(QStringLiteral("error"));
        why = err.isString() ? err.toString()
                             : (err.toInteger() == 0 ? tr("the ed3k node is not running") : tr("error %1").arg(err.toInteger()));
    } else {
        why = reply.fieldString(1).isEmpty() ? tr("no answer from the core") : reply.fieldString(1);
    }
    AsyncMessageBox::warning(m_parent, tr("ed3k"), tr("%1 failed: %2").arg(what, why));
    return true;
}

QStringList Ed3kOptionsPages::extOff() const
{
    QStringList off;
    for (const QCheckBox* box : m_extChecks) {
        if (!box->isChecked())
            off << box->text();
    }
    return off;
}

Ed3kCreditPrefs Ed3kOptionsPages::creditPrefs() const
{
    Ed3kCreditPrefs c;
    c.chainId = m_chainIdEdit->text().trimmed().toULongLong();
    c.contract = m_contractEdit->text().trimmed();
    c.quorum = uint32(m_quorumSpin->value());
    c.bidMaxPrice = uint64(microOf(m_bidSpin));
    c.sellFloor = uint64(microOf(m_sellFloorSpin));
    c.sellSlots = uint32(m_sellSlotsSpin->value());
    c.autoBid = m_autoBidCheck->isChecked();
    c.autoFactor = Ed3kCreditPrefs::autoFactorOf(m_autoFactorSpin->value());
    c.autoThreshold = uint64(m_autoThresholdSpin->value());
    return c;
}

Ed3kMediaPrefs Ed3kOptionsPages::mediaPrefs() const
{
    const auto words = [](const QString& t) {
        QStringList out;
        for (const QString& w : t.split(QRegularExpression(QStringLiteral("[\\s,]+")), Qt::SkipEmptyParts))
            if (!out.contains(w))
                out << w;
        return out;
    };
    Ed3kMediaPrefs m;
    m.enabled = m_mediaEnabledCheck->isChecked();
    m.port = uint16(m_mediaPortSpin->value());
    m.bind = words(m_mediaBindEdit->text());
    if (m.bind.isEmpty())
        m.bind = Ed3kMediaPrefs{}.bind;   // loopback
    m.origins = words(m_mediaOriginsEdit->toPlainText());
    m.hostNames = words(m_mediaHostNamesEdit->text());
    m.fetch = m_mediaFetchCombo->currentIndex();
    m.cacheMB = m_mediaCacheSpin->value() * 1024;
    m.token = m_mediaTokenEdit->text().trimmed();
    return m;
}

void Ed3kOptionsPages::updateMediaEnabled()
{
    const bool on = m_mediaEnabledCheck->isChecked();
    for (QWidget* w : std::initializer_list<QWidget*>{m_mediaOriginsEdit, m_mediaPortSpin, m_mediaBindEdit, m_mediaHostNamesEdit,
                                                      m_mediaFetchCombo, m_mediaCacheSpin, m_mediaTokenEdit})
        w->setEnabled(on);
}

// ToDo: back with the chaintube fields (buildConnection)
// Ed3kChainPrefs Ed3kOptionsPages::chainPrefs() const
// {
//     Ed3kChainPrefs c;
//     c.chainId = m_ctChainIdEdit->text().trimmed().toULongLong();
//     c.content = m_ctContentEdit->text().trimmed();
//     c.comment = m_ctCommentEdit->text().trimmed();
//     c.vote = m_ctVoteEdit->text().trimmed();
//     c.forwarder = m_ctForwarderEdit->text().trimmed();
//     return c;
// }

bool Ed3kOptionsPages::keyActionsAllowed() const
{
    // the daemon refuses a remote GUI too (403)
    return m_ipc && m_ipc->isLocalConnection();
}

QString Ed3kOptionsPages::notesText()
{
    // credit.md §9 (MUST tell), §9.1, §7.3, §10 (SHOULD say), paraphrased
    return tr("<p><b>The ledger is public.</b> For every pair of credit addresses it shows how much "
              "one downloaded from the other, on which day, and what was paid; no file, host or node ID. Your node "
              "tells its credit address to every peer that opens a file stream to it.</p>"
              "<p><b>Hidden (anonymous) use</b> needs a credit address of its own that is never used outside the "
              "anonymous path; never move credits or gas coin between that address and this one, and never burn "
              "for it: a transfer is a public link for good.</p>"
              "<p>A remote ledger endpoint sees your IP address and every credit address it is asked about; the "
              "calls go through the proxy you configured.</p>");
}

QString Ed3kOptionsPages::creditsText(qint64 micro)
{
    return tr("%1 credits").arg(creditsNumber(micro));
}

QWidget* Ed3kOptionsPages::buildHoster(QWidget* parent)
{
    auto* page = new QWidget(parent);
    auto* pageLayout = new QVBoxLayout(page);
    pageLayout->setContentsMargins(4, 4, 4, 4);
    // tabs like the Usenet page: each scrolls on its own (OptionsDialog: PageScroll::Self)
    auto* tabs = new QTabWidget(page);
    pageLayout->addWidget(tabs, 1);
    const auto addTab = [tabs](const QString& title) {
        auto* body = new QWidget;
        auto* tabLayout = new QVBoxLayout(body);
        tabLayout->setContentsMargins(4, 4, 4, 4);
        DialogSizing::enableHeightForWidth(body);
        auto* area = new ContentScrollArea(tabs);
        area->setWidget(body);
        tabs->addTab(area, title);
        return tabLayout;
    };
    auto* layout = addTab(tr("General"));
    auto* solversLayout = addTab(tr("Captcha solvers"));
    auto* debridLayout = addTab(tr("Multi-hosters"));
    auto* proxyLayout = addTab(tr("Proxy for others"));
    auto* proxyBuyLayout = addTab(tr("Proxy download"));
    const auto edited = [this] {
        if (!m_loading)
            emit changed();
    };

    auto* dlGroup = new QGroupBox(tr("Downloads from file hosters"), page);
    auto* dlLayout = new QVBoxLayout(dlGroup);
    m_hosterEnabledCheck = new QCheckBox(tr("Allow downloads from file hosters"), dlGroup);
    m_hosterEnabledCheck->setToolTip(tr("Lets the resolver open hoster pages, wait out their timers, show their "
                                        "puzzles and use the accounts below. On by default; needs the ed3k node."));
    m_hosterSingleCheck = singleTransferCheck(tr("Hoster"), dlGroup);
    auto* enableRow = new QHBoxLayout;
    enableRow->addWidget(m_hosterEnabledCheck);
    enableRow->addWidget(m_hosterSingleCheck);
    enableRow->addStretch();
    dlLayout->addLayout(enableRow);
    m_hosterNodeLabel = noteLabel(tr("Hoster downloads need the ed3k node (Options, ed3k, General)."), dlGroup);
    dlLayout->addWidget(m_hosterNodeLabel);
    m_resolverLabel = noteLabel(QString(), dlGroup);
    dlLayout->addWidget(m_resolverLabel);
    auto* dlForm = new QFormLayout;
    dlForm->setFormAlignment(Qt::AlignLeft | Qt::AlignTop);
    dlForm->setFieldGrowthPolicy(QFormLayout::FieldsStayAtSizeHint);
    m_hosterStreamsSpin = new QSpinBox(dlGroup);
    m_hosterStreamsSpin->setRange(1, 16);
    m_hosterStreamsSpin->setToolTip(tr("Hoster downloads at once over all hosters. Without a premium account "
                                       "a hoster gets one; with one, as many as the account allows."));
    dlForm->addRow(tr("Downloads at once:"), m_hosterStreamsSpin);
    m_hosterPerHosterSpin = new QSpinBox(dlGroup);
    m_hosterPerHosterSpin->setRange(0, 16);
    m_hosterPerHosterSpin->setSpecialValueText(tr("Off"));
    m_hosterPerHosterSpin->setToolTip(tr("Downloads at once per hoster, so one hoster cannot take every download "
                                         "slot and downloads of other hosters start too. Off: only the limit above."));
    dlForm->addRow(tr("Per hoster:"), m_hosterPerHosterSpin);
    m_hosterDownShareSpin = new QSpinBox(dlGroup);
    m_hosterDownShareSpin->setRange(1, 99);
    m_hosterDownShareSpin->setSuffix(tr(" %"));
    m_hosterDownShareSpin->setToolTip(tr("Kept for hoster downloads while eD2K, ed3k, Usenet and BitTorrent download too; "
                                         "they come first. When they leave the download limit idle, hoster downloads take more."));
    dlForm->addRow(tr("Share of the download limit:"), m_hosterDownShareSpin);
    m_hosterDownMaxSpin = new QSpinBox(dlGroup);
    m_hosterDownMaxSpin->setRange(0, 1 << 22);
    m_hosterDownMaxSpin->setSuffix(tr(" KB/s"));
    m_hosterDownMaxSpin->setSpecialValueText(tr("no limit"));
    m_hosterDownMaxSpin->setToolTip(tr("Download speed of all hoster downloads together at most, on top of their share "
                                       "of the download limit."));
    dlForm->addRow(tr("Download speed at most:"), m_hosterDownMaxSpin);
    dlLayout->addLayout(dlForm);
    m_hosterPuzzlesCheck = new QCheckBox(tr("Show image puzzles (captchas)"), dlGroup);
    m_hosterPuzzlesCheck->setToolTip(tr("Off: a link that asks for a puzzle is skipped and shows \"Needs you\"; "
                                       "another link of the file is tried. Retry asks again."));
    dlLayout->addWidget(m_hosterPuzzlesCheck);
    m_hosterGenericCheck = new QCheckBox(tr("Download plain web links no hoster plugin takes"), dlGroup);
    m_hosterGenericCheck->setToolTip(tr("An http or https link to a file on any website is downloaded directly. "
                                        "Never from a local or private address; these links are not published."));
    dlLayout->addWidget(m_hosterGenericCheck);
    m_hosterDirectCheck = new QCheckBox(tr("Skip the bound network interface (VPN)"), dlGroup);
    m_hosterDirectCheck->setToolTip(tr("Hoster downloads, link checks and logins leave directly like JDownloader, "
                                       "not over the interface chosen in Connection. A VPN can make them far slower. "
                                       "The hoster then sees this computer's own address; P2P stays on the interface."));
    dlLayout->addWidget(m_hosterDirectCheck);
    m_hosterPeersCheck = new QCheckBox(tr("Use hoster links that other ed3k nodes name"), dlGroup);
    m_hosterPeersCheck->setVisible(thePrefs.showExtControls());
    dlLayout->addWidget(m_hosterPeersCheck);
    m_hosterCheckLinksCheck = new QCheckBox(tr("Check hoster links on search automatically"), dlGroup);
    m_hosterCheckLinksCheck->setToolTip(tr("The links window of a web search result checks which links are online. "
                                           "Download prefers online links at hosters you have an account at."));
    dlLayout->addWidget(m_hosterCheckLinksCheck);
    m_hosterExtractCheck = new QCheckBox(tr("Extract archives automatically"), dlGroup);
    m_hosterExtractCheck->setToolTip(tr("Finished archives wait in the temp folder; what they hold goes to the "
                                        "package's folder in incoming and is shared."));
    dlLayout->addWidget(m_hosterExtractCheck);
    m_hosterDeleteArchivesCheck = new QCheckBox(tr("Delete archives after successful extraction"), dlGroup);
    dlLayout->addWidget(m_hosterDeleteArchivesCheck);
    m_hosterShareCheck = new QCheckBox(tr("Share finished hoster downloads on eD2K and Kad"), dlGroup);
    m_hosterShareCheck->setToolTip(tr("Finished files and what their archives held are shared like other completed "
                                      "downloads, also on ed3k.\n\nOff: they are never shared there, also inside "
                                      "the incoming folder."));
    dlLayout->addWidget(m_hosterShareCheck);
    layout->addWidget(dlGroup);

    auto* javaGroup = new QGroupBox(tr("Java runtime"), page);
    auto* javaLayout = new QVBoxLayout(javaGroup);
    javaLayout->addWidget(noteLabel(tr("The resolver runs JDownloader's hoster plugins in a Java program of its own."),
                                    javaGroup));
    m_javaLabel = noteLabel(QString(), javaGroup);
    javaLayout->addWidget(m_javaLabel);
    m_jdVersionLabel = noteLabel(QString(), javaGroup);
    javaLayout->addWidget(m_jdVersionLabel);
    m_resolverAutoUpdateCheck = new QCheckBox(tr("Update hoster plugins automatically"), javaGroup);
    m_resolverAutoUpdateCheck->setToolTip(tr("Fetches newer JDownloader plugins from emule-qt.org, checked by their "
                                             "SHA-256. They are swapped in while no hoster download runs."));
    javaLayout->addWidget(m_resolverAutoUpdateCheck);
    auto* pathRow = new QHBoxLayout;
    m_javaEdit = new QLineEdit(javaGroup);
    m_javaEdit->setPlaceholderText(tr("Find automatically"));
    pathRow->addWidget(new QLabel(tr("Java program:"), javaGroup));
    pathRow->addWidget(m_javaEdit, 1);
    auto* browseBtn = new QPushButton(tr("Browse..."), javaGroup);
    connect(browseBtn, &QPushButton::clicked, this, [this] {
        const QString f = FileDialogs::openFile(
            m_parent, QStringLiteral("javaProgram"), tr("Java program"), {}, m_javaEdit->text());
        if (!f.isEmpty())
            m_javaEdit->setText(f);
    });
    pathRow->addWidget(browseBtn);
    auto* pathBox = new QWidget(javaGroup);
    pathBox->setLayout(pathRow);
    pathRow->setContentsMargins(0, 0, 0, 0);
    pathBox->setVisible(thePrefs.showExtControls());
    javaLayout->addWidget(pathBox);
    m_autoJavaCheck = new QCheckBox(tr("Download a Java runtime when none is found"), javaGroup);
    m_autoJavaCheck->setToolTip(tr("Eclipse Temurin from adoptium.net, checked by its SHA-256, into the eMuleQt folder."));
    javaLayout->addWidget(m_autoJavaCheck);
    auto* javaBtns = new QHBoxLayout;
    auto* locateBtn = new QPushButton(tr("Look again"), javaGroup);
    m_javaLocateBtn = locateBtn;
    connect(locateBtn, &QPushButton::clicked, this, [this] {
        if (m_ipc)
            m_ipc->sendRequest(IpcMessage(IpcMsgType::LocateJavaRuntime));
    });
    m_javaDownloadBtn = new QPushButton(tr("Download Java"), javaGroup);
    connect(m_javaDownloadBtn, &QPushButton::clicked, this, [this] {
        if (m_ipc)
            m_ipc->sendRequest(IpcMessage(IpcMsgType::DownloadJavaRuntime));
    });
    javaBtns->addWidget(locateBtn);
    javaBtns->addWidget(m_javaDownloadBtn);
    javaBtns->addStretch();
    javaLayout->addLayout(javaBtns);
    layout->addWidget(javaGroup);

    auto* linkGroup = new QGroupBox(tr("Sharing links"), page);
    auto* linkLayout = new QVBoxLayout(linkGroup);
    m_publishLinksCheck = new QCheckBox(tr("Publish hoster links"), linkGroup);
    linkLayout->addWidget(m_publishLinksCheck);
    linkLayout->addWidget(noteLabel(tr("A downloaded file is shared either way. Published, its link is found in ed3k "
                                       "and handed to other nodes: a link is often all that protects a file at a hoster. "
                                       "So is a folder link once all its files are here: whoever knows it finds them in ed3k."),
                                    linkGroup));
    layout->addWidget(linkGroup);

    auto* accGroup = new QGroupBox(tr("Accounts"), page);
    auto* accLayout = new QVBoxLayout(accGroup);
    accLayout->addWidget(noteLabel(tr("Logins at hosters. They stay on this computer: never sent to another node, "
                                      "never logged."),
                                   accGroup));
    buildAccountList(m_hosterAccounts, {tr("Hoster"), tr("User"), tr("Status")}, QStringLiteral("ed3kHosterAccounts"),
                     accLayout, accGroup);
    m_hosterRenewCheck = new QCheckBox(tr("Ask to renew expired premium accounts"), accGroup);
    m_hosterRenewCheck->setToolTip(tr("When the premium time of a login runs out, a window offers to open the "
                                      "hoster's website, at most once in 30 days per hoster. Off: only the log and "
                                      "the status bar tell. Multi-hosters too."));
    accLayout->addWidget(m_hosterRenewCheck);
    layout->addWidget(accGroup);

    // GUI-only: OptionsDialog loads and saves it with the other file types
    auto* desktopGroup = new QGroupBox(tr("Desktop"), page);
    auto* desktopLayout = new QVBoxLayout(desktopGroup);
    m_associateDlcCheck = new QCheckBox(tr("Open .dlc files with eMule Qt"), desktopGroup);
#ifdef Q_OS_MACOS
    m_associateDlcCheck->setToolTip(tr("Makes eMule Qt the default app for .dlc link containers: their links "
                                       "open in the Hoster tab. Off by default, JDownloader usually has them."));
#else
    m_associateDlcCheck->setToolTip(tr("Claims .dlc link containers for this copy of eMule Qt: their links open in "
                                       "the Hoster tab. Off by default, JDownloader usually has them."));
#endif
    desktopLayout->addWidget(m_associateDlcCheck);
    m_clickNLoadCheck = new QCheckBox(tr("Accept links from web pages (Click'n'Load)"), desktopGroup);
    m_clickNLoadCheck->setToolTip(tr("Link sites and browser add-ons send links to port 9666 of this computer, as "
                                     "they would to JDownloader. eMule Qt shows them and asks which to add. "
                                     "Not while JDownloader runs: it has the port."));
    desktopLayout->addWidget(m_clickNLoadCheck);
    m_hosterClipboardCheck = new QCheckBox(tr("Watch the clipboard for hoster links (http/https)"), desktopGroup);
    m_hosterClipboardCheck->setToolTip(tr("A copied link that a hoster plugin knows is crawled and offered for "
                                          "download, or goes to the Link Grabber when it is on. Other web links are "
                                          "ignored."));
    desktopLayout->addWidget(m_hosterClipboardCheck);
    layout->addWidget(desktopGroup);

    auto* grabberGroup = new QGroupBox(tr("Link Grabber"), page);
    auto* grabberLayout = new QVBoxLayout(grabberGroup);
    m_linkGrabberCheck = new QCheckBox(tr("Collect links in the Link Grabber before downloading"), grabberGroup);
    m_linkGrabberCheck->setToolTip(tr("The Hoster tab gets a Link Grabber tab: links are crawled and checked into "
                                      "packages you can rename, merge, give passwords or delete before the "
                                      "downloads start. Copied links and folder links go there."));
    grabberLayout->addWidget(m_linkGrabberCheck);
    m_grabAllCheck = new QCheckBox(tr("Open all links in the Link Grabber"), grabberGroup);
    m_grabAllCheck->setToolTip(tr("Click'n'Load, Add Links and link containers (DLC) go to the Link Grabber too. "
                                  "Links from search results always start downloading at once."));
    grabberLayout->addWidget(m_grabAllCheck);
    layout->addWidget(grabberGroup);
    layout->addStretch();
    connect(m_associateDlcCheck, &QCheckBox::toggled, this, edited);
    connect(m_clickNLoadCheck, &QCheckBox::toggled, this, edited);
    connect(m_hosterRenewCheck, &QCheckBox::toggled, this, edited);
    for (QCheckBox* box : {m_hosterClipboardCheck, m_linkGrabberCheck, m_grabAllCheck})
        connect(box, &QCheckBox::toggled, this, edited);
    connect(m_linkGrabberCheck, &QCheckBox::toggled, m_grabAllCheck, &QWidget::setEnabled);

    buildSolvers(solversLayout, page);
    buildDebrid(debridLayout, page);
    buildProxy(proxyLayout, page);
    buildProxyBuy(proxyBuyLayout, page);

    connect(m_hosterSingleCheck, &QCheckBox::toggled, this, edited);
    connect(m_hosterEnabledCheck, &QCheckBox::toggled, this, [this] {
        updateHosterNodeHint();
        if (m_loading)
            return;
        updateJavaButtons();
        updateHosterNodeHint();
        emit changed();
    });
    // the hoster runs on the ed3k node: say so while the node is unticked
    connect(m_enabledCheck, &QCheckBox::toggled, this, [this] { updateHosterNodeHint(); });
    updateHosterNodeHint();
    connect(m_publishLinksCheck, &QCheckBox::toggled, this, [this](bool on) {
        if (m_loading)
            return;
        if (on && !confirmShareLinks()) {
            const QSignalBlocker block(m_publishLinksCheck);
            m_publishLinksCheck->setChecked(false);
            return;
        }
        emit changed();
    });
    for (QCheckBox* box : {m_hosterPuzzlesCheck, m_hosterGenericCheck, m_hosterDirectCheck, m_hosterPeersCheck, m_hosterCheckLinksCheck, m_autoJavaCheck,
                           m_hosterExtractCheck, m_hosterDeleteArchivesCheck, m_hosterShareCheck, m_resolverAutoUpdateCheck})
        connect(box, &QCheckBox::toggled, this, edited);
    connect(m_hosterExtractCheck, &QCheckBox::toggled, m_hosterDeleteArchivesCheck, &QWidget::setEnabled);
    connect(m_hosterStreamsSpin, &QSpinBox::valueChanged, this, edited);
    connect(m_hosterPerHosterSpin, &QSpinBox::valueChanged, this, edited);
    connect(m_hosterDownShareSpin, &QSpinBox::valueChanged, this, edited);
    connect(m_hosterDownMaxSpin, &QSpinBox::valueChanged, this, edited);
    connect(m_javaEdit, &QLineEdit::textEdited, this, edited);
#ifndef EMULE_HAVE_HOSTER_JD
    // built without the resolver: links are still passed on, nothing is downloaded
    dlGroup->setEnabled(false);
    javaGroup->setVisible(false);
    accGroup->setVisible(false);
    tabs->setTabVisible(1, false);
    m_resolverLabel->setText(tr("This build has no hoster resolver: hoster links are stored and passed on, "
                                "but not downloaded."));
#endif
    return page;
}

void Ed3kOptionsPages::applyHosterStatus(const QCborMap& h)
{
    if (!m_resolverLabel || h.isEmpty())
        return;
    m_localOcrCheck->setVisible(h.value(QStringLiteral("localOcr")).toBool());
    if (!h.value(QStringLiteral("compiled")).toBool())
        return;
    const QCborMap r = h.value(QStringLiteral("resolver")).toMap();
    const QString description = r.value(QStringLiteral("description")).toString();
    const QString reason = r.value(QStringLiteral("reason")).toString();
    if (r.value(QStringLiteral("available")).toBool())
        m_resolverLabel->setText(description.isEmpty() ? tr("The resolver is ready.") : tr("Resolver: %1").arg(description));
    else
        m_resolverLabel->setText(tr("The resolver is not ready: %1").arg(reason));
    const QString version = r.value(QStringLiteral("version")).toString();
    const QString pending = r.value(QStringLiteral("pending")).toString();
    QString versionText = version.isEmpty() ? tr("JDownloader: not installed") : tr("JDownloader version: %1").arg(version);
    if (!pending.isEmpty())
        versionText += u' ' + tr("(update %1 waits until hoster downloads are idle)").arg(pending);
    m_jdVersionLabel->setText(versionText);

    const QCborMap j = h.value(QStringLiteral("java")).toMap();
    // Ed3kJavaRuntime::State: Unknown, Probing, Ready, Missing, Downloading, Unpacking, Failed
    const int state = int(j.value(QStringLiteral("state")).toInteger());
    QString text;
    switch (state) {
    case 1: text = tr("Looking for Java..."); break;
    case 2:
        text = tr("Java %1 (%2): %3")
                   .arg(argStr(j.value(QStringLiteral("version")).toInteger()),
                        argStr(j.value(QStringLiteral("vendor")).toString()), argStr(j.value(QStringLiteral("path")).toString()));
        break;
    case 3: text = tr("No Java 17 or newer found."); break;
    case 4: text = tr("Downloading Java... %1%").arg(j.value(QStringLiteral("progress")).toInteger()); break;
    case 5: text = tr("Installing Java..."); break;
    case 6: text = tr("Java: %1").arg(j.value(QStringLiteral("error")).toString()); break;
    default: text = tr("Java is looked for when downloads from hosters are allowed."); break;
    }
    m_javaLabel->setText(text);
    m_javaState = state;
    m_hosterOnInCore = h.value(QStringLiteral("enabled")).toBool();
    updateJavaButtons();

    // each login's running or last check, also one of an earlier run
    const QCborArray accounts = h.value(QStringLiteral("accounts")).toArray();
    for (AccountList* list : {&m_hosterAccounts, &m_solverAccounts, &m_debridAccounts}) {
        bool hit = false;
        for (const QCborValue& v : accounts) {
            const QCborMap st = v.toMap();
            const bool checking = st.value(QStringLiteral("checking")).toBool();
            const qint64 checked = st.value(QStringLiteral("checked")).toInteger();
            for (HosterAccountRow& a : list->rows) {
                if (a.passwordSet || a.host != st.value(QStringLiteral("host")).toString()
                    || a.user != st.value(QStringLiteral("user")).toString())
                    continue;
                if (checking && a.checking)
                    continue;   // it may say what it waits for
                const QString error = st.value(QStringLiteral("error")).toString();
                const QString shown = checking          ? tr("Checking...")
                                     : checked <= 0     ? tr("Not checked")
                                     : !error.isEmpty() ? accountErrorText(error)
                                                        : accountText(*list, st, int(st.value(QStringLiteral("hosts")).toInteger(-1)),
                                                                      int(st.value(QStringLiteral("working")).toInteger(-1)));
                if (a.status == shown && a.checked == checked && a.checking == checking)
                    continue;
                a.status = shown;
                a.checked = checked;
                a.checking = checking;
                hit = true;
            }
        }
        if (hit)
            fillAccounts(*list);
    }
}

void Ed3kOptionsPages::updateJavaButtons()
{
    if (!m_javaDownloadBtn || !m_hosterEnabledCheck)
        return;
    // a runtime is fetched only for a user who switched hoster downloads on (and applied it)
    const bool on = m_hosterEnabledCheck->isChecked() && m_hosterOnInCore;
    const QString why = on ? QString() : tr("Allow downloads from file hosters and apply first.");
    m_javaDownloadBtn->setEnabled(on && (m_javaState == 3 || m_javaState == 6 || m_javaState == 0));
    m_javaDownloadBtn->setToolTip(why);
    if (m_javaLocateBtn) {
        m_javaLocateBtn->setEnabled(on);
        m_javaLocateBtn->setToolTip(why);
    }
}

void Ed3kOptionsPages::updateHosterNodeHint()
{
    if (m_hosterNodeLabel && m_enabledCheck && m_hosterEnabledCheck)
        m_hosterNodeLabel->setVisible(m_hosterEnabledCheck->isChecked() && !m_enabledCheck->isChecked());
    if (m_enabledCheck && m_hosterEnabledCheck)
        gateSingleTransfer(m_hosterSingleCheck, m_enabledCheck->isChecked(), m_hosterEnabledCheck->isChecked());
}

QCheckBox* Ed3kOptionsPages::singleTransferCheck(const QString& windowName, QWidget* parent)
{
    auto* check = new QCheckBox(tr("Single transfer mode (ed3k only)"), parent);
    check->setToolTip(tr("Hides the %1 window. Its downloads joined with ed3k are listed in the Transfers window "
                         "and still use this network and its settings there.\n\n"
                         "Downloads not joined with ed3k get paused while this is on and are resumed when it is "
                         "switched off.\n\nNeeds ed3k.").arg(windowName));
    return check;
}

void Ed3kOptionsPages::gateSingleTransfer(QCheckBox* check, bool ed3kOn, bool networkOn)
{
    if (check)
        check->setEnabled(ed3kOn && networkOn);
}

bool Ed3kOptionsPages::confirmShareLinks()
{
    const QString text =
        tr("<p>Sharing hoster links means: once a file from a link is downloaded and verified, its link is published "
           "in ed3k and handed to other nodes that download the same file. So is a folder link once all its files are "
           "here: whoever knows it finds them in ed3k.</p>"
           "<p>A link is often all that keeps a file at a hoster private. Whoever knows the link can find the file in "
           "ed3k, and anyone can find the link of a file you share.</p><p>Publish hoster links?</p>");
    return QMessageBox::question(m_parent, tr("Publish hoster links"), text, QMessageBox::Yes | QMessageBox::No,
                                 QMessageBox::No)
           == QMessageBox::Yes;
}

void Ed3kOptionsPages::buildAccountList(AccountList& list, const QStringList& columns, const QString& stateKey,
                                        QVBoxLayout* layout, QWidget* parent)
{
    list.tree = makeTree(columns, stateKey, parent);
    CountryFlags::bindFlagColumn(list.tree);   // favicon + server flag
    layout->addWidget(list.tree);
    auto* btns = new QHBoxLayout;
    auto* addBtn = new QPushButton(tr("Add..."), parent);
    auto* editBtn = new QPushButton(tr("Edit..."), parent);
    auto* removeBtn = new QPushButton(tr("Remove"), parent);
    auto* checkBtn = new QPushButton(tr("Check"), parent);
    for (QPushButton* b : {addBtn, editBtn, removeBtn, checkBtn})
        btns->addWidget(b);
    btns->addStretch();
    layout->addLayout(btns);
    AccountList* l = &list;
    const auto current = [l] { return l->tree->currentItem() ? l->tree->indexOfTopLevelItem(l->tree->currentItem()) : -1; };
    connect(addBtn, &QPushButton::clicked, this, [this, l] { editAccount(*l, -1); });
    connect(editBtn, &QPushButton::clicked, this, [this, l, current] {
        if (const int row = current(); row >= 0)
            editAccount(*l, row);
    });
    connect(list.tree, &QTreeWidget::itemDoubleClicked, this,
            [this, l](QTreeWidgetItem* it) { editAccount(*l, l->tree->indexOfTopLevelItem(it)); });
    connect(removeBtn, &QPushButton::clicked, this, [this, l, current] {
        const int row = current();
        if (row < 0 || row >= l->rows.size())
            return;
        l->rows.removeAt(row);
        fillAccounts(*l);
        // saved at once like an added login; without a core Apply sends it
        if (!saveAccounts(*l))
            emit changed();
    });
    connect(checkBtn, &QPushButton::clicked, this, [this, l] { checkAccount(*l); });
}

void Ed3kOptionsPages::buildSolvers(QVBoxLayout* layout, QWidget* parent)
{
    // plain check box: a checkable group title draws small on macOS
    m_solversCheck = new QCheckBox(tr("Enable captcha solvers"), parent);
    m_solversCheck->setToolTip(tr("A hoster's image puzzle goes to these paid services first; the puzzle window "
                                  "only comes when none of them answers.\nTurn off to solve puzzles yourself, "
                                  "for example when the services fail repeatedly (Hoster log) or to save "
                                  "their balance; the accounts are kept."));
    layout->addWidget(m_solversCheck);
    m_solversGroup = new QGroupBox(parent);
    m_solversGroup->setEnabled(false);
    auto* groupLayout = new QVBoxLayout(m_solversGroup);
    groupLayout->addWidget(noteLabel(tr("Captcha solver services solve the puzzles of hosters for a small fee each. "
                                        "An account needs credit at the service. Logins stay on this computer: "
                                        "never sent to another node, never logged."),
                                     m_solversGroup));
    buildAccountList(m_solverAccounts, {tr("Service"), tr("User"), tr("Status")}, QStringLiteral("ed3kSolverAccounts"),
                     groupLayout, m_solversGroup);
    layout->addWidget(m_solversGroup);
    // only when the core has it (EMULE_LOCAL_OCR): applyHosterStatus() shows it
    m_localOcrCheck = new QCheckBox(tr("Read image puzzles with the local OCR first"), parent);
    m_localOcrCheck->setToolTip(tr("A small text recognizer on this computer reads image puzzles before the puzzle "
                                   "window comes: free, nothing leaves the computer. Its answer can be wrong; "
                                   "a refused one brings the puzzle window."));
    m_localOcrCheck->setVisible(false);
    layout->addWidget(m_localOcrCheck);
    layout->addStretch();
    connect(m_localOcrCheck, &QCheckBox::toggled, this, [this] {
        if (!m_loading)
            emit changed();
    });
    connect(m_solversCheck, &QCheckBox::toggled, this, [this](bool on) {
        m_solversGroup->setEnabled(on);
        if (!m_loading)
            emit changed();
    });
}

void Ed3kOptionsPages::editAccount(AccountList& list, int row)
{
    const bool add = row < 0 || row >= list.rows.size();
    HosterAccountRow a = add ? HosterAccountRow{} : list.rows.at(row);
    FitDialog dlg(m_parent);
    if (list.solvers)
        dlg.setWindowTitle(add ? tr("Add captcha solver") : tr("Edit captcha solver"));
    else if (list.debrid)
        dlg.setWindowTitle(add ? tr("Add multi-hoster account") : tr("Edit multi-hoster account"));
    else
        dlg.setWindowTitle(add ? tr("Add hoster account") : tr("Edit hoster account"));
    auto* form = new QFormLayout(&dlg);
    // JD's plugins that take an account, with favicons; any domain can be typed
    QList<HosterCombo::Known> known;
    for (const SolverService& sv : kSolverServices)
        if (list.solvers)
            known.append({QString::fromLatin1(sv.host), QString::fromLatin1(sv.name)});
    for (const SolverService& sv : kDebridServices)
        if (list.debrid)
            known.append({QString::fromLatin1(sv.host), QString::fromLatin1(sv.name)});
    auto* hostCombo = new HosterCombo(m_ipc,
                                      list.solvers  ? HosterCombo::Kind::Solvers
                                      : list.debrid ? HosterCombo::Kind::MultiHosters
                                                    : HosterCombo::Kind::Hosters,
                                      known, &dlg);
    hostCombo->setHost(a.host);
    auto* userEdit = new QLineEdit(a.user, &dlg);
    auto* passEdit = new QLineEdit(&dlg);
    passEdit->setEchoMode(QLineEdit::Password);
    passEdit->setPlaceholderText(add ? QString() : tr("unchanged"));
    auto* passLabel = new QLabel(tr("Password:"), &dlg);
    form->addRow(list.services() ? tr("Service:") : tr("Hoster:"), hostCombo);
    form->addRow(tr("User:"), userEdit);
    form->addRow(passLabel, passEdit);
    // key-only services: no user, the key is the password
    const auto updateFields = [&] {
        if (!list.services())
            return;
        const SolverUser u = solverUser(hostCombo->host());
        userEdit->setEnabled(u != SolverUser::None);
        userEdit->setPlaceholderText(u == SolverUser::Optional ? tr("empty: the password is an API token") : QString());
        passLabel->setText(u == SolverUser::None ? tr("API key:") : tr("Password:"));
    };
    connect(hostCombo, &HosterCombo::hostChanged, &dlg, updateFields);
    updateFields();
    // upload key (hoster uploads): what some hosters want for uploads instead of the login password
    QLineEdit* keyEdit = nullptr;
    QCheckBox* keyClear = nullptr;
    QCheckBox* chunkedCheck = nullptr;
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    if (!list.services()) {
        keyEdit = new QLineEdit(&dlg);
        keyEdit->setEchoMode(QLineEdit::Password);
        const bool stored = a.uploadKeySet ? !a.uploadKey.isEmpty() : a.hasUploadKey;
        keyEdit->setPlaceholderText(stored ? tr("stored, unchanged") : tr("not set"));
        keyEdit->setToolTip(tr("Only for uploads to hosters (Shared Files › Upload to Hosters)."));
        auto* keyRow = new QHBoxLayout;
        keyRow->addWidget(keyEdit, 1);
        if (stored) {
            keyClear = new QCheckBox(tr("Remove"), &dlg);
            keyClear->setToolTip(tr("Remove the stored upload key"));
            connect(keyClear, &QCheckBox::toggled, keyEdit, [keyEdit](bool on) { keyEdit->setEnabled(!on); });
            keyRow->addWidget(keyClear);
        }
        form->addRow(tr("Upload key:"), keyRow);
        auto* keyHint = noteLabel(QString(), &dlg);
        keyHint->setTextFormat(Qt::PlainText);   // <key> is no markup
        form->addRow(keyHint);
        form->addRow(noteLabel(tr("The password is the login: downloads use it, and so do uploads to hosters that log in "
                                  "with it. Some hosters upload with an upload key instead (an API key, user hash or "
                                  "token from their account page) that differs from the login password. When the "
                                  "upload key is empty, the password is tried in its place. Both stay on this computer."),
                               &dlg));
        // chunked uploads: off by default, only where lockerup knows the hoster takes chunks
        chunkedCheck = new QCheckBox(tr("Upload in chunks"), &dlg);
        chunkedCheck->setChecked(a.chunkedUpload);
        chunkedCheck->setEnabled(false);
        chunkedCheck->setToolTip(tr("Sends big files in pieces that are retried on their own. Only hosters that "
                                    "support it; when the hoster's page offers no chunked upload, the file goes in "
                                    "one piece."));
        form->addRow(QString(), chunkedCheck);
        // which hosters take a key or chunks: lockerup's catalogue (apiKey, chunked), asked of the core
        auto keyHosts = std::make_shared<QSet<QString>>();
        auto chunkHosts = std::make_shared<QSet<QString>>();
        const auto showHint = [combo = QPointer<HosterCombo>(hostCombo), label = QPointer<QLabel>(keyHint),
                               chunk = QPointer<QCheckBox>(chunkedCheck), keyHosts, chunkHosts] {
            if (combo && label) {
                const QString host = combo->host().trimmed().toLower();
                const QString text = uploadKeyHint(host, *keyHosts);
                label->setText(text);
                label->setVisible(!text.isEmpty());
                if (chunk)
                    chunk->setEnabled(chunkHosts->contains(host)
                                      || std::ranges::any_of(*chunkHosts, [&host](const QString& d) {
                                             return host.endsWith(QLatin1Char('.') + d);
                                         }));
            }
        };
        connect(hostCombo, &HosterCombo::hostChanged, &dlg, showHint);
        showHint();
        if (m_ipc)
            m_ipc->sendRequest(IpcMessage(IpcMsgType::GetHosterUploadHosts),
                               [keyHosts, chunkHosts, showHint, combo = QPointer<HosterCombo>(hostCombo)](const IpcMessage& resp) {
                if (resp.type() != IpcMsgType::Result || !resp.fieldBool(0))
                    return;
                // hosters the resolver takes no account for: here for uploads only
                QList<HosterCombo::Known> uploadOnly;
                for (const QCborValue& v : resp.fieldMap(1).value(QStringLiteral("hosts")).toArray()) {
                    const QCborMap h = v.toMap();
                    if (h.value(QStringLiteral("manualOnly")).toBool())
                        uploadOnly.append({h.value(QStringLiteral("host")).toString().toLower(), tr("uploads only")});
                    QStringList names{h.value(QStringLiteral("host")).toString().toLower()};
                    for (const QCborValue& d : h.value(QStringLiteral("domains")).toArray())
                        names.append(d.toString().toLower());
                    for (const QString& n : names) {
                        if (h.value(QStringLiteral("apiKey")).toBool())
                            keyHosts->insert(n);
                        if (h.value(QStringLiteral("chunked")).toBool())
                            chunkHosts->insert(n);
                    }
                }
                if (combo)
                    combo->addKnown(uploadOnly);
                showHint();
            });
    }
#endif
    // proxy for others (proxy.md §2, §3, §10.3): hoster logins only
    QGroupBox* proxyGroup = nullptr;
    QSpinBox* shareSpin = nullptr;
    QSpinBox* reserveSpin = nullptr;
    QSpinBox* capSpin = nullptr;
    if (!list.services()) {
        proxyGroup = new QGroupBox(tr("Fetch links for other ed3k users (proxy)"), &dlg);
        proxyGroup->setCheckable(true);
        proxyGroup->setChecked(a.proxy);
        auto* pl = new QFormLayout(proxyGroup);
        shareSpin = new QSpinBox(proxyGroup);
        shareSpin->setRange(0, 100);
        shareSpin->setSuffix(QStringLiteral(" %"));
        shareSpin->setValue(a.proxyShare);
        shareSpin->setToolTip(tr("Part of the account's daily traffic offered to others."));
        reserveSpin = new QSpinBox(proxyGroup);
        reserveSpin->setRange(0, 100000);
        reserveSpin->setSuffix(tr(" GiB"));
        setGib(reserveSpin, quint64(std::max<qint64>(0, a.proxyReserve)));
        reserveSpin->setToolTip(tr("Traffic left that is kept for your own downloads."));
        capSpin = new QSpinBox(proxyGroup);
        capSpin->setRange(0, 100000);
        capSpin->setSuffix(tr(" GiB per day"));
        setGib(capSpin, quint64(std::max<qint64>(0, a.proxyFallbackCap)));
        capSpin->setToolTip(tr("Offered per day when the hoster shows no traffic limit."));
        pl->addRow(tr("Share of daily traffic:"), shareSpin);
        pl->addRow(tr("Keep for own downloads:"), reserveSpin);
        pl->addRow(tr("Limit without traffic info:"), capSpin);
        pl->addRow(noteLabel(tr("Only while the account is premium. Other ed3k users pay credits per piece; the "
                                "login never leaves this computer. The hoster sees your account and address fetching "
                                "whatever the downloader picks."),
                             proxyGroup));
        form->addRow(proxyGroup);
    }
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    form->addRow(buttons);
    if (dlg.exec() != QDialog::Accepted)
        return;
    const QString host = hostCombo->host();
    const QString user = userEdit->isEnabled() ? userEdit->text().trimmed() : QString();
    const bool needUser = !list.services() || solverUser(host) == SolverUser::Required;
    if (host.isEmpty() || (needUser && user.isEmpty()) || (list.services() && add && passEdit->text().isEmpty()))
        return;
    const bool renamed = host != a.host || user != a.user;
    a.host = host;
    a.user = user;
    if (!passEdit->text().isEmpty() || renamed) {
        a.password = passEdit->text();
        a.passwordSet = true;
    }
    if (keyClear && keyClear->isChecked()) {
        a.uploadKey.clear();
        a.uploadKeySet = true;
        a.hasUploadKey = false;
    } else if (keyEdit && !keyEdit->text().trimmed().isEmpty()) {
        a.uploadKey = keyEdit->text().trimmed();
        a.uploadKeySet = true;
        a.hasUploadKey = true;
    }
    if (chunkedCheck)
        a.chunkedUpload = chunkedCheck->isChecked();
    a.status.clear();
    a.checking = false;
    a.hosts = {};
    if (proxyGroup) {
        a.proxy = proxyGroup->isChecked();
        a.proxyShare = shareSpin->value();
        a.proxyReserve = qint64(gibOf(reserveSpin));
        a.proxyFallbackCap = qint64(gibOf(capSpin));
    }
    if (add)
        list.rows.append(a);
    else
        list.rows[row] = a;
    const int at = add ? int(list.rows.size()) - 1 : row;
    list.tree->setCurrentItem(nullptr);
    fillAccounts(list);
    if (QTreeWidgetItem* it = list.tree->topLevelItem(at))
        list.tree->setCurrentItem(it);
    // added and checked at once, no Apply; without a core Apply sends it
    if (!saveAccounts(list)) {
        emit changed();
        return;
    }
    checkAccountRow(list, at);
}

void Ed3kOptionsPages::checkAccount(AccountList& list)
{
    checkAccountRow(list, list.tree->currentItem() ? list.tree->indexOfTopLevelItem(list.tree->currentItem()) : -1);
}

void Ed3kOptionsPages::checkAccountRow(AccountList& list, int row)
{
    if (row < 0 || row >= list.rows.size() || !m_ipc)
        return;
    HosterAccountRow& a = list.rows[row];
    // no password typed: the core checks with the one it stores
    IpcMessage req(IpcMsgType::CheckHosterAccount);
    req.append(a.host);
    req.append(a.user);
    req.append(a.passwordSet ? a.password : QString());
    m_ipc->sendRequest(std::move(req));
    a.status = tr("Checking...");
    a.checked = 0;
    a.checking = true;
    fillAccounts(list);
}

void Ed3kOptionsPages::fillAccounts(AccountList& list)
{
    // a status update keeps the row the user picked
    const int current = list.tree->currentItem() ? list.tree->indexOfTopLevelItem(list.tree->currentItem()) : -1;
    const QSignalBlocker block(list.tree);
    list.tree->clear();
    for (const HosterAccountRow& a : list.rows) {
        const QString host = list.services() ? solverName(a.host) : a.host;
        auto* it = new QTreeWidgetItem({host, a.user, a.status});
        if (a.checked > 0)
            it->setToolTip(2, tr("Checked %1").arg(toDisplayString(QDateTime::fromSecsSinceEpoch(a.checked))));
#ifdef EMULE_HAVE_HOSTER_UPLOAD
        if (a.uploadKeySet ? !a.uploadKey.isEmpty() : a.hasUploadKey)
            it->setToolTip(1, tr("Upload key stored"));
#endif
        if (HosterIcons* icons = HosterIcons::of(m_ipc))
            it->setIcon(0, icons->iconWithFlag(a.host));
        list.tree->addTopLevelItem(it);
    }
    if (current >= 0 && current < list.tree->topLevelItemCount())
        list.tree->setCurrentItem(list.tree->topLevelItem(current));
}

void Ed3kOptionsPages::buildDebrid(QVBoxLayout* layout, QWidget* parent)
{
    m_debridCheck = new QCheckBox(tr("Download through these multi-hosters"), parent);
    m_debridCheck->setToolTip(tr("A link of a hoster without a premium account of its own here goes through the first "
                                 "multi-hoster below that downloads that hoster and has quota left."));
    layout->addWidget(m_debridCheck);
    m_debridGroup = new QGroupBox(parent);
    m_debridGroup->setEnabled(false);
    auto* groupLayout = new QVBoxLayout(m_debridGroup);
    groupLayout->addWidget(noteLabel(tr("Multi-hosters (debrid services such as Real-Debrid or AllDebrid) download the "
                                        "links of many hosters with one premium account. When one fails or its quota "
                                        "for a hoster is used up, the next one is tried, then the hoster itself. "
                                        "Logins stay on this computer: never sent to another node, never logged."),
                                     m_debridGroup));
    buildAccountList(m_debridAccounts, {tr("Service"), tr("User"), tr("Status")}, QStringLiteral("ed3kDebridAccounts"),
                     groupLayout, m_debridGroup);
    groupLayout->addWidget(noteLabel(tr("Hosters of the selected account, as its last check found them (Check asks again):"),
                                     m_debridGroup));
    m_debridHostsTree = makeFlatList({tr("Hoster"), tr("Status"), tr("Links left"), tr("Traffic left"), tr("Charged")},
                                     QStringLiteral("ed3kDebridHosts"), m_debridGroup);
    m_debridHostsTree->setSortingEnabled(true);
    m_debridHostsTree->setMinimumHeight(m_debridHostsTree->fontMetrics().lineSpacing() * 10);
    groupLayout->addWidget(m_debridHostsTree, 1);
    layout->addWidget(m_debridGroup, 1);
    connect(m_debridCheck, &QCheckBox::toggled, this, [this](bool on) {
        m_debridGroup->setEnabled(on);
        if (!m_loading)
            emit changed();
    });
    connect(m_debridAccounts.tree, &QTreeWidget::currentItemChanged, this, [this] { fillDebridHosts(); });
}

void Ed3kOptionsPages::buildProxy(QVBoxLayout* layout, QWidget* parent)
{
    const auto edited = [this] {
        if (!m_loading)
            emit changed();
    };
    layout->addWidget(noteLabel(tr("Premium hoster accounts can fetch links for other ed3k users, who pay credits per "
                                   "4 MiB piece; switch it per account (Accounts, Edit). The login never leaves this "
                                   "computer. "
                                   "The hoster sees your account and address fetching what others pick. Each link "
                                   "fetched is written to the Hoster log."),
                                parent));
    auto* cacheGroup = new QGroupBox(tr("Proxy cache"), parent);
    auto* form = new QFormLayout(cacheGroup);
    m_proxyCacheSpin = new QSpinBox(cacheGroup);
    m_proxyCacheSpin->setRange(0, 100000);
    m_proxyCacheSpin->setSuffix(tr(" GiB"));
    m_proxyCacheSpin->setSpecialValueText(tr("No cache"));
    m_proxyCacheSpin->setToolTip(tr("Fetched files are kept encrypted (never opened) and served again without hoster "
                                    "traffic. The least recently used go first; files somebody paid for within 7 days "
                                    "stay. No cache: a file goes once nobody needs it."));
    form->addRow(tr("Cache size:"), m_proxyCacheSpin);
    auto* dirRow = new QHBoxLayout;
    m_proxyDirEdit = new QLineEdit(cacheGroup);
    m_proxyDirEdit->setPlaceholderText(QDir::toNativeSeparators(thePrefs.hosterProxyTempDir()));
    m_proxyDirEdit->setToolTip(tr("When you change the folder, the files already cached move there in the background. "
                                  "On another drive they need enough space, with 10 GiB left free; without it they "
                                  "stay in the old folder and are still used."));
    auto* browse = new QPushButton(tr("Browse..."), cacheGroup);
    connect(browse, &QPushButton::clicked, this, [this] {
        const QString dir = FileDialogs::folder(
            m_parent, QStringLiteral("proxyCacheFolder"), tr("Proxy cache folder"), m_proxyDirEdit->text());
        if (!dir.isEmpty())
            m_proxyDirEdit->setText(QDir::toNativeSeparators(dir));
    });
    dirRow->addWidget(m_proxyDirEdit, 1);
    dirRow->addWidget(browse);
    form->addRow(tr("Cache folder:"), dirRow);
    m_proxySeedCheck = new QCheckBox(tr("Share whole cached files as ed3k sources (seeding)"), cacheGroup);
    m_proxySeedCheck->setToolTip(tr("Anyone can download them from this computer under their ed3k root: the same "
                                    "liability as any file you share. The hoster link itself stays private."));
    form->addRow(m_proxySeedCheck);
    layout->addWidget(cacheGroup);
    auto* sellGroup = new QGroupBox(tr("Offer"), parent);
    auto* sellForm = new QFormLayout(sellGroup);
    m_proxyFloorSpin = new QDoubleSpinBox(sellGroup);
    m_proxyFloorSpin->setRange(double(Ed3kHosterPrefs::kProxyPriceMin) / 1e6, 1.0e9);
    m_proxyFloorSpin->setDecimals(1);
    m_proxyFloorSpin->setSuffix(tr(" credits per MiB"));
    m_proxyFloorSpin->setToolTip(tr("Lowest bid taken for a fetch."));
    sellForm->addRow(tr("Lowest price:"), m_proxyFloorSpin);
    m_proxyMaxSizeSpin = new QSpinBox(sellGroup);
    m_proxyMaxSizeSpin->setRange(0, 100000);
    m_proxyMaxSizeSpin->setSuffix(tr(" GiB"));
    m_proxyMaxSizeSpin->setSpecialValueText(tr("No limit"));
    m_proxyMaxSizeSpin->setToolTip(tr("Largest file fetched in one go from a hoster that can't resume a download."));
    sellForm->addRow(tr("Largest unresumable file:"), m_proxyMaxSizeSpin);
    m_proxyDenyEdit = new QLineEdit(sellGroup);
    m_proxyDenyEdit->setPlaceholderText(QStringLiteral("*.exe;*keygen*"));
    m_proxyDenyEdit->setToolTip(tr("File names and links never fetched for others: wildcards separated by ;"));
    sellForm->addRow(tr("Never fetch:"), m_proxyDenyEdit);
    connect(m_proxyDenyEdit, &QLineEdit::textChanged, this, edited);
    layout->addWidget(sellGroup);
    layout->addStretch();
    connect(m_proxyCacheSpin, &QSpinBox::valueChanged, this, edited);
    connect(m_proxyMaxSizeSpin, &QSpinBox::valueChanged, this, edited);
    connect(m_proxyFloorSpin, &QDoubleSpinBox::valueChanged, this, edited);
    connect(m_proxySeedCheck, &QCheckBox::toggled, this, edited);
    connect(m_proxyDirEdit, &QLineEdit::textEdited, this, edited);
    connect(m_proxyDirEdit, &QLineEdit::textChanged, this, edited);
}

void Ed3kOptionsPages::buildProxyBuy(QVBoxLayout* layout, QWidget* parent)
{
    layout->addWidget(noteLabel(tr("Without a premium account of your own, other ed3k users can fetch a hoster file for "
                                   "you, paid with credits per 4 MiB piece. They learn the link and your address. "
                                   "Credits must be on. Not while hiding."),
                                parent));
    auto* group = new QGroupBox(tr("Download"), parent);
    auto* form = new QFormLayout(group);
    m_proxyBuyCombo = new QComboBox(group);
    m_proxyBuyCombo->addItems({tr("Never"), tr("Only when I choose it for a download"),
                               tr("By itself for hosters without a premium account")});
    m_proxyBuyCombo->setToolTip(tr("By itself: links that may carry your login or session are left out; with no proxy of "
                                   "use the link is downloaded as usual."));
    form->addRow(tr("Use proxies:"), m_proxyBuyCombo);
    m_proxyBuyPriceSpin = new QDoubleSpinBox(group);
    m_proxyBuyPriceSpin->setRange(double(Ed3kHosterPrefs::kProxyPriceMin) / 1e6, 1.0e6);
    m_proxyBuyPriceSpin->setDecimals(1);
    m_proxyBuyPriceSpin->setSuffix(tr(" credits per MiB"));
    m_proxyBuyPriceSpin->setToolTip(tr("Your highest bid. You pay less when nobody bids against you. 20 MiB at this price "
                                       "are held back per proxy while it works."));
    form->addRow(tr("Highest price:"), m_proxyBuyPriceSpin);
    layout->addWidget(group);
    auto* riskGroup = new QGroupBox(tr("Trust"), parent);
    auto* riskForm = new QFormLayout(riskGroup);
    m_proxyBuyRootlessSpin = new QSpinBox(riskGroup);
    m_proxyBuyRootlessSpin->setRange(0, 100000);
    m_proxyBuyRootlessSpin->setSuffix(tr(" GiB"));
    m_proxyBuyRootlessSpin->setSpecialValueText(tr("No limit"));
    m_proxyBuyRootlessSpin->setToolTip(tr("A single proxy could send garbage for the whole file when ed3k does not know the "
                                          "file and no second proxy is there to compare with."));
    riskForm->addRow(tr("Largest file from one proxy alone:"), m_proxyBuyRootlessSpin);
    m_proxyBuySamplesCheck = new QCheckBox(tr("Compare sample pieces (about 2 % extra)"), riskGroup);
    m_proxyBuySamplesCheck->setToolTip(tr("Only needed while ed3k does not know the file: with a known ed3k root every block "
                                          "is verified and nothing is compared.\nA few pieces are downloaded a second time: "
                                          "from the hoster with your own premium account while it has traffic left, else from "
                                          "a proxy in another network. A proxy that sent other bytes is never used again."));
    riskForm->addRow(m_proxyBuySamplesCheck);
    layout->addWidget(riskGroup);
    layout->addStretch();
    const auto edited = [this] {
        if (!m_loading)
            emit changed();
    };
    connect(m_proxyBuyCombo, &QComboBox::currentIndexChanged, this, edited);
    connect(m_proxyBuyPriceSpin, &QDoubleSpinBox::valueChanged, this, edited);
    connect(m_proxyBuyRootlessSpin, &QSpinBox::valueChanged, this, edited);
    connect(m_proxyBuySamplesCheck, &QCheckBox::toggled, this, edited);
}

void Ed3kOptionsPages::fillDebridHosts()
{
    if (!m_debridHostsTree)
        return;
    m_debridHostsTree->setSortingEnabled(false);
    m_debridHostsTree->clear();
    QTreeWidgetItem* cur = m_debridAccounts.tree->currentItem();
    const int row = cur ? m_debridAccounts.tree->indexOfTopLevelItem(cur) : -1;
    if (row < 0 || row >= m_debridAccounts.rows.size()) {
        m_debridHostsTree->setSortingEnabled(true);
        return;
    }
    // -1: unlimited; a max shown when there is one
    const auto quota = [](qint64 left, qint64 max, bool bytes) {
        if (left < 0)
            return Ed3kOptionsPages::tr("Unlimited");
        const QString l = bytes ? formatByteSize(uint64(left)) : QLocale().toString(left);
        if (max <= 0)
            return l;
        return Ed3kOptionsPages::tr("%1 of %2").arg(l, bytes ? formatByteSize(uint64(max)) : QLocale().toString(max));
    };
    for (const QCborValue& v : m_debridAccounts.rows.at(row).hosts) {
        const QCborMap h = v.toMap();
        const QString status = h.value(QStringLiteral("status")).toString();
        const bool working = status == QLatin1StringView("working") && h.value(QStringLiteral("unavailableS")).toInteger() <= 0;
        const int factor = int(h.value(QStringLiteral("factor")).toInteger(100));
        auto* it = new QTreeWidgetItem(
            {h.value(QStringLiteral("domain")).toString(), working ? tr("Working") : tr("Not available"),
             quota(h.value(QStringLiteral("linksLeft")).toInteger(-1), h.value(QStringLiteral("linksMax")).toInteger(-1), false),
             quota(h.value(QStringLiteral("trafficLeft")).toInteger(-1), h.value(QStringLiteral("trafficMax")).toInteger(-1), true),
             factor == 100 ? QString() : tr("%1× the size").arg(QLocale().toString(factor / 100.0, 'g', 3))});
        if (!working)
            it->setToolTip(1, status);
        m_debridHostsTree->addTopLevelItem(it);
    }
    m_debridHostsTree->setSortingEnabled(true);
}

void Ed3kOptionsPages::applyAccountCheck(const QString& host, const QString& user, const QCborMap& r)
{
    const QString error = r.value(QStringLiteral("error")).toString();
    // a browser login (OAuth device flow) waits: the result follows once the user allowed it
    const bool login = error == QLatin1StringView("login");
    // a confirmation code waits (2FA, a "new sign in" mail): the check goes on once it is typed
    const bool code = error == QLatin1StringView("code");
    // the login's captcha is being solved (a solver service, or HosterPanel's puzzle window)
    const bool puzzle = error == QLatin1StringView("puzzle");
    bool shown = false;
    for (AccountList* list : {&m_hosterAccounts, &m_solverAccounts, &m_debridAccounts}) {
        bool hit = false;
        for (HosterAccountRow& a : list->rows) {
            if (a.host != host || a.user != user)
                continue;
            hit = true;
            a.checking = login || code || puzzle;
            if (login) {
                a.status = tr("Waiting for the login in the browser...");
                shown = true;
                continue;
            }
            if (code) {
                a.status = tr("Waiting for the confirmation code...");
                shown = true;
                continue;
            }
            if (puzzle) {
                a.status = tr("Solving the login captcha...");
                continue;
            }
            if (list->debrid)
                a.hosts = r.value(QStringLiteral("hosts")).toArray();
            a.checked = QDateTime::currentSecsSinceEpoch();
            if (!r.value(QStringLiteral("valid")).toBool() && !error.isEmpty())
                a.status = accountErrorText(error);
            else
                a.status = accountText(*list, r, r.value(QStringLiteral("multi")).toBool() ? int(a.hosts.size()) : -1);
        }
        if (hit)
            fillAccounts(*list);
        if (hit && list->debrid && !login && !code && !puzzle)
            fillDebridHosts();
    }
    // the code window: HosterPanel's, like a puzzle
    if (code)
        return;
    const QUrl url(r.value(QStringLiteral("login")).toString());
    if (shown && url.scheme() == QLatin1StringView("https"))
        // never a dialog inside the IPC read
        QTimer::singleShot(0, this, [this, host, url] { askBrowserLogin(host, url); });
}

Ed3kHosterPrefs Ed3kOptionsPages::hosterPrefs() const
{
    Ed3kHosterPrefs h = thePrefs.ed3kHoster();   // keeps the YAML-only fields
    h.accounts.clear();
    h.enabled = m_hosterEnabledCheck->isChecked();
    h.singleTransfer = m_hosterSingleCheck->isChecked();
    h.java = m_javaEdit->text().trimmed();
    h.autoJava = m_autoJavaCheck->isChecked();
    h.autoUpdate = m_resolverAutoUpdateCheck->isChecked();
    h.maxStreams = uint32(m_hosterStreamsSpin->value());
    h.maxPerHoster = uint32(m_hosterPerHosterSpin->value());
    h.downRateShare = m_hosterDownShareSpin->value();
    h.downMaxRate = m_hosterDownMaxSpin->value();
    h.askPuzzles = m_hosterPuzzlesCheck->isChecked();
    h.genericHttp = m_hosterGenericCheck->isChecked();
    h.direct = m_hosterDirectCheck->isChecked();
    h.publishLinks = m_publishLinksCheck->isChecked();
    h.fromPeers = m_hosterPeersCheck->isChecked();
    h.checkSearchLinks = m_hosterCheckLinksCheck->isChecked();
    h.extract = m_hosterExtractCheck->isChecked();
    h.deleteArchives = m_hosterDeleteArchivesCheck->isChecked();
    h.keepWritesAtStop = m_extTree->isChecked(m_hosterKeepWritesItem);
    h.shareFiles = m_hosterShareCheck->isChecked();
    h.clipboard = m_hosterClipboardCheck->isChecked();
    h.linkGrabber = m_linkGrabberCheck->isChecked();
    h.grabAll = m_grabAllCheck->isChecked();
    for (const HosterAccountRow& a : m_hosterAccounts.rows) {
        Ed3kHosterAccount acc{a.host, a.user, a.passwordSet ? a.password : QString()};
        acc.uploadKey = a.uploadKey;
        acc.hasUploadKey = a.uploadKeySet ? !a.uploadKey.isEmpty() : a.hasUploadKey;
        acc.chunkedUpload = a.chunkedUpload;
        acc.proxy = a.proxy;
        acc.proxyShare = a.proxyShare;
        acc.proxyReserve = quint64(std::max<qint64>(0, a.proxyReserve));
        acc.proxyFallbackCap = quint64(std::max<qint64>(0, a.proxyFallbackCap));
        h.accounts.append(acc);
    }
    h.proxyBuy = m_proxyBuyCombo->currentIndex();
    h.proxyBuyMaxPrice = quint64(std::llround(m_proxyBuyPriceSpin->value() * 1e6));
    h.proxyBuyRootlessCap = gibOf(m_proxyBuyRootlessSpin);
    h.proxyBuySamples = m_proxyBuySamplesCheck->isChecked();
    h.proxyCache = gibOf(m_proxyCacheSpin);
    h.proxyCacheSeed = m_proxySeedCheck->isChecked();
    h.proxyFloor = quint64(std::llround(m_proxyFloorSpin->value() * 1e6));
    h.proxyMaxSize = gibOf(m_proxyMaxSizeSpin);
    h.proxyCacheDir = m_proxyDirEdit->text().trimmed();
    h.proxyDeny = m_proxyDenyEdit->text().trimmed();
    h.solversEnabled = m_solversCheck->isChecked();
    h.localOcr = m_localOcrCheck->isChecked();
    h.solvers.clear();
    for (const HosterAccountRow& a : m_solverAccounts.rows)
        h.solvers.append({a.host, a.user, a.passwordSet ? a.password : QString()});
    h.debridEnabled = m_debridCheck->isChecked();
    h.debrid.clear();
    for (const HosterAccountRow& a : m_debridAccounts.rows)
        h.debrid.append({a.host, a.user, a.passwordSet ? a.password : QString()});
    return h;
}

void Ed3kOptionsPages::restoreChainUrls()
{
    // the default serves the public ledger only: an own ledger's list may stay empty.
    // chaintube has no default endpoint
    const Ed3kCreditPrefs c = creditPrefs();
    const bool ownLedger = c.chainId != 0 && !c.contract.isEmpty() && !c.isPublicLedger();
    if (!ownLedger && linesOf(m_creditRpcEdit).isEmpty())
        m_creditRpcEdit->setPlainText(Ed3kCreditPrefs::kPublicRpc);
}

void Ed3kOptionsPages::updateChainNote()
{
    if (m_chainSingleNote)
        m_chainSingleNote->setVisible(singleRemoteEndpoint(linesOf(m_chaintubeRpcEdit)));
}

QWidget* Ed3kOptionsPages::buildExtended(QWidget* parent)
{
    auto* page = new QWidget(parent);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(4, 4, 4, 4);
    // as eMule's Extended page: the warning, then the tree
    auto* warning = new QLabel(tr("Warning: Do not change these settings unless you know what you are doing. "
                                  "Otherwise you can easily make things worse for yourself. eMule will run fine "
                                  "without adjusting any of these settings."), page);
    warning->setWordWrap(true);
    auto pal = warning->palette();
    pal.setColor(QPalette::WindowText, themed(QColor(0x80, 0x00, 0x00), QColor(0xFF, 0x6B, 0x6B)));
    warning->setPalette(pal);
    layout->addWidget(warning);

    m_extTree = new OptionsTree(page);
    QTreeWidgetItem* hashing = m_extTree->addGroup(tr("Hashing"), skinIcon(QStringLiteral(":/icons/HardDisk.ico")));
    m_hashRamItem = m_extTree->addSpin(hashing, tr("Block hash RAM"), 0, Preferences::kMaxEd3kHashRamMiB, tr("Auto"),
                                       QStringLiteral("MiB"));
    m_hashRamItem->setToolTip(0, tr("RAM for the ed3k block hashes of shared files (32 bytes per 256 KiB, about "
                                    "128 MiB per TiB shared). Hashes over it that no upload uses are dropped from "
                                    "RAM and read from disk again when a peer asks.\n"
                                    "Auto: 2 % of the RAM, at least 64 MiB and at most 512 MiB."));
    m_lowRamItem = m_extTree->addSpin(hashing, tr("Keep only hashes in use below free RAM"), 0, 100, tr("Never"),
                                      QStringLiteral("%"));
    m_lowRamItem->setToolTip(0, tr("While the free RAM is below this share of the total, only block hashes in use "
                                   "stay in RAM."));
    m_extTree->setValue(m_lowRamItem, 20);
    QTreeWidgetItem* connection = m_extTree->addGroup(tr("Connection"), skinIcon(QStringLiteral(":/icons/Connection.ico")));
    m_lanItem = m_extTree->addCheck(connection, tr("Find ed3k nodes in the local network (restarts the node)"));
    m_lanItem->setToolTip(0, tr("LAN discovery: finds other ed3k nodes on this computer's local networks."));
    m_autoIndexItem = m_extTree->addCheck(connection, tr("Auto connect to the ed3k index node an eD2K server names"));
    m_autoIndexItem->setToolTip(0, tr("eD2K servers that also run an ed3k index node name it at login. "
                                      "Off: the node is only noted in the ed3k log."));
    // Protocol.md §9.2 "The first nodes of a network": operator declares the node open
    m_forceOpenItem = m_extTree->addCheck(connection, tr("This node is reachable: skip NAT tests (restarts the node)"));
    m_forceOpenItem->setToolTip(0, tr("Only when the UDP port is forwarded or the computer has a public address. "
                                      "The node then counts as open without reach tests and serves as a router. "
                                      "Helps a small ed3k network where reach tests find no prober."));
    m_kadProofItem = m_extTree->addCheck(connection, tr("Accept an open port in eD2K Kad as proof"));
    m_kadProofItem->setToolTip(0, tr("When eD2K Kad found its UDP port open, ed3k counts as open too and serves as a "
                                     "router. Only when both networks use the same UDP port and have the same public "
                                     "IPv4 address."));
    m_extTree->setChecked(m_kadProofItem, true);
    m_lanUnlimitedItem = m_extTree->addCheck(connection, tr("No speed limits for ed3k peers in the local network"));
    m_lanUnlimitedItem->setToolTip(0, tr("Uploads to and downloads from ed3k peers on this computer's local networks "
                                         "do not count against the upload and download limits, since they do not "
                                         "use the Internet line."));
    m_extTree->setChecked(m_lanUnlimitedItem, true);
    QTreeWidgetItem* rooms = m_extTree->addGroup(tr("Rooms"), skinIcon(QStringLiteral(":/icons/IRC.ico")));
    m_roomStoreItem = m_extTree->addCheck(rooms, tr("Store recent room posts on disk"));
    m_roomStoreItem->setToolTip(0, tr("Keeps the recent posts of each joined room in a file, shown again after a "
                                      "restart. Without it, only posts other members still hold come back. "
                                      "Posts of private and closed rooms are encrypted with a key kept in the "
                                      "same folder."));
    m_extTree->setChecked(m_roomStoreItem, true);
    m_roomMaxItem = m_extTree->addSpin(rooms, tr("Posts kept per room"), Preferences::kMinEd3kRoomHistoryMax,
                                       Preferences::kMaxEd3kRoomHistoryMax, QString(), QString());
    m_roomMaxItem->setToolTip(0, tr("The newest posts kept per room, in memory and on disk."));
    m_extTree->setValue(m_roomMaxItem, 5000);
    // gateway.md
    m_roomGatewayItem = m_extTree->addCheck(rooms, tr("Serve as a chat gateway for phones"));
    m_roomGatewayItem->setToolTip(0, tr("Phones in chat-only mode can use this node as their gateway: it stays in "
                                        "their rooms while they sleep and keeps the recent posts for them. The phones "
                                        "keep their own keys, and posts of closed rooms stay unreadable here. "
                                        "Uses some memory and traffic.\n"
                                        "Other computers must be able to reach the ed3k UDP port."));
    m_gatewayPuzzleItem = m_extTree->addSpin(rooms, tr("Gateway puzzle for new phone accounts (bits)"), 0,
                                             Preferences::kMaxEd3kGatewayPuzzleBits, tr("Off"), QString());
    m_gatewayPuzzleItem->setToolTip(0, tr("A phone solves this puzzle once before the gateway takes its account, which "
                                          "makes spam accounts expensive. 10 takes about half a minute on a fast "
                                          "computer, longer on a phone; each step up doubles the time. "
                                          "Off: accounts are free. Existing accounts are not affected."));
    m_extTree->setValue(m_gatewayPuzzleItem, Preferences::kDefaultEd3kGatewayPuzzleBits);
    // hops.md §1: which networks' files go under the anonymous key while hiding runs
    QTreeWidgetItem* kad = m_extTree->addGroup(tr("Kad publishing"), skinIcon(QStringLiteral(":/icons/Ed3k.ico")));
    kad->setToolTip(0, tr("While hiding is on, files of the checked networks are shared on ed3k under the anonymous "
                          "key, with their sets and links. Unchecked: they stay under the node key, and a file "
                          "already under the anonymous key is left out of that network's join.\n"
                          "Files already shared keep their key; move them in Shared Files."));
    const QString exposed = tr("Not hidden: the peers of %1 still see this computer's address next to the file, "
                               "and logs of it stay. Others can link that to the anonymous key.");
    m_anonEd2kItem = m_extTree->addCheck(kad, tr("eD2K downloads under the anonymous key"));
    m_anonEd2kItem->setToolTip(0, exposed.arg(QStringLiteral("eD2K")));
    m_anonTorrentItem = m_extTree->addCheck(kad, tr("Torrents under the anonymous key"));
    m_anonTorrentItem->setToolTip(0, exposed.arg(QStringLiteral("BitTorrent")));
    m_anonUsenetItem = m_extTree->addCheck(kad, tr("Usenet downloads under the anonymous key"));
    m_anonUsenetItem->setToolTip(0, tr("Only the Usenet provider sees what this computer downloaded (and can hand "
                                       "over its logs); nothing public lists it."));
    m_extTree->setChecked(m_anonUsenetItem, true);
    m_anonHosterItem = m_extTree->addCheck(kad, tr("Hoster downloads under the anonymous key"));
    m_anonHosterItem->setToolTip(0, tr("Only the hoster sees what this computer downloaded (and can hand over its "
                                       "logs); nothing public lists it. Its download links are not handed out "
                                       "under the anonymous key."));
    m_extTree->setChecked(m_anonHosterItem, true);
    // an ed3k download also takes the torrent, Usenet post and hoster links of its sets
    QTreeWidgetItem* joins = m_extTree->addGroup(tr("Other networks of a download"), skinIcon(QStringLiteral(":/icons/Ed3k.ico")));
    joins->setToolTip(0, tr("An ed3k download whose file is also in a torrent, a Usenet post or at a file hoster "
                            "fetches it there too, that file only. Every byte is checked under its ed3k hash."));
    m_joinAskFilesItem = m_extTree->addCheck(joins, tr("Ask which other files of the set to download"));
    m_joinAskFilesItem->setToolTip(0, tr("When the file is found in a set with other files (the rest of a torrent or "
                                         "post), ask which of them to download too. Off: that file only."));
    m_joinPremiumItem = m_extTree->addCheck(joins, tr("Hoster links only with a premium account"));
    m_joinPremiumItem->setToolTip(0, tr("Uses the hoster links of a set only at hosters with a premium or "
                                        "multi-hoster account set up under Hoster. Free downloads wait and ask for "
                                        "puzzles, which these background downloads never show."));
    m_extTree->setChecked(m_joinPremiumItem, true);
    QTreeWidgetItem* hoster = m_extTree->addGroup(tr("Hoster"), skinIcon(QStringLiteral(":/icons/Hoster.ico")));
    m_hosterKeepWritesItem = m_extTree->addCheck(hoster, tr("Keep the hoster block writes on shutdown"));
    m_hosterKeepWritesItem->setToolTip(0, tr("Downloaded blocks still waiting for the disk are written before the "
                                             "program exits, instead of being dropped and downloaded again. Exit "
                                             "can take longer on a slow disk (network or cloud folder)."));
    connect(m_extTree, &OptionsTree::changed, this, [this] {
        if (!m_loading)
            emit changed();
    });
    layout->addWidget(m_extTree, 1);
    return page;
}

QWidget* Ed3kOptionsPages::buildAutoCredits(QWidget* parent)
{
    auto* page = new QWidget(parent);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(4, 4, 4, 4);
    const auto edited = [this] {
        if (!m_loading)
            emit changed();
    };

    // spends credits on its own: off by default
    m_autoBidCheck = new QCheckBox(tr("Autostart highspeed download"), page);
    m_autoBidCheck->setToolTip(tr("Once the credit balance reaches the threshold, every ed3k download bids the credit "
                                  "factor for priority upload slots. It stops before about 20 credits are left, "
                                  "from what downloads spent in the past seconds, so the account is never overdrawn."));
    layout->addWidget(m_autoBidCheck);
    m_autoBidGroup = new QGroupBox(page);
    auto* groupLayout = new QVBoxLayout(m_autoBidGroup);
    auto* form = new QFormLayout;
    form->setFormAlignment(Qt::AlignLeft | Qt::AlignTop);
    form->setFieldGrowthPolicy(QFormLayout::FieldsStayAtSizeHint);
    m_autoFactorSpin = new QDoubleSpinBox(m_autoBidGroup);
    m_autoFactorSpin->setDecimals(1);
    m_autoFactorSpin->setSingleStep(0.5);
    m_autoFactorSpin->setRange(Ed3kCreditPrefs::kAutoFactorMin / 10.0, Ed3kCreditPrefs::kAutoFactorMax / 10.0);
    m_autoFactorSpin->setValue(5.0);
    m_autoFactorSpin->setSuffix(tr(" credits/MiB"));
    m_autoFactorSpin->setToolTip(tr("The most paid per MiB for a priority slot while the autostart runs."));
    form->addRow(tr("Credit factor:"), m_autoFactorSpin);
    m_autoThresholdSpin = new QSpinBox(m_autoBidGroup);
    m_autoThresholdSpin->setRange(int(Ed3kCreditPrefs::kAutoThresholdMin), 1'000'000'000);
    m_autoThresholdSpin->setValue(2000);
    m_autoThresholdSpin->setSuffix(tr(" credits"));
    m_autoThresholdSpin->setToolTip(tr("The balance at which the autostart begins. It then runs down to about 20 credits."));
    form->addRow(tr("Autostart threshold:"), m_autoThresholdSpin);
    groupLayout->addLayout(form);
    m_autoNoteLabel = noteLabel(QString(), m_autoBidGroup);
    groupLayout->addWidget(m_autoNoteLabel);
    layout->addWidget(m_autoBidGroup);
    // credit.md §9: credits are on by default, so the user reads it here
    auto* notes = new QGroupBox(tr("What credits show to others"), page);
    auto* notesLayout = new QVBoxLayout(notes);
    auto* notesLabel = noteLabel(notesText(), notes);
    notesLabel->setTextFormat(Qt::RichText);
    notesLayout->addWidget(notesLabel);
    layout->addWidget(notes);
    layout->addStretch();
    connect(m_autoBidCheck, &QCheckBox::toggled, this, [this, edited] {
        updateAutoCredits();
        edited();
    });
    connect(m_autoFactorSpin, &QDoubleSpinBox::valueChanged, this, edited);
    connect(m_autoThresholdSpin, &QSpinBox::valueChanged, this, edited);
    // no effect while ed3k is off
    connect(m_enabledCheck, &QCheckBox::toggled, this, [this] { updateAutoCredits(); });
    updateAutoCredits();
    return page;
}

void Ed3kOptionsPages::updateAutoCredits()
{
    if (!m_autoBidGroup)
        return;
    const bool ed3kOn = m_enabledCheck->isChecked();
    m_autoBidCheck->setEnabled(ed3kOn);
    m_autoBidGroup->setEnabled(ed3kOn && m_autoBidCheck->isChecked());
    if (!ed3kOn) {
        m_autoNoteLabel->setText(tr("ed3k is off: this has no effect."));
        return;
    }
    const QCborMap& c = m_creditStatus;
    if (c.isEmpty() || !c.value(QStringLiteral("configured")).toBool()) {
        m_autoNoteLabel->clear();
        return;
    }
    if (c.value(QStringLiteral("overdrawn")).toBool()) {
        m_autoNoteLabel->setText(tr("The account is overdrawn: nothing is bid."));
        return;
    }
    const qint64 balance = c.value(QStringLiteral("balance")).toInteger(-1);
    if (c.value(QStringLiteral("ledgerDown")).toBool()) {
        m_autoNoteLabel->setText(tr("The credit ledger cannot be reached: downloads go on without high speed."));
        return;
    }
    const QString bal = balance < 0 ? tr("not read yet") : creditsText(balance);
    m_autoNoteLabel->setText(c.value(QStringLiteral("autoActive")).toBool()
                                 ? tr("Highspeed download is running. Balance: %1").arg(bal)
                                 : tr("Highspeed download is not running. Balance: %1").arg(bal));
}

QString Ed3kOptionsPages::creditText(double balance, const QString& currency)
{
    if (balance < 0)
        return tr("Valid");
    const QString money = QString(QLocale().toString(balance, 'f', balance < 1 ? 4 : 2) + u' ' + currency).trimmed();
    return balance > 0 ? tr("Credit: %1").arg(money) : tr("No credit (%1)").arg(money);
}

void Ed3kOptionsPages::askBrowserLogin(const QString& host, const QUrl& url)
{
    // not modal: the check goes on and the row shows its result
    auto* box = new QMessageBox(QMessageBox::Information, tr("Log in at %1").arg(host),
                                tr("%1 logs in through your browser only. Open the page, log in there and allow "
                                   "the access.\n\nThe check goes on by itself; the login is kept for later.")
                                    .arg(host),
                                QMessageBox::Close, m_parent);
    box->setAttribute(Qt::WA_DeleteOnClose);
    QPushButton* open = box->addButton(tr("Open Browser"), QMessageBox::AcceptRole);
    box->setDefaultButton(open);
    connect(open, &QPushButton::clicked, box, [url] { QDesktopServices::openUrl(url); });
    box->open();
}

bool Ed3kOptionsPages::saveAccounts(AccountList& list)
{
    if (!m_ipc || !m_ipc->isConnected())
        return false;
    IpcMessage req(IpcMsgType::SetPreferences);
    req.append(accountKey(list));
    req.append(accountRows(list));
    m_ipc->sendRequest(std::move(req));
    // the GUI's copy follows, as Apply's saveLocal() does: stored passwords and sessions stay
    Ed3kHosterPrefs h = thePrefs.ed3kHoster();
    QList<Ed3kHosterAccount>& target = list.solvers ? h.solvers : list.debrid ? h.debrid : h.accounts;
    const QList<Ed3kHosterAccount> before = target;
    target.clear();
    for (const HosterAccountRow& a : list.rows) {
        Ed3kHosterAccount acc{a.host, a.user, a.passwordSet ? a.password : QString()};
        acc.uploadKey = a.uploadKey;
        acc.hasUploadKey = a.uploadKeySet ? !a.uploadKey.isEmpty() : a.hasUploadKey;
        acc.chunkedUpload = a.chunkedUpload;
        acc.proxy = a.proxy;
        acc.proxyShare = a.proxyShare;
        acc.proxyReserve = quint64(std::max<qint64>(0, a.proxyReserve));
        acc.proxyFallbackCap = quint64(std::max<qint64>(0, a.proxyFallbackCap));
        for (const Ed3kHosterAccount& o : before) {
            if (o.host != acc.host || o.user != acc.user)
                continue;
            if (acc.password.isEmpty())
                acc.password = o.password;
            if (acc.password == o.password)
                acc.session = o.session;
            if (acc.uploadKey.isEmpty() && acc.hasUploadKey)
                acc.uploadKey = o.uploadKey;
        }
        target.append(acc);
    }
    thePrefs.setEd3kHoster(h);
    return true;
}

QCborArray Ed3kOptionsPages::accountRows(const AccountList& list)
{
    // a password only when typed here: the daemon keeps the stored one otherwise
    QCborArray out;
    for (const HosterAccountRow& a : list.rows) {
        QCborMap m{{QStringLiteral("host"), a.host}, {QStringLiteral("user"), a.user}};
        if (a.passwordSet)
            m.insert(QStringLiteral("password"), a.password);
        // an upload key only when typed or removed here: absent keeps the stored one
        if (a.uploadKeySet)
            m.insert(QStringLiteral("uploadKey"), a.uploadKey);
        if (!list.services()) {
            m.insert(QStringLiteral("chunkedUpload"), a.chunkedUpload);
            m.insert(QStringLiteral("proxy"), a.proxy);
            m.insert(QStringLiteral("proxyShare"), a.proxyShare);
            m.insert(QStringLiteral("proxyReserve"), a.proxyReserve);
            m.insert(QStringLiteral("proxyFallbackCap"), a.proxyFallbackCap);
        }
        out.append(m);
    }
    return out;
}

QString Ed3kOptionsPages::accountKey(const AccountList& list)
{
    return list.solvers  ? QStringLiteral("ed3kHosterSolvers")
           : list.debrid ? QStringLiteral("ed3kHosterDebrid")
                         : QStringLiteral("ed3kHosterAccounts");
}

QString Ed3kOptionsPages::accountText(const AccountList& list, const QCborMap& check, int hosts, int working)
{
    if (!check.value(QStringLiteral("valid")).toBool()) {
        // login worked, the account can't download
        const QString unusable = check.value(QStringLiteral("unusable")).toString();
        if (unusable == QLatin1StringView("free"))
            return list.debrid ? tr("Free account: downloads need premium") : tr("Free account: not usable");
        if (unusable == QLatin1StringView("expired"))
            return tr("Premium expired");
        if (unusable == QLatin1StringView("login"))
            return tr("Login needed: press Check to log in through the browser");
        return tr("Not valid");
    }
    if (list.solvers)
        return creditText(check.value(QStringLiteral("balance")).toDouble(-1), check.value(QStringLiteral("currency")).toString());
    if (list.debrid && hosts < 0)
        return tr("Valid, but downloads no other hosters");
    const bool premium = check.value(QStringLiteral("premium")).toBool();
    QString text = premium ? tr("Premium") : tr("Free");
    if (const qint64 exp = check.value(QStringLiteral("expires")).toInteger(); exp > 0)
        text = (premium ? tr("Premium until %1") : tr("Free until %1"))
                   .arg(toDisplayString(QDateTime::fromSecsSinceEpoch(exp).date()));
    // traffic: none told = unlimited or unknown, said nothing
    if (const qint64 left = check.value(QStringLiteral("trafficLeft")).toInteger(-1); left >= 0) {
        const qint64 max = check.value(QStringLiteral("trafficMax")).toInteger(-1);
        text = max > 0 ? tr("%1, %2 of %3 traffic left").arg(text, formatByteSize(uint64(left)), formatByteSize(uint64(max)))
                       : tr("%1, %2 traffic left").arg(text, formatByteSize(uint64(left)));
    } else if (check.value(QStringLiteral("unlimited")).toBool()) {
        text = tr("%1, unlimited traffic").arg(text);
    }
    if (!list.debrid)
        return text;
    if (working >= 0)
        return tr("%1, %2 of %n hoster(s) usable", nullptr, hosts).arg(argStr(text), argStr(working));
    return tr("%1, %n hoster(s)", nullptr, hosts).arg(text);
}

QString Ed3kOptionsPages::accountErrorText(const QString& error)
{
    if (error == QLatin1StringView("io") || error == QLatin1StringView("unavailable"))
        return tr("Not reachable");
    if (error == QLatin1StringView("noLogin"))
        return tr("No password stored");
    if (error == QLatin1StringView("noAccounts") || error == QLatin1StringView("noPlugin"))
        return tr("For uploads only: downloads use no account there");
    if (error == QLatin1StringView("captcha"))
        return tr("Login captcha not solved: press Check again, or add a captcha solver");
    return tr("Not valid");
}

void Ed3kOptionsPages::checkStaleAccounts()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    m_ipc->sendRequest(IpcMessage(IpcMsgType::CheckHosterAccounts), [self = QPointer<Ed3kOptionsPages>(this)](const IpcMessage&) {
        if (self)
            self->requestStatus();   // which ones are checked now
    });
}

} // namespace eMule
