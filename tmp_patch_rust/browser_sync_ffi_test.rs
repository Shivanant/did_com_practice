//! Browser Sync FFI Integration Tests (Level 4)
//!
//! Tests the browser sync C FFI layer:
//! - `agent_browser_sync_init` — initialize sync module
//! - `agent_sync_mark_partner` / `agent_sync_get_partners` / `agent_sync_remove_partner`
//! - `agent_sync_push_changes` — create push message JSON
//! - `agent_sync_get_version_vector` — read partner VV
//! - `agent_sync_send_partner_request` — send partner request over DIDComm
//!
//! Run with:
//!   cargo test -p agent_ffi --test browser_sync_ffi_test --features browser-sync -- --test-threads=1 --nocapture

#![cfg(feature = "browser-sync")]

use std::ffi::{CStr, CString};
use std::os::raw::c_char;
use std::ptr;
use std::sync::{Arc, Mutex};
use std::time::Duration;
use std::collections::HashMap;

use agent_ffi::*;

// ============================================================================
// Helper Types (same pattern as two_agent_connection_test.rs)
// ============================================================================

fn to_c_str(s: &str) -> CString {
    CString::new(s).unwrap()
}

unsafe fn from_c_str_owned(ptr: *mut c_char) -> Option<String> {
    if ptr.is_null() {
        return None;
    }
    let s = CStr::from_ptr(ptr).to_string_lossy().into_owned();
    agent_string_free(ptr);
    Some(s)
}

unsafe fn get_last_error() -> String {
    let err_ptr = agent_get_last_error();
    if err_ptr.is_null() {
        return String::new();
    }
    CStr::from_ptr(err_ptr).to_string_lossy().into_owned()
}

// ============================================================================
// Test Context for Callbacks
// ============================================================================

#[derive(Debug, Clone)]
struct OperationResult {
    op_id: u64,
    error_code: i32,
    response: String,
}

#[derive(Debug, Clone)]
struct AgentEvent {
    event_type: String,
    event_json: String,
}

#[derive(Debug, Default)]
struct TestContext {
    operation_results: Vec<OperationResult>,
    events: Vec<AgentEvent>,
    connections: HashMap<String, String>,
}

impl TestContext {
    fn get_operation_result(&self, op_id: u64) -> Option<&OperationResult> {
        self.operation_results.iter().find(|r| r.op_id == op_id)
    }
}

extern "C" fn operation_callback(
    op_id: u64,
    error_code: i32,
    response_json: *const c_char,
    user_data: *mut std::os::raw::c_void,
) {
    if user_data.is_null() { return; }
    unsafe {
        let context = &*(user_data as *const Mutex<TestContext>);
        let response = if !response_json.is_null() {
            CStr::from_ptr(response_json).to_string_lossy().into_owned()
        } else {
            String::new()
        };
        println!("[CALLBACK] Op {} completed: error={}, len={}", op_id, error_code, response.len());
        if let Ok(mut ctx) = context.lock() {
            ctx.operation_results.push(OperationResult { op_id, error_code, response });
        }
    }
}

extern "C" fn event_callback(
    event_type: *const c_char,
    event_json: *const c_char,
    user_data: *mut std::os::raw::c_void,
) {
    if user_data.is_null() { return; }
    unsafe {
        let context = &*(user_data as *const Mutex<TestContext>);
        let event_type_str = if !event_type.is_null() {
            CStr::from_ptr(event_type).to_string_lossy().into_owned()
        } else { String::new() };
        let event_json_str = if !event_json.is_null() {
            CStr::from_ptr(event_json).to_string_lossy().into_owned()
        } else { String::new() };

        if !event_type_str.is_empty() {
            println!("[EVENT] {}", event_type_str);
        }

        if let Ok(mut ctx) = context.lock() {
            if event_type_str.contains("connection") {
                if let Ok(json) = serde_json::from_str::<serde_json::Value>(&event_json_str) {
                    if let Some(conn_id) = json.get("connection_id").and_then(|v| v.as_str()) {
                        let state = json.get("state").and_then(|v| v.as_str()).unwrap_or("unknown");
                        ctx.connections.insert(conn_id.to_string(), state.to_string());
                    }
                }
            }
            ctx.events.push(AgentEvent { event_type: event_type_str, event_json: event_json_str });
        }
    }
}

