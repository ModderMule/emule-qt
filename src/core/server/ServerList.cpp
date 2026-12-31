#include "pch.h"
/// @file ServerList.cpp
/// @brief ED2K server collection implementation — port of CServerList from MFC.

#include "ServerList.h"
#include "ServerConnect.h"
#include "app/AppContext.h"
#include "prefs/Preferences.h"
#include "ipfilter/IPFilter.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadPrefs.h"
#include "net/EncryptedDatagramSocket.h"
#include "net/HttpFileDownload.h"
#include "net/Packet.h"
#include "protocol/ED2KLink.h"
#include "protocol/Tag.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/Log.h"
#include "utils/Opcodes.h"
#include "utils/OtherFunctions.h"
#include "utils/SafeFile.h"
#include "utils/TimeUtils.h"
#include "utils/ArgStr.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QHostAddress>
#include <QRandomGenerator>
#include <QTextStream>


namespace eMule {

// ---------------------------------------------------------------------------
// Constructor
// ---------------------------------------------------------------------------

ServerList::ServerList(QObject* parent)
    : QObject(parent)
{
    // Any list change schedules a save (see process()).
    connect(this, &ServerList::serverAdded, this, &ServerList::markDirty);
    connect(this, &ServerList::serverAboutToBeRemoved, this, &ServerList::markDirty);
    connect(this, &ServerList::serverUpdated, this, &ServerList::markDirty);
    connect(this, &ServerList::listReloaded, this, &ServerList::markDirty);
}

// ---------------------------------------------------------------------------
// Start-up load
// ---------------------------------------------------------------------------

bool ServerList::init(const QString& configDir)
{
    const QDir dir(configDir);
    const QString serverMetPath = dir.filePath(QStringLiteral("server.met"));
    bool ok = false;
    if (QFile::exists(serverMetPath)) {
        ok = loadServerMet(serverMetPath);
        if (!ok)
            logWarning(QStringLiteral("Failed to load server.met at %1").arg(serverMetPath));
        else if (serverCount() == 0)
            logWarning(QStringLiteral("server.met loaded but contains 0 servers"));
        else
            logInfo(QStringLiteral("Loaded %1 servers from server.met").arg(serverCount()));
    } else {
        logWarning(QStringLiteral("No server.met found at %1 — server list is empty").arg(serverMetPath));
    }

    // Static flags live only in staticservers.dat, not in server.met (#26).
    // Loaded even without server.met: its entries are added if missing.
    const size_t before = serverCount();
    if (loadStaticServers(dir.filePath(QStringLiteral("staticservers.dat"))))
        logInfo(QStringLiteral("Loaded static servers (%1 new)").arg(serverCount() - before));

    // Servers removed as dead (#161); not in server.met, which stays small.
    const auto now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    m_deadServers.load(dir.filePath(QStringLiteral("deadservers.dat")), now);
    m_deadServers.prune(thePrefs.deadServerBlockDays(), now);
    m_dirty = false;   // just loaded from disk
    return ok;
}

// ---------------------------------------------------------------------------
// Persistence — server.met binary format
// ---------------------------------------------------------------------------

bool ServerList::loadServerMet(const QString& filePath)
{
    removeAllServers();
    bool ok = addServerMetToList(filePath, false);
    if (!ok) {
        // Missing or cut short: the previous save is still there. Whatever was read
        // from the damaged file stays; duplicates are skipped.
        const QString bakPath = filePath + QStringLiteral(".bak");
        if (QFile::exists(bakPath)) {
            logWarning(QStringLiteral("server.met unusable, reading server.met.bak"));
            ok = addServerMetToList(bakPath, false);
        }
    }
    if (!ok)
        return false;
    emit listReloaded();
    return true;
}

bool ServerList::saveServerMet(const QString& filePath)
{
    auto& writer = BackgroundFileWriter::instance();
    if (!saveServerMetLater(filePath))
        return false;
    writer.flush(filePath);
    return !writer.failed(filePath);
}

bool ServerList::saveServerMetLater(const QString& filePath)
{
    if (thePrefs.wantsFileSavingLog())
        logDebug([&]() -> QString { return QStringLiteral("Saving servers list file \"%1\"").arg(filePath); });

    SafeMemFile file;
    try {
        // MFC: CServerList::SaveServermet() writes 0xE0 — the only header stock
        // eMule accepts for server.met. (0x0F is a known2.met header.)
        file.writeUInt8(MET_HEADER_SERVERMET);
        file.writeUInt32(static_cast<uint32>(m_servers.size()));

        for (const auto& srv : m_servers) {
            // Don't write potentially outdated IPs of dynIP servers
            file.writeUInt32(srv->hasDynIP() ? 0 : srv->ipAddress().toNetworkUint32());
            file.writeUInt16(srv->port());

            // Write tag count placeholder, then tags, then fix count
            const qint64 tagCountPos = file.position();
            file.writeUInt32(0);

            const uint32 tagCount = srv->writeTags(file);

            // Seek back and write actual tag count
            const qint64 endPos = file.position();
            file.seek(tagCountPos, 0);
            file.writeUInt32(tagCount);
            file.seek(endPos, 0);
        }
    } catch (const FileException& ex) {
        logError(QStringLiteral("Error saving server.met: %1").arg(QLatin1StringView(ex.what())));
        return false;
    }
    BackgroundFileWriter::instance().write(filePath, file.takeBuffer(),
                                           BackgroundFileWriter::rotatingSave(theApp.commitFilesNow()));

    m_dirty = false;
    m_lastServerMetSave = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    emit listSaved();
    return true;
}

bool ServerList::addServerMetToList(const QString& filePath, bool merge)
{
    BackgroundFileWriter::instance().flush(filePath);   // a queued save is newer
    SafeFile file;
    if (!file.open(filePath, QIODevice::ReadOnly)) {
        if (!merge)
            logError(QStringLiteral("Failed to open server.met: %1").arg(filePath));
        return false;
    }
    // the limit of a downloaded list holds for a file put there by hand too
    if (static_cast<uint64>(file.length()) > kMaxDownloadBytes) {
        logError(QStringLiteral("server.met not loaded: %1 is too large").arg(filePath));
        return false;
    }

    try {
        const uint8 header = file.readUInt8();
        if (header != MET_HEADER && header != MET_HEADER_I64TAGS && header != MET_HEADER_SERVERMET) {
            logError(QStringLiteral("Bad server.met header: 0x%1").arg(header, 2, 16, QChar(u'0')));
            return false;
        }

        const uint32 serverCount = file.readUInt32();
        for (uint32 j = 0; j < serverCount; ++j) {
            auto srv = std::make_unique<Server>(file, true);

            if (merge)
                srv->setPreference(ServerPriority::Normal);

            // Capture the parsed metadata + identity before substituting a
            // placeholder name or moving the server into the list (#30).
            const QString addr = srv->address();
            const uint16 port = srv->port();
            const QString parsedName = srv->name();          // may be empty
            const QString parsedDesc = srv->description();

            if (srv->name().isEmpty())
                srv->setName(srv->address());

            // On a merge, a duplicate returns nullptr; refresh the existing entry's
            // name/description from the freshly-parsed list when they carried real
            // values. MFC load-merge — ServerList.cpp:173-182.
            if (addServer(std::move(srv)) == nullptr && merge) {
                if (Server* existing = findByAddress(addr, port)) {
                    if (!parsedName.isEmpty())
                        existing->setName(parsedName);
                    if (!parsedDesc.isEmpty())
                        existing->setDescription(parsedDesc);
                    emit serverUpdated(existing);
                }
            }
        }
    } catch (const FileException& ex) {
        logError(QStringLiteral("Error reading server.met: %1").arg(QLatin1StringView(ex.what())));
        return false;
    }

    return true;
}

// ---------------------------------------------------------------------------
// Static servers — text format
// ---------------------------------------------------------------------------

bool ServerList::loadStaticServers(const QString& filePath)
{
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return false;

    QTextStream stream(&file);

    QString line;
    while (stream.readLineInto(&line)) {
        if (line.size() < 5)
            continue;
        if (line.startsWith(u'#') || line.startsWith(u'/'))
            continue;

        // Skip BOM if present
        if (line.startsWith(QChar(0xFEFF)))
            line = line.mid(1);

        // Format: host:port,priority,Name — where host:port may be "[2001:db8::1]:4661".
        qsizetype commaPos = line.indexOf(u',');
        const QString hostPort = (commaPos < 0) ? line : line.left(commaPos);
        const auto hp = parseHostPort(hostPort);
        if (!hp)
            continue;
        line = (commaPos < 0) ? QString() : line.mid(commaPos + 1);

        // Parse priority
        commaPos = line.indexOf(u',');
        auto priority = ServerPriority::High;
        QString srvName;
        if (commaPos == 1) {
            const int priVal = line.left(commaPos).toInt();
            if (priVal >= 0 && priVal <= 2)
                priority = static_cast<ServerPriority>(priVal);
            srvName = line.mid(commaPos + 1).trimmed();
        } else {
            srvName = line.trimmed();
        }

        // Classify: a numeric address must NOT become a dynIP, or every connect fires a
        // pointless QDnsLookup on a literal and marks the server dead.
        auto srv = Server::fromAddressString(hp->host, hp->port);
        if (!srv)
            continue;
        const uint16 nPort = hp->port;
        srv->setName(srvName);
        srv->setStaticMember(true);
        srv->setPreference(priority);

        Server* existing = findByAddress(srv->address(), nPort);
        if (existing) {
            existing->setName(srvName);
            existing->setStaticMember(true);
            existing->setPreference(priority);
        } else {
            addServer(std::move(srv), ServerOrigin::Manual);   // user's own list
        }
    }

    return true;
}

bool ServerList::saveStaticServers(const QString& filePath) const
{
    QFile file(filePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        logError(QStringLiteral("Failed to save static servers: %1").arg(filePath));
        return false;
    }

    QTextStream stream(&file);
    stream << QChar(0xFEFF);  // Unicode BOM

    for (const auto& srv : m_servers) {
        if (srv->isStaticMember()) {
            // addressWithPort() brackets an IPv6 literal so the line parses back.
            stream << srv->addressWithPort()
                   << u',' << static_cast<uint32>(srv->preference())
                   << u',' << srv->name() << QStringLiteral("\r\n");
        }
    }

    return true;
}

// ---------------------------------------------------------------------------
// Text file import (ip:port lines and ed2k links)
// ---------------------------------------------------------------------------

int ServerList::addServersFromTextFile(const QString& filePath)
{
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return 0;

    QTextStream stream(&file);
    int added = 0;

    QString line;
    while (stream.readLineInto(&line)) {
        line = line.trimmed();
        if (line.isEmpty() || line.startsWith(u'#') || line.startsWith(u'/'))
            continue;

        // Try ed2k link first
        if (line.startsWith(QStringLiteral("ed2k://"), Qt::CaseInsensitive)) {
            auto linkOpt = parseED2KLink(line);
            if (linkOpt && std::holds_alternative<ED2KServerLink>(*linkOpt)) {
                const auto& srvLink = std::get<ED2KServerLink>(*linkOpt);
                // The link address may be an IPv4/IPv6 literal or a hostname.
                if (auto srv = Server::fromAddressString(srvLink.address, srvLink.port)) {
                    srv->setName(srvLink.address);
                    // A dual-stack link's v6= joins an IPv4 primary (Server::addAddress
                    // refuses it for a dynIP entry).
                    if (const Address addr6 = Address::fromString(srvLink.address6);
                        !addr6.isNull() && isGoodServerIP(addr6))
                        srv->addAddress(addr6);
                    if (addServer(std::move(srv)))
                        ++added;
                }
            }
            continue;
        }

        // Try host:port format ("[2001:db8::1]:4661" included)
        const auto hp = parseHostPort(line);
        if (!hp)
            continue;

        auto srv = Server::fromAddressString(hp->host, hp->port);
        if (!srv)
            continue;
        srv->setName(hp->host);
        if (addServer(std::move(srv)))
            ++added;
    }

    return added;
}

// ---------------------------------------------------------------------------
// Add / Remove
// ---------------------------------------------------------------------------

Server* ServerList::addServer(std::unique_ptr<Server> server, ServerOrigin origin)
{
    if (!server)
        return nullptr;

    // Validate IP for non-dynIP servers
    if (!server->hasDynIP() && !isGoodServerIP(*server))
        return nullptr;

    // Reject IP-filtered servers. dynIP servers are filtered post-DNS in
    // ServerSocket::dialResolved (TCP) and UDPSocket::queueDNSRequest (UDP),
    // so skip them here (matching MFC). MFC: CServerList::AddServer() — ServerList.cpp:210-222.
    if (!server->hasDynIP() && isFilteredServerIP(server->ipAddress(), u"AddServer", server->name()))
        return nullptr;

    // On a duplicate, keep the existing entry. Only the user's own add revives it:
    // a server named in somebody's list is not thereby alive, and reviving it there
    // let a dead server keep its count at zero forever. (MFC resets on every
    // duplicate — CServerList::AddServer(), ServerList.cpp:230-234.) Name/description
    // are NOT refreshed here (an OP_SERVERLIST placeholder must not clobber a real
    // name); the load-merge path does that explicitly.
    // #161: removed as dead, kept out while blocked; the user's own add lifts it.
    const auto now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    if (origin == ServerOrigin::Manual) {
        if (m_deadServers.unblock(*server))
            m_deadServers.save();
    } else if (m_deadServers.isBlocked(*server, thePrefs.deadServerBlockDays(), now)) {
        return nullptr;
    }

    if (isDuplicate(*server)) {
        if (origin == ServerOrigin::Manual) {
            Server* existing = findByAddress(server->address(), server->port());
            if (existing == nullptr)
                existing = findByIPTcp(server->ipAddress(), server->port());
            if (existing != nullptr) {
                existing->resetFailedCount();
                emit serverUpdated(existing);
            }
        }
        return nullptr;
    }

    Server* raw = server.get();
    m_servers.push_back(std::move(server));
    emit serverAdded(raw);
    return raw;
}

void ServerList::addServersFromPacket(const uint8* data, uint32 size)
{
    // MFC: CServerSocket::ProcessPacket() OP_SERVERLIST — ServerSocket.cpp:474.
    // Layout: uint8 count, then count * (uint32 ip, uint16 port).
    if (data == nullptr || size < 1)
        return;

    const uint32 count = peekUInt8(data);

    // Reject a truncated/oversized announcement outright (the bounds check the
    // reference has and the port previously lacked).
    if (1u + count * 6u > size)
        return;

    int added = 0;
    uint32 offset = 1;
    for (uint32 i = 0; i < count; ++i) {
        const uint32 ip = peekUInt32(data + offset);        // network byte order
        const uint16 port = peekUInt16(data + offset + 4);
        offset += 6;

        auto srv = std::make_unique<Server>(ip, port);
        srv->setPreference(ServerPriority::Low);
        srv->setName(srv->address());
        if (addServer(std::move(srv)))  // handles IP-validity + dedup
            ++added;
    }

    // S5: eNode-go widens the packet with an optional trailing IPv6 block after the
    // self-terminating v4 count — <v6count:uint8> then v6count × (<ipv6:16><port:2 LE>).
    // Absent against a legacy server (not even a zero byte), so classic lists are
    // unaffected; a v4-only parser simply stops here.
    if (offset < size) {
        const uint32 v6count = peekUInt8(data + offset);
        ++offset;
        if (offset + v6count * 18u <= size) {
            for (uint32 i = 0; i < v6count; ++i) {
                const Address v6 = Address::fromIPv6Bytes(data + offset);
                const uint16 port = peekUInt16(data + offset + 16);
                offset += 18;

                auto srv = std::make_unique<Server>(v6, port);
                srv->setPreference(ServerPriority::Low);
                srv->setName(v6.toString());
                if (addServer(std::move(srv)))  // isGoodServerIP accepts a routable IPv6
                    ++added;
            }
        }
    }

    if (added > 0)
        logInfo(QStringLiteral("Added %1 server(s) advertised by a connected server").arg(added));
}

bool ServerList::removeServer(const Server* server)
{
    for (size_t i = 0; i < m_servers.size(); ++i) {
        if (m_servers[i].get() == server) {
            emit serverAboutToBeRemoved(server);
            adjustPositionsAfterRemoval(i);
            m_servers.erase(m_servers.begin() + static_cast<ptrdiff_t>(i));
            ++m_deletedServerCount;
            return true;
        }
    }
    return false;
}

int ServerList::removeDeadServers()
{
    if (!thePrefs.removeDeadServers())
        return 0;
    const auto now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    const uint32 days = thePrefs.deadServerBlockDays();
    int removed = 0;
    for (size_t i = m_servers.size(); i-- > 0;) {
        Server* srv = m_servers[i].get();
        // Static servers are never disabled; checked anyway, they are the user's own.
        if (!srv->isDisabled() || srv->isStaticMember())
            continue;
        logInfo(QStringLiteral("Removing dead server %1 (%2, failed %3 times)%4")
                    .arg(argStr(srv->name()), argStr(srv->addressWithPort()), argStr(srv->failedCount()),
                         argStr(days > 0 ? QStringLiteral(", blocked for %1 days").arg(days) : QString())));
        if (days > 0)
            m_deadServers.block(*srv, now);
        removeServer(srv);
        ++removed;
    }
    if (removed > 0 && days > 0)
        m_deadServers.save();
    return removed;
}

int ServerList::removeFilteredServers()
{
    if (!thePrefs.filterServerByIP() || !theApp.ipFilter)
        return 0;

    int removed = 0;
    for (auto i = static_cast<ptrdiff_t>(m_servers.size()) - 1; i >= 0; --i) {
        const Server* srv = m_servers[static_cast<size_t>(i)].get();
        // Unresolved dynIP entries have no address yet; the DNS paths check them
        if (!isFilteredServerIP(srv->ipAddress(), u"Updated", srv->name()))
            continue;
        emit serverAboutToBeRemoved(srv);
        adjustPositionsAfterRemoval(static_cast<size_t>(i));
        m_servers.erase(m_servers.begin() + i);
        ++removed;
    }
    if (removed > 0)
        logInfo(QStringLiteral("Removed %1 IP-filtered server(s)").arg(removed));
    return removed;
}

void ServerList::removeAllServers()
{
    for (const auto& srv : m_servers)
        emit serverAboutToBeRemoved(srv.get());
    m_deletedServerCount += static_cast<uint32>(m_servers.size());
    m_servers.clear();
    m_serverPos = 0;
    m_searchServerPos = 0;
    m_statServerPos = 0;
}

void ServerList::removeDuplicatesByAddress(const Server* except)
{
    if (except == nullptr)
        return;

    const QString addr = except->address();
    const uint16 port = except->port();

    // Reverse iteration so erasures don't invalidate the indices we have yet to
    // visit. MFC: CServerList::RemoveDuplicatesByAddress() — ServerList.cpp:866.
    for (auto i = static_cast<ptrdiff_t>(m_servers.size()) - 1; i >= 0; --i) {
        const Server* srv = m_servers[static_cast<size_t>(i)].get();
        if (srv != except && srv->port() == port
            && srv->address().compare(addr, Qt::CaseInsensitive) == 0) {
            emit serverAboutToBeRemoved(srv);
            adjustPositionsAfterRemoval(static_cast<size_t>(i));
            m_servers.erase(m_servers.begin() + i);
        }
    }
}

void ServerList::removeDuplicatesByIP(const Server* except)
{
    if (except == nullptr || except->ipAddress().isNull())
        return;

    const Address ip = except->ipAddress();
    const uint16 port = except->port();

    // MFC: CServerList::RemoveDuplicatesByIP() — ServerList.cpp:879.
    for (auto i = static_cast<ptrdiff_t>(m_servers.size()) - 1; i >= 0; --i) {
        const Server* srv = m_servers[static_cast<size_t>(i)].get();
        if (srv != except && srv->port() == port
            && (srv->hasAddress(ip) || srv->hasAddress(except->ipv6Address()))) {
            emit serverAboutToBeRemoved(srv);
            adjustPositionsAfterRemoval(static_cast<size_t>(i));
            m_servers.erase(m_servers.begin() + i);
        }
    }
}

Server* ServerList::applyResolvedIP(const QString& dn, uint16 port, const Address& ip)
{
    // MFC: SetIP + RemoveDuplicatesByIP — ServerSocket.cpp:79 / UDPSocket.cpp:618.
    Server* entry = findByAddress(dn, port);
    if (entry == nullptr)
        return nullptr;
    entry->setIpAddress(ip);
    removeDuplicatesByIP(entry);
    notifyServerUpdated(entry);
    return entry;
}

Server* ServerList::attachAddress(Server* entry, const Address& addr)
{
    if (entry == nullptr || addr.isNull() || entry->hasDynIP() || entry->hasAddress(addr))
        return entry;

    // Only fill a missing family; never swap an address the entry already holds.
    const Address current = addr.isIPv6() ? entry->ipv6Address() : entry->ipv4Address();
    if (!current.isNull()) {
        logServerVerbose([&]() -> QString { return QStringLiteral("attachAddress: %1 already has %2, ignoring %3")
                             .arg(entry->name(), ipstr(current), ipstr(addr)); });
        return entry;
    }
    if (!isGoodServerIP(addr) || isFilteredServerIP(addr, u"ServerIdent", entry->name()))
        return entry;

    // The twin row of the same server, reached on the other family.
    Server* twin = nullptr;
    for (const auto& srv : m_servers) {
        if (srv.get() != entry && srv->port() == entry->port() && srv->hasAddress(addr)) {
            twin = srv.get();
            break;
        }
    }
    if (twin != nullptr) {
        const bool hashConflict = twin->hasServerHash() && entry->hasServerHash()
                                  && twin->serverHash() != entry->serverHash();
        // A twin that already pairs addr with a different address of entry's family
        // is some other server — a claim is not enough to take it over.
        const Address twinOther = twin->otherFamilyAddress(addr);
        const bool familyConflict = !twinOther.isNull() && !entry->hasAddress(twinOther);
        if (hashConflict || familyConflict) {
            logDebug([&]() -> QString { return QStringLiteral("Server %1 claims %2, which belongs to server %3 — not merged")
                        .arg(entry->addressWithPort(), ipstr(addr), twin->addressWithPort()); });
            return entry;
        }
    }

    entry->addAddress(addr);
    if (twin != nullptr) {
        // Keep the stronger user settings of both rows.
        const auto rank = [](ServerPriority p) {
            return p == ServerPriority::High ? 2 : p == ServerPriority::Normal ? 1 : 0;
        };
        if (rank(twin->preference()) > rank(entry->preference()))
            entry->setPreference(twin->preference());
        entry->setStaticMember(entry->isStaticMember() || twin->isStaticMember());
        entry->setFailedCount(std::min(entry->failedCount(), twin->failedCount()));
        entry->setDisabled(entry->isDisabled() && twin->isDisabled());
        if (entry->obfuscationPortTCP() == 0)
            entry->setObfuscationPortTCP(twin->obfuscationPortTCP());
        if (entry->obfuscationPortUDP() == 0)
            entry->setObfuscationPortUDP(twin->obfuscationPortUDP());
        logInfo(QStringLiteral("Merged server %1 into %2 (%3)")
                    .arg(twin->addressWithPort(), entry->name(), entry->addressWithPort()));
        removeServer(twin);
    } else {
        logServerVerbose([&]() -> QString { return QStringLiteral("attachAddress: %1 is also reachable at %2")
                             .arg(entry->addressWithPort(), ipstr(addr)); });
    }
    notifyServerUpdated(entry);
    return entry;
}

void ServerList::moveServerDown(const Server* server)
{
    // Relocate the entry to the tail; the list size is unchanged so the round-robin
    // positions stay valid indices. MFC: CServerList::MoveServerDown().
    for (size_t i = 0; i + 1 < m_servers.size(); ++i) {
        if (m_servers[i].get() == server) {
            auto held = std::move(m_servers[i]);
            m_servers.erase(m_servers.begin() + static_cast<ptrdiff_t>(i));
            m_servers.push_back(std::move(held));
            return;
        }
    }
}

void ServerList::applyUserOrder(const std::vector<std::pair<Address, uint16>>& order)
{
    std::vector<std::unique_ptr<Server>> reordered;
    reordered.reserve(m_servers.size());
    std::vector<bool> placed(m_servers.size(), false);

    // Place the servers named in `order`, in the order given. Matching on Address rather
    // than its uint32 projection keeps IPv6 servers addressable — theirs is always 0.
    for (const auto& [addr, port] : order) {
        for (size_t i = 0; i < m_servers.size(); ++i) {
            if (!placed[i] && m_servers[i]
                && m_servers[i]->hasAddress(addr)
                && m_servers[i]->port() == port) {
                reordered.push_back(std::move(m_servers[i]));
                placed[i] = true;
                break;
            }
        }
    }
    // Append anything not mentioned, preserving its existing relative order.
    for (size_t i = 0; i < m_servers.size(); ++i) {
        if (!placed[i])
            reordered.push_back(std::move(m_servers[i]));
    }

    m_servers = std::move(reordered);

    // The vector was rebuilt; reset the round-robin cursors to a valid state.
    m_serverPos = 0;
    m_searchServerPos = 0;
    m_statServerPos = 0;
}

// ---------------------------------------------------------------------------
// Lookups
// ---------------------------------------------------------------------------

Server* ServerList::findByIPTcp(uint32 ip, uint16 port) const
{
    return findByIPTcp(Address::fromNetworkOrder(ip), port);
}

Server* ServerList::findByIPTcp(const Address& addr, uint16 port) const
{
    for (const auto& srv : m_servers) {
        if (srv->hasAddress(addr) && srv->port() == port)
            return srv.get();
    }
    return nullptr;
}

bool ServerList::isServerAddress(const Address& addr) const
{
    return std::ranges::any_of(m_servers, [&](const auto& srv) { return srv->hasAddress(addr); });
}

Server* ServerList::findById(uint32 serverId) const
{
    if (serverId == 0)
        return nullptr;
    for (const auto& srv : m_servers) {
        if (srv->serverId() == serverId)
            return srv.get();
    }
    return nullptr;
}

Server* ServerList::findByIPUdp(uint32 ip, uint16 udpPort, bool obfuscationPorts) const
{
    return findByIPUdp(Address::fromNetworkOrder(ip), udpPort, obfuscationPorts);
}

Server* ServerList::findByIPUdp(const Address& addr, uint16 udpPort, bool obfuscationPorts) const
{
    if (addr.isNull())
        return nullptr;
    for (const auto& srv : m_servers) {
        if (srv->hasAddress(addr)
            && (udpPort == srv->port() + 4
                || (obfuscationPorts
                    && (udpPort == srv->obfuscationPortUDP()
                        || udpPort == srv->port() + 12))))
        {
            return srv.get();
        }
    }
    return nullptr;
}

Server* ServerList::findByAddress(const QString& address, uint16 port) const
{
    for (const auto& srv : m_servers) {
        if ((port == srv->port() || port == 0)
            && srv->address().compare(address, Qt::CaseInsensitive) == 0)
        {
            return srv.get();
        }
    }
    return nullptr;
}

Server* ServerList::getServerByIP(uint32 ip) const
{
    for (const auto& srv : m_servers) {
        if (srv->ipAddress().toNetworkUint32() == ip)
            return srv.get();
    }
    return nullptr;
}

Server* ServerList::getSuccServer(const Server* last) const
{
    if (m_servers.empty())
        return nullptr;
    if (last == nullptr)
        return m_servers.front().get();
    for (size_t i = 0; i < m_servers.size(); ++i) {
        if (m_servers[i].get() == last)
            return (i + 1 < m_servers.size()) ? m_servers[i + 1].get() : nullptr;
    }
    return nullptr;   // `last` is no longer in the list — stop the pass
}

// ---------------------------------------------------------------------------
// serverAt
// ---------------------------------------------------------------------------

Server* ServerList::serverAt(size_t index) const
{
    return (index < m_servers.size()) ? m_servers[index].get() : nullptr;
}

// ---------------------------------------------------------------------------
// Iterators — the connect cursor stops at the end, the other two go round
// ---------------------------------------------------------------------------

Server* ServerList::nextServer(bool tryObfuscated)
{
    // No wrap: nullptr at the end is what tells ServerConnect a pass is over, so it
    // can fall back to the plain ports and then pause before the next pass
    // (MFC srchybrid/ServerList.cpp:470-485). setServerPosition() starts a new one.
    while (m_serverPos < m_servers.size()) {
        Server* srv = m_servers[m_serverPos].get();
        ++m_serverPos;

        if (srv->isDisabled())
            continue;   // failed too often; only a manual connect dials it

        if (!tryObfuscated || srv->supportsObfuscationTCP() || !srv->triedCrypt())
            return srv;
    }
    return nullptr;
}

Server* ServerList::nextSearchServer()
{
    const size_t count = m_servers.size();
    if (count == 0)
        return nullptr;

    if (m_searchServerPos >= count)
        m_searchServerPos = 0;

    Server* srv = m_servers[m_searchServerPos].get();
    m_searchServerPos = (m_searchServerPos + 1) % count;
    return srv;
}

Server* ServerList::nextStatServer()
{
    const size_t count = m_servers.size();
    if (count == 0)
        return nullptr;

    if (m_statServerPos >= count)
        m_statServerPos = 0;

    Server* srv = m_servers[m_statServerPos].get();
    m_statServerPos = (m_statServerPos + 1) % count;
    return srv;
}

void ServerList::setServerPosition(size_t pos)
{
    m_serverPos = (pos < m_servers.size()) ? pos : 0;
}

// ---------------------------------------------------------------------------
// Stats
// ---------------------------------------------------------------------------

ServerListStats ServerList::stats() const
{
    ServerListStats s;
    s.total = static_cast<uint32>(m_servers.size());
    uint64 usersKnownMax = 0;
    uint64 maxKnown = 0;
    for (const auto& srv : m_servers) {
        if (srv->failedCount() != 0) {
            ++s.failed;
        } else {
            s.users += srv->users();
            s.files += srv->files();
            s.lowIDUsers += srv->lowIDUsers();
        }
        s.totalUsers += srv->users();
        s.totalFiles += srv->files();
        if (srv->maxUsers() != 0) {
            usersKnownMax += srv->users();
            maxKnown += srv->maxUsers();
        }
    }
    s.occupation = maxKnown ? static_cast<float>(static_cast<double>(usersKnownMax) * 100.0 / static_cast<double>(maxKnown)) : 0.0f;
    s.deleted = m_deletedServerCount;
    return s;
}

// ---------------------------------------------------------------------------
// Sorting
// ---------------------------------------------------------------------------

namespace {

// High < Normal < Low  (High=1, Normal=0, Low=2 → sort order: High, Normal, Low)
int preferenceRank(ServerPriority p)
{
    switch (p) {
    case ServerPriority::High:   return 0;
    case ServerPriority::Normal: return 1;
    case ServerPriority::Low:    return 2;
    }
    return 1;
}

} // namespace

void ServerList::sortByPreference()
{
    std::stable_sort(m_servers.begin(), m_servers.end(),
        [](const std::unique_ptr<Server>& a, const std::unique_ptr<Server>& b) {
            return preferenceRank(a->preference()) < preferenceRank(b->preference());
        });
}

std::vector<Server*> ServerList::autoConnectOrder(bool usePriorities, bool staticOnly) const
{
    std::vector<Server*> order;
    order.reserve(m_servers.size());
    for (const auto& srv : m_servers) {
        if (srv->isDisabled() || (staticOnly && !srv->isStaticMember()))
            continue;
        order.push_back(srv.get());
    }
    if (usePriorities) {
        std::stable_sort(order.begin(), order.end(), [](const Server* a, const Server* b) {
            return preferenceRank(a->preference()) < preferenceRank(b->preference());
        });
    }
    return order;
}

// ---------------------------------------------------------------------------
// UDP server status — OP_GLOBSERVSTATREQ / OP_GLOBSERVSTATRES
// ---------------------------------------------------------------------------

bool ServerList::statPingCounts(bool ed2kConnected, time_t lastKadContact, time_t now)
{
    constexpr time_t kFreshSecs = 120;
    return ed2kConnected || (lastKadContact > 0 && now - lastKadContact <= kFreshSecs);
}

void ServerList::serverStats()
{
    if (m_servers.empty() || !theApp.serverConnect)
        return;

    // MFC: CServerList::ServerStats() gates on theApp.IsConnected() — "ED2K
    // connected OR Kad connected". Its comment notes stats should keep running
    // in Kad-only mode so the two networks refresh each other. sendUDPPacket()
    // applies the same predicate, so there is nothing to pre-check here beyond
    // having a socket to send on.
    if (!theApp.isConnected())
        return;

    const auto now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());

