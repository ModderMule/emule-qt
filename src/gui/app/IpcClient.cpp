#include "pch.h"
/// @file IpcClient.cpp
/// @brief GUI-side IPC client — implementation.

#include "app/IpcClient.h"
#include "app/KnownCores.h"
#include "IpcTls.h"

#include "app/AppConfig.h"
#include "prefs/Preferences.h"
#include "utils/Log.h"
#include "utils/ArgStr.h"

#include <QCborArray>
#include <QCoreApplication>
#include <QDir>
#include <QPointer>
#include <QRandomGenerator>
#include <QSslConfiguration>

#include <memory>
#include <utility>
#include <limits>


namespace eMule {

static QString ipcMsgTypeName(Ipc::IpcMsgType type)
{
    using T = Ipc::IpcMsgType;
    switch (type) {
    case T::Handshake:            return QStringLiteral("Handshake");
    case T::Ping:                 return QStringLiteral("Ping");
    case T::GetDownloads:         return QStringLiteral("GetDownloads");
    case T::GetDownload:          return QStringLiteral("GetDownload");
    case T::PauseDownload:        return QStringLiteral("PauseDownload");
    case T::ResumeDownload:       return QStringLiteral("ResumeDownload");
    case T::CancelDownload:       return QStringLiteral("CancelDownload");
    case T::SetDownloadPriority:  return QStringLiteral("SetDownloadPriority");
    case T::ClearCompleted:       return QStringLiteral("ClearCompleted");
    case T::GetDownloadSources:   return QStringLiteral("GetDownloadSources");
    case T::GetDownloadInsight:   return QStringLiteral("GetDownloadInsight");
    case T::GetUploads:           return QStringLiteral("GetUploads");
    case T::GetDownloadClients:   return QStringLiteral("GetDownloadClients");
    case T::GetKnownClients:      return QStringLiteral("GetKnownClients");
    case T::GetEd3kForwarding:    return QStringLiteral("GetEd3kForwarding");
    case T::GetServers:           return QStringLiteral("GetServers");
    case T::RemoveServer:         return QStringLiteral("RemoveServer");
    case T::RemoveAllServers:     return QStringLiteral("RemoveAllServers");
    case T::SetServerPriority:    return QStringLiteral("SetServerPriority");
    case T::SetServerStatic:      return QStringLiteral("SetServerStatic");
    case T::AddServer:            return QStringLiteral("AddServer");
    case T::SetServerEnabled:     return QStringLiteral("SetServerEnabled");
    case T::GetConnection:        return QStringLiteral("GetConnection");
    case T::ConnectToServer:      return QStringLiteral("ConnectToServer");
    case T::DisconnectFromServer: return QStringLiteral("DisconnectFromServer");
    case T::ReleaseConnectHold: return QStringLiteral("ReleaseConnectHold");
    case T::StartSearch:          return QStringLiteral("StartSearch");
    case T::GetSearchResults:     return QStringLiteral("GetSearchResults");
    case T::StopSearch:           return QStringLiteral("StopSearch");
    case T::SearchMore:           return QStringLiteral("SearchMore");
    case T::FindSimilarFiles:     return QStringLiteral("FindSimilarFiles");
    case T::RemoveSearch:         return QStringLiteral("RemoveSearch");
    case T::ClearAllSearches:     return QStringLiteral("ClearAllSearches");
    case T::DownloadSearchFile:   return QStringLiteral("DownloadSearchFile");
    case T::GetSharedFiles:       return QStringLiteral("GetSharedFiles");
    case T::SetSharedFilePriority: return QStringLiteral("SetSharedFilePriority");
    case T::SetPowerShareMode:    return QStringLiteral("SetPowerShareMode");
    case T::SetSharedFileCategory: return QStringLiteral("SetSharedFileCategory");
    case T::ReloadSharedFiles:    return QStringLiteral("ReloadSharedFiles");
    case T::RetryFailedHashes:    return QStringLiteral("RetryFailedHashes");
    case T::GetHashingFiles:      return QStringLiteral("GetHashingFiles");
    case T::GetEd2kLink:          return QStringLiteral("GetEd2kLink");
    case T::GetFriends:           return QStringLiteral("GetFriends");
    case T::AddFriend:            return QStringLiteral("AddFriend");
    case T::RemoveFriend:         return QStringLiteral("RemoveFriend");
    case T::SendChatMessage:      return QStringLiteral("SendChatMessage");
    case T::SendFriendMessage:    return QStringLiteral("SendFriendMessage");
    case T::SetFriendSlot:        return QStringLiteral("SetFriendSlot");
    case T::RenameFriend:         return QStringLiteral("RenameFriend");
    case T::EndChatSession:       return QStringLiteral("EndChatSession");
    case T::GetStats:             return QStringLiteral("GetStats");
    case T::GetPreferences:       return QStringLiteral("GetPreferences");
    case T::SetPreferences:       return QStringLiteral("SetPreferences");
    case T::ReloadPreferences:    return QStringLiteral("ReloadPreferences");
    case T::Subscribe:            return QStringLiteral("Subscribe");
    case T::GetKadContacts:       return QStringLiteral("GetKadContacts");
    case T::GetKadStatus:         return QStringLiteral("GetKadStatus");
    case T::GetKadStats:          return QStringLiteral("GetKadStats");
    case T::BootstrapKad:         return QStringLiteral("BootstrapKad");
    case T::DisconnectKad:        return QStringLiteral("DisconnectKad");
    case T::SyncLogs:             return QStringLiteral("SyncLogs");
    case T::Shutdown:             return QStringLiteral("Shutdown");
    case T::GetKadSearches:       return QStringLiteral("GetKadSearches");
    case T::GetKadIncoming:       return QStringLiteral("GetKadIncoming");
    case T::GetKadIncomingGraph:  return QStringLiteral("GetKadIncomingGraph");
    case T::GetKadLookupHistory:  return QStringLiteral("GetKadLookupHistory");
    case T::GetNetworkInfo:       return QStringLiteral("GetNetworkInfo");
    case T::GetNetworkInterfaces: return QStringLiteral("GetNetworkInterfaces");
    case T::RecheckFirewall:      return QStringLiteral("RecheckFirewall");
    case T::ReloadIPFilter:       return QStringLiteral("ReloadIPFilter");
    case T::GetSchedules:         return QStringLiteral("GetSchedules");
    case T::SaveSchedules:        return QStringLiteral("SaveSchedules");
    case T::ScanImportFolder:     return QStringLiteral("ScanImportFolder");
    case T::BackupConfig:         return QStringLiteral("BackupConfig");
    case T::InspectConfigBackup:  return QStringLiteral("InspectConfigBackup");
    case T::RestoreConfig:        return QStringLiteral("RestoreConfig");
    case T::GetRestoreResult:     return QStringLiteral("GetRestoreResult");
    case T::GetConvertJobs:       return QStringLiteral("GetConvertJobs");
    case T::RemoveConvertJob:     return QStringLiteral("RemoveConvertJob");
    case T::RetryConvertJob:      return QStringLiteral("RetryConvertJob");
    case T::StopDownload:         return QStringLiteral("StopDownload");
    case T::OpenDownloadFile:     return QStringLiteral("OpenDownloadFile");
    case T::OpenDownloadFolder:   return QStringLiteral("OpenDownloadFolder");
    case T::MarkSearchSpam:       return QStringLiteral("MarkSearchSpam");
    case T::ResetStats:           return QStringLiteral("ResetStats");
    case T::RestoreStats:         return QStringLiteral("RestoreStats");
    case T::ProbeHttpCacheServer: return QStringLiteral("ProbeHttpCacheServer");
    case T::ApplyHttpCacheConfig: return QStringLiteral("ApplyHttpCacheConfig");
    case T::RenameSharedFile:     return QStringLiteral("RenameSharedFile");
    case T::RenameDownload:       return QStringLiteral("RenameDownload");
    case T::RenameFiles:          return QStringLiteral("RenameFiles");
    case T::MoveDownloads:        return QStringLiteral("MoveDownloads");
    case T::ListFolders:          return QStringLiteral("ListFolders");
    case T::CheckFolders:         return QStringLiteral("CheckFolders");
    case T::ScanShareFolders:     return QStringLiteral("ScanShareFolders");
    case T::ListenIpcAddress:     return QStringLiteral("ListenIpcAddress");
    case T::DeleteSharedFile:     return QStringLiteral("DeleteSharedFile");
    case T::UnshareFile:          return QStringLiteral("UnshareFile");
    case T::SetDownloadCategory:  return QStringLiteral("SetDownloadCategory");
    case T::GetCategories:        return QStringLiteral("GetCategories");
    case T::SetCategories:        return QStringLiteral("SetCategories");
    case T::SetCategoryStatus:    return QStringLiteral("SetCategoryStatus");
    case T::GetDownloadDetails:   return QStringLiteral("GetDownloadDetails");
    case T::PreviewDownload:      return QStringLiteral("PreviewDownload");
    case T::RequestClientSharedFiles: return QStringLiteral("RequestClientSharedFiles");
    case T::RequestSearchPreview: return QStringLiteral("RequestSearchPreview");
    case T::GetClientDetails:     return QStringLiteral("GetClientDetails");
    case T::HandshakeOk:          return QStringLiteral("HandshakeOk");
    case T::Result:               return QStringLiteral("Result");
    case T::Error:                return QStringLiteral("Error");
    case T::MessagePart:          return QStringLiteral("MessagePart");
    case T::PushStatsUpdate:      return QStringLiteral("PushStatsUpdate");
    case T::PushDownloadUpdate:   return QStringLiteral("PushDownloadUpdate");
    case T::PushDownloadAdded:    return QStringLiteral("PushDownloadAdded");
    case T::PushDownloadRemoved:  return QStringLiteral("PushDownloadRemoved");
    case T::GetKnownFiles:        return QStringLiteral("GetKnownFiles");
    case T::SwapA4AFToFile:       return QStringLiteral("SwapA4AFToFile");
    case T::UpdateIpFilterNow:    return QStringLiteral("UpdateIpFilterNow");
    case T::RehashAllSharedFiles: return QStringLiteral("RehashAllSharedFiles");
    case T::MigrateEd2kCompat: return QStringLiteral("MigrateEd2kCompat");
    case T::PushNotifierEvent:    return QStringLiteral("PushNotifierEvent");
    case T::PushServerState:      return QStringLiteral("PushServerState");
    case T::PushSearchResult:     return QStringLiteral("PushSearchResult");
    case T::PushLogMessage:       return QStringLiteral("PushLogMessage");
    case T::PushLogBatch:         return QStringLiteral("PushLogBatch");
    case T::PushLogActivity:      return QStringLiteral("PushLogActivity");
    case T::PushCoreLoading:      return QStringLiteral("PushCoreLoading");
    case T::PushCoreRestarting:   return QStringLiteral("PushCoreRestarting");
    case T::PushCoreUpdating:     return QStringLiteral("PushCoreUpdating");
    case T::PushCoreStopping:     return QStringLiteral("PushCoreStopping");
    case T::PushSharedFileUpdate: return QStringLiteral("PushSharedFileUpdate");
    case T::PushSharedFileRemoved: return QStringLiteral("PushSharedFileRemoved");
    case T::PushSharedHashing:    return QStringLiteral("PushSharedHashing");
    case T::PushUploadUpdate:     return QStringLiteral("PushUploadUpdate");
    case T::PushKadUpdate:        return QStringLiteral("PushKadUpdate");
    case T::PushKadSearchesChanged: return QStringLiteral("PushKadSearchesChanged");
    case T::PushKnownClientsChanged: return QStringLiteral("PushKnownClientsChanged");
    case T::PushChatMessage:      return QStringLiteral("PushChatMessage");
    case T::PushChatState:        return QStringLiteral("PushChatState");
    case T::PushChatCaptcha:      return QStringLiteral("PushChatCaptcha");
    case T::PushChatCaptchaResult: return QStringLiteral("PushChatCaptchaResult");
    case T::PushFriendListChanged: return QStringLiteral("PushFriendListChanged");
    case T::PushClientSharedFiles: return QStringLiteral("PushClientSharedFiles");
    case T::PushSearchPreview:    return QStringLiteral("PushSearchPreview");
    case T::PushPortMapStatus: return QStringLiteral("PushPortMapStatus");
    case T::GetIndexers:          return QStringLiteral("GetIndexers");
    case T::SetIndexers:          return QStringLiteral("SetIndexers");
    case T::TestIndexer:          return QStringLiteral("TestIndexer");
    case T::GetIndexerCaps:       return QStringLiteral("GetIndexerCaps");
    case T::StartIndexerSearch:   return QStringLiteral("StartIndexerSearch");
    case T::StopIndexerSearch:    return QStringLiteral("StopIndexerSearch");
    case T::RemoveIndexerSearch:  return QStringLiteral("RemoveIndexerSearch");
    case T::GrabIndexerResult:    return QStringLiteral("GrabIndexerResult");
    case T::GetArrFeedStatus:     return QStringLiteral("GetArrFeedStatus");
    case T::PollArrWanted:        return QStringLiteral("PollArrWanted");
    case T::InspectIndexerResult: return QStringLiteral("InspectIndexerResult");
    case T::PushIndexerResults:   return QStringLiteral("PushIndexerResults");
    case T::PushIndexerProgress:  return QStringLiteral("PushIndexerProgress");
    case T::PushIndexerSearchDone: return QStringLiteral("PushIndexerSearchDone");
    case T::PushIndexerFeedStatus: return QStringLiteral("PushIndexerFeedStatus");
    case T::GetNewsServers:       return QStringLiteral("GetNewsServers");
    case T::SetNewsServers:       return QStringLiteral("SetNewsServers");
    case T::TestNewsServer:       return QStringLiteral("TestNewsServer");
    case T::SetNewsServerUsage:   return QStringLiteral("SetNewsServerUsage");
    case T::GetUsenetStats:       return QStringLiteral("GetUsenetStats");
    case T::GetUsenetQueue:       return QStringLiteral("GetUsenetQueue");
    case T::GetUsenetKnownTypes:  return QStringLiteral("GetUsenetKnownTypes");
    case T::AddNzb:               return QStringLiteral("AddNzb");
    case T::AddNzbUrl:            return QStringLiteral("AddNzbUrl");
    case T::RemoveUsenetItem:     return QStringLiteral("RemoveUsenetItem");
    case T::PauseUsenetItem:      return QStringLiteral("PauseUsenetItem");
    case T::ResumeUsenetItem:     return QStringLiteral("ResumeUsenetItem");
    case T::SetUsenetItemPriority: return QStringLiteral("SetUsenetItemPriority");
    case T::SetUsenetItemPassword: return QStringLiteral("SetUsenetItemPassword");
    case T::CheckUsenetItem:      return QStringLiteral("CheckUsenetItem");
    case T::ListUsenetArchiveEntries: return QStringLiteral("ListUsenetArchiveEntries");
    case T::PushUsenetQueueItem:  return QStringLiteral("PushUsenetQueueItem");
    case T::PushUsenetItemRemoved: return QStringLiteral("PushUsenetItemRemoved");
    case T::PushUsenetItemFinished: return QStringLiteral("PushUsenetItemFinished");
    case T::PushUsenetEngineState: return QStringLiteral("PushUsenetEngineState");
    case T::SetUsenetFilesSkipped: return QStringLiteral("SetUsenetFilesSkipped");
    case T::SetUsenetPaused:      return QStringLiteral("SetUsenetPaused");
    case T::InspectNzb:           return QStringLiteral("InspectNzb");
    case T::ClearUsenetCompleted: return QStringLiteral("ClearUsenetCompleted");
    case T::FetchNzbImages: return QStringLiteral("FetchNzbImages");
    case T::FetchNzbNfo: return QStringLiteral("FetchNzbNfo");
    case T::LookupArchiveContents: return QStringLiteral("LookupArchiveContents");
    case T::DownloadArchiveEntries: return QStringLiteral("DownloadArchiveEntries");
    case T::SetArchiveEntries: return QStringLiteral("SetArchiveEntries");
    case T::TakeArchiveFromDisk: return QStringLiteral("TakeArchiveFromDisk");
    case T::LocateLocalCopies: return QStringLiteral("LocateLocalCopies");
    case T::GetTorrents:          return QStringLiteral("GetTorrents");
    case T::AddTorrentFile:       return QStringLiteral("AddTorrentFile");
    case T::AddMagnet:            return QStringLiteral("AddMagnet");
    case T::RemoveTorrent:        return QStringLiteral("RemoveTorrent");
    case T::PauseTorrent:         return QStringLiteral("PauseTorrent");
    case T::ResumeTorrent:        return QStringLiteral("ResumeTorrent");
    case T::GetTorrentDetails:    return QStringLiteral("GetTorrentDetails");
    case T::SetTorrentFilePriorities: return QStringLiteral("SetTorrentFilePriorities");
    case T::RecheckTorrent:       return QStringLiteral("RecheckTorrent");
    case T::ReannounceTorrent:    return QStringLiteral("ReannounceTorrent");
    case T::SetTorrentOptions:    return QStringLiteral("SetTorrentOptions");
    case T::AddTorrentTrackers:   return QStringLiteral("AddTorrentTrackers");
    case T::RemoveTorrentTrackers: return QStringLiteral("RemoveTorrentTrackers");
    case T::GetTorrentTrackerUrls: return QStringLiteral("GetTorrentTrackerUrls");
    case T::EditTorrentTrackers:  return QStringLiteral("EditTorrentTrackers");
    case T::SetTorrentOptionsMany: return QStringLiteral("SetTorrentOptionsMany");
    case T::GetTorrentOptionsMany: return QStringLiteral("GetTorrentOptionsMany");
    case T::ExportTorrent:        return QStringLiteral("ExportTorrent");
    case T::GetBtStatus:          return QStringLiteral("GetBtStatus");
    case T::GetTorrentFilePreview: return QStringLiteral("GetTorrentFilePreview");
    case T::GetTorrentKnownTypes: return QStringLiteral("GetTorrentKnownTypes");
    case T::InspectTorrentFile:   return QStringLiteral("InspectTorrentFile");
    case T::SetBtConnected:       return QStringLiteral("SetBtConnected");
    case T::SetTorrentCategory:   return QStringLiteral("SetTorrentCategory");
    case T::RenameTorrent:        return QStringLiteral("RenameTorrent");
    case T::GetBtStats:           return QStringLiteral("GetBtStats");
    case T::CreateTorrent:        return QStringLiteral("CreateTorrent");
    case T::CancelTorrentCreation: return QStringLiteral("CancelTorrentCreation");
    case T::GetCreatedTorrent:    return QStringLiteral("GetCreatedTorrent");
    case T::PushTorrentCreation:  return QStringLiteral("PushTorrentCreation");
    case T::PushTorrentCreated:   return QStringLiteral("PushTorrentCreated");
    case T::PushTorrentAdded:     return QStringLiteral("PushTorrentAdded");
    case T::PushTorrentUpdate:    return QStringLiteral("PushTorrentUpdate");
    case T::PushTorrentRemoved:   return QStringLiteral("PushTorrentRemoved");
    case T::PushBtStatus:         return QStringLiteral("PushBtStatus");
    case T::PushTorrentFinished:  return QStringLiteral("PushTorrentFinished");
    case T::GetEd3kStatus:        return QStringLiteral("GetEd3kStatus");
    case T::PushEd3kStatus:       return QStringLiteral("PushEd3kStatus");
    case T::OpenEd3kNodesLink:    return QStringLiteral("OpenEd3kNodesLink");
    case T::AnswerEd3kBootstrapAsk: return QStringLiteral("AnswerEd3kBootstrapAsk");
    case T::OpenEd3kNodeLink:     return QStringLiteral("OpenEd3kNodeLink");
    case T::AddEd3kCacheLink:     return QStringLiteral("AddEd3kCacheLink");
    case T::OpenEd3kNodeListFile: return QStringLiteral("OpenEd3kNodeListFile");
    case T::PushEd3kBootstrapAsk: return QStringLiteral("PushEd3kBootstrapAsk");
    case T::GetEd3kFriends:       return QStringLiteral("GetEd3kFriends");
    case T::AddEd3kFriend:        return QStringLiteral("AddEd3kFriend");
    case T::RemoveEd3kFriend:     return QStringLiteral("RemoveEd3kFriend");
    case T::AnswerEd3kFriendRequest: return QStringLiteral("AnswerEd3kFriendRequest");
    case T::BrowseEd3kNode:       return QStringLiteral("BrowseEd3kNode");
    case T::GetEd3kMyFriendLink:  return QStringLiteral("GetEd3kMyFriendLink");
    case T::SendEd3kChat:         return QStringLiteral("SendEd3kChat");
    case T::EndEd3kChat:          return QStringLiteral("EndEd3kChat");
    case T::GetEd3kChatLog:       return QStringLiteral("GetEd3kChatLog");
    case T::PushEd3kFriendsChanged: return QStringLiteral("PushEd3kFriendsChanged");
    case T::PushEd3kChatMessage:  return QStringLiteral("PushEd3kChatMessage");
    case T::PushEd3kChatSent:     return QStringLiteral("PushEd3kChatSent");
    case T::PushEd3kChatFailed:   return QStringLiteral("PushEd3kChatFailed");
    case T::PushEd3kFriendRequest: return QStringLiteral("PushEd3kFriendRequest");
    case T::PushEd3kChatState:    return QStringLiteral("PushEd3kChatState");
    case T::PushEd3kChatLog:      return QStringLiteral("PushEd3kChatLog");
    case T::ResolveEd3kName:      return QStringLiteral("ResolveEd3kName");
    case T::OpenEd3kName:         return QStringLiteral("OpenEd3kName");
    case T::GetEd3kNames:         return QStringLiteral("GetEd3kNames");
    case T::SetEd3kPetname:       return QStringLiteral("SetEd3kPetname");
    case T::RemoveEd3kPetname:    return QStringLiteral("RemoveEd3kPetname");
    case T::UnpinEd3kName:        return QStringLiteral("UnpinEd3kName");
    case T::VouchEd3kName:        return QStringLiteral("VouchEd3kName");
    case T::FollowEd3kNameList:   return QStringLiteral("FollowEd3kNameList");
    case T::UnfollowEd3kNameList: return QStringLiteral("UnfollowEd3kNameList");
    case T::MoveEd3kNameList:     return QStringLiteral("MoveEd3kNameList");
    case T::NewEd3kCreditKey:     return QStringLiteral("NewEd3kCreditKey");
    case T::ImportEd3kCreditKey:  return QStringLiteral("ImportEd3kCreditKey");
    case T::ExportEd3kCreditKey:  return QStringLiteral("ExportEd3kCreditKey");
    case T::PushEd3kNameResolved: return QStringLiteral("PushEd3kNameResolved");
    case T::PushEd3kNameFailed:   return QStringLiteral("PushEd3kNameFailed");
    case T::PushEd3kNamesChanged: return QStringLiteral("PushEd3kNamesChanged");
    case T::PushEd3kNameFriendList: return QStringLiteral("PushEd3kNameFriendList");
    case T::GetEd3kRooms:         return QStringLiteral("GetEd3kRooms");
    case T::GetEd3kRoomPosts:     return QStringLiteral("GetEd3kRoomPosts");
    case T::CreateEd3kRoom:       return QStringLiteral("CreateEd3kRoom");
    case T::JoinEd3kRoom:         return QStringLiteral("JoinEd3kRoom");
    case T::LeaveEd3kRoom:        return QStringLiteral("LeaveEd3kRoom");
    case T::PostEd3kRoom:         return QStringLiteral("PostEd3kRoom");
    case T::SetEd3kRoomNick:      return QStringLiteral("SetEd3kRoomNick");
    case T::SetEd3kRoomInfo:      return QStringLiteral("SetEd3kRoomInfo");
    case T::ModerateEd3kRoom:     return QStringLiteral("ModerateEd3kRoom");
    case T::ImportEd3kRoomAdmit:  return QStringLiteral("ImportEd3kRoomAdmit");
    case T::ExportEd3kRoomIdentities: return QStringLiteral("ExportEd3kRoomIdentities");
    case T::MuteEd3kRoomMember:   return QStringLiteral("MuteEd3kRoomMember");
    case T::PushEd3kRoomsChanged: return QStringLiteral("PushEd3kRoomsChanged");
    case T::PushEd3kRoomPost:     return QStringLiteral("PushEd3kRoomPost");
    case T::PushEd3kRoomPostsRemoved: return QStringLiteral("PushEd3kRoomPostsRemoved");
    case T::PushEd3kRoomPresence: return QStringLiteral("PushEd3kRoomPresence");
    case T::PushEd3kRoomNotice:   return QStringLiteral("PushEd3kRoomNotice");
    case T::PushEd3kRoomMedia:    return QStringLiteral("PushEd3kRoomMedia");
    case T::PushEd3kRoomDirectory: return QStringLiteral("PushEd3kRoomDirectory");
    case T::GetEd3kRoomDirectory: return QStringLiteral("GetEd3kRoomDirectory");
    case T::FindEd3kRooms:        return QStringLiteral("FindEd3kRooms");
    case T::AskEd3kFriendRooms:   return QStringLiteral("AskEd3kFriendRooms");
    case T::SetEd3kRoomListed:    return QStringLiteral("SetEd3kRoomListed");
    case T::SetEd3kRoomRecommended: return QStringLiteral("SetEd3kRoomRecommended");
    case T::Ed3kRoomPrivateChat:  return QStringLiteral("Ed3kRoomPrivateChat");
    case T::SetEd3kRoomLimits:    return QStringLiteral("SetEd3kRoomLimits");
    case T::PostEd3kRoomMedia:    return QStringLiteral("PostEd3kRoomMedia");
    case T::GetEd3kRoomMedia:     return QStringLiteral("GetEd3kRoomMedia");
    case T::FetchEd3kRoomMedia:   return QStringLiteral("FetchEd3kRoomMedia");
    case T::GetEd3kDownloads:     return QStringLiteral("GetEd3kDownloads");
    case T::AddEd3kDownload:      return QStringLiteral("AddEd3kDownload");
    case T::AddEd3kDownloadLink:  return QStringLiteral("AddEd3kDownloadLink");
    case T::Ed3kDownloadControl:  return QStringLiteral("Ed3kDownloadControl");
    case T::PushEd3kDownloads:    return QStringLiteral("PushEd3kDownloads");
    case T::GetEd3kSets:          return QStringLiteral("GetEd3kSets");
    case T::FollowEd3kSet:        return QStringLiteral("FollowEd3kSet");
    case T::UnfollowEd3kSet:      return QStringLiteral("UnfollowEd3kSet");
    case T::SetEd3kSetPolicy:     return QStringLiteral("SetEd3kSetPolicy");
    case T::SetEd3kSetSelection:  return QStringLiteral("SetEd3kSetSelection");
    case T::ApplyEd3kSetVersion:  return QStringLiteral("ApplyEd3kSetVersion");
    case T::SetEd3kSetFilter:     return QStringLiteral("SetEd3kSetFilter");
    case T::SetEd3kSetFolder:     return QStringLiteral("SetEd3kSetFolder");
    case T::OpenEd3kFolder:       return QStringLiteral("OpenEd3kFolder");
    case T::AcceptEd3kFolder:     return QStringLiteral("AcceptEd3kFolder");
    case T::GetEd3kSet:           return QStringLiteral("GetEd3kSet");
    case T::GetEd3kFolderFiles:   return QStringLiteral("GetEd3kFolderFiles");
    case T::GetEd3kOwnSetFile:    return QStringLiteral("GetEd3kOwnSetFile");
    case T::DownloadEd3kSetParts: return QStringLiteral("DownloadEd3kSetParts");
    case T::WatchEd3kLive:        return QStringLiteral("WatchEd3kLive");
    case T::LeaveEd3kLive:        return QStringLiteral("LeaveEd3kLive");
    case T::GetEd3kLive:          return QStringLiteral("GetEd3kLive");
    case T::GetEd3kSetSite:       return QStringLiteral("GetEd3kSetSite");
    case T::PushEd3kSetsChanged:  return QStringLiteral("PushEd3kSetsChanged");
    case T::PushEd3kSetVersion:   return QStringLiteral("PushEd3kSetVersion");
    case T::PushEd3kLiveChanged:  return QStringLiteral("PushEd3kLiveChanged");
    case T::WatchEd3kLiveFile:    return QStringLiteral("WatchEd3kLiveFile");
    case T::DescribeEd3kLive:     return QStringLiteral("DescribeEd3kLive");
    case T::NewEd3kAnonKey:       return QStringLiteral("NewEd3kAnonKey");
    case T::MoveEd3kFileKey:      return QStringLiteral("MoveEd3kFileKey");
    case T::PushEd3kHideChanged:  return QStringLiteral("PushEd3kHideChanged");
    case T::PushEd3kLiveFileWatched: return QStringLiteral("PushEd3kLiveFileWatched");
    case T::PushEd3kSetOffer:     return QStringLiteral("PushEd3kSetOffer");
    case T::PushEd3kJoinFiles:    return QStringLiteral("PushEd3kJoinFiles");
    case T::GetEd3kPaid:          return QStringLiteral("GetEd3kPaid");
    case T::BuyEd3kPass:          return QStringLiteral("BuyEd3kPass");
    case T::ConfirmEd3kPaidAnon:  return QStringLiteral("ConfirmEd3kPaidAnon");
    case T::SetEd3kPassReports:   return QStringLiteral("SetEd3kPassReports");
    case T::AddEd3kPassLink:      return QStringLiteral("AddEd3kPassLink");
    case T::AnswerEd3kPaidScopes: return QStringLiteral("AnswerEd3kPaidScopes");
    case T::BroadcastEd3kLive:    return QStringLiteral("BroadcastEd3kLive");
    case T::PushEd3kPaidChanged:  return QStringLiteral("PushEd3kPaidChanged");
    case T::PushEd3kPaidAnonWarn: return QStringLiteral("PushEd3kPaidAnonWarn");
    case T::PushEd3kPassArrived:  return QStringLiteral("PushEd3kPassArrived");
    case T::PushEd3kPaidScopesWarn: return QStringLiteral("PushEd3kPaidScopesWarn");
    case T::GetEd3kSelling:       return QStringLiteral("GetEd3kSelling");
    case T::SellEd3k:             return QStringLiteral("SellEd3k");
    case T::IssueEd3kPass:        return QStringLiteral("IssueEd3kPass");
    case T::Ed3kSellControl:      return QStringLiteral("Ed3kSellControl");
    case T::GetEd3kSaleLink:      return QStringLiteral("GetEd3kSaleLink");
    case T::PushEd3kSellingChanged: return QStringLiteral("PushEd3kSellingChanged");
    case T::PushEd3kSeasonStarted: return QStringLiteral("PushEd3kSeasonStarted");
    case T::GetEd3kOwnSets:       return QStringLiteral("GetEd3kOwnSets");
    case T::PublishEd3kOwnSet:    return QStringLiteral("PublishEd3kOwnSet");
    case T::Ed3kOwnSetControl:    return QStringLiteral("Ed3kOwnSetControl");
    case T::GetEd3kOwnSetLink:    return QStringLiteral("GetEd3kOwnSetLink");
    case T::GetEd3kAuthorKeys:    return QStringLiteral("GetEd3kAuthorKeys");
    case T::IssueEd3kCert:        return QStringLiteral("IssueEd3kCert");
    case T::JoinEd3kCoOwner:      return QStringLiteral("JoinEd3kCoOwner");
    case T::GetEd3kSitePosts:     return QStringLiteral("GetEd3kSitePosts");
    case T::AnswerEd3kSitePost:   return QStringLiteral("AnswerEd3kSitePost");
    case T::PushEd3kSitePost:     return QStringLiteral("PushEd3kSitePost");
    case T::GetEd3kFileLinks:     return QStringLiteral("GetEd3kFileLinks");
    case T::PushEd3kOwnSetsChanged: return QStringLiteral("PushEd3kOwnSetsChanged");
    case T::GetProxyCache:        return QStringLiteral("GetProxyCache");
    case T::ProxyCacheAction:     return QStringLiteral("ProxyCacheAction");
    case T::PushProxyCache:       return QStringLiteral("PushProxyCache");
    case T::BurnEd3kStake:        return QStringLiteral("BurnEd3kStake");
    case T::ClaimEd3kStake:       return QStringLiteral("ClaimEd3kStake");
    case T::GetEd3kStakeClaims:   return QStringLiteral("GetEd3kStakeClaims");
    case T::RefreshEd3kStakeClaims: return QStringLiteral("RefreshEd3kStakeClaims");
    case T::PushEd3kStakeClaims:  return QStringLiteral("PushEd3kStakeClaims");
    case T::PushEd3kStakeTx:      return QStringLiteral("PushEd3kStakeTx");
    case T::ReadEd3kStakeClaim:   return QStringLiteral("ReadEd3kStakeClaim");
    case T::PushEd3kStakeLookup:  return QStringLiteral("PushEd3kStakeLookup");
    case T::PushEd3kCredits:      return QStringLiteral("PushEd3kCredits");
    case T::WatchEd3kCredits:     return QStringLiteral("WatchEd3kCredits");
    case T::GetEd3kFilters:       return QStringLiteral("GetEd3kFilters");
    case T::FollowEd3kFilter:     return QStringLiteral("FollowEd3kFilter");
    case T::UnfollowEd3kFilter:   return QStringLiteral("UnfollowEd3kFilter");
    case T::SetEd3kFilterMode:    return QStringLiteral("SetEd3kFilterMode");
    case T::SetEd3kFilterOwn:     return QStringLiteral("SetEd3kFilterOwn");
    case T::JudgeEd3kFilter:      return QStringLiteral("JudgeEd3kFilter");
    case T::OpenEd3kFilterFile:   return QStringLiteral("OpenEd3kFilterFile");
    case T::PublishEd3kFilterOwn: return QStringLiteral("PublishEd3kFilterOwn");
    case T::ShowEd3kFilterAnyway: return QStringLiteral("ShowEd3kFilterAnyway");
    case T::PushEd3kFiltersChanged: return QStringLiteral("PushEd3kFiltersChanged");
    case T::GetHosterItems:       return QStringLiteral("GetHosterItems");
    case T::AddHosterLinks:       return QStringLiteral("AddHosterLinks");
    case T::HosterAction:         return QStringLiteral("HosterAction");
    case T::AnswerHosterPuzzle:   return QStringLiteral("AnswerHosterPuzzle");
    case T::CheckHosterAccount:   return QStringLiteral("CheckHosterAccount");
    case T::CheckHosterAccounts:  return QStringLiteral("CheckHosterAccounts");
    case T::AnswerHosterAccountCode: return QStringLiteral("AnswerHosterAccountCode");
    case T::StatStream:           return QStringLiteral("StatStream");
    case T::ReadStream:           return QStringLiteral("ReadStream");
    case T::GetArchiveListing:    return QStringLiteral("GetArchiveListing");
    case T::CreateArchivePreview: return QStringLiteral("CreateArchivePreview");
    case T::DropArchiveCopy:      return QStringLiteral("DropArchiveCopy");
    case T::ExtractArchive:       return QStringLiteral("ExtractArchive");
    case T::GetMediaInfo:         return QStringLiteral("GetMediaInfo");
    case T::GetIpcIdentity:       return QStringLiteral("GetIpcIdentity");
    case T::GetWebAccess:         return QStringLiteral("GetWebAccess");
    case T::RegisterTunnelPeer:   return QStringLiteral("RegisterTunnelPeer");
    case T::GetTunnelPeers:       return QStringLiteral("GetTunnelPeers");
    case T::RemoveTunnelPeer:     return QStringLiteral("RemoveTunnelPeer");
    case T::DownloadJavaRuntime:  return QStringLiteral("DownloadJavaRuntime");
    case T::LocateJavaRuntime:    return QStringLiteral("LocateJavaRuntime");
    case T::GetHosterStats:       return QStringLiteral("GetHosterStats");
    case T::CheckHosterLinks:     return QStringLiteral("CheckHosterLinks");
    case T::OpenHosterContainer:  return QStringLiteral("OpenHosterContainer");
    case T::AddClickNLoad:        return QStringLiteral("AddClickNLoad");
    case T::PushHosterItem:       return QStringLiteral("PushHosterItem");
    case T::PushHosterItemRemoved: return QStringLiteral("PushHosterItemRemoved");
    case T::PushHosterPuzzle:     return QStringLiteral("PushHosterPuzzle");
    case T::PushHosterLinks:      return QStringLiteral("PushHosterLinks");
    case T::PushHosterAccount:    return QStringLiteral("PushHosterAccount");
    case T::PushHosterLinkCheck:  return QStringLiteral("PushHosterLinkCheck");
    case T::GetLinkGrabber:       return QStringLiteral("GetLinkGrabber");
    case T::GrabLinks:            return QStringLiteral("GrabLinks");
    case T::EditGrabberPackages:  return QStringLiteral("EditGrabberPackages");
    case T::SetGrabberLinksEnabled: return QStringLiteral("SetGrabberLinksEnabled");
    case T::SetGrabberLinkVariant: return QStringLiteral("SetGrabberLinkVariant");
    case T::SetGrabberPriority: return QStringLiteral("SetGrabberPriority");
    case T::SetGrabberFind: return QStringLiteral("SetGrabberFind");
    case T::MoveGrabberLinks:     return QStringLiteral("MoveGrabberLinks");
    case T::RemoveGrabberLinks:   return QStringLiteral("RemoveGrabberLinks");
    case T::RecheckGrabberLinks:  return QStringLiteral("RecheckGrabberLinks");
    case T::ConfirmGrabberLinks:  return QStringLiteral("ConfirmGrabberLinks");
    case T::AbortGrabberCrawls:   return QStringLiteral("AbortGrabberCrawls");
    case T::GetHosterAccountHosts: return QStringLiteral("GetHosterAccountHosts");
    case T::GetHosterFavicons:    return QStringLiteral("GetHosterFavicons");
    case T::PushHosterCatalog:    return QStringLiteral("PushHosterCatalog");
    case T::PushLinkGrabber:      return QStringLiteral("PushLinkGrabber");
    case T::PushHosterUploads:    return QStringLiteral("PushHosterUploads");
    default:
        return QStringLiteral("Unknown(%1)").arg(static_cast<int>(type));
    }
}

using namespace Ipc;

// ---------------------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------------------

IpcClient::IpcClient(QObject* parent)
    : QObject(parent)
{
    m_reconnectTimer.setSingleShot(true);
    connect(&m_reconnectTimer, &QTimer::timeout, this, &IpcClient::attemptReconnect);

    m_handshakeTimer.setSingleShot(true);
    connect(&m_handshakeTimer, &QTimer::timeout, this, [this]() {
        if (waitOnBusyCore(/*handshake=*/true)) {
            m_handshakeTimer.start(m_handshakeTimeoutMs);
            return;
        }
        logWarning(QStringLiteral("IPC handshake timed out — will retry"));
        // A refusal already says more than "no answer" does
        if (m_coreLink != CoreLink::Refused)
            setCoreLink(CoreLink::NotResponding);
        onConnectionLost();
    });

    connect(&m_keepaliveTimer, &QTimer::timeout, this, &IpcClient::sendKeepalive);

    m_keepaliveTimeoutTimer.setSingleShot(true);
    connect(&m_keepaliveTimeoutTimer, &QTimer::timeout, this, [this]() {
        // A busy GUI reads late: the pong may sit behind a backlog of frames. A
        // reconnect then would refetch every list on top of that backlog.
        if (peerStillTalking()) {
            m_keepaliveTimeoutTimer.start(m_keepaliveTimeoutMs);
            return;
        }
        if (waitOnBusyCore(/*handshake=*/false)) {
            m_keepaliveTimeoutTimer.start(m_keepaliveTimeoutMs);
            return;
        }
        logWarning(QStringLiteral("IPC keepalive timed out — reconnecting"));
        setCoreLink(CoreLink::NotResponding);
        onConnectionLost();
    });
}

IpcClient::~IpcClient()
{
    // Silent: a listener told "offline" from in here would look at an object
    // that is half gone, or write to state of its own that already is.
    blockSignals(true);
    disconnectFromDaemon();
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void IpcClient::connectToDaemon(const QHostAddress& address, uint16_t port)
{
    // Store params for auto-reconnect
    m_address = address;
    m_hostname.clear();
    m_port = port;
    m_autoReconnect = true;
    m_reconnectDelayMs = 1000;
    m_reconnectTimer.stop();

    m_connectAttempts = 0;
    m_coreLink = CoreLink::Offline;   // a fresh target: nothing sticks from the last
    m_pendingFingerprint.clear();
    beginConnect();
}

void IpcClient::trustNewCertificate()
{
    if (m_pendingFingerprint.isEmpty())
        return;
    KnownCores& store = m_knownCores ? *m_knownCores : KnownCores::instance();
    store.pin(pinKey(), m_pendingFingerprint);
    logInfo(QStringLiteral("IPC: trusting new certificate of %1 (%2)")
                .arg(pinKey(), m_pendingFingerprint));
    m_pendingFingerprint.clear();
    m_reconnectDelayMs = 1000;
    beginConnect();
}

void IpcClient::connectToDaemon(const QString& host, uint16_t port)
{
    // Try parsing as IP address first — avoids unnecessary DNS lookup
    QHostAddress addr(host);
    if (!addr.isNull()) {
        connectToDaemon(addr, port);
        return;
    }

    // Hostname — store for reconnect; QTcpSocket handles DNS internally
    m_hostname = host;
    m_address = QHostAddress{};
    m_port = port;
    m_autoReconnect = true;
    m_reconnectDelayMs = 1000;
    m_reconnectTimer.stop();

    m_connectAttempts = 0;
    m_coreLink = CoreLink::Offline;
    m_pendingFingerprint.clear();
    beginConnect();
}

void IpcClient::disconnectFromDaemon()
{
    m_autoReconnect = false;
    m_reconnectTimer.stop();

    m_handshaked = false;
    m_sharedHashing = 0;
    m_sharedHashFailed = 0;
    m_sharedHashPaused = 0;
    failPendingRequests();

    dropConnection();
    m_socket = nullptr;
    setCoreLink(CoreLink::Offline);
}

bool IpcClient::isConnected() const
{
    return m_handshaked && m_connection && m_connection->isConnected();
}

bool IpcClient::isLocalConnection() const
{
    return m_address.isLoopback();
}

int IpcClient::pollingInterval() const
{
    return isLocalConnection() ? LocalPollingMs : m_remotePollingMs;
}

void IpcClient::holdPushGroup(int group, bool on)
{
    m_pushGroupsHeld = true;
    for (size_t bit = 0; bit < m_pushGroupHolds.size(); ++bit) {
        if (group & (1 << bit))
            m_pushGroupHolds[bit] = std::max(0, m_pushGroupHolds[bit] + (on ? 1 : -1));
    }
    sendSubscription();
}

std::function<void(bool)> IpcClient::pushGroupHold(int group)
{
    return [client = QPointer<IpcClient>(this), group](bool on) {
        if (client)
            client->holdPushGroup(group, on);
    };
}

int IpcClient::subscriptionMask() const
{
    // Nothing takes part (tests, tools): keep the old "everything"
    if (!m_pushGroupsHeld)
        return Ipc::PushGroupAll;
    int mask = 0;
    for (size_t bit = 0; bit < m_pushGroupHolds.size(); ++bit) {
        if (m_pushGroupHolds[bit] > 0)
            mask |= 1 << bit;
    }
    return mask;
}

void IpcClient::followLogChannels(int channels)
{
    const int opened = channels & ~m_logChannels;
    if (channels == m_logChannels)
        return;
    m_logChannels = channels;
    if (m_handshaked && m_logsSynced)   // else the sync after the handshake carries it
        requestLogs(opened);
}

void IpcClient::fetchAllLogs()
{
    if (m_handshaked && m_logsSynced)
        requestLogs(Ipc::kAllLogChannels);
}

void IpcClient::setRemotePollingMs(int ms)
{
    m_remotePollingMs = std::clamp(ms, 200, 10000);
}

void IpcClient::setAuthToken(const QString& token)
{
    m_authToken = token;
}

void IpcClient::sendShutdown()
{
    if (!isConnected())
        return;

    IpcMessage msg(IpcMsgType::Shutdown, m_nextSeqId++);
    m_connection->sendMessage(msg);

    // Flush the socket's write buffer into the OS send buffer synchronously.
    // Without this, disconnectFromDaemon() destroys the socket immediately and
    // the Shutdown frame never reaches the daemon.
    // flush() writes only what the OS takes at once; at quit no event loop turns
    // to send the rest, and a core that never hears it keeps running.
    if (QTcpSocket* sock = m_connection->socket()) {
        sock->flush();
        if (sock->bytesToWrite() > 0)
            sock->waitForBytesWritten(2000);
        if (!awaitShutdownAck(sock, msg.seqId()))
            logWarning(QStringLiteral("Core did not confirm the shutdown request"));
    }

    // Disable auto-reconnect — the daemon is going away intentionally
    disconnectFromDaemon();
}

void IpcClient::requestStop()
{
    if (!isConnected()) {
        emit coreStopped();
        return;
    }
    m_stopping = true;
    m_autoReconnect = false;
    m_reconnectTimer.stop();
    // The core turns no loop while it stops: no pong comes
    m_keepaliveTimer.stop();
    m_keepaliveTimeoutTimer.stop();
    sendRequest(IpcMessage(IpcMsgType::Shutdown), [](const IpcMessage& reply) {
        if (reply.type() == IpcMsgType::Error)
            logWarning(QStringLiteral("Core refused the shutdown request"));
    });
}

void IpcClient::sendRestart()
{
    if (!isConnected())
        return;
    expectRestart();
    IpcMessage msg(IpcMsgType::Shutdown);
    msg.append(true);
    sendRequest(std::move(msg));
}

bool IpcClient::daemonRestarting() const
{
    return !m_restartDeadline.hasExpired();
}

void IpcClient::expectDaemonStart()
{
    m_startDeadline = QDeadlineTimer(m_startGraceMs);
    if (m_coreLink == CoreLink::Connecting)
        setCoreLink(CoreLink::Starting);
}

bool IpcClient::daemonStarting() const
{
    return !m_startDeadline.hasExpired();
}

void IpcClient::requestUsenetPause(bool paused)
{
    if (!isConnected())
        return;
    IpcMessage msg(IpcMsgType::SetUsenetPaused);
    msg.append(paused);
    sendRequest(std::move(msg));
}

int IpcClient::sendRequest(IpcMessage msg, ResponseCallback callback)
{
    if (!m_connection || !m_handshaked)
        return -1;

    // Overwrite the seqId with our tracked ID
    const int seqId = m_nextSeqId++;
    // Rebuild message with our seqId
    QCborArray arr = msg.toArray();
    if (arr.size() >= 2) {
        arr[1] = seqId;
    }
    IpcMessage tagged(std::move(arr));

    if (callback)
        m_pendingCallbacks[seqId] = std::move(callback);

    m_connection->sendMessage(tagged);

    if (thePrefs.enableIpcLog())
        emit ipcLogMessage(
            QStringLiteral("%1 [seq=%2]").arg(argStr(ipcMsgTypeName(tagged.type())), argStr(seqId)),
            /*outgoing=*/true);

    return seqId;
}

void IpcClient::cancelRequest(int seqId)
{
    m_pendingCallbacks.erase(seqId);
}

void IpcClient::sendPoll(const QObject* owner, IpcMessage msg, ResponseCallback callback)
{
    if (!m_connection || !m_handshaked)
        return;

    const QByteArray identity = requestIdentity(msg)
        + QByteArray::number(reinterpret_cast<quintptr>(owner), 16);
    if (const auto it = m_polls.find(identity); it != m_polls.end()) {
        it->again = true;
        it->msg = std::move(msg);
        it->callback = std::move(callback);
        ++m_pollsSkipped;
        return;
    }

    // The entry goes in before the send and is matched by seqId on the way out: a
    // reply for a connection since dropped must not release the poll of the new one.
    auto seq = std::make_shared<int>(-1);
    m_polls.insert(identity, Poll{});
    const QPointer<const QObject> guard(owner);   // a panel may go with a poll on its way
    *seq = sendRequest(std::move(msg), [this, owner, guard, identity, seq, callback](const IpcMessage& reply) {
        Poll next;
        if (const auto it = m_polls.find(identity); it != m_polls.end() && it->seqId == *seq) {
            next = std::move(*it);
            m_polls.erase(it);
        }
        if (owner && !guard)
            return;
        if (callback)
            callback(reply);
        // One turn of the event loop first: applying a list and asking for the next
        // back to back would leave no room for input on a machine that is behind.
        if (next.again && reply.isValid()) {
            QTimer::singleShot(0, this, [this, owner, guard, next = std::move(next)]() mutable {
                if (!owner || guard)
                    sendPoll(owner, std::move(next.msg), std::move(next.callback));
            });
        }
    });
    if (*seq < 0)
        m_polls.remove(identity);
    else
        m_polls[identity].seqId = *seq;
}

void IpcClient::setTimeouts(int handshakeMs, int keepaliveIntervalMs, int keepaliveTimeoutMs)
{
    m_handshakeTimeoutMs = handshakeMs;
    m_keepaliveIntervalMs = keepaliveIntervalMs;
    m_keepaliveTimeoutMs = keepaliveTimeoutMs;
    if (m_keepaliveTimer.isActive())
        m_keepaliveTimer.start(m_keepaliveIntervalMs);
}

void IpcClient::sendBatchRequest(const QStringList& keys,
                                 const std::function<IpcMessage(const QString&)>& build,
                                 QObject* context, std::function<void()> onAllDone,
                                 std::function<void(const QString&, const IpcMessage&)> onEach)
{
    if (keys.isEmpty() || !build || !isConnected())
        return;

    auto pending = std::make_shared<qsizetype>(keys.size());
    auto done = std::make_shared<std::function<void()>>(std::move(onAllDone));
    auto each = std::make_shared<std::function<void(const QString&, const IpcMessage&)>>(
        std::move(onEach));
    const QPointer<QObject> guard(context);

    auto settle = [pending, done, guard]() {
        if (--(*pending) == 0 && guard && *done)
            (*done)();
    };
    auto report = [each, guard](const QString& key, const IpcMessage& reply) {
        if (guard && *each)
            (*each)(key, reply);
    };

    for (const QString& key : keys) {
        if (key.isEmpty()) {
            report(key, {});
            settle();
            continue;
        }
        // A request that never got queued must still settle, or a disconnect in the middle
        // of a batch would leave the completion — and with it the list refresh — hanging.
        if (sendRequest(build(key), [settle, report, key](const IpcMessage& reply) {
                report(key, reply);
                settle();
            }) < 0) {
            report(key, {});
            settle();
        }
    }
}

// -- ed3k readable names and websites ----------------------------------------

int IpcClient::resolveEd3kName(const QString& text, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::ResolveEd3kName);
    msg.append(text);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::openEd3kName(qint64 id, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::OpenEd3kName);
    msg.append(id);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::requestEd3kNames(ResponseCallback callback)
{
    return sendRequest(IpcMessage(IpcMsgType::GetEd3kNames), std::move(callback));
}

int IpcClient::setEd3kPetname(const QString& text, const QString& zone, bool shareable, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::SetEd3kPetname);
    msg.append(text);
    msg.append(zone);
    msg.append(shareable);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::removeEd3kPetname(const QString& text, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::RemoveEd3kPetname);
    msg.append(text);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::unpinEd3kName(const QString& name, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::UnpinEd3kName);
    msg.append(name);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::vouchEd3kName(const QString& name, bool on, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::VouchEd3kName);
    msg.append(name);
    msg.append(on);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::followEd3kNameList(const QString& link, const QString& label, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::FollowEd3kNameList);
    msg.append(link);
    msg.append(label);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::unfollowEd3kNameList(qint64 id, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::UnfollowEd3kNameList);
    msg.append(id);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::moveEd3kNameList(qint64 id, qint64 place, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::MoveEd3kNameList);
    msg.append(id);
    msg.append(place);
    return sendRequest(std::move(msg), std::move(callback));
}

// -- ed3k rooms ----------------------------------------------------------------

void IpcClient::requestEd3kRooms(const QObject* owner, ResponseCallback callback)
{
    sendPoll(owner, IpcMessage(IpcMsgType::GetEd3kRooms), std::move(callback));
}

void IpcClient::requestEd3kDownloads(const QObject* owner, qint64 since, bool allNetworks, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::GetEd3kDownloads);
    msg.append(since);
    msg.append(allNetworks);
    sendPoll(owner, std::move(msg), std::move(callback));
}

