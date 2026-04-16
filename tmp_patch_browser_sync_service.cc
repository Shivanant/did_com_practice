// Copyright 2025 Ajna Network
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "AjnaCore/services/wallet/browser_sync_service.h"

#include <algorithm>
#include <array>
#include <set>
#include <string_view>
#include <utility>

#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/logging.h"
#include "base/no_destructor.h"
#include "base/strings/string_util.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/utf_string_conversions.h"
#include "base/time/time.h"
#include "base/uuid.h"
#include "chrome/browser/bookmarks/bookmark_model_factory.h"
#include "chrome/browser/extensions/api/management/chrome_management_api_delegate.h"
#include "chrome/browser/history/history_service_factory.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/reading_list/reading_list_model_factory.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface_iterator.h"
#include "chrome/browser/ui/browser_window/public/global_browser_collection.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "chrome/common/pref_names.h"
#include "components/bookmarks/browser/bookmark_model.h"
#include "components/bookmarks/browser/bookmark_node.h"
#include "components/history/core/browser/history_service.h"
#include "components/reading_list/core/reading_list_model.h"
#include "components/prefs/pref_service.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/web_contents.h"
#include "extensions/browser/disable_reason.h"
#include "extensions/browser/extension_registry.h"
#include "extensions/common/extension.h"
#include "ui/base/window_open_disposition.h"

namespace ajna_wallet {

namespace {

constexpr base::TimeDelta kDebounceDuration = base::Milliseconds(500);

// Pref keys for P2P sync settings.
constexpr char kPrefSyncEnabled[] = "ajna.p2p_sync.enabled";
constexpr char kPrefSyncDeviceName[] = "ajna.p2p_sync.device_name";
constexpr char kPrefSyncEnabledTypes[] = "ajna.p2p_sync.enabled_types";
constexpr char kPrefSyncLocalSequence[] = "ajna.p2p_sync.local_sequence";
constexpr base::TimeDelta kPendingPartnerRequestRetryDelay =
    base::Milliseconds(500);
constexpr int kRecentHistorySyncDays = 30;
constexpr int kRecentHistoryMaxEntries = 500;

const std::array<const char*, 4>& GetTrackedSettingPrefs() {
  static constexpr std::array<const char*, 4> kPrefs = {
      prefs::kHomePage,
      prefs::kHomePageIsNewTabPage,
      prefs::kShowHomeButton,
      prefs::kPromptForDownload,
  };
  return kPrefs;
}

bool IsUsableConnectionStateForPartnerRequest(const std::string& state) {
  const std::string normalized = base::ToLowerASCII(state);
  return normalized == "responded" || normalized == "responsesent" ||
         normalized == "complete" || normalized == "completed" ||
         normalized == "active";
}

bool IsCompletedSyncConnectionState(const std::string& state) {
  const std::string normalized = base::ToLowerASCII(state);
  return normalized == "complete" || normalized == "completed" ||
         normalized == "active";
}

std::string GetSyncConnectionDisplayName(const ConnectionInfo& connection) {
  if (!connection.their_label.empty() &&
      connection.their_label != "BWN Messages" &&
      connection.their_label != "BWN Wallet") {
    return connection.their_label;
  }

  return SyncBridgeManager::kSyncInvitationLabel;
}

std::string GetDefaultSyncTypesJson() {
  base::Value::List sync_types;
  sync_types.Append("Bookmarks");
  sync_types.Append("History");
  sync_types.Append("OpenTabs");
  sync_types.Append("ReadingList");
  sync_types.Append("Settings");

  std::string json;
  base::JSONWriter::Write(base::Value(std::move(sync_types)), &json);
  return json;
}

std::string GetConfiguredSyncTypesJson(PrefService* prefs) {
  if (!prefs) {
    return GetDefaultSyncTypesJson();
  }

  const std::string configured = prefs->GetString(kPrefSyncEnabledTypes);
  auto parsed = base::JSONReader::Read(configured, base::JSON_PARSE_RFC);
  if (!parsed || !parsed->is_list()) {
    return GetDefaultSyncTypesJson();
  }

  std::string json;
  base::JSONWriter::Write(std::move(*parsed), &json);
  return json.empty() ? GetDefaultSyncTypesJson() : json;
}

std::string GuessSyncConnectionDeviceType(const ConnectionInfo& connection) {
  const std::string label = base::ToLowerASCII(connection.their_label);
  if (label.find("android") != std::string::npos ||
      label.find("phone") != std::string::npos ||
      label.find("pixel") != std::string::npos) {
    return "android";
  }

  if (label.find("iphone") != std::string::npos ||
      label.find("ipad") != std::string::npos ||
      label.find("ios") != std::string::npos) {
    return "ios";
  }

  return "desktop";
}

std::set<std::string> ExtractSyncPartnerIds(
    const std::optional<std::string>& partners_json) {
  std::set<std::string> ids;
  if (!partners_json) {
    return ids;
  }

  auto parsed = base::JSONReader::Read(*partners_json, base::JSON_PARSE_RFC);
  if (!parsed || !parsed->is_list()) {
    return ids;
  }

  for (const auto& item : parsed->GetList()) {
    if (!item.is_dict()) {
      continue;
    }

    if (const std::string* connection_id =
            item.GetDict().FindString("connection_id")) {
      ids.insert(*connection_id);
    }
  }

  return ids;
}

bool IsShortSyncEventName(std::string_view event_type) {
  return event_type == "partner_request" ||
         event_type == "partner_accepted" ||
         event_type == "request_received" ||
         event_type == "push_received";
}

std::string NormalizeSyncEventType(std::string_view event_type) {
  if (event_type == "partner_request") {
    return "sync.partner_request";
  }
  if (event_type == "partner_accepted") {
    return "sync.partner_accepted";
  }
  if (event_type == "request_received") {
    return "sync.request_received";
  }
  if (event_type == "push_received") {
    return "sync.push_received";
  }

  return std::string(event_type);
}

bool HasRequestedDataType(const std::vector<std::string>& requested_types,
                          std::string_view data_type) {
  return std::find(requested_types.begin(), requested_types.end(),
                   std::string(data_type)) != requested_types.end();
}

void AppendSerializedChanges(base::Value::List* destination,
                             const std::string& serialized_changes) {
  if (!destination || serialized_changes.empty() || serialized_changes == "[]") {
    return;
  }

  auto parsed = base::JSONReader::Read(serialized_changes, base::JSON_PARSE_RFC);
  if (!parsed) {
    return;
  }

  if (parsed->is_list()) {
    for (auto& item : parsed->GetList()) {
      destination->Append(std::move(item));
    }
    return;
  }

  if (parsed->is_dict()) {
    destination->Append(std::move(*parsed));
  }
}

base::Value::Dict MakeSyncChange(const std::string& data_type,
                                 const std::string& operation,
                                 const std::string& entity_id,
                                 base::Value::Dict payload,
                                 const std::string& device_did,
                                 uint64_t* local_sequence,
                                 base::Time timestamp = base::Time::Now()) {
  base::Value::Dict change;
  change.Set("id", base::Uuid::GenerateRandomV4().AsLowercaseString());
  change.Set("data_type", data_type);
  change.Set("operation", operation);
  change.Set("entity_id", entity_id);
  change.Set("payload", std::move(payload));
  change.Set("timestamp_ms",
             base::NumberToString(timestamp.InMillisecondsSinceUnixEpoch()));
  change.Set("device_did", device_did);
  change.Set("sequence", base::NumberToString(++(*local_sequence)));
  return change;
}

void AppendBookmarkSubtreeChanges(const bookmarks::BookmarkNode* parent,
                                  base::Value::List* changes,
                                  const std::string& device_did,
                                  uint64_t* local_sequence) {
  if (!parent || !changes || !local_sequence) {
    return;
  }

  for (size_t index = 0; index < parent->children().size(); ++index) {
    const bookmarks::BookmarkNode* child = parent->children()[index].get();
    if (!child) {
      continue;
    }

    if (child->is_url()) {
      base::Value::Dict payload;
      payload.Set("title", base::UTF16ToUTF8(child->GetTitle()));
      payload.Set("url", child->url().spec());
      payload.Set("parent_id", parent->uuid().AsLowercaseString());
      payload.Set("index", static_cast<int>(index));
      changes->Append(MakeSyncChange(
          "Bookmarks", "Create", child->uuid().AsLowercaseString(),
          std::move(payload), device_did, local_sequence));
      continue;
    }

    AppendBookmarkSubtreeChanges(child, changes, device_did, local_sequence);
  }
}

const bookmarks::BookmarkNode* ResolveBookmarkParentForSync(
    bookmarks::BookmarkModel* bookmark_model,
    const base::Value::Dict& payload_dict) {
  if (!bookmark_model) {
    return nullptr;
  }

  if (const std::string* parent_id = payload_dict.FindString("parent_id")) {
    const base::Uuid parsed_parent = base::Uuid::ParseLowercase(*parent_id);
    if (parsed_parent.is_valid()) {
      const bookmarks::BookmarkNode* parent = bookmark_model->GetNodeByUuid(
          parsed_parent,
          bookmarks::BookmarkModel::NodeTypeForUuidLookup::kLocalOrSyncableNodes);
      if (parent && parent->is_folder()) {
        return parent;
      }
    }
  }

  if (const bookmarks::BookmarkPermanentNode* other =
          bookmark_model->other_node()) {
    return other;
  }
  return bookmark_model->bookmark_bar_node();
}

bool BookmarkAlreadyExists(bookmarks::BookmarkModel* bookmark_model,
                           const GURL& url,
                           std::string_view title) {
  if (!bookmark_model || !url.is_valid()) {
    return false;
  }

  const auto nodes = bookmark_model->GetNodesByURL(url);
  return std::any_of(nodes.begin(), nodes.end(), [&](const auto& node) {
    return node && base::UTF16ToUTF8(node->GetTitle()) == title;
  });
}

BrowserWindowInterface* FindProfileBrowserWindow(Profile* profile) {
  if (!profile) {
    return nullptr;
  }

  for (BrowserWindowInterface* browser : GetAllBrowserWindowInterfaces()) {
    if (browser && browser->GetProfile() == profile) {
      return browser;
    }
  }

  return nullptr;
}

bool ProfileHasOpenTab(Profile* profile, const GURL& url) {
  if (!profile || !url.is_valid()) {
    return false;
  }

  for (BrowserWindowInterface* browser : GetAllBrowserWindowInterfaces()) {
    if (!browser || browser->GetProfile() != profile ||
        !browser->GetTabStripModel()) {
      continue;
    }

    TabStripModel* tab_strip_model = browser->GetTabStripModel();
    for (int index = 0; index < tab_strip_model->count(); ++index) {
      content::WebContents* web_contents =
          tab_strip_model->GetWebContentsAt(index);
      if (!web_contents) {
        continue;
      }

      const GURL current_url = web_contents->GetVisibleURL().is_valid()
                                   ? web_contents->GetVisibleURL()
                                   : web_contents->GetLastCommittedURL();
      if (current_url == url) {
        return true;
      }
    }
  }

  return false;
}

}  // namespace

SyncPartner::SyncPartner() = default;
SyncPartner::SyncPartner(const SyncPartner&) = default;
SyncPartner& SyncPartner::operator=(const SyncPartner&) = default;
SyncPartner::SyncPartner(SyncPartner&&) = default;
SyncPartner& SyncPartner::operator=(SyncPartner&&) = default;
SyncPartner::~SyncPartner() = default;

PendingPartnerRequest::PendingPartnerRequest() = default;
PendingPartnerRequest::PendingPartnerRequest(const PendingPartnerRequest&) = default;
PendingPartnerRequest& PendingPartnerRequest::operator=(const PendingPartnerRequest&) = default;
PendingPartnerRequest::PendingPartnerRequest(PendingPartnerRequest&&) = default;
PendingPartnerRequest& PendingPartnerRequest::operator=(PendingPartnerRequest&&) = default;
PendingPartnerRequest::~PendingPartnerRequest() = default;

// =============================================================================
// Singleton
// =============================================================================

// static
std::map<Profile*, std::unique_ptr<BrowserSyncService>>&
BrowserSyncService::GetMap() {
  static base::NoDestructor<
      std::map<Profile*, std::unique_ptr<BrowserSyncService>>>
      map;
  return *map;
}

// static
BrowserSyncService* BrowserSyncService::GetForProfile(Profile* profile) {
  DCHECK(profile);
  auto& map = GetMap();
  auto it = map.find(profile);
  if (it != map.end()) {
    return it->second.get();
  }

  auto service = base::WrapUnique(new BrowserSyncService(profile));
  auto* ptr = service.get();
  map[profile] = std::move(service);

  // Register as observer of SyncBridgeManager (backed by the messages agent).
  auto* sync_manager = SyncBridgeManager::GetForProfile(profile);
  if (!sync_manager) {
    LOG(ERROR) << "[BrowserSyncService] SyncBridgeManager unavailable";
    return ptr;
  }
  sync_manager->AddObserver(ptr);
  sync_manager->EnsureInitialized();

  return ptr;
}

// static
BrowserSyncService* BrowserSyncService::FindForProfile(Profile* profile) {
  if (!profile) {
    return nullptr;
  }
  auto& map = GetMap();
  auto it = map.find(profile);
  if (it == map.end()) {
    return nullptr;
  }
  return it->second.get();
}

// static
void BrowserSyncService::DestroyAll() {
  GetMap().clear();
}

BrowserSyncService::BrowserSyncService(Profile* profile)
    : profile_(profile) {
  if (profile_) {
    profile_observation_.Observe(profile_);
  }
}

BrowserSyncService::~BrowserSyncService() {
  ShutdownForProfile();
  observers_.Clear();
}

// =============================================================================
// SyncBridgeManager::Observer
// =============================================================================

void BrowserSyncService::OnBridgeReady() {
  if (shutting_down_) {
    return;
  }
  LOG(INFO) << "[BrowserSyncService] Sync bridge ready, initializing sync";
  Initialize();
}

void BrowserSyncService::OnBridgeError(const std::string& error) {
  if (shutting_down_) {
    return;
  }
  LOG(ERROR) << "[BrowserSyncService] Sync bridge error: " << error;
}

void BrowserSyncService::OnAgentEvent(const std::string& event_type,
                                      const std::string& event_json) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (shutting_down_) {
    return;
  }

