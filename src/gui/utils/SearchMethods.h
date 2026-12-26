#pragma once

/// @file SearchMethods.h
/// @brief The search methods in menu order: Search panel combo, Options › Extended.

#include "search/SearchParams.h"

#include <QCoreApplication>
#include <QList>
#include <QString>

namespace eMule {

struct SearchMethodEntry {
    SearchType type;
    QString text;
    QString icon;
};

/// Every method, those of switched-off networks included
[[nodiscard]] inline QList<SearchMethodEntry> searchMethodEntries()
{
    const auto icon = [](const char* name) { return QStringLiteral(":/icons/") + QLatin1String(name); };
    return {
        {SearchType::Automatic,      QCoreApplication::translate("eMule::SearchPanel", "Automatic"),         icon("KadServer.ico")},
        // servers, Kad, ed3k, the ticked catalogues and the indexers in one list; no MFC original
        {SearchType::AllNetworks,    QCoreApplication::translate("eMule::SearchPanel", "All Networks"),      icon("Global.ico")},
        {SearchType::Kademlia,       QCoreApplication::translate("eMule::SearchPanel", "Kad Network"),       icon("SearchKad.ico")},
        {SearchType::Ed2kServer,     QCoreApplication::translate("eMule::SearchPanel", "Ed2k Server"),       icon("Server.ico")},
        {SearchType::Ed2kGlobal,     QCoreApplication::translate("eMule::SearchPanel", "Ed2k Global"),       icon("Global.ico")},
        // Asked of an eD2K server's catalogue (eNode Meta API): the connected server
        // if it has one, else the best known one. Not in "Automatic" either.
        {SearchType::MetaUsenet,     QCoreApplication::translate("eMule::SearchPanel", "Usenet (Server)"),   icon("Usenet.ico")},
        {SearchType::MetaTorrent,    QCoreApplication::translate("eMule::SearchPanel", "Torrent (Server)"),  icon("Torrent.ico")},
        {SearchType::MetaWeb,        QCoreApplication::translate("eMule::SearchPanel", "Web (Server)"),      icon("Web.ico")},
        // the ed3k node's keyword search (Protocol.md §10.3) and its live channels; no MFC original
        {SearchType::Ed3k,           QCoreApplication::translate("eMule::SearchPanel", "ed3k"),              icon("Ed3k.ico")},
        {SearchType::Ed3kLive,       QCoreApplication::translate("eMule::SearchPanel", "ed3k Channel (live)"), icon("Ed3k.ico")},
        // Not in "Automatic": an indexer search spends a paid quota and hands the
        // query to a third party, so it has to be chosen deliberately. See the note
        // on resolveAutomaticSearchType().
        {SearchType::UsenetIndexer,  QCoreApplication::translate("eMule::SearchPanel", "Usenet (Indexer)"),  icon("UsenetSearch.ico")},
        // torznab accounts: Jackett, Prowlarr
        {SearchType::TorrentIndexer, QCoreApplication::translate("eMule::SearchPanel", "Torrent (Indexer)"), icon("Torrent.ico")},
    };
}

/// The menu name of @p type; empty for a type without one.
[[nodiscard]] inline QString searchMethodText(SearchType type)
{
    for (const SearchMethodEntry& e : searchMethodEntries())
        if (e.type == type)
            return e.text;
    return {};
}

} // namespace eMule