int IpcClient::addEd3kDownload(const QString& root, qint64 size, const QString& name, int category, bool paused,
                               ResponseCallback callback, const QString& md4)
{
    IpcMessage msg(IpcMsgType::AddEd3kDownload);
    msg.append(root);
    msg.append(size);
    msg.append(name);
    msg.append(qint64(category));
    msg.append(paused);
    msg.append(md4);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::addEd3kDownloadLink(const QString& link, int category, bool paused, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::AddEd3kDownloadLink);
    msg.append(link);
    msg.append(qint64(category));
    msg.append(paused);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::controlEd3kDownload(const QString& root, int action, qint64 value, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::Ed3kDownloadControl);
    msg.append(root);
    msg.append(qint64(action));
    msg.append(value);
    return sendRequest(std::move(msg), std::move(callback));
}

// -- ed3k sets and live streams --------------------------------------------------

void IpcClient::requestEd3kSets(const QObject* owner, ResponseCallback callback)
{
    sendPoll(owner, IpcMessage(IpcMsgType::GetEd3kSets), std::move(callback));
}

int IpcClient::followEd3kSet(const QString& link, int policy, const std::optional<QStringList>& exts, const QString& dir,
                             ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::FollowEd3kSet);
    msg.append(link);
    msg.append(qint64(policy));
    msg.append(exts ? QCborValue(QCborArray::fromStringList(*exts)) : QCborValue(QCborValue::Null));
    msg.append(dir);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::setEd3kSetFilter(qint64 id, const std::optional<QStringList>& exts, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::SetEd3kSetFilter);
    msg.append(id);
    msg.append(exts ? QCborValue(QCborArray::fromStringList(*exts)) : QCborValue(QCborValue::Null));
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::setEd3kSetFolder(qint64 id, const QString& dir, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::SetEd3kSetFolder);
    msg.append(id);
    msg.append(dir);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::openEd3kFolder(const QString& link, const QByteArray& manifest, const QString& name, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::OpenEd3kFolder);
    msg.append(link);
    msg.append(QCborValue(manifest));
    msg.append(name);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::openEd3kFoundFolder(const QString& root, qint64 size, const QString& name, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::OpenEd3kFolder);
    msg.append(QString());
    msg.append(QCborValue(QByteArray()));
    msg.append(name);
    msg.append(QCborMap{{QStringLiteral("root"), root}, {QStringLiteral("size"), size}});
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::acceptEd3kFolder(qint64 id, const QCborMap& choice, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::AcceptEd3kFolder);
    msg.append(id);
    msg.append(choice);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::requestEd3kSet(qint64 id, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::GetEd3kSet);
    msg.append(id);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::requestEd3kFolderFiles(const QString& root, qint64 size, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::GetEd3kFolderFiles);
    msg.append(root);
    msg.append(size);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::requestEd3kOwnSetFile(const QString& id, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::GetEd3kOwnSetFile);
    msg.append(id);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::unfollowEd3kSet(qint64 id, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::UnfollowEd3kSet);
    msg.append(id);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::setEd3kSetPolicy(qint64 id, int policy, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::SetEd3kSetPolicy);
    msg.append(id);
    msg.append(qint64(policy));
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::setEd3kSetSelection(qint64 id, const QStringList& skipped, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::SetEd3kSetSelection);
    msg.append(id);
    QCborArray paths;
    for (const QString& p : skipped)
        paths.append(p);
    msg.append(paths);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::applyEd3kSetVersion(qint64 id, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::ApplyEd3kSetVersion);
    msg.append(id);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::downloadEd3kSetParts(qint64 id, const QString& author, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::DownloadEd3kSetParts);
    msg.append(id);
    msg.append(author);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::requestEd3kSetSite(const QString& link, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::GetEd3kSetSite);
    msg.append(link);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::watchEd3kLive(const QString& link, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::WatchEd3kLive);
    msg.append(link);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::watchEd3kLiveFile(const QString& root, quint64 size, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::WatchEd3kLiveFile);
    msg.append(root);
    msg.append(static_cast<qint64>(size));
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::leaveEd3kLive(const QString& id, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::LeaveEd3kLive);
    msg.append(id);
    return sendRequest(std::move(msg), std::move(callback));
}