  const bool is_sync_event =
      base::StartsWith(event_type, "sync.", base::CompareCase::SENSITIVE) ||
      IsShortSyncEventName(event_type);
  const bool is_connection_event =
      event_type == "connection.state_changed" || event_type == "state_changed";
  if (!is_sync_event && !is_connection_event) {
    return;
  }

  OnSyncEvent(event_type, event_json);
}

void BrowserSyncService::OnSyncConnectionsChanged() {
  if (shutting_down_) {
    return;
  }

  if (initialized_) {
    ReconcilePersistedSyncPartners();
  }

  for (auto& observer : observers_) {
    observer.OnSyncStateChanged(initialized_);
  }
}

// =============================================================================
// Initialization
// =============================================================================

void BrowserSyncService::Initialize() {
  if (initialized_ || shutting_down_) {
    return;
  }

  auto* bridge = GetSyncBridge();
  if (!bridge) {
    LOG(WARNING) << "[BrowserSyncService] No sync bridge available";
    return;
  }

  // Initialize the browser sync module in the Rust agent.
  if (!bridge->InitBrowserSync()) {
    LOG(ERROR) << "[BrowserSyncService] Failed to init browser sync: "
               << bridge->GetLastError();
    return;
  }

  // Get the local device DID for change entries.
  // Use the agent's DIDComm DID from the shared messages-backed bridge.
  device_did_ = bridge->GetAgentDid();
  if (device_did_.empty()) {
    // Fallback: use device name from prefs as device identifier.
    device_did_ = profile_->GetPrefs()->GetString("ajna.p2p_sync.device_name");
    if (device_did_.empty()) {
      device_did_ = "ajna-browser-desktop";
    }
    LOG(INFO) << "[BrowserSyncService] Using fallback device identifier: "
              << device_did_;
  } else {
    LOG(INFO) << "[BrowserSyncService] Device DID: " << device_did_;
  }

  // Restore local sequence from prefs (registered as Int64Pref).
  local_sequence_ = static_cast<uint64_t>(
      profile_->GetPrefs()->GetInt64(kPrefSyncLocalSequence));

  // Subscribe to BookmarkModel changes.
  auto* bookmark_model =
      BookmarkModelFactory::GetForBrowserContext(profile_);
  if (bookmark_model && !bookmark_model_observation_.IsObserving()) {
    bookmark_model_observation_.Observe(bookmark_model);
    LOG(INFO) << "[BrowserSyncService] Observing BookmarkModel";
  }

  // Subscribe to HistoryService changes.
  auto* history = HistoryServiceFactory::GetForProfile(
      profile_, ServiceAccessType::EXPLICIT_ACCESS);
  if (history && !history_service_observation_.IsObserving()) {
    history_service_observation_.Observe(history);
    LOG(INFO) << "[BrowserSyncService] Observing HistoryService";
  }

  auto* reading_list_model =
      ReadingListModelFactory::GetForBrowserContext(profile_);
  if (reading_list_model && !reading_list_model_observation_.IsObserving()) {
    reading_list_model_observation_.Observe(reading_list_model);
    LOG(INFO) << "[BrowserSyncService] Observing ReadingListModel";
  }

  auto* extension_registry = extensions::ExtensionRegistry::Get(profile_);
  if (extension_registry && !extension_registry_observation_.IsObserving()) {
    extension_registry_observation_.Observe(extension_registry);
    LOG(INFO) << "[BrowserSyncService] Observing ExtensionRegistry";
  }

  if (!browser_collection_observation_.IsObserving()) {
    if (auto* browser_collection = GlobalBrowserCollection::GetInstance()) {
      browser_collection_observation_.Observe(browser_collection);
    }
    ObserveExistingBrowsers();
    LOG(INFO)
        << "[BrowserSyncService] Observing browser collection/TabStripModel";
  }

  pref_change_registrar_.Init(profile_->GetPrefs());
  for (const char* pref_name : GetTrackedSettingPrefs()) {
    pref_change_registrar_.Add(
        pref_name,
        base::BindRepeating(&BrowserSyncService::OnTrackedSettingChanged,
                            weak_factory_.GetWeakPtr()));
  }

  initialized_ = true;
  ReconcilePersistedSyncPartners();
  LOG(INFO) << "[BrowserSyncService] Initialization complete";

  // Notify observers that sync is ready ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â the UI retries invitation creation.
  for (auto& obs : observers_) {
    obs.OnSyncStateChanged(true);
  }
}

WalletFFIBridge* BrowserSyncService::GetSyncBridge() {
  if (shutting_down_ || !profile_) {
    return nullptr;
  }
  auto* sync_manager = SyncBridgeManager::FindForProfile(profile_);
  if (!sync_manager) {
    return nullptr;
  }
  return sync_manager->GetBridgeIfReady();
}

// =============================================================================
// Partner Management
// =============================================================================

void BrowserSyncService::SendPartnerRequest(
    const std::string& connection_id,
    const std::string& device_name,
    const std::string& device_type) {
  auto* bridge = GetSyncBridge();
  if (!bridge) {
    LOG(ERROR) << "[BrowserSyncService] Cannot send partner request: "
                  "sync bridge not ready";
    return;
  }

  if (!IsConnectionReadyForPartnerRequest(bridge, connection_id)) {
    SyncPartner pending_request;
    pending_request.connection_id = connection_id;
    pending_request.device_name = device_name;
    pending_request.device_type = device_type;
    pending_outgoing_partner_requests_[connection_id] =
        std::move(pending_request);
    SchedulePendingPartnerRequestFlush();
    LOG(INFO) << "[BrowserSyncService] Queued partner request until "
                 "connection completes: "
              << connection_id;
    return;
  }

  if (!SendPartnerRequestNow(bridge, connection_id, device_name, device_type)) {
    const std::string error = bridge->GetLastError();
    if (error.find("Connection not yet completed") != std::string::npos ||
        error.find("their_did is missing") != std::string::npos) {
      SyncPartner pending_request;
      pending_request.connection_id = connection_id;
      pending_request.device_name = device_name;
      pending_request.device_type = device_type;
      pending_outgoing_partner_requests_[connection_id] =
          std::move(pending_request);
      SchedulePendingPartnerRequestFlush();
      LOG(INFO) << "[BrowserSyncService] Re-queued partner request for "
                   "connection: "
                << connection_id;
      return;
    }
    LOG(ERROR) << "[BrowserSyncService] Failed to send partner request: "
               << error;
  }
}