    // Find the next server that is actually due for a ping. Walk at most one
    // full lap so an all-recently-pinged list terminates.
    Server* target = nextStatServer();
    if (target == nullptr)
        return;
    const Server* const first = target;
    while (target->lastPingedTime() > 0
           && now < target->lastPingedTime() + UDPSERVSTATREASKTIME) {
        target = nextStatServer();
        if (target == first)
            return;  // every server pinged recently
    }

    // #27: a server that failed too many stat pings is disabled, not removed — a
    // removed one came straight back with the next server list. It is still pinged,
    // so an answer revives it. (MFC removes: CServerList::ServerStats(),
    // ServerList.cpp:267-270.)
    const uint32 maxRetries = thePrefs.deadServerRetries();

    target->setRealLastPingedTime(now);

    // Obfuscated crypt-ping first: when the crypt layer is enabled and we know our
    // public IP, probe the server on port+12 with a raw random challenge sent in the
    // clear. The server encrypts its OP_GLOBSERVSTATRES reply with that challenge,
    // which UDPSocket::onReadyRead decrypts because cryptPingReplyPending is set;
    // processStatusResponse then clears the pending state. If no reply arrives, the
    // server comes due again in ~20s and falls through to the plain probe below.
    // No failed-count bump here — the obfuscated attempt is free.
    // MFC: CServerList::ServerStats() — ServerList.cpp:273-294.
    //
    // Dropping MFC's address precondition is ours. It gates on GetPublicIP() alone, which is
    // IPv4-only, so a v6-only session never sent the obfuscated probe and fell through to the
    // plain one — and the plain branch *does* bump the failed count, so those servers hit
    // deadServerRetries and were reaped. As the code right here already says, the challenge is
    // random and the reply is decrypted with that challenge rather than a key derived from our
    // address, so the probe itself never needed an address of ours.
    //
    // MFC's gate exists for a different reason: the key the probe earns is stamped with our
    // public IP (Server::setServerKeyUDP()) and serverKeyUDP() hides a key whose stamp no
    // longer matches, so learning one at publicIP() == 0 was wasted work. It is not wasted any
    // more — the same datagram carries the server's view of our address, adopting it fires
    // checkForExpiredUDPKeys(), the 0-stamped key is dropped and the server is re-asked for a
    // correctly stamped one. That costs one extra round trip and is self-healing.
    //
    // It also buys the reflection itself: the original eserver answers a *plain* 0x96 with the
    // short form and only sends the trailing observed-IP field on the obfuscated channel. With
    // the old gate we could never reach that channel in the one state the reflection is for.
    if (!target->cryptPingReplyPending() && thePrefs.cryptLayerSupported()) {
        sendCryptPing(*target);
        // Re-ask in ~20s if the server never answers the obfuscated probe.
        target->setLastPingedTime(now - static_cast<uint32>(UDPSERVSTATREASKTIME) + 20);
        return;
    }