void IpcClient::requestEd3kLive(const QObject* owner, ResponseCallback callback)
{
    sendPoll(owner, IpcMessage(IpcMsgType::GetEd3kLive), std::move(callback));
}

int IpcClient::broadcastEd3kLive(const QString& folder, const QString& title, bool isPrivate, const QString& playlist,
                                 const QString& codecs, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::BroadcastEd3kLive);
    msg.append(folder);
    msg.append(title);
    msg.append(isPrivate);
    msg.append(playlist);
    msg.append(codecs);
    return sendRequest(std::move(msg), std::move(callback));
}

void IpcClient::requestEd3kPaid(const QObject* owner, ResponseCallback callback)
{
    sendPoll(owner, IpcMessage(IpcMsgType::GetEd3kPaid), std::move(callback));
}

int IpcClient::buyEd3kPass(const QString& scope, bool anon, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::BuyEd3kPass);
    msg.append(scope);
    msg.append(anon);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::confirmEd3kPaidAnon(const QString& scope, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::ConfirmEd3kPaidAnon);
    msg.append(scope);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::setEd3kPassReports(bool on, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::SetEd3kPassReports);
    msg.append(on);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::addEd3kPassLink(const QString& link, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::AddEd3kPassLink);
    msg.append(link);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::answerEd3kPaidScopes(const QString& scope, bool use, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::AnswerEd3kPaidScopes);
    msg.append(scope);
    msg.append(use);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::requestEd3kRoomPosts(const QString& room, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::GetEd3kRoomPosts);
    msg.append(room);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::createEd3kRoom(const QString& title, const QString& about, int flags, const QString& nick,
                              ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::CreateEd3kRoom);
    msg.append(title);
    msg.append(about);
    msg.append(qint64(flags));
    msg.append(nick);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::joinEd3kRoom(const QString& link, const QString& nick, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::JoinEd3kRoom);
    msg.append(link);
    msg.append(nick);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::leaveEd3kRoom(const QString& room, bool dropRoomKey, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::LeaveEd3kRoom);
    msg.append(room);
    msg.append(dropRoomKey);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::postEd3kRoom(const QString& room, const QString& text, const QString& replyTo, ResponseCallback callback,
                            bool withoutInfo)
{
    IpcMessage msg(IpcMsgType::PostEd3kRoom);
    msg.append(room);
    msg.append(text);
    msg.append(replyTo);
    msg.append(withoutInfo);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::changeEd3kRoomPost(const QString& room, const QString& target, const QString& text, bool retract,
                                  ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::PostEd3kRoom);
    msg.append(room);
    msg.append(text);
    msg.append(QString());
    msg.append(false);
    msg.append(target);
    msg.append(retract);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::setEd3kRoomNick(const QString& room, const QString& nick, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::SetEd3kRoomNick);
    msg.append(room);
    msg.append(nick);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::setEd3kRoomInfo(const QString& room, const QString& title, const QString& about, int flags,
                               const QStringList& mods, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::SetEd3kRoomInfo);
    msg.append(room);
    msg.append(title);
    msg.append(about);
    msg.append(qint64(flags));
    msg.append(QCborArray::fromStringList(mods));
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::moderateEd3kRoom(const QString& room, int action, const QString& member, qint64 until,
                                ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::ModerateEd3kRoom);
    msg.append(room);
    msg.append(qint64(action));
    msg.append(member);
    msg.append(until);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::importEd3kRoomAdmit(const QString& text, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::ImportEd3kRoomAdmit);
    msg.append(text);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::exportEd3kRoomIdentities(const QStringList& rooms, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::ExportEd3kRoomIdentities);
    msg.append(QCborArray::fromStringList(rooms));
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::muteEd3kRoomMember(const QString& room, const QString& memberId, bool on, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::MuteEd3kRoomMember);
    msg.append(room);
    msg.append(memberId);
    msg.append(on);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::setEd3kRoomLimits(const QString& room, qint64 mediaMax, int keepHours, int keepPosts, bool files,
                                 ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::SetEd3kRoomLimits);
    msg.append(room);
    msg.append(mediaMax);
    msg.append(qint64(keepHours));
    msg.append(qint64(keepPosts));
    msg.append(files);
    return sendRequest(std::move(msg), std::move(callback));
}

