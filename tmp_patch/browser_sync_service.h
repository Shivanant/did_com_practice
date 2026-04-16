// Copyright 2025 Ajna Network
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef AJNA_CORE_SERVICES_WALLET_BROWSER_SYNC_SERVICE_H_
#define AJNA_CORE_SERVICES_WALLET_BROWSER_SYNC_SERVICE_H_

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "AjnaCore/services/wallet/sync_bridge_manager.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/observer_list.h"
#include "base/scoped_observation.h"
#include "base/task/cancelable_task_tracker.h"
#include "base/timer/timer.h"
#include "base/values.h"
#include "chrome/browser/profiles/profile_observer.h"
#include "chrome/browser/ui/browser_window/public/browser_collection.h"
#include "chrome/browser/ui/browser_window/public/browser_collection_observer.h"
#include "chrome/browser/ui/tabs/tab_strip_model_observer.h"
#include "components/bookmarks/browser/bookmark_model_observer.h"
#include "components/history/core/browser/history_service_observer.h"
#include "components/history/core/browser/history_types.h"
#include "components/prefs/pref_change_registrar.h"
#include "components/reading_list/core/reading_list_model_observer.h"
#include "extensions/browser/extension_registry_observer.h"

class BrowserWindowInterface;
class Profile;
class ReadingListModel;

namespace content {
class BrowserContext;
}  // namespace content

namespace bookmarks {
class BookmarkModel;
class BookmarkNode;
}  // namespace bookmarks

namespace history {
class HistoryService;
}  // namespace history

namespace extensions {
class Extension;
class ExtensionRegistry;
enum class UnloadedExtensionReason;
}  // namespace extensions

namespace ajna_wallet {

struct SyncPartner {
  SyncPartner();
  SyncPartner(const SyncPartner&);
  SyncPartner& operator=(const SyncPartner&);
  SyncPartner(SyncPartner&&);
  SyncPartner& operator=(SyncPartner&&);
  ~SyncPartner();

  std::string connection_id;
  std::string device_name;
  std::string device_type;  // "desktop" / "ios" / "android"
  std::string paired_at;
};

struct PendingPartnerRequest {
  PendingPartnerRequest();
  PendingPartnerRequest(const PendingPartnerRequest&);
  PendingPartnerRequest& operator=(const PendingPartnerRequest&);
  PendingPartnerRequest(PendingPartnerRequest&&);
  PendingPartnerRequest& operator=(PendingPartnerRequest&&);
  ~PendingPartnerRequest();