    // Plain (non-obfuscated) status request — the fallback taken when the crypt
    // layer is off or an obfuscated probe went unanswered.
    // The challenge convention 0x55AA<random16> matches original eMule
    // — some servers key extended reply formats off the 0x55AA marker, so keep it
    // exactly. MFC: CServerList::ServerStats() — ServerList.cpp:295-316.
    target->setCryptPingReplyPending(false);

    auto packet = std::make_unique<Packet>(OP_GLOBSERVSTATREQ, 4);
    packet->prot = OP_EDONKEYPROT;

    const uint32 challenge = 0x55AA0000u | secureRandomUInt16();
    pokeUInt32(packet->pBuffer, challenge);

    target->setChallenge(challenge);
    target->setLastPinged(static_cast<uint32>(QDateTime::currentMSecsSinceEpoch()));
    // Spread re-asks out by up to an hour so the whole list does not come due
    // at once (matches eMule's `tNow - (rand() % HR2S(1))`).
    target->setLastPingedTime(
        now - static_cast<uint32>(QRandomGenerator::global()->bounded(HR2S(1))));
    // An unanswered ping only says something about the server while our own line is
    // known to be up; Kad reports connected for many minutes after its last packet.
    auto* kad = kad::Kademlia::instance();
    const time_t lastKad = (kad && kad->getPrefs()) ? kad->getPrefs()->lastContact() : 0;
    if (statPingCounts(theApp.serverConnect->isConnected(), lastKad, now)) {
        if (target->noteFailure(maxRetries)) {
            logInfo(QStringLiteral("Disabling dead server %1 (%2 failed stat pings)")
                        .arg(argStr(target->name()), argStr(target->failedCount())));
        }
        emit serverUpdated(target);
    }