void BrowserSyncService::AcceptPartnerRequest(
    const std::string& connection_id) {
  auto* bridge = GetSyncBridge();
  if (!bridge) {
    return;
  }

  std::string device_name;
  std::string device_type;
  auto pending_request = std::find_if(
      pending_requests_.begin(), pending_requests_.end(),
      [&](const PendingPartnerRequest& request) {
        return request.connection_id == connection_id;
      });
  if (pending_request != pending_requests_.end()) {
    device_name = pending_request->device_name;
    device_type = pending_request->device_type;
  }

  std::optional<ConnectionInfo> connection =
      FindPersistedSyncConnection(connection_id);
  if (connection) {
    if (device_name.empty()) {
      device_name = GetSyncConnectionDisplayName(*connection);
    }
    if (device_type.empty()) {
      device_type = GuessSyncConnectionDeviceType(*connection);
    }
  }

  if (device_name.empty()) {
    device_name = SyncBridgeManager::kSyncInvitationLabel;
  }

  if (device_type.empty()) {
    device_type = "desktop";
  }

  const std::string enabled_types =
      GetConfiguredSyncTypesJson(profile_ ? profile_->GetPrefs() : nullptr);

  auto result = bridge->SyncMarkPartner(connection_id, device_name,
                                        device_type, enabled_types);
  if (result) {
    LOG(INFO) << "[BrowserSyncService] Accepted partner: " << connection_id;

    std::erase_if(pending_requests_, [&](const PendingPartnerRequest& r) {
      return r.connection_id == connection_id;
    });

    SyncPartner partner;
    partner.connection_id = connection_id;
    partner.device_name = device_name;
    partner.device_type = device_type;
    for (auto& obs : observers_) {
      obs.OnSyncPartnerAdded(partner);
    }

    bridge->SyncRequestFull(connection_id, enabled_types);
  } else {
    LOG(ERROR) << "[BrowserSyncService] Failed to accept partner: "
               << bridge->GetLastError();
  }
}

void BrowserSyncService::DeclinePartnerRequest(
    const std::string& connection_id) {
  std::erase_if(pending_requests_, [&](const PendingPartnerRequest& r) {
    return r.connection_id == connection_id;
  });
  LOG(INFO) << "[BrowserSyncService] Declined partner request from "
            << connection_id;
}

void BrowserSyncService::RemoveSyncPartner(
    const std::string& connection_id) {
  auto* bridge = GetSyncBridge();
  if (!bridge) {
    return;
  }

  auto* sync_manager = SyncBridgeManager::FindForProfile(profile_);

  if (bridge->SyncRemovePartner(connection_id)) {
    if (sync_manager) {
      sync_manager->ForgetSyncConnection(connection_id);
    }
    LOG(INFO) << "[BrowserSyncService] Removed partner: " << connection_id;
    for (auto& obs : observers_) {
      obs.OnSyncPartnerRemoved(connection_id);
    }
    return;
  }

  if (sync_manager && sync_manager->IsSyncConnection(connection_id)) {
    sync_manager->ForgetSyncConnection(connection_id);
    LOG(INFO) << "[BrowserSyncService] Removed sync-scoped connection: "
              << connection_id;
    for (auto& obs : observers_) {
      obs.OnSyncPartnerRemoved(connection_id);
    }
    return;
  }

  LOG(ERROR) << "[BrowserSyncService] Failed to remove partner: "
             << bridge->GetLastError();
}

std::vector<SyncPartner> BrowserSyncService::GetSyncPartners() {
  std::vector<SyncPartner> partners;
  std::set<std::string> partner_ids;

  if (auto* bridge = GetSyncBridge()) {
    if (auto json = bridge->SyncGetPartners()) {
      auto parsed = base::JSONReader::Read(*json, base::JSON_PARSE_RFC);
      if (parsed && parsed->is_list()) {
        for (const auto& item : parsed->GetList()) {
          if (!item.is_dict()) {
            continue;
          }
          const auto& dict = item.GetDict();
          SyncPartner partner;
          if (auto* v = dict.FindString("connection_id")) {
            partner.connection_id = *v;
          }
          if (auto* v = dict.FindString("device_name")) {
            partner.device_name = *v;
          }
          if (partner.device_name.empty()) {
            if (auto* v = dict.FindString("label")) {
              partner.device_name = *v;
            }
          }
          if (auto* v = dict.FindString("device_type")) {
            partner.device_type = *v;
          }
          if (auto* v = dict.FindString("paired_at")) {
            partner.paired_at = *v;
          }
          if (!partner.connection_id.empty()) {
            partner_ids.insert(partner.connection_id);
          }
          partners.push_back(std::move(partner));
        }
      }
    }
  }

  auto* sync_manager = SyncBridgeManager::FindForProfile(profile_);
  if (!sync_manager) {
    return partners;
  }

  for (const auto& connection : sync_manager->GetSyncConnections()) {
    if (partner_ids.contains(connection.id) ||
        !IsCompletedSyncConnectionState(connection.state)) {
      continue;
    }

    SyncPartner partner;
    partner.connection_id = connection.id;
    partner.device_name = GetSyncConnectionDisplayName(connection);
    partner.device_type = GuessSyncConnectionDeviceType(connection);
    partner.paired_at = connection.created_at;
    partners.push_back(std::move(partner));
  }

  return partners;
}

std::vector<PendingPartnerRequest>
BrowserSyncService::GetPendingPartnerRequests() const {
  return pending_requests_;
}

// =============================================================================
// Data Type Toggles
// =============================================================================

void BrowserSyncService::SetDataTypeEnabled(const std::string& type,
                                            bool enabled) {
  std::string types_json =
      profile_->GetPrefs()->GetString(kPrefSyncEnabledTypes);
  auto parsed = base::JSONReader::Read(types_json, base::JSON_PARSE_RFC);
  if (!parsed || !parsed->is_list()) {
    parsed = base::Value(base::Value::List());
  }

  auto& list = parsed->GetList();

  if (enabled) {
    // Add if not present.
    bool found = false;
    for (const auto& item : list) {
      if (item.is_string() && item.GetString() == type) {
        found = true;
        break;
      }
    }
    if (!found) {
      list.Append(type);
    }
  } else {
    // Remove if present.
    list.EraseIf([&](const base::Value& item) {
      return item.is_string() && item.GetString() == type;
    });
  }

  std::string new_json;
  base::JSONWriter::Write(*parsed, &new_json);
  profile_->GetPrefs()->SetString(kPrefSyncEnabledTypes, new_json);
}

bool BrowserSyncService::IsDataTypeEnabled(const std::string& type) const {
  std::string types_json =
      profile_->GetPrefs()->GetString(kPrefSyncEnabledTypes);
  auto parsed = base::JSONReader::Read(types_json, base::JSON_PARSE_RFC);
  if (!parsed || !parsed->is_list()) {
    return false;
  }

  for (const auto& item : parsed->GetList()) {
    if (item.is_string() && item.GetString() == type) {
      return true;
    }
  }
  return false;
}

// =============================================================================
// Invitation (delegates to Sync bridge)
// =============================================================================

std::optional<std::string> BrowserSyncService::CreateInvitation() {
  auto* sync_manager = SyncBridgeManager::FindForProfile(profile_);
  if (!sync_manager) {
    return std::nullopt;
  }

  auto invitation = sync_manager->CreateSyncInvitation();
  if (!invitation) {
    return std::nullopt;
  }

  return invitation->invitation_url;
}

std::optional<std::string> BrowserSyncService::ReceiveInvitation(
    const std::string& url) {
  auto* sync_manager = SyncBridgeManager::FindForProfile(profile_);
  if (!sync_manager) {
    return std::nullopt;
  }

  auto connection_id = sync_manager->ReceiveSyncInvitation(url);
  if (!connection_id) {
    return std::nullopt;
  }

  LOG(INFO) << "[BrowserSyncService] Connected via invitation: "
            << *connection_id;
  return connection_id;
}

std::string BrowserSyncService::GetAvailableConnections() {
  auto* sync_manager = SyncBridgeManager::FindForProfile(profile_);
  if (!sync_manager) {
    return "[]";
  }

  auto partners = GetSyncPartners();
  std::set<std::string> partner_ids;
  for (const auto& p : partners) {
    partner_ids.insert(p.connection_id);
  }

  auto connections = sync_manager->GetSyncConnections();

  base::Value::List available;
  for (const auto& conn : connections) {
    if (partner_ids.count(conn.id) == 0 && conn.state == "complete") {
      base::Value::Dict entry;
      entry.Set("connection_id", conn.id);
      entry.Set("label", GetSyncConnectionDisplayName(conn));
      entry.Set("state", conn.state);
      available.Append(std::move(entry));
    }
  }

  std::string result;
  base::JSONWriter::Write(base::Value(std::move(available)), &result);
  return result;
}

// =============================================================================
// Sync Control
// =============================================================================

void BrowserSyncService::SyncNow() {
  if (!initialized_) {
    return;
  }

  base::Value::List snapshot_changes;
  const std::vector<std::string> enabled_types = GetEnabledDataTypes();

  if (HasRequestedDataType(enabled_types, "Bookmarks")) {
    AppendSerializedChanges(&snapshot_changes, SerializeBookmarks());
  }
  if (HasRequestedDataType(enabled_types, "ReadingList")) {
    AppendSerializedChanges(&snapshot_changes, SerializeReadingList());
  }
  if (HasRequestedDataType(enabled_types, "OpenTabs")) {
    AppendSerializedChanges(&snapshot_changes, SerializeOpenTabs());
  }
  if (HasRequestedDataType(enabled_types, "Extensions")) {
    AppendSerializedChanges(&snapshot_changes, SerializeExtensions());
  }
  if (HasRequestedDataType(enabled_types, "Settings")) {
    AppendSerializedChanges(&snapshot_changes, SerializeSettings());
  }

  if (!snapshot_changes.empty()) {
    std::string changes_json;
    base::JSONWriter::Write(base::Value(std::move(snapshot_changes)),
                            &changes_json);
    BroadcastToPartners(changes_json);
  }

  if (HasRequestedDataType(enabled_types, "History")) {
    RequestHistorySnapshot(std::nullopt);
  }

  profile_->GetPrefs()->SetInt64(kPrefSyncLocalSequence,
                                 static_cast<int64_t>(local_sequence_));
}