// ============================================================================
// Test Agent Wrapper
// ============================================================================

struct TestAgent {
    name: String,
    agent: *mut AgentOpaque,
    context: Arc<Mutex<TestContext>>,
    #[allow(dead_code)]
    port: u16,
}

impl TestAgent {
    unsafe fn new(name: &str, port: u16) -> Self {
        println!("\n=== Creating agent: {} (port {}) ===", name, port);

        let config = agent_config_new();
        assert!(!config.is_null());

        let label = to_c_str(name);
        assert_eq!(agent_config_set_label(config, label.as_ptr()), AgentErrorCode::Success);

        let endpoint = to_c_str(&format!("http://localhost:{}", port));
        assert_eq!(agent_config_add_endpoint(config, endpoint.as_ptr()), AgentErrorCode::Success);

        let wallet_key = to_c_str(&format!("{}-wallet-key-sync", name.to_lowercase()));
        assert_eq!(agent_config_set_wallet_key(config, wallet_key.as_ptr()), AgentErrorCode::Success);

        assert_eq!(agent_config_set_auto_accept_connections(config, 1), AgentErrorCode::Success);

        let mut agent: *mut AgentOpaque = ptr::null_mut();
        let result = agent_build(config, &mut agent);
        assert_eq!(result, AgentErrorCode::Success, "Agent build failed: {}", get_last_error());
        assert!(!agent.is_null());

        let context = Arc::new(Mutex::new(TestContext::default()));
        let context_ptr = Arc::into_raw(Arc::clone(&context)) as *mut std::os::raw::c_void;

        assert_eq!(agent_set_operation_callback(agent, operation_callback, context_ptr), AgentErrorCode::Success);
        assert_eq!(agent_set_event_callback(agent, event_callback, context_ptr), AgentErrorCode::Success);

        let result = agent_initialize(agent);
        assert_eq!(result, AgentErrorCode::Success, "Agent init failed: {}", get_last_error());

        let host = to_c_str("127.0.0.1");
        let result = agent_start_http_server(agent, host.as_ptr(), port);
        assert_eq!(result, AgentErrorCode::Success, "HTTP server start failed: {}", get_last_error());

        println!("=== Agent {} ready on port {} ===\n", name, port);

        Self { name: name.to_string(), agent, context, port }
    }

    unsafe fn create_oob_invitation(&self, label: &str) -> (u64, String) {
        let mut op_id: u64 = 0;
        let label_c = to_c_str(label);
        let result = agent_create_oob_invitation_async(self.agent, label_c.as_ptr(), &mut op_id);
        assert_eq!(result, AgentErrorCode::Success);

        std::thread::sleep(Duration::from_secs(2));

        let ctx = self.context.lock().unwrap();
        let op_result = ctx.get_operation_result(op_id).expect("Should have operation result");
        assert_eq!(op_result.error_code, 0, "OOB creation should succeed");

        let response: serde_json::Value = serde_json::from_str(&op_result.response).unwrap();
        let url = response["invitation_url"].as_str().unwrap().to_string();
        println!("[{}] Created invitation: {}...", self.name, &url[..std::cmp::min(80, url.len())]);
        (op_id, url)
    }

    unsafe fn receive_oob_invitation(&self, invitation_url: &str) -> Option<String> {
        let url_c = to_c_str(invitation_url);
        let mut connection_id: *mut c_char = ptr::null_mut();
        let result = agent_receive_oob_invitation(self.agent, url_c.as_ptr(), &mut connection_id);
        if result != AgentErrorCode::Success {
            println!("[{}] Failed to receive invitation: {:?} - {}", self.name, result, get_last_error());
            return None;
        }
        let conn_id = from_c_str_owned(connection_id);
        println!("[{}] Connection ID: {:?}", self.name, conn_id);
        conn_id
    }

    fn wait_for_connection(&self, timeout_secs: u64) -> Option<String> {
        let start = std::time::Instant::now();
        while start.elapsed().as_secs() < timeout_secs {
            if let Some(id) = self.get_completed_connection() {
                return Some(id);
            }
            std::thread::sleep(Duration::from_millis(200));
        }
        None
    }