    logDebug([&]() -> QString { return QStringLiteral("ServerList: OP_GLOBSERVSTATREQ -> %1 (%2) challenge=0x%3")
                 .arg(argStr(target->name()), argStr(target->addressWithPort()),
                      argFmt(challenge, 8, 16, QLatin1Char('0'))); });

    theApp.serverConnect->sendUDPPacket(std::move(packet), *target,
                                        static_cast<uint16>(target->port() + 4));
}

void ServerList::process(const QString& metPath)
{
    // Save 30 s after the first unsaved change; otherwise at most every 17 minutes
    // (MFC uses MIN2MS(17)). The first tick just seeds the timer so we don't save
    // immediately on startup.
    static constexpr uint32 kDirtySaveDelay = 30;
    const uint32 now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    if (m_lastServerMetSave == 0) {
        m_lastServerMetSave = now;
        return;
    }
    // Out of the socket callbacks that disable a server, so no caller holds it (#161).
    removeDeadServers();
    const bool dirtyDue = m_dirty && now - m_dirtySince >= kDirtySaveDelay;
    if (dirtyDue || now - m_lastServerMetSave >= static_cast<uint32>(MIN2S(17))) {
        m_lastServerMetSave = now;
        (void)saveServerMetLater(metPath);
    }
}

void ServerList::processStatusResponse(const uint8* data, uint32 size, const Endpoint& from)
{
    // Layout (original eMule CUDPSocket::ProcessPacket, OP_GLOBSERVSTATRES):
    //   +0  uint32 challenge
    //   +4  uint32 users
    //   +8  uint32 files
    //  +12  uint32 maxUsers        (size >= 16)
    //  +16  uint32 softFiles       (size >= 24)
    //  +20  uint32 hardFiles       (size >= 24)
    //  +24  uint32 udpFlags        (size >= 28)
    //  +28  uint32 lowIDUsers      (size >= 32)
    //  +32  uint16 udpObfuscationPort  (size >= 40)
    //  +34  uint16 tcpObfuscationPort  (size >= 40)
    //  +36  uint32 serverUDPKey        (size >= 40)
    //  +40  uint32 observedClientIPv4  (size == 44 exactly — see below)
    // Anything else past 40 bytes is a vendor extension and is ignored (ed2kNET
    // appends a tagged X25519 public key here) — tolerate, do not reject.
    if (data == nullptr || size < 12)
        return;

    // The reply arrives on the server's UDP port (tcpPort + 4) or its
    // obfuscation port; findByIPUdp handles both.
    // Unlisted: a source's server we pinged for a foreign NAT callback.
    Server* server = findStatServer(from.address(), from.port());
    Server* const unlisted = server && !findByIPUdp(from.address(), from.port(), true) ? server : nullptr;
    if (server == nullptr) {
        logDebug([&]() -> QString { return QStringLiteral("ServerList: OP_GLOBSERVSTATRES from unknown server %1")
                     .arg(from.toString()); });
        return;
    }

    // No ping pending → challenge() is 0; a 0 reply must not match it (spoofed
    // reply would overwrite UDP key/ports and vote on our IP). MFC accepts it.
    const uint32 challenge = peekUInt32(data);
    if (server->challenge() == 0 || challenge != server->challenge()) {
        logDebug([&]() -> QString { return QStringLiteral("ServerList: OP_GLOBSERVSTATRES challenge mismatch from %1 "
                                "(got 0x%2, expected 0x%3)")
                     .arg(argStr(server->name()),
                          argFmt(challenge, 8, 16, QLatin1Char('0')),
                          argFmt(server->challenge(), 8, 16, QLatin1Char('0'))); });
        return;
    }

    server->setChallenge(0);
    server->setCryptPingReplyPending(false);
    // The obfuscated ping left the server due again in 20 s, for the plain fallback.
    // It answered, so put it on the normal schedule (MFC UDPSocket.cpp:331).
    server->setLastPingedTime(static_cast<uint32>(QDateTime::currentSecsSinceEpoch())
                              - static_cast<uint32>(QRandomGenerator::global()->bounded(HR2S(1))));
    server->resetFailedCount();

    const auto nowMs = static_cast<uint32>(QDateTime::currentMSecsSinceEpoch());
    server->setPing(nowMs - server->lastPinged());

    server->setUsers(peekUInt32(data + 4));
    server->setFiles(peekUInt32(data + 8));

    if (size >= 16)
        server->setMaxUsers(peekUInt32(data + 12));
    if (size >= 24) {
        server->setSoftFiles(peekUInt32(data + 16));
        server->setHardFiles(peekUInt32(data + 20));
    }

    uint32 udpFlags = 0;
    if (size >= 28) {
        udpFlags = peekUInt32(data + 24);
        server->setUDPFlags(udpFlags);
    }
    if (size >= 32)
        server->setLowIDUsers(peekUInt32(data + 28));

    uint16 udpObfPort = 0;
    uint16 tcpObfPort = 0;
    if (size >= 40) {
        udpObfPort = peekUInt16(data + 32);
        tcpObfPort = peekUInt16(data + 34);

        // Consume the reflected address BEFORE stamping the UDP key. Adopting it can move
        // theApp.publicIP(), and setServerKeyUDP() stamps whatever publicIP() is at that
        // instant (Server.cpp:154); stamping first would bind this key to the pre-adoption
        // address and Server::serverKeyUDP() would then hide it until the next stat ping —
        // up to UDPSERVSTATREASKTIME (4.5 h) away.
        //
        // Exactly 44, never ">= 44": ed2kNET extends this same packet past +40 with a tag
        // block whose leading bytes would decode as a plausible address, so a longer tail
        // must keep taking the vendor-extension path. A compact 4-byte tag block could in
        // theory land on exactly 44 and pass the ladder below; two independent servers would
        // have to emit the identical tail for that to be adopted, which is what the
        // distinct-server threshold is for.
        if (size == 44 && !unlisted) {   // an unlisted server gets no vote on our IP
            noteObservedIPv4(*server, from, peekUInt32(data + 40));
        } else if (size > 40) {
            logDebug([&]() -> QString { return QStringLiteral("ServerList: OP_GLOBSERVSTATRES from %1 has %2 extra bytes "
                                    "(vendor extension, ignored)")
                         .arg(argStr(server->name()),
                              argStr(size - 40)); });
        }

        // setServerKeyUDP() stamps our current public IP itself, as MFC does.
        server->setServerKeyUDP(peekUInt32(data + 36));
    }

    // Apply default obfuscation ports when a short packet carried no port data
    // but the flags claim obfuscation support.
    if (tcpObfPort == 0 && (udpFlags & SrvUdpFlag::TcpObfuscation) != 0)
        tcpObfPort = server->port();
    if (udpObfPort == 0 && (udpFlags & SrvUdpFlag::UdpObfuscation) != 0)
        udpObfPort = static_cast<uint16>(server->port() + 12);

    server->setObfuscationPortTCP(tcpObfPort);
    server->setObfuscationPortUDP(udpObfPort);

    if (unlisted) {
        m_unlisted.answered(*unlisted);
        logDebug([&]() -> QString { return QStringLiteral("ServerList: unlisted server %1 answered, udpFlags=0x%2")
                     .arg(unlisted->addressWithPort()).arg(udpFlags, 8, 16, QLatin1Char('0')); });
        return;
    }

    logDebug([&]() -> QString { return QStringLiteral("ServerList: OP_GLOBSERVSTATRES from %1 — users=%2 files=%3 "
                            "ping=%4ms udpFlags=0x%5 udpKey=0x%6")
                 .arg(argStr(server->name()),
                      argStr(server->users()),
                      argStr(server->files()),
                      argStr(server->ping()),
                      argFmt(udpFlags, 8, 16, QLatin1Char('0')),
                      argFmt(server->serverKeyUDPRaw(), 8, 16, QLatin1Char('0'))); });

    emit serverUpdated(server);

    // Follow up with an OP_SERVER_DESC_REQ to refresh name/description/version.
    // MFC: CUDPSocket::ProcessPacket() OP_GLOBSERVSTATRES — UDPSocket.cpp:419.
    // setLastDescPingedCount(false) increments the counter; it is only asked on
    // the first two stat replies of each cycle, then skips a round (reset).
    server->setLastDescPingedCount(false);
    if (server->lastDescPingedCount() < 2 && theApp.serverConnect) {
        sendDescRequest(*server);
    } else {
        server->setLastDescPingedCount(true);  // reset — skip this round
    }
}