void IpcClient::postEd3kRoomMedia(const QString& room, const QString& text, const QString& replyTo, const QByteArray& data,
                                  const QString& name, int width, int height, ResponseCallback callback)
{
    // parts under MaxPayloadSize; the daemon posts at the last one
    constexpr qsizetype kChunk = 4 << 20;
    const QString token = QString::number(QRandomGenerator::global()->generate64(), 16);
    // held by the pending reply only (weak in itself): gone with it, the bytes too
    auto sendPart = std::make_shared<std::function<void(qsizetype)>>();
    *sendPart = [this, self = QPointer<IpcClient>(this), weak = std::weak_ptr(sendPart), room, text, replyTo, data, name,
                 width, height, token, callback](qsizetype offset) {
        const auto sendPart = weak.lock();
        if (!self || !sendPart)
            return;
        IpcMessage msg(IpcMsgType::PostEd3kRoomMedia);
        msg.append(room);
        msg.append(token);
        msg.append(qint64(offset));
        msg.append(qint64(data.size()));
        msg.append(QCborValue(data.mid(offset, kChunk)));
        msg.append(text);
        msg.append(replyTo);
        msg.append(name);
        msg.append(qint64(width));
        msg.append(qint64(height));
        const qsizetype next = offset + kChunk;
        const int seq = sendRequest(std::move(msg), [sendPart, next, callback](const IpcMessage& r) {
            if (r.isValid() && r.fieldBool(0) && r.fieldMap(1).value(QStringLiteral("more")).toBool()) {
                (*sendPart)(next);
                return;
            }
            if (callback)
                callback(r);
        });
        if (seq < 0 && callback)   // not connected: as a dropped link
            QTimer::singleShot(0, this, [callback] { callback(IpcMessage{}); });
    };
    (*sendPart)(0);
}