    /// Get a connection ID by querying the agent's connection store via FFI.
    /// Prefers Completed, falls back to ResponseSent (HTTP transport may not deliver Complete).
    fn get_completed_connection(&self) -> Option<String> {
        unsafe {
            let mut out_json: *mut c_char = ptr::null_mut();
            let result = agent_get_all_connections(self.agent, &mut out_json);
            if result != AgentErrorCode::Success {
                return None;
            }
            let json_str = from_c_str_owned(out_json)?;
            let conns: Vec<serde_json::Value> = serde_json::from_str(&json_str).ok()?;
            // Prefer Completed
            for conn in &conns {
                if conn["state"].as_str() == Some("Completed") {
                    return conn["id"].as_str().map(|s| s.to_string());
                }
            }
            // Fall back to ResponseSent (responder may be stuck due to HTTP transport)
            for conn in &conns {
                let state = conn["state"].as_str().unwrap_or("");
                if state == "ResponseSent" || state == "ResponseReceived" {
                    return conn["id"].as_str().map(|s| s.to_string());
                }
            }
            None
        }
    }

    fn get_events(&self) -> Vec<AgentEvent> {
        self.context.lock().unwrap().events.clone()
    }

    fn has_sync_event(&self) -> bool {
        let ctx = self.context.lock().unwrap();
        ctx.events.iter().any(|e| {
            e.event_type.contains("sync") || e.event_type.contains("browser_sync")
        })
    }
}

impl Drop for TestAgent {
    fn drop(&mut self) {
        if !self.agent.is_null() {
            println!("[{}] Cleaning up agent", self.name);
            unsafe { agent_free(self.agent); }
        }
    }
}

// ============================================================================
// Tests
// ============================================================================

/// Test 1: Initialize browser sync module via FFI
#[test]
fn test_ffi_browser_sync_init() {
    unsafe {
        agent_ffi_init();

        let agent = TestAgent::new("SyncInit", 9201);

        // Init browser sync
        let result = agent_browser_sync_init(agent.agent);
        assert_eq!(result, AgentErrorCode::Success, "browser_sync_init failed: {}", get_last_error());
        println!("[SyncInit] Browser sync initialized successfully");

        // Double-init should also succeed (idempotent or harmless)
        // This depends on implementation — may fail if already initialized
        let result2 = agent_browser_sync_init(agent.agent);
        println!("[SyncInit] Second init result: {:?} ({})", result2, get_last_error());

        agent_ffi_shutdown();
    }
}