void ServerList::processDescResponse(const uint8* data, uint32 size, const Endpoint& from)
{
    // MFC: CUDPSocket::ProcessPacket() OP_SERVER_DESC_RES — UDPSocket.cpp:438.
    // Two wire formats share this opcode:
    //   new (eserver 16.45+): <challenge 4><taglist>
    //   old:                  <name_len 2><name><desc_len 2><desc>
    // They are told apart by the first two bytes: the new format's challenge is
    // built so they equal INV_SERV_DESC_LEN (0xF0FF), an invalid <name_len>.
    if (data == nullptr || size == 0)
        return;

    Server* server = findByIPUdp(from.address(), from.port(), true);
    if (server == nullptr)
        return;

    try {
        SafeMemFile srvinfo(const_cast<uint8*>(data), size);

        if (size >= 8 && peekUInt16(data) == INV_SERV_DESC_LEN) {
            // New tagged format. Only honor it if it answers our outstanding
            // challenge — an unsolicited one (two servers behind one IP) is
            // ignored, as in the reference.
            if (server->descReqChallenge() == 0 || peekUInt32(data) != server->descReqChallenge())
                return;

            server->setDescReqChallenge(0);
            srvinfo.seek(sizeof(uint32), 0);  // skip the challenge

            Address natIPv6;        // the foreign callback offer (ed2k-server#70)
            uint32 natIPv6Bits = 0;
            for (uint32 tags = readTagCount(srvinfo, kMaxWireTags); tags > 0; --tags) {
                Tag tag(srvinfo, true);
                if (tag.nameId() == CT_MOD_IP_V6 && tag.isHash())
                    natIPv6 = Address::fromIPv6Bytes(tag.hashValue());
                else if (tag.nameId() == ST_NATT_IPV6 && tag.isInt())
                    natIPv6Bits = tag.intValue();
                else if (tag.nameId() == ST_SERVERNAME && tag.isStr())
                    server->setName(tag.strValue());
                else if (tag.nameId() == ST_DESCRIPTION && tag.isStr())
                    server->setDescription(tag.strValue());
                else if (tag.nameId() == ST_DYNIP && tag.isStr()) {
                    // Only accept a genuine domain name, never a numeric IP.
                    const QString dn = tag.strValue();
                    if (!dn.isEmpty() && QHostAddress(dn).isNull())
                        server->setDynIP(dn);
                    // (Duplicate collapsing on a changed dynIP is finding #18.)
                } else if (tag.nameId() == ST_ED3K && tag.isStr()) {
                    // the server's ed3k index node (ed3k ed2k-signals.md §3). Only noted: every
                    // listed server answers this, ServerConnect names the connected one's (#326)
                    server->setEd3kLink(tag.strValue());
                } else if (tag.nameId() == ST_VERSION) {
                    if (tag.isStr())
                        server->setVersion(tag.strValue());
                    else if (tag.isInt())
                        server->setVersion(QStringLiteral("%1.%2")
                            .arg(tag.intValue() >> 16)
                            .arg(tag.intValue() & 0xFFFF, 2, 10, QChar(u'0')));
                }
            }
            server->foreignIPv6().described(natIPv6, natIPv6Bits);
        } else {
            // Legacy format: two length-prefixed strings. Only as the answer to our
            // pending request (MFC takes any) — no challenge to tie it to otherwise.
            if (server->descReqChallenge() == 0)
                return;
            server->setDescReqChallenge(0);
            const QString name = srvinfo.readString(true);
            const QString desc = srvinfo.readString(true);
            server->setName(name);
            server->setDescription(desc);
        }
    } catch (const FileException&) {
        // Truncated description — keep whatever was parsed so far, drop the rest.
        return;
    }

    emit serverUpdated(server);
}