void IpcClient::getEd3kRoomMedia(const QString& root, std::function<void(bool, const QString&, const QByteArray&)> done)
{
    auto buf = std::make_shared<QByteArray>();
    auto askPart = std::make_shared<std::function<void(qint64)>>();
    *askPart = [this, self = QPointer<IpcClient>(this), weak = std::weak_ptr(askPart), buf, root, done](qint64 offset) {
        const auto askPart = weak.lock();   // held by the pending reply only
        if (!self || !askPart)
            return;
        IpcMessage msg(IpcMsgType::GetEd3kRoomMedia);
        msg.append(root);
        msg.append(offset);
        const int seq = sendRequest(std::move(msg), [askPart, buf, done](const IpcMessage& r) {
            const QCborMap m = r.isValid() && r.fieldBool(0) ? r.fieldMap(1) : QCborMap{};
            const QByteArray part = m.value(QStringLiteral("data")).toByteArray();
            const qint64 size = m.value(QStringLiteral("size")).toInteger();
            if (m.isEmpty() || m.value(QStringLiteral("offset")).toInteger() != buf->size() || (part.isEmpty() && buf->size() < size)) {
                done(false, {}, {});
                return;
            }
            *buf += part;
            if (buf->size() < size) {
                (*askPart)(buf->size());
                return;
            }
            done(true, m.value(QStringLiteral("type")).toString(), *buf);
        });
        if (seq < 0)   // not connected: as a dropped link
            QTimer::singleShot(0, this, [done] { done(false, {}, {}); });
    };
    (*askPart)(0);
}