// =============================================================================
// Observer Management
// =============================================================================

void BrowserSyncService::AddObserver(Observer* observer) {
  observers_.AddObserver(observer);
  // Immediate notification if already initialized.
  if (initialized_ && !shutting_down_) {
    observer->OnSyncStateChanged(true);
  }
}

void BrowserSyncService::RemoveObserver(Observer* observer) {
  observers_.RemoveObserver(observer);
}

// =============================================================================
// BookmarkModelObserver
// =============================================================================

void BrowserSyncService::BookmarkModelLoaded(bool ids_reassigned) {
  // Model loaded ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â nothing to sync yet.
}

void BrowserSyncService::BookmarkModelBeingDeleted() {
  bookmark_model_observation_.Reset();
}

void BrowserSyncService::BookmarkNodeAdded(
    const bookmarks::BookmarkNode* parent,
    size_t index,
    bool added_by_user) {
  if (applying_remote_ || !added_by_user || !IsDataTypeEnabled("Bookmarks")) {
    return;
  }

  const auto* node = parent->children()[index].get();
  base::Value::Dict change;
  change.Set("id", base::Uuid::GenerateRandomV4().AsLowercaseString());
  change.Set("data_type", "Bookmarks");
  change.Set("operation", "Create");
  change.Set("entity_id", node->uuid().AsLowercaseString());

  base::Value::Dict payload;
  payload.Set("title", base::UTF16ToUTF8(node->GetTitle()));
  if (node->is_url()) {
    payload.Set("url", node->url().spec());
  }
  payload.Set("parent_id", parent->uuid().AsLowercaseString());
  payload.Set("index", static_cast<int>(index));
  change.Set("payload", std::move(payload));

  change.Set("timestamp_ms",
             base::NumberToString(base::Time::Now().InMillisecondsSinceUnixEpoch()));

  // Add required fields for Rust ChangeEntry deserialization.
  change.Set("device_did", device_did_);
  change.Set("sequence", base::NumberToString(++local_sequence_));

  std::string json;
  base::JSONWriter::Write(base::Value(std::move(change)), &json);
  EnqueueChange(json);
}

void BrowserSyncService::BookmarkNodeChanged(
    const bookmarks::BookmarkNode* node) {
  if (applying_remote_ || !IsDataTypeEnabled("Bookmarks")) {
    return;
  }

  base::Value::Dict change;
  change.Set("id", base::Uuid::GenerateRandomV4().AsLowercaseString());
  change.Set("data_type", "Bookmarks");
  change.Set("operation", "Update");
  change.Set("entity_id", node->uuid().AsLowercaseString());

  base::Value::Dict payload;
  payload.Set("title", base::UTF16ToUTF8(node->GetTitle()));
  if (node->is_url()) {
    payload.Set("url", node->url().spec());
  }
  change.Set("payload", std::move(payload));

  change.Set("timestamp_ms",
             base::NumberToString(base::Time::Now().InMillisecondsSinceUnixEpoch()));
  change.Set("device_did", device_did_);
  change.Set("sequence", base::NumberToString(++local_sequence_));

  std::string json;
  base::JSONWriter::Write(base::Value(std::move(change)), &json);
  EnqueueChange(json);
}

void BrowserSyncService::BookmarkNodeRemoved(
    const bookmarks::BookmarkNode* parent,
    size_t old_index,
    const bookmarks::BookmarkNode* node,
    const std::set<GURL>& no_longer_bookmarked,
    const base::Location& location) {
  if (applying_remote_ || !IsDataTypeEnabled("Bookmarks")) {
    return;
  }

  base::Value::Dict change;
  change.Set("id", base::Uuid::GenerateRandomV4().AsLowercaseString());
  change.Set("data_type", "Bookmarks");
  change.Set("operation", "Delete");
  change.Set("entity_id", node->uuid().AsLowercaseString());

  base::Value::Dict payload;
  payload.Set("title", base::UTF16ToUTF8(node->GetTitle()));
  change.Set("payload", std::move(payload));

  change.Set("timestamp_ms",
             base::NumberToString(base::Time::Now().InMillisecondsSinceUnixEpoch()));
  change.Set("device_did", device_did_);
  change.Set("sequence", base::NumberToString(++local_sequence_));

  std::string json;
  base::JSONWriter::Write(base::Value(std::move(change)), &json);
  EnqueueChange(json);
}

void BrowserSyncService::BookmarkNodeMoved(
    const bookmarks::BookmarkNode* old_parent,
    size_t old_index,
    const bookmarks::BookmarkNode* new_parent,
    size_t new_index) {
  if (applying_remote_ || !IsDataTypeEnabled("Bookmarks")) {
    return;
  }

  const auto* node = new_parent->children()[new_index].get();

  base::Value::Dict change;
  change.Set("id", base::Uuid::GenerateRandomV4().AsLowercaseString());
  change.Set("data_type", "Bookmarks");
  change.Set("operation", "Update");
  change.Set("entity_id", node->uuid().AsLowercaseString());

  base::Value::Dict payload;
  payload.Set("title", base::UTF16ToUTF8(node->GetTitle()));
  if (node->is_url()) {
    payload.Set("url", node->url().spec());
  }
  payload.Set("parent_id", new_parent->uuid().AsLowercaseString());
  payload.Set("index", static_cast<int>(new_index));
  payload.Set("moved", true);
  change.Set("payload", std::move(payload));

  change.Set("timestamp_ms",
             base::NumberToString(base::Time::Now().InMillisecondsSinceUnixEpoch()));
  change.Set("device_did", device_did_);
  change.Set("sequence", base::NumberToString(++local_sequence_));

  std::string json;
  base::JSONWriter::Write(base::Value(std::move(change)), &json);
  EnqueueChange(json);
}

void BrowserSyncService::BookmarkNodeFaviconChanged(
    const bookmarks::BookmarkNode* node) {
  // Favicon changes are not synced.
}

void BrowserSyncService::BookmarkNodeChildrenReordered(
    const bookmarks::BookmarkNode* node) {
  // Reordering: could be handled as a series of moves, but skip for now.
}

void BrowserSyncService::BookmarkAllUserNodesRemoved(
    const std::set<GURL>& removed_urls,
    const base::Location& location) {
  if (applying_remote_ || !IsDataTypeEnabled("Bookmarks")) {
    return;
  }

  base::Value::Dict change;
  change.Set("id", base::Uuid::GenerateRandomV4().AsLowercaseString());
  change.Set("data_type", "Bookmarks");
  change.Set("operation", "Delete");
  change.Set("entity_id", "all_user_bookmarks");

  base::Value::Dict payload;
  payload.Set("all_removed", true);
  change.Set("payload", std::move(payload));

  change.Set("timestamp_ms",
             base::NumberToString(base::Time::Now().InMillisecondsSinceUnixEpoch()));
  change.Set("device_did", device_did_);
  change.Set("sequence", base::NumberToString(++local_sequence_));

  std::string json;
  base::JSONWriter::Write(base::Value(std::move(change)), &json);
  EnqueueChange(json);
}

// =============================================================================
// HistoryServiceObserver
// =============================================================================

void BrowserSyncService::OnURLVisited(
    history::HistoryService* history_service,
    const history::VisitedURLInfo& visited_url_info) {
  if (applying_remote_ || !IsDataTypeEnabled("History")) {
    return;
  }

  const GURL& url = visited_url_info.url_row.url();

  base::Value::Dict change;
  change.Set("id", base::Uuid::GenerateRandomV4().AsLowercaseString());
  change.Set("data_type", "History");
  change.Set("operation", "Create");
  change.Set("entity_id", url.spec());

  base::Value::Dict payload;
  payload.Set("url", url.spec());
  payload.Set("title", base::UTF16ToUTF8(visited_url_info.url_row.title()));
  change.Set("payload", std::move(payload));

  change.Set("timestamp_ms",
             base::NumberToString(base::Time::Now().InMillisecondsSinceUnixEpoch()));
  change.Set("device_did", device_did_);
  change.Set("sequence", base::NumberToString(++local_sequence_));

  std::string json;
  base::JSONWriter::Write(base::Value(std::move(change)), &json);
  EnqueueChange(json);
}

void BrowserSyncService::OnHistoryDeletions(
    history::HistoryService* history_service,
    const history::DeletionInfo& deletion_info) {
  if (applying_remote_ || !IsDataTypeEnabled("History")) {
    return;
  }

  // History deletions are complex ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â skip for initial implementation.
  // Could be handled as Delete operations for each URL.
}

void BrowserSyncService::HistoryServiceBeingDeleted(
    history::HistoryService* history_service) {
  history_service_observation_.Reset();
}

void BrowserSyncService::ReadingListModelLoaded(const ReadingListModel* model) {
  static_cast<void>(model);
}

void BrowserSyncService::ReadingListModelBeingShutdown(
    const ReadingListModel* model) {
  static_cast<void>(model);
  reading_list_model_observation_.Reset();
}

void BrowserSyncService::ReadingListDidAddEntry(
    const ReadingListModel* model,
    const GURL& url,
    reading_list::EntrySource source) {
  static_cast<void>(source);
  if (applying_remote_ || !IsDataTypeEnabled("ReadingList")) {
    return;
  }

  scoped_refptr<const ReadingListEntry> entry = model->GetEntryByURL(url);
  if (!entry) {
    return;
  }

  base::Value::Dict payload;
  payload.Set("url", entry->URL().spec());
  payload.Set("title", entry->Title());
  payload.Set("read", entry->IsRead());
  payload.Set("estimated_read_time_minutes",
              static_cast<int>(entry->EstimatedReadTime().InMinutes()));

  std::string json;
  base::JSONWriter::Write(
      base::Value(MakeSyncChange("ReadingList", "Create", entry->URL().spec(),
                                 std::move(payload), device_did_,
                                 &local_sequence_)),
      &json);
  EnqueueChange(json);
}