Server* ServerList::pingUnlisted(const Address& addr, uint16 tcpPort, uint64 nowMs)
{
    if (!theApp.serverConnect || !thePrefs.cryptLayerSupported() || findByIPTcp(addr, tcpPort))
        return nullptr;
    Server* target = m_unlisted.beginPing(addr, tcpPort, nowMs);
    if (!target)
        return nullptr;
    // The obfuscated ping: its reply confirms a server and carries the flags and our key.
    sendCryptPing(*target);
    return target;
}

Server* ServerList::findStatServer(const Address& addr, uint16 udpPort) const
{
    if (Server* s = findByIPUdp(addr, udpPort, true))
        return s;
    return m_unlisted.findByIPUdp(addr, udpPort);
}

const ForeignIPv6* ServerList::foreignIPv6(Server& server, const Address& ourIPv6, bool prepare,
                                           uint64 nowMs)
{
    ForeignIPv6& f = server.foreignIPv6();
    const ForeignIPv6::Step step = f.step(ourIPv6, nowMs);
    // the server chose that address: same filters as for a listed one, on every use
    if (!f.address().isNull()
        && (!isGoodServerIP(f.address())
            || (theApp.ipFilter && theApp.ipFilter->isFiltered(f.address(), thePrefs.ipFilterLevel()))))
        return nullptr;
    if (step == ForeignIPv6::Step::Ready)
        return &f;
    if (!prepare || !theApp.serverConnect || !thePrefs.cryptLayerSupported())
        return nullptr;
    if (step == ForeignIPv6::Step::AskDescription) {
        f.descriptionAsked(nowMs);
        sendDescRequest(server);
    } else if (step == ForeignIPv6::Step::AskKey) {
        uint32 challenge = 0;
        const std::vector<uint8> raw = cryptPingBytes(challenge);
        f.pingSent(challenge, ourIPv6, nowMs);
        const Endpoint to(f.address(), static_cast<uint16>(server.port() + 12));
        logDebug([&]() -> QString { return QStringLiteral("ServerList: ping for an IPv6 callback key -> %1 (%2)")
                     .arg(argStr(server.name()), argStr(to.toString())); });
        theApp.serverConnect->sendRawUDPPacket(to, raw.data(), static_cast<uint32>(raw.size()));
    }
    return nullptr;
}