void IpcClient::requestEd3kRoomDirectory(const QObject* owner, ResponseCallback callback)
{
    sendPoll(owner, IpcMessage(IpcMsgType::GetEd3kRoomDirectory), std::move(callback));
}

int IpcClient::findEd3kRooms(const QString& words, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::FindEd3kRooms);
    msg.append(words);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::askEd3kFriendRooms(ResponseCallback callback)
{
    return sendRequest(IpcMessage(IpcMsgType::AskEd3kFriendRooms), std::move(callback));
}

int IpcClient::setEd3kRoomListed(const QString& room, bool on, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::SetEd3kRoomListed);
    msg.append(room);
    msg.append(on);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::setEd3kRoomRecommended(const QString& room, bool on, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::SetEd3kRoomRecommended);
    msg.append(room);
    msg.append(on);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::browseEd3kNode(const QString& node, const QString& title, const QString& addr, int port)
{
    IpcMessage msg(IpcMsgType::BrowseEd3kNode);
    msg.append(node);
    msg.append(title);
    msg.append(addr);
    msg.append(qint64(port));
    return sendRequest(std::move(msg));
}

int IpcClient::startEd3kPrivateChat(const QString& room, const QString& member, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::Ed3kRoomPrivateChat);
    msg.append(qint64(0));
    msg.append(room);
    msg.append(member);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::acceptEd3kRoomInvite(const QString& id, const QString& nick, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::Ed3kRoomPrivateChat);
    msg.append(qint64(1));
    msg.append(id);
    msg.append(nick);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::declineEd3kRoomInvite(const QString& id, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::Ed3kRoomPrivateChat);
    msg.append(qint64(2));
    msg.append(id);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::fetchEd3kRoomMedia(const QString& room, const QString& root, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::FetchEd3kRoomMedia);
    msg.append(room);
    msg.append(root);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::requestEd3kOwnSets(ResponseCallback callback)
{
    return sendRequest(IpcMessage(IpcMsgType::GetEd3kOwnSets), std::move(callback));
}