void BrowserSyncService::ReadingListDidRemoveEntry(
    const ReadingListModel* model,
    const GURL& url) {
  if (applying_remote_ || !IsDataTypeEnabled("ReadingList")) {
    return;
  }

  base::Value::Dict payload;
  payload.Set("url", url.spec());

  std::string json;
  base::JSONWriter::Write(
      base::Value(MakeSyncChange("ReadingList", "Delete", url.spec(),
                                 std::move(payload), device_did_,
                                 &local_sequence_)),
      &json);
  EnqueueChange(json);
}

void BrowserSyncService::ReadingListDidUpdateEntry(
    const ReadingListModel* model,
    const GURL& url) {
  if (applying_remote_ || !IsDataTypeEnabled("ReadingList")) {
    return;
  }

  scoped_refptr<const ReadingListEntry> entry = model->GetEntryByURL(url);
  if (!entry) {
    return;
  }

  base::Value::Dict payload;
  payload.Set("url", entry->URL().spec());
  payload.Set("title", entry->Title());
  payload.Set("read", entry->IsRead());
  payload.Set("estimated_read_time_minutes",
              static_cast<int>(entry->EstimatedReadTime().InMinutes()));

  std::string json;
  base::JSONWriter::Write(
      base::Value(MakeSyncChange("ReadingList", "Update", entry->URL().spec(),
                                 std::move(payload), device_did_,
                                 &local_sequence_)),
      &json);
  EnqueueChange(json);
}

void BrowserSyncService::OnBrowserCreated(BrowserWindowInterface* browser) {
  if (!browser || browser->GetProfile() != profile_) {
    return;
  }

  StartObservingBrowser(browser);
  if (!applying_remote_ && IsDataTypeEnabled("OpenTabs")) {
    QueueSnapshotDataType("OpenTabs");
  }
}

void BrowserSyncService::OnBrowserClosed(BrowserWindowInterface* browser) {
  if (!browser || browser->GetProfile() != profile_) {
    return;
  }

  StopObservingBrowser(browser);
  if (!applying_remote_ && IsDataTypeEnabled("OpenTabs")) {
    QueueSnapshotDataType("OpenTabs");
  }
}

void BrowserSyncService::OnTabStripModelChanged(
    TabStripModel* tab_strip_model,
    const TabStripModelChange& change,
    const TabStripSelectionChange& selection) {
  static_cast<void>(tab_strip_model);
  static_cast<void>(change);
  static_cast<void>(selection);
  if (applying_remote_ || !IsDataTypeEnabled("OpenTabs")) {
    return;
  }

  QueueSnapshotDataType("OpenTabs");
}

void BrowserSyncService::OnTabStripModelDestroyed(
    TabStripModel* tab_strip_model) {
  if (tab_strip_model &&
      observed_tab_strip_models_.erase(tab_strip_model) > 0) {
    tab_strip_model->RemoveObserver(this);
  }
}

void BrowserSyncService::OnExtensionLoaded(
    content::BrowserContext* browser_context,
    const extensions::Extension* extension) {
  if (applying_remote_ || browser_context != profile_ || !extension ||
      !IsDataTypeEnabled("Extensions")) {
    return;
  }

  base::Value::Dict payload;
  payload.Set("extension_id", extension->id());
  payload.Set("name", extension->name());
  payload.Set("enabled", true);

  std::string json;
  base::JSONWriter::Write(
      base::Value(MakeSyncChange("Extensions", "Update", extension->id(),
                                 std::move(payload), device_did_,
                                 &local_sequence_)),
      &json);
  EnqueueChange(json);
}

void BrowserSyncService::OnExtensionUnloaded(
    content::BrowserContext* browser_context,
    const extensions::Extension* extension,
    extensions::UnloadedExtensionReason reason) {
  static_cast<void>(reason);
  if (applying_remote_ || browser_context != profile_ || !extension ||
      !IsDataTypeEnabled("Extensions")) {
    return;
  }

  base::Value::Dict payload;
  payload.Set("extension_id", extension->id());
  payload.Set("name", extension->name());
  payload.Set("enabled", false);

  std::string json;
  base::JSONWriter::Write(
      base::Value(MakeSyncChange("Extensions", "Update", extension->id(),
                                 std::move(payload), device_did_,
                                 &local_sequence_)),
      &json);
  EnqueueChange(json);
}

void BrowserSyncService::OnExtensionInstalled(
    content::BrowserContext* browser_context,
    const extensions::Extension* extension,
    bool is_update) {
  static_cast<void>(is_update);
  if (applying_remote_ || browser_context != profile_ || !extension ||
      !IsDataTypeEnabled("Extensions")) {
    return;
  }

  base::Value::Dict payload;
  payload.Set("extension_id", extension->id());
  payload.Set("name", extension->name());
  payload.Set("enabled", true);

  std::string json;
  base::JSONWriter::Write(
      base::Value(MakeSyncChange("Extensions", "Create", extension->id(),
                                 std::move(payload), device_did_,
                                 &local_sequence_)),
      &json);
  EnqueueChange(json);
}

void BrowserSyncService::OnExtensionUninstalled(
    content::BrowserContext* browser_context,
    const extensions::Extension* extension,
    extensions::UninstallReason reason) {
  static_cast<void>(reason);
  if (applying_remote_ || browser_context != profile_ || !extension ||
      !IsDataTypeEnabled("Extensions")) {
    return;
  }

  base::Value::Dict payload;
  payload.Set("extension_id", extension->id());
  payload.Set("name", extension->name());

  std::string json;
  base::JSONWriter::Write(
      base::Value(MakeSyncChange("Extensions", "Delete", extension->id(),
                                 std::move(payload), device_did_,
                                 &local_sequence_)),
      &json);
  EnqueueChange(json);
}

void BrowserSyncService::OnShutdown(extensions::ExtensionRegistry* registry) {
  static_cast<void>(registry);
  extension_registry_observation_.Reset();
}

void BrowserSyncService::OnProfileWillBeDestroyed(Profile* profile) {
  if (profile != profile_) {
    return;
  }
  ShutdownForProfile();
}

void BrowserSyncService::ObserveExistingBrowsers() {
  for (BrowserWindowInterface* browser : GetAllBrowserWindowInterfaces()) {
    StartObservingBrowser(browser);
  }
}

void BrowserSyncService::StartObservingBrowser(BrowserWindowInterface* browser) {
  if (!browser || browser->GetProfile() != profile_ ||
      !browser->GetTabStripModel()) {
    return;
  }

  TabStripModel* tab_strip_model = browser->GetTabStripModel();
  if (observed_tab_strip_models_.insert(tab_strip_model).second) {
    tab_strip_model->AddObserver(this);
  }
}

void BrowserSyncService::StopObservingBrowser(BrowserWindowInterface* browser) {
  if (!browser || !browser->GetTabStripModel()) {
    return;
  }

  TabStripModel* tab_strip_model = browser->GetTabStripModel();
  if (observed_tab_strip_models_.erase(tab_strip_model) > 0) {
    tab_strip_model->RemoveObserver(this);
  }
}

void BrowserSyncService::OnTrackedSettingChanged(
    const std::string& pref_name) {
  if (applying_remote_ || !IsDataTypeEnabled("Settings")) {
    return;
  }

  const base::Value& value = profile_->GetPrefs()->GetValue(pref_name);

  base::Value::Dict payload;
  payload.Set("pref_name", pref_name);
  payload.Set("value", value.Clone());

  std::string json;
  base::JSONWriter::Write(
      base::Value(MakeSyncChange("Settings", "Update", pref_name,
                                 std::move(payload), device_did_,
                                 &local_sequence_)),
      &json);
  EnqueueChange(json);
}

void BrowserSyncService::ShutdownForProfile() {
  if (shutting_down_) {
    return;
  }

  shutting_down_ = true;
  weak_factory_.InvalidateWeakPtrs();
  debounce_timer_.Stop();
  pending_partner_request_retry_timer_.Stop();
  history_query_task_tracker_.TryCancelAll();
  pending_changes_.clear();
  pending_snapshot_types_.clear();
  pending_outgoing_partner_requests_.clear();
  pending_requests_.clear();
  initialized_ = false;

  bookmark_model_observation_.Reset();
  history_service_observation_.Reset();
  reading_list_model_observation_.Reset();
  extension_registry_observation_.Reset();
  for (TabStripModel* tab_strip_model : observed_tab_strip_models_) {
    if (tab_strip_model) {
      tab_strip_model->RemoveObserver(this);
    }
  }
  observed_tab_strip_models_.clear();
  pref_change_registrar_.RemoveAll();
  pref_change_registrar_.Reset();
  profile_observation_.Reset();

  browser_collection_observation_.Reset();

  if (profile_) {
    if (auto* sync_manager = SyncBridgeManager::FindForProfile(profile_)) {
      sync_manager->RemoveObserver(this);
    }
  }
}

// =============================================================================
// FFI Event Dispatch
// =============================================================================