bool ServerList::handleForeignIPv6Reply(const Endpoint& from, const uint8* data, qsizetype len)
{
    // plain = not the answer: the server keys it with our challenge
    if (!from.address().isIPv6() || len < 2 || data[0] == OP_EDONKEYPROT)
        return false;
    for (const auto& srv : m_servers) {
        ForeignIPv6& f = srv->foreignIPv6();
        const uint32 challenge = f.challenge();
        if (challenge == 0 || f.address() != from.address())
            continue;
        QByteArray copy(reinterpret_cast<const char*>(data), len);   // decrypts in place
        const DecryptResult dr = EncryptedDatagramSocket::decryptReceivedServer(
            reinterpret_cast<uint8*>(copy.data()), static_cast<int>(copy.size()), challenge);
        // <0xE3><0x97> + the 40 bytes up to the key, see processStatusResponse()
        if (!dr.data || dr.length < 2 + 40 || dr.data[0] != OP_EDONKEYPROT
            || dr.data[1] != OP_GLOBSERVSTATRES || peekUInt32(dr.data + 2) != challenge)
            continue;
        const uint8* body = dr.data + 2;
        const bool ok = f.answered(peekUInt32(body + 36), peekUInt16(body + 32), getTickCount());
        logDebug([&]() -> QString { return QStringLiteral("ServerList: IPv6 callback key from %1 (%2)%3")
                     .arg(argStr(srv->name()), argStr(from.toString()),
                          argStr(ok ? QString() : QStringLiteral(": none in it"))); });
        return true;
    }
    return false;
}

void ServerList::requestStatPing(const Server& server)
{
    Server* srv = findByIPTcp(server.ipAddress(), server.port());
    if (!srv || srv->cryptPingReplyPending())
        return;
    srv->setLastPingedTime(0);
    // serverStats() starts its walk at m_statServerPos, so the next tick pings it
    for (size_t i = 0; i < m_servers.size(); ++i) {
        if (m_servers[i].get() == srv) {
            m_statServerPos = i;
            break;
        }
    }
}

// ---------------------------------------------------------------------------
// Crypto key management
// ---------------------------------------------------------------------------

void ServerList::checkForExpiredUDPKeys(uint32 currentClientIP)
{
    // MFC: CServerList::CheckForExpiredUDPKeys() — ServerList.cpp:1086.
    // Our public IP changed, so every UDP key issued for the old one is now
    // dead. Clearing lastPingedTime re-queues those servers for a stat ping,
    // which is how a fresh key is obtained.
    const auto now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());

    uint32 keysTotal = 0;
    uint32 keysExpired = 0;
    uint32 pingsDelayed = 0;

    for (const auto& srv : m_servers) {
        if (!srv->supportsObfuscationUDP())
            continue;

        // Deliberately the raw key: serverKeyUDP() already hides anything
        // issued for a different IP, which is exactly what we are hunting for.
        if (srv->serverKeyUDPRaw() == 0)
            continue;

        ++keysTotal;

        if (srv->serverKeyUDPIP() == currentClientIP)
            continue;  // still valid

        ++keysExpired;

        // Don't let an IP change fire the whole list at once — a server pinged
        // within the last UDPSERVSTATMINREASKTIME is backdated so it comes due
        // exactly when that minimum elapses, rather than immediately.
        const uint32 sinceLastPing = now - srv->realLastPingedTime();
        if (sinceLastPing < UDPSERVSTATMINREASKTIME) {
            ++pingsDelayed;
            srv->setLastPingedTime((now - static_cast<uint32>(UDPSERVSTATREASKTIME))
                                   + (UDPSERVSTATMINREASKTIME - sinceLastPing));
        } else {
            srv->setLastPingedTime(0);  // due now
        }
    }

    logDebug([&]() -> QString { return QStringLiteral("ServerList: public IP changed — %1 UDP keys total, %2 expired, "
                            "%3 immediate pings forced, %4 delayed")
                 .arg(keysTotal)
                 .arg(keysExpired)
                 .arg(keysExpired - pingsDelayed)
                 .arg(pingsDelayed); });
}

// ---------------------------------------------------------------------------
// IP validation
// ---------------------------------------------------------------------------

bool ServerList::isGoodServerIP(const Server& server)
{
    // #29: only reject RFC1918/LAN addresses when the filterLANIPs pref is set, so a
    // private-network server can be added for LAN test setups. MFC: IsGoodIP() —
    // OtherFunctions.cpp:2068 (isRoutable(allowLan) mirrors that: allowLan == !filter).
    return server.port() != 0 && (server.hasDynIP() || isGoodServerIP(server.ipAddress()));
}