int IpcClient::publishEd3kOwnSet(const QString& folder, const QStringList& files, const QString& title, int kind,
                                 const QStringList& exts, ResponseCallback callback, const QCborMap& part)
{
    IpcMessage msg(IpcMsgType::PublishEd3kOwnSet);
    msg.append(folder);
    msg.append(QCborArray::fromStringList(files));
    msg.append(title);
    msg.append(qint64(kind));
    msg.append(QCborArray::fromStringList(exts));
    if (!part.isEmpty())
        msg.append(part);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::setEd3kOwnSetExts(const QString& id, const QStringList& exts, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::Ed3kOwnSetControl);
    msg.append(qint64(5));
    msg.append(id);
    msg.append(QCborArray::fromStringList(exts));
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::controlEd3kOwnSet(int action, const QString& id, const QString& title, ResponseCallback callback)
{
    IpcMessage msg(IpcMsgType::Ed3kOwnSetControl);
    msg.append(qint64(action));
    msg.append(id);
    msg.append(title);
    return sendRequest(std::move(msg), std::move(callback));
}

int IpcClient::requestEd3kOwnSetLink(const QString& id, ResponseCallback callback)
{
    // the answer of a hidden set is a credential: never logged
    IpcMessage msg(IpcMsgType::GetEd3kOwnSetLink);
    msg.append(id);
    return sendRequest(std::move(msg), std::move(callback));
}

// ---------------------------------------------------------------------------
// Private slots
// ---------------------------------------------------------------------------

void IpcClient::onSocketConnected()
{
    // A connected() that outlived its socket being dropped. onSocketError()
    // disconnects before deleting now, so this should be unreachable — it stays
    // because the cost of being wrong here is a null dereference in
    // IpcConnection's constructor rather than a missed reconnect.
    if (!m_socket)
        return;

    // Darwin 27 reports a refused connect as connected(), with no peer. Taken for
    // real, it never raised connectionFailed — so the core was never launched.
    if (m_socket->peerPort() != m_port) {
        failConnect(QStringLiteral("Connection refused"));
        return;
    }

    // Reset backoff on successful TCP connect
    m_reconnectDelayMs = 1000;

    // When connected by hostname, capture the resolved peer address so that
    // isLoopback() checks and handshake encryption decisions work correctly.
    if (!m_hostname.isEmpty() && m_socket)
        m_address = m_socket->peerAddress();

    // TLS for any remote core, and whenever a token goes out: a Docker port
    // forward looks like loopback here but not to the core.
    if (!m_address.isLoopback() || !m_authToken.isEmpty()) {
        QSslConfiguration cfg = m_socket->sslConfiguration();
        cfg.setProtocol(QSsl::TlsV1_2OrLater);
        cfg.setPeerVerifyMode(QSslSocket::VerifyNone);   // self-signed: pinned below
        m_socket->setSslConfiguration(cfg);
        connect(m_socket, &QSslSocket::encrypted, this, &IpcClient::onSocketEncrypted);
        m_socket->startClientEncryption();
        return;
    }
    startSession();
}

void IpcClient::onSocketEncrypted()
{
    if (!m_socket)
        return;
    const QString fp = Ipc::certFingerprint(m_socket->peerCertificate());
    KnownCores& store = m_knownCores ? *m_knownCores : KnownCores::instance();
    const QString key = pinKey();
    switch (store.check(key, fp)) {
    case KnownCores::Check::New:
        store.pin(key, fp);
        logInfo(QStringLiteral("IPC: pinned certificate of %1 (%2)").arg(key, fp));
        break;
    case KnownCores::Check::Match:
        break;
    case KnownCores::Check::Mismatch: {
        // Nothing sent yet, the token included. Stop until the user decides.
        const QString pinned = store.pinned(key);
        logWarning(QStringLiteral("IPC: certificate of %1 changed (pinned %2, got %3) — "
                                  "not connecting")
                       .arg(key, pinned, fp));
        m_pendingFingerprint = fp;
        m_reconnectTimer.stop();
        disconnect(m_socket, nullptr, this, nullptr);
        m_socket->abort();
        m_socket->deleteLater();
        m_socket = nullptr;
        m_refusalText = tr("The core's certificate changed");
        setCoreLink(CoreLink::Refused);
        emit certificateChanged(key, pinned, fp);
        return;
    }
    }
    startSession();
}

void IpcClient::startSession()
{
    // Detach the pre-handoff error handler: IpcConnection owns the socket now
    // and handles errors through its own onErrorOccurred → disconnected signal.
    // Leaving errorOccurred connected would fire both onConnectionLost() AND
    // onSocketError() on any subsequent error, causing spurious reconnect loops.
    disconnect(m_socket, &QAbstractSocket::errorOccurred,
               this, &IpcClient::onSocketError);

    // Hand off socket to IpcConnection
    m_connection = std::make_unique<IpcConnection>(m_socket, this);
    m_socket = nullptr;  // Now owned by IpcConnection

    connect(m_connection.get(), &IpcConnection::messageReceived,
            this, &IpcClient::onMessageReceived);
    connect(m_connection.get(), &IpcConnection::disconnected,
            this, &IpcClient::onConnectionLost);
    // Any byte from the core proves it alive, the pong included or not
    connect(m_connection.get(), &IpcConnection::activity,
            &m_keepaliveTimeoutTimer, &QTimer::stop);
    connect(m_connection.get(), &IpcConnection::dispatchBlocked,
            this, &IpcClient::dispatchBlocked);
    // Of the state pushes waiting to be handled only the newest of a kind matters
    m_connection->setCoalesceIncoming(true);

    m_waitingOnBusyCore = false;
    if (m_coreLink != CoreLink::NotResponding && m_coreLink != CoreLink::Refused)
        setCoreLink(CoreLink::Handshaking);
    performHandshake();
    m_handshakeTimer.start(m_handshakeTimeoutMs);
}

void IpcClient::onMessageReceived(const IpcMessage& msg)
{
    if (thePrefs.enableIpcLog())
        emit ipcLogMessage(
            QStringLiteral("%1 [seq=%2]").arg(argStr(ipcMsgTypeName(msg.type())), argStr(msg.seqId())),
            /*outgoing=*/false);
    if (m_waitingOnBusyCore) {
        // it answers again: the next timeout is judged afresh
        m_waitingOnBusyCore = false;
        if (m_busySince.isValid() && m_busySince.elapsed() >= 1000)
            logInfo(QStringLiteral("Core answers again after a further %1 s").arg(m_busySince.elapsed() / 1000));
        m_busySince.invalidate();
    }

    // Check if this is a handshake response
    if (!m_handshaked && msg.type() == IpcMsgType::HandshakeOk) {
        m_handshakeTimer.stop();
        m_handshaked = true;
        m_keepaliveTimer.start(m_keepaliveIntervalMs);
        m_connectAttempts = 0;
        m_refusalText.clear();
        // Fields 3, 4: the core is still reading its files, and which
        m_loadStage = msg.fieldString(4);
        // Field 5: the core's pid; 0 from an older core
        m_corePid = msg.fieldInt(5);
        // Field 6: the core runs with --autoupdate
        m_coreAutoUpdate = msg.fieldBool(6);
        // Field 7: the core's app version; empty from a core before 0.7.21
        m_coreVersion = msg.fieldString(7);
        // Field 8: its auto-update replaces this GUI too
        m_coreUpdatesGui = msg.fieldBool(8);
        // Field 9: its token, when we run on its machine
        m_toldToken = msg.fieldString(9);
        setCoreLink(msg.fieldBool(3) ? CoreLink::Loading : CoreLink::Ready);
        logInfo(QStringLiteral("IPC handshake complete — daemon version: %1")
                    .arg(msg.fieldString(0)));

        // Only the pushes of lists on screen; a new core starts at all of them
        m_sentMask = -1;
        sendSubscription();

        // Field 2: daemon session token.
        // On token change (GUI restart or daemon restart), reset per-type IDs to 0
        // so the full daemon buffer is replayed. On reconnect within the same GUI
        // session (same token), IDs are kept so only missed events are fetched.
        const QString newToken = msg.fieldString(2);
        if (newToken != m_daemonToken) {
            m_lastLogIds.fill(0);
            m_lastServerMsgId = 0;
            m_daemonToken = newToken;
        }
        // Delay the initial log sync by 500 ms so any brief startup instability
        // has settled before we fetch the buffer. Lines pushed until then are in it.
        m_logsSynced = false;
        QTimer::singleShot(500, this, [this]() {
            if (m_handshaked) {
                requestLogs(m_logChannels);
                requestServerMessages();
            }
        });

        m_restartDeadline = QDeadlineTimer();
        m_startDeadline = QDeadlineTimer();
        emit connected();
        return;
    }

    // The handshake was turned down (wrong or missing token, version). The core
    // closes right after; without this the only trace was a later timeout.
    if (!m_handshaked && msg.type() == IpcMsgType::Error) {
        m_refusalText = msg.fieldString(1);
        logWarning(QStringLiteral("Core refused the connection: %1").arg(m_refusalText));
        setCoreLink(CoreLink::Refused);
        return;
    }

    // Check for response to a pending request
    const int seqId = msg.seqId();
    if (seqId > 0) {
        auto it = m_pendingCallbacks.find(seqId);
        if (it != m_pendingCallbacks.end()) {
            // Taken out of the map and onto the stack *before* it runs. A callback
            // that opens a modal dialog — several do — spins a nested event loop,
            // and the replies that arrive during it re-enter here: an insert can
            // rehash this unordered_map and leave `it` dangling, a clear() on
            // disconnect would destroy the std::function mid-call, and a nested
            // erase of the same seqId would make the erase below a second one.
            ResponseCallback callback = std::move(it->second);
            m_pendingCallbacks.erase(it);
            if (callback)
                callback(msg);
            return;
        }
    }

    // Push event (seqId == 0)
    if (seqId == 0)
        dispatchPushEvent(msg);
}

void IpcClient::onConnectionLost()
{
    if (m_stopping) {
        m_handshakeTimer.stop();
        m_keepaliveTimer.stop();
        m_keepaliveTimeoutTimer.stop();
        m_handshaked = false;
        failPendingRequests();
        setCoreLink(CoreLink::Offline);
        emit coreStopped();
        return;
    }
    m_handshakeTimer.stop();
    m_keepaliveTimer.stop();
    m_keepaliveTimeoutTimer.stop();
    m_handshaked = false;
    m_sharedHashing = 0;
    m_sharedHashFailed = 0;
    m_sharedHashPaused = 0;
    failPendingRequests();
    // The core went away on its own; a timeout or a refusal has set its state already
    if (m_coreLink == CoreLink::Ready || m_coreLink == CoreLink::Loading
        || m_coreLink == CoreLink::Handshaking)
        setCoreLink(m_autoReconnect ? CoreLink::Connecting : CoreLink::Offline);
    emit disconnected();

    scheduleReconnect();
}

void IpcClient::onSocketError()
{
    failConnect(m_socket ? m_socket->errorString() : QStringLiteral("Unknown error"));
}

void IpcClient::attemptReconnect()
{
    if (!m_autoReconnect || m_port == 0)
        return;

    if (!daemonStarting()) {
        const QString display = m_hostname.isEmpty() ? m_address.toString() : m_hostname;
        logInfo(QStringLiteral("Reconnecting to daemon at %1:%2...")
                    .arg(display).arg(m_port));
    }

    beginConnect();
}

// ---------------------------------------------------------------------------
// Private helpers
// ---------------------------------------------------------------------------

void IpcClient::performHandshake()
{
    IpcMessage handshake(IpcMsgType::Handshake, m_nextSeqId++);
    handshake.append(QString::fromLatin1(ProtocolVersion));
    handshake.append(m_authToken);   // "" = none; inside TLS whenever set (onSocketConnected)
    // Fields 2-4: who we are, so the auto-updater can reopen this GUI
    handshake.append(QStringLiteral("gui"));
    handshake.append(QCoreApplication::applicationPid());
    QCborArray relaunch;
    for (const QString& word : relaunchCommand())
        relaunch.append(word);
    handshake.append(relaunch);
    m_connection->sendMessage(handshake);
}

void IpcClient::dispatchPushEvent(const IpcMessage& msg)
{
    switch (msg.type()) {
    case IpcMsgType::PushStatsUpdate:      emit statsUpdated(msg); break;
    case IpcMsgType::PushDownloadUpdate:   emit downloadUpdated(msg); break;
    case IpcMsgType::PushDownloadAdded:    emit downloadAdded(msg); break;
    case IpcMsgType::PushDownloadRemoved:  emit downloadRemoved(msg); break;
    case IpcMsgType::PushNotifierEvent:    emit notifierEvent(msg); break;
    case IpcMsgType::PushServerState:      emit serverStateChanged(msg); break;
    case IpcMsgType::PushServerMessage: {
        // Track the checkpoint here so a live push and a replayed backlog entry
        // advance the same counter — a reconnect must not re-show either.
        if (const qint64 id = msg.fieldInt(0); id > m_lastServerMsgId)
            m_lastServerMsgId = id;
        emit serverMessageReceived(msg);
        break;
    }
    case IpcMsgType::PushSearchResult:     emit searchResultReceived(msg); break;
    case IpcMsgType::PushGlobalSearchProgress: emit globalSearchProgress(msg); break;
    case IpcMsgType::PushSearchState:     emit searchStateChanged(msg); break;
    case IpcMsgType::PushCoreLoading:
        if (m_handshaked) {
            m_loadStage = msg.fieldString(1);
            const CoreLink link = msg.fieldBool(0) ? CoreLink::Loading : CoreLink::Ready;
            if (link == m_coreLink)
                emit coreLinkChanged();   // same state, another stage
            else
                setCoreLink(link);
        }
        break;
    case IpcMsgType::PushCoreStopping:
        emit coreStopping(msg.fieldString(0));
        break;
    case IpcMsgType::PushCoreRestarting:
        expectRestart();
        break;
    case IpcMsgType::PushCoreUpdating:
        expectRestart(UpdateGraceMs);
        emit coreUpdating(msg.fieldString(0), msg.fieldBool(1));
        break;
    case IpcMsgType::PushLogBatch:
        // Before the first sync: the reply brings them too, with the older ones in front
        if (m_logsSynced)
            replayLogEntries(msg.fieldArray(0));
        break;
    case IpcMsgType::PushLogActivity:
        if (m_logsSynced)
            emit logActivity(static_cast<int>(msg.fieldInt(0)));
        break;
    case IpcMsgType::PushIndexerResults:   emit indexerResultsReceived(msg); break;
    case IpcMsgType::PushIndexerProgress:  emit indexerSearchProgress(msg); break;
    case IpcMsgType::PushIndexerSearchDone: emit indexerSearchFinished(msg); break;
    case IpcMsgType::PushIndexerFeedStatus: emit indexerFeedStatus(msg); break;
    case IpcMsgType::PushUsenetQueueItem:  emit usenetItemUpdated(msg); break;
    case IpcMsgType::PushUsenetItemRemoved: emit usenetItemRemoved(msg); break;
    case IpcMsgType::PushUsenetItemFinished: emit usenetItemFinished(msg); break;
    case IpcMsgType::PushUsenetEngineState:
        setUsenetEnginePaused(msg.fieldMap(0).value(QStringLiteral("paused")).toBool());
        break;
    case IpcMsgType::PushTorrentAdded:     emit torrentAdded(msg); break;
    case IpcMsgType::PushTorrentUpdate:    emit torrentUpdated(msg); break;
    case IpcMsgType::PushTorrentRemoved:   emit torrentRemoved(msg); break;
    case IpcMsgType::PushTorrentFinished:  emit torrentFinished(msg); break;
    case IpcMsgType::PushTorrentCreation:  emit torrentCreation(msg.fieldMap(0)); break;
    case IpcMsgType::PushTorrentCreated:   emit torrentCreated(msg.fieldMap(0)); break;
    case IpcMsgType::PushBtStatus:         emit btStatusChanged(msg); break;
    case IpcMsgType::PushEd3kStatus:       emit ed3kStatusChanged(msg); break;
    case IpcMsgType::PushEd3kBootstrapAsk: emit ed3kBootstrapAsk(msg); break;
    case IpcMsgType::PushEd3kFriendsChanged: emit ed3kFriendsChanged(msg); break;
    case IpcMsgType::PushEd3kChatMessage:  emit ed3kChatMessageReceived(msg); break;
    case IpcMsgType::PushEd3kChatSent:     emit ed3kChatSent(msg); break;
    case IpcMsgType::PushEd3kChatFailed:   emit ed3kChatFailed(msg); break;
    case IpcMsgType::PushEd3kFriendRequest: emit ed3kFriendRequestReceived(msg); break;
    case IpcMsgType::PushEd3kChatState:    emit ed3kChatStateReceived(msg); break;
    case IpcMsgType::PushEd3kNameResolved: emit ed3kNameResolved(msg); break;
    case IpcMsgType::PushEd3kNameFailed:   emit ed3kNameFailed(msg); break;
    case IpcMsgType::PushEd3kNamesChanged: emit ed3kNamesChanged(msg); break;
    case IpcMsgType::PushEd3kNameFriendList: emit ed3kNameFriendListOffered(msg); break;
    case IpcMsgType::PushEd3kRoomsChanged: emit ed3kRoomsChanged(msg); break;
    case IpcMsgType::PushEd3kRoomPost:     emit ed3kRoomPost(msg); break;
    case IpcMsgType::PushEd3kRoomPostsRemoved: emit ed3kRoomPostsRemoved(msg); break;
    case IpcMsgType::PushEd3kRoomPresence: emit ed3kRoomPresence(msg); break;
    case IpcMsgType::PushEd3kRoomNotice:   emit ed3kRoomNotice(msg); break;
    case IpcMsgType::PushEd3kRoomMedia:    emit ed3kRoomMedia(msg); break;
    case IpcMsgType::PushEd3kRoomDirectory: emit ed3kRoomDirectoryChanged(msg); break;
    case IpcMsgType::PushEd3kDownloads:    emit ed3kDownloadsChanged(msg); break;
    case IpcMsgType::PushEd3kSetsChanged:  emit ed3kSetsChanged(msg); break;
    case IpcMsgType::PushEd3kSetVersion:   emit ed3kSetVersion(msg); break;
    case IpcMsgType::PushEd3kLiveChanged:  emit ed3kLiveChanged(msg); break;
    case IpcMsgType::PushEd3kHideChanged:  emit ed3kHideChanged(msg); break;
    case IpcMsgType::PushEd3kLiveFileWatched: emit ed3kLiveFileWatched(msg); break;
    case IpcMsgType::PushEd3kPaidChanged:  emit ed3kPaidChanged(msg); break;
    case IpcMsgType::PushEd3kPaidAnonWarn: emit ed3kPaidAnonWarn(msg); break;
    case IpcMsgType::PushEd3kPassArrived:  emit ed3kPassArrived(msg); break;
    case IpcMsgType::PushEd3kPaidScopesWarn: emit ed3kPaidScopesWarn(msg); break;
    case IpcMsgType::PushEd3kSellingChanged: emit ed3kSellingChanged(msg); break;
    case IpcMsgType::PushEd3kSeasonStarted: emit ed3kSeasonStarted(msg); break;
    case IpcMsgType::PushEd3kOwnSetsChanged: emit ed3kOwnSetsChanged(msg); break;
    case IpcMsgType::PushProxyCache:         emit proxyCacheChanged(msg); break;
    case IpcMsgType::PushEd3kSetOffer:     emit ed3kSetOffered(msg); break;
    case IpcMsgType::PushEd3kSitePost:     emit ed3kSitePost(msg); break;
    case IpcMsgType::PushEd3kJoinFiles:    emit ed3kJoinFilesAsked(msg); break;
    case IpcMsgType::PushEd3kStakeClaims:  emit ed3kStakeClaimsChanged(msg); break;
    case IpcMsgType::PushEd3kStakeTx:      emit ed3kStakeTx(msg); break;
    case IpcMsgType::PushEd3kStakeLookup:  emit ed3kStakeLookup(msg); break;
    case IpcMsgType::PushEd3kCredits:      emit ed3kCreditsChanged(msg); break;
    case IpcMsgType::PushEd3kFiltersChanged: emit ed3kFiltersChanged(msg); break;
    case IpcMsgType::PushHosterItem:       emit hosterItemChanged(msg); break;
    case IpcMsgType::PushHosterItemRemoved: emit hosterItemRemoved(msg); break;
    case IpcMsgType::PushHosterPuzzle:     emit hosterPuzzleAsked(msg); break;
    case IpcMsgType::PushHosterLinks:      emit hosterLinksExpanded(msg); break;
    case IpcMsgType::PushHosterAccount:    emit hosterAccountChecked(msg); break;
    case IpcMsgType::PushHosterLinkCheck:  emit hosterLinkChecked(msg); break;
    case IpcMsgType::PushLinkGrabber:      emit linkGrabberChanged(msg); break;
    case IpcMsgType::PushHosterUploads:    emit hosterUploadsChanged(msg); break;
    case IpcMsgType::PushHosterCatalog:    emit hosterCatalogChanged(msg); break;
    case IpcMsgType::PushSharedFileUpdate: emit sharedFileUpdated(msg); break;
    case IpcMsgType::PushSharedFileRemoved: emit sharedFileRemoved(msg); break;
    case IpcMsgType::PushSharedHashing:
        m_sharedHashing = static_cast<int>(msg.fieldInt(0));
        m_sharedHashFailed = static_cast<int>(msg.fieldInt(3));
        m_sharedHashPaused = static_cast<int>(msg.fieldInt(4));
        emit sharedHashingChanged(m_sharedHashing, static_cast<int>(msg.fieldInt(1)), msg.fieldInt(2));
        break;
    case IpcMsgType::PushUploadUpdate:     emit uploadUpdated(msg); break;
    case IpcMsgType::PushKadUpdate:        emit kadUpdated(msg); break;
    case IpcMsgType::PushKadSearchesChanged: emit kadSearchesChanged(msg); break;
    case IpcMsgType::PushKnownClientsChanged: emit knownClientsChanged(msg); break;
    case IpcMsgType::PushCategoriesChanged:   emit categoriesChanged(msg); break;
    case IpcMsgType::PushChatMessage:        emit chatMessageReceived(msg); break;
    case IpcMsgType::PushChatState:          emit chatStateReceived(msg); break;
    case IpcMsgType::PushChatCaptcha:        emit chatCaptchaReceived(msg); break;
    case IpcMsgType::PushChatCaptchaResult:  emit chatCaptchaResultReceived(msg); break;
    case IpcMsgType::PushFriendListChanged:  emit friendListChanged(msg); break;
    case IpcMsgType::PushClientSharedFiles:  emit clientSharedFilesReceived(msg); break;
    case IpcMsgType::PushSearchPreview:      emit searchPreviewReceived(msg); break;
    case IpcMsgType::PushPortMapStatus:      emit portMapStatusChanged(msg); break;
    default: break;
    }
}

void IpcClient::sendSubscription()
{
    if (!m_handshaked || !m_connection)
        return;
    const int mask = subscriptionMask();
    if (mask == m_sentMask)
        return;
    m_sentMask = mask;
    IpcMessage sub(IpcMsgType::Subscribe, m_nextSeqId++);
    sub.append(qint64(mask));
    m_connection->sendMessage(sub);
}

void IpcClient::requestLogs(int channels)
{
    // From the oldest checkpoint of the channels asked for; replayLogEntries() skips what
    // a channel has shown already. 0 (new core or GUI): the whole buffer.
    int64_t fromId = std::numeric_limits<int64_t>::max();
    for (size_t c = 0; c < m_lastLogIds.size(); ++c) {
        if (channels & (1 << c))
            fromId = std::min(fromId, m_lastLogIds[c]);
    }
    IpcMessage req(IpcMsgType::SyncLogs);
    req.append(static_cast<qint64>(fromId));
    req.append(static_cast<qint64>(channels));
    req.append(static_cast<qint64>(m_logChannels));

    sendRequest(std::move(req), [this](const IpcMessage& resp) {
        m_logsSynced = true;
        replayLogEntries(resp.fieldArray(1));
        // Tabs not followed that hold lines never shown
        const QCborArray newest = resp.fieldArray(2);
        int unseen = 0;
        for (size_t c = 0; c < m_lastLogIds.size() && qsizetype(c) < newest.size(); ++c) {
            if (!(m_logChannels & (1 << c)) && newest[qsizetype(c)].toInteger() > m_lastLogIds[c])
                unseen |= 1 << c;
        }
        if (unseen != 0)
            emit logActivity(unseen);
    });
}

void IpcClient::replayLogEntries(const QCborArray& entries)
{
    if (entries.isEmpty())
        return;

    // Bracketed so the log view lays out and repaints once for the lot
    emit logBatchStarted();
    for (int i = 0; i < entries.size(); ++i) {
        const QCborArray entry = entries[i].toArray();
        if (entry.size() < 4)
            continue;

        const qint64 logId   = entry[0].toInteger();
        const QString cat     = entry[1].toString();
        const auto severity   = static_cast<QtMsgType>(entry[2].toInteger());

        // Select per-type checkpoint; skip if already seen for this type
        int64_t& typeId = m_lastLogIds[static_cast<size_t>(Ipc::logChannelOf(cat, severity))];
        if (logId <= typeId)
            continue;   // already displayed
        typeId = logId;

        // Build synthetic PushLogMessage for uniform GUI handling
        IpcMessage synth(IpcMsgType::PushLogMessage, 0);
        synth.append(logId);
        synth.append(cat);
        synth.append(static_cast<qint64>(entry[2].toInteger()));  // severity
        synth.append(entry[3].toString());                       // message
        synth.append(entry.size() >= 5 ? entry[4].toInteger() : qint64(0));
        emit logMessageReceived(synth);
    }
    emit logBatchFinished();
}

void IpcClient::requestServerMessages()
{
    IpcMessage req(IpcMsgType::GetServerMessages);
    req.append(static_cast<qint64>(m_lastServerMsgId));

    sendRequest(std::move(req), [this](const IpcMessage& resp) {
        const QCborArray entries = resp.fieldArray(1);
        for (int i = 0; i < entries.size(); ++i) {
            const QCborArray entry = entries[i].toArray();
            if (entry.size() < 3)
                continue;

            const qint64 id = entry[0].toInteger();
            if (id <= m_lastServerMsgId)
                continue;   // already displayed
            m_lastServerMsgId = id;

            // Replay as a synthetic push so the GUI has a single handling path.
            IpcMessage synth(IpcMsgType::PushServerMessage, 0);
            synth.append(id);
            synth.append(entry[1].toInteger());
            synth.append(entry[2].toString());
            emit serverMessageReceived(synth);
        }
    });
}

void IpcClient::sendKeepalive()
{
    sendRequest(IpcMessage(IpcMsgType::Ping), [this](const IpcMessage&) {
        m_keepaliveTimeoutTimer.stop();
    });
    m_keepaliveTimeoutTimer.start(m_keepaliveTimeoutMs);
}

void IpcClient::scheduleReconnect()
{
    // A changed certificate waits for the user (trustNewCertificate())
    if (!m_autoReconnect || m_reconnectTimer.isActive() || !m_pendingFingerprint.isEmpty())
        return;

    // A core we launched is still loading: ask again shortly, quietly. Backing
    // off here left the window empty for seconds after the port had opened.
    if (daemonStarting()) {
        m_reconnectTimer.start(StartRetryDelayMs);
        return;
    }

    logInfo(QStringLiteral("Will retry in %1s...").arg(m_reconnectDelayMs / 1000));
    m_reconnectTimer.start(m_reconnectDelayMs);

    // Exponential backoff: 1s → 2s → 4s → 8s → 16s → 30s
    m_reconnectDelayMs = std::min(m_reconnectDelayMs * 2, MaxReconnectDelay);
}

void IpcClient::failPendingRequests()
{
    // They used to be dropped: a batch never settled and anything waiting on a reply
    // waited forever. Deferred so no callback runs inside the socket teardown (one may
    // open a dialog), and skipped entirely if this client is destroyed first.
    m_polls.clear();   // their replies will not come; the callbacks fail below
    if (m_pendingCallbacks.empty())
        return;
    using Pending = std::vector<std::pair<int, ResponseCallback>>;
    auto pending = std::make_shared<Pending>(std::make_move_iterator(m_pendingCallbacks.begin()),
                                             std::make_move_iterator(m_pendingCallbacks.end()));
    m_pendingCallbacks = {};
    std::ranges::sort(*pending, {}, &Pending::value_type::first);   // in send order

    QTimer::singleShot(0, this, [pending] {
        for (auto& [seqId, callback] : *pending) {
            if (callback)
                callback(IpcMessage{});
        }
    });
}

void IpcClient::failConnect(const QString& error)
{
    emit connectionFailed(error);

    // Clean up the failed socket so scheduleReconnect starts fresh.
    //
    // Disconnect *before* deleteLater, exactly as resetConnection() does.
    // deleteLater is deferred, so the socket outlives this slot and stays wired
    // to onSocketConnected() — and QAbstractSocket can still emit connected()
    // afterwards from the same fetchConnectionParameters() pass. That reached
    // onSocketConnected() with m_socket already null and crashed in
    // IpcConnection's constructor, which dereferences the socket it is handed.
    if (m_socket) {
        disconnect(m_socket, nullptr, this, nullptr);
        m_socket->deleteLater();
        m_socket = nullptr;
    }

    scheduleReconnect();
}

void IpcClient::resetConnection()
{
    m_handshakeTimer.stop();
    m_keepaliveTimer.stop();
    m_keepaliveTimeoutTimer.stop();
    m_handshaked = false;
    m_sharedHashing = 0;
    m_sharedHashFailed = 0;
    m_sharedHashPaused = 0;
    failPendingRequests();

    dropConnection();
    if (m_socket) {
        disconnect(m_socket, nullptr, this, nullptr);
        m_socket->deleteLater();
        m_socket = nullptr;
    }
}

bool IpcClient::awaitShutdownAck(QTcpSocket* sock, int seqId)
{
    constexpr int kAckTimeoutMs = 3000;
    // Read here, not through IpcConnection: its handlers must not run during quit
    disconnect(sock, nullptr, m_connection.get(), nullptr);

    QByteArray buffer;
    const QDeadlineTimer deadline(kAckTimeoutMs);
    while (sock->state() == QAbstractSocket::ConnectedState) {
        if (sock->bytesAvailable() <= 0
            && !sock->waitForReadyRead(static_cast<int>(deadline.remainingTime())))
            break;
        buffer.append(sock->readAll());
        while (auto frame = Ipc::tryDecodeFrame(buffer)) {
            buffer.remove(0, frame->bytesConsumed);
            const IpcMessage reply(std::move(frame->message));
            if (reply.seqId() == seqId
                && (reply.type() == IpcMsgType::Result || reply.type() == IpcMsgType::Error))
                return true;
        }
        if (deadline.hasExpired())
            return false;
    }
    // Hung up: it read the request and is on its way down
    return sock->state() != QAbstractSocket::ConnectedState;
}

void IpcClient::dropConnection()
{
    if (!m_connection)
        return;
    // Disconnect all signals before closing so that close() → disconnectFromHost()
    // does not cascade into onConnectionLost() → scheduleReconnect() while we are
    // already inside attemptReconnect(), which would queue a second reconnect on
    // top of the one being set up right now.
    disconnect(m_connection.get(), nullptr, this, nullptr);
    m_connection->close();
    // Not destroyed here: a quit while a prompt opened by a message handler is up
    // arrives with this socket's readyRead still on the stack below the prompt.
    // Stays our child, so it goes with us if the loop never turns again.
    m_connection.release()->deleteLater();
}

void IpcClient::beginConnect()
{
    resetConnection();

    ++m_connectAttempts;
    // NotResponding and Refused stay up until a handshake goes through: the retry
    // in between is not news, and flipping back to "Connecting" would hide them.
    if (m_coreLink != CoreLink::NotResponding && m_coreLink != CoreLink::Refused)
        setCoreLink(daemonStarting() ? CoreLink::Starting : CoreLink::Connecting);
    else
        emit coreLinkChanged();   // the attempt count moved

    m_socket = new QSslSocket(this);

    connect(m_socket, &QTcpSocket::connected,
            this, &IpcClient::onSocketConnected);
    connect(m_socket, &QAbstractSocket::errorOccurred,
            this, &IpcClient::onSocketError);

    if (m_hostname.isEmpty())
        m_socket->connectToHost(m_address, m_port);
    else
        m_socket->connectToHost(m_hostname, m_port);
}

QString IpcClient::pinKey() const
{
    return KnownCores::key(m_hostname.isEmpty() ? m_address.toString() : m_hostname, m_port);
}

void IpcClient::setCoreLink(CoreLink link)
{
    if (link == m_coreLink)
        return;
    m_coreLink = link;
    if (link != CoreLink::Loading)
        m_loadStage.clear();
    emit coreLinkChanged();
}

bool IpcClient::peerStillTalking() const
{
    return m_connection && m_connection->isConnected() && m_connection->hasPendingInput();
}

bool IpcClient::waitOnBusyCore(bool handshake)
{
    // Remote: a silent link may be a dead path, and only a reconnect finds out.
    // Locally a core that is gone resets the socket at once.
    if (!m_connection || !m_connection->isConnected() || !m_address.isLoopback())
        return false;
    // Handshake: a core we launched or restarted (its load stages block the loop
    // for seconds with a large share). Keepalive: a core that said it is loading.
    const bool loading = handshake ? daemonStarting() || daemonRestarting()
                                   : m_coreLink == CoreLink::Loading;
    if (!m_waitingOnBusyCore) {
        m_waitingOnBusyCore = true;
        m_busyLoading = loading;   // a load stage outlives the start grace (#24, #40)
        m_busySince.start();
        if (loading)
            logInfo(handshake ? QStringLiteral("Core is busy starting up, still waiting for its answer")
                              : QStringLiteral("Core is busy loading its files, still waiting for its answer"));
        else
            logWarning(QStringLiteral("Core has not answered for %1 s, its connection is still open — waiting")
                           .arg((handshake ? m_handshakeTimeoutMs : m_keepaliveTimeoutMs) / 1000));
        return true;
    }
    if (loading || m_busyLoading)
        return true;
    // Any other silence: its loop is held by some work (#200). A new connection
    // queues behind the same work and refetches every list on top of it. Bounded:
    // only a reconnect gets past a link wedged on its own.
    const int timeoutMs = handshake ? m_handshakeTimeoutMs : m_keepaliveTimeoutMs;
    return m_busySince.elapsed() < qint64(timeoutMs) * BusyCoreWaitFactor;
}

QStringList IpcClient::relaunchCommand()
{
    // --after-update: the core is still starting then, the GUI must not start a second one
    QStringList args{QStringLiteral("--after-update")};
    if (const QString dir = AppConfig::configDirOverride(); !dir.isEmpty())
        args << QStringLiteral("--config") << QDir(dir).absolutePath();
    const QString appDir = QCoreApplication::applicationDirPath();
#ifdef Q_OS_MACOS
    // <X>.app/Contents/MacOS: reopen the bundle so it is a proper app launch
    const QString bundle = QDir::cleanPath(appDir + QStringLiteral("/../.."));
    if (bundle.endsWith(QStringLiteral(".app"))) {
        return QStringList{QStringLiteral("/usr/bin/open"), QStringLiteral("-a"), bundle,
                           QStringLiteral("--args")} + args;
    }
#endif
#ifdef Q_OS_WIN
    const QString exe = appDir + QStringLiteral("/emuleqt.exe");
#else
    // Linux bundle: the launcher next to emuleqt.bin
    const QString exe = appDir + QStringLiteral("/emuleqt");
#endif
    return QStringList{QDir::toNativeSeparators(exe)} + args;
}

void IpcClient::expectRestart(int graceMs)
{
    m_restartDeadline = QDeadlineTimer(graceMs);
}

} // namespace eMule