void BrowserSyncService::OnSyncEvent(const std::string& event_type,
                                     const std::string& event_json) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (shutting_down_) {
    return;
  }

  const std::string normalized_event_type =
      NormalizeSyncEventType(event_type);

  LOG(INFO) << "[BrowserSyncService] Event: " << normalized_event_type;

  if ((normalized_event_type == "connection.state_changed" ||
       normalized_event_type == "state_changed") &&
      !pending_outgoing_partner_requests_.empty()) {
    FlushPendingPartnerRequests();
  }

  auto parsed = base::JSONReader::Read(event_json, base::JSON_PARSE_RFC);
  if (!parsed || !parsed->is_dict()) {
    LOG(WARNING) << "[BrowserSyncService] Failed to parse event JSON";
    return;
  }

  const auto& dict = parsed->GetDict();

  if (normalized_event_type == "sync.partner_request") {
    PendingPartnerRequest request;
    if (auto* v = dict.FindString("connection_id")) {
      request.connection_id = *v;
    }
    if (auto* v = dict.FindString("device_name")) {
      request.device_name = *v;
    }
    if (auto* v = dict.FindString("device_type")) {
      request.device_type = *v;
    }

    pending_requests_.push_back(request);

    for (auto& obs : observers_) {
      obs.OnIncomingPartnerRequest(request);
    }

  } else if (normalized_event_type == "sync.partner_accepted") {
    auto* conn_id = dict.FindString("connection_id");
    if (conn_id) {
      for (auto& obs : observers_) {
        obs.OnPartnerRequestAccepted(*conn_id);
      }
      PushSnapshotToConnection(*conn_id, GetEnabledDataTypes());
    }

  } else if (normalized_event_type == "sync.request_received") {
    auto* conn_id = dict.FindString("connection_id");
    auto* requested_types = dict.FindList("data_types");
    if (conn_id) {
      std::vector<std::string> data_types;
      if (requested_types) {
        for (const auto& item : *requested_types) {
          if (item.is_string()) {
            data_types.push_back(item.GetString());
          }
        }
      }

      if (data_types.empty()) {
        data_types = GetEnabledDataTypes();
      }
      PushSnapshotToConnection(*conn_id, data_types);
    }

  } else if (normalized_event_type == "sync.push_received") {
    auto* changes = dict.FindList("changes");
    if (changes) {
      applying_remote_ = true;

      for (const auto& change : *changes) {
        if (!change.is_dict()) {
          continue;
        }
        const auto& c = change.GetDict();
        auto* data_type = c.FindString("data_type");
        if (!data_type) {
          continue;
        }

        if (*data_type == "Bookmarks") {
          base::Value::List single;
          single.Append(change.Clone());
          ApplyBookmarkChanges(single);
        } else if (*data_type == "History") {
          base::Value::List single;
          single.Append(change.Clone());
          ApplyHistoryChanges(single);
        } else if (*data_type == "ReadingList") {
          base::Value::List single;
          single.Append(change.Clone());
          ApplyReadingListChanges(single);
        } else if (*data_type == "OpenTabs") {
          base::Value::List single;
          single.Append(change.Clone());
          ApplyOpenTabsChanges(single);
        } else if (*data_type == "Extensions") {
          base::Value::List single;
          single.Append(change.Clone());
          ApplyExtensionChanges(single);
        } else if (*data_type == "Settings") {
          base::Value::List single;
          single.Append(change.Clone());
          ApplySettingChanges(single);
        }
      }

      applying_remote_ = false;

      for (auto& obs : observers_) {
        obs.OnSyncStateChanged(false);
      }
    }
  }
}

void BrowserSyncService::PushSnapshotToConnection(
    const std::string& connection_id,
    const std::vector<std::string>& data_types) {
  if (connection_id.empty()) {
    return;
  }

  base::Value::List changes;
  if (HasRequestedDataType(data_types, "Bookmarks")) {
    AppendSerializedChanges(&changes, SerializeBookmarks());
  }
  if (HasRequestedDataType(data_types, "ReadingList")) {
    AppendSerializedChanges(&changes, SerializeReadingList());
  }
  if (HasRequestedDataType(data_types, "OpenTabs")) {
    AppendSerializedChanges(&changes, SerializeOpenTabs());
  }
  if (HasRequestedDataType(data_types, "Extensions")) {
    AppendSerializedChanges(&changes, SerializeExtensions());
  }
  if (HasRequestedDataType(data_types, "Settings")) {
    AppendSerializedChanges(&changes, SerializeSettings());
  }

  if (!changes.empty()) {
    std::string changes_json;
    base::JSONWriter::Write(base::Value(std::move(changes)), &changes_json);
    PushChangesToConnection(connection_id, changes_json);
  }

  if (HasRequestedDataType(data_types, "History")) {
    RequestHistorySnapshot(connection_id);
  }

  profile_->GetPrefs()->SetInt64(kPrefSyncLocalSequence,
                                 static_cast<int64_t>(local_sequence_));
}

void BrowserSyncService::RequestHistorySnapshot(
    const std::optional<std::string>& target_connection_id) {
  auto* history = HistoryServiceFactory::GetForProfile(
      profile_, ServiceAccessType::EXPLICIT_ACCESS);
  if (!history) {
    return;
  }

  history::QueryOptions options;
  options.SetRecentDayRange(kRecentHistorySyncDays);
  options.max_count = kRecentHistoryMaxEntries;

  history->QueryHistory(
      std::u16string(), options,
      base::BindOnce(&BrowserSyncService::OnHistorySnapshotReady,
                     weak_factory_.GetWeakPtr(), target_connection_id),
      &history_query_task_tracker_);
}

void BrowserSyncService::OnHistorySnapshotReady(
    const std::optional<std::string>& target_connection_id,
    history::QueryResults results) {
  std::string history_json = SerializeHistoryResults(results);
  if (history_json.empty() || history_json == "[]") {
    return;
  }

  if (target_connection_id.has_value()) {
    PushChangesToConnection(*target_connection_id, history_json);
  } else {
    BroadcastToPartners(history_json);
  }

  profile_->GetPrefs()->SetInt64(kPrefSyncLocalSequence,
                                 static_cast<int64_t>(local_sequence_));
}

bool BrowserSyncService::IsConnectionReadyForPartnerRequest(
    WalletFFIBridge* bridge,
    const std::string& connection_id) const {
  if (!bridge) {
    LOG(WARNING)
        << "[BrowserSyncService] Partner request readiness check skipped: "
           "sync bridge missing for "
        << connection_id;
    return false;
  }

  auto connection = bridge->GetConnection(connection_id);
  if (!connection) {
    LOG(INFO) << "[BrowserSyncService] Partner request readiness check: "
                 "connection unavailable for "
              << connection_id << ", error=" << bridge->GetLastError();
    return false;
  }

  const bool ready =
      IsUsableConnectionStateForPartnerRequest(connection->state);
  LOG(INFO) << "[BrowserSyncService] Partner request readiness check: "
            << connection_id << " state=" << connection->state
            << " role=" << connection->role
            << " their_did_empty=" << connection->their_did.empty()
            << " ready=" << ready;
  return ready;
}

bool BrowserSyncService::SendPartnerRequestNow(
    WalletFFIBridge* bridge,
    const std::string& connection_id,
    const std::string& device_name,
    const std::string& device_type) {
  if (!bridge) {
    return false;
  }

  if (bridge->SyncSendPartnerRequest(connection_id, device_name,
                                     device_type)) {
    LOG(INFO) << "[BrowserSyncService] Sent partner request to "
              << connection_id;
    pending_outgoing_partner_requests_.erase(connection_id);
    return true;
  }

  LOG(WARNING) << "[BrowserSyncService] SyncSendPartnerRequest failed for "
               << connection_id << ": " << bridge->GetLastError();
  return false;
}

void BrowserSyncService::FlushPendingPartnerRequests() {
  auto* bridge = GetSyncBridge();
  if (!bridge || pending_outgoing_partner_requests_.empty()) {
    pending_partner_request_retry_timer_.Stop();
    return;
  }

  LOG(INFO) << "[BrowserSyncService] Flushing pending partner requests: "
            << pending_outgoing_partner_requests_.size();

  std::vector<std::string> ready_connection_ids;
  ready_connection_ids.reserve(pending_outgoing_partner_requests_.size());

  for (const auto& [connection_id, partner] :
       pending_outgoing_partner_requests_) {
    if (IsConnectionReadyForPartnerRequest(bridge, connection_id)) {
      ready_connection_ids.push_back(connection_id);
    }
  }

  if (ready_connection_ids.empty()) {
    LOG(INFO) << "[BrowserSyncService] No pending partner requests are ready "
                 "to send yet";
  }

  for (const auto& connection_id : ready_connection_ids) {
    const auto it = pending_outgoing_partner_requests_.find(connection_id);
    if (it == pending_outgoing_partner_requests_.end()) {
      continue;
    }
    LOG(INFO) << "[BrowserSyncService] Attempting pending partner request "
                 "send for "
              << connection_id;
    if (!SendPartnerRequestNow(bridge, it->second.connection_id,
                               it->second.device_name,
                               it->second.device_type)) {
      LOG(WARNING) << "[BrowserSyncService] Pending partner request still "
                      "failed for "
                   << connection_id << ": " << bridge->GetLastError();
    }
  }

  if (pending_outgoing_partner_requests_.empty()) {
    pending_partner_request_retry_timer_.Stop();
  } else {
    SchedulePendingPartnerRequestFlush();
  }
}

void BrowserSyncService::SchedulePendingPartnerRequestFlush() {
  if (pending_outgoing_partner_requests_.empty()) {
    return;
  }

  LOG(INFO) << "[BrowserSyncService] Scheduling pending partner request "
               "flush for "
            << pending_outgoing_partner_requests_.size() << " request(s)";
  pending_partner_request_retry_timer_.Start(
      FROM_HERE, kPendingPartnerRequestRetryDelay,
      base::BindOnce(&BrowserSyncService::FlushPendingPartnerRequests,
                     weak_factory_.GetWeakPtr()));
}

// =============================================================================
// Change Debouncing
// =============================================================================

void BrowserSyncService::EnqueueChange(const std::string& change_json) {
  if (change_json.empty()) {
    return;
  }

  pending_changes_.push_back(change_json);

  // Restart debounce timer.
  debounce_timer_.Stop();
  debounce_timer_.Start(
      FROM_HERE, kDebounceDuration,
      base::BindOnce(&BrowserSyncService::FlushPendingChanges,
                     weak_factory_.GetWeakPtr()));
}

void BrowserSyncService::QueueSnapshotDataType(const std::string& data_type) {
  if (data_type.empty()) {
    return;
  }

  pending_snapshot_types_.insert(data_type);
  debounce_timer_.Stop();
  debounce_timer_.Start(
      FROM_HERE, kDebounceDuration,
      base::BindOnce(&BrowserSyncService::FlushPendingChanges,
                     weak_factory_.GetWeakPtr()));
}