bool ServerList::isGoodServerIP(const Address& ip)
{
    return ip.isRoutable(!thePrefs.filterLANIPs());
}

bool ServerList::isFilteredServerIP(const Address& ip, QStringView context, const QString& serverName)
{
    // The Address overload is load-bearing: toNetworkUint32() is 0 for every IPv6
    // server, so the uint32 form would test the wrong value for all of them.
    if (!thePrefs.filterServerByIP() || !theApp.ipFilter || ip.isNull()
        || !theApp.ipFilter->isFiltered(ip, thePrefs.ipFilterLevel()))
        return false;

    if (thePrefs.logFilteredIPs())
        logDebug([&]() -> QString { return QStringLiteral("IPFilter(%1): Filtered server \"%2\" (IP=%3) - IP filter (%4)")
                    .arg(context, serverName, ipstr(ip), theApp.ipFilter->lastHitDescription()); });
    return true;
}

bool ServerList::isRejectedResolvedIP(const Address& ip, QStringView context, const QString& serverName)
{
    // MFC: CUDPSocket DNS reply — UDPSocket.cpp:599-613. A connected server on a
    // "bad" IP can't be that bad (LAN debugging), so it's exempt.
    if (!isGoodServerIP(ip)) {
        const Server* connected = theApp.serverConnect ? theApp.serverConnect->currentServer() : nullptr;
        if (connected == nullptr || !connected->hasAddress(ip)) {
            if (thePrefs.logFilteredIPs())
                logDebug([&]() -> QString { return QStringLiteral("IPFilter(%1): Filtered server \"%2\" (IP=%3) - Invalid IP or LAN address.")
                            .arg(context, serverName, ipstr(ip)); });
            return true;
        }
    }
    return isFilteredServerIP(ip, context, serverName);
}

// ---------------------------------------------------------------------------
// Private helpers
// ---------------------------------------------------------------------------

bool ServerList::isDuplicate(const Server& server) const
{
    // Check by address + port
    if (findByAddress(server.address(), server.port()))
        return true;

    // For non-dynIP servers, also check by IP + port. Address-typed: projecting through
    // toNetworkUint32() gave 0 for an IPv6 server, which then matched the first entry
    // with a null address (an unresolved dynIP server) — so a v6 server was dropped as
    // that server's "duplicate", resetting its failed count too.
    if (!server.hasDynIP() && !server.ipAddress().isNull()
        && findByIPTcp(server.ipAddress(), server.port()))
        return true;

    // A dual-stack entry is a duplicate by either of its addresses.
    if (!server.hasDynIP() && server.hasBothFamilies()
        && findByIPTcp(server.ipv6Address(), server.port()))
        return true;

    return false;
}

void ServerList::adjustPositionsAfterRemoval(size_t removedIndex)
{
    // Called before the erase; removing the last server leaves 0 — x86 traps on % 0
    const size_t remaining = m_servers.empty() ? 0 : m_servers.size() - 1;
    auto adjust = [&](size_t& pos) {
        if (pos > removedIndex && pos > 0)
            --pos;
        else if (pos == removedIndex)
            pos = remaining == 0 ? 0 : pos % remaining;
    };
    // The connect cursor does not wrap: sent back to 0 it would restart the pass.
    if (m_serverPos > removedIndex)
        --m_serverPos;
    adjust(m_searchServerPos);
    adjust(m_statServerPos);
}

void ServerList::noteObservedIPv4(const Server& server, const Endpoint& from, uint32 raw)
{
    // Reached only after the challenge echoed in this reply matched one we generated, so an
    // off-path forger has to guess a 32-bit value. That binding is what makes a single
    // datagram worth counting as a vote at all; the rest is plausibility.
    const QString who = server.name().isEmpty() ? from.toString() : server.name();
    const auto reject = [&who](const QString& why) {
        logDebug([&]() -> QString { return QStringLiteral("ServerList: OP_GLOBSERVSTATRES from %1 — %2").arg(who, why); });
    };

    // A v4 reflection cannot describe a path it did not arrive on. Servers omit the field
    // entirely for an IPv6 requester; one that sends it anyway is describing someone else.
    if (!from.address().isIPv4()) {
        reject(QStringLiteral("reflected IPv4 ignored — the reply arrived over IPv6"));
        return;
    }
    if (raw == 0)
        return;   // documented "no routable IPv4 for you" encoding; not worth a line

    // Same rule and the same reason as OP_IDCHANGE's observed IP (ServerSocket.cpp:196-198):
    // the whole point of the field is to report a routable address.
    if (isLowID(raw)) {
        reject(QStringLiteral("reflected IPv4 %1 is in the LowID range — ignored")
                   .arg(ipstr(raw)));
        return;
    }

    const Address observed = Address::fromNetworkOrder(raw);
    if (!observed.isPublicIP()) {
        reject(QStringLiteral("reflected IPv4 %1 is not publicly routable — ignored")
                   .arg(observed.toString()));
        return;
    }
    // ed2k-server puts its own IP here for everyone; it is ours only behind its NAT
    // (hairpin), and then Kad or the login already says so. Same rule as OP_IDCHANGE.
    if (!ServerConnect::acceptReportedIP(raw, from.address(), &server, theApp.publicIP())) {
        reject(QStringLiteral("reflected IPv4 %1 is the server's own address — ignored")
                   .arg(observed.toString()));
        return;
    }

    // One host, one vote: keyed on the address the datagram actually came from, so two
    // servers sharing a host correctly count once.
    theApp.recordServerObservedIP(observed, from.address(), who);
}

void ServerList::sendCryptPing(Server& target)
{
    uint32 challenge = 0;
    const std::vector<uint8> raw = cryptPingBytes(challenge);

    target.setChallenge(challenge);
    target.setCryptPingReplyPending(true);
    target.setLastPinged(static_cast<uint32>(QDateTime::currentMSecsSinceEpoch()));

    const bool listed = findByIPTcp(target.ipAddress(), target.port()) == &target;
    logDebug([&]() -> QString { return QStringLiteral("ServerList: obfuscated crypt-ping -> %1%2 challenge=0x%3 pad=%4")
                 .arg(argStr(listed ? target.name() + QLatin1Char(' ') : QStringLiteral("unlisted ")),
                      argStr(target.addressWithPort()),
                      argFmt(challenge, 8, 16, QLatin1Char('0')),
                      argStr(raw.size() - 4)); });

    theApp.serverConnect->sendRawUDPPacket(
        target, static_cast<uint16>(target.port() + 12), raw.data(), static_cast<uint32>(raw.size()));
}

std::vector<uint8> ServerList::cryptPingBytes(uint32& challenge)
{
    auto* rng = QRandomGenerator::global();
    std::vector<uint8> raw(4 + (rng->generate() & 0x0Fu));   // 0..15 padding bytes
    challenge = secureRandomUInt32();
    if (challenge == 0)
        challenge = 1;                                       // must be non-zero
    pokeUInt32(raw.data(), challenge);
    for (size_t i = 4; i < raw.size(); ++i)
        raw[i] = static_cast<uint8>(rng->generate() & 0xFFu);
    return raw;
}

void ServerList::sendDescRequest(Server& server)
{
    auto packet = std::make_unique<Packet>(OP_SERVER_DESC_REQ, 4);
    packet->prot = OP_EDONKEYPROT;
    // The challenge's low 16 bits (network order) MUST be an invalid string
    // length (0xF0FF) so the server's new-format reply is distinguishable
    // from the legacy <name><desc> answer that shares this opcode.
    const uint32 challenge = (static_cast<uint32>(secureRandomUInt16()) << 16) | INV_SERV_DESC_LEN;
    server.setDescReqChallenge(challenge);
    pokeUInt32(packet->pBuffer, challenge);
    theApp.serverConnect->sendUDPPacket(std::move(packet), server, static_cast<uint16>(server.port() + 4));
}

void ServerList::markDirty()
{
    if (m_dirty)
        return;
    m_dirty = true;
    m_dirtySince = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
}

} // namespace eMule