  std::string connection_id;
  std::string device_name;
  std::string device_type;
};

// Per-profile singleton that manages P2P browser sync over DIDComm.
//
// Uses SyncBridgeManager on top of the messages bridge, never the wallet
// bridge. The sync bridge auto-creates without user auth, uses goal-based
// invitations for sync-only pairing, and provides DIDComm + mediator routing
// for P2P sync.
//
// Lifecycle:
//   1. GetForProfile() creates singleton, registers as SyncBridgeManager
//      observer, calls EnsureInitialized()
//   2. OnBridgeReady() fires -> Initialize() sets up sync module + observers
//   3. BookmarkModel/HistoryService changes → debounce → push to partners
//   4. Incoming sync events -> apply to local data stores
class BrowserSyncService : public SyncBridgeManager::Observer,
                            public ProfileObserver,
                            public bookmarks::BookmarkModelObserver,
                            public history::HistoryServiceObserver,
                            public ReadingListModelObserver,
                            public BrowserCollectionObserver,
                            public TabStripModelObserver,
                            public extensions::ExtensionRegistryObserver {
 public:
  class Observer : public base::CheckedObserver {
   public:
    virtual void OnSyncPartnerAdded(const SyncPartner& partner) {}
    virtual void OnSyncPartnerRemoved(const std::string& connection_id) {}
    virtual void OnSyncStateChanged(bool syncing) {}
    virtual void OnIncomingPartnerRequest(
        const PendingPartnerRequest& request) {}
    virtual void OnPartnerRequestAccepted(
        const std::string& connection_id) {}
  };

  // Get or create the service for a given profile.
  static BrowserSyncService* GetForProfile(Profile* profile);
  // Get existing service for a profile without creating a new one.
  static BrowserSyncService* FindForProfile(Profile* profile);

  // Destroy all services (call during browser shutdown).
  static void DestroyAll();

  ~BrowserSyncService() override;

  BrowserSyncService(const BrowserSyncService&) = delete;
  BrowserSyncService& operator=(const BrowserSyncService&) = delete;

  // ----- Partner Management -----

  // Send a partner request over an existing DIDComm connection.
  void SendPartnerRequest(const std::string& connection_id,
                          const std::string& device_name,
                          const std::string& device_type);

  // Accept an incoming partner request.
  void AcceptPartnerRequest(const std::string& connection_id);

  // Decline an incoming partner request.
  void DeclinePartnerRequest(const std::string& connection_id);

  // Remove a sync partner.
  void RemoveSyncPartner(const std::string& connection_id);

  // Get all current sync partners.
  std::vector<SyncPartner> GetSyncPartners();

  // Get pending (unanswered) partner requests.
  std::vector<PendingPartnerRequest> GetPendingPartnerRequests() const;

  // ----- Data Type Toggles -----

  void SetDataTypeEnabled(const std::string& type, bool enabled);
  bool IsDataTypeEnabled(const std::string& type) const;

  // ----- Invitation (delegates to Sync bridge) -----

  // Create an OOB invitation URL for device pairing.
  std::optional<std::string> CreateInvitation();

  // Receive/accept an OOB invitation URL.
  // Returns the new connection ID on success.
  std::optional<std::string> ReceiveInvitation(const std::string& url);

  // Get all sync-scoped DIDComm connections that are not yet sync partners.
  std::string GetAvailableConnections();

  // ----- Sync Control -----

  // Trigger immediate sync with all partners.
  void SyncNow();

  bool IsReady() const { return initialized_; }

  // ----- Observer Management -----

  void AddObserver(Observer* observer);
  void RemoveObserver(Observer* observer);

 private:
  explicit BrowserSyncService(Profile* profile);

  // ----- SyncBridgeManager::Observer -----
  void OnBridgeReady() override;
  void OnBridgeError(const std::string& error) override;
  void OnAgentEvent(const std::string& event_type,
                    const std::string& event_json) override;
  void OnSyncConnectionsChanged() override;

  // ----- bookmarks::BookmarkModelObserver (pure virtuals) -----
  void BookmarkModelLoaded(bool ids_reassigned) override;
  void BookmarkModelBeingDeleted() override;
  void BookmarkNodeMoved(const bookmarks::BookmarkNode* old_parent,
                         size_t old_index,
                         const bookmarks::BookmarkNode* new_parent,
                         size_t new_index) override;
  void BookmarkNodeAdded(const bookmarks::BookmarkNode* parent,
                         size_t index,
                         bool added_by_user) override;
  void BookmarkNodeRemoved(const bookmarks::BookmarkNode* parent,
                           size_t old_index,
                           const bookmarks::BookmarkNode* node,
                           const std::set<GURL>& no_longer_bookmarked,
                           const base::Location& location) override;
  void BookmarkNodeChanged(const bookmarks::BookmarkNode* node) override;
  void BookmarkNodeFaviconChanged(
      const bookmarks::BookmarkNode* node) override;
  void BookmarkNodeChildrenReordered(
      const bookmarks::BookmarkNode* node) override;
  void BookmarkAllUserNodesRemoved(const std::set<GURL>& removed_urls,
                                   const base::Location& location) override;

  // ----- history::HistoryServiceObserver -----
  void OnURLVisited(history::HistoryService* history_service,
                    const history::VisitedURLInfo& visited_url_info) override;
  void HistoryServiceBeingDeleted(
      history::HistoryService* history_service) override;
  void OnHistoryDeletions(
      history::HistoryService* history_service,
      const history::DeletionInfo& deletion_info) override;

  // ----- ReadingListModelObserver -----
  void ReadingListModelLoaded(const ReadingListModel* model) override;
  void ReadingListModelBeingShutdown(const ReadingListModel* model) override;
  void ReadingListDidAddEntry(const ReadingListModel* model,
                              const GURL& url,
                              reading_list::EntrySource source) override;
  void ReadingListDidRemoveEntry(const ReadingListModel* model,
                                 const GURL& url) override;
  void ReadingListDidUpdateEntry(const ReadingListModel* model,
                                 const GURL& url) override;

  // ----- BrowserCollectionObserver -----
  void OnBrowserCreated(BrowserWindowInterface* browser) override;
  void OnBrowserClosed(BrowserWindowInterface* browser) override;

  // ----- TabStripModelObserver -----
  void OnTabStripModelChanged(TabStripModel* tab_strip_model,
                              const TabStripModelChange& change,
                              const TabStripSelectionChange& selection) override;
  void OnTabStripModelDestroyed(TabStripModel* tab_strip_model) override;

  // ----- extensions::ExtensionRegistryObserver -----
  void OnExtensionLoaded(content::BrowserContext* browser_context,
                         const extensions::Extension* extension) override;
  void OnExtensionUnloaded(
      content::BrowserContext* browser_context,
      const extensions::Extension* extension,
      extensions::UnloadedExtensionReason reason) override;
  void OnExtensionInstalled(content::BrowserContext* browser_context,
                            const extensions::Extension* extension,
                            bool is_update) override;
  void OnExtensionUninstalled(content::BrowserContext* browser_context,
                              const extensions::Extension* extension,
                              extensions::UninstallReason reason) override;
  void OnShutdown(extensions::ExtensionRegistry* registry) override;

  // ----- ProfileObserver -----
  void OnProfileWillBeDestroyed(Profile* profile) override;

  // ----- Internal -----

  // Called from OnBridgeReady to set up sync module and observers.
  void Initialize();
  void ShutdownForProfile();

  // Get the sync-scoped bridge backed by the shared messages agent.
  WalletFFIBridge* GetSyncBridge();

  // Process incoming FFI events (sync.push_received, sync.partner_request, etc.)
  void OnSyncEvent(const std::string& event_type,
                   const std::string& event_json);
  void PushSnapshotToConnection(const std::string& connection_id,
                                const std::vector<std::string>& data_types);
  void RequestHistorySnapshot(
      const std::optional<std::string>& target_connection_id);
  void OnHistorySnapshotReady(const std::optional<std::string>& target_connection_id,
                              history::QueryResults results);

  bool IsConnectionReadyForPartnerRequest(
      WalletFFIBridge* bridge,
      const std::string& connection_id) const;
  bool SendPartnerRequestNow(WalletFFIBridge* bridge,
                             const std::string& connection_id,
                             const std::string& device_name,
                             const std::string& device_type);
  void FlushPendingPartnerRequests();
  void SchedulePendingPartnerRequestFlush();

  // Enqueue a local change for debounced push to partners.
  void EnqueueChange(const std::string& change_json);
  void QueueSnapshotDataType(const std::string& data_type);

  // Flush all pending changes to all partners.
  void FlushPendingChanges();

  // Broadcast changes JSON to all sync partners.
  void BroadcastToPartners(const std::string& changes_json);
  void PushChangesToConnection(const std::string& connection_id,
                               const std::string& changes_json);
  std::vector<std::string> GetEnabledDataTypes() const;
  void ReconcilePersistedSyncPartners();
  bool EnsureSyncPartnerRegistered(
      const ConnectionInfo& connection,
      std::set<std::string>* known_partner_ids = nullptr);
  std::optional<ConnectionInfo> FindPersistedSyncConnection(
      const std::string& connection_id) const;

  // Apply incoming bookmark changes from a partner.
  void ApplyBookmarkChanges(const base::Value::List& changes);

  // Apply incoming history changes from a partner.
  void ApplyHistoryChanges(const base::Value::List& changes);
  void ApplyReadingListChanges(const base::Value::List& changes);
  void ApplyOpenTabsChanges(const base::Value::List& changes);
  void ApplyExtensionChanges(const base::Value::List& changes);
  void ApplySettingChanges(const base::Value::List& changes);

  // Serialize local bookmarks for full sync.
  std::string SerializeBookmarks();
  std::string SerializeReadingList();
  std::string SerializeOpenTabs();
  std::string SerializeExtensions();
  std::string SerializeSettings();
  std::string SerializeHistoryResults(const history::QueryResults& results);
  void OnTrackedSettingChanged(const std::string& pref_name);
  void ObserveExistingBrowsers();
  void StartObservingBrowser(BrowserWindowInterface* browser);
  void StopObservingBrowser(BrowserWindowInterface* browser);

  raw_ptr<Profile> profile_;
  bool initialized_ = false;
  bool shutting_down_ = false;

  // Guard: set true while applying remote changes to prevent echo.
  bool applying_remote_ = false;

  // Local device DID (from agent's public DID, used as device_did in changes).
  std::string device_did_;

  // Monotonically increasing sequence number for outgoing changes.
  uint64_t local_sequence_ = 0;

  base::ObserverList<Observer> observers_;
  std::vector<PendingPartnerRequest> pending_requests_;
  std::map<std::string, SyncPartner> pending_outgoing_partner_requests_;

  // Debounce timer for local changes.
  base::OneShotTimer debounce_timer_;
  base::OneShotTimer pending_partner_request_retry_timer_;
  std::vector<std::string> pending_changes_;
  std::set<std::string> pending_snapshot_types_;
  base::CancelableTaskTracker history_query_task_tracker_;
  PrefChangeRegistrar pref_change_registrar_;
  base::ScopedObservation<Profile, ProfileObserver> profile_observation_{this};
  base::ScopedObservation<bookmarks::BookmarkModel,
                          bookmarks::BookmarkModelObserver>
      bookmark_model_observation_{this};
  base::ScopedObservation<history::HistoryService,
                          history::HistoryServiceObserver>
      history_service_observation_{this};
  base::ScopedObservation<ReadingListModel, ReadingListModelObserver>
      reading_list_model_observation_{this};
  base::ScopedObservation<extensions::ExtensionRegistry,
                          extensions::ExtensionRegistryObserver>
      extension_registry_observation_{this};
  base::ScopedObservation<BrowserCollection, BrowserCollectionObserver>
      browser_collection_observation_{this};
  std::set<TabStripModel*> observed_tab_strip_models_;

  // Per-profile singleton map.
  static std::map<Profile*, std::unique_ptr<BrowserSyncService>>& GetMap();

  // weak_factory_ must be the last member.
  base::WeakPtrFactory<BrowserSyncService> weak_factory_{this};
};

}  // namespace ajna_wallet

#endif  // AJNA_CORE_SERVICES_WALLET_BROWSER_SYNC_SERVICE_H_