void BrowserSyncService::FlushPendingChanges() {
  if (pending_changes_.empty() && pending_snapshot_types_.empty()) {
    return;
  }

  base::Value::List changes;
  for (const auto& json : pending_changes_) {
    auto parsed = base::JSONReader::Read(json, base::JSON_PARSE_RFC);
    if (parsed) {
      changes.Append(std::move(*parsed));
    }
  }
  pending_changes_.clear();

  for (const auto& data_type : pending_snapshot_types_) {
    if (data_type == "OpenTabs") {
      AppendSerializedChanges(&changes, SerializeOpenTabs());
    }
  }
  pending_snapshot_types_.clear();

  // Persist current sequence counter (registered as Int64Pref).
  profile_->GetPrefs()->SetInt64(kPrefSyncLocalSequence,
                                 static_cast<int64_t>(local_sequence_));

  if (changes.empty()) {
    return;
  }

  std::string changes_json;
  base::JSONWriter::Write(base::Value(std::move(changes)), &changes_json);

  BroadcastToPartners(changes_json);
}

void BrowserSyncService::BroadcastToPartners(
    const std::string& changes_json) {
  auto* bridge = GetSyncBridge();
  if (!bridge) {
    return;
  }

  auto partners = GetSyncPartners();
  for (const auto& partner : partners) {
    PushChangesToConnection(partner.connection_id, changes_json);
  }

  for (auto& obs : observers_) {
    obs.OnSyncStateChanged(true);
  }
}

void BrowserSyncService::PushChangesToConnection(
    const std::string& connection_id,
    const std::string& changes_json) {
  auto* bridge = GetSyncBridge();
  if (!bridge || changes_json.empty() || changes_json == "[]") {
    return;
  }

  auto result = bridge->SyncPushChanges(connection_id, changes_json);
  if (result) {
    LOG(INFO) << "[BrowserSyncService] Pushed changes to connection "
              << connection_id;
    return;
  }

  std::string error = bridge->GetLastError();
  if (error.find("Partner not found") != std::string::npos) {
    std::optional<ConnectionInfo> connection =
        FindPersistedSyncConnection(connection_id);
    if (connection && EnsureSyncPartnerRegistered(*connection)) {
      result = bridge->SyncPushChanges(connection_id, changes_json);
      if (result) {
        LOG(INFO) << "[BrowserSyncService] Recovered sync partner and pushed "
                     "changes to connection "
                  << connection_id;
        return;
      }
      error = bridge->GetLastError();
    }
  }

  LOG(WARNING) << "[BrowserSyncService] Failed to push to connection "
               << connection_id << ": " << error;
}

std::vector<std::string> BrowserSyncService::GetEnabledDataTypes() const {
  std::vector<std::string> result;
  std::string types_json =
      profile_->GetPrefs()->GetString(kPrefSyncEnabledTypes);
  auto parsed = base::JSONReader::Read(types_json, base::JSON_PARSE_RFC);
  if (!parsed || !parsed->is_list()) {
    return result;
  }

  for (const auto& item : parsed->GetList()) {
    if (item.is_string()) {
      result.push_back(item.GetString());
    }
  }
  return result;
}

void BrowserSyncService::ReconcilePersistedSyncPartners() {
  auto* bridge = GetSyncBridge();
  auto* sync_manager = SyncBridgeManager::FindForProfile(profile_);
  if (!bridge || !sync_manager) {
    return;
  }

  std::set<std::string> known_partner_ids =
      ExtractSyncPartnerIds(bridge->SyncGetPartners());
  for (const auto& connection : sync_manager->GetSyncConnections()) {
    EnsureSyncPartnerRegistered(connection, &known_partner_ids);
  }
}

bool BrowserSyncService::EnsureSyncPartnerRegistered(
    const ConnectionInfo& connection,
    std::set<std::string>* known_partner_ids) {
  if (connection.id.empty() ||
      !IsCompletedSyncConnectionState(connection.state)) {
    return false;
  }

  if (known_partner_ids && known_partner_ids->contains(connection.id)) {
    return true;
  }

  auto* bridge = GetSyncBridge();
  if (!bridge) {
    return false;
  }

  const std::string device_name = GetSyncConnectionDisplayName(connection);
  const std::string device_type = GuessSyncConnectionDeviceType(connection);
  const std::string enabled_types_json =
      GetConfiguredSyncTypesJson(profile_ ? profile_->GetPrefs() : nullptr);

  if (!bridge->SyncMarkPartner(connection.id, device_name, device_type,
                               enabled_types_json)) {
    LOG(WARNING) << "[BrowserSyncService] Failed to recover sync partner from "
                    "connection "
                 << connection.id << ": " << bridge->GetLastError();
    return false;
  }

  if (known_partner_ids) {
    known_partner_ids->insert(connection.id);
  }

  LOG(INFO) << "[BrowserSyncService] Recovered sync partner from connection "
            << connection.id << " label=" << device_name;
  return true;
}

std::optional<ConnectionInfo> BrowserSyncService::FindPersistedSyncConnection(
    const std::string& connection_id) const {
  auto* sync_manager = SyncBridgeManager::FindForProfile(profile_);
  if (!sync_manager) {
    return std::nullopt;
  }

  for (const auto& connection : sync_manager->GetSyncConnections()) {
    if (connection.id == connection_id) {
      return connection;
    }
  }

  return std::nullopt;
}

// =============================================================================
// Apply Incoming Changes
// =============================================================================

void BrowserSyncService::ApplyBookmarkChanges(
    const base::Value::List& changes) {
  auto* bookmark_model =
      BookmarkModelFactory::GetForBrowserContext(profile_);
  if (!bookmark_model || !bookmark_model->loaded()) {
    return;
  }

  for (const auto& change : changes) {
    if (!change.is_dict()) {
      continue;
    }
    const auto& dict = change.GetDict();
    auto* operation = dict.FindString("operation");
    auto* payload_dict = dict.FindDict("payload");
    if (!operation || !payload_dict) {
      continue;
    }

    if (*operation == "Create") {
      auto* title = payload_dict->FindString("title");
      auto* url_str = payload_dict->FindString("url");
      if (title && url_str) {
        GURL url(*url_str);
        if (url.is_valid()) {
          if (BookmarkAlreadyExists(bookmark_model, url, *title)) {
            continue;
          }

          const bookmarks::BookmarkNode* parent =
              ResolveBookmarkParentForSync(bookmark_model, *payload_dict);
          if (!parent) {
            continue;
          }

          size_t index = parent->children().size();
          if (std::optional<int> incoming_index = payload_dict->FindInt("index");
              incoming_index.has_value() && *incoming_index >= 0) {
            index = std::min(index, static_cast<size_t>(*incoming_index));
          }

          bookmark_model->AddURL(parent, index, base::UTF8ToUTF16(*title),
                                 url);
        }
      }
    } else if (*operation == "Delete") {
      auto* entity_id = dict.FindString("entity_id");
      if (entity_id && *entity_id == "all_user_bookmarks") {
        bookmark_model->RemoveAllUserBookmarks(FROM_HERE);
      } else if (entity_id) {
        const base::Uuid bookmark_uuid = base::Uuid::ParseLowercase(*entity_id);
        if (bookmark_uuid.is_valid()) {
          if (const bookmarks::BookmarkNode* node = bookmark_model->GetNodeByUuid(
                  bookmark_uuid,
                  bookmarks::BookmarkModel::NodeTypeForUuidLookup::
                      kLocalOrSyncableNodes)) {
            bookmark_model->Remove(
                node, bookmarks::metrics::BookmarkEditSource::kOther,
                FROM_HERE);
          }
        }
      }
    } else if (*operation == "Update") {
      auto* entity_id = dict.FindString("entity_id");
      auto* title = payload_dict->FindString("title");
      if (!entity_id || !title) {
        continue;
      }

      const base::Uuid bookmark_uuid = base::Uuid::ParseLowercase(*entity_id);
      if (!bookmark_uuid.is_valid()) {
        continue;
      }

      if (const bookmarks::BookmarkNode* node = bookmark_model->GetNodeByUuid(
              bookmark_uuid,
              bookmarks::BookmarkModel::NodeTypeForUuidLookup::
                  kLocalOrSyncableNodes)) {
        bookmark_model->SetTitle(
            node, base::UTF8ToUTF16(*title),
            bookmarks::metrics::BookmarkEditSource::kOther);
      }
    }
  }
}

void BrowserSyncService::ApplyHistoryChanges(
    const base::Value::List& changes) {
  auto* history = HistoryServiceFactory::GetForProfile(
      profile_, ServiceAccessType::EXPLICIT_ACCESS);
  if (!history) {
    return;
  }

  for (const auto& change : changes) {
    if (!change.is_dict()) {
      continue;
    }
    const auto& dict = change.GetDict();
    auto* operation = dict.FindString("operation");
    auto* payload_dict = dict.FindDict("payload");
    if (!operation || !payload_dict) {
      continue;
    }

    if (*operation == "Create") {
      auto* url_str = payload_dict->FindString("url");
      auto* title = payload_dict->FindString("title");
      if (url_str) {
        GURL url(*url_str);
        if (url.is_valid()) {
          // Use AddPagesWithDetails for synced history entries.
          history::URLRow row(url);
          if (title) {
            row.set_title(base::UTF8ToUTF16(*title));
          }
          row.set_last_visit(base::Time::Now());
          history::URLRows rows;
          rows.push_back(std::move(row));
          history->AddPagesWithDetails(rows,
                                       history::SOURCE_SYNCED);
        }
      }
    }
    // History deletions deferred to follow-up.
  }
}