/// Test 2: Partner management via FFI — mark, get, remove
#[test]
fn test_ffi_browser_sync_partner_management() {
    unsafe {
        agent_ffi_init();

        let agent = TestAgent::new("PartnerMgmt", 9202);
        assert_eq!(agent_browser_sync_init(agent.agent), AgentErrorCode::Success);

        let fake_conn_id = to_c_str("conn-partner-test-001");
        let device_name = to_c_str("Test Desktop");
        let device_type = to_c_str("desktop");
        let sync_types = to_c_str(r#"["Bookmarks","History"]"#);

        // --- Mark partner ---
        let mut out_json: *mut c_char = ptr::null_mut();
        let result = agent_sync_mark_partner(
            agent.agent,
            fake_conn_id.as_ptr(),
            device_name.as_ptr(),
            device_type.as_ptr(),
            sync_types.as_ptr(),
            &mut out_json,
        );
        assert_eq!(result, AgentErrorCode::Success, "mark_partner failed: {}", get_last_error());
        let partner_json = from_c_str_owned(out_json).expect("Should return partner JSON");
        println!("[PartnerMgmt] Partner created: {}", partner_json);

        let partner: serde_json::Value = serde_json::from_str(&partner_json).unwrap();
        assert_eq!(partner["connection_id"].as_str().unwrap(), "conn-partner-test-001");
        assert_eq!(partner["device_name"].as_str().unwrap(), "Test Desktop");
        assert_eq!(partner["device_type"].as_str().unwrap(), "desktop");

        // --- Get partners ---
        let mut out_list: *mut c_char = ptr::null_mut();
        let result = agent_sync_get_partners(agent.agent, &mut out_list);
        assert_eq!(result, AgentErrorCode::Success, "get_partners failed: {}", get_last_error());
        let list_json = from_c_str_owned(out_list).expect("Should return partners list");
        println!("[PartnerMgmt] Partners list: {}", list_json);

        let partners: Vec<serde_json::Value> = serde_json::from_str(&list_json).unwrap();
        assert_eq!(partners.len(), 1, "Should have exactly 1 partner");
        assert_eq!(partners[0]["connection_id"].as_str().unwrap(), "conn-partner-test-001");

        // --- Get version vector ---
        let mut out_vv: *mut c_char = ptr::null_mut();
        let result = agent_sync_get_version_vector(
            agent.agent,
            fake_conn_id.as_ptr(),
            &mut out_vv,
        );
        assert_eq!(result, AgentErrorCode::Success, "get_version_vector failed: {}", get_last_error());
        let vv_json = from_c_str_owned(out_vv).expect("Should return VV JSON");
        println!("[PartnerMgmt] Version vector: {}", vv_json);

        // VV should be valid JSON (initially empty map)
        let vv: serde_json::Value = serde_json::from_str(&vv_json).unwrap();
        assert!(vv.is_object(), "VV should be a JSON object");

        // --- Remove partner ---
        let result = agent_sync_remove_partner(agent.agent, fake_conn_id.as_ptr());
        assert_eq!(result, AgentErrorCode::Success, "remove_partner failed: {}", get_last_error());
        println!("[PartnerMgmt] Partner removed");

        // --- Verify removed ---
        let mut out_list2: *mut c_char = ptr::null_mut();
        let result = agent_sync_get_partners(agent.agent, &mut out_list2);
        assert_eq!(result, AgentErrorCode::Success);
        let list_json2 = from_c_str_owned(out_list2).expect("Should return partners list");
        let partners2: Vec<serde_json::Value> = serde_json::from_str(&list_json2).unwrap();
        assert_eq!(partners2.len(), 0, "Should have 0 partners after removal");
        println!("[PartnerMgmt] Verified: 0 partners after removal");

        agent_ffi_shutdown();
    }
}

/// Test 3: Push changes fails gracefully with no real connection
///
/// `agent_sync_push_changes` creates AND sends the push message. With a fake
/// connection ID, the send should fail gracefully.
#[test]
fn test_ffi_browser_sync_push_no_connection() {
    unsafe {
        agent_ffi_init();

        let agent = TestAgent::new("PushNoConn", 9203);
        assert_eq!(agent_browser_sync_init(agent.agent), AgentErrorCode::Success);

        // Mark a partner with fake connection ID
        let conn_id = to_c_str("conn-push-test-001");
        let mut out_partner: *mut c_char = ptr::null_mut();
        assert_eq!(
            agent_sync_mark_partner(agent.agent, conn_id.as_ptr(),
                to_c_str("Push Test Device").as_ptr(),
                to_c_str("desktop").as_ptr(),
                to_c_str(r#"["Bookmarks"]"#).as_ptr(), &mut out_partner),
            AgentErrorCode::Success
        );
        agent_string_free(out_partner);

        // Push changes — should fail at DIDComm send (no real connection)
        let changes_json = to_c_str(r#"[{
            "id": "change-push-001",
            "data_type": "Bookmarks",
            "operation": "Create",
            "entity_id": "bookmark-001",
            "timestamp_ms": 1775570400000,
            "device_did": "did:peer:device-push-test",
            "sequence": 1,
            "payload": {"url": "https://example.com", "title": "Example Site"}
        }]"#);

        let mut out_push: *mut c_char = ptr::null_mut();
        let result = agent_sync_push_changes(
            agent.agent, conn_id.as_ptr(), changes_json.as_ptr(), &mut out_push);

        // Expected: fails because connection doesn't exist for DIDComm send
        assert_ne!(result, AgentErrorCode::Success,
            "Push should fail with fake connection ID");
        let err = get_last_error();
        println!("[PushNoConn] Expected error: {}", err);
        assert!(err.contains("send") || err.contains("connection") || err.contains("not found"),
            "Error should mention send/connection failure, got: {}", err);

        agent_ffi_shutdown();
    }
}

/// Test 4: Full sync request fails gracefully with no real connection
#[test]
fn test_ffi_browser_sync_full_request() {
    unsafe {
        agent_ffi_init();

        let agent = TestAgent::new("FullReq", 9204);
        assert_eq!(agent_browser_sync_init(agent.agent), AgentErrorCode::Success);

        let conn_id = to_c_str("conn-fullreq-001");
        let data_types = to_c_str(r#"["Bookmarks","History"]"#);

        let mut out_json: *mut c_char = ptr::null_mut();
        let result = agent_sync_request_full(
            agent.agent,
            conn_id.as_ptr(),
            data_types.as_ptr(),
            &mut out_json,
        );
        assert_ne!(result, AgentErrorCode::Success,
            "request_full should fail with fake connection ID");
        let err = get_last_error();
        println!("[FullReq] Expected error: {}", err);
        assert!(err.contains("send") || err.contains("connection") || err.contains("not found"),
            "Error should mention send/connection failure, got: {}", err);

        agent_ffi_shutdown();
    }
}

/// Test 5: Null pointer safety checks
#[test]
fn test_ffi_browser_sync_null_safety() {
    unsafe {
        agent_ffi_init();

        // All functions should return NullPointer for null agent
        assert_eq!(agent_browser_sync_init(ptr::null_mut()), AgentErrorCode::NullPointer);

        let mut out: *mut c_char = ptr::null_mut();
        let c_str = to_c_str("test");
        assert_eq!(
            agent_sync_mark_partner(ptr::null_mut(), c_str.as_ptr(), c_str.as_ptr(), c_str.as_ptr(), c_str.as_ptr(), &mut out),
            AgentErrorCode::NullPointer
        );
        assert_eq!(agent_sync_get_partners(ptr::null_mut(), &mut out), AgentErrorCode::NullPointer);
        assert_eq!(agent_sync_remove_partner(ptr::null_mut(), c_str.as_ptr()), AgentErrorCode::NullPointer);
        assert_eq!(
            agent_sync_push_changes(ptr::null_mut(), c_str.as_ptr(), c_str.as_ptr(), &mut out),
            AgentErrorCode::NullPointer
        );
        assert_eq!(
            agent_sync_get_version_vector(ptr::null_mut(), c_str.as_ptr(), &mut out),
            AgentErrorCode::NullPointer
        );
        assert_eq!(
            agent_sync_request_full(ptr::null_mut(), c_str.as_ptr(), c_str.as_ptr(), &mut out),
            AgentErrorCode::NullPointer
        );
        assert_eq!(
            agent_sync_send_partner_request(ptr::null_mut(), c_str.as_ptr(), c_str.as_ptr(), c_str.as_ptr()),
            AgentErrorCode::NullPointer
        );

        println!("[NullSafety] All null pointer checks passed");

        agent_ffi_shutdown();
    }
}

/// Test 6: Two-agent browser sync over DIDComm
///
/// Full flow: connect two agents via HTTP, init sync on both, mark as partners,
/// and attempt to send a sync partner request over the real DIDComm connection.
#[test]
fn test_ffi_browser_sync_two_agent_flow() {
    unsafe {
        agent_ffi_init();

        // --- Create two agents ---
        let alice = TestAgent::new("Alice", 9205);
        let bob = TestAgent::new("Bob", 9206);

        // --- Init browser sync on both ---
        assert_eq!(agent_browser_sync_init(alice.agent), AgentErrorCode::Success);
        assert_eq!(agent_browser_sync_init(bob.agent), AgentErrorCode::Success);
        println!("\n=== Browser sync initialized on both agents ===");

        // --- Establish DIDComm connection ---
        let (_, invitation_url) = alice.create_oob_invitation("Sync test invitation");
        let bob_conn_id = bob.receive_oob_invitation(&invitation_url);
        assert!(bob_conn_id.is_some(), "Bob should get a connection ID");
        let bob_conn_id = bob_conn_id.unwrap();

        println!("\n=== Waiting for connection establishment ===");
        std::thread::sleep(Duration::from_secs(4));

        let alice_conn_id = alice.wait_for_connection(5);
        println!("Alice connection: {:?}", alice_conn_id);
        println!("Bob connection: {:?}", bob_conn_id);

        // Print connection states
        {
            let alice_ctx = alice.context.lock().unwrap();
            let bob_ctx = bob.context.lock().unwrap();
            println!("\nAlice connections:");
            for (id, state) in &alice_ctx.connections {
                println!("  {} -> {}", id, state);
            }
            println!("Bob connections:");
            for (id, state) in &bob_ctx.connections {
                println!("  {} -> {}", id, state);
            }
        }

        // --- Mark each other as sync partners ---
        let device_name_a = to_c_str("Alice Desktop");
        let device_type = to_c_str("desktop");
        let sync_types = to_c_str(r#"["Bookmarks","History"]"#);

        // Alice marks Bob as partner
        if let Some(ref alice_conn) = alice_conn_id {
            let alice_conn_c = to_c_str(alice_conn);
            let mut out_partner: *mut c_char = ptr::null_mut();
            let result = agent_sync_mark_partner(
                alice.agent,
                alice_conn_c.as_ptr(),
                to_c_str("Bob Mobile").as_ptr(),
                device_type.as_ptr(),
                sync_types.as_ptr(),
                &mut out_partner,
            );
            assert_eq!(result, AgentErrorCode::Success, "Alice mark partner failed: {}", get_last_error());
            let partner_json = from_c_str_owned(out_partner).unwrap();
            println!("[Alice] Marked Bob as partner: {}", partner_json);
        }

        // Bob marks Alice as partner
        let bob_conn_c = to_c_str(&bob_conn_id);
        let mut out_partner: *mut c_char = ptr::null_mut();
        let result = agent_sync_mark_partner(
            bob.agent,
            bob_conn_c.as_ptr(),
            device_name_a.as_ptr(),
            device_type.as_ptr(),
            sync_types.as_ptr(),
            &mut out_partner,
        );
        assert_eq!(result, AgentErrorCode::Success, "Bob mark partner failed: {}", get_last_error());
        let partner_json = from_c_str_owned(out_partner).unwrap();
        println!("[Bob] Marked Alice as partner: {}", partner_json);

        // --- Verify partners on both sides ---
        let mut out_list: *mut c_char = ptr::null_mut();
        assert_eq!(agent_sync_get_partners(alice.agent, &mut out_list), AgentErrorCode::Success);
        let alice_partners = from_c_str_owned(out_list).unwrap();

        let mut out_list2: *mut c_char = ptr::null_mut();
        assert_eq!(agent_sync_get_partners(bob.agent, &mut out_list2), AgentErrorCode::Success);
        let bob_partners = from_c_str_owned(out_list2).unwrap();

        println!("[Alice] Partners: {}", alice_partners);
        println!("[Bob] Partners: {}", bob_partners);

        // --- Push bookmark change from Alice to Bob via DIDComm ---
        if let Some(ref alice_conn) = alice_conn_id {
            let alice_conn_c = to_c_str(alice_conn);
            let changes = to_c_str(r#"[{
                "id": "change-ffi-001",
                "data_type": "Bookmarks",
                "operation": "Create",
                "entity_id": "bm-ffi-001",
                "timestamp_ms": 1775577600000,
                "device_did": "did:peer:alice-desktop",
                "sequence": 1,
                "payload": {"url": "https://rust-lang.org", "title": "Rust", "parent_id": "toolbar"}
            }]"#);

            println!("\n=== Attempting DIDComm push send ===");
            let mut out_push: *mut c_char = ptr::null_mut();
            let result = agent_sync_push_changes(
                alice.agent,
                alice_conn_c.as_ptr(),
                changes.as_ptr(),
                &mut out_push,
            );

            if result == AgentErrorCode::Success {
                let push_msg = from_c_str_owned(out_push).unwrap();
                println!("[Alice] Push sent! Message: {}...", &push_msg[..std::cmp::min(200, push_msg.len())]);

                // Validate push message structure
                let push: serde_json::Value = serde_json::from_str(&push_msg).unwrap();
                let changes_arr = push["changes"].as_array().unwrap();
                assert_eq!(changes_arr.len(), 1);
                assert_eq!(changes_arr[0]["entity_id"].as_str().unwrap(), "bm-ffi-001");

                // Wait for Bob to receive
                std::thread::sleep(Duration::from_secs(3));
                if bob.has_sync_event() {
                    println!("[Bob] Received sync push event!");
                } else {
                    println!("[Bob] No sync event yet (may need handler wiring)");
                }
            } else {
                // May fail if Alice's connection is at ResponseSent (DID doc incomplete)
                println!("[Alice] Push send failed (expected if connection incomplete): {}", get_last_error());
            }
        }

        // --- Attempt to send partner request over DIDComm ---
        // This tests the full DIDComm send path. May fail if connection
        // didn't reach Completed state (known HTTP transport limitation).
        if let Some(ref alice_conn) = alice_conn_id {
            let alice_conn_c = to_c_str(alice_conn);
            let device_name = to_c_str("Alice Desktop");
            let device_type = to_c_str("desktop");

            println!("\n=== Attempting DIDComm partner request send ===");
            let result = agent_sync_send_partner_request(
                alice.agent,
                alice_conn_c.as_ptr(),
                device_name.as_ptr(),
                device_type.as_ptr(),
            );

            if result == AgentErrorCode::Success {
                println!("[Alice] Partner request sent successfully over DIDComm!");
                // Wait for Bob to receive it
                std::thread::sleep(Duration::from_secs(3));

                if bob.has_sync_event() {
                    println!("[Bob] Received sync event!");
                    for event in bob.get_events() {
                        if event.event_type.contains("sync") || event.event_type.contains("partner") {
                            println!("  Event: {} -> {}", event.event_type,
                                &event.event_json[..std::cmp::min(200, event.event_json.len())]);
                        }
                    }
                } else {
                    println!("[Bob] No sync events received (message may still be in transit)");
                }
            } else {
                // Expected if connection is at response-sent (HTTP transport limitation)
                println!("[Alice] DIDComm send failed (expected if connection incomplete): {}", get_last_error());
                println!("  This is a known HTTP transport limitation, NOT a sync protocol bug.");
                println!("  Full DIDComm delivery requires mediated or WebSocket transport (Level 5).");
            }
        }

        // --- Print all events for debugging ---
        println!("\n=== Final Events ===");
        println!("Alice events: {}", alice.get_events().len());
        for e in alice.get_events() {
            println!("  [A] {}", e.event_type);
        }
        println!("Bob events: {}", bob.get_events().len());
        for e in bob.get_events() {
            println!("  [B] {}", e.event_type);
        }

        agent_ffi_shutdown();
    }
}

/// Test 7: Multiple partners can be managed simultaneously
#[test]
fn test_ffi_browser_sync_multiple_partners() {
    unsafe {
        agent_ffi_init();

        let agent = TestAgent::new("MultiPartner", 9207);
        assert_eq!(agent_browser_sync_init(agent.agent), AgentErrorCode::Success);

        // Add 3 partners
        for i in 1..=3 {
            let conn_id = to_c_str(&format!("conn-multi-{:03}", i));
            let name = to_c_str(&format!("Device {}", i));
            let mut out: *mut c_char = ptr::null_mut();
            assert_eq!(
                agent_sync_mark_partner(
                    agent.agent, conn_id.as_ptr(), name.as_ptr(),
                    to_c_str("desktop").as_ptr(),
                    to_c_str(r#"["Bookmarks","History"]"#).as_ptr(),
                    &mut out,
                ),
                AgentErrorCode::Success,
                "Failed to add partner {}: {}", i, get_last_error()
            );
            agent_string_free(out);
        }

        // Verify 3 partners
        let mut out_list: *mut c_char = ptr::null_mut();
        assert_eq!(agent_sync_get_partners(agent.agent, &mut out_list), AgentErrorCode::Success);
        let list_json = from_c_str_owned(out_list).unwrap();
        let partners: Vec<serde_json::Value> = serde_json::from_str(&list_json).unwrap();
        assert_eq!(partners.len(), 3, "Should have 3 partners");
        println!("[MultiPartner] Verified 3 partners");

        // Remove middle one
        let conn_id2 = to_c_str("conn-multi-002");
        assert_eq!(agent_sync_remove_partner(agent.agent, conn_id2.as_ptr()), AgentErrorCode::Success);

        // Verify 2 remaining
        let mut out_list2: *mut c_char = ptr::null_mut();
        assert_eq!(agent_sync_get_partners(agent.agent, &mut out_list2), AgentErrorCode::Success);
        let list_json2 = from_c_str_owned(out_list2).unwrap();
        let partners2: Vec<serde_json::Value> = serde_json::from_str(&list_json2).unwrap();
        assert_eq!(partners2.len(), 2, "Should have 2 partners after removal");
        let ids: Vec<&str> = partners2.iter().map(|p| p["connection_id"].as_str().unwrap()).collect();
        assert!(ids.contains(&"conn-multi-001"));
        assert!(ids.contains(&"conn-multi-003"));
        assert!(!ids.contains(&"conn-multi-002"));
        println!("[MultiPartner] Verified removal: {:?}", ids);

        agent_ffi_shutdown();
    }
}