void BrowserSyncService::ApplyReadingListChanges(
    const base::Value::List& changes) {
  auto* reading_list_model =
      ReadingListModelFactory::GetForBrowserContext(profile_);
  if (!reading_list_model || !reading_list_model->loaded()) {
    return;
  }

  for (const auto& change : changes) {
    if (!change.is_dict()) {
      continue;
    }

    const auto& dict = change.GetDict();
    const std::string* operation = dict.FindString("operation");
    const base::Value::Dict* payload_dict = dict.FindDict("payload");
    if (!operation || !payload_dict) {
      continue;
    }

    const std::string* url_str = payload_dict->FindString("url");
    if (!url_str) {
      url_str = dict.FindString("entity_id");
    }
    if (!url_str) {
      continue;
    }

    GURL url(*url_str);
    if (!url.is_valid()) {
      continue;
    }

    if (*operation == "Delete") {
      reading_list_model->RemoveEntryByURL(url, FROM_HERE);
      continue;
    }

    std::string title = url.spec();
    if (const std::string* title_value = payload_dict->FindString("title")) {
      title = *title_value;
    }
    std::optional<base::TimeDelta> estimated_read_time;
    if (auto minutes = payload_dict->FindInt("estimated_read_time_minutes")) {
      estimated_read_time = base::Minutes(*minutes);
    }

    reading_list_model->AddOrReplaceEntry(
        url, title, reading_list::ADDED_VIA_SYNC, estimated_read_time,
        std::nullopt);

    if (auto read = payload_dict->FindBool("read")) {
      reading_list_model->SetReadStatusIfExists(url, *read);
    }
  }
}

void BrowserSyncService::ApplyOpenTabsChanges(
    const base::Value::List& changes) {
  BrowserWindowInterface* browser = FindProfileBrowserWindow(profile_);
  if (!browser) {
    return;
  }

  for (const auto& change : changes) {
    if (!change.is_dict()) {
      continue;
    }

    const auto& dict = change.GetDict();
    const base::Value::Dict* payload_dict = dict.FindDict("payload");
    if (!payload_dict) {
      continue;
    }

    const std::string* url_str = payload_dict->FindString("url");
    if (!url_str) {
      url_str = dict.FindString("entity_id");
    }
    if (!url_str) {
      continue;
    }

    GURL url(*url_str);
    if (!url.is_valid() || ProfileHasOpenTab(profile_, url)) {
      continue;
    }

    const bool active = payload_dict->FindBool("active").value_or(false);
    browser->OpenGURL(url, active ? WindowOpenDisposition::NEW_FOREGROUND_TAB
                                  : WindowOpenDisposition::NEW_BACKGROUND_TAB);
  }
}

void BrowserSyncService::ApplyExtensionChanges(
    const base::Value::List& changes) {
  auto* registry = extensions::ExtensionRegistry::Get(profile_);
  if (!registry) {
    return;
  }

  extensions::ChromeManagementAPIDelegate management_delegate;

  for (const auto& change : changes) {
    if (!change.is_dict()) {
      continue;
    }

    const auto& dict = change.GetDict();
    const base::Value::Dict* payload_dict = dict.FindDict("payload");
    const std::string* operation = dict.FindString("operation");
    if (!payload_dict || !operation) {
      continue;
    }

    const std::string* extension_id = payload_dict->FindString("extension_id");
    if (!extension_id) {
      extension_id = dict.FindString("entity_id");
    }
    if (!extension_id) {
      continue;
    }

    const extensions::Extension* installed_extension =
        registry->GetInstalledExtension(*extension_id);

    if (*operation == "Delete") {
      if (!installed_extension) {
        continue;
      }

      std::u16string error;
      management_delegate.UninstallExtension(
          profile_, *extension_id, extensions::UNINSTALL_REASON_SYNC, &error);
      continue;
    }

    if (!installed_extension) {
      LOG(INFO) << "[BrowserSyncService] Extension " << *extension_id
                << " not installed locally; skipping state sync";
      continue;
    }

    const bool enabled = payload_dict->FindBool("enabled").value_or(true);
    if (enabled) {
      management_delegate.EnableExtension(profile_, *extension_id);
    } else {
      management_delegate.DisableExtension(
          profile_, nullptr, *extension_id,
          extensions::disable_reason::DISABLE_USER_ACTION);
    }
  }
}

void BrowserSyncService::ApplySettingChanges(
    const base::Value::List& changes) {
  PrefService* prefs = profile_->GetPrefs();
  if (!prefs) {
    return;
  }

  for (const auto& change : changes) {
    if (!change.is_dict()) {
      continue;
    }

    const auto& dict = change.GetDict();
    const base::Value::Dict* payload_dict = dict.FindDict("payload");
    if (!payload_dict) {
      continue;
    }

    const std::string* pref_name = payload_dict->FindString("pref_name");
    const base::Value* value = payload_dict->Find("value");
    if (!pref_name || !value) {
      continue;
    }

    prefs->Set(*pref_name, value->Clone());
  }
}

// =============================================================================
// Serialize Bookmarks for Full Sync
// =============================================================================

std::string BrowserSyncService::SerializeBookmarks() {
  auto* bookmark_model =
      BookmarkModelFactory::GetForBrowserContext(profile_);
  if (!bookmark_model || !bookmark_model->loaded()) {
    return "[]";
  }

  base::Value::List changes;

  AppendBookmarkSubtreeChanges(bookmark_model->bookmark_bar_node(), &changes,
                               device_did_, &local_sequence_);
  AppendBookmarkSubtreeChanges(bookmark_model->other_node(), &changes,
                               device_did_, &local_sequence_);
  AppendBookmarkSubtreeChanges(bookmark_model->mobile_node(), &changes,
                               device_did_, &local_sequence_);

  std::string result;
  base::JSONWriter::Write(base::Value(std::move(changes)), &result);
  return result;
}

std::string BrowserSyncService::SerializeReadingList() {
  auto* reading_list_model =
      ReadingListModelFactory::GetForBrowserContext(profile_);
  if (!reading_list_model || !reading_list_model->loaded()) {
    return "[]";
  }

  base::Value::List changes;
  for (const GURL& url : reading_list_model->GetKeys()) {
    scoped_refptr<const ReadingListEntry> entry =
        reading_list_model->GetEntryByURL(url);
    if (!entry) {
      continue;
    }

    base::Value::Dict payload;
    payload.Set("url", entry->URL().spec());
    payload.Set("title", entry->Title());
    payload.Set("read", entry->IsRead());
    payload.Set("estimated_read_time_minutes",
                static_cast<int>(entry->EstimatedReadTime().InMinutes()));

    changes.Append(MakeSyncChange("ReadingList", "Create", entry->URL().spec(),
                                  std::move(payload), device_did_,
                                  &local_sequence_));
  }

  std::string result;
  base::JSONWriter::Write(base::Value(std::move(changes)), &result);
  return result;
}

std::string BrowserSyncService::SerializeOpenTabs() {
  base::Value::List changes;
  for (BrowserWindowInterface* browser : GetAllBrowserWindowInterfaces()) {
    if (!browser || browser->GetProfile() != profile_ ||
        !browser->GetTabStripModel()) {
      continue;
    }

    TabStripModel* tab_strip_model = browser->GetTabStripModel();
    for (int index = 0; index < tab_strip_model->count(); ++index) {
      content::WebContents* web_contents =
          tab_strip_model->GetWebContentsAt(index);
      if (!web_contents) {
        continue;
      }

      const GURL url = web_contents->GetVisibleURL().is_valid()
                           ? web_contents->GetVisibleURL()
                           : web_contents->GetLastCommittedURL();
      if (!url.is_valid()) {
        continue;
      }

      base::Value::Dict payload;
      payload.Set("url", url.spec());
      payload.Set("title", base::UTF16ToUTF8(web_contents->GetTitle()));
      payload.Set("index", index);
      payload.Set("active", index == tab_strip_model->active_index());

      changes.Append(MakeSyncChange("OpenTabs", "Create", url.spec(),
                                    std::move(payload), device_did_,
                                    &local_sequence_));
    }
  }

  std::string result;
  base::JSONWriter::Write(base::Value(std::move(changes)), &result);
  return result;
}

std::string BrowserSyncService::SerializeExtensions() {
  auto* registry = extensions::ExtensionRegistry::Get(profile_);
  if (!registry) {
    return "[]";
  }

  base::Value::List changes;

  for (const auto& extension : registry->enabled_extensions()) {
    base::Value::Dict payload;
    payload.Set("extension_id", extension->id());
    payload.Set("name", extension->name());
    payload.Set("enabled", true);
    changes.Append(MakeSyncChange("Extensions", "Create", extension->id(),
                                  std::move(payload), device_did_,
                                  &local_sequence_));
  }

  for (const auto& extension : registry->disabled_extensions()) {
    base::Value::Dict payload;
    payload.Set("extension_id", extension->id());
    payload.Set("name", extension->name());
    payload.Set("enabled", false);
    changes.Append(MakeSyncChange("Extensions", "Create", extension->id(),
                                  std::move(payload), device_did_,
                                  &local_sequence_));
  }

  std::string result;
  base::JSONWriter::Write(base::Value(std::move(changes)), &result);
  return result;
}

std::string BrowserSyncService::SerializeSettings() {
  PrefService* prefs = profile_->GetPrefs();
  if (!prefs) {
    return "[]";
  }

  base::Value::List changes;
  for (const char* pref_name : GetTrackedSettingPrefs()) {
    const base::Value& value = prefs->GetValue(pref_name);

    base::Value::Dict payload;
    payload.Set("pref_name", pref_name);
    payload.Set("value", value.Clone());

    changes.Append(MakeSyncChange("Settings", "Create", pref_name,
                                  std::move(payload), device_did_,
                                  &local_sequence_));
  }

  std::string result;
  base::JSONWriter::Write(base::Value(std::move(changes)), &result);
  return result;
}

std::string BrowserSyncService::SerializeHistoryResults(
    const history::QueryResults& results) {
  base::Value::List changes;

  for (const auto& result : results) {
    if (!result.url().is_valid()) {
      continue;
    }

    base::Value::Dict payload;
    payload.Set("url", result.url().spec());
    payload.Set("title", base::UTF16ToUTF8(result.title()));

    changes.Append(MakeSyncChange("History", "Create", result.url().spec(),
                                  std::move(payload), device_did_,
                                  &local_sequence_, result.visit_time()));
  }

  std::string serialized;
  base::JSONWriter::Write(base::Value(std::move(changes)), &serialized);
  return serialized;
}

}  // namespace ajna_wallet
